// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_latcal.c — "Calibrate latency" on a device's menu.
//
// The dialog of a unit's own latency calibration (the design is in
// emusbk_latcal.h). It starts the measurement (emusbk_latcal.cpp, in this
// process since the suite's split by job - the hub service ran it before),
// reads its status block, shows it, and SAVES the rows that passed into the
// unit's settings key (the model's LatencyCalSave, which every latency reader
// then picks up).

#include "emusbk_panel_internal.h"
#include "emusbk_panel_resource.h"
#include "emusbk_latcal.h"

#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LATCAL_TIMER_ID  1
#define LATCAL_TIMER_MS  200

typedef struct LcCtx {
    PanelState*  st;
    wchar_t      inst[128];
    wchar_t      family[40];
    HANDLE       map;
    const volatile EmusbkLatCalStatus* view;
    int          started;      // our START was accepted; the block is ours
    int          saved;
    int          rows_shown;
    EmusbkLatCalStatus snap;
    // What the list shows now. A row is rewritten only when its data
    // changed - it starts, or its measurement completes. Rewriting every
    // cell on every 200 ms tick repainted the list five times a second.
    EmusbkLatCalRow shown[EMUSBK_LATCAL_MAX_ROWS];
} LcCtx;

// Set a control's text only when it differs: an unchanged SetWindowText
// still repaints, and at the tick rate that is visible flicker.
static void LcSetText(HWND h, int id, const wchar_t* t) {
    wchar_t cur[400];
    GetDlgItemTextW(h, id, cur, (int)_countof(cur));
    if (wcscmp(cur, t) != 0) SetDlgItemTextW(h, id, t);
}

// A consistent copy of the block: the writer holds `seq` odd while it
// writes. The view is READ-ONLY, so plain loads only - an Interlocked op
// writes, and faults on it.
static int LcSnapshot(LcCtx* c) {
    if (!c->view) {
        if (!c->map) c->map = OpenFileMappingW(FILE_MAP_READ, FALSE, EMUSBK_LATCAL_SECTION_NAME);
        if (!c->map) return 0;
        c->view = (const volatile EmusbkLatCalStatus*)MapViewOfFile(
            c->map, FILE_MAP_READ, 0, 0, sizeof(EmusbkLatCalStatus));
        if (!c->view) return 0;
    }
    for (int i = 0; i < 20; i++) {
        const LONG a = c->view->seq;
        if (a & 1) { Sleep(0); continue; }
        MemoryBarrier();
        memcpy(&c->snap, (const void*)c->view, sizeof(c->snap));
        MemoryBarrier();
        if (c->view->seq == a && c->snap.struct_size == (LONG)sizeof(c->snap)) return 1;
    }
    return 0;
}

static void LcSetMsg(HWND h, const wchar_t* m) {
    LcSetText(h, IDC_LATCAL_MSG, m);
}

// The columns share the list's whole width by weight - fixed pixel widths
// left them bunched on the left, and would at any other DPI too. The
// vertical scrollbar's width is kept free so twelve rows never add a
// horizontal one.
static void LcColumns(HWND list) {
    static const struct { const wchar_t* t; int weight; } cols[] = {
        { L"Rate", 9 }, { L"USB poll", 9 }, { L"Measured", 15 },
        { L"In use", 14 }, { L"Change", 8 }, { L"Result", 10 },
    };
    const int n = (int)(sizeof(cols) / sizeof(cols[0]));
    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT);
    RECT rc;
    GetClientRect(list, &rc);
    int avail = (rc.right - rc.left) - GetSystemMetrics(SM_CXVSCROLL);
    if (avail < 200) avail = 200;
    int total = 0;
    for (int i = 0; i < n; i++) total += cols[i].weight;
    int used = 0;
    for (int i = 0; i < n; i++) {
        LVCOLUMNW lc;
        memset(&lc, 0, sizeof(lc));
        lc.mask    = LVCF_TEXT | LVCF_WIDTH;
        lc.pszText = (LPWSTR)cols[i].t;
        // The last column takes what rounding left over.
        lc.cx      = (i == n - 1) ? (avail - used) : (avail * cols[i].weight / total);
        used      += lc.cx;
        ListView_InsertColumn(list, i, &lc);
    }
}

static void LcFrames(wchar_t* out, size_t cch, LONG frames, LONG rate) {
    if (rate > 0) {
        swprintf(out, cch, L"%ld fr (%.2f ms)", frames, 1000.0 * (double)frames / (double)rate);
    } else {
        swprintf(out, cch, L"%ld fr", frames);
    }
}

static void LcShowRows(HWND h, LcCtx* c) {
    HWND list = GetDlgItem(h, IDC_LATCAL_LIST);
    const EmusbkLatCalStatus* s = &c->snap;
    const int n = (s->n_rows > 0 && s->n_rows <= EMUSBK_LATCAL_MAX_ROWS) ? s->n_rows : 0;
    int fresh = 0;
    if (c->rows_shown != n) {
        ListView_DeleteAllItems(list);
        for (int i = 0; i < n; i++) {
            LVITEMW it;
            memset(&it, 0, sizeof(it));
            it.mask    = LVIF_TEXT;
            it.iItem   = i;
            it.pszText = (LPWSTR)L"";
            ListView_InsertItem(list, &it);
        }
        c->rows_shown = n;
        fresh = 1;
    }
    for (int i = 0; i < n; i++) {
        const EmusbkLatCalRow* r = &s->rows[i];
        if (!fresh && memcmp(r, &c->shown[i], sizeof(*r)) == 0) continue;   // unchanged
        c->shown[i] = *r;
        wchar_t t[64];
        swprintf(t, _countof(t), L"%.1f kHz", r->rate_hz / 1000.0);
        ListView_SetItemText(list, i, 0, t);
        ListView_SetItemText(list, i, 1, (LPWSTR)(r->alts_1ms ? L"1 ms" : L"0.5 ms"));
        if (r->state == EMUSBK_LATCAL_ROW_OK) {
            LcFrames(t, _countof(t), r->residual, r->rate_hz);
            ListView_SetItemText(list, i, 2, t);
            LcFrames(t, _countof(t), r->residual_used, r->rate_hz);
            ListView_SetItemText(list, i, 3, t);
            swprintf(t, _countof(t), L"%+ld fr", r->residual - r->residual_used);
            ListView_SetItemText(list, i, 4, t);
            swprintf(t, _countof(t), L"ok (\x00b1%ld)", r->spread);
            ListView_SetItemText(list, i, 5, t);
        } else {
            ListView_SetItemText(list, i, 2, (LPWSTR)L"");
            ListView_SetItemText(list, i, 3, (LPWSTR)L"");
            ListView_SetItemText(list, i, 4, (LPWSTR)L"");
            ListView_SetItemText(list, i, 5,
                (LPWSTR)(r->state == EMUSBK_LATCAL_ROW_RUNNING ? L"measuring\x2026" :
                         r->state == EMUSBK_LATCAL_ROW_FAILED  ? L"failed" : L""));
        }
    }
}

// Start / Continue / Start again, and what else is pressable, from the phase.
static void LcButtons(HWND h, LcCtx* c) {
    const LONG ph = c->started ? c->snap.phase : EMUSBK_LATCAL_IDLE;
    HWND go = GetDlgItem(h, IDC_LATCAL_GO);
    int ok_rows = 0;
    for (int i = 0; i < c->snap.n_rows && i < EMUSBK_LATCAL_MAX_ROWS; i++) {
        if (c->snap.rows[i].state == EMUSBK_LATCAL_ROW_OK) ok_rows++;
    }
    switch (ph) {
    case EMUSBK_LATCAL_LEVEL: {
        const int lv = (int)(c->snap.level_db10 / 10);
        LcSetText(h, IDC_LATCAL_GO, L"Continue");
        EnableWindow(go, lv >= EMUSBK_LATCAL_LEVEL_LO_DB && lv <= EMUSBK_LATCAL_LEVEL_HI_DB);
        break;
    }
    case EMUSBK_LATCAL_MEASURING:
        EnableWindow(go, FALSE);
        break;
    default:
        LcSetText(h, IDC_LATCAL_GO, c->started ? L"Start again" : L"Start");
        EnableWindow(go, TRUE);
        break;
    }
    EnableWindow(GetDlgItem(h, IDC_LATCAL_SAVE),
                 c->started && ph == EMUSBK_LATCAL_DONE && ok_rows > 0 && !c->saved);
    EnableWindow(GetDlgItem(h, IDC_LATCAL_RESET),
                 ph != EMUSBK_LATCAL_LEVEL && ph != EMUSBK_LATCAL_MEASURING &&
                 LatencyCalAny(c->inst));
}

static void LcTick(HWND h, LcCtx* c) {
    if (!c->started) return;
    if (!LcSnapshot(c)) return;
    // The block belongs to whichever box was measured last; only ours counts.
    if (_wcsicmp(c->snap.instance_id, c->inst) != 0) return;

    wchar_t m[200];
    switch (c->snap.phase) {
    case EMUSBK_LATCAL_LEVEL: {
        const double db = c->snap.level_db10 / 10.0;
        // The number to aim for, not only which way to turn: "too low"
        // alone left the user guessing how far (owner, 2026-10-22).
        if (c->snap.level_db10 <= -1200) {
            swprintf(m, _countof(m), L"no signal - check the cable and Input 1's setting");
        } else if (db < EMUSBK_LATCAL_LEVEL_LO_DB) {
            swprintf(m, _countof(m), L"%.1f dBFS - too low - turn Input 1's gain up to about %d dBFS",
                     db, EMUSBK_LATCAL_LEVEL_AIM_DB);
        } else if (db > EMUSBK_LATCAL_LEVEL_HI_DB) {
            swprintf(m, _countof(m), L"%.1f dBFS - too hot - turn Input 1's gain down to about %d dBFS",
                     db, EMUSBK_LATCAL_LEVEL_AIM_DB);
        } else {
            swprintf(m, _countof(m), L"%.1f dBFS - good", db);
        }
        LcSetText(h, IDC_LATCAL_LEVEL, m);
        swprintf(m, _countof(m),
                 L"Set Input 1's gain for about %d dBFS (%d to %d works), then press Continue.",
                 EMUSBK_LATCAL_LEVEL_AIM_DB, EMUSBK_LATCAL_LEVEL_LO_DB,
                 EMUSBK_LATCAL_LEVEL_HI_DB);
        LcSetMsg(h, m);
        break;
    }
    case EMUSBK_LATCAL_MEASURING: {
        LcSetText(h, IDC_LATCAL_LEVEL, L"-");
        const LONG k = c->snap.cur_row;
        if (k >= 0 && k < c->snap.n_rows && k < EMUSBK_LATCAL_MAX_ROWS) {
            swprintf(m, _countof(m), L"Measuring %ld of %ld: %.1f kHz, %ls USB poll\x2026",
                     k + 1, c->snap.n_rows, c->snap.rows[k].rate_hz / 1000.0,
                     c->snap.rows[k].alts_1ms ? L"1 ms" : L"0.5 ms");
        } else {
            swprintf(m, _countof(m), L"Measuring\x2026");
        }
        LcSetMsg(h, m);
        break;
    }
    case EMUSBK_LATCAL_DONE:
        if (!c->saved) {
            swprintf(m, _countof(m), L"%ls Press Save to use the measured figures.",
                     c->snap.message);
            LcSetMsg(h, m);
        }
        break;
    case EMUSBK_LATCAL_FAILED:
    case EMUSBK_LATCAL_CANCELLED:
        LcSetMsg(h, c->snap.message);
        break;
    default:
        break;
    }
    LcShowRows(h, c);
    LcButtons(h, c);
}

static void LcGo(HWND h, LcCtx* c) {
    if (c->started && c->snap.phase == EMUSBK_LATCAL_LEVEL &&
        _wcsicmp(c->snap.instance_id, c->inst) == 0) {
        const int r = EmusbkLatCalProceed();
        if (r != 0) LcSetMsg(h, L"The measurement did not accept Continue - try again.");
        return;
    }
    const int r = EmusbkLatCalStart(c->inst);
    switch (r) {
    case 0:
        c->started = 1;
        c->saved   = 0;
        memset(&c->snap, 0, sizeof(c->snap));
        ListView_DeleteAllItems(GetDlgItem(h, IDC_LATCAL_LIST));
        c->rows_shown = 0;
        LcSetMsg(h, L"Starting\x2026");
        EnableWindow(GetDlgItem(h, IDC_LATCAL_GO), FALSE);
        break;
    case -1:
        LcSetMsg(h, L"A measurement is already running.");
        break;
    default: {
        wchar_t m[96];
        swprintf(m, _countof(m), L"Could not start the measurement (%d).", r);
        LcSetMsg(h, m);
        break;
    }
    }
}

static void LcSave(HWND h, LcCtx* c) {
    int n = 0;
    for (int i = 0; i < c->snap.n_rows && i < EMUSBK_LATCAL_MAX_ROWS; i++) {
        const EmusbkLatCalRow* r = &c->snap.rows[i];
        if (r->state != EMUSBK_LATCAL_ROW_OK) continue;
        if (LatencyCalSave(c->inst, r->rate_hz, r->alts_1ms ? 1 : 0, r->residual)) n++;
    }
    c->saved = 1;
    wchar_t m[160];
    swprintf(m, _countof(m), L"Saved %d figure%ls. The latency this box reports now uses %ls.",
             n, n == 1 ? L"" : L"s", n == 1 ? L"it" : L"them");
    LcSetMsg(h, m);
    LcButtons(h, c);
}

static void LcReset(HWND h, LcCtx* c) {
    if (MessageBoxW(h,
            L"Remove this box's measured latency figures?\n\n"
            L"It will report the model's figures again.",
            L"Reset to model", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) != IDOK) {
        return;
    }
    LatencyCalClearAll(c->inst);
    c->saved = 0;
    LcSetMsg(h, L"Removed. This box reports the model's figures again.");
    LcButtons(h, c);
}

static INT_PTR CALLBACK LcProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    LcCtx* c = (LcCtx*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        c = (LcCtx*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)c);
        wchar_t info[640];
        swprintf(info, _countof(info),
            L"Connect a cable from Line Out 1 (left) of the %ls to its Input 1, set "
            L"Input 1 to line level with the gain low, and close any program using "
            L"this box.\n"
            L"The measurement plays noise from Line Out 1, measures every sample rate "
            L"at both USB poll settings, and takes about two to three minutes. Nothing "
            L"changes until you press Save.",
            c->family[0] ? c->family : L"box");
        SetDlgItemTextW(h, IDC_LATCAL_INFO, info);
        LcColumns(GetDlgItem(h, IDC_LATCAL_LIST));
        LcSetMsg(h, LatencyCalAny(c->inst)
                    ? L"This box already has measured figures. Start to measure again."
                    : L"This box reports the model's figures. Press Start to measure it.");
        LcButtons(h, c);
        SetTimer(h, LATCAL_TIMER_ID, LATCAL_TIMER_MS, NULL);
        return TRUE;
    }
    case WM_TIMER:
        if (c && wp == LATCAL_TIMER_ID) LcTick(h, c);
        return TRUE;
    case WM_COMMAND:
        if (!c) return FALSE;
        switch (LOWORD(wp)) {
        case IDC_LATCAL_GO:    LcGo(h, c);    return TRUE;
        case IDC_LATCAL_SAVE:  LcSave(h, c);  return TRUE;
        case IDC_LATCAL_RESET: LcReset(h, c); return TRUE;
        case IDCANCEL:
            // A measurement in flight is ours to stop: nobody else watches it.
            if (c->started && (c->snap.phase == EMUSBK_LATCAL_LEVEL ||
                               c->snap.phase == EMUSBK_LATCAL_MEASURING ||
                               c->snap.phase == EMUSBK_LATCAL_IDLE)) {
                (void)EmusbkLatCalCancel();
            }
            KillTimer(h, LATCAL_TIMER_ID);
            EndDialog(h, 0);
            return TRUE;
        default:
            return FALSE;
        }
    default:
        return FALSE;
    }
}

void LatCalDialog(HWND owner, PanelState* st, int dev_index) {
    if (!st || dev_index < 0 || dev_index >= st->m.n_devs) return;
    LcCtx* c = (LcCtx*)calloc(1, sizeof(LcCtx));
    if (!c) return;
    c->st = st;
    wcsncpy_s(c->inst, _countof(c->inst), st->m.devs[dev_index].instance_id, _TRUNCATE);
    wcsncpy_s(c->family, _countof(c->family), st->m.dev_label[dev_index], _TRUNCATE);
    DialogBoxParamW((HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE),
                    MAKEINTRESOURCEW(IDD_DLG_LATCAL), owner, LcProc, (LPARAM)c);
    if (c->view) UnmapViewOfFile((LPCVOID)c->view);
    if (c->map) CloseHandle(c->map);
    free(c);
}
