// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_tip.c - a tooltip appears only once the mouse is still.
//
// See emusbk_panel_tip.h for the rule. Windows' tooltip starts its delay
// when the pointer ENTERS a tool and does not restart it for moves inside
// it, so a pointer drifting across a button (or across the Router's grid,
// one tool for every cell) got its tip while still moving. Here:
//
//   - each tooltip's own first delay is set out of reach (TIP_NATIVE_OFF_MS);
//   - a mouse hook on the panel's window thread restarts one timer on every
//     move to a new point; a button or the wheel stops it, as a click hides
//     a tip;
//   - when the timer fires, the mouse has been still EMU_TIP_INITIAL_MS: the
//     tooltip with a tool under the pointer (TTM_HITTEST) shows it
//     (TTM_POPUP). A tool with no text (a Router header, the mixer between
//     names) shows nothing, as before.
//
// The panel has ONE window thread (its workers make no windows), so the
// state is plain statics. A tooltip made on another thread is not shown
// by this timer; its own delay then applies.
#include "emusbk_panel_tip.h"

#include <limits.h>
#include <string.h>

#define TIP_MAX           16
#define TIP_NATIVE_OFF_MS 30000   // the tooltip's own first delay, out of reach

static HWND     g_tips[TIP_MAX];
static HHOOK    g_hook;
static DWORD    g_thread;
static UINT_PTR g_still;                        // the thread timer, 0 = none
static POINT    g_last = { LONG_MIN, LONG_MIN };

static void CALLBACK TipStillProc(HWND hwnd, UINT msg, UINT_PTR id, DWORD t) {
    (void)hwnd; (void)msg; (void)t;
    KillTimer(NULL, id);
    g_still = 0;
    // A drag (a fader, a column divider) holds the capture: no tips over it.
    if (GetCapture() || GetKeyState(VK_LBUTTON) < 0 ||
        GetKeyState(VK_RBUTTON) < 0 || GetKeyState(VK_MBUTTON) < 0) return;
    POINT pt;
    if (!GetCursorPos(&pt)) return;
    HWND under = WindowFromPoint(pt);
    if (!under || GetWindowThreadProcessId(under, NULL) != g_thread) return;
    POINT cpt = pt;
    ScreenToClient(under, &cpt);
    for (int i = 0; i < TIP_MAX; i++) {
        HWND tip = g_tips[i];
        if (!tip) continue;
        if (!IsWindow(tip)) { g_tips[i] = NULL; continue; }
        TTHITTESTINFOW ht;
        memset(&ht, 0, sizeof(ht));
        ht.hwnd       = under;
        ht.pt         = cpt;
        ht.ti.cbSize  = sizeof(ht.ti);
        if (!SendMessageW(tip, TTM_HITTESTW, 0, (LPARAM)&ht)) continue;
        if (!IsWindowVisible(tip)) SendMessageW(tip, TTM_POPUP, 0, 0);
        return;
    }
}

static LRESULT CALLBACK TipMouseHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && lp) {
        const MOUSEHOOKSTRUCT* m = (const MOUSEHOOKSTRUCT*)lp;
        switch (wp) {
        case WM_MOUSEMOVE:
        case WM_NCMOUSEMOVE:
            // Windows sends a move with no movement when a window under
            // the pointer changes (a tip showing, a repaint): not a move.
            if (m->pt.x != g_last.x || m->pt.y != g_last.y) {
                g_last  = m->pt;
                g_still = SetTimer(NULL, g_still, EMU_TIP_INITIAL_MS, TipStillProc);
            }
            break;
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        case WM_NCLBUTTONDOWN: case WM_NCRBUTTONDOWN: case WM_NCMBUTTONDOWN:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
            // A click hides a tip and it stays hidden until the pointer
            // moves on; the wheel moves what is under a still pointer.
            if (g_still) { KillTimer(NULL, g_still); g_still = 0; }
            g_last = m->pt;
            break;
        default:
            break;
        }
    }
    return CallNextHookEx(g_hook, code, wp, lp);
}

// Joins the list; 0 when it cannot (no hook, another thread, the list full).
static int TipJoin(HWND tip) {
    if (!g_hook) {
        g_thread = GetCurrentThreadId();
        g_hook   = SetWindowsHookExW(WH_MOUSE, TipMouseHook, NULL, g_thread);
        if (!g_hook) return 0;
    }
    if (GetCurrentThreadId() != g_thread) return 0;
    for (int i = 0; i < TIP_MAX; i++)
        if (g_tips[i] == tip) return 1;
    for (int i = 0; i < TIP_MAX; i++) {
        if (!g_tips[i] || !IsWindow(g_tips[i])) { g_tips[i] = tip; return 1; }
    }
    return 0;
}

void PanelTipDelays(HWND tip) {
    if (!tip) return;
    // A tooltip this timer cannot show keeps a delay of its own: the same
    // EMU_TIP_INITIAL_MS, counted Windows' way (from entering the tool).
    const int joined = TipJoin(tip);
    SendMessageW(tip, TTM_SETDELAYTIME, TTDT_INITIAL,
                 MAKELPARAM(joined ? TIP_NATIVE_OFF_MS : EMU_TIP_INITIAL_MS, 0));
    SendMessageW(tip, TTM_SETDELAYTIME, TTDT_RESHOW, MAKELPARAM(EMU_TIP_RESHOW_MS, 0));
}
