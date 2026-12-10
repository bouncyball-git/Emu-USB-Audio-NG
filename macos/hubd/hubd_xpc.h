// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubd_xpc.h - emusbk-hubd's Mach service, com.emusbk.hubd: how the HAL
// plug-in (and the control app, later) reaches the daemon.
//
// docs/macos-plan.md, step 3b. The plug-in runs inside Core Audio's driver
// helper: sandboxed, and as the _coreaudiod user. It cannot open hubd's
// regions by name (they are the user's, 0600), and its one door out of the
// sandbox is a Mach service named in its Info.plist
// (AudioServerPlugIn_MachServices). So each region travels as a FILE
// DESCRIPTOR over this service: the plug-in maps what it was handed and
// never opens anything by name.
//
// Messages are XPC dictionaries, "op" naming the request:
//
//   hello     -> abi, pid, boxes: [ { hash, created, name, uid } ]
//   map       hash -> fd, size, created   (or "error")
//   set_rate  hash, rate -> status (0 = the box restarts at it; else why not)
//             What a Core Audio client setting the device's nominal rate
//             becomes: the rate is the BOX's setting (SampleRate in its
//             device key), so it is stored, as the panel would store it, and
//             the box restarts; the plug-in republishes the device then.
//   start     hash -> status, once the box's timeline has settled (or 3 s)
//             The plug-in's StartIO on a box whose engines hubd stopped
//             because no client used it (IdleStopSeconds): 0 = running and
//             settled, else it did not start.
//
// and hubd sends every connected peer { event: "changed" } when a box
// comes or goes, so a client never polls for the list.
//
// THE CONTROL APP's operations (step 4: the EmuHubApi table, the Linux
// daemon's org.emusbk.Hub1 surface) - for the user hubd runs as ONLY;
// Core Audio's helper is refused them ("error": "not allowed"):
//
//   version     -> version (string)
//   hub_status  -> status (data: EmusbkHubStatus, the daemon's sizeof - a
//                  reader takes the prefix it knows, the struct_size
//                  contract the Windows panel and DLL already keep)
//   rec_status  -> status (data: EmusbkHubRecStatus, likewise)
//   nudge, load_prof {on}, rec_unarm, rec_pause {paused}, rec_stop -> {}
//   rec_arm {path (UTF-8), fmt} / rec_start -> status (int)
//   list_boxes  -> boxes: [ HubdBoxInfo as a dictionary, keys as below ]
//   dump_desc {key, probe} -> text: the box's USB descriptors as the Windows
//                  panel's report ("Dump descriptor"; probe: "+ probe..."),
//                  or error "no such box" / "the box did not answer"
//   fw_start {key, image} -> status (HUBD_FW_START_*); fw_status -> phase,
//                  hash, done, total, intact, version_after, message
//   restart_box {key} -> status (0 done, -1 no such box, -2 deferred: a
//                  direction is with the hub);  restart_all -> status (count)
//
// An operation hubd does not know is answered { error: "unknown op" }, so
// a newer app against an older daemon learns it instead of waiting. These
// are additive: HUBD_XPC_ABI (what the plug-in checks) is unchanged.
//
// launchd must register the service (MachServices in the daemon's plist:
// macos/hubd/com.emusbk.hubd.plist). Run from a terminal without it, hubd
// says so and carries on: the directory segment still serves clients that
// can open it by name (hal_host, hal_sim).

#ifndef EMUSBK_HUBD_XPC_H
#define EMUSBK_HUBD_XPC_H

#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HUBD_XPC_SERVICE  "com.emusbk.hubd"
#define HUBD_XPC_ABI      1u

// One box as the daemon runs it (list_boxes; linux/hubd/dbus.h's HubdBoxInfo
// and the same keys, plus what the Mac adds).
typedef struct HubdBoxInfo {
    char key[16];           // "key": the routing key, hw_<8hex>
    char name[32];          // "name": "0404 USB"
    char instance[128];     // "instance": the device UID
    char firmware[32];      // "firmware": "8.04 (19.11.07)", empty when unread
    int  rate_hz;           // "rate_hz"
    int  quantum;           // "quantum": PreferredBufferFrames
    int  out_channels;      // "out_channels"
    int  in_channels;       // "in_channels"
    int  urbs;              // "urbs"
    int  request_ms;        // "request_ms": UsbRequestMs
    int  prefer_1ms;        // "prefer_1ms"
    int  out_yielded;       // "out_yielded": playback with the hub
    int  in_yielded;        // "in_yielded"
    int  idle;              // "idle": engines stopped, no client (IdleStopSeconds)
    int  settings_stale;    // "settings_stale": engine settings changed since the open
    long dropouts;          // "dropouts": URB errors since the box was added (Windows' Dropouts)
    int  client;            // "client": a Core Audio program streams on it now (or a virtual's
                            //  direct route through it) - not just its engines kept up a while
    int  direct;            // "direct": a virtual's direct route plays through it now (vdev.c)
    int  program;           // "program": a Core Audio program uses this box's own device now
} HubdBoxInfo;

typedef struct HubdXpcBox {
    uint32_t hash;
    uint64_t created;
    char     name[64];
    char     uid[128];
    char     label[64];                 // its name as the panel shows it ("label", additive)
} HubdXpcBox;

// What the daemon answers with; called on the main queue.
typedef struct HubdXpcHost {
    int (*list)(HubdXpcBox* out, int cap);
    // The region of box `hash`: a descriptor the caller may pass on (not
    // closed by it), its size and `created`. 0 = no such box.
    int (*region)(uint32_t hash, int* fd, uint64_t* size, uint64_t* created);
    // Store `rate` as box `hash`'s SampleRate and restart it. 0 = done;
    // 1 = no such box, 2 = not a rate the boxes run at, 3 = the box could
    // not restart now (a direction is with the hub, or it did not come back).
    int (*set_rate)(uint32_t hash, int rate);
    // Box `hash`'s engines up if they are idle: 0 = running and settled now,
    // 1 = starting (poll `settled`), 2 = no such box, 3 = did not start.
    int (*wake)(uint32_t hash);
    int (*settled)(uint32_t hash);
    // The control app's (main queue): see the operations above.
    int (*list_boxes)(HubdBoxInfo* out, int cap);
    int (*restart_box)(const char* key);
    int (*restart_all)(void);
    // The box `key`'s interface path and family name, for a job done off the
    // main queue (dump_desc). 1 = a box present.
    int (*box_path)(const char* key, wchar_t* path, int cap, char* family, int fcap);
    // "Update firmware...": check, stop and hand the box to the flasher
    // (fw_flash.h); HUBD_FW_START_*.
    int (*fw_start)(const char* key, const unsigned char* img, unsigned len);
    const char* version;
} HubdXpcHost;

// Main queue. 1 = listening (launchd registered the service).
int  HubdXpcStart(const HubdXpcHost* host);
// Main queue: tell every peer the box list changed.
void HubdXpcNotifyChanged(void);

#ifdef __cplusplus
}
#endif
#endif
