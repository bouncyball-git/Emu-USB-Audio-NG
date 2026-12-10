// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_strip_dsp.h - what a mixer strip DOES to the sound, as rules any
// program can apply: the fader's gain, the balance, the mono fold, the
// peak in centi-dBFS.
//
// ONE copy of these rules (owner, 2026-12-06): the hub's pump
// (hub/emusbk_hub_bus.cpp - every member strip and every master) and the
// Netplay's two strips both call these, so a Netplay strip sounds exactly
// as a mixer strip does and a change to a rule is made once. The hub's
// own copies (HubStripGainLinear, HubPeakCentiDb, the inline balance and
// fold) were replaced by these, same arithmetic, same order.
//
// Plain C, no platform types beyond the strip block's, so the Windows and
// the Linux programs include it.

#ifndef EMUSBK_STRIP_DSP_H
#define EMUSBK_STRIP_DSP_H

#include <math.h>
#include "../hub/emusbk_strips.h"   // EMUSBK_STRIP_*, EMUSBK_MONO_*, EMUSBK_PEAK_*

#ifdef __cplusplus
extern "C" {
#endif

// The fader, centi-dB to a linear gain. The bottom of the range is
// -infinity, true silence, not -60 dB; above +6 dB is clamped. 0 cdB is
// exactly 1.0, so a strip at unity multiplies by one and an integer
// sample comes back bit for bit.
//
// Clamped at the TOP as well: the value comes from shared memory or a
// setting any process can write, and pow() of a large enough centi-dB is
// +inf. Infinity times a silent sample is NaN, and NaN passes every
// "if (x > limit)" clamp downstream into the rings and the recorder as
// full-scale garbage (audit H5).
static __inline double EmuStripGainLinear(long cdb) {
    if (cdb <= EMUSBK_STRIP_GAIN_MIN) return 0.0;
    if (cdb >  EMUSBK_STRIP_GAIN_MAX) cdb = EMUSBK_STRIP_GAIN_MAX;
    return pow(10.0, (double)cdb / 2000.0);
}

// Stereo BALANCE, linear taper: turning right attenuates the left channel
// and leaves the right untouched, and the other way round. A
// constant-power law would lift a centred stereo source. `pan` is clamped
// to -100..+100: it may come from a setting anyone could have written.
static __inline void EmuStripBalance(double g, long pan, double* gl, double* gr) {
    if (pan < EMUSBK_STRIP_PAN_MIN) pan = EMUSBK_STRIP_PAN_MIN;
    if (pan > EMUSBK_STRIP_PAN_MAX) pan = EMUSBK_STRIP_PAN_MAX;
    *gl = g * (pan > 0 ? (1.0 - (double)pan / 100.0) : 1.0);
    *gr = g * (pan < 0 ? (1.0 + (double)pan / 100.0) : 1.0);
}

// Mono: what goes on both sides. FOLD is 0.5 x (L + R) - HALVED, so
// centred material keeps its level and an out-of-phase pair goes to
// silence, which is what the check is for. LEFT and RIGHT copy one side
// at full level, for a mono source on one input. Applied BEFORE the
// balance, so with mono on the balance becomes a pan. Anything else in
// `src` reads as the fold.
static __inline void EmuStripMono(long src, double* l, double* r) {
    const double m = src == EMUSBK_MONO_LEFT  ? *l
                   : src == EMUSBK_MONO_RIGHT ? *r
                   : 0.5 * (*l + *r);
    *l = m;
    *r = m;
}

// A peak magnitude on the int32 scale as centi-dBFS, the meters' unit:
// EMUSBK_PEAK_SILENT for nothing, clamped at the meter's +6 dB top. dB
// carries an overshoot past full scale that a magnitude saturated to
// INT32_MAX could not.
static __inline long EmuPeakCentiDb(double mag) {
    double db;
    if (mag <= 0.0) return EMUSBK_PEAK_SILENT;
    db = 20.0 * log10(mag / 2147483648.0);
    if (db <= -1000.0) return EMUSBK_PEAK_SILENT;
    if (db > (double)EMUSBK_PEAK_MAX_CDB / 100.0) return EMUSBK_PEAK_MAX_CDB;
    return (long)(db * 100.0);
}

#ifdef __cplusplus
}
#endif

#endif /* EMUSBK_STRIP_DSP_H */
