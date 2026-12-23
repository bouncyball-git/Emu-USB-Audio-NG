// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_contract.h — the cross-process contract, in one place.
//
// Everything two emusbk processes have to AGREE on without talking:
// the hash that names things, the names themselves, the registry
// paths, the rate and alt tables, and the two shared-memory layouts.
// Plain C, so the kernel-mode-free C tools and the panel include it as
// readily as the C++ DLL.
//
// Before this header (audit 2026-09-04, Phase 3) the FNV-1a hash was
// written out ten times, one of which had diverged (it case-folded, so
// the read-only device tabs opened a mapping nothing wrote to); the
// two shared structs were hand-mirrored in the panel and in three tools
// with an "append only, in step with the original" warning each; the
// mapping-name format appeared in nine places and the alt table in
// four. A layout change now means editing here and rebuilding.
//
// RULES.
//   * The structs are APPEND-ONLY. Inserting a field mid-struct makes a
//     consumer built against the old layout read shifted neighbours as
//     plausible numbers, silently. Adding one means rebuilding the DLL,
//     the panel AND the harness.
//   * The hash is case-SENSITIVE over UTF-16 code units. Changing it
//     invalidates every stored hw_ routing key on every machine.
//   * A mapping-name suffix (_v2) is part of the layout: bump it when
//     the struct grows, so a stale process holding the old section
//     cannot collide with the new one.
#pragma once

#include "emusbk_os.h"
#include <stddef.h>   // offsetof, for the layout checks below
#include <stdio.h>
#include <wchar.h>

// ---------------------------------------------------------------------
// The hash. FNV-1a, 32-bit, over UTF-16 code units (W) or bytes (A).
// ---------------------------------------------------------------------
static __inline unsigned int EmuFnv1aHashW(const wchar_t* s) {
    unsigned int h = 2166136261u;
    for (; *s; s++) { h ^= (unsigned int)*s; h *= 16777619u; }
    return h;
}

// ---------------------------------------------------------------------
// Names. The %08x is always EmuFnv1aHashW of the identity: a hardware
// device's PnP instance id, or a virtual's verbatim slot name.
// ---------------------------------------------------------------------
// Per hardware device: EmuSharedState.
#define EMUSBK_DEVICE_STATE_MAP_FMT_A    "Local\\emusbk_asio_state_v2_%08x"
#define EMUSBK_DEVICE_STATE_MAP_NODEV_A  "Local\\emusbk_asio_state_v2_nodev"
// Per virtual endpoint (and per capture ring, which reuses the layout):
// EmuVirtualSharedState, its consumer statistics, and the "a host has
// this open" event whose existence is the liveness test.
#define EMUSBK_VIRTUAL_STATE_MAP_FMT_A   "Local\\emusbk_virtual_state_v3_%08x"
#define EMUSBK_VIRTUAL_STATE_MAP_FMT_W  L"Local\\emusbk_virtual_state_v3_%08x"
#define EMUSBK_VIRTUAL_STATS_MAP_FMT_A   "Local\\emusbk_virtual_stats_%08x"
// A producer's pace, written by its consumer (EmuVirtualPace).
// v2: the block grew (cblock, need) before it was ever released; a DAW
// still holding the test build's DLL must not share a section of the old
// size with a new one.
#define EMUSBK_VIRTUAL_PACE_MAP_FMT_A    "Local\\emusbk_virtual_pace_v2_%08x"
#define EMUSBK_VIRTUAL_PACE_EVT_FMT_A    "Local\\emusbk_virtual_pace_evt_v2_%08x"
#define EMUSBK_VIRTUAL_OPEN_EVT_FMT_A    "Local\\emusbk_virtual_open_v1_%08x"
// Rule A (CLAUDE2.md): a HOST has this box's own ASIO entry open. Over the
// box's identity hash - the hash in its hw_ key. Created by a box entry's
// instance a host opened, from init() until the instance goes; its
// EXISTENCE is the signal, it is never set. Dies with the host's process,
// so a crashed DAW leaves nothing. The hub (rule A step 3) yields the box
// while it exists - tested by open-and-close, never held.
#define EMUSBK_BOX_HELD_EVT_FMT_A        "Local\\emusbk_box_held_v1_%08x"
// The box's FIRMWARE IS BEING UPDATED (windows/panel/emusbk_fwflash.cpp),
// over the same hash. Created by the hub service for the flash's whole
// length, existence the signal as above. Unlike the host's event above,
// nothing outranks it: a host's own entry refuses the box while it exists
// (EmuBoxFwBusyHash), because a stream opened mid-flash would send its alt
// setting and rate to a box that is in its bootloader.
#define EMUSBK_BOX_FWBUSY_EVT_FMT_A      "Local\\emusbk_box_fwbusy_v1_%08x"
// One DIRECTION of a box is STREAMING, at this rate: the hash of the box's
// interface path, the USB interface (1 playback, 2 capture), the rate id.
// Created by the engine for as long as its URB loop runs, existence the
// signal as above. The engine that opens the other direction asks it, so as
// not to send the rate again (RateHeldByOther, emusbk_engine.c) - across
// processes, because a virtual's direct route plays from the DAW while the
// hub service records.
#define EMUSBK_BOX_STREAM_EVT_FMT_A      "Local\\emusbk_box_stream_v1_%08x_%d_%d"
// Created by a hub that yields to a box's host, for its whole life. A
// host's start() waits, bounded, for the hub to let go of a box only while
// this exists: against a hub that never yields, the wait would only delay
// the same refusal.
#define EMUSBK_HUB_YIELDS_EVT_NAME_A     "Local\\emusbk_hub_yields_v1"
// (EMUSBK_AGG_NOSYNC_EVT_FMT_A is gone, 2026-11-19: the drift guard mutes
// the one member it catches instead of sending the aggregate to the software
// clock - EmuAggPairStats.out_muted.)
// The one model with an S/PDIF input, so the only one that can be clocked
// by another box. Hardware sync is for aggregates made of these alone.
#define EMUSBK_PID_0404                  0x3F04u
// The routing key of a hardware device, as the panel writes it and the
// DLL matches it: "hw_" + the hash of the instance id.
#define EMUSBK_HW_KEY_FMT_W             L"hw_%08x"

static __inline void EmuDeviceStateMapNameA(unsigned int hash, char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_DEVICE_STATE_MAP_FMT_A, hash);
}
static __inline void EmuHwKeyW(unsigned int hash, wchar_t* out, size_t cch) {
    swprintf(out, cch, EMUSBK_HW_KEY_FMT_W, hash);
}

// ---------------------------------------------------------------------
// Registry. Per-user configuration lives under HKCU; the slot tables
// the installer writes live under HKLM.
//
// Every path is one of the two roots plus its subkey, by literal
// concatenation, so each macro is a single string literal: usable in an
// initializer, as a format string, and joined to a site's own suffix
// (EMUSBK_REG_ROUTING_W L"\\%s"). The roots are spelled as the code has
// always spelled them - "Software" under HKCU, "SOFTWARE" under HKLM -
// which the registry ignores and the Mac and Linux settings layers both
// accept; kept so that converting a site changes no byte of the string.
// ---------------------------------------------------------------------
#define EMUSBK_REG_ROOT_W          L"Software\\emusbk"
#define EMUSBK_REG_ROUTING_W       EMUSBK_REG_ROOT_W L"\\Routing"
#define EMUSBK_REG_ROUTING_FMT_W   EMUSBK_REG_ROUTING_W L"\\%ls"
#define EMUSBK_REG_DEVICES_W       EMUSBK_REG_ROOT_W L"\\Devices"
#define EMUSBK_REG_DEVICES_FMT_W   EMUSBK_REG_DEVICES_W L"\\%ls"
#define EMUSBK_REG_MIXER_W         EMUSBK_REG_ROOT_W L"\\Mixer"
// MIRRORING (owner, 2026-10-30): every pair a route from the MIXER into an
// aggregate plays on - a DWORD bitmask per aggregate column (bit p = pair
// p), beside Mixer\SinkPair, which stays the one pair every other reader
// uses and is always the lowest ticked. No value = that pair alone.
#define EMUSBK_REG_SINKPAIRS_W     EMUSBK_REG_MIXER_W L"\\SinkPairs"
// OUTPUT DELAY (owner, 2026-10-30): per box, the mixer's audio to it held
// back (hub/emusbk_delay.h). Value `<hw_key>` = the APPLIED delay, DWORD
// microseconds (0..1500000) - all the hub reads. The panel's own state
// lives beside it: subkey `<hw_key>` (Mode, Value) and the values `Units`
// and `TempC10`; the model turns them into the applied figure.
#define EMUSBK_REG_OUTDELAY_W      EMUSBK_REG_ROOT_W L"\\OutputDelay"
#define EMUSBK_REG_AGGREGATES_W    EMUSBK_REG_ROOT_W L"\\Aggregates"
// VAUX (docs/vaux-plan.md): a subkey per Vaux, by name
// (EmuVauxSettingsKeyW), with the values below. An endpoint like a
// Vasio: its row is `<name>`, its column `vin_<name>`, and the hub's agent
// publishes what its far side's input sends into a ring named `<name>`.
// The Netpoints were the Vaux's first mode and kept their settings under
// `Netpoints` (EMUSBK_REG_VAUX_OLD_W) until 2026-12-05: VauxMigrate
// moves them here, renaming `NetpointN` to `VauxN`. `net_<name>`
// (EMUSBK_NET_COL_PREFIX_W) was the column-only stage 3's key: the model
// moves it to `vin_<name>`.
#define EMUSBK_REG_VAUX_W     EMUSBK_REG_ROOT_W L"\\Vaux"
#define EMUSBK_REG_VAUX_OLD_W EMUSBK_REG_ROOT_W L"\\Netpoints"
#define EMUSBK_NET_COL_PREFIX_W    L"net_"
#define EMUSBK_VAUX_HOST_W     L"Host"        // REG_SZ: an IPv4 address or a name
#define EMUSBK_VAUX_PORT_W     L"Port"        // DWORD, 0 = EMUNET_DEFAULT_PORT
#define EMUSBK_VAUX_ENDPOINT_W L"Endpoint"    // REG_SZ: the Netplay's OUTPUT id, "" = its default
#define EMUSBK_VAUX_EPNAME_W   L"EndpointName"// REG_SZ: that endpoint's name, for display only
#define EMUSBK_VAUX_LATENCY_W  L"LatencyMs"   // DWORD: the cushions (both ways), 0 = the default
#define EMUSBK_VAUX_INPUT_W    L"Input"       // REG_SZ: the Netplay's INPUT id, "" = its default
#define EMUSBK_VAUX_INNAME_W   L"InputName"   // REG_SZ: that input's name, for display only
// THE FAR SIDE (owner, 2026-12-05: one per Vaux). NETWORK: a Netplay on
// another computer, at Host:Port. LOCAL: an audio device of THIS computer,
// opened by the hub service itself - Endpoint and Input are then its own
// ids (the Netplay's id format: the device id, exclusive behind the
// prefix), Host and Port unused. Absent = network (every Vaux before it).
#define EMUSBK_VAUX_MODE_W         L"Mode"        // DWORD: EMUSBK_VAUX_MODE_*
#define EMUSBK_VAUX_MODE_NETWORK   0u
#define EMUSBK_VAUX_MODE_LOCAL     1u
// LISTEN (item 8, owner 2026-12-06, docs/vaux-plan.md decisions 8-9):
// another computer's hub connects to THIS one, its Vaux in network mode
// picking this Vaux by name from the list the hub's port offers. Host,
// Port, Endpoint and Input unused. The port and the allowed list are the
// hub's, ONE for all its listening Vauxes, as values on EMUSBK_REG_VAUX_W
// itself (beside the Vauxes' subkeys).
#define EMUSBK_VAUX_MODE_LISTEN    2u
// ListenPort absent or 0: EmuNetHubDefaultPort (net/emusbk_netplay_id.h) -
// 47000 like a Netplay, 47001 beside one that holds it (owner, 2026-12-07).
#define EMUSBK_VAUX_LISTEN_PORT_W    L"ListenPort"    // DWORD; absent or 0 = the default above
#define EMUSBK_VAUX_LISTEN_ALLOWED_W L"ListenAllowed" // REG_SZ: entries apart by commas (net/emusbk_netallow.h)
// What the Player offered when Find endpoints last asked (owner, 2026-12-01):
// kept with the Vaux, so its dialog lists them again when it opens;
// replaced by the next Find, gone with the Vaux. One record a line
// ("\n"), fields by tab: "<O|I><D|->", id, name - O an output, I an input,
// D the Player's system default. For display only: the hub never reads it.
#define EMUSBK_VAUX_KNOWN_W    L"KnownEndpoints"
#define EMUSBK_VAUX_KNOWNBY_W  L"KnownPlayer" // REG_SZ: "<its name>\t<its OS>"
// AN ENDPOINT'S OWN SETTINGS (owner, 2026-11-02): a subkey per Vasio or
// bridge, by name - what its settings page chooses. Absent = the defaults. Moved by a
// rename (VirtualRenameState), removed by a delete (VirtualPurgeRouting),
// saved and loaded by a preset (`epset`).
#define EMUSBK_REG_ENDPOINTS_W     EMUSBK_REG_ROOT_W L"\\Endpoints"
#define EMUSBK_REG_ENDPOINTS_FMT_W EMUSBK_REG_ENDPOINTS_W L"\\%ls"
#define EMUSBK_EP_BUFFER_MS_W      L"BufferMs"        // DWORD 2..64 ms (EMU_VBUF_MS_*); absent / 0 = the default
#define EMUSBK_EP_FORCE_BUFFER_W   L"ForceBufferSize" // DWORD 1 = offer that size only (as a box's page)
// A BRIDGE'S own (owner, 2026-12-05), in the same key: the cushions its
// settings page chooses, in whole ms; absent / 0 = Auto (measured on the
// stream, as before). Read live by its agent in the hub service. FREE, as
// the mixer's targets are: the only limit is the ring, which the agent
// applies at the running rate (half of it, less a period).
//   Playback   the speaker straight to an interface: the depth the route
//              primes to and its clock servo holds.
//   Recording  the mic, from whatever feeds it: the depth its cursor
//              holds behind that source.
#define EMUSBK_EP_PLAY_MS_W        L"PlaybackBufferMs"
#define EMUSBK_EP_REC_MS_W         L"RecordBufferMs"
// Half the ring at 44.1 kHz, the lowest rate: no rate holds more.
#define EMU_BRIDGE_BUF_MS_MAX      185u
#define EMUSBK_REG_ASIODECLINED_W  EMUSBK_REG_ROOT_W L"\\AsioDeclined"
// What the user renamed a box to, by hw_ key (REG_SZ). The control panel's
// alone: the hub, the ASIO driver and DAWs never read it.
#define EMUSBK_REG_DEVLABELS_W     EMUSBK_REG_ROOT_W L"\\DeviceLabels"
// Something a HOST hit on one of our ASIO entries - refused, lost while
// playing, or opened with a limit - for the control panel to say in a tray
// balloon: most hosts show a driver's message nowhere (an ASIO host logs
// "Could not initialize the driver" whatever the reason). REG_SZ under
// EMUSBK_REG_ROOT_W, written by the driver in the host's process
// (EmuHostNotice), and by the hub service for its own routes (the Mixer, a
// bridge: the program field is then "Mixer" or the bridge's name), all
// through EmuNoticePost (engine/emusbk_notice.h); taken - read, deleted - by
// the panel:
//
//   "<unix time>|<kind>|<subject>|<host exe>|<text>"
//
// kind: EMU_HOST_NOTICE_REFUSED / _LOST / _LIMITED. subject: a box's hw_
// key (the panel names the box as it shows it) or an endpoint's name.
// text: the message the host was given, the rest of the line. '|' is in
// none of the first four (a file name and an endpoint name both refuse
// it). The latest notice wins; the panel drops one older than a minute.
#define EMUSBK_REG_HOST_NOTICE_VALUE  L"HostNotice"
#define EMU_HOST_NOTICE_REFUSED  L'R'
#define EMU_HOST_NOTICE_LOST     L'L'
#define EMU_HOST_NOTICE_LIMITED  L'W'
// An aggregate's clock changed (hardware sync established / lost, a box's
// clock set for it or given back). Written by the hub service: subject = the
// aggregate's name, host exe = "emusbk".
#define EMU_HOST_NOTICE_CLOCK    L'C'
// The settings page's ONE attempt at a rate on External (the one-shot) was
// not tried, because something plays the box - a DAW, a route, the hub -
// and nothing re-rates a box under the stream that holds it. Written by
// the hub service's box thread: subject = the box's hw_ key, host exe =
// "emusbk".
#define EMU_HOST_NOTICE_RATE     L'T'
#define EMUSBK_REG_MACHINE_ROOT_W  L"SOFTWARE\\emusbk"
#define EMUSBK_REG_SLOTS_W         EMUSBK_REG_MACHINE_ROOT_W L"\\Slots"
#define EMUSBK_REG_VIRTUALSLOTS_W  EMUSBK_REG_MACHINE_ROOT_W L"\\VirtualSlots"

// A device's settings key: EMUSBK_REG_DEVICES_FMT_W over its instance id,
// with \ / : made _ and the id cut at 127 characters - the key the ASIO
// driver's m_settings_subkey names. (The model, the presets and the hub's
// captures each still build it by hand, the same way; new code uses this.)
static __inline void EmuDeviceSettingsKeyW(const wchar_t* instance_id,
                                           wchar_t* out, size_t cch) {
    wchar_t safe[128];
    size_t  n = 0;
    for (; instance_id && n < sizeof(safe) / sizeof(safe[0]) - 1 && instance_id[n]; n++) {
        wchar_t c = instance_id[n];
        if (c == L'\\' || c == L'/' || c == L':') c = L'_';
        safe[n] = c;
    }
    safe[n] = L'\0';
    swprintf(out, cch, EMUSBK_REG_DEVICES_FMT_W, safe);
}

// An AGGREGATE's settings key: EMUSBK_REG_AGGREGATES_W over its name, by the
// same sanitising rule - the key the aggregate's settings page reads and
// writes (EmuAsioDriver's m_settings_subkey in aggregate mode).
static __inline void EmuAggregateSettingsKeyW(const wchar_t* agg_name,
                                              wchar_t* out, size_t cch) {
    wchar_t safe[128];
    size_t  n = 0;
    for (; agg_name && n < sizeof(safe) / sizeof(safe[0]) - 1 && agg_name[n]; n++) {
        wchar_t c = agg_name[n];
        if (c == L'\\' || c == L'/' || c == L':') c = L'_';
        safe[n] = c;
    }
    safe[n] = L'\0';
    swprintf(out, cch, EMUSBK_REG_AGGREGATES_W L"\\%ls", safe);
}

// A VAUX's settings key: EMUSBK_REG_VAUX_W over its name, by the same
// sanitising rule. EmuVauxSettingsKeyUnderW: the same under another root
// (the migration reads the old one).
static __inline void EmuVauxSettingsKeyUnderW(const wchar_t* root, const wchar_t* name,
                                                  wchar_t* out, size_t cch) {
    wchar_t safe[128];
    size_t  n = 0;
    for (; name && n < sizeof(safe) / sizeof(safe[0]) - 1 && name[n]; n++) {
        wchar_t c = name[n];
        if (c == L'\\' || c == L'/' || c == L':') c = L'_';
        safe[n] = c;
    }
    safe[n] = L'\0';
    swprintf(out, cch, L"%ls\\%ls", root, safe);
}
static __inline void EmuVauxSettingsKeyW(const wchar_t* name,
                                             wchar_t* out, size_t cch) {
    EmuVauxSettingsKeyUnderW(EMUSBK_REG_VAUX_W, name, out, cch);
}

// ---------------------------------------------------------------------
// Rates and alternate settings.
//
// The E-mu USB descriptors number their alternate settings the same
// way on the playback interface (1) and the capture interface (2):
//
//   alts  1..8  two channels at 44.1 / 48 / 88.2 / 96 kHz, odd = 1 ms
//               (HS-4) polling, even = 0.5 ms (HS-3);
//   alts  9,10  two channels at 176.4 / 192 kHz, 0.5 ms only;
//   alts 11..14 four channels at 44.1 / 48 kHz, odd = 1 ms, even = 0.5 ms;
//   alts 15,16  four channels at 88.2 / 96 kHz, 0.5 ms only.
//
// There is no four-channel alt above 96 kHz: the per-microframe data
// would exceed 1024 bytes. A four-channel request up there is answered
// with the stereo alt and the caller is told so through the return
// value. The rate id is the EU 12 SET_CUR selector value.
// ---------------------------------------------------------------------
#define EMUSBK_RATE_COUNT 6
static const int EMUSBK_RATES[EMUSBK_RATE_COUNT] =
    { 44100, 48000, 88200, 96000, 176400, 192000 };

// Does FOUR-CHANNEL MODE exist at this rate? No above 96 kHz (above). The
// rule a box's ASIO entry accepts rates by and its settings page lists them
// by; an aggregate is not in that mode (every member opens stereo).
static __inline int EmuRateHasFourChannels(int rate_hz) {
    return rate_hz <= 96000;
}

// ---------------------------------------------------------------------
// WHAT A MODEL CAN DO. One table, because three control panels ask the
// same questions of it - which channel modes exist, whether there is a
// clock to select, which of the vendor controls this box actually has -
// and a panel that answers differently from another offers the user a
// control the hardware does not have, or hides one it does. Carved out
// of the ASIO driver 2026-09-15 when the Qt app needed the same answers.
//
// The vendor controls are per model and were each decoded on the wire;
// see docs/emu-control-surface.md. `supports_4ch_in` is not a typo of
// `supports_4ch`: the 0204 has four-channel OUTPUT alts but only two
// physical inputs, so its host-facing input count stays 2.
// ---------------------------------------------------------------------
typedef struct {
    unsigned int pid;
    int in_channels;            // base input count (stereo mode, every model)
    int default_out;
    int supports_4ch;           // the output can switch to four channels
    int supports_4ch_in;        // and so can the input (0404: ch 3-4 = S/PDIF in)
    int supports_multi_clock;   // a selectable clock source (EU 13 sel 0x02)
    int supports_soft_limit;    // the analog limiter (EU 15 sel 0x03)
    int supports_spdif_format;  // consumer / AES PRO (EU 14 sel 0x05)
    int supports_hp_source;     // headphone source (EU 14 sel 0x04)
} EmuDeviceCaps;

static const EmuDeviceCaps EMUSBK_DEVICE_CAPS[] = {
    /* pid      in  out  4ch  4in  clk  lim  spdif  hp */
    {  0x3F02u, 2,  2,   0,   0,   0,   0,   0,     0 },   /* 0202 USB      */
    {  0x3F0Au, 2,  2,   0,   0,   0,   0,   0,     0 },   /* Tracker Pre   */
    {  0x3F19u, 2,  2,   1,   0,   0,   0,   0,     1 },   /* 0204 USB      */
    {  0x3F04u, 2,  2,   1,   1,   1,   1,   1,     0 },   /* 0404 USB      */
};
#define EMUSBK_DEVICE_CAPS_COUNT \
    ((int)(sizeof(EMUSBK_DEVICE_CAPS) / sizeof(EMUSBK_DEVICE_CAPS[0])))

// The row for a PID, or NULL. Callers treat NULL as "stereo, nothing
// special", which is what an unknown E-mu box is until someone reads
// its descriptors.
static __inline const EmuDeviceCaps* EmuDeviceCapsForPid(unsigned int pid) {
    int i;
    for (i = 0; i < EMUSBK_DEVICE_CAPS_COUNT; i++) {
        if (EMUSBK_DEVICE_CAPS[i].pid == pid) return &EMUSBK_DEVICE_CAPS[i];
    }
    return 0;
}

// Two of the vendor controls only mean anything in FOUR-CHANNEL mode,
// and a panel that offers them in stereo offers a control that cannot
// do what its label says.
//
//   * The 0204's headphone source picks between Main Out 1/2 and Aux
//     3/4, and the Aux pair only carries anything when the device is
//     running four channels.
//   * The 0404's S/PDIF format describes channels 3-4, which ARE the
//     S/PDIF pair; in stereo mode nothing is fed to it.
//
// A panel that disables one of these should also put it back to its
// default (Main Out 1/2, consumer S/PDIF), so the stored value does not
// describe a mode the device is not in.
static __inline int EmuHpSourceApplies(const EmuDeviceCaps* caps, int channels) {
    return caps && caps->supports_hp_source && channels == 4;
}
static __inline int EmuSpdifFormatApplies(const EmuDeviceCaps* caps, int channels) {
    return caps && caps->supports_spdif_format && channels == 4;
}

// Is the 1 ms (HS-4) form impossible for this rate and channel count?
//
// HS-4 transacts once per millisecond, so the per-millisecond payload
// must fit one USB 2.0 high-speed isochronous microframe - 1024 bytes;
// this firmware uses no high-bandwidth multiplier. bytes/ms is
// rate_kHz * channels * 3 (24-bit), so:
//     2 ch / 96 kHz    =  576 -> HS-4 available
//     2 ch / 176.4 kHz = 1058 -> HS-3 forced
//     4 ch / 96 kHz    = 1152 -> HS-3 forced
// A panel that offers the poll choice where it cannot apply is offering
// a setting with no effect, which is why this is shared rather than
// re-derived per platform.
static __inline int EmuForcesHs3(int rate_hz, int channels) {
    return ((long long)rate_hz * channels * 3) > (1024LL * 1000);
}

// 0..5 for a supported rate, -1 otherwise.
static __inline int EmuRateId(int rate_hz) {
    int i;
    for (i = 0; i < EMUSBK_RATE_COUNT; i++) {
        if (EMUSBK_RATES[i] == rate_hz) return i;
    }
    return -1;
}

// IS THE BOX LOCKED TO ITS S/PDIF INPUT? The rule, in one place, for every
// reader - EmuBoxReadSpdif (engine/emusbk_boxctl.c, the hub service) and the
// ASIO driver's own watcher, which reads through a handle it already holds
// and so cannot call that. (linux/hubd's SpdifRead does not use it yet.)
//
// There is no lock bit (EU 14 sel 0x03 reads 0x01 in every state; see
// emusbk_boxctl.h). The receiver locks exactly when the incoming rate
// matches the box's own rate-id, so lock is that comparison:
//   detected_hz  - EU 14 sel 0x01, 0 = no signal
//   dev_ok       - whether the rate-id read (EU 12 sel 0x03) succeeded
//   dev_rate_id  - its BYTE 0: asked for more, this firmware pads with
//                  leftovers from its previous reply
// An unread rate-id is not a match: lock is never claimed on a guess.
static __inline int EmuSpdifLocked(unsigned detected_hz, int dev_ok,
                                   unsigned char dev_rate_id) {
    return (detected_hz != 0 && dev_ok &&
            EmuRateId((int)detected_hz) == (int)dev_rate_id) ? 1 : 0;
}

// WHO OWNS A BOX'S RATE - the rule, in one place (CLAUDE1.md, "Who owns the
// rate").
//
//   External clock AND LOCKED -> THE SOURCE. The detected rate, whatever is
//                                stored.
//   anything else             -> the stored setting.
//
// The stored `SampleRate` is the user's rate for INTERNAL. On External it
// is not an instruction: a box slaved to a 44.1 kHz source, opened at a
// stored 48000, loses lock the moment it streams. And the detected rate is
// never written INTO the store (owner's rule, 2026-09-22).
//
// THE GATE IS LOCK, not "a signal is present". Locked means the detected
// rate equals the box's own rate-id, so "use the detected rate when locked"
// is exactly "use what the box is running". Not locked, the source does not
// own the rate yet, and nothing here pretends it does.
static __inline int EmuEffectiveRateHz(int stored_hz, int clock_external,
                                       int locked, unsigned detected_hz) {
    if (clock_external && locked && detected_hz != 0 &&
        EmuRateId((int)detected_hz) >= 0) {
        return (int)detected_hz;
    }
    return stored_hz;
}

// THE RATE AN EXTERNALLY CLOCKED BOX DICTATES, or 0 when it dictates none:
// External was sent (clock_external), its S/PDIF input was read (spdif_read)
// and carries a supported rate, AND the box is LOCKED to it (EmuSpdifLocked:
// the box's own rate equals the input's). Lock only, not the Auto-sync
// setting (owner, 2026-09-28): a box that is not locked dictates nothing, and
// nothing may say it does. Getting it locked is the box's business - Auto-sync
// (the hub's BoxAutoSync for an idle box, a DAW's watcher) or the user's rate.
// The one test behind EmuBusRateFollow's input and an aggregate's clock
// master (emusbk_box_status_block.h, EmusbkBoxExternalHz).
static __inline int EmuExternalRateHz(int clock_external, int spdif_read,
                                      unsigned detected_hz, int locked) {
    return (clock_external && spdif_read && locked && detected_hz != 0 &&
            EmuRateId((int)detected_hz) >= 0) ? (int)detected_hz : 0;
}

// THE MIXER BUS FOLLOWS AN EXTERNALLY CLOCKED SINK (owner's rules,
// 2026-09-27). A box slaved to its S/PDIF input cannot be told its rate -
// opening it at the bus rate knocks it out of lock - so when a mixer sink is
// on External the bus runs at that sink's rate, and every other sink, input
// and consumer follows the bus as it already does. The user's stored Mixer
// Rate is never rewritten: it is what the bus returns to when no sink is
// slaved.
//
// `sink_ext_hz[i]`: sink i's detected S/PDIF rate if it is on External and
// LOCKED to it (EmuExternalRateHz) and that has held steady (the caller's
// stability window), else 0. Lock only (owner, 2026-09-28). The consequence:
// while the bus plays a box at another rate the box cannot lock, so the bus
// does not follow it; it follows once the box is locked - Auto-sync on an idle
// box (BoxAutoSync), or a source at the rate the box already runs.
//
// Sinks are taken in ROUTING order; the FIRST slaved one sets the rate. Any
// other slaved sink at a DIFFERENT rate cannot be obeyed at the same time: its
// bit is set in *conflict_mask (bit i = sink i) and the caller leaves it
// unrouted and says so. Returns the bus rate; *follow_idx is the sink it came
// from, -1 for the stored rate.
static __inline int EmuBusRateFollow(int stored_hz, const int* sink_ext_hz, int n_sinks,
                                     int* follow_idx, unsigned int* conflict_mask) {
    int i, rate = stored_hz, from = -1;
    unsigned int conflicts = 0;
    for (i = 0; i < n_sinks; i++) {
        const int hz = sink_ext_hz[i];
        if (hz <= 0 || EmuRateId(hz) < 0) continue;
        if (from < 0) {
            from = i;
            rate = hz;
        } else if (hz != rate && i < 32) {
            conflicts |= 1u << i;
        }
    }
    if (follow_idx)    *follow_idx    = from;
    if (conflict_mask) *conflict_mask = conflicts;
    return rate;
}

// THE LATENCY A HOST IS TOLD for a box streamed directly - ASIO getLatencies
// and the settings page's readout both come from here (one copy).
//
// MEASURED BY LOOPBACK 2026-09-26 on the 0404 (Line Out 1 -> Input 1,
// asiohost --loopback, which measures exactly the offset a DAW corrects with
// input + output latency). The old model reported the engine pipeline - the
// queued URBs, one millisecond each - on BOTH sides, and over-reported the
// round trip by 5-15 ms: recordings landed EARLY. The error was independent
// of buffer size (192/384/768 frames: 313-315) and grew by exactly one
// millisecond per queued URB (depth 4/8/16: 122/314/699 frames at 48 kHz).
// Queued OUT URBs hold audio waiting to go out, so they delay the output;
// queued IN URBs are empty buckets, and capture lands in the first of them,
// so they delay nothing. Hence:
//
//   out = buffer + pipeline                        (pipeline = URBs x 1 ms)
//   in  = buffer + 2 URBs (the capture FIFO's preroll) + the box's residual
//         + the FIFO's margin (EmuCaptureMarginFrames, since 2026-09-29)
//         + the capture phase of a buffer that is not whole URBs at the
//           48 kHz family (EmuCapturePhaseFrames, since 2026-11-01)
//
// The residual is what the measurement left once the pipeline was removed:
// converters, and the transfer fill our model does not see. A loopback gives
// the round-trip SUM only, so its split between in and out is not measured.
// The one share a datasheet fixes goes to the output: the DAC's filter group
// delay (EmuDeviceDacFrames); the rest sits on the input side. Moving it does
// not change the sum, which is all a recording's placement uses.
// Measured at 2-channel mode and the default 0.5 ms poll, on all four
// models (0404, Tracker Pre, 0204, and the 0202 since 2026-10-31: it takes
// the Tracker Pre's row, below); any other model gets 0.
//
// THE 1 MS ALTS COST 2 MS MORE (measured 2026-09-26, 0404, URB depth 8,
// both directions on the 1 ms alts): +89 / +97 / +177 / +188 frames at
// 44.1 / 48 / 88.2 / 96 kHz = 2.0 ms at every rate, where the 0.5 ms alts
// land within +-3 frames of the table. Before this term, a host on the 1 ms
// poll placed recordings 2 ms LATE. Which side it belongs to is not measured
// (a loopback gives the sum), so it sits with the rest of the residual.
// The Tracker Pre shows the same +2 ms (below).
// `alts_1ms` is EmuStreamsOn1msAlts. On the 0404 both directions follow the
// poll setting. The 0204's duplex override (1 ms playback, 0.5 ms capture at
// 44.1 / 88.2 k) is what its 0.5 ms figures were measured in, and its 1 ms
// form has its own table (below).
static __inline long EmuDeviceResidualFrames(unsigned int pid, int rate_hz, int alts_1ms) {
    if (pid == 0x3F04u) {                          // 0404 USB
        long r;
        switch (rate_hz) {
            case 44100:  r = 112; break;           // 2.54 ms
            case 48000:  r = 70;  break;           // 1.46 ms
            case 88200:  r = 146; break;           // 1.66 ms
            case 96000:  r = 60;  break;           // 0.63 ms
            case 176400: r = 207; break;           // 1.17 ms
            case 192000: r = 34;  break;           // 0.18 ms
            default:     return 0;
        }
        if (alts_1ms) r += 2L * ((long)rate_hz / 1000);   // + 2 ms
        return r;
    }
    // Tracker Pre, measured 2026-09-26 (Line Out L -> Input 1, every rate
    // repeatable to +-2 frames, input 2's crosstalk finding the same lag).
    // The 0404's sibling (both CA0189): the same form, exactly - 70 samples
    // of converters + 0.68 ms (44.1 family) / -0.27 ms (48 family) predicts
    // all six to 1 frame - and the same +2 ms on the 1 ms alts (+89 / +96 /
    // +174 / +190 frames at 44.1-96 k). The correlation is weak (0.17-0.38,
    // the input stage spreads the response); the lag is not. DAC split:
    // CS4392, EmuDeviceDacFrames.
    //
    // THE 0202 TAKES THIS ROW (measured 2026-10-31, Line Out L/R -> Inputs
    // L/R, asiohost --loopback --lb-separate, two starts per rate, the 0202
    // reporting 0 residual): 101/99, 55/63, 128/126, 42/44, 194/190, 17/17
    // at 44.1-192 k against 100 / 57 / 130 / 44 / 190 / 19 here, and on the
    // 1 ms alts +88 / +97 / +174 / +189 over its 0.5 ms figures - this row's
    // +2 ms to the frame. Its descriptors are the Tracker Pre's (CA0189, the
    // same CS4392), and it has no preamp - the residual is the converters'
    // and the box's transfer handling, not the analog stages. Correlation
    // 0.79-0.95, both inputs on the same lag.
    if (pid == 0x3F0Au || pid == 0x3F02u) {        // Tracker Pre, 0202 USB
        long r;
        switch (rate_hz) {
            case 44100:  r = 100; break;           // 2.27 ms
            case 48000:  r = 57;  break;           // 1.19 ms
            case 88200:  r = 130; break;           // 1.47 ms
            case 96000:  r = 44;  break;           // 0.46 ms
            case 176400: r = 190; break;           // 1.08 ms
            case 192000: r = 19;  break;           // 0.10 ms
            default:     return 0;
        }
        if (alts_1ms) r += 2L * ((long)rate_hz / 1000);   // + 2 ms
        return r;
    }
    // 0204 USB, measured 2026-09-26 (Line Out L -> Input 1, 0.5 ms poll,
    // URB depth 8, the median of 3-5 starts). At 44.1 / 88.2 kHz the
    // playback runs its 1 ms alt (EmuHs3StallsCapture - always so in duplex,
    // which is the only time an input latency is used), and the figure
    // includes that. It does NOT fit the 0404's converters-plus-time form:
    // 48 / 96 fit ~84 samples + 1.3 ms, the quad rates sit far above it. The
    // quad rates also vary per start (176.4 k: 417-490, twice +1703; 192 k:
    // 511-594). The vendor's 0202 row (62/55/51 samples round trip) does
    // not match.
    //
    // THE 1 MS FORM (both directions on the 1 ms alts, the user's poll at
    // 1 ms), measured 2026-09-27 by the panel's "Calibrate latency" on the
    // same unit (3 starts within 0-6 frames each): 330 / 309 / 579 / 533 at
    // 44.1 / 48 / 88.2 / 96 k - 2.7 to 3.4 ms over the 0.5 ms figures, more
    // than the CA0189 boxes' flat +2 ms, so a table and not a term.
    // 176.4 / 192 k have no 1 ms alt.
    //
    // NOT AT 44.1 / 88.2 k ANY MORE (2026-10-27): the capture there never
    // takes 1 ms (EmuCapturePrefer1ms), so a 1 ms setting runs exactly what
    // the 0.5 ms one runs in duplex - playback on 1 ms, capture on 0.5 ms -
    // and the 0.5 ms figure, measured in that form, is the true one. The
    // 330 / 579 below were the both-1 ms pair the rule now refuses.
    if (pid == 0x3F19u) {                          // 0204 USB
        if (alts_1ms && (rate_hz % 1000) == 0) {
            switch (rate_hz) {
                case 44100: return 330;            // 7.48 ms
                case 48000: return 309;            // 6.44 ms
                case 88200: return 579;            // 6.56 ms
                case 96000: return 533;            // 5.55 ms
                default:    break;                 // no 1 ms form: as 0.5 ms
            }
        }
        switch (rate_hz) {
            case 44100:  return 210;               // 4.76 ms
            case 48000:  return 147;               // 3.06 ms
            case 88200:  return 337;               // 3.82 ms
            case 96000:  return 208;               // 2.17 ms
            case 176400: return 485;               // 2.75 ms
            case 192000: return 513;               // 2.67 ms
            default:     return 0;
        }
    }
    return 0;
}

// The ENGINE SETTINGS a box's or an aggregate's page stores (UrbsInFlight,
// UsbPollModeUs): what every open of the box obeys, whoever opens it -
// engine/emusbk_engine_settings.h. The URB range is the engine's own clamp.
#define EMU_URBS_DEFAULT  8
#define EMU_URBS_MIN      2
#define EMU_URBS_MAX      32
#define EMU_POLL_US_05    500      // 0.5 ms (HS-3 alts)
#define EMU_POLL_US_1     1000     // 1 ms   (HS-4 alts)
#define EMU_POLL_US_DEFAULT EMU_POLL_US_05

// Does a stream run on the 1 ms (HS-4) alts? The user's poll choice, unless
// the rate and channel count leave only the 0.5 ms form (EmuForcesHs3).
static __inline int EmuStreamsOn1msAlts(int user_prefer_1ms, int rate_hz, int channels) {
    return user_prefer_1ms && !EmuForcesHs3(rate_hz, channels);
}

// The DAC's digital-filter group delay, in frames: the part of the residual
// that is OUTPUT latency by datasheet. 0404: AKM AK4396, GD = 28/fs in the
// normal, double and quad speed modes alike (sharp and slow roll-off). Its
// ADC, the AK5385A, is 43.2/43.1/38.2 per fs; ADC + DAC = 71/71/66 frames
// against the 75-81 an analog-minus-S/PDIF loopback measured (2026-09-26),
// the rest being the analog stages.
//
// 0204: the same AK4396 (E-MU's own 0204 technical specifications: "A/D
// converter: AK5385, D/A converter: AK4396"), so the same 28.
//
// Tracker Pre: Cirrus Logic CS4392 (ADC AK5385), from a published chip list
// rather than E-MU, so the weaker source. CS4392 datasheet, the default fast
// roll-off filter: GD = 12 / 4.6 / 4.7 per fs in single / double / quad
// speed (the slow filter, 6.5 / 3.9 / 4.2, exists only when the chip is
// configured over its control port). Speed mode by rate: up to 50 kHz
// single, up to 100 kHz double, above that quad.
//
// 0202: the same CS4392, from E-MU's own 0202 owner's manual (technical
// specifications) - a stronger source than the Tracker Pre's.
//
// A model whose chips are not confirmed gets 0, and the whole residual
// stays on the input side.
static __inline long EmuDeviceDacFrames(unsigned int pid, int rate_hz) {
    if (pid == 0x3F04u) return 28;                 // 0404 USB: AK4396
    if (pid == 0x3F19u) return 28;                 // 0204 USB: AK4396
    if (pid == 0x3F0Au || pid == 0x3F02u) {        // Tracker Pre, 0202 USB: CS4392
        if (rate_hz <= 50000)  return 12;
        if (rate_hz <= 100000) return 5;           // 4.6
        return 5;                                  // 4.7
    }
    return 0;
}

// A UNIT'S OWN CALIBRATION (2026-09-26). The table above is per model; the
// panel's "Calibrate latency" loops a unit's own Line Out into its Input and
// stores what that unit measured, per rate and per poll form, in the unit's
// settings key (so a second box of the same model keeps its own figures).
// When present it replaces the table's residual; the DAC split still applies.
// One value per (rate, poll form), named by EmuLatencyCalValueName, holding
// the residual in frames as a signed 32-bit DWORD. Absent = not calibrated.
#define EMU_LATENCY_CAL_NONE (-2147483647L - 1)

// "LatencyCal44100_05ms" / "LatencyCal44100_1ms". `out` must hold 32.
static __inline void EmuLatencyCalValueName(wchar_t* out, int rate_hz, int alts_1ms) {
    const wchar_t* head = L"LatencyCal";
    const wchar_t* tail = alts_1ms ? L"_1ms" : L"_05ms";
    wchar_t digits[12];
    int n = 0, i = 0, o = 0;
    unsigned int r = rate_hz > 0 ? (unsigned int)rate_hz : 0u;
    do { digits[n++] = (wchar_t)(L'0' + (r % 10u)); r /= 10u; } while (r && n < 11);
    for (i = 0; head[i]; i++) out[o++] = head[i];
    while (n > 0) out[o++] = digits[--n];
    for (i = 0; tail[i]; i++) out[o++] = tail[i];
    out[o] = L'\0';
}

// A stored value is only used when it is plausible: between -10 ms and
// +50 ms of residual. Anything outside is a corrupt or foreign value, and
// the table is the safer answer.
static __inline long EmuLatencyCalFromStored(unsigned long stored, int rate_hz) {
    const long v = (long)(int)(unsigned int)stored;       // signed 32-bit
    const long ms = rate_hz > 0 ? (long)rate_hz / 1000 : 1;
    if (v < -10 * ms || v > 50 * ms) return EMU_LATENCY_CAL_NONE;
    return v;
}

// THE CAPTURE FIFO'S MARGIN - part of a direct duplex stream's input latency,
// so ONE fact: the ASIO driver's drain builds it, and EmuHwLatencyFrames
// reports it.
//
// Measured 2026-09-29 (0404, 48 kHz loopback, the driver's own per-second
// FIFO report): the capture delivered exactly what the host drained - no
// drift - but at every drain the FIFO held EXACTLY one host buffer, never
// more. A stream starts with its playback running before capture packets
// arrive, the first drains pad, and that start-up padding settles the FIFO
// at "just enough" - whatever was seeded before start is swallowed by it.
// The box's capture packets vary by a frame or two, so with no margin every
// such dip padded 1-2 frames, and every pad delayed the recording for good:
// the zero runs in a recording, and the lag walking later by up to a
// millisecond over a stream's first minutes.
//
// So the margin is built AFTER capture is live: for the first half second
// of drains once capture data is there, the drain leaves this many frames in
// the FIFO - padding with silence where the stream is starting anyway - and
// from then on the FIFO's low point is a buffer plus this. Sized in TIME,
// the same at every rate.
#define EMU_CAPTURE_MARGIN_MS 2

static __inline long EmuCaptureMarginFrames(int rate_hz) {
    long urb_frames = (long)rate_hz / 1000;        // one URB = one millisecond
    if (urb_frames < 1) urb_frames = 1;
    return (long)EMU_CAPTURE_MARGIN_MS * urb_frames;
}

// THE CAPTURE PHASE: input latency a buffer that is not a whole number of
// URBs adds at the 48 kHz family. Capture lands in the FIFO in whole-URB
// lumps, and the host drains it once per buffer; the start-up settles the
// FIFO so that the WORST drain has just enough (see the margin above). With
// whole-URB buffers every drain falls at the same point after a lump, so
// there is no worst; with any other size the drains walk across the lumps,
// and the deficit at the worst one - URB - gcd(buffer, URB) frames - is
// held in the FIFO for good. Measured 2026-11-01 (0202 loopback): 32 frames
// unreported at 48k with 64/128/256-frame buffers, 62-64 at 96k with
// 128/256/512, 124-126 at 192k with 256/512/1024 - this formula's 32 / 64 /
// 128. Not at the 44.1 kHz family: its URBs alternate (44/45 …), so no
// buffer ever lines up and the model's measured residuals already hold it
// (0..2 frames unreported there at any size).
static __inline long EmuCapturePhaseFrames(int rate_hz, long buffer_frames) {
    long urb = (long)rate_hz / 1000;
    long a, b;
    if (urb < 1 || (rate_hz % 1000) != 0 || buffer_frames <= 0) return 0;
    if (buffer_frames % urb == 0) return 0;
    a = buffer_frames;
    b = urb;
    while (b != 0) { long t = a % b; a = b; b = t; }   // a = gcd(buffer, urb)
    return urb - a;
}

// `cal_residual`: the unit's calibration for this rate and poll form, or
// EMU_LATENCY_CAL_NONE for the model's table.
static __inline void EmuHwLatencyFrames(unsigned int pid, int rate_hz, int alts_1ms,
                                        long cal_residual,
                                        long buffer_frames, long pipeline_frames,
                                        long* in_frames, long* out_frames) {
    long urb_frames = (long)rate_hz / 1000;        // one URB = one millisecond
    long residual   = (cal_residual != EMU_LATENCY_CAL_NONE)
                    ? cal_residual
                    : EmuDeviceResidualFrames(pid, rate_hz, alts_1ms);
    long dac        = EmuDeviceDacFrames(pid, rate_hz);
    if (urb_frames < 1) urb_frames = 1;
    if (dac > residual) dac = residual;            // never move more than was measured
    if (dac < 0) dac = 0;                          // ...nor a negative share
    *out_frames = buffer_frames + pipeline_frames + dac;
    *in_frames  = buffer_frames + 2 * urb_frames + EmuCaptureMarginFrames(rate_hz)
                + EmuCapturePhaseFrames(rate_hz, buffer_frames)
                + residual - dac;
}

// An aggregate's input cushion on the SOFTWARE clock, in HOST BUFFERS.
//
// THREE, not the two every other consumer here uses, and the difference
// was measured rather than chosen. The aligned-capture stage moves
// whatever the device has delivered every couple of milliseconds, so the
// ring fills in USB-sized lumps against a period several times longer -
// the arrival jitter is much coarser than a virtual endpoint's, whose
// producer hands over one whole period at a time. At two buffers the age
// dipped to ~396 frames against a 256-frame period and starved three times
// in four and a half minutes; the trim cannot help, because a servo with a
// 16 s time constant is deliberately far slower than the disturbance.
//
// SHARED BY BOTH SIDES ON PURPOSE. The endpoint snaps its cursor here and
// the hub's servo holds the age at the same figure; if the two disagreed
// the loop would spend forever pulling against the snap.
#define EMU_AGG_CUSHION_BUFFERS  3

// ---------------------------------------------------------------------
// THE HUB'S SIZING RULES, here rather than in the hub (2026-10-22): an
// aggregate's latency is built from them, and the driver and the panel
// compute that latency too. One copy, or the three drift apart - which is
// exactly how the panel came to show 32 / 40 ms after the driver moved.
// ---------------------------------------------------------------------

// The hub's mixing period: ~5.3 ms at every rate.
#define EMUSBK_HUB_BUS_PERIOD 256

static __inline long EmuHubPeriodForRate(int rate_hz) {
    if (rate_hz > 96000) return EMUSBK_HUB_BUS_PERIOD * 4;   // 176.4 / 192
    if (rate_hz > 48000) return EMUSBK_HUB_BUS_PERIOD * 2;   // 88.2 / 96
    return EMUSBK_HUB_BUS_PERIOD;
}

// A user's buffer target (Mixer\InCushionFrames / OutCushionFrames - the
// Mixer tab's Buffer targets): one of the panel's choices, or 0 = Auto for
// anything else, unreadable or out of range included.
static __inline long EmuCushionOverride(unsigned long v) {
    return (v == 256ul || v == 512ul || v == 768ul || v == 1024ul) ? (long)v : 0L;
}

// (EmuDestCushionFrames and EmuAggLatencyFrames, which need the ring's size,
// follow EmuVirtualSharedState below.)

// ...and never under this much TIME on the software clock (owner,
// 2026-10-27). Three 1 ms buffers are 3 ms, and the aligned capture arrives
// in lumps of a couple of milliseconds: measured at 176.4 / 176 and 192 /
// 192, the inputs ran dry together about every 7 s, where 2 ms buffers
// (~6 ms) never did. Only buffers under 2 ms move.
#define EMU_AGG_SOFT_IN_MIN_MS  6

// AN AGGREGATE MEMBER'S INPUT AGE, in frames: what the endpoint places each
// cursor at and holds it to (CapTarget), and what the hub's capture servo
// holds it at (HubAggCapServo) - one copy for both. On the SOFTWARE clock,
// EMU_AGG_CUSHION_BUFFERS host buffers - the room its servo was measured to
// need - and at least EMU_AGG_SOFT_IN_MIN_MS. HARDWARE-SYNCED, the master's
// own latency: one buffer, the bare driver's FIFO margin and half a
// transfer (2026-10-22).
static __inline unsigned long EmuAggInputAge(int synced, int rate_hz,
                                             unsigned long buffer_frames) {
    unsigned long urb = rate_hz >= 1000 ? (unsigned long)rate_hz / 1000ul : 1ul;
    unsigned long age;
    if (synced) {
        return buffer_frames + (unsigned long)EmuCaptureMarginFrames(rate_hz) + urb / 2ul;
    }
    age = EMU_AGG_CUSHION_BUFFERS * buffer_frames;
    if (age < urb * EMU_AGG_SOFT_IN_MIN_MS) age = urb * EMU_AGG_SOFT_IN_MIN_MS;
    return age;
}

// AN AGGREGATE MEMBER'S OUTPUT LEAD, in frames: how far behind the host's
// production in time the hub places it (HubDestTimedRpos). HARDWARE-SYNCED,
// the bare driver's: two host periods - one to render, as its double buffer
// gives - plus the one transfer the bypass stages. On the SOFTWARE clock,
// the destination cushion plus half a host period, the margin the old
// frame-only placement had on average.
//
// NEVER UNDER ONE HOST PERIOD AND THREE TRANSFERS (owner, 2026-10-27 for
// 44.1 / 88.2; every rate 2026-10-29). The endpoint is clocked by the
// MASTER's transfers (EmuAggClock) and fires a period at the transfer that
// carries its count past a period boundary - up to a transfer after the
// boundary itself. Where that lateness sits slides whenever a transfer
// carries a frame more or less than nominal: at 44.1 / 88.2 every transfer
// does (44 or 45 frames, 88 or 89), a full millisecond about twice a second;
// at 48 / 96 the master's feedback does it for its crystal against the USB
// clock (measured 2026-10-29: ~21 ppm, a 23-frame packet about once a
// second, the firing a whole transfer later about every 100 s). No frame is
// skipped - the margins move, not the audio - and the master never notices,
// but a synced SLAVE does: at a 1 ms buffer the two-period lead left it
// short at the worst point - measured, a single underrun on the slave every
// ~15 s at 44.1 / 44, and at 48 / 48 an underrun at the slip in 3 runs of 4.
// For every member, not the slave alone: under sync the members are aligned
// by an equal lead and nothing else, so a deeper slave would play 1 ms late
// for good. Only a ONE-TRANSFER buffer moves, by one transfer (48 / 48:
// 144 -> 192, 44.1 / 44: 132 -> 176); from two transfers a period up, the
// two-period lead is already the larger. AN AGGREGATE'S RULE ONLY: a box's
// own entry plays its transfers itself and never passes through here.
static __inline unsigned long EmuAggOutputLead(int synced, int rate_hz,
                                               unsigned long host_period,
                                               unsigned long cushion) {
    unsigned long urb = rate_hz >= 1000 ? (unsigned long)rate_hz / 1000ul : 1ul;
    if (synced) {
        unsigned long lead = 2ul * host_period + urb;
        if (lead < host_period + 3ul * urb) lead = host_period + 3ul * urb;
        return lead;
    }
    return cushion + host_period / 2ul;
}

// THE 0204 STOPS ITS CAPTURE STREAM when its playback runs a 0.5 ms alt
// at a fractional rate. Measured 2026-09-13 (windows/tools/smoke, one
// process per direction, engine only): at 44.1 kHz with playback on
// alt 2 the capture went empty every 15-30 s - clean URBs, zero-length
// packets, one status error at the transition - and with the playback
// feedback-synced it often stayed empty through pipe resets and alt
// cycles; at 88.2 kHz on alt 6 the same, less often. Every other cell
// was clean over 60 s runs: capture alone (3/3), 48 kHz on the 0.5 ms
// alts (4/4), 44.1 kHz with playback on the 1 ms alt 1 (4/4), and the
// Tracker Pre at 44.1 kHz on alt 2 (3/3). So on the 0204 the 1 ms
// PLAYBACK alt is the rule at 44.1 and 88.2 kHz; 176.4 kHz has no 1 ms
// alt and keeps the engine's chain cure as its only remedy. The CAPTURE
// stays on its 0.5 ms alt: with both directions on the 1 ms alts the box
// returned paired IN URB failures (error 31, two slots apart) every few
// seconds, in the hub and engine-only alike (2026-09-14), and 1 ms
// playback with 0.5 ms capture was clean in every trial. Every PLAYBACK
// alt picker - the DLL's, the hub's pump and destinations, the virtual's
// direct route, the Linux daemon's - applies it through
// EmuPlaybackPrefer1ms, and ONLY WHILE THE BOX IS IN DUPLEX: a playback
// alone keeps the user's poll mode (the stall needs the capture stream).
// Every CAPTURE picker applies the other half, EmuCapturePrefer1ms below.
// The 0202 is untested; the Tracker Pre and the 0404 (the CA0189 boxes) are
// not affected.
static __inline int EmuHs3StallsCapture(unsigned int pid, int rate_hz) {
    return pid == 0x3F19u && (rate_hz % 1000) != 0;
}

// The 1 ms preference for a PLAYBACK open: the user's, or the rule above
// when `duplex` - the other direction is open or about to be (the DLL:
// inputs created; the hub: a capture row wanted on the box; a virtual's
// direct route: the hub's claim on the box).
//
// NEVER 1 WHERE NO 1 MS ALT EXISTS (EmuForcesHs3, hence `channels`, the count
// the open asks for). The pickers never opened a wrong alt over it, but the
// supervisor and the virtuals compare this answer with the one a running
// stream opened with: a 0204 playing at 176.4 kHz was re-opened, on the alt
// it had, each time a recording joined or left - a hole of 80-105 ms
// (measured 2026-12-21). 88.2 kHz with four channels is the same case.
static __inline int EmuPlaybackPrefer1ms(unsigned int pid, int rate_hz, int channels,
                                         int user_prefer_1ms, int duplex) {
    return (user_prefer_1ms || (duplex && EmuHs3StallsCapture(pid, rate_hz))) &&
           !EmuForcesHs3(rate_hz, channels);
}

// The 1 ms preference for a CAPTURE open: the user's poll setting, except on
// the box above at its fractional rates, where a 1 ms capture is never
// taken. Both forms of it were measured bad there (2026-09-14): with a 1 ms
// playback, paired IN URB failures every few seconds; with a 0.5 ms one,
// 430-450 IN errors a minute. A capture on its own at 1 ms was never
// measured, and a capture is opened without knowing whether a playback will
// join it, so the rule does not ask. Input latency is not what the poll buys
// here either: queued IN URBs delay nothing (EmuHwLatencyFrames).
static __inline int EmuCapturePrefer1ms(unsigned int pid, int rate_hz,
                                        int user_prefer_1ms) {
    return user_prefer_1ms && !EmuHs3StallsCapture(pid, rate_hz);
}

// Pick the alt for `rate_hz` and `channels` (2 or 4), preferring the
// 1 ms variant when `prefer_1ms` and one exists. An unsupported rate
// falls back to 48 kHz, as every caller did. Returns the channel count
// actually chosen: 4 becomes 2 above 96 kHz.
static __inline int EmuPickAlt(int rate_hz, int channels, int prefer_1ms,
                               unsigned char* alt, int* rate_id) {
    int id = EmuRateId(rate_hz);
    if (id < 0) id = 1;                             // 48 kHz fallback
    if (channels == 4 && id <= 3) {
        if (id <= 1) {                              // 44.1 / 48: 11..14
            *alt = (unsigned char)(11 + id * 2 + (prefer_1ms ? 0 : 1));
        } else {                                    // 88.2 / 96: 15, 16
            *alt = (unsigned char)(15 + (id - 2));
        }
        *rate_id = id;
        return 4;
    }
    if (id <= 3) {                                  // 1..8
        *alt = (unsigned char)(1 + id * 2 + (prefer_1ms ? 0 : 1));
    } else {                                        // 9, 10
        *alt = (unsigned char)(9 + (id - 4));
    }
    *rate_id = id;
    return 2;
}

// ---------------------------------------------------------------------
// Per hardware device: live state published by whichever DLL instance
// owns the device, read by the panel and by other instances.
//
// Backed by a named section so that a host which loads the DLL twice
// (an ASIO host does: once to stream, once for the control panel) still
// sees one set of flags. Control fields are LONGs written with
// Interlocked* operations.
// ---------------------------------------------------------------------
typedef struct EmuSharedState {
    volatile LONG streaming;        // 1 = some instance has called start()
    volatile LONG buffers_created;  // 1 = some instance has buffers
    volatile LONG buffer_frames;    // ASIO buffer size currently in use
    volatile LONG sample_rate;      // Sample rate currently in use
    volatile LONG device_lost;      // 1 = engine reported device disappeared
    volatile LONG dropout_count;    // accumulated URB-error count across sessions
    volatile LONG host_overrode_buffer; // 1 = host's createBuffers passed a size
                                        // different from our preferredSize, so the
                                        // panel buffer combo locks. 0 = host accepted
                                        // our default, so the user can still pick.
    volatile LONG owner_pid;        // PID of the process whose start() most
                                    // recently claimed the device, or 0 when
                                    // idle. The panel resolves it to a process
                                    // name for its "In use by" column. Cleared
                                    // in stop() and the driver destructor.
    // APPEND ONLY BELOW.
    volatile LONG capture_fallback; // 1 = start() got ERROR_SHARING_VIOLATION on
                                    // the capture interface and continued
                                    // PLAYBACK-ONLY, so the host's input
                                    // channels exist but are permanently
                                    // silent. Without this the condition is
                                    // invisible: start() returns success, so
                                    // no host ever calls getErrorMessage().
                                    // Cleared when capture opens normally
                                    // and in stop().
    volatile LONG hub_claim;        // 1 = the ROUTING HUB holds this device (the
                                    // panel's mixer pump and/or its capture
                                    // engine), 0 = free or held by an ordinary
                                    // host. owner_pid says WHICH process, not
                                    // what kind, and the two want opposite
                                    // treatment: a device the hub owns is not
                                    // shareable at all, whereas another DAW
                                    // owning only the capture interface still
                                    // leaves playback usable. Refcounted with
                                    // the hub's own claim slots, so it clears
                                    // on the LAST release.
} EmuSharedState;

// ---------------------------------------------------------------------
// Per virtual endpoint (and per hardware capture ring, same layout):
// control fields plus the BROADCAST audio ring.
//
// The owner publishes each completed output half into `ring` as
// interleaved int32 frames and then advances `ring_wpos` (total frames
// produced, mod 2^32). Consumers keep private read cursors and trail
// it; nothing in the block tracks readers, so any number can tap one
// source. A consumer detects a lap or a restart by
// `wpos - cursor > EMU_VRING_FRAMES` (unsigned) and resnaps.
// ---------------------------------------------------------------------
#define EMU_VRING_FRAMES   16384   // ring capacity in frames (power of 2)
#define EMU_VRING_CHANNELS 2       // interleaved channels per frame (stereo)

typedef struct EmuVirtualSharedState {
    volatile LONG sample_rate;      // Hz; 0 = no host has set a rate yet
    volatile LONG streaming;        // 1 = the owning host has start()'d
    volatile LONG buffer_frames;    // host's createBuffers size (0 = none)
    volatile LONG owner_pid;        // STREAM CLAIM: pid of the one driver
                                    // instance allowed to publish; 0 = free.
                                    // Claimed by CAS in start(), released in
                                    // stop(). Without it a second instance in
                                    // the same host (a plugin's settings
                                    // panel) publishes into the same ring and
                                    // corrupts the stream.
    volatile LONG ring_wpos;        // total frames produced (mod 2^32); producer-only
    volatile LONG owner_cookie;     // disambiguates instances within ONE pid
    volatile LONG host_inputs;      // input channels the OWNING HOST asked for
                                    // in createBuffers; 0 = playback only. The
                                    // only way to tell "an app is monitoring
                                    // the mix" from "an app has the driver
                                    // open".
    volatile LONG open_pid;         // pid of an instance that has the endpoint
                                    // OPEN (as opposed to owner_pid, the stream
                                    // claim). Labels a row already known to be
                                    // live; liveness itself is the open event.
                                    // This consumed the last reserved word of
                                    // v2; v3 grew the struct and bumped the
                                    // mapping name with it.
    // THE COMMIT STAMP (v3, 2026-09-10). The QPC instant the frames up
    // to `ring_wpos` belong to, and how many the commit carried. A
    // consumer that servoes on its backlog needs them: the cursor alone
    // moves in whole periods and cannot show where inside a period the
    // producer's tick fell, which is exactly what clock drift moves
    // (the account is in asio/emusbk_servo.h). A paced producer stamps
    // the IDEAL time of its period so its scheduling jitter never
    // enters; a host-driven one stamps the moment it committed.
    // `ring_wseq` is the seqlock round the three: odd while a commit is
    // in progress, so a reader never pairs a cursor with the stamp of
    // the commit after it. Written only by EmuRingCommitAt, read only
    // by EmuRingReadHead (asio/emusbk_ring_io.h). Twelve LONGs before
    // the ring keep it 16-byte aligned; the LONGLONG sits at offset 32.
    volatile LONGLONG ring_wqpc;    // QPC of the last commit
    volatile LONG     ring_wperiod; // frames per commit (0 = unknown)
    volatile LONG     ring_wseq;    // commit sequence, odd = in progress
    LONG          ring[EMU_VRING_FRAMES * EMU_VRING_CHANNELS]; // interleaved int32
} EmuVirtualSharedState;

// A hub destination's cushion, in frames: the user's output target when one
// is set, else twice the producer's burst or the period, whichever is
// larger. Never under a period - a target below the starve threshold
// starves by construction - and never past a third of the ring less a
// period. `burst` is the producer's buffer at the bus rate. (One of the
// hub's sizing rules - see EmuHubPeriodForRate.)
static __inline unsigned long EmuDestCushionFrames(unsigned long burst, long period,
                                                   long out_override) {
    const unsigned long p    = period > 0 ? (unsigned long)period : 1ul;
    const unsigned long maxc = EMU_VRING_FRAMES / 3 - p;
    unsigned long c = (out_override > 0) ? (unsigned long)out_override
                                         : 2ul * (burst > p ? burst : p);
    if (c < p)    c = p;
    if (c > maxc) c = maxc;
    return c;
}

// The software clock's converter terms beyond its cushions, MEASURED
// (2026-10-22, separated-noise loopback, 0404s, 48 and 96 kHz, buffers 256 to
// 2048, each start flat within ~25 frames): the hub's mixing period - the
// servo holds its measure one period off - plus a fixed part, fitted as
// frames + time across the two rates (the two converters' filters, and the
// rest). +-0.5 ms; the 44.1 family and 176.4 / 192 were checked after.
#define EMU_AGG_SOFT_CONV_FRAMES  117
#define EMU_AGG_SOFT_CONV_US      750
// ...and the 44.1 kHz family reads this much LESS than the rule built on the
// bare box's figure: measured -0.80 ms at 44.1 and -1.0 ms at 88.2 (two
// buffers each, 2026-10-22). The bare table carries a ~1 ms family step that
// the box's own driver path pays and the hub's software path evidently does
// not; hardware sync, which follows the bare figure, measured no such
// offset at 88.2.
#define EMU_AGG_SOFT_FAM441_US   (-900)

// AN AGGREGATE'S LATENCY, in frames, through ONE MEMBER: what its driver
// reports to a host (AggregateEndpointDriver::getLatencies) and what the
// panel's aggregate row shows - one rule for both. The caller asks for each
// member and takes the worst: a host is told one figure for every pair, and
// reporting less than any member's truth lands that member's recordings late.
//
// Built on the BARE box's own figure (EmuHwLatencyFrames - its model `pid`,
// its calibration `cal`, and the engine settings the hub opens every member
// with, which are the AGGREGATE's: `urbs` in flight and `alts_1ms`, the
// EmuStreamsOn1msAlts of its poll setting; until 2026-10-27 the hub forced
// 8 URBs and 0.5 ms whatever the page said, and this rule assumed them):
// the aggregate replaces only the buffering either side, so
// its output is the bare one with the lead in place of the bare double
// buffer, and its input the bare one with the input age in place of the
// bare FIFO (buffer + margin + half a transfer).
//
// HARDWARE-SYNCED (`synced`) that comes out at the master's own figure,
// split one transfer towards the output; measured within a millisecond of a
// lone 0404. On the SOFTWARE clock the converters add EMU_AGG_SOFT_CONV_*
// and the hub period, measured. `out_override` is the user's output buffer
// target (EmuCushionOverride), which sets the software output cushion.
static __inline void EmuAggLatencyFrames(int synced, int rate_hz,
                                         long buffer_frames, unsigned int pid,
                                         long cal, long out_override,
                                         int urbs, int alts_1ms,
                                         long* in_frames, long* out_frames) {
    long urb = (long)rate_hz / 1000;
    long pipe, in_b = 0, out_b = 0, period, lead, age;
    if (urb < 1) urb = 1;
    if (urbs < EMU_URBS_MIN) urbs = EMU_URBS_MIN;   // the engine's own clamp
    pipe   = urb * (long)urbs;
    period = EmuHubPeriodForRate(rate_hz);
    EmuHwLatencyFrames(synced ? EMUSBK_PID_0404 : pid, rate_hz, alts_1ms, cal,
                       buffer_frames, pipe, &in_b, &out_b);
    lead = (long)EmuAggOutputLead(synced, rate_hz, (unsigned long)buffer_frames,
               EmuDestCushionFrames((unsigned long)buffer_frames, period, out_override));
    age  = (long)EmuAggInputAge(synced, rate_hz, (unsigned long)buffer_frames);
    *out_frames = out_b + lead - 2 * buffer_frames;
    *in_frames  = in_b + age - buffer_frames - EmuCaptureMarginFrames(rate_hz)
                - (3 * urb) / 2;
    if (!synced) {
        long conv = EMU_AGG_SOFT_CONV_FRAMES +
                    (long)(((long long)rate_hz * EMU_AGG_SOFT_CONV_US) / 1000000LL);
        if (rate_hz % 1000 != 0) {          // the 44.1 kHz family
            conv += (long)(((long long)rate_hz * EMU_AGG_SOFT_FAM441_US) / 1000000LL);
        }
        *out_frames += period + conv / 2;
        *in_frames  += conv - conv / 2;
    }
}

// Per-virtual naming helpers over the formats above: the hash of the
// virtual's verbatim name. Used by the virtual endpoint driver AND the
// hub, which probes member rings by name.
static __inline void EmuVirtualStateMapNameA(const wchar_t* name, char* out, size_t cch) {
    // v2: layout grew the audio ring for the phase-2 bridge. Bumping the
    // name (not just the struct) keeps a stale v1 mapping held open by an
    // old DLL from colliding with the new, larger section.
    // v3 (2026-09-10): the commit stamp - ring_wqpc, ring_wperiod,
    // ring_wseq - ahead of the ring, for consumers that servo on their
    // backlog. Every binary that maps a ring was rebuilt with it: the
    // DLL, the panel, the harness tools, ioprobe.
    snprintf(out, cch, EMUSBK_VIRTUAL_STATE_MAP_FMT_A, EmuFnv1aHashW(name));
}

// CONSUMER-side statistics, in a SEPARATE small mapping.
//
// Deliberately not a new field in EmuVirtualSharedState: that struct has
// no reserved words left, so growing it means changing the section size,
// and a process holding an OLDER driver would then create the section at
// the old size while a newer reader maps the new one - the map fails and
// the ring reads as ABSENT. That failure mode is not theoretical here; a
// DAW keeps the DLL loaded across a redeploy.
//
// A separate block degrades correctly instead: an older instance simply
// never creates it, the reader finds nothing, and the figure reports as
// not-available exactly as it did before this existed.
typedef struct EmuVirtualStats {
    volatile LONG struct_size;      // sizeof(EmuVirtualStats)
    // Times this endpoint's CONSUMER found less than a period available
    // and emitted silence. Counted on the 0 -> 1 transition only, so one
    // dropout is one count however long it lasts.
    //
    // It belongs to the consuming HOST, not to the hub: it reflects that
    // application's buffer size and scheduling. Not comparable with a
    // hardware sink's count, which the hub measures against its own
    // cushion.
    volatile LONG consumer_starves;
} EmuVirtualStats;

// Separate block, separate name. No version suffix is needed: it has
// never existed before, so nothing stale can be holding one.
static __inline void EmuVirtualStatsMapNameA(const wchar_t* name, char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_VIRTUAL_STATS_MAP_FMT_A, EmuFnv1aHashW(name));
}

// A PRODUCER'S PACE, set by its CONSUMER (2026-11-02).
//
// A virtual routed to no box runs on its own timer - the PC's clock. When
// its ring is read by a virtual that IS on a box's clock (Vasio1 -> Vasio2
// -> box), the two clocks walk apart by their few ppm and the consumer's
// cushion drains or overfills until it glitches. This block lets the
// producer follow instead: the consumer publishes how far it has read, and
// the producer's timer holds the ring at the consumer's cushion - so the
// whole chain runs on the box's crystal, and nothing is resampled.
//
// Keyed by the PRODUCER's name (the ring being read). ONE consumer paces a
// producer: the first one on a clock claims it (consumer_pid/cookie, as the
// ring's stream claim); a claim whose beat is older than
// EMU_VPACE_STALE_MS is free to take, so a consumer that died lets go.
//
// A separate block for the reason EmuVirtualStats is one: the ring has no
// reserved words, and an older driver simply never creates this - its
// producer then runs on its timer, exactly as before.
typedef struct EmuVirtualPace {
    volatile LONG struct_size;      // sizeof(EmuVirtualPace)
    volatile LONG consumer_pid;     // the claim; 0 = none
    volatile LONG consumer_cookie;
    volatile LONG clocked;          // 1 = the consumer runs on a device's clock,
                                    // or follows one (a chain) - only then follow
    volatile LONG rpos;             // the consumer's read cursor in the producer's
                                    // ring, after its last take (mod 2^32)
    volatile LONG target;           // frames it wants held ahead of rpos: its cushion
    volatile LONG beat_ms;          // GetTickCount64()'s low 32 bits at its last
                                    // take (compared mod 2^32)
    // WHEN that take was, on the QPC in microseconds (low 32 bits). The
    // cursor alone moves in whole blocks, so a producer steering by it is
    // blind to the phase inside one (measured: it drifted freely within a
    // 256-frame block). With the time it can place the consumer's cursor
    // continuously: rpos + elapsed x rate.
    volatile LONG rtime_us;
    // Seqlock round rpos + rtime_us: odd while the consumer writes them, so
    // a reader never pairs one take's cursor with another's time.
    volatile LONG seq;
    // Frames per take - the consumer's block. Between takes its cursor
    // advances by elapsed time up to this, and no further: capping at
    // anything smaller froze the estimate mid-block (measured: a 512-frame
    // consumer starved its 128-frame producer 223 times a minute).
    volatile LONG cblock;
    // LOCKSTEP: what the consumer needs in the ring, ahead of rpos, before
    // its NEXT take - its block, or its whole cushion while it is refilling
    // after a starve (EmuRingGate resumes only there). A lockstepped producer
    // fills to exactly this on each signal of the pace event; filling to the
    // block alone would leave a starved consumer waiting forever.
    volatile LONG need;
} EmuVirtualPace;
#define EMU_VPACE_STALE_MS 500
// What a following producer holds beyond two of its blocks: the OS's and
// the USB completions' share of the jitter, which is time, not blocks
// (measured; see PacePublish in windows/asio/emusbk_virtual.cpp).
#define EMU_VPACE_SLACK_MS 6
// LOCKSTEP's floor: a consumer asks for at least this much audio ahead,
// however short its block - below it the jitter of a producer waking and of
// the box's transfers outran one block (measured: 1 ms blocks dropped 2.5
// times a minute, 2 ms blocks never).
#define EMU_VPACE_LOCK_MIN_MS 2

static __inline void EmuVirtualPaceMapNameA(const wchar_t* name, char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_VIRTUAL_PACE_MAP_FMT_A, EmuFnv1aHashW(name));
}
// The pace EVENT (auto-reset), signalled by the consumer at every take: a
// producer in LOCKSTEP renders on it instead of on its timer, so its block
// is made right after the take that freed room for it, and the ring holds
// one consumer block instead of the timer's two producer blocks + slack.
static __inline void EmuVirtualPaceEventNameA(const wchar_t* name, char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_VIRTUAL_PACE_EVT_FMT_A, EmuFnv1aHashW(name));
}

// Name of the "endpoint is open" event: created by every driver
// instance that has this virtual open, closed when the instance goes
// away - including when the host process dies, because the OS releases
// the handle for it.
//
// This exists because the shared SECTION cannot answer "is a host
// present". The hub keeps a member's section mapped for the life of the
// pump (HubMixSrc::map/view), so once a virtual has been picked up as a
// mixer member the section never disappears - and an endpoint whose app
// had exited still probed as open, and sat on the status pane reading
// "idle" forever. Whoever probes THIS object must open and close it,
// never hold it, or the same bug comes back.
static __inline void EmuBoxHeldEventNameA(unsigned int hash, char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_BOX_HELD_EVT_FMT_A, hash);
}
static __inline void EmuBoxFwBusyEventNameA(unsigned int hash, char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_BOX_FWBUSY_EVT_FMT_A, hash);
}
static __inline void EmuBoxStreamEventNameA(unsigned int path_hash, int iface, int rate_id,
                                            char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_BOX_STREAM_EVT_FMT_A, path_hash, iface, rate_id);
}
static __inline void EmuVirtualOpenEventNameA(const wchar_t* name, char* out, size_t cch) {
    snprintf(out, cch, EMUSBK_VIRTUAL_OPEN_EVT_FMT_A, EmuFnv1aHashW(name));
}

// Compile-time checks in a form both C and C++ accept.
typedef char emusbk_contract_assert_ring_pow2_[
    ((EMU_VRING_FRAMES & (EMU_VRING_FRAMES - 1)) == 0) ? 1 : -1];
typedef char emusbk_contract_assert_ring_aligned_[
    (offsetof(EmuVirtualSharedState, ring) % 16 == 0) ? 1 : -1];

// ---------------------------------------------------------------------
// READING ANOTHER PROCESS'S BLOCK (audit 2026-09-04, process item 6).
//
// Every field above is written by some other process - a DAW's driver
// instance, the hub, the panel - through a section any local process can
// open for writing. A reader therefore treats each value as a CLAIM, not
// a fact: a rate is a rate only if it is in the table, a buffer size only
// inside the driver's own limits, an index only inside its array. The
// rule for each kind lives here, once, and every reader that COMPUTES
// with a value goes through it - a loop bound, an array index, a
// resampler ratio, a cushion, a latency figure. Out of range reads as
// the value's documented EMPTY state (0, or -1 for an index), which
// every consumer already handles, so a corrupt block degrades to the
// behaviour of an absent one and never to an out-of-bounds index, a wild
// ratio or a cushion larger than the ring.
//
// Display code may print a raw value; it must not compute with one.
// The same rules apply to the strip block (emusbk_strips.h) and the two
// stats blocks (EmuVirtualStats, EmuAggPairStats), which are declared
// beside their owners but read across processes all the same.
// ---------------------------------------------------------------------

// The ASIO driver's buffer limits, which emusbk_asio.cpp aliases: 32
// frames is the absolute floor, 12288 is 64 ms at 192 kHz.
#define EMUSBK_BUFFER_FRAMES_MIN 32
#define EMUSBK_BUFFER_FRAMES_MAX 12288

// A HOST BUFFER'S STEP at a rate: one URB, 1 ms of frames - the
// granularity a box's entry advertises (the IN side wraps mid-URB
// otherwise), and its smallest size.
static __inline long EmuBufferGranFrames(int rate_hz) {
    const long g = (long)rate_hz / 1000;
    return g < 1 ? 1 : g;
}

// THE LARGEST BUFFER A HOST IS OFFERED at a rate: 32 ms (owner,
// 2026-11-01: shorter host lists), never above EMUSBK_BUFFER_FRAMES_MAX. A
// DURATION, not a frame count: 12288 frames offered at every rate was
// 256 ms at 48 kHz, and hosts listed sizes up to a quarter of a second
// (an ASIO host). Only what is OFFERED: a larger size a host asks for is still
// accepted up to EMUSBK_BUFFER_FRAMES_MAX, and the page's own size is always
// offered (EmuBufferOfferMax) - its 64 ms choice included, Force or not.
#define EMUSBK_BUFFER_MAX_MS 32
static __inline long EmuBufferMaxFrames(int rate_hz) {
    const long m = EmuBufferGranFrames(rate_hz) * EMUSBK_BUFFER_MAX_MS;
    return m > EMUSBK_BUFFER_FRAMES_MAX ? EMUSBK_BUFFER_FRAMES_MAX : m;
}

// The largest offered with `preferred` - the page's size as offered - in
// it: EmuBufferMaxFrames, or the preferred size when that is larger. ASIO
// wants preferred within [min, max], and a page set above 32 ms must not
// be offered as 32 ms.
static __inline long EmuBufferOfferMax(int rate_hz, long preferred) {
    const long m = EmuBufferMaxFrames(rate_hz);
    return preferred > m ? preferred : m;
}

// A BUFFER IS A DURATION. `frames` chosen at `from_hz`, as frames at `to_hz`:
// the same milliseconds, rounded to the NEAREST whole URB (8 ms at 44.1 k,
// 352 -> 8 ms at 96 k, 768 - not 720), at least one URB, at most
// `max_frames`. The box driver's setSampleRate rule; an aggregate offers by
// it too, from the rate its page saved the buffer at (48 frames saved at
// 48 kHz is 1 ms, so 44 at 44.1 kHz - not 48 snapped up to 88).
static __inline long EmuBufferRescaleFrames(long frames, int from_hz, int to_hz,
                                            long max_frames) {
    const long g = EmuBufferGranFrames(to_hz);
    long n, m;
    if (from_hz <= 0 || to_hz <= 0 || frames <= 0) return frames;
    n = (long)((double)frames * (double)to_hz / (double)from_hz + 0.5);
    m = n % g;
    if (m != 0) n += (m * 2 >= g) ? (g - m) : -m;
    if (n < g)          n = g;
    if (n > max_frames) n = max_frames;
    return n;
}

// THE BUFFER A HOST IS OFFERED for a saved preference: at least one URB, at
// most `max_frames`, snapped UP to whole URBs - a value saved at another
// rate (44 at 44.1 kHz, asked again at 96) is not a valid size here. One
// rule for a box's entry and an aggregate's, which is a box too.
static __inline long EmuBufferPrefFrames(int rate_hz, long saved, long max_frames) {
    const long g = EmuBufferGranFrames(rate_hz);
    long pref = saved;
    long m;
    if (pref < g)          pref = g;
    if (pref > max_frames) pref = max_frames;
    m = pref % g;
    if (m != 0) {
        pref += g - m;
        if (pref > max_frames) pref = max_frames;
    }
    return pref;
}

// A VASIO'S BUFFER, IN TIME (owner, 2026-11-02) - one rule for its driver,
// which offers it to a host, and its settings page, which shows it. `ms` is
// its setting (EMUSBK_EP_BUFFER_MS_W): whole milliseconds of the rate's
// frames, the box page's step. 0 = the default it offered before it had a
// setting - 256 frames at 44.1/48 kHz, 512 at 88.2/96, 1024 at 176.4/192,
// about 5.3 ms at each - so nothing changes for anyone who never sets it.
//
// THE FLOOR IS 1 ms, a box's. It was 2 ms for four days: a Vasio's timer
// loop rounded every wait to whole milliseconds and never waited less than
// one, so 1 ms periods ran at 0.77x real time. With the wait in
// microseconds (SilentTimerProc) 1 ms holds at 44.1, 48, 96 and 192 kHz
// (measured 2026-11-06, 1000 switches a second at each).
#define EMU_VBUF_MS_MIN 1
#define EMU_VBUF_MS_MAX 64
static __inline long EmuVirtualBufferFrames(int rate_hz, unsigned long ms) {
    if (ms >= EMU_VBUF_MS_MIN && ms <= EMU_VBUF_MS_MAX) return EmuBufferGranFrames(rate_hz) * (long)ms;
    return rate_hz > 96000 ? 1024 : rate_hz > 48000 ? 512 : 256;
}
// The smallest size a Vasio offers or accepts.
static __inline long EmuVirtualBufferMinFrames(int rate_hz) {
    return EmuBufferGranFrames(rate_hz) * EMU_VBUF_MS_MIN;
}

// Channels a virtual or bridge endpoint can advertise to a host.
#define EMUSBK_ENDPOINT_CHANNELS_MAX 2

// A rate from the table, else 0 - "no rate set", which every reader
// treats as "follow the bus" or "not streaming".
static __inline int EmuReadRate(LONG v) {
    return (v > 0 && EmuRateId((int)v) >= 0) ? (int)v : 0;
}
// A buffer size inside the driver's limits, else 0 - "none".
static __inline int EmuReadBufferFrames(LONG v) {
    return (v >= EMUSBK_BUFFER_FRAMES_MIN && v <= EMUSBK_BUFFER_FRAMES_MAX)
               ? (int)v : 0;
}
// A channel count in [0, max].
static __inline int EmuReadChannels(LONG v, int max) {
    return v < 0 ? 0 : (v > max ? max : (int)v);
}
// A process id; anything not positive is nobody.
static __inline LONG EmuReadPid(LONG v) { return v > 0 ? v : 0; }
// A flag: any non-zero is set.
static __inline int EmuReadFlag(LONG v) { return v != 0; }
// An element count in [0, max].
static __inline int EmuReadCount(LONG v, int max) {
    return v < 0 ? 0 : (v > max ? max : (int)v);
}
// An index into an array of `count`, else -1.
static __inline int EmuReadIndex(LONG v, int count) {
    return (v >= 0 && v < count) ? (int)v : -1;
}
// A control value held to [lo, hi].
static __inline LONG EmuReadRange(LONG v, LONG lo, LONG hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
// A counter: never negative.
static __inline LONG EmuReadCounter(LONG v) { return v < 0 ? 0 : v; }
