// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_tip.h - how long the panel's tooltips wait.
//
// One timing for every tooltip in the panel (owner, 2026-12-07; 2026-12-08):
//
//   - the first appears once the mouse has been STILL for 1 s (2 s was
//     tried and read as too long). Every move starts the count again
//     (owner: "if I move the cursor don't count those 2 secs, only if the
//     cursor is still"). Windows' own delay cannot do
//     that - it counts from entering a tool, moves within it or not - so
//     the panel counts itself (emusbk_panel_tip.c: a mouse hook on the
//     panel's window thread and a timer) and the tooltip's own delay is set
//     out of reach;
//   - one that follows another shown a moment ago, 100 ms (the tooltip's
//     own reshow delay).
//
// How long a tip STAYS up is each tooltip's own (TTDT_AUTOPOP beside it):
// a paragraph needs longer than a word.
//
// The Router's grid and the mixer's names are ONE tool each, so the
// tooltip never sees a move between cells; each waits EMU_TIP_RESHOW_MS by
// a timer of its own (MATRIX_TIP_TIMER, MIXER_TIP_TIMER).
#pragma once

#include <windows.h>
#include <commctrl.h>

#define EMU_TIP_INITIAL_MS 1000   // the mouse still this long: the first tip
#define EMU_TIP_RESHOW_MS  100    // before the next, moving from one to another

#ifdef __cplusplus
extern "C" {
#endif

// Every tooltip the panel makes calls this once, on the panel's window
// thread: the timing above, and the tooltip joins the ones the stillness
// timer shows.
void PanelTipDelays(HWND tip);

#ifdef __cplusplus
}
#endif
