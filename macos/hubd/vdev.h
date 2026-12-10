// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// vdev.h - the virtual endpoints as Core Audio devices (docs/macos-plan.md,
// step 2b).
//
// The Mac twin of linux/hubd/vaudio.h. A virtual ("Vaudio1", named in
// VirtualSlots\<n>\Name as the panel writes it) is a Core Audio device any
// app can play to and record from. What it plays lands in the same shared
// ring the Windows virtual publishes (EmuVirtualSharedState: the ring, its
// owner claim, its commit sequence, the "endpoint open" event), so the hub
// sees a member exactly as it always has; what it records is whatever the
// matrix routes into vin_<name>. Nothing in the hub knows the difference.
//
// THE DEVICE is a HAL region of kind EMU_HAL_KIND_VIRTUAL, handed to the
// plug-in over XPC like a box's. Its timeline is ticked here, not counted
// from a capture stream: one time-constraint thread wakes every millisecond
// and, for each virtual, publishes an anchor on the exact line (position,
// host time) at the virtual's rate, writes the input frames up to "now",
// and takes the frames the app played up to "now" + one millisecond into
// the member ring. The plug-in's clock and IO are unchanged.
//
// THE RATE is the mixer's bus rate (Mixer\Rate), as on Linux: a virtual at
// another rate would make every route between it and the bus resample, and
// its input silent (a source at another rate is not read). A bus rate change
// rebuilds the device.
//
// THE DIRECT ROUTE (a virtual's row ticked at one box's column, below): the
// box's own playback engine plays the virtual, on the box's clock.
//
// THE INPUT'S CLOCK: the source's backlog behind our cursor (its phase from
// the commit stamp) is held at the cushion by the hub's PI law
// (hub/emusbk_servo.h) acting on the virtual's OWN clock - its timeline runs
// a few ppm off nominal to keep pace with its source, so nothing resamples,
// as the bridge does on Windows. Off on a direct route (the box's crystal is
// the clock there).
//
// On the Mac a virtual is the ONE kind (Vaudio<n>, the model's suggestion
// here): system sounds, players and DAWs all use the same Core Audio device,
// so there is no ASIO entry and no WDM bridge to tell apart.
//
// Main queue for everything here except the thread, which takes the table's
// lock with trylock: a tick that finds it held is skipped, and the next one
// covers its frames (positions follow the clock, not the tick count).

#ifndef EMUSBK_HUBD_VDEV_H
#define EMUSBK_HUBD_VDEV_H

#include <stdint.h>
#include <wchar.h>
#include "hal_box.h"
#include "hubd_xpc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VDEV_MAX 32     // the VirtualSlots table's length (kEmuVirtualSlotCount)

// One pass over VirtualSlots: a device for every virtual slot with a name,
// none for the rest; each input's source re-resolved. 1 if the list changed
// (the caller tells the XPC peers).
int  VdevScan(void);
// The XPC answers: the virtuals' entries, a region, and whether a hash is a
// virtual's (its rate, or 0).
int  VdevList(HubdXpcBox* out, int cap);
int  VdevRegion(uint32_t hash, int* fd, uint64_t* size, uint64_t* created);
int  VdevRate(uint32_t hash);
int  VdevSetRate(uint32_t hash, int rate);   // a client's rate for a virtual: 0 taken, 2 refused, 3 none
void VdevStats(void);
void VdevShutdown(void);

// ---- the direct route ---------------------------------------------------------
// A virtual's row ticked at one box's column: the box's own playback engine
// fills its packets from the virtual's play ring (HalBoxRedirect), and the
// virtual's timeline is the box's for as long as the route runs - one
// crystal, nothing resampled. It runs while the box is up on its own
// playback (not with the hub) at the virtual's rate; otherwise it waits and
// says why once.
//
// 1 while a direct route with a streaming client holds box `box_hash`: the
// daemon then neither yields that box's playback to the hub nor idles it.
int  VdevDirectHolds(uint32_t box_hash);
// Before the daemon closes box `box_hash`'s region: any route on it closes.
void VdevBoxClosing(uint32_t box_hash);

// A CLEAN START on a sleeping box. While a direct route waits only for its
// box to wake (idle, and no client streams on the virtual), the virtual's
// region says "not settled", so the plug-in's StartIO asks hubd to start it
// and waits (hubd_xpc.h "start", up to 3 s) - as it does for a box's own
// device. Wake: the box's engines up (1 = starting, poll Settled; 0 = nothing
// to wait for). Settled: the route looked at again now, 1 once it runs on the
// box's clock or there is nothing left to wait for. Main queue.
int  VdevWake(uint32_t hash);
int  VdevSettled(uint32_t hash);

// Provided by emusbk_hubd.c (main queue): the box a hw_ key names - its
// side of the region, its rate, whether its own playback engine runs, its
// name and hash - or NULL; and "a direct route's client wants this box":
// wake it if idle, and count it as used.
HalBox* HubdBoxForKey(const wchar_t* hw_key, int* rate_hz, int* playing, int* idle, const char** name,
                      uint32_t* hash);
void    HubdBoxKeepAwake(uint32_t hash);
int     HubdBoxRunAt(uint32_t hash, int rate);   // a direct route clocks the box (not stored); 0 = refused
void    HubdBoxRunFree(uint32_t hash);

#ifdef __cplusplus
}
#endif
#endif
