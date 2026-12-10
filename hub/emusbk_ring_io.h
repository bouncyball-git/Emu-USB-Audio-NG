// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_ring_io.h - the one reader and the one writer for the
// EmuVirtualSharedState ring.
//
// Every ring consumer - the hub's mix members and destinations (the hub
// service), the virtual endpoint's bridge source and the aggregate's
// capture pairs (the ASIO DLL) - runs the same steps: read the head, measure the
// backlog, clamp a runaway back to the cushion, gate on the starve
// hysteresis, copy what may be taken with silence for the rest, and
// advance. The 2026-09-04 audit found that block written out seven
// times, each copy a little different from the last; this is the one
// that stays. The producers (data first, cursor after, behind a full
// fence) and the owner publish follow the same rule.
//
// Everything here is inline and allocation-free: all of it runs on the
// audio path.

#ifndef EMUSBK_RING_IO_H
#define EMUSBK_RING_IO_H

#include "../engine/emusbk_os.h"
#include "../engine/emusbk_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------
// Consumer
// ---------------------------------------------------------------------

// Backlog between the cursor and the head, with the runaway clamp. A
// consumer more than two cushions behind has been lapped, restarted or
// stalled for a long time; it is snapped back to one cushion and the
// frames it can never play are written off. Returns the backlog after
// the clamp; *dropped receives what was discarded, 0 when nothing was.
// Unsigned throughout, so the cursors may wrap.
static __inline unsigned long EmuRingBacklog(unsigned long w,
                                             unsigned long* rpos,
                                             unsigned long cushion,
                                             unsigned long* dropped) {
    unsigned long avail = w - *rpos;
    *dropped = 0;
    if (avail > 2ul * cushion) {
        *dropped = avail - cushion;
        *rpos    = w - cushion;
        avail    = cushion;
    }
    return avail;
}

// Starve hysteresis. Under a period of backlog the consumer starves and
// contributes silence; once starved it STAYS silent until the backlog
// has rebuilt to `resume` (normally the cushion), because resuming at
// one bare period re-enters a skip/take limit cycle at producer-burst
// boundaries (measured: ~50% loss with a 512-frame producer feeding a
// 256-frame consumer).
//
// Returns 1 when a full period may be taken, 0 for silence, and -1 for
// silence on the 0->1 EDGE of a starve - the one moment a caller should
// count, since counting every silent period reports one dropout as
// hundreds.
static __inline int EmuRingGate(int* starved, unsigned long avail,
                                unsigned long frames, unsigned long resume) {
    if (avail < frames) {
        if (*starved) return 0;
        *starved = 1;
        return -1;
    }
    if (*starved && avail < resume) return 0;
    *starved = 0;
    return 1;
}

// One period of interleaved stereo: `have` frames from the ring at the
// cursor, silence for the rest of `frames`, and the cursor advanced by
// what was taken. Pass have == frames for a plain chunked read.
static __inline void EmuRingTakeI32(const EmuVirtualSharedState* v,
                                    unsigned long* rpos, LONG* out,
                                    long frames, long have) {
    long f;
    for (f = 0; f < frames; f++) {
        if (f < have) {
            const unsigned long slot =
                (*rpos + (unsigned long)f) & (EMU_VRING_FRAMES - 1);
            out[(size_t)f * 2]     = v->ring[slot * EMU_VRING_CHANNELS];
            out[(size_t)f * 2 + 1] = v->ring[slot * EMU_VRING_CHANNELS + 1];
        } else {
            out[(size_t)f * 2] = out[(size_t)f * 2 + 1] = 0;
        }
    }
    if (have > 0) *rpos += (unsigned long)have;
}

// The same into doubles, for a consumer that mixes.
static __inline void EmuRingTakeF64(const EmuVirtualSharedState* v,
                                    unsigned long* rpos, double* out,
                                    long frames, long have) {
    long f;
    for (f = 0; f < frames; f++) {
        if (f < have) {
            const unsigned long slot =
                (*rpos + (unsigned long)f) & (EMU_VRING_FRAMES - 1);
            out[(size_t)f * 2]     = (double)v->ring[slot * EMU_VRING_CHANNELS];
            out[(size_t)f * 2 + 1] = (double)v->ring[slot * EMU_VRING_CHANNELS + 1];
        } else {
            out[(size_t)f * 2] = out[(size_t)f * 2 + 1] = 0.0;
        }
    }
    if (have > 0) *rpos += (unsigned long)have;
}

// One CHANNEL of a period, deinterleaved into an ASIO buffer: `have`
// frames from the ring, silence for the rest. Does not advance - the
// caller advances once after every channel is out. A missing ring or a
// channel the ring does not carry is silence.
static __inline void EmuRingTakeChannelI32(const EmuVirtualSharedState* v,
                                           unsigned long rpos, int ch,
                                           LONG* out, long frames, long have) {
    long f;
    if (!v || ch < 0 || ch >= EMU_VRING_CHANNELS) have = 0;
    for (f = 0; f < frames; f++) {
        if (f < have) {
            const unsigned long slot =
                (rpos + (unsigned long)f) & (EMU_VRING_FRAMES - 1);
            out[f] = v->ring[slot * EMU_VRING_CHANNELS + ch];
        } else {
            out[f] = 0;
        }
    }
}

// ---------------------------------------------------------------------
// Producer
// ---------------------------------------------------------------------

// Publish the cursor AFTER the frame data is in place. InterlockedExchange
// is a full fence, so a consumer that sees the new head sees the
// samples; a consumer that reads it early sees a complete period or
// nothing. Every producer commits through this, including the ones that
// fill the slots themselves because their samples need converting.
// ...with the commit stamp (emusbk_contract.h): the QPC instant these
// frames belong to - a paced producer passes the IDEAL time of the
// period, a host-driven one passes now - and the frame count. The
// sequence word goes odd first and even last, so a reader that catches
// the middle knows to look again; the cursor's exchange is the fence
// that publishes the samples.
static __inline void EmuRingCommitAt(EmuVirtualSharedState* v,
                                     unsigned long w, unsigned long n,
                                     LONGLONG qpc) {
    InterlockedIncrement(&v->ring_wseq);
    v->ring_wperiod = (LONG)n;
    v->ring_wqpc    = qpc;
    InterlockedExchange(&v->ring_wpos, (LONG)(w + n));
    InterlockedIncrement(&v->ring_wseq);
}

static __inline void EmuRingCommit(EmuVirtualSharedState* v,
                                   unsigned long w, unsigned long n) {
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    EmuRingCommitAt(v, w, n, q.QuadPart);
}

// Consumer: the head together with its stamp. Retries while a commit is
// in progress or landed between the reads (a handful of nanoseconds
// against commits milliseconds apart, so the loop all but never turns
// twice). Gives up with *qpc = 0 after a few tries, which a caller
// treats as "no phase this fill" - never as a phase of zero.
static __inline unsigned long EmuRingReadHead(const EmuVirtualSharedState* v,
                                              LONGLONG* qpc,
                                              unsigned long* period) {
    int i;
    for (i = 0; i < 4; i++) {
        const LONG s1 = v->ring_wseq;
        if (s1 & 1) continue;
        {
            const unsigned long w   = (unsigned long)v->ring_wpos;
            const LONGLONG      q   = v->ring_wqpc;
            const LONG          per = v->ring_wperiod;
            const LONG          s2  = v->ring_wseq;
            if (s1 == s2) {
                *qpc    = q;
                *period = per > 0 ? (unsigned long)per : 0ul;
                return w;
            }
        }
    }
    *qpc    = 0;
    *period = 0;
    return (unsigned long)v->ring_wpos;
}

// Frames the producer has made since the head it last committed, from the
// commit stamp: `now - stamp` at the producer's rate, held to TWO periods
// as the servo's phase is (EmusbkServoBacklogCont): a paced producer stamps
// its period's ideal instant and commits after its host has rendered, so a
// reading taken during that render is legitimately more than one period
// past the last stamp; beyond two the producer is stalled. 0 when the
// stamp or the period is unknown.
//
// What a PLACEMENT adds to its cursor so that it lands the same TIME behind
// the producer whatever instant inside the producer's period it ran. The
// head moves in whole commits, so a cursor placed `cushion` frames behind
// it in frames alone sits anywhere from `cushion` to `cushion + period`
// behind in time - a different latency every start (measured on an
// aggregate, 2026-10-22). `now` and `freq` are passed in so that placing
// several cursors together uses one clock reading for all of them.
static __inline unsigned long EmuRingPhaseFrames(LONGLONG now, LONGLONG freq,
                                                 LONGLONG stamp,
                                                 unsigned long period,
                                                 int rate_hz) {
    double ef;
    if (!stamp || !period || rate_hz <= 0 || freq <= 0 || now <= stamp) return 0;
    ef = (double)(now - stamp) * (double)rate_hz / (double)freq;
    if (ef > 2.0 * (double)period) ef = 2.0 * (double)period;
    return (unsigned long)(ef + 0.5);
}

// n interleaved stereo frames at the head, then the commit, stamped `qpc`
// (a copy carrying its SOURCE's stamp forward) or now when `qpc` is 0.
static __inline void EmuRingWriteI32At(EmuVirtualSharedState* v,
                                       const LONG* in, unsigned long n,
                                       LONGLONG qpc) {
    const unsigned long w = (unsigned long)v->ring_wpos;
    unsigned long f;
    for (f = 0; f < n; f++) {
        const unsigned long slot = (w + f) & (EMU_VRING_FRAMES - 1);
        LONG* dst = &v->ring[slot * EMU_VRING_CHANNELS];
        dst[0] = in[f * 2];
        dst[1] = in[f * 2 + 1];
    }
    if (qpc) EmuRingCommitAt(v, w, n, qpc);
    else     EmuRingCommit(v, w, n);
}

static __inline void EmuRingWriteI32(EmuVirtualSharedState* v,
                                     const LONG* in, unsigned long n) {
    EmuRingWriteI32At(v, in, n, 0);
}

// n frames from planar ASIO buffers, one plane per ring channel; a NULL
// plane is silence. Then the commit, stamped `qpc` - a paced producer's
// IDEAL instant for the period - or now when `qpc` is 0.
static __inline void EmuRingWritePlanarI32At(EmuVirtualSharedState* v,
                                             const LONG* const* planes,
                                             unsigned long n, LONGLONG qpc) {
    const unsigned long w = (unsigned long)v->ring_wpos;
    unsigned long f;
    for (f = 0; f < n; f++) {
        const unsigned long slot = (w + f) & (EMU_VRING_FRAMES - 1);
        LONG* dst = &v->ring[slot * EMU_VRING_CHANNELS];
        int ch;
        for (ch = 0; ch < EMU_VRING_CHANNELS; ch++) {
            dst[ch] = planes[ch] ? planes[ch][f] : 0;
        }
    }
    if (qpc) EmuRingCommitAt(v, w, n, qpc);
    else     EmuRingCommit(v, w, n);
}

static __inline void EmuRingWritePlanarI32(EmuVirtualSharedState* v,
                                           const LONG* const* planes,
                                           unsigned long n) {
    EmuRingWritePlanarI32At(v, planes, n, 0);
}

// ---------------------------------------------------------------------
// Owner publish
// ---------------------------------------------------------------------

// A producer announces itself: the rate and granularity consumers size
// their cushion from, then the pid, then `streaming` last so a reader
// that sees the flag sees the parameters.
static __inline void EmuRingPublishOwner(EmuVirtualSharedState* v,
                                         LONG rate, LONG buffer_frames) {
    InterlockedExchange(&v->sample_rate,   rate);
    InterlockedExchange(&v->buffer_frames, buffer_frames);
    InterlockedExchange(&v->owner_pid,     (LONG)EmuProcessId());
    InterlockedExchange(&v->streaming,     1);
}

// ...and withdraws. The pid is cleared only while it is still ours: a
// producer that took over after we died must not lose its claim to our
// late teardown. sample_rate stays as LAST KNOWN - routed destinations
// still want the source's rate between sessions.
static __inline void EmuRingReleaseOwner(EmuVirtualSharedState* v) {
    InterlockedExchange(&v->streaming, 0);
    if (v->owner_pid == (LONG)EmuProcessId()) {
        InterlockedExchange(&v->owner_pid, 0);
    }
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_RING_IO_H
