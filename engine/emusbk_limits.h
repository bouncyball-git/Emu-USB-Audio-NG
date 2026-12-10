// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_limits.h
//
// Single source of truth for the CAPACITIES that more than one module
// has to agree on: how many mixer members, destinations and devices the
// suite carries. Previously each of these existed as two or three
// separate literals — HUB_MAX_MEMBERS in the hub, EMUSBK_STRIPS_MAX in
// the shared strip block, and a bare `[8]` in the status struct — which
// had to be edited in step and gave no error when they were not.
//
// -------------------------------------------------------------------
// READ THIS BEFORE CHANGING ANY NUMBER HERE
// -------------------------------------------------------------------
// These are not tuning knobs. Every one of them sizes an array inside a
// SHARED-MEMORY layout, so changing one changes a cross-process ABI:
//
//   1. Rebuild AND reinstall every consumer together — emusbk_asio.dll,
//      emusbk_panel.exe, and etc/tools/harness (hubhost.exe reads
//      EmusbkHubStatus). A stale consumer does not fail loudly; it reads
//      neighbouring fields as plausible numbers.
//
//   2. Layouts stay APPEND-ONLY. Growing an array that sits mid-struct
//      shifts every field after it, which is exactly the failure that
//      cost a full rate sweep once already (see the note in
//      emusbk_hub.h).
//
// What this header DOES protect you from is the two halves disagreeing:
// the mapping names below are derived from the constants, so a capacity
// change renames the shared section automatically and a mismatched pair
// simply fails to attach instead of silently misreading each other.
// That is the one part of the procedure that cannot be forgotten.

#ifndef EMUSBK_LIMITS_H
#define EMUSBK_LIMITS_H

// Stringification, so a mapping name can carry a capacity in it.
#define EMUSBK_STR2(x) #x
#define EMUSBK_STR(x)  EMUSBK_STR2(x)
#define EMUSBK_WSTR2(x) L ## #x
#define EMUSBK_WSTR(x)  EMUSBK_WSTR2(x)

// ---------------------------------------------------------------------
// Mixer members — virtual endpoints with MixerIn set.
//
// Sizes the hub's mix[], the shared block's strip[], the status pane's
// mem_info[]/mem_owner_pid[], and the panel's per-strip meter state.
//
// Raised from 8 to 16: eight was inherited from the DAW-side mixer this
// replaced, and the Channels box scrolls now, so the panel is no longer
// the thing that limits it.
// ---------------------------------------------------------------------
#define EMUSBK_MAX_MIXER_MEMBERS 16

// ---------------------------------------------------------------------
// Mixes.
//
// The mixer carries FOUR independent sums, labelled Mix0..Mix3. Every
// member belongs to exactly one of them, and each has its own master
// strip - fader, balance, mute, dim and meters - so a mix is a complete
// mixer, not a send level.
//
// LABELLED FROM ZERO, matching the index: a mix is Mix<n> where n is
// what the code calls it, so a registry value, a log line and a button
// all say the same number. The labels were one-based to begin with,
// which meant three different numbers for one mix depending on where
// you read it.
//
// A fixed count rather than a growable list because it is the shape of
// the UI: one list of entries on every strip and on every Mixer Out
// cell. Raising it means checking those fit, not just this number.
//
// A member's mix and each mix's master state live in the strips block
// (asio/emusbk_strips.h), whose map name is versioned - so changing this
// count makes a rebuilt hub and a stale panel fail to attach rather than
// agree on a name and disagree on the stride.
// ---------------------------------------------------------------------
#define EMUSBK_MIX_COUNT 4

// "This member feeds EVERY mix."
//
// One past the last real mix, so the valid range for a member becomes
// 0..EMUSBK_MIX_COUNT inclusive. A sentinel rather than a bitmask
// because there is exactly one interesting combination - all of them -
// and a mask would invite four-way subsets that nothing in the UI can
// express and nothing in the mixer needs.
//
// MEMBERS ONLY. A master shows one mix and a sink receives one, so
// neither has any use for it; both clamp to 0..EMUSBK_MIX_COUNT-1.
#define EMUSBK_MIX_ALL   EMUSBK_MIX_COUNT

// ---------------------------------------------------------------------
// Simultaneous hardware destinations for the mix (multi-destination
// sync). Sizes the hub's g_dests[] and the status pane's dest_info[].
// ---------------------------------------------------------------------
#define EMUSBK_MAX_DESTINATIONS 4

// ---------------------------------------------------------------------
// Connected E-mu devices tracked at once. Sizes the hub's device cache
// and the status pane's per-device name/key lists.
// ---------------------------------------------------------------------
#define EMUSBK_MAX_DEVICES 8

// ---------------------------------------------------------------------
// Direct routes listed in the status pane's Mesh section. Display only —
// it does not cap how many routes actually run.
//
// Sized so it cannot realistically truncate: with 32 virtual endpoints
// and 8 devices, each able to feed several destinations, 12 was a number
// a busy graph could reach — and a Mesh list that quietly stops is worse
// than useless, because the routes it fails to mention are still running.
// Rows are cheap (they are text in a status snapshot, not audio state),
// so there is no reason to be tight here.
// ---------------------------------------------------------------------
#define EMUSBK_MAX_MESH_ROWS 48

// KIND of an endpoint slot. Virtual ASIO endpoints and system-audio
// BRIDGES (kernel/bridge/README.md) share ONE pool of slots; the kind is
// a property of the slot, stored as VirtualSlots\<i>\Kind.
//
// VIRTUAL is 0 so that an absent value - every slot written before this
// existed - reads correctly without a migration.
//
// Bridges are additionally capped by the number of software devices the
// panel will create, which is smaller than the slot pool.
#define EMU_SLOT_VIRTUAL 0
#define EMU_SLOT_BRIDGE  1

// An AGGREGATE presents several physical devices as one ASIO endpoint -
// see docs/aggregate-plan.md. It shares the VIRTUAL range and the
// virtual ceiling, because what it needs from a slot is exactly what a
// virtual needs: a stable CLSID so a DAW project can name it.
//
// CountCreatableOfKind already accounts for it without changing: it
// counts anything that is not a bridge against the virtual cap, which
// is the wanted answer rather than an oversight.
#define EMU_SLOT_AGGREGATE 2
// The slot pool is PARTITIONED by kind - as a PREFERENCE, not a wall:
//
//   slots 0..7    bridges   (EMUSBK_MAX_BRIDGES)
//   slots 8..31   virtuals  (EMUSBK_MAX_VIRTUALS)
//
// The two add up to the pool exactly, so sharing was already nominal -
// neither kind could ever spend the other's slots. Partitioning makes
// that STRUCTURAL rather than arithmetic: there is no counting to get
// wrong, and a slot index says what it holds.
//
// A virtual's COM identity is CLSID_EmuVirtualSlot[slot], so the first
// eight entries of that table are simply never used as CLSIDs.
//
// EXISTING installs may hold virtuals below slot 8, from before this
// split. Those keep working untouched - Kind reads virtual and
// registration still emits their CLSID.
//
// Which is why the ranges are a PREFERENCE: how many of a kind you
// may create is its ceiling minus the ones that EXIST, never range
// occupancy. A legacy virtual sitting in the bridge range must not
// quietly cost you a bridge, so allocation spills out of the
// preferred range when it has to. Nothing is ever moved: a slot
// index is a virtual's COM identity, and changing it would break DAW
// projects that saved the old one.
#define EMUSBK_MAX_BRIDGES     8
#define EMUSBK_MAX_VIRTUALS   24
#define EMUSBK_BRIDGE_SLOT_LO  0
#define EMUSBK_BRIDGE_SLOT_HI  (EMUSBK_BRIDGE_SLOT_LO + EMUSBK_MAX_BRIDGES)
#define EMUSBK_VIRT_SLOT_LO    EMUSBK_BRIDGE_SLOT_HI
#define EMUSBK_VIRT_SLOT_HI    (EMUSBK_VIRT_SLOT_LO + EMUSBK_MAX_VIRTUALS)

// VAUXES (docs/vaux-plan.md): how many the hub sends to at once and
// the panel offers. Not ASIO slots - a Vaux is a settings key and a
// sender thread, no COM identity - so it has its own ceiling, outside the
// slot pool. The hub's agent table and the model's endpoint list are both
// sized by it.
#define EMUSBK_MAX_VAUX   8

// A VAUX's kind in the model's endpoint list (docs/vaux-plan.md,
// the redesign's step 2): an endpoint like a Vasio or a bridge - a row, a
// column, the same `<name>` / `vin_<name>` keys - but NOT a slot. Never
// written to VirtualSlots\<i>\Kind; the model alone gives it, to the
// entries it appends from EMUSBK_REG_VAUX_W.
#define EMU_SLOT_VAUX 3

#endif // EMUSBK_LIMITS_H
