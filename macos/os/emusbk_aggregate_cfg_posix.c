// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_aggregate_cfg_posix.c - hub/emusbk_aggregate_cfg.h for the POSIX
// hosts: an aggregate's configuration, read - members, master, pairs, ring
// names, the sync state, ownership. The Windows bodies
// (windows/shared/emusbk_aggregate_cfg.cpp) line for line, the registry
// read through the settings store and the "held by a host" probe through
// the named-event layer (engine/emusbk_os.h), as the hub's own readers do.
//
// It replaced emusbk_aggregate_cfg_stub.c (2026-11-30), which reported no
// aggregates while the Mac's were to be Apple's (docs/macos-plan.md,
// "Aggregation"): the owner wants emusbk's own, hardware-synced, so the
// hub's aggregate unit now has real records to act on - a route into an
// aggregate, mirroring, the clock roles, muting a member without the clock.
//
// The endpoint side (a Core Audio device per aggregate) is hubd's; the
// latency helpers EmuAggregateLatency / EmuDeviceLatencyInfo stay Windows'.

#ifndef _WIN32

#include "../../hub/emusbk_aggregate_cfg.h"
#include "../../hub/emusbk_box_status_block.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_settings.h"

#include <stdio.h>
#include <string.h>
#include <wchar.h>

// The slot table: its size and the AGGREGATE kind, read as the hub's host
// reads them (hub/emusbk_hub_host_posix.cpp - C++ linkage there, so not
// callable from here): 32 slots, VirtualSlots\<slot>\Kind.
#define SLOT_COUNT 32

// A slot of kind AGGREGATE: 1 and its Name.
static int AggSlotName(int slot, wchar_t* out, size_t cch) {
    wchar_t key[80];
    DWORD kind = 0;
    out[0] = 0;
    _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", slot);
    if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &kind) || kind != EMU_SLOT_AGGREGATE) return 0;
    return EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", out, cch) && out[0];
}

static int PairValue(const wchar_t* subkey, const wchar_t* agg_name, DWORD* v) {
    wchar_t name[300];
    _snwprintf_s(name, _countof(name), _TRUNCATE, L"agg_%ls", agg_name);
    return EmuSettingsGetDword(EMU_SETTINGS_USER, subkey, name, v);
}

// WHICH PAIR a route into this aggregate lands on (per column), clamped.
static int SinkPair(const wchar_t* agg_name) {
    DWORD v = 0;
    if (!PairValue(EMUSBK_REG_MIXER_W L"\\SinkPair", agg_name, &v)) return 0;
    return v < (DWORD)EMU_AGG_MAX_PAIRS ? (int)v : 0;
}

// WHICH PAIR a route out of it reads (per row), clamped.
static int SourcePair(const wchar_t* agg_name) {
    DWORD v = 0;
    if (!PairValue(EMUSBK_REG_MIXER_W L"\\SourcePair", agg_name, &v)) return 0;
    return v < (DWORD)EMU_AGG_MAX_PAIRS ? (int)v : 0;
}

unsigned EmuAggregateSinkPairMask(const wchar_t* agg_name) {
    unsigned mask;
    DWORD v = 0;
    if (!agg_name || !agg_name[0]) return 1u;
    mask = 1u << SinkPair(agg_name);
    if (PairValue(EMUSBK_REG_SINKPAIRS_W, agg_name, &v)) mask |= (unsigned)v & ((1u << EMU_AGG_MAX_PAIRS) - 1u);
    return mask;
}

// By pair alone, 1/2 included; a pair past the end falls back to 1/2.
static int ResolvePair(const wchar_t* agg_name, int pair, wchar_t* out_hw, size_t cch) {
    wchar_t keys[EMU_AGG_MAX_PAIRS][32];
    int n;
    if (!agg_name || !agg_name[0] || !out_hw) return 0;
    if (EmuAggregateHeldByHost(agg_name)) return 0;
    n = EmuAggregateReadMembers(agg_name, keys, EMU_AGG_MAX_PAIRS);
    if (n < 1) return 0;
    wcsncpy_s(out_hw, cch, keys[(pair >= 0 && pair < n) ? pair : 0], _TRUNCATE);
    return 1;
}

int EmuAggregateResolveSource(const wchar_t* agg_name, wchar_t* out_hw, size_t cch) {
    return ResolvePair(agg_name, agg_name ? SourcePair(agg_name) : 0, out_hw, cch);
}

int EmuAggregateResolveSink(const wchar_t* agg_name, wchar_t* out_hw, size_t cch) {
    return ResolvePair(agg_name, agg_name ? SinkPair(agg_name) : 0, out_hw, cch);
}

// HELD, not streaming: the endpoint's open event on pair 0, probed (opened
// and closed), never held.
int EmuAggregateHeldByHost(const wchar_t* agg_name) {
    wchar_t ring[100];
    char evt[80];
    if (!agg_name || !agg_name[0]) return 0;
    EmuAggregateRingNameW(agg_name, 0, ring, _countof(ring));
    EmuVirtualOpenEventNameA(ring, evt, sizeof(evt));
    return EmuEventExists(evt);
}

void EmuAggregateRingNameW(const wchar_t* agg_name, int pair, wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = 0;
    if (!agg_name || !agg_name[0] || pair < 0) return;
    _snwprintf_s(out, cch, _TRUNCATE, L"%ls#%d", agg_name, pair);
}

void EmuAggregateInRingNameW(const wchar_t* agg_name, int pair, wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = 0;
    if (!agg_name || !agg_name[0] || pair < 0) return;
    _snwprintf_s(out, cch, _TRUNCATE, L"%ls#%d.in", agg_name, pair);
}

static int ReadValue(const wchar_t* agg_name, const wchar_t* value, wchar_t* out, size_t cch) {
    wchar_t key[220];
    if (!out || !cch) return 0;
    out[0] = 0;
    if (!agg_name || !agg_name[0]) return 0;
    EmuAggregateSettingsKeyW(agg_name, key, _countof(key));      // the one key rule
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, value, out, cch)) { out[0] = 0; return 0; }
    return out[0] != 0;
}

void EmuAggregateReadMaster(const wchar_t* agg_name, wchar_t* out, size_t cch) {
    ReadValue(agg_name, L"Master", out, cch);
}

int EmuAggregateReadMembersCsv(const wchar_t* agg_name, wchar_t* out, size_t cch) {
    return ReadValue(agg_name, L"Members", out, cch);
}

int EmuAggregateReadMembers(const wchar_t* agg_name, wchar_t keys[][32], int max_keys) {
    wchar_t members[512];
    const wchar_t* p = members;
    int n = 0;
    if (!keys || max_keys <= 0 || !EmuAggregateReadMembersCsv(agg_name, members, _countof(members))) return 0;
    while (*p && n < max_keys) {
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len > 0 && len < 32) {
            wmemcpy(keys[n], p, len);
            keys[n][len] = 0;
            n++;
        }
        if (!e) break;
        p = e + 1;
    }
    return n;
}

int EmuAggregateSyncState(const wchar_t* agg_name, struct EmusbkAggSyncView* v) {
    wchar_t members[512], master[64];
    EmuAggregateReadMembersCsv(agg_name, members, _countof(members));
    EmuAggregateReadMaster(agg_name, master, _countof(master));
    return EmusbkAggSyncRead(agg_name, members, master, v);
}

// HARDWARE SYNC: only the MASTER dictates (an outside source on its input);
// otherwise the first member on External and locked.
int EmuAggregateExternalRate(const wchar_t* agg_name, wchar_t* out_hw, size_t cch) {
    wchar_t members[512], master[64], keys[EMU_AGG_MAX_PAIRS][32];
    EmusbkAggSyncView v;
    int n, i;
    if (out_hw && cch) out_hw[0] = 0;
    EmuAggregateReadMembersCsv(agg_name, members, _countof(members));
    EmuAggregateReadMaster(agg_name, master, _countof(master));
    EmusbkAggSyncRead(NULL, members, master, &v);
    if (v.qualified) {
        if (v.ext_hz[v.master] <= 0) return 0;
        if (out_hw && cch) wcsncpy_s(out_hw, cch, master, _TRUNCATE);
        return v.ext_hz[v.master];
    }
    n = EmuAggregateReadMembers(agg_name, keys, EMU_AGG_MAX_PAIRS);
    for (i = 0; i < n; i++) {
        const int hz = EmusbkBoxExternalHzByKey(keys[i]);
        if (hz > 0) {
            if (out_hw && cch) wcsncpy_s(out_hw, cch, keys[i], _TRUNCATE);
            return hz;
        }
    }
    return 0;
}

// HARDWARE MODE AT THE SESSION'S RATE: the master's clock, always; else
// (or above the S/PDIF ceiling) the software clock.
int EmuAggregateClockMaster(const wchar_t* agg_name, int rate_hz, wchar_t* out, size_t cch) {
    EmusbkAggSyncView v;
    if (!out || !cch) return 0;
    EmuAggregateSyncState(agg_name, &v);
    if (v.hw_mode && (rate_hz <= 0 || EmusbkAggSyncPossibleAt(rate_hz))) {
        EmuAggregateReadMaster(agg_name, out, cch);
        return 1;
    }
    wcsncpy_s(out, cch, EMU_AGG_MASTER_SOFTWARE, _TRUNCATE);
    return 0;
}

int EmuAggregateClockManaged(const wchar_t* hw_key, wchar_t* out_agg, size_t cch) {
    wchar_t owner[80];
    EmusbkAggSyncView v;
    if (out_agg && cch) out_agg[0] = 0;
    if (!EmuAggregateOwnerOf(hw_key, owner, _countof(owner))) return 0;
    EmuAggregateSyncState(owner, &v);
    if (!v.qualified) return 0;
    if (out_agg && cch) wcsncpy_s(out_agg, cch, owner, _TRUNCATE);
    return 1;
}

// An aggregate is a SLOT of kind aggregate plus its membership record.
int EmuAggregateOwnerOf(const wchar_t* hw_key, wchar_t* out_name, size_t cch) {
    int i, p;
    if (out_name && cch) out_name[0] = 0;
    if (!hw_key || !hw_key[0]) return 0;
    for (i = 0; i < SLOT_COUNT; i++) {
        wchar_t name[80], keys[EMU_AGG_MAX_PAIRS][32];
        int n;
        if (!AggSlotName(i, name, _countof(name))) continue;
        n = EmuAggregateReadMembers(name, keys, EMU_AGG_MAX_PAIRS);
        for (p = 0; p < n; p++) {
            if (_wcsicmp(keys[p], hw_key) != 0) continue;
            if (out_name && cch) wcsncpy_s(out_name, cch, name, _TRUNCATE);
            return 1;
        }
    }
    return 0;
}

void EmuAggPairStatsMapNameA(const wchar_t* ring_name, char* out, size_t cch) {
    snprintf(out, cch, "Local\\emusbk_agg_stats_v1_%08x", EmuFnv1aHashW(ring_name));
}

#endif /* !_WIN32 */
