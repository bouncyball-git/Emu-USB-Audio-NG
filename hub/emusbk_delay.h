// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_delay.h - a box's OUTPUT DELAY (owner, 2026-10-30): the mixer's
// audio to one box held back by a set time, for speakers at different
// distances or in different rooms.
//
// A delay line per output, AFTER the converter and the servo's ring: the
// servo keeps steering the backlog it always did, and this only shifts what
// leaves. Allocated whole when the output opens (EMU_DELAY_MAX_US at its
// rate), so a delay set later is a number, not an allocation on the audio
// thread. Written on EVERY period, delayed or not, so turning a delay on
// reads real history rather than whatever the buffer last held.
//
// A change FADES: ~5 ms down on the old delay, the jump, ~5 ms up on the
// new one - a short dip instead of a click. The wanted delay is a LONG the
// supervisor sets; the audio thread is the only one that touches the rest.
//
// NOTHING IS PLAYED TWICE (owner, 2026-10-30). A longer delay jumps back
// to audio the box has already played; replaying it was a stutter - the
// last stretch heard again. Frames at or before the last one played come
// out as SILENCE instead, so an increase is a pause of the added time and
// the music then continues where it was, later; the fade-in waits for it.
// A shorter delay skips ahead, which no delay can avoid.
//
// The stored figure is the box's applied delay in microseconds
// (EMUSBK_REG_OUTDELAY_W, written by the model from the panel's time or
// distance; the conversions live there, not here).

#ifndef EMUSBK_DELAY_H
#define EMUSBK_DELAY_H

#include <stdlib.h>
#include <string.h>
#include "../engine/emusbk_os.h"

#define EMU_DELAY_MAX_US    1500000      // 1.5 s: 515 m of sound at 20 C
#define EMU_DELAY_FADE_DIV  200          // the fade: 1/200 s = 5 ms

typedef struct EmuDelayLine {
    LONG*          buf;       // interleaved stereo int32, cap frames
    long           cap;       // frames
    long           w;         // next frame written
    long           cur;       // delay in force, frames
    volatile LONG  want;      // delay asked for, frames (supervisor)
    long           fade_len;  // frames per fade half
    long           fade;      // frames left in the current half
    int            phase;     // 0 steady, 1 fading out, 2 fading in
    long long      wabs;      // frames written since open (never wraps in practice)
    long long      played;    // absolute frame last played; -1 = none yet
    int            gap;       // the last frame was an increase's silence
} EmuDelayLine;

// Room for EMU_DELAY_MAX_US at `rate` plus one period. 0 on no memory -
// the output then plays undelayed (EmuDelayProcess is a no-op).
static __inline int EmuDelayOpen(EmuDelayLine* d, int rate, long period) {
    memset(d, 0, sizeof(*d));
    if (rate <= 0) return 0;
    const long cap = (long)(((long long)rate * EMU_DELAY_MAX_US) / 1000000) + period + 1;
    d->buf = (LONG*)calloc((size_t)cap * 2, sizeof(LONG));
    if (!d->buf) return 0;
    d->cap      = cap;
    d->fade_len = rate / EMU_DELAY_FADE_DIV > 0 ? rate / EMU_DELAY_FADE_DIV : 1;
    d->played   = -1;
    return 1;
}

static __inline void EmuDelayClose(EmuDelayLine* d) {
    free(d->buf);
    memset(d, 0, sizeof(*d));
}

// Frames for `us` at `rate`, rounded, within what the line holds.
static __inline long EmuDelayFrames(const EmuDelayLine* d, unsigned long us, int rate) {
    if (!d->buf || rate <= 0) return 0;
    if (us > EMU_DELAY_MAX_US) us = EMU_DELAY_MAX_US;
    long f = (long)(((long long)us * rate + 500000) / 1000000);
    if (f > d->cap - 1) f = d->cap - 1;
    return f < 0 ? 0 : f;
}

// The audio thread: `io` (frames of interleaved stereo) in, delayed out.
static __inline void EmuDelayProcess(EmuDelayLine* d, LONG* io, long frames) {
    if (!d->buf) return;
    const long want = (long)InterlockedCompareExchange(&d->want, 0, 0);
    for (long f = 0; f < frames; f++) {
        const long w = d->w;
        d->buf[(size_t)w * 2]     = io[(size_t)f * 2];
        d->buf[(size_t)w * 2 + 1] = io[(size_t)f * 2 + 1];
        if (d->phase == 0 && want != d->cur) {
            d->phase = 1;
            d->fade  = d->fade_len;
        } else if (d->phase == 2 && d->gap && want != d->cur) {
            // Changed again inside an increase's silence: nothing is playing
            // to fade, so the new delay takes over at once.
            d->cur = (want >= 0 && want < d->cap) ? want : 0;
        }
        long r = w - d->cur;
        if (r < 0) r += d->cap;
        // Already played (an increase jumped back over it): silence.
        const long long rabs = d->wabs - d->cur;
        d->gap = (rabs <= d->played);
        LONG l = 0, rr = 0;
        if (!d->gap) {
            l  = d->buf[(size_t)r * 2];
            rr = d->buf[(size_t)r * 2 + 1];
            d->played = rabs;
        }
        if (d->phase == 2 && d->gap) {
            // The fade-in waits for the music to come back.
        } else if (d->phase != 0) {
            // Down on the old delay, up on the new: gain from 1 to 0, then 0 to 1.
            const double g = (d->phase == 1)
                ? (double)d->fade / (double)d->fade_len
                : 1.0 - (double)d->fade / (double)d->fade_len;
            l  = (LONG)((double)l  * g);
            rr = (LONG)((double)rr * g);
            if (--d->fade <= 0) {
                if (d->phase == 1) {
                    d->cur   = (want >= 0 && want < d->cap) ? want : 0;
                    d->phase = 2;
                    d->fade  = d->fade_len;
                } else {
                    d->phase = 0;
                }
            }
        }
        io[(size_t)f * 2]     = l;
        io[(size_t)f * 2 + 1] = rr;
        d->w = (w + 1 < d->cap) ? w + 1 : 0;
        d->wabs++;
    }
}

#endif // EMUSBK_DELAY_H
