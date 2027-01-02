/* SPDX-FileCopyrightText: 2026 Mackie
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Mbox3FW: experimental kernel audio engine for the Mbox 3 Pro (branch exp/kext, stage 2). Intel Macs only.
 *
 * Division of work:
 *   - mbox3d (the daemon) keeps the device: ownership, clock, router, stream format, mixer, the control panel, and
 *     the isochronous channel allocation (IRM). With "engine 1" in /var/db/mbox3d.conf it does no audio itself.
 *   - this kext runs the two isochronous DMA programs and is a CoreAudio device through IOAudioFamily, the way
 *     FireWire audio drivers were built on the Mac: CoreAudio's clip routine writes straight into the send packets.
 *
 * Output: the send ring has 1280 slots (160 ms, one per bus cycle). At 44.1 kHz 882 of them carry 8 frames each
 * (blocking mode), so the sample buffer is one lap = 7056 frames and frame f always sits in the same slot.
 * 48 kHz: 960 data slots, 7680 frames; 88.2 / 96 kHz: the same packet pattern with 16 frames per packet (14112 / 15360).
 * clipOutputSamples converts float to AM824 directly into those slots. After a slot has gone out its header is
 * rewritten for the next lap (data block counter, SYT) and its audio is set to silence.
 * Input: received packets are decoded in the receive callbacks into the input sample buffer, placed by the bus
 * cycle the first one arrived in and then by the data block counter.
 * Time stamps: once per lap, when the first data slot (frame 0) goes out, from the bus cycle timer.
 *
 * Nothing attaches at boot: there are no IOKitPersonalities. The daemon starts and stops the engine through the
 * sysctl debug.mbox3fw.engine (root only). Statistics: sysctl debug.mbox3fw.report.
 *
 * Rates: 44.1, 48, 88.2 and 96 kHz. The rate is fixed while the DMA runs; when CoreAudio asks for another one,
 * the kext records it (sysctl debug.mbox3fw.req_rate) and the daemon restarts the device and the engine at that rate.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/firewire/IOFireWireBus.h>
#include <IOKit/firewire/IOFWDCLPool.h>
#include <IOKit/firewire/IOFWDCL.h>
#include <IOKit/firewire/IOFWLocalIsochPort.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"
#include <IOKit/firewire/IOFireWireController.h>
#pragma clang diagnostic pop
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioTypes.h>
#include <IOKit/audio/IOAudioBlitterLibDispatch.h>
#include <libkern/OSByteOrder.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <sys/time.h>

#define LOGP "Mbox3FW: "
#define KEXT_STAGE "0.5.1 (kernel audio engine, 44.1 to 96 kHz)"

/* ------------------------------------------------------------- geometry */

enum {
    CH = 8,
    BLOCK_BYTES = 36,                 /* 8 PCM quadlets + 1 MIDI quadlet */
    /* 160 ms of bus cycles. CoreAudio's buffer is one lap, and a write reaches up to 2 x the I/O buffer + the output offset
     * ahead: 640 slots (3528 frames at 44.1 kHz) were too few for an I/O buffer of 2048 at 44.1 / 48 kHz. */
    TX_SLOTS = 1280,
    TX_NODATA_BYTES = 8,
    TX_CB_EVERY = 8,                  /* send completion report every 1 ms */
    RX_PACKETS = 512,                 /* 64 ms */
    RX_CB_EVERY = 1,                  /* default: a receive callback per packet (setting rx_every: 1, 2 or 4) */
    MAX_DATA_PER_LAP = 960,           /* 48 / 96 kHz */
    MAX_NFRAMES = 960 * 16,           /* 96 kHz: the largest sample buffer */
};

/* geometry of the current rate; changed only while the DMA is stopped (set_geometry) */
static uint32_t RATE = 44100;
static unsigned BPP = 8;              /* frames per data packet: 8 up to 48 kHz, 16 at 88.2 / 96 kHz */
static unsigned DATA_PER_LAP = 882;   /* data packets per lap: 882 or 960 */
static unsigned NFRAMES = 7056;       /* the sample buffer, one lap */
static unsigned TX_STRIDE = 304;      /* what the channel reserves per packet: 304 or 592 */
static unsigned TX_DATA_BYTES = 296;  /* 8 + BPP x 36 */
static unsigned RX_PAYLOAD = 512;     /* 512 or 1024, as the daemon reserves */
static unsigned RX_STRIDE = 516;

static bool rate_ok(uint32_t r) { return r == 44100 || r == 48000 || r == 88200 || r == 96000; }
static unsigned rate_index(void) { return RATE == 96000 ? 4u : RATE == 88200 ? 3u : RATE == 48000 ? 2u : 1u; }
static void set_geometry(uint32_t rate)
{
    RATE = rate;
    BPP = rate > 48000 ? 16 : 8;
    DATA_PER_LAP = rate * (TX_SLOTS / 80) / (100 * BPP);
    NFRAMES = DATA_PER_LAP * BPP;
    TX_STRIDE = BPP == 16 ? 592 : 304;
    TX_DATA_BYTES = 8 + BPP * BLOCK_BYTES;
    RX_PAYLOAD = BPP == 16 ? 1024 : 512;
    RX_STRIDE = 4 + RX_PAYLOAD;
}
#define FILL_PATTERN 0xdeadbeefu

static bool slot_is_data(unsigned s)
{
    const uint64_t d = 8000ull * BPP;
    return ((uint64_t)(s + 1) * RATE / d) > ((uint64_t)s * RATE / d);
}
static uint32_t data_before(unsigned s) { return (uint32_t)((uint64_t)s * RATE / (8000ull * BPP)); }

/* -------------------------------------------------------------- settings */

/* 0.6.0d3 measured 522 frames round trip at buffer 128 with offsets 88/96: 2 x 128 + 88 + 96 + 82, so the
   device's own part (SYT presentation, converters, cable) is about 82 frames; it is reported as the two latencies. */
static int gOutOffset = 24;           /* frames CoreAudio keeps ahead of the send position */
static int gInOffset = 16;            /* frames CoreAudio keeps behind the receive position */
static int gOutLatency = 41;          /* reported: SYT presentation offset + DA converter (measured, split evenly) */
static int gInLatency = 41;           /* reported: AD converter (measured, split evenly) */
/* the four values above are frames at 44.1 kHz; other rates use the same time (scaled with the rate) */
static UInt32 at_rate(int v) { return (UInt32)(((uint64_t)v * RATE + 22050) / 44100); }
/* The device's own part of the round trip (SYT presentation, converters, cable) measured with RTL Utility per rate
 * (0.7.0d4, input place centred, buffer 64: 322 / 336 / 469 / 500): 44.1 kHz 82, 48 kHz 86, 88.2 kHz 117, 96 kHz 129 frames. The converters' delay is not the same
 * time at every rate, so the reported latencies come from this table, split evenly; the latency settings above move
 * it by their difference from the defaults (scaled with the rate). */
static UInt32 dev_part(void) { return RATE == 96000 ? 129u : RATE == 88200 ? 117u : RATE == 48000 ? 86u : 82u; }
static UInt32 lat_at_rate(int v, int def, UInt32 half)
{
    int64_t d = ((int64_t)(v - def) * (int64_t)RATE) / 44100;
    int64_t x = (int64_t)half + d;
    return x < 0 ? 0u : (UInt32)x;
}
static UInt32 out_latency_now(void) { return lat_at_rate(gOutLatency, 41, dev_part() / 2); }
static UInt32 in_latency_now(void) { return lat_at_rate(gInLatency, 41, dev_part() - dev_part() / 2); }
/* both are read when the engine starts */
static int gRxEvery = RX_CB_EVERY;    /* packets per receive callback: 4, 2 or 1; fewer = received audio is there sooner */
static int gSytCycles = 0;            /* SYT presentation offset in bus cycles, 1..10; 0 = what the daemon asks for (6) */
static volatile uint32_t gReqRate;    /* the rate CoreAudio last asked for (0 = none); the daemon follows it */

/* ------------------------------------------------------------------ state */

struct EngineState;
struct CbGroup { EngineState *e; unsigned first; };   /* one per callback DCL: which DCLs to update before reading */

/* the latest late reads and writes, for matching with the Mac's own log: a fixed ring, written without locks or logging */
enum { EVENTS = 16, EV_IN = 1, EV_OUT = 2 };
struct LateEvent {
    volatile uint64_t wallUs;         /* wall clock, us since 1970; written last, 0 while the entry is being filled */
    int32_t kind, start;              /* start: within a second of CoreAudio starting the engine */
    int32_t frames;                   /* frames: EV_IN = the margin (negative), EV_OUT = frames ahead of the send position */
    uint32_t missing;                 /* EV_IN: frames still missing after taking packets in */
    uint32_t sinceCbUs;               /* EV_IN: time since the last receive callback */
};

struct EngineState {
    IOFireWireController *ctl;
    IOBufferMemoryDescriptor *txMD, *rxMD;
    IOMemoryMap *txMap, *rxMap;
    uint8_t *txBuf, *rxBuf;
    IOFWDCLPool *txPool, *rxPool;
    IOFWLocalIsochPort *txPort, *rxPort;
    OSSet *txSet, *rxSet;             /* the DCLs of each program (the pool's update sets) */
    IOFireWireBus::DCLTaskInfoAux txAux, rxAux;   /* kept for the life of the ports */
    IOFireWireBus::DCLTaskInfo txInfo, rxInfo;
    IOFWDCL *txDcl[TX_SLOTS];
    IOFWDCL *rxDcl[RX_PACKETS];
    volatile UInt32 txTs[TX_SLOTS];
    volatile UInt32 rxTs[RX_PACKETS];
    uint32_t txLap[TX_SLOTS];
    uint16_t txLastCycle[TX_SLOTS];
    uint16_t dslot[MAX_DATA_PER_LAP]; /* data packet k -> slot */
    CbGroup txGroup[TX_SLOTS / TX_CB_EVERY];
    CbGroup rxGroup[RX_PACKETS];      /* RX_PACKETS / rxEvery used */
    unsigned rxEvery;                 /* packets per receive callback in this run */
    unsigned txNext, rxNext;
    volatile uint32_t rxOwner;        /* 1 while a thread takes in received packets (rx_acquire) */
    uint32_t node, txChan, rxChan, sytLatency;

    /* timeline: absolute bus cycles (8000 per second, extended past the 128 s wrap of the cycle timer) */
    uint64_t lastAbs;                 /* last extended cycle seen */
    int haveAbs;
    uint64_t lapStartAbs;             /* bus cycle in which slot 0 of lap lapIndex went out */
    uint64_t lapIndex;
    int haveLap;
    uint64_t lastLapTimeNs;           /* uptime (ns) at which frame 0 (first data slot) of the latest lap went out */
    int haveLapTime;

    /* input */
    int rxAnchored;
    uint64_t inPos;                   /* engine frame index of the next received frame */
    uint32_t rxLastDbc;
    int rxHaveDbc;
    unsigned rxOffCount;              /* consecutive packets whose place disagrees with their arrival cycle */
    unsigned rxCalN;                  /* packets averaged since the place was last set (up to 256) */
    int64_t rxCalSum;
    volatile uint64_t rxRetime;       /* times the input place was set again from the arrival cycle */
    volatile int64_t rxOffMax;        /* largest disagreement seen, frames */

    /* statistics */
    volatile uint64_t txSent, txLate, laps, rxPackets, rxData, rxFrames, rxDbcErr, rxReanchor;
    volatile uint64_t clipCalls, clipLate, convCalls, stamps;
    volatile int64_t clipAheadMin;
    volatile int64_t inMarginMin;     /* frames between the end of an input read and the last received frame */
    volatile uint64_t inLate;         /* input reads that reached past the received frames */
    volatile uint64_t inSaved;        /* of those: the packets were in memory already and were taken in just before the read */
    volatile uint64_t inPatched, inPatchedFrames;   /* of those: frames really missing, faded out instead of old audio */
    uint32_t inGapNext;               /* buffer frame after a patched gap: the next read fades in there (only convertInputSamples) */
    int inGap;
    volatile uint64_t clipLow[3];     /* output writes closer to the send position than 8 / 16 / 32 frames (44.1 kHz time) */
    volatile uint64_t inLow[3];       /* input reads closer to the last received frame than 8 / 16 / 32 frames */
    volatile uint64_t txCbGapMaxNs, rxCbGapMaxNs, txCbLast, rxCbLast;
    volatile uint64_t txCbGapAt, rxCbGapAt;   /* wall clock (us since 1970) at the end of the longest gap */
    volatile uint64_t startNs;        /* uptime when CoreAudio last started the engine; 0 = not yet */
    volatile uint64_t clipStart, inStart;     /* late writes / reads within a second of such a start, counted apart */
    LateEvent ev[EVENTS];
    volatile uint32_t evN;            /* events so far; entry = number % EVENTS */
    volatile uint32_t lastTxTs, lastRxTs;   /* raw, for checking the time stamp format */
};

static IOLock *gLock;                 /* sysctl start/stop and unload */
static EngineState *gE;               /* non-NULL while the DMA runs */
static IOSimpleLock *gTlLock;         /* protects the timeline fields read from other threads */
class com_mbox3pro_Device;
static com_mbox3pro_Device *gDevice;
static volatile int gRunning;         /* the IOAudioEngine is started by CoreAudio */
class com_mbox3pro_Engine;
static com_mbox3pro_Engine *gEngine;
static int32_t *gInBuf;               /* input sample buffer (NFRAMES x CH, left-aligned 24 bit) */
static int32_t *gOutBuf;              /* output sample buffer: CoreAudio's view; the real data goes to the slots */

static uint64_t now_ns(void)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

/* Wall clock, us since 1970, read when the event happens: macOS steers it and also sets it in steps (one of -140 ms was
 * seen), so 0.5.1d2, which worked back from the time of the report, gave times up to 150 ms off. Only used for late
 * reads and writes and new longest gaps, never in every callback. */
static uint64_t wall_us(void)
{
    struct timeval tv;
    microtime(&tv);
    return (uint64_t)tv.tv_sec * 1000000 + (uint64_t)tv.tv_usec;
}

/* CoreAudio's first cycles after a start can be late by a whole buffer or more; that says nothing about the margins */
static inline bool just_started(EngineState *e, uint64_t ns) { return e->startNs && ns - e->startNs < 1000000000ull; }

static void note_late(EngineState *e, int kind, int64_t frames, uint32_t missing, uint32_t sinceCbUs, bool start)
{
    LateEvent *v = &e->ev[__sync_fetch_and_add(&e->evN, 1u) % EVENTS];
    v->wallUs = 0;
    __sync_synchronize();
    v->kind = kind;
    v->start = start;
    v->frames = (int32_t)(frames < -1000000 ? -1000000 : frames);
    v->missing = missing;
    v->sinceCbUs = sinceCbUs;
    __sync_synchronize();
    v->wallUs = wall_us();
}

static inline void put32(uint8_t *p, uint32_t v) { OSWriteBigInt32(p, 0, v); }
static inline uint32_t get32(const uint8_t *p) { return OSReadBigInt32(p, 0); }

/* Bus time in cycles, extended past the wrap. The DCL time stamps carry only the low 3 bits of the cycle timer's
 * seconds (0x0748c000: seconds 3, cycle 0x148), so everything here uses 8 s windows (64000 cycles), the cycle
 * timer read with getCycleTime() included (0.6.0d2 used its 7 bits, which put the timeline off by whole seconds). */
static const uint64_t kWin = 8ull * 8000;
static inline uint64_t cyc8(uint32_t ct) { return (uint64_t)((ct >> 25) & 7) * 8000 + ((ct >> 12) & 0x1fff); }
static uint64_t extend_raw(uint64_t lastAbs, uint32_t ct)
{
    uint64_t base = lastAbs - (lastAbs % kWin);
    uint64_t cand = base + cyc8(ct);
    if (cand + kWin / 2 < lastAbs) cand += kWin;
    else if (cand > lastAbs + kWin / 2) cand -= kWin;
    return cand;
}
static uint64_t extend_cycle(EngineState *e, uint32_t ct)
{
    if (!e->haveAbs) {
        e->haveAbs = 1;               /* start one window up: no underflow */
        e->lastAbs = cyc8(ct) + kWin;
        return e->lastAbs;
    }
    uint64_t cand = extend_raw(e->lastAbs, ct);
    if (cand > e->lastAbs) e->lastAbs = cand;
    return cand;
}

/* uptime (ns) of the start of bus cycle `abs`, from a fresh (cycle timer, uptime) pair */
static uint64_t cycle_to_ns(EngineState *e, uint64_t abs)
{
    UInt32 ct = 0; UInt64 up = 0;
    e->ctl->getCycleTimeAndUpTime(ct, up);
    uint64_t upns;
    absolutetime_to_nanoseconds(up, &upns);
    uint64_t nowAbs = extend_raw(e->lastAbs, ct);
    uint32_t off = ct & 0xfff;        /* 1/3072 of a cycle */
    int64_t d = (int64_t)nowAbs - (int64_t)abs;
    return upns - (uint64_t)(d * 125000) - (uint64_t)off * 125000 / 3072;
}

/* engine frame index (not wrapped) of the first frame sent at or after bus cycle `abs` */
static uint64_t frame_at_cycle(EngineState *e, uint64_t abs)
{
    int64_t u = (int64_t)abs - (int64_t)e->lapStartAbs;
    int64_t lap = (int64_t)e->lapIndex;
    while (u < 0) { u += TX_SLOTS; lap--; }
    lap += u / TX_SLOTS;
    u %= TX_SLOTS;
    if (lap < 0) return 0;
    return (uint64_t)lap * NFRAMES + (uint64_t)data_before((unsigned)u) * BPP;
}

/* engine frame index of "now" (the send position) */
static uint64_t current_frame(EngineState *e)
{
    UInt32 ct = 0;
    if (!e || e->ctl->getCycleTime(ct) != kIOReturnSuccess) return 0;
    IOSimpleLockLock(gTlLock);
    uint64_t f = 0;
    if (e->haveLap) f = frame_at_cycle(e, extend_raw(e->lastAbs, ct));
    IOSimpleLockUnlock(gTlLock);
    return f;
}

/* ------------------------------------------------------------ send side */

static void tx_header(EngineState *e, unsigned s, uint32_t lap, unsigned cycle)
{
    uint8_t *b = e->txBuf + (size_t)s * TX_STRIDE;
    uint64_t n = data_before(s) + (uint64_t)DATA_PER_LAP * lap;
    uint32_t dbc = (uint32_t)((n * BPP) & 0xff);
    uint32_t q0 = ((e->node & 0x3f) << 24) | (9u << 16) | dbc;
    uint32_t syt = 0xffff;
    if (slot_is_data(s)) {
        int64_t ideal = (int64_t)((uint64_t)data_before(s) * BPP * 24576000ull / RATE);
        int64_t off = ideal - (int64_t)s * 3072;
        int64_t tick = (int64_t)((cycle + e->sytLatency) % 16) * 3072 + off;
        tick %= 49152;
        if (tick < 0) tick += 49152;
        syt = (uint32_t)((((tick / 3072) & 0xf) << 12) | (tick % 3072));
    }
    put32(b, q0);
    /* FMT AM824; FDF as the library sends it: 1 below 88.2 kHz, else the rate code */
    put32(b + 4, (RATE > 48000 ? 0x90000000u | (rate_index() << 16) : 0x90010000u) | syt);
}

static void tx_silence(EngineState *e, unsigned s)
{
    if (!slot_is_data(s)) return;
    uint8_t *b = e->txBuf + (size_t)s * TX_STRIDE + 8;
    for (unsigned blk = 0; blk < BPP; blk++) {
        uint8_t *q = b + blk * BLOCK_BYTES;
        for (unsigned ch = 0; ch < CH; ch++) put32(q + ch * 4, 0x40000000u);
        put32(q + 32, 0x80000000u);
    }
}

static void tx_callback(void *refcon)
{
    CbGroup *g = (CbGroup *)refcon;
    EngineState *e = g->e;
    /* bring the time stamps of this group's DCLs up to date (IOFWDCL::appendUpdateList, which would do this before
     * the callback, is not exported on macOS 13; update() is virtual, so it needs no import) */
    for (unsigned j = g->first; j < g->first + TX_CB_EVERY; j++) e->txDcl[j]->update();
    uint64_t t = now_ns();
    if (e->txCbLast && t - e->txCbLast > e->txCbGapMaxNs) { e->txCbGapMaxNs = t - e->txCbLast; e->txCbGapAt = wall_us(); }
    e->txCbLast = t;
    for (;;) {
        unsigned s = e->txNext;
        uint32_t v = e->txTs[s];
        if (v == 0xffffffffu) break;
        e->txTs[s] = 0xffffffffu;
        e->lastTxTs = v;
        unsigned cyc = (v >> 12) & 0x1fff;
        if (e->txLastCycle[s] != 0xffff) {
            unsigned d = (cyc + 8000 - e->txLastCycle[s]) % 8000;
            if (d != TX_SLOTS) e->txLate++;
        }
        e->txLastCycle[s] = (uint16_t)cyc;
        IOSimpleLockLock(gTlLock);
        uint64_t abs = extend_cycle(e, v);
        if (s == 0) {
            if (e->haveLap) e->lapIndex++;
            e->lapStartAbs = abs;
            e->haveLap = 1;
            e->laps++;
        }
        IOSimpleLockUnlock(gTlLock);
        if (s == e->dslot[0] && e->haveLap) {
            uint64_t tns = cycle_to_ns(e, abs);
            IOSimpleLockLock(gTlLock);
            e->lastLapTimeNs = tns;
            e->haveLapTime = 1;
            const int running = gRunning;   /* under the lock: see performAudioEngineStart */
            IOSimpleLockUnlock(gTlLock);
            if (running && gEngine) {
                AbsoluteTime at;
                nanoseconds_to_absolutetime(tns, &at);
                ((IOAudioEngine *)gEngine)->takeTimeStamp(true, &at);
                e->stamps++;
            }
        }
        e->txLap[s]++;
        tx_header(e, s, e->txLap[s], (cyc + TX_SLOTS) % 8000);
        tx_silence(e, s);             /* the next lap of this slot is silent unless CoreAudio writes it */
        e->txNext = (s + 1) % TX_SLOTS;
        e->txSent++;
    }
}

/* ---------------------------------------------------------- receive side */

/* Two threads take packets in: the FireWire callbacks and, when a read comes before its callback, CoreAudio's read. One
 * at a time: a try-only flag, never waited on for more than `ns`, so it cannot deadlock in whatever context the callers
 * run. Who does not get it leaves the packets where they are; the next callback takes them. */
static bool rx_acquire(EngineState *e, uint64_t ns)
{
    if (__sync_bool_compare_and_swap(&e->rxOwner, 0u, 1u)) return true;
    uint64_t t0 = now_ns();
    do {
        __asm__ volatile("pause");
        if (!e->rxOwner && __sync_bool_compare_and_swap(&e->rxOwner, 0u, 1u)) return true;
    } while (now_ns() - t0 < ns);
    return false;
}
static void rx_release(EngineState *e) { __sync_lock_release(&e->rxOwner); }

/* frames that will never arrive (lost packets, a new place further on): silence, not the audio of a lap ago */
static void in_silence(uint64_t from, uint64_t frames)
{
    if (!gInBuf) return;
    if (frames > NFRAMES) frames = NFRAMES;
    for (uint64_t f = 0; f < frames; f++) bzero(gInBuf + (size_t)((from + f) % NFRAMES) * CH, CH * sizeof(int32_t));
}

/* Takes in the finished packets in ring order, at most `most`; the caller holds rxOwner. Returns how many. */
static unsigned rx_take_in(EngineState *e, unsigned most)
{
    unsigned done = 0;
    while (done < most) {
        unsigned i = e->rxNext;
        uint8_t *b = e->rxBuf + (size_t)i * RX_STRIDE;
        uint8_t *nb = e->rxBuf + (size_t)((i + 1) % RX_PACKETS) * RX_STRIDE;
        /* a slot is complete once its DCL has a time stamp (the callback's update() reads it from the finished
         * descriptor), or once the next one has a header too (the DMA fills them in order). Until 0.5.0 only the second
         * test was used, which held the last packet of each group back until the next callback, 0.5 ms later. */
        if (*(volatile uint32_t *)b == FILL_PATTERN) break;
        if (*(volatile UInt32 *)&e->rxTs[i] == 0xffffffffu && *(volatile uint32_t *)nb == FILL_PATTERN) break;
        __sync_synchronize();
        done++;
        e->rxPackets++;
        const uint8_t *cip = b + 4;
        uint32_t q0 = get32(cip), q1 = get32(cip + 4);
        unsigned dbs = (q0 >> 16) & 0xff, syt = q1 & 0xffff;
        if (syt != 0xffff && dbs == 9) {
            uint32_t dbc = q0 & 0xff;
            e->rxData++;
            if (!e->rxAnchored && e->haveLap && e->rxTs[i] != 0xffffffffu) {
                uint32_t ts = e->rxTs[i];
                e->lastRxTs = ts;
                IOSimpleLockLock(gTlLock);
                uint64_t abs = extend_raw(e->lastAbs, ts);
                uint64_t pos = frame_at_cycle(e, abs);
                IOSimpleLockUnlock(gTlLock);
                if (e->inPos && pos > e->inPos) in_silence(e->inPos, pos - e->inPos);
                e->inPos = pos;
                e->rxAnchored = 1;
                e->rxCalN = 0; e->rxCalSum = 0;
                e->rxHaveDbc = 0;
            }
            if (e->rxAnchored) {
                if (e->rxHaveDbc && dbc != ((e->rxLastDbc + BPP) & 0xff)) {
                    e->rxDbcErr++;
                    unsigned gap = (dbc - e->rxLastDbc - BPP) & 0xff;
                    if (gap < 128) { in_silence(e->inPos, gap); e->inPos += gap; }   /* lost packets: keep the place in time */
                    else { e->rxAnchored = 0; e->rxReanchor++; }
                }
                e->rxLastDbc = dbc;
                e->rxHaveDbc = 1;
                /* keep the place tied to the arrival cycle: the counter alone can drift (0.7.0d2 once started 96 frames
                 * ahead at 96 kHz after a counter jump), which would move the round trip for the whole session */
                if (e->rxAnchored && e->rxTs[i] != 0xffffffffu) {
                    IOSimpleLockLock(gTlLock);
                    uint64_t expect = frame_at_cycle(e, extend_raw(e->lastAbs, e->rxTs[i]));
                    IOSimpleLockUnlock(gTlLock);
                    int64_t off = (int64_t)e->inPos - (int64_t)expect;
                    int64_t a = off < 0 ? -off : off;
                    if (e->rxCalN < 256) {
                        /* the device's packets and ours fall in different cycles, so a single packet can be up to a
                         * packet off; centre the place on the average of 256 packets, the same in every session */
                        e->rxCalSum += off;
                        if (++e->rxCalN == 256) {
                            int64_t m = e->rxCalSum >= 0 ? (e->rxCalSum + 128) / 256 : -((-e->rxCalSum + 128) / 256);
                            e->inPos -= m;
                        }
                    } else {
                        if (a > e->rxOffMax) e->rxOffMax = a;
                        if (a > 2 * (int64_t)BPP) {
                            if (++e->rxOffCount >= 16) {
                                if (expect > e->inPos) in_silence(e->inPos, expect - e->inPos);   /* lost packets: no old audio */
                                e->inPos = expect; e->rxRetime++; e->rxOffCount = 0;
                                e->rxCalN = 0; e->rxCalSum = 0;   /* and centre it again */
                            }
                        } else {
                            e->rxOffCount = 0;
                        }
                    }
                }
                int32_t *in = gInBuf;
                if (e->rxAnchored && in) {
                    for (unsigned blk = 0; blk < BPP; blk++) {
                        int32_t *dst = in + (size_t)((e->inPos + blk) % NFRAMES) * CH;
                        const uint8_t *q = cip + 8 + (size_t)blk * BLOCK_BYTES;
                        for (unsigned ch = 0; ch < CH; ch++) dst[ch] = (int32_t)((get32(q + ch * 4) & 0xffffffu) << 8);
                    }
                    __sync_synchronize();    /* the audio is there before the position says so */
                    e->inPos += BPP;
                    e->rxFrames += BPP;
                }
            }
        }
        *(volatile uint32_t *)b = FILL_PATTERN;      /* in this order: rx_callback relies on it */
        __sync_synchronize();
        e->rxTs[i] = 0xffffffffu;
        e->rxNext = (i + 1) % RX_PACKETS;
    }
    return done;
}

static void rx_callback(void *refcon)
{
    CbGroup *g = (CbGroup *)refcon;
    EngineState *e = g->e;
    /* only the slots not consumed yet (consumed = FILL_PATTERN): a late callback finds packets of its group already taken
     * in, and a stamp written now would be read one ring (512 packets) later as that packet's own */
    for (unsigned j = g->first; j < g->first + e->rxEvery; j++)
        if (*(volatile uint32_t *)(e->rxBuf + (size_t)j * RX_STRIDE) != FILL_PATTERN) e->rxDcl[j]->update();
    /* a read may have taken a packet in between that test and update(): remove such a stamp again. The barrier puts the
     * stamps before the second look at the headers; a slot consumed after that look has its stamp cleared by rx_take_in. */
    __sync_synchronize();
    for (unsigned j = g->first; j < g->first + e->rxEvery; j++)
        if (*(volatile uint32_t *)(e->rxBuf + (size_t)j * RX_STRIDE) == FILL_PATTERN) e->rxTs[j] = 0xffffffffu;
    uint64_t t = now_ns();
    if (e->rxCbLast && t - e->rxCbLast > e->rxCbGapMaxNs) { e->rxCbGapMaxNs = t - e->rxCbLast; e->rxCbGapAt = wall_us(); }
    e->rxCbLast = t;
    /* a few packets at a time, so a read that waits for the flag gets it soon */
    unsigned n = 4, total = 0;
    while (n == 4 && total < RX_PACKETS && rx_acquire(e, 20000)) {
        n = rx_take_in(e, 4);
        rx_release(e);
        total += n;
    }
}

/* ---------------------------------------------------------- audio engine */

class com_mbox3pro_Engine : public IOAudioEngine {
    OSDeclareDefaultStructors(com_mbox3pro_Engine)
public:
    bool initHardware(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    UInt32 getCurrentSampleFrame(void) APPLE_KEXT_OVERRIDE;
    IOReturn performAudioEngineStart(void) APPLE_KEXT_OVERRIDE;
    IOReturn performAudioEngineStop(void) APPLE_KEXT_OVERRIDE;
    IOReturn clipOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 firstSampleFrame, UInt32 numSampleFrames,
                               const IOAudioStreamFormat *streamFormat, IOAudioStream *audioStream) APPLE_KEXT_OVERRIDE;
    IOReturn convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                 const IOAudioStreamFormat *streamFormat, IOAudioStream *audioStream) APPLE_KEXT_OVERRIDE;
    IOReturn performFormatChange(IOAudioStream *audioStream, const IOAudioStreamFormat *newFormat,
                                 const IOAudioSampleRate *newSampleRate) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(com_mbox3pro_Engine, IOAudioEngine)

bool com_mbox3pro_Engine::initHardware(IOService *provider)
{
    if (!IOAudioEngine::initHardware(provider)) return false;
    IOAudioSampleRate sr = { RATE, 0 };
    setSampleRate(&sr);
    setNumSampleFramesPerBuffer(NFRAMES);
    setDescription("Mbox 3 Pro");
    setOutputSampleOffset(at_rate(gOutOffset));
    setInputSampleOffset(at_rate(gInOffset));
    setOutputSampleLatency(out_latency_now());
    setInputSampleLatency(in_latency_now());
    setClockIsStable(true);
    setRunEraseHead(true);

    IOAudioStreamFormat fmt = {
        CH, kIOAudioStreamSampleFormatLinearPCM, kIOAudioStreamNumericRepresentationSignedInt,
        24, 32, kIOAudioStreamAlignmentHighByte, kIOAudioStreamByteOrderLittleEndian, true, 0
    };
    const UInt32 maxBytes = MAX_NFRAMES * CH * sizeof(int32_t);
    const UInt32 bytes = NFRAMES * CH * sizeof(int32_t);
    if (!gOutBuf) gOutBuf = (int32_t *)IOMallocAligned(maxBytes, PAGE_SIZE);
    if (!gInBuf) gInBuf = (int32_t *)IOMallocAligned(maxBytes, PAGE_SIZE);
    if (!gOutBuf || !gInBuf) return false;
    bzero(gOutBuf, maxBytes);
    bzero(gInBuf, maxBytes);
    /* all four rates are offered; picking another one in Audio MIDI Setup makes the daemon restart at it */
    static const UInt32 kRates[] = { 44100, 48000, 88200, 96000 };

    IOAudioStream *out = new IOAudioStream;
    if (!out || !out->initWithAudioEngine(this, kIOAudioStreamDirectionOutput, 1, "Mbox 3 Pro out")) {
        if (out) out->release();
        return false;
    }
    out->setSampleBuffer(gOutBuf, bytes);
    for (unsigned i = 0; i < 4; i++) { IOAudioSampleRate o = { kRates[i], 0 }; out->addAvailableFormat(&fmt, &o, &o); }
    out->setFormat(&fmt);
    addAudioStream(out);
    out->release();

    IOAudioStream *in = new IOAudioStream;
    if (!in || !in->initWithAudioEngine(this, kIOAudioStreamDirectionInput, 1, "Mbox 3 Pro in")) {
        if (in) in->release();
        return false;
    }
    in->setSampleBuffer(gInBuf, bytes);
    for (unsigned i = 0; i < 4; i++) { IOAudioSampleRate o = { kRates[i], 0 }; in->addAvailableFormat(&fmt, &o, &o); }
    in->setFormat(&fmt);
    addAudioStream(in);
    in->release();
    gEngine = this;
    return true;
}

void com_mbox3pro_Engine::free(void)
{
    if (gEngine == this) gEngine = NULL;
    IOAudioEngine::free();            /* the sample buffers are freed at unload (they outlive the engine) */
}

UInt32 com_mbox3pro_Engine::getCurrentSampleFrame(void)
{
    return (UInt32)(current_frame(gE) % NFRAMES);
}

IOReturn com_mbox3pro_Engine::performAudioEngineStart(void)
{
    EngineState *e = gE;
    if (!e) return kIOReturnNotReady;
    /* Frame 0 of the lap now running went out at lastLapTimeNs: CoreAudio's first time stamp. A lap that begins between
     * that stamp and gRunning = 1 would not be counted (one interval of two laps), so look again. */
    e->startNs = now_ns();
    for (;;) {
        IOSimpleLockLock(gTlLock);
        const int have = e->haveLapTime;
        const uint64_t tns = e->lastLapTimeNs;
        IOSimpleLockUnlock(gTlLock);
        if (have) {
            AbsoluteTime at;
            nanoseconds_to_absolutetime(tns, &at);
            takeTimeStamp(false, &at);
        } else {
            takeTimeStamp(false);
        }
        IOSimpleLockLock(gTlLock);
        const bool same = have == e->haveLapTime && tns == e->lastLapTimeNs;
        if (same) gRunning = 1;
        IOSimpleLockUnlock(gTlLock);
        if (same) break;
    }
    IOLog(LOGP "engine started by CoreAudio\n");
    return kIOReturnSuccess;
}

IOReturn com_mbox3pro_Engine::performAudioEngineStop(void)
{
    gRunning = 0;
    IOLog(LOGP "engine stopped by CoreAudio\n");
    return kIOReturnSuccess;
}

IOReturn com_mbox3pro_Engine::performFormatChange(IOAudioStream *, const IOAudioStreamFormat *, const IOAudioSampleRate *newSampleRate)
{
    if (!newSampleRate || newSampleRate->whole == RATE) return kIOReturnSuccess;
    if (!rate_ok(newSampleRate->whole)) return kIOReturnUnsupported;
    /* the DMA, the device clock and the stream format all change: the daemon sees this, stops the engine (the device
     * goes away), sets the device to the new rate and starts the engine again, which publishes the device anew */
    gReqRate = newSampleRate->whole;
    IOLog(LOGP "CoreAudio asks for %u Hz; the daemon restarts the engine at that rate\n", (unsigned)newSampleRate->whole);
    return kIOReturnSuccess;
}

/* how often a margin gets small: below 8, 16 and 32 frames at 44.1 kHz (the same time at other rates) */
static inline void count_low(volatile uint64_t c[3], int64_t frames)
{
    if (frames < (int64_t)at_rate(8)) c[0]++;
    if (frames < (int64_t)at_rate(16)) c[1]++;
    if (frames < (int64_t)at_rate(32)) c[2]++;
}

IOReturn com_mbox3pro_Engine::clipOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 first, UInt32 n,
                                                const IOAudioStreamFormat *, IOAudioStream *)
{
    EngineState *e = gE;
    if (first >= NFRAMES) return kIOReturnSuccess;
    if (first + n > NFRAMES) n = NFRAMES - first;
    int32_t *s = (int32_t *)sampleBuf + (size_t)first * CH;
    IOAF_Float32ToNativeInt32((const Float32 *)mixBuf + (size_t)first * CH, (SInt32 *)s, n * CH);
    if (!e) return kIOReturnSuccess;
    e->clipCalls++;
    UInt32 gone = 0;                  /* frames at the start of this write whose packets have already been sent */
    {   /* how far ahead of the send position this lands */
        int64_t now = (int64_t)(current_frame(e) % NFRAMES);
        int64_t ahead = ((int64_t)first - now + NFRAMES) % NFRAMES;
        if (ahead > NFRAMES - NFRAMES / 4) ahead -= NFRAMES;   /* late; else up to 3/4 of a lap ahead (large buffers) */
        const bool start = just_started(e, now_ns());
        if (start) {
            if (ahead < 0) e->clipStart++;
        } else {
            if (ahead < 0) e->clipLate++;
            if (ahead < e->clipAheadMin) e->clipAheadMin = ahead;
            count_low(e->clipLow, ahead);
        }
        if (ahead < (int64_t)at_rate(16)) note_late(e, EV_OUT, ahead, 0, 0, start);   /* the controller may have read that packet already */
        /* written now they would go out one lap (160 ms) later */
        if (ahead < 0) gone = (UInt32)-ahead;
    }
    for (UInt32 i = gone; i < n; i++) {
        uint32_t f = first + i;
        unsigned slot = e->dslot[f / BPP];
        uint8_t *q = e->txBuf + (size_t)slot * TX_STRIDE + 8 + (size_t)(f % BPP) * BLOCK_BYTES;
        const int32_t *fr = s + (size_t)i * CH;
        for (unsigned ch = 0; ch < CH; ch++) put32(q + ch * 4, 0x40000000u | (((uint32_t)fr[ch] >> 8) & 0xffffffu));
    }
    return kIOReturnSuccess;
}

/* Received frames beyond the end of a read (negative: that many are not there yet). Counted from the send position, so a
 * long stall does not wrap into a margin that looks fine; reads may end up to 3/4 of a lap in the past (large buffers). */
static bool input_margin(EngineState *e, uint32_t end, int64_t *margin)
{
    if (!e->rxAnchored || !e->haveLap) return false;
    int64_t now = (int64_t)current_frame(e);
    if (!now) return false;
    int64_t d = ((int64_t)end - now % NFRAMES + NFRAMES) % NFRAMES;   /* read end - send position, 0 .. a lap */
    if (d > NFRAMES / 4) d -= NFRAMES;
    *margin = (int64_t)e->inPos - (now + d);
    return true;
}

/* The last `missing` frames of a read are not there: the buffer still holds the audio of one lap (160 ms) ago. Fade the
 * last good frame out into silence instead, and fade the next read in. Integer only, converted like the rest. */
static void patch_gap(EngineState *e, const int32_t *src, Float32 *dst, UInt32 first, UInt32 n, UInt32 missing)
{
    enum { FADE = 16 };
    int32_t tmp[FADE * CH] __attribute__((aligned(16)));
    const UInt32 good = n - missing;
    const bool resume = e->inGap && e->inGapNext == first;   /* directly after a gap */
    UInt32 in = 0;
    if (resume && good) {
        in = good < FADE ? good : (UInt32)FADE;
        for (UInt32 k = 0; k < in; k++)
            for (unsigned ch = 0; ch < CH; ch++)
                tmp[k * CH + ch] = (int32_t)((int64_t)src[(size_t)(first + k) * CH + ch] * (int64_t)(k + 1) / (FADE + 1));
        IOAF_NativeInt32ToFloat32((const SInt32 *)tmp, dst, in * CH);
    }
    if (missing) {
        int32_t last[CH];
        for (unsigned ch = 0; ch < CH; ch++) {
            if (good) last[ch] = in == good ? tmp[(size_t)(good - 1) * CH + ch] : src[(size_t)(first + good - 1) * CH + ch];
            else last[ch] = resume ? 0 : src[(size_t)((first + NFRAMES - 1) % NFRAMES) * CH + ch];
        }
        UInt32 out = missing < FADE ? missing : (UInt32)FADE;
        for (UInt32 k = 0; k < out; k++)
            for (unsigned ch = 0; ch < CH; ch++)
                tmp[k * CH + ch] = (int32_t)((int64_t)last[ch] * (int64_t)(out - k) / (int64_t)(out + 1));
        IOAF_NativeInt32ToFloat32((const SInt32 *)tmp, dst + (size_t)good * CH, out * CH);
        if (missing > out) bzero(dst + (size_t)(good + out) * CH, (size_t)(missing - out) * CH * sizeof(Float32));
    }
    e->inGap = missing != 0;
    e->inGapNext = (first + n) % NFRAMES;
}

IOReturn com_mbox3pro_Engine::convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 first, UInt32 n,
                                                  const IOAudioStreamFormat *, IOAudioStream *)
{
    if (first >= NFRAMES) return kIOReturnSuccess;
    if (first + n > NFRAMES) n = NFRAMES - first;
    EngineState *e = gE;
    UInt32 missing = 0;
    int64_t margin = 0;
    if (e) {
        e->convCalls++;
        if (input_margin(e, first + n, &margin)) {
            const bool start = just_started(e, now_ns());
            if (!start) {
                if (margin < e->inMarginMin) e->inMarginMin = margin;
                count_low(e->inLow, margin);
            }
            if (margin < 0) {
                if (start) e->inStart++; else e->inLate++;
                const int64_t behind = margin;
                const uint64_t cb = e->rxCbLast, t = now_ns();
                /* the callback is late, but the packets may be in memory: take them in now. Not before the input place is
                 * settled (256 packets after an anchor), which needs the time stamps only the callback reads. */
                for (unsigned tries = 0; margin < 0 && tries < RX_PACKETS / 4; tries++) {
                    if (e->rxCalN < 256 || !rx_acquire(e, 20000)) break;
                    unsigned got = rx_take_in(e, 4);
                    rx_release(e);
                    if (!input_margin(e, first + n, &margin) || !got) break;
                }
                if (margin < 0) {
                    missing = -margin < (int64_t)n ? (UInt32)-margin : n;
                    if (!start) { e->inPatched++; e->inPatchedFrames += missing; }
                } else if (!start) {
                    e->inSaved++;
                }
                note_late(e, EV_IN, behind, missing, t > cb ? (uint32_t)((t - cb) / 1000) : 0u, start);
            }
        }
    }
    __sync_synchronize();
    IOAF_NativeInt32ToFloat32((const SInt32 *)sampleBuf + (size_t)first * CH, (Float32 *)destBuf, n * CH);
    if (e && (missing || e->inGap)) patch_gap(e, (const int32_t *)sampleBuf, (Float32 *)destBuf, first, n, missing);
    return kIOReturnSuccess;
}

class com_mbox3pro_Device : public IOAudioDevice {
    OSDeclareDefaultStructors(com_mbox3pro_Device)
public:
    bool initHardware(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(com_mbox3pro_Device, IOAudioDevice)

bool com_mbox3pro_Device::initHardware(IOService *provider)
{
    if (!IOAudioDevice::initHardware(provider)) return false;
    setDeviceName("Mbox 3 Pro");
    setDeviceShortName("Mbox3K");
    setManufacturerName("Mbox3pro-Ventura-intelmac");
    setDeviceTransportType(kIOAudioDeviceTransportTypeFireWire);
    com_mbox3pro_Engine *eng = new com_mbox3pro_Engine;
    if (!eng || !eng->init(NULL)) { if (eng) eng->release(); return false; }
    IOReturn r = activateAudioEngine(eng);
    eng->release();
    return r == kIOReturnSuccess;
}

/* ------------------------------------------------------ DMA start / stop */

static IOFireWireController *find_controller(void)
{
    OSDictionary *match = IOService::serviceMatching("IOFireWireController");
    if (!match) return NULL;
    IOService *svc = IOService::waitForMatchingService(match, 2ULL * 1000 * 1000 * 1000);
    match->release();
    if (!svc) return NULL;
    IOFireWireController *c = OSDynamicCast(IOFireWireController, svc);
    if (!c) { svc->release(); return NULL; }
    return c;
}

static void dma_free(EngineState *e)
{
    if (e->txPort) { e->txPort->stop(); e->txPort->releasePort(); e->txPort->release(); }
    if (e->rxPort) { e->rxPort->stop(); e->rxPort->releasePort(); e->rxPort->release(); }
    if (e->txPool) e->txPool->release();
    if (e->txSet) e->txSet->release();
    if (e->rxSet) e->rxSet->release();
    if (e->rxPool) e->rxPool->release();
    if (e->txMap) e->txMap->release();
    if (e->rxMap) e->rxMap->release();
    if (e->txMD) { e->txMD->complete(); e->txMD->release(); }
    if (e->rxMD) { e->rxMD->complete(); e->rxMD->release(); }
    if (e->ctl) e->ctl->release();
    IOFree(e, sizeof *e);
}

static IOBufferMemoryDescriptor *dma_buffer(size_t bytes)
{
    /* the controller's DMA reaches the low 4 GB only */
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, bytes, 0x00000000FFFFF000ULL);
    if (md && md->prepare() != kIOReturnSuccess) { md->release(); md = NULL; }
    return md;
}

static int dma_start(uint32_t node, uint32_t txChan, uint32_t rxChan, uint32_t syt)
{
    EngineState *e = (EngineState *)IOMalloc(sizeof(EngineState));
    if (!e) return ENOMEM;
    bzero(e, sizeof *e);
    e->node = node; e->txChan = txChan; e->rxChan = rxChan;
    if (gSytCycles) syt = (uint32_t)gSytCycles;
    e->sytLatency = syt;
    e->rxEvery = (unsigned)gRxEvery;
    e->clipAheadMin = INT64_MAX;
    e->inMarginMin = INT64_MAX;
    for (unsigned s = 0, k = 0; s < TX_SLOTS; s++) if (slot_is_data(s)) e->dslot[k++] = (uint16_t)s;
    for (unsigned s = 0; s < TX_SLOTS; s++) { e->txTs[s] = 0xffffffffu; e->txLastCycle[s] = 0xffff; }
    for (unsigned i = 0; i < RX_PACKETS; i++) e->rxTs[i] = 0xffffffffu;

    e->ctl = find_controller();
    if (!e->ctl) { IOLog(LOGP "no FireWire controller\n"); dma_free(e); return ENODEV; }

    /* buffers */
    e->txMD = dma_buffer((size_t)TX_SLOTS * TX_STRIDE);
    e->rxMD = dma_buffer((size_t)RX_PACKETS * RX_STRIDE);
    if (!e->txMD || !e->rxMD) { dma_free(e); return ENOMEM; }
    e->txBuf = (uint8_t *)e->txMD->getBytesNoCopy();
    e->rxBuf = (uint8_t *)e->rxMD->getBytesNoCopy();
    bzero(e->txBuf, (size_t)TX_SLOTS * TX_STRIDE);
    for (size_t i = 0; i < (size_t)RX_PACKETS * RX_STRIDE; i += 4) *(uint32_t *)(e->rxBuf + i) = FILL_PATTERN;
    e->txMap = e->txMD->map();
    e->rxMap = e->rxMD->map();
    if (!e->txMap || !e->rxMap) { dma_free(e); return ENOMEM; }

    /* send program: one packet per slot, a ring; report every 8 slots with time stamps */
    UInt32 ct = 0;
    e->ctl->getCycleTime(ct);
    unsigned base = (((ct >> 12) & 0x1fff) + 1600) % 8000;
    for (unsigned s = 0; s < TX_SLOTS; s++) { tx_header(e, s, 0, (base + s) % 8000); tx_silence(e, s); }
    e->txSet = OSSet::withCapacity(TX_SLOTS);
    e->rxSet = OSSet::withCapacity(RX_PACKETS);
    if (!e->txSet || !e->rxSet) { dma_free(e); return ENOMEM; }
    e->txPool = e->ctl->createDCLPool(TX_SLOTS);
    if (!e->txPool) { IOLog(LOGP "tx: DCL pool\n"); dma_free(e); return EIO; }
    e->txPool->setCurrentTagAndSync(1, 0);
    for (unsigned s = 0; s < TX_SLOTS; s++) {
        IOVirtualRange r = { (IOVirtualAddress)(e->txBuf + (size_t)s * TX_STRIDE), (IOByteCount)(slot_is_data(s) ? TX_DATA_BYTES : TX_NODATA_BYTES) };
        IOFWSendDCL *d = e->txPool->appendSendDCL(e->txSet, 1, &r);
        if (!d) { IOLog(LOGP "tx: send DCL %u\n", s); dma_free(e); return EIO; }
        d->setTimeStampPtr((UInt32 *)&e->txTs[s]);
        d->setFlags(IOFWDCL::kDynamic | IOFWDCL::kUpdateBeforeCallback);
        e->txDcl[s] = d;
    }
    e->txDcl[TX_SLOTS - 1]->setBranch(e->txDcl[0]);
    for (unsigned s = TX_CB_EVERY - 1; s < TX_SLOTS; s += TX_CB_EVERY) {
        CbGroup *g = &e->txGroup[s / TX_CB_EVERY];
        g->e = e; g->first = s + 1 - TX_CB_EVERY;
        e->txDcl[s]->setCallback(tx_callback);
        e->txDcl[s]->setRefcon(g);
    }

    /* receive program: 512 packets, 4 header bytes (the iso header) + payload, report every rxEvery (4, 2 or 1) */
    e->rxPool = e->ctl->createDCLPool(RX_PACKETS);
    if (!e->rxPool) { IOLog(LOGP "rx: DCL pool\n"); dma_free(e); return EIO; }
    for (unsigned i = 0; i < RX_PACKETS; i++) {
        IOVirtualRange r = { (IOVirtualAddress)(e->rxBuf + (size_t)i * RX_STRIDE), (IOByteCount)RX_STRIDE };
        IOFWReceiveDCL *d = e->rxPool->appendReceiveDCL(e->rxSet, 4, 1, &r);
        if (!d) { IOLog(LOGP "rx: receive DCL %u\n", i); dma_free(e); return EIO; }
        d->setTimeStampPtr((UInt32 *)&e->rxTs[i]);
        d->setFlags(IOFWDCL::kDynamic | IOFWDCL::kUpdateBeforeCallback);
        e->rxDcl[i] = d;
    }
    e->rxDcl[RX_PACKETS - 1]->setBranch(e->rxDcl[0]);
    for (unsigned i = e->rxEvery - 1; i < RX_PACKETS; i += e->rxEvery) {
        CbGroup *g = &e->rxGroup[i / e->rxEvery];
        g->e = e; g->first = i + 1 - e->rxEvery;
        e->rxDcl[i]->setCallback(rx_callback);
        e->rxDcl[i]->setRefcon(g);
    }

    /* ports */
    e->txAux.version = 0; e->txAux.u.v0.bufferMemoryMap = e->txMap;
    e->rxAux.version = 0; e->rxAux.u.v0.bufferMemoryMap = e->rxMap;
    e->txInfo.auxInfo = &e->txAux; e->rxInfo.auxInfo = &e->rxAux;

    e->rxPort = e->ctl->createLocalIsochPort(false, e->rxPool->getProgram(), &e->rxInfo, 0, 0, 0);
    e->txPort = e->ctl->createLocalIsochPort(true, e->txPool->getProgram(), &e->txInfo, 0, 0, 0);
    if (!e->rxPort || !e->txPort) { IOLog(LOGP "createLocalIsochPort failed\n"); dma_free(e); return EIO; }
    IOReturn r;
    if ((r = e->rxPort->allocatePort(kFWSpeed400MBit, rxChan)) != kIOReturnSuccess) {
        IOLog(LOGP "rx allocatePort(%u): 0x%08x\n", rxChan, r); dma_free(e); return EIO;
    }
    if ((r = e->txPort->allocatePort(kFWSpeed400MBit, txChan)) != kIOReturnSuccess) {
        IOLog(LOGP "tx allocatePort(%u): 0x%08x\n", txChan, r); dma_free(e); return EIO;
    }
    for (unsigned s = 0; s < TX_SLOTS; s++) e->txTs[s] = 0xffffffffu;
    for (unsigned i = 0; i < RX_PACKETS; i++) e->rxTs[i] = 0xffffffffu;
    if ((r = e->rxPort->start()) != kIOReturnSuccess) { IOLog(LOGP "rx start: 0x%08x\n", r); dma_free(e); return EIO; }
    if ((r = e->txPort->start()) != kIOReturnSuccess) { IOLog(LOGP "tx start: 0x%08x\n", r); dma_free(e); return EIO; }
    gE = e;
    IOLog(LOGP "DMA running at %u Hz: send on channel %u, receive on channel %u, node 0x%04x, SYT +%u cycles\n",
          (unsigned)RATE, txChan, rxChan, node, syt);
    return 0;
}

static void dma_stop(void)
{
    EngineState *e = gE;
    if (!e) return;
    gE = NULL;
    IOLog(LOGP "DMA stopping: %llu slots sent (%llu late), %llu packets received (%llu with audio, %llu counter gaps)\n",
          (unsigned long long)e->txSent, (unsigned long long)e->txLate, (unsigned long long)e->rxPackets,
          (unsigned long long)e->rxData, (unsigned long long)e->rxDbcErr);
    dma_free(e);
}

static int device_create(void)
{
    if (gDevice) return 0;
    IOService *res = IOService::getResourceService();
    com_mbox3pro_Device *d = new com_mbox3pro_Device;
    if (!d || !d->init(NULL)) { if (d) d->release(); return ENOMEM; }
    if (!d->attach(res)) { d->release(); return EIO; }
    if (!d->start(res)) { d->detach(res); d->release(); IOLog(LOGP "audio device did not start\n"); return EIO; }
    d->registerService();
    gDevice = d;
    IOLog(LOGP "audio device \"Mbox 3 Pro\" published\n");
    return 0;
}

static void device_destroy(void)
{
    com_mbox3pro_Device *d = gDevice;
    if (!d) return;
    gDevice = NULL;
    gRunning = 0;
    d->terminate(kIOServiceSynchronous);
    d->release();
    IOLog(LOGP "audio device removed\n");
}

/* ------------------------------------------------------------------ sysctl */

struct m3k_engine_req {               /* written by mbox3d; keep in step with lib/mbox3.c */
    uint32_t version;                 /* 1 */
    uint32_t cmd;                     /* 1 = start, 0 = stop */
    uint32_t tx_chan, rx_chan, node, rate, syt_latency, reserved;
};

SYSCTL_DECL(_debug);
SYSCTL_NODE(_debug, OID_AUTO, mbox3fw, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Mbox3FW kernel engine");

static int sysctl_engine SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2; (void)oidp;
    int state = gE ? 1 : 0;
    if (!req->newptr) return SYSCTL_OUT(req, &state, sizeof state);
    struct m3k_engine_req q;
    if (req->newlen != sizeof q) return EINVAL;
    int err = SYSCTL_IN(req, &q, sizeof q);
    if (err) return err;
    if (q.version != 1) return EINVAL;
    IOLockLock(gLock);
    if (q.cmd == 1) {
        if (!rate_ok(q.rate) || q.tx_chan > 63 || q.rx_chan > 63 || q.syt_latency < 2 || q.syt_latency > 10) err = EINVAL;
        else {
            device_destroy();
            dma_stop();
            set_geometry(q.rate);     /* nothing runs now: the callbacks only run with the DMA */
            gReqRate = q.rate;
            err = dma_start(q.node, q.tx_chan, q.rx_chan, q.syt_latency);
            if (!err) err = device_create();
            if (err) { device_destroy(); dma_stop(); }
        }
    } else {
        device_destroy();
        dma_stop();
        err = 0;
    }
    IOLockUnlock(gLock);
    return err;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, engine, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
            sysctl_engine, "S,m3k_engine_req", "start/stop the engine (mbox3d)");

static int sysctl_rx_frames SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2; (void)oidp;
    EngineState *e = gE;
    uint64_t v = e ? e->rxFrames : 0;
    return SYSCTL_OUT(req, &v, sizeof v);
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, rx_frames, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_rx_frames, "Q", "frames received from the device since the engine started");

static int sysctl_req_rate SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2; (void)oidp;
    int v = (int)gReqRate;
    return SYSCTL_OUT(req, &v, sizeof v);
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, req_rate, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_req_rate, "I", "the sample rate CoreAudio last asked for (0 = none yet)");

static int int_setting(struct sysctl_oid *oidp, struct sysctl_req *req, int *var, int lo, int hi)
{
    int v = *var;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < lo || v > hi) return EINVAL;
    *var = v;                         /* applies when the audio device is next created */
    return 0;
}
static int sysctl_rx_every SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = gRxEvery;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v != 1 && v != 2 && v != 4) return EINVAL;   /* has to divide RX_PACKETS */
    gRxEvery = v;                     /* applies when the engine is next started */
    return 0;
}
static int sysctl_syt SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = gSytCycles;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < 0 || v > 10) return EINVAL;
    gSytCycles = v;                   /* applies when the engine is next started */
    return 0;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, rx_every, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_rx_every, "I", "packets per receive callback: 1, 2 or 4");
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, syt_cycles, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_syt, "I", "SYT presentation offset in bus cycles (0 = the daemon's value)");
static int sysctl_out_offset SYSCTL_HANDLER_ARGS { (void)arg1; (void)arg2; return int_setting(oidp, req, &gOutOffset, 0, 1024); }
static int sysctl_in_offset SYSCTL_HANDLER_ARGS { (void)arg1; (void)arg2; return int_setting(oidp, req, &gInOffset, 0, 1024); }
static int sysctl_out_latency SYSCTL_HANDLER_ARGS { (void)arg1; (void)arg2; return int_setting(oidp, req, &gOutLatency, 0, 2048); }
static int sysctl_in_latency SYSCTL_HANDLER_ARGS { (void)arg1; (void)arg2; return int_setting(oidp, req, &gInLatency, 0, 2048); }
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, out_offset, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_out_offset, "I", "output sample offset, frames");
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, in_offset, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_in_offset, "I", "input sample offset, frames");
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, out_latency, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_out_latency, "I", "reported output latency, frames");
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, in_latency, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_in_latency, "I", "reported input latency, frames");

#define REPORT_BYTES 8192
static int sysctl_report SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2; (void)oidp;
    char *buf = (char *)IOMalloc(REPORT_BYTES);
    if (!buf) return ENOMEM;
    int n = 0;
    IOLockLock(gLock);
    EngineState *e = gE;
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "Mbox3FW %s\n", KEXT_STAGE);
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "settings (frames at 44.1 kHz, the same time at other rates): out offset %d, in offset %d, reported latency out %d / in %d\n",
                  gOutOffset, gInOffset, gOutLatency, gInLatency);
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "rate %u Hz (CoreAudio asked for %u); reported to CoreAudio: round trip = 2 x buffer + %u frames (applies when the audio device is next created)\n",
                  (unsigned)RATE, (unsigned)gReqRate,
                  (unsigned)(at_rate(gOutOffset) + at_rate(gInOffset) + out_latency_now() + in_latency_now()));
    if (!e) {
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "engine: stopped (the daemon starts it with \"engine 1\" in /var/db/mbox3d.conf)\n");
    } else {
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "engine: DMA running, send ch %u, receive ch %u; CoreAudio %s; audio device %s\n",
                      e->txChan, e->rxChan, gRunning ? "running" : "idle", gDevice ? "published" : "missing");
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "send: %llu slots, %llu laps, %llu late; callback gap max %llu us\n",
                      (unsigned long long)e->txSent, (unsigned long long)e->laps, (unsigned long long)e->txLate,
                      (unsigned long long)(e->txCbGapMaxNs / 1000));
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "receive: %llu packets, %llu with audio, %llu frames, %llu counter gaps, %llu re-anchors; callback gap max %llu us\n",
                      (unsigned long long)e->rxPackets, (unsigned long long)e->rxData, (unsigned long long)e->rxFrames,
                      (unsigned long long)e->rxDbcErr, (unsigned long long)e->rxReanchor, (unsigned long long)(e->rxCbGapMaxNs / 1000));
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "CoreAudio: %llu time stamps, %llu clip calls (%llu behind the send position), closest %lld frames ahead; %llu input reads\n",
                      (unsigned long long)e->stamps, (unsigned long long)e->clipCalls, (unsigned long long)e->clipLate,
                      (long long)(e->clipAheadMin == INT64_MAX ? 0 : e->clipAheadMin), (unsigned long long)e->convCalls);
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "input reads: %llu past the received frames, closest %lld frames behind them\n",
                      (unsigned long long)e->inLate, (long long)(e->inMarginMin == INT64_MAX ? 0 : e->inMarginMin));
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "late input reads: %llu saved (taken in just before the read), %llu patched (%llu frames missing, faded out)\n",
                      (unsigned long long)e->inSaved, (unsigned long long)e->inPatched, (unsigned long long)e->inPatchedFrames);
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "margins under 8 / 16 / 32 frames (at 44.1 kHz): output writes %llu / %llu / %llu, input reads %llu / %llu / %llu\n",
                      (unsigned long long)e->clipLow[0], (unsigned long long)e->clipLow[1], (unsigned long long)e->clipLow[2],
                      (unsigned long long)e->inLow[0], (unsigned long long)e->inLow[1], (unsigned long long)e->inLow[2]);
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "receive callback every %u packets, SYT +%u cycles\n", e->rxEvery, (unsigned)e->sytLatency);
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "input place against the arrival cycle: largest difference %lld frames, set again %llu times\n",
                      (long long)e->rxOffMax, (unsigned long long)e->rxRetime);
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "in the first second after a start of CoreAudio (not in the counts above): %llu late writes, %llu late reads\n",
                      (unsigned long long)e->clipStart, (unsigned long long)e->inStart);
        {   /* "  @" + seconds since 1970: mbox3-engine turns it into local time */
            n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "longest callback gaps:\n");
            if (e->txCbGapAt) { uint64_t w = e->txCbGapAt; n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "  @%llu.%03u send %llu us\n", (unsigned long long)(w / 1000000), (unsigned)(w / 1000 % 1000), (unsigned long long)(e->txCbGapMaxNs / 1000)); }
            if (e->rxCbGapAt) { uint64_t w = e->rxCbGapAt; n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "  @%llu.%03u receive %llu us\n", (unsigned long long)(w / 1000000), (unsigned)(w / 1000 % 1000), (unsigned long long)(e->rxCbGapMaxNs / 1000)); }
            const uint32_t total = e->evN, show = total < EVENTS ? total : (uint32_t)EVENTS;
            n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "late reads and writes: %u, the last %u:\n", (unsigned)total, (unsigned)show);
            for (uint32_t k = total - show; k != total; k++) {
                const LateEvent *v = &e->ev[k % EVENTS];
                const uint64_t w = v->wallUs;
                if (!w) continue;     /* being written right now */
                const char *st = v->start ? " (CoreAudio just started)" : "";
                if (v->kind == EV_OUT)
                    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "  @%llu.%03u output write only %d frames ahead%s\n",
                                  (unsigned long long)(w / 1000000), (unsigned)(w / 1000 % 1000), (int)v->frames, st);
                else
                    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "  @%llu.%03u input read %d frames early, %s (%u missing); last receive callback %u us before%s\n",
                                  (unsigned long long)(w / 1000000), (unsigned)(w / 1000 % 1000), (int)-v->frames,
                                  v->missing ? "patched" : "saved", (unsigned)v->missing, (unsigned)v->sinceCbUs, st);
            }
        }
        UInt32 ct = 0;
        e->ctl->getCycleTime(ct);
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "input position minus send position: %lld frames; send position %llu (lap %llu)\n",
                      (long long)((int64_t)e->inPos - (int64_t)current_frame(e)), (unsigned long long)current_frame(e),
                      (unsigned long long)e->lapIndex);
        n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "raw: last send stamp 0x%08x, receive anchor stamp 0x%08x, cycle timer 0x%08x\n",
                      e->lastTxTs, e->lastRxTs, (unsigned)ct);
    }
    IOLockUnlock(gLock);
    if (n >= REPORT_BYTES) n = REPORT_BYTES - 1;
    int err = SYSCTL_OUT(req, buf, (size_t)n + 1);
    IOFree(buf, REPORT_BYTES);
    return err;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, report, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_report, "A", "statistics");

static int sysctl_reset SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    EngineState *e = gE;
    if (v && e) {
        e->txLate = 0; e->rxDbcErr = 0; e->clipLate = 0; e->clipAheadMin = INT64_MAX;
        e->inLate = 0; e->inSaved = 0; e->inPatched = 0; e->inPatchedFrames = 0; e->inMarginMin = INT64_MAX; e->rxOffMax = 0; e->rxRetime = 0;
        e->txCbGapMaxNs = 0; e->rxCbGapMaxNs = 0; e->txCbGapAt = 0; e->rxCbGapAt = 0; e->evN = 0; e->clipStart = 0; e->inStart = 0;
        for (unsigned i = 0; i < 3; i++) { e->clipLow[i] = 0; e->inLow[i] = 0; }
    }
    return 0;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, reset, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_reset, "I", "write 1 to clear the minimums and error counts");

static struct sysctl_oid *const kOids[] = {
    &sysctl__debug_mbox3fw_engine, &sysctl__debug_mbox3fw_rx_frames, &sysctl__debug_mbox3fw_req_rate,
    &sysctl__debug_mbox3fw_out_offset, &sysctl__debug_mbox3fw_in_offset,
    &sysctl__debug_mbox3fw_out_latency, &sysctl__debug_mbox3fw_in_latency,
    &sysctl__debug_mbox3fw_rx_every, &sysctl__debug_mbox3fw_syt_cycles,
    &sysctl__debug_mbox3fw_report, &sysctl__debug_mbox3fw_reset,
};

/* ------------------------------------------------------------- kmod entry */

extern "C" kern_return_t Mbox3FW_start(kmod_info_t *, void *)
{
    gLock = IOLockAlloc();
    gTlLock = IOSimpleLockAlloc();
    if (!gLock || !gTlLock) return KERN_FAILURE;
    sysctl_register_oid(&sysctl__debug_mbox3fw);
    for (unsigned i = 0; i < sizeof kOids / sizeof kOids[0]; i++) sysctl_register_oid(kOids[i]);
    IOLog(LOGP "loaded, %s; idle until mbox3d starts the engine\n", KEXT_STAGE);
    return KERN_SUCCESS;
}

extern "C" kern_return_t Mbox3FW_stop(kmod_info_t *, void *)
{
    IOLockLock(gLock);
    if (gDevice) {                    /* the daemon still runs the engine: refuse, CoreAudio may be using it */
        IOLockUnlock(gLock);
        IOLog(LOGP "not unloading: the engine is running (stop the daemon first)\n");
        return KERN_FAILURE;
    }
    dma_stop();
    IOLockUnlock(gLock);
    for (unsigned i = sizeof kOids / sizeof kOids[0]; i-- > 0;) sysctl_unregister_oid(kOids[i]);
    sysctl_unregister_oid(&sysctl__debug_mbox3fw);
    const UInt32 bytes = MAX_NFRAMES * CH * sizeof(int32_t);
    if (gOutBuf) { IOFreeAligned(gOutBuf, bytes); gOutBuf = NULL; }
    if (gInBuf) { IOFreeAligned(gInBuf, bytes); gInBuf = NULL; }
    IOSimpleLockFree(gTlLock);
    IOLockFree(gLock);
    gLock = NULL;
    IOLog(LOGP "unloaded\n");
    return KERN_SUCCESS;
}
