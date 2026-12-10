// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// dbus.h - the daemon's D-Bus surface: org.emusbk.Hub1 on the session bus.
//
// What the panel reaches the hub through on Windows (the EmuHubApi
// table over the hub service's status block and command pipe) the Qt app
// reaches here over D-Bus:
// the hub's status, the recorder, a nudge, and what Linux adds - the
// boxes the daemon runs with their settings, and "restart this box
// with its new settings". Introspectable; `busctl --user` drives it
// from a shell.
//
//   busctl --user call org.emusbk.Hub1 /org/emusbk/Hub1 org.emusbk.Hub1 GetStatus
//   busctl --user call org.emusbk.Hub1 /org/emusbk/Hub1 org.emusbk.Hub1 RestartBox s hw_35b4b3a4

#ifndef EMUSBK_HUBD_DBUS_H
#define EMUSBK_HUBD_DBUS_H

#include <pipewire/pipewire.h>

#ifdef __cplusplus
extern "C" {
#endif

// One box as the daemon runs it (ListBoxes).
typedef struct HubdBoxInfo {
    char key[16];           // the routing key, hw_<8hex>
    char name[32];          // "0204 USB"
    char port[32];          // "3-5"
    char instance[128];     // "usb:3-5:041e:3f19"
    char firmware[32];      // "8.04 (19.11.07)", empty when unread
    int  rate_hz;
    int  quantum;
    int  out_channels;
    int  in_channels;
    int  urbs;
    int  prefer_1ms;
    int  out_yielded;       // playback is with the hub / a virtual
    int  in_yielded;
    int  settings_stale;    // engine settings changed since the open
} HubdBoxInfo;

// What the daemon provides to the bus.
typedef struct HubdDbusHost {
    int (*list_boxes)(HubdBoxInfo* out, int cap);     // count
    int (*restart_box)(const char* key);               // 0 ok, -1 no such box, -2 deferred
    int (*restart_all)(void);                          // boxes restarted
} HubdDbusHost;

int  HubdDbusStart(struct pw_loop* loop, const HubdDbusHost* host, const char* version);
void HubdDbusStop(void);
void HubdDbusEmitBoxesChanged(void);

#ifdef __cplusplus
}
#endif

#endif
