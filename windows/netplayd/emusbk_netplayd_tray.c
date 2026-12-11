// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_tray.c — the Netplay's program on Windows (owner,
// 2026-12-06): an icon in the notification area and its menu, the allowed
// computers, the port, "Start with Windows" and the log. The session side
// (emusbk_netplayd.c) runs on threads of its own; this is the main
// thread, one hidden window and its message loop. No console: the log is
// a file (Open log), and stdout too when the Netplay is started with one.
//
//   emusbk_netplayd [--port N] [--drop PERCENT]
//
// --port overrides the stored port for this run (tests); --drop throws
// away that share of the audio packets on arrival, the session's loss
// test switch - never a setting.
//
//   emusbk_netplayd --quit               every Netplay on this desktop quits
//   emusbk_netplayd --autostart on|off   this copy starts at logon, or not
//
// The setup's (windows/installer: --quit through Stop-EmuNetplay, --autostart
// through setup-actions.ps1; its own netplay.iss until 2026-12-09, and that
// setup's uninstaller): it leaves at once. Exit 0 =
// done. "off" removes the logon entry only where it starts this copy.
//
// A LEFT click opens the panel (emusbk_netplayd_flyout.c): the state, each
// stream's format and device, stereo meters, the output volume.
// The menu (the RIGHT click):
//   <what it is doing>                  (greyed: a line of state)
//   Allow 192.168.1.20                  (an address refused in the last 10 min)
//   Allowed computers...
//   Port...
//   Start with Windows                  (checked while the Run value exists)
//   Open log
//   Quit
// An address that is refused is told in a balloon, once per 10 minutes;
// clicking the balloon opens Allowed computers with that address typed in.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "emusbk_netplayd_app.h"
#include "emusbk_netplayd_res.h"
#include "../../net/emusbk_net_proto.h"
#include "../../engine/emusbk_version.h"

#define NP_WM_TRAY      (WM_APP + 1)    // the icon's callback (classic, version 3)
#define NP_WM_REFUSED   (WM_APP + 2)    // the session side refused lParam's address
#define NP_TRAY_UID     1
#define NP_TIMER_ID     1
#define NP_TIMER_MS     1000            // the tooltip follows the state

#define IDM_ALLOWED     100
#define IDM_PORT        101
#define IDM_AUTOSTART   102
#define IDM_LOG         103
#define IDM_QUIT        104
#define IDM_ALLOW0      110             // IDM_ALLOW0 + i: "Allow <address i>"
#define NP_MENU_ALLOW   4

static const wchar_t kWndClass[] = L"EmusbkNetplayTray";
static const wchar_t kTitle[]    = L"emusbk Netplay";

static HINSTANCE g_inst;
static HWND      g_wnd;
static HICON     g_icon;
static UINT      g_taskbar_created;
static int       g_tray_added;
static int       g_listening;
static unsigned  g_port;
static wchar_t   g_log_path[MAX_PATH];
static wchar_t   g_tip[128];
static EmuNetU32 g_menu_ips[NP_MENU_ALLOW];
static EmuNetU32 g_balloon_ip;          // the address the last balloon named
static EmuNetU32 g_prefill;             // Allowed computers opens with it typed in
static HWND      g_dialog;              // the open dialog: one at a time, the menu waits
static HANDLE    g_single;              // the mutex of the port it listens on (PortMutex)
static unsigned  g_drop;                // --drop, kept for a move to another port
static int       g_stuck;               // a stop failed: no more listening in this run

// ---- the icon ------------------------------------------------------------------

static void TrayFill(NOTIFYICONDATAW* d) {
    memset(d, 0, sizeof(*d));
    d->cbSize = sizeof(*d);
    d->hWnd   = g_wnd;
    d->uID    = NP_TRAY_UID;
}

static void TrayAdd(void) {
    NOTIFYICONDATAW d;
    TrayFill(&d);
    d.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    d.uCallbackMessage = NP_WM_TRAY;
    d.hIcon            = g_icon;
    wcsncpy_s(d.szTip, _countof(d.szTip), g_tip, _TRUNCATE);
    g_tray_added = Shell_NotifyIconW(NIM_ADD, &d) ? 1 : 0;
    // Version 3, as the panel's (emusbk_panel_tray.c): balloons are
    // reliable, and the callback keeps its classic meaning.
    if (g_tray_added) {
        d.uFlags   = 0;
        d.uVersion = NOTIFYICON_VERSION;
        Shell_NotifyIconW(NIM_SETVERSION, &d);
    }
}

static void TrayRemove(void) {
    NOTIFYICONDATAW d;
    if (!g_tray_added) return;
    TrayFill(&d);
    Shell_NotifyIconW(NIM_DELETE, &d);
    g_tray_added = 0;
}

static void TrayBalloon(const wchar_t* text) {
    NOTIFYICONDATAW d;
    TrayFill(&d);
    d.uFlags      = NIF_INFO;
    d.dwInfoFlags = NIIF_INFO;
    wcsncpy_s(d.szInfoTitle, _countof(d.szInfoTitle), kTitle, _TRUNCATE);
    wcsncpy_s(d.szInfo, _countof(d.szInfo), text, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &d);
}

// What the Netplay is doing, in one line: the menu's first, the tooltip's
// second.
static void StateText(wchar_t* out, size_t cch) {
    NpState s;
    wchar_t ip[20];
    if (!g_listening) {
        _snwprintf_s(out, cch, _TRUNCATE, L"Not listening: port %u is in use", g_port);
        return;
    }
    NpStateGet(&s);
    if (!s.active) {
        _snwprintf_s(out, cch, _TRUNCATE, L"Listening on port %u, idle", g_port);
        return;
    }
    NpFormatIp(s.peer, ip, _countof(ip));
    if (s.out_on && s.in_on) {
        _snwprintf_s(out, cch, _TRUNCATE, L"Playing from %s, and sending to it", ip);
    } else if (s.out_on) {
        _snwprintf_s(out, cch, _TRUNCATE, L"Playing from %s", ip);
    } else if (s.in_on) {
        _snwprintf_s(out, cch, _TRUNCATE, L"Sending to %s", ip);
    } else {
        _snwprintf_s(out, cch, _TRUNCATE, L"Connected: %s", ip);
    }
}

void NpTrayStateText(wchar_t* out, size_t cch) {
    StateText(out, cch);
}

static void TipUpdate(void) {
    wchar_t state[100], tip[128];
    NOTIFYICONDATAW d;
    StateText(state, _countof(state));
    _snwprintf_s(tip, _countof(tip), _TRUNCATE, L"%s\n%s", kTitle, state);
    if (wcscmp(tip, g_tip) == 0) return;
    wcsncpy_s(g_tip, _countof(g_tip), tip, _TRUNCATE);
    if (!g_tray_added) return;
    TrayFill(&d);
    d.uFlags = NIF_TIP;
    wcsncpy_s(d.szTip, _countof(d.szTip), g_tip, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &d);
}

// ---- the allowed list -------------------------------------------------------------

// Hand `list` to the session side, and log it.
static void AllowedApply(const NpNet* list, int n) {
    wchar_t line[24];
    int i;
    NpAllowedSet(list, n);
    if (!n) {
        NpLog("allowed: this computer only");
    }
    for (i = 0; i < n; i++) {
        char a[24];
        NpFormatNet(&list[i], line, _countof(line));
        WideCharToMultiByte(CP_UTF8, 0, line, -1, a, (int)sizeof(a), NULL, NULL);
        NpLog("allowed: %s", a);
    }
}

// A list the user changed: stored, then applied (applied even when it
// cannot be stored - it holds for this run). 1 = stored.
static int AllowedCommit(const NpNet* list, int n) {
    const int saved = NpCfgSaveAllowed(list, n);
    if (!saved) {
        TrayBalloon(L"The allowed list could not be saved; it holds until the Netplay stops.");
    }
    AllowedApply(list, n);
    return saved;
}

// "Allow <address>" from the menu: added as it is, at once.
static void AllowOne(EmuNetU32 ip) {
    NpNet list[NP_ALLOWED_MAX];
    int n = NpAllowedGet(list, NP_ALLOWED_MAX);
    wchar_t s[20], msg[200];
    NpFormatIp(ip, s, _countof(s));
    if (n >= NP_ALLOWED_MAX) {
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"The allowed list is full (%d entries): remove one in Allowed computers "
                     L"first.", NP_ALLOWED_MAX);
        TrayBalloon(msg);
        return;
    }
    list[n].ip   = ip;
    list[n].mask = 0xFFFFFFFFu;
    if (AllowedCommit(list, n + 1)) {
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"%s may connect now. Its Vaux connects on its next try, within seconds.",
                     s);
        TrayBalloon(msg);
    }
}

static void Note(HWND d, const wchar_t* text) {
    SetDlgItemTextW(d, IDC_NP_NOTE, text ? text : L"");
}

// Apply, as on the panel's settings (owner, 2026-12-06): greyed until the
// form differs from what is in force. Greyed while it has the focus (it
// was just pressed), the focus goes to OK rather than to nothing.
static void ApplyEnable(HWND d, int on) {
    HWND b = GetDlgItem(d, IDC_NP_APPLY);
    if (!on && GetFocus() == b) {
        SendMessageW(d, WM_NEXTDLGCTL, (WPARAM)GetDlgItem(d, IDOK), TRUE);
    }
    EnableWindow(b, on);
}

// The list box, as entries. How many.
static int AllowedForm(HWND d, NpNet* list) {
    wchar_t t[64];
    const int count = (int)SendDlgItemMessageW(d, IDC_NP_LIST, LB_GETCOUNT, 0, 0);
    int i, n = 0;
    for (i = 0; i < count && n < NP_ALLOWED_MAX; i++) {
        if (SendDlgItemMessageW(d, IDC_NP_LIST, LB_GETTEXTLEN, (WPARAM)i, 0) <
            (LRESULT)_countof(t)) {
            SendDlgItemMessageW(d, IDC_NP_LIST, LB_GETTEXT, (WPARAM)i, (LPARAM)t);
            if (NpParseNet(t, &list[n])) n++;
        }
    }
    return n;
}

static void AllowedButtons(HWND d) {
    NpNet form[NP_ALLOWED_MAX], now[NP_ALLOWED_MAX];
    wchar_t t[64];
    int n, k, i, differs;
    GetDlgItemTextW(d, IDC_NP_ADDR, t, _countof(t));
    EnableWindow(GetDlgItem(d, IDC_NP_ADD), t[0] != L'\0');
    EnableWindow(GetDlgItem(d, IDC_NP_REMOVE),
                 SendDlgItemMessageW(d, IDC_NP_LIST, LB_GETCURSEL, 0, 0) != LB_ERR);
    // An address typed and not yet added is a change too: Apply adds it.
    n = AllowedForm(d, form);
    k = NpAllowedGet(now, NP_ALLOWED_MAX);
    differs = t[0] != L'\0' || n != k;
    for (i = 0; !differs && i < n; i++) {
        differs = form[i].ip != now[i].ip || form[i].mask != now[i].mask;
    }
    ApplyEnable(d, differs);
}

// The address typed in, into the list. 1 = added (or already there).
static int AllowedAdd(HWND d) {
    wchar_t t[64], f[24];
    NpNet e;
    LRESULT at;
    GetDlgItemTextW(d, IDC_NP_ADDR, t, _countof(t));
    if (!NpParseNet(t, &e)) {
        Note(d, L"Not an address: type one like 192.168.1.20, or a network like 192.168.1.0/24.");
        SetFocus(GetDlgItem(d, IDC_NP_ADDR));
        return 0;
    }
    NpFormatNet(&e, f, _countof(f));
    at = SendDlgItemMessageW(d, IDC_NP_LIST, LB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)f);
    if (at == LB_ERR) {
        if (SendDlgItemMessageW(d, IDC_NP_LIST, LB_GETCOUNT, 0, 0) >= NP_ALLOWED_MAX) {
            Note(d, L"The list is full: remove an entry first.");
            return 0;
        }
        at = SendDlgItemMessageW(d, IDC_NP_LIST, LB_ADDSTRING, 0, (LPARAM)f);
    }
    SendDlgItemMessageW(d, IDC_NP_LIST, LB_SETCURSEL, (WPARAM)at, 0);
    SetDlgItemTextW(d, IDC_NP_ADDR, L"");
    Note(d, e.mask == 0 ? L"Added: 0.0.0.0/0 lets ANY computer connect." : L"");
    AllowedButtons(d);
    return 1;
}

// Apply and OK: an address typed and not yet added first (an invalid one
// stops here, the dialog open), then the list stored and in force. 1 = done.
static int AllowedDlgCommit(HWND d) {
    NpNet list[NP_ALLOWED_MAX];
    wchar_t t[64];
    GetDlgItemTextW(d, IDC_NP_ADDR, t, _countof(t));
    if (t[0] && !AllowedAdd(d)) return 0;
    AllowedCommit(list, AllowedForm(d, list));
    AllowedButtons(d);
    return 1;
}

static INT_PTR CALLBACK AllowedProc(HWND d, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG: {
        NpNet list[NP_ALLOWED_MAX];
        const int n = NpAllowedGet(list, NP_ALLOWED_MAX);
        wchar_t f[24];
        int i;
        SendMessageW(d, WM_SETICON, ICON_SMALL, (LPARAM)g_icon);
        SendMessageW(d, WM_SETICON, ICON_BIG, (LPARAM)g_icon);
        SendDlgItemMessageW(d, IDC_NP_ADDR, EM_LIMITTEXT, 40, 0);
        for (i = 0; i < n; i++) {
            NpFormatNet(&list[i], f, _countof(f));
            SendDlgItemMessageW(d, IDC_NP_LIST, LB_ADDSTRING, 0, (LPARAM)f);
        }
        if (g_prefill) {
            NpFormatIp(g_prefill, f, _countof(f));
            SetDlgItemTextW(d, IDC_NP_ADDR, f);
            g_prefill = 0;
        }
        AllowedButtons(d);
        g_dialog = d;
        SetForegroundWindow(d);
        SetFocus(GetDlgItem(d, IDC_NP_ADDR));
        return FALSE;                       // the focus is set
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_NP_ADD:
            AllowedAdd(d);
            return TRUE;
        case IDC_NP_REMOVE: {
            const LRESULT sel = SendDlgItemMessageW(d, IDC_NP_LIST, LB_GETCURSEL, 0, 0);
            if (sel != LB_ERR) SendDlgItemMessageW(d, IDC_NP_LIST, LB_DELETESTRING, (WPARAM)sel, 0);
            Note(d, NULL);
            AllowedButtons(d);
            return TRUE;
        }
        case IDC_NP_LIST:
            if (HIWORD(wp) == LBN_SELCHANGE) AllowedButtons(d);
            return TRUE;
        case IDC_NP_ADDR:
            if (HIWORD(wp) == EN_CHANGE) {
                Note(d, NULL);
                AllowedButtons(d);
            }
            return TRUE;
        case IDC_NP_APPLY:
            if (AllowedDlgCommit(d)) Note(d, L"Applied.");
            return TRUE;
        case IDOK: {
            wchar_t t[64];
            // Enter in the address box adds it and stays.
            GetDlgItemTextW(d, IDC_NP_ADDR, t, _countof(t));
            if (t[0] && GetFocus() == GetDlgItem(d, IDC_NP_ADDR)) {
                AllowedAdd(d);
                return TRUE;
            }
            if (AllowedDlgCommit(d)) EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            // What an Apply committed stays.
            EndDialog(d, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

// ---- the port -------------------------------------------------------------------

// One Netplay per port: a named mutex, owned while it listens there.
static HANDLE PortMutex(unsigned port, int* taken) {
    wchar_t name[64];
    HANDLE h;
    // The hub looks for it too (EmuNetplayHolds): its port yields to ours.
    _snwprintf_s(name, _countof(name), _TRUNCATE, EMUNET_NETPLAY_MUTEX_FMT_W, port);
    h = CreateMutexW(NULL, TRUE, name);
    *taken = h && GetLastError() == ERROR_ALREADY_EXISTS;
    if (*taken) {
        CloseHandle(h);                     // another's: not ours to release
        return NULL;
    }
    return h;
}

static void PortMutexClose(HANDLE h) {
    if (!h) return;
    ReleaseMutex(h);
    CloseHandle(h);
}

// Move to `port` in place: the session ends, the threads stop and start
// again on it. A port another Netplay holds, or one that is in use, leaves
// the Netplay where it was. The same port again: a retry of a port that
// was in use. 1 = listening on `port`; else `why` says why.
static int ListenOn(unsigned port, wchar_t* why, size_t cch) {
    int taken = 0;
    HANDLE m = NULL;
    if (g_stuck) {
        _snwprintf_s(why, cch, _TRUNCATE, L"The Netplay could not stop its streams: quit it "
                                          L"and start it again.");
        return 0;
    }
    if (port != g_port) {                   // g_single already holds the same port's
        m = PortMutex(port, &taken);
        if (taken) {
            _snwprintf_s(why, cch, _TRUNCATE, L"Another Netplay listens on port %u.", port);
            return 0;
        }
    }
    if (!NpServerStop()) {
        // A thread that would not stop keeps its sockets: listening again
        // in this run could hand them to two threads.
        PortMutexClose(m);
        g_stuck     = 1;
        g_listening = 0;
        TipUpdate();
        _snwprintf_s(why, cch, _TRUNCATE, L"The Netplay could not stop its streams: quit it "
                                          L"and start it again.");
        return 0;
    }
    if (NpServerStart((EmuNetU16)port, 0, g_drop, g_wnd, NP_WM_REFUSED) == 0) {
        if (m) {
            PortMutexClose(g_single);
            g_single = m;
        }
        g_port      = port;
        g_listening = 1;
        TipUpdate();
        return 1;
    }
    PortMutexClose(m);
    g_listening = port != g_port &&
                  NpServerStart((EmuNetU16)g_port, 0, g_drop, g_wnd, NP_WM_REFUSED) == 0;
    TipUpdate();
    if (port == g_port) {
        _snwprintf_s(why, cch, _TRUNCATE, L"Port %u is still in use: the Netplay is not "
                                          L"listening.", port);
    } else if (g_listening) {
        _snwprintf_s(why, cch, _TRUNCATE, L"Port %u is in use: the Netplay stays on port %u.",
                     port, g_port);
    } else {
        _snwprintf_s(why, cch, _TRUNCATE, L"Port %u is in use, and so is %u: the Netplay is "
                                          L"not listening.", port, g_port);
    }
    return 0;
}

// The box's port: blank = the default. 1 = a valid port.
static int PortRead(HWND d, unsigned* port) {
    wchar_t t[16];
    unsigned long v;
    GetDlgItemTextW(d, IDC_NP_PORTNUM, t, _countof(t));
    v = t[0] ? wcstoul(t, NULL, 10) : EMUNET_DEFAULT_PORT;
    if (v < 1 || v > 65535) return 0;
    *port = (unsigned)v;
    return 1;
}

// Apply is on while the box differs from the port in force or the stored
// one, while the Netplay is not listening (Apply tries again), or while
// the box holds no valid port (pressing it says what is wrong).
static void PortButtons(HWND d) {
    unsigned v = 0;
    ApplyEnable(d, !PortRead(d, &v) || v != g_port || v != NpCfgPort() || !g_listening);
}

// Apply and OK: listen there, then store it. 1 = done.
static int PortCommit(HWND d) {
    wchar_t why[160];
    unsigned v = 0;
    if (!PortRead(d, &v)) {
        Note(d, L"A port is a number from 1 to 65535.");
        return 0;
    }
    if ((v != g_port || !g_listening) && !ListenOn(v, why, _countof(why))) {
        Note(d, why);
        PortButtons(d);
        return 0;
    }
    if (v != NpCfgPort() && !NpCfgSetPort(v)) {
        _snwprintf_s(why, _countof(why), _TRUNCATE,
                     L"Listening on port %u, but it could not be saved for the next start.", v);
        Note(d, why);
        PortButtons(d);
        return 0;
    }
    PortButtons(d);
    return 1;
}

static INT_PTR CALLBACK PortProc(HWND d, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG: {
        wchar_t t[16];
        const unsigned stored = NpCfgPort();
        SendMessageW(d, WM_SETICON, ICON_SMALL, (LPARAM)g_icon);
        SendMessageW(d, WM_SETICON, ICON_BIG, (LPARAM)g_icon);
        SendDlgItemMessageW(d, IDC_NP_PORTNUM, EM_LIMITTEXT, 5, 0);
        if (stored != EMUNET_DEFAULT_PORT) {
            _snwprintf_s(t, _countof(t), _TRUNCATE, L"%u", stored);
            SetDlgItemTextW(d, IDC_NP_PORTNUM, t);
        }
        if (!g_listening) {
            Note(d, L"Not listening: the port is in use. Apply tries again.");
        } else if (stored != g_port) {
            // Started with --port: this run is not on the stored port.
            Note(d, L"This run listens on the port it was started with; Apply moves it here.");
        }
        PortButtons(d);
        g_dialog = d;
        SetForegroundWindow(d);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_NP_PORTNUM:
            if (HIWORD(wp) == EN_CHANGE) {
                Note(d, NULL);
                PortButtons(d);
            }
            return TRUE;
        case IDC_NP_APPLY:
            if (PortCommit(d)) {
                wchar_t t[80];
                _snwprintf_s(t, _countof(t), _TRUNCATE, L"Listening on port %u.", g_port);
                Note(d, t);
            }
            return TRUE;
        case IDOK:
            if (PortCommit(d)) EndDialog(d, IDOK);
            return TRUE;
        case IDCANCEL:
            // What an Apply committed stays.
            EndDialog(d, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

// ---- the menu and the window -----------------------------------------------------

// The dialogs are modal to nothing (the window is hidden): while one is
// open, `g_dialog` is it, and the icon brings it forward instead of a menu.
static void OpenAllowed(void) {
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_NP_ALLOWED), NULL, AllowedProc, 0);
    g_dialog = NULL;
}

static void OpenPort(void) {
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_NP_PORT), NULL, PortProc, 0);
    g_dialog = NULL;
}

static void ShowMenu(void) {
    HMENU m;
    POINT pt;
    wchar_t line[120], ip[20];
    EmuNetU32 ips[NP_MENU_ALLOW];
    int i, n;
    if (g_dialog) {                         // a dialog is open: it has the user
        SetForegroundWindow(g_dialog);
        return;
    }
    m = CreatePopupMenu();
    if (!m) return;
    StateText(line, _countof(line));
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, line);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    n = NpRefusedGet(ips, NP_MENU_ALLOW);
    for (i = 0; i < n; i++) {
        g_menu_ips[i] = ips[i];
        NpFormatIp(ips[i], ip, _countof(ip));
        _snwprintf_s(line, _countof(line), _TRUNCATE, L"Allow %s", ip);
        AppendMenuW(m, MF_STRING, IDM_ALLOW0 + i, line);
    }
    if (n) AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_ALLOWED, L"Allowed computers...");
    AppendMenuW(m, MF_STRING, IDM_PORT, L"Port...");
    AppendMenuW(m, MF_STRING | (NpCfgRunAtLogon() ? MF_CHECKED : MF_UNCHECKED), IDM_AUTOSTART,
                L"Start with Windows");
    AppendMenuW(m, MF_STRING | (g_log_path[0] ? 0 : MF_GRAYED), IDM_LOG, L"Open log");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_QUIT, L"Quit");
    GetCursorPos(&pt);
    // Foreground first, and a null message after: without them the menu
    // does not close when the user clicks elsewhere.
    SetForegroundWindow(g_wnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_RIGHTALIGN, pt.x, pt.y, 0,
                   g_wnd, NULL);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static void OnCommand(UINT id) {
    if (id >= IDM_ALLOW0 && id < IDM_ALLOW0 + NP_MENU_ALLOW) {
        // Only an address the menu showed (0: none there).
        if (g_menu_ips[id - IDM_ALLOW0]) AllowOne(g_menu_ips[id - IDM_ALLOW0]);
        return;
    }
    switch (id) {
    case IDM_ALLOWED:
        OpenAllowed();
        break;
    case IDM_PORT:
        OpenPort();
        break;
    case IDM_AUTOSTART:
        if (!NpCfgSetRunAtLogon(!NpCfgRunAtLogon())) {
            TrayBalloon(L"Start with Windows could not be changed.");
        }
        break;
    case IDM_LOG:
        ShellExecuteW(NULL, L"open", g_log_path, NULL, NULL, SW_SHOWNORMAL);
        break;
    case IDM_QUIT:
        DestroyWindow(g_wnd);
        break;
    }
}

static LRESULT CALLBACK WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbar_created && g_taskbar_created) {
        // Explorer restarted: its icons are gone, ours with them.
        g_tray_added = 0;
        TrayAdd();
        return 0;
    }
    switch (msg) {
    case NP_WM_TRAY:
        switch (LOWORD(lp)) {
        case WM_LBUTTONUP:
        case NIN_KEYSELECT:
            // The left click: the panel (owner, 2026-12-06). A dialog that
            // is open keeps the user, as for the menu.
            if (g_dialog) {
                SetForegroundWindow(g_dialog);
            } else if (LOWORD(lp) == WM_LBUTTONUP) {
                NpFlyoutToggle(g_inst, g_wnd, NP_TRAY_UID);
            } else {
                NpFlyoutShow(g_inst, g_wnd, NP_TRAY_UID);
            }
            return 0;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
            ShowMenu();
            return 0;
        case NIN_BALLOONUSERCLICK:
            if (g_dialog) {
                SetForegroundWindow(g_dialog);
            } else if (g_balloon_ip) {
                g_prefill = g_balloon_ip;
                OpenAllowed();
            }
            return 0;
        }
        return 0;
    case NP_WM_REFUSED: {
        wchar_t ip[20], text[256];
        g_balloon_ip = (EmuNetU32)lp;
        NpFormatIp(g_balloon_ip, ip, _countof(ip));
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"%s wants to connect, and is not on the allowed list. Click here, or "
                     L"use this icon's menu, to allow it.", ip);
        TrayBalloon(text);
        return 0;
    }
    case WM_TIMER:
        if (wp == NP_TIMER_ID) TipUpdate();
        return 0;
    case WM_COMMAND:
        OnCommand(LOWORD(wp));
        return 0;
    case WM_ENDSESSION:
        if (!wp) return 0;
        if (lp & ENDSESSION_CLOSEAPP) {
            // A setup's Restart Manager closing it to replace its file: it
            // quits as from its menu.
            DestroyWindow(w);
            return 0;
        }
        // Windows is signing out or shutting down: stop the streams now.
        TrayRemove();
        NpServerStop();
        return 0;
    case WM_DESTROY:
        KillTimer(w, NP_TIMER_ID);
        TrayRemove();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

// ---- start --------------------------------------------------------------------------

// %LOCALAPPDATA%\emusbk\netplay.log; past 1 MB the old one is kept once,
// as netplay.old.log.
static void LogStart(void) {
    wchar_t dir[MAX_PATH], old[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fa;
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, _countof(dir));
    if (!n || n >= _countof(dir) - 32) return;
    wcscat_s(dir, _countof(dir), L"\\emusbk");
    CreateDirectoryW(dir, NULL);
    _snwprintf_s(g_log_path, _countof(g_log_path), _TRUNCATE, L"%s\\netplay.log", dir);
    _snwprintf_s(old, _countof(old), _TRUNCATE, L"%s\\netplay.old.log", dir);
    if (GetFileAttributesExW(g_log_path, GetFileExInfoStandard, &fa) &&
        (fa.nFileSizeHigh || fa.nFileSizeLow > 1024u * 1024u)) {
        MoveFileExW(g_log_path, old, MOVEFILE_REPLACE_EXISTING);
    }
    NpLogOpen(g_log_path);
}

// ---- the setup's calls ---------------------------------------------------------------

// --quit: every Netplay on this desktop is asked to Quit (its own menu
// command), and waited for, 10 s at most. 0 = none is left running.
static BOOL CALLBACK QuitOne(HWND w, LPARAM lp) {
    wchar_t cls[64];
    HANDLE* procs = (HANDLE*)lp;
    DWORD pid = 0;
    int i;
    if (!GetClassNameW(w, cls, _countof(cls)) || wcscmp(cls, kWndClass) != 0) return TRUE;
    GetWindowThreadProcessId(w, &pid);
    for (i = 0; i < MAXIMUM_WAIT_OBJECTS && procs[i]; i++) {}
    if (i < MAXIMUM_WAIT_OBJECTS) procs[i] = OpenProcess(SYNCHRONIZE, FALSE, pid);
    PostMessageW(w, WM_COMMAND, IDM_QUIT, 0);
    return TRUE;
}

static int QuitOthers(void) {
    HANDLE procs[MAXIMUM_WAIT_OBJECTS];
    DWORD n = 0, k;
    DWORD r = WAIT_OBJECT_0;
    memset(procs, 0, sizeof(procs));
    EnumWindows(QuitOne, (LPARAM)procs);
    // Compacted: a process that could not be opened is not waited for.
    for (k = 0; k < MAXIMUM_WAIT_OBJECTS; k++) {
        if (procs[k]) procs[n++] = procs[k];
    }
    if (n) r = WaitForMultipleObjects(n, procs, TRUE, 10000);
    for (k = 0; k < n; k++) CloseHandle(procs[k]);
    // None running is none left (audit 3 N3: with n = 0 the test read 0 < 0).
    return (n == 0 || r < WAIT_OBJECT_0 + n) ? 0 : 1;
}

// --autostart off: the logon entry goes only if it starts THIS copy - an
// uninstall must not take away one that starts another copy.
static int RunValueRemoveIfMine(void) {
    wchar_t exe[MAX_PATH], mine[MAX_PATH + 4], now[MAX_PATH + 4];
    DWORD cb = sizeof(now);
    const DWORD len = GetModuleFileNameW(NULL, exe, _countof(exe));
    if (!len || len >= _countof(exe)) return 0;
    _snwprintf_s(mine, _countof(mine), _TRUNCATE, L"\"%s\"", exe);
    if (RegGetValueW(HKEY_CURRENT_USER, NP_RUN_KEY_W, NP_RUN_VALUE_W, RRF_RT_REG_SZ, NULL, now,
                     &cb) != ERROR_SUCCESS) {
        return 1;                           // none (or not ours to read): nothing to do
    }
    if (_wcsicmp(now, mine) != 0) return 1;
    return NpCfgSetRunAtLogon(0);
}

int WINAPI wWinMain(_In_ HINSTANCE inst, _In_opt_ HINSTANCE prev, _In_ PWSTR cmdline,
                    _In_ int show) {
    int argc = 0, i, taken = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    unsigned port = 0;
    WNDCLASSEXW wc;
    MSG m;
    NpNet list[NP_ALLOWED_MAX];
    int n;
    (void)prev; (void)cmdline; (void)show;
    g_inst = inst;

    // The setup's two jobs, done by the program so it stays the one writer
    // of its settings, and then it leaves (no window, no log).
    if (argv && argc == 2 && wcscmp(argv[1], L"--quit") == 0) {
        LocalFree(argv);
        return QuitOthers();
    }
    if (argv && argc == 3 && wcscmp(argv[1], L"--autostart") == 0) {
        const int on = wcscmp(argv[2], L"on") == 0;
        if (on || wcscmp(argv[2], L"off") == 0) {
            LocalFree(argv);
            return on ? !NpCfgSetRunAtLogon(1) : !RunValueRemoveIfMine();
        }
    }
    for (i = 1; argv && i < argc; i++) {
        if (wcscmp(argv[i], L"--port") == 0 && i + 1 < argc) {
            port = (unsigned)wcstoul(argv[++i], NULL, 10);
        } else if (wcscmp(argv[i], L"--drop") == 0 && i + 1 < argc) {
            g_drop = (unsigned)wcstoul(argv[++i], NULL, 10);
        } else {
            MessageBoxW(NULL, L"Usage: emusbk_netplayd [--port N] [--drop PERCENT]\n"
                              L"       emusbk_netplayd --quit | --autostart on|off", kTitle,
                        MB_OK | MB_ICONINFORMATION);
            LocalFree(argv);
            return 2;
        }
    }
    if (argv) LocalFree(argv);
    g_port = port && port <= 65535 ? port : NpCfgPort();

    // One Netplay per port: a second start (by hand, beside Start with
    // Windows) says so and leaves.
    g_single = PortMutex(g_port, &taken);
    if (taken) {
        MessageBoxW(NULL, L"The Netplay is already running: its icon is in the notification "
                          L"area.", kTitle, MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    LogStart();
    NpLog("emusbk Netplay %s", EMUSBK_NETPLAYD_VERSION_STR);
    NpInit();
    n = NpCfgLoadAllowed(list, NP_ALLOWED_MAX);
    AllowedApply(list, n);                  // read only: a start writes no setting
    {
        // The two strips, as they were left (read only: the old volume
        // moves into the Out strip at its first save from the panel).
        NpStripCfg sc;
        NpCfgStrip(NP_STRIP_OUT, &sc);
        NpStripSet(NP_STRIP_OUT, &sc);
        NpCfgStrip(NP_STRIP_IN, &sc);
        NpStripSet(NP_STRIP_IN, &sc);
    }

    g_icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_NP), IMAGE_ICON,
                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                               LR_DEFAULTCOLOR);
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = inst;
    wc.hIcon         = g_icon;
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);
    // A top-level window that is never shown (not a message-only one): it
    // hears TaskbarCreated and the end of the session.
    g_wnd = CreateWindowExW(0, kWndClass, kTitle, WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, inst,
                            NULL);
    if (!g_wnd) {
        NpLog("cannot create its window");
        return 1;
    }
    g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    // Started elevated, the shell's broadcast would be filtered out.
    ChangeWindowMessageFilterEx(g_wnd, g_taskbar_created, MSGFLT_ALLOW, NULL);
    ChangeWindowMessageFilterEx(g_wnd, NP_WM_TRAY, MSGFLT_ALLOW, NULL);

    // A moment's retry: a Netplay just quit may still be letting go of it.
    g_listening = NpServerStart((EmuNetU16)g_port, 3000, g_drop, g_wnd, NP_WM_REFUSED) == 0;
    TipUpdate();
    TrayAdd();
    if (!g_listening) {
        wchar_t text[200];
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"Port %u is in use - another program, or another Netplay, holds it. "
                     L"Choose another port from this icon's menu.", g_port);
        TrayBalloon(text);
    }
    SetTimer(g_wnd, NP_TIMER_ID, NP_TIMER_MS, NULL);

    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    // A thread that would not stop still uses the network: no WSACleanup
    // under it (the process's exit ends it).
    if (!g_stuck && NpServerStop()) NpServerShutdown();
    NpLog("quit");
    PortMutexClose(g_single);
    return 0;
}
