// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// adev.h - the emusbk AGGREGATES as Core Audio devices (docs/macos-plan.md,
// "Aggregation", part 2).
//
// The Mac twin of the Windows aggregate ASIO endpoint (windows/asio/
// emusbk_aggregate.cpp). An aggregate ("Aggregate", a VirtualSlots entry of
// kind AGGREGATE with its Members record) is one Core Audio device of
// 2 in / 2 out per member, in Members order - the channel order. hubd plays
// the endpoint's part of the contract (hub/emusbk_aggregate_cfg.h), so the
// hub's aggregate unit (hub/emusbk_hub_agg.cpp) runs exactly as it does for
// the ASIO endpoint:
//
//   OUTPUT  each pair's frames go to the ring "<name>#<pair>", which the hub
//           plays to that member (an ordinary destination: unity when
//           hardware-synced, servoed on the software clock);
//   INPUT   each pair reads the hub's ALIGNED capture ring "<name>#<pair>.in"
//           at the age the contract sets (EmuAggInputAge), and publishes
//           that age in the pair's stats block (EmuAggPairStats.in_age) -
//           the hub's per-pair converter holds it there on the software
//           clock; a pair the hub MUTED (out_muted: no master's clock) reads
//           silence and is placed again when it plays;
//   HELD    the endpoint's "open" event on pair 0 exists while a Core Audio
//           client streams on the device (from its StartIO, released 3 s
//           after its last IO): the hub then runs the members for it, and
//           routes into the aggregate stand aside (EmuAggregateHeldByHost).
//
// THE CLOCK. On the software clock the device's timeline is a line on the
// host clock at the nominal rate - the hub servos every member onto it.
// HARDWARE-SYNCED (every member a 0404, the master's clock over S/PDIF) the
// hub counts what the master PLAYS into the EmuAggClock block this endpoint
// creates, and the timeline follows that count - the master's crystal, as a
// box's own device follows its transfers. A change of clock is a new
// timeline (the plug-in re-seeds).
//
// THE RATE is the aggregate's own: what a Core Audio client asked for
// (AdevSetRate), else the bus rate. Members changing (the panel's Add,
// Remove, move) rebuild the device - its channel count or order moved.
//
// Main queue for everything but the clock thread, which takes the table's
// lock with trylock as vdev.c's does.

#ifndef EMUSBK_HUBD_ADEV_H
#define EMUSBK_HUBD_ADEV_H

#include <stdint.h>
#include "hubd_xpc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ADEV_MAX 8      // aggregates published at once (each holds up to four boxes)

// One pass over VirtualSlots: a device for every aggregate slot with members;
// rings and stats mapped, the hold released when its client has gone. 1 if
// the list changed (the caller tells the XPC peers).
int  AdevScan(void);
int  AdevList(HubdXpcBox* out, int cap);
int  AdevRegion(uint32_t hash, int* fd, uint64_t* size, uint64_t* created);
int  AdevRate(uint32_t hash);                // its rate, 0 = not an aggregate's hash
int  AdevSetRate(uint32_t hash, int rate);   // 0 taken, 3 none
int  AdevWake(uint32_t hash);                // a client's StartIO: held from now; 0 = go, 1 = wait (hardware sync)
int  AdevSettled(uint32_t hash);             // the start's poll: 1 once on the master's clock (or past the wait)
// 1 while a held aggregate has box `box_hash` (a box's hw_ hash) among its
// members: the box's own engines give it to the hub at once and do not take
// it back until the hold ends - no contention dance on every session.
int  AdevHoldsBox(uint32_t box_hash);
void AdevStats(void);
void AdevShutdown(void);

#ifdef __cplusplus
}
#endif
#endif
