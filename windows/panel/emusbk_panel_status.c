// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_status.c — the Status pane: colouring and the hub status tick.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"
#include "../../engine/emusbk_sink_layout.h"   // the pair text on a sink row
#include <time.h>                               // _time64: a refusal record's age

#define STC_DATA   RGB(0x44, 0x44, 0x44)   // names and values
#define STC_FAULT   RGB(0xD1, 0x1C, 0x1C)   // PROBLEM / AT LIMIT / SILENT
// The hub service on its way: "Starting...", "Stopping...", "Restarting..."
// in the pane, and "Hub service:" for a service that is not responding.
#define STC_SVC_WARN  RGB(0xD9, 0x6C, 0x00)

// Width of the label field on a "  label     value" row. The composition
// below formats it as "  %-10s", so the value always begins at column 12.
#define STATUS_LABEL_W 12

static void StatusSetRange(HWND rich, int a, int b, COLORREF c, int bold) {
    if (b <= a) return;
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof(cf));
    cf.cbSize      = sizeof(cf);
    cf.dwMask      = CFM_COLOR | CFM_BOLD;
    cf.crTextColor = c;
    cf.dwEffects   = bold ? CFE_BOLD : 0;
    SendMessageW(rich, EM_SETSEL, a, b);
    SendMessageW(rich, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
}

// Colour one line, splitting it into runs where a line carries BOTH a
// label and a value. Colouring whole lines left "rate 48000 Hz" entirely
// green, so the scheme (labels green, data grey) only held on rows that
// happened to be one or the other.
static void StatusColorLine(HWND rich, int start, int len,
                            const wchar_t* line) {
    if (len <= 0) return;

    // The hub service starting or stopping: the only thing the pane shows
    // then, a whole line at column 0. Exact prefixes, so no row of status
    // data can match.
    if (wcsncmp(line, L"Starting.", 9) == 0 || wcsncmp(line, L"Stopping.", 9) == 0 ||
        wcsncmp(line, L"Restarting.", 11) == 0) {
        StatusSetRange(rich, start, start + len, STC_SVC_WARN, 0);
        return;
    }

    // Faults win over structure wherever they appear.
    if (wcsstr(line, L"PROBLEM")  || wcsstr(line, L"AT LIMIT") ||
        wcsstr(line, L"SILENT")   || wcsstr(line, L"NOT rate-corrected") ||
        wcsstr(line, L"NOT RESPONDING")) {
        StatusSetRange(rich, start, start + len, STC_FAULT, 1);
        return;
    }
    if (line[0] != L' ') {                          // "Mixer" / "Mesh"
        StatusSetRange(rich, start, start + len, STC_TITLE, 0);
        return;
    }

    int ind = 0;
    while (line[ind] == L' ') ind++;

    if (ind <= 3) {
        // "  label     value" — label green, value grey.
        if (len <= STATUS_LABEL_W) {
            StatusSetRange(rich, start, start + len, STC_LABEL, 0);
        } else {
            StatusSetRange(rich, start, start + STATUS_LABEL_W, STC_LABEL, 0);
            StatusSetRange(rich, start + STATUS_LABEL_W, start + len,
                           STC_DATA, 0);
        }
        return;
    }
    if (ind <= 5) {                    // Physical / Virtual + captions
        StatusSetRange(rich, start, start + len, STC_LABEL, 0);
        return;
    }

    // A heading that is nested DEEPER than the indent rule allows.
    //
    // Indent is this pane's styling rule - shallower is structure,
    // deeper is data - and it holds everywhere except here: "Sessions N"
    // belongs UNDER its bridge, so its indent says data while its job
    // says heading. Un-indenting it to win the colour would break the
    // nesting that makes it readable, so the exception is named instead.
    //
    // Kept to exact prefixes rather than substrings: an app called
    // "Sessions.exe" in the list below must not turn green.
    if (wcsncmp(line + ind, L"ASIO Host", 9) == 0) {
        // A column header that has to sit at its data's indent to line up
        // with it. Whole line: every word on it is a heading.
        StatusSetRange(rich, start, start + len, STC_LABEL, 0);
        return;
    }
    if (wcsncmp(line + ind, L"Sessions ", 9) == 0) {
        // The WORD only. The count after it is a value, and this pane's
        // scheme is labels green, data grey - colouring the number too
        // would make it the one figure that reads as structure.
        const int word_end = start + ind + 8;      /* wcslen("Sessions") */
        StatusSetRange(rich, start, word_end, STC_LABEL, 0);
        StatusSetRange(rich, word_end, start + len, STC_DATA, 0);
        return;
    }

    StatusSetRange(rich, start, start + len, STC_DATA, 0);   // data rows
}

// Re-colour the whole pane. Only called when the text actually changed,
// so the per-line loop costs nothing on a steady display.
static void StatusApplyColors(HWND rich) {
    const int lines = (int)SendMessageW(rich, EM_GETLINECOUNT, 0, 0);
    for (int i = 0; i < lines; i++) {
        const int start = (int)SendMessageW(rich, EM_LINEINDEX, i, 0);
        if (start < 0) continue;
        const int len = (int)SendMessageW(rich, EM_LINELENGTH, start, 0);
        if (len <= 0) continue;

        wchar_t buf[256];
        // EM_GETLINE wants the buffer SIZE in the first word of the
        // buffer itself, and does not NUL-terminate.
        *(WORD*)buf = (WORD)_countof(buf);
        int got = (int)SendMessageW(rich, EM_GETLINE, i, (LPARAM)buf);
        if (got < 0) got = 0;
        if (got >= (int)_countof(buf)) got = (int)_countof(buf) - 1;
        buf[got] = L'\0';

        StatusColorLine(rich, start, len, buf);
    }
    SendMessageW(rich, EM_SETSEL, 0, 0);
}

// Monospace face for the status pane only. The parameter rows are
// aligned by padding the label to a fixed character count (ST_ROW's
// %-17s), and that only produces a column in a fixed-width font — in
// the dialog's proportional Segoe UI the same padding gives ragged
// edges, worst on the rows whose labels are near the pad width. Built
// from the dialog's OWN font so it inherits the DPI-scaled height and
// does not need separate scaling logic.
static HFONT g_status_font;

// The hub service as the last status tick saw it. The pane itself no longer
// says anything about the service - the "Hub service:" label beside the
// buttons does, by its COLOUR, and its tooltip gives the pid. Both are
// painted from this, set in StatusServiceButtons.
static HubServiceView g_svc_view;
static int            g_svc_view_valid;   // 0 until the first tick
// Three settled colours (owner, 2026-09-17): green running, red stopped,
// orange not responding. A start, stop or restart is not a colour of the
// label - it keeps the one it had - but the pane PRINTS it: "Starting...",
// "Stopping..." or "Restarting..." in orange, the dots counting 1-2-3
// (owner, 2026-09-17; nothing blinks).
typedef enum { SVC_COLOUR_RED = 0, SVC_COLOUR_GREEN, SVC_COLOUR_ORANGE } SvcColour;
static SvcColour      g_svc_colour;       // from the last SETTLED state
// A start or stop is SHOWN for at least this long. The service often
// settles between two status ticks, so without a floor it was never seen
// (owner, 2026-09-17). Display only: the service is never held back.
#define STATUS_SVC_MIN_MOVE_MS  2000
static ULONGLONG      g_svc_move_since;   // when the shown move began, 0 = none
static int            g_svc_show_moving;  // a move is being shown
static int            g_svc_move_restart; // it began as a Restart: say so throughout
// The dots advance on the Status page's own timer, faster than the status
// tick, which it runs once per step while a move is shown.
#define STATUS_SVC_ANIM_TIMER   1
#define STATUS_SVC_ANIM_MS      350
static int            g_svc_animating;    // that timer is running

// 1 = the label takes *c; 0 = the default colour (before the first tick).
static int StatusServiceColour(COLORREF* c) {
    if (!g_svc_view_valid) return 0;
    switch (g_svc_colour) {
    case SVC_COLOUR_GREEN:  *c = STC_LABEL;    break;   // the pane's green
    case SVC_COLOUR_ORANGE: *c = STC_SVC_WARN; break;
    case SVC_COLOUR_RED:
    default:                *c = STC_FAULT;    break;   // the pane's fault red
    }
    return 1;
}

// The move being shown, as one word. A Restart is a stop followed by a
// start, but it reads as "Restarting" from beginning to end.
static const wchar_t* StatusServiceMoveWord(void) {
    if (g_svc_move_restart) return L"Restarting";
    return (g_svc_view.state == HUBSVC_STARTING) ? L"Starting" : L"Stopping";
}

// Why the last Start did not take (HUBSVC_FAIL_*), in the words every
// place that says it uses: the label's tooltip, the pane and the tray.
// A STOPPED service that never came up looked exactly like one that was
// stopped - and with the hub stopped nothing is routed anywhere.
static const wchar_t* StatusServiceFailText(int reason) {
    switch (reason) {
    case HUBSVC_FAIL_LAUNCH: return L"emusbk_hubd.exe could not be launched";
    case HUBSVC_FAIL_EXITED: return L"it exited before it was ready";
    default:                 return L"";
    }
}

// A Stop the service ignored, escalated to a kill. Shown until the next
// Stop or Restart: it is how a thread that will not let go shows from
// outside, and before this the kill was silent.
#define STATUS_SVC_KILLED_TEXT L"The last stop was forced: the hub did not exit when asked."

// The label's tooltip: the state, and the pid with it while running.
static void StatusServiceTipText(wchar_t* out, size_t cch) {
    const HubServiceView* v = &g_svc_view;
    if (!g_svc_view_valid) {
        wcsncpy_s(out, cch, L"Checking\x2026", _TRUNCATE);
        return;
    }
    switch (v->state) {
    case HUBSVC_RUNNING:
        swprintf(out, cch, L"Running, pid %u", v->pid);
        break;
    case HUBSVC_STARTING:
    case HUBSVC_STOPPING:
        wcsncpy_s(out, cch, StatusServiceMoveWord(), _TRUNCATE);
        break;
    case HUBSVC_NOT_RESPONDING:
        wcsncpy_s(out, cch, L"Not responding", _TRUNCATE);
        break;
    case HUBSVC_STOPPED:
    default:
        if (v->start_failed) {
            _snwprintf_s(out, cch, _TRUNCATE, L"Did not start: %s",
                         StatusServiceFailText(v->start_failed));
        } else {
            wcsncpy_s(out, cch, L"Stopped", _TRUNCATE);
        }
        break;
    }
    if (v->killed) {
        wcsncat_s(out, cch, L". ", _TRUNCATE);
        wcsncat_s(out, cch, STATUS_SVC_KILLED_TEXT, _TRUNCATE);
    }
}

INT_PTR CALLBACK PageStatusProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    (void)wp; (void)lp;
    switch (msg) {
    case WM_INITDIALOG:
        if (!g_status_font) {
            HFONT base = (HFONT)SendMessageW(hDlg, WM_GETFONT, 0, 0);
            LOGFONTW lf;
            memset(&lf, 0, sizeof(lf));
            if (base && GetObjectW(base, sizeof(lf), &lf) == sizeof(lf)) {
                lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
                wcscpy_s(lf.lfFaceName, _countof(lf.lfFaceName), L"Consolas");
                g_status_font = CreateFontIndirectW(&lf);
            }
        }
        if (g_status_font) {
            SendDlgItemMessageW(hDlg, IDC_STATUS_TEXT, WM_SETFONT,
                                (WPARAM)g_status_font, TRUE);
        }
        // The box only; the hub is told by the refresh below, which is
        // the one place that runs after the DLL is certainly loaded.
        CheckDlgButton(hDlg, IDC_STATUS_LOAD,
                       PanelWantLoadProf() ? BST_CHECKED : BST_UNCHECKED);
        // RichEdit paints its own background and ignores the dialog's
        // WM_CTLCOLORSTATIC, so match the window colour explicitly —
        // otherwise it renders on plain white regardless of theme.
        SendDlgItemMessageW(hDlg, IDC_STATUS_TEXT, EM_SETBKGNDCOLOR, 0,
                            (LPARAM)GetSysColor(COLOR_WINDOW));
        // Tooltips. (The buffer targets' moved to the Mixer tab with
        // them, 2026-10-20.)
        {
            HWND tip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
                                       WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                       CW_USEDEFAULT, CW_USEDEFAULT,
                                       CW_USEDEFAULT, CW_USEDEFAULT,
                                       hDlg, NULL,
                                       (HINSTANCE)GetWindowLongPtrW(hDlg, GWLP_HINSTANCE),
                                       NULL);
            if (tip) {
                // Wide, or a multi-paragraph tip renders as one endless
                // line running off the screen.
                SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, 460);
                PanelTipDelays(tip);
                // Each tip is registered against BOTH the combo and its
                // label. People hover the words as readily as the
                // control, and a label that says nothing while the box
                // beside it explains itself reads as a missing tooltip.
                // The same doubling is why the device page registers its
                // tips twice.
                static const struct { int id; int label; const wchar_t* text; } kT[] = {
                // No second id: this one has no separate label to hover.
                { IDC_STATUS_LOAD, 0,
                  L"Measure how long the hub takes to produce one period "
                  L"of audio, and show it as the Load section at the top "
                  L"of this pane.\n\n"
                  L"OFF BY DEFAULT, and the tick box starts and stops the "
                  L"MEASURING, not just the display. With it clear nothing "
                  L"is timed at all.\n\n"
                  L"WHAT THE NUMBERS MEAN. Audio arrives in periods. Every "
                  L"period the hub has to pull each source, resample the "
                  L"ones on a different clock, apply the faders and sum "
                  L"them \x2014 and be finished before the device asks for "
                  L"the next block, because it will not wait. Load is how "
                  L"long that took against how long it had.\n\n"
                  L"Mixer \x2014 the mixing itself.\n"
                  L"Dest \x2014 converting the mix for one device. Only "
                  L"exists with two or more devices; with one, the mix "
                  L"goes straight to the wire and this reads as a dash.\n"
                  L"Total \x2014 the two added up.\n\n"
                  L"READ THE PEAK, NOT THE MEAN. Audio does not fail on "
                  L"average: one period over budget is one gap you hear. "
                  L"A mean of 5% with a peak at 95% is a machine on the "
                  L"edge that looks healthy.\n\n"
                  L"Under 25% is comfortable. Over 75% is one bad moment "
                  L"from a dropout \x2014 raise the ASIO buffer. LATE means "
                  L"it already happened, and counts how often.\n\n"
                  L"With several devices the rows run on separate threads, "
                  L"so read Mixer and Dest against their own budgets for "
                  L"dropout risk; Total is then how much CPU a period "
                  L"costs, not a deadline anything has to meet.\n\n"
                  L"Leaving it on is cheap \x2014 about 0.002% of a period, "
                  L"two clock reads. It is off by default because an "
                  L"instrument should run when someone is reading it." },
                { IDC_STATUS_NOTICES, 0,
                  L"Every tray notification this panel has shown, newest "
                  L"first, with the full text: a device refused, lost, or "
                  L"opened with a limit, an aggregate's clock changing.\n\n"
                  L"Windows does not keep these balloons - opening its "
                  L"notification list once clears them, and Do Not Disturb "
                  L"hides them altogether - so the panel keeps the last 20 "
                  L"itself, across restarts." },
                // Not on the "Hub service:" label: that one shows the
                // service's pid, registered below with the pause button.
                { IDC_STATUS_SVC_START, 0,
                  L"The hub service, emusbk_hubd.exe, runs the mixer, the "
                  L"sample-rate conversion, hardware capture and playing the "
                  L"mix to your devices. It has no window: the pane above is "
                  L"its status.\n\n"
                  L"This panel never runs any of that itself. With the "
                  L"service stopped, nothing goes through the mixer.\n\n"
                  L"It starts by itself when you log on. Start runs it now." },
                { IDC_STATUS_SVC_RESTART, 0,
                  L"Stop the hub service and start it again. The mixer and "
                  L"the hub's routes go silent for a moment." },
                { IDC_STATUS_SVC_STOP, 0,
                  L"Stop the hub service. The mixer and the hub's routes stay "
                  L"silent until you start it again or log on again.\n\n"
                  L"A recording in progress is finished and closed first." },
                };
                for (int k = 0; k < (int)_countof(kT); k++) {
                    const int ids[2] = { kT[k].id, kT[k].label };
                    for (int w = 0; w < 2; w++) {
                        HWND cb = GetDlgItem(hDlg, ids[w]);
                        if (!cb) continue;
                        TTTOOLINFOW ti;
                        memset(&ti, 0, sizeof(ti));
                        ti.cbSize   = sizeof(ti);
                        ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
                        ti.hwnd     = hDlg;
                        ti.uId      = (UINT_PTR)cb;
                        ti.lpszText = (LPWSTR)kT[k].text;
                        SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                    }
                }
                // Two tips whose text follows a state - the service's pid,
                // and what the pause button would do now - so the text is
                // asked for each time the tip shows (TTN_GETDISPINFOW in
                // WM_NOTIFY) instead of stored here and kept in step.
                static const int kLive[] = { IDC_STATUS_SVC_LABEL, IDC_STATUS_PAUSE };
                for (int k = 0; k < (int)_countof(kLive); k++) {
                    HWND cw = GetDlgItem(hDlg, kLive[k]);
                    if (!cw) continue;
                    TTTOOLINFOW ti;
                    memset(&ti, 0, sizeof(ti));
                    ti.cbSize   = sizeof(ti);
                    ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
                    ti.hwnd     = hDlg;
                    ti.uId      = (UINT_PTR)cw;
                    ti.lpszText = LPSTR_TEXTCALLBACKW;
                    SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                }
            }
        }
        return TRUE;
    case WM_NOTIFY: {
        LPNMHDR nh = (LPNMHDR)lp;
        // The two tips registered with LPSTR_TEXTCALLBACKW, asked for as
        // they show. The buffer outlives this call, as the tooltip needs.
        if (nh && nh->code == TTN_GETDISPINFOW) {
            NMTTDISPINFOW* di = (NMTTDISPINFOW*)lp;
            static wchar_t text[160];
            const HWND from = (HWND)nh->idFrom;
            if (from == GetDlgItem(hDlg, IDC_STATUS_SVC_LABEL)) {
                StatusServiceTipText(text, _countof(text));
                di->lpszText = text;
                return TRUE;
            }
            if (from == GetDlgItem(hDlg, IDC_STATUS_PAUSE)) {
                const PanelState* pst = RecPanelState(hDlg);
                // The button shows the ACTION (see the glyph below), so
                // the tip names the same action.
                wcsncpy_s(text, _countof(text),
                          (pst && pst->status_paused)
                              ? L"Resume the live readings in this pane."
                              : L"Pause the live readings: the text stops "
                                L"changing so a number can be read. The hub "
                                L"and the audio carry on.",
                          _TRUNCATE);
                di->lpszText = text;
                return TRUE;
            }
            break;
        }
        // Owner-drawn pause / play glyph. GDI shapes rather than a font
        // character: no glyph to be missing, and both symbols are sized
        // from the button rect so they match each other at any DPI.
        if (nh && nh->code == NM_CUSTOMDRAW &&
            nh->idFrom == IDC_STATUS_PAUSE) {
            LPNMCUSTOMDRAW nm = (LPNMCUSTOMDRAW)lp;
            // THE SAME TWO-STAGE SCHEME THE RECORDER TRANSPORT USES:
            // let the theme draw the whole button, then lay our glyph
            // over it at POSTPAINT.
            //
            // This button used to return CDRF_SKIPDEFAULT instead, which
            // does not do what it sounds like - comctl32 paints a push
            // button's themed background before custom draw is consulted
            // - so it got the themed background anyway, and differed
            // from the transport buttons only in ways nobody chose.
            //
            // The hover fade comes with the theme. That is the cost of
            // looking like every other glyph button in the panel, and
            // matching them is worth more than removing it: the
            // alternative is dropping the theme, which takes the frame
            // with it and makes this the one button that looks unlike
            // the rest.
            if (nm->dwDrawStage == CDDS_PREPAINT) {
                SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_NOTIFYPOSTPAINT);
                return TRUE;
            }
            if (nm->dwDrawStage != CDDS_POSTPAINT) return FALSE;
            PanelState* pst = RecPanelState(hDlg);
            const int paused = pst ? pst->status_paused : 0;
            // Same ink ratio the recorder transport uses, so this
            // button and those read as one family rather than two
            // near-misses.
            const int h  = nm->rc.bottom - nm->rc.top;
            int ink = (h * REC_ICON_INK_PCT) / 100; if (ink < 5) ink = 5;
            const int cx = (nm->rc.left + nm->rc.right) / 2;
            const int cy = (nm->rc.top + nm->rc.bottom) / 2;
            const COLORREF clr = RGB(0x40, 0x40, 0x40);
            HBRUSH br    = CreateSolidBrush(clr);
            HPEN   pen   = CreatePen(PS_SOLID, 1, clr);
            HBRUSH oldBr = (HBRUSH)SelectObject(nm->hdc, br);
            HPEN   oldPn = (HPEN)SelectObject(nm->hdc, pen);
            if (paused) {
                // PLAY: a right-pointing triangle, meaning "resume".
                // The button shows the ACTION, not the state - the same
                // convention every transport uses.
                POINT t[3] = { { cx - ink / 3, cy - ink / 2 },
                               { cx - ink / 3, cy + ink / 2 },
                               { cx + ink / 2, cy } };
                Polygon(nm->hdc, t, 3);
            } else {
                // PAUSE: two bars.
                int bw = ink / 3; if (bw < 2) bw = 2;
                int gap = bw;
                RECT a = { cx - gap / 2 - bw, cy - ink / 2,
                           cx - gap / 2,      cy + ink / 2 };
                RECT c2 = { cx + gap / 2,      cy - ink / 2,
                            cx + gap / 2 + bw, cy + ink / 2 };
                FillRect(nm->hdc, &a,  br);
                FillRect(nm->hdc, &c2, br);
            }
            SelectObject(nm->hdc, oldBr);
            SelectObject(nm->hdc, oldPn);
            DeleteObject(br);
            DeleteObject(pen);
            SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_DODEFAULT);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_STATUS_NOTICES && HIWORD(wp) == BN_CLICKED) {
            NoticesDialog(hDlg);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_STATUS_LOAD) {
            const int on = (IsDlgButtonChecked(hDlg, IDC_STATUS_LOAD)
                            == BST_CHECKED);
            g_load_prof_want = on;
            MixerWriteDword(L"ShowLoad", (DWORD)on);
            // Applied on the next refresh as well as here: the DLL may
            // not have been loaded when this page was created, and the
            // refresh reconciles against what the hub REPORTS, so a DLL
            // reload cannot leave the box ticked over a dead switch.
            {
                PanelState* pst = RecPanelState(hDlg);
                if (pst && pst->m.hub_api.set_load_prof) {
                    pst->m.hub_api.set_load_prof(on);
                }
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_STATUS_SVC_START ||
            LOWORD(wp) == IDC_STATUS_SVC_RESTART ||
            LOWORD(wp) == IDC_STATUS_SVC_STOP) {
            PanelState* pst = RecPanelState(hDlg);
            if (LOWORD(wp) == IDC_STATUS_SVC_START) {
                HubServiceStart();
            } else if (LOWORD(wp) == IDC_STATUS_SVC_RESTART) {
                HubServiceRestart();
            } else {
                // Asked, because it silences the mixer and nothing in this
                // panel will bring it back until someone presses Start.
                if (MessageBoxW(hDlg,
                        L"Stop the hub service?\n\n"
                        L"The mixer and the hub's routes stay silent until you "
                        L"start it again.",
                        L"E-mu USB Audio",
                        MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) != IDOK) {
                    return TRUE;
                }
                HubServiceStop();
            }
            // Say so now rather than on the next tick.
            if (pst) HubStatusTick(pst);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_STATUS_PAUSE) {
            PanelState* pst = RecPanelState(hDlg);
            if (pst) {
                pst->status_paused = !pst->status_paused;
                InvalidateRect(GetDlgItem(hDlg, IDC_STATUS_PAUSE), NULL, TRUE);
            }
            return TRUE;
        }
        break;
    case WM_TIMER:
        // The next step of the dots in "Starting..." and the like: run the
        // status tick now instead of waiting up to 750 ms for it. Started
        // and ended by StatusServiceButtons.
        if (wp == STATUS_SVC_ANIM_TIMER) {
            PanelState* pst = RecPanelState(hDlg);
            if (pst) HubStatusTick(pst);
            return TRUE;
        }
        break;
    case WM_CONTEXTMENU: {
        // Right-click on the live-status pane: one item, Copy.
        //
        // The pane is the thing people paste into a bug report, and a
        // read-only RICHEDIT offers no menu of its own unless the host
        // supplies one - so selecting text and right-clicking did
        // nothing, which reads as the selection not having worked.
        //
        // WM_CONTEXTMENU arrives here rather than at the control because
        // DefWindowProc forwards it to the parent, so no subclassing is
        // needed.
        HWND rich = GetDlgItem(hDlg, IDC_STATUS_TEXT);
        if ((HWND)wp != rich || !rich) break;

        // Enabled only with a real selection: EM_GETSEL reports an empty
        // range as start == end. A permanently enabled Copy that silently
        // copies nothing is worse than a greyed one that explains itself.
        DWORD sel_a = 0, sel_b = 0;
        SendMessageW(rich, EM_GETSEL, (WPARAM)&sel_a, (LPARAM)&sel_b);
        const int has_sel = (sel_a != sel_b);

        POINT pt = { (int)(short)LOWORD(lp), (int)(short)HIWORD(lp) };
        if (pt.x == -1 && pt.y == -1) {
            // Keyboard (Shift+F10 / menu key): no cursor to use, so
            // anchor to the control instead of popping up at 0,0.
            RECT rc;
            GetWindowRect(rich, &rc);
            pt.x = rc.left + 8;
            pt.y = rc.top + 8;
        }

        HMENU menu = CreatePopupMenu();
        if (!menu) break;
        AppendMenuW(menu, MF_STRING | (has_sel ? MF_ENABLED : MF_GRAYED),
                    1, L"Copy");
        const int cmd = (int)TrackPopupMenu(
            menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
            pt.x, pt.y, 0, hDlg, NULL);
        DestroyMenu(menu);
        if (cmd == 1) SendMessageW(rich, WM_COPY, 0, 0);
        return TRUE;
    }

    case WM_CTLCOLORSTATIC:
        // A read-only EDIT paints with the disabled-window brush by
        // default, which reads as "greyed out / inactive" for a pane
        // whose whole job is to look live. Force the normal window
        // colours so it reads as text, not as a dead control.
        if ((HWND)lp == GetDlgItem(hDlg, IDC_STATUS_TEXT)) {
            SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
            SetTextColor((HDC)wp, GetSysColor(COLOR_WINDOWTEXT));
            return (INT_PTR)GetSysColorBrush(COLOR_WINDOW);
        }
        // "Hub service:" carries the service's state as its colour - green
        // running, red stopped, orange not responding, unchanged between - see
        // StatusServiceButtons. Transparent over the page, as the About page
        // draws its coloured labels; StatusServiceButtons redraws the area
        // behind it when the colour changes.
        if ((HWND)lp == GetDlgItem(hDlg, IDC_STATUS_SVC_LABEL)) {
            COLORREF c;
            if (!StatusServiceColour(&c)) return FALSE;
            SetTextColor((HDC)wp, c);
            SetBkMode((HDC)wp, TRANSPARENT);
            return (INT_PTR)GetStockObject(NULL_BRUSH);
        }
        return FALSE;
    }
    return FALSE;
}

// Compose + publish the hub status: Mixer-tab text and tray tooltip.
// Called from the 750 ms timer. It READS the hub service's status block
// and never starts a hub: the panel has hosted nothing since step 4 of
// docs/windows-hubd-plan.md, and the retry that used to take a hub over
// from an exiting panel went with it.
// TWO row layouts, and which one you get depends on WHAT THE THING IS,
// not on which side of the bus it sits.
//
//   PHYSICAL (a device, source or sink) is a clock-and-transport story:
//   how full its buffer is against target, what correction holds it
//   there, and what it has lost. Host and rate are omitted because they
//   are constants - the hub owns every device, and every device runs at
//   the bus rate by construction now.
//
//   VIRTUAL (an endpoint, source or sink) is an identity story: which
//   application is on it and at what rate, since that one CAN differ and
//   a silent resample is otherwise invisible.
//
// Sources and sinks of the same kind therefore read identically, which
// is the point: the eye compares down a column, not across the pane.
#define STATUS_NA EMU_STATUS_NA          // the shared unit's dash

// The mix chosen for one sink, by the NAME the hub reports for it.
//
// The Status pane knows a destination by name; the setting is keyed by
// the matrix COLUMN. The column's HUB name is that name - the hub takes a
// device's own name ("0404 (2)") and a virtual's own name, which is
// MatrixColHubName - so matching on it is the bridge, and it needs no
// new field in the status struct to carry a key that already exists
// twice.
//
// Read every refresh rather than cached: the Router can be changed while
// the Status tab is open, and a cached value would sit there stale
// saying the mix is somewhere it no longer is.
static int StatusSinkCol(PanelState* st, const wchar_t* name) {
    if (!st || !name || !name[0]) return 0;
    // Aggregate columns too: the hub reports an aggregate as one sink
    // under its own name (HubFoldAggRows), found here like a box's.
    const int n_cols = MatrixColCount(&st->m);
    for (int c = 1; c < n_cols; c++) {
        // The hub's name for the column: a box renamed in the panel
        // keeps its own name there (MatrixColHubName).
        wchar_t hdr[64];
        MatrixColHubName(&st->m, c, hdr, _countof(hdr));
        if (hdr[0] && _wcsicmp(hdr, name) == 0) return c;
    }
    return 0;
}

static int StatusSinkMix(PanelState* st, const wchar_t* name) {
    const int c = StatusSinkCol(st, name);
    return c ? RoutingSinkMixGet(&st->m, c) : 0;
}

// A sink's name for DISPLAY, with the pair a four-channel box plays:
// `0204 USB 3/4`.
//
// Decorated here rather than in the hub, for the reason StatusMemberLabel
// gives below: the hub's name is what StatusSinkMix finds the column by, so
// it stays undecorated. The pair and when it exists are the Router cell's
// own rule (RoutingSinkPairCount / RoutingSinkPairGet in the model), so the
// row names a pair exactly where the Router draws the selector. An
// aggregate is the same: one sink under its own name, its pair from its
// column - in numbers, as the Router cell writes it, since an aggregate
// can have a 5/6.
//
// And by the name the panel shows for a renamed box (ModelShownLabel).
static const wchar_t* StatusSinkLabel(PanelState* st, const wchar_t* name,
                                      wchar_t* out, size_t cch) {
    if (!st || !name || !out || !cch) return name;
    wchar_t shown[96];
    ModelShownLabel(&st->m, name, shown, _countof(shown));
    const int c = StatusSinkCol(st, name);
    // A box's OUTPUT DELAY rides on its name (emusbk_panel_delay.c). Not on
    // an aggregate's one row: its members each have their own.
    wchar_t dly[32];
    dly[0] = L'\0';
    if (c && !MatrixColIsAggregate(&st->m, c)) {
        wchar_t hk[EMUSBK_ROUTE_KEY_CCH];
        RoutingColKey(&st->m, c, hk, _countof(hk));
        const unsigned long us = OutDelayAppliedUs(hk);
        if (us > 0) swprintf(dly, _countof(dly), L" (+%.1fms)", (double)us / 1000.0);
    }
    if (!c || RoutingSinkPairCount(&st->m, c) < 2) {
        swprintf(out, cch, L"%s%s", shown, dly);
        return out;
    }
    // Every pair the mixer plays on: an aggregate's mirror ticks
    // (RoutingSinkPairMaskGet), `SuperAudio 1/2+3/4`; else the one pair.
    const unsigned mask = RoutingSinkPairMaskGet(&st->m, c);
    swprintf(out, cch, L"%s", shown);
    const wchar_t* sep = L" ";
    for (int p = 0; p < 31; p++) {
        if (!(mask & (1u << p))) continue;
        const size_t used = wcslen(out);
        if (used + 1 >= cch) break;
        swprintf(out + used, cch - used, L"%s%d/%d", sep, p * 2 + 1, p * 2 + 2);
        sep = L"+";
    }
    if (dly[0]) wcsncat_s(out, cch, dly, _TRUNCATE);
    return out;
}

// How many names the hub's ", " list holds (dest_all_names) - the split
// ModelShownLabel makes. 0 for an empty list.
static int StatusNameListCount(const wchar_t* list) {
    if (!list || !list[0]) return 0;
    int n = 1;
    for (const wchar_t* p = list; (p = wcsstr(p, L", ")) != NULL; p += 2) n++;
    return n;
}

// A destination row's note: the shared wording (EmuStatusDestNote), except
// that a row the hub yielded to a host (EMUSBK_HUB_PUMP_DEV_HELD, rule A)
// names the program - from the box's own block, while that host streams.
// `hub_name` is the row's name as the hub wrote it, the box's own name.
static const wchar_t* StatusDestNoteFor(PanelState* st, int state,
                                        const wchar_t* hub_name,
                                        wchar_t* out, size_t cch) {
    if (state != EMUSBK_HUB_PUMP_DEV_HELD || !st || !hub_name) {
        return EmuStatusDestNote(state);
    }
    for (int i = 0; i < st->m.n_devs && i < MAX_DEVS; i++) {
        if (_wcsicmp(st->m.dev_name[i], hub_name) != 0) continue;
        wchar_t exe[80];
        const DWORD pid = st->shared_views[i]
                              ? (DWORD)EmuReadPid(st->shared_views[i]->owner_pid) : 0;
        if (pid && PidToExeBasename(pid, exe, _countof(exe))) {
            _snwprintf_s(out, cch, _TRUNCATE, L"   paused, %s has it", exe);
            return out;
        }
        break;
    }
    return EmuStatusDestNote(state);
}

// A label from the hub as the panel shows it, into `out` - which is
// returned, so it reads inline in an STLINE.
static const wchar_t* StatusShown(PanelState* st, const wchar_t* hub_label,
                                  wchar_t* out, size_t cch) {
    ModelShownLabel(st ? &st->m : NULL, hub_label, out, cch);
    return out;
}

#define STATUS_PHYS_HDR EMU_STATUS_PHYS_HDR   // the shared unit's
// No Correction column here on purpose. On a virtual SINK there is
// nothing to report — the cursor and occupancy servo that consume the
// MixerOut ring live in that host's own driver instance, not in the hub.
// On a virtual SOURCE the input servo does act, but the figure is only
// meaningful when a hardware device clocks the bus; against the software
// clock both sides come off QPC and it reads zero. Engineering numbers
// live in the Physical layout, identity lives here.
#define STATUS_VIRT_HDR EMU_STATUS_VIRT_HDR


// -1 for drops/usb means "does not apply". `ppm_valid` is separate
// because 0 ppm is a real and common reading, not a missing one.
// `mix`: 0-based mix index for a SINK row, or -1 on a Source row, where
// the column does not exist. One formatter either way - the columns
// after it move by exactly the field width, and having a second
// formatter is how two blocks stop agreeing on where a column is.
// A member's name for DISPLAY, with an aggregate's input pair appended.
//
// Decorated here rather than in the hub, because a member's label is its
// IDENTITY over there: it is the channel-strip registry key and the
// string the matrix tint matches on. Appending the pair at the source
// would rename the fader and silently orphan it, and would change that
// name every time the pair moved.
//
// Only aggregates get a suffix - a device has one pair and nothing to
// disambiguate. A device renamed in the panel shows that name instead
// (ModelShownLabel), for the same reason: the hub's label is the key.
static const wchar_t* StatusMemberLabel(PanelState* st, const wchar_t* name,
                                        wchar_t* out, size_t cch) {
    if (!st || !name || !out || !cch) return name;
    for (int a = 0; a < st->m.n_aggregates; a++) {
        if (_wcsicmp(st->m.aggregates[a].name, name) != 0) continue;
        const int pr = RoutingSrcPairGet(&st->m, MatrixAggColFirst(&st->m) + a);
        swprintf(out, cch, L"%s %d/%d", name, pr * 2 + 1, pr * 2 + 2);
        return out;
    }
    return StatusShown(st, name, out, cch);
}

// The NAME COLUMN IS EMU_STATUS_NAME_FIELD WIDE and the field does not
// enforce it: a longer name pushes every column after it right, and the row stops
// lining up with the header and with its neighbours. A table whose
// columns move is harder to read than one with an elided name.
//
// The rule itself - which part of a name survives, and why the field is
// one wider than the name it holds - is in the shared unit, where the Qt
// panel reads the same reasoning.

static const wchar_t* StatusElide(const wchar_t* name, wchar_t* out,
                                  size_t cch) {
    return EmuStatusElide(name, out, cch);       // the shared unit's
}

static void StatusFmtPhys(wchar_t* out, size_t cch, const wchar_t* name,
                          int mix,
                          int backlog, int target, int ppm, int ppm_valid,
                          long drops, long usb, const wchar_t* note) {
    // The row format is the shared unit's, so a Physical row means the
    // same thing in the Qt panel.
    EmuStatusFmtPhys(out, cch, name, mix, backlog, target, ppm, ppm_valid,
                     drops, usb, note);
}

static void StatusFmtVirt(wchar_t* out, size_t cch, const wchar_t* name,
                          int mix,
                          const wchar_t* host, int rate, long drops,
                          const wchar_t* state) {
    EmuStatusFmtVirt(out, cch, name, mix, host, rate, drops, state);
}

// The status text as LAST WRITTEN to the pane, so "did it change?" is a
// compare against our own copy instead of reading 32 KB back out of the
// rich edit every tick (audit Phase 2, item 4). A static, not a
// PanelState field: PanelState lives on wWinMain's stack and 32 KB does
// not belong there; the pane is a singleton anyway.
static wchar_t g_status_last[2 * 8192];

// ---- the last share mode each session was SEEN playing in -----------
//
// Windows reports whether an endpoint is held exclusively, never a
// stopped session's mode, so a session that is inactive now has no mode
// anyone can read. What the pane CAN say is how it was last seen playing -
// labelled `was …`, because a stopped session tagged plainly `exclusive`
// is a claim about now, and two rows could then both say it while one
// app really holds the endpoint.
//
// KEYED BY BRIDGE NAME, PROCESS ID, APP NAME AND SESSION. The name, not
// the slot index: slots compact, and an index cached into a compacted list
// describes whoever moved into it. The pid, so a restarted app - a new
// process - starts over instead of inheriting its predecessor's mode.
// The app name as well, so a pid Windows has recycled cannot either.
// And the SESSION (BridgeSession.sid), because one process can own several
// sessions on one endpoint: a player has two on its output device, one per
// session GUID it opens streams under (measured 2026-09-17). Keyed by pid
// and name alone they shared one entry, and the stopped one showed
// `was exclusive` measured on the one that was playing. The pid stays in the
// key: a session opened under a fixed GUID has the same identifier in every
// process that uses it.
//
// Only while the Status tab is open: that is the only time the session
// probe runs (it costs the UI thread 2-3 ms, measured 2026-09-09). An app
// that played and stopped while another tab was showing reads as a dash,
// which is the honest answer - nobody saw it.
//
// UI thread only - HubStatusTick's three callers are all in the dialog
// procedure - so no lock. A full table evicts the entry seen longest ago,
// which only ever turns a remembered mode back into a dash.
#define STATUS_MODE_MEMO_MAX  64
#define STATUS_MODE_SHARED     1
#define STATUS_MODE_EXCLUSIVE  2

typedef struct {
    wchar_t       bridge[80];   // VirtualEntry.name
    wchar_t       app[64];      // BridgeSession.name
    unsigned long pid;
    unsigned int  sid;          // BridgeSession.sid
    int           mode;         // STATUS_MODE_*, 0 = free slot
    unsigned long seen;         // g_mode_memo_clock when last touched
} StatusModeMemo;

static StatusModeMemo g_mode_memo[STATUS_MODE_MEMO_MAX];
static unsigned long  g_mode_memo_clock;

static StatusModeMemo* StatusModeFind(const wchar_t* bridge,
                                      const BridgeSession* s) {
    for (int i = 0; i < STATUS_MODE_MEMO_MAX; i++) {
        StatusModeMemo* e = &g_mode_memo[i];
        if (e->mode && e->pid == s->pid && e->sid == s->sid &&
            wcscmp(e->app, s->name) == 0 &&
            _wcsicmp(e->bridge, bridge) == 0) {
            return e;
        }
    }
    return NULL;
}

// An ACTIVE session was just measured in `mode`.
static void StatusModeRemember(const wchar_t* bridge, const BridgeSession* s,
                               int mode) {
    StatusModeMemo* e = StatusModeFind(bridge, s);
    if (!e) {
        StatusModeMemo* oldest = &g_mode_memo[0];
        for (int i = 0; i < STATUS_MODE_MEMO_MAX && !e; i++) {
            if (!g_mode_memo[i].mode) e = &g_mode_memo[i];
            else if (g_mode_memo[i].seen < oldest->seen) oldest = &g_mode_memo[i];
        }
        if (!e) e = oldest;
        wcsncpy_s(e->bridge, _countof(e->bridge), bridge, _TRUNCATE);
        wcsncpy_s(e->app, _countof(e->app), s->name, _TRUNCATE);
        e->pid = s->pid;
        e->sid = s->sid;
    }
    e->mode = mode;
    e->seen = ++g_mode_memo_clock;
}

// The mode an INACTIVE session was last seen playing in; 0 = never seen.
static int StatusModeRecall(const wchar_t* bridge, const BridgeSession* s) {
    StatusModeMemo* e = StatusModeFind(bridge, s);
    if (!e) return 0;
    e->seen = ++g_mode_memo_clock;
    return e->mode;
}

// Forget this bridge's sessions that are no longer listed. Called ONLY
// when the probe actually ran: with the tab closed the list is empty
// because nobody looked, not because the sessions ended.
static void StatusModeForgetGone(const wchar_t* bridge,
                                 const BridgeSession* list, int n) {
    for (int i = 0; i < STATUS_MODE_MEMO_MAX; i++) {
        StatusModeMemo* e = &g_mode_memo[i];
        if (!e->mode || _wcsicmp(e->bridge, bridge) != 0) continue;
        int present = 0;
        for (int k = 0; k < n; k++) {
            if (list[k].pid == e->pid && list[k].sid == e->sid &&
                wcscmp(list[k].name, e->app) == 0) {
                present = 1;
                break;
            }
        }
        if (!present) e->mode = 0;
    }
}

// The three service buttons follow the service's state: each is enabled
// only when it can do something. EnableWindow is a no-op when the state
// does not change, so running it every tick costs nothing and repaints
// nothing.
static void StatusServiceButtons(PanelState* st, const HubServiceView* v) {
    // The label's colour and tooltip read what is SHOWN; kept whether or
    // not the page exists yet, so its first paint is already right.
    COLORREF before_c = 0, after_c = 0;
    const int before = StatusServiceColour(&before_c);
    g_svc_view_valid = 1;

    // What is presented. A move - starting, stopping, restarting - is shown
    // as it happens, and then held for the rest of STATUS_SVC_MIN_MOVE_MS
    // if the service settled sooner. During the move the pane prints it,
    // the tooltip names it and the label keeps the colour it had; the
    // settled state and its colour are shown only once the hold is over.
    const ULONGLONG now = GetTickCount64();
    const int moving = (v->state == HUBSVC_STARTING || v->state == HUBSVC_STOPPING);
    if (moving) {
        if (!g_svc_move_since) {
            g_svc_move_since   = now;
            g_svc_move_restart = 0;
        }
        // Only the stop half of a Restart says so; remember it for the
        // start half.
        if (v->restarting) g_svc_move_restart = 1;
        g_svc_view        = *v;
        g_svc_show_moving = 1;
    } else if (g_svc_move_since && now - g_svc_move_since < STATUS_SVC_MIN_MOVE_MS) {
        g_svc_show_moving = 1;          // settled, still showing the move
    } else {
        g_svc_move_since   = 0;
        g_svc_move_restart = 0;
        g_svc_show_moving  = 0;
        g_svc_view         = *v;
        // Only a SETTLED state moves the colour.
        if (v->state == HUBSVC_RUNNING) {
            g_svc_colour = SVC_COLOUR_GREEN;
        } else if (v->state == HUBSVC_STOPPED) {
            g_svc_colour = SVC_COLOUR_RED;
        } else if (v->state == HUBSVC_NOT_RESPONDING) {
            g_svc_colour = SVC_COLOUR_ORANGE;
        }
    }
    const int after  = StatusServiceColour(&after_c);

    HWND page = st ? st->hwnd_page_status : NULL;
    if (!page) return;

    // Step the dots while a move is shown; no timer otherwise.
    if (g_svc_show_moving && !g_svc_animating) {
        if (SetTimer(page, STATUS_SVC_ANIM_TIMER, STATUS_SVC_ANIM_MS, NULL)) {
            g_svc_animating = 1;
        }
    } else if (!g_svc_show_moving && g_svc_animating) {
        KillTimer(page, STATUS_SVC_ANIM_TIMER);
        g_svc_animating = 0;
    }

    // Repaint the label only when its colour changes. It draws its text
    // transparently, so the PAGE repaints the area behind it first -
    // painting new text over old of another colour would leave the old
    // anti-aliased edges showing.
    if (before != after || before_c != after_c) {
        HWND label = GetDlgItem(page, IDC_STATUS_SVC_LABEL);
        if (label) {
            RECT rc;
            GetWindowRect(label, &rc);
            MapWindowPoints(NULL, page, (POINT*)&rc, 2);
            RedrawWindow(page, &rc, NULL,
                         RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
        }
    }

    const int alive = (v->state == HUBSVC_RUNNING ||
                       v->state == HUBSVC_NOT_RESPONDING);
    EnableWindow(GetDlgItem(page, IDC_STATUS_SVC_START),
                 v->state == HUBSVC_STOPPED);
    EnableWindow(GetDlgItem(page, IDC_STATUS_SVC_RESTART), alive);
    // STARTING too: a service that came up but is not publishing can be
    // told to stop without waiting for it to be declared stuck.
    EnableWindow(GetDlgItem(page, IDC_STATUS_SVC_STOP),
                 alive || v->state == HUBSVC_STARTING);
}

void HubStatusTick(PanelState* st) {
    // Sized for the whole pane at its widest: 16 mixer members and up to
    // EMUSBK_MAX_MESH_ROWS mesh rows, each a full line. At 1024 the pane
    // silently stopped part-way through — STLINE just declines to append
    // once it is full, so the Status tab would have looked complete while
    // omitting whole sections.
    wchar_t text[8192];
    wchar_t tip[128];

    // Report the mixer-only migration once the tray icon exists to carry
    // it. Routes that vanish without a word are indistinguishable from a
    // bug, and this one changes what the user hears.
    if (st->m.routing_dropped && st->tray_added) {
        wchar_t msg[256];
        swprintf(msg, _countof(msg),
                 L"%d capture route%s removed: a device's input reaches "
                 L"the Mixer column and nothing else.\n\nTick the device "
                 L"into Mixer, and take it from the Mixer row.",
                 st->m.routing_dropped, st->m.routing_dropped == 1 ? L"" : L"s");
        TrayNotify(st, L"Routing updated", msg);
        st->m.routing_dropped = 0;
    }

    // The first-run setup the hub service did (FirstRunRoutingApply): said
    // once, by whichever panel runs first, then deleted. Looked for every
    // two seconds, not on every tick: it is one value nobody waits on.
    {
        static ULONGLONG next_look = 0;
        const ULONGLONG now = GetTickCount64();
        if (st->tray_added && now >= next_look) {
            wchar_t note[256];
            next_look = now + 2000;
            if (EmuSettingsGetString(EMU_SETTINGS_USER, FIRSTRUN_KEY, FIRSTRUN_NOTICE_VALUE,
                                     note, _countof(note)) && note[0]) {
                TrayNotify(st, L"E-mu USB Audio is set up", note);
                EmuSettingsDeleteValue(EMU_SETTINGS_USER, FIRSTRUN_KEY, FIRSTRUN_NOTICE_VALUE);
            }
            // What a host hit on one of our entries
            // (EMUSBK_REG_HOST_NOTICE_VALUE): taken, and said if it is
            // recent - one left while no panel ran is old news by now.
            wchar_t rec[600];
            if (EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W,
                                     EMUSBK_REG_HOST_NOTICE_VALUE,
                                     rec, _countof(rec)) && rec[0]) {
                EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W,
                                       EMUSBK_REG_HOST_NOTICE_VALUE);
                // Four '|' fields, then the text - which is the REST of the
                // line, so it is cut by hand rather than tokenised.
                wchar_t* f[4] = { NULL, NULL, NULL, NULL };
                wchar_t* p = rec;
                int nf = 0;
                for (; nf < 4 && p; nf++) {
                    f[nf] = p;
                    wchar_t* bar = wcschr(p, L'|');
                    if (bar) { *bar = L'\0'; p = bar + 1; } else { p = NULL; }
                }
                const wchar_t* said = p;      // what the host was told
                const unsigned long stamp = f[0] ? wcstoul(f[0], NULL, 10) : 0;
                const unsigned long now_s = (unsigned long)(_time64(NULL) & 0xFFFFFFFFu);
                if (nf == 4 && said && (unsigned long)(now_s - stamp) <= 60ul) {
                    // A box by the name this panel shows; an endpoint as is.
                    wchar_t subj[64];
                    if (_wcsnicmp(f[2], L"hw_", 3) == 0) {
                        ModelHwKeyName(&st->m, f[2], subj, _countof(subj));
                    } else {
                        wcsncpy_s(subj, _countof(subj), f[2], _TRUNCATE);
                    }
                    const wchar_t* title =
                        f[1][0] == EMU_HOST_NOTICE_CLOCK   ? L"Aggregate clock" :
                        f[1][0] == EMU_HOST_NOTICE_RATE    ? L"Rate not tried" :
                        f[1][0] == EMU_HOST_NOTICE_LOST    ? L"Device lost" :
                        f[1][0] == EMU_HOST_NOTICE_LIMITED ? L"Device opened with a limit"
                                                           : L"Device not opened";
                    wchar_t msg[256];
                    if (f[1][0] == EMU_HOST_NOTICE_CLOCK || f[1][0] == EMU_HOST_NOTICE_RATE) {
                        // The hub's own news, not a host's: no program to name.
                        _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"%s: %s", subj, said);
                    } else {
                        _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"%s, %s: %s",
                                     f[3], subj, said);
                    }
                    TrayNotify(st, title, msg);
                }
            }
        }
    }

    // Compose the Status pane only while it is actually on screen. The
    // hub snapshot itself is still taken every tick — the routing matrix
    // paints device ownership from it and the tray tooltip needs it — but
    // formatting a few dozen lines nobody can see is pure waste, and the
    // panel spends most of its life hidden in the tray.
    const int pane_open = st->hwnd_page_status &&
                          !st->status_paused &&
                          IsWindowVisible(st->hwnd_page_status) &&
                          IsWindowVisible(st->hwnd_main);

    if (!st->m.hub_api.get_status) {
        // Only before HubClientBind has run - it binds get_status always.
        wcscpy_s(text, _countof(text), L"Hub: not connected yet.");
        wcsncpy_s(tip, _countof(tip), kMainCaption, _TRUNCATE);
    } else {
        // THE HUB IS THE SERVICE'S. The panel never hosts it (owner,
        // 2026-09-16), so there is no local status to ask for: the service
        // publishes its status (hub/emusbk_hub_status_block.h), and `s` is
        // that when it is running and all zero otherwise - exactly what a
        // stopped in-process hub used to report, so every consumer below
        // reads "nothing running" the way it always has.
        EmusbkHubStatus s;
        memset(&s, 0, sizeof(s));
        s.struct_size = sizeof(s);
        HubServiceView svc;
        HubServiceTick(&svc, &s);
        StatusServiceButtons(st, &svc);
        // A Start that did not take is a problem a person can act on, and
        // with the hub stopped no audio is routed anywhere: the tray says
        // so ONCE per failure. The next Start clears the reason, so a
        // second failure is told again.
        {
            static int s_svc_fail_told;
            if (svc.start_failed && !s_svc_fail_told) {
                wchar_t msg[200];
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"The hub service did not start: %s. Nothing is "
                             L"routed until it runs - Start is on the Status tab.",
                             StatusServiceFailText(svc.start_failed));
                TrayNotify(st, L"Hub service", msg);
            }
            s_svc_fail_told = (svc.start_failed != 0);
        }
        // The service publishes device claims under its own pid; the
        // Devices tab has to recognise that pid as the hub's.
        st->m.hub_host_pid = svc.pid;

        // Reconcile the switch with what the hub actually has running.
        // Pushing only on a DIFFERENCE matters: EmusbkHubSetLoadProf
        // clears the counters, so calling it every tick would reset the
        // peak four times a second and it could never accumulate. The
        // service also refuses to re-apply a state the hub already has,
        // because what it publishes can lag a push by one supervisor pass.
        if (svc.state == HUBSVC_RUNNING && st->m.hub_api.set_load_prof) {
            const int want = PanelWantLoadProf();
            if (want != s.load_prof_on) {
                st->m.hub_api.set_load_prof(want);
                s.load_prof_on = want;
            }
        }

        // Cache for the routing matrix (device-ownership rendering).
        // Repaint when ANYTHING the matrix draws from has changed.
        //
        // dest_all_keys must be in here. Adding a second or third
        // destination changes none of the other three — pump_running
        // stays 1, pump_state stays RUNNING, and dest_hw_key keeps
        // naming the FIRST device — so the new device's cell stayed
        // un-tinted until switching tabs forced a repaint by accident.
        // The matrix now paints from the whole key set, so the whole key
        // set has to drive the invalidate.
        // Mesh liveness has to be in here too: it drives the green tint
        // on DIRECT virtual->hardware cells. The Mixer Out row happened
        // to work because taking a device changes dest_all_keys, but a
        // virtual route changes nothing on this list — so the tint only
        // ever appeared when something else forced a repaint.
        // And which boxes / aggregates a host holds on its own entry (rule
        // A): the paint draws their ticked cells paused, and a host opening
        // a box the hub was not using changes nothing above.
        static unsigned s_held_sig = 0;
        const unsigned held_sig = MatrixHeldSig(st);
        const int held_moved = (held_sig != s_held_sig);
        s_held_sig = held_sig;
        if (!st->m.hub_valid || held_moved ||
            st->m.hub.pump_running     != s.pump_running ||
            st->m.hub.pump_state       != s.pump_state ||
            st->m.hub.n_dests_running  != s.n_dests_running ||
            HubMeshSig(&st->m.hub)     != HubMeshSig(&s) ||
            HubMemberSig(&st->m.hub)   != HubMemberSig(&s) ||
            wcscmp(st->m.hub.dest_hw_key,   s.dest_hw_key)   != 0 ||
            wcscmp(st->m.hub.dest_all_keys, s.dest_all_keys) != 0) {
            if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, FALSE);
        }
        st->m.hub       = s;
        st->m.hub_valid = 1;
        // A Vaux that cannot reach its Player: the tray, once per outage.
        VauxOutageTick(st);

        // While a start, stop or restart is being shown the pane says only
        // that - even once the service is already up again (the move is
        // held on screen for STATUS_SVC_MIN_MOVE_MS).
        if (s.running && !g_svc_show_moving) {
            // LAYOUT: a state line per section, then one parameter per
            // indented line with labels in a fixed-width column.
            //
            // Values change width every tick (0 ppm -> -137 ppm, 512 ->
            // 1024). In a wrapped paragraph that reflows the whole block,
            // so nothing sits still and the eye has to re-find its place
            // on every update. A fixed column does not move.
            wchar_t dest[300];
            // As the panel names them (ModelShownLabel); the list can
            // outgrow `dest` once boxes are renamed, hence _TRUNCATE.
            wchar_t dshown[300];
            // DEVICES as the list names them, not n_dests: an aggregate's
            // members are several destinations to the hub and one name,
            // one device, in its list (the hub writes it once).
            const int n_named = StatusNameListCount(s.dest_all_names);
            if (s.n_dests >= 2 && n_named >= 2) {
                // dest_name holds only the ONE device the single-
                // destination logic picked. Reporting that while three
                // are streaming is worse than useless — it names a
                // device and implies the others are not routed.
                _snwprintf_s(dest, _countof(dest), _TRUNCATE, L"%d devices \x2014 %s",
                             n_named, StatusShown(st, s.dest_all_names, dshown, _countof(dshown)));
            } else if (s.dest_kind == EMUSBK_HUB_DEST_HARDWARE) {
                // One aggregate alone: the list's one name. dest_name is
                // then a member box, the single-destination pick.
                _snwprintf_s(dest, _countof(dest), _TRUNCATE, L"hardware \"%s\"",
                             StatusShown(st, (s.n_dests >= 2 && n_named == 1)
                                                 ? s.dest_all_names : s.dest_name,
                                         dshown, _countof(dshown)));
            } else if (s.dest_kind == EMUSBK_HUB_DEST_VIRTUAL) {
                swprintf(dest, _countof(dest), L"virtual \"%s\"", s.dest_name);
            } else {
                wcscpy_s(dest, _countof(dest), L"no destination (silent)");
            }

            size_t o = 0;
            text[0] = L'\0';
            // 22 leaves a clear gap after the longest label ("Member
            // underruns", 16). At 17 that label ran straight into its
            // value with a single space and read as one word.
            #define ST_ROW  L"    %-22s"
            #define STLINE(...) do { \
                if (pane_open && o + 2 < _countof(text)) { \
                    int n_ = swprintf(text + o, _countof(text) - o, \
                                      __VA_ARGS__); \
                    if (n_ > 0) o += (size_t)n_; else text[o] = L'\0'; \
                } \
            } while (0)

            // ---- audio threads without real-time scheduling ----------
            //
            // At the very TOP, and only when it is not zero. An audio
            // thread MMCSS refused runs at TIME_CRITICAL alone, so every
            // figure below may be its consequence rather than a cause of
            // its own (docs/windows-hubd-plan.md, step 7). The service is
            // two engine copies in one process and publishes each: the
            // hub's threads in its status, the bridge agents' in the bridge
            // block. The pane reports their sum; the wording is the shared
            // unit's.
            if (pane_open) {
                wchar_t nrt[200];
                if (EmuStatusNotRealtimeText(s.audio_threads_not_rt +
                                                 BridgeServiceThreadsNotRealtime(),
                                             nrt, _countof(nrt))) {
                    STLINE(L"  PROBLEM   %s\n\n", nrt);
                }
            }

            // Nothing about the service itself here: the "Hub service:"
            // label under the pane says it by its colour, and its tooltip
            // gives the pid.
            // SIGNAL-FLOW LAYOUT: one bus, its sources, its sinks.
            //
            // Three sections used to repeat the same facts — the device
            // count appeared four times, the rate twice, the names
            // twice. Here every fact appears once, and rows that carry
            // no information are omitted rather than printed as zero: a
            // pane where every line is always present teaches the eye
            // to skim past it.
            // ---- Load: what a period costs against what it has ----
            //
            // FIRST section on purpose. It answers "is this machine
            // keeping up", and when the answer is no every number below
            // is a consequence rather than a cause - so it should be
            // read before them, not found after scrolling past them.
            //
            // Everything is a PERCENTAGE because microseconds alone say
            // nothing: 300 us is comfortable at an 8 ms period and
            // impossible at 1 ms. The peak is second and never decays,
            // because audio does not fail on average - one period over
            // budget is one audible gap.
            //
            // The whole section is gated on the switch, TITLE INCLUDED.
            // Printing a heading over an explanation of its own absence
            // still costs the top of the pane, and the checkbox that
            // turns it on is in plain sight below.
            if (s.load_prof_on) {
            STLINE(L"Load\n");
            if (s.pull_budget_us <= 0) {
                STLINE(L"    waiting for the bus to run\n");
            } else {
                const double bud = (double)s.pull_budget_us;
                // A destination STAGE only exists with two or more
                // sinks: one device runs the bus on its own engine and
                // packs the pull straight to the wire.
                //
                // Taken from the ROUTING, not from whether a figure has
                // arrived. Reading it as "dest_us_max > 0" was wrong in
                // the one window where it matters - during the
                // destination warm-up a genuine two-device setup has no
                // sample yet, so the pane confidently said "one device"
                // about a rig with two.
                const int dest_ran = (s.n_dests >= 2);
                // No sample yet - warming up, or the stage has not run
                // since the switch was ticked. Printing the zeros would
                // read as a measured 0.0%, which is a different claim
                // entirely.
                const int mix_ready  = (s.pull_us_max > 0);
                const int dest_ready = (s.dest_us_max > 0);
                wchar_t late[32];

                if (!mix_ready) {
                    STLINE(L"  %-10smeasuring\x2026\n", L"Mixer");
                } else {
                late[0] = 0;
                if (s.pull_over > 0)
                    swprintf(late, _countof(late), L", %d LATE", s.pull_over);
                STLINE(L"  %-10s%d us of %d (%.1f%%), peak %d us (%.1f%%)%s\n",
                       L"Mixer", s.pull_us_mean, s.pull_budget_us,
                       100.0 * (double)s.pull_us_mean / bud,
                       s.pull_us_max,
                       100.0 * (double)s.pull_us_max / bud, late);
                }

                if (dest_ran && !dest_ready) {
                    STLINE(L"  %-10smeasuring\x2026\n", L"Dest");
                } else if (dest_ran) {
                    late[0] = 0;
                    if (s.dest_over > 0)
                        swprintf(late, _countof(late), L", %d LATE",
                                 s.dest_over);
                    STLINE(L"  %-10s%d us of %d (%.1f%%), "
                           L"peak %d us (%.1f%%)%s\n",
                           L"Dest", s.dest_us_mean, s.pull_budget_us,
                           100.0 * (double)s.dest_us_mean / bud,
                           s.dest_us_max,
                           100.0 * (double)s.dest_us_max / bud, late);
                } else {
                    STLINE(L"  %-10s\x2014 one device, the mix goes "
                           L"straight to the wire\n", L"Dest");
                }

                if (!mix_ready || (dest_ran && !dest_ready)) {
                    // A total over a half-measured pair would be a real
                    // number that is simply wrong, which is worse than
                    // no number.
                    STLINE(L"  %-10smeasuring\x2026\n", L"Total");
                } else {
                    const int tm = s.pull_us_mean + s.dest_us_mean;
                    const int tx = s.pull_us_max  + s.dest_us_max;
                    STLINE(L"  %-10s%d us of %d (%.1f%%), "
                           L"peak %d us (%.1f%%)\n",
                           L"Total", tm, s.pull_budget_us,
                           100.0 * (double)tm / bud,
                           tx, 100.0 * (double)tx / bud);
                    // The caveat that belongs with this row - that
                    // with several devices the stages are on separate
                    // threads, so Total is CPU per period rather than
                    // any one deadline - lives in the "Show load"
                    // tooltip. It is a fact about how to READ the row,
                    // true every time it is shown, and a line that
                    // never changes is one the eye learns to skip.
                }
            }
            STLINE(L"\n");
            }

            STLINE(L"Mixer\n");

            // ---- rate: the number and what clocks it ---------------
            {
                const int hw_single =
                    (s.dest_kind == EMUSBK_HUB_DEST_HARDWARE &&
                     s.pump_state == EMUSBK_HUB_PUMP_RUNNING &&
                     s.n_dests < 2);
                // TWO different facts, and running them into one line was
                // misleading: "clocked by 0404 USB" read as though the
                // device chose the rate.
                //
                // The RATE is the user's setting on the Mixer tab. The
                // hub pushes it down to the device (EU 12 SET_CUR); the
                // device obeys, it does not choose.
                //
                // The MASTER CLOCK is which oscillator paces the bus once
                // audio flows — a device's crystal, via its URB
                // completions driving the pull, or the QPC pacer when no
                // hardware sink is running. A timing reference, not a
                // rate choice.
                // A sink on External clock sets the rate (EmuBusRateFollow):
                // said on the Rate line itself - whose input it is, and the
                // stored setting it replaces.
                wchar_t follow[160] = L"";
                if (s.bus_rate_from_hw_key[0]) {
                    wchar_t nm[64];
                    ModelHwKeyName(&st->m, s.bus_rate_from_hw_key, nm, _countof(nm));
                    swprintf(follow, _countof(follow),
                             L" \x2014 %s S/PDIF (External clock); saved setting %d Hz",
                             nm, s.bus_rate_stored_hz);
                }
                if (!s.pump_running) {
                    STLINE(L"  %-10s%d Hz, idle%s\n", L"Rate", s.bus_rate_hz, follow);
                } else {
                    STLINE(L"  %-10s%d Hz%s\n", L"Rate", s.bus_rate_hz, follow);
                    if (hw_single) {
                        wchar_t mshown[96];
                        STLINE(L"  %-10s%s\n", L"Master",
                               s.dest_name[0] ? StatusShown(st, s.dest_name, mshown, _countof(mshown))
                                              : L"the device");
                    } else {
                        STLINE(L"  %-10ssoftware timer\n", L"Master");
                    }

                }
                // A second slaved sink at another rate than the one the bus
                // follows - left unrouted by the hub - is a PROBLEM.
                if (s.bus_rate_conflict_hw_key[0]) {
                    wchar_t nm[64];
                    ModelHwKeyName(&st->m, s.bus_rate_conflict_hw_key, nm, _countof(nm));
                    STLINE(L"  PROBLEM   %s is on External clock at another rate "
                           L"than the bus follows - left unrouted\n", nm);
                }

            }

            // ---- sources -------------------------------------------
            //
            // The COUNT LINE is unconditional, so Sources and Sinks read
            // identically when empty: a count, then an indented "none"
            // beneath it. Replacing the whole line with prose made the
            // two blocks disagree about their own shape at zero, which
            // is the one moment the reader is comparing them.
            if (s.underruns) {
                STLINE(L"  Sources   %d member%s, %d streaming, "
                       L"starved %u times\n",
                       s.n_members, s.n_members == 1 ? L"" : L"s",
                       s.n_streaming_members, s.underruns);
            } else {
                STLINE(L"  Sources   %d member%s, %d streaming\n",
                       s.n_members, s.n_members == 1 ? L"" : L"s",
                       s.n_streaming_members);
            }
            if (s.n_members > 0) {
                if (s.n_members_dropped > 0) {
                    // Never let a cap truncate silently: without this the
                    // extra virtuals just do not appear, which is
                    // indistinguishable from having mis-routed them.
                    STLINE(L"  PROBLEM   %d member%s beyond the limit of "
                           L"%d \x2014 not mixed\n",
                           s.n_members_dropped,
                           s.n_members_dropped == 1 ? L"" : L"s",
                           s.n_members - s.n_members_dropped);
                }
                // Grouped Physical / Virtual, matching the Sinks block
                // below. Two passes rather than a sort: the hub's member
                // order is its own (virtual slots, then hardware rows),
                // and reordering the array here would desynchronise the
                // parallel mem_owner_pid[] / mem_drift_ppm[] arrays from
                // it. Walking twice and skipping is cheaper to read and
                // impossible to get subtly wrong.
                for (int grp = 0; grp < 2; grp++) {
                  int shown = 0;
                  for (int mi = 0; mi < s.n_mem_info; mi++) {
                    // Classified against the panel's OWN virtual list,
                    // not by guessing from the label. A hardware row is
                    // labelled "<family> in", but nothing stops a user
                    // naming a virtual that, and identity is exactly what
                    // the virtual list already answers.
                    // From the HUB's own flag, not by matching the
                    // label against the virtual list. The label no longer
                    // carries a distinguishing suffix, so a virtual named
                    // after a device family would land in the wrong
                    // group; the hub knows which row key it came from.
                    const int is_virtual =
                        (mi < (int)(sizeof(s.mem_is_hw) /
                                    sizeof(s.mem_is_hw[0])))
                            ? !s.mem_is_hw[mi] : 1;
                    if (is_virtual != grp) continue;
                    if (!shown) {
                        shown = 1;
                        STLINE(grp ? STATUS_VIRT_HDR : STATUS_PHYS_HDR);
                    }
                    const wchar_t* ms = LivenessWord(s.mem_info[mi].live);
                    const int live    = s.mem_info[mi].live;
                    wchar_t row[192], mlbl[80];
                    // The name the ROW shows. The Mix lookup below keeps
                    // the undecorated one: it is keyed by identity.
                    const wchar_t* mnm = StatusMemberLabel(
                        st, s.mem_info[mi].name, mlbl, _countof(mlbl));
                    if (grp) {
                        // Virtual member: identity only. The input
                        // servo does act on it - its host publishes on
                        // its own cadence - but the figure belongs with
                        // the other engineering columns, which is the
                        // Physical layout.
                        wchar_t host[40] = L"";
                        if (mi < (int)(sizeof(s.mem_owner_pid) /
                                       sizeof(s.mem_owner_pid[0])) &&
                            s.mem_owner_pid[mi] > 0) {
                            PidToExeBasename((DWORD)s.mem_owner_pid[mi],
                                             host, _countof(host));
                        }
                        // The starve count is CUMULATIVE for the session
                        // and the Sources header is its sum, so it is
                        // shown whatever the member is doing now. Hiding
                        // it once a member stops is what let that header
                        // read 233 over rows adding to 3.
                        StatusFmtVirt(row, _countof(row),
                                      mnm,
                                      MixerMixForMember(s.mem_info[mi].name),
                                      host,
                                      s.mem_info[mi].rate,
                                      (long)s.mem_starves[mi], ms);
                    } else if (live != 2) {
                        // Physical member that is not streaming. Its
                        // numbers would all be zero, and a row of zeros
                        // reads as "measured and healthy" - the opposite
                        // of the truth. Dashes, and the state in State.
                        // Dropouts is the exception: a cumulative count is
                        // shown whatever the member is doing now, as on a
                        // Virtual row.
                        wchar_t mnote[24];
                        swprintf(mnote, _countof(mnote), L"   %s", ms);
                        StatusFmtPhys(row, _countof(row),
                                      mnm,
                                      MixerMixForMember(s.mem_info[mi].name),
                                      0, -1, 0, 0,
                                      (long)s.mem_starves[mi], -1L, mnote);
                    } else {
                        // A member that is NOT servoed shares the crystal
                        // that clocks the bus — capturing the very device
                        // the mix plays out of. There is nothing to hold
                        // and nothing to correct, so both cells are
                        // not-applicable rather than a buffer sitting at
                        // its target and a flat +0 ppm, which together
                        // read as a servo doing a fine job when in fact
                        // no servo is running. It says so, exactly as the
                        // matching sink row does.
                        //
                        // Dropouts and USB errors still apply: the
                        // capture engine is real either way.
                        const int sv = s.mem_servoed[mi];
                        StatusFmtPhys(row, _countof(row),
                                      mnm,
                                      MixerMixForMember(s.mem_info[mi].name),
                                      s.mem_backlog[mi],
                                      sv ? s.mem_target[mi] : -1,
                                      s.mem_drift_ppm[mi], sv,
                                      (long)s.mem_starves[mi],
                                      (long)s.mem_urb_errors[mi],
                                      // This is the CAPTURE side and it
                                      // paces nothing. The playback
                                      // engine on the SAME DEVICE sets
                                      // the pace, and input and output
                                      // there run off one oscillator - so
                                      // no drift is possible, which is
                                      // why both cells are dashes.
                                      sv ? L"   streaming"
                                         : L"   streaming, same device, no drift");
                    }
                    STLINE(L"%s", row);
                  }
                }
            } else {
                STLINE(L"    none \x2014 nothing is feeding the mixer\n");
            }

            // ---- sinks: Physical then Virtual ----------------------
            {
                int any = 0;
                // Same summary Sources carries, counted from exactly what
                // the rows below will print — not from the hub's raw
                // n_dests, which counts CONFIGURED destinations and would
                // disagree with a list that only shows running ones.
                //
                // The single-destination case has no dest_info entry: it
                // is the pump itself rather than a servoed consumer, so
                // it must be counted by hand or the pane would say "0
                // sinks" while listing one.
                int n_sink = 0, n_sink_live = 0;
                // A hardware sink that is ROUTED but not yet streaming is
                // still a sink. dest_kind and dest_name come from the
                // routing, not from the pump, so they are valid while
                // idle - and this block used to require the pump to be
                // RUNNING, which reported "0 sinks, the mix goes nowhere"
                // over a ticked cell. Sources have always counted
                // configured-and-idle members; sinks now match.
                const int hw_sink =
                    (s.dest_kind == EMUSBK_HUB_DEST_HARDWARE &&
                     s.dest_name[0]) ? 1 : 0;
                const int hw_live =
                    hw_sink && s.pump_state == EMUSBK_HUB_PUMP_RUNNING;
                // The pump's own row: with no dest_info rows, as always -
                // and ALSO beside them when the pump plays the one
                // connected destination while a routed box is unplugged.
                // The hub gives the pump's device no row (its numbers are
                // the pump's), so the unplugged box's row alone would hide
                // the box that is playing.
                const int pump_row =
                    hw_sink && (s.n_dest_info == 0 ||
                                (hw_live && s.n_dests == 1));
                if (pump_row) {
                    n_sink++;
                    if (hw_live) n_sink_live++;
                }
                if (s.n_dest_info > 0) {
                    n_sink += s.n_dest_info;
                    // target < 0 is the hub's marker for a destination
                    // that is ROUTED but not running. These rows used to
                    // exist only for live consumers, so counting them all
                    // as live was right; now that an idle rig reports its
                    // routed devices too, it would claim they are
                    // streaming.
                    for (int di = 0; di < s.n_dest_info; di++) {
                        if (s.dest_info[di].target >= 0) n_sink_live++;
                    }
                }
                for (int vi = 0; vi < s.n_vin_info; vi++) {
                    n_sink++;
                    // "Streaming" for a virtual sink means a host has it
                    // open AND is actually taking our input. An open host
                    // that never created input channels receives nothing,
                    // and counting it would overstate the mix's reach.
                    if (s.vin_info[vi].owner_pid > 0 &&
                        s.vin_info[vi].host_inputs > 0) n_sink_live++;
                }
                if (s.dest_underruns) {
                    STLINE(L"  Sinks     %d sink%s, %d streaming, "
                           L"starved %u times\n",
                           n_sink, n_sink == 1 ? L"" : L"s",
                           n_sink_live, s.dest_underruns);
                } else {
                    STLINE(L"  Sinks     %d sink%s, %d streaming\n",
                           n_sink, n_sink == 1 ? L"" : L"s", n_sink_live);
                }
                if (s.n_dest_info > 0 || pump_row) {
                    STLINE(STATUS_PHYS_HDR);
                }
                if (pump_row) {
                    // Single destination: it paces the bus, so there is
                    // no buffer or correction to report — it is the
                    // reference, not a follower.
                    // The single destination PACES the bus, so it is the
                    // reference rather than a follower: there is no
                    // buffer to hold and no correction to apply. Not
                    // applicable, which is not the same as zero.
                    {
                        wchar_t row[192];
                        wchar_t dlabel[64];
                        // Dropouts stay not-applicable: this device
                        // GENERATES the cadence, so it has no cushion to
                        // under-run — only servoed destinations do, and
                        // those report a real count. USB errors are a
                        // different matter entirely: the pump's engine
                        // counts them live, and a cable or port fault on
                        // the output device is exactly what this column
                        // exists to show.
                        StatusFmtPhys(row, _countof(row),
                                      s.dest_name[0]
                                          ? StatusSinkLabel(st, s.dest_name,
                                                            dlabel, _countof(dlabel))
                                          : L"hardware",
                                      StatusSinkMix(st, s.dest_name),
                                      0, -1, 0, 0, -1,
                                      // No USB error count while idle:
                                      // the engine is not open, so the
                                      // figure would be the last
                                      // session's rather than this one's.
                                      hw_live ? (long)s.pump_urb_errors
                                              : -1L,
                                      // "master clock", not "sets the bus
                                      // clock": the RATE is the user's
                                      // setting, pushed down to this
                                      // device. What the device supplies
                                      // is the TIMING everything else is
                                      // servoed to, which is a different
                                      // claim entirely.
                                      hw_live ? L"   streaming, master clock"
                                              : L"   routed, idle");
                        STLINE(L"%s", row);
                    }
                    any = 1;
                }
                if (s.n_dest_info > 0) {
                    // Dropouts and USB errors are PERMANENT columns, shown
                    // even at zero. Printing them only when non-zero
                    // breaks the table's shape and, worse, makes "0
                    // dropouts" indistinguishable from "this column does
                    // not work" — which is exactly how it read.
                    //
                    // They stay separate columns because their causes are
                    // unrelated: dropouts mean the servo is losing, USB
                    // errors mean a cable, port or hub. Summing them, or
                    // aggregating either across devices, would hide which
                    // device is at fault.
                    // Through the SHARED formatter, like every other
                    // Physical row. This loop kept a hand-written format
                    // of its own long after the rest moved over, and it
                    // did not match: the target was left-aligned here and
                    // right-aligned everywhere else, so every column after
                    // it landed somewhere different. Sources and Sinks
                    // stopped lining up — exactly what one shared
                    // formatter exists to prevent.
                    for (int di = 0; di < s.n_dest_info; di++) {
                        wchar_t row[192];
                        // ROUTED BUT IDLE (target < 0): every engineering
                        // column is dashed rather than zeroed. There is
                        // no cushion to report because no consumer is
                        // wound around one, and the counters would be the
                        // PREVIOUS session's - the same reasoning the
                        // single-device idle row has always used, which
                        // is why it reads identically.
                        const int live = (s.dest_info[di].target >= 0);
                        const int dstate =
                            di < (int)(sizeof(s.dest_state) /
                                       sizeof(s.dest_state[0]))
                                ? s.dest_state[di] : 0;
                        wchar_t dlabel[64], dnote[96];
                        StatusFmtPhys(row, _countof(row),
                                      StatusSinkLabel(st, s.dest_info[di].name,
                                                      dlabel, _countof(dlabel)),
                                      StatusSinkMix(st, s.dest_info[di].name),
                                      s.dest_info[di].backlog,
                                      s.dest_info[di].target,
                                      s.dest_info[di].applied_ppm, live,
                                      live ? (long)s.dest_info[di].underruns
                                           : -1L,
                                      live ? (long)s.dest_info[di].urb_errors
                                           : -1L,
                                      // WHY it is not running, not just
                                      // that it is not: unplugged, taken
                                      // by another app and released all
                                      // read as `routed, idle` before.
                                      !live ? StatusDestNoteFor(st, dstate,
                                                  s.dest_info[di].name,
                                                  dnote, _countof(dnote))
                                            : EmuStatusDestLiveNote(
                                                  dnote, _countof(dnote),
                                                  s.dest_info[di].saturated,
                                                  dstate));
                        STLINE(L"%s", row);
                    }
                    any = 1;
                }
                if (s.vin_names[0]) {
                    // No "(open one in an app to hear the mix)" hint any
                    // more: the Host column says whether one is open, so
                    // the hint duplicated the row underneath it.
                    STLINE(STATUS_VIRT_HDR);
                    // Virtual first, host second — same column order as
                    // Sources, so the two blocks read identically on
                    // either side of the bus.
                    for (int vi = 0; vi < s.n_vin_info; vi++) {
                        wchar_t vhost[40] = L"";
                        if (s.vin_info[vi].owner_pid > 0) {
                            PidToExeBasename((DWORD)s.vin_info[vi].owner_pid,
                                             vhost, _countof(vhost));
                        }
                        // No open/not-open state here: the host column
                        // already says it — a name means open, a dash
                        // means not. The only thing left worth
                        // reporting is whether a host that IS open
                        // actually takes input from us, which the
                        // driver knows from the input channels it
                        // created and which nothing else reveals.
                        wchar_t row[192];
                        // THIS sink's rate. vin_rate is a single number
                        // for the whole block, so printing it here gave
                        // every row the first sink's rate.
                        const int vrate =
                            (vi < (int)(sizeof(s.vin_rates) /
                                        sizeof(s.vin_rates[0])))
                                ? s.vin_rates[vi] : 0;
                        StatusFmtVirt(row, _countof(row),
                                      s.vin_info[vi].name,
                                      StatusSinkMix(st, s.vin_info[vi].name),
                                      vhost,
                                      vrate,
                                      // Reported by the CONSUMING host,
                                      // not by us; -1 when nothing is
                                      // publishing one, which prints as
                                      // a dash exactly as before.
                                      (vi < (int)(sizeof(s.vin_starves) /
                                                  sizeof(s.vin_starves[0])))
                                          ? (long)s.vin_starves[vi] : -1L,
                                      vhost[0]
                                          ? (s.vin_info[vi].host_inputs > 0
                                                 ? L"receiving the mix"
                                                 : L"not taking input")
                                          : L"no host");
                        STLINE(L"%s", row);
                        // UNDER THE ROW IT IS ABOUT. This warning used to
                        // sit after the whole block and read the single
                        // vin_rate, so with several sinks it accused
                        // whichever one happened to be first - or stayed
                        // silent while a later one was the mismatched
                        // one.
                        if (vrate > 0 && vrate != s.bus_rate_hz) {
                            STLINE(L"      SILENT: it runs at %d Hz, "
                                   L"the bus is %d Hz\n",
                                   vrate, s.bus_rate_hz);
                        }
                    }
                    if (s.n_vin_info == 0) STLINE(L"      %s\n", s.vin_names);
                    any = 1;
                }
                if (!any) {
                    STLINE(L"    none \x2014 the mix goes nowhere\n");
                }
            }

            // ---- Mesh: routes that bypass the mixer ----------------
            //
            // Its own top-level section because these share nothing with
            // the bus — no pacing, no servo, no cushion, none of the
            // counters above apply. They were simply invisible here.
            //
            // The heading is UNCONDITIONAL. Hiding the section when
            // empty meant the pane silently changed shape, and the
            // question "is anything bypassing the mixer?" could only
            // be answered by knowing in advance that a section would
            // have appeared if it were. An explicit "none" answers it.
            STLINE(L"\nMesh\n");
            if (s.n_mesh <= 0) {
                STLINE(L"    none — no direct routes\n");
            } else {
                if (s.n_mesh_dropped > 0) {
                    // The omitted routes are still carrying audio, so a
                    // list that just stopped would be actively wrong.
                    STLINE(L"  PROBLEM   %d more route%s not listed "
                           L"(display limit %d)\n",
                           s.n_mesh_dropped,
                           s.n_mesh_dropped == 1 ? L"" : L"s",
                           s.n_mesh);
                }
                for (int mx = 0; mx < s.n_mesh; mx++) {
                    // Column 2 says WHAT KIND of source this row has,
                    // which differs by source and is chosen so each row
                    // says the thing that is actually unknown about it.
                    //
                    //   Capture           a device input. Nothing "hosts"
                    //                     it - the hub owns the device -
                    //                     so a host name there would imply
                    //                     something that does not exist.
                    //   Shared/Exclusive  a BRIDGE. Its src_pid is always
                    //                     emusbk_hubd, since the service
                    //                     hosts every agent, and a
                    //                     constant is not information. The
                    //                     open question for a bridge is
                    //                     whether anything else can join
                    //                     the endpoint, which is the mode.
                    //   <app>             a VIRTUAL. Mode does not apply -
                    //                     it is not a Windows endpoint -
                    //                     and this is the ONLY place its
                    //                     host appears: a mesh source is
                    //                     neither a mixer member nor a
                    //                     virtual sink, so no other block
                    //                     lists it.
                    wchar_t mhost[40] = L"";
                    if (s.mesh[mx].kind == 2) {
                        wcsncpy_s(mhost, _countof(mhost), L"Capture", _TRUNCATE);
                    } else {
                        int is_bridge = 0;
                        for (int bx = 0; bx < st->m.n_virtuals; bx++) {
                            if (st->m.virtuals[bx].kind != EMU_SLOT_BRIDGE) continue;
                            if (_wcsicmp(st->m.virtuals[bx].name, s.mesh[mx].src) != 0)
                                continue;
                            is_bridge = 1;
                            // Only while the route is actually STREAMING.
                            // The mode describes how the endpoint is being
                            // held, and on an idle row nothing is holding
                            // it for this route - printing "Shared" there
                            // states a fact about nothing, and reads as if
                            // something were happening.
                            if (s.mesh[mx].live >= 2) {
                                int bexcl = 0;
                                // ONLY WHILE THE PANE IS SHOWING. This is
                                // the COM session probe - a round-trip into
                                // the audio service, re-run every 2 s by its
                                // cache TTL - and it fed text nobody sees
                                // with the pane shut: measured 2026-09-09
                                // as a 2-3 ms stall on the UI thread every
                                // third tick, the whole of Phase 2's tick
                                // cost. Shared/Exclusive here is display
                                // only, so "Shared" is a fine placeholder.
                                if (pane_open) {
                                    BridgeSessionInfo(st->m.virtuals[bx].name,
                                                      &bexcl, NULL, NULL, 0);
                                }
                                wcsncpy_s(mhost, _countof(mhost),
                                          bexcl ? L"Exclusive" : L"Shared",
                                          _TRUNCATE);
                            }
                            break;
                        }
                        if (!is_bridge && s.mesh[mx].src_pid > 0) {
                            PidToExeBasename((DWORD)s.mesh[mx].src_pid,
                                             mhost, _countof(mhost));
                        }
                    }
                    // Capture rows have no ASIO host of their own — the
                    // hub owns the device — so a dash there would imply
                    // something is missing.
                    // Rate sits with the SOURCE, before the arrow: a
                    // direct route obeys its source's rate rather than
                    // being converted the way a mixer member is.
                    wchar_t mrate[16] = L"";
                    if (s.mesh[mx].rate > 0) {
                        swprintf(mrate, _countof(mrate), L"%d Hz",
                                 s.mesh[mx].rate);
                    }
                    wchar_t msrc[96], mdst[96];
                    STLINE(L"      %-14s %-14s %9s  \x2192  %-14s  %s\n",
                           StatusShown(st, s.mesh[mx].src, msrc, _countof(msrc)),
                           mhost[0] ? mhost : L"\x2014",
                           mrate,
                           StatusShown(st, s.mesh[mx].dst, mdst, _countof(mdst)),
                           LivenessWord(s.mesh[mx].live));
                }
            }

            // ---- Vauxes: a Player on another computer, both ways --
            //
            // docs/vaux-plan.md. Unconditional, like Mesh: "none" is
            // an answer. Each row: where it connects and its state in the
            // words the Router's tooltip uses (EmuStatusNetState), then
            // the numbers of each direction while it streams. The hub runs
            // an agent while a route touches the Vaux - something
            // routed into its column, or a listener on its row - so a
            // Vaux with no agent row is not routed.
            STLINE(L"\nVaux\n");
            if (st->m.n_vaux <= 0) {
                STLINE(L"    none \x2014 Add endpoint makes one\n");
            }
            // Only while the pane shows: the rows read each one's settings.
            for (int ni = 0; pane_open && ni < st->m.n_vaux; ni++) {
                wchar_t nkey[100], where[300];
                swprintf(nkey, _countof(nkey), EMUSBK_NET_COL_PREFIX_W L"%ls",
                         st->m.vaux[ni]);
                const EmusbkHubVauxInfo* nr = EmuStatusNetRow(&s, nkey);
                const EmusbkHubVauxIn*   nq = nr ? &s.net_in[nr - s.net_info] : NULL;
                const EmusbkHubVauxDirect* nx = nr ? &s.net_direct[nr - s.net_info] : NULL;
                const EmusbkHubVauxPaced*  np = nr ? &s.net_paced[nr - s.net_info] : NULL;
                EmuVauxCfg ncfg;
                if (!VauxGet(st->m.vaux[ni], &ncfg)) memset(&ncfg, 0, sizeof(ncfg));
                const int nlocal  = ncfg.mode == EMUSBK_VAUX_MODE_LOCAL;
                const int nlisten = ncfg.mode == EMUSBK_VAUX_MODE_LISTEN;
                wchar_t nnote[200];
                nnote[0] = L'\0';
                if (nlisten) {
                    // The hub's port, or who connected (item 8).
                    EmuStatusListenText(&s, nr, where, _countof(where), nnote, _countof(nnote));
                } else if (nlocal) {
                    wcsncpy_s(where, _countof(where), L"this computer", _TRUNCATE);
                } else if (ncfg.host[0]) {
                    swprintf(where, _countof(where), L"%s:%lu", ncfg.host,
                             (unsigned long)(ncfg.port ? ncfg.port : EMUNET_DEFAULT_PORT));
                } else {
                    wcsncpy_s(where, _countof(where), L"no Netplay address", _TRUNCATE);
                }
                const wchar_t* nstate =
                    (!nlocal && !nlisten && !ncfg.host[0] && !nr) ? L"no Netplay address" :
                    !nr                               ? L"not routed" :
                                                        EmuStatusNetStateFor(nr, (int)ncfg.mode);
                wchar_t nname[EMU_STATUS_NAME_CCH + 2];
                STLINE(L"      %-*s%-24s %s\n", EMU_STATUS_NAME_FIELD,
                       EmuStatusElide(st->m.vaux[ni], nname, _countof(nname)),
                       where, nstate);
                if (nnote[0]) STLINE(L"        %s\n", nnote);
                if (nr && nr->state == EMUSBK_HUB_NET_STREAMING) {
                    if (nr->remote_state && nlisten) {
                        // No Player reports back to a listening Vaux.
                        STLINE(L"        out %d Hz, %u packets sent\n", nr->rate, nr->packets);
                    } else if (nr->remote_state) {
                        STLINE(L"        out %d Hz, %u packets sent, %u lost, %u underruns, "
                               L"servo %+d ppm\n",
                               nr->rate, nr->packets, nr->remote_lost,
                               nr->remote_underruns, nr->remote_ppm);
                        // Paced (step 3): the Player's clock leads, its
                        // servo idle (0 above) - the take's correction and
                        // the level it holds instead.
                        if (np && np->on) {
                            STLINE(L"        paced on the %s's clock: buffer %d / %d, "
                                   L"correction %+d ppm%s, source short %u\n",
                                   nlocal ? L"device" : L"Netplay",
                                   np->backlog, np->target, np->ppm,
                                   np->saturated ? L" (at its limit)" : L"",
                                   np->src_starves);
                        }
                    }
                    if (nq && nq->on) {
                        STLINE(L"        in  %d Hz %s, %u packets, %u lost, %u late, "
                               L"%u underruns, servo %+d ppm, device glitches %u\n",
                               nr->rate,
                               nq->state == EMUNET_ST_PLAYING ? L"playing" : L"buffering",
                               nq->packets, nq->lost, nq->late, nq->underruns,
                               nq->servo_ppm, nq->remote_glitches);
                    }
                    // Its input straight into a box (step 2b): the figures
                    // the Physical sinks table gives a mixer output.
                    if (nx && nx->on) {
                        wchar_t nbox[EMU_STATUS_NAME_CCH + 2];
                        STLINE(L"        to  %s %d Hz, buffer %d / %d, correction %+d ppm%s, "
                               L"dropouts %u, USB err %u\n",
                               EmuStatusElide(nx->box, nbox, _countof(nbox)), nx->rate,
                               nx->backlog, nx->target, nx->applied_ppm,
                               nx->saturated ? L" (at its limit)" : L"",
                               nx->underruns, nx->urb_errors);
                    }
                }
            }

            // ---- Bridges: which Windows endpoint each one taps ------
            //
            // Everything else about a bridge already appears above: it
            // publishes rate, host and liveness into its ring in the
            // standard virtual format, so it shows up as a mixer member
            // and as a mesh row through exactly the same code as any
            // other endpoint. Deliberately so - a bridge IS just another
            // endpoint publishing into a ring.
            //
            // This one fact has nowhere else to live. The loopback
            // stand-in captures whatever the DEFAULT render device is
            // playing, so pointing Windows somewhere else leaves the
            // bridge running perfectly and carrying silence, with every
            // other reading healthy. Naming the endpoint is the only way
            // to see that without guessing.
            //
            // It is also honest about a limitation: the agent resolves
            // the default ONCE at open, so changing the Windows default
            // afterwards leaves it on the old endpoint - and this line
            // then shows the old name, which is exactly the symptom.
            //
            // Retires with the stand-in. When emusbk_bridge.sys lands
            // there is no Windows endpoint to tap and this whole section
            // goes with it.
            {
                int n_br = 0;
                for (int bi = 0; bi < st->m.n_virtuals; bi++) {
                    if (st->m.virtuals[bi].kind != EMU_SLOT_BRIDGE) continue;
                    if (!n_br) STLINE(L"\nBridges\n");
                    n_br++;
                    // One headline per bridge: what it is doing, and
                    // the numbers that say whether it is doing it well.
                    //
                    // The clock trim and cushion used to sit on their own
                    // line below, behind an arrow and the routed device's
                    // name. Both are properties OF THIS BRIDGE, so they
                    // belong on its line - and a servo that has walked to
                    // its rail looks exactly like a healthy one from
                    // every other reading in this pane.
                    {
                        wchar_t srcn[80] = L"";
                        wchar_t line[200];
                        if (!BridgeAgentSource(st->m.virtuals[bi].name,
                                               srcn, _countof(srcn))) {
                            wcsncpy_s(srcn, _countof(srcn),
                                      L"no Windows endpoint", _TRUNCATE);
                        }
                        wcsncpy_s(line, _countof(line), srcn, _TRUNCATE);

                        wchar_t hwk[40] = L"";
                        int cppm = 0, dppm = 0, cush = 0;
                        if (BridgeAgentClock(st->m.virtuals[bi].name, hwk,
                                             _countof(hwk), &cppm, &dppm,
                                             &cush)) {
                            // The CORRECTION, and only that: `device` is
                            // the measured rate offset, `clock` is the trim
                            // being applied for it. A few ppm apart and
                            // steady is locked; either pinned near 300 is a
                            // servo at its rail, which looks healthy in
                            // every other reading in this pane.
                            //
                            // Cushion is not a correction - it is how much
                            // buffer the servo has to work with - so it
                            // does not belong on a line about correcting.
                            // "device DRIFT", not "device correction":
                            // the device is the REFERENCE, not something
                            // we steer. There is exactly one correction
                            // here - the software clock - and naming the
                            // measurement a correction would send anyone
                            // debugging a railed servo looking for a
                            // second control that does not exist.
                            wchar_t clk[120];
                            swprintf(clk, _countof(clk),
                                     L", software clock %+d ppm, "
                                     L"device drift %+d ppm",
                                     cppm, dppm);
                            wcsncat_s(line, _countof(line), clk, _TRUNCATE);
                        }

                        // DROPOUTS, always - including zero.
                        //
                        // "dropouts" rather than "starved": starved is the
                        // MECHANISM (a period the stream clock reached with
                        // no request pended), a dropout is the SYMPTOM, and
                        // the symptom is what the reader is looking for. It
                        // is also the word the device page already uses.
                        //
                        // Shown even at zero, unlike the breakdown below.
                        // On a status line an absent figure is ambiguous -
                        // no dropouts, or nothing counting? - and the whole
                        // value of this counter is that it makes a hole in
                        // the audio VISIBLE rather than merely audible.
                        {
                            int rs = 0, rp = 0, cs = 0, cp = 0;
                            if (BridgeAgentDropouts(st->m.virtuals[bi].name,
                                                    &rs, &rp, &cs, &cp,
                                                    NULL)) {
                                const int bad   = rs + cs;
                                const int total = rp + cp;
                                wchar_t dr[64];
                                // The RATE, not just the count. "111" does
                                // not answer the question anyone asks of
                                // it - is that bad? - and the denominator
                                // is the only thing that can: 111 in
                                // 223597 periods is 0.05%, which reads
                                // very differently from 111 in 200.
                                //
                                // Only when something has actually been
                                // counted; "0 (0.00%)" is arithmetic noise
                                // on a healthy bridge.
                                // "ENDPOINT dropouts", not plain
                                // "dropouts". The Sources table has a
                                // Dropouts column for these same
                                // bridges and it counts the OTHER side
                                // of the ring - the hub's mixer finding
                                // nothing to pull. Both are real, they
                                // differ legitimately, and under one
                                // word a bridge reading 1 there and 0
                                // here looks like the pane contradicting
                                // itself.
                                if (bad > 0 && total > 0) {
                                    swprintf(dr, _countof(dr),
                                             L", endpoint dropouts %d (%.2f%%)",
                                             bad, 100.0 * bad / total);
                                } else {
                                    swprintf(dr, _countof(dr),
                                             L", endpoint dropouts %d", bad);
                                }
                                wcsncat_s(line, _countof(line), dr, _TRUNCATE);
                            }
                        }
                        STLINE(L"      %-14s %s\n",
                               st->m.virtuals[bi].name, line);
                    }

                    // What Windows has on this endpoint, under the line
                    // that says what we are doing with it.
                    //
                    // The two are genuinely different facts and both get
                    // read: the line above is OUR side (are we moving
                    // audio, at which end), this one is the SYSTEM side
                    // (who is feeding it, and can anyone else join).
                    //
                    // An app is named only when ONE holds the endpoint
                    // exclusively. In shared mode the engine mixes any
                    // number of them, so the count is the honest answer
                    // and a name would be a guess - the same reason the
                    // mixer is never credited to one of its members.
                    // Who Windows has on this endpoint. A different
                    // fact from the line above, and both get read: that
                    // one is OUR side, this is the SYSTEM side.
                    //
                    // The MODE is per-session and not per-endpoint by
                    // accident: shared sessions keep existing while an
                    // exclusive client holds the endpoint, they are just
                    // forced inactive. Marking each one says which is
                    // which instead of leaving a stopped app looking
                    // like an idle one.
                    {
                        BridgeSession bs[BR_MAX_SESSIONS];
                        // Same gate as above: the session list and the
                        // exclusive flag are the same COM probe, and they
                        // only exist to be printed here.
                        int nbs = pane_open
                                ? BridgeSessionList(st->m.virtuals[bi].name,
                                                    bs, BR_MAX_SESSIONS)
                                : 0;
                        int bexcl = 0;
                        if (pane_open) {
                            BridgeSessionInfo(st->m.virtuals[bi].name, &bexcl,
                                              NULL, NULL, 0);
                        }
                        // Sessions that ended take their remembered mode
                        // with them - only when the probe ran, see
                        // StatusModeForgetGone.
                        if (pane_open) {
                            StatusModeForgetGone(st->m.virtuals[bi].name,
                                                 bs, nbs);
                        }
                        if (nbs > 0) {
                            STLINE(L"        Sessions %d\n", nbs);
                            for (int si = 0; si < nbs; si++) {
                                // The MODE: measured when active, the last
                                // one SEEN when inactive.
                                //
                                // Windows reports whether the ENDPOINT is
                                // held exclusively, not each session's mode.
                                // While it is, shared sessions are forced
                                // inactive, so the active one is the holder;
                                // an active session on a free endpoint is
                                // shared. An inactive session has no mode
                                // anyone can read now - it used to say
                                // "shared" regardless (a player, stopped
                                // after holding Bridge2 exclusively, read
                                // `inactive (shared)`, 2026-09-16). It gets
                                // the mode it was last seen playing in,
                                // marked `was`, or a dash if never seen.
                                const wchar_t* m;
                                if (bs[si].active) {
                                    const int mode = bexcl ? STATUS_MODE_EXCLUSIVE
                                                           : STATUS_MODE_SHARED;
                                    StatusModeRemember(st->m.virtuals[bi].name,
                                                       &bs[si], mode);
                                    m = (mode == STATUS_MODE_EXCLUSIVE)
                                            ? L"exclusive" : L"shared";
                                } else {
                                    const int was = StatusModeRecall(
                                        st->m.virtuals[bi].name, &bs[si]);
                                    m = (was == STATUS_MODE_EXCLUSIVE) ? L"was exclusive"
                                      : (was == STATUS_MODE_SHARED)    ? L"was shared"
                                                                       : STATUS_NA;
                                }
                                STLINE(L"          [%d] %-8s  %-20s (%s)\n",
                                       si,
                                       bs[si].active ? L"ACTIVE" : L"inactive",
                                       bs[si].name[0] ? bs[si].name
                                                      : STATUS_NA,
                                       m);
                            }
                        }
                    }

                    // A DIRECT route to hardware puts two free-running
                    // clocks in one path - Windows produces, the device
                    // consumes - and the only thing holding them together
                    // is the correction on this line. It belongs here
                    // because a servo that has walked to its rail looks
                    // exactly like a healthy one from every other reading
                    // in this pane.
                    //
                    // `device` is the MEASURED rate offset and `clock` is
                    // what we are applying for it: a few ppm apart and
                    // steady is locked; either pinned near 300 is not.
                    // No separate DROPOUTS row.
                    //
                    // It sat AFTER the session list, indented deeper than
                    // the sessions themselves, so it read as belonging to
                    // whichever app happened to be listed last. It does
                    // not: a starved period is this BRIDGE'S stream clock
                    // reaching a period with no request pended. Several
                    // apps mixing into one shared endpoint share one
                    // stream, one clock and one dropout count, so there is
                    // no per-session figure to show and no row that
                    // legitimately belongs inside that block.
                    //
                    // The count lives on the bridge's own line, where it
                    // describes the thing it is actually about, and now
                    // carries the rate the denominator used to provide.
                }
            }

            int n_agg = 0;
            // ---- Aggregates: the members, and whether they line up --
            //
            // These appear in NO other block: an aggregate's members are
            // out of the routing matrix by construction, so the mesh has
            // nothing to say about them and neither does the mixer.
            //
            // ALIGNMENT IS THE POINT OF THIS SECTION. A host is handed
            // one device whose channels come from several boxes and
            // assumes they are sample-aligned. The `age` column is how
            // far each input cursor trails its own ring's head, so two
            // members that read audio of the same age show the same
            // number, and the SPREAD between them is a constant offset
            // between recorded tracks - which sounds like nothing at all
            // and lands an overdub late.
            for (int ai = 0; ai < st->m.n_aggregates; ai++) {
                wchar_t members[512];
                if (!AggregateMembersGet(st->m.aggregates[ai].name, members,
                                         _countof(members))) {
                    continue;
                }
                int live = 0, bufr = 0;
                DWORD hpid = 0;
                const int arate = AggregateLiveState(st->m.aggregates[ai].name,
                                                     &live, &bufr, &hpid);
                if (!n_agg) STLINE(L"\nAggregates\n");
                n_agg++;

                // THE CLOCK IN FORCE (owner, 2026-10-20 / 2026-11-19), by the
                // rule the hub runs on: hardware mode and its master, or the
                // software clock. Hardware mode never falls back: a box
                // without the master's clock is MUTED, with a line per member
                // saying why - the one thing to fix by hand.
                EmusbkAggSyncView sv;
                // AT THE RATE IT RUNS, as the hub and the driver judge it
                // (EmusbkAggSyncPossibleAt): above 96 kHz the 0404's S/PDIF
                // carries nothing, so the software clock is the rule there -
                // not a failure, and no cable to connect. The registers may
                // still describe the rate the boxes idled at.
                const int sync_possible = AggregateSyncPossibleNow(st->m.aggregates[ai].name);
                AggregateSyncView(st->m.aggregates[ai].name, &sv);
                const int hw = sv.hw_mode && sync_possible;
                const int master_gone = hw && !sv.have[sv.master];
                wchar_t clk[160];
                wchar_t mlabel[80] = L"";
                if (sv.master >= 0) {
                    wchar_t mk[32];
                    swprintf(mk, _countof(mk), EMUSBK_HW_KEY_FMT_W, sv.hash[sv.master]);
                    ModelHwKeyName(&st->m, mk, mlabel, _countof(mlabel));
                }
                if (master_gone) {
                    swprintf(clk, _countof(clk),
                             L"hardware sync - master %s NOT CONNECTED, silent", mlabel);
                } else if (hw) {
                    swprintf(clk, _countof(clk), L"hardware sync, master %s%s",
                             mlabel, sv.state[sv.master] == EMU_AGG_MEMBER_MASTER_OUTSIDE
                                         ? L" (on an outside clock)" : L"");
                } else if (sv.hw_mode) {
                    swprintf(clk, _countof(clk),
                             L"software clock - hardware sync works up to %d kHz",
                             EMU_0404_SPDIF_MAX_HZ / 1000);
                } else {
                    wcsncpy_s(clk, _countof(clk), L"software clock", _TRUNCATE);
                }

                if (!live) {
                    // Named even when idle, for the reason a routed sink
                    // is: it exists, it is configured, and a section that
                    // only ever shows what is running cannot answer "why
                    // is nothing happening".
                    STLINE(L"      %-14s idle - no host, %s\n",
                           st->m.aggregates[ai].name, clk);
                } else {
                    // The pane has room for what the list column cannot
                    // fit: who holds it, and which clock it runs on.
                    wchar_t app[80];
                    if (!hpid || !PidToExeBasename(hpid, app, _countof(app))) {
                        wcsncpy_s(app, _countof(app), L"\x2014", _TRUNCATE);
                    }
                    STLINE(L"      %-14s %s, %d Hz, %d frames, %s\n",
                           st->m.aggregates[ai].name, app, arate, bufr, clk);
                }

                // WHO IS MUTED, member by member, and why (hardware mode,
                // EmusbkAggMemberHasClock at the rate it runs). Not above the
                // S/PDIF ceiling: no cable makes a sync there. The master
                // gone is the line above.
                if (hw && !master_gone) {
                    for (int mi = 0; mi < sv.n; mi++) {
                        if (mi == sv.master ||
                            EmusbkAggMemberHasClock(&sv, mi, live ? arate : 0)) continue;
                        wchar_t lbl[80], key[32];
                        swprintf(key, _countof(key), EMUSBK_HW_KEY_FMT_W, sv.hash[mi]);
                        ModelHwKeyName(&st->m, key, lbl, _countof(lbl));
                        if (sv.state[mi] == EMU_AGG_MEMBER_ABSENT) {
                            STLINE(L"        %-14s not connected - muted, the others stay "
                                   L"on the master's clock\n", lbl);
                        } else if (sv.have[mi] && sv.row[mi].joining) {
                            STLINE(L"        %-14s back, locking to S/PDIF - muted until "
                                   L"locked\n", lbl);
                        } else switch (sv.state[mi]) {
                        case EMU_AGG_MEMBER_NO_SIGNAL:
                            STLINE(L"        %-14s no S/PDIF signal - muted; connect %s's "
                                   L"S/PDIF OUT to its S/PDIF IN\n", lbl, mlabel);
                            break;
                        case EMU_AGG_MEMBER_SIGNAL:
                            STLINE(L"        %-14s signal on S/PDIF IN - muted, switching "
                                   L"to External\n", lbl);
                            break;
                        case EMU_AGG_MEMBER_NOT_LOCKED:
                            STLINE(L"        %-14s External, locking to %ld Hz - muted\n", lbl,
                                   (long)sv.row[mi].spdif_rate_hz);
                            break;
                        default:
                            STLINE(L"        %-14s not at the session's rate yet - muted\n",
                                   lbl);
                            break;
                        }
                    }
                }
                if (!live) continue;

                LONG in_lo = 0, in_hi = 0, out_lo = 0, out_hi = 0;
                int n_in_seen = 0, n_out_seen = 0, n_absent = 0, n_mem = 0;
                const wchar_t* p = members;
                for (int pi = 0; *p && pi < EMUSBK_MAX_DESTINATIONS; pi++) {
                    wchar_t key[64];
                    const wchar_t* e = wcschr(p, L',');
                    const size_t len = e ? (size_t)(e - p) : wcslen(p);
                    if (len > 0 && len < _countof(key)) {
                        wmemcpy(key, p, len);
                        key[len] = L'\0';
                    } else {
                        key[0] = L'\0';
                    }

                    wchar_t label[80];
                    label[0] = L'\0';
                    int present = 0;
                    for (int di = 0; di < st->m.n_devs; di++) {
                        wchar_t hk[32];
                        DevHwKey(&st->m, di, hk, _countof(hk));
                        if (_wcsicmp(hk, key) == 0) {
                            wcsncpy_s(label, _countof(label), st->m.dev_label[di], _TRUNCATE);
                            present = (di < MAX_DEVS) ? st->m.dev_present[di] : 0;
                            break;
                        }
                    }
                    if (!label[0]) {
                        wcsncpy_s(label, _countof(label), key, _TRUNCATE);
                    }
                    if (!present) n_absent++;

                    AggPairStatsView s2;
                    const int have = AggregatePairStats(
                        st->m.aggregates[ai].name, pi, &s2);
                    if (have && s2.in_live) {
                        if (!n_in_seen || s2.in_age < in_lo) in_lo = s2.in_age;
                        if (!n_in_seen || s2.in_age > in_hi) in_hi = s2.in_age;
                        n_in_seen++;
                    }
                    if (have && s2.out_live) {
                        const LONG od = s2.out_avail + s2.out_queue;
                        if (!n_out_seen || od < out_lo) out_lo = od;
                        if (!n_out_seen || od > out_hi) out_hi = od;
                        n_out_seen++;
                    }

                    if (!present) {
                        // SAY IT ON THE PAIR'S OWN LINE. A member that
                        // has gone leaves its channels present and
                        // silent - ASIO cannot change a channel count on
                        // an open driver - so a DAW records two tracks
                        // of nothing unless something here says why.
                        // The numbers are deliberately not printed:
                        // they would be the last ones from before the
                        // device left, which is the kind of stale
                        // reading that gets chased as a fault.
                        STLINE(L"        %ld/%ld  %-14s ABSENT - channels "
                               L"are silent until it returns\n",
                               (long)(pi * 2 + 1), (long)(pi * 2 + 2), label);
                    } else if (!have) {
                        STLINE(L"        %ld/%ld  %-14s measuring\x2026\n",
                               (long)(pi * 2 + 1), (long)(pi * 2 + 2), label);
                    } else {
                        STLINE(L"        %ld/%ld  %-14s in age %ld  "
                               L"out %ld+%ld (%+ld ppm)  underruns %ld\n",
                               (long)(pi * 2 + 1), (long)(pi * 2 + 2), label,
                               (long)s2.in_age, (long)s2.out_avail,
                               (long)s2.out_queue, (long)s2.out_ppm,
                               (long)s2.out_underruns);
                    }
                    n_mem++;
                    if (!e) break;
                    p = e + 1;
                }

                // RUNNING SHORT-HANDED, said once, in the place someone
                // reads when a take sounds wrong. The per-pair lines say
                // WHICH; this says THAT, which is the part that has to
                // be impossible to miss.
                if (n_absent > 0) {
                    STLINE(L"        %-14s *** %d of %d members absent - "
                           L"their channels are recording silence ***\n",
                           L"", n_absent, n_mem);
                }

                // The SPREAD, in ms as well as frames - frames answer
                // "how much" and ms answer "does it matter". Only with
                // two members to compare: a spread of one is zero by
                // definition and printing it invites reading meaning
                // into a number that has none.
                if (arate > 0 && (n_in_seen > 1 || n_out_seen > 1)) {
                    const long dins = n_in_seen > 1 ? (long)(in_hi - in_lo) : 0;
                    const long dout = n_out_seen > 1 ? (long)(out_hi - out_lo) : 0;
                    STLINE(L"        alignment    in spread %ld fr (%.2f ms), "
                           L"out spread %ld fr (%.2f ms)\n",
                           dins, 1000.0 * dins / arate,
                           dout, 1000.0 * dout / arate);
                }
            }

            // ---- Direct: applications holding hardware themselves ---
            //
            // An application that opens a device's own ASIO entry bypasses
            // the hub entirely - no mixer, no bridge, no virtual - so it
            // appears in NO other block here. The Mesh lists routes the
            // hub knows about; this is the case where the hub knows
            // nothing, because it was never involved.
            //
            // It also names the state people actually ask about: a device
            // the hub cannot use because something else got there first.
            // Without this the pane simply omits the reason.
            //
            // Told from the hub's own claim by hub_claim, NOT by pid: the
            // hub runs IN THIS PROCESS, so an owner_pid of ours could be
            // either one.
            //
            // Printed even when empty, like Mesh above: a section that
            // vanishes cannot be told from one that had nothing to say,
            // and "is anything holding my hardware directly?" is exactly
            // the question a reader comes here with.
            //
            {
                int n_hosts = 0;
                STLINE(L"\nDirect\n");
                for (int di = 0; di < st->m.n_devs; di++) {
                    if (!st->m.dev_present[di]) continue;
                    volatile EmusbkSharedView* v = st->shared_views[di];
                    if (!v) continue;
                    const LONG owner = v->owner_pid;
                    if (owner <= 0 || v->hub_claim) continue;

                    wchar_t app[48] = L"";
                    if (!PidToExeBasename((DWORD)owner, app, _countof(app))) {
                        // Crashed without stop(). Say so rather than
                        // showing a device as busy with no explanation.
                        swprintf(app, _countof(app), L"pid %ld (gone)",
                                 (long)owner);
                    } else {
                        size_t al = wcslen(app);
                        if (al > 4 && _wcsicmp(app + al - 4, L".exe") == 0)
                            app[al - 4] = L'\0';
                    }

                    wchar_t fam[48] = L"";
                    wcsncpy_s(fam, _countof(fam), st->m.dev_label[di], _TRUNCATE);

                    wchar_t rate[16] = L"";
                    if (v->sample_rate > 0) {
                        swprintf(rate, _countof(rate), L"%ld Hz",
                                 (long)v->sample_rate);
                    }

                    // "SRC,DST" here, not the Devices tab's
                    // "SRC->x->DST". The arrows exist there because a
                    // CLAIMANT sits between the two - they show audio
                    // flowing through it. In this table the host has its
                    // own column, so there is nothing in the middle and
                    // "->DST" would be a dangling arrow pointing at
                    // nobody. A plain list of what is held is the honest
                    // shape.
                    //
                    // A hardware ASIO entry is DUPLEX, so a host normally
                    // takes both - unless capture was refused and it fell
                    // back to playback only. That is the one case where
                    // its inputs exist but are permanently silent, and
                    // nothing else anywhere reports it: the driver returns
                    // SUCCESS, so no host ever calls getErrorMessage().
                    const wchar_t* holds = v->capture_fallback
                                             ? L"DST"
                                             : L"SRC,DST";

                    if (!n_hosts) {
                        // Aligned to the DATA row's columns, at the same
                        // six-space indent - not two columns left the way
                        // this pane's other headers sit. A header that does
                        // not line up with the figures under it is worse
                        // than one that is the wrong colour, and the colour
                        // is recoverable: StatusColorLine names this line
                        // explicitly, exactly as it does "Sessions".
                        //
                        // Field widths mirror the format string below. Both
                        // must change together.
                        STLINE(L"      ASIO Host      Device              Rate  Buffer  Holds\n");
                    }
                    n_hosts++;

                    STLINE(L"      %-14s %-14s %9s  %6ld  %s\n",
                           app, fam[0] ? fam : L"?", rate,
                           (long)v->buffer_frames, holds);

                    if (v->capture_fallback) {
                        STLINE(L"                     capture refused - "
                               L"this host's inputs are silent\n");
                    }
                }
                if (!n_hosts) {
                    STLINE(L"    none \x2014 nothing is holding a device "
                           L"directly\n");
                }
            }

            // No "Capture N rows routed, M running" summary.
            //
            // n_capture_routes counts exactly the rows carrying a vin_
            // tick, which are precisely the capture rows the Mesh block
            // above lists one by one, each with its own liveness word.
            // The summary predates that listing, when it was the only
            // thing that mentioned them at all.
            //
            // A roll-up would still earn its place if the Mesh list could
            // silently truncate - but that already says so explicitly,
            // "N more routes not listed".

            // ---- faults, only when there are any -------------------
            //
            // MULTI-DESTINATION FIRST, and it used to be missing
            // entirely: this whole block was gated on `n_dests < 2`
            // because pump_state is bus-wide and had nothing per-device
            // to say. So the rig most likely to have a fault - several
            // boxes, one unplugged or held by another app - was the one
            // where the pane stayed silent. Each destination now carries
            // its own state, so each can name its own fault.
            //
            // EVERY row, whatever the count: an unplugged routed box has a
            // row of its own beside a single playing one, and the bus-wide
            // line below cannot name it. With one destination its row
            // already carries the pump's fault (HubReportRoutedDests), so
            // the bus-wide line is for when no row said anything.
            int n_row_faults = 0;
            if (s.dest_kind == EMUSBK_HUB_DEST_HARDWARE) {
                for (int di = 0; di < s.n_dest_info &&
                                 di < (int)(sizeof(s.dest_state) /
                                            sizeof(s.dest_state[0])); di++) {
                    if (!EmuStatusDestFaulted(s.dest_state[di])) continue;
                    wchar_t pshown[96];
                    // A LIVE row with a fault is an aggregate that plays
                    // while one of its members does not (HubFoldAggRows).
                    STLINE(L"\n  PROBLEM   %s%s: %s\n",
                           StatusShown(st, s.dest_info[di].name, pshown, _countof(pshown)),
                           s.dest_info[di].target >= 0 ? L", one member" : L"",
                           EmuStatusDestFaultText(s.dest_state[di]));
                    n_row_faults++;
                }
            }
            if (s.dest_kind == EMUSBK_HUB_DEST_HARDWARE && s.n_dests < 2 &&
                !n_row_faults && EmuStatusDestFaulted(s.pump_state)) {
                // The SAME wording as the multi-destination lines above.
                // Each path had its own text, so the identical fault was
                // described differently depending on how many boxes were
                // routed. DEV_RELEASED is not a fault and is not
                // reported — see EmuStatusDestFaulted.
                wchar_t pshown[96];
                STLINE(L"\n  PROBLEM   %s: %s\n",
                       s.dest_name[0] ? StatusShown(st, s.dest_name, pshown, _countof(pshown))
                                      : L"destination",
                       EmuStatusDestFaultText(s.pump_state));
            }

            // No aggregate fault line: the per-device rows above carry the
            // same counts WITH attribution, and a total across devices
            // cannot say which one is failing. Fourth aggregate removed
            // from this pane for that reason.
            #undef STLINE
            #undef ST_ROW
            if (s.mixer_active) {
                // Every destination, as the pane's own summary names them:
                // dest_name is the ONE device the single-destination logic
                // picked, so with two boxes streaming the tip named one.
                // _TRUNCATE: the full list can outrun the 128-char tip.
                wchar_t tshown[300];
                StatusShown(st, (s.n_dests >= 2 && s.dest_all_names[0])
                                    ? s.dest_all_names : s.dest_name,
                            tshown, _countof(tshown));
                _snwprintf_s(tip, _countof(tip), _TRUNCATE,
                             L"emusbk hub \x2014 %d member%s \x2192 %s",
                             s.n_members, s.n_members == 1 ? L"" : L"s",
                             tshown);
            } else {
                swprintf(tip, _countof(tip),
                         L"emusbk hub \x2014 running (mixer not routed)");
            }
        } else {
            // No hub status to show. The pane prints a start, stop or
            // restart as it goes - "Starting...", the dots counting 1-2-3
            // from when it began, coloured orange by StatusColorLine - and a
            // STOPPED service once that has finished showing; for a service
            // that is not responding it is empty and the orange label says
            // it. The tray tip says it in words, since the label is not
            // visible from the tray.
            if (g_svc_show_moving) {
                const unsigned step =
                    (unsigned)(((GetTickCount64() - g_svc_move_since) /
                                STATUS_SVC_ANIM_MS) % 3);
                swprintf(text, _countof(text), L"%s%s", StatusServiceMoveWord(),
                         step == 0 ? L"." : (step == 1 ? L".." : L"..."));
                swprintf(tip, _countof(tip), L"emusbk \x2014 hub service: %s",
                         StatusServiceMoveWord());
            } else if (svc.state == HUBSVC_STOPPED) {
                if (svc.start_failed) {
                    _snwprintf_s(text, _countof(text), _TRUNCATE,
                                 L"Hub service did not start: %s.",
                                 StatusServiceFailText(svc.start_failed));
                } else {
                    wcscpy_s(text, _countof(text), L"Hub service stopped.");
                }
                if (svc.killed) {
                    wcsncat_s(text, _countof(text), L"\n", _TRUNCATE);
                    wcsncat_s(text, _countof(text), STATUS_SVC_KILLED_TEXT, _TRUNCATE);
                }
            } else {
                text[0] = L'\0';
            }
            if (!g_svc_show_moving) switch (svc.state) {
            case HUBSVC_STARTING:
                wcscpy_s(tip, _countof(tip), L"emusbk \x2014 hub service starting");
                break;
            case HUBSVC_STOPPING:
                wcsncpy_s(tip, _countof(tip), svc.restarting
                              ? L"emusbk \x2014 hub service restarting"
                              : L"emusbk \x2014 hub service stopping", _TRUNCATE);
                break;
            case HUBSVC_NOT_RESPONDING:
                wcscpy_s(tip, _countof(tip), L"emusbk \x2014 hub service not responding");
                break;
            case HUBSVC_RUNNING:        // not reached: s.running is set then
            case HUBSVC_STOPPED:
            default:
                wcsncpy_s(tip, _countof(tip), svc.start_failed
                              ? L"emusbk \x2014 hub service did not start"
                              : L"emusbk \x2014 hub service stopped", _TRUNCATE);
                break;
            }
        }
    }

    // ---- full detail -> Status tab (scrollable, never clipped) ------
    if (pane_open) {
        // A multiline EDIT needs CRLF; a bare LF does not break the line
        // and shows as a box glyph. The LTEXT this text used to feed was
        // happy with LF, so the newlines were written that way.
        wchar_t crlf[2 * 8192];   // worst case: every char is a newline
        size_t o = 0;
        for (size_t i = 0; text[i] && o + 3 < _countof(crlf); i++) {
            if (text[i] == L'\n') crlf[o++] = L'\r';
            crlf[o++] = text[i];
        }
        crlf[o] = L'\0';

        // Only touch the control when the text changed — SetDlgItemText
        // repaints, and a 750 ms flicker would be noticeable.
        // MUST be at least as large as crlf. Smaller, and the comparison
        // below reads a truncated copy that can never equal the new text,
        // so the control would be rewritten every 750 ms tick — which
        // resets the scroll position and makes the pane impossible to
        // read once it is longer than the box.
        // Compare against what WE last wrote, not against the control's
        // current text: GetDlgItemText on a rich edit marshals its whole
        // 32 KB body out every tick to answer a question our own copy
        // answers in one wcscmp. It is also the more honest test - the
        // control re-renders what it is given, so comparing source to
        // source cannot be fooled by that.
        if (wcscmp(g_status_last, crlf) != 0) {
            HWND rich = GetDlgItem(st->hwnd_page_status, IDC_STATUS_TEXT);
            // Freeze painting across the set-then-colour pair, or the
            // pane visibly redraws once in black and again in colour.
            // Remember where the reader was, IN PIXELS. SetWindowText
            // jumps back to the top, so without this a pane taller than
            // its box would snap to line 0 on every refresh and could not
            // be read.
            //
            // EM_GETSCROLLPOS, not EM_GETFIRSTVISIBLELINE. The line-based
            // pair can only restore to a line boundary, and the view is
            // very often NOT on one: a high-resolution wheel scrolls by
            // pixels, and overscrolling past the last line leaves a
            // position no line index describes at all. Restoring to the
            // nearest line then left the pixels a fraction of a line from
            // where the control thought they were, which is what the torn
            // half-lines were.
            POINT scroll = { 0, 0 };
            SendMessageW(rich, EM_GETSCROLLPOS, 0, (LPARAM)&scroll);
            SendMessageW(rich, WM_SETREDRAW, FALSE, 0);
            SetWindowTextW(rich, crlf);
            wcsncpy_s(g_status_last, _countof(g_status_last), crlf, _TRUNCATE);
            StatusApplyColors(rich);
            // Redraw back ON before restoring the position, not after.
            //
            // While painting is frozen the control does not recompute its
            // scroll RANGE, so a position set in that window is applied
            // against a range it still believes is empty - and the
            // scrollbar ends up disabled entirely, as if the text fitted.
            // Re-enabling first lets the new text establish the range,
            // and the position is then set against a real one.
            SendMessageW(rich, WM_SETREDRAW, TRUE, 0);

            // Force the NON-CLIENT area to be recalculated.
            //
            // The scrollbar lives there, and a rich edit does not
            // re-evaluate it just because redraw came back on - so the
            // THUMB kept the size it had when the text was last measured
            // with painting enabled. Lines could be added or removed and
            // the thumb would not grow or shrink to match, which is
            // exactly as misleading as a wrong number: the bar says the
            // document is one length while it is another.
            //
            // SWP_FRAMECHANGED triggers WM_NCCALCSIZE, which is what makes
            // it measure again. Nothing is actually moved or resized.
            SetWindowPos(rich, NULL, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                         SWP_NOACTIVATE | SWP_FRAMECHANGED);

            SendMessageW(rich, EM_SETSCROLLPOS, 0, (LPARAM)&scroll);
            // RedrawWindow, not InvalidateRect.
            //
            // InvalidateRect only MARKS the client area and leaves the
            // repaint to whenever the queue gets round to it, and does not
            // touch the frame at all. Scrolling then left torn lines: a
            // half-height ghost of the previous content above the new.
            //
            // Two things conspire. Painting is frozen across the
            // set-and-colour pair, so the control's own scroll bookkeeping
            // is updated with nothing on screen to match it. And a
            // high-resolution wheel leaves the view at a SUB-LINE offset,
            // while EM_LINESCROLL can only restore whole lines - so the
            // restored position is a fraction of a line from where the
            // pixels are.
            //
            // RDW_UPDATENOW paints synchronously rather than queueing it,
            // and RDW_FRAME covers the scrollbar, which InvalidateRect
            // never did.
            RedrawWindow(rich, NULL, NULL,
                         RDW_INVALIDATE | RDW_ERASE | RDW_FRAME |
                         RDW_UPDATENOW);
        }
    }

    // The Mixer page carries settings only now — no status text there.
    TraySetTip(st, tip);
}
