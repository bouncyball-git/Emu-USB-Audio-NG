// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_registry.c — the hub nudge and the routing-settings watcher.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

// Per-device settings keys and the routing matrix's persistence moved
// to model/emusbk_model.c (EnsureDeviceKey, RoutingLoadAll, RoutingSaveCell
// and friends): they are what a control app on any OS needs, and the
// settings store underneath is emusbk_settings.h.

// The panel's single global state. The hub does NOT live in this process
// (the panel never hosts it), so a nudge (st->m.hub_api.nudge) is an IPC:
// HubClientBind fills it with ClientNudge, which sets the service's named
// wake event - emusbk_panel_hubclient.c. A write to the settings store is
// what makes it worth sending: the supervisor would otherwise re-read on
// its own tick, up to half a second later.
PanelState* g_panel_st;

// Watch HKCU\Software\emusbk\Routing (whole subtree) and post
// WMAPP_ROUTING_DIRTY on every change. Keeps the matrix honest when
// something outside this dialog edits the routing — another panel
// instance, install/uninstall scripts, or a device swap that makes the
// hub rewrite nothing but changes which keys are meaningful.
DWORD WINAPI RoutingWatchProc(LPVOID arg) {
    PanelState* st = (PanelState*)arg;
    HKEY h = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, EMUSBK_REG_ROUTING_W, 0,
                        NULL, REG_OPTION_NON_VOLATILE, KEY_NOTIFY, NULL,
                        &h, NULL) != ERROR_SUCCESS) {
        return 0;
    }
    HANDLE evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!evt) { RegCloseKey(h); return 0; }

    for (;;) {
        ResetEvent(evt);
        if (RegNotifyChangeKeyValue(h, TRUE,
                                    REG_NOTIFY_CHANGE_NAME |
                                    REG_NOTIFY_CHANGE_LAST_SET,
                                    evt, TRUE) != ERROR_SUCCESS) break;
        HANDLE waits[2] = { st->route_watch_stop, evt };
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (wr == WAIT_OBJECT_0) break;              // panel exiting
        if (wr != WAIT_OBJECT_0 + 1) break;          // error — stop watching
        // Coalesce bursts (a single matrix click writes several values).
        if (WaitForSingleObject(st->route_watch_stop, 150) == WAIT_OBJECT_0) break;
        if (st->hwnd_main) PostMessageW(st->hwnd_main, WMAPP_ROUTING_DIRTY, 0, 0);
    }
    CloseHandle(evt);
    RegCloseKey(h);
    return 0;
}
