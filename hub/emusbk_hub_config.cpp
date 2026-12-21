// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_config.cpp — device cache, registry readers, rate and alt rules, the virtual-ring queries.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include "emusbk_hub_internal.h"

// =====================================================================
// Registry paths (all HKCU unless noted).
// =====================================================================
const wchar_t* const kRoutingKeyFmt = EMUSBK_REG_ROUTING_FMT_W;
const wchar_t* const kMixerKey      = EMUSBK_REG_MIXER_W;

// =====================================================================
// Hub globals. SRWLOCK has a static initializer, so there is no init
// ordering problem — everything here is valid from DLL load. The pump
// pointer is owned exclusively by the supervisor thread; the packet
// callback receives it as its user pointer and never outlives the
// engine it was registered with.
// =====================================================================
EmuRwLock        g_hub_lock = EMU_RWLOCK_INIT;
EmuSingleton     g_hub_mutex;      // machine-wide singleton
EmuThread        g_hub_thread;     // supervisor
EmuEvent         g_hub_stop;       // manual-reset stop signal
int              g_hub_running;    // supervisor active in THIS process
int              g_hub_foreign;    // last Start() saw another hub
EmusbkHubStatus  g_hub_snapshot;   // latest supervisor scan result

// =====================================================================
// Config-scan helpers.
// =====================================================================

// ReadVirtualSlotName (VirtualSlots\<slot>\Name) is in
// emusbk_hub_shared.cpp: the ASIO entries enumerate the slots too.

// Read HKCU\Software\emusbk\Routing\<row>\<value> as a DWORD.
// Returns 1 and fills *out on success (REG_DWORD present), else 0.
int ReadRoutingDword(const wchar_t* row, const wchar_t* value,
                            DWORD* out) {
    wchar_t key[200];
    _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, row);
    DWORD val = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, value, &val)) return 0;
    *out = val;
    return 1;
}

// The Vauxes' names: the subkeys of EMUSBK_REG_VAUX_W, A-Z in
// natural order - the model's order (VauxEnumerate), so the mixer's
// strips and the matrix list them alike. A Vaux takes no slot, so the
// slot table, which the hub reads for every other endpoint, never names one.
int HubVauxNames(wchar_t names[][80], int max) {
    int n = 0;
    EmuSettingsKey k;
    if (max <= 0 || !EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, &k)) return 0;
    for (unsigned i = 0; n < max; i++) {
        wchar_t name[80];
        if (!EmuSettingsEnumSubkey(&k, i, name, _countof(name))) break;
        if (!name[0]) continue;
        wcsncpy_s(names[n], 80, name, _TRUNCATE);
        n++;
    }
    EmuSettingsClose(&k);
    for (int i = 1; i < n; i++) {
        wchar_t tmp[80];
        wcsncpy_s(tmp, _countof(tmp), names[i], _TRUNCATE);
        int j = i - 1;
        while (j >= 0 && EmuStrCmpNatural(names[j], tmp) > 0) {
            wcsncpy_s(names[j + 1], 80, names[j], _TRUNCATE);
            j--;
        }
        wcsncpy_s(names[j + 1], 80, tmp, _TRUNCATE);
    }
    return n;
}

// A box's OUTPUT DELAY as the panel applied it, in microseconds - 0 when it
// has none (EMUSBK_REG_OUTDELAY_W; hub/emusbk_delay.h).
unsigned long HubOutputDelayUs(const wchar_t* hw_key) {
    if (!hw_key || !hw_key[0]) return 0;
    DWORD us = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_OUTDELAY_W, hw_key, &us)) return 0;
    return us > EMU_DELAY_MAX_US ? EMU_DELAY_MAX_US : (unsigned long)us;
}

// Liveness probe for a member virtual. Returns 0 when its host isn't
// running, 1 when the ring exists, 2 when that host is also STREAMING.
// The membership signature only needs "exists"; the device-hold policy
// needs "streaming" — a member whose DAW is open but stopped sends no
// audio, and the hub shouldn't hold hardware for it.
int VirtualRingLiveness(const wchar_t* name) {
    // "Is a host present" comes from the open-token, NOT from whether
    // the shared section exists. We keep a member's section mapped for
    // the life of the pump (see HubMixSrc::map), so the section outlives
    // the application that made it and every endpoint that had ever been
    // a member reported "idle" forever once its app exited.
    //
    // Opened and closed immediately: holding it would recreate exactly
    // the bug it is here to fix.
    {
        char evt_name[80];
        EmuVirtualOpenEventNameA(name, evt_name, sizeof(evt_name));
        if (!EmuEventExists(evt_name)) return 0;
    }

    char map_name[80];
    EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
    EmuShm h;
    if (!EmuShmOpen(&h, map_name, 0)) return 0;
    int live = 1;
    // Map the HEADER, not the ring. This reads one field, `streaming`,
    // yet mapped the whole EmuVirtualSharedState - 128 KB, 32 pages of
    // page-table work - per member per supervisor tick (audit Phase 2).
    // `ring` is the struct's last field, so its offset covers every
    // header field; the aggregate code already maps this way.
    const EmuVirtualSharedState* v = (const EmuVirtualSharedState*)
        EmuShmMap(&h, offsetof(EmuVirtualSharedState, ring), 0);
    if (v) {
        if (v->streaming) live = 2;
    }
    EmuShmClose(&h);
    return live;
}

// The rate a virtual or bridge is STREAMING at, or 0.
//
// Same probe as VirtualRingLiveness, one field further in: the published
// sample_rate is only meaningful while a host is actually streaming, so
// an open-but-idle endpoint reports 0 and imposes nothing.
static int VirtualStreamingRate(const wchar_t* name) {
    {
        char evt_name[80];
        EmuVirtualOpenEventNameA(name, evt_name, sizeof(evt_name));
        if (!EmuEventExists(evt_name)) return 0;
    }
    char map_name[80];
    EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
    EmuShm h;
    if (!EmuShmOpen(&h, map_name, 0)) return 0;
    int hz = 0;
    // Header only - see VirtualRingLiveness above; this reads two fields.
    const EmuVirtualSharedState* v = (const EmuVirtualSharedState*)
        EmuShmMap(&h, offsetof(EmuVirtualSharedState, ring), 0);
    if (v) {
        if (v->streaming) hz = EmuReadRate(v->sample_rate);
    }
    EmuShmClose(&h);
    return hz;
}

// The rate this device's CLOCK is already running at, or 0 if nothing is
// driving it.
//
// The box has ONE crystal serving both interfaces, so a capture opened
// at any other rate does not merely sound wrong - it fights the playback
// for the same register, and whichever opened last wins. The panel used
// to arbitrate that by HOLDING one route and telling the user why. This
// removes the argument instead: an already-clocked device dictates the
// rate, and the capture follows it.
//
// Only a STREAMING source counts. A configured-but-idle route clocks
// nothing, so it must not force a rate on anything either.
//
// A row playing into the box's AGGREGATE counts too: that route drives
// every member at its rate, the chosen pair playing and the rest silent
// for the clock (CLAUDE2.md, "A route INTO an aggregate drives it as one
// device").
int HubDeviceClockedRate(const wchar_t* hw_key) {
    wchar_t key[200];
    EmuSettingsKey h;
    int     hz = 0;
    wchar_t agg_col[100];
    agg_col[0] = L'\0';
    {
        wchar_t owner[80];
        if (EmuAggregateOwnerOf(hw_key, owner, _countof(owner))) {
            _snwprintf_s(agg_col, _countof(agg_col), _TRUNCATE, L"agg_%ls", owner);
        }
    }

    // Rows are sources; find any that plays INTO this device's column.
    // A hardware column is a single-source radio, so at most one can.
    swprintf_s(key, _countof(key), EMUSBK_REG_ROUTING_W);
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return 0;

    for (unsigned i = 0; hz == 0; i++) {
        wchar_t row[80];
        if (!EmuSettingsEnumSubkey(&h, i, row, _countof(row))) break;
        if (_wcsicmp(row, L"MixerOut") == 0) continue;   // the bus owns its own rate

        wchar_t rk[220];
        _snwprintf_s(rk, _countof(rk), _TRUNCATE, EMUSBK_REG_ROUTING_FMT_W, row);
        DWORD data = 0;
        if ((EmuSettingsGetDword(EMU_SETTINGS_USER, rk, hw_key, &data) && data == 1) ||
            (agg_col[0] &&
             EmuSettingsGetDword(EMU_SETTINGS_USER, rk, agg_col, &data) && data == 1)) {
            hz = VirtualStreamingRate(row);
        }
    }
    EmuSettingsClose(&h);
    return hz;
}

// Cached device list for hw_<hash> resolution. Registry reads + mapping
// probes are cheap at 2 Hz, but SetupDi walks are not — the list is
// refreshed every 4th supervisor tick (~2 s hotplug latency, fine).
EmusbkDeviceInfo g_hub_devs[EMUSBK_MAX_DEVICES];
int              g_hub_n_devs;
wchar_t          g_hub_dev_name[EMUSBK_MAX_DEVICES][EMUSBK_DEV_NAME_CCH];

// Devices that have JUST (re)appeared, by hw_ hash, with a countdown.
//
// A destination opened immediately after a device returned could run,
// feed URBs, servo perfectly to target - and be SILENT. Measured on a
// 0204 (2026-08-20): silent for two minutes after replug, audible
// instantly after an untick/re-tick, with every number the hub can see
// saying healthy throughout.
//
// An arrival used to schedule ONE forced re-open for that. It no longer
// does, because the ENGINE now detects and repairs it
// (emusbk_engine.c, THE SILENT OPEN): an OUT URB that completes with
// status 0 and moves ZERO BYTES means the iso chain is scheduled into
// USB frames that have already passed, which is what this silence
// actually is. Eight of those in a row triggers RESET_PIPE to re-base
// the chain, and if that does not take, an alt cycle - the same
// transition a reopen performs on the device, minus the reopen.
//
// The blind restart cost ~53 ms of silence every time it ran (measured
// 2026-08-23), needed or not. The repair costs ~8 ms and only runs when
// the fault is present.
//
// The arrival TABLE stays: it is how the hub reports that a device came
// back, which is worth having in a capture even though nothing acts on
// it now.
static unsigned int g_dev_seen[EMUSBK_MAX_DEVICES];
static int          g_n_dev_seen;

void HubRefreshDevices(void) {
    int n = (int)_countof(g_hub_devs);
    if (EngineEnumerateDevices(g_hub_devs, &n) != 0) n = 0;
    g_hub_n_devs = n;
    // Named on the same 2 s refresh: a box registered meanwhile takes its
    // slot's number from the next one.
    for (int i = 0; i < n; i++) {
        EmuDeviceDisplayNameW(g_hub_devs, n, i, g_hub_dev_name[i], EMUSBK_DEV_NAME_CCH);
    }

    // Anything present now that was absent last time is an ARRIVAL.
    //
    // The FIRST enumeration is a baseline, not a set of arrivals: at
    // startup every device looks new. Nothing acts on an arrival any
    // more - it is reported, and that is all - but the distinction is
    // kept because a line saying a device arrived when it merely
    // existed at launch is worse than no line.
    static int primed = 0;
    for (int i = 0; primed && i < n; i++) {
        const unsigned int h = EmuFnv1aHashW(g_hub_devs[i].instance_id);
        int was = 0;
        for (int j = 0; j < g_n_dev_seen; j++) {
            if (g_dev_seen[j] == h) { was = 1; break; }
        }
        if (!was) {
            EMU_DBG_PRINTF("[emusbk_hub] device arrived: hw_%08x\n", h);
        }
    }
    primed = 1;
    g_n_dev_seen = n;
    for (int i = 0; i < n; i++) {
        g_dev_seen[i] = EmuFnv1aHashW(g_hub_devs[i].instance_id);
    }
}

// Resolve a "hw_<8hex>" routing key to a connected device's index in
// g_hub_devs, or -1 when no connected device hashes to it.
int HubFindDeviceByHwKey(const wchar_t* hw_key) {
    if (wcsncmp(hw_key, L"hw_", 3) != 0) return -1;
    unsigned long want = wcstoul(hw_key + 3, NULL, 16);
    for (int i = 0; i < g_hub_n_devs; i++) {
        if (EmuFnv1aHashW(g_hub_devs[i].instance_id) == (unsigned int)want) {
            return i;
        }
    }
    return -1;
}


// The six rates every family supports on the stereo OUT alts.
int HubValidRate(int hz) {
    return EmuRateId(hz) >= 0;          // the contract's table, one rule
}

// Stereo OUT alt for a rate — same HS-3 preference as the virtuals'
// VirtPickAltForRate (0.5 ms polling, the Creative recipe, works at
// every rate).
// Returns the channel count ACTUALLY chosen, which is not always the
// one asked for.
//
// The alt map, from the descriptor (EmuAsioDriver::PickAltForRate holds
// the same table with the HS-4 variants the hub does not use):
//
//   alts 1..10   2-channel, all six rates
//   alts 11..16  4-channel, 44.1 / 48 / 88.2 / 96 kHz ONLY
//
// There is no 4-channel alt at 176.4 or 192 kHz - not a S/PDIF
// limitation but the whole mode - so a request for four channels up
// there is answered with two rather than with an alt the firmware would
// reject. The caller passes what comes back to `expect_channels`, which
// is cross-checked against the descriptor, so a mismatch here fails the
// open loudly instead of streaming into the wrong layout.
//
// The hub takes the alt form the box's poll setting asks for (since
// 2026-10-27; before, HS-3 throughout) - except where the contract says
// the box cannot: the 0204 at a fractional rate stops its capture stream
// under a 0.5 ms PLAYBACK (EmuHs3StallsCapture), which is the pump on that
// box killing its own capture row a few seconds in, and its capture never
// takes 1 ms there: both directions on 1 ms gave paired IN URB failures
// every few seconds (2026-09-14), 1 ms playback with 0.5 ms capture is
// clean. The playback callers pass HubPlaybackPrefer1ms, the capture
// HubCapturePrefer1ms.
int HubPickAlt(int prefer_1ms, int rate_hz, int channels,
                      unsigned char* alt, int* rate_id) {
    return EmuPickAlt(rate_hz, channels, prefer_1ms, alt, rate_id);   // contract table
}

// Duplex, for the rule, means the routing wants a capture row on the
// same box - which is what makes the pump's box both play and record.
// Read from the configuration, not from the capture manager's state, so
// the pump opened in the same tick as the capture agrees with it.
//
// The user's half is the box's poll setting - its aggregate's for a member
// (HubEngineSettingsByHwKey). It was a constant 0 until 2026-10-27: the hub
// opened every box on the 0.5 ms alts whatever its page said.
int HubPlaybackPrefer1ms(const wchar_t* hw_key, int rate_hz) {
    EmuEngineSettings es;
    HubEngineSettingsByHwKey(hw_key, &es);
    return EmuPlaybackPrefer1ms(HubDevicePidByHwKey(hw_key), rate_hz,
                                HubDeviceOutChannelsByHwKey(hw_key),   // as the opens ask
                                es.poll_us == EMU_POLL_US_1,
                                HubCaptureWantedForHwKey(hw_key));
}

// A capture follows the poll setting too, except where the contract's rule
// keeps it on 0.5 ms (EmuCapturePrefer1ms). It was always 0.5 ms.
int HubCapturePrefer1ms(const wchar_t* hw_key, int rate_hz) {
    EmuEngineSettings es;
    HubEngineSettingsByHwKey(hw_key, &es);
    return EmuCapturePrefer1ms(HubDevicePidByHwKey(hw_key), rate_hz,
                               es.poll_us == EMU_POLL_US_1);
}

int HubEngineUrbs(const wchar_t* hw_key) {
    EmuEngineSettings es;
    HubEngineSettingsByHwKey(hw_key, &es);
    return es.urbs;
}

// Defined beside the other per-device settings readers, far below;
// declared here because all three engine opens sit above them.
int HubDeviceOutChannelsByHwKey(const wchar_t* hw_key);
int HubDeviceInChannelsByHwKey(const wchar_t* hw_key);
int HubSinkPairForKey(const wchar_t* key);
int HubSourcePairForKey(const wchar_t* key);

// A virtual's published rate (virtuals republish sample_rate even when
// idle); 0 when its host isn't running or hasn't set a rate yet. Used
// for STATUS only — the panel warns when a destination disagrees with
// the bus rate, since the consumer-side guard feeds it silence until it
// follows. The bus rate itself never depends on this.
int HubQueryVirtualRate(const wchar_t* name) {
    char map_name[80];
    EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
    EmuShm m;
    if (!EmuShmOpen(&m, map_name, 0)) return 0;
    int rate = 0;
    EmuVirtualSharedState* v = (EmuVirtualSharedState*)
        EmuShmMap(&m, sizeof(EmuVirtualSharedState), 0);
    if (v) {
        rate = EmuReadRate(v->sample_rate);
    }
    EmuShmClose(&m);
    return rate;
}

// PID of the ASIO host holding this virtual's stream claim, 0 if none.
// Published raw: resolving a PID to an executable name is the PANEL's
// job (it already does it for the Devices tab), and doing it here would
// duplicate that and put process-enumeration on the hub's tick.
int HubQueryVirtualOwner(const wchar_t* name) {
    char map_name[80];
    EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
    EmuShm m;
    if (!EmuShmOpen(&m, map_name, 0)) return 0;
    int pid = 0;
    EmuVirtualSharedState* v = (EmuVirtualSharedState*)
        EmuShmMap(&m, sizeof(EmuVirtualSharedState), 0);
    if (v) {
        // owner_pid is the STREAM claim and is released in stop(), so an
        // endpoint that is open but not playing has none — which left an
        // "idle" row with a dash where its application should be. Fall
        // back to open_pid, which tracks having the endpoint open rather
        // than publishing to it.
        pid = (int)EmuReadPid(v->owner_pid);
        if (pid == 0) pid = (int)EmuReadPid(v->open_pid);
    }
    EmuShmClose(&m);
    return pid;
}

// Input channels the owning host asked this virtual for. Non-zero means
// the host is genuinely PULLING what we publish — recording or
// monitoring it — as opposed to merely having the driver open. A host
// that created no input buffers will never read a sample of the mix,
// and until now that was indistinguishable from one that does.
int HubQueryVirtualHostInputs(const wchar_t* name) {
    char map_name[80];
    EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
    EmuShm m;
    if (!EmuShmOpen(&m, map_name, 0)) return 0;
    int n = 0;
    EmuVirtualSharedState* v = (EmuVirtualSharedState*)
        EmuShmMap(&m, sizeof(EmuVirtualSharedState), 0);
    if (v) {
        n = EmuReadChannels(v->host_inputs, EMUSBK_ENDPOINT_CHANNELS_MAX);
    }
    EmuShmClose(&m);
    return n;
}

// Consumer-side dropouts for a virtual SINK, from its stats block.
//
// Returns -1 when there is nothing to report - no block, or a driver too
// old to create one - which the pane renders as a dash. That is the
// honest answer: the hub never consumes this ring, so if the consuming
// host is not publishing a figure, nobody has measured one.
int HubQueryVirtualStarves(const wchar_t* name) {
    char map_name[80];
    EmuVirtualStatsMapNameA(name, map_name, sizeof(map_name));
    EmuShm m;
    if (!EmuShmOpen(&m, map_name, 0)) return -1;
    int n = -1;
    EmuVirtualStats* s = (EmuVirtualStats*)
        EmuShmMap(&m, sizeof(EmuVirtualStats), 0);
    if (s) {
        if (s->struct_size >= (LONG)sizeof(EmuVirtualStats)) {
            n = (int)EmuReadCounter(s->consumer_starves);
        }
    }
    EmuShmClose(&m);
    return n;
}
