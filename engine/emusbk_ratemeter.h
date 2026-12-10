// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_ratemeter.h — measure a foreign clock's rate, in ppm off nominal.
//
// Everywhere this project reconciles two clocks it does so through a
// cushion: a ring, a converter queue, a FIFO. The cushion is the INTEGRAL
// of the rate difference, so a loop that watches only the cushion has to
// integrate a second time to recover the rate — which is why those loops
// take minutes to settle and overshoot on the way.
//
// The rate is directly observable. Every one of those sites has a
// monotonic frame counter advancing on a clock we do not own, and QPC to
// time it against. That is the whole measurement, and it is a
// FEED-FORWARD term: it lands right the first time instead of settling,
// leaving the PI loop with only the residual phase to hold.
//
// What feeds the counter differs by site, and that is fine:
//
//   consumer-paced (a device draining a ring)  the frames the device
//                                              DEMANDED — never the
//                                              frames actually handed
//                                              over, which stop
//                                              advancing during an
//                                              underrun, exactly when
//                                              the truth is most needed
//   producer-paced (a host filling a ring)     that ring's write cursor
//
// Header-only, and shared on purpose: this is control-loop input, where
// a sign or scale error does not crash or fail to build — it diverges,
// and on hardware that reads as random dropouts. One implementation, so
// etc/tools/harness can exercise it with no devices attached.
//
// C and C++ both, so the panel (C) and the hub (C++) use the same code.

#ifndef EMUSBK_RATEMETER_H
#define EMUSBK_RATEMETER_H

// ---------------------------------------------------------------------
// WHY A LONG ACCUMULATOR RATHER THAN A PER-TICK AVERAGE.
//
// The frame count is EXACT. The only error is which side of a window
// boundary the last packet fell — about one packet, whatever the window
// length. So precision improves linearly with the window, and smoothing
// per-tick estimates would be strictly worse than accumulating:
//
//     one 750 ms tick   ~1 packet in 36000 frames   ~700 ppm
//     10 s              ~1 packet in 480000          ~50 ppm
//     60 s              ~1 packet in 2.9M            ~8 ppm
//
// Hence: accumulate long, and forget slowly rather than restarting, so a
// crystal that warms up is still tracked.
// ---------------------------------------------------------------------

// Below this the reading is not offered at all. A servo that acts on a
// one-tick estimate is acting on ~700 ppm of boundary noise.
#define EMUSBK_RATEMETER_MIN_S        5.0

// Past this the accumulators are halved — an exponential forget with a
// long constant. Keeps the precision of a long window without pinning
// the answer to a crystal's state five minutes ago.
#define EMUSBK_RATEMETER_WINDOW_S    60.0

// Anything beyond this is not a crystal difference, it is a broken
// measurement or a broken clock. Two free-running crystals are tens of
// ppm apart; a device slaved to an external source can be further, but
// not this far.
#define EMUSBK_RATEMETER_MAX_PPM    500.0

// Report exactly zero inside this band.
//
// This is what protects a BIT-TRANSPARENT path. A consumer that shares
// the clock pacing its producer must read 0 and stay on its exact-copy
// path; handing it a couple of ppm of residual noise would engage a
// resampler for nothing and quietly cost the transparency that path
// exists for.
#define EMUSBK_RATEMETER_DEADBAND_PPM  2.0

// A single sample this far off nominal is not a clock, it is a broken
// observation - a cursor that has not advanced because the producer did
// not run this tick, a counter read either side of a reset. Such a
// sample is REJECTED, never accumulated and never clamped in.
//
// Clamping was the first behaviour here and it was wrong in the way the
// hub already warns about: a wrong constant is worse than no constant.
// A stale cursor implies -1000000 ppm, which clamped to the -500 rail
// and was then averaged in as though it were a measurement - measured
// 2026-08-23 on a mixer member, where it made the feed-forward WORSE
// than none at all (tail spread 378 ppm against 207).
#define EMUSBK_RATEMETER_SANE_PPM  50000.0    // 5%

// An interval longer than this means the sampler itself was descheduled,
// so the pairing of count to interval is not trustworthy. Drop it: a
// dropped sample costs precision, a wrong one costs correctness.
#define EMUSBK_RATEMETER_MAX_DT_S     5.0

typedef struct EmusbkRateMeter {
    double frames;      // accumulated frames the foreign clock moved
    double secs;        // accumulated seconds they took
    double ppm;         // last reading, valid only when `valid`
    int    valid;       // 0 until MIN_S has accumulated
} EmusbkRateMeter;

static __inline void EmusbkRateMeterReset(EmusbkRateMeter* m)
{
    if (!m) return;
    m->frames = 0.0;
    m->secs   = 0.0;
    m->ppm    = 0.0;
    m->valid  = 0;
}

// Add one observation: `frames` moved over `dt_s` seconds, against a
// nominal rate of `nominal_hz`. Ignores implausible input rather than
// letting it into the accumulator.
static __inline void EmusbkRateMeterFeed(EmusbkRateMeter* m,
                                         double frames,
                                         double dt_s,
                                         double nominal_hz)
{
    double measured, ppm;

    if (!m) return;
    if (dt_s <= 0.0 || dt_s > EMUSBK_RATEMETER_MAX_DT_S) return;
    if (frames <= 0.0 || nominal_hz <= 0.0) return;

    // Sanity-check THIS observation before it joins the accumulator.
    // Once averaged in, a bad sample cannot be taken back out.
    measured = frames / dt_s;
    ppm = (measured / nominal_hz - 1.0) * 1e6;
    if (ppm > EMUSBK_RATEMETER_SANE_PPM || ppm < -EMUSBK_RATEMETER_SANE_PPM) {
        return;
    }

    m->frames += frames;
    m->secs   += dt_s;

    if (m->secs > EMUSBK_RATEMETER_WINDOW_S) {
        m->frames *= 0.5;
        m->secs   *= 0.5;
    }
    if (m->secs < EMUSBK_RATEMETER_MIN_S) return;

    measured = m->frames / m->secs;
    ppm = (measured / nominal_hz - 1.0) * 1e6;

    if (ppm >  EMUSBK_RATEMETER_MAX_PPM) ppm =  EMUSBK_RATEMETER_MAX_PPM;
    if (ppm < -EMUSBK_RATEMETER_MAX_PPM) ppm = -EMUSBK_RATEMETER_MAX_PPM;
    if (ppm <  EMUSBK_RATEMETER_DEADBAND_PPM &&
        ppm > -EMUSBK_RATEMETER_DEADBAND_PPM) ppm = 0.0;

    m->ppm   = ppm;
    m->valid = 1;
}

// The measured offset in ppm, or 0 with a 0 return while still warming
// up. Callers must treat "not valid" as "apply no feed-forward", never
// as "the offset is zero" — those differ, and acting on the second while
// meaning the first is how a servo ends up on its rail.
static __inline int EmusbkRateMeterPpm(const EmusbkRateMeter* m, double* ppm)
{
    if (!m || !m->valid) {
        if (ppm) *ppm = 0.0;
        return 0;
    }
    if (ppm) *ppm = m->ppm;
    return 1;
}

// The same reading as a converter RATIO (1.0 = nominal), which is what a
// resampler-actuated servo wants. Returns 1.0 while warming up, i.e. the
// identity — safe by construction, since it converts nothing.
static __inline double EmusbkRateMeterRatio(const EmusbkRateMeter* m)
{
    double ppm = 0.0;
    if (!EmusbkRateMeterPpm(m, &ppm)) return 1.0;
    return 1.0 + ppm / 1e6;
}

// ---------------------------------------------------------------------
// PAIR THE COUNT WITH ITS OWN CLOCK.
//
// Every feeder of this meter used to count frames on the packet thread
// and read QPC on the servo tick, and the noise that gave was not the
// window's boundary effect above - it was the mismatch: a count taken
// at the last packet against a time taken up to a packet later, a
// fresh error of up to a whole packet on EVERY tick (750 ms ticks,
// 1 ms packets: 1300 ppm per sample, 15-20 ppm after the 60 s window).
// The bridge's trim was that noise - +-15 ppm handed to the driver's
// clock seventy times a minute - and the hub's meter read -43..+168,
// which is why feed-forward was rejected there (measured 2026-08-23).
//
// The cure is to take the clock where the count is taken: the packet
// thread stamps {cumulative frames, QPC} under a sequence word, the
// servo reads the pair and feeds the meter with deltas of both. What is
// left is the USB completion jitter, tens of microseconds, which the
// window averages to well under a ppm.
// ---------------------------------------------------------------------
typedef struct EmusbkRateStamp {
    volatile LONG seq;      // odd while a stamp is in progress
    LONGLONG      frames;   // cumulative frames the foreign clock asked for
    LONGLONG      qpc;      // QPC when the last of them were counted
} EmusbkRateStamp;

// Packet thread: count `frames` and clock them, together.
static __inline void EmusbkRateStampAdd(EmusbkRateStamp* s, LONG frames)
{
    LARGE_INTEGER q;
    if (!s) return;
    QueryPerformanceCounter(&q);
    InterlockedIncrement(&s->seq);
    s->frames += frames;
    s->qpc     = q.QuadPart;
    InterlockedIncrement(&s->seq);
}

// Servo tick: read a consistent pair, feed the meter with the deltas
// since the last pair this caller saw (kept in *last_frames/*last_qpc,
// zero-initialised by the caller), advance them. The first call only
// records. A pair caught mid-stamp is retried; a persistent tear (which
// cannot happen, but) feeds nothing rather than something wrong.
static __inline void EmusbkRateMeterFeedStamp(EmusbkRateMeter* m,
                                              const EmusbkRateStamp* s,
                                              LONGLONG* last_frames,
                                              LONGLONG* last_qpc,
                                              double nominal_hz)
{
    LONGLONG frames = 0, qpc = 0;
    int i, ok = 0;
    if (!m || !s || !last_frames || !last_qpc) return;
    for (i = 0; i < 4 && !ok; i++) {
        const LONG s1 = s->seq;
        if (s1 & 1) continue;
        frames = s->frames;
        qpc    = s->qpc;
        ok = (s->seq == s1);
    }
    if (!ok || qpc == 0) return;
    if (*last_qpc != 0 && qpc > *last_qpc) {
        LARGE_INTEGER fq;
        QueryPerformanceFrequency(&fq);
        if (fq.QuadPart > 0) {
            EmusbkRateMeterFeed(m, (double)(frames - *last_frames),
                                (double)(qpc - *last_qpc) / (double)fq.QuadPart,
                                nominal_hz);
        }
    }
    *last_frames = frames;
    *last_qpc    = qpc;
}

#endif // EMUSBK_RATEMETER_H
