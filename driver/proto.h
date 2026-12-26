/* SPDX-FileCopyrightText: 2026 Mackie
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Shared-memory protocol between mbox3d (the daemon that owns the FireWire
 * device) and the Audio Server plug-in running inside coreaudiod.
 *
 * The plug-in connects to the mach service M3_SERVICE with XPC, sends any
 * dictionary, and gets back a reply holding the shared memory region
 * ("shm", an xpc_shmem object). Everything after that is plain memory.
 *
 * Time base: CoreAudio sample time == capture frame index. The daemon counts
 * the frames it has received from the device since the stream started (cap_w)
 * and publishes base_ns, the (smoothed) mach_absolute_time-based nanosecond
 * time at which frame 0 was captured, so
 *     sample time T happens at base_ns + T * 1e9 / rate (rate = cur_rate).
 * The plug-in hands CoreAudio exactly that as its zero timestamp.
 *
 * Capture:  frame T is at cap[T & mask]; valid while T < cap_w and
 *           T >= cap_w - ring_frames.
 * Playback: the plug-in writes frame T at play[T & mask]. The daemon takes
 *           frames in order starting at index 0 (play_pos = next one) as the
 *           device clock advances, then zeroes them, so stale audio is never
 *           replayed. Frames the plug-in writes after the daemon has taken
 *           them are lost. In direct mode (the default since v0.3.0-beta.3)
 *           the daemon's IO thread takes each frame when it fills the send
 *           slot for it, about the send look-ahead before it goes out; in the
 *           older ring mode ("direct 0" in mbox3d.conf) a pump thread keeps
 *           M3_PREFILL_FRAMES of silence queued in front. out_latency says
 *           how far after T a frame written at sample time T is audible.
 */
#ifndef MBOX3_PROTO_H
#define MBOX3_PROTO_H
#include <math.h>

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#define M3_SERVICE "com.mbox3pro.driver.daemon"
#define M3_MAGIC 0x4d334452u            /* 'M3DR' */
#define M3_VERSION 14u

#define M3_CHANNELS 8
#define M3_SAMPLE_RATE 44100            /* the default rate; 48000, 88200 and 96000 are the others (cur_rate / req_rate) */
#define M3_RATE_OK(r) ((r) == 44100u || (r) == 48000u || (r) == 88200u || (r) == 96000u)
#define M3_RATE_MULT(r) ((r) > 48000u ? 2u : 1u)   /* frame-count constants below are for 44.1 / 48 kHz; at 88.2 / 96 kHz they double (same time) */
#define M3_RING_FRAMES 32768u           /* power of two */
#define M3_HEADER_SIZE 4096u

/* Output pipeline defaults (v0.2.0, low latency; verified on hardware at 44.1 kHz, see DESIGN section 32).
 * The older conservative values were prefill 768, queue 512, send look-ahead 224 slots:
 * scripts/tune.sh 768 512 224 brings them back (the reported latency below is then too small by about 1250 frames). */
#define M3_PREFILL_FRAMES 384u          /* silence queued ahead of the audio */
#define M3_QUEUE_FRAMES 320u            /* what the pump keeps queued in the library; the daemon takes frame T when the device
                                           clock is at T + (prefill - queue), the time CoreAudio has to deliver it */
#define M3_TX_AHEAD_SLOTS 64u           /* send look-ahead in slots of 125 us (5.5 frames each) */
#define M3_OUT_LATENCY_FOR(rate) (M3_PREFILL_FRAMES * M3_RATE_MULT(rate) + (rate) * 384u / 44100u)  /* 768 at 44100; the look-ahead part is 64 x 5.5 + about 32 frames of converters */
#define M3_OUT_LATENCY M3_OUT_LATENCY_FOR(44100u)
#define M3_OUT_LATENCY_DIRECT_FOR(rate) ((rate) * 384u / 44100u)  /* direct mode: no prefill, the look-ahead and the converters only */
#define M3_IN_LATENCY_FOR(rate) (128u * M3_RATE_MULT(rate))
#define M3_IN_LATENCY 128u
/* Safety offsets (v0.2.0): output 192, input 192 (were 1024 / 512). An input safety of 96 gave noise on recording. */
#define M3_OUT_SAFETY_FOR(rate) (192u * M3_RATE_MULT(rate))
#define M3_OUT_SAFETY 192u             /* CoreAudio may not write closer than this to "now" */
#define M3_IN_SAFETY_FOR(rate) (192u * M3_RATE_MULT(rate))
#define M3_IN_SAFETY 192u
#define M3_OUT_SLACK 128u              /* extra lead of the output write cursor over what CoreAudio needs, frames at 44.1 / 48 kHz (tune.sh, 4th argument) */
#define M3_NOM_LEAD_FOR(rate) (1024 * (int)M3_RATE_MULT(rate))
#define M3_NOM_LEAD 1024               /* where the plug-in puts its write cursor relative to the daemon's read position when it has lost it */
#define M3_MAX_LEAD 16384              /* a lead beyond this is not a lead (half the ring) */
#define M3_JUMP_TOLERANCE_FOR(rate) (2048 * (int)M3_RATE_MULT(rate))
#define M3_JUMP_TOLERANCE 2048          /* CoreAudio's cycle start wobbles by up to a few ms; the plug-in
                                           keeps writing/reading contiguously. Beyond this it resyncs. */

enum { M3_STATE_NO_DEVICE = 0, M3_STATE_STARTING = 1, M3_STATE_STREAMING = 2 };

typedef struct {
    uint32_t magic, version;
    uint32_t channels, ring_frames, sample_rate, header_size;
    _Atomic uint32_t heartbeat;         /* incremented by the daemon every loop */
    _Atomic uint32_t state;             /* M3_STATE_* */
    _Atomic uint32_t seed;              /* changes whenever the timeline restarts */
    uint32_t reserved0;
    _Atomic uint64_t cap_w;             /* frames captured since the stream started */
    _Atomic uint64_t play_pos;          /* next playback frame index the daemon takes */
    _Atomic uint64_t base_ns;           /* ns (mach_absolute_time base) of capture frame 0 */
    _Atomic uint32_t underruns, overruns, dbc_errors, late_slots;
    _Atomic uint32_t clock_locked;
    /* fitted timeline: capture frame T happens at anchor_ns + (T - anchor_frame) * nsf.
     * Seqlock: tl_seq is odd while the daemon writes. nsf is a double stored as bits. */
    _Atomic uint32_t max_pump_gap_us;   /* longest time between two passes of the daemon's pump loop */
    _Atomic uint32_t max_gap_us;        /* longest pause of the library's IO thread since streaming started */
    _Atomic uint32_t tl_seq;
    _Atomic uint32_t tl_valid;
    _Atomic uint64_t tl_anchor_frame;
    _Atomic uint64_t tl_anchor_ns;
    _Atomic uint64_t tl_nsf_bits;
    /* written by the plug-in; the watcher resets the minimums */
    _Atomic uint32_t io_cycles;           /* output cycles seen */
    _Atomic uint32_t late_write_frames;   /* output frames dropped: the daemon had already taken them */
    _Atomic int32_t write_margin_min;     /* min of (first frame written - play_pos), frames */
    _Atomic uint32_t late_read_frames;    /* input frames requested before they were captured */
    _Atomic int32_t read_margin_min;      /* min of (cap_w - end of the requested input), frames */
    _Atomic uint32_t io_jumps;            /* output cycles that began more than M3_JUMP_TOLERANCE from where the last one ended */
    _Atomic int32_t io_jump_max;          /* the largest such jump, frames (signed) */
    _Atomic uint32_t io_wobble;           /* output cycles that began a few frames off (absorbed) */
    _Atomic int32_t io_wobble_max;        /* the largest of those, frames */
    _Atomic uint32_t in_jumps;            /* the same for input cycles */
    _Atomic uint64_t io_wobble_abs_sum;   /* sum of |cycle start - cursor| over all output cycles, frames */
    _Atomic uint32_t io_wobble_gt128;     /* output cycles off by more than 128 frames */
    /* sample rate switching */
    _Atomic uint32_t req_rate;            /* written by the plug-in: the rate CoreAudio wants (44100, 48000, 88200 or 96000) */
    _Atomic uint32_t plug_out_peak;       /* plug-in: peak |sample| (24 bit) CoreAudio handed over for output; the watcher resets it */
    _Atomic uint32_t ahead_write_frames;  /* output frames dropped: written more than a ring ahead of the daemon */
    _Atomic uint32_t io_frames_last, io_frames_max;   /* frames per output cycle, last and largest */
    _Atomic uint32_t play_peak;           /* daemon: peak |sample| (24 bit) of the playback audio handed to the device in the last 250 ms */
    _Atomic uint32_t cur_rate;            /* written by the daemon: the rate the running session streams at, 0 = none */
    /* plug-in: wall-clock time between two output cycles (what CoreAudio's IO thread really does) */
    _Atomic uint32_t io_drift_fixes;      /* times the write cursor was moved to follow CoreAudio's time (dropped cycles) */
    _Atomic int64_t io_drift_frames;      /* the sum of those moves, frames (positive = CoreAudio's time ran ahead of the cursor) */
    _Atomic uint32_t wake_gap_max_us;     /* the largest gap since the watcher last reset it */
    _Atomic uint32_t wake_over5, wake_over10, wake_over20;   /* gaps longer than 5, 10, 20 ms (a 128 frame cycle is 2.9 ms) */
    _Atomic uint32_t out_lead_extra;      /* written by the daemon: the write slack, plus (prefill - queue) in ring mode, frames for the running rate. The plug-in puts its output cursor
                                             frames-per-cycle + output safety offset + this ahead of play_pos whenever it (re)places the cursor */
    _Atomic uint32_t out_latency;         /* written by the daemon: the output latency the plug-in reports for the running mode and rate, 0 = not known */
    _Atomic uint32_t io_busy_max_us;      /* plug-in: the longest one IO call (read or write) took, us; the watcher resets it */
    _Atomic uint32_t io_busy_over1ms;     /* plug-in: IO calls that took longer than 1 ms */
    _Atomic uint32_t plug_wired;          /* plug-in: 1 = its mapping of the shared memory is locked in RAM, 2 = touched only (mlock refused) */
    /* click hunt: breaks in a smooth signal on channel 1 (see m3_brk_feed), where they were seen */
    _Atomic uint32_t brk_from_ca;         /* plug-in: in the audio CoreAudio handed over, across its cycles */
    _Atomic uint32_t brk_written;         /* plug-in: in what the plug-in wrote, at its own cycle joins */
    _Atomic uint32_t brk_from_ca_at_join; /* plug-in: of brk_from_ca, how many fell on the first frame of a CoreAudio cycle */
    _Atomic uint32_t brk_from_ca_small;   /* plug-in: small breaks (a frame dropped or repeated) in CoreAudio's audio */
    _Atomic uint32_t brk_written_small;   /* plug-in: small breaks in what the plug-in wrote (whole blocks, stretched ones too) */
    /* CoreAudio's own output time, cycle to cycle: mOutputTime should start where the last cycle ended */
    _Atomic uint32_t ca_gap_cycles;       /* plug-in: output cycles that did not start where the last one ended */
    _Atomic int32_t ca_gap_max;           /* plug-in: the largest such step, frames (signed); the watcher resets it */
    _Atomic uint32_t ca_counter_skips;    /* plug-in: output cycles whose IO cycle counter was not the last one + 1 */
    /* plug-in: what CoreAudio's cycle looked like at a break found on the first frame of a cycle (the last 8) */
    _Atomic uint32_t brk_rec_n;
    struct m3_brk_rec {
        int32_t out_step;                 /* mOutputTime minus where the last cycle ended, frames x 1000 */
        int32_t cur_lead;                 /* mOutputTime minus mCurrentTime, frames */
        uint32_t frames, nominal;         /* this cycle's frames and CoreAudio's nominal buffer size */
        uint32_t gap_us;                  /* wall time since the last output cycle */
        uint32_t counter_step;            /* IO cycle counter minus the last one */
        double dev_tpf, main_tpf;         /* CoreAudio's device and main host ticks per frame for this cycle */
        double rate_scalar;               /* mOutputTime.mRateScalar */
        int64_t zts_sample_ago;           /* mOutputTime minus the sample time of the last zero timestamp the plug-in gave */
        int32_t hal_err_prev, hal_err_now;  /* CoreAudio's current sample time minus our timeline's at its host time, frames x 1000,
                                               on the cycle before and on this one */
        uint32_t cur_flags;               /* mCurrentTime.mFlags */
    } brk_rec[8];
    /* plug-in: CoreAudio's current sample time minus our timeline's at the same host time, frames x 1000, every output cycle */
    _Atomic int32_t hal_err_min, hal_err_max, hal_err_last;
    /* written by the daemon from mbox3d.conf (v0.3.0-beta.3-fix8): how the plug-in makes CoreAudio's zero timestamps */
    _Atomic uint32_t zts_period;          /* frames between zero timestamps (power of two, 1024..65536), 0 = the plug-in's default */
    _Atomic uint32_t zts_mode;            /* 0: our timeline at the device's measured rate, 1: our timeline at the nominal rate,
                                             2: the host clock at the nominal rate from the start of IO (no daemon timeline) */
    _Atomic uint32_t zts_period_used;     /* plug-in: the period CoreAudio has */
    /* written by the daemon from mbox3d.conf (v0.3.0-beta.3-fix9): what the plug-in tells CoreAudio about the clock */
    _Atomic uint32_t clock_algo;          /* 0 = simple IIR (default), 1 = raw, 2 = 12-point moving average */
    _Atomic uint32_t clock_unstable;      /* 0 = report the clock as stable (default), 1 = as not stable */
} m3_shm_header;

/* A click detector for the 440 Hz test tone: a sine of frequency w obeys x[n] = 2 cos(w) x[n-1] - x[n-2] exactly, so the
 * residual is only rounding noise; a dropped or repeated frame (even one) makes it a few percent of the level, a gap or a
 * jump makes it as big as the level. Feed samples (full scale 1.0); returns 0, 1 (a small break, 1..25 % of the level)
 * or 2 (a big one). Anything but the tone (music, other frequencies) counts all the time, so read it only with the tone. */
typedef struct { float x1, x2; float peak; float c; unsigned have, quiet; } m3_brk;
static inline void m3_brk_tone(m3_brk *b, unsigned rate) { b->c = 2.0f * (float)cos(2.0 * 3.14159265358979 * 440.0 / (double)rate); }
static inline int m3_brk_feed(m3_brk *b, float x)
{
    float a = x < 0 ? -x : x;
    int hit = 0;
    if (b->have >= 2) {
        float r = x - b->c * b->x1 + b->x2;
        if (r < 0) r = -r;
        if (b->quiet) b->quiet--;
        else if (b->peak > 0.01f && r > 0.01f * b->peak) { hit = r > 0.25f * b->peak ? 2 : 1; b->quiet = 64; }
    } else b->have++;
    b->peak = a > b->peak ? a : b->peak * 0.99998f;
    b->x2 = b->x1; b->x1 = x;
    return hit;
}

/* header, then cap[ring][channels], then play[ring][channels] (int32, 24 bit in the low bits) */
#define M3_RING_BYTES ((size_t)M3_RING_FRAMES * M3_CHANNELS * sizeof(int32_t))
#define M3_SHM_SIZE ((size_t)M3_HEADER_SIZE + 2 * M3_RING_BYTES)

static inline int32_t *m3_cap_ring(m3_shm_header *h)
{
    return (int32_t *)((char *)h + M3_HEADER_SIZE);
}
static inline int32_t *m3_play_ring(m3_shm_header *h)
{
    return (int32_t *)((char *)h + M3_HEADER_SIZE + M3_RING_BYTES);
}

#endif
