// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_servo.h — the multi-destination drift control law, on its own
// so the hub and the test harness share ONE implementation.
//
// This is a header-only pure function on purpose. A control law is the
// kind of code where a sign error does not crash or fail to build — it
// diverges, the converter queue runs away, and on hardware that reads
// as random dropouts you would spend a day blaming USB. Keeping the law
// separable means etc/tools/harness/srctest.exe can close the loop
// against the real resampler and prove convergence with no devices
// attached.
//
// See docs/multidest-plan.md. Two terms:
//
//   FEED-FORWARD (ff) — the device's true rate over the nominal rate.
//   In principle a measurement rather than an inference, so it lands
//   right immediately instead of settling.
//
//   IN PRACTICE EVERY HUB CALLER PASSES 1.0, and has since 2026-08-14.
//   Do not go looking for a live term here; there isn't one.
//
//   It was originally freqm/freqn off the playback feedback endpoint,
//   which measured DEAD on these boxes - a static, quantised value that
//   never tracks the crystal and occasionally latches an outlier. A
//   real measurement exists now (engine/emusbk_ratemeter.h) and was
//   A/B'd on hardware 2026-08-23: it makes both hub sites slightly
//   WORSE, because its noise (-43..+168 ppm) dwarfs the drift the trim
//   actually holds (+-7 ppm). See the verdict in HubDestServo.
//   THAT NOISE WAS THE SAMPLING, NOT THE METER (2026-09-11): the count
//   was taken on the packet thread and its clock on the servo tick, up
//   to a packet apart on every reading. Paired at the packet
//   (EmusbkRateStamp) the destination meters read sd 1.9 and 2.5 ppm
//   where they read 6.6 before, same means. RE-TESTED THE SAME DAY on
//   the paired meter, two destinations, four alternated 3-minute runs:
//   off settled in 11-14 s with 36-39 frame excursions, on in 7 s with
//   21-22 - and then a second pair where BOTH settled in 56 s with
//   68 and 93 frames, off and on alike, because a priming burst had put
//   the ring 400 frames over target and no rate term drains that; the
//   trim authority does, at 24 frames a second. Steady-state spread
//   identical. So feed-forward is a marginal gain on a good start and
//   nothing on a bad one; the start transient is the ring's placement,
//   not the rate, and that is where the remaining work is. It stays
//   OFF; the switch stays for the next person who wonders.
//
//   The BRIDGE does apply it, and should: its actuator is the
//   producer's own clock, so the measurement IS the correction and
//   nothing resamples. That difference is the whole story.
//
//   TRIM — a slow PI on converter queue depth, absorbing what
//   feed-forward misses: quantisation in the feedback value, and the
//   PC's own QPC drift, which paces the bus and is itself no better
//   than the devices' crystals.
//
// SIGN: the queue grows when we produce output faster than the device
// consumes it, i.e. when the ratio is too high — so the trim SUBTRACTS
// the error. Gains are deliberately timid: a 100-frame error corrects
// over roughly a minute, which is inaudible, and nothing downstream is
// waiting on the servo.

#pragma once

// GAINS ARE EXPRESSED AS A TIME, NOT A NUMBER.
//
// The loop is de/dt = rate * trim, so a fixed KP gives a time constant
// of 1/(rate*KP) — 35 s at 96 kHz with the old 3.0e-7, and a different
// one at every rate. Deriving KP from the rate gives the SAME response
// time everywhere, which is what "behaves the same at every rate" needs.
//
// TAU is the proportional time constant; the integral term is set at
// 1/(4*TAU) of it, the usual PI ratio that removes a standing offset
// without ringing.
// TAU = 4 s was MEASURED WORSE and is not a theoretical choice: at
// 176.4 kHz it saturates the trim at an error of 500e-6*rate*TAU ~= 350
// frames, and the smoothed backlog ripples by ~280, so the loop sat on
// its rail almost permanently (conv=YES fell from 30/30 to 3/32). 16 s
// puts the saturation point near 1400 frames, well clear of the ripple,
// and matches the sensitivity that measured clean. Faster is not better
// here: the disturbance is ripple, not a step.
#define EMUSBK_SERVO_TAU_S     16.0

// Trim authority. Was 150 ppm, which caps the correction rate at
// 150e-6 * rate frames/s — only 14 frames/s at 96 kHz, so a 700-frame
// excursion took ~50 s to walk off and the loop sat saturated for all
// of it. That is the long "settling" at high rates. 500 ppm is 0.87
// cents of pitch error while correcting, inaudible and transient —
// vastly preferable to a minute of reduced buffer margin.
#define EMUSBK_SERVO_TRIM_MAX  500.0e-6    // +/-500 ppm

// Ceiling on the ratio handed to the converter. Must stay inside the
// converter's own window (emusbk_resampler_var.cpp kMaxPpm) or
// ResamplerSetRatio refuses the update and the loop silently stops
// tracking — a failure that looks exactly like success.
#define EMUSBK_SERVO_RATIO_MAX 900.0e-6

// Returns the ratio to hand ResamplerSetRatio (output frames per input
// frame). `integ` carries the PI integrator across calls; zero it when
// the converter is (re)created.
// `out_saturated` (optional) reports that the trim hit its rail. That
// is NOT the same as a fault: filling the cushion from empty pins the
// trim for minutes by design. But it does mean the loop has not reached
// steady state, and a caller that shows "locked" while the servo sits
// on a rail cannot tell converging from stuck-forever.
// A ratio as the integer ppm the status panes show, rounded to nearest.
static __inline int EmusbkServoPpm(double ratio) {
    return (int)((ratio - 1.0) * 1e6 + (ratio >= 1.0 ? 0.5 : -0.5));
}

// One step of the first-order smoother every servo input here goes
// through. Seeded on the first sample rather than climbing from zero:
// a loop fed a value still converging would servo on the convergence.
static __inline void EmusbkEmaStep(double* ema, double x, double alpha) {
    if (*ema <= 0.0) *ema = x;
    else             *ema += (x - *ema) * alpha;
}

static __inline double EmusbkServoRatio(double ff, double queued_frames,
                               double target_frames, double dt_s,
                               double rate_hz,
                               double* integ, int* out_saturated) {
    const double err = queued_frames - target_frames;
    const double r   = rate_hz > 0.0 ? rate_hz : 48000.0;
    const double kp  = 1.0 / (r * EMUSBK_SERVO_TAU_S);
    // Integral time = 2*TAU. At 4*TAU (the textbook-conservative value)
    // a standing offset took ~64 s to null, so the backlog sat visibly
    // above or below target for a minute at a time and looked stuck when
    // it was merely in flight. The plant is an integrator, so the zero
    // must stay below crossover (1/TAU) for phase margin — 2*TAU keeps
    // ~55 degrees while halving the settling time. Do not push to 1*TAU.
    const double ki  = kp / (2.0 * EMUSBK_SERVO_TAU_S);

    *integ += err * dt_s;
    // Anti-windup: cap at the error the trim could ever explain, so a
    // starved device (queue pinned at zero for a minute) cannot store up
    // a correction it then has to unwind.
    const double integ_max = EMUSBK_SERVO_TRIM_MAX / ki;
    if (*integ >  integ_max) *integ =  integ_max;
    if (*integ < -integ_max) *integ = -integ_max;

    double trim = -(kp * err + ki * (*integ));
    int sat = 0;
    if (trim >  EMUSBK_SERVO_TRIM_MAX) { trim =  EMUSBK_SERVO_TRIM_MAX; sat = 1; }
    if (trim < -EMUSBK_SERVO_TRIM_MAX) { trim = -EMUSBK_SERVO_TRIM_MAX; sat = 1; }
    if (out_saturated) *out_saturated = sat;

    // Keep the COMBINED correction inside what the converter accepts.
    // ff is a fixed offset here (see the note above), so without this a
    // device whose static feedback reads -50 ppm plus a trim demanding
    // -150 ppm would ask for -200 ppm, be refused, and stop tracking.
    double ratio = ff * (1.0 + trim);
    if (ratio > 1.0 + EMUSBK_SERVO_RATIO_MAX) ratio = 1.0 + EMUSBK_SERVO_RATIO_MAX;
    if (ratio < 1.0 - EMUSBK_SERVO_RATIO_MAX) ratio = 1.0 - EMUSBK_SERVO_RATIO_MAX;
    return ratio;
}

// The integrator value at which EmusbkServoRatio, with no error, holds a
// trim of `ppm` - so a loop can START at a measured offset instead of
// finding it by integrating the depth error, which at these gains takes
// tens of seconds and walks the depth (and the latency) the whole time.
// Same gains as above, so the two can never disagree; same clamp as its
// anti-windup.
static __inline double EmusbkServoIntegForPpm(double ppm, double rate_hz) {
    const double r  = rate_hz > 0.0 ? rate_hz : 48000.0;
    const double kp = 1.0 / (r * EMUSBK_SERVO_TAU_S);
    const double ki = kp / (2.0 * EMUSBK_SERVO_TAU_S);
    const double integ_max = EMUSBK_SERVO_TRIM_MAX / ki;
    double integ = -(ppm * 1e-6) / ki;             // trim = -(ki * integ)
    if (integ >  integ_max) integ =  integ_max;
    if (integ < -integ_max) integ = -integ_max;
    return integ;
}

// THE BACKLOG IS SAMPLED IN WHOLE PERIODS, AND A SERVO CANNOT SEE
// INSIDE ONE.
//
// Every ring consumer measures its backlog at its own fill, as
// `w - rpos`. Both cursors move in whole periods - the pacer commits
// one per tick, the fill takes one - so the reading is ALWAYS a
// multiple of the period: 256, 512, 768 at 48 kHz, nothing between.
// Where inside the period the producer's tick falls relative to the
// fill - the phase - is invisible, and the phase is exactly what a
// rate mismatch moves. Two crystals 33 ppm apart walk it through a
// whole period in 160 s, and for most of that time every fill reads
// the same multiple, the smoothed value sits on it to the frame, the
// PI sees an error of zero and holds whatever trim it had. Measured
// 2026-09-10 with the dservo trace: both destinations of a two-device
// session at exactly 512/512 and -2 ppm for 80 s while the rate meter
// had each of them 30-46 ppm slow. That is not a lock; it is a servo
// with no input. Only near a tick boundary, where +-1 ms of scheduling
// jitter mixes two adjacent multiples, does the average move - and
// there a small movement of phase reads as a large movement of
// backlog, so the loop answers a quarter-period of phase with
// kp*256 = 333 ppm of trim. The "quiet lock" and the 440-630 sawtooth
// were the same loop, blind or over-driven by turns. srctest test 6
// never showed it because it feeds the law the converter's queue
// depth, which moves continuously; test 8 samples the way the hub does.
//
// The cure is a measurement that sees the phase. Every producer stamps
// its commit with the QPC instant the frames belong to (the ring's
// ring_wqpc, emusbk_contract.h v3) - the hub's pacer with the IDEAL
// time of its period, a host with the moment it committed - so at any
// instant the frames produced are not a staircase but the line through
// the staircase's steps: at time t, with the last commit stamped T, the
// producer stands at w + (t - T) * rate. Measured against THAT, the
// backlog moves continuously with the phase and drifts linearly with
// the mismatch. The stamp rather than a hub-side model of the pacer's
// grid because an aggregate's ring is written by its host, whose
// cadence the hub cannot model - and measured, the aggregate's servoed
// member showed the same lock (0204 at exactly 512 for 34 s at 0 ppm
// against a 12 ppm mismatch with its master).
//
// That alone was not enough, and the first fixed build showed why: a
// full-period sawtooth remained, 614 to 382 frames in 5 s on hardware
// and the same in srctest. The ring is not the whole elastic store.
// With the ratio a little under 1 the converter's queue slowly empties
// until one fill has to pull TWICE, and the ring backlog drops by a
// period at once - the frames did not vanish, they moved into the
// converter. The sum of ring backlog and converter queue is what the
// pacer fills and the device drains, and it moves only with the
// clocks; that sum, with the ring's phase recovered, is what the servo
// now reads (HubDestFill), and the PI has the plant srctest test 6
// always modelled.
//
// The MEMBER servo had both defects with the arrow reversed - a host
// writing at its clock, the pacer draining at ours - and one of its
// own: it sampled the ring only on the ticks that pulled. Its comment
// had recorded the symptom months earlier as "arrived, then thrashed":
// mean backlog within 3 frames of target, trim -129..+387 ppm. On
// 2026-09-10 the same traces that caught the destinations showed it
// flat at one reading for 41 s with the trim swinging -127..+49. Now
// HubMemberMeasure, on every tick, the same sum against the host's
// commit stamp; srctest test 8b is its model.

// Ideal time (ms, QPC-derived) at which the pacer's cursor reached `w`,
// from the grid's epoch: the cursor stood at `epoch_wpos` at `epoch_ms`
// and every period since took exactly `period_ms`. Unsigned cursor
// arithmetic, so the cursor may wrap.
static __inline double EmusbkPacerIdealMs(double epoch_ms, unsigned long epoch_wpos,
                                          unsigned long w, double period_frames,
                                          double period_ms) {
    const double periods = (double)(w - epoch_wpos) / period_frames;
    return epoch_ms + periods * period_ms;
}

// The phase-continuous backlog: the raw whole-period reading, plus the
// fraction of the next period the producer has produced since the `w`
// it read was due, less half a period - so a raw reading sitting on
// the cushion with the phase mid-way reads AS the cushion. The target
// the raw measure aimed at is therefore unchanged, and so are the
// panes that show backlog against it.
// `phase_ms` cannot be negative (a commit follows its due time) and is
// held to two periods, so a stalled producer reads as a stall rather
// than as a thousand frames owed.
static __inline double EmusbkServoBacklogCont(double raw_avail, double phase_ms,
                                              double period_ms,
                                              double period_frames) {
    double cont;
    if (period_ms <= 0.0 || period_frames <= 0.0) return raw_avail;
    if (phase_ms < 0.0)             phase_ms = 0.0;
    if (phase_ms > 2.0 * period_ms) phase_ms = 2.0 * period_ms;
    cont = raw_avail + period_frames * (phase_ms / period_ms)
         - period_frames * 0.5;
    return cont < 0.0 ? 0.0 : cont;
}

// Every software pacer (hub pacer mode, virtual endpoint, aggregate)
// schedules on the IDEAL time: a late wake runs immediately and the next
// deadline stays on the grid, so the long-run rate is exact. Lateness
// past this is a STALL, not jitter - too much to catch up on without
// bursting - and the schedule re-anchors to now instead. Same figure as
// the bridge driver's GLITCH_REBASE_HNS, for the same reason.
#define EMUSBK_PACER_REBASE_MS 100.0


