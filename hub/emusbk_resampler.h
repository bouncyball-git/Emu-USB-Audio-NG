// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_resampler.h — swappable sample-rate-converter interface for the
// mixer bus (README: "Mixer engine — numeric design").
//
// Contract: push interleaved STEREO int32 frames at the source rate,
// pop interleaved stereo DOUBLE frames at the destination (bus) rate.
// Samples keep int32 magnitude in the double domain (no normalisation)
// so the mixer can sum sources and saturate back to int32 directly.
//
// Backend v1: r8brain-free-src (third_party/r8brain, MIT) via
// CDSPResampler24 — reference quality, 24-bit precision profile, which
// matches the E-mu hardware exactly.
//
// Backend v2 (planned, EMUSBK_SRC_R8BRAIN_VAR): the same library's
// CDSPFracDelayFilterBank with a settable step, for multi-destination
// drift compensation where the ratio moves continuously by parts per
// million. r8brain's CDSPResampler fixes its ratio at construction and
// so cannot serve that case. A speex tier was considered and rejected
// on quality grounds — see docs/multidest-plan.md.
//
// Not thread-safe per instance; each instance is owned by one cadence
// thread (the mixer consumer's fill path).

#pragma once

#define WIN32_LEAN_AND_MEAN
#include "../engine/emusbk_os.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EmusbkResampler EmusbkResampler;

// Which converter to build. The two call sites have DIFFERENT
// requirements, and picking wrongly is not a quality trade-off but a
// non-functioning converter: the mixer needs an arbitrary fixed ratio,
// the multi-destination servo needs a near-unity ratio it can move.
// Callers ask for a capability, not a brand.
typedef enum {
    EMUSBK_SRC_DEFAULT = 0,       // caller has no preference -> fixed
    EMUSBK_SRC_R8BRAIN,           // fixed ratio, arbitrary rates
    EMUSBK_SRC_R8BRAIN_VAR        // variable ratio, near-unity only
} EmusbkSrcBackend;

// Create a stereo converter src_rate -> dst_rate. Returns NULL on
// failure or when the rates are equal (equal rates need no converter).
EmusbkResampler* ResamplerOpen(double src_rate, double dst_rate);

// As ResamplerOpen, but selects the backend explicitly. A VAR backend
// additionally requires the rates to be within the near-unity window
// (see ResamplerSetRatio) and returns NULL otherwise.
EmusbkResampler* ResamplerOpenEx(EmusbkSrcBackend backend,
                                 double src_rate, double dst_rate);

// Retune a variable-ratio converter, preserving filter state so the
// change is inaudible. `dst_over_src` is the NEW output/input ratio.
//
// Clamped to +/-200 ppm of the ratio the converter was opened with:
// the drift servo never needs more, and clamping means a bad clock
// measurement can never turn into audible pitch error. Returns 0 on
// success, non-zero if the backend is fixed-ratio or the ratio is out
// of range. Safe to call between blocks only, never mid-push.
int ResamplerSetRatio(EmusbkResampler* rs, double dst_over_src);

// Variable-ratio backend: back to the state at open - ratio nominal,
// read position at a whole sample, history zeros, nothing queued. For a
// converter coming back into use after it was bypassed (a hardware-synced
// aggregate member losing sync): what it held is audio from before the
// bypass. Call it on the thread that pushes and pops. 0, or -1 for a
// fixed-ratio backend.
int ResamplerReset(EmusbkResampler* rs);

// Push `frames` interleaved stereo int32 frames; converted output
// accumulates in an internal queue.
void ResamplerPushInt32Stereo(EmusbkResampler* rs,
                              const LONG* interleaved, int frames);

// Converted frames currently queued (at dst rate).
int  ResamplerQueuedFrames(EmusbkResampler* rs);

// Pop up to `frames` interleaved stereo double frames into out.
// Returns the number of frames actually popped.
int  ResamplerPopStereo(EmusbkResampler* rs, double* out, int frames);

void ResamplerClose(EmusbkResampler* rs);

#ifdef __cplusplus
}
#endif
