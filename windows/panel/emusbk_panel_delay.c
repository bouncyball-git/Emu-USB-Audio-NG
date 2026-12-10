// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_delay.c - "Output delay..." on a device's menu (owner,
// 2026-10-30): the mixer's audio to one box held back, for speakers at
// different distances or in other rooms.
//
// Two fields, Delay (ms) and Distance (m or ft), TIED in both modes: edit
// either and the other follows - the time sound takes to cover the distance
// at the room's temperature. What they MEAN depends on the mode:
//   Time                 the box's own delay; the delay is stored.
//   Time-align speakers  this box's speaker-to-listener distance, the main
//                        input (the delay beside it is its travel time); the
//                        distance is stored, and the model aligns every such
//                        box on the farthest (EMU_DELAY_MODE_LISTENER).
// Switching modes keeps the numbers on screen; only their meaning changes.
//
// The panel only edits the box's setting; the model turns it into the
// applied microseconds the hub reads (OutDelay* in model/emusbk_model.h,
// the one place time and distance meet), and the hub's delay line plays it
// (hub/emusbk_delay.h). Values are held CANONICAL - microseconds in Time,
// millimetres in Time-align - and only displayed in ms, metres or feet, so
// switching units back and forth never drifts.

#include "emusbk_panel_internal.h"
#include "emusbk_panel_resource.h"

#include <commctrl.h>   // SetWindowSubclass: the fields' key filter
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct DlyCtx {
    PanelState*   st;
    wchar_t       hw_key[40];
    wchar_t       label[64];
    int           listener;        // 0 Time, 1 Time-align speakers
    unsigned long us;              // Time: the delay, canonical
    unsigned long mm;              // Time-align: speaker to listener, canonical
    int           imperial;
    int           temp_c10;
    int           temp_c10_open;   // as the dialog opened: stored on OK only if moved
    int           value_ok, temp_ok;   // always 1 now: the fields hold only valid numbers
    int           quiet;           // setting text ourselves: ignore EN_CHANGE
    wchar_t       good[3][32];     // each field's last valid text (DlyField)
} DlyCtx;

#define MM_PER_FT 304.8
#define NBSP      L"\x00A0"        // a number and its unit never split

static wchar_t* DlyGood(DlyCtx* c, int id) {
    return c->good[id == IDC_DLY_VALUE ? 0 : id == IDC_DLY_DIST ? 1 : 2];
}

static void DlySetText(HWND h, int id, const wchar_t* t, DlyCtx* c) {
    c->quiet++;
    SetDlgItemTextW(h, id, t);
    if (id == IDC_DLY_VALUE || id == IDC_DLY_DIST || id == IDC_DLY_TEMP) {
        wcsncpy_s(DlyGood(c, id), _countof(c->good[0]), t, _TRUNCATE);
    }
    c->quiet--;
}

// THE FIELDS TAKE ONLY NUMBERS (owner, 2026-10-30). Typing is filtered
// here: digits, one decimal mark (. or ,), and a minus first in the
// temperature (`ref` 1); nothing else reaches the field.
static LRESULT CALLBACK DlyEditProc(HWND e, UINT msg, WPARAM wp, LPARAM lp,
                                    UINT_PTR id, DWORD_PTR ref) {
    if (msg == WM_CHAR) {
        const wchar_t ch = (wchar_t)wp;
        if (ch < 32 || (ch >= L'0' && ch <= L'9')) {
            // control keys (backspace, copy, paste...) and digits
        } else if (ch == L'.' || ch == L',' || ch == L'-') {
            wchar_t t[64];
            GetWindowTextW(e, t, (int)_countof(t));
            DWORD s0 = 0, s1 = 0;
            SendMessageW(e, EM_GETSEL, (WPARAM)&s0, (LPARAM)&s1);
            // What stays outside the selection the key replaces.
            int mark = 0, minus = 0;
            for (DWORD i = 0; t[i]; i++) {
                if (i >= s0 && i < s1) continue;
                if (t[i] == L'.' || t[i] == L',') mark = 1;
                if (t[i] == L'-') minus = 1;
            }
            const int ok = (ch == L'-') ? (ref == 1 && s0 == 0 && !minus) : !mark;
            if (!ok) { MessageBeep(MB_OK); return 0; }
        } else {
            MessageBeep(MB_OK);
            return 0;
        }
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(e, DlyEditProc, id);
    }
    return DefSubclassProc(e, msg, wp, lp);
}

// ...and whatever still arrives - a paste - is put right on EN_CHANGE: text
// that is not a number goes back to the field's last good text, a number
// past a limit becomes the limit (`fmt` writes it). An empty or unfinished
// field ("", "-", ".") counts as 0 - *partial set, the temperature then
// keeps its value - until it is finished.
static double DlyField(HWND h, DlyCtx* c, int id, double lo, double hi,
                       const wchar_t* fmt, int* partial) {
    wchar_t t[64], n[64];
    GetDlgItemTextW(h, id, t, (int)_countof(t));
    *partial = 0;
    for (int pass = 0; pass < 2; pass++) {
        wcsncpy_s(n, _countof(n), t, _TRUNCATE);
        for (wchar_t* p = n; *p; p++) if (*p == L',') *p = L'.';   // either decimal mark
        if (!n[0] || !wcscmp(n, L"-") || !wcscmp(n, L".") || !wcscmp(n, L"-.")) {
            *partial = 1;
            if (pass == 0) wcsncpy_s(DlyGood(c, id), _countof(c->good[0]), t, _TRUNCATE);
            return 0.0;
        }
        wchar_t* e = NULL;
        double v = wcstod(n, &e);
        if (e && e != n && *e == 0) {
            if (v > hi || v < lo) {
                v = (v > hi) ? hi : lo;
                wchar_t lim[32];
                swprintf(lim, _countof(lim), fmt, v);
                DlySetText(h, id, lim, c);
                SendDlgItemMessageW(h, id, EM_SETSEL, 32767, 32767);
            } else if (pass == 0) {
                wcsncpy_s(DlyGood(c, id), _countof(c->good[0]), t, _TRUNCATE);
            }
            return v;
        }
        // Not a number: the last good text again, then read that.
        if (pass == 0) {
            MessageBeep(MB_OK);
            wcsncpy_s(t, _countof(t), DlyGood(c, id), _TRUNCATE);
            DlySetText(h, id, t, c);
            SendDlgItemMessageW(h, id, EM_SETSEL, 32767, 32767);
        }
    }
    *partial = 1;
    return 0.0;
}

static double DlyTempShown(const DlyCtx* c) {
    const double tc = (double)c->temp_c10 / 10.0;
    return c->imperial ? tc * 9.0 / 5.0 + 32.0 : tc;
}

static const wchar_t* DlyDistUnit(const DlyCtx* c) { return c->imperial ? L"ft" : L"m"; }

// Millimetres in the units chosen, for a field: "4.25" (m) / "13.94" (ft).
static void DlyFmtDistNum(const DlyCtx* c, unsigned long mm, wchar_t* out, size_t cch) {
    swprintf(out, cch, L"%.2f", c->imperial ? (double)mm / MM_PER_FT : (double)mm / 1000.0);
}

// ...and with its unit, for a sentence: "4.25 m".
static void DlyFmtDist(const DlyCtx* c, unsigned long mm, wchar_t* out, size_t cch) {
    wchar_t n[32];
    DlyFmtDistNum(c, mm, n, _countof(n));
    swprintf(out, cch, L"%ls" NBSP L"%ls", n, DlyDistUnit(c));
}

static unsigned long DlyMaxMm(const DlyCtx* c) {
    return OutDelayMmForUs(EMU_DELAY_MAX_US_MODEL, c->temp_c10);
}

// The two figures the fields show, whichever is canonical in this mode.
static unsigned long DlyShownUs(const DlyCtx* c) {
    return c->listener ? OutDelayUsForMm(c->mm, c->temp_c10) : c->us;
}
static unsigned long DlyShownMm(const DlyCtx* c) {
    return c->listener ? c->mm : OutDelayMmForUs(c->us, c->temp_c10);
}

static void DlyShowDelay(HWND h, DlyCtx* c) {
    wchar_t t[32];
    swprintf(t, _countof(t), L"%.2f", (double)DlyShownUs(c) / 1000.0);
    DlySetText(h, IDC_DLY_VALUE, t, c);
}

static void DlyShowDist(HWND h, DlyCtx* c) {
    wchar_t t[32];
    DlyFmtDistNum(c, DlyShownMm(c), t, _countof(t));
    DlySetText(h, IDC_DLY_DIST, t, c);
    DlySetText(h, IDC_DLY_DIST_UNIT, DlyDistUnit(c), c);
}

static void DlyShowTemp(HWND h, DlyCtx* c) {
    wchar_t t[32];
    swprintf(t, _countof(t), L"%.1f", DlyTempShown(c));
    DlySetText(h, IDC_DLY_TEMP, t, c);
    DlySetText(h, IDC_DLY_TEMPUNIT, c->imperial ? L"\x00B0" L"F" : L"\x00B0" L"C", c);
    c->temp_ok = 1;
}

// One line under the fields: what the setting does. Nothing about limits:
// the fields hold only valid numbers (DlyField).
static void DlyShowResult(HWND h, DlyCtx* c) {
    wchar_t t[400], d1[40], d2[40], tt[24];
    swprintf(tt, _countof(tt), L"%.1f" NBSP L"%ls", DlyTempShown(c),
             c->imperial ? L"\x00B0" L"F" : L"\x00B0" L"C");
    if (!c->listener) {
        swprintf(t, _countof(t), L"The mixer's audio reaches this box %.2f" NBSP L"ms later.",
                 (double)c->us / 1000.0);
    } else {
        // The farthest of the boxes being time-aligned, this one as edited.
        unsigned long far_mm = c->mm;
        wchar_t far_name[64];
        wcsncpy_s(far_name, _countof(far_name), L"this box", _TRUNCATE);
        int others = 0;
        for (int d = 0; d < c->st->m.n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
            wchar_t hk[40];
            DevHwKey(&c->st->m, d, hk, _countof(hk));
            if (!hk[0] || _wcsicmp(hk, c->hw_key) == 0) continue;
            int md = 0;
            unsigned long v = 0;
            if (!OutDelayGet(hk, &md, &v, NULL) || md != EMU_DELAY_MODE_LISTENER) continue;
            others++;
            if (v > far_mm) {
                far_mm = v;
                wcsncpy_s(far_name, _countof(far_name), c->st->m.dev_label[d], _TRUNCATE);
            }
        }
        DlyFmtDist(c, far_mm, d1, _countof(d1));
        DlyFmtDist(c, c->mm, d2, _countof(d2));
        // The labels are the same in both modes, so the line says what the
        // distance is measured between.
        const wchar_t* what = L"Distance: from this box's speaker to the listener.";
        if (!others) {
            swprintf(t, _countof(t), L"%ls No other box is time-aligned yet: give each box "
                     L"its speaker's distance. The farthest plays without delay and the "
                     L"nearer ones wait for it.", what);
        } else if (far_mm == c->mm) {
            swprintf(t, _countof(t), L"%ls This is the farthest speaker: no delay. The "
                     L"nearer ones wait for it.", what);
        } else {
            swprintf(t, _countof(t), L"%ls Farthest: %ls at %ls. This box, at %ls, waits "
                     L"%.2f" NBSP L"ms (at %ls).", what, far_name, d1, d2,
                     (double)OutDelayUsForMm(far_mm - c->mm, c->temp_c10) / 1000.0, tt);
        }
    }
    SetDlgItemTextW(h, IDC_DLY_RESULT, t);
}

// The Delay field changed: into the canonical figure; Distance follows.
static void DlyReadDelay(HWND h, DlyCtx* c) {
    int partial = 0;
    const double ms = DlyField(h, c, IDC_DLY_VALUE, 0.0,
                               (double)EMU_DELAY_MAX_US_MODEL / 1000.0, L"%.0f", &partial);
    const unsigned long us = (unsigned long)(ms * 1000.0 + 0.5);
    if (c->listener) c->mm = OutDelayMmForUs(us, c->temp_c10);
    else             c->us = us;
    DlyShowDist(h, c);
}

// The Distance field changed: into the canonical figure; Delay follows.
static void DlyReadDist(HWND h, DlyCtx* c) {
    int partial = 0;
    const double unit = c->imperial ? MM_PER_FT : 1000.0;
    const double v = DlyField(h, c, IDC_DLY_DIST, 0.0, (double)DlyMaxMm(c) / unit,
                              L"%.2f", &partial);
    const unsigned long m = (unsigned long)(v * unit + 0.5);
    if (c->listener) c->mm = m;
    else             c->us = OutDelayUsForMm(m, c->temp_c10);
    DlyShowDelay(h, c);
}

// The temperature changed: within -30..50 C (-22..122 F); an unfinished
// field keeps the one before.
static void DlyReadTemp(HWND h, DlyCtx* c) {
    int partial = 0;
    const double lo = c->imperial ? EMU_DELAY_TEMP_MIN / 10.0 * 9.0 / 5.0 + 32.0
                                  : EMU_DELAY_TEMP_MIN / 10.0;
    const double hi = c->imperial ? EMU_DELAY_TEMP_MAX / 10.0 * 9.0 / 5.0 + 32.0
                                  : EMU_DELAY_TEMP_MAX / 10.0;
    double v = DlyField(h, c, IDC_DLY_TEMP, lo, hi, L"%.1f", &partial);
    if (partial) return;
    if (c->imperial) v = (v - 32.0) * 5.0 / 9.0;
    int c10 = (int)(v * 10.0 + (v >= 0 ? 0.5 : -0.5));
    if (c10 < EMU_DELAY_TEMP_MIN) c10 = EMU_DELAY_TEMP_MIN;     // rounding at the edge
    if (c10 > EMU_DELAY_TEMP_MAX) c10 = EMU_DELAY_TEMP_MAX;
    c->temp_c10 = c10;
}

static INT_PTR CALLBACK DlyProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    DlyCtx* c = (DlyCtx*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        c = (DlyCtx*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)c);
        wchar_t info[200];
        swprintf(info, _countof(info), L"Holds back the mixer's audio to %ls - for "
                 L"speakers at different distances or in other rooms.",
                 c->label[0] ? c->label : L"this box");
        SetDlgItemTextW(h, IDC_DLY_INFO, info);
        // The key filter (DlyEditProc); 1 = a minus is allowed first.
        SetWindowSubclass(GetDlgItem(h, IDC_DLY_VALUE), DlyEditProc, 1, 0);
        SetWindowSubclass(GetDlgItem(h, IDC_DLY_DIST),  DlyEditProc, 2, 0);
        SetWindowSubclass(GetDlgItem(h, IDC_DLY_TEMP),  DlyEditProc, 3, 1);
        HWND u = GetDlgItem(h, IDC_DLY_UNITS);
        SendMessageW(u, CB_ADDSTRING, 0, (LPARAM)L"Metric (m, \x00B0" L"C)");
        SendMessageW(u, CB_ADDSTRING, 0, (LPARAM)L"Imperial (ft, \x00B0" L"F)");
        SendMessageW(u, CB_SETCURSEL, c->imperial ? 1 : 0, 0);
        CheckRadioButton(h, IDC_DLY_MODE_TIME, IDC_DLY_MODE_LISTEN,
                         c->listener ? IDC_DLY_MODE_LISTEN : IDC_DLY_MODE_TIME);
        DlyShowTemp(h, c);
        DlyShowDelay(h, c);
        DlyShowDist(h, c);
        c->value_ok = 1;
        DlyShowResult(h, c);
        return TRUE;
    }
    case WM_COMMAND:
        if (!c) return FALSE;
        switch (LOWORD(wp)) {
        case IDC_DLY_MODE_TIME:
        case IDC_DLY_MODE_LISTEN:
            // The numbers on screen stay; only their meaning changes. The
            // figure that becomes canonical is taken from what is shown.
            if (HIWORD(wp) == BN_CLICKED) {
                const int to = (LOWORD(wp) == IDC_DLY_MODE_LISTEN);
                if (to != c->listener && c->value_ok) {
                    if (to) c->mm = DlyShownMm(c);
                    else    c->us = DlyShownUs(c);
                }
                c->listener = to;
                DlyShowResult(h, c);
            }
            return TRUE;
        case IDC_DLY_VALUE:
            if (HIWORD(wp) == EN_CHANGE && !c->quiet) {
                DlyReadDelay(h, c);
                DlyShowResult(h, c);
            }
            return TRUE;
        case IDC_DLY_DIST:
            if (HIWORD(wp) == EN_CHANGE && !c->quiet) {
                DlyReadDist(h, c);
                DlyShowResult(h, c);
            }
            return TRUE;
        case IDC_DLY_TEMP:
            if (HIWORD(wp) == EN_CHANGE && !c->quiet) {
                DlyReadTemp(h, c);
                // The canonical figure stays; the field derived from it moves.
                if (c->temp_ok && c->value_ok) {
                    if (c->listener) DlyShowDelay(h, c);
                    else             DlyShowDist(h, c);
                }
                DlyShowResult(h, c);
            }
            return TRUE;
        case IDC_DLY_UNITS:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                c->imperial = (int)SendDlgItemMessageW(h, IDC_DLY_UNITS, CB_GETCURSEL, 0, 0) == 1;
                // Re-shown from the canonical figures, never re-parsed.
                if (c->value_ok) DlyShowDist(h, c);
                else DlySetText(h, IDC_DLY_DIST_UNIT, DlyDistUnit(c), c);
                if (c->temp_ok)  DlyShowTemp(h, c);
                DlyShowResult(h, c);
            }
            return TRUE;
        case IDC_DLY_CLEAR:
            // RESET: back to "no delay" in the dialog - Time, 0 - and the room
            // temperature back to its default (owner), and it stays open.
            // Nothing is stored until OK, so Cancel still undoes it. The
            // temperature is shared by every box: OK stores it for all.
            c->listener = 0;
            c->us = 0;
            c->mm = 0;
            c->temp_c10 = EMU_DELAY_TEMP_DEFAULT;
            CheckRadioButton(h, IDC_DLY_MODE_TIME, IDC_DLY_MODE_LISTEN, IDC_DLY_MODE_TIME);
            DlyShowTemp(h, c);
            DlyShowDelay(h, c);
            DlyShowDist(h, c);
            c->value_ok = 1;
            DlyShowResult(h, c);
            return TRUE;
        case IDOK:
            if (!c->value_ok || !c->temp_ok) { MessageBeep(MB_ICONWARNING); return TRUE; }
            OutDelaySetImperial(c->imperial);
            if (c->temp_c10 != c->temp_c10_open) OutDelaySetTempC10(&c->st->m, c->temp_c10);
            if (c->listener) {
                OutDelaySet(&c->st->m, c->hw_key, EMU_DELAY_MODE_LISTENER, c->mm);
            } else if (c->us == 0) {
                // No delay is no setting: the box drops out of the list, and
                // out of the time-aligned set if it was in it.
                OutDelayClear(&c->st->m, c->hw_key);
            } else {
                OutDelaySet(&c->st->m, c->hw_key, EMU_DELAY_MODE_TIME, c->us);
            }
            EndDialog(h, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            return TRUE;
        default:
            return FALSE;
        }
    default:
        return FALSE;
    }
}

// 1 when something was stored (the caller repopulates the list).
int OutDelayDialog(HWND owner, PanelState* st, int dev_index) {
    if (!st || dev_index < 0 || dev_index >= st->m.n_devs || dev_index >= EMU_MODEL_MAX_DEVS) {
        return 0;
    }
    DlyCtx c;
    memset(&c, 0, sizeof(c));
    c.st = st;
    DevHwKey(&st->m, dev_index, c.hw_key, _countof(c.hw_key));
    if (!c.hw_key[0]) return 0;
    wcsncpy_s(c.label, _countof(c.label), st->m.dev_label[dev_index], _TRUNCATE);
    c.imperial      = OutDelayImperial();
    c.temp_c10      = OutDelayTempC10();
    c.temp_c10_open = c.temp_c10;
    int mode = EMU_DELAY_MODE_TIME;
    unsigned long v = 0;
    OutDelayGet(c.hw_key, &mode, &v, NULL);
    if (mode == EMU_DELAY_MODE_LISTENER) {
        c.listener = 1;
        c.mm = v;
    } else if (mode == EMU_DELAY_MODE_DISTANCE) {
        c.us = OutDelayUsForMm(v, c.temp_c10);   // a setting from before Time took both
    } else {
        c.us = v;
    }
    c.value_ok = c.temp_ok = 1;
    return DialogBoxParamW((HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE),
                           MAKEINTRESOURCEW(IDD_DLG_OUTDELAY), owner, DlyProc,
                           (LPARAM)&c) == IDOK;
}
