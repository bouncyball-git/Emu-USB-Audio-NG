// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_resampler_var.cpp — variable-ratio SRC backend for the
// multi-destination drift servo (EMUSBK_SRC_R8BRAIN_VAR).
//
// WHY THIS IS NOT r8brain
// -----------------------
// r8brain's CDSPResampler fixes its ratio at construction, so it cannot
// serve a servo that nudges the ratio continuously. Reusing r8brain's
// internal CDSPFracDelayFilterBank was investigated and rejected — see
// docs/multidest-plan.md for the full reasoning. In short, in OUR build:
//
//   * R8B_FASTTIMING is 0, so CDSPFracInterpolator advances position by
//     an ABSOLUTE formula (InCounter + InPosShift) * ssr / dsr, not by
//     FracStep. Retuning the rates in an absolute formulation
//     retroactively rescales past time — a position jump, i.e. a click.
//   * R8B_SIMD_ISH is defined unconditionally on x86-64, so the
//     coefficient table is shuffled and its layout no longer matches
//     the documented per-tap order.
//
// Both depend on vendored internals, and the failure mode of getting
// them wrong is wrong audio rather than a build break. CDSPResampler24
// remains in use, untouched, for the mixer's fixed-ratio conversions
// (emusbk_resampler.cpp).
//
// WHAT THIS IS
// ------------
// The multi-destination job is NOT general resampling: bus and device
// share a nominal rate and differ only by crystal drift, clamped to
// +/-200 ppm. So the ratio never leaves [0.9998, 1.0002], there is no
// band reduction to filter, and what is needed is a fractional delay
// whose phase creeps slowly.
//
//   * Kaiser-windowed-sinc fractional-delay bank, (D+1) x L taps.
//   * Two convolutions and a linear blend between adjacent fractional
//     filters. Blend error falls as (1/D)^2; at D = 4096 the 20 kHz
//     worst case is around -160 dB, well under the noise floor.
//   * INCREMENTAL position accumulator (pos_frac += step). This is the
//     load-bearing choice: `step` may change between any two blocks
//     with no rebase and no discontinuity, which is precisely what the
//     servo needs and precisely what r8brain's absolute formulation
//     cannot give.
//
// Not thread-safe per instance; one instance per cadence thread, as
// with the fixed-ratio backend.

#include "emusbk_resampler.h"
#include "emusbk_resampler_ring.h"

#include <vector>
#include <math.h>
#include <stddef.h>
#include <string.h>

namespace {

// ---- filter bank design parameters ---------------------------------
// L and Atten trade CPU and memory against passband flatness. Kaiser
// transition width goes as (A - 8) / (2.285 * L), so reaching 20 kHz
// flat is cheap at 48 kHz (20 kHz = 0.833 of Nyquist) and expensive at
// 44.1 kHz (0.907 of Nyquist). These defaults are a starting point to
// be MEASURED, not trusted: see ResamplerVarMeasure().
const int    kTaps      = 128;      // L, must be even
const int    kFracs     = 4096;     // D, fractional positions
const double kAtten     = 140.0;    // dB, Kaiser stopband target
const double kCutoff    = 0.91;     // fraction of Nyquist held flat

const int    kMaxPushFrames = 4096;
// History the generator keeps behind the read position before it
// compacts. Larger means rarer compactions; the reserve at open covers
// this plus one push so the history never reallocates after open.
const size_t kHistKeepTaps  = 4;

// Ratio window. The servo never needs more, and clamping means a bad
// clock measurement cannot become audible pitch error.
// Widened from 200 ppm: the drift servo needs headroom to correct an
// excursion promptly instead of crawling at its rail for a minute.
// 1000 ppm is 0.1% — still deep in the near-unity regime this
// fractional-delay design assumes, and 1.7 cents at the extreme.
const double kMaxPpm = 1000.0;

double Bessel_I0(double x) {
    // Series expansion; converges quickly for the beta range we use.
    double sum = 1.0, term = 1.0;
    const double hx = x * 0.5;
    for (int k = 1; k < 64; k++) {
        term *= (hx / (double)k);
        const double t2 = term * term;
        sum += t2;
        if (t2 < sum * 1e-18) break;
    }
    return sum;
}

double KaiserBeta(double atten_db) {
    if (atten_db > 50.0) return 0.1102 * (atten_db - 8.7);
    if (atten_db >= 21.0)
        return 0.5842 * pow(atten_db - 21.0, 0.4) + 0.07886 * (atten_db - 21.0);
    return 0.0;
}

double Sinc(double x) {
    if (x > -1e-12 && x < 1e-12) return 1.0;
    const double px = 3.14159265358979323846 * x;
    return sin(px) / px;
}

// The bank is identical for every instance with the same parameters and
// is read-only once built, so one shared copy serves all destinations.
// Built on first use; the hub creates converters from its own threads,
// so guard construction.
struct FracBank {
    std::vector<double> t;      // (kFracs + 1) * kTaps
    bool ok;
    FracBank() : ok(false) { build(); }

    void build() {
        const double beta   = KaiserBeta(kAtten);
        const double i0beta = Bessel_I0(beta);
        const double half   = (double)kTaps * 0.5;
        t.resize((size_t)(kFracs + 1) * (size_t)kTaps);

        for (int d = 0; d <= kFracs; d++) {
            const double frac   = (double)d / (double)kFracs;
            // Evaluation point sits `frac` past tap (kTaps/2 - 1).
            const double center = frac + half - 1.0;
            double* const h = &t[(size_t)d * (size_t)kTaps];
            double sum = 0.0;
            for (int i = 0; i < kTaps; i++) {
                const double x = (double)i - center;   // offset from eval point
                double wa = x / half;                  // Kaiser argument, [-1, 1]
                if (wa < -1.0) wa = -1.0;
                if (wa >  1.0) wa =  1.0;
                const double w = Bessel_I0(beta * sqrt(1.0 - wa * wa)) / i0beta;
                const double v = kCutoff * Sinc(kCutoff * x) * w;
                h[i] = v;
                sum += v;
            }
            // Normalise DC gain to exactly 1. Without this the bank has
            // a frac-dependent gain ripple, which would modulate level
            // as the servo walks the phase — a slow flutter, and far
            // harder to spot than a click.
            if (sum != 0.0) {
                const double g = 1.0 / sum;
                for (int i = 0; i < kTaps; i++) h[i] *= g;
            }
        }
        ok = true;
    }
};

FracBank& Bank() {
    static FracBank b;      // C++11 guarantees thread-safe init
    return b;
}

}  // namespace

// --------------------------------------------------------------------
struct EmusbkResamplerVar {
    double step;            // input samples advanced per output sample
    double step_nominal;    // step at open, for the +/-200 ppm clamp
    double pos_frac;        // fractional part of the read position
    size_t pos_int;         // integer read position, relative to hist_base

    std::vector<double> hist[2];   // input history, per channel; reserved at open
    size_t              hist_head; // consumed prefix, compacted periodically

    EmusbkStereoRing    queue;     // interleaved stereo output, fixed at open
};

namespace {

// Produce as many output frames as the available history allows.
void VarGenerate(EmusbkResamplerVar* v) {
    const int    L    = kTaps;
    const int    D    = kFracs;
    const double* const bank = Bank().t.data();
    const size_t half_back = (size_t)(L / 2 - 1);

    for (;;) {
        // Window spans [pos_int - (L/2 - 1), pos_int - (L/2 - 1) + L).
        if (v->pos_int < half_back) break;
        const size_t base = v->pos_int - half_back;
        if (base + (size_t)L > v->hist[0].size()) break;

        const double fd  = v->pos_frac * (double)D;
        int          d0  = (int)fd;
        double       mu  = fd - (double)d0;
        if (d0 < 0)  { d0 = 0;     mu = 0.0; }
        if (d0 >= D) { d0 = D - 1; mu = 1.0; }

        const double* const f0 = bank + (size_t)d0 * (size_t)L;
        const double* const f1 = f0 + L;

        double out[2];
        for (int c = 0; c < 2; c++) {
            const double* const x = &v->hist[c][base];
            double s0 = 0.0, s1 = 0.0;
            for (int i = 0; i < L; i++) {
                const double xi = x[i];
                s0 += f0[i] * xi;
                s1 += f1[i] * xi;
            }
            out[c] = s0 + mu * (s1 - s0);
        }

        // A stalled consumer loses the oldest output to the ring's
        // overwrite; generation continues so the history keeps draining.
        v->queue.push(out[0], out[1]);

        // Advance. `step` may have been changed since the last block;
        // because the accumulator is incremental this needs no rebase.
        v->pos_frac += v->step;
        const double adv_f = floor(v->pos_frac);
        v->pos_frac -= adv_f;
        v->pos_int  += (size_t)adv_f;
    }

    // Drop history that can never be read again. Keep the whole active
    // window plus one tap of slack. The erase is a memmove within the
    // reserved capacity, never a reallocation.
    if (v->pos_int > half_back) {
        const size_t drop = v->pos_int - half_back;
        if (drop > (size_t)kTaps * kHistKeepTaps) {
            for (int c = 0; c < 2; c++)
                v->hist[c].erase(v->hist[c].begin(),
                                 v->hist[c].begin() + (ptrdiff_t)drop);
            v->pos_int -= drop;
        }
    }
}

}  // namespace

// --------------------------------------------------------------------
extern "C" EmusbkResamplerVar* ResamplerVarOpen(double src_rate, double dst_rate) {
    if (src_rate <= 0.0 || dst_rate <= 0.0) return nullptr;
    const double step = src_rate / dst_rate;
    // Near-unity only. A general conversion must use the fixed backend.
    if (step < 1.0 - kMaxPpm * 1e-6 || step > 1.0 + kMaxPpm * 1e-6) return nullptr;
    if (!Bank().ok) return nullptr;

    EmusbkResamplerVar* v = new (std::nothrow) EmusbkResamplerVar();
    if (!v) return nullptr;
    v->step         = step;
    v->step_nominal = step;
    v->pos_frac     = 0.0;
    v->pos_int      = (size_t)(kTaps / 2 - 1);   // start with a full window
    v->hist_head    = 0;
    try {
        // Prime with zeros so the first output is a true filtered value
        // rather than a partial window. Reserve what the history can
        // grow to between compactions (kept taps + one full push + the
        // window) so the push path never reallocates.
        for (int c = 0; c < 2; c++) {
            v->hist[c].reserve((size_t)kTaps * (kHistKeepTaps + 2) + (size_t)kMaxPushFrames);
            v->hist[c].assign((size_t)kTaps, 0.0);
        }
    } catch (...) {
        delete v;
        return nullptr;
    }
    if (!v->queue.init(EmusbkRingFramesForRate(dst_rate))) {
        delete v;
        return nullptr;
    }
    return v;
}

extern "C" int ResamplerVarSetStep(EmusbkResamplerVar* v, double dst_over_src) {
    if (!v || dst_over_src <= 0.0) return -1;
    const double step = 1.0 / dst_over_src;
    const double lo = v->step_nominal * (1.0 - kMaxPpm * 1e-6);
    const double hi = v->step_nominal * (1.0 + kMaxPpm * 1e-6);
    if (step < lo || step > hi) return -1;
    v->step = step;         // takes effect on the next generated sample
    return 0;
}

// Back to the state ResamplerVarOpen left it in: ratio nominal, read
// position at a whole sample, history zeros, nothing queued. For a
// converter coming back into use after a stretch it was bypassed
// (a hardware-synced aggregate member losing sync): what it still held
// is audio from before the bypass, and must not be played now. Within
// the capacity reserved at open, so nothing allocates.
extern "C" void ResamplerVarReset(EmusbkResamplerVar* v) {
    if (!v) return;
    v->step     = v->step_nominal;
    v->pos_frac = 0.0;
    v->pos_int  = (size_t)(kTaps / 2 - 1);
    v->hist_head = 0;
    for (int c = 0; c < 2; c++) v->hist[c].assign((size_t)kTaps, 0.0);
    v->queue.rd    = 0;
    v->queue.count = 0;
}

extern "C" void ResamplerVarPushInt32Stereo(EmusbkResamplerVar* v,
                                            const LONG* interleaved, int frames) {
    if (!v || !interleaved || frames <= 0) return;
    // The history resize stays inside the capacity reserved at open and
    // the output ring is fixed, so this path does not allocate. The
    // try remains as the contract the caller relies on: nothing may
    // escape onto a TIME_CRITICAL thread.
    try {
        while (frames > 0) {
            const int n = frames < kMaxPushFrames ? frames : kMaxPushFrames;
            for (int c = 0; c < 2; c++) {
                const size_t b = v->hist[c].size();
                v->hist[c].resize(b + (size_t)n);
                for (int f = 0; f < n; f++)
                    v->hist[c][b + (size_t)f] = (double)interleaved[f * 2 + c];
            }
            VarGenerate(v);
            interleaved += (size_t)n * 2;
            frames      -= n;
        }
    } catch (...) {
    }
}

extern "C" int ResamplerVarQueuedFrames(EmusbkResamplerVar* v) {
    if (!v) return 0;
    return (int)v->queue.queued();
}

extern "C" int ResamplerVarPopStereo(EmusbkResamplerVar* v, double* out, int frames) {
    if (!v || !out || frames <= 0) return 0;
    return v->queue.pop(out, frames);
}

extern "C" void ResamplerVarClose(EmusbkResamplerVar* v) {
    delete v;
}
