// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_tray.c — tray residency and autostart.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

// =====================================================================
// Tray residency + autostart + hub status (docs/hub-plan.md phase A).
// =====================================================================

// Add / remove the notification-area icon. The icon reuses the app
// icon at small-icon metrics; callbacks arrive as WMAPP_TRAYICON with
// the originating mouse message in lParam (classic v3 semantics).
void TrayAdd(PanelState* st) {
    if (st->tray_added) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = st->hwnd_main;
    nid.uID              = TRAY_ICON_UID;
    nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WMAPP_TRAYICON;
    nid.hIcon = (HICON)LoadImageW(
        (HINSTANCE)GetWindowLongPtrW(st->hwnd_main, GWLP_HINSTANCE),
        MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR);
    wcsncpy_s(nid.szTip, _countof(nid.szTip), kMainCaption, _TRUNCATE);
    if (Shell_NotifyIconW(NIM_ADD, &nid)) st->tray_added = 1;

    // Declare the icon version, or balloons (NIF_INFO) are unreliable on
    // modern Windows - the shell keeps a pre-balloon icon in a legacy
    // mode. NOTIFYICON_VERSION (3), NOT _VERSION_4: v4 repacks the
    // callback's wParam/lParam, and WMAPP_TRAYICON handling here is
    // written for classic semantics, so v4 would silently break clicks
    // on the icon while fixing the balloon.
    if (st->tray_added) {
        nid.uFlags   = 0;
        nid.uVersion = NOTIFYICON_VERSION;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
}

// =====================================================================
// RECENT NOTICES (owner, 2026-10-20): every balloon, kept.
//
// Windows treats a tray balloon as transient - shown once, gone from its
// notification list once that has been opened, swallowed whole under Do
// Not Disturb. So the panel keeps its own record: the last
// TRAY_NOTICE_MAX balloons, newest first, shown by the Status tab's "Last
// notifications" window (NoticesDialog, below), saved in one HKCU string
// so a restart or an install does not lose them.
// Recorded HERE because every balloon the panel shows comes through
// TrayNotify - a second call site cannot forget to log.
// =====================================================================

#define TRAY_NOTICE_VALUE L"RecentNotices"

static TrayNotice g_notices[TRAY_NOTICE_MAX];   // [0] = newest
static int        g_n_notices;
static int        g_notices_loaded;

// One line per notice, "<unix time>\t<title>\t<text>"; tabs and line
// breaks in a text are flattened to spaces, so neither can split a record.
// Static: ~16 KB, and only the UI thread comes here.
static wchar_t g_notice_buf[TRAY_NOTICE_MAX * 400];

static void TrayNoticesSave(void) {
    wchar_t* buf = g_notice_buf;
    const size_t cap = _countof(g_notice_buf);
    size_t o = 0;
    buf[0] = L'\0';
    for (int i = 0; i < g_n_notices; i++) {
        const int n = _snwprintf_s(buf + o, cap - o, _TRUNCATE,
                                   L"%lld\t%s\t%s\n", (long long)g_notices[i].when,
                                   g_notices[i].title, g_notices[i].text);
        if (n < 0) break;
        o += (size_t)n;
    }
    EmuSettingsSetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, TRAY_NOTICE_VALUE, buf);
}

static void TrayNoticesLoad(void) {
    if (g_notices_loaded) return;
    g_notices_loaded = 1;
    g_n_notices = 0;
    wchar_t* buf = g_notice_buf;
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, TRAY_NOTICE_VALUE,
                              buf, _countof(g_notice_buf))) {
        return;
    }
    wchar_t* line_ctx = NULL;
    for (wchar_t* line = wcstok_s(buf, L"\n", &line_ctx);
         line && g_n_notices < TRAY_NOTICE_MAX;
         line = wcstok_s(NULL, L"\n", &line_ctx)) {
        wchar_t* t1 = wcschr(line, L'\t');
        if (!t1) continue;
        *t1 = L'\0';
        wchar_t* t2 = wcschr(t1 + 1, L'\t');
        if (!t2) continue;
        *t2 = L'\0';
        TrayNotice* n = &g_notices[g_n_notices++];
        n->when = (__time64_t)_wtoi64(line);
        wcsncpy_s(n->title, _countof(n->title), t1 + 1, _TRUNCATE);
        wcsncpy_s(n->text,  _countof(n->text),  t2 + 1, _TRUNCATE);
    }
}

static void TrayNoticeRecord(const wchar_t* title, const wchar_t* text) {
    TrayNoticesLoad();
    if (g_n_notices == TRAY_NOTICE_MAX) g_n_notices--;
    memmove(&g_notices[1], &g_notices[0], sizeof(g_notices[0]) * (size_t)g_n_notices);
    TrayNotice* n = &g_notices[0];
    n->when = _time64(NULL);
    wcsncpy_s(n->title, _countof(n->title), title ? title : L"", _TRUNCATE);
    wcsncpy_s(n->text,  _countof(n->text),  text  ? text  : L"", _TRUNCATE);
    for (wchar_t* p = n->title; *p; p++) if (*p == L'\t' || *p == L'\n' || *p == L'\r') *p = L' ';
    for (wchar_t* p = n->text;  *p; p++) if (*p == L'\t' || *p == L'\n' || *p == L'\r') *p = L' ';
    g_n_notices++;
    TrayNoticesSave();
}

int TrayNoticeCount(void) {
    TrayNoticesLoad();
    return g_n_notices;
}

const TrayNotice* TrayNoticeAt(int i) {
    TrayNoticesLoad();
    return (i >= 0 && i < g_n_notices) ? &g_notices[i] : NULL;
}

static void TrayNoticesClear(void) {
    TrayNoticesLoad();
    g_n_notices = 0;
    TrayNoticesSave();
}

// =====================================================================
// The "Notifications" window (the Status tab's "Notifications..." button).
//
// Modal and simple: the list as text, newest first - time and title on one
// line, the message under it, wrapped by the EDIT itself. Refilled on a
// one-second check while it is open, so a notice that arrives meanwhile
// shows up without reopening it.
// =====================================================================

#define NOTICES_TIMER_ID 1

// What the list looks like now: a notice arriving or Clear both change it.
static long long NoticesStamp(void) {
    const TrayNotice* n = TrayNoticeAt(0);
    return ((long long)TrayNoticeCount() << 40) ^ (n ? (long long)n->when : 0);
}

static void NoticesFill(HWND hDlg) {
    // 20 x (time + title + message + breaks) fits with room to spare.
    static wchar_t text[TRAY_NOTICE_MAX * 420];
    size_t o = 0;
    text[0] = L'\0';
    const int n = TrayNoticeCount();
    if (n == 0) {
        wcsncpy_s(text, _countof(text),
                  L"No notifications yet.\r\n\r\nEvery tray notification this "
                  L"panel shows is listed here, newest first, and kept when "
                  L"the panel restarts - Windows itself does not keep them.",
                  _TRUNCATE);
    }
    __time64_t now = _time64(NULL);
    struct tm today;
    _localtime64_s(&today, &now);
    for (int i = 0; i < n && o + 2 < _countof(text); i++) {
        const TrayNotice* tn = TrayNoticeAt(i);
        struct tm lt;
        if (!tn || _localtime64_s(&lt, &tn->when) != 0) continue;
        wchar_t when[32];
        if (lt.tm_year == today.tm_year && lt.tm_yday == today.tm_yday) {
            wcsftime(when, _countof(when), L"%H:%M:%S", &lt);
        } else {
            wcsftime(when, _countof(when), L"%b %d, %H:%M:%S", &lt);
        }
        const int w = _snwprintf_s(text + o, _countof(text) - o, _TRUNCATE,
                                   L"%s   %s\r\n%s\r\n\r\n",
                                   when, tn->title, tn->text);
        if (w < 0) break;
        o += (size_t)w;
    }
    SetDlgItemTextW(hDlg, IDC_NOTICES_TEXT, text);
    EnableWindow(GetDlgItem(hDlg, IDC_NOTICES_CLEAR), n > 0);
}

static INT_PTR CALLBACK NoticesDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    static long long shown;
    switch (msg) {
    case WM_INITDIALOG:
        NoticesFill(hDlg);
        shown = NoticesStamp();
        SetTimer(hDlg, NOTICES_TIMER_ID, 1000, NULL);
        // Focus on Close, not in the text: a caret blinking at the top of
        // a read-only list reads as an editor.
        SetFocus(GetDlgItem(hDlg, IDCANCEL));
        return FALSE;
    case WM_TIMER:
        if (wp == NOTICES_TIMER_ID && NoticesStamp() != shown) {
            NoticesFill(hDlg);
            shown = NoticesStamp();
        }
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_NOTICES_CLEAR) {
            TrayNoticesClear();
            NoticesFill(hDlg);
            shown = NoticesStamp();
            SetFocus(GetDlgItem(hDlg, IDCANCEL));
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL || LOWORD(wp) == IDOK) {
            KillTimer(hDlg, NOTICES_TIMER_ID);
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

void NoticesDialog(HWND owner) {
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE);
    DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_NOTICES),
                    GetAncestor(owner, GA_ROOT), NoticesDlgProc, 0);
}

// Balloon notification from the tray icon.
//
// Deliberately NOT a message box: the panel is tray-resident and may be
// hidden, so a modal dialog would steal focus from whatever the user is
// actually doing (very possibly a DAW mid-take). A balloon is passive -
// it appears, it expires, it costs nothing to ignore.
//
// Recorded in the Notifications list first, whether or not the balloon
// can be shown: the record is the part Windows cannot lose.
void TrayNotify(PanelState* st, const wchar_t* title,
                       const wchar_t* text) {
    TrayNoticeRecord(title, text);
    if (!st || !st->tray_added) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd   = st->hwnd_main;
    nid.uID    = TRAY_ICON_UID;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO;
    wcsncpy_s(nid.szInfoTitle, _countof(nid.szInfoTitle), title, _TRUNCATE);
    wcsncpy_s(nid.szInfo,      _countof(nid.szInfo),      text,  _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayRemove(PanelState* st) {
    if (!st->tray_added) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd   = st->hwnd_main;
    nid.uID    = TRAY_ICON_UID;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    st->tray_added = 0;
}

// Update the hover tooltip. No-op when the text hasn't changed so the
// 750 ms timer doesn't spam the shell.
void TraySetTip(PanelState* st, const wchar_t* tip) {
    if (!st->tray_added) return;
    if (wcscmp(st->tray_tip, tip) == 0) return;
    wcsncpy_s(st->tray_tip, _countof(st->tray_tip), tip, _TRUNCATE);
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd   = st->hwnd_main;
    nid.uID    = TRAY_ICON_UID;
    nid.uFlags = NIF_TIP;
    wcsncpy_s(nid.szTip, _countof(nid.szTip), st->tray_tip, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// Autostart = HKCU Run entry launching us with --tray.
int AutostartGet(void) {
    wchar_t buf[MAX_PATH + 16];
    DWORD cb = sizeof(buf);
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValueName,
                        RRF_RT_REG_SZ, NULL, buf, &cb) == ERROR_SUCCESS;
}

void AutostartSet(int enable) {
    HKEY h = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, NULL,
                        &h, NULL) != ERROR_SUCCESS) return;
    if (enable) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(NULL, exe, _countof(exe));
        wchar_t cmd[MAX_PATH + 16];
        swprintf(cmd, _countof(cmd), L"\"%s\" --tray", exe);
        RegSetValueExW(h, kRunValueName, 0, REG_SZ, (const BYTE*)cmd,
                       (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(h, kRunValueName);
    }
    RegCloseKey(h);
}

// Bring the window back from the tray.
void PanelShowFromTray(HWND hDlg) {
    ShowWindow(hDlg, SW_SHOW);
    if (IsIconic(hDlg)) ShowWindow(hDlg, SW_RESTORE);
    SetForegroundWindow(hDlg);
    // A box announced while the window was hidden is asked about now.
    PostMessageW(hDlg, WMAPP_ASIO_OFFER, 0, 0);
}

// Tray context menu. SetForegroundWindow before TrackPopupMenu and the
// WM_NULL afterwards are the documented dance that makes the menu
// dismiss correctly when the user clicks elsewhere.
void TrayShowMenu(HWND hDlg) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"&Open panel");
    AppendMenuW(menu, MF_STRING |
                (AutostartGet() ? MF_CHECKED : MF_UNCHECKED),
                IDM_TRAY_AUTOSTART, L"&Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_HELP, L"&Help");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"E&xit");
    SetMenuDefaultItem(menu, IDM_TRAY_OPEN, FALSE);

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hDlg);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hDlg, NULL);
    PostMessageW(hDlg, WM_NULL, 0, 0);
    DestroyMenu(menu);
}
