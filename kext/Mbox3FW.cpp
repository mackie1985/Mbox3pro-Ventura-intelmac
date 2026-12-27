/* SPDX-FileCopyrightText: 2026 Mackie
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Mbox3FW: experimental kernel side of the Mbox 3 Pro driver (branch exp/kext).
 *
 * Stage 1: a measurement only. While the daemon streams as usual, the kext listens to the device's isochronous
 * stream (device -> host) next to the daemon with Apple's multi-isoch receive listener, and records how regularly
 * and how soon after the packet was on the bus the kernel sees each packet. It does not send anything, does not
 * touch the device's registers and does not change the audio path. Compare with the daemon's IO thread, which
 * wakes on the 1 ms send reports (longest pause about 1.8 ms in v0.4.1).
 *
 * It has no IOKitPersonalities, so it never attaches to anything by itself and is never loaded at boot.
 * Control from a terminal (root):
 *   sysctl -w debug.mbox3fw.latency=4    interrupt latency asked of the listener, in bus cycles of 125 us (1-64)
 *   sysctl -w debug.mbox3fw.bitrate=100  expected stream bit rate, Mbit/s (sizes the listener's buffers)
 *   sysctl -w debug.mbox3fw.return_cycles=64  how long a packet may be kept, bus cycles (sizes the buffers too)
 *   sysctl -w debug.mbox3fw.listen=N     start listening on iso channel N (the daemon logs "device TX stream on iso channel N")
 *   sysctl -w debug.mbox3fw.listen=-1    stop
 *   sysctl -w debug.mbox3fw.reset=1      clear the statistics
 *   sysctl debug.mbox3fw.report          the statistics as text
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/firewire/IOFireWireBus.h>
#include <IOKit/firewire/IOFireWireMultiIsochReceive.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"
#include <IOKit/firewire/IOFireWireController.h>
#pragma clang diagnostic pop
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>
#include <sys/errno.h>

#define LOGP "Mbox3FW: "

/* ------------------------------------------------------------------ state */

static IOLock *gLock;                          /* serialises start/stop from sysctl and unload */
static IOFireWireController *gCtl;             /* retained while listening */
static IOFireWireMultiIsochReceiveListener *gListener;
static int gChannel = -1;
static int gLatencyCycles = 4;
static int gBitrateMbit = 100;                 /* expected stream bit rate handed to the listener (sizes its buffers) */
static int gReturnCycles = 64;                 /* how long we may keep a packet, bus cycles (also sizes its buffers) */
static FWMultiIsochReceiveListenerParams gParams;

/* statistics: written in the packet callback (serialised by the FireWire work loop), read by sysctl */
#define NHIST 8
static const uint32_t kHistEdgeUs[NHIST - 1] = { 125, 250, 500, 1000, 2000, 4000, 8000 };
static volatile uint64_t gPackets, gBytes, gEmpty, gStartNs, gLastNs;
static volatile uint64_t gGapMaxNs, gHist[NHIST];
static volatile uint64_t gDelaySumUs, gDelayN, gDelayMaxUs, gDelayHist[NHIST];
static volatile uint32_t gLastRxTime, gLastCycleTime, gLastSize;
static volatile uint32_t gResetReq;
static volatile uint64_t gOutages, gOutageNs, gOutageMaxNs;   /* gaps of 8 ms or more between packets: the stream did not reach us */
static volatile uint32_t gAfterOutage;                       /* the first packet after an outage: kept out of the delay figures */

static uint64_t now_ns(void)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static unsigned hist_bin(uint64_t us)
{
    unsigned i = 0;
    while (i < NHIST - 1 && us >= kHistEdgeUs[i]) i++;
    return i;
}

static void clear_stats(void)
{
    gPackets = gBytes = gEmpty = 0;
    gStartNs = gLastNs = 0;
    gGapMaxNs = 0;
    gDelaySumUs = gDelayN = gDelayMaxUs = 0;
    for (unsigned i = 0; i < NHIST; i++) { gHist[i] = 0; gDelayHist[i] = 0; }
    gLastRxTime = gLastCycleTime = gLastSize = 0;
    gOutages = gOutageNs = gOutageMaxNs = 0;
    gAfterOutage = 0;
}

/* Cycle count within 8 s (3 bits of seconds, 13 bits of cycles = 64000 cycles of 125 us) from a 32-bit bus cycle time
 * (7 bits seconds, 13 bits cycles, 12 bits offset) or a 16-bit OHCI time stamp (3 bits seconds, 13 bits cycles). */
static uint32_t cyc8_from_cycletime(uint32_t ct) { return ((ct >> 25) & 7) * 8000 + ((ct >> 12) & 0x1fff); }
static uint32_t cyc8_from_stamp(uint32_t ts)
{
    if (ts > 0xffff) return cyc8_from_cycletime(ts);
    return ((ts >> 13) & 7) * 8000 + (ts & 0x1fff);
}

/* ----------------------------------------------------------- packet callback */

static IOReturn rx_packet(void *refcon, IOFireWireMultiIsochReceivePacket *pkt)
{
    (void)refcon;
    if (gResetReq) { gResetReq = 0; clear_stats(); }
    uint64_t t = now_ns();
    UInt32 ct = 0;
    UInt64 up = 0;
    if (gCtl) gCtl->getCycleTimeAndUpTime(ct, up);
    uint32_t rxt = pkt->packetReceiveTime();
    uint32_t size = pkt->isochPayloadSize();

    if (gLastNs) {
        uint64_t gap = t - gLastNs;
        if (gap > gGapMaxNs) gGapMaxNs = gap;
        gHist[hist_bin(gap / 1000)]++;
        if (gap >= 8000000ULL) {
            gOutages++;
            gOutageNs += gap;
            if (gap > gOutageMaxNs) gOutageMaxNs = gap;
            gAfterOutage = 1;
        }
    } else {
        gStartNs = t;
    }
    gLastNs = t;
    gPackets++;
    gBytes += size;
    if (size <= 8) gEmpty++;           /* CIP header only: a NO-DATA packet */

    /* how many bus cycles ago the packet was received (mod 8 s) */
    if (ct && !gAfterOutage) {
        uint32_t a = cyc8_from_cycletime(ct), b = cyc8_from_stamp(rxt);
        uint32_t d = (a + 64000 - b) % 64000;
        if (d < 8000) {                /* ignore nonsense (wrong stamp format) */
            uint64_t us = (uint64_t)d * 125;
            gDelaySumUs += us;
            gDelayN++;
            if (us > gDelayMaxUs) gDelayMaxUs = us;
            gDelayHist[hist_bin(us)]++;
        }
    }
    gAfterOutage = 0;
    gLastRxTime = rxt;
    gLastCycleTime = ct;
    gLastSize = size;

    pkt->clientDone();                 /* we keep nothing; hand the packet back */
    return kIOReturnSuccess;
}

/* --------------------------------------------------------- start and stop */

static IOFireWireController *find_controller(void)
{
    OSDictionary *match = IOService::serviceMatching("IOFireWireController");
    if (!match) return NULL;
    IOService *svc = IOService::waitForMatchingService(match, 2ULL * 1000 * 1000 * 1000);
    match->release();
    if (!svc) return NULL;
    IOFireWireController *c = OSDynamicCast(IOFireWireController, svc);
    if (!c) { svc->release(); return NULL; }
    return c;                           /* retained by waitForMatchingService */
}

static void stop_listening_locked(void)
{
    if (gListener) {
        gListener->Deactivate();
        gListener->release();
        gListener = NULL;
        IOLog(LOGP "stopped listening on channel %d (%llu packets)\n", gChannel, (unsigned long long)gPackets);
    }
    if (gCtl) { gCtl->release(); gCtl = NULL; }
    gChannel = -1;
}

static int start_listening_locked(int chan)
{
    stop_listening_locked();
    IOFireWireController *ctl = find_controller();
    if (!ctl) { IOLog(LOGP "no FireWire controller\n"); return ENODEV; }
    clear_stats();
    gParams.maxLatencyInFireWireCycles = (UInt32)gLatencyCycles;
    /* The stream is about 8000 packets/s x 304 bytes = 19.5 Mbit/s at 44.1 kHz. 0.5.0d1 asked for 20 Mbit/s and a
     * return latency of 4 cycles and lost the stream for about 2.8 s at a time (buffers too small, presumably). */
    gParams.expectedStreamBitRate = (UInt32)gBitrateMbit * 1000 * 1000;
    gParams.clientPacketReturnLatencyInFireWireCycles = (UInt32)gReturnCycles;
    IOFireWireMultiIsochReceiveListener *l = ctl->createMultiIsochReceiveListener((UInt32)chan, rx_packet, NULL, &gParams);
    if (!l) {
        IOLog(LOGP "createMultiIsochReceiveListener(%d) failed\n", chan);
        ctl->release();
        return EIO;
    }
    gCtl = ctl;                          /* set before Activate: the callback reads it */
    IOReturn r = l->Activate();
    if (r != kIOReturnSuccess) {
        IOLog(LOGP "Activate on channel %d failed: 0x%08x\n", chan, r);
        l->release();
        gCtl = NULL;
        ctl->release();
        return EIO;
    }
    gListener = l;
    gChannel = chan;
    IOLog(LOGP "listening on channel %d, latency %d cycles, %d Mbit/s, return %d cycles\n", chan, gLatencyCycles, gBitrateMbit, gReturnCycles);
    return 0;
}

/* ------------------------------------------------------------------ sysctl */

SYSCTL_DECL(_debug);
SYSCTL_NODE(_debug, OID_AUTO, mbox3fw, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Mbox3FW kernel test");

static int sysctl_listen SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = gChannel;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < -1 || v > 63) return EINVAL;
    IOLockLock(gLock);
    if (v < 0) { stop_listening_locked(); err = 0; }
    else err = start_listening_locked(v);
    IOLockUnlock(gLock);
    return err;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, listen, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
            sysctl_listen, "I", "iso channel to listen on, -1 = off");

static int sysctl_latency SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = gLatencyCycles;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < 1 || v > 64) return EINVAL;
    gLatencyCycles = v;                /* used by the next listen */
    return 0;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, latency, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
            sysctl_latency, "I", "listener interrupt latency in bus cycles (applies at the next listen)");

static int sysctl_bitrate SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = gBitrateMbit;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < 1 || v > 400) return EINVAL;
    gBitrateMbit = v;
    return 0;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, bitrate, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
            sysctl_bitrate, "I", "expected stream bit rate in Mbit/s (applies at the next listen)");

static int sysctl_return SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = gReturnCycles;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v < 1 || v > 8000) return EINVAL;
    gReturnCycles = v;
    return 0;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, return_cycles, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
            sysctl_return, "I", "packet return latency in bus cycles (applies at the next listen)");

static int sysctl_reset SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2;
    int v = 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v) { if (gListener) gResetReq = 1; else clear_stats(); }
    return 0;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, reset, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
            sysctl_reset, "I", "write 1 to clear the statistics");

#define REPORT_BYTES 2048
static int sysctl_report SYSCTL_HANDLER_ARGS
{
    (void)arg1; (void)arg2; (void)oidp;
    char *buf = (char *)IOMalloc(REPORT_BYTES);
    if (!buf) return ENOMEM;
    int n = 0;
    uint64_t pk = gPackets, dn = gDelayN;
    uint64_t secs = (gLastNs > gStartNs) ? (gLastNs - gStartNs) / 1000000000ULL : 0;
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "channel %d, latency %d cycles, %d Mbit/s, return %d cycles: %llu packets in %llu s (%llu no-data, %llu expected), %llu bytes\n",
                  gChannel, gLatencyCycles, gBitrateMbit, gReturnCycles, (unsigned long long)pk, (unsigned long long)secs,
                  (unsigned long long)gEmpty, (unsigned long long)((gLastNs > gStartNs) ? (gLastNs - gStartNs) / 125000ULL + 1 : 0),
                  (unsigned long long)gBytes);
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "outages (no packet for 8 ms or more): %llu, %llu ms in all, longest %llu ms\n",
                  (unsigned long long)gOutages, (unsigned long long)(gOutageNs / 1000000ULL), (unsigned long long)(gOutageMaxNs / 1000000ULL));
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "gap between packet callbacks: max %llu us; <125us %llu, <250 %llu, <500 %llu, <1ms %llu, <2ms %llu, <4ms %llu, <8ms %llu, >=8ms %llu\n",
                  (unsigned long long)(gGapMaxNs / 1000),
                  (unsigned long long)gHist[0], (unsigned long long)gHist[1], (unsigned long long)gHist[2],
                  (unsigned long long)gHist[3], (unsigned long long)gHist[4], (unsigned long long)gHist[5],
                  (unsigned long long)gHist[6], (unsigned long long)gHist[7]);
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "time from the bus to the callback: avg %llu us, max %llu us (%llu samples); <125us %llu, <250 %llu, <500 %llu, <1ms %llu, <2ms %llu, <4ms %llu, <8ms %llu, >=8ms %llu\n",
                  (unsigned long long)(dn ? gDelaySumUs / dn : 0), (unsigned long long)gDelayMaxUs, (unsigned long long)dn,
                  (unsigned long long)gDelayHist[0], (unsigned long long)gDelayHist[1], (unsigned long long)gDelayHist[2],
                  (unsigned long long)gDelayHist[3], (unsigned long long)gDelayHist[4], (unsigned long long)gDelayHist[5],
                  (unsigned long long)gDelayHist[6], (unsigned long long)gDelayHist[7]);
    n += snprintf(buf + n, (size_t)(REPORT_BYTES - n), "last: receive time 0x%08x, cycle time 0x%08x, payload %u bytes\n",
                  gLastRxTime, gLastCycleTime, gLastSize);
    if (n >= REPORT_BYTES) n = REPORT_BYTES - 1;
    int err = SYSCTL_OUT(req, buf, (size_t)n + 1);
    IOFree(buf, REPORT_BYTES);
    return err;
}
SYSCTL_PROC(_debug_mbox3fw, OID_AUTO, report, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
            sysctl_report, "A", "statistics");

static struct sysctl_oid *const kOids[] = {
    &sysctl__debug_mbox3fw_listen, &sysctl__debug_mbox3fw_latency,
    &sysctl__debug_mbox3fw_bitrate, &sysctl__debug_mbox3fw_return_cycles,
    &sysctl__debug_mbox3fw_reset, &sysctl__debug_mbox3fw_report,
};

/* ------------------------------------------------------------- kmod entry */

extern "C" kern_return_t Mbox3FW_start(kmod_info_t *, void *)
{
    gLock = IOLockAlloc();
    if (!gLock) return KERN_FAILURE;
    sysctl_register_oid(&sysctl__debug_mbox3fw);
    for (unsigned i = 0; i < sizeof kOids / sizeof kOids[0]; i++) sysctl_register_oid(kOids[i]);
    IOLog(LOGP "loaded (stage 1: receive timing test 0.5.0d2, idle until debug.mbox3fw.listen is set)\n");
    return KERN_SUCCESS;
}

extern "C" kern_return_t Mbox3FW_stop(kmod_info_t *, void *)
{
    IOLockLock(gLock);
    stop_listening_locked();
    IOLockUnlock(gLock);
    for (unsigned i = sizeof kOids / sizeof kOids[0]; i-- > 0;) sysctl_unregister_oid(kOids[i]);
    sysctl_unregister_oid(&sysctl__debug_mbox3fw);
    IOLockFree(gLock);
    gLock = NULL;
    IOLog(LOGP "unloaded\n");
    return KERN_SUCCESS;
}
