// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_model.c - the control panel's model: the device and endpoint
// lists, the endpoint slot pool and the name rules, routing persistence
// and what a purge, a rename and a reset do to it, the matrix rules
// (single-source columns, cycles, the one-crystal clash) and the header
// names, the per-device settings and idle defaults, the aggregate
// records, the mixer's stored settings. Presets are emusbk_presets.c.
//
// Moved out of the Win32 panel on 2026-09-12 (docs/macos-plan.md item
// 3c), function by function and unchanged in behaviour: every routine
// here took the panel's state and touched only its model half, so it
// takes the model now. The Windows panel and the Mac control app both
// drive this. No window handle, no Win32: the OS through
// engine/emusbk_os.h, the store through engine/emusbk_settings.h, the
// other processes' published state through the contract.

#include "emusbk_model.h"
#include "../engine/emusbk_settings.h"
#include "../engine/emusbk_contract.h"
#include "../engine/emusbk_engine.h"     // EngineEnumerateDevices
#include "../engine/emusbk_sink_layout.h" // EmuSinkPairText, in the hub's labels
#include "../engine/emusbk_box_settings.h" // an idle box's settings, read as its driver does
#include <stdio.h>
#include <stdlib.h>   // realloc/free: RoutingRowsCollect
#include <string.h>
#include <wchar.h>

// Defaults the device-key materialiser writes for a device it has not
// seen before: the box settings' (engine/emusbk_box_settings.h), the ones
// the ASIO driver opens with and fills a new key with too.
#define EMUSBK_DEFAULT_POLL_US         EMU_BOXSET_DEFAULT_POLL_US
#define EMUSBK_DEFAULT_URBS            EMU_BOXSET_DEFAULT_URBS
#define EMUSBK_DEFAULT_SAMPLE_RATE     EMU_BOXSET_DEFAULT_RATE
#define EMUSBK_DEFAULT_OUT_CHANNELS    EMU_BOXSET_DEFAULT_OUT_CHANNELS
// The mixer bus rate when none is stored, matching the hub's own fallback.
#define EMUSBK_MIXER_DEFAULT_RATE      48000

static void PanelEnsureDword(const wchar_t* key, const wchar_t* name, DWORD default_value) {
    DWORD existing = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, name, &existing)) {
        EmuSettingsSetDword(EMU_SETTINGS_USER, key, name, default_value);
    }
}

void EnsureDeviceKey(const wchar_t* instance_id, const char* family_name_a) {
    if (!instance_id || !instance_id[0]) return;

    // Sanitise the instance ID into a registry-safe key fragment, the
    // exact same way the driver does (see emusbk_asio.cpp).
    wchar_t safe[128];
    size_t  n = 0;
    for (; n < _countof(safe) - 1 && instance_id[n]; n++) {
        wchar_t c = instance_id[n];
        if (c == L'\\' || c == L'/' || c == L':') c = L'_';
        safe[n] = c;
    }
    safe[n] = L'\0';

    wchar_t subkey[256];
    swprintf(subkey, _countof(subkey),
             EMUSBK_REG_DEVICES_FMT_W, safe);

    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, subkey)) {
        return;
    }
    PanelEnsureDword(subkey, L"PreferredBufferFrames", EMUSBK_DEFAULT_BUFFER_FRAMES);
    PanelEnsureDword(subkey, L"UsbPollModeUs",         EMUSBK_DEFAULT_POLL_US);
    PanelEnsureDword(subkey, L"UrbsInFlight",          EMUSBK_DEFAULT_URBS);
    PanelEnsureDword(subkey, L"SampleRate",            EMUSBK_DEFAULT_SAMPLE_RATE);
    PanelEnsureDword(subkey, L"AsymmetricRoundTrip",   0);
    PanelEnsureDword(subkey, L"ForceBufferSize",       0);
    PanelEnsureDword(subkey, L"OutputChannels",        EMUSBK_DEFAULT_OUT_CHANNELS);

    // DeviceName — derived label, rewritten on every enumeration so it
    // stays current with whatever the family-name table says today.
    wchar_t name_w[64] = {0};
    if (family_name_a && family_name_a[0]) {
        EmuAsciiToWide(family_name_a, name_w, _countof(name_w));
    } else {
        wcsncpy_s(name_w, _countof(name_w), L"USB Audio", _TRUNCATE);
    }
    EmuSettingsSetString(EMU_SETTINGS_USER, subkey, L"DeviceName", name_w);
}

// THE MATRIX IS NO LONGER SQUARE, and these exist so that fact has one
// place to live.
//
// An aggregate is a DESTINATION but not yet a source: the mix can be
// routed into it, while `<aggregate> in -> Mixer In` is a later phase.
// So columns grew and rows did not. The count used to be the expression
// `1 + n_virtuals + n_devs_routable` written out at four sites, for both
// axes - which is exactly how a matrix silently stays square when one
// axis is meant to grow.
//
// Aggregate columns sit AFTER the hardware block on purpose. Appending
// keeps every existing `c - 1 - n_virtuals` conversion correct, where
// inserting them between the virtuals and the hardware would have moved
// the hardware indices and touched all twelve of them.
int MatrixRowCount(const EmuModel* m) {
    if (!m) return 1;
    // Square again: an aggregate is a SOURCE as well as a destination,
    // so it has a row too, in the same block and at the same offset.
    return 1 + m->n_virtuals + m->n_devs_routable + m->n_aggregates;
}

// The Vauxes are IN the endpoint block (docs/vaux-plan.md, the
// redesign's step 2: an endpoint like a Vasio), so they need no term of
// their own on either axis.
int MatrixColCount(const EmuModel* m) {
    if (!m) return 1;
    return 1 + m->n_virtuals + m->n_devs_routable + m->n_aggregates;
}

// The last n_vaux entries of virtuals[] (VirtualsEnumerate appends
// them after the bridges and the Vasios).
int MatrixNetColFirst(const EmuModel* m) {
    if (!m) return 1;
    return 1 + m->n_virtuals - m->n_vaux;
}

int MatrixColIsVaux(const EmuModel* m, int c) {
    if (!m) return 0;
    const int first = MatrixNetColFirst(m);
    return c >= first && c < first + m->n_vaux;
}

// Is column `c` an aggregate? Index into m->aggregates via
// c - MatrixAggColFirst(m).
int MatrixAggColFirst(const EmuModel* m) {
    if (!m) return 1;
    return 1 + m->n_virtuals + m->n_devs_routable;
}

int MatrixColIsAggregate(const EmuModel* m, int c) {
    if (!m) return 0;
    const int first = MatrixAggColFirst(m);
    return c >= first && c < first + m->n_aggregates;
}

void RoutingRowKey(EmuModel* m, int row, wchar_t* out, size_t cch) {
    // No row there: the empty key every caller reads as "nothing", as for
    // a row past the last below. A negative one would index virtuals[-2].
    if (row < 0) {
        out[0] = L'\0';
        return;
    }
    if (row == 0) {
        wcsncpy_s(out, cch, L"MixerOut", _TRUNCATE);
        return;
    }
    if (row - 1 < m->n_virtuals) {
        wcsncpy_s(out, cch, m->virtuals[row - 1].name, _TRUNCATE);
        return;
    }
    // Hardware capture row — same stable hash key the hardware COLUMNS use,
    // so a device keeps its routes across replug.
    int dev = row - 1 - m->n_virtuals;
    if (dev >= 0 && dev < m->n_devs_routable) {
        unsigned int h = InstanceIdHash(m->devs[dev].instance_id);
        swprintf(out, cch, EMUSBK_HW_KEY_FMT_W, h);
        return;
    }
    // An AGGREGATE's capture row. Keyed by name like its column, and by
    // the same reasoning: what an aggregate is to the router is a named
    // endpoint whose membership can change underneath it.
    if (MatrixColIsAggregate(m, row)) {
        const int ai = row - MatrixAggColFirst(m);
        swprintf(out, cch, L"agg_%ls", m->aggregates[ai].name);
        return;
    }
    out[0] = L'\0';
}

int RoutingSinkMixGet(EmuModel* m, int col) {
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingColKey(m, col, key, _countof(key));
    if (!key[0]) return 0;
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, ROUTING_SINKMIX_KEY, key, &v)) {
        return 0;
    }
    // Clamped: hand-edited or stale values must not reach the hub as a
    // mix index it would use to pick an accumulator.
    return (v < (DWORD)EMUSBK_MIX_COUNT) ? (int)v : 0;
}

int RoutingSinkPairCount(EmuModel* m, int col) {
    if (!m) return 0;
    if (MatrixColIsAggregate(m, col)) {
        wchar_t members[512];
        if (!AggregateMembersGet(
                m->aggregates[col - MatrixAggColFirst(m)].name,
                members, _countof(members))) {
            return 0;
        }
        return AggregateCount(members);
    }

    // A DEVICE HAS TWO PAIRS WHEN IT IS SET TO FOUR CHANNELS, and one
    // otherwise. The count is what every selector downstream keys off -
    // label, menu, wheel, preset - so this is the only place the rule
    // lives.
    //
    // Read from the device's OWN settings, the same `OutputChannels`
    // its ASIO page writes: there is one mode per device, and the
    // router must not offer a pair the device is not currently in a
    // position to play.
    const int dev = col - 1 - m->n_virtuals;
    if (dev < 0 || dev >= m->n_devs_routable || dev >= EMU_MODEL_MAX_DEVS) return 0;
    DWORD out_ch = 2;
    if (!ReadDeviceDword(m->devs[dev].instance_id, L"OutputChannels",
                         &out_ch) || out_ch != 4) {
        return 0;
    }

    // NO 4-CHANNEL ALT ABOVE 96 kHz - not a S/PDIF limit but the whole
    // mode, so the device runs stereo up there whatever the setting
    // says. Offering 3/4 would label a route that silently plays on
    // 1/2, which is worse than not offering it.
    {
        const DWORD bus = MixerRateEffective(m);
        if (bus > 96000) return 0;
    }
    return 2;
}

int RoutingSinkPairGet(EmuModel* m, int col) {
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingColKey(m, col, key, _countof(key));
    if (!key[0]) return 0;
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, ROUTING_SINKPAIR_KEY, key, &v)) {
        return 0;
    }
    // Clamped to what this aggregate actually HAS. Losing a member must
    // fall back to 1/2 rather than leave a route pointed past the end -
    // the resolver clamps too, and both do it so neither has to trust
    // the other.
    const int n = RoutingSinkPairCount(m, col);
    return (n > 0 && (int)v < n) ? (int)v : 0;
}

void RoutingSinkPairSet(EmuModel* m, int col, int pair) {
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingColKey(m, col, key, _countof(key));
    if (!key[0]) return;
    const int n = RoutingSinkPairCount(m, col);
    if (pair < 0 || (n > 0 && pair >= n)) pair = 0;
    if (!EmuSettingsSetDword(EMU_SETTINGS_USER, ROUTING_SINKPAIR_KEY, key, (DWORD)pair)) {
        return;
    }
    // One pair chosen is one pair played: the mixer's other ticks go.
    EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_SINKPAIRS_W, key);
    // The supervisor re-reads this on its tick; the nudge is what makes
    // that tick happen NOW rather than up to half a second later. Its
    // source-side twin already had one, which is exactly how a pair of
    // functions this similar comes to behave differently.
    if (m->hub_api.nudge) m->hub_api.nudge();
}

unsigned RoutingSinkPairMaskGet(EmuModel* m, int col) {
    const unsigned one = 1u << RoutingSinkPairGet(m, col);
    if (!m || !MatrixColIsAggregate(m, col)) return one;
    const int n = RoutingSinkPairCount(m, col);
    if (n < 1 || n > 31) return one;
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingColKey(m, col, key, _countof(key));
    DWORD v = 0;
    if (!key[0] || !EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_SINKPAIRS_W, key, &v)) {
        return one;
    }
    // Clamped to the members there ARE, as the sink pair is: a member that
    // left takes its tick with it.
    return (one | (unsigned)v) & ((1u << n) - 1u);
}

void RoutingSinkPairMaskSet(EmuModel* m, int col, unsigned mask) {
    if (!m || !MatrixColIsAggregate(m, col)) return;
    const int n = RoutingSinkPairCount(m, col);
    if (n < 1 || n > 31) return;
    mask &= (1u << n) - 1u;
    if (!mask) return;                     // a route lands somewhere
    int low = 0;
    while (!(mask & (1u << low))) low++;
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingColKey(m, col, key, _countof(key));
    if (!key[0]) return;
    // The ticks FIRST, then the sink pair, then one nudge: the hub ORs the
    // sink pair into the ticks, so a tick that reads between the two writes
    // plays one pair too many for that tick, never one too few.
    if (mask == (1u << low)) {
        EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_SINKPAIRS_W, key);
    } else {
        EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_SINKPAIRS_W, key, (DWORD)mask);
    }
    EmuSettingsSetDword(EMU_SETTINGS_USER, ROUTING_SINKPAIR_KEY, key, (DWORD)low);
    if (m->hub_api.nudge) m->hub_api.nudge();
}

// The same three, for the SOURCE side. Keyed by the ROW - which is the
// same string as the column for an aggregate, since both blocks share
// the layout, but asked of the row so the intent is readable.
// How many pairs a row offers as a SOURCE.
//
// Not the sink count under another name, which is what this used to
// delegate to. An aggregate reads and writes the same number of pairs,
// but a DEVICE need not: the 0204 has four outputs and two inputs, so
// asking the output question about its row would offer a 3/4 capture
// that does not exist.
//
// Only the 0404 exposes four capture channels, and only in 4-channel
// mode. Same rule the driver applies (`supports_4ch_in && out >= 4`)
// and the same PID test the Channels column uses - read from the
// instance id, because a friendly name can be renamed and gains an
// ordinal on a duplicate.
int RoutingSrcPairCount(EmuModel* m, int row) {
    if (!m) return 0;
    if (MatrixColIsAggregate(m, row)) return RoutingSinkPairCount(m, row);

    const int dev = row - 1 - m->n_virtuals;
    if (dev < 0 || dev >= m->n_devs_routable || dev >= EMU_MODEL_MAX_DEVS) return 0;

    DWORD out_ch = 2;
    if (!ReadDeviceDword(m->devs[dev].instance_id, L"OutputChannels",
                         &out_ch) || out_ch != 4) {
        return 0;
    }
    // The device's OWN model, from enumeration. A substring test for
    // "PID_3F04" on the instance id stopped working when identities
    // stopped being devnodes (engine/emusbk_identity.h) - on Linux the
    // 0404 is "emu~serial~E-MU-9B-3F04-..." and contains no "PID_".
    {
        const EmuDeviceCaps* caps = EmuDeviceCapsForPid(m->devs[dev].pid);
        if (!caps || !caps->supports_4ch_in) return 0;
    }
    if (MixerRateEffective(m) > 96000) return 0;   // no 4-channel alt up there
    return 2;
}

int RoutingSrcPairGet(EmuModel* m, int row) {
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingRowKey(m, row, key, _countof(key));
    if (!key[0]) return 0;
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, ROUTING_SRCPAIR_KEY, key, &v)) {
        return 0;
    }
    const int n = RoutingSrcPairCount(m, row);
    return (n > 0 && (int)v < n) ? (int)v : 0;
}

void RoutingSrcPairSet(EmuModel* m, int row, int pair) {
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingRowKey(m, row, key, _countof(key));
    if (!key[0]) return;
    const int n = RoutingSrcPairCount(m, row);
    if (pair < 0 || (n > 0 && pair >= n)) pair = 0;
    if (!EmuSettingsSetDword(EMU_SETTINGS_USER, ROUTING_SRCPAIR_KEY, key, (DWORD)pair)) {
        return;
    }
    if (m->hub_api.nudge) m->hub_api.nudge();
}

void RoutingSinkMixSet(EmuModel* m, int col, int mix) {
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    RoutingColKey(m, col, key, _countof(key));
    if (!key[0]) return;
    if (mix < 0 || mix >= EMUSBK_MIX_COUNT) mix = 0;
    EmuSettingsSetDword(EMU_SETTINGS_USER, ROUTING_SINKMIX_KEY, key, (DWORD)mix);
}

void RoutingColKey(EmuModel* m, int col, wchar_t* out, size_t cch) {
    if (col < 0) {   // no column there: see RoutingRowKey
        out[0] = L'\0';
        return;
    }
    if (col == 0) {
        wcsncpy_s(out, cch, L"MixerIn", _TRUNCATE);
        return;
    }
    int nv = m->n_virtuals;
    if (col - 1 < nv) {
        // Virtual-input column - key by the virtual's name, prefixed so it
        // can't collide with a hardware "hw_" key.
        swprintf(out, cch, L"vin_%ls", m->virtuals[col - 1].name);
        return;
    }
    int dev = col - 1 - nv;
    if (dev >= 0 && dev < m->n_devs_routable) {
        unsigned int h = InstanceIdHash(m->devs[dev].instance_id);
        swprintf(out, cch, EMUSBK_HW_KEY_FMT_W, h);
        return;
    }
    // Aggregate destination. Keyed by NAME like a virtual rather than by
    // a device hash, because that is what an aggregate IS to the router -
    // a named endpoint whose membership can change underneath it. The
    // hub resolves the name to its clock master when it drives it.
    if (MatrixColIsAggregate(m, col)) {
        const int ai = col - MatrixAggColFirst(m);
        swprintf(out, cch, L"agg_%ls", m->aggregates[ai].name);
        return;
    }
    // A VAUX is in the virtual block above: `vin_<name>`, as a Vasio.
    out[0] = L'\0';
}

void RoutingLoadAll(EmuModel* m) {
    memset(m->routing, 0, sizeof(m->routing));
    int n_rows = MatrixRowCount(m);
    int n_cols = MatrixColCount(m);
    for (int r = 0; r < n_rows; r++) {
        wchar_t row_key[EMUSBK_ROUTE_KEY_CCH];
        RoutingRowKey(m, r, row_key, _countof(row_key));
        if (!row_key[0]) continue;

        wchar_t full[200];
        swprintf(full, _countof(full),
                 EMUSBK_REG_ROUTING_FMT_W, row_key);
        {
            EmuSettingsKey probe;
            if (!EmuSettingsOpen(EMU_SETTINGS_USER, full, &probe)) continue;   // no such row
            EmuSettingsClose(&probe);
        }

        for (int c = 0; c < n_cols; c++) {
            wchar_t col_key[EMUSBK_ROUTE_KEY_CCH];
            RoutingColKey(m, c, col_key, _countof(col_key));
            if (!col_key[0]) continue;

            DWORD val = 0;
            if (EmuSettingsGetDword(EMU_SETTINGS_USER, full, col_key, &val)) {
                // Preserve 2 (suspended); anything else is on/off.
                m->routing[r][c] = (unsigned char)(val == 2 ? 2 : (val ? 1 : 0));
            }
        }
    }

    // The old MIGRATION that dropped every `device in -> virtual` cell is
    // GONE, along with the rule it enforced. Those routes are legal again
    // and the hub carries them, so deleting them on load would now be
    // destroying the user's configuration. routing_dropped stays for the
    // single-source repair below, which is still real.

    // Enforce the single-source rule on every DESTINATION column, for the
    // same reason.
    //
    // Clicking a cell evicts the previous holder of that column, so the
    // rule is enforced at the point of EDIT — but the store is shared
    // with consumers (the hub, the ASIO driver) that read it directly and
    // trust it. Anything that writes the keys without going through a
    // click — a hand edit, a config restored from a build that predates
    // the rule, a crash between the two writes of an eviction — can leave
    // two sources on one column.
    //
    // The failure that produces is the worst kind: the consumer resolves
    // the column by enumerating registry values and takes the first
    // match, so one source silently wins, the other is ignored, and
    // enumeration order is not guaranteed stable between runs. The
    // symptom is silence with no error, indistinguishable from a routing
    // bug in perfectly good code.
    //
    // Column 0 (Mixer In) is deliberately excluded: it is a multi-source
    // SUM, not a radio, so several rows feeding it is correct.
    for (int c = 1; c < n_cols; c++) {
        int kept = 0;
        for (int r = 0; r < n_rows; r++) {
            if (!m->routing[r][c]) continue;
            if (!kept) { kept = 1; continue; }
            m->routing[r][c] = 0;
            RoutingSaveCell(m, r, c, 0);
        }
    }
}

// Persist a single (row, col) cell. Called per click so the user's
// state survives a panel crash / abrupt close — no "save on close"
// to forget.
void RoutingSaveCell(EmuModel* m, int row, int col, int checked) {
    wchar_t row_key[EMUSBK_ROUTE_KEY_CCH], col_key[EMUSBK_ROUTE_KEY_CCH];
    RoutingRowKey(m, row, row_key, _countof(row_key));
    RoutingColKey(m, col, col_key, _countof(col_key));
    if (!row_key[0] || !col_key[0]) return;

    wchar_t full[200];
    swprintf(full, _countof(full),
             EMUSBK_REG_ROUTING_FMT_W, row_key);
    // 0 = off, 1 = live, 2 = ticked but SUSPENDED by a device rate clash
    // (MatrixSyncSuspended). Everything downstream tests for exactly 1,
    // so a 2 is off to the hub and the ASIO driver while staying visible
    // in the matrix as a route the user asked for.
    EmuSettingsSetDword(EMU_SETTINGS_USER, full, col_key, (DWORD)checked);
}

// ---------------------------------------------------------------------
// Live sample rate a virtual endpoint is publishing, and whether a host
// has it streaming. Read from the endpoint's OWN shared mapping rather
// than from hub status, because the hub only reports routes that are
// ACTIVE - and the whole point here is to judge a route we suspended.
//
// EmuVirtualSharedState is APPEND-ONLY and sample_rate / streaming are
// its first two fields, so reading the head of the view stays valid
// across versions. The panel deliberately keeps no mirror of the rest.
// Returns 0 when no host has the endpoint open.
static int VirtualLiveRate(const wchar_t* name, int* streaming) {
    if (streaming) *streaming = 0;
    if (!name || !name[0]) return 0;
    char map[80];
    EmuVirtualStateMapNameA(name, map, sizeof(map));
    EmuShm h;
    if (!EmuShmOpen(&h, map, 0)) return 0;
    int rate = 0;
    // The header only, by field name rather than by LONG index, and
    // every value through the contract's read rules.
    const EmuVirtualSharedState* v = (const EmuVirtualSharedState*)
        EmuShmMap(&h, offsetof(EmuVirtualSharedState, ring), 0);
    if (v) {
        rate = EmuReadRate(v->sample_rate);
        if (streaming) *streaming = EmuReadFlag(v->streaming);
    }
    EmuShmClose(&h);
    return rate;
}

// Live state of an AGGREGATE, read from the shared block of its FIRST
// pair — the one that also carries the endpoint's stream claim.
//
// Pair 0 answers for the whole endpoint because one thread publishes
// every pair in one call: they cannot disagree about streaming, rate or
// buffer. Reading them all and hoping they matched would only invent a
// way for the row to flicker.
//
// The first three LONGs of EmuVirtualSharedState are sample_rate,
// streaming and buffer_frames, and that struct is APPEND-ONLY, so the
// head of the view stays valid across versions.
int AggregateLiveState(const wchar_t* name, int* streaming,
                              int* buffer_frames, DWORD* host_pid) {
    if (streaming)     *streaming = 0;
    if (buffer_frames) *buffer_frames = 0;
    if (host_pid)      *host_pid = 0;
    if (!name || !name[0]) return 0;
    wchar_t ring[100];
    swprintf(ring, _countof(ring), L"%ls#0", name);
    char map[80];
    EmuVirtualStateMapNameA(ring, map, sizeof(map));
    EmuShm h;
    if (!EmuShmOpen(&h, map, 0)) return 0;
    int rate = 0;
    // The header only - APPEND-ONLY in the DLL, so reading it stays
    // valid across versions - by field name rather than by LONG index,
    // and every value through the contract's read rules.
    const EmuVirtualSharedState* v = (const EmuVirtualSharedState*)
        EmuShmMap(&h, offsetof(EmuVirtualSharedState, ring), 0);
    if (v) {
        rate = EmuReadRate(v->sample_rate);
        if (streaming)     *streaming     = EmuReadFlag(v->streaming);
        if (buffer_frames) *buffer_frames = EmuReadBufferFrames(v->buffer_frames);
        // owner_pid is the STREAM claim and is released on stop();
        // open_pid survives while a host merely has it open. Prefer the
        // streamer, fall back to the holder - the same order the device
        // rows use, so "in use by" means one thing across the list.
        if (host_pid) {
            const LONG owner = EmuReadPid(v->owner_pid);
            *host_pid = (DWORD)(owner ? owner : EmuReadPid(v->open_pid));
        }
    }
    EmuShmClose(&h);
    return rate;
}

int AggregatePairStats(const wchar_t* agg_name, int pair,
                              AggPairStatsView* out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    wchar_t ring[100];
    swprintf(ring, _countof(ring), L"%ls#%d", agg_name, pair);
    char map[80];
    // The same name the aggregate endpoint publishes under
    // (EmuAggPairStatsMapNameA, windows/shared/emusbk_aggregate_cfg.cpp);
    // spelled here because the model links no platform library.
    snprintf(map, sizeof(map), "Local\\emusbk_agg_stats_v1_%08x", InstanceIdHash(ring));
    EmuShm h;
    if (!EmuShmOpen(&h, map, 0)) return 0;
    const AggPairStatsView* v = (const AggPairStatsView*)
        EmuShmMap(&h, sizeof(AggPairStatsView), 0);
    int ok = 0;
    if (v) {
        *out = *v;
        // The endpoint's and the hub's claims, for display arithmetic
        // (min/max of the ages): counters non-negative, flags 0/1. The
        // ppm figure is signed and printed raw.
        out->in_age        = EmuReadCounter(out->in_age);
        out->in_starves    = EmuReadCounter(out->in_starves);
        out->in_live       = EmuReadFlag(out->in_live);
        out->out_avail     = EmuReadCounter(out->out_avail);
        out->out_queue     = EmuReadCounter(out->out_queue);
        out->out_underruns = EmuReadCounter(out->out_underruns);
        out->out_live      = EmuReadFlag(out->out_live);
        ok = 1;
    }
    EmuShmClose(&h);
    return ok;
}

// The mixer bus rate, which is the rate the hub clocks any device it
// captures from.
int MixerBusRateHz(void) {
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"Rate", &v)) {
        return 48000;                    // the hub's own fallback
    }
    return EmuRateId((int)v) >= 0 ? (int)v : 48000;
}

// The name for a hw_ routing key: the device's name as the panel shows it
// ("0404 (2)", or what it was renamed to), or the key itself when none
// matches.
void ModelHwKeyName(const EmuModel* m, const wchar_t* key, wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = 0;
    if (!key || !key[0]) return;
    for (int i = 0; m && i < m->n_devs && i < EMU_MODEL_MAX_DEVS; i++) {
        wchar_t k[32];
        swprintf(k, _countof(k), EMUSBK_HW_KEY_FMT_W,
                 InstanceIdHash(m->devs[i].instance_id));
        if (_wcsicmp(k, key) == 0) {
            wcsncpy_s(out, cch, m->dev_label[i], _TRUNCATE);
            return;
        }
    }
    wcsncpy_s(out, cch, key, _TRUNCATE);
}

// ---- A box renamed in the panel ---------------------------------------
//
// The panel's own name for a box, and nobody else's. The hub labels its
// rows, its members and its mixer strips with the box's own name
// (engine/emusbk_devname.h) and keys strips and stored settings by it;
// the ASIO driver and every DAW list it as "ASIO 0404 (2) (emusbk)". A
// name that reached any of those would orphan a fader or a DAW project.
// So the rename lives in dev_label[] and in a store only the panel reads,
// and the hub's text is translated for display (ModelShownLabel) - never
// the other way round.
//
// Kept by hw_ key, so it follows the box and not a socket, the same
// identity the routing uses; Forget device drops it with the rest.

// Is `name` what a box of any model is called by its own number -
// "0404 (3)"? Each is taken: the next box plugged in may get it.
static int NameIsABoxName(const wchar_t* name) {
    static const unsigned pids[] = { 0x3F02u, 0x3F04u, 0x3F0Au, 0x3F19u };
    for (size_t p = 0; p < sizeof(pids) / sizeof(pids[0]); p++) {
        for (int n = 1; n <= EMUSBK_DEV_NUMBER_MAX; n++) {
            wchar_t dn[EMUSBK_DEV_NAME_CCH];
            EmuDeviceNameW(pids[p], n, dn, EMUSBK_DEV_NAME_CCH);
            if (_wcsicmp(name, dn) == 0) return 1;
        }
    }
    return 0;
}

// `in` without the spaces around it, into out[cch]. 0 when it does not fit.
static int DeviceLabelTrim(const wchar_t* in, wchar_t* out, size_t cch) {
    if (!out || !cch) return 0;
    out[0] = L'\0';
    if (!in) return 1;
    while (*in == L' ' || *in == L'\t') in++;
    size_t len = wcslen(in);
    while (len > 0 && (in[len - 1] == L' ' || in[len - 1] == L'\t')) len--;
    if (len >= cch) return 0;
    wmemcpy(out, in, len);
    out[len] = L'\0';
    return 1;
}

static void DeviceLabelValueName(const wchar_t* instance_id, wchar_t* out, size_t cch) {
    swprintf(out, cch, EMUSBK_HW_KEY_FMT_W, InstanceIdHash(instance_id));
}

// The name stored for a box, into out[cch]; 1 when there is one. A value
// the rules would refuse now (edited by hand) counts as none.
static int DeviceLabelStored(const wchar_t* instance_id, wchar_t* out, size_t cch) {
    if (!out || !cch) return 0;
    out[0] = L'\0';
    if (!instance_id || !instance_id[0]) return 0;
    wchar_t vn[32], got[80];
    DeviceLabelValueName(instance_id, vn, _countof(vn));
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W, vn,
                              got, _countof(got))) return 0;
    const size_t len = wcslen(got);
    if (len == 0 || len > EMU_DEV_LABEL_MAX) return 0;
    for (size_t k = 0; k < len; k++) if (got[k] < 0x20) return 0;
    wcsncpy_s(out, cch, got, _TRUNCATE);
    return 1;
}

int DeviceLabelsShowOriginal(void) {
    DWORD v = 0;
    return EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W,
                               EMU_DEV_LABEL_SHOW_ORIGINAL, &v) && v != 0;
}

int DeviceLabelsSetShowOriginal(int on) {
    return EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W,
                               EMU_DEV_LABEL_SHOW_ORIGINAL, on ? 1u : 0u);
}

void DeviceLabelGet(const EmuModel* m, int dev, wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    if (!m || dev < 0 || dev >= m->n_devs) return;
    if (!DeviceLabelStored(m->devs[dev].instance_id, out, cch)) {
        wcsncpy_s(out, cch, m->dev_name[dev], _TRUNCATE);
    }
}

// dev_label[i]: what the panel shows - the stored name, else the box's
// own; the box's own always while "Show original names" is ticked.
static void DeviceLabelLoad(EmuModel* m, int i, int show_original) {
    if (show_original ||
        !DeviceLabelStored(m->devs[i].instance_id, m->dev_label[i], EMUSBK_DEV_NAME_CCH)) {
        wcsncpy_s(m->dev_label[i], EMUSBK_DEV_NAME_CCH, m->dev_name[i], _TRUNCATE);
    }
}

int DeviceLabelCheck(const EmuModel* m, int dev, const wchar_t* name) {
    if (!m || dev < 0 || dev >= m->n_devs) return EMU_NAME_EMPTY;
    wchar_t t[80];
    if (!DeviceLabelTrim(name, t, _countof(t))) return EMU_NAME_TOO_LONG;
    // Empty, or the box's own name: back to that name. Always allowed.
    if (!t[0] || _wcsicmp(t, m->dev_name[dev]) == 0) return EMU_NAME_OK;
    const size_t len = wcslen(t);
    if (len > EMU_DEV_LABEL_MAX) return EMU_NAME_TOO_LONG;
    for (size_t k = 0; k < len; k++) {
        if (t[k] < 0x20) return EMU_NAME_BAD_CHAR;
    }
    // The matrix's own Mixer row and column, the store's keys, and any
    // box's own name - another box's, or one the next box would get.
    if (_wcsicmp(t, L"Mixer") == 0 || _wcsicmp(t, L"MixerOut") == 0 ||
        _wcsicmp(t, L"MixerIn") == 0 || _wcsnicmp(t, L"hw_", 3) == 0 ||
        NameIsABoxName(t)) {
        return EMU_NAME_RESERVED;
    }
    // Another box's name in the panel - the stored one, not dev_label[],
    // which is the box's own while "Show original names" is ticked.
    for (int i = 0; i < m->n_devs && i < EMU_MODEL_MAX_DEVS; i++) {
        if (i == dev) continue;
        if (_wcsicmp(t, m->dev_name[i]) == 0) return EMU_NAME_RESERVED;
        wchar_t other[EMUSBK_DEV_NAME_CCH];
        DeviceLabelGet(m, i, other, _countof(other));
        if (_wcsicmp(t, other) == 0) return EMU_NAME_DUPLICATE;
    }
    // An endpoint's or an aggregate's: the matrix would show two headers
    // alike.
    for (int i = 0; i < m->n_virtuals; i++) {
        if (_wcsicmp(t, m->virtuals[i].name) == 0) return EMU_NAME_DUPLICATE;
    }
    for (int i = 0; i < m->n_aggregates; i++) {
        if (_wcsicmp(t, m->aggregates[i].name) == 0) return EMU_NAME_DUPLICATE;
    }
    return EMU_NAME_OK;
}

int DeviceLabelSet(const EmuModel* m, int dev, const wchar_t* name) {
    if (DeviceLabelCheck(m, dev, name) != EMU_NAME_OK) return 0;
    if (!m->devs[dev].instance_id[0]) return 0;
    wchar_t t[80], vn[32];
    DeviceLabelTrim(name, t, _countof(t));
    DeviceLabelValueName(m->devs[dev].instance_id, vn, _countof(vn));
    if (!t[0] || _wcsicmp(t, m->dev_name[dev]) == 0) {
        return EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W, vn);
    }
    return EmuSettingsSetString(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W, vn, t);
}

void DeviceLabelForget(const wchar_t* instance_id) {
    if (!instance_id || !instance_id[0]) return;
    wchar_t vn[32];
    DeviceLabelValueName(instance_id, vn, _countof(vn));
    EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W, vn);
}

// ---- output delay (see the header) ----------------------------------

double OutDelaySpeedOfSound(int temp_c10) {
    return 331.3 + 0.606 * ((double)temp_c10 / 10.0);
}

unsigned long OutDelayUsForMm(unsigned long mm, int temp_c10) {
    const double us = (double)mm * 1000.0 / OutDelaySpeedOfSound(temp_c10);
    return us >= (double)EMU_DELAY_MAX_US_MODEL ? EMU_DELAY_MAX_US_MODEL
                                                : (unsigned long)(us + 0.5);
}

unsigned long OutDelayMmForUs(unsigned long us, int temp_c10) {
    return (unsigned long)((double)us * OutDelaySpeedOfSound(temp_c10) / 1000.0 + 0.5);
}

static void OutDelayBoxKey(const wchar_t* hw_key, wchar_t* out, size_t cch) {
    swprintf(out, cch, L"%ls\\%ls", EMUSBK_REG_OUTDELAY_W, hw_key);
}

int OutDelayGet(const wchar_t* hw_key, int* mode, unsigned long* value,
                unsigned long* applied_us) {
    if (mode)       *mode = EMU_DELAY_MODE_TIME;
    if (value)      *value = 0;
    if (applied_us) *applied_us = 0;
    if (!hw_key || !hw_key[0]) return 0;
    wchar_t key[160];
    OutDelayBoxKey(hw_key, key, _countof(key));
    DWORD m = 0, v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"Mode", &m) ||
        !EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"Value", &v)) {
        return 0;
    }
    if (mode)       *mode = (m <= EMU_DELAY_MODE_LISTENER) ? (int)m : EMU_DELAY_MODE_TIME;
    if (value)      *value = v;
    if (applied_us) *applied_us = OutDelayAppliedUs(hw_key);
    return 1;
}

unsigned long OutDelayAppliedUs(const wchar_t* hw_key) {
    if (!hw_key || !hw_key[0]) return 0;
    DWORD us = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, hw_key, &us)) return 0;
    return us > EMU_DELAY_MAX_US_MODEL ? EMU_DELAY_MAX_US_MODEL : (unsigned long)us;
}

int OutDelayImperial(void) {
    DWORD v = 0;
    return EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, L"Units", &v) && v == 1;
}

void OutDelaySetImperial(int imperial) {
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, L"Units", imperial ? 1 : 0);
}

int OutDelayTempC10(void) {
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, L"TempC10", &v)) {
        return EMU_DELAY_TEMP_DEFAULT;
    }
    // Stored two's complement (a DWORD), decoded without a signed cast.
    const int t = (v & 0x80000000u) ? -(int)((~v) + 1u) : (int)v;
    return (t < EMU_DELAY_TEMP_MIN || t > EMU_DELAY_TEMP_MAX) ? EMU_DELAY_TEMP_DEFAULT : t;
}

void OutDelaySetTempC10(EmuModel* m, int temp_c10) {
    if (temp_c10 < EMU_DELAY_TEMP_MIN) temp_c10 = EMU_DELAY_TEMP_MIN;
    if (temp_c10 > EMU_DELAY_TEMP_MAX) temp_c10 = EMU_DELAY_TEMP_MAX;
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, L"TempC10",
                        (DWORD)temp_c10);          // modulo 2^32: two's complement
    OutDelayRecompute(m);
}

// Every box with a setting, its applied figure written beside it. LISTENER
// boxes are aligned on the farthest of them; one alone gets 0.
void OutDelayRecompute(EmuModel* m) {
    enum { MAXB = 64 };
    wchar_t keys[MAXB][40];
    int     modes[MAXB];
    DWORD   vals[MAXB];
    int     n = 0;
    EmuSettingsKey h;
    if (EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, &h)) {
        for (unsigned i = 0; n < MAXB; i++) {
            if (!EmuSettingsEnumSubkey(&h, i, keys[n], _countof(keys[0]))) break;
            if (wcsncmp(keys[n], L"hw_", 3) != 0) continue;
            unsigned long v = 0;
            int md = 0;
            if (!OutDelayGet(keys[n], &md, &v, NULL)) continue;
            modes[n] = md;
            vals[n]  = (DWORD)v;
            n++;
        }
        EmuSettingsClose(&h);
    }
    const int temp = OutDelayTempC10();
    DWORD far_mm = 0;
    for (int i = 0; i < n; i++) {
        if (modes[i] == EMU_DELAY_MODE_LISTENER && vals[i] > far_mm) far_mm = vals[i];
    }
    for (int i = 0; i < n; i++) {
        unsigned long us = 0;
        switch (modes[i]) {
        case EMU_DELAY_MODE_DISTANCE: us = OutDelayUsForMm(vals[i], temp); break;
        case EMU_DELAY_MODE_LISTENER: us = OutDelayUsForMm(far_mm - vals[i], temp); break;
        default:
            us = vals[i] > EMU_DELAY_MAX_US_MODEL ? EMU_DELAY_MAX_US_MODEL : vals[i];
            break;
        }
        EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, keys[i], (DWORD)us);
    }
    if (m && m->hub_api.nudge) m->hub_api.nudge();
}

void OutDelaySet(EmuModel* m, const wchar_t* hw_key, int mode, unsigned long value) {
    if (!hw_key || wcsncmp(hw_key, L"hw_", 3) != 0) return;
    if (mode < EMU_DELAY_MODE_TIME || mode > EMU_DELAY_MODE_LISTENER) mode = EMU_DELAY_MODE_TIME;
    if (mode == EMU_DELAY_MODE_TIME && value > EMU_DELAY_MAX_US_MODEL) value = EMU_DELAY_MAX_US_MODEL;
    wchar_t key[160];
    OutDelayBoxKey(hw_key, key, _countof(key));
    EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"Mode", (DWORD)mode);
    EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"Value", (DWORD)value);
    OutDelayRecompute(m);
}

void OutDelayClearAll(EmuModel* m) {
    // Collected first: deleting while enumerating shifts the indices.
    enum { MAXB = 64 };
    wchar_t keys[MAXB][40];
    int n = 0;
    EmuSettingsKey h;
    if (EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, &h)) {
        for (unsigned i = 0; n < MAXB; i++) {
            if (!EmuSettingsEnumSubkey(&h, i, keys[n], _countof(keys[0]))) break;
            if (wcsncmp(keys[n], L"hw_", 3) == 0) n++;
        }
        EmuSettingsClose(&h);
    }
    for (int i = 0; i < n; i++) {
        wchar_t key[160];
        OutDelayBoxKey(keys[i], key, _countof(key));
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
        EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, keys[i]);
    }
    if (m && m->hub_api.nudge) m->hub_api.nudge();
}

void OutDelayClear(EmuModel* m, const wchar_t* hw_key) {
    if (!hw_key || !hw_key[0]) return;
    wchar_t key[160];
    OutDelayBoxKey(hw_key, key, _countof(key));
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
    EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, hw_key);
    OutDelayRecompute(m);
}

// One label, no list. Which box's own name the label starts with, and
// only where the hub's decoration follows it - "", " DST", " DST 1/2",
// " DST 3/4", " SRC", " (absent)" - so an aggregate called "0404 (1) rig"
// is left alone. The longest such name wins: a slot from before numbers
// may name a box "0404 USB" beside a "0404 USB (2)".
static void ModelShownOne(const EmuModel* m, const wchar_t* s, size_t len,
                          wchar_t* out, size_t cch) {
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; m && i < m->n_devs && i < EMU_MODEL_MAX_DEVS; i++) {
        const size_t nl = wcslen(m->dev_name[i]);
        if (!nl || nl > len || nl <= best_len) continue;
        if (_wcsnicmp(s, m->dev_name[i], nl) != 0) continue;
        const wchar_t* rest = s + nl;
        const size_t   rl   = len - nl;
        int ok = (rl == 0);
        if (!ok) {
            static const wchar_t* kDeco[] = { L" DST", L" SRC", L" (absent)" };
            for (size_t d = 0; !ok && d < sizeof(kDeco) / sizeof(kDeco[0]); d++) {
                ok = (wcslen(kDeco[d]) == rl && _wcsnicmp(rest, kDeco[d], rl) == 0);
            }
            for (int p = 0; !ok && p < 2; p++) {
                wchar_t dp[24];
                swprintf(dp, _countof(dp), L" DST %ls", EmuSinkPairText(p));
                ok = (wcslen(dp) == rl && _wcsnicmp(rest, dp, rl) == 0);
            }
        }
        if (ok) { best = i; best_len = nl; }
    }
    out[0] = L'\0';
    if (best >= 0) {
        wcsncpy_s(out, cch, m->dev_label[best], _TRUNCATE);
        s   += best_len;
        len -= best_len;
    }
    // The rest - or all of it - cut to fit, never past `len`: `s` is a
    // piece of a longer list.
    size_t o = wcslen(out);
    if (o + 1 >= cch) return;
    const size_t n = (len < cch - 1 - o) ? len : cch - 1 - o;
    wmemcpy(out + o, s, n);
    out[o + n] = L'\0';
}

void ModelShownLabel(const EmuModel* m, const wchar_t* hub_label, wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    if (!hub_label) return;
    // dest_all_names is the hub's ", " list; each piece is one label.
    // Joined back with the same ", ", so text that names no box comes
    // out exactly as it went in.
    const wchar_t* p = hub_label;
    for (;;) {
        const wchar_t* e = wcsstr(p, L", ");
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        wchar_t one[EMUSBK_DEV_NAME_CCH + 80];
        ModelShownOne(m, p, len, one, _countof(one));
        wcsncat_s(out, cch, one, _TRUNCATE);
        if (!e) break;
        wcsncat_s(out, cch, L", ", _TRUNCATE);
        p = e + 2;
    }
}

// Is the bus FOLLOWING an externally clocked sink (EmuBusRateFollow, in the
// hub)? The rate it runs at, with the device's name in `from` (may be NULL),
// or 0 when the bus is on the stored setting or no hub status is to hand.
// The hub decides; this only reads what it published.
int MixerRateFollowed(const EmuModel* m, wchar_t* from, size_t cch) {
    if (from && cch) from[0] = 0;
    if (!m || !m->hub_valid || !m->hub.bus_rate_from_hw_key[0]) return 0;
    if (!MixerRateIsValid((DWORD)m->hub.bus_rate_hz)) return 0;
    if (from && cch) ModelHwKeyName(m, m->hub.bus_rate_from_hw_key, from, cch);
    return m->hub.bus_rate_hz;
}

// The rate the bus RUNS at: a followed sink's, else the stored setting.
// For every rule that depends on the running rate (the 4-channel pairs);
// the Mixer page's own setting is MixerRateGet.
DWORD MixerRateEffective(const EmuModel* m) {
    const int f = MixerRateFollowed(m, NULL, 0);
    return f > 0 ? (DWORD)f : MixerRateGet();
}

// The device a cell touches, or -1. Both directions map to one device:
//   virtual row x hw column  -> playback
//   hw row x Mixer column    -> capture
int MatrixCellDevice(EmuModel* m, int r, int c, int* is_playback) {
    if (!m) return -1;
    const int nv = m->n_virtuals;
    if (is_playback) *is_playback = 0;
    if (r >= 1 && r - 1 < nv && c - 1 - nv >= 0 && c - 1 - nv < m->n_devs_routable) {
        if (is_playback) *is_playback = 1;
        return c - 1 - nv;
    }
    // Capture row: into the mixer (c == 0) or straight into a virtual.
    if (r - 1 - nv >= 0 && r - 1 - nv < m->n_devs_routable && c - 1 < nv) {
        return r - 1 - nv;
    }
    return -1;
}

// A cell is FORBIDDEN (drawn grey, ignores clicks) when it would express
// an illegal route. Carved out of the Windows panel 2026-09-15 so the Qt
// app reads the same rule rather than a second copy of it - a matrix that
// disagrees with the panel about what is legal is a bug nobody can see
// until a route silently does nothing.
//
//   - Mixer Out x Mixer In: the one recursive mixer route.
//   - A virtual's output row x its OWN input column: a self-loop.
//   - Hardware capture row x hardware playback column: device-to-device
//     routing has no engine to carry it - no process hosts that path.
//   - An AGGREGATE may meet the mixer, or a virtual or bridge, on either
//     axis; never hardware and never another aggregate, which is the
//     same device-to-device shape. Decided FIRST, before the device
//     mapping below, because an aggregate column sits past the hardware
//     block and `c - 1 - n_virtuals` would run off the routable devices.
//   - A device inside an aggregate is not in the matrix at all: it was
//     handed over whole, both interfaces, so a row or column here would
//     be a second way to address one piece of hardware under different
//     claim rules.
//
// A device's capture reaching a virtual directly, and a virtual driving
// a device's playback, are both LEGAL: the crystal conflict they can
// create is arbitrated by holding one cell of the clashing pair
// (MatrixDeviceClash), not by banning a direction.
int MatrixCellForbidden(const EmuModel* m, int r, int c) {
    int nv, dev_r, dev_c;
    if (!m) return 1;
    nv = m->n_virtuals;

    if (r == 0 && c == 0) return 1;

    // A VAUX is an endpoint like a Vasio (docs/vaux-plan.md, the
    // redesign's step 2). What it RECEIVES goes straight into a box (step
    // 2b: the hub plays its ring there, at its rate), but not yet into an
    // AGGREGATE, which would have to drive every member for the clock as
    // the other routes into one do. Decided before the aggregate block,
    // which would otherwise allow it as it allows a Vasio.
    if (r >= 1 && MatrixColIsVaux(m, r) && MatrixColIsAggregate(m, c)) return 1;

    if (MatrixColIsAggregate(m, c)) {
        if (r == 0) return 0;                       // Mixer Out
        if (r - 1 < nv) return 0;                   // a virtual or bridge
        return 1;
    }
    if (MatrixColIsAggregate(m, r)) {               // the row's mirror
        if (c == 0) return 0;                       // Mixer In
        if (c - 1 < nv) return 0;
        return 1;
    }

    if (r >= 1 && c >= 1 && c <= nv && (r - 1) == (c - 1)) return 1;
    if (r >= 1 && c >= 1 && (r - 1) >= nv && (c - 1) >= nv) return 1;

    // Bounded by the ARRAY as well as by n_devs: the count comes from
    // enumeration and the array is fixed, and an index tested against
    // only one of them is one bad count away from reading past the end.
    dev_r = r - 1 - nv;
    dev_c = c - 1 - nv;
    if (dev_r >= 0 && dev_r < m->n_devs && dev_r < EMU_MODEL_MAX_DEVS &&
        m->dev_aggregated[dev_r]) return 1;
    if (dev_c >= 0 && dev_c < m->n_devs && dev_c < EMU_MODEL_MAX_DEVS &&
        m->dev_aggregated[dev_c]) return 1;
    return 0;
}

// EMPTY SPACE in the matrix: the hardware x hardware block, which no
// process hosts, so it is drawn as nothing rather than as forbidden
// cells. Aggregates fall in it too, and deliberately: an aggregate row
// is a capture and an aggregate column is a playback, so every
// combination with hardware, or with another aggregate, is the same
// device-to-device shape. Do not "fix" that by testing the aggregate
// range.
//
// Takes the virtual count rather than the model because the callers
// that draw the grid have the count in hand and not always the model.
int MatrixCellAbsentNv(int r, int c, int n_virtuals) {
    if (r < 1 || c < 1) return 0;       // the mixer's row and column are real
    return (r - 1) >= n_virtuals && (c - 1) >= n_virtuals;
}

// Is the HUB streaming the mix to this column's device right now? Such a
// device is claimed: no other app can open it while the cell is ticked,
// which is the one thing about a route that is invisible without being
// told. Carved out of the Windows panel 2026-09-15 so the Qt matrix
// tints the same columns.
int MatrixColHubOwned(const EmuModel* m, int c) {
    wchar_t key[64];
    if (!m || !m->hub_valid || !m->hub.pump_running) return 0;
    if (m->hub.pump_state != EMUSBK_HUB_PUMP_RUNNING) return 0;
    if (c < 1 + m->n_virtuals) return 0;

    RoutingColKey((EmuModel*)m, c, key, _countof(key));
    if (!key[0]) return 0;

    // AN AGGREGATE COLUMN carries `agg_<name>`, but the hub reports the
    // key it RESOLVED that to - a member's hw_ key - because the route is
    // driven through that device. Translate before comparing, or the cell
    // never matches and a working route stays untinted.
    if (wcsncmp(key, L"agg_", 4) == 0) {
        wchar_t master[64], members[512];
        AggregateMasterGet(key + 4, master, _countof(master));
        if (!master[0] || _wcsicmp(master, L"software") == 0) {
            // No master recorded, or the software clock: the first
            // member is the one the route is driven through either way.
            master[0] = 0;
            if (AggregateMembersGet(key + 4, members, _countof(members))) {
                const wchar_t* e = wcschr(members, L',');
                const size_t len = e ? (size_t)(e - members) : wcslen(members);
                if (len > 0 && len < _countof(master)) {
                    wmemcpy(master, members, len);
                    master[len] = 0;
                }
            }
        }
        if (!master[0]) return 0;
        wcsncpy_s(key, _countof(key), master, _TRUNCATE);
    }

    // Multi-destination: match against the whole comma-separated set.
    if (m->hub.dest_all_keys[0]) {
        const wchar_t* p = m->hub.dest_all_keys;
        const size_t   n = wcslen(key);
        while (*p) {
            const wchar_t* comma = wcschr(p, L',');
            const size_t   len = comma ? (size_t)(comma - p) : wcslen(p);
            if (len == n && _wcsnicmp(p, key, n) == 0) return 1;
            if (!comma) break;
            p = comma + 1;
        }
        return 0;
    }
    return m->hub.dest_hw_key[0] && _wcsicmp(key, m->hub.dest_hw_key) == 0;
}

// Do this device's two directions currently disagree about the rate?
// Fills the virtual row driving its playback (or -1), and both rates.
int MatrixDeviceClash(EmuModel* m, int dev, int* v_row,
                             int* v_rate, int* bus_rate, int* cap_col_out) {
    if (v_row)       *v_row = -1;
    if (v_rate)      *v_rate = 0;
    if (bus_rate)    *bus_rate = 0;
    if (cap_col_out) *cap_col_out = -1;
    if (!m || dev < 0 || dev >= m->n_devs) return 0;
    const int nv = m->n_virtuals;
    const int col = 1 + nv + dev;
    const int cap_row = 1 + nv + dev;

    // The capture side claims the crystal whatever it feeds - the mixer
    // OR a virtual directly. The hub opens the device either way, so the
    // clash is the same; only the destination differs. A HELD cell still
    // counts as a claimant: it is what we are arbitrating.
    int cap_col = -1;
    if (m->routing[cap_row][0]) {
        cap_col = 0;
    } else {
        for (int cc = 1; cc <= nv; cc++) {
            if (m->routing[cap_row][cc]) { cap_col = cc; break; }
        }
    }
    if (cap_col < 0) return 0;
    if (cap_col_out) *cap_col_out = cap_col;

    int vr_row = -1;
    for (int r = 1; r <= nv; r++) {
        if (m->routing[r][col]) { vr_row = r; break; }
    }
    if (v_row) *v_row = vr_row;
    if (vr_row < 0) return 0;

    // The rate the CAPTURE side is actually running at. Read from the
    // capture ring itself, which the hub names by the same hw_ key and
    // fills with the rate it opened the engine at - that is the bus rate
    // when it is in the path, and the DEVICE'S OWN settings rate
    // when it is not. Comparing against the bus rate unconditionally was
    // wrong for a mesh-only device, where the mixer has no claim on the
    // clock at all. Falls back to the bus rate when no engine is running,
    // which is the rate one would start at.
    wchar_t cap_key[EMUSBK_ROUTE_KEY_CCH];
    RoutingRowKey(m, cap_row, cap_key, _countof(cap_key));
    int bus = cap_key[0] ? VirtualLiveRate(cap_key, NULL) : 0;

    // A capture that is NOT RUNNING YET cannot clash with anything.
    //
    // This used to fall back to the bus rate, on the reasoning that it
    // is "the rate one would start at" - and that was true when the
    // capture picked its own rate. It no longer does: the hub opens a
    // capture at the rate the device's crystal is ALREADY running at
    // when something is playing to it (HubDeviceClockedRate), so a
    // capture about to start will match by construction.
    //
    // Keeping the fallback invented a disagreement between a live
    // playback and a capture that did not exist, held the route, and -
    // because a held route reads 2 and the hub only opens on 1 - stopped
    // the capture from ever starting and proving otherwise. The hold was
    // its own cause.
    if (bus == 0) return 0;
    const int vr  = VirtualLiveRate(m->virtuals[vr_row - 1].name, NULL);
    if (v_rate)   *v_rate = vr;
    if (bus_rate) *bus_rate = bus;

    // No host on the virtual: nothing is clocking anything yet, and when
    // one opens the driver force-matches it to the bus rate. Only a LIVE
    // disagreement holds a route.
    if (vr == 0 || bus == 0) return 0;
    return vr != bus;
}

// Settle every device's pair into 1 (live) and 2 (held). `prefer_r/c` is
// the cell just clicked, which is the one to hold if a clash needs a new
// loser; pass -1 from the timer. Returns 1 if anything changed.
int MatrixSyncSuspended(EmuModel* m, int prefer_r, int prefer_c) {
    if (!m) return 0;
    int changed = 0;
    const int nv = m->n_virtuals;
    // Routable devices only: an aggregated one has no column to walk.
    for (int dev = 0; dev < m->n_devs_routable; dev++) {
        const int col = 1 + nv + dev;        // this device's playback column
        const int cap_row = 1 + nv + dev;    // this device's capture row
        int v_row = -1, vr = 0, bus = 0, cap_col = -1;
        const int clash = MatrixDeviceClash(m, dev, &v_row, &vr, &bus,
                                            &cap_col);

        // The capture side is ONE claimant however many destinations it
        // feeds. A capture row can be ticked into the Mixer AND into a
        // virtual at the same time - different columns, one engine, one
        // broadcast ring - so holding a single cell would leave the
        // others live, the engine running and the crystal still claimed.
        // The hold would have been purely cosmetic.
        int cap_cells[1 + EMU_MODEL_MAX_ENDPOINTS][2];
        int n_cap = 0;
        for (int cc = 0; cc <= nv; cc++) {
            if (m->routing[cap_row][cc]) {
                cap_cells[n_cap][0] = cap_row;
                cap_cells[n_cap][1] = cc;
                n_cap++;
            }
        }
        const int have_pb = (v_row > 0);
        const int both = have_pb && n_cap > 0;

        // Which SIDE is held: 0 = playback, 1 = capture, -1 = neither.
        int hold_side = -1;
        if (clash && both) {
            // The JUST-CLICKED cell first: clicking is a fresh statement
            // of order and outranks any remembered loser, including a
            // stale 2 left in the registry by an earlier clash.
            if (prefer_r == v_row && prefer_c == col)      hold_side = 0;
            else if (prefer_r == cap_row && prefer_c >= 0 &&
                     prefer_c <= nv && m->routing[cap_row][prefer_c])
                                                           hold_side = 1;

            // Otherwise keep the existing loser - with no click to go on
            // (the timer passes -1), that IS the record of which was
            // ticked second, and it must survive a reload and a restart.
            if (hold_side < 0) {
                if (m->routing[v_row][col] == 2) hold_side = 0;
                for (int i = 0; i < n_cap && hold_side < 0; i++) {
                    if (m->routing[cap_cells[i][0]][cap_cells[i][1]] == 2)
                        hold_side = 1;
                }
            }

            // A clash nobody clicked into being: a DAW re-opened at
            // another rate, or the bus rate moved. There is no "ticked
            // second" to go on, so hold whichever side has MOVED since
            // the two last agreed - the same principle applied to rates
            // instead of clicks: what changed is what gets held, and what
            // was already working keeps working.
            if (hold_side < 0) {
                const int had  = m->clash_last_bus[dev] &&
                                 m->clash_last_vrate[dev];
                const int bus_moved = had && bus != m->clash_last_bus[dev];
                const int vr_moved  = had && vr  != m->clash_last_vrate[dev];
                // The virtual moved, or there is no record to compare
                // against (first evaluation, or a fresh panel): hold the
                // playback side. It is the one that self-heals - a
                // virtual is force-matched to the bus rate the next time
                // its host opens.
                hold_side = (bus_moved && !vr_moved) ? 1 : 0;
            }
        }

        // Remember the rates while they agree, so the branch above can
        // tell which one later moved. Only recorded when both directions
        // are actually claimed - two rates that never met say nothing
        // about which of them changed.
        if (!clash && both && vr > 0 && bus > 0) {
            m->clash_last_bus[dev]   = bus;
            m->clash_last_vrate[dev] = vr;
        }

        if (have_pb) {
            const unsigned char want = (unsigned char)(hold_side == 0 ? 2 : 1);
            if (m->routing[v_row][col] != want) {
                m->routing[v_row][col] = want;
                RoutingSaveCell(m, v_row, col, want);
                changed = 1;
            }
        }
        for (int i = 0; i < n_cap; i++) {
            const int r = cap_cells[i][0], c = cap_cells[i][1];
            const unsigned char want = (unsigned char)(hold_side == 1 ? 2 : 1);
            if (m->routing[r][c] != want) {
                m->routing[r][c] = want;
                RoutingSaveCell(m, r, c, want);
                changed = 1;
            }
        }
        (void)cap_col;
    }
    return changed;
}

void MatrixApplyClick(EmuModel* m, int row, int col) {
    int was = m->routing[row][col];
    // EVERY row, aggregates included - this is what the single-source
    // radio evicts over. Bounded at the device block, an aggregate
    // already holding the column was not evicted, leaving TWO sources on
    // one destination: a state the matrix cannot draw and the rule this
    // function exists to enforce.
    int n_rows = MatrixRowCount(m);

    if (col == 0) {
        // Mixer In is an independent toggle — but checking it can close a
        // loop through the mixer (this row already receives the mix via
        // MixerOut → its input). Those cells are greyed and ignore
        // clicks, same as any inert loop-closer.
        if (!was && MatrixCellClosesCycle(m, row, col)) return;
        m->routing[row][col] = (unsigned char)(!was);
        RoutingSaveCell(m, row, col, !was);
        // Settle BEFORE returning. This branch has its own exit, so
        // without this the tail call below never ran for a Mixer-column
        // click and only the timer saw it - with no idea which cell was
        // clicked, so it always fell back to holding the playback side.
        // Ticking a device's capture second then reddened the wrong cell.
        MatrixSyncSuspended(m, row, col);
        return;
    }

    // Destination column (virtual input / hardware) — single-source radio.
    if (was) {
        // Click already-checked = uncheck.
        m->routing[row][col] = 0;
        RoutingSaveCell(m, row, col, 0);
    } else {
        // Loop-cell click = direction toggle (see comment above). The kind
        // helper decides — the SAME helper drives the rendering, so a
        // a swappable pair always swaps and a longer cycle is inert.
        {
            int kind = MatrixCellCycleKind(m, row, col);
            if (kind == 2) return;               // inert loop-closer — ignore
            if (kind == 1) {
                int rev_r = 1 + (col - 1);       // reverse row = column's virtual
                int rev_c = 1 + (row - 1);       // reverse col = row's input col
                m->routing[rev_r][rev_c] = 0;   // flip: drop the reverse edge,
                RoutingSaveCell(m, rev_r, rev_c, 0);
                // fall through: take the column like a normal check below
            }
        }
        // Click unchecked = take the column, evicting any prior holder.
        for (int r = 0; r < n_rows; r++) {
            if (r != row && m->routing[r][col]) {
                m->routing[r][col] = 0;
                RoutingSaveCell(m, r, col, 0);
            }
        }

        // Hardware destinations on a VIRTUAL row are MUTUALLY EXCLUSIVE:
        // picking one drops the others. Multi-destination is a MixerOut-row
        // feature only, and this is what keeps it that way.
        //
        // The direct virtual→hardware path can drive several devices, but it
        // has no drift correction: index 0 paces and the rest read the same
        // ASIO buffer halves with their own counters, so independent crystals
        // walk apart and the extra devices skip or repeat a half every few
        // seconds (emusbk_virtual.cpp PacketCb). It sounds right for the
        // first few seconds, which is the worst way to be wrong. The
        // MixerOut row routes through the hub instead, where every
        // destination gets a cushion and its own sample-rate converter.
        //
        // Row 0 is MixerOut and is deliberately NOT restricted here.
        if (row >= 1 && row - 1 < m->n_virtuals &&
            col - 1 >= m->n_virtuals) {
            const int n_cols = MatrixColCount(m);
            for (int c2 = 1 + m->n_virtuals; c2 < n_cols; c2++) {
                if (c2 != col && m->routing[row][c2]) {
                    m->routing[row][c2] = 0;
                    RoutingSaveCell(m, row, c2, 0);
                }
            }
        }

        m->routing[row][col] = 1;
        RoutingSaveCell(m, row, col, 1);
    }

    // A tick either way can create or clear a device rate clash - taking
    // a hardware column, or putting a device's capture into the mixer.
    // Settle every affected cell in one place rather than duplicating the
    // rule across the branches above.
    MatrixSyncSuspended(m, row, col);
}

// Map a body cell to a directed edge in the CYCLE GRAPH. Nodes are the
// virtuals 0..nv-1 plus the MIXER meta-node (id nv) — the mixer engine
// makes MixerIn / MixerOut real audio paths, so loops through the mixer
// are just as much feedback as direct virtual loops. Edges:
//   virtual row r  × virtual col c : V(r-1) → V(c-1)
//   virtual row r  × Mixer In (0)  : V(r-1) → MIXER
//   MixerOut (0)   × virtual col c : MIXER  → V(c-1)
// Hardware rows/columns never participate (a device has no internal
// routable input→output path). Returns 1 + node ids, or 0.
static int MatrixCellEdge(EmuModel* m, int r, int c, int* src, int* dst) {
    int nv = m ? m->n_virtuals : 0;
    if (r >= 1 && r - 1 < nv) {                 // virtual source row
        if (c >= 1 && c - 1 < nv) { *src = r - 1; *dst = c - 1; return 1; }
        if (c == 0)               { *src = r - 1; *dst = nv;    return 1; }
    } else if (r == 0) {                        // Mixer Out row
        if (c >= 1 && c - 1 < nv) { *src = nv;   *dst = c - 1;  return 1; }
    }
    return 0;
}

// Would checking cell (r, c) close a routing CYCLE (through virtuals
// and/or the mixer)? Loop-closing cells are greyed; see
// MatrixCellCycleKind for click semantics.
int MatrixCellClosesCycle(EmuModel* m, int r, int c) {
    if (!m) return 0;
    int nv = m->n_virtuals;
    int src, dst;
    if (!MatrixCellEdge(m, r, c, &src, &dst)) return 0;
    if (src == dst) return 0;   // hard-forbidden diagonal handles this

    // DFS from dst over existing edges; reaching src closes a loop.
    // Every endpoint (Vauxes included) plus the mixer node; each is
    // pushed at most once, so the stack never holds more.
    unsigned char visited[EMU_MODEL_MAX_ENDPOINTS + 1];
    int           stack[EMU_MODEL_MAX_ENDPOINTS + 1];
    int           sp = 0;
    memset(visited, 0, sizeof(visited));
    stack[sp++] = dst;
    visited[dst] = 1;
    while (sp > 0) {
        int v = stack[--sp];
        if (v == src) return 1;
        if (v == nv) {
            // Mixer node: MIXER → Vj for every checked MixerOut cell.
            for (int j = 0; j < nv; j++) {
                if (!visited[j] && m->routing[0][1 + j]) {
                    visited[j] = 1;
                    stack[sp++] = j;
                }
            }
        } else {
            for (int j = 0; j < nv; j++) {
                if (!visited[j] && m->routing[1 + v][1 + j]) {
                    visited[j] = 1;
                    stack[sp++] = j;
                }
            }
            // V → MIXER when this virtual's MixerIn is checked.
            if (!visited[nv] && m->routing[1 + v][0]) {
                visited[nv] = 1;
                stack[sp++] = nv;
            }
        }
    }
    return 0;
}

// Classify a loop-closing cell:
//   0 = not loop-closing at all
//   1 = SWAPPABLE — the direct reverse route is checked and removing it
//       breaks the loop; clicking flips the pair's direction
//   2 = INERT — closes a loop through other routes with no single
//       opposite edge to revert; clicking is ignored
// Both the renderer and MatrixApplyClick use THIS helper, so how a cell
// looks and what a click does can never disagree.
int MatrixCellCycleKind(EmuModel* m, int r, int c) {
    if (!MatrixCellClosesCycle(m, r, c)) return 0;
    int nv = m->n_virtuals;
    if (r >= 1 && r - 1 < nv && c >= 1 && c - 1 < nv) {
        int rev_r = 1 + (c - 1);
        int rev_c = 1 + (r - 1);
        if (m->routing[rev_r][rev_c]) {
            // Simulate the swap: does dropping the reverse edge break it?
            m->routing[rev_r][rev_c] = 0;
            int still = MatrixCellClosesCycle(m, r, c);
            m->routing[rev_r][rev_c] = 1;
            if (!still) return 1;
        }
    }
    return 2;
}

// Same character substitution the DLL uses to build its settings
// subkey path. Replace registry-illegal path chars with underscores.
void SanitiseInstanceForKey(const wchar_t* in,
                                    wchar_t* out, size_t cch) {
    size_t n = 0;
    for (; n + 1 < cch && in[n]; n++) {
        wchar_t c = in[n];
        if (c == L'\\' || c == L'/' || c == L':') c = L'_';
        out[n] = c;
    }
    out[n] = L'\0';
}

// Read a REG_DWORD from HKCU\Software\emusbk\Devices\<instance>\<name>.
// Returns 1 on success, 0 if the key/value is absent or wrong type.
int ReadDeviceDword(const wchar_t* instance_id,
                            const wchar_t* value_name, DWORD* out) {
    if (!instance_id || !instance_id[0] || !out) return 0;
    wchar_t safe[128];
    SanitiseInstanceForKey(instance_id, safe, _countof(safe));
    wchar_t key[200];
    swprintf(key, _countof(key),
             EMUSBK_REG_DEVICES_FMT_W, safe);
    DWORD val = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, value_name, &val)) return 0;
    *out = val;
    return 1;
}

// Comma-separated hw_ keys of an aggregate's members, in the order the
// user picked them - which is also the CHANNEL ORDER, so it must never
// be sorted on the way in or out.
int AggregateMembersGet(const wchar_t* name, wchar_t* out,
                               size_t cch) {
    if (out && cch) out[0] = L'\0';
    if (!name || !name[0]) return 0;
    wchar_t key[256];
    swprintf(key, _countof(key), AGG_KEY_FMT, name);
    return EmuSettingsGetString(EMU_SETTINGS_USER, key, L"Members", out, cch);
}

// Is `hw_key` a member of `list` (a comma-separated Members value)?
// Compared whole-token, not by substring: hw_ keys are fixed width so a
// prefix match would be safe today and wrong the moment they are not.
int AggregateListHas(const wchar_t* list, const wchar_t* hw_key) {
    if (!list || !hw_key || !hw_key[0]) return 0;
    const wchar_t* p = list;
    const size_t n = wcslen(hw_key);
    while (*p) {
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len == n && _wcsnicmp(p, hw_key, n) == 0) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

int AggregateAll0404(const EmuModel* m, const wchar_t* list) {
    if (!m || !list || !list[0]) return 0;
    const wchar_t* p = list;
    while (*p) {
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        // A MEMBER THE LIST DOES NOT HOLD IS NOT KNOWN TO BE ANYTHING ELSE
        // (2026-11-30): a box switched off has no entry where nothing
        // remembers it (the Mac keeps no device slots), and reading it as
        // "not a 0404" sent a hardware-synced aggregate to the software clock
        // for good the moment a member was power-cycled - the panel's clock
        // rule rewrote its Master. Only a box KNOWN to be another model
        // refuses hardware sync, as the hub's own rule counts only the
        // connected members (EmusbkAggSyncRead).
        int is_0404 = 1, seen = 0;
        for (int d = 0; d < m->n_devs && !seen; d++) {
            wchar_t hk[32];
            DevHwKey(m, d, hk, _countof(hk));
            if (wcslen(hk) == len && _wcsnicmp(p, hk, len) == 0) {
                seen = 1;
                if (m->devs[d].pid) is_0404 = (m->devs[d].pid == EMUSBK_PID_0404);
            }
        }
        if (!is_0404) return 0;
        if (!e) break;
        p = e + 1;
    }
    return 1;
}

// How many devices a Members list names. Empty is zero, not one - a
// missing record and an aggregate holding one device must not read the
// same when the answer decides whether more will fit.
int AggregateCount(const wchar_t* list) {
    if (!list || !list[0]) return 0;
    int n = 1;
    for (const wchar_t* p = list; *p; p++) {
        if (*p == L',') n++;
    }
    return n;
}

// The rates the bus can run at: every rate the boxes support. The
// mixer page's combo box lists exactly these.
const int kMixerRates[EMU_MIXER_RATE_COUNT] = { 44100, 48000, 88200, 96000,
                                                176400, 192000 };

int MixerRateIsValid(DWORD r) {
    for (int i = 0; i < EMU_MIXER_RATE_COUNT; i++) {
        if ((DWORD)kMixerRates[i] == r) return 1;
    }
    return 0;
}

DWORD MixerRateGet(void) {
    DWORD rate = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"Rate", &rate) || !MixerRateIsValid(rate)) {
        return EMUSBK_MIXER_DEFAULT_RATE;
    }
    return rate;
}

// The contract's hash: the same instance_id names the same mapping, so
// this exe attaches to the region the DLL in the DAW already created.
unsigned int InstanceIdHash(const wchar_t* s) {
    return EmuFnv1aHashW(s);
}

// =====================================================================
// The device list and the endpoint list (from the panel's devices
// unit, 3c second slice).
// =====================================================================

// Every device that belongs to SOME aggregate, as one comma-separated
// list, read straight from the registry.
//
// Registry rather than m->aggregates[] because the device scan and the
// slot scan are called from different places and neither is guaranteed
// to run first - a partition that depended on that order would be right
// most of the time, which is the worst kind of right.
static void AggregateAllMembers(wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    EmuSettingsKey root;
    if (!EmuSettingsOpen(EMU_SETTINGS_MACHINE, EMUSBK_REG_VIRTUALSLOTS_W, &root)) {
        return;
    }
    for (unsigned i = 0; ; i++) {
        wchar_t sub[32];
        if (!EmuSettingsEnumSubkey(&root, i, sub, _countof(sub))) break;

        wchar_t key[220];
        swprintf(key, _countof(key),
                 EMUSBK_REG_VIRTUALSLOTS_W L"\\%ls", sub);
        DWORD kind = 0;
        if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &kind) || kind != EMU_SLOT_AGGREGATE) {
            continue;
        }
        wchar_t name[80];
        if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", name, _countof(name))) {
            continue;
        }
        wchar_t mem[512];
        if (!AggregateMembersGet(name, mem, _countof(mem))) continue;
        if (out[0]) wcsncat_s(out, cch, L",", _TRUNCATE);
        wcsncat_s(out, cch, mem, _TRUNCATE);
    }
    EmuSettingsClose(&root);
}

int DevIndexByInstance(const EmuModel* m, const wchar_t* instance_id) {
    if (!m || !instance_id || !instance_id[0]) return -1;
    for (int i = 0; i < m->n_devs; i++) {
        if (_wcsicmp(m->devs[i].instance_id, instance_id) == 0) return i;
    }
    return -1;
}

// The device list: the engine's devices first, then the devices that
// hold a slot binding but are absent, the whole list A-Z by shown name,
// then partitioned so the aggregated ones sit past n_devs_routable.
// The Windows panel wraps this in PanelDevicesEnumerate, which drops
// and re-attaches its shared-state views around the call.
void DevicesEnumerate(EmuModel* m) {
    m->n_devs = 0;
    m->n_devs_present = 0;
    for (int i = 0; i < EMU_MODEL_MAX_DEVS; i++) m->dev_slot[i] = -1;

    int n = EMU_MODEL_MAX_DEVS;
    if (EngineEnumerateDevices(m->devs, &n) != 0) {
        n = 0;
    }
    m->n_devs = n;
    m->n_devs_present = n;
    for (int i = 0; i < n; i++) m->dev_present[i] = 1;
    // Names while devs[] holds only the boxes present: a box without a
    // slot is numbered among those (EmuDeviceNumber).
    for (int i = 0; i < n; i++) {
        EmuDeviceDisplayNameW(m->devs, n, i, m->dev_name[i], EMUSBK_DEV_NAME_CCH);
    }

    // Append devices that hold an ASIO slot binding but are not plugged
    // in (or are switched off) right now.
    //
    // Registration is persistent since the merge fix — a slot keeps its
    // device and name across reboots and power states. Without this the
    // panel showed only live hardware, so a powered-down box silently
    // dropped out of the Devices list AND out of the routing matrix,
    // while its ticks stayed in the registry doing nothing visible. The
    // configuration was intact and completely unexplained.
    //
    // Driven off the slot bindings, NOT off every hw_ key ever seen in
    // the routing tree: hw_<hash> covers the USB instance id, so a
    // device moved between ports leaves a stale key behind for ever.
    // Listing those would grow a ghost row per port per device with no
    // way to tell which is real. Bindings are identity-based and pruned
    // by "Forget", so they cannot rot that way.
    for (int slot = 0; slot < EMU_MODEL_MAX_DEVS && m->n_devs < EMU_MODEL_MAX_DEVS; slot++) {
        wchar_t key[96];
        swprintf(key, _countof(key),
                 EMUSBK_REG_SLOTS_W L"\\%d", slot);
        {
            EmuSettingsKey h;
            if (!EmuSettingsOpen(EMU_SETTINGS_MACHINE, key, &h)) continue;
            EmuSettingsClose(&h);
        }

        wchar_t inst[128] = L"";
        wchar_t name[80]  = L"";
        EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"InstanceId", inst, _countof(inst));
        EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"FriendlyName", name, _countof(name));
        if (!inst[0]) continue;          // unbound, or the generic fallback

        int present = 0;
        for (int i = 0; i < m->n_devs_present; i++) {
            if (_wcsicmp(m->devs[i].instance_id, inst) == 0) { present = 1; break; }
        }
        if (present) continue;

        EmusbkDeviceInfo* d = &m->devs[m->n_devs];
        memset(d, 0, sizeof(*d));
        wcsncpy_s(d->instance_id, _countof(d->instance_id), inst, _TRUNCATE);
        wchar_t* dn = m->dev_name[m->n_devs];
        unsigned pid = 0;
        int number = 0;
        if (EmuSlotRead(slot, NULL, 0, &pid, &number)) {
            // The slot knows the model and the number: the same name the
            // box has when it is plugged in, and its real model.
            d->pid = pid;
            const char* fam = EmuFamilyNameForPid(pid);
            if (fam) snprintf(d->family_name, sizeof(d->family_name), "%s", fam);
            EmuDeviceNameW(pid, number, dn, EMUSBK_DEV_NAME_CCH);
        } else {
            // A slot from before numbers existed: its ASIO name, with the
            // " (emusbk)" a DAW's dropdown needs and the panel does not.
            wchar_t clean[80];
            wcsncpy_s(clean, _countof(clean), name[0] ? name : inst, _TRUNCATE);
            const wchar_t* sfx = L" (emusbk)";
            size_t cl = wcslen(clean), sl = wcslen(sfx);
            if (cl > sl && _wcsicmp(clean + cl - sl, sfx) == 0) {
                clean[cl - sl] = L'\0';
            }
            EmuWideToAscii(clean, d->family_name, sizeof(d->family_name));
            wcsncpy_s(dn, EMUSBK_DEV_NAME_CCH, clean, _TRUNCATE);
        }
        m->dev_slot[m->n_devs] = slot;
        m->dev_present[m->n_devs] = 0;
        m->n_devs++;
    }

    // What the panel SHOWS: the name the user gave the box, else its own
    // (and its own for all while "Show original names" is ticked).
    // Before the sort, which orders by it.
    {
        const int show_original = DeviceLabelsShowOriginal();
        for (int i = 0; i < m->n_devs; i++) DeviceLabelLoad(m, i, show_original);
    }

    // Hardware order in the Devices list and the routing matrix: A-Z by
    // the name the panel shows, as ONE list. A disconnected device sorts
    // among the others rather than being exiled to the bottom, so it
    // keeps its place when a box is switched off - which is the whole
    // point of keeping its row at all.
    //
    // This was two blocks (connected A-Z, then disconnected A-Z) because
    // n_devs_present doubled as the boundary between them, and fifteen
    // sites asked "is this one connected" by comparing an index against
    // it. dev_present[] makes that explicit, which is what frees the
    // order - and dev_present[] must move with the sort, like dev_slot[].
    //
    // Unsorted, this was Configuration Manager's interface-list order,
    // which is not stable: it changes on replug, on a rebind, on a
    // driver reinstall. The columns moved under the user for no visible
    // reason, and the SAME instability shuffles ASIO slot assignment.
    // Sorting here fixes the display half of that.
    //
    // By the name shown ("0204 (1)", "0404 (1)", "0404 (2)", "Tracker
    // (1)", or what the user renamed a box to - dev_label[]), so two
    // boxes of one model sit in number order and never swap places with
    // enumeration order. A plain case-insensitive compare is enough while
    // numbers stay single-digit per model.
    //
    // dev_slot[], dev_present[], dev_name[] and dev_label[] are parallel
    // to devs[] and must move with it - here and in the partition below.
    // The shared-mapping arrays are attached AFTER this, so they are
    // built against the final order.
    for (int i = 1; i < m->n_devs; i++) {
        EmusbkDeviceInfo tmp  = m->devs[i];
        const int        tmps = m->dev_slot[i];
        const int        tmpp = m->dev_present[i];
        wchar_t          tmpn[EMUSBK_DEV_NAME_CCH];
        wchar_t          tmpl[EMUSBK_DEV_NAME_CCH];
        wcsncpy_s(tmpn, _countof(tmpn), m->dev_name[i], _TRUNCATE);
        wcsncpy_s(tmpl, _countof(tmpl), m->dev_label[i], _TRUNCATE);
        int j = i - 1;
        while (j >= 0 && _wcsicmp(m->dev_label[j], tmpl) > 0) {
            m->devs[j + 1]        = m->devs[j];
            m->dev_slot[j + 1]    = m->dev_slot[j];
            m->dev_present[j + 1] = m->dev_present[j];
            wcsncpy_s(m->dev_name[j + 1], EMUSBK_DEV_NAME_CCH, m->dev_name[j], _TRUNCATE);
            wcsncpy_s(m->dev_label[j + 1], EMUSBK_DEV_NAME_CCH, m->dev_label[j], _TRUNCATE);
            j--;
        }
        m->devs[j + 1]        = tmp;
        m->dev_slot[j + 1]    = tmps;
        m->dev_present[j + 1] = tmpp;
        wcsncpy_s(m->dev_name[j + 1], EMUSBK_DEV_NAME_CCH, tmpn, _TRUNCATE);
        wcsncpy_s(m->dev_label[j + 1], EMUSBK_DEV_NAME_CCH, tmpl, _TRUNCATE);
    }

    // ---- PARTITION: unaggregated first ------------------------------
    //
    // A device inside an aggregate has been handed over whole - both
    // interfaces - so it is not addressable on its own and has no
    // business being a row and a column in the matrix. Sorting them to
    // the end and telling the matrix to stop early removes them from it
    // without a single coordinate conversion changing.
    //
    // STABLE, so the A-Z order above survives within each group.
    {
        wchar_t all[1024];
        AggregateAllMembers(all, _countof(all));
        int w = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < m->n_devs; i++) {
                wchar_t hk[32];
                swprintf(hk, _countof(hk), EMUSBK_HW_KEY_FMT_W,
                         InstanceIdHash(m->devs[i].instance_id));
                const int member = AggregateListHas(all, hk);
                if ((pass == 0 && member) || (pass == 1 && !member)) continue;
                if (i == w) { w++; continue; }
                // Rotate [w..i] right by one so the block stays ordered.
                EmusbkDeviceInfo tmpd = m->devs[i];
                const int tmps2 = m->dev_slot[i];
                const int tmpp2 = m->dev_present[i];
                wchar_t   tmpn2[EMUSBK_DEV_NAME_CCH];
                wchar_t   tmpl2[EMUSBK_DEV_NAME_CCH];
                wcsncpy_s(tmpn2, _countof(tmpn2), m->dev_name[i], _TRUNCATE);
                wcsncpy_s(tmpl2, _countof(tmpl2), m->dev_label[i], _TRUNCATE);
                for (int k = i; k > w; k--) {
                    m->devs[k]        = m->devs[k - 1];
                    m->dev_slot[k]    = m->dev_slot[k - 1];
                    m->dev_present[k] = m->dev_present[k - 1];
                    wcsncpy_s(m->dev_name[k], EMUSBK_DEV_NAME_CCH, m->dev_name[k - 1], _TRUNCATE);
                    wcsncpy_s(m->dev_label[k], EMUSBK_DEV_NAME_CCH, m->dev_label[k - 1], _TRUNCATE);
                }
                m->devs[w]        = tmpd;
                m->dev_slot[w]    = tmps2;
                m->dev_present[w] = tmpp2;
                wcsncpy_s(m->dev_name[w], EMUSBK_DEV_NAME_CCH, tmpn2, _TRUNCATE);
                wcsncpy_s(m->dev_label[w], EMUSBK_DEV_NAME_CCH, tmpl2, _TRUNCATE);
                w++;
            }
            if (pass == 0) m->n_devs_routable = w;
        }
    }

    for (int i = 0; i < m->n_devs; i++) {
        // Present devices only — an absent one has nothing to add to
        // its settings. They are INTERLEAVED with present ones since
        // the sort became global, so this is a filter rather than a
        // range.
        if (!m->dev_present[i]) continue;
        // Materialise this device's settings key so all options +
        // DeviceName always exist alongside whatever the user has
        // saved. Idempotent — no-op if everything is already present.
        EnsureDeviceKey(m->devs[i].instance_id, m->devs[i].family_name);
    }
}

// =====================================================================
// Enumerate active virtual ASIO endpoints.
//
// Reads HKLM\SOFTWARE\emusbk\VirtualSlots\<i>\Name for each of the
// 32 slot indices. Slots with a non-empty Name become rows in the
// routing matrix. Read-only — adding / deleting goes through a
// separate elevated path (step 6).
// =====================================================================
void VirtualsEnumerate(EmuModel* m) {
    m->n_virtuals = 0;
    m->n_aggregates = 0;
    // Asked once, and only if a bridge slot turns up (EmuBridgeAvailable):
    // -1 = not asked yet.
    int bridge_ok = -1;
    for (int i = 0; i < EMU_MODEL_MAX_SLOTS; i++) {
        wchar_t key[80];
        swprintf(key, _countof(key),
                 EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", i);
        wchar_t name[80] = L"";
        if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", name, _countof(name))) continue;

        // Kind is read SEPARATELY and defaults to virtual: it did not
        // exist before bridges, so every slot written until now has no
        // such value and must keep reading as what it is.
        DWORD kind = EMU_SLOT_VIRTUAL;
        if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &kind)) {
            kind = EMU_SLOT_VIRTUAL;
        }

        // A BRIDGE WITHOUT ITS DRIVER is left out of the list entirely.
        // The driver is optional (the installer's "System-audio bridge"),
        // and a slot can outlive it - settings kept over an uninstall, or
        // the component unticked on an upgrade. Listed, it would be a
        // matrix row and a mixer strip that route to nothing, and the
        // hub would run an agent for a device that cannot exist. The
        // slot itself stays, name and routing intact, so reinstalling the
        // driver brings it back as it was. Its slot is still OCCUPIED
        // (VirtualSlotIsEmpty reads the store), so nothing reuses it.
        if (kind == EMU_SLOT_BRIDGE) {
            if (bridge_ok < 0) bridge_ok = EmuBridgeAvailable();
            if (!bridge_ok) continue;
        }

        if (kind == EMU_SLOT_AGGREGATE) {
            if (m->n_aggregates < EMU_MODEL_MAX_SLOTS) {
                VirtualEntry* a = &m->aggregates[m->n_aggregates++];
                a->slot_idx = i;
                a->kind     = EMU_SLOT_AGGREGATE;
                wcsncpy_s(a->name, _countof(a->name), name, _TRUNCATE);
            }
            continue;
        }

        VirtualEntry* v = &m->virtuals[m->n_virtuals++];
        v->slot_idx = i;
        // Every KNOWN kind is kept; only an unknown one falls back to
        // virtual. Collapsing "not a bridge" to virtual was silently
        // discarding aggregates - they existed in the registry, read
        // back as virtuals, and every AggregateOwnerOf lookup came back
        // empty, so nothing was greyed and nothing left the matrix.
        v->kind     = (kind == EMU_SLOT_BRIDGE)    ? EMU_SLOT_BRIDGE
                    : (kind == EMU_SLOT_AGGREGATE) ? EMU_SLOT_AGGREGATE
                                                   : EMU_SLOT_VIRTUAL;
        wcsncpy_s(v->name, _countof(v->name), name, _TRUNCATE);
    }

    // BRIDGES FIRST, then virtuals, each group sorted A-Z by NAME.
    //
    // This array's order IS the matrix row and column order, and grouping
    // by kind is what the reader expects - the two are different things
    // and reading them interleaved means checking every label. Slot order
    // alone does not give it: a bridge lands wherever the pool had room,
    // so one created after three virtuals sits at slot 3 and appeared
    // BELOW them.
    //
    // Safe to reorder because routing is stored by NAME, and both callers
    // reload it immediately after this returns - the indices are rebuilt
    // from the new order rather than carried across it.
    //
    // Ordering is (kind, name): bridges rank before virtuals, and inside
    // each group the NAME decides. Slot order is deliberately NOT the
    // tiebreak any more - a slot index is allocation order, so the
    // columns shuffled every time an endpoint was deleted and re-added.
    //
    // StrCmpLogicalW, not wcscmp: it compares embedded runs of digits
    // numerically, so Vasio2 sorts before Vasio10 rather than after it.
    // That is what "A-Z" means for names that end in a number, which
    // every default name here does (Vasio1.., Bridge1..).
    //
    // Insertion sort: at most 32 entries.
    for (int i = 1; i < m->n_virtuals; i++) {
        VirtualEntry tmp = m->virtuals[i];
        const int tmp_rank = (tmp.kind == EMU_SLOT_BRIDGE) ? 0 : 1;
        int j = i - 1;
        while (j >= 0) {
            const int j_rank = (m->virtuals[j].kind == EMU_SLOT_BRIDGE) ? 0 : 1;
            int after = (j_rank > tmp_rank);
            if (j_rank == tmp_rank) {
                after = (EmuStrCmpNatural(m->virtuals[j].name, tmp.name) > 0);
            }
            if (!after) break;
            m->virtuals[j + 1] = m->virtuals[j];
            j--;
        }
        m->virtuals[j + 1] = tmp;
    }

    // The Vauxes after them, in the same list: every caller reloads the
    // routing after this, and a Vaux's row and column are part of it.
    VauxEnumerate(m);
}

// ---------------------------------------------------------------------
// VAUXES (docs/vaux-plan.md)
// ---------------------------------------------------------------------

// A Netpoint's routes from the column-only stage 3 (`net_<name>`, which
// only the MixerOut row could carry, and its mix) move to the endpoint's
// own key, `vin_<name>`. Once: after the move nothing reads `net_` again,
// and the two values read here are all the test costs on later passes.
static void VauxMigrateColumn(const wchar_t* name) {
    wchar_t oldcol[100], newcol[100], rk[300];
    DWORD v = 0;
    swprintf(oldcol, _countof(oldcol), EMUSBK_NET_COL_PREFIX_W L"%ls", name);
    swprintf(rk, _countof(rk), EMUSBK_REG_ROUTING_FMT_W, L"MixerOut");
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, rk, oldcol, &v) &&
        !EmuSettingsGetDword(EMU_SETTINGS_USER, ROUTING_SINKMIX_KEY, oldcol, &v)) {
        return;
    }
    swprintf(newcol, _countof(newcol), L"vin_%ls", name);
    RoutingColValueRename(oldcol, newcol);
}

// NETPOINTS BECOME VAUX (owner, 2026-12-05; docs/vaux-plan.md decisions 1
// and 5). Every key under the old `Netpoints` root moves to `Vaux`; one named
// in the default pattern `Netpoint<digits>` is renamed `Vaux<digits>` on the
// way, its row, column, mix and strip with it (VirtualRenameState, a rename's
// own), unless that name is taken - then, and for a name the user gave, the
// name stays. Once: after the move the old root is gone and this is one
// failed open.
//
// The hub service runs it at its start and the panel before it lists the
// endpoints, so whichever comes first finds the Vaux. Two at once are
// harmless: every step copies before it deletes, and a step whose source is
// already gone is skipped.
// A slot's name: a Vasio's, a bridge's or an aggregate's. (Not a Vaux's: a
// Vaux key already there can only be this migration's own earlier copy - the
// panel lists, and so lets anyone make, a Vaux only after migrating.)
static int VauxSlotNameTaken(const wchar_t* name) {
    EmuSettingsKey k;
    int taken = 0;
    if (!EmuSettingsOpen(EMU_SETTINGS_MACHINE, EMUSBK_REG_VIRTUALSLOTS_W, &k)) return 0;
    for (unsigned i = 0; !taken; i++) {
        wchar_t sub[40], sk[120], nm[80];
        if (!EmuSettingsEnumSubkey(&k, i, sub, _countof(sub))) break;
        swprintf(sk, _countof(sk), EMUSBK_REG_VIRTUALSLOTS_W L"\\%ls", sub);
        if (EmuSettingsGetString(EMU_SETTINGS_MACHINE, sk, L"Name", nm, _countof(nm)) &&
            _wcsicmp(nm, name) == 0) taken = 1;
    }
    EmuSettingsClose(&k);
    return taken;
}

int VauxMigrate(void) {
    wchar_t names[EMUSBK_MAX_VAUX * 2][80];
    int nn = 0, moved = 0;
    EmuSettingsKey k;
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_OLD_W, &k)) return 0;
    for (unsigned i = 0; nn < (int)_countof(names); i++) {
        if (!EmuSettingsEnumSubkey(&k, i, names[nn], _countof(names[0]))) break;
        if (names[nn][0]) nn++;
    }
    EmuSettingsClose(&k);
    for (int i = 0; i < nn; i++) {
        const wchar_t* old = names[i];
        wchar_t nw[80], from[200], to[200];
        const size_t sl = wcslen(L"Netpoint");
        const wchar_t* p = old + sl;
        int pattern = _wcsnicmp(old, L"Netpoint", sl) == 0 && *p;
        for (; pattern && *p; p++) if (*p < L'0' || *p > L'9') pattern = 0;
        wcsncpy_s(nw, _countof(nw), old, _TRUNCATE);
        if (pattern) {
            wchar_t cand[80];
            swprintf(cand, _countof(cand), L"Vaux%ls", old + sl);
            if (!VauxSlotNameTaken(cand)) wcsncpy_s(nw, _countof(nw), cand, _TRUNCATE);
        }
        EmuVauxSettingsKeyUnderW(EMUSBK_REG_VAUX_OLD_W, old, from, _countof(from));
        EmuVauxSettingsKeyW(nw, to, _countof(to));
        {
            // Already there: an earlier run copied it and stopped before the
            // rest - which is finished now. Otherwise the copy.
            EmuSettingsKey probe;
            if (EmuSettingsOpen(EMU_SETTINGS_USER, to, &probe)) {
                EmuSettingsClose(&probe);
            } else if (!EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to)) {
                continue;                               // gone, or not writable
            }
        }
        if (_wcsicmp(nw, old) != 0) VirtualRenameState(old, nw);
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, from);
        moved++;
    }
    // The old root, once nothing is left under it.
    if (EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_OLD_W, &k)) {
        wchar_t any[80];
        const int left = EmuSettingsEnumSubkey(&k, 0, any, _countof(any));
        EmuSettingsClose(&k);
        if (!left) EmuSettingsDeleteKey(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_OLD_W);
    }
    return moved;
}

// The keys under EMUSBK_REG_VAUX_W, A-Z (natural order, as the
// virtuals), into vaux[] and onto the end of virtuals[] as
// EMU_SLOT_VAUX entries. A key's name IS the Vaux's name: the name
// check refuses the characters EmuVauxSettingsKeyW would rewrite.
//
// Callable on its own (after a Vaux is added, renamed or forgotten):
// it first takes out whatever Vaux entries virtuals[] holds, so the
// list never carries one twice or a stale one.
void VauxEnumerate(EmuModel* m) {
    if (!m) return;
    {
        int w = 0;
        for (int i = 0; i < m->n_virtuals; i++) {
            if (m->virtuals[i].kind == EMU_SLOT_VAUX) continue;
            if (w != i) m->virtuals[w] = m->virtuals[i];
            w++;
        }
        m->n_virtuals = w;
    }
    m->n_vaux = 0;
    VauxMigrate();                  // the Netpoints' settings, once, if the hub has not yet
    EmuSettingsKey k;
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, &k)) return;
    for (unsigned i = 0; m->n_vaux < EMUSBK_MAX_VAUX; i++) {
        wchar_t name[80];
        if (!EmuSettingsEnumSubkey(&k, i, name, _countof(name))) break;
        if (!name[0]) continue;
        wcsncpy_s(m->vaux[m->n_vaux], _countof(m->vaux[0]), name, _TRUNCATE);
        m->n_vaux++;
    }
    EmuSettingsClose(&k);
    for (int i = 1; i < m->n_vaux; i++) {
        wchar_t tmp[80];
        wcsncpy_s(tmp, _countof(tmp), m->vaux[i], _TRUNCATE);
        int j = i - 1;
        while (j >= 0 && EmuStrCmpNatural(m->vaux[j], tmp) > 0) {
            wcsncpy_s(m->vaux[j + 1], _countof(m->vaux[0]), m->vaux[j], _TRUNCATE);
            j--;
        }
        wcsncpy_s(m->vaux[j + 1], _countof(m->vaux[0]), tmp, _TRUNCATE);
    }
    // After the bridges and the Vasios, in this order: vaux[i] is
    // virtuals[MatrixNetColFirst(m) - 1 + i]. The list has room for every
    // slot and every Vaux, so none is ever left out.
    for (int i = 0; i < m->n_vaux && m->n_virtuals < EMU_MODEL_MAX_ENDPOINTS; i++) {
        VirtualEntry* v = &m->virtuals[m->n_virtuals++];
        v->slot_idx = -1;
        v->kind     = EMU_SLOT_VAUX;
        wcsncpy_s(v->name, _countof(v->name), m->vaux[i], _TRUNCATE);
        VauxMigrateColumn(m->vaux[i]);
    }
}

int VauxGet(const wchar_t* name, EmuVauxCfg* out) {
    wchar_t key[200];
    if (!name || !name[0] || !out) return 0;
    memset(out, 0, sizeof(*out));
    EmuVauxSettingsKeyW(name, key, _countof(key));
    {
        EmuSettingsKey probe;
        if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &probe)) return 0;
        EmuSettingsClose(&probe);
    }
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_HOST_W, out->host, _countof(out->host))) out->host[0] = L'\0';
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_PORT_W, &out->port) || out->port > 65535) out->port = 0;
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_ENDPOINT_W, out->endpoint, _countof(out->endpoint))) out->endpoint[0] = L'\0';
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_EPNAME_W, out->endpoint_name, _countof(out->endpoint_name))) out->endpoint_name[0] = L'\0';
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_LATENCY_W, &out->latency_ms) || out->latency_ms > 2000) out->latency_ms = 0;
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_INPUT_W, out->input, _countof(out->input))) out->input[0] = L'\0';
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_INNAME_W, out->input_name, _countof(out->input_name))) out->input_name[0] = L'\0';
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_MODE_W, &out->mode) ||
        (out->mode != EMUSBK_VAUX_MODE_LOCAL && out->mode != EMUSBK_VAUX_MODE_LISTEN)) {
        out->mode = EMUSBK_VAUX_MODE_NETWORK;
    }
    return 1;
}

void VauxListenGet(EmuVauxListenCfg* out) {
    static wchar_t s[EMUNET_ALLOWED_MAX * 24];      // the UI thread's alone
    if (!out) return;
    memset(out, 0, sizeof(*out));
    // As the hub reads them (HubVauxListenPort, HubListenManage).
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, EMUSBK_VAUX_LISTEN_PORT_W,
                             &out->port) || out->port > 65535) {
        out->port = 0;
    }
    if (EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, EMUSBK_VAUX_LISTEN_ALLOWED_W,
                             s, _countof(s))) {
        out->n_allowed = EmuNetAllowParseList(s, out->allowed, EMUNET_ALLOWED_MAX);
    }
}

int VauxListenSet(EmuModel* m, const EmuVauxListenCfg* cfg) {
    static wchar_t s[EMUNET_ALLOWED_MAX * 24];
    int n;
    if (!cfg || !EmuSettingsEnsureKey(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W)) return 0;
    n = cfg->n_allowed < 0 ? 0 : cfg->n_allowed > EMUNET_ALLOWED_MAX ? EMUNET_ALLOWED_MAX
                                                                    : cfg->n_allowed;
    EmuNetAllowFormatList(cfg->allowed, n, s, _countof(s));
    int ok = EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, EMUSBK_VAUX_LISTEN_PORT_W,
                                 cfg->port <= 65535 ? cfg->port : 0);
    ok &= EmuSettingsSetString(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, EMUSBK_VAUX_LISTEN_ALLOWED_W, s);
    if (m && m->hub_api.nudge) m->hub_api.nudge();
    return ok;
}

int VauxSet(EmuModel* m, const wchar_t* name, const EmuVauxCfg* cfg) {
    wchar_t key[200];
    if (!name || !name[0] || !cfg) return 0;
    EmuVauxSettingsKeyW(name, key, _countof(key));
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, key)) return 0;
    // Every value written each time, so an edit can clear one (an empty
    // endpoint = the Player's default) rather than leave the old one.
    int ok = EmuSettingsSetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_HOST_W, cfg->host);
    ok &= EmuSettingsSetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_PORT_W, cfg->port <= 65535 ? cfg->port : 0);
    ok &= EmuSettingsSetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_ENDPOINT_W, cfg->endpoint);
    ok &= EmuSettingsSetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_EPNAME_W, cfg->endpoint_name);
    ok &= EmuSettingsSetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_LATENCY_W, cfg->latency_ms <= 2000 ? cfg->latency_ms : 0);
    ok &= EmuSettingsSetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_INPUT_W, cfg->input);
    ok &= EmuSettingsSetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_INNAME_W, cfg->input_name);
    ok &= EmuSettingsSetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_MODE_W,
                              cfg->mode == EMUSBK_VAUX_MODE_LOCAL ||
                              cfg->mode == EMUSBK_VAUX_MODE_LISTEN ? cfg->mode
                                                                   : EMUSBK_VAUX_MODE_NETWORK);
    if (m && m->hub_api.nudge) m->hub_api.nudge();
    return ok;
}

int VauxNameCheck(const EmuModel* m, const wchar_t* name, const wchar_t* except) {
    if (!name || !name[0]) return EMU_NAME_EMPTY;
    // The settings key rewrites ':' (EmuVauxSettingsKeyW), and the list
    // is read back from the keys: such a name would come back as another.
    if (wcschr(name, L':')) return EMU_NAME_BAD_CHAR;
    if (wcslen(name) >= 80) return EMU_NAME_TOO_LONG;
    const int rc = VirtualNameCheck(m, name);
    // Renaming to itself (a change of case): its own name is not taken.
    if (rc == EMU_NAME_DUPLICATE && except && _wcsicmp(name, except) == 0) return EMU_NAME_OK;
    return rc;
}

int VauxRename(EmuModel* m, const wchar_t* oldn, const wchar_t* newn) {
    wchar_t from[200], to[200];
    if (!oldn || !oldn[0] || !newn || !newn[0]) return 0;
    // A CHANGE OF CASE ONLY is no rename, as for a virtual (the rename
    // dialog treats it as unchanged): the key and every routing name are
    // the same registry names case-insensitively, so moving them would
    // set a value and then delete it - the route with it.
    if (_wcsicmp(oldn, newn) == 0) return 1;
    EmuVauxSettingsKeyW(oldn, from, _countof(from));
    EmuVauxSettingsKeyW(newn, to, _countof(to));
    if (_wcsicmp(from, to) == 0) return 1;          // the same key, sanitised
    if (!EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to)) return 0;
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, from);
    // Its row, its column in every other row, its mix and its strip move
    // with it - a Vasio's rename, keyed the same way.
    VirtualRenameState(oldn, newn);
    if (m && m->hub_api.nudge) m->hub_api.nudge();
    return 1;
}

void VauxForget(EmuModel* m, const wchar_t* name) {
    wchar_t key[200], col[100];
    if (!name || !name[0]) return;
    // The routes FIRST: a tick left without its settings would read to the
    // hub as a route to nothing. Both directions and its strip, as a
    // Vasio's delete; and a stage-3 `net_` column, should one be left.
    VirtualPurgeRouting(name);
    swprintf(col, _countof(col), EMUSBK_NET_COL_PREFIX_W L"%ls", name);
    RoutingColValueRename(col, NULL);
    EmuVauxSettingsKeyW(name, key, _countof(key));
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
    if (m && m->hub_api.nudge) m->hub_api.nudge();
}

// A field as stored: no tab or line break inside (they separate fields
// and records).
static void VauxKnownField(wchar_t* dst, size_t cch, const wchar_t* src) {
    size_t i = 0;
    for (; src && src[i] && i + 1 < cch; i++)
        dst[i] = (src[i] == L'\t' || src[i] == L'\n' || src[i] == L'\r') ? L' ' : src[i];
    dst[i] = L'\0';
}

#define VAUX_KNOWN_CCH (EMU_VAUX_KNOWN_MAX * (256 + 128 + 4) + 1)

int VauxKnownGet(const wchar_t* name, EmuVauxKnown* out) {
    wchar_t key[200], by[260];
    if (!name || !name[0] || !out) return 0;
    memset(out, 0, sizeof(*out));
    EmuVauxSettingsKeyW(name, key, _countof(key));
    wchar_t* buf = (wchar_t*)calloc(VAUX_KNOWN_CCH, sizeof(wchar_t));
    if (!buf) return 0;
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_KNOWN_W, buf, VAUX_KNOWN_CCH)) {
        free(buf);
        return 0;
    }
    if (EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_KNOWNBY_W, by, _countof(by))) {
        wchar_t* tab = wcschr(by, L'\t');
        if (tab) { *tab = L'\0'; wcsncpy_s(out->os, _countof(out->os), tab + 1, _TRUNCATE); }
        wcsncpy_s(out->player, _countof(out->player), by, _TRUNCATE);
    }
    // "<O|I><D|->\tid\tname" a line.
    for (wchar_t* line = buf; line && *line && out->n < EMU_VAUX_KNOWN_MAX; ) {
        wchar_t* next = wcschr(line, L'\n');
        if (next) *next++ = L'\0';
        wchar_t* t1 = wcschr(line, L'\t');
        wchar_t* t2 = t1 ? wcschr(t1 + 1, L'\t') : NULL;
        if (t1 && t2 && t1 - line >= 2) {
            EmuVauxKnownEp* e = &out->eps[out->n];
            *t1 = *t2 = L'\0';
            e->is_input   = line[0] == L'I';
            e->is_default = line[1] == L'D';
            wcsncpy_s(e->id, _countof(e->id), t1 + 1, _TRUNCATE);
            wcsncpy_s(e->name, _countof(e->name), t2 + 1, _TRUNCATE);
            if (e->id[0]) out->n++;
        }
        line = next;
    }
    free(buf);
    return 1;
}

int VauxKnownSet(const wchar_t* name, const EmuVauxKnown* k) {
    wchar_t key[200], by[260], f_id[256], f_name[128], f_player[128], f_os[128];
    if (!name || !name[0] || !k) return 0;
    EmuVauxSettingsKeyW(name, key, _countof(key));
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, key)) return 0;
    wchar_t* buf = (wchar_t*)calloc(VAUX_KNOWN_CCH, sizeof(wchar_t));
    if (!buf) return 0;
    size_t len = 0;
    for (int i = 0; i < k->n && i < EMU_VAUX_KNOWN_MAX; i++) {
        const EmuVauxKnownEp* e = &k->eps[i];
        if (!e->id[0]) continue;
        VauxKnownField(f_id, _countof(f_id), e->id);
        VauxKnownField(f_name, _countof(f_name), e->name);
        const int w = swprintf(buf + len, VAUX_KNOWN_CCH - len, L"%lc%lc\t%ls\t%ls\n",
                               e->is_input ? L'I' : L'O', e->is_default ? L'D' : L'-', f_id, f_name);
        // Whole records only, and within what a value holds everywhere (the
        // Mac's settings file takes 16 KB of UTF-8 a value): a list longer
        // than that keeps its first endpoints rather than a broken line.
        if (w < 0 || len + (size_t)w > 12000) { buf[len] = L'\0'; break; }
        len += (size_t)w;
    }
    VauxKnownField(f_player, _countof(f_player), k->player);
    VauxKnownField(f_os, _countof(f_os), k->os);
    swprintf(by, _countof(by), L"%ls\t%ls", f_player, f_os);
    int ok = EmuSettingsSetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_KNOWN_W, buf);
    ok &= EmuSettingsSetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_KNOWNBY_W, by);
    free(buf);
    return ok;
}

// AN IDLE BOX'S SETTINGS, read by the box settings' readers
// (engine/emusbk_box_settings.h) - the lookup and the checks its own ASIO
// driver applies, so the lists show what the driver would open with.
// `key` is empty for a box with no instance id: the default, never the
// root key's value.
static void IdleKey(const wchar_t* instance_id, wchar_t* key, size_t cch) {
    key[0] = L'\0';
    if (instance_id && instance_id[0]) EmuDeviceSettingsKeyW(instance_id, key, cch);
}

// The rate to display for an idle device: the stored one, else 48 kHz -
// the driver's default.
long IdleDefaultRate(const wchar_t* instance_id) {
    wchar_t key[220];
    IdleKey(instance_id, key, _countof(key));
    return key[0] ? (long)EmuBoxSetRateHz(key, 48000) : 48000;
}

// The buffer to display for an idle device, else the driver's default.
long IdleDefaultBuffer(const wchar_t* instance_id) {
    wchar_t key[220];
    IdleKey(instance_id, key, _countof(key));
    return key[0] ? (long)EmuBoxSetBufferFrames(key, EMUSBK_DEFAULT_BUFFER_FRAMES)
                  : EMUSBK_DEFAULT_BUFFER_FRAMES;
}

// URBs in flight for the latency display, else the driver's default.
long IdleDefaultUrbs(const wchar_t* instance_id) {
    wchar_t key[220];
    IdleKey(instance_id, key, _countof(key));
    return key[0] ? (long)EmuBoxSetUrbs(key, EMU_URBS_DEFAULT) : EMU_URBS_DEFAULT;
}

// Output / input latency in milliseconds - the figures the DLL's
// getLatencies() reports and its settings dialog shows, because all three
// are one call to the contract's EmuHwLatencyFrames (measured by loopback,
// 2026-09-26: the capture pipeline is NOT in the input figure - queued IN
// URBs delay nothing - and the box's residual is). A copy of the formula
// here once said the input was 2 ms shorter than the dialog did; one
// function is what keeps the lists and the dialog from disagreeing again.
double OutLatencyMsForDisplay(unsigned int pid, long rate_hz, int alts_1ms, long cal,
                              long buf_frames, long urbs) {
    if (rate_hz <= 0 || buf_frames <= 0 || urbs <= 0) return 0.0;
    long in_frames = 0, out_frames = 0;
    EmuHwLatencyFrames(pid, (int)rate_hz, alts_1ms, cal, buf_frames,
                       urbs * (rate_hz / 1000), &in_frames, &out_frames);
    return (double)out_frames * 1000.0 / (double)rate_hz;
}

double InLatencyMsForDisplay(unsigned int pid, long rate_hz, int alts_1ms, long cal,
                             long buf_frames, long urbs) {
    if (rate_hz <= 0 || buf_frames <= 0 || urbs <= 0) return 0.0;
    long in_frames = 0, out_frames = 0;
    EmuHwLatencyFrames(pid, (int)rate_hz, alts_1ms, cal, buf_frames,
                       urbs * (rate_hz / 1000), &in_frames, &out_frames);
    return (double)in_frames * 1000.0 / (double)rate_hz;
}

// This unit's own latency calibration for (rate, poll form), or
// EMU_LATENCY_CAL_NONE - the value the DLL's getLatencies() reads from the
// same key (EmuAsioDriver::LoadLatencyCal), through the contract's name and
// plausibility rule.
long IdleLatencyCal(const wchar_t* instance_id, long rate_hz, int alts_1ms) {
    wchar_t key[220];
    IdleKey(instance_id, key, _countof(key));
    return EmuBoxLatencyCal(key, (int)rate_hz, alts_1ms);   // empty key: none
}

// The unit's settings key, as ReadDeviceDword builds it.
static void LatencyCalKey(const wchar_t* instance_id, wchar_t* key, size_t cch) {
    wchar_t safe[128];
    SanitiseInstanceForKey(instance_id, safe, _countof(safe));
    swprintf(key, cch, EMUSBK_REG_DEVICES_FMT_W, safe);
}

int LatencyCalSave(const wchar_t* instance_id, long rate_hz, int alts_1ms, long residual) {
    wchar_t key[200], name[32];
    if (!instance_id || !instance_id[0] || rate_hz <= 0) return 0;
    // Only what the readers would accept: a value they reject is a value
    // that silently does nothing.
    if (EmuLatencyCalFromStored((unsigned long)(unsigned int)(int)residual, (int)rate_hz)
            == EMU_LATENCY_CAL_NONE) {
        return 0;
    }
    LatencyCalKey(instance_id, key, _countof(key));
    EmuLatencyCalValueName(name, (int)rate_hz, alts_1ms);
    return EmuSettingsSetDword(EMU_SETTINGS_USER, key, name,
                               (DWORD)(unsigned int)(int)residual);
}

void LatencyCalClearAll(const wchar_t* instance_id) {
    wchar_t key[200], name[32];
    if (!instance_id || !instance_id[0]) return;
    LatencyCalKey(instance_id, key, _countof(key));
    for (int r = 0; r < EMUSBK_RATE_COUNT; r++) {
        for (int p = 0; p < 2; p++) {
            EmuLatencyCalValueName(name, EMUSBK_RATES[r], p);
            EmuSettingsDeleteValue(EMU_SETTINGS_USER, key, name);   // absent -> harmless
        }
    }
}

int LatencyCalAny(const wchar_t* instance_id) {
    for (int r = 0; r < EMUSBK_RATE_COUNT; r++) {
        for (int p = 0; p < 2; p++) {
            if (IdleLatencyCal(instance_id, EMUSBK_RATES[r], p) != EMU_LATENCY_CAL_NONE) return 1;
        }
    }
    return 0;
}

// Will an idle device run on the 1 ms alts at `rate_hz`? Its saved poll
// mode and channel count, through the contract's rule - the same answer
// the DLL's getLatencies() gets from its own copy of those settings.
int IdleStreamsOn1ms(const wchar_t* instance_id, long rate_hz) {
    wchar_t key[220];
    int poll = EMU_POLL_US_05, ch = 2;
    IdleKey(instance_id, key, _countof(key));
    if (key[0]) {
        poll = EmuBoxSetPollUs(key, EMU_POLL_US_05);
        // 2 or 4; the model is not known here, so no clamp to it (as before).
        ch   = EmuBoxSetOutChannels(key, 2, 1);
    }
    return EmuStreamsOn1msAlts(poll == EMU_POLL_US_1, (int)rate_hz, ch);
}

// Is the routing hub (this panel) streaming the mix to device `idx`?
// The hub publishes the device's shared state like any ASIO client, so
// the row already reads as Streaming with the right rate/buffer — this
// only decides the "In use by" LABEL, which names the matrix cell the
// user would uncheck to release the device rather than the process.
// `owner_pid` is the claim published in the device's shared state; pass
// 0 when unknown. A claim held by THIS process, or by the process hosting
// the hub (m->hub_host_pid), is our routing's - the hub's, or on Windows a
// bridge agent's - and the label names the matrix cell for either. That
// alone identifies the owner even before the first hub status arrives.
// Without that shortcut the first list paint showed the exe name and
// flipped to "Mixer Out" a moment later.
int HubOwnsDevice(EmuModel* m, int idx, LONG owner_pid) {
    if (!m || idx < 0 || idx >= m->n_devs) return 0;
    if (owner_pid > 0 && (DWORD)owner_pid == EmuProcessId()) return 1;
    if (owner_pid > 0 && m->hub_host_pid &&
        (unsigned long)owner_pid == m->hub_host_pid) return 1;
    if (!m->hub_valid || !m->hub.pump_running)        return 0;
    if (m->hub.pump_state != EMUSBK_HUB_PUMP_RUNNING)  return 0;
    if (!m->hub.dest_hw_key[0]) return 0;
    wchar_t key[32];
    swprintf(key, _countof(key), EMUSBK_HW_KEY_FMT_W,
             InstanceIdHash(m->devs[idx].instance_id));
    return _wcsicmp(key, m->hub.dest_hw_key) == 0;
}

// =====================================================================
// Virtual endpoints: the slot pool, the name rules, and what a purge,
// a rename and a reset do to the stored routing (3c third slice).
// The slot WRITES are the platform's: an elevated reg add on Windows,
// the preferences domain on the Mac.
// =====================================================================

// Kind of slot `i`, read straight from the registry rather than from
// m->virtuals[].
//
// The counters below run while the Add dialog is open, and have to see
// slots exactly as they are on disk - including any created since the
// panel last enumerated. Absent reads as virtual, so slots written before
// bridges existed keep their meaning with no migration.
int VirtualSlotKind(int i) {
    wchar_t key[80];
    swprintf(key, _countof(key),
             EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", i);
    DWORD v = EMU_SLOT_VIRTUAL;
    if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &v)) {
        return EMU_SLOT_VIRTUAL;
    }
    return (v == EMU_SLOT_BRIDGE) ? EMU_SLOT_BRIDGE : EMU_SLOT_VIRTUAL;
}

// Is virtual slot `i` unused? A slot counts as empty when its key is
// absent, or present with no usable Name — deleting an endpoint wipes
// the subkey, but a half-written one should not strand the slot either.
// Does virtual slot `i` carry exactly this Name in the slot table - and,
// with kind >= 0, exactly this Kind? What an ELEVATED slot write is judged
// by afterwards (audit 2 EP2): its command line chains `reg` and
// `regsvr32`, so its exit code cannot say which step failed, and only the
// table says whether the slot changed. The routing follows the slot, never
// the exit code.
int VirtualSlotHolds(int i, const wchar_t* name, int kind) {
    if (!name || !name[0]) return 0;
    wchar_t key[80];
    swprintf(key, _countof(key),
             EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", i);
    wchar_t cur[80] = L"";
    if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", cur, _countof(cur)) ||
        wcscmp(cur, name) != 0) {
        return 0;
    }
    if (kind < 0) return 1;
    DWORD k = 0;
    return EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &k) && (int)k == kind;
}

int VirtualSlotIsEmpty(int i) {
    wchar_t key[80];
    swprintf(key, _countof(key),
             EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", i);
    wchar_t name[80] = L"";
    // No key at all, no Name, or an empty one: all read as empty.
    return !EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", name, _countof(name));
}

// Find the lowest-index empty virtual slot (no Name or empty Name).
// Returns -1 if all 32 slots are taken.
int FirstEmptyVirtualSlot(void) {
    for (int i = 0; i < EMU_MODEL_MAX_SLOTS; i++) {
        if (VirtualSlotIsEmpty(i)) return i;
    }
    return -1;
}

// TWO different questions, deliberately kept apart.
//
// Virtuals and bridges share ONE pool of EMU_MODEL_MAX_SLOTS slots, and each
// kind has its own ceiling inside it (24 + 8 = 32, so a full complement
// of one never starves the other).
//
//   CountFreePoolSlots()      how many slots are free AT ALL - what the
//                             "of N available" label reports, and the
//                             same number whichever kind is selected,
//                             because the pool is what is shared.
//   CountCreatableOfKind()    how many of THIS kind can actually be
//                             created - the pool, capped by that kind's
//                             remaining ceiling. Every clamp uses this.
//
// Conflating them is what made the label read "of 8 available" for a
// bridge when 27 slots were free: 8 is a ceiling on bridges, not a fact
// about the pool.
int CountFreePoolSlots(void) {
    int n = 0;
    for (int i = 0; i < EMU_MODEL_MAX_SLOTS; i++) {
        if (VirtualSlotIsEmpty(i)) n++;
    }
    return n;
}

// The slot range a kind is allocated from. The pool is partitioned, so
// the ceiling IS the range: there is no separate count to keep in step.
void SlotRangeForKind(int kind, int* lo, int* hi) {
    if (kind == EMU_SLOT_BRIDGE) {
        *lo = EMUSBK_BRIDGE_SLOT_LO; *hi = EMUSBK_BRIDGE_SLOT_HI;
    } else {
        *lo = EMUSBK_VIRT_SLOT_LO;   *hi = EMUSBK_VIRT_SLOT_HI;
    }
}

// The hw_ routing key for a device row - the same FNV-1a hash of the
// instance id that the matrix columns and the hub use, so an aggregate
// names its members by exactly the identity everything else does.
void DevHwKey(const EmuModel* m, int idx, wchar_t* out, size_t cch) {
    if (out && cch) out[0] = L'\0';
    if (!m || idx < 0 || idx >= m->n_devs) return;
    swprintf(out, cch, EMUSBK_HW_KEY_FMT_W,
             InstanceIdHash(m->devs[idx].instance_id));
}

// How many more of this kind can be created: its ceiling minus the ones
// that EXIST, limited by the slots actually left.
//
// Counted by KIND, not by range occupancy. The partition is where a new
// endpoint PREFERS to live, not a wall - a legacy virtual sitting in the
// bridge range must not silently reduce how many bridges you may have,
// or the ceiling would depend on the order things were created in years
// ago. Allocation spills out of the preferred range when it has to, so
// this number is always satisfiable.
int CountCreatableOfKind(int kind) {
    // No bridge can be created without its driver (EmuBridgeAvailable):
    // the node the slot needs could never come up.
    if (kind == EMU_SLOT_BRIDGE && !EmuBridgeAvailable()) return 0;
    int free_pool = 0, n_virt = 0, n_bridge = 0;
    for (int i = 0; i < EMU_MODEL_MAX_SLOTS; i++) {
        if (VirtualSlotIsEmpty(i)) { free_pool++; continue; }
        if (VirtualSlotKind(i) == EMU_SLOT_BRIDGE) n_bridge++;
        else                                                n_virt++;
    }
    const int cap  = (kind == EMU_SLOT_BRIDGE) ? EMUSBK_MAX_BRIDGES
                                               : EMUSBK_MAX_VIRTUALS;
    const int used = (kind == EMU_SLOT_BRIDGE) ? n_bridge : n_virt;
    int spare = cap - used;
    if (spare < 0) spare = 0;
    return (free_pool < spare) ? free_pool : spare;
}

// Names a batch would create, given the typed text and a count.
//
// ONE implementation, used by both the dialog's preview and the code
// that actually creates them. Written twice they would drift, and the
// preview would then be a confident lie about what OK is going to do.
//
// count 1  -> the typed text verbatim: asking for one "Talkback" must
//             not produce "Talkback1".
// count >1 -> trailing digits of the typed text are a HINT, not part of
//             the stem ("Vasio7" and "Vasio" both mean the Vasio
//             family), and numbering continues from the highest member
//             that already exists rather than restarting onto a
//             collision.
//
// Returns the number of names produced, or 0 when the text cannot be
// numbered (empty, or nothing but digits).
int VirtualBatchNames(const EmuModel* m, const wchar_t* typed,
                             int count, wchar_t names[][80], int max_names) {
    if (!typed || !typed[0] || count < 1 || max_names < 1) return 0;

    if (count == 1) {
        wcsncpy_s(names[0], 80, typed, _TRUNCATE);
        return 1;
    }

    wchar_t stem[80];
    wcsncpy_s(stem, _countof(stem), typed, _TRUNCATE);
    size_t sl = wcslen(stem);
    while (sl > 0 && stem[sl - 1] >= L'0' && stem[sl - 1] <= L'9') {
        stem[--sl] = L'\0';
    }
    if (sl == 0) return 0;          // nothing but digits: no stem

    // Highest number already used by this stem. Matched on the stem
    // ONLY, so "Vasio2" counts toward "Vasio" but "VasioB2" does not.
    int highest = 0;
    for (int i = 0; m && i < m->n_virtuals; i++) {
        const wchar_t* nm = m->virtuals[i].name;
        if (_wcsnicmp(nm, stem, sl) != 0) continue;
        const wchar_t* tail = nm + sl;
        if (!*tail) continue;                        // exactly the stem
        int v = 0;
        for (const wchar_t* p = tail; *p; p++) {
            if (*p < L'0' || *p > L'9') { v = -1; break; }
            v = v * 10 + (*p - L'0');
        }
        if (v > highest) highest = v;
    }

    int n = 0;
    for (int i = 0; i < count && n < max_names; i++) {
        swprintf(names[n], 80, L"%ls%d", stem, highest + 1 + i);
        n++;
    }
    return n;
}

// Default name for a kind: Vasio<n> or Bridge<n>, numbered from the
// slots of THAT kind already in use rather than from the slot index, so
// the two series stay independent in a shared pool.
//
// On the Mac, Vaudio<n> (owner, 2026-11-29): there is no ASIO and no WDM
// bridge there - a virtual is ONE Core Audio device that system sounds,
// players and DAWs all use (macos/hubd/vdev.h), so one family, named for
// what it is, as the Linux daemon's virtuals are (linux/hubd/vaudio.c).
// The Mac panel offers no Bridge kind.
void VirtualSuggestName(const EmuModel* m, int kind,
                               wchar_t* out, size_t cch) {
#ifdef __APPLE__
    const wchar_t* stem = (kind == EMU_SLOT_BRIDGE) ? L"Bridge" : L"Vaudio";
#else
    const wchar_t* stem = (kind == EMU_SLOT_BRIDGE) ? L"Bridge" : L"Vasio";
#endif
    int highest = 0;
    for (int i = 0; m && i < m->n_virtuals; i++) {
        if (m->virtuals[i].kind != kind) continue;
        const size_t sl = wcslen(stem);
        if (_wcsnicmp(m->virtuals[i].name, stem, sl) != 0) continue;
        const int n = _wtoi(m->virtuals[i].name + sl);
        if (n > highest) highest = n;
    }
    swprintf(out, cch, L"%ls%d", stem, highest + 1);
}

// The same for a VAUX: "Vaux<n>", one past the highest in use.
void VauxSuggestName(const EmuModel* m, wchar_t* out, size_t cch) {
    const wchar_t* stem = L"Vaux";
    const size_t sl = wcslen(stem);
    int highest = 0;
    for (int i = 0; m && i < m->n_vaux; i++) {
        if (_wcsnicmp(m->vaux[i], stem, sl) != 0) continue;
        const int n = _wtoi(m->vaux[i] + sl);
        if (n > highest) highest = n;
    }
    swprintf(out, cch, L"%ls%d", stem, highest + 1);
}

// Is this text still one of OUR suggestions, rather than something the
// user typed? Only then may the type switcher replace it.
int VirtualNameIsSuggestion(const wchar_t* s) {
    if (!s || !s[0]) return 1;                 // empty: nothing to lose
    // Every platform's stems: a store carried between machines keeps its
    // names, and a suggestion made on one is still a suggestion on another.
    const wchar_t* stems[5] = { L"Vasio", L"Vaudio", L"Bridge", L"Netpoint", L"Vaux" };
    for (int k = 0; k < 5; k++) {
        const size_t sl = wcslen(stems[k]);
        if (_wcsnicmp(s, stems[k], sl) != 0) continue;
        const wchar_t* p = s + sl;
        if (!*p) continue;                     // bare stem: user typed it
        while (*p) { if (*p < L'0' || *p > L'9') return 0; p++; }
        return 1;                              // stem + digits only
    }
    return 0;
}

// Drop every route a DEVICE takes part in, both directions.
//
// Needed when a device joins an aggregate: the matrix stops drawing its
// row and column, but the REGISTRY is what the hub reads, and a route
// left there would keep a second owner pointed at hardware the
// aggregate now holds whole. Observed on the first test - a bridge was
// still routed into a member after aggregating it.
//
// Same shape as VirtualPurgeRouting, and deliberately a separate
// function rather than a parameterised one: a device's ROW key and its
// COLUMN value are the same string, where a virtual's are `<name>` and
// `vin_<name>`, and folding two spellings into one helper is how the
// wrong one gets used.
void DevicePurgeRouting(const wchar_t* hw_key) {
    if (!hw_key || !hw_key[0]) return;

    // 1. Its own row: its capture feeding anything.
    wchar_t key[300];
    swprintf(key, _countof(key), EMUSBK_REG_ROUTING_FMT_W, hw_key);
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);

    // 2. Its column: everything feeding its playback.
    RoutingColValueDelete(hw_key);

    // 3. And the mix it was pointed at, so a later re-route does not
    //    inherit a selection made for a different arrangement.
    EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W L"\\SinkMix", hw_key);
}

// Remove every trace of a virtual from HKCU.
//
// Deleting Routing\<name> only drops the routes that START at it. Routes
// that TARGET it live as a "vin_<name>" value inside OTHER rows' keys —
// MixerOut's, another virtual's, a device's capture row — and were left
// behind, so the registry kept accumulating references to endpoints that
// no longer exist. The hub skips them (nothing resolves), which is why
// it never showed up as a fault, but a recreated virtual of the same
// name would silently inherit them.
void VirtualPurgeRouting(const wchar_t* name) {
    if (!name || !name[0]) return;

    // 1. Its own row: everything it fed.
    //
    // RegDeleteTree clears a key's VALUES and SUBKEYS but leaves the key
    // itself standing, so deleting an endpoint used to leave an empty
    // `Routing\<name>` shell behind for every one ever created. Harmless
    // to the router — an empty row reads as no routes — but they
    // accumulate, and anyone auditing the tree sees endpoints that no
    // longer exist. Delete the key too.
    wchar_t key[300];
    swprintf(key, _countof(key), EMUSBK_REG_ROUTING_FMT_W, name);
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);   // absent -> harmless

    // 2. Its column: every OTHER row that fed it.
    wchar_t colval[100];
    swprintf(colval, _countof(colval), L"vin_%ls", name);
    RoutingColValueDelete(colval);

    // 3. Its mixer strip settings (gain / pan / mute / solo), which are
    // keyed by name and would otherwise be reapplied to a new endpoint
    // that happened to reuse it.
    swprintf(key, _countof(key),
             EMUSBK_REG_MIXER_W L"\\Strips\\%ls", name);
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);

    // 4. Its own settings page's choices (its buffer), for the same reason.
    swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, name);
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
}

// Purge every BRIDGE endpoint's routing and mixer strip: VirtualPurgeRouting
// for each slot of kind bridge that has a name - what the panel's Delete
// does per endpoint, for all of them at once. For removing the bridge
// component WITH its settings (the installer, through emusbk_hubd.exe
// --purge-bridge-routing), BEFORE the slots themselves go, while the names
// still exist. The slots are read straight from the store: the model's
// endpoint list leaves bridges out once their driver is gone
// (EmuBridgeAvailable), which is exactly when this runs. Per user, like the
// routing itself. Returns how many endpoints it purged.
int BridgesPurgeRouting(void) {
    int n = 0;
    for (int i = 0; i < EMU_MODEL_MAX_SLOTS; i++) {
        if (VirtualSlotKind(i) != EMU_SLOT_BRIDGE) continue;
        wchar_t key[80];
        wchar_t name[80] = L"";
        swprintf(key, _countof(key), EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", i);
        if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", name, _countof(name)) ||
            !name[0]) {
            continue;
        }
        VirtualPurgeRouting(name);
        n++;
    }
    return n;
}

// THE FIRST-RUN ROUTING (the owner, 2026-10-15). Out of the box, a user
// who installed the system-audio bridge hears Windows through their E-mu
// box and records from it, with nothing to set up:
//
//   <bridge> -> Mixer In    Windows playback into the mix
//   Mixer Out -> <box>      the mix out of the box
//   <box> -> <bridge>       the box's input, to Windows recording
//
// Through the Mixer rather than <bridge> -> <box> directly: a DAW can then
// join later (its virtual -> Mixer In) without taking the box's column from
// Windows, which a direct route, the column's single source, would force.
//
// ONCE PER USER, and only for a user with NO configuration: a key under
// Routing - even for a route since unticked - means someone has set this
// up, and that is never overwritten. The cells are applied by the clicks a
// user would make (MatrixApplyClick), so they obey every rule a click does.
// The box is the first CONNECTED routable one in the matrix's order, at the
// moment one is first seen; boxes connected after that are left alone.
//
// Called on a tick by whatever hosts the bridges (on Windows the hub
// service), with the endpoint list (VirtualsEnumerate) current. The device
// list and the routing are read here, so the caller's model is refreshed.
int FirstRunRoutingApply(EmuModel* m, wchar_t* bridge, size_t bridge_cch, int* dev) {
    if (bridge && bridge_cch) bridge[0] = L'\0';
    if (dev) *dev = -1;
    if (!m) return EMU_FIRSTRUN_WAIT;

    DWORD done = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, FIRSTRUN_KEY, FIRSTRUN_VALUE, &done) && done) {
        return EMU_FIRSTRUN_DONE;
    }
    {
        EmuSettingsKey k;
        if (EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_ROUTING_W, &k)) {
            wchar_t sub[128];
            const int configured = EmuSettingsEnumSubkey(&k, 0, sub, _countof(sub));
            EmuSettingsClose(&k);
            if (configured) {
                EmuSettingsSetDword(EMU_SETTINGS_USER, FIRSTRUN_KEY, FIRSTRUN_VALUE, 1);
                return EMU_FIRSTRUN_DONE;
            }
        }
    }

    // The first bridge in the endpoint order (bridges first, A-Z): Bridge1
    // on a fresh install. None - not installed, or its driver is gone - is
    // a wait, not a decision: the bridge may be installed later.
    int vi = -1;
    for (int i = 0; i < m->n_virtuals; i++) {
        if (m->virtuals[i].kind == EMU_SLOT_BRIDGE) { vi = i; break; }
    }
    if (vi < 0) return EMU_FIRSTRUN_WAIT;

    DevicesEnumerate(m);
    RoutingLoadAll(m);
    int di = -1;
    for (int i = 0; i < m->n_devs_routable && i < EMU_MODEL_MAX_DEVS; i++) {
        if (m->dev_present[i]) { di = i; break; }
    }
    if (di < 0) return EMU_FIRSTRUN_WAIT;

    const int nv = m->n_virtuals;
    const int cells[3][2] = {
        { 1 + vi,      0          },     // bridge -> Mixer In
        { 0,           1 + nv + di },    // Mixer Out -> box
        { 1 + nv + di, 1 + vi     },     // box -> bridge
    };
    for (int i = 0; i < 3; i++) {
        const int r = cells[i][0], c = cells[i][1];
        // A click TOGGLES: a cell already on is left as it is.
        if (!MatrixCellForbidden(m, r, c) && !m->routing[r][c]) MatrixApplyClick(m, r, c);
    }
    EmuSettingsSetDword(EMU_SETTINGS_USER, FIRSTRUN_KEY, FIRSTRUN_VALUE, 1);
    if (bridge && bridge_cch) wcsncpy_s(bridge, bridge_cch, m->virtuals[vi].name, _TRUNCATE);
    if (dev) *dev = di;
    return EMU_FIRSTRUN_APPLIED;
}

// Move a virtual's HKCU state from one name to another.
//
// Routing is keyed BY NAME in three places, and a rename that misses any
// of them silently drops the endpoint's configuration:
//
//   Routing\<name>            the routes STARTING at it
//   vin_<name> values         the routes TARGETING it, inside other rows
//   Mixer\Strips\<name>       its fader, balance, mute and solo
//
// Copy-then-delete rather than move: RegCopyTree can fail (permissions,
// a key held open), and a half-completed move would lose routing
// outright. This way a failure leaves the old name's state intact.
void VirtualRenameState(const wchar_t* oldn, const wchar_t* newn) {
    if (!oldn || !newn || !oldn[0] || !newn[0]) return;

    wchar_t from[300], to[300];

    // 1. Its own row.
    swprintf(from, _countof(from), EMUSBK_REG_ROUTING_FMT_W, oldn);
    swprintf(to,   _countof(to),   EMUSBK_REG_ROUTING_FMT_W, newn);
    // Copy, then delete the original only once the copy is in place.
    if (EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to)) {
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, from);
    }

    // 2. Its column, in every other row (and the sink mix, where a
    //    vin_ value never exists - harmless).
    {
        wchar_t oldval[100], newval[100];
        swprintf(oldval, _countof(oldval), L"vin_%ls", oldn);
        swprintf(newval, _countof(newval), L"vin_%ls", newn);
        RoutingColValueRename(oldval, newval);
    }

    // 3. Its mixer strip settings.
    swprintf(from, _countof(from),
             EMUSBK_REG_MIXER_W L"\\Strips\\%ls", oldn);
    swprintf(to,   _countof(to),
             EMUSBK_REG_MIXER_W L"\\Strips\\%ls", newn);
    // Copy, then delete the original only once the copy is in place.
    if (EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to)) {
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, from);
    }

    // 4. Its own settings (its buffer), the same way.
    swprintf(from, _countof(from), EMUSBK_REG_ENDPOINTS_FMT_W, oldn);
    swprintf(to,   _countof(to),   EMUSBK_REG_ENDPOINTS_FMT_W, newn);
    if (EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to)) {
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, from);
    }
}

// A VASIO'S OWN SETTINGS (EMUSBK_REG_ENDPOINTS_FMT_W): its buffer in whole
// milliseconds (0 = the default, EmuVirtualBufferFrames) and Force. The
// driver reads the same two values (ReadEndpointSettings).
void EndpointSettingsGet(const wchar_t* name, unsigned long* ms, int* force) {
    wchar_t key[200];
    DWORD v = 0;
    if (ms) *ms = 0;
    if (force) *force = 0;
    if (!name || !name[0]) return;
    swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, name);
    if (ms && EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_BUFFER_MS_W, &v) &&
        v >= EMU_VBUF_MS_MIN && v <= EMU_VBUF_MS_MAX) {
        *ms = v;
    }
    v = 0;
    if (force && EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_FORCE_BUFFER_W, &v) && v) {
        *force = 1;
    }
}

// Write them. Back to the default (0, no Force) removes the key, so a
// preset records nothing for an endpoint nobody set. 1 = written.
int EndpointSettingsSet(const wchar_t* name, unsigned long ms, int force) {
    wchar_t key[200];
    if (!name || !name[0]) return 0;
    swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, name);
    if (ms > EMU_VBUF_MS_MAX || ms < EMU_VBUF_MS_MIN) ms = 0;   // outside the rule: the default
    if (ms == 0 && !force) {
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
        return 1;
    }
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, key)) return 0;
    return EmuSettingsSetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_BUFFER_MS_W, (DWORD)ms) &&
           EmuSettingsSetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_FORCE_BUFFER_W, force ? 1u : 0u);
}

// A BRIDGE'S OWN SETTINGS, in the same key (owner, 2026-12-05): its two
// cushions in whole ms, 0 = Auto. Free up to EMU_BRIDGE_BUF_MS_MAX; its
// agent in the hub service reads the same values and fits them to the ring
// at the rate it runs. Moved by a rename and removed by a delete with the
// key, as a Vasio's are.
void BridgeBuffersGet(const wchar_t* name, unsigned long* play_ms, unsigned long* rec_ms) {
    wchar_t key[200];
    DWORD v = 0;
    if (play_ms) *play_ms = 0;
    if (rec_ms) *rec_ms = 0;
    if (!name || !name[0]) return;
    swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, name);
    if (play_ms && EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_PLAY_MS_W, &v) &&
        v <= EMU_BRIDGE_BUF_MS_MAX) {
        *play_ms = v;
    }
    v = 0;
    if (rec_ms && EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_REC_MS_W, &v) &&
        v <= EMU_BRIDGE_BUF_MS_MAX) {
        *rec_ms = v;
    }
}

// Write them. Both Auto removes the key, so a preset records nothing for a
// bridge nobody set. 1 = written.
int BridgeBuffersSet(const wchar_t* name, unsigned long play_ms, unsigned long rec_ms) {
    wchar_t key[200];
    if (!name || !name[0]) return 0;
    swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, name);
    if (play_ms > EMU_BRIDGE_BUF_MS_MAX) play_ms = 0;   // outside the rule: Auto
    if (rec_ms > EMU_BRIDGE_BUF_MS_MAX) rec_ms = 0;
    if (play_ms == 0 && rec_ms == 0) {
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
        return 1;
    }
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, key)) return 0;
    return EmuSettingsSetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_PLAY_MS_W, (DWORD)play_ms) &&
           EmuSettingsSetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_REC_MS_W, (DWORD)rec_ms);
}

// Every row key under HKCU\Software\emusbk\Routing, collected FIRST so
// the caller edits them afterwards: reopening each child for write
// inside the parent's enumeration is not worth the risk of an index
// shuffle. Five walks used to spell this loop out (audit, Phase 3).
// Every routing row's name - ALL of them, on the heap (audit 2 L2). Rows
// accumulate (a box's hw_ row for each USB port it was ever on, agg_ rows),
// and the 64-row table this used to fill skipped the rest without a word -
// leaving exactly the orphans its callers exist to remove. free() the
// result; NULL with *n_out 0 when there are none or memory ran out.
//
// The 4096 ceiling is not a limit anyone reaches: it bounds the walk where
// a settings back end's enumeration repeats itself (audit 2 SL3, the
// Linux/macOS store past 64 subkeys) instead of ending.
typedef wchar_t EmuRoutingRow[128];
static EmuRoutingRow* RoutingRowsCollect(DWORD* n_out) {
    EmuSettingsKey root;
    EmuRoutingRow* rows = NULL;
    DWORD n = 0, cap = 0;
    *n_out = 0;
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_ROUTING_W, &root)) {
        return NULL;
    }
    for (unsigned i = 0; i < 4096u; i++) {
        wchar_t sub[128];
        if (!EmuSettingsEnumSubkey(&root, i, sub, _countof(sub))) break;
        if (n == cap) {
            const DWORD ncap = cap ? cap * 2 : 64;
            EmuRoutingRow* grown = (EmuRoutingRow*)realloc(rows, (size_t)ncap * sizeof(EmuRoutingRow));
            if (!grown) break;               // keep the rows already read
            rows = grown;
            cap  = ncap;
        }
        wcsncpy_s(rows[n], 128, sub, _TRUNCATE);
        n++;
    }
    EmuSettingsClose(&root);
    *n_out = n;
    return rows;
}

// Remove one column value from every routing row. The caller spells
// the value: a device's column is its hw_ key, a virtual's is
// vin_<name>, and keeping that spelling at the call site is what
// stops the wrong one being used.
void RoutingColValueDelete(const wchar_t* colval) {
    if (!colval || !colval[0]) return;
    DWORD n_rows = 0;
    EmuRoutingRow* rows = RoutingRowsCollect(&n_rows);
    for (DWORD i = 0; i < n_rows; i++) {
        wchar_t rk[300];
        swprintf(rk, _countof(rk), EMUSBK_REG_ROUTING_FMT_W, rows[i]);
        EmuSettingsDeleteValue(EMU_SETTINGS_USER, rk, colval);   // absent -> harmless
    }
    free(rows);
}

// Rename - or with `newval == NULL`, DELETE - a column value everywhere
// the routing stores one.
//
// A column key that carries a NAME has to move when the name does. Miss
// it and the route survives in the registry pointing at an endpoint that
// no longer exists: invisible to the matrix, which cannot draw a column
// it has no endpoint for, and still perfectly readable by the hub, which
// has no idea the panel cannot see it.
//
// That is not hypothetical. `agg_` keys shipped one build before this
// function did, an aggregate was renamed, and the route was left behind
// as `agg_<old name>` with the matrix showing nothing ticked - the exact
// failure the comment above VirtualRenameState warns about, committed
// while adding a fourth name-keyed place for it to happen in.
//
// Every tree keyed by the same column key:
//   Software\emusbk\Routing\<row>      value <col>
//   Software\emusbk\Mixer\SinkMix      value <col>
//   Software\emusbk\Mixer\SinkPair     value <col>   an aggregate's or a box's pair
//   Software\emusbk\Mixer\SinkPairs    value <col>   the mixer's mirror ticks
//   Software\emusbk\Mixer\SourcePair   value <col>   an aggregate's row is keyed
//                                                    by the same `agg_<name>`
// The three pair trees were missed until 2026-10-30: a renamed aggregate's
// routes came back on 1/2.
void RoutingColValueRename(const wchar_t* oldval, const wchar_t* newval) {
    if (!oldval || !oldval[0]) return;

    // Every routing row.
    DWORD n_rows = 0;
    EmuRoutingRow* rows = RoutingRowsCollect(&n_rows);
    for (DWORD i = 0; i < n_rows; i++) {
        wchar_t rk[300];
        swprintf(rk, _countof(rk),
                 EMUSBK_REG_ROUTING_FMT_W, rows[i]);
        DWORD data = 0;
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, rk, oldval, &data)) {
            if (newval && newval[0]) {
                EmuSettingsSetDword(EMU_SETTINGS_USER, rk, newval, data);
            }
            EmuSettingsDeleteValue(EMU_SETTINGS_USER, rk, oldval);
        }
    }
    free(rows);

    // The sink's mix, its pair and ticks, and an aggregate's source pair.
    static const wchar_t* const kTrees[] = {
        ROUTING_SINKMIX_KEY, ROUTING_SINKPAIR_KEY, EMUSBK_REG_SINKPAIRS_W,
        ROUTING_SRCPAIR_KEY,
    };
    for (size_t t = 0; t < sizeof(kTrees) / sizeof(kTrees[0]); t++) {
        DWORD data = 0;
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kTrees[t], oldval, &data)) {
            if (newval && newval[0]) {
                EmuSettingsSetDword(EMU_SETTINGS_USER, kTrees[t], newval, data);
            }
            EmuSettingsDeleteValue(EMU_SETTINGS_USER, kTrees[t], oldval);
        }
    }
}

// Why a user-entered name is refused, or EMU_NAME_OK. Rules:
//   - non-empty
//   - <= 64 chars (registry key + ASIO host-key would otherwise truncate)
//   - no character that breaks registry key or ASIO host-key parsing
//   - not a reserved word, not already in use by another active virtual
// The UI words the verdict (ValidateVirtualName in the Windows panel).
int VirtualNameCheck(const EmuModel* m, const wchar_t* name) {
    if (!name || !name[0]) return EMU_NAME_EMPTY;
    size_t len = wcslen(name);
    if (len > 64) return EMU_NAME_TOO_LONG;
    // Reject path separators / control chars, AND every cmd.exe
    // metacharacter. On Windows the name is interpolated into an
    // ELEVATED `cmd.exe /c reg add ... /d "<name>"` command line (see
    // AddVirtualAction / RunElevatedCmd). A name containing a quote or an
    // ampersand would break out of the quoting and run whatever follows
    // it with administrator rights; more mundanely, an unescaped `&`
    // simply truncates the reg add. Neither is acceptable, and no
    // legitimate endpoint name needs these - so the rule is the same on
    // every platform, and a preset written on one loads on the other.
    for (size_t i = 0; i < len; i++) {
        wchar_t c = name[i];
        if (c == L'\\' || c == L'/' || c < 0x20 ||
            c == L'"'  || c == L'&' || c == L'|' || c == L'^' ||
            c == L'<'  || c == L'>' || c == L'%' || c == L'!') {
            return EMU_NAME_BAD_CHAR;
        }
    }
    // Reserved names: "MixerOut"/"MixerIn" are matrix row/column keys,
    // and since phase C "MixerOut" also names the hub's bus ring - a
    // virtual with that name would collide with both. "hw_" prefixed
    // names would collide with hardware routing keys, and "agg_" ones
    // with an aggregate's (its row is `agg_<name>`) - the preset loader
    // already refused that prefix (PresetNameIsSafe); this did not.
    if (_wcsicmp(name, L"MixerOut") == 0 ||
        _wcsicmp(name, L"MixerIn")  == 0 ||
        _wcsnicmp(name, L"hw_", 3)  == 0 ||
        _wcsnicmp(name, L"agg_", 4) == 0 ||
        _wcsnicmp(name, L"net_", 4) == 0) {      // a stage-3 Vaux column key (migrated)
        return EMU_NAME_RESERVED;
    }
    // A box's name ("0404 (2)", engine/emusbk_devname.h) - any box's,
    // connected or not, since the next one plugged in takes the next
    // number. Mixer strips are keyed by the box's own name, so an
    // endpoint called that would share a box's fader.
    if (NameIsABoxName(name)) return EMU_NAME_RESERVED;
    // Nor dressed like this driver's ASIO entries: "ASIO Aggr1 (emusbk)"
    // is an aggregate's key in HKLM\SOFTWARE\ASIO, and an endpoint called
    // that would be registered over it (EmuNameLooksLikeAsioEntry).
    if (EmuNameLooksLikeAsioEntry(name)) return EMU_NAME_RESERVED;
    // And a listed box's own name (one from before numbers) or the name
    // it was renamed to in the panel (DeviceLabelGet), whichever the
    // panel is showing now: no fader is shared, but the matrix would show
    // two headers alike.
    for (int i = 0; m && i < m->n_devs && i < EMU_MODEL_MAX_DEVS; i++) {
        wchar_t lbl[EMUSBK_DEV_NAME_CCH];
        DeviceLabelGet(m, i, lbl, _countof(lbl));
        if (_wcsicmp(name, m->dev_name[i]) == 0 ||
            _wcsicmp(name, lbl) == 0) return EMU_NAME_RESERVED;
    }
    // Refuse a duplicate of any active virtual or bridge - AND of any
    // aggregate, which is a slot with a name too (audit 2 M2). Only the
    // virtuals were checked, and the create dialog offered "Aggregate"
    // every time, so a second aggregate made without renaming was taken:
    // it overwrote the first one's Members and Master, both slots
    // registered one ASIO entry, and their rings and state mappings -
    // all named after the aggregate - collided. A virtual taking an
    // aggregate's name shared its fader (Mixer\Strips\<name>), and
    // deleting the virtual deleted it.
    for (int i = 0; m && i < m->n_virtuals; i++) {
        if (_wcsicmp(name, m->virtuals[i].name) == 0) return EMU_NAME_DUPLICATE;
    }
    for (int i = 0; m && i < m->n_aggregates; i++) {
        if (_wcsicmp(name, m->aggregates[i].name) == 0) return EMU_NAME_DUPLICATE;
    }
    // And a Vaux's: one namespace for every endpoint the user names, so
    // no two matrix headers read alike, and no two rings share a name.
    // (Vauxes are in virtuals[] too; vaux[] also covers a model
    // whose endpoint list was not refreshed since one was added.)
    for (int i = 0; m && i < m->n_vaux; i++) {
        if (_wcsicmp(name, m->vaux[i]) == 0) return EMU_NAME_DUPLICATE;
    }
    return EMU_NAME_OK;
}

// The create dialog's starting name for an aggregate: "Aggregate", else
// "Aggregate 2", "Aggregate 3"... - the first one VirtualNameCheck takes,
// so accepting the dialog as it opens never collides (audit 2 M2).
void AggregateSuggestName(const EmuModel* m, wchar_t* out, size_t cch) {
    swprintf(out, cch, L"Aggregate");
    for (int n = 2; n <= EMU_MODEL_MAX_SLOTS + 1 &&
                    VirtualNameCheck(m, out) != EMU_NAME_OK; n++) {
        swprintf(out, cch, L"Aggregate %d", n);
    }
}

// Free slots for n_wanted new endpoints of `kind`: the kind's PREFERRED
// RANGE first, then anywhere free. Returns how many were found.
//
// The partition keeps the table tidy and self-describing in the normal
// case, but it is not allowed to cost you an endpoint the ceiling says
// you may have: a legacy virtual sitting below slot 8 would otherwise
// reduce your bridges to seven. Those are left where they are rather
// than moved - moving one changes its CLSID underneath any DAW project
// that saved it.
int VirtualFreeSlotsForKind(int kind, int n_wanted, int* slots, int max_slots) {
    int lo, hi;
    SlotRangeForKind(kind, &lo, &hi);
    if (hi > EMU_MODEL_MAX_SLOTS) hi = EMU_MODEL_MAX_SLOTS;
    if (n_wanted > max_slots) n_wanted = max_slots;
    int n = 0;
    for (int i = lo; i < hi && n < n_wanted; i++) {
        if (VirtualSlotIsEmpty(i)) slots[n++] = i;
    }
    for (int i = 0; i < EMU_MODEL_MAX_SLOTS && n < n_wanted; i++) {
        if (i >= lo && i < hi) continue;      // already considered
        if (VirtualSlotIsEmpty(i)) slots[n++] = i;
    }
    return n;
}

// Clear every route OUT OF the given rows: their row keys leave the
// store and their cells the matrix. Routes INTO them are left alone.
void RoutingResetRows(EmuModel* m, const int* rows, int n) {
    if (!m || !rows) return;
    for (int i = 0; i < n; i++) {
        const int r = rows[i];
        if (r < 0 || r >= (int)_countof(m->routing)) continue;
        wchar_t rk[EMUSBK_ROUTE_KEY_CCH], full[220];
        RoutingRowKey(m, r, rk, _countof(rk));
        if (!rk[0]) continue;
        swprintf(full, _countof(full),
                 EMUSBK_REG_ROUTING_FMT_W, rk);
        // Tree THEN the key itself: RegDeleteTree clears a key's
        // values and subkeys but does not remove the key, which used
        // to leave an empty row behind that looked like a live one.
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, full);
        memset(m->routing[r], 0, sizeof(m->routing[r]));
    }
}

// Clear every route: the stored routing tree and the whole matrix.
// Endpoints are NOT touched: virtuals keep their slots and their
// registrations. This resets the WIRING, not the patchbay. The hub
// needs no telling: its supervisor re-reads the tree on the next tick,
// finds nothing routed, and releases whatever it held.
//
// Delete the subtree. RegDeleteTreeW removes the row keys and their
// values but leaves "Routing" itself, which is what we want: the
// watcher thread holds a handle on it and RoutingSaveCell recreates
// rows on demand.
//
// Zero the in-memory matrix and stop there. Do NOT call
// RoutingLoadAll(): re-reading a tree we just emptied finds nothing,
// but its sanitisers reach RoutingSaveCell, which does
// RegCreateKeyEx BEFORE deciding there is nothing to write — so the
// reload recreated an empty row key for every virtual that had had a
// tick. Measured: a wipe left `Vasio1` and `Vasio3` behind as empty
// rows. Harmless (an empty row reads the same as an absent one) but
// it made "reset" not quite reset, and repeated use kept resurrecting
// them.
//
// The store is empty and the array is zeroed, so they already agree.
void RoutingResetAll(EmuModel* m) {
    EmuSettingsClearKey(EMU_SETTINGS_USER, EMUSBK_REG_ROUTING_W);
    if (m) memset(m->routing, 0, sizeof(m->routing));
}

// =====================================================================
// The header names, the aggregate records and the mixer's stored
// settings (3c fourth slice, with the presets).
// =====================================================================

// Column header label for column-index `c`:
//   c == 0          => Mixer In
//   c in 1..V       => virtual input  (virtuals[c-1])
//   c in V+1..V+M   => hardware       (devs[c-1-V])
//
// `shown`: a device by the name the panel shows (dev_label[]), else by its
// own (dev_name[]) - the one the hub reports it by. Nothing else differs.
static void MatrixColText(const EmuModel* m, int c, wchar_t* out, size_t cch,
                          int shown) {
    // Just "Mixer" on both axes: the axis already says the direction —
    // the anchor cell labels columns DST and rows SRC — so "In" and
    // "Out" restated it, and restated it in the words the panel uses
    // elsewhere for a device's own jacks.
    if (c == 0) { wcsncpy_s(out, cch, L"Mixer", _TRUNCATE); return; }
    int nv = m ? m->n_virtuals : 0;
    if (c - 1 < nv) {
        if (m) wcsncpy_s(out, cch, m->virtuals[c - 1].name, _TRUNCATE);
        else    wcsncpy_s(out, cch, L"?", _TRUNCATE);
        return;
    }
    int dev = c - 1 - nv;
    if (m && dev >= 0 && dev < m->n_devs_routable) {
        wcsncpy_s(out, cch, shown ? m->dev_label[dev] : m->dev_name[dev],
                  _TRUNCATE);
        return;
    }
    if (m && MatrixColIsAggregate(m, c)) {
        wcsncpy_s(out, cch, m->aggregates[c - MatrixAggColFirst(m)].name,
                  _TRUNCATE);
        return;
    }
    // A Vaux is in the virtual block above.
    wcsncpy_s(out, cch, L"?", _TRUNCATE);
}

void MatrixColHeaderText(const EmuModel* m, int c, wchar_t* out, size_t cch) {
    MatrixColText(m, c, out, cch, 1);
}

void MatrixColHubName(const EmuModel* m, int c, wchar_t* out, size_t cch) {
    MatrixColText(m, c, out, cch, 0);
}

// Row header label for row-index `r`:
//   r == 0        => Mixer Out
//   r in 1..V     => virtual output   (virtuals[r-1])
//   r in V+1..V+M => hardware capture (devs[r-1-V], labeled "<family> in")
//
// `shown` as for MatrixColText.
static void MatrixRowText(const EmuModel* m, int r, wchar_t* out, size_t cch,
                          int shown) {
    if (r == 0) { wcsncpy_s(out, cch, L"Mixer", _TRUNCATE); return; }
    if (MatrixColIsAggregate(m, r)) {
        // JUST THE NAME. A hardware row says "<family> in" because that
        // device also has a playback COLUMN and the two need telling
        // apart at a glance. An aggregate is like a virtual: the same
        // name on both axes, with the axis itself saying the direction -
        // which is what the anchor cell's arrow is for. "in" only
        // restated it.
        wcsncpy_s(out, cch,
                  m->aggregates[r - MatrixAggColFirst(m)].name, _TRUNCATE);
        return;
    }
    int nv = m ? m->n_virtuals : 0;
    int v = r - 1;
    if (m && v >= 0 && v < nv) {
        wcsncpy_s(out, cch, m->virtuals[v].name, _TRUNCATE);
        return;
    }
    int dev = r - 1 - nv;
    if (m && dev >= 0 && dev < m->n_devs_routable) {
        // No " in" suffix: the anchor cell's diagonal already labels the
        // axes - rows are In, columns are Out - so the row's own name
        // repeating it was noise. The same name appears as a column for
        // the playback side, and the axis is what tells them apart.
        wcsncpy_s(out, cch, shown ? m->dev_label[dev] : m->dev_name[dev],
                  _TRUNCATE);
    } else {
        wcsncpy_s(out, cch, L"?", _TRUNCATE);
    }
}

void MatrixRowHeaderText(const EmuModel* m, int r, wchar_t* out, size_t cch) {
    MatrixRowText(m, r, out, cch, 1);
}

void MatrixRowHubName(const EmuModel* m, int r, wchar_t* out, size_t cch) {
    MatrixRowText(m, r, out, cch, 0);
}

void AggregateMembersSet(EmuModel* m, const wchar_t* name,
                         const wchar_t* members, const wchar_t* master) {
    if (!name || !name[0]) return;
    wchar_t key[256];
    swprintf(key, _countof(key), AGG_KEY_FMT, name);
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, key)) {
        return;
    }
    if (members) {
        EmuSettingsSetString(EMU_SETTINGS_USER, key, L"Members", members);
    }
    if (master) {
        // THE CLOCK MASTER IS ANY MEMBER, independent of the order
        // (owner, 2026-10-19). The mix and a host's 1/2 land on the box on
        // 1/2 - routes resolve by PAIR (EmuAggregateResolveSink/Source),
        // never through the master.
        //
        // Two rules, enforced here because every write comes through here:
        //   * HARDWARE SYNC IS FOR 0404s ALONE (owner, 2026-10-20): any
        //     other member makes it the software clock, no exception;
        //   * a hardware master must BE a member - a key that is not one
        //     becomes the first member.
        wchar_t eff[64];
        wcsncpy_s(eff, _countof(eff), master, _TRUNCATE);
        if (_wcsicmp(eff, L"software") != 0 && members && members[0]) {
            if (!AggregateAll0404(m, members)) {
                wcsncpy_s(eff, _countof(eff), L"software", _TRUNCATE);
            } else if (!AggregateListHas(members, eff)) {
                const wchar_t* e = wcschr(members, L',');
                const size_t len = e ? (size_t)(e - members) : wcslen(members);
                if (len > 0 && len < _countof(eff)) {
                    wmemcpy(eff, members, len);
                    eff[len] = L'\0';
                }
            }
        }
        EmuSettingsSetString(EMU_SETTINGS_USER, key, L"Master", eff);
    } else if (members && members[0] && m) {
        // MEMBERSHIP ALONE can break rule 1 - a 0204 joining a hardware
        // aggregate - so the clock is re-checked even when not passed.
        wchar_t cur[64] = L"";
        EmuSettingsGetString(EMU_SETTINGS_USER, key, L"Master", cur, _countof(cur));
        if (cur[0] && _wcsicmp(cur, L"software") != 0 && !AggregateAll0404(m, members)) {
            EmuSettingsSetString(EMU_SETTINGS_USER, key, L"Master", L"software");
        }
    }
    // MEMBERSHIP AND CLOCK, at the one point every path writes them -
    // create, rename, join, leave, reorder and the clock menu - so the
    // wake-up is an invariant of the write rather than six call sites
    // that have to remember.
    if (m && m->hub_api.nudge) m->hub_api.nudge();
}

// The clock source recorded for an aggregate: a member's hw_ key, the
// literal "software", or empty when nothing has been chosen (which the
// endpoint and the hub both read as "the first member").
void AggregateMasterGet(const wchar_t* name, wchar_t* out, size_t cch) {
    if (out && cch) out[0] = L'\0';
    if (!name || !name[0] || !out || !cch) return;
    wchar_t key[256];
    swprintf(key, _countof(key), AGG_KEY_FMT, name);
    EmuSettingsGetString(EMU_SETTINGS_USER, key, L"Master", out, cch);   // empty when absent
}

void AggregateForget(const wchar_t* name) {
    if (!name || !name[0]) return;
    wchar_t key[256];
    swprintf(key, _countof(key), AGG_KEY_FMT, name);
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
}

// The aggregate that owns this device, or 0. Fills `out` with its name.
//
// Walks the slots rather than a cached map: membership changes from a
// dialog, a delete and an uninstall, and a map would be a fourth place
// to keep in step for no gain at this size.
int AggregateOwnerOf(const EmuModel* m, const wchar_t* hw_key,
                     wchar_t* out, size_t cch) {
    if (out && cch) out[0] = L'\0';
    if (!m || !hw_key || !hw_key[0]) return 0;
    for (int i = 0; i < m->n_aggregates; i++) {
        wchar_t members[512];
        if (!AggregateMembersGet(m->aggregates[i].name, members,
                                 _countof(members))) {
            continue;
        }
        if (AggregateListHas(members, hw_key)) {
            if (out && cch) {
                wcsncpy_s(out, cch, m->aggregates[i].name, _TRUNCATE);
            }
            return 1;
        }
    }
    return 0;
}

// Move (or drop) an aggregate's ROW key and its channel strip.
//
// RoutingColValueRename handles the COLUMN - the `agg_<name>` value
// other rows carry - and that is only half of an aggregate's identity in
// the tree. Its own row key holds `MixerIn` and any direct route it
// SENDS, and its fader lives under the bare name because the strip key
// is the label the mixer shows.
//
// Missed on rename, an aggregate that was a mixer member silently left
// the mixer and its fader went back to unity, while the old records sat
// there for the next aggregate to take that name to inherit - the same
// orphaning the membership record was already careful about.
//
// `newn == NULL` deletes instead of moving.
void AggregateRoutingRename(const wchar_t* oldn, const wchar_t* newn) {
    if (!oldn || !oldn[0]) return;

    struct { const wchar_t* fmt; } keys[2] = {
        { EMUSBK_REG_ROUTING_W L"\\agg_%ls" },
        { EMUSBK_REG_MIXER_W L"\\Strips\\%ls" },
    };
    for (int k = 0; k < 2; k++) {
        wchar_t src[300], dst[300];
        swprintf(src, _countof(src), keys[k].fmt, oldn);
        if (newn && newn[0]) {
            swprintf(dst, _countof(dst), keys[k].fmt, newn);
            EmuSettingsKey hs;
            if (EmuSettingsOpen(EMU_SETTINGS_USER, src, &hs)) {
                if (EmuSettingsEnsureKey(EMU_SETTINGS_USER, dst)) {
                    // Copy every DWORD across. Both of these keys hold
                    // nothing else, and a type we do not understand is
                    // better left behind than half-copied.
                    for (unsigned i = 0; ; i++) {
                        wchar_t vn[128];
                        int is_dword = 0; DWORD data = 0;
                        if (!EmuSettingsEnumValue(&hs, i, vn, _countof(vn), &is_dword, &data)) break;
                        if (!is_dword) continue;
                        EmuSettingsSetDword(EMU_SETTINGS_USER, dst, vn, data);
                    }
                }
                EmuSettingsClose(&hs);
            }
        }
        // The key and everything under it: an empty row key would read
        // as a live endpoint to anyone auditing the tree.
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, src);
    }
}

void MixerWriteDword(const wchar_t* value, DWORD data) {
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, value, data);
}

// Cushion targets, in frames, for mixer INPUT members and hardware
// OUTPUT destinations. Written to HKCU\Software\emusbk\Mixer as
// InCushionFrames / OutCushionFrames; the hub's supervisor picks them up
// on its next scan.
//
// Two settings rather than one because the two sides were MEASURED to
// need different depths. Over an hour with two hardware captures, 512
// frames left the outputs spotless and the inputs starving 14 times
// each: the mean backlog was within 3 frames of target, but a capture
// ring's ripple dipped below one period. 768 fixed it. A capture ring is
// filled by USB completions in ~1 ms bursts against a pull that is not
// phase-locked to them; the MixerOut ring a destination reads is written
// smoothly once per period.
//
// 0 / absent means "let the hub size it", which is what every install
// did before these existed.
// The header declares the count so other units can _countof it; an
// initialiser longer than that is a compile error.
const int kCushionChoices[EMUSBK_CUSHION_CHOICES] = { 256, 512, 768, 1024 };

static int CushionIsValid(DWORD f) {
    for (int i = 0; i < (int)_countof(kCushionChoices); i++) {
        if ((DWORD)kCushionChoices[i] == f) return 1;
    }
    return 0;
}

DWORD CushionGet(const wchar_t* value) {
    DWORD f = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, value, &f) || !CushionIsValid(f)) {
        return 0;                       // 0 = hub default
    }
    return f;
}

void MixerRateSet(DWORD rate) {
    MixerWriteDword(L"Rate", rate);
}

// =====================================================================
// The slot table's WRITE side, for a platform whose slot store the
// control app can write directly (the Mac: the preferences domain).
//
// On Windows the slots are HKLM and these would fail without elevation,
// which is why the panel writes them through an elevated `reg add` /
// `reg delete` batch and a regsvr32 instead (AddVirtualAction and
// friends, PresetUiApplySlots). Same values, same slot: Name and Kind,
// Kind written even for a virtual so every slot reads the same way.
// =====================================================================

int VirtualSlotWrite(int slot, const wchar_t* name, int kind) {
    wchar_t key[80];
    if (slot < 0 || slot >= EMU_MODEL_MAX_SLOTS || !name || !name[0]) return 0;
    swprintf(key, _countof(key), EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", slot);
    if (!EmuSettingsSetString(EMU_SETTINGS_MACHINE, key, L"Name", name)) return 0;
    return EmuSettingsSetDword(EMU_SETTINGS_MACHINE, key, L"Kind", (DWORD)kind);
}

int VirtualSlotDelete(int slot) {
    wchar_t key[80];
    if (slot < 0 || slot >= EMU_MODEL_MAX_SLOTS) return 0;
    swprintf(key, _countof(key), EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", slot);
    return EmuSettingsDeleteKey(EMU_SETTINGS_MACHINE, key);
}

// A ready-made EmuPresetUi.apply_slots for such a platform: the edits in
// order, straight into the store. Not all-or-nothing - a store that can
// take one write can take the next - so the first failure stops the
// batch and reports it, and the loader words that as refused.
int PresetApplySlotsDirect(void* ctx, const EmuSlotEdit* edits, int n) {
    int i;
    (void)ctx;
    if (!edits) return 0;
    for (i = 0; i < n; i++) {
        const EmuSlotEdit* e = &edits[i];
        const int ok = (e->op == EMU_SLOT_EDIT_DELETE)
                     ? VirtualSlotDelete(e->slot)
                     : VirtualSlotWrite(e->slot, e->name, e->kind);
        if (!ok) return 0;
    }
    return 1;
}
