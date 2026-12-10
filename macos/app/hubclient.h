// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubclient.h - the hub as the control app reaches it: emusbk-hubd's Mach
// service, com.emusbk.hubd, over XPC (docs/macos-plan.md, step 4).
//
// The Mac twin of linux/app/hubproxy.h. The model carries an EmuHubApi
// function table the platform fills (model/emusbk_model.h): on Windows the
// panel binds the hub in its own process; here the hub runs in emusbk-hubd
// and every entry is one XPC call (macos/hubd/hubd_xpc.h lists them). The
// table has no context pointer, so the client is a singleton - one app, one
// hub. Plain C, for the Swift app to call through its bridging header.
//
// Nothing here touches USB or the audio path. The app's whole job is to
// write settings the daemon reads (the shared INI file) and to ask for a
// status snapshot; nudge makes an edit take effect now rather than on the
// daemon's next tick, exactly as on Windows and Linux.
//
// Every call works whether or not the daemon is up: one to an absent daemon
// fails at once (an XPC connection error, never a hang) and reports nothing
// running. Calls are synchronous and answered on hubd's main queue in well
// under a millisecond; do not make them from an audio thread.

#ifndef EMUSBK_APP_HUBCLIENT_H
#define EMUSBK_APP_HUBCLIENT_H

#include <dispatch/dispatch.h>
#include <stddef.h>
#include "../../model/emusbk_model.h"
#include "../hubd/hubd_xpc.h"          // HubdBoxInfo, the service's name
#include "../hubd/fw_flash.h"          // HubdFwStatus, HUBD_FW_*

#ifdef __cplusplus
extern "C" {
#endif

// Fill the model's table with the XPC calls. Once, at startup.
//
// Return values are the hub's own C API's (hub/emusbk_hub.h), as the Windows
// panel reads them: get_status and rec_status 0 = filled, non-zero = no
// daemon (the struct zeroed, "nothing running"); rec_arm and rec_start the
// hub's status (-1 when the daemon does not answer); start 1 = the daemon
// runs the hub. (The Linux proxy answers get_status 1 = filled - the table
// never said which; this side keeps the hub's.)
void HubClientInstall(EmuModel* m);

// 1 if the daemon answers.
int  HubClientPresent(void);
// The daemon's version into `out` ("1.0.0.1"); 0 if it does not answer.
int  HubClientVersion(char* out, size_t cap);
// The boxes it runs (its list_boxes): a count, or -1 if it does not answer.
int  HubClientListBoxes(HubdBoxInfo* out, int cap);
// Restart one box with its stored settings: 0 done, -1 no such box (or no
// daemon), -2 deferred (a direction is with the hub). All: how many.
int  HubClientRestartBox(const char* hw_key);
int  HubClientRestartAll(void);
// "Dump descriptor" (+ probe): the box's USB descriptors as the Windows
// panel's report, made by the daemon, which holds the box. malloc'd text
// (the caller frees it), or NULL with `why` saying so ("no such box", "the
// box did not answer", "the daemon is not running", or an older daemon's
// "unknown op").
char* HubClientDumpDescriptor(const char* hw_key, int probe, char* why, size_t why_cap);
// "Update firmware...": hand the image to the daemon, which checks it and the
// box again and writes it (HUBD_FW_START_*; -1 no daemon); then its progress.
int  HubClientFwStart(const char* hw_key, const void* image, size_t len);
int  HubClientFwStatus(HubdFwStatus* out);     // 0 if the daemon does not answer

// Called on `q` whenever the daemon says its device list changed (a box or a
// virtual came or went), and once after it comes back from a restart. One
// callback; a second call replaces it. NULL stops it.
void HubClientOnChanged(dispatch_queue_t q, void (*cb)(void* ctx), void* ctx);

#ifdef __cplusplus
}
#endif
#endif
