// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel.c — the emusbk control panel: a tray-resident app that is
// the settings UI, and ONLY that.
//
// The panel is several translation units sharing
// emusbk_panel_internal.h, which also maps them; this one holds the
// entry point and the main dialog.
//
// IT HOSTS NO AUDIO. The routing hub - the mixer, resampling, hardware
// capture, playing the mix straight to a device, and the bridge agents -
// runs in the hub service, `emusbk_hubd.exe`, which starts at every logon
// (docs/windows-hubd-plan.md, steps 4 and 5; the owner's rule, and there
// is no in-process fallback: a stopped service means silence, shown as
// such). This process reads the service's status out of shared memory and
// asks it for changes over a named pipe (emusbk_panel_hubclient.c), and
// the Status tab can Start, Restart and Stop it. Measured, twice: while
// audio plays this process holds no device handle, no bridge handle and no
// MMCSS thread (step 8, `windows/tools/probe/handles`).
//
// Closing the window only hides it to the notification area; Exit in the
// tray menu is what quits - and neither stops the audio. Plain
// virtual-to-virtual routing needs neither the panel nor the service.
//
// Responsibilities:
//   - Enumerate every emusbk-bound USB device currently present.
//   - Show them as a fixed-size scrollable list with live status pulled
//     from the cross-process shared mapping each device exposes.
//   - On double-click of a device row, open its settings page - the
//     panel's own (emusbk_settings_page.cpp; the ASIO DLL's dialog until
//     suite split 5b). The panel loads no DLL.
//   - "Refresh ASIO registrations" button: shells out to regsvr32
//     elevated to re-run DllRegisterServer, which rebuilds the slot
//     table from currently-bound devices (cleans up orphan entries
//     after plug/unplug).
//   - Independent version (1.0.0.1) — separate from the DLL's version.

#include "emusbk_panel_internal.h"
#include "emusbk_fwupdate_ipc.h"   // EmusbkFwUpdateRunning: no exit mid-flash
#include "emusbk_latcal.h"         // EmusbkLatCalShutdown: a measurement ends with the panel

// =====================================================================
// Main dialog proc.
// =====================================================================
static void LayoutPagesIntoTabContent(PanelState* st) {
    RECT rc;
    GetWindowRect(st->hwnd_tab, &rc);
    MapWindowPoints(NULL, st->hwnd_main, (POINT*)&rc, 2);
    SendMessageW(st->hwnd_tab, TCM_ADJUSTRECT, FALSE, (LPARAM)&rc);

    int x = rc.left, y = rc.top;
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (st->hwnd_page_devices) {
        SetWindowPos(st->hwnd_page_devices, HWND_TOP, x, y, w, h, 0);
    }
    if (st->hwnd_page_routing) {
        SetWindowPos(st->hwnd_page_routing, HWND_TOP, x, y, w, h, 0);
    }
    if (st->hwnd_page_mixer) {
        SetWindowPos(st->hwnd_page_mixer, HWND_TOP, x, y, w, h, 0);
    }
    if (st->hwnd_page_status) {
        SetWindowPos(st->hwnd_page_status, HWND_TOP, x, y, w, h, 0);
    }
    if (st->hwnd_page_about) {
        SetWindowPos(st->hwnd_page_about, HWND_TOP, x, y, w, h, 0);
    }
}

static void ShowSelectedTab(PanelState* st) {
    int sel = TabCtrl_GetCurSel(st->hwnd_tab);
    ShowWindow(st->hwnd_page_devices, sel == 0 ? SW_SHOW : SW_HIDE);
    ShowWindow(st->hwnd_page_routing, sel == 1 ? SW_SHOW : SW_HIDE);
    ShowWindow(st->hwnd_page_mixer,   sel == 2 ? SW_SHOW : SW_HIDE);
    ShowWindow(st->hwnd_page_status,  sel == 3 ? SW_SHOW : SW_HIDE);
    ShowWindow(st->hwnd_page_about,   sel == 4 ? SW_SHOW : SW_HIDE);
}

#define PANEL_REFRESH_TIMER_ID    1

// Tick profiling (audit Phase 2). Off unless EMUSBK_PANEL_PROF is set in
// the environment, so a normal run pays one static-int compare per tick.
// Reports the whole tick and its two known-heavy callees in microseconds
// through OutputDebugString, so dbgcap can capture a baseline and the
// same run again after each cache lands. -1 = not yet read.
static int           g_tick_prof = -1;
static LARGE_INTEGER g_tick_qpf;
static double TickUs(LARGE_INTEGER a, LARGE_INTEGER b) {
    return (double)(b.QuadPart - a.QuadPart) * 1e6 / (double)g_tick_qpf.QuadPart;
}
// PANEL_REFRESH_PERIOD_MS lives in emusbk_panel_bridge.h - see the comment
// there for why it once mattered to the bridge path.

// Debounce window for hotplug events. A single composite USB device
// can trigger 2-4 WM_DEVICECHANGE messages within ~100ms (parent
// + each child interface arrival). We coalesce them into a single
// re-enumeration via a short timer that's restarted on every event.
#define PANEL_HOTPLUG_TIMER_ID    2
// The recorder clock ticks on its own, faster than PANEL_REFRESH_PERIOD_MS.
// Whole seconds refreshed every 750 ms alias: updates land at 0.75, 1.50,
// 2.25, 3.00 s, so some seconds are held twice as long and the count looks
// like it stalls every few seconds.
#define PANEL_REC_TIMER_ID        3
#define PANEL_REC_PERIOD_MS       200
#define PANEL_HOTPLUG_DEBOUNCE_MS 250

static INT_PTR CALLBACK MainDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    PanelState* st = (PanelState*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);

    // Another instance was launched and asked us to surface. Checked before
    // the switch because a registered message id is a runtime value and so
    // cannot be a case label.
    if (g_show_msg && msg == g_show_msg) {
        PanelShowFromTray(hDlg);
        return TRUE;
    }

    // EXPLORER RESTARTED: every notification-area icon is gone with the old
    // taskbar, and only the program that added one can put it back. Without
    // this the panel ran on with no icon - no menu, no tooltip, and every
    // balloon sent to an icon that no longer existed.
    {
        static UINT taskbar_created = 0;
        if (!taskbar_created) taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
        if (st && taskbar_created && msg == taskbar_created) {
            st->tray_added = 0;
            st->tray_tip[0] = L'\0';      // so the next tooltip is sent, not skipped
            TrayAdd(st);
            return TRUE;
        }
    }

    switch (msg) {
    case WM_INITDIALOG: {
        PresetFillCombo(hDlg, NULL);
        PostMessageW(hDlg, WMAPP_PRESET_FIT, 0, 0);
        st = (PanelState*)lp;
        st->hwnd_main = hDlg;
        st->sort_column = -1;   // unsorted on first open; user clicks
                                // a header to engage sorting
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)st);

        // Accept the surface request even from a process at a lower
        // integrity level (e.g. this panel started elevated, the user then
        // double-clicks the exe normally). Without this opt-in, UIPI drops
        // the message silently.
        if (g_show_msg) {
            ChangeWindowMessageFilterEx(hDlg, g_show_msg, MSGFLT_ALLOW, NULL);
        }
        // And a DAW's "open this box's page" (WM_COPYDATA): a DAW runs at
        // the user's level, and this panel may not (started by an elevated
        // DAW, or by hand from an elevated prompt). The request is checked
        // in full before anything acts on it (EmusbkPanelRequestRead).
        ChangeWindowMessageFilterEx(hDlg, WM_COPYDATA, MSGFLT_ALLOW, NULL);
        // Same for the taskbar's restart broadcast, or an elevated panel
        // never hears it and keeps no icon (see TaskbarCreated above).
        ChangeWindowMessageFilterEx(hDlg, RegisterWindowMessageW(L"TaskbarCreated"),
                                    MSGFLT_ALLOW, NULL);

        INITCOMMONCONTROLSEX icc = { sizeof(icc),
            ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES };
        InitCommonControlsEx(&icc);

        st->hwnd_tab = GetDlgItem(hDlg, IDC_TAB);

        // Insert top-level tabs (order matters — index used by ShowSelectedTab).
        TCITEMW it = {0};
        it.mask = TCIF_TEXT;
        // Padded with spaces so each label has breathing room inside its
        // tab, matching the group-box captions.
        it.pszText = (LPWSTR)L" Devices ";
        SendMessageW(st->hwnd_tab, TCM_INSERTITEMW, 0, (LPARAM)&it);
        it.pszText = (LPWSTR)L" Router ";
        SendMessageW(st->hwnd_tab, TCM_INSERTITEMW, 1, (LPARAM)&it);
        it.pszText = (LPWSTR)L" Mixer ";
        SendMessageW(st->hwnd_tab, TCM_INSERTITEMW, 2, (LPARAM)&it);
        it.pszText = (LPWSTR)L" Status ";
        SendMessageW(st->hwnd_tab, TCM_INSERTITEMW, 3, (LPARAM)&it);
        it.pszText = (LPWSTR)L" About ";
        SendMessageW(st->hwnd_tab, TCM_INSERTITEMW, 4, (LPARAM)&it);

        // Register the routing-matrix custom window class before any page
        // dialog tries to create it. Idempotent — safe to call repeatedly.
        HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(hDlg, GWLP_HINSTANCE);
        RegisterMatrixClass(hInst);

        // RichEdit 4.1 for the Status pane. This MUST happen before the
        // page dialogs are created: a RICHEDIT50W control whose class is
        // unregistered does not fail loudly, it simply never appears, and
        // the rest of the dialog looks fine. Never freed — process-lifetime.
        LoadLibraryW(L"Msftedit.dll");

        // Create child page dialogs.
        st->hwnd_page_devices = CreateDialogParamW(hInst,
            MAKEINTRESOURCEW(IDD_PAGE_DEVICES), hDlg,
            PageDevicesProc, 0);
        st->hwnd_page_routing = CreateDialogParamW(hInst,
            MAKEINTRESOURCEW(IDD_PAGE_ROUTING), hDlg,
            PageRoutingProc, 0);
        st->hwnd_page_mixer = CreateDialogParamW(hInst,
            MAKEINTRESOURCEW(IDD_PAGE_MIXER), hDlg,
            PageMixerProc, 0);
        st->hwnd_page_status = CreateDialogParamW(hInst,
            MAKEINTRESOURCEW(IDD_PAGE_STATUS), hDlg,
            PageStatusProc, 0);
        st->hwnd_page_about = CreateDialogParamW(hInst,
            MAKEINTRESOURCEW(IDD_PAGE_ABOUT), hDlg,
            PageAboutProc, 0);

        // One border colour for every framed box in the panel. The
        // GROUPBOX controls on these pages are theme-drawn, so there is
        // nothing to set on them — they get subclassed and painted
        // instead, matching the Mixer's own sections.
        PanelStyleGroupBoxes(st->hwnd_page_devices);
        PanelStyleGroupBoxes(st->hwnd_page_routing);
        PanelStyleGroupBoxes(st->hwnd_page_mixer);
        PanelStyleGroupBoxes(st->hwnd_page_status);
        PanelStyleGroupBoxes(st->hwnd_page_about);

        LayoutPagesIntoTabContent(st);
        ShowSelectedTab(st);

        // ListView columns: Device | In use by | Status | Rate |
        // Buffer | URB | Out latency | In latency
        st->hwnd_devlist = GetDlgItem(st->hwnd_page_devices, IDC_DEVLIST);
        ListView_SetExtendedListViewStyle(st->hwnd_devlist,
            LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);

        // Insert columns with placeholder widths — DevListSetColumnWidths
        // applies the DPI-scaled values right after.
        LVCOLUMNW col = {0};
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.pszText = (LPWSTR)L"Device";     col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 0, &col);
        col.pszText = (LPWSTR)L"In use by";  col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 1, &col);
        col.pszText = (LPWSTR)L"Status";     col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 2, &col);
        col.pszText = (LPWSTR)L"Channels";   col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 3, &col);
        col.pszText = (LPWSTR)L"Rate";       col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 4, &col);
        col.pszText = (LPWSTR)L"Buffer";      col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 5, &col);
        col.pszText = (LPWSTR)L"URB";         col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 6, &col);
        col.pszText = (LPWSTR)L"Out latency"; col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 7, &col);
        col.pszText = (LPWSTR)L"In latency";  col.cx = 1;
        ListView_InsertColumn(st->hwnd_devlist, 8, &col);
        DevListSetColumnWidths(st->hwnd_devlist);

        PanelDevicesEnumerate(st);
        DevListPopulate(st);
        // A box connected since the last registration: ask about it once
        // the window is up (or announce it from the tray).
        PostMessageW(hDlg, WMAPP_ASIO_OFFER, 0, 0);

        // Re-read the routing matrix now that the DEVICE list exists.
        // The routing page's own load ran while creating the page
        // dialogs above — before DevicesEnumerate — so it could only
        // see the Mixer In / virtual columns and silently dropped every
        // hardware column. Symptom: after each panel start, hardware
        // routes (e.g. Mixer Out → 0204) showed unchecked while the
        // registry and the hub still had them active.
        RoutingLoadAll(&st->m);
        if (st->hwnd_matrix) {
            // Devices add COLUMNS and ROWS, so the content just grew
            // again — re-range for the same reason as above, or the
            // hardware columns are unreachable.
            MatrixUpdateScrollbars(st->hwnd_matrix);
            InvalidateRect(st->hwnd_matrix, NULL, FALSE);
        }

        st->refresh_timer = SetTimer(hDlg, PANEL_REFRESH_TIMER_ID,
                                     PANEL_REFRESH_PERIOD_MS, NULL);
        // The recorder clock gets its own faster tick — see
        // PANEL_REC_TIMER_ID for why 750 ms is not enough. It touches
        // only the recorder row, so it is cheap.
        SetTimer(hDlg, PANEL_REC_TIMER_ID, PANEL_REC_PERIOD_MS, NULL);

        // Register for USB device-interface arrival/removal events.
        // Filtered to GUID_DEVINTERFACE_USB_DEVICE so we don't get
        // spammed by every printer / mouse / hub change. WM_DEVICECHANGE
        // routes the events to MainDlgProc below.
        DEV_BROADCAST_DEVICEINTERFACE_W filter;
        memset(&filter, 0, sizeof(filter));
        filter.dbcc_size       = sizeof(filter);
        filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        filter.dbcc_classguid  = kUsbDeviceInterface;
        st->hdev_notify = RegisterDeviceNotificationW(hDlg, &filter,
            DEVICE_NOTIFY_WINDOW_HANDLE);

        // Set window icon (shows in title bar + taskbar + alt-tab).
        // Embedded resource id 1 (IDI_APPICON) is the same icon
        // Explorer uses for the .exe file. Two messages because some
        // hosts read ICON_BIG and others read ICON_SMALL — covering
        // both gives sharp icons in every context.
        HICON hIconBig = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON),
                                           IMAGE_ICON,
                                           GetSystemMetrics(SM_CXICON),
                                           GetSystemMetrics(SM_CYICON),
                                           LR_DEFAULTCOLOR);
        HICON hIconSmall = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON),
                                             IMAGE_ICON,
                                             GetSystemMetrics(SM_CXSMICON),
                                             GetSystemMetrics(SM_CYSMICON),
                                             LR_DEFAULTCOLOR);
        if (hIconBig)   SendMessageW(hDlg, WM_SETICON, ICON_BIG,   (LPARAM)hIconBig);
        if (hIconSmall) SendMessageW(hDlg, WM_SETICON, ICON_SMALL, (LPARAM)hIconSmall);

        // Tray residency. No DLL is loaded (suite split 5b-3): the
        // settings page is the panel's own.
        //
        // The HUB is not started here, or anywhere in this process: the
        // owner's rule (2026-09-16) is that the panel only controls and
        // monitors, and all audio runs in emusbk_hubd.exe. The panel's hub
        // entry points are that service's client; the Status tab shows
        // its state and starts, restarts and stops it.
        HubClientBind(&st->m.hub_api);
        TrayAdd(st);
        HubStatusTick(st);

        // Keep the routing matrix in sync with the registry (see
        // RoutingWatchProc). Failure is non-fatal — the grid still
        // reloads on hotplug and on add/delete-virtual.
        st->route_watch_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (st->route_watch_stop) {
            st->route_watch_thread = CreateThread(NULL, 0, RoutingWatchProc,
                                                  st, 0, NULL);
        }

        if (!st->start_hidden) SetForegroundWindow(hDlg);
        return TRUE;
    }

    case WM_TIMER:
        if (wp == PANEL_REC_TIMER_ID && st) {
            RecUiRefresh(st);
            return TRUE;
        }
        if (wp == PANEL_REFRESH_TIMER_ID && st) {
            LARGE_INTEGER t0, t1, t2, t3;
            if (g_tick_prof < 0) {
                char v[4] = {0};
                g_tick_prof = GetEnvironmentVariableA("EMUSBK_PANEL_PROF", v, sizeof(v)) > 0;
                QueryPerformanceFrequency(&g_tick_qpf);
            }
            QueryPerformanceCounter(&t0);
            // Ahead of DevListRefreshDynamic on purpose: that one returns
            // early when the Devices tab is not visible, and the tray is
            // exactly when a host crash most needs reporting.
            // Before the sweep and the refresh: both READ shared_views,
            // so a block that appeared since the last tick has to be
            // attached first or it is missed for another 750 ms.
            DevAttachMissingViews(st);
            DevSweepStaleClaims(st);
            QueryPerformanceCounter(&t1);
            DevListRefreshDynamic(st);
            QueryPerformanceCounter(&t2);
            HubStatusTick(st);
            QueryPerformanceCounter(&t3);
            RecUiRefresh(st);
            // (No bridge agents here: they run in the hub service, which
            // follows the bridge slots on its own tick - adding or deleting
            // a bridge in the panel still starts or stops its audio with no
            // further wiring, because the slot is what the service reads.)
            // A rate clash appears and clears with no registry change at
            // all - a DAW re-opening its virtual at another rate moves
            // only shared state. So it is re-evaluated on the tick, which
            // is what lets a held route resume by itself.
            if (MatrixSyncSuspended(&st->m, -1, -1) && st->hwnd_matrix) {
                InvalidateRect(st->hwnd_matrix, NULL, FALSE);
            }
            if (g_tick_prof) {
                LARGE_INTEGER t4;
                wchar_t m[160];
                QueryPerformanceCounter(&t4);
                _snwprintf_s(m, _countof(m), _TRUNCATE,
                    L"[emusbk_panel] tick total=%.0fus  pre=%.0f devlist=%.0f status=%.0f post=%.0f\n",
                    TickUs(t0, t4), TickUs(t0, t1), TickUs(t1, t2), TickUs(t2, t3), TickUs(t3, t4));
                OutputDebugStringW(m);
            }
        } else if (wp == PANEL_HOTPLUG_TIMER_ID && st) {
            // Debounce timer fired — coalesces a burst of WM_DEVICECHANGE
            // events into a single re-enumeration pass.
            KillTimer(hDlg, PANEL_HOTPLUG_TIMER_ID);
            PanelDevicesEnumerate(st);
            DevListPopulate(st);
            // A box that just arrived and has no ASIO entry yet.
            PostMessageW(hDlg, WMAPP_ASIO_OFFER, 0, 0);
            // Device set changed ⇒ matrix row/column INDICES shifted, so
            // the cached routing array no longer lines up with the grid.
            // Reload it from the registry or the matrix shows checkmarks
            // on the wrong cells — and a click then writes decisions
            // based on that stale picture.
            RoutingLoadAll(&st->m);
            // Selection state may now point at a stale row index; clear
            // it so Delete-virtual doesn't touch the wrong row.
            st->matrix_selected_row = -1;
            st->matrix_sel_anchor   = -1;
            memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
            st->matrix_sel_net[0]   = L'\0';
            if (st->hwnd_matrix) {
                MatrixUpdateScrollbars(st->hwnd_matrix);
                InvalidateRect(st->hwnd_matrix, NULL, FALSE);
            }
            MatrixEndpointButtonsSync(st);   // nothing selected: both disabled
        }
        return TRUE;

    case WMAPP_ROUTING_DIRTY:
        // The routing tree changed outside this dialog — re-read it so
        // the grid always shows what is actually persisted.
        if (st) {
            RoutingLoadAll(&st->m);
            MatrixSyncSuspended(&st->m, -1, -1);
            if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, FALSE);
        }
        return TRUE;

    case WM_DEVICECHANGE:
        // Hotplug — schedule (or restart) the debounce timer. The actual
        // re-enumeration happens in WM_TIMER's PANEL_HOTPLUG_TIMER_ID
        // branch above, after the burst of arrival/removal messages
        // has settled.
        if (st && (wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE)) {
            DEV_BROADCAST_HDR* hdr = (DEV_BROADCAST_HDR*)lp;
            if (hdr && hdr->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE) {
                DEV_BROADCAST_DEVICEINTERFACE_W* di =
                    (DEV_BROADCAST_DEVICEINTERFACE_W*)lp;
                // Filter to E-mu (VID 0x041E) so unrelated USB events
                // don't cause flicker. dbcc_name is the device-interface
                // path, e.g. "\\?\USB#VID_041E&PID_3F19&MI_00#...".
                if (di->dbcc_name[0] &&
                    wcsstr(di->dbcc_name, L"VID_041E") != NULL) {
                    SetTimer(hDlg, PANEL_HOTPLUG_TIMER_ID,
                             PANEL_HOTPLUG_DEBOUNCE_MS, NULL);
                }
            }
        }
        return TRUE;

    case WM_DPICHANGED:
        // THE ONE THAT MATTERS. The dialog is created at one DPI and
        // re-laid out at the monitor's, which throws away both the
        // height and the position the fit had just set - measured, the
        // fit was running against a 28 px button and the final layout
        // has 22. Anything that adjusts a control by hand has to be
        // redone here, after the rescale, or it is simply undone.
        PostMessageW(hDlg, WMAPP_PRESET_FIT, 0, 0);
        if (st) {
            // Resize the window to the rect Windows recommends — preserves
            // the user's apparent on-screen size when the monitor DPI
            // changes (drag between monitors, scale-factor change in
            // Settings, etc.). Then re-flow the tab pages and re-scale
            // the listview columns.
            RECT* rc = (RECT*)lp;
            if (rc) {
                SetWindowPos(hDlg, NULL,
                             rc->left, rc->top,
                             rc->right - rc->left, rc->bottom - rc->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            LayoutPagesIntoTabContent(st);
            if (st->hwnd_devlist) {
                DevListSetColumnWidths(st->hwnd_devlist);
            }
        }
        return TRUE;

    case WM_CTLCOLOREDIT:
        // The placeholder is greyed, a real name is not. "none" is not
        // a preset called none - it is the box saying it has nothing,
        // and printing it in the same ink as a name invites reading it
        // as one. Only the word is paled; the moment you type over it
        // the text is ordinary again, because g_preset_none is cleared
        // by whatever put a real name there.
        if (GetDlgCtrlID((HWND)lp) == IDC_PRESET &&
            PresetBoxPlaceholder(hDlg)) {
            SetTextColor((HDC)wp, RGB(0x9C, 0x9C, 0x9C));
            SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
            return (INT_PTR)GetSysColorBrush(COLOR_WINDOW);
        }
        return FALSE;

    case WMAPP_PRESET_FIT:
        PresetShrinkCombo(hDlg);
        return TRUE;

    case WM_SHOWWINDOW:
        // Again on every show, and again after a DPI change - see
        // below. Re-running is free once it agrees.
        if (wp) PostMessageW(hDlg, WMAPP_PRESET_FIT, 0, 0);
        break;

    case WM_NOTIFY: {
        if (PresetGlyphDraw(hDlg, lp)) return TRUE;
        // WM_NOTIFY here only catches notifications from the tab control
        // (a direct child of the main dialog). Listview NM_DBLCLK and
        // Refresh-button BN_CLICKED are children of the page dialogs and
        // are handled in PageDevicesProc — see comment there.
        if (!st) return FALSE;
        NMHDR* nh = (NMHDR*)lp;
        if (nh->hwndFrom == st->hwnd_tab && nh->code == TCN_SELCHANGE) {
            ShowSelectedTab(st);
            // The Status pane is only composed while visible, so fill it
            // now rather than leaving it blank until the next 750 ms
            // tick — switching to a tab and seeing nothing reads as
            // broken, not as pending.
            HubStatusTick(st);
            return TRUE;
        }
        return FALSE;
    }

    case WMAPP_ASIO_OFFER:
        if (st) OfferAsioRegistration(st);
        return TRUE;

    case WM_COPYDATA: {
        // "Open this box's page" (emusbk_panel_request.h). Only queued here:
        // the sender waits in SendMessage until this returns, so the page
        // opens from the message loop instead (WMAPP_OPEN_REQUEST).
        EmusbkPanelOpenRequest rq;
        if (!st || !EmusbkPanelRequestRead((const COPYDATASTRUCT*)lp, &rq)) {
            SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, FALSE);
            return TRUE;
        }
        st->open_rq = rq;
        st->open_rq_pending = 1;
        PostMessageW(hDlg, WMAPP_OPEN_REQUEST, 0, 0);
        SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, TRUE);
        return TRUE;
    }

    case WMAPP_OPEN_REQUEST:
        if (st) DevOpenRequested(st);
        return TRUE;

    case WMAPP_TRAYICON:
        // Classic (v3) tray callback: lParam carries the mouse message.
        if (!st) return FALSE;
        switch (LOWORD(lp)) {
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        // A click on a balloon - the "new E-mu device" one is the one that
        // asks to be acted on - opens the window, and that brings up the
        // question it announced.
        case NIN_BALLOONUSERCLICK:
            PanelShowFromTray(hDlg);
            return TRUE;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
            TrayShowMenu(hDlg);
            return TRUE;
        }
        return FALSE;

    case WM_CONTEXTMENU: {
        // Right-click on the preset combo (or its edit child) opens the
        // folder in Explorer. There is no Export / Import because a
        // preset already IS a file - copying one in or out belongs to
        // the file manager, not to two more buttons.
        HWND hit = (HWND)wp;
        HWND cb  = GetDlgItem(hDlg, IDC_PRESET);
        if (cb && (hit == cb || GetParent(hit) == cb)) {
            wchar_t dir[MAX_PATH];
            if (PresetFolder(dir, _countof(dir))) {
                ShellExecuteW(hDlg, L"open", dir, NULL, NULL, SW_SHOWNORMAL);
            }
            return TRUE;
        }
        return FALSE;
    }
    case WM_COMMAND:
        if (!st) return FALSE;
        // "No presets" CANNOT BE PICKED. It is a sentence, not an
        // entry, so whatever the list does while the folder is empty
        // the box goes back to inviting.
        //
        // Undone rather than prevented: a combo has no disabled item
        // without owner-drawing the whole list, which is a great deal
        // of machinery to grey one line of prose whose job is to say
        // "nothing here".
        //
        // BOTH notifications, and that is the point. Picking with the
        // mouse sends CBN_CLOSEUP and THEN CBN_SELCHANGE, so undoing it
        // on close alone runs first and the combo copies the item into
        // the box immediately afterwards - which looked exactly like
        // the fix not working.
        if (LOWORD(wp) == IDC_PRESET && g_preset_none &&
            (HIWORD(wp) == CBN_CLOSEUP || HIWORD(wp) == CBN_SELCHANGE)) {
            SendDlgItemMessageW(hDlg, IDC_PRESET, CB_SETCURSEL,
                                (WPARAM)-1, 0);
            SetDlgItemTextW(hDlg, IDC_PRESET, PRESET_SELECT_TEXT);
            return TRUE;
        }

        // Cleared by hand and left that way: the invitation comes
        // back. On KILLFOCUS rather than on every keystroke, because
        // emptying the box is the first half of typing a NEW name -
        // putting "Select..." back the instant the last character went
        // would mean deleting it again before you could type.
        if (LOWORD(wp) == IDC_PRESET && HIWORD(wp) == CBN_KILLFOCUS) {
            wchar_t nm[128];
            GetDlgItemTextW(hDlg, IDC_PRESET, nm, _countof(nm));
            if (!nm[0]) {
                SetDlgItemTextW(hDlg, IDC_PRESET, PRESET_SELECT_TEXT);
            }
            return TRUE;
        }

        // ---- presets (tab strip) ------------------------------------
        if (LOWORD(wp) == IDC_PRESET_LOAD) {
            // By the combo's TEXT, so typing a name and pressing load
            // works as well as picking one. Same path the selection
            // takes; there is one loader, not two.
            wchar_t nm[128];
            GetDlgItemTextW(hDlg, IDC_PRESET, nm, _countof(nm));
            if (PresetBoxPlaceholder(hDlg)) {
                MessageBeep(MB_ICONASTERISK);
                return TRUE;
            }
            if (PresetLoad(st, nm, hDlg)) {
                // The loaded name stays put: it is the answer to
                // "which preset is this?", and clearing it would make
                // a loaded setup indistinguishable from an unmade
                // choice.
                PresetFillCombo(hDlg, nm);
                if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, TRUE);
            } else {
                MessageBoxW(hDlg, L"No preset of that name.", L"Preset",
                            MB_OK | MB_ICONWARNING);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_PRESET_SAVE) {
            // Straight from the box, which is typable again. A name
            // that is not already in the list is a new preset - which
            // is all "Save as" ever meant, and why there is no second
            // button for it.
            wchar_t nm[PRESET_NAME_CCH];
            GetDlgItemTextW(hDlg, IDC_PRESET, nm, _countof(nm));
            // A placeholder is not a name. Typing over one is the
            // intended gesture, so only the untouched words are
            // refused.
            if (PresetBoxPlaceholder(hDlg)) {
                SetFocus(GetDlgItem(hDlg, IDC_PRESET));
                MessageBeep(MB_ICONASTERISK);
                return TRUE;
            }
            if (PresetSave(st, nm)) PresetFillCombo(hDlg, nm);
            else MessageBoxW(hDlg, L"Could not write the preset file.",
                             L"Preset", MB_OK | MB_ICONWARNING);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_PRESET_DEL) {
            wchar_t nm[128], path[MAX_PATH];
            GetDlgItemTextW(hDlg, IDC_PRESET, nm, _countof(nm));
            if (PresetBoxPlaceholder(hDlg)) {
                MessageBeep(MB_ICONASTERISK);
                return TRUE;
            }
            if (!nm[0] || !PresetPathFor(nm, path, _countof(path))) return TRUE;
            if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
                MessageBeep(MB_ICONASTERISK);   // nothing of that name
                return TRUE;
            }
            // CONFIRMED, unlike the other glyph buttons on this page.
            // Deleting a file has no undo, and the button sits one
            // click away from the one that writes it.
            wchar_t q[256];
            swprintf(q, _countof(q), L"Delete the preset \"%s\"?", nm);
            if (MessageBoxW(hDlg, q, L"Preset",
                            MB_YESNO | MB_ICONQUESTION) != IDYES) return TRUE;
            // Whatever falls into the deleted one's PLACE is selected,
            // rather than clearing the box. Deleting the third of five
            // then leaves you on the new third - which is where you
            // were looking - instead of on nothing, and a second delete
            // needs no re-picking. Falling off the end lands on the new
            // last entry.
            HWND cb = GetDlgItem(hDlg, IDC_PRESET);
            const LRESULT was = cb ? SendMessageW(cb, CB_GETCURSEL, 0, 0)
                                   : CB_ERR;
            DeleteFileW(path);
            PresetFillCombo(hDlg, NULL);
            if (cb && !g_preset_none) {
                const LRESULT n = SendMessageW(cb, CB_GETCOUNT, 0, 0);
                LRESULT pick = (was == CB_ERR || was >= n) ? n - 1 : was;
                if (pick < 0) pick = 0;
                SendMessageW(cb, CB_SETCURSEL, (WPARAM)pick, 0);
            }
            return TRUE;
        }
        // LOADING is picking an entry. Acted on at CBN_CLOSEUP, never on
        // CBN_SELCHANGE: that fires as the highlight moves through an
        // open list, and applying a whole setup for every item the
        // cursor passes over would be spectacular.
        // SELECTING DOES NOT LOAD. Picking a name puts it in the box;
        // the load button applies it. Two steps, on purpose.
        //
        // Loading on CBN_CLOSEUP was tried and is wrong three ways at
        // once: it fires when the selection did NOT change, it fires
        // when the list is cancelled with Esc, and it means browsing a
        // list of four applies four whole routing-and-mixer setups to
        // live audio on the way past. A committed selection is the
        // right signal for a SETTING; a preset is not a setting, it is
        // a whole state, and applying one deserves a deliberate press.
        //
        // It is also what stops the load button being redundant.
        // (Rename and Delete endpoint are handled by the Router page, which
        // owns those buttons - PageRoutingProc, emusbk_panel_matrix.c.)
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            // Esc / Enter: hide to the tray, same as the close button —
            // the panel is a resident tray app, so "close" never quits.
            // Real exit lives in the tray menu.
            ShowWindow(hDlg, SW_HIDE);
            return TRUE;
        }
        if (LOWORD(wp) == IDM_TRAY_OPEN) {
            PanelShowFromTray(hDlg);
            return TRUE;
        }
        if (LOWORD(wp) == IDM_TRAY_AUTOSTART) {
            AutostartSet(!AutostartGet());
            return TRUE;
        }
        if (LOWORD(wp) == IDM_TRAY_HELP) {
            // From the top: the tray menu is reachable with the window
            // hidden, where "the tab you are on" is not a thing the user
            // is looking at. F1 stays the context-sensitive route.
            OpenHelp(hDlg, NULL);
            return TRUE;
        }
        if (LOWORD(wp) == IDM_TRAY_EXIT) {
            // NOT WHILE A FIRMWARE UPDATE RUNS: it runs in this process
            // (emusbk_fwflash.cpp), and ending the process would cut the
            // writing - a half-written box. Said in the tray, as every
            // refusal is; Exit works again the moment the update is over.
            if (EmusbkFwUpdateRunning()) {
                TrayNotify(st, L"Firmware update in progress",
                           L"The panel cannot exit while a box's firmware is being "
                           L"updated. Exit again when the update has finished.");
                return TRUE;
            }
            DestroyWindow(hDlg);
            return TRUE;
        }
        return FALSE;

    case WM_QUERYENDSESSION:
        // A logoff or shutdown asks first: while an update runs, say no and
        // name the reason Windows shows on its "apps are preventing" screen.
        // The user can still force it; then nothing here can stop it.
        if (EmusbkFwUpdateRunning()) {
            ShutdownBlockReasonCreate(hDlg, L"A firmware update is being written to an "
                                            L"E-MU box. Wait until it has finished.");
            SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, FALSE);
            return TRUE;
        }
        ShutdownBlockReasonDestroy(hDlg);
        return FALSE;

    case WM_CLOSE:
        // X button = hide to tray.
        ShowWindow(hDlg, SW_HIDE);
        return TRUE;

    case WM_DESTROY:
        // A latency measurement runs in this process (emusbk_latcal.cpp):
        // cancelled, and given a few seconds to stop its stream and let the
        // box go. Past that it ends with the process, never killed first.
        (void)EmusbkLatCalShutdown(5000);
        if (st) {
            TrayRemove(st);
            // (The bridges are not stopped here: their agents run in the
            // hub service and outlive the panel, like the rest of the audio.)
            if (st->route_watch_stop) SetEvent(st->route_watch_stop);
            if (st->route_watch_thread) {
                // The watcher holds `st`, which lives on wWinMain's stack
                // and dies moments after this returns. It polls the stop
                // event every 150 ms, so a healthy thread is long gone —
                // but if it isn't, we must NOT close the event it is
                // waiting on. Leave the handles alive (leaked) instead;
                // the process is exiting anyway.
                if (WaitForSingleObject(st->route_watch_thread, 5000)
                        == WAIT_OBJECT_0) {
                    CloseHandle(st->route_watch_thread);
                    st->route_watch_thread = NULL;
                    if (st->route_watch_stop) {
                        CloseHandle(st->route_watch_stop);
                        st->route_watch_stop = NULL;
                    }
                }
            } else if (st->route_watch_stop) {
                CloseHandle(st->route_watch_stop);
                st->route_watch_stop = NULL;
            }
            if (st->refresh_timer) {
                KillTimer(hDlg, PANEL_REFRESH_TIMER_ID);
                st->refresh_timer = 0;
            }
            // Debounce timer is one-shot but may be in-flight; cleanup
            // is harmless if it's not actually running.
            KillTimer(hDlg, PANEL_HOTPLUG_TIMER_ID);
            if (st->hdev_notify) {
                UnregisterDeviceNotification(st->hdev_notify);
                st->hdev_notify = NULL;
            }
            for (int i = 0; i < st->m.n_devs; i++) {
                if (st->shared_views[i]) {
                    UnmapViewOfFile(st->shared_views[i]);
                    st->shared_views[i] = NULL;
                }
                if (st->shared_mappings[i]) {
                    CloseHandle(st->shared_mappings[i]);
                    st->shared_mappings[i] = NULL;
                }
            }
            // No hub to stop: it runs in the service (emusbk_hubd.exe),
            // which keeps running when the panel exits.
        }
        PostQuitMessage(0);
        return TRUE;
    }
    return FALSE;
}

// =====================================================================
// Entry point.
// =====================================================================
// The copy a relaunch starts carries this, and never relaunches again.
static const wchar_t kRelaunchedArg[] = L"--relaunched";

static int PanelProcessElevated(void) {
    HANDLE tok = NULL;
    TOKEN_ELEVATION e;
    DWORD got = 0;
    int elevated = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &got)) {
            elevated = e.TokenIsElevated != 0;
        }
        CloseHandle(tok);
    }
    return elevated;
}

// AN ELEVATED DAW STARTS AN ELEVATED PANEL: a process inherits its parent's
// token, and the driver starts the panel from inside the DAW. An elevated
// panel then refuses nothing a DAW at the user's level sends it (it lets
// WM_COPYDATA through UIPI), but it is the wrong program to leave running:
// its "Refresh ASIO registrations" asks no confirmation, and anything it
// starts is elevated too. So it asks the desktop shell to start a copy with
// the same request - at the shell's level - and exits. 1 = the shell took it.
static int PanelRelaunchAtUserLevel(const EmusbkPanelOpenRequest* rq) {
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    const wchar_t* sw = EmusbkPanelRequestSwitch(rq->kind);
    wchar_t args[400];
    if (_snwprintf_s(args, _countof(args), _TRUNCATE, L"--tray %s \"%s\" %s %lu %s",
                     sw, rq->id, EMUSBK_PANEL_ARG_ASKED_BY_W, rq->requester_pid,
                     kRelaunchedArg) < 0) {
        return 0;
    }
    // The DAW let THIS process take the foreground (EmusbkPanelRequestSend's
    // AllowSetForegroundWindow, or the process it started); pass that on to
    // the copy, or its page would only flash in the taskbar.
    AllowSetForegroundWindow(ASFW_ANY);
    const HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    const HRESULT hr = PanelShellLaunch(exe, args, SW_SHOWNORMAL);
    if (SUCCEEDED(co)) CoUninitialize();
    return SUCCEEDED(hr) ? 1 : 0;
}

_Use_decl_annotations_
int APIENTRY wWinMain(HINSTANCE hInst, HINSTANCE hPrev,
                      LPWSTR cmdLine, int show) {
    (void)hPrev; (void)show;

    // Single instance: launching a second panel just surfaces the
    // first (which may be hiding in the tray). The mutex lives for the
    // whole process lifetime; Windows destroys it with the process, so
    // a crash can't wedge future launches.
    g_show_msg = RegisterWindowMessageW(kShowMsgName);

    // "Open this page" on the command line (emusbk_panel_request.h): from a
    // DAW's driver that found no panel running, or typed by hand.
    EmusbkPanelOpenRequest open_rq;
    memset(&open_rq, 0, sizeof(open_rq));
    int has_open_rq = 0;
    int relaunched  = 0;
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        unsigned long kind = 0, asked_by = 0;
        const wchar_t* id = NULL;
        for (int i = 1; argv && i < argc; i++) {
            if (_wcsicmp(argv[i], kRelaunchedArg) == 0) { relaunched = 1; continue; }
            if (i + 1 >= argc) break;               // the rest take a value
            if (_wcsicmp(argv[i], EMUSBK_PANEL_ARG_OPEN_BOX_W) == 0) {
                kind = EMUSBK_PANEL_OPEN_BOX; id = argv[++i];
            } else if (_wcsicmp(argv[i], EMUSBK_PANEL_ARG_OPEN_AGG_W) == 0) {
                kind = EMUSBK_PANEL_OPEN_AGG; id = argv[++i];
            } else if (_wcsicmp(argv[i], EMUSBK_PANEL_ARG_OPEN_ROUTER_W) == 0) {
                kind = EMUSBK_PANEL_OPEN_ROUTER; id = argv[++i];
            } else if (_wcsicmp(argv[i], EMUSBK_PANEL_ARG_OPEN_ENDPOINT_W) == 0) {
                kind = EMUSBK_PANEL_OPEN_ENDPOINT; id = argv[++i];
            } else if (_wcsicmp(argv[i], EMUSBK_PANEL_ARG_ASKED_BY_W) == 0) {
                asked_by = wcstoul(argv[++i], NULL, 10);
            }
        }
        if (kind) has_open_rq = EmusbkPanelRequestMake(&open_rq, kind, id, asked_by);
        if (argv) LocalFree(argv);
    }

    // STARTED ELEVATED BY AN ELEVATED DAW: run at the user's level instead.
    // Before the single-instance mutex, so the copy started by the shell can
    // take it. Only a panel a driver started (--asked-by), only once
    // (--relaunched: where the shell itself is elevated, as with UAC off, the
    // copy would come back elevated), and only if the shell takes it -
    // otherwise this one carries on, elevated, as before.
    if (has_open_rq && open_rq.requester_pid != 0 && !relaunched &&
        PanelProcessElevated() && PanelRelaunchAtUserLevel(&open_rq)) {
        return 0;
    }

    HANDLE singleton = CreateMutexW(NULL, FALSE, kSingletonName);
    if (singleton && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND prev = FindWindowW(L"#32770", kMainCaption);
        if (has_open_rq) {
            // The request goes to the running panel. It may be starting up
            // itself - a DAW's button pressed twice in a row starts two -
            // with its mutex taken and no window yet, so it is looked for
            // for a few seconds before the request is given up.
            for (int t = 0; !prev && t < 50; t++) {
                Sleep(100);
                prev = FindWindowW(L"#32770", kMainCaption);
            }
            if (prev) (void)EmusbkPanelRequestSend(prev, &open_rq, 3000);
            CloseHandle(singleton);
            return 0;
        }
        if (prev) {
            // Grant the resident instance the right to take the foreground,
            // then ask it to show itself. It does the work, so this succeeds
            // across integrity levels and past the foreground lock.
            DWORD pid = 0;
            GetWindowThreadProcessId(prev, &pid);
            if (pid) AllowSetForegroundWindow(pid);
            PostMessageW(prev, g_show_msg, 0, 0);
        }
        CloseHandle(singleton);
        return 0;
    }

    // Before anything that starts a thread or asks for a timer. The panel
    // hosts no hub and no bridge agent since the suite's split by job, but
    // the latency measurement streams in this process (an ASIO host of the
    // box's own entry, emusbk_latcal.cpp), so it still opts out of power
    // throttling. See emusbk_process_qos.c.
    EmuOptOutOfPowerThrottling();

    // COM, for the UI thread: the bridge session probe (CoCreateInstance
    // on IMMDeviceEnumerator, from the Devices and Status ticks) needs an
    // apartment, and nothing else in this process ever set one up, so
    // every probe failed with CO_E_NOTINITIALIZED and the session column
    // was silently dead (audit P5, measured 2026-09-08 with dbgcap).
    // Apartment-threaded, as a dialog thread must be.
    const HRESULT com_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    PanelState st;
    memset(&st, 0, sizeof(st));
    st.matrix_drag_target = -1;
    // The registry writers below the UI layer have no `st` to hand and
    // no business taking one - a nudge is a side effect of the write,
    // not a parameter of it.
    g_panel_st = &st;
    // --tray (written by the autostart Run entry, usable manually too):
    // come up hidden with just the tray icon.
    st.start_hidden = cmdLine && wcsstr(cmdLine, L"--tray") != NULL;
    // Started to open one page: the page is what the user asked for, so the
    // panel itself stays in the tray.
    if (has_open_rq) {
        st.start_hidden    = 1;
        st.open_rq         = open_rq;
        st.open_rq_pending = 1;
    }

    // Modeless main dialog + explicit message loop: the panel is a
    // tray-resident app now, so WE own visibility (a modal DialogBox
    // always shows itself). The template has no WS_VISIBLE, so the
    // window stays hidden until shown here.
    HWND dlg = CreateDialogParamW(hInst, MAKEINTRESOURCEW(IDD_PANEL_MAIN),
                                  NULL, MainDlgProc, (LPARAM)&st);
    if (!dlg) {
        if (singleton) CloseHandle(singleton);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return 1;
    }
    if (!st.start_hidden) ShowWindow(dlg, SW_SHOW);
    if (st.open_rq_pending) PostMessageW(dlg, WMAPP_OPEN_REQUEST, 0, 0);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        // A CLICK ANYWHERE ELSE LETS THE PRESET BOX GO.
        //
        // It is an edit control, so it keeps the caret until something
        // takes focus away - and most of this panel cannot: statics,
        // the tab strip, the matrix and the page backgrounds are not
        // focusable, so clicking them leaves a name sitting there
        // half-typed and looking live.
        //
        // Done in the PUMP for the same reason the wheel is: focus is a
        // window-wide question, and the alternative is the same handler
        // pasted into the main dialog and all five pages.
        if (msg.message == WM_LBUTTONDOWN && IsWindow(dlg)) {
            HWND cb = GetDlgItem(dlg, IDC_PRESET);
            HWND f  = GetFocus();
            if (cb && f && (f == cb || GetParent(f) == cb) &&
                msg.hwnd != cb && GetParent(msg.hwnd) != cb) {
                // To the tab control, which is where the row lives and
                // is the one thing next to it that takes focus.
                HWND tab = GetDlgItem(dlg, IDC_TAB);
                SetFocus(tab ? tab : dlg);
            }
        }

        // Retarget the wheel to the window UNDER THE CURSOR.
        //
        // Windows delivers WM_MOUSEWHEEL to the focused window, not the
        // hovered one, which breaks scrolling in two directions at once
        // here: the mixer strips view never takes focus, so hovering it
        // and scrolling would do nothing; and the bus-rate combo does
        // take focus and would happily consume a scroll aimed somewhere
        // else, changing the sample rate by accident.
        //
        // Doing it in the pump rather than per-dialog means it holds
        // however focus happens to be arranged across the tab pages.
        if (msg.message == WM_MOUSEWHEEL) {
            POINT pt = { (int)(short)LOWORD(msg.lParam),
                         (int)(short)HIWORD(msg.lParam) };
            HWND under = WindowFromPoint(pt);
            if (under && IsWindow(under)) {
                DWORD self = GetCurrentThreadId();
                if (GetWindowThreadProcessId(under, NULL) == self) {
                    msg.hwnd = under;
                }
            }
        }
        // Master mute / dim from the keyboard, while the Mixer tab is on
        // screen. Handled here rather than in the strips view because
        // that window never takes focus — the same reason the wheel is
        // retargeted above.
        //
        // Modifier-free only: Ctrl+M / Alt+D belong to whatever else may
        // want them, and swallowing those would be taking keys we were
        // not given.
        if (msg.message == WM_KEYDOWN &&
            (msg.wParam == 'M' || msg.wParam == 'D') &&
            !(GetKeyState(VK_CONTROL) & 0x8000) &&
            !(GetKeyState(VK_MENU)    & 0x8000)) {
            if (MixerHotkey((int)msg.wParam)) continue;   // key consumed
        }
        // F1 opens the manual at the topic for the tab on screen.
        // Caught HERE rather than in a dialog proc because a key message
        // goes to the focused control, and on these pages that is a combo
        // or a list which would swallow it - the same reason the mixer
        // hotkeys above are handled at this level.
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_F1) {
            OpenHelp(dlg, HelpAnchorForTab(
                st.hwnd_tab ? TabCtrl_GetCurSel(st.hwnd_tab) : -1));
            continue;
        }
        if (!IsWindow(dlg) || !IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (singleton) CloseHandle(singleton);
    if (SUCCEEDED(com_hr)) CoUninitialize();
    return 0;
}

// The display-only Simplified Chinese layer is compiled into this one
// translation unit; every panel unit sees its Win32 wrapper declarations
// through the /FIemusbk_l10n.h build flag.
#include "emusbk_l10n_impl.c"
