// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_aggregate_cfg.cpp — an aggregate's configuration, read: members, master, pairs, ring names, sync state, ownership.
//
// Both sides of an aggregate's rings read these: the endpoint a DAW
// opens (windows/asio/emusbk_aggregate.cpp), and the hub that plays its
// pairs to the members and the bridge agents that resolve a route to
// one. Pure registry and shared-memory readers with no endpoint state,
// so they are in the shared static library every binary links
// (docs/hub-move-plan.md, step 1) - moved unchanged from
// emusbk_aggregate.cpp (2026-10-31). Declared in hub/emusbk_aggregate_cfg.h;
// Linux and the Mac link the POSIX copy (macos/os/emusbk_aggregate_cfg_posix.c).

#include <windows.h>

#include "../../hub/emusbk_aggregate_cfg.h"
#include "../../hub/emusbk_box_status_block.h"   // a member's External rate, the sync rule
#include "../../engine/emusbk_contract.h"        // the settings key, the open-event name
#include "../../engine/emusbk_engine.h"          // EngineEnumerateDevices: a member's model
#include "../../engine/emusbk_box_settings.h"    // a member's own latency calibration

#include <wchar.h>      // wmemcpy — the member list is parsed here
#include <stdio.h>

#pragma comment(lib, "advapi32.lib")

int ReadVirtualSlotName(int slot, wchar_t* out, size_t out_chars);
int ReadVirtualSlotKind(int slot);
extern const int kEmuVirtualSlotCount;

// WHICH PAIR a route into this aggregate lands on, 0-based.
//
// Per COLUMN, not per route: the matrix gives a destination one source,
// and "which pair of this box does incoming audio arrive at" is a
// property of the box rather than of who is talking to it.
//
// Read straight from the panel's key, beside SinkMix, and clamped - a
// hand-edited or stale value must not index off the member list.
static int EmuAggregateSinkPair(const wchar_t* agg_name) {
    wchar_t key[300];
    swprintf(key, _countof(key), L"agg_%s", agg_name);
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     EMUSBK_REG_MIXER_W L"\\SinkPair", key,
                     RRF_RT_REG_DWORD, NULL, &v, &cb) != ERROR_SUCCESS) {
        return 0;
    }
    return (v < (DWORD)EMU_AGG_MAX_PAIRS) ? (int)v : 0;
}

unsigned EmuAggregateSinkPairMask(const wchar_t* agg_name) {
    if (!agg_name || !agg_name[0]) return 1u;
    unsigned mask = 1u << EmuAggregateSinkPair(agg_name);
    wchar_t key[300];
    swprintf(key, _countof(key), L"agg_%s", agg_name);
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, EMUSBK_REG_SINKPAIRS_W, key,
                     RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS) {
        mask |= (unsigned)v & ((1u << EMU_AGG_MAX_PAIRS) - 1u);
    }
    return mask;
}

// WHICH PAIR a route OUT of this aggregate reads from, 0-based.
//
// Per ROW, the mirror of SinkPair being per column: a capture is one
// ring on one device, so an aggregate reads from one pair however many
// destinations it feeds.
static int EmuAggregateSourcePair(const wchar_t* agg_name) {
    wchar_t key[300];
    swprintf(key, _countof(key), L"agg_%s", agg_name);
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     EMUSBK_REG_MIXER_W L"\\SourcePair", key,
                     RRF_RT_REG_DWORD, NULL, &v, &cb) != ERROR_SUCCESS) {
        return 0;
    }
    return (v < (DWORD)EMU_AGG_MAX_PAIRS) ? (int)v : 0;
}

// The member a CAPTURE route reads - the pair chosen on its matrix row.
//
// One of two resolvers, separate because the two questions differ:
//
//   Sink    the pair a route INTO the aggregate lands on.
//   Source  the pair a route OUT of it reads from.
//
// (Who generates the timing is a third question, the clock master's -
// EmuAggregateClockMaster - and no route resolves to it as such.)
//
// Before this, a capture always read the master, so an aggregate's
// inputs 3/4 and 5/6 existed for a DAW opening the endpoint directly and
// were unreachable from the router - exactly the limit the sink side had
// until phase 14.
int EmuAggregateResolveSource(const wchar_t* agg_name,
                              wchar_t* out_hw, size_t cch) {
    if (!agg_name || !agg_name[0] || !out_hw) return 0;
    if (EmuAggregateHeldByHost(agg_name)) return 0;

    // BY PAIR ALONE, 1/2 included. 1/2 used to resolve through the clock
    // master, which was the same box while the master was pinned to the
    // first member; since the two are unbound (2026-10-19) that would
    // read the master's box for a row that says 1/2.
    const int pair = EmuAggregateSourcePair(agg_name);

    wchar_t keys[EMU_AGG_MAX_PAIRS][32];
    const int n = EmuAggregateReadMembers(agg_name, keys, EMU_AGG_MAX_PAIRS);
    if (n < 1) return 0;
    wcsncpy_s(out_hw, cch, keys[(pair >= 0 && pair < n) ? pair : 0], _TRUNCATE);
    return 1;
}

// The member a SINK route feeds - the pair chosen in the matrix.
//
// Not the clock master: the master is a CLOCK question, and a route lands
// on the member the user pointed the cell at, which is how channels 3/4
// and 5/6 become reachable from the router at all.
//
// BY PAIR ALONE, 1/2 included. 1/2 used to resolve through the master,
// the same box while the master was pinned to the first member; since
// the two are unbound (2026-10-19) that would play a cell marked 1/2
// out of the master's box.
//
// `Members` order IS channel order, which is the whole reason an index
// is well defined here.
int EmuAggregateResolveSink(const wchar_t* agg_name,
                            wchar_t* out_hw, size_t cch) {
    if (!agg_name || !agg_name[0] || !out_hw) return 0;
    if (EmuAggregateHeldByHost(agg_name)) return 0;

    const int pair = EmuAggregateSinkPair(agg_name);

    wchar_t keys[EMU_AGG_MAX_PAIRS][32];
    const int n = EmuAggregateReadMembers(agg_name, keys, EMU_AGG_MAX_PAIRS);
    if (n < 1) return 0;
    // A pair past the end falls back to 1/2 rather than failing: losing
    // a member must silence one pair, not the whole route, and the
    // matrix cell will have snapped back by the next tick anyway.
    wcsncpy_s(out_hw, cch, keys[(pair >= 0 && pair < n) ? pair : 0], _TRUNCATE);
    return 1;
}

int EmuAggregateHeldByHost(const wchar_t* agg_name) {
    if (!agg_name || !agg_name[0]) return 0;
    wchar_t ring[80];
    EmuAggregateRingNameW(agg_name, 0, ring, _countof(ring));
    char evt_name[80];
    EmuVirtualOpenEventNameA(ring, evt_name, sizeof(evt_name));
    HANDLE e = OpenEventA(SYNCHRONIZE, FALSE, evt_name);
    if (!e) return 0;
    CloseHandle(e);
    return 1;
}

void EmuAggregateRingNameW(const wchar_t* agg_name, int pair,
                           wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    if (!agg_name || !agg_name[0] || pair < 0) return;
    // No bare-name special case for pair 0, unlike MixerOut's mix 0.
    // That one exists to keep a name every consumer already opened
    // byte-for-byte unchanged; nothing has ever opened these, so the
    // symmetric form is the one to have. A pair index in the name also
    // means a two-member and a four-member aggregate of the same name
    // cannot share a ring by accident.
    swprintf(out, cch, L"%s#%d", agg_name, pair);
}

void EmuAggregateInRingNameW(const wchar_t* agg_name, int pair,
                             wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    if (!agg_name || !agg_name[0] || pair < 0) return;
    swprintf(out, cch, L"%s#%d.in", agg_name, pair);
}


void EmuAggregateReadMaster(const wchar_t* agg_name, wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    if (!agg_name || !agg_name[0]) return;
    wchar_t key[220];
    EmuAggregateSettingsKeyW(agg_name, key, _countof(key));   // the one key rule
    DWORD cb = (DWORD)(cch * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"Master", RRF_RT_REG_SZ,
                     NULL, out, &cb) != ERROR_SUCCESS) {
        out[0] = L'\0';
    }
}

int EmuAggregateReadMembersCsv(const wchar_t* agg_name, wchar_t* out, size_t cch) {
    if (!out || !cch) return 0;
    out[0] = L'\0';
    if (!agg_name || !agg_name[0]) return 0;
    wchar_t key[220];
    EmuAggregateSettingsKeyW(agg_name, key, _countof(key));   // the one key rule
    DWORD cb = (DWORD)(cch * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"Members", RRF_RT_REG_SZ,
                     NULL, out, &cb) != ERROR_SUCCESS) {
        out[0] = L'\0';
        return 0;
    }
    return out[0] != L'\0';
}

int EmuAggregateSyncState(const wchar_t* agg_name, EmusbkAggSyncView* v) {
    wchar_t members[512], master[64];
    EmuAggregateReadMembersCsv(agg_name, members, _countof(members));
    EmuAggregateReadMaster(agg_name, master, _countof(master));
    return EmusbkAggSyncRead(agg_name, members, master, v);
}

int EmuAggregateExternalRate(const wchar_t* agg_name, wchar_t* out_hw, size_t cch) {
    if (out_hw && cch) out_hw[0] = L'\0';
    wchar_t members[512], master[64];
    EmuAggregateReadMembersCsv(agg_name, members, _countof(members));
    EmuAggregateReadMaster(agg_name, master, _countof(master));

    // HARDWARE SYNC: only the MASTER can dictate. The other members are on
    // External because the hub put them there to follow the master, at the
    // rate the aggregate gives the master; reading their lock as a dictate
    // would pin the aggregate to whatever rate the master happened to idle
    // at. The master on External is an outside source, and that one does
    // own the rate.
    EmusbkAggSyncView v;
    EmusbkAggSyncRead(NULL, members, master, &v);
    if (v.qualified) {
        if (v.ext_hz[v.master] <= 0) return 0;
        if (out_hw && cch) wcsncpy_s(out_hw, cch, master, _TRUNCATE);
        return v.ext_hz[v.master];
    }

    wchar_t keys[EMU_AGG_MAX_PAIRS][32];
    const int n = EmuAggregateReadMembers(agg_name, keys, EMU_AGG_MAX_PAIRS);
    for (int i = 0; i < n; i++) {
        const int hz = EmusbkBoxExternalHzByKey(keys[i]);
        if (hz > 0) {
            if (out_hw && cch) wcsncpy_s(out_hw, cch, keys[i], _TRUNCATE);
            return hz;
        }
    }
    return 0;
}

// HARDWARE MODE AT THE SESSION'S RATE (owner, 2026-11-19): the master's
// clock, ALWAYS - whether or not every slave is locked this instant. A slave
// without the master's clock is muted, never a reason to leave it
// (EmusbkAggMemberHasClock; the hub mutes, the endpoint drops its inputs).
// Above the S/PDIF ceiling, or not in hardware mode: the software clock.
// It used to answer "synced at this rate", and every lock a slave lost - a
// box switched off, a cable, a rate change re-locking - sent the whole
// aggregate to the software clock and back.
int EmuAggregateClockMaster(const wchar_t* agg_name, int rate_hz, wchar_t* out, size_t cch) {
    if (!out || !cch) return 0;
    EmusbkAggSyncView v;
    EmuAggregateSyncState(agg_name, &v);
    if (v.hw_mode && (rate_hz <= 0 || EmusbkAggSyncPossibleAt(rate_hz))) {
        EmuAggregateReadMaster(agg_name, out, cch);
        return 1;
    }
    wcsncpy_s(out, cch, EMU_AGG_MASTER_SOFTWARE, _TRUNCATE);
    return 0;
}

int EmuAggregateClockManaged(const wchar_t* hw_key, wchar_t* out_agg, size_t cch) {
    if (out_agg && cch) out_agg[0] = L'\0';
    wchar_t owner[80];
    if (!EmuAggregateOwnerOf(hw_key, owner, _countof(owner))) return 0;
    EmusbkAggSyncView v;
    EmuAggregateSyncState(owner, &v);
    if (!v.qualified) return 0;
    if (out_agg && cch) wcsncpy_s(out_agg, cch, owner, _TRUNCATE);
    return 1;
}

int EmuAggregateReadMembers(const wchar_t* agg_name,
                            wchar_t keys[][32], int max_keys) {
    if (!agg_name || !agg_name[0] || !keys || max_keys <= 0) return 0;
    wchar_t key[220];
    EmuAggregateSettingsKeyW(agg_name, key, _countof(key));   // the one key rule
    wchar_t members[512];
    DWORD cb = sizeof(members);
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"Members", RRF_RT_REG_SZ,
                     NULL, members, &cb) != ERROR_SUCCESS) {
        return 0;
    }
    int n = 0;
    const wchar_t* p = members;
    while (*p && n < max_keys) {
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len > 0 && len < 32) {
            wmemcpy(keys[n], p, len);
            keys[n][len] = L'\0';
            n++;
        }
        if (!e) break;
        p = e + 1;
    }
    return n;
}

int EmuAggregateOwnerOf(const wchar_t* hw_key, wchar_t* out_name, size_t cch) {
    if (out_name && cch) out_name[0] = L'\0';
    if (!hw_key || !hw_key[0]) return 0;
    // An aggregate is a SLOT of kind aggregate plus its membership record:
    // a record whose slot is gone (deleted, or elevation refused half-way)
    // owns nothing - the same pair HubAggregateMemberRate walks.
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        if (ReadVirtualSlotKind(i) != EMU_SLOT_AGGREGATE) continue;
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;
        wchar_t keys[EMU_AGG_MAX_PAIRS][32];
        const int n = EmuAggregateReadMembers(name, keys, EMU_AGG_MAX_PAIRS);
        for (int p = 0; p < n; p++) {
            if (_wcsicmp(keys[p], hw_key) != 0) continue;
            if (out_name && cch) wcsncpy_s(out_name, cch, name, _TRUNCATE);
            return 1;
        }
    }
    return 0;
}

void EmuAggPairStatsMapNameA(const wchar_t* ring_name, char* out, size_t cch) {
    snprintf(out, cch, "Local\\emusbk_agg_stats_v1_%08x",
             EmuFnv1aHashW(ring_name));
}

// A box's model and its own latency calibration, by its hw_ key - what the
// box's own driver would use for `rate_hz` and that poll form. 0 (*pid 0)
// when the box is not connected. Enumerates devices: cache the answer. (From
// emusbk_asio.cpp, suite split 5b-1: the settings page needs it in the panel.)
int EmuDeviceLatencyInfo(const wchar_t* hw_key, int rate_hz, int alts_1ms,
                         unsigned int* pid, long* cal) {
    if (pid) *pid = 0;
    if (cal) *cal = EMU_LATENCY_CAL_NONE;
    if (!hw_key || !hw_key[0] || rate_hz <= 0) return 0;
    EmusbkDeviceInfo devs[16];                  // as the driver's copy scanned
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) return 0;
    for (int i = 0; i < n; i++) {
        wchar_t k[32];
        EmuHwKeyW(EmuFnv1aHashW(devs[i].instance_id), k, _countof(k));
        if (_wcsicmp(k, hw_key) != 0) continue;
        if (pid) *pid = devs[i].pid;   // the struct's fact, never re-parsed
        wchar_t key[220];
        EmuDeviceSettingsKeyW(devs[i].instance_id, key, _countof(key));
        if (cal) *cal = EmuBoxLatencyCal(key, rate_hz, alts_1ms);
        return 1;
    }
    return 0;
}

// EmuDeviceLatencyInfo as an EmuAggMemberLookup.
static int DeviceLatencyLookup(const wchar_t* hw_key, int rate_hz, int alts_1ms,
                               unsigned int* pid, long* cal, void* /*ctx*/) {
    return EmuDeviceLatencyInfo(hw_key, rate_hz, alts_1ms, pid, cal);
}

void EmuAggregateLatency(const wchar_t* agg_name, int rate_hz, long buffer_frames,
                         int urbs, int alts_1ms, EmuAggMemberLookup lookup, void* ctx,
                         long* in_frames, long* out_frames) {
    *in_frames = *out_frames = 0;
    if (!agg_name || !agg_name[0] || rate_hz <= 0) return;
    if (!lookup) lookup = DeviceLatencyLookup;
    long out_override = 0;
    {
        DWORD v = 0;
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"OutCushionFrames", &v)) {
            out_override = EmuCushionOverride((unsigned long)v);
        }
    }
    wchar_t keys[EMU_AGG_MAX_PAIRS][32];
    const int n = EmuAggregateReadMembers(agg_name, keys, EMU_AGG_MAX_PAIRS);
    // At THIS rate: the boxes' registers may still describe a sync at the
    // rate they idle at.
    // Hardware mode is the master's clock whatever is locked this instant
    // (EmuAggregateClockMaster), so its latency is the master's.
    EmusbkAggSyncView sv;
    EmuAggregateSyncState(agg_name, &sv);
    const int synced = sv.hw_mode && EmusbkAggSyncPossibleAt(rate_hz) &&
                       sv.master >= 0 && sv.master < n;
    if (synced) {
        unsigned int pid = 0;
        long cal = EMU_LATENCY_CAL_NONE;
        (void)lookup(keys[sv.master], rate_hz, alts_1ms, &pid, &cal, ctx);
        EmuAggLatencyFrames(1, rate_hz, buffer_frames, EMUSBK_PID_0404, cal, out_override,
                            urbs, alts_1ms, in_frames, out_frames);
        return;
    }
    long best_in = -1, best_out = -1;
    for (int p = 0; p < n; p++) {
        unsigned int pid = 0;
        long cal = EMU_LATENCY_CAL_NONE;
        if (!lookup(keys[p], rate_hz, alts_1ms, &pid, &cal, ctx) || !pid) continue;
        long i_f = 0, o_f = 0;
        EmuAggLatencyFrames(0, rate_hz, buffer_frames, pid, cal, out_override,
                            urbs, alts_1ms, &i_f, &o_f);
        if (best_in < 0 || i_f + o_f > best_in + best_out) {
            best_in  = i_f;
            best_out = o_f;
        }
    }
    if (best_in < 0) {                  // none connected: the 0404's figures
        EmuAggLatencyFrames(0, rate_hz, buffer_frames, EMUSBK_PID_0404,
                            EMU_LATENCY_CAL_NONE, out_override, urbs, alts_1ms,
                            &best_in, &best_out);
    }
    *in_frames  = best_in;
    *out_frames = best_out;
}
