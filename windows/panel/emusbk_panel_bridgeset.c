// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_bridgeset.c — a BRIDGE'S own settings page (owner, 2026-12-05).
//
// One of the control panel's translation units; the shared declarations and
// the map of the others are in emusbk_panel_internal.h.
//
// A bridge is two Windows endpoints, a speaker and a mic, and the page is
// about both:
//
//   - Windows' RATE for each, against where the audio goes. A route straight
//     to an interface opens it at the bridge's rate; the mixer resamples; an
//     endpoint reading the speaker, and the mic reading its source, play
//     only at the same rate - anything else is silence, and the page says
//     so. The rate itself is Windows' to set, on its Sound page, a button
//     away: the call that would set it from here is undocumented.
//   - WHO uses each, and how: the Status pane's probes
//     (emusbk_panel_bridge.c, BridgeEndpointProbe).
//   - A BUFFER each, Auto or whole ms (EMUSBK_EP_PLAY_MS_W / _REC_MS_W),
//     which the bridge's agent in the hub service reads live and applies.
//
// What runs - the rates, the depths held, the source's rate - is the
// agent's, read from the row it publishes (emusbk_bridge_status.h). The
// page decides nothing about the audio; it words what the agent and the
// hub do.

#include "emusbk_panel_internal.h"
#include "emusbk_bridge_status.h"

#define BRS_TIMER_ID   1
#define BRS_TIMER_MS   1000
// Apply put in step after a pick from a list: at CBN_SELCHANGE a drop-down
// combo's edit still holds the old text.
#define BRS_WM_SYNC    (WM_APP + 1)

// The list's steps; any other whole number of ms may be typed.
static const unsigned long kBrsBufferMs[] = { 5, 10, 15, 20, 30, 40, 60, 80, 120, 160 };

typedef struct {
    PanelState*   st;
    wchar_t       name[80];
    unsigned long play_ms;     // what is stored (0 = Auto): at open, then after each save
    unsigned long rec_ms;
} BrsCtx;

// What a matrix index is, as the Router names it. Rows and columns share
// the index (the matrix is square).
enum { BRS_NONE, BRS_MIXER, BRS_VASIO, BRS_BRIDGE, BRS_VAUX, BRS_BOX, BRS_AGG };

static int BrsIndexName(const EmuModel* m, int i, wchar_t* out, size_t cch) {
    out[0] = L'\0';
    if (i == 0) {
        wcsncpy_s(out, cch, L"the Mixer", _TRUNCATE);
        return BRS_MIXER;
    }
    const int nv = m->n_virtuals;
    if (i >= 1 && i <= nv) {
        const VirtualEntry* e = &m->virtuals[i - 1];
        wcsncpy_s(out, cch, e->name, _TRUNCATE);
        return e->kind == EMU_SLOT_BRIDGE   ? BRS_BRIDGE
             : e->kind == EMU_SLOT_VAUX ? BRS_VAUX : BRS_VASIO;
    }
    if (MatrixColIsAggregate(m, i)) {
        const int a = i - MatrixAggColFirst(m);
        if (a < 0 || a >= m->n_aggregates) return BRS_NONE;
        wcsncpy_s(out, cch, m->aggregates[a].name, _TRUNCATE);
        return BRS_AGG;
    }
    const int d = i - 1 - nv;
    if (d < 0 || d >= m->n_devs_routable || d >= EMU_MODEL_MAX_DEVS) return BRS_NONE;
    wcsncpy_s(out, cch, m->dev_label[d], _TRUNCATE);
    return BRS_BOX;
}

// The bridge's index in the endpoint list, by NAME on every use: the list
// is re-read under an open page (an endpoint added, a box plugged in).
static int BrsFind(const PanelState* st, const wchar_t* name) {
    for (int v = 0; v < st->m.n_virtuals; v++) {
        if (st->m.virtuals[v].kind == EMU_SLOT_BRIDGE &&
            _wcsicmp(st->m.virtuals[v].name, name) == 0) {
            return v;
        }
    }
    return -1;
}

static void BrsKhz(unsigned long hz, wchar_t* out, size_t cch) {
    if (hz % 1000ul == 0) swprintf(out, cch, L"%lu kHz", hz / 1000ul);
    else                  swprintf(out, cch, L"%.1f kHz", hz / 1000.0);
}

static void BrsCat(wchar_t* out, size_t cch, const wchar_t* s) {
    wcsncat_s(out, cch, s, _TRUNCATE);
}

// Windows' configured format, one line.
static void BrsFormatLine(const BridgeEndpointInfo* e, wchar_t* out, size_t cch) {
    wchar_t k[24];
    if (!e->cfg_rate) {
        wcsncpy_s(out, cch, L"Windows' format: not readable.", _TRUNCATE);
        return;
    }
    BrsKhz(e->cfg_rate, k, _countof(k));
    swprintf(out, cch, L"Windows' format: %s, %d-bit, %d channels.", k,
             e->cfg_bits, e->cfg_ch);
}

// Who uses it now: the active programs, then the idle ones.
static void BrsWhoLine(const BridgeEndpointInfo* e, int capture,
                       wchar_t* out, size_t cch) {
    wchar_t k[24], act[200] = L"", idle[200] = L"";
    for (int i = 0; i < e->n_sess; i++) {
        wchar_t n[64];
        wcsncpy_s(n, _countof(n), e->sess[i].name[0] ? e->sess[i].name : L"a program",
                  _TRUNCATE);
        const size_t l = wcslen(n);
        if (l > 4 && _wcsicmp(n + l - 4, L".exe") == 0) n[l - 4] = L'\0';
        wchar_t* list = e->sess[i].active ? act : idle;
        if (list[0]) wcsncat_s(list, 200, L", ", _TRUNCATE);
        wcsncat_s(list, 200, n, _TRUNCATE);
    }
    if (e->run_rate) {
        BrsKhz(e->run_rate, k, _countof(k));
        swprintf(out, cch, L"%s at %s%s%s%s.",
                 capture ? L"Recording now" : L"Playing now", k,
                 !e->mode_known ? L"" : e->exclusive ? L", exclusive" : L", shared",
                 act[0] ? L": " : L"", act);
    } else {
        wcsncpy_s(out, cch, capture ? L"Not recording." : L"Not playing.", _TRUNCATE);
    }
    if (idle[0]) {
        BrsCat(out, cch, L" Idle: ");
        BrsCat(out, cch, idle);
        BrsCat(out, cch, L".");
    }
}

// The speaker's text: its format, where it goes and what each place does
// with its rate, who plays, and the depth held now.
static void BrsPlayText(const PanelState* st, int vi, const BridgeEndpointInfo* e,
                        const EmusbkBridgeStatusRow* row, int served,
                        wchar_t* out, size_t cch) {
    const EmuModel* m = &st->m;
    wchar_t line[400], k[24], kb[24];
    out[0] = L'\0';
    if (!e->present) {
        wcsncpy_s(out, cch, L"Windows lists no speaker for this bridge: its driver "
                  L"is not running.", _TRUNCATE);
        return;
    }
    BrsFormatLine(e, line, _countof(line));
    BrsCat(out, cch, line);

    // Where it goes - its row's routes.
    const unsigned long rate = e->run_rate ? e->run_rate : e->cfg_rate;
    BrsKhz(rate, k, _countof(k));
    const int r = 1 + vi, nc = MatrixColCount(m);
    int n = 0;
    line[0] = L'\0';
    for (int c = 0; c < nc; c++) {
        if (!m->routing[r][c]) continue;
        wchar_t name[96], one[200];
        const int kind = BrsIndexName(m, c, name, _countof(name));
        if (kind == BRS_NONE) continue;
        if (!rate) {
            swprintf(one, _countof(one), L"%s", name);
        } else if (kind == BRS_MIXER) {
            const unsigned long bus = (unsigned long)MixerRateEffective(m);
            BrsKhz(bus, kb, _countof(kb));
            if (bus == rate) swprintf(one, _countof(one), L"the Mixer (%s, the same rate)", kb);
            else             swprintf(one, _countof(one), L"the Mixer (it runs at %s: resampled)", kb);
        } else if (kind == BRS_BOX || kind == BRS_AGG) {
            swprintf(one, _countof(one), L"%s (opened at %s, the bridge's rate)", name, k);
        } else if (kind == BRS_VASIO) {
            swprintf(one, _countof(one), L"%s (heard only at %s too)", name, k);
        } else if (kind == BRS_BRIDGE) {
            swprintf(one, _countof(one), L"%s's mic (heard only at %s too)", name, k);
        } else {
            swprintf(one, _countof(one), L"%s", name);
        }
        if (n++) wcsncat_s(line, _countof(line), L"; ", _TRUNCATE);
        wcsncat_s(line, _countof(line), one, _TRUNCATE);
    }
    BrsCat(out, cch, L"\nGoes to: ");
    BrsCat(out, cch, n ? line : L"nothing - its row has no route.");
    if (n) BrsCat(out, cch, L".");

    BrsWhoLine(e, 0, line, _countof(line));
    BrsCat(out, cch, L"\n");
    BrsCat(out, cch, line);

    // The depth held: the direct route's, which this page's buffer sets.
    if (served && e->run_rate) {
        if (row->has_clock && row->clock_cushion > 0) {
            wchar_t dev[96];
            ModelHwKeyName(m, row->clock_hw_key, dev, _countof(dev));
            swprintf(line, _countof(line), L"\nHeld now for %s: %.1f ms", dev,
                     row->clock_cushion * 1000.0 / e->run_rate);
            BrsCat(out, cch, line);
            if (row->render_period > 0) {
                swprintf(line, _countof(line), L"; Windows writes %.1f ms at a time",
                         row->render_period * 1000.0 / e->run_rate);
                BrsCat(out, cch, line);
            }
            BrsCat(out, cch, L".");
        } else if (row->render_period > 0) {
            swprintf(line, _countof(line), L"\nWindows writes %.1f ms at a time.",
                     row->render_period * 1000.0 / e->run_rate);
            BrsCat(out, cch, line);
        }
    }
}

// The mic's text: its format, what feeds it and whether the rates meet,
// who records, and the depth held now.
static void BrsRecText(const PanelState* st, int vi, const BridgeEndpointInfo* e,
                       const EmusbkBridgeStatusRow* row, int served,
                       wchar_t* out, size_t cch) {
    const EmuModel* m = &st->m;
    wchar_t line[400], k[24], ks[24];
    out[0] = L'\0';
    if (!e->present) {
        wcsncpy_s(out, cch, L"Windows lists no mic for this bridge: its driver "
                  L"is not running.", _TRUNCATE);
        return;
    }
    BrsFormatLine(e, line, _countof(line));
    BrsCat(out, cch, line);

    // What feeds it - its column's source. A column takes one.
    const int c = 1 + vi, nr = MatrixRowCount(m);
    int src = -1;
    for (int r = 0; r < nr; r++) {
        if (m->routing[r][c]) { src = r; break; }
    }
    if (src < 0) {
        BrsCat(out, cch, L"\nComes from: nothing - its column has no route.");
    } else {
        wchar_t name[96];
        const int kind = BrsIndexName(m, src, name, _countof(name));
        // Its rate: what the agent saw while recording - the truth - else
        // the mixer's, which is known; anything else is unknown until then.
        unsigned long srate = 0;
        if (served && e->run_rate && row->cap_src_rate > 0) srate = (unsigned long)row->cap_src_rate;
        else if (kind == BRS_MIXER) srate = (unsigned long)MixerRateEffective(m);
        const unsigned long mrate = e->run_rate ? e->run_rate : e->cfg_rate;
        if (srate) {
            BrsKhz(srate, ks, _countof(ks));
            swprintf(line, _countof(line), L"\nComes from: %s%s (%s).",
                     name, kind == BRS_BRIDGE ? L"'s speaker" : L"", ks);
        } else {
            swprintf(line, _countof(line), L"\nComes from: %s%s.",
                     name, kind == BRS_BRIDGE ? L"'s speaker" : L"");
        }
        BrsCat(out, cch, line);
        // THE ONE THING THIS SECTION IS FOR: a mic at another rate than its
        // source records silence (the agent never resamples a source).
        if (srate && mrate && srate != mrate) {
            BrsKhz(mrate, k, _countof(k));
            swprintf(line, _countof(line),
                     L"\nSILENT: the mic runs at %s, its source at %s. Set the mic "
                     L"to %s in Windows (Mic in Windows...).", k, ks, ks);
            BrsCat(out, cch, line);
        }
    }

    BrsWhoLine(e, 1, line, _countof(line));
    BrsCat(out, cch, L"\n");
    BrsCat(out, cch, line);

    if (served && e->run_rate && row->cap_target > 0) {
        swprintf(line, _countof(line), L"\nHeld now behind its source: %.1f ms.",
                 row->cap_target * 1000.0 / e->run_rate);
        BrsCat(out, cch, line);
    }
}

// Only when it changed: the page refreshes every second, and rewriting a
// static repaints it - a flicker for nothing.
static void BrsSetText(HWND hDlg, int id, const wchar_t* t) {
    wchar_t now[1200];
    GetDlgItemTextW(hDlg, id, now, _countof(now));
    if (wcscmp(now, t) != 0) SetDlgItemTextW(hDlg, id, t);
}

static void BrsRefresh(HWND hDlg, BrsCtx* ctx) {
    wchar_t t[1200];
    const int vi = BrsFind(ctx->st, ctx->name);
    if (vi < 0) {
        BrsSetText(hDlg, IDC_BRS_PLAY_INFO, L"This bridge is gone.");
        BrsSetText(hDlg, IDC_BRS_REC_INFO, L"");
        return;
    }
    EmusbkBridgeStatusRow row;
    const int served = BridgeAgentStatusRow(ctx->name, &row);
    BridgeEndpointInfo e;
    BridgeEndpointProbe(ctx->name, 0, &e);
    BrsPlayText(ctx->st, vi, &e, &row, served, t, _countof(t));
    BrsSetText(hDlg, IDC_BRS_PLAY_INFO, t);
    BridgeEndpointProbe(ctx->name, 1, &e);
    BrsRecText(ctx->st, vi, &e, &row, served, t, _countof(t));
    BrsSetText(hDlg, IDC_BRS_REC_INFO, t);
}

static void BrsFillBuffer(HWND hDlg, int id, unsigned long ms) {
    HWND cb = GetDlgItem(hDlg, id);
    wchar_t t[32];
    SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"Auto");
    for (size_t k = 0; k < _countof(kBrsBufferMs); k++) {
        swprintf(t, _countof(t), L"%lu ms", kBrsBufferMs[k]);
        SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)t);
    }
    // The stored value as text, so one not in the list shows as it is.
    if (ms) swprintf(t, _countof(t), L"%lu ms", ms);
    else    wcsncpy_s(t, _countof(t), L"Auto", _TRUNCATE);
    SetWindowTextW(cb, t);
}

// A buffer as typed or picked: "Auto" (or blank) is 0, else whole ms in
// 1..EMU_BRIDGE_BUF_MS_MAX with an optional "ms". 0 = not valid.
static int BrsParseBuffer(HWND hDlg, int id, unsigned long* ms) {
    wchar_t t[32];
    GetDlgItemTextW(hDlg, id, t, _countof(t));
    const wchar_t* p = t;
    while (*p == L' ') p++;
    if (!*p || _wcsnicmp(p, L"auto", 4) == 0) {
        *ms = 0;
        return 1;
    }
    wchar_t* end = NULL;
    const unsigned long v = wcstoul(p, &end, 10);
    if (end == p) return 0;
    while (*end == L' ') end++;
    if (*end && _wcsicmp(end, L"ms") != 0) return 0;
    if (v < 1 || v > EMU_BRIDGE_BUF_MS_MAX) return 0;
    *ms = v;
    return 1;
}

// Apply on while the page holds something else than what is stored - text
// that is no buffer too, so a press says why.
static void BrsApplySync(HWND hDlg, const BrsCtx* ctx) {
    unsigned long play = 0, rec = 0;
    const int ok = BrsParseBuffer(hDlg, IDC_BRS_PLAY, &play) &&
                   BrsParseBuffer(hDlg, IDC_BRS_REC, &rec);
    DlgApplyEnable(hDlg, BrsFind(ctx->st, ctx->name) >= 0 &&
                         (!ok || play != ctx->play_ms || rec != ctx->rec_ms));
}

// OK and Apply: both buffers checked, then saved when they differ from what
// is stored. 0 = a buffer is no buffer: said, and the page stays.
static int BrsCommit(HWND hDlg, BrsCtx* ctx) {
    unsigned long play = 0, rec = 0;
    wchar_t m[160];
    swprintf(m, _countof(m), L"A buffer is Auto or a whole number of "
             L"milliseconds from 1 to %u.", (unsigned)EMU_BRIDGE_BUF_MS_MAX);
    if (!BrsParseBuffer(hDlg, IDC_BRS_PLAY, &play)) {
        MessageBoxW(hDlg, m, L"Playback buffer", MB_OK | MB_ICONWARNING);
        SetFocus(GetDlgItem(hDlg, IDC_BRS_PLAY));
        return 0;
    }
    if (!BrsParseBuffer(hDlg, IDC_BRS_REC, &rec)) {
        MessageBoxW(hDlg, m, L"Recording buffer", MB_OK | MB_ICONWARNING);
        SetFocus(GetDlgItem(hDlg, IDC_BRS_REC));
        return 0;
    }
    // By name: a rename or a delete while the page is open leaves nothing
    // to write to.
    if ((play != ctx->play_ms || rec != ctx->rec_ms) && BrsFind(ctx->st, ctx->name) >= 0) {
        if (BridgeBuffersSet(ctx->name, play, rec)) {
            ctx->play_ms = play;
            ctx->rec_ms  = rec;
        } else {
            TrayNotify(ctx->st, L"Settings not saved",
                       L"The bridge's settings could not be written.");
        }
    }
    BrsApplySync(hDlg, ctx);
    return 1;
}

// Windows' Sound page on the tab of that direction: Playback (0) or
// Recording (1). The documented way; the bridge's own page is a
// double-click on it there.
static void BrsOpenWindowsSound(HWND hDlg, int capture) {
    ShellExecuteW(hDlg, L"open", L"control.exe",
                  capture ? L"mmsys.cpl,,1" : L"mmsys.cpl,,0", NULL, SW_SHOWNORMAL);
}

static INT_PTR CALLBACK BrsDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    BrsCtx* ctx = (BrsCtx*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        ctx = (BrsCtx*)lp;
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)ctx);
        wchar_t t[400];
        swprintf(t, _countof(t), L"%s settings", ctx->name);
        SetWindowTextW(hDlg, t);
        swprintf(t, _countof(t), L"Speaker - what Windows plays into %s", ctx->name);
        SetDlgItemTextW(hDlg, IDC_BRS_PLAY_HDR, t);
        swprintf(t, _countof(t), L"Mic - what Windows records from %s", ctx->name);
        SetDlgItemTextW(hDlg, IDC_BRS_REC_HDR, t);
        BrsFillBuffer(hDlg, IDC_BRS_PLAY, ctx->play_ms);
        BrsFillBuffer(hDlg, IDC_BRS_REC, ctx->rec_ms);
        swprintf(t, _countof(t),
                 L"Auto measures what the stream needs, as before. A number is held "
                 L"as set, up to %u ms (less at higher rates); below what the stream "
                 L"needs it clicks. A change makes one short gap.",
                 (unsigned)EMU_BRIDGE_BUF_MS_MAX);
        SetDlgItemTextW(hDlg, IDC_BRS_NOTE, t);
        BrsRefresh(hDlg, ctx);
        SetTimer(hDlg, BRS_TIMER_ID, BRS_TIMER_MS, NULL);
        return TRUE;
    }
    case WM_TIMER:
        if (ctx && wp == BRS_TIMER_ID) {
            BrsRefresh(hDlg, ctx);
            BrsApplySync(hDlg, ctx);       // the bridge may have gone
        }
        return TRUE;
    case BRS_WM_SYNC:
        if (ctx) BrsApplySync(hDlg, ctx);
        return TRUE;
    case WM_DESTROY:
        KillTimer(hDlg, BRS_TIMER_ID);
        return FALSE;
    case WM_COMMAND:
        if (!ctx) return FALSE;
        switch (LOWORD(wp)) {
        case IDC_BRS_PLAY_WIN:
            BrsOpenWindowsSound(hDlg, 0);
            return TRUE;
        case IDC_BRS_REC_WIN:
            BrsOpenWindowsSound(hDlg, 1);
            return TRUE;
        case IDC_BRS_PLAY:
        case IDC_BRS_REC:
            if (HIWORD(wp) == CBN_EDITCHANGE || HIWORD(wp) == CBN_SELCHANGE) {
                PostMessageW(hDlg, BRS_WM_SYNC, 0, 0);
            }
            return FALSE;
        case IDC_DLG_APPLY:
            BrsCommit(hDlg, ctx);
            return TRUE;
        case IDOK:
            if (BrsCommit(hDlg, ctx)) EndDialog(hDlg, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}

int BridgeSettingsOpen(PanelState* st, HWND owner, const wchar_t* name) {
    if (!st || !name || !name[0] || BrsFind(st, name) < 0) return 0;
    BrsCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    wcsncpy_s(ctx.name, _countof(ctx.name), name, _TRUNCATE);
    BridgeBuffersGet(ctx.name, &ctx.play_ms, &ctx.rec_ms);
    HWND parent = owner ? owner : st->hwnd_main;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(parent, GWLP_HINSTANCE);
    // OK and Apply save in the dialog (BrsCommit); Cancel keeps what an
    // Apply saved.
    DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_BRIDGE_SETTINGS),
                    parent, BrsDlgProc, (LPARAM)&ctx);
    return 1;
}
