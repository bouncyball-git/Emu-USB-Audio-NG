// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// srctest.cpp — ground-truth test for the variable-ratio SRC backend
// (EMUSBK_SRC_R8BRAIN_VAR, asio/emusbk_resampler_var.cpp).
//
// A resampler that compiles and produces plausible-looking audio can
// still be measuring — and mangling — the wrong thing. This feeds it
// signals whose exact output is known analytically and measures the
// residual, so "it sounds fine" is never the evidence.
//
//   srctest [--json]
//
// Tests, each with a pass threshold and a non-zero exit on failure:
//
//   1. Purity across the audio band. Feed a sine at f, run at a ratio
//      offset of P ppm, fit a sine at the exactly-predicted output
//      frequency f*step, and measure everything left over. That
//      residual is the sum of ALL defects: passband ripple, fractional
//      -delay error, bank-blend error, gain ripple. One number, no
//      hiding place.
//   2. Rate accuracy. Output frame count must match the ratio to within
//      a frame or two, or the servo is being lied to.
//   3. Ratio-change continuity. Retune mid-stream and look for a
//      sample-to-sample jump larger than the signal's own slew rate
//      allows. This is the click the incremental accumulator exists to
//      prevent, so it is the thing most worth proving.
//   4. Clamp enforcement. Out-of-window ratios must be REFUSED, not
//      silently accepted, or a bad clock measurement becomes pitch error.
//   6. Drift servo, closed loop, with the TRUE device rate fed forward.
//   7. The same loop with each feed-forward SOURCE the code can
//      actually have. Test 6 hands the servo the exact answer, which no
//      production call site gets: the hub passes a hardcoded 1.0 because
//      its old source (the USB feedback endpoint) measured dead. This
//      one runs ff=1.0 (what ships), ff=rate-meter (what is proposed)
//      and ff=perfect (test 6's optimism) side by side, so the cost of
//      each is a number rather than an argument.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <vector>

#include "../../../hub/emusbk_resampler.h"
#include "../../../hub/emusbk_servo.h"
#include "../../../engine/emusbk_ratemeter.h"

#define TWO_PI 6.28318530717958647692

static bool g_json = false;
static bool g_diag = false;
static int  g_failures = 0;

static void Report(const char* test, const char* metric, double value,
                   const char* units, bool ok, const char* detail) {
    if (!ok) g_failures++;
    if (g_json) {
        printf("{\"type\":\"srctest\",\"test\":\"%s\",\"metric\":\"%s\","
               "\"value\":%.3f,\"units\":\"%s\",\"ok\":%s,\"detail\":\"%s\"}\n",
               test, metric, value, units, ok ? "true" : "false", detail);
    } else {
        printf("  %-28s %-14s %10.3f %-5s  %s%s%s\n", test, metric, value, units,
               ok ? "OK" : "FAIL", detail[0] ? "  " : "", detail);
    }
    fflush(stdout);
}

// Least-squares fit of a*cos(wt) + b*sin(wt) + c, returning the residual
// -to-signal ratio in dB. Everything the fit cannot explain is a defect.
//
// DC MUST be a fitted basis function, not something subtracted first.
// A sine observed over a non-integer number of cycles has a non-zero
// windowed mean; subtracting that mean injects a constant the 2-term
// basis cannot represent, so it lands wholly in the residual as
// n*dc^2 — about -85 dB here, worst at low frequency because the mean
// scales as A/(n*w). That artefact was briefly mistaken for converter
// distortion. Fitting DC instead removes a genuine offset (filter
// asymmetry) without inventing one.
static double FitResidualDb(const double* y, long n, double w) {
    double Scc = 0, Sss = 0, Scs = 0, Sc = 0, Ss = 0;
    double Syc = 0, Sys = 0, Sy = 0;
    for (long i = 0; i < n; i++) {
        const double t = (double)i, c = cos(w * t), s = sin(w * t);
        Scc += c * c; Sss += s * s; Scs += c * s; Sc += c; Ss += s;
        Syc += y[i] * c; Sys += y[i] * s; Sy += y[i];
    }
    // 3x3 symmetric solve by Gaussian elimination with partial pivoting.
    double m[3][4] = {
        { Scc, Scs, Sc, Syc },
        { Scs, Sss, Ss, Sys },
        { Sc,  Ss,  (double)n, Sy }
    };
    for (int col = 0; col < 3; col++) {
        int piv = col;
        for (int r = col + 1; r < 3; r++)
            if (fabs(m[r][col]) > fabs(m[piv][col])) piv = r;
        if (fabs(m[piv][col]) < 1e-300) return 993.0;
        if (piv != col) for (int k = 0; k < 4; k++) {
            const double tmp = m[col][k]; m[col][k] = m[piv][k]; m[piv][k] = tmp;
        }
        for (int r = 0; r < 3; r++) {
            if (r == col) continue;
            const double f = m[r][col] / m[col][col];
            for (int k = col; k < 4; k++) m[r][k] -= f * m[col][k];
        }
    }
    const double a = m[0][3] / m[0][0];
    const double b = m[1][3] / m[1][1];
    const double c0 = m[2][3] / m[2][2];

    double e_res = 0.0, e_sig = 0.0;
    for (long i = 0; i < n; i++) {
        const double t = (double)i;
        const double r = y[i] - (a * cos(w * t) + b * sin(w * t) + c0);
        e_res += r * r;
        e_sig += y[i] * y[i];
    }
    if (e_sig <= 0.0) return 995.0;
    return 10.0 * log10(e_res / e_sig);
}

// Run a sine through the converter at the given ppm offset, return the
// residual-to-signal ratio in dB (more negative = cleaner).
static double MeasurePurity(double fs, double freq_hz, double ppm,
                            long* out_frames) {
    const double step = 1.0 + ppm * 1e-6;          // input samples per output
    // dst_over_src is the inverse of step; open at nominal 1:1 then retune,
    // which is exactly how the servo will drive it.
    EmusbkResampler* rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, fs, fs);
    if (!rs) return 999.0;
    if (ppm != 0.0 && ResamplerSetRatio(rs, 1.0 / step) != 0) {
        ResamplerClose(rs);
        return 998.0;
    }

    const long kBlock = 1024;
    const long kBlocks = 200;                       // ~204800 frames
    std::vector<LONG>   in((size_t)kBlock * 2);
    std::vector<double> out;
    out.reserve((size_t)kBlock * (size_t)kBlocks * 2);

    const double w_in = TWO_PI * freq_hz / fs;
    double phase = 0.0;
    std::vector<double> pop((size_t)kBlock * 4);

    for (long b = 0; b < kBlocks; b++) {
        for (long f = 0; f < kBlock; f++) {
            const double s = sin(phase) * 0.5;
            const LONG v = (LONG)(s * 2147483647.0);
            in[(size_t)f * 2] = v;
            in[(size_t)f * 2 + 1] = v;
            phase += w_in;
            if (phase > TWO_PI) phase -= TWO_PI;
        }
        ResamplerPushInt32Stereo(rs, in.data(), (int)kBlock);
        for (;;) {
            const int n = ResamplerPopStereo(rs, pop.data(), (int)kBlock * 2);
            if (n <= 0) break;
            for (int f = 0; f < n; f++) out.push_back(pop[(size_t)f * 2]);
        }
    }
    ResamplerClose(rs);

    const long total = (long)out.size();
    if (out_frames) *out_frames = total;
    if (total < 20000) return 997.0;

    // Skip filter warm-up, then fit at the PREDICTED output frequency.
    const long skip = 8192;
    const long n = total - skip - 1024;
    if (n < 8192) return 996.0;
    const double w_out = w_in * step;

    return FitResidualDb(&out[(size_t)skip], n, w_out);
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--json")) g_json = true;
        else if (!strcmp(argv[i], "--diag")) g_diag = true;

    if (!g_json) {
        printf("variable-ratio SRC ground-truth test\n");
        printf("  %-28s %-14s %10s %-5s  %s\n", "test", "metric", "value", "unit", "verdict");
    }

    // ---- 0. does the MEASUREMENT work? ------------------------------
    // Fit a synthetic pure sine, no resampler in the path. If this does
    // not read as numerically clean, every number below is the
    // harness's own error and says nothing about the converter. Learned
    // the hard way on the loopback estimator; do not remove.
    {
        const long n = 195000;
        const double w = TWO_PI * 1000.0 / 48000.0;
        std::vector<double> y((size_t)n);
        for (long i = 0; i < n; i++)
            y[(size_t)i] = sin(w * (double)i + 0.7) * 0.5 * 2147483647.0;

        const double db = FitResidualDb(y.data(), n, w);
        Report("harness self-check", "fit residual", db, "dB", db < -200.0,
               db >= -200.0 ? "MEASUREMENT IS THE BUG" : "");
    }

    // ---- 0a. fit the INPUT the purity test actually generates --------
    // Same fit, but on the signal as MeasurePurity builds it: phase
    // accumulator plus truncation to int32. If this is dirty then the
    // converter is being blamed for the stimulus.
    {
        const long n = 195000;
        const double w = TWO_PI * 1000.0 / 48000.0;
        std::vector<double> y((size_t)n);
        double phase = 0.0;
        for (long i = 0; i < n; i++) {
            y[(size_t)i] = (double)(LONG)(sin(phase) * 0.5 * 2147483647.0);
            phase += w;
            if (phase > TWO_PI) phase -= TWO_PI;
        }
        const double db = FitResidualDb(y.data(), n, w);
        Report("stimulus purity", "fit residual", db, "dB", db < -150.0,
               db >= -150.0 ? "STIMULUS IS THE BUG" : "");
    }

    // ---- 0b. is it even LTI at ppm=0? -------------------------------
    // At step exactly 1.0 the converter uses one fixed filter forever,
    // so it must be a plain FIR. Extract its impulse response, convolve
    // the test signal with it by hand, and diff. This needs no knowledge
    // of the filter coefficients and localises the defect to a sample
    // index instead of leaving it as an aggregate dB figure.
    {
        const int IRLEN = 400;
        std::vector<double> h((size_t)IRLEN, 0.0);
        const double amp = 1073741824.0;      // 0.5 full scale
        {
            EmusbkResampler* rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, 48000.0, 48000.0);
            if (rs) {
                const int N = IRLEN + 512;
                std::vector<LONG>   in((size_t)N * 2, 0);
                std::vector<double> pop((size_t)N * 2);
                in[0] = (LONG)amp; in[1] = (LONG)amp;
                ResamplerPushInt32Stereo(rs, in.data(), N);
                const int got = ResamplerPopStereo(rs, pop.data(), N);
                for (int i = 0; i < IRLEN && i < got; i++)
                    h[(size_t)i] = pop[(size_t)i * 2] / amp;
                ResamplerClose(rs);
            }
        }
        EmusbkResampler* rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, 48000.0, 48000.0);
        double db = 999.0; int worst_i = -1;
        if (rs) {
            const int M = 20000;
            std::vector<double> x((size_t)M);
            std::vector<LONG>   in((size_t)M * 2);
            std::vector<double> pop((size_t)M * 2);
            const double w = TWO_PI * 1000.0 / 48000.0;
            for (int i = 0; i < M; i++) {
                const LONG v = (LONG)(sin(w * (double)i) * 0.5 * 2147483647.0);
                in[(size_t)i * 2] = v; in[(size_t)i * 2 + 1] = v;
                x[(size_t)i] = (double)v;
            }
            ResamplerPushInt32Stereo(rs, in.data(), M);
            const int got = ResamplerPopStereo(rs, pop.data(), M);
            ResamplerClose(rs);

            double worst = 0.0, peak = 0.0;
            for (int k = IRLEN; k < got; k++) {
                double ref = 0.0;
                for (int j = 0; j < IRLEN; j++) {
                    const int n = k - j;
                    if (n >= 0 && n < M) ref += h[(size_t)j] * x[(size_t)n];
                }
                const double d = fabs(pop[(size_t)k * 2] - ref);
                if (d > worst) { worst = d; worst_i = k; }
                const double a = fabs(pop[(size_t)k * 2]);
                if (a > peak) peak = a;
            }
            db = (peak > 0.0 && worst > 0.0) ? 20.0 * log10(worst / peak) : -999.0;
        }
        char det[64];
        snprintf(det, sizeof(det), "worst k=%d", worst_i);
        Report("LTI at ppm=0", "dev vs conv", db, "dB", db < -200.0, det);
    }

    // ---- 1. purity across the band, at rest and at full drift -------
    const double fs = 48000.0;
    const double freqs[] = { 1000.0, 5000.0, 10000.0, 15000.0, 19000.0 };
    const double ppms[]  = { 0.0, 200.0, -200.0 };
    for (size_t p = 0; p < sizeof(ppms) / sizeof(ppms[0]); p++) {
        for (size_t k = 0; k < sizeof(freqs) / sizeof(freqs[0]); k++) {
            char name[64];
            snprintf(name, sizeof(name), "purity %+.0fppm %.0fkHz",
                     ppms[p], freqs[k] / 1000.0);
            const double db = MeasurePurity(fs, freqs[k], ppms[p], NULL);
            // Threshold set from MEASUREMENT, with margin. As built this
            // reads about -186 dB at rest (pinned by the stimulus's own
            // int32 truncation floor, so the converter adds nothing
            // measurable) and about -157 dB under full +/-200 ppm drift.
            // A 24-bit LSB is -144 dB, so -140 keeps ~16 dB of headroom
            // over the measured worst case while still failing loudly if
            // the filter design or the blend is ever weakened.
            Report(name, "residual", db, "dB", db < -140.0, db > 900.0 ? "harness error" : "");
        }
    }

    // ---- 2. rate accuracy -------------------------------------------
    {
        long frames = 0;
        MeasurePurity(fs, 1000.0, 200.0, &frames);
        // 200 blocks x 1024 input frames at step 1.0002 -> fewer outputs.
        const double expect = 204800.0 / 1.0002;
        const double err = fabs((double)frames - expect);
        Report("rate accuracy", "frame err", err, "fr", err < 64.0, "");
    }

    // ---- 3. ratio-change continuity ---------------------------------
    {
        EmusbkResampler* rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, fs, fs);
        double worst = 0.0;
        if (rs) {
            const long kBlock = 1024;
            std::vector<LONG>   in((size_t)kBlock * 2);
            std::vector<double> pop((size_t)kBlock * 4);
            std::vector<double> out;
            const double w = TWO_PI * 1000.0 / fs;
            double phase = 0.0;
            for (long b = 0; b < 100; b++) {
                // Retune every block, sweeping the full window. If any
                // retune caused a discontinuity this will expose it.
                const double ppm = 200.0 * sin((double)b * 0.2);
                ResamplerSetRatio(rs, 1.0 / (1.0 + ppm * 1e-6));
                for (long f = 0; f < kBlock; f++) {
                    const double s = sin(phase) * 0.5;
                    const LONG v = (LONG)(s * 2147483647.0);
                    in[(size_t)f * 2] = v;
                    in[(size_t)f * 2 + 1] = v;
                    phase += w;
                    if (phase > TWO_PI) phase -= TWO_PI;
                }
                ResamplerPushInt32Stereo(rs, in.data(), (int)kBlock);
                for (;;) {
                    const int n = ResamplerPopStereo(rs, pop.data(), (int)kBlock * 2);
                    if (n <= 0) break;
                    for (int f = 0; f < n; f++) out.push_back(pop[(size_t)f * 2]);
                }
            }
            ResamplerClose(rs);
            // Max legitimate step of a 1 kHz sine at 48k, full scale.
            const double slew = 0.5 * 2147483647.0 * w * 1.05;
            for (size_t i = 8192 + 1; i < out.size(); i++) {
                const double d = fabs(out[i] - out[i - 1]);
                if (d > worst) worst = d;
            }
            Report("retune continuity", "max jump/slew", worst / slew, "x",
                   worst / slew < 1.0, "");
        } else {
            Report("retune continuity", "open", 0.0, "", false, "open failed");
        }
    }

    // ---- 4. clamp enforcement ---------------------------------------
    {
        EmusbkResampler* rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, fs, fs);
        bool ok = false;
        if (rs) {
            // Must be outside the converter window (kMaxPpm, now 1000 ppm)
            // so this asserts the clamp EXISTS, not where it happens to sit.
            const int bad = ResamplerSetRatio(rs, 1.0 / 1.005);   // 5000 ppm
            const int good = ResamplerSetRatio(rs, 1.0 / 1.0001);
            ok = (bad != 0) && (good == 0);
            ResamplerClose(rs);
        }
        Report("clamp enforcement", "refuses 1000ppm", ok ? 1.0 : 0.0, "", ok, "");
    }

    // ---- 5. fixed backend must refuse retuning ----------------------
    {
        EmusbkResampler* rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN, 44100.0, 48000.0);
        bool ok = false;
        if (rs) {
            ok = (ResamplerSetRatio(rs, 1.00001) != 0);
            ResamplerClose(rs);
        }
        Report("fixed backend", "refuses retune", ok ? 1.0 : 0.0, "", ok, "");
    }

    // ---- 6. drift servo, closed loop, no hardware -------------------
    // Simulate a device whose crystal sits N ppm off the bus, running
    // the REAL resampler and the REAL control law. What this catches:
    // a sign error (queue runs away instead of converging), instability
    // (oscillation), and gains so timid the queue drifts for hours.
    // None of those fail to compile, and all of them read as random
    // dropouts on hardware.
    {
        const double sppms[] = { 0.0, 120.0, -120.0 };
        for (size_t p = 0; p < sizeof(sppms) / sizeof(sppms[0]); p++) {
            const double sfs     = 48000.0;
            const double dev     = 1.0 + sppms[p] * 1e-6;   // device true rate
            const double target  = 512.0;                  // HUB_BUS_PERIOD*2
            const double dt      = 0.5;                     // supervisor tick
            const long   in_per  = (long)(sfs * dt);         // bus frames / tick

            EmusbkResampler* rs =
                ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, sfs, sfs);
            double worst = 0.0, integ = 0.0, last_q = 0.0;
            if (rs) {
                std::vector<LONG>   in((size_t)in_per * 2, 0);
                std::vector<double> pop(4096 * 2);
                // 20 minutes of simulated time. Drift is a slow process;
                // a short run would pass even with a broken integrator.
                for (int tick = 0; tick < 2400; tick++) {
                    ResamplerPushInt32Stereo(rs, in.data(), (int)in_per);
                    // The device eats output frames at ITS rate.
                    long want = (long)(sfs * dt * dev + 0.5);
                    while (want > 0) {
                        const int chunk = want > 4096 ? 4096 : (int)want;
                        const int got = ResamplerPopStereo(rs, pop.data(), chunk);
                        if (got <= 0) break;
                        want -= got;
                    }
                    const double q = (double)ResamplerQueuedFrames(rs);
                    last_q = q;
                    // Measure STEADY STATE only — the last quarter of the
                    // run. The queue starts near empty and the trim is
                    // capped at ±50 ppm, so filling a 512-frame cushion
                    // takes minutes of simulated time by design. Scoring
                    // that ramp as error would just be measuring the
                    // cap. (Nothing starves meanwhile: HubDestFill keeps
                    // at least one period queued on its own, independent
                    // of the servo.)
                    if (tick > 1800) {
                        const double e = q - target;
                        const double a = e < 0 ? -e : e;
                        if (a > worst) worst = a;
                    }
                    const double r = EmusbkServoRatio(dev, q, target, dt, sfs, &integ, NULL);
                    ResamplerSetRatio(rs, r);
                }
                ResamplerClose(rs);
            }
            char name[64];
            snprintf(name, sizeof(name), "servo lock %+.0f ppm", sppms[p]);
            char det[64];
            snprintf(det, sizeof(det), "final q=%.0f", last_q);
            // Steady-state error must be small AND the queue must have
            // actually reached the target — a loop that diverges or
            // parks at the wrong depth fails one or the other.
            const double final_err = last_q - target;
            const double fa = final_err < 0 ? -final_err : final_err;
            Report(name, "steady |q-tgt|", worst, "fr",
                   worst < 64.0 && fa < 64.0, det);
        }
    }

    // ---- 7. what each feed-forward SOURCE costs ---------------------
    //
    // Same plant, same control law, same drift - only the ff term
    // differs. Reported per source:
    //
    //   lock    simulated seconds until |q-target| enters a 64-frame band
    //           and stays there. This is the acquisition the user waits
    //           through, and with ff=1.0 the integrator has to discover
    //           the rate before it can even start on the phase.
    //   worst   largest |q-target| over the run: the excursion, i.e. how
    //           much cushion margin the acquisition eats. An excursion
    //           past the cushion is a dropout, not a slow settle.
    //   integ   what the integrator ends up carrying. With a correct ff
    //           this should be near zero, because the rate is already
    //           accounted for; anything large means the integrator is
    //           spending trim authority on a constant it was handed for
    //           free - authority it then does not have for phase.
    {
        const double sppms[] = { 120.0, -120.0 };
        const char*  modes[] = { "ff=none", "ff=meter", "ff=perfect" };

        for (size_t p = 0; p < sizeof(sppms) / sizeof(sppms[0]); p++) {
            for (int mode = 0; mode < 3; mode++) {
                const double sfs    = 48000.0;
                const double dev    = 1.0 + sppms[p] * 1e-6;
                const double target = 512.0;
                const double dt     = 0.5;
                const long   in_per = (long)(sfs * dt);

                EmusbkResampler* rs =
                    ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, sfs, sfs);
                if (!rs) { Report(modes[mode], "open", 0, "", false, "no rs"); continue; }

                EmusbkRateMeter meter;
                EmusbkRateMeterReset(&meter);

                std::vector<LONG>   in((size_t)in_per * 2, 0);
                std::vector<double> pop(4096 * 2);
                double integ = 0.0, worst = 0.0;
                int    lock_tick = -1;   // last tick outside the band

                // Start AT the target rather than empty. Test 6 starts
                // near zero, so its settle time is dominated by filling
                // the cushion against the trim cap - which measures the
                // cap, not the feed-forward. Starting at target isolates
                // exactly what this test is about: how long the loop
                // takes to stop being wrong about the RATE.
                {
                    long prime = (long)target;
                    ResamplerPushInt32Stereo(rs, in.data(), (int)prime);
                }

                // 900 ticks = 7.5 simulated minutes. Test 6 runs 2400
                // because it measures a slow FILL; this one measures how
                // fast the loop stops being wrong about the RATE, which
                // happens inside a minute. Nine closed-loop runs at 2400
                // took over ten minutes of wall clock, and a ground-truth
                // test nobody is willing to wait for is one nobody runs.
                for (int tick = 0; tick < 900; tick++) {
                    ResamplerPushInt32Stereo(rs, in.data(), (int)in_per);

                    // The device eats at ITS rate. This count is also
                    // exactly what a real callback would report, so the
                    // meter is fed the same quantity it gets in
                    // production - not a privileged view of `dev`.
                    long want = (long)(sfs * dt * dev + 0.5);
                    EmusbkRateMeterFeed(&meter, (double)want, dt, sfs);
                    while (want > 0) {
                        const int chunk = want > 4096 ? 4096 : (int)want;
                        const int got = ResamplerPopStereo(rs, pop.data(), chunk);
                        if (got <= 0) break;
                        want -= got;
                    }

                    const double q = (double)ResamplerQueuedFrames(rs);
                    const double e = q - target;
                    const double a = e < 0 ? -e : e;
                    if (a > worst) worst = a;
                    // SETTLE time, not "first time inside a band": the
                    // queue is primed AT target, so it starts inside any
                    // band and a first-entry test reads 0 for everything
                    // - which is what the first version of this reported.
                    // The honest number is the LAST time it was outside.
                    if (a > 8.0) lock_tick = tick;

                    double ff = 1.0;
                    if (mode == 1)      ff = EmusbkRateMeterRatio(&meter);
                    else if (mode == 2) ff = dev;

                    const double r = EmusbkServoRatio(ff, q, target, dt, sfs,
                                                      &integ, NULL);
                    ResamplerSetRatio(rs, r);
                }
                ResamplerClose(rs);

                // The integrator accumulates err*dt, i.e. FRAME-SECONDS.
                // Its contribution to the trim is ki*integ, and that is
                // the number worth reporting: how much of the correction
                // the loop had to discover for itself. Printing the raw
                // accumulator (the first version did) gives billions of
                // "ppm" and means nothing.
                const double kp_r = 1.0 / (sfs * EMUSBK_SERVO_TAU_S);
                const double ki_r = kp_r / (2.0 * EMUSBK_SERVO_TAU_S);
                char name[64], det[96];
                snprintf(name, sizeof(name), "%+.0f ppm %s", sppms[p], modes[mode]);
                snprintf(det, sizeof(det), "worst=%.0f fr, integ carries %+.0f ppm",
                         worst, -ki_r * integ * 1e6);
                // No threshold on lock time - the point is the
                // comparison, and a threshold here would just encode
                // today's gains. The EXCURSION is the pass/fail: it must
                // stay inside the cushion or acquisition is a dropout.
                Report(name, "settle", (lock_tick + 1) * dt,
                       "s", worst < target, det);
            }
        }
    }

    // ---- 8. the backlog is sampled in whole periods -----------------
    //
    // Test 6 hands the law the converter's queue depth, which moves
    // continuously. The hub cannot: a destination measures its backlog
    // at its own fill as w - rpos, both cursors move in whole periods,
    // so the reading is a multiple of the period and the phase between
    // the pacer's tick and the fill - the thing drift moves - is
    // invisible until it crosses a tick boundary. Seen on hardware
    // 2026-09-10 as the "quiet lock": both devices reading exactly
    // 512/512 with -2 ppm of trim for 80 s while running 30-46 ppm slow
    // (the account is above EmusbkPacerIdealMs in emusbk_servo.h).
    //
    // This simulates that sampling: a pacer on an ideal grid, late by
    // up to 1 ms as the real one's millisecond wait makes it; device
    // fills at the device's own rate with +-0.5 ms of jitter; the real
    // resampler; the real law. Twice - once on the raw reading, once on
    // the phase-continuous one the hub now uses. The raw run is
    // REPORTED, not asserted: it is the bug, and its numbers are the
    // reason the second run exists. The continuous run must settle and
    // hold: worst error inside half a period, and the trim within
    // 20 ppm of the crystal's true offset at the end - the servo found
    // the rate, rather than sitting blind on 0.
    {
        const double sppms[] = { 33.0, -33.0, 120.0 };
        const char*  modes[] = { "raw", "continuous" };
        for (size_t p = 0; p < sizeof(sppms) / sizeof(sppms[0]); p++) {
            for (int mode = 0; mode < 2; mode++) {
                const double sfs       = 48000.0;
                const long   P         = 256;                    // HUB_BUS_PERIOD at 48 kHz
                const double dev       = 1.0 + sppms[p] * 1e-6;  // device true rate
                const double target    = 2.0 * P;                // the cushion
                const double period_s  = (double)P / sfs;        // bus period, wall time
                const double period_ms = period_s * 1000.0;
                const double fill_s    = (double)P / (sfs * dev);// device period, wall time
                const double dt        = 0.5;                    // HUB_SERVO_DT_S
                const double run_s     = 600.0;                  // 10 minutes; drift is slow

                EmusbkResampler* rs =
                    ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, sfs, sfs);
                if (!rs) {
                    Report("quantised backlog", "open", 0.0, "", false, "no VAR backend");
                    continue;
                }
                std::vector<LONG>   in((size_t)P * 2, 0);
                std::vector<double> pop((size_t)P * 2);
                unsigned long w = 0, rpos = 0;      // pacer cursor, consumer cursor
                double ema = 0.0, integ = 0.0, next_servo = dt, t_fill = 0.0;
                unsigned long lcg = 12345u;
                double worst = 0.0, ppm_lo = 1e9, ppm_hi = -1e9, last_ppm = 0.0;
                int snapped = 0;

                while (t_fill < run_s) {
                    // Deterministic jitter: the fill +-0.5 ms, the
                    // pacer's commit 0..1 ms late.
                    lcg = lcg * 1664525u + 1013904223u;
                    const double jf = ((double)(lcg >> 8) / 16777216.0 - 0.5) * 1.0e-3;
                    lcg = lcg * 1664525u + 1013904223u;
                    const double jp = ((double)(lcg >> 8) / 16777216.0) * 1.0e-3;
                    const double t  = t_fill + jf;
                    // The cursor as the fill sees it: every period the
                    // grid has reached, less the one the pacer has not
                    // committed yet if its commit is still `jp` away.
                    const double reached = t / period_s;
                    unsigned long k = (unsigned long)reached;
                    if (k > 0 && (reached - (double)k) * period_s < jp) k--;
                    w = k * (unsigned long)P;
                    if (!snapped) { rpos = w - (unsigned long)target; snapped = 1; }

                    // HubDestFill's pull loop: top the converter up to a
                    // period. The OLD measurement was taken in here,
                    // before each pull: the ring backlog alone, a
                    // multiple of the period.
                    for (int guard = 0; guard < 4; guard++) {
                        if (ResamplerQueuedFrames(rs) >= P) break;
                        const unsigned long raw = w - rpos;
                        if (mode == 0) EmusbkEmaStep(&ema, (double)raw, 0.004);
                        // Starved: silence in, cursor held, as EmuRingGate.
                        if (raw >= (unsigned long)P) rpos += (unsigned long)P;
                        ResamplerPushInt32Stereo(rs, in.data(), (int)P);
                    }
                    // The NEW one, after the pulls and before the pop:
                    // the ring with its phase recovered from the grid,
                    // plus the converter's queue - the whole elastic
                    // store, which a double pull does not move - less
                    // half a period so the steady state reads as the
                    // cushion. Exactly HubDestFill's expression.
                    if (mode == 1) {
                        const unsigned long raw = w - rpos;
                        const double due_ms = EmusbkPacerIdealMs(0.0, 0, w, (double)P,
                                                                 period_ms);
                        const double ring = EmusbkServoBacklogCont((double)raw,
                                                                   t * 1000.0 - due_ms,
                                                                   period_ms, (double)P);
                        // One full period off, as HubDestFill: the
                        // ring keeps a period in hand at the converter's
                        // high point.
                        const double meas = ring + (double)ResamplerQueuedFrames(rs)
                                          - (double)P;
                        EmusbkEmaStep(&ema, meas > 0.0 ? meas : 0.0, 0.004);
                    }
                    ResamplerPopStereo(rs, pop.data(), (int)P);

                    if (t >= next_servo) {
                        next_servo += dt;
                        const double r = EmusbkServoRatio(1.0, ema, target, dt, sfs,
                                                          &integ, NULL);
                        ResamplerSetRatio(rs, r);
                        last_ppm = (r - 1.0) * 1e6;
                        if (t > run_s * 0.75) {           // steady state only
                            const double e = ema - target;
                            const double a = e < 0 ? -e : e;
                            if (a > worst) worst = a;
                            if (last_ppm < ppm_lo) ppm_lo = last_ppm;
                            if (last_ppm > ppm_hi) ppm_hi = last_ppm;
                        }
                    }
                    t_fill += fill_s;
                }
                ResamplerClose(rs);

                char name[64], det[96];
                snprintf(name, sizeof(name), "%+.0f ppm sampled %s", sppms[p], modes[mode]);
                snprintf(det, sizeof(det), "trim %+.0f..%+.0f ppm, ends %+.0f (true %+.0f)",
                         ppm_lo, ppm_hi, last_ppm, sppms[p]);
                const double miss = last_ppm - sppms[p];
                const bool found_rate = (miss < 0 ? -miss : miss) < 20.0;
                // The raw sampling is the defect under test; report it
                // and pass it, so the line stays in the output as the
                // comparison. The continuous one is the claim.
                Report(name, "steady |q-tgt|", worst, "fr",
                       mode == 0 || (worst < (double)P / 2.0 && found_rate), det);
            }
        }
    }

    // ---- 8b. the same with the arrow reversed: a mixer MEMBER ----------
    //
    // A member is the mirror of a destination: the host writes P frames
    // at ITS clock and stamps each commit as it lands - actual time,
    // jittered, a host has no ideal grid - while the hub's pacer pops P
    // on an exact grid and pulls everything the ring holds whenever its
    // converter runs short. Same law, HubMemberMeasure's expression,
    // and the 3P cushion HubCushionForMember sets for a same-rate
    // member. The host being FAST fills the store, so the settled trim
    // is MINUS the host's offset - the opposite sign to test 8.
    {
        const double sppms[] = { 33.0, -33.0, 120.0 };
        for (size_t p = 0; p < sizeof(sppms) / sizeof(sppms[0]); p++) {
            const double sfs       = 48000.0;
            const long   P         = 256;
            const double host      = 1.0 + sppms[p] * 1e-6;  // host true rate
            const double target    = 3.0 * P;                // HubCushionForMember
            const double period_s  = (double)P / sfs;        // the pacer's tick
            const double period_ms = period_s * 1000.0;
            const double write_s   = (double)P / (sfs * host);
            const double dt        = 0.5;
            const double run_s     = 600.0;

            EmusbkResampler* rs =
                ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, sfs, sfs);
            if (!rs) {
                Report("member backlog", "open", 0.0, "", false, "no VAR backend");
                continue;
            }
            std::vector<LONG>   in((size_t)512 * 2, 0);
            std::vector<double> pop((size_t)P * 2);
            unsigned long w = 0, rpos = 0;          // host cursor, pacer cursor
            double stamp_ms = 0.0, t_write = 0.0;    // the host's last commit, and its next
            double ema = 0.0, integ = 0.0, next_servo = dt;
            unsigned long lcg = 777u;
            double worst = 0.0, ppm_lo = 1e9, ppm_hi = -1e9, last_ppm = 0.0;
            int snapped = 0;

            for (unsigned long k = 1; (double)k * period_s < run_s; k++) {
                const double t = (double)k * period_s;     // this tick, exact
                // Every host commit that landed before it, each stamped
                // 0..1 ms after its ideal time - when the host got round
                // to it.
                while (t_write <= t) {
                    lcg = lcg * 1664525u + 1013904223u;
                    const double jw = ((double)(lcg >> 8) / 16777216.0) * 1.0e-3;
                    w += (unsigned long)P;
                    stamp_ms = (t_write + jw) * 1000.0;
                    t_write += write_s;
                }
                if (!snapped) {
                    if (w < (unsigned long)target) continue;   // let the host prime it
                    rpos = w - (unsigned long)target;
                    snapped = 1;
                }
                // The member's pull: converter short of a period, take
                // everything the ring holds, at most 512.
                if (ResamplerQueuedFrames(rs) < P) {
                    unsigned long av = w - rpos;
                    if (av > 512ul) av = 512ul;
                    if (av) {
                        ResamplerPushInt32Stereo(rs, in.data(), (int)av);
                        rpos += av;
                    }
                }
                // HubMemberMeasure: the ring with its phase against the
                // host's last stamp, plus the converter, less half a
                // period; alpha 0.01 as on the member side.
                {
                    const unsigned long raw = w - rpos;
                    const double ring = EmusbkServoBacklogCont((double)raw,
                                                               t * 1000.0 - stamp_ms,
                                                               period_ms, (double)P);
                    const double meas = ring + (double)ResamplerQueuedFrames(rs)
                                      - 0.5 * (double)P;
                    EmusbkEmaStep(&ema, meas > 0.0 ? meas : 0.0, 0.01);
                }
                ResamplerPopStereo(rs, pop.data(), (int)P);

                if (t >= next_servo) {
                    next_servo += dt;
                    const double r = EmusbkServoRatio(1.0, ema, target, dt, sfs,
                                                      &integ, NULL);
                    ResamplerSetRatio(rs, r);
                    last_ppm = (r - 1.0) * 1e6;
                    if (t > run_s * 0.75) {
                        const double e = ema - target;
                        const double a = e < 0 ? -e : e;
                        if (a > worst) worst = a;
                        if (last_ppm < ppm_lo) ppm_lo = last_ppm;
                        if (last_ppm > ppm_hi) ppm_hi = last_ppm;
                    }
                }
            }
            ResamplerClose(rs);

            char name[64], det[96];
            snprintf(name, sizeof(name), "%+.0f ppm host, member", sppms[p]);
            snprintf(det, sizeof(det), "trim %+.0f..%+.0f ppm, ends %+.0f (true %+.0f)",
                     ppm_lo, ppm_hi, last_ppm, -sppms[p]);
            const double miss = last_ppm + sppms[p];
            const bool found_rate = (miss < 0 ? -miss : miss) < 20.0;
            Report(name, "steady |q-tgt|", worst, "fr",
                   worst < (double)P / 2.0 && found_rate, det);
        }
    }

    if (!g_json)
        printf("\n%s (%d failure%s)\n", g_failures ? "FAILED" : "all passed",
               g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
