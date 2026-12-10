// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_clock_retry.h - when a routed aggregate's clock-only member that
// failed is tried again.
//
// A route into an aggregate plays one member and runs every other member
// silent at the same rate, so the clock master always streams and its
// S/PDIF keeps the slaves locked (an aggregate is one device). Three paths
// do that: the hub's `Mixer Out -> aggregate` (a silent HubDest), a
// virtual endpoint's direct route (the ASIO DLL, inside a DAW) and a
// bridge's direct route (the hub service). This is the one rule all three
// follow when such a member fails.
//
// A FAILED CLOCK MEMBER IS CLOSED ALONE AND RETRIED ON A SLOW TIMER. The
// member that plays is left running: it is the audio, and the failure is
// on a box that only carries silence. It used to be retried on the next
// supervisor tick (the hub) or to reopen the whole route (the virtual and
// the bridge), so a faulty box whose stream dies right after it opens
// either cost the playing pair a gap twice a second, or - when the faulty
// box is the master - restarted its S/PDIF twice a second and made the
// playing slave relock each time.
//
// The wait starts at EMU_CLOCK_RETRY_FIRST_MS and doubles to
// EMU_CLOCK_RETRY_MAX_MS while the member keeps failing. A member that ran
// for EMU_CLOCK_HEALTHY_MS before it failed starts again from the first
// wait: that was one fault, not a faulty box. A box that is not connected
// counts as failing too (the direct routes look for it again on the same
// timer), so a replugged member is back within EMU_CLOCK_RETRY_MAX_MS.
//
// A BUSY box is not a fault (EmuClockRetryBusy): another owner holds it -
// typically a route being handed over, which lets go within a tick - and a
// refused open restarted nothing. It is tried again on the next tick, and
// its wait does not grow.
//
// Plain arithmetic on a millisecond clock (EmuTickMs), so it builds
// wherever the hub does.
#ifndef EMUSBK_CLOCK_RETRY_H
#define EMUSBK_CLOCK_RETRY_H

#define EMU_CLOCK_RETRY_FIRST_MS   2000u
#define EMU_CLOCK_RETRY_MAX_MS    16000u
#define EMU_CLOCK_HEALTHY_MS      30000u

#ifdef _MSC_VER
#define EMU_CLOCK_RETRY_INLINE static __inline
#else
#define EMU_CLOCK_RETRY_INLINE static inline
#endif

typedef struct EmuClockRetry {
    unsigned long long opened_at;   // when it last opened; 0 = not running
    unsigned long long retry_at;    // not tried again before this
    unsigned int       wait_ms;     // the wait its last failure earned
} EmuClockRetry;

// A member the route has just taken on: due at once.
EMU_CLOCK_RETRY_INLINE void EmuClockRetryReset(EmuClockRetry* r) {
    r->opened_at = 0;
    r->retry_at  = 0;
    r->wait_ms   = 0;
}

// It opened and is running.
EMU_CLOCK_RETRY_INLINE void EmuClockRetryOpened(EmuClockRetry* r, unsigned long long now) {
    r->opened_at = now ? now : 1;
}

// It ended, would not open, or is not connected: schedule the next try.
EMU_CLOCK_RETRY_INLINE void EmuClockRetryFailed(EmuClockRetry* r, unsigned long long now) {
    if (r->opened_at && now - r->opened_at >= EMU_CLOCK_HEALTHY_MS) {
        r->wait_ms = EMU_CLOCK_RETRY_FIRST_MS;
    } else if (r->wait_ms == 0) {
        r->wait_ms = EMU_CLOCK_RETRY_FIRST_MS;
    } else {
        r->wait_ms = (r->wait_ms >= EMU_CLOCK_RETRY_MAX_MS / 2)
                         ? EMU_CLOCK_RETRY_MAX_MS : r->wait_ms * 2;
    }
    r->retry_at  = now + r->wait_ms;
    r->opened_at = 0;
}

// Its open was refused because another owner holds the box: due again at
// once, the wait it had earned kept as it was.
EMU_CLOCK_RETRY_INLINE void EmuClockRetryBusy(EmuClockRetry* r, unsigned long long now) {
    r->retry_at  = now;
    r->opened_at = 0;
}

// May it be tried now?
EMU_CLOCK_RETRY_INLINE int EmuClockRetryDue(const EmuClockRetry* r, unsigned long long now) {
    return now >= r->retry_at;
}

#endif // EMUSBK_CLOCK_RETRY_H
