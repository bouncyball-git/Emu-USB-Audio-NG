// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_resampler.cpp — r8brain-free-src backend for the mixer's SRC
// interface (see emusbk_resampler.h).
//
// r8brain is header-only C++ (third_party/r8brain, MIT). One
// CDSPResampler24 instance per channel; the class compensates its own
// latency internally, so streaming is a plain push/process loop.

#include "emusbk_resampler.h"
#include "emusbk_resampler_ring.h"

#include <vector>
#include <stddef.h>

// r8brain triggers benign /W4 noise; keep OUR code at /W4 /WX and relax
// only the vendored headers.
#pragma warning(push, 1)
#include "../third_party/r8brain/CDSPResampler.h"
#pragma warning(pop)

namespace {
const int kMaxPushFrames = 4096;   // per-call input cap (CDSPResampler aMaxInLen)

// Rates arrive from a producer's published shared state, so they are only
// as trustworthy as whatever process wrote that state. Anything outside
// the plausible audio range is refused rather than handed to r8brain,
// which would size its filters from it.
const double kRateMin = 1000.0;
const double kRateMax = 768000.0;

// The output queue is a fixed ring sized at open (emusbk_resampler_ring.h):
// the stall bound the old growing vector enforced by erasing is now the
// ring's capacity, and the push/pop path no longer allocates.
}

// Variable-ratio backend, implemented in emusbk_resampler_var.cpp. Kept
// in its own translation unit because it shares nothing with r8brain —
// see the header comment there for why it is not built on r8brain's
// internal filter bank.
struct EmusbkResamplerVar;
extern "C" {
EmusbkResamplerVar* ResamplerVarOpen(double src_rate, double dst_rate);
int  ResamplerVarSetStep(EmusbkResamplerVar* v, double dst_over_src);
void ResamplerVarReset(EmusbkResamplerVar* v);
void ResamplerVarPushInt32Stereo(EmusbkResamplerVar* v, const LONG* il, int frames);
int  ResamplerVarQueuedFrames(EmusbkResamplerVar* v);
int  ResamplerVarPopStereo(EmusbkResamplerVar* v, double* out, int frames);
void ResamplerVarClose(EmusbkResamplerVar* v);
}

struct EmusbkResampler {
    EmusbkSrcBackend      backend;
    EmusbkResamplerVar*   var;          // set iff backend == ..._VAR
    r8b::CDSPResampler24* ch[2];        // L, R  (fixed backend)
    std::vector<double>   in_l, in_r;   // deinterleave scratch
    EmusbkStereoRing      queue;        // interleaved stereo output, dst rate
};

extern "C" EmusbkResampler* ResamplerOpenEx(EmusbkSrcBackend backend,
                                            double src_rate, double dst_rate) {
    if (src_rate < kRateMin || src_rate > kRateMax ||
        dst_rate < kRateMin || dst_rate > kRateMax) return nullptr;

    if (backend == EMUSBK_SRC_R8BRAIN_VAR) {
        // Near-unity only; ResamplerVarOpen enforces the +/-200 ppm
        // window and returns NULL outside it. Note that equal rates are
        // LEGAL here, unlike the fixed path: a drift servo opens at
        // nominal 1:1 and then walks the ratio away from it.
        EmusbkResampler* rs = new (std::nothrow) EmusbkResampler();
        if (!rs) return nullptr;
        rs->backend = EMUSBK_SRC_R8BRAIN_VAR;
        rs->ch[0] = rs->ch[1] = nullptr;
        rs->var = ResamplerVarOpen(src_rate, dst_rate);
        if (!rs->var) { delete rs; return nullptr; }
        return rs;
    }

    if (src_rate <= 0.0 || dst_rate <= 0.0 || src_rate == dst_rate) return nullptr;
    EmusbkResampler* rs = new (std::nothrow) EmusbkResampler();
    if (!rs) return nullptr;
    rs->backend = EMUSBK_SRC_R8BRAIN;
    rs->var = nullptr;
    rs->ch[0] = rs->ch[1] = nullptr;
    try {
        rs->ch[0] = new r8b::CDSPResampler24(src_rate, dst_rate, kMaxPushFrames);
        rs->ch[1] = new r8b::CDSPResampler24(src_rate, dst_rate, kMaxPushFrames);
        rs->in_l.resize(kMaxPushFrames);
        rs->in_r.resize(kMaxPushFrames);
    } catch (...) {
        ResamplerClose(rs);
        return nullptr;
    }
    if (!rs->queue.init(EmusbkRingFramesForRate(dst_rate))) {
        ResamplerClose(rs);
        return nullptr;
    }
    return rs;
}

extern "C" EmusbkResampler* ResamplerOpen(double src_rate, double dst_rate) {
    return ResamplerOpenEx(EMUSBK_SRC_DEFAULT, src_rate, dst_rate);
}

extern "C" int ResamplerSetRatio(EmusbkResampler* rs, double dst_over_src) {
    // Fixed-ratio backends cannot retune. Report it rather than pretend;
    // the caller is a control loop and needs to know its correction is
    // not being applied.
    if (!rs || rs->backend != EMUSBK_SRC_R8BRAIN_VAR || !rs->var) return -1;
    return ResamplerVarSetStep(rs->var, dst_over_src);
}

extern "C" int ResamplerReset(EmusbkResampler* rs) {
    if (!rs || rs->backend != EMUSBK_SRC_R8BRAIN_VAR || !rs->var) return -1;
    ResamplerVarReset(rs->var);
    return 0;
}

extern "C" void ResamplerPushInt32Stereo(EmusbkResampler* rs,
                                         const LONG* interleaved, int frames) {
    if (!rs || !interleaved || frames <= 0) return;
    if (rs->backend == EMUSBK_SRC_R8BRAIN_VAR) {
        ResamplerVarPushInt32Stereo(rs->var, interleaved, frames);
        return;
    }
    // Nothing below allocates: the scratch and the output ring were sized
    // at open, and CDSPResampler24 works out of buffers it built then.
    // This runs on the mixer's cadence thread, which is why that matters.
    while (frames > 0) {
        int n = frames < kMaxPushFrames ? frames : kMaxPushFrames;
        for (int f = 0; f < n; f++) {
            rs->in_l[(size_t)f] = (double)interleaved[f * 2];
            rs->in_r[(size_t)f] = (double)interleaved[f * 2 + 1];
        }
        double* out_l = nullptr;
        double* out_r = nullptr;
        int nl = rs->ch[0]->process(rs->in_l.data(), n, out_l);
        int nr = rs->ch[1]->process(rs->in_r.data(), n, out_r);
        // Identical per-channel configs produce identical output counts;
        // guard with min anyway. A stalled consumer loses the oldest
        // frames to the ring's overwrite, as it lost them to the erase.
        int no = nl < nr ? nl : nr;
        for (int f = 0; f < no; f++) {
            rs->queue.push(out_l[f], out_r[f]);
        }
        interleaved += (size_t)n * 2;
        frames      -= n;
    }
}

extern "C" int ResamplerQueuedFrames(EmusbkResampler* rs) {
    if (!rs) return 0;
    if (rs->backend == EMUSBK_SRC_R8BRAIN_VAR) return ResamplerVarQueuedFrames(rs->var);
    return (int)rs->queue.queued();
}

extern "C" int ResamplerPopStereo(EmusbkResampler* rs, double* out, int frames) {
    if (!rs || !out || frames <= 0) return 0;
    if (rs->backend == EMUSBK_SRC_R8BRAIN_VAR)
        return ResamplerVarPopStereo(rs->var, out, frames);
    return rs->queue.pop(out, frames);
}


extern "C" void ResamplerClose(EmusbkResampler* rs) {
    if (!rs) return;
    if (rs->var) ResamplerVarClose(rs->var);
    delete rs->ch[0];
    delete rs->ch[1];
    delete rs;
}
