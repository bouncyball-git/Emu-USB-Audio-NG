// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_resampler_ring.h — fixed-capacity interleaved-stereo FIFO for
// the resamplers' output queues (both backends).
//
// The queues used to be std::vector<double> with a pop cursor: every
// push resized the vector and every few pops erased the consumed prefix,
// which is a reallocation and a memmove on the mixer's cadence thread
// (audit Phase 1). This ring is allocated ONCE at open and the push/pop
// path never touches the allocator again.
//
// Capacity is the stall bound the vectors enforced by erasing: a
// consumer that has not popped for longer than the ring holds loses the
// oldest audio, which after a stall is the right audio to lose.
#pragma once

#include <vector>
#include <stddef.h>

struct EmusbkStereoRing {
    std::vector<double> buf;     // cap * 2 doubles, interleaved L R
    size_t              cap;     // frames
    size_t              rd;      // oldest frame
    size_t              count;   // frames queued

    EmusbkStereoRing() : cap(0), rd(0), count(0) {}

    // The only allocation. False on bad_alloc.
    bool init(size_t frames) {
        try { buf.assign(frames * 2, 0.0); } catch (...) { return false; }
        cap = frames; rd = 0; count = 0;
        return true;
    }

    size_t queued() const { return count; }

    // Append one frame; a full ring drops its oldest frame.
    void push(double l, double r) {
        if (count == cap) {
            if (++rd == cap) rd = 0;
            count--;
        }
        size_t w = rd + count;
        if (w >= cap) w -= cap;
        buf[w * 2]     = l;
        buf[w * 2 + 1] = r;
        count++;
    }

    // Copy out up to `frames`; returns how many.
    int pop(double* out, int frames) {
        size_t n = (size_t)frames < count ? (size_t)frames : count;
        size_t i = rd;
        for (size_t f = 0; f < n; f++) {
            out[f * 2]     = buf[i * 2];
            out[f * 2 + 1] = buf[i * 2 + 1];
            if (++i == cap) i = 0;
        }
        rd = i;
        count -= n;
        return (int)n;
    }
};

// How much output to hold, from the destination rate: one second. The
// hub drains a converter every period, but a push can be as large as
// half a ring after a lap (EMU_VRING_FRAMES / 2) and the servo
// ground-truth test (srctest) pushes half a second per simulated tick
// on top of its cushion - at half a second of capacity that overwrote
// the cushion every tick and the servo could never lock. One second
// holds both with margin; the old growing vector allowed two, which
// was a bound on a stall, not a working depth.
static inline size_t EmusbkRingFramesForRate(double dst_rate) {
    size_t f = (size_t)dst_rate;
    return f < 32768 ? 32768 : f;
}
