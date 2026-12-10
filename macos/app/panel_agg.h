// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_agg.h - emusbk aggregates on the Mac panel: several boxes as one,
// hardware-synced (0404s sharing the master's clock over S/PDIF) or on the
// software clock. The Windows panel's actions (windows/panel/
// emusbk_panel_aggregates.c) over the same shared records (the model's
// Aggregate*, the hub's sync rule EmusbkAggSyncRead); the hub inside hubd
// already runs them - the mixer, a virtual or a bridge playing into an
// aggregate, mirroring, the clock roles, muting a member without the clock.
// Part 2 adds the aggregate as a Core Audio device of its own.
#ifndef EMUSBK_APP_PANEL_AGG_H
#define EMUSBK_APP_PANEL_AGG_H
#include "panel_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PanelAgg {
    char name[80];
    int  n_members;
    int  software;          // on the software clock (no master)
    int  all_0404;          // hardware sync possible (every member a 0404)
    int  synced;            // hardware mode and every counting member locked
    char clock[160];        // "Hardware sync - master 0404 (1) (1/2)" / "Software clock"
    // The Devices row (Windows DevListWriteAggregateCells).
    char in_use[160];
    char status[24];
    int  tint;              // PANEL_TINT_*
    int  rate;              // the rate it runs at, 0 = idle
    int  held;              // a Core Audio client streams on its device (hubd's endpoint)
    // What its Devices row reads like a device's (Windows DevListWriteAggregateCells):
    // the live rate or its SAVED one, its saved buffer, the URB depth the hub
    // opens every member with; members not connected.
    int  show_rate, buffer, urbs, absent;
    char uid[128];          // its Core Audio device: "emusbk~aggregate~<name>"
} PanelAgg;

int  PanelAggCount(void);
int  PanelAggGet(int ai, PanelAgg* out);
// Its members as device indices, in CHANNEL ORDER (the Members value: never sorted).
int  PanelAggMembers(int ai, int* devs, int cap);
// The aggregate device `dev` belongs to, or -1.
int  PanelDevAggregate(int dev);
// A member's place: its pair (0-based), the member count, whether it is the
// clock master, whether the aggregate is on hardware sync. 0 = not a member.
int  PanelAggMemberInfo(int dev, int* pair, int* n, int* is_master, int* hardware);
// "In use by" for a member: "<aggregate> 3/4 - synced" (AggregateMemberLabel).
void PanelAggMemberLabel(int dev, char* out, int cap);

// What a selection of device rows allows (the Windows menu's rules).
int  PanelAggCanCreate(const int* devs, int n);     // 2+, present, in none, a free slot
int  PanelAggCanJoin(int ai, const int* devs, int n);
int  PanelAggAllMembers(const int* devs, int n);    // all in ONE aggregate
int  PanelAggAll0404(const int* devs, int n);
void PanelAggSuggest(char* out, int cap);

// The actions. Create: `master_dev` -1 = the software clock. 0 = done; an
// EMU_NAME_* refusal (PanelNameRefusal); -1 no free slot; -2 not written.
int  PanelAggCreate(const char* name, const int* devs, int n, int master_dev);
void PanelAggDelete(int ai);
int  PanelAggRename(int ai, const char* name);
void PanelAggAddTo(int ai, const int* devs, int n);
void PanelAggLeave(const int* devs, int n);        // fewer than 2 left: the aggregate goes
void PanelAggSetClock(int ai, int hardware);
void PanelAggMakeMaster(int dev);
void PanelAggMoveMember(int dev, int delta);        // -1 up, +1 down (renumbers its channels)
// Hardware sync is for 0404s alone: any other puts it on software (a notice).
void PanelAggEnforceClockRule(void);

// ---- the aggregate's settings page (Windows SettingsPage::BindAsAggregate) ----
// THE DEVICE PAGE, bound to the aggregate's own key (Aggregates\<name>): the
// rate, buffer, URB depth, poll, request length; no box controls (clock,
// S/PDIF, headphones, soft limit, the channel mode - an aggregate is not a
// box: every has_* is 0), its channels its membership. Get fills a PanelDev
// as the page reads one; Apply stores it and FANS IT OUT to every member's
// own key (AggregateFanOutSettings) - rate, buffer, URBs, poll, request, and
// stereo - so a member's settings are its aggregate's.
// RENUMBER THE MEMBERS TOP TO BOTTOM (owner, 2026-11-30): the boxes'
// numbers - "0404 (1)", what Core Audio, CoreMIDI and the hub call them -
// 1, 2, 3... in the aggregate's member order, each model counted on its
// own. A box outside the aggregate holding one of those numbers takes one
// the members gave up, lowest first. A box's mixer strip (keyed by its
// name) moves with it. Preview: the changes as "0404 (2) -> 0404 (1)"
// lines, their count (0 = already in order; -1 = a member has no slot yet;
// -2 = members of more than one model: allowed for ONE model only).
int  PanelAggRenumberPreview(int ai, char* out, int cap);
int  PanelAggRenumber(int ai);

int  PanelAggSettingsGet(int ai, PanelDev* out);
int  PanelAggSettingsApply(int ai, const PanelDev* s);

#ifdef __cplusplus
}
#endif
#endif
