// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hal_source.h - where the HAL plug-in's boxes come from: which exist, and a
// mapping of each one's region (macos/shared/emusbk_hal_region.h).
//
// Two sources, tried in this order (docs/macos-plan.md, step 3b):
//
//   xpc        hubd's Mach service com.emusbk.hubd (macos/hubd/hubd_xpc.h):
//              the list from "hello", each region handed over as a file
//              descriptor by "map" and mapped here. The only one that works
//              inside Core Audio's driver helper - sandboxed, running as
//              _coreaudiod, unable to open the user's 0600 segments by name.
//              hubd pushes "changed" when a box comes or goes.
//   directory  hubd's directory segment and each region by name (step 3a):
//              for a plug-in loaded by a test host running as the user while
//              hubd is not under launchd.
//
// EMUSBK_HAL_SOURCE=xpc|directory forces one (for the tests).
//
// All on the queue given to Start (the plug-in's poll queue): no locks.
// A mapping is never unmapped - an IO thread may hold the pointer.

#ifndef EMUSBK_HAL_SOURCE_H
#define EMUSBK_HAL_SOURCE_H

#include <dispatch/dispatch.h>
#include <stdint.h>
#include "../shared/emusbk_hal_region.h"

typedef struct HalSourceBox {
    uint32_t hash;
    uint64_t created;
    char     label[64];        // its name as the panel shows it (hubd's "label"); "" = the region's name
} HalSourceBox;

// Start on `q`; `changed` is called (on q) whenever the list may have moved.
void          HalSourceStart(dispatch_queue_t q, void (*changed)(void));
// The boxes there are now.
int           HalSourceList(HalSourceBox* out, int cap);
// A mapping of box `hash`'s region whose `created` is `created`, or NULL.
EmuHalRegion* HalSourceMap(uint32_t hash, uint64_t created);
// Ask hubd to run box `hash` at `rate` (a Core Audio client set the device's
// nominal rate). Asynchronous: the device is republished at the new rate by
// a configuration change once the box has restarted. 0 = no service to ask.
int           HalSourceSetRate(uint32_t hash, int rate);
// Ask hubd to start box `hash`'s engines (they stop while no client uses
// it) and wait until its timeline has settled, up to WAKE_TIMEOUT. Blocks:
// never on an IO thread. 0 = running and settled; else it did not start
// (-1 = no service).
int           HalSourceWake(uint32_t hash);
// "xpc", "directory" or "none": which source answered last, for the log.
const char*   HalSourceKind(void);

#endif
