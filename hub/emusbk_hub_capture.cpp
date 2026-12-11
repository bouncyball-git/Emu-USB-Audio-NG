// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_capture.cpp — hardware capture producers and the rules for who justifies a capture.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include "emusbk_hub_internal.h"
#include "../engine/emusbk_sink_layout.h"   // OutputChannels and SinkPair: one copy
#if defined(_WIN32) || defined(__APPLE__)
#include "emusbk_box_status_block.h"         // the box thread's S/PDIF reading (HubDeviceOpenRate)
#endif

// =====================================================================
// Capture producers (phase D).
//
// A hardware capture row feeding one or more virtual inputs used to
// mean "every destination virtual opens its own iface-2 engine" — which
// capped it at ONE consumer, because the second collided on the
// kernel's per-interface claim. Here the hub opens ONE engine per
// device and publishes into a ring named by the row key
// ("hw_<8hex>"), so any number of virtuals can consume it with private
// cursors, exactly like a peer virtual's ring.
//
// The claim is per INTERFACE (kernel/transport/drv_interface.c), so
// capturing on iface 2 never conflicts with playback on iface 1 — the
// hub can capture a device a DAW is playing, and vice versa.
// =====================================================================


HubCapture*  g_caps[HUB_MAX_CAPTURES];
static unsigned int g_cap_backoff[HUB_MAX_CAPTURES];
// Consecutive failed opens per slot, so the FIRST retry is immediate and
// only a second failure in a row waits. Same reasoning as the pump's:
// re-pointing a route at another member of one aggregate releases a
// device and opens another in the same breath, and a flat 2 s made that
// transition audible as a gap rather than a switch.
static unsigned int g_cap_fails[HUB_MAX_CAPTURES];

// Engine IN callback: 24-bit packed LE → MSB-aligned int32 into the
// ring. Same publish discipline as everywhere else: data first, wpos
// after with a full fence.
// The host's tap (EmusbkHubSetCaptureTap): NULL unless a host asked.
static EmusbkHubCaptureTap volatile g_capture_tap;

EMUSBK_HUB_API void __cdecl EmusbkHubSetCaptureTap(EmusbkHubCaptureTap tap) {
    g_capture_tap = tap;
}

int HubCaptureCb(void* user, unsigned char* buf,
                        unsigned long bytes, unsigned int frames) {
    HubCapture* c = (HubCapture*)user;
    if (EmuEventIsSet(&c->stop_evt)) return 1;
    EmuVirtualSharedState* v = c->view;
    if (!v || !buf) return 0;

    // FROM THE OPEN, not a constant - the same rule the playback
    // callbacks follow. A 4-channel capture has 12-byte frames, and
    // reading 6-byte ones out of it would take every other frame as a
    // whole one. Clamp on `bytes` regardless: it is the only value that
    // describes the actual buffer.
    const unsigned int ch = (c->in_ch == 4) ? 4u : 2u;
    const unsigned int frame_bytes = ch * 3u;
    const unsigned int pair_off = (ch == 4 && c->in_pair == 1) ? 6u : 0u;
    if ((unsigned long)frames * frame_bytes > bytes) {
        frames = (unsigned int)(bytes / frame_bytes);
    }

    unsigned long w = (unsigned long)v->ring_wpos;
    for (unsigned int f = 0; f < frames; f++) {
        const unsigned char* p = buf + (size_t)f * frame_bytes + pair_off;
        unsigned long slot = (w + f) & (EMU_VRING_FRAMES - 1);
        LONG* dst = &v->ring[slot * EMU_VRING_CHANNELS];
        dst[0] = (LONG)(((ULONG)p[0] << 8) | ((ULONG)p[1] << 16) | ((ULONG)p[2] << 24));
        dst[1] = (LONG)(((ULONG)p[3] << 8) | ((ULONG)p[4] << 16) | ((ULONG)p[5] << 24));
    }
    EmuRingCommit(v, w, frames);
    {
        const EmusbkHubCaptureTap tap = g_capture_tap;
        if (tap) tap(c->tap_hash, buf, frames, ch);
    }
    return 0;
}

static EMU_THREAD_PROC(HubCaptureWorker) {
    HubCapture* c = (HubCapture*)arg;
    EngineRun(c->engine, EMUSBK_ENGINE_RUN_FOREVER);
    if (!EmuEventIsSet(&c->stop_evt)) {
        InterlockedExchange(&c->died, 1);
    }
    return 0;
}

// Publish / withdraw this capture's claim in the DEVICE's shared state, so
// the panel's device list, the read-only tabs and every other reader of
// that block see a device the hub is holding rather than an idle one.
// Deliberately mirrors HubDevStateOpen / HubDevStateClose on the playback
// side — the two paths hold a device in exactly the same way and should
// report it the same way.
static void HubCapDevStateOpen(HubCapture* c, const wchar_t* dev_path) {
    // The block is keyed by a hash of the INSTANCE id, not the interface
    // path, so resolve one to the other through the device table.
    for (int i = 0; i < g_hub_n_devs; i++) {
        if (_wcsicmp(g_hub_devs[i].interface_path, dev_path) != 0) continue;
        char map_name[80];
        snprintf(map_name, sizeof(map_name),
                 EMUSBK_DEVICE_STATE_MAP_FMT_A,
                 EmuFnv1aHashW(g_hub_devs[i].instance_id));
        if (!EmuShmCreate(&c->dev_map, map_name, sizeof(EmuSharedState), NULL)) return;
        c->dev_view = (EmuSharedState*)
            EmuShmMap(&c->dev_map, sizeof(EmuSharedState), 1);
        if (!c->dev_view) {
            EmuShmClose(&c->dev_map);
            return;
        }
        EmuSharedState* d = c->dev_view;
        c->dev_hash = EmuFnv1aHashW(g_hub_devs[i].instance_id);
        HubDevClaimAdd(c->dev_hash, d, c->rate);
        EMU_DBG_PRINTF("[emusbk_hub] capture claim published: %s pid=%u rate=%d\n",
                       map_name, EmuProcessId(), c->rate);
        return;
    }
    EMU_DBG_PRINTF("[emusbk_hub] capture claim NOT published: no device table "
                   "entry matched (n_devs=%d)\n", g_hub_n_devs);
}

static void HubCapDevStateClose(HubCapture* c) {
    if (c->dev_view) {
        HubDevClaimRelease(c->dev_hash, c->dev_view);
        EmuShmUnmap(&c->dev_map);
        c->dev_view = NULL;
    }
    EmuShmClose(&c->dev_map);
}

static void HubCaptureDestroy(int idx) {
    HubCapture* c = g_caps[idx];
    if (!c) return;
    g_caps[idx] = NULL;
    EmuEventSet(&c->stop_evt);
    // Tell the ENGINE to leave, not just the worker. The worker is
    // inside EngineRun, which only notices a stop through the packet
    // callback - so a device that has gone quiet leaves it waiting out
    // the full hour and the join below fails, abandoning the engine and
    // the device with it.
    if (c->engine) EngineRequestStop(c->engine);
    if (EmuThreadValid(&c->worker)) {
        if (!EmuThreadJoin(&c->worker, 5000)) {
            // Same reasoning as HubPumpDestroy: HubCaptureCb dereferences
            // `c` and writes into c->view on every URB, so nothing below
            // may run while the worker is alive. Abandon the capture.
            EMU_DBG("[emusbk_hub] capture worker did not exit; leaking capture\n");
            return;
        }
        EmuThreadClose(&c->worker);
    }
    if (c->engine) EngineClose(c->engine);
    HubCapDevStateClose(c);
    if (c->view) {
        EmuRingReleaseOwner(c->view);
    }
    EmuShmClose(&c->map);               // unmaps the view too
    // Drop the open token BEFORE the stop event, so no reader can see a
    // live host for a capture that has already gone.
    EmuEventClose(&c->open_evt);
    EmuEventClose(&c->stop_evt);
    EMU_DBG_PRINTF("[emusbk_hub] capture stopped: %ls\n", c->hw_key);
    free(c);
}

// Open the ring + engine for one device. Returns 1 on success.
int HubCaptureCreate(int idx, const wchar_t* hw_key,
                            const wchar_t* dev_path, int rate) {
    HubCapture* c = (HubCapture*)calloc(1, sizeof(HubCapture));
    if (!c) return 0;
    wcsncpy_s(c->hw_key, _countof(c->hw_key), hw_key, _TRUNCATE);
    wcsncpy_s(c->dev_path, _countof(c->dev_path), dev_path, _TRUNCATE);
    c->rate = rate;
    // Before the engine runs: its first packet already carries it (the claim's
    // dev_hash is published after the worker starts).
    if (wcsncmp(hw_key, L"hw_", 3) == 0) c->tap_hash = (unsigned int)wcstoul(hw_key + 3, NULL, 16);
    if (!EmuEventCreate(&c->stop_evt, 1)) { free(c); return 0; }

    // Ring, named by the row key so consumers resolve it like any source.
    char map_name[80];
    EmuVirtualStateMapNameA(hw_key, map_name, sizeof(map_name));
    if (EmuShmCreate(&c->map, map_name, sizeof(EmuVirtualSharedState), NULL)) {
        c->view = (EmuVirtualSharedState*)
            EmuShmMap(&c->map, sizeof(EmuVirtualSharedState), 1);
    }
    if (!c->view) {
        EmuShmClose(&c->map);
        EmuEventClose(&c->stop_evt);
        free(c);
        return 0;
    }
    // Producer granularity is ~1 ms of USB completions — this is what
    // consumers size their cushion from.
    EmuRingPublishOwner(c->view, rate, rate > 0 ? rate / 1000 : 48);

    EmusbkEngineCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    unsigned char alt = 4;
    int rate_id = 1;
    // Four channels only where the DEVICE has four inputs - see
    // HubDeviceInChannelsByHwKey. HubPickAlt answers with what it could
    // actually open, so above 96 kHz this comes back stereo.
    const int want_in_ch = HubDeviceInChannelsByHwKey(hw_key);
    // The box's poll and URB depth - its aggregate's for a member - as on
    // every open (engine/emusbk_engine_settings.h), but the poll through
    // the contract's capture rule (EmuCapturePrefer1ms). Until 2026-10-27
    // a constant 0.5 ms and 8.
    c->cap_1ms = HubCapturePrefer1ms(hw_key, rate);
    c->urbs    = HubEngineUrbs(hw_key);
    const int got_in_ch  = HubPickAlt(c->cap_1ms, rate, want_in_ch, &alt, &rate_id);
    cfg.iface          = 2;     // capture — its stereo alts mirror iface 1's
    cfg.alt            = alt;
    cfg.rate_id        = rate_id;
    cfg.expect_channels = got_in_ch;
    cfg.pkt_offset_adj  = -1;   // auto: 4-byte HS-3 IN header quirk
    cfg.urbs_in_flight = c->urbs;

    c->in_ch   = 2;
    c->in_pair = 0;
    c->engine = EngineOpenByPath(&cfg, dev_path, HubCaptureCb, c);
    if (c->engine) {
        EmusbkEngineInfo ei;
        memset(&ei, 0, sizeof(ei));
        EngineGetInfo(c->engine, &ei);
        c->in_ch   = (ei.channels == 4) ? 4 : 2;
        c->in_pair = (c->in_ch == 4) ? HubSourcePairForKey(hw_key) : 0;
    }
    if (!c->engine) {
        EmuRingReleaseOwner(c->view);
        EmuShmClose(&c->map);
        EmuEventClose(&c->stop_evt);
        free(c);
        return 0;
    }
    if (!EmuThreadStart(&c->worker, HubCaptureWorker, c)) {
        EngineClose(c->engine);
        EmuRingReleaseOwner(c->view);
        EmuShmClose(&c->map);
        EmuEventClose(&c->stop_evt);
        free(c);
        return 0;
    }
    // Claim it publicly only once the worker is actually running, so the
    // panel never shows a device as in-use for a capture that failed.
    //
    // The "host present" event is part of that claim: consumers test
    // for its existence. It used to be created before the engine open
    // and never closed on the two failure paths above, so a device that
    // refused to open was retried every tick, leaked a handle per try,
    // and reported live the whole time (audit H3). Created here, a
    // failed capture never announces itself.
    {
        char evt_name[80];
        EmuVirtualOpenEventNameA(hw_key, evt_name, sizeof(evt_name));
        EmuEventCreateNamed(&c->open_evt, 1, evt_name);
    }
    HubCapDevStateOpen(c, dev_path);
    g_caps[idx] = c;
    EMU_DBG_PRINTF("[emusbk_hub] capture started: %ls @ %d Hz\n", hw_key, rate);
    return 1;
}

void HubCaptureDestroyAll(void) {
    for (int i = 0; i < HUB_MAX_CAPTURES; i++) HubCaptureDestroy(i);
}

// One box's capture closed now and opened again by HubManageCaptures' next
// pass, as at a fresh session - the aggregate's stream cycle after a re-lock
// (HubAggPlaceCursors). The retry state is cleared: this is not a failure,
// and it must not wait out a backoff. Supervisor thread.
void HubCaptureRestartByKey(const wchar_t* hw_key) {
    if (!hw_key || !hw_key[0]) return;
    for (int i = 0; i < HUB_MAX_CAPTURES; i++) {
        if (g_caps[i] && _wcsicmp(g_caps[i]->hw_key, hw_key) == 0) {
            g_cap_fails[i]   = 0;
            g_cap_backoff[i] = 0;
            HubCaptureDestroy(i);
        }
    }
}

// Does this device's capture row feed at least one virtual whose host is
// STREAMING? Gating on liveness keeps the hub off a device nobody is
// listening to — the same courtesy the playback pump extends.
// "Reserve device when idle" (Mixer\HoldDevice). Read here as well as in
// the desired-config scan, because the CAPTURE decision is made outside
// that scan and the setting has to mean the same thing on both sides:
// reserve the DEVICE, not just its outputs.
static int HubHoldDeviceSetting(void) {
    DWORD hold = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, L"HoldDevice", &hold)) {
        hold = EMUSBK_HUB_HOLD_DEVICE_DEFAULT;
    }
    return hold ? 1 : 0;
}

// Does the mix have somewhere to GO? Used to decide whether a hardware
// member's capture should run.
//
// This deliberately asks the ROUTING, not the running pump. Gating on the
// pump deadlocks: with a hardware destination the bus only starts once a
// member is streaming, while a hardware member only streams once its
// capture runs — so each waits for the other and nothing ever starts.
//
// A hardware sink always counts (speakers are always listening). A virtual
// sink counts only while a host is streaming it, so ticking a path into a
// virtual nobody has opened still does not claim the input device.
static int HubMixerHasSink(void) {
    wchar_t key[200];
    _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, L"MixerOut");
    EmuSettingsKey h;
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return 0;
    int has = 0;
    for (unsigned idx = 0; !has; idx++) {
        wchar_t vname[80];
        int is_dword = 0; DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
        if (!is_dword || data != 1) continue;
        // A hardware destination counts only while the device is
        // CONNECTED, mirroring the liveness test the virtual branch
        // below has always had.
        //
        // Ticked alone used to be enough, so a destination that was
        // unplugged still made the mixer look fed: the capture stayed
        // "wanted", held the input device - locking other apps out of
        // it - and produced not one useful sample, which is exactly
        // what this gate exists to prevent. Reproduced 2026-08-20 with
        // "Reserve device when idle" OFF: the hub released the 0204,
        // then re-took it 2.5 s later and held it, while its own line
        // read `bus started: mode=pacer dest=` with an empty dest.
        // Nor while a host holds the box's own entry (rule A): the hub
        // yields it, so the mix reaches nothing through it - the same
        // reasoning as a held aggregate below.
        if (wcsncmp(vname, L"hw_", 3) == 0 &&
            HubFindDeviceByHwKey(vname) >= 0 &&
            !EmuBoxHeldByHost(vname)) { has = 1; break; }
        if (wcsncmp(vname, L"vin_", 4) == 0 &&
            VirtualRingLiveness(vname + 4) == 2) { has = 1; break; }
        // AN AGGREGATE SINK IS A SINK. Missing it made this function
        // report "the mix goes nowhere" for a rig whose mix was audibly
        // going somewhere, and the visible symptom was two cells away
        // from the cause: the gate governs CAPTURE, so
        // `<agg> -> Mixer In` never started while the aggregate was the
        // only destination, and ticking any OTHER sink - a bridge, say -
        // made the whole setup spring to life at once.
        //
        // Tested exactly as a hardware sink is, through the resolver
        // that translates it to a member: connected, and not currently
        // held by a host. A held aggregate owns its members, so the mix
        // has nowhere to go through them either.
        if (wcsncmp(vname, L"agg_", 4) == 0) {
            wchar_t member[40];
            if (EmuAggregateResolveSink(vname + 4, member,
                                        _countof(member)) &&
                HubFindDeviceByHwKey(member) >= 0) { has = 1; break; }
        }
        // A VAUX is `vin_<name>` above (the redesign's step 2): live
        // while its agent's session to the Player sends, which is when the
        // agent marks its ring streaming and taking input.
    }
    EmuSettingsClose(&h);
    return has;
}

// The rate configured on a device's OWN settings page
// (HKCU\\Software\\emusbk\\Devices\\<instance>\\SampleRate),
// which is the same value its ASIO panel shows. 0 when unset.
//
// Path separators become underscores, matching how the panel and the
// ASIO driver build this subkey - three places now agree on it.
// How many channels the user has configured this device for.
//
// The SAME value the device's own ASIO settings page writes, so the
// router and a DAW opening the device directly agree about what it is -
// there is one mode per device, not one per consumer. 2 unless it says
// otherwise, which is what every device was before this.
static int HubDeviceOutChannels(const wchar_t* instance_id) {
    // The one copy of the rule, shared with the direct routes
    // (engine/emusbk_sink_layout.h).
    return EmuDeviceOutChannelsStored(instance_id);
}

// The same, addressed the way every hub path already addresses a
// device. All three engine opens hold an hw_key and none of them holds
// an instance id.
// Which pair a route into this DEVICE lands on, 0-based.
//
// The same key the aggregate side uses, under the same parent - a
// destination is a destination, and `Mixer\\SinkPair` is keyed by the
// matrix COLUMN key whether that column is a device or an aggregate.
// One store, one meaning, two kinds of column.
//
// THE SAME RULE AS THE DIRECT ROUTES (EmuSinkPairFor, owner 2026-10-24):
// decided on the channels the open ASKS for - the box's own setting, or 2
// for an aggregate's member, which plays stereo on every route - never on
// what opened. The hub used to read the store only once four channels had
// OPENED, so a box set to four running above 96 kHz (no four-channel alt)
// played a 3/4 route on 1/2 under a "DST 3/4" label, where a virtual's or a
// bridge's route played it silent; and a member that still carried a 3/4
// from before it joined played the aggregate's channels out of its 3/4. The
// packers play a pair the stream does not carry as silence
// (EmuSinkPairByteOffset).
int HubDeviceOutChannelsByHwKey(const wchar_t* hw_key);
int HubSinkPairForKey(const wchar_t* key) {
    const int ch = EmuAggregateOwnerOf(key, NULL, 0) ? 2 : HubDeviceOutChannelsByHwKey(key);
    return EmuSinkPairFor(ch, key);
}

// Which pair a route OUT of this device reads, 0-based.
int HubSourcePairForKey(const wchar_t* key) {
    if (!key || !key[0]) return 0;
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W L"\\SourcePair", key, &v)) {
        return 0;
    }
    return (v == 1) ? 1 : 0;
}

// How many channels this device can CAPTURE.
//
// Not the output rule with the arrow reversed: the 0204 has four outputs
// and two inputs, and the Tracker Pre is stereo both ways. Only the 0404
// exposes four capture channels, and only when the user has put the
// device in 4-channel mode - the driver computes exactly this as
// `supports_4ch_in && out >= 4`, and the two must agree or the router
// and a DAW would open different alts on one box.
//
// The model comes from the ENUMERATED device, not from the spelling of
// its identity. This used to test the instance id for "PID_3F04": since
// the identity fallback (engine/emusbk_identity.h) a box can be called
// "emu~model~3F04" or, on Linux, "emu~serial~E-MU-9B-3F04-...", and the
// substring is absent from both - a 0404 would have been opened with two
// capture channels while its own driver opened four. The capability
// itself is the contract's, so there is no second table here either.
int HubDeviceInChannelsByHwKey(const wchar_t* hw_key) {
    const int di = HubFindDeviceByHwKey(hw_key);
    if (di < 0) return 2;
    if (HubDeviceOutChannels(g_hub_devs[di].instance_id) != 4) return 2;
    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(g_hub_devs[di].pid);
    return (caps && caps->supports_4ch_in) ? 4 : 2;
}

int HubDeviceOutChannelsByHwKey(const wchar_t* hw_key) {
    const int di = HubFindDeviceByHwKey(hw_key);
    if (di < 0) return 2;
    return HubDeviceOutChannels(g_hub_devs[di].instance_id);
}

// The USB product id behind a routing key: what the alt picker needs
// for the per-model rules (EmuHs3StallsCapture). 0 for an absent device,
// which matches no rule.
unsigned int HubDevicePidByHwKey(const wchar_t* hw_key) {
    const int di = HubFindDeviceByHwKey(hw_key);
    return di < 0 ? 0u : g_hub_devs[di].pid;
}

// The URB depth and poll this box is opened with - its aggregate's when it is
// a member, else its own (engine/emusbk_engine_settings.h). Every engine the
// hub opens asks here, and the supervisor compares against it to rebuild one
// whose settings moved.
void HubEngineSettingsByHwKey(const wchar_t* hw_key, EmuEngineSettings* out) {
    wchar_t owner[80];
    const int di = HubFindDeviceByHwKey(hw_key);
    EmuEngineSettingsFor(EmuAggregateOwnerOf(hw_key, owner, _countof(owner)) ? owner : NULL,
                         di >= 0 ? g_hub_devs[di].instance_id : NULL, out);
}

// Does the routing want a capture row on this device - the same
// predicate the capture manager runs on its tick, so the playback alt
// picker (HubPlaybackPrefer1ms) sees duplex exactly when the capture
// will open. A key that is not a present device wants nothing.
int HubCaptureWanted(const wchar_t* hw_key, const wchar_t* instance_id, int* want_hz);
//
// AN AGGREGATE MEMBER TOO (2026-10-22). The capture manager opens a
// streaming member's capture on its own test (HubAggregateMemberRate), not
// through HubCaptureWanted, so this said "no capture" for every member and
// the playback picker opened a 0204 member's playback on the 0.5 ms alt at
// 44.1 / 88.2 kHz - the one form that stalls its capture
// (EmuHs3StallsCapture). Measured in a 0404 + 0204 aggregate: an IN
// transaction error every 7-20 s, pipe resets and alt cycles, the pair
// written off and every input held silent meanwhile; the same 0204 alone
// in duplex ran 60 s clean at both rates.
int HubCaptureWantedForHwKey(const wchar_t* hw_key) {
    int hz = 0;
    const int di = (hw_key && hw_key[0]) ? HubFindDeviceByHwKey(hw_key) : -1;
    if (di < 0) return 0;
    if (HubAggregateMemberRate(hw_key)) return 1;
    return HubCaptureWanted(hw_key, g_hub_devs[di].instance_id, &hz) ? 1 : 0;
}

static int HubDeviceSettingRate(const wchar_t* instance_id) {
    if (!instance_id || !instance_id[0]) return 0;
    wchar_t safe[128];
    size_t n = 0;
    for (; n < _countof(safe) - 1 && instance_id[n]; n++) {
        wchar_t c = instance_id[n];
        if (c == L'\\' || c == L'/' || c == L':') c = L'_';
        safe[n] = c;
    }
    safe[n] = L'\0';
    wchar_t key[220];
    _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_REG_DEVICES_FMT_W, safe);
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"SampleRate", &v)) {
        return 0;
    }
    return HubValidRate((int)v) ? (int)v : 0;
}

// THE RATE TO OPEN THIS BOX'S CAPTURE AT - the stored setting, unless the
// source owns the rate (EmuEffectiveRateHz: External AND locked), in which
// case the detected rate. Opening a slaved box at its stored rate - the
// user's rate for INTERNAL - would re-rate it and knock it out of lock.
//
// From the box thread's status block, not the wire: this runs on every
// supervisor pass, and a wire read of a box that stopped answering costs a
// second per request (the box thread backs such a box off; this must not
// undo that). The block is at most one poll old, and is exactly what the
// settings page shows. No fresh row - no service reading, or a box it
// cannot read - means no claim on the source's behalf: the stored setting.
// Windows and the Mac, like the block; on Linux the stored setting stands.
// Identify's own open of an idle box asks it too (emusbk_identify.cpp).
int HubDeviceOpenRate(const wchar_t* instance_id) {
    const int stored = HubDeviceSettingRate(instance_id);
#if defined(_WIN32) || defined(__APPLE__)
    EmusbkBoxStatusRow row;
    if (stored > 0 && instance_id && instance_id[0] &&
        EmusbkBoxStatusRead(EmuFnv1aHashW(instance_id), &row) && row.spdif_read) {
        const int eff = EmuEffectiveRateHz(stored, row.clock_sent == 1,
                                           row.spdif_locked != 0,
                                           (unsigned)row.spdif_rate_hz);
        if (HubValidRate(eff)) return eff;
    }
#endif
    return stored;
}

// The rate at which a LIVE virtual is currently driving this device's
// PLAYBACK, or 0 if none is. One crystal serves both interfaces, so
// opening a capture at any other rate moves the clock out from under
// that stream - which is heard as distortion, not silence.
//
// A route into the box's AGGREGATE counts too: it drives every member, the
// chosen pair playing and the rest silent for the clock (CLAUDE2.md, "A
// route INTO an aggregate drives it as one device").
static int HubDirectPlaybackRate(const wchar_t* hw_key) {
    wchar_t agg_col[100];
    agg_col[0] = L'\0';
    {
        wchar_t owner[80];
        if (EmuAggregateOwnerOf(hw_key, owner, _countof(owner))) {
            _snwprintf_s(agg_col, _countof(agg_col), _TRUNCATE, L"agg_%ls", owner);
        }
    }
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;
        DWORD v = 0;
        if ((!ReadRoutingDword(name, hw_key, &v) || v != 1) &&
            (!agg_col[0] || !ReadRoutingDword(name, agg_col, &v) || v != 1)) continue;
        if (VirtualRingLiveness(name) < 2) continue;   // open but idle
        const int r = HubQueryVirtualRate(name);
        if (HubValidRate(r)) return r;
    }
    // A VAUX's row plays into a box too (the redesign's step 2b): the
    // hub's own destination, at the Vaux's rate. Not a slot, so not in
    // the table above; the same test.
    {
        wchar_t nps[EMUSBK_MAX_VAUX][80];
        const int nn = HubVauxNames(nps, EMUSBK_MAX_VAUX);
        for (int i = 0; i < nn; i++) {
            DWORD v = 0;
            if (!ReadRoutingDword(nps[i], hw_key, &v) || v != 1) continue;
            if (VirtualRingLiveness(nps[i]) < 2) continue;
            const int r = HubQueryVirtualRate(nps[i]);
            if (HubValidRate(r)) return r;
        }
    }
    return 0;
}

// Is a capture engine wanted for this device, and at WHAT RATE?
//
// *want_hz is 0 for "the bus rate". It stays 0 whenever the mixer is
// in the path, because a member shares the crystal that plays the mix
// back and matching the bus is what keeps that conversion-free.
//
// With NO MixerIn tick the mixer is not involved at all, so the bus
// rate has no claim on this device: the rate is the one set on the
// DEVICE'S OWN settings page, and every consumer is clamped to it by
// reading this ring as its source.
// Defined with the aggregate block below; the capture manager runs
// above it and needs the answer.
int HubAggregateMemberRate(const wchar_t* hw_key);

static int HubRoutingRowWants(const wchar_t* row_key, const wchar_t* hw_key,
                              const wchar_t* instance_id, int* want_hz);

// Is this device the capture side of an aggregate that is ROUTED
// anywhere - the mixer, a virtual, a bridge? The mirror of
// HubAggResolveDest.
//
// A MEMBER IS OUT OF THE MATRIX, so its own row can never carry a tick -
// the aggregate has the row. It resolves to the CLOCK MASTER for the
// same reason the destination does: that member is the one that is never
// resampled, and the mixer takes one stereo pair.
//
// Gated by HubAggResolveDest, which returns nothing while a host holds
// the endpoint - then every member belongs to the aggregate's own
// capture pipeline and the hub must be off them.

static int HubAggregateSourceWanted(const wchar_t* hw_key,
                                   const wchar_t* instance_id,
                                   int* want_hz) {
    if (!hw_key || !hw_key[0]) return 0;
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        if (ReadVirtualSlotKind(i) != EMU_SLOT_AGGREGATE) continue;
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;

        // Which device's CAPTURE this aggregate wants run. It asked
        // HubAggResolveDest, which resolves a SINK - so once the sink
        // pair could differ from the source pair, this decided to
        // capture the wrong box.
        wchar_t member[32];
        if (!EmuAggregateResolveSource(name, member, _countof(member))) continue;
        if (_wcsicmp(member, hw_key) != 0) continue;

        // ITS WHOLE ROW, not just MixerIn: an aggregate reaches a
        // virtual or a bridge directly too, and that route wants the
        // capture for exactly the reason a mixer tick does. Walked by
        // the same function the device's own row is walked by, so the
        // two can never drift apart on gating or on rate.
        wchar_t row[100];
        _snwprintf_s(row, _countof(row), _TRUNCATE, L"agg_%ls", name);
        if (HubRoutingRowWants(row, hw_key, instance_id, want_hz)) return 1;
    }
    return 0;
}

// AN AGGREGATE IS ONE DEVICE (owner, 2026-10-24), and that holds for a
// route OUT of it too: while its source pair is captured, every OTHER
// connected member is captured as well, at the same rate - the rate the
// source member's capture was just given, from the same row and the same
// rule. So the clock master always streams at the session's rate and its
// S/PDIF keeps the slaves locked, whichever pair is recorded. With only
// the source member open, a capture from 3/4 left the master idle at its
// stored rate and the slave recorded against a clock that was not its own
// - the fault the playback side had (CLAUDE2.md, "A route INTO an
// aggregate drives it as one device"). The clock member's ring is
// published and read by nobody.
//
// Same gate as the source: nothing while a host holds the aggregate
// (EmuAggregateResolveSource returns 0), and nothing while the source
// member is not connected - a capture of the master alone carries no
// recording.
static int HubAggregateClockCaptureWanted(const wchar_t* hw_key, int* want_hz) {
    if (!hw_key || !hw_key[0]) return 0;
    wchar_t name[80];
    if (!EmuAggregateOwnerOf(hw_key, name, _countof(name))) return 0;
    wchar_t src[32];
    if (!EmuAggregateResolveSource(name, src, _countof(src))) return 0;
    if (_wcsicmp(src, hw_key) == 0) return 0;          // the source itself
    const int di = HubFindDeviceByHwKey(src);
    if (di < 0) return 0;
    wchar_t row[100];
    _snwprintf_s(row, _countof(row), _TRUNCATE, L"agg_%ls", name);
    return HubRoutingRowWants(row, src, g_hub_devs[di].instance_id, want_hz);
}

// DOES THIS CONSUMER JUSTIFY CLAIMING THE HARDWARE?
//
// One rule, in one place, for every kind of consumer a capture row can
// feed - `MixerIn` or `vin_<endpoint>`, the two value names a routing
// row carries.
//
// It exists because the rule used to be written out at each site: an
// inline HubMixerHasSink() for the mixer, a bare liveness test for
// endpoints, and a third arrangement for aggregates. Nothing stated it,
// so the sites drifted - a sink test that did not know aggregates
// existed, and an endpoint test that accepted a bridge whose agent was
// merely running. Both had the same shape and neither was noisy.
//
// THE ANSWER IS "IS SOMEONE LISTENING AT THE END OF THIS PATH", and it
// is deliberately the same question the matrix cell's tint asks. The
// gate is the OR of this across a row's consumers; a cell is tinted by
// its own value. That is what makes a green cell mean one thing
// everywhere: a listener at the end of THIS path, never "the shared
// capture ring happens to be running because a neighbour started it".
//
// Streaming, not merely open. An endpoint that a host has instantiated
// but not started is not consuming anything yet, and a bridge is open
// from the moment its endpoint exists - the agent lives in the panel, so
// "open" is unconditionally true there and carries no information at
// all.
static int HubConsumerJustifiesCapture(const wchar_t* value_name) {
    if (!value_name || !value_name[0]) return 0;

    // The mixer is a consumer like any other, and its liveness is
    // "the mix reaches somewhere" - one row of this table rather than a
    // special case beside it.
    if (_wcsicmp(value_name, L"MixerIn") == 0) return HubMixerHasSink();

    if (wcsncmp(value_name, L"vin_", 4) == 0) {
        // STREAMING **AND** TAKING INPUT. Two different facts, and only
        // both together mean somebody is recording this path.
        //
        // `streaming` alone is set by either direction - a Windows app
        // merely PLAYING into a bridge sets it, and so does a DAW that
        // opened a virtual for output only. Neither is pulling anything
        // from this capture. `host_inputs` is the half that says an
        // application has made input channels and is reading them, which
        // is the same test the mix already applies to its own virtual
        // destinations.
        return VirtualRingLiveness(value_name + 4) == 2 &&
               HubQueryVirtualHostInputs(value_name + 4) > 0;
    }
    return 0;
}

// The same answer, shaped as the 0/1/2 a mesh row carries.
//
// 2 only when the consumer justifies the capture - somebody is recording
// this path - so a matrix cell built from a mesh row lights on exactly
// the condition the hub uses to claim the device. One rule, both places,
// which is the whole point: a green cell can then never mean "the shared
// capture ring is running because a neighbour started it".
int HubConsumerMeshLive(const wchar_t* value_name) {
    if (HubConsumerJustifiesCapture(value_name)) return 2;
    if (!value_name || wcsncmp(value_name, L"vin_", 4) != 0) return 0;
    return VirtualRingLiveness(value_name + 4) ? 1 : 0;
}

// Does ONE routing row want `hw_key` captured, and at what rate?
//
// Split out of HubCaptureWanted because a device's capture can be asked
// for by two different rows: its OWN (`hw_<hash>`) and, when it is an
// aggregate's clock master, the AGGREGATE's (`agg_<name>`) - a member is
// out of the matrix, so it never has a row of its own to carry the tick.
// The gating and the rate rule are identical either way, and a second
// copy of them is exactly how the two would come to disagree.
//
// `*want_hz` is left at 0 for "the bus rate governs".
// Does the MIXER play into this box - Mixer Out ticked on its own column,
// or on its aggregate's (which drives every member)? Then the bus clocks
// it, and a capture of it must run at the bus rate: one crystal, both
// directions. HubDeviceClockedRate leaves the mixer out ("the bus owns its
// own rate"), so without this a capture took the box's own settings rate.
// Measured 2026-10-30: a 44.1 kHz bus playing into SuperAudio while
// SuperAudio fed a virtual - the capture opened at the boxes' 48 kHz, the
// boxes ran at 48 under a 44.1 kHz stream, and every output drained at the
// servo's limit, starving every 10-20 s. Synced aggregates hid it: their
// session rate was the bus rate.
static int HubMixerOutFeeds(const wchar_t* hw_key) {
    DWORD v = 0;
    if (ReadRoutingDword(L"MixerOut", hw_key, &v) && v == 1) return 1;
    wchar_t owner[80];
    if (EmuAggregateOwnerOf(hw_key, owner, _countof(owner))) {
        wchar_t col[100];
        _snwprintf_s(col, _countof(col), _TRUNCATE, L"agg_%ls", owner);
        if (ReadRoutingDword(L"MixerOut", col, &v) && v == 1) return 1;
    }
    return 0;
}

static int HubRoutingRowWants(const wchar_t* row_key,
                              const wchar_t* hw_key,
                              const wchar_t* instance_id, int* want_hz) {
    wchar_t key[200];
    _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, row_key);
    EmuSettingsKey h;
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return 0;
    int wanted = 0, mixer_claim = 0;
    for (unsigned idx = 0; ; idx++) {
        wchar_t vname[80];
        int is_dword = 0; DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
        if (!is_dword || data != 1) continue;
        // A MixerIn tick makes this device a mixer MEMBER, and the member
        // is read from the capture ring — so the capture has to run for it
        // just as it does for a virtual destination. Without this the row
        // is enumerable as a member but never produces a sample, which is
        // the silent-half-feature this change exists to remove.
        //
        // Gated on the BUS actually running, for the same reason the
        // virtual branch below is gated on liveness: capturing for a mix
        // that nothing consumes holds the device — locking every DAW out
        // of it — and produces not one useful sample. Ticking MixerIn must
        // not claim hardware indefinitely.
        if (_wcsicmp(vname, L"MixerIn") == 0) {
            // Normally gated on the mix having a sink — see HubMixerHasSink.
            // "Reserve device when idle" overrides that: the user has asked
            // us to keep hold of the hardware, and an input reserved only
            // while the mix happens to have somewhere to go is not reserved.
            // It also restores input METERING before any sink exists, which
            // is exactly when a preamp gain gets set.
            // Ticked into the mixer AT ALL means the bus rate governs,
            // whatever a direct consumer would have asked for. Set
            // before the sink gating below, deliberately: that gating
            // decides whether the capture RUNS, and must not change
            // what rate it runs AT - otherwise the device would shift
            // rate as the mix gained and lost a sink, and every DAW
            // reading it would be reset along with it.
            mixer_claim = 1;
            if (want_hz) *want_hz = 0;
            // The predicate, plus the ONE override that belongs to the
            // gate alone: "Reserve device when idle" claims the hardware
            // with nothing listening, deliberately, so it must never
            // reach the tint - a green cell would be claiming a listener
            // that does not exist.
            if (HubConsumerJustifiesCapture(vname) ||
                HubHoldDeviceSetting()) {
                wanted = 1;
            }
            continue;
        }
        // A device input feeding a virtual or bridge DIRECTLY.
        if (wcsncmp(vname, L"vin_", 4) == 0) {
            if (HubConsumerJustifiesCapture(vname)) {
                wanted = 1;
                // The rate comes from the DEVICE'S OWN SETTINGS page,
                // not from a consumer. A DAW-chooses-it rule would make
                // the rate depend on start order, and leave the box
                // running at something no visible setting names. This
                // is the value its ASIO panel already shows, so the
                // clock is owned where the user expects to own it, and
                // every consumer is clamped to it by reading this ring.
                // Unless the MIXER plays into the box: then the bus rate
                // (0) governs, as it does for a MixerIn tick.
                if (want_hz && !mixer_claim && *want_hz == 0 &&
                    !HubMixerOutFeeds(hw_key)) {
                    // If something is ALREADY streaming into this device,
                    // its crystal is set and the capture has to follow -
                    // one clock, both directions. Without this the two
                    // sides asked for different rates, fought over the
                    // same register, and the panel had to HOLD one route
                    // and explain why. Following removes the argument.
                    const int clocked = HubDeviceClockedRate(hw_key);
                    *want_hz = clocked ? clocked
                                       : HubDeviceOpenRate(instance_id);
                }
            }
            continue;
        }
    }
    EmuSettingsClose(&h);
    return wanted;
}

int HubCaptureWanted(const wchar_t* hw_key,
                            const wchar_t* instance_id, int* want_hz) {
    if (want_hz) *want_hz = 0;

    // Its own row first, then the aggregate's. Either can want it, and
    // the first to say yes decides the rate - which is the right
    // precedence, because a device that has a row of its own is not an
    // aggregate member and the two cases are mutually exclusive.
    if (HubRoutingRowWants(hw_key, hw_key, instance_id, want_hz)) return 1;
    if (HubAggregateSourceWanted(hw_key, instance_id, want_hz)) return 1;
    if (want_hz) *want_hz = 0;
    // ...or the aggregate's other members, for its clock.
    if (HubAggregateClockCaptureWanted(hw_key, want_hz)) return 1;
    if (want_hz) *want_hz = 0;
    return 0;
}

// Should device `dev` (an index into g_hub_devs) be captured, and at what
// rate? Its hw_ key into `hw_key`.
static int HubCaptureWantFor(int dev, const EmusbkHubStatus* st,
                             wchar_t* hw_key, size_t cch, int* want_hz_out) {
    int wanted = 0, cap_hz = 0;
    _snwprintf_s(hw_key, cch, _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                 EmuFnv1aHashW(g_hub_devs[dev].instance_id));
    wanted = HubCaptureWanted(hw_key, g_hub_devs[dev].instance_id, &cap_hz);
    {

        // The rate a capture SHOULD run at: the BUS rate, not the
        // device's current rate.
        //
        // A capture row can feed the mixer, one or more virtuals, or
        // both at once - but there is only ONE engine and one broadcast
        // ring, so it can only have one rate, and the BUS rate is it.
        // Opening the engine there clocks the device (EU 12 SET_CUR on
        // open), which is the same rate the pump would set for playback
        // — one crystal, one rate, both directions, no conversion.
        //
        // So every consumer follows the BUS rate, and NO DAW gets to
        // choose it - not even the first one to open. Each consuming
        // virtual reads this ring's published rate as its source rate
        // and refuses any other, which is "a direct route obeys its
        // source" with the hub as the source.
        //
        // This used to read the device's last-set rate and let consumers
        // follow. That made the rate depend on whatever the box happened
        // to be left at, which is not a setting anyone can see.
        // cap_hz != 0 means a direct consumer chose it (no mixer in the
        // path); 0 means "the bus rate", which is every mixer case.
        int want_hz = cap_hz ? cap_hz : st->bus_rate_hz;
        if (!HubValidRate(want_hz)) want_hz = EMUSBK_HUB_DEFAULT_RATE;

        // AN AGGREGATE MEMBER OVERRIDES BOTH, and cannot contend with
        // either: it is out of the matrix, so routing wants nothing from
        // it and the bus rate is not its rate. The aggregate's rate is,
        // and it is the same rate its playback destination opened the
        // other interface at - one crystal, one rate, both directions.
        {
            const int agg_hz = dev >= 0 ? HubAggregateMemberRate(hw_key) : 0;
            if (agg_hz) {
                wanted  = 1;
                want_hz = agg_hz;
            }
        }

        // DO NOT TAKE THE CLOCK from a live direct playback route.
        //
        // The panel holds one cell of a clashing pair, but it decides
        // that on its 250 ms tick while this supervisor runs on 500 ms
        // and acts on the raw bus rate - so the hub could re-open a
        // capture at the new rate, SET_CUR the crystal, and only then
        // see the route held. Tearing the engine down afterwards does
        // not put the clock back, so the surviving playback stream was
        // left running into a box at the wrong rate: audible
        // distortion that persisted until its host re-opened.
        //
        // Deciding it HERE removes the race entirely: the crystal is
        // never moved, so there is nothing to restore.
        // RULE A (CLAUDE2.md): a host has this box's own entry open - the
        // hub yields it, capture included, until the host lets go. The
        // existing teardown below (`!wanted`) releases a running capture;
        // the next tick after the host goes re-opens it. An aggregate
        // member is never held: its own entry refuses a host.
        if (wanted && dev >= 0 && EmuBoxHeldByHost(hw_key)) {
            wanted = 0;
        }

        if (wanted) {
            const int pb = HubDirectPlaybackRate(hw_key);
            if (pb && pb != want_hz) {
                EMU_DBG_PRINTF("[emusbk_hub] capture declined: %ls "
                               "wants %d Hz but a live route plays at "
                               "%d Hz\n", hw_key, want_hz, pb);
                wanted = 0;
            }
        }

        *want_hz_out = want_hz;
    }
    return wanted;
}

// THE SLOTS ARE KEYED BY THE BOX, NOT BY ITS PLACE IN THE DEVICE LIST
// (2026-11-19). Slot i used to be device i, and the list closes up when a
// box goes away: every box after it moved one slot down, read as "a
// different key in this slot", and had its capture torn down and opened
// again - measured, 0404 (4)'s input stopped (once failing to re-open,
// sharing violation) because 0404 (3) was switched off, and the
// aggregate's inputs starved and shifted for a box nobody had touched. Now
// a capture stays in its slot while its box is there and wanted; a box
// without one takes the slot that last held it (its retry state with it),
// else a free one. `g_cap_key` is that memory.
static wchar_t g_cap_key[HUB_MAX_CAPTURES][32];

// Supervisor step: one capture engine per connected device that something
// listens to (HubCaptureWantFor), each in its box's slot (above).
void HubManageCaptures(EmusbkHubStatus* st) {
    int active = 0;
    int want[EMUSBK_MAX_DEVICES];
    int want_hz[EMUSBK_MAX_DEVICES];
    wchar_t keys[EMUSBK_MAX_DEVICES][32];
    int has[EMUSBK_MAX_DEVICES];
    const int n_devs = g_hub_n_devs < EMUSBK_MAX_DEVICES ? g_hub_n_devs : EMUSBK_MAX_DEVICES;
    for (int dev = 0; dev < n_devs; dev++) {
        want_hz[dev] = 0;
        want[dev] = HubCaptureWantFor(dev, st, keys[dev], _countof(keys[dev]), &want_hz[dev]);
        has[dev]  = 0;
    }

    // ---- what runs: kept while its box is present and it is still right
    for (int i = 0; i < HUB_MAX_CAPTURES; i++) {
        HubCapture* c = g_caps[i];
        if (!c) continue;
        int dev = -1;
        for (int k = 0; k < n_devs && dev < 0; k++) {
            if (_wcsicmp(c->hw_key, keys[k]) == 0) dev = k;
        }
        // A LIVE SETTING, like the sink pair. Read once at open it would
        // latch, and moving the selector would do nothing until
        // something else rebuilt the capture - which is exactly the bug
        // the playback side just had.
        if (c->in_ch == 4) c->in_pair = HubSourcePairForKey(c->hw_key);
        // `c->rate != want_hz` matters now that the rate is ours rather
        // than the device's: a bus-rate change has to re-open the engine
        // at the new alt, exactly as the pump and the destinations already
        // do. Without it a capture kept streaming at the alt it opened
        // with while the bus moved underneath it.
        // And the engine settings: the box's (or its aggregate's) page
        // moving the poll or the URB depth re-opens it, as everywhere.
        if (dev < 0 || c->died || !want[dev] || c->rate != want_hz[dev] ||
            c->cap_1ms != HubCapturePrefer1ms(c->hw_key, want_hz[dev]) ||
            c->urbs != HubEngineUrbs(c->hw_key)) {
            // A device that VANISHED has nothing to race with, so it
            // keeps the full wait rather than the free retry.
            if (c->died || dev < 0) { g_cap_fails[i] = 2; g_cap_backoff[i] = 4; }
            HubCaptureDestroy(i);
            continue;
        }
        has[dev] = 1;
    }

    // ---- what is missing: into the slot that last held it, else a free one
    for (int dev = 0; dev < n_devs; dev++) {
        if (!want[dev] || has[dev]) continue;
        int i = -1;
        for (int s = 0; s < HUB_MAX_CAPTURES && i < 0; s++) {
            if (!g_caps[s] && _wcsicmp(g_cap_key[s], keys[dev]) == 0) i = s;
        }
        for (int s = 0; s < HUB_MAX_CAPTURES && i < 0; s++) {
            if (g_caps[s] || g_cap_key[s][0]) continue;
            i = s;
        }
        // Every free slot remembers some box: reuse the one whose box is
        // not here any more - its retry state is that box's, not this one's.
        for (int s = 0; s < HUB_MAX_CAPTURES && i < 0; s++) {
            if (g_caps[s]) continue;
            int present = 0;
            for (int k = 0; k < n_devs && !present; k++) {
                present = (_wcsicmp(g_cap_key[s], keys[k]) == 0);
            }
            if (!present) {
                i = s;
                g_cap_fails[s]   = 0;
                g_cap_backoff[s] = 0;
            }
        }
        if (i < 0) continue;                       // no slot (cannot happen: as many as devices)
        if (_wcsicmp(g_cap_key[i], keys[dev]) != 0) {
            wcsncpy_s(g_cap_key[i], _countof(g_cap_key[i]), keys[dev], _TRUNCATE);
            g_cap_fails[i]   = 0;
            g_cap_backoff[i] = 0;
        }
        {
            const wchar_t* hw_key = keys[dev];
            if (g_cap_backoff[i] > 0) {
                g_cap_backoff[i]--;
            } else {
                if (!HubCaptureCreate(i, hw_key,
                                      g_hub_devs[dev].interface_path, want_hz[dev])) {
                    // SAY SO. This was silent, and the silence cost a
                    // whole six-rate sweep: one device's capture failed
                    // to open, the hub retried it every 2 s for minutes
                    // without a word, and the visible symptom was an
                    // aggregate pair whose input age sat at zero. The
                    // log named every capture that STARTED, so the one
                    // that mattered was the line that was not there —
                    // which is the hardest kind of evidence to read.
                    //
                    // Rate-limited to once per backoff period rather
                    // than every tick: a device that is genuinely busy
                    // stays busy, and a line every 500 ms would bury
                    // the log it is meant to help.
                    EMU_DBG_PRINTF("[emusbk_hub] capture open FAILED: %ls "
                                   "@ %d Hz (err %lu) - retrying\n",
                                   hw_key, want_hz[dev],
                                   (unsigned long)EngineLastOpenError());
                    g_cap_backoff[i] = (g_cap_fails[i] == 0) ? 0 : 4;
                    g_cap_fails[i]++;
                } else {
                    g_cap_fails[i] = 0;     // it opened; streak over
                }
            }
        }
    }
    for (int i = 0; i < HUB_MAX_CAPTURES; i++) {
        if (g_caps[i]) active++;
    }
    st->n_capture_active = active;
}
