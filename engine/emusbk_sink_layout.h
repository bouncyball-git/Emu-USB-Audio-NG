// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_sink_layout.h - where a stereo playback route lands on a device.
//
// A four-channel E-mu is two stereo destinations on ONE interface: the 0204's
// line outputs and its headphone DAC, the 0404's analog outputs and S/PDIF.
// A route into such a box picks one of them in the router - Mixer\SinkPair,
// keyed by the column (hw_<hash>): 0 = channels 1/2, 1 = 3/4 - and the box is
// opened with the channel count its own settings page chose (OutputChannels):
// one mode per device, whoever opens it.
//
// Every playback path that opens a box asks these questions here: the hub's
// pump and destinations (Mixer Out), a virtual endpoint's direct route (the
// ASIO DLL, inside a DAW) and a bridge's direct route (the hub service). So
// the router's 1/2 | 3/4 means the same thing on every route into a box - it
// used to mean something only on Mixer Out, and a direct route silently
// played 1/2 whatever the cell said.
//
// THE PAIR COUNTS ONLY IN FOUR-CHANNEL MODE, as the router shows it
// (RoutingSinkPairCount): a stored 3/4 on a box set to two channels is 1/2.
// And the OPEN decides the frame: there is no four-channel alt above 96 kHz,
// so a four-channel request can come back stereo. The caller asks the engine
// what it opened (EngineGetInfo) and lays frames out from that.

#ifndef EMUSBK_SINK_LAYOUT_H
#define EMUSBK_SINK_LAYOUT_H

#include "emusbk_settings.h"
#include "emusbk_contract.h"     // EmuDeviceSettingsKeyW

#ifdef __cplusplus
extern "C" {
#endif

// The channel count a playback open asks a device for: 4 when its settings
// say so, 2 otherwise (and for a device with no settings yet).
static __inline int EmuDeviceOutChannelsStored(const wchar_t* instance_id) {
    wchar_t key[220];
    DWORD   v = 0;
    if (!instance_id || !instance_id[0]) return 2;
    EmuDeviceSettingsKeyW(instance_id, key, sizeof(key) / sizeof(key[0]));
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"OutputChannels", &v)) return 2;
    return (v == 4) ? 4 : 2;
}

// The pair a route into this column chose, as stored: 1 = 3/4, 0 = 1/2.
// For an aggregate column the same store holds a member index instead; that
// is the aggregate resolver's to read, not this.
static __inline int EmuSinkPairStored(const wchar_t* sink_key) {
    DWORD v = 0;
    if (!sink_key || !sink_key[0]) return 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W L"\\SinkPair",
                             sink_key, &v)) {
        return 0;
    }
    return (v == 1) ? 1 : 0;      // a device has exactly two pairs
}

// THE PAIR A ROUTE INTO THIS BOX PLAYS, 0 = 1/2, 1 = 3/4 - the one copy of
// "the stored pair counts only in four-channel mode" (audit 2 D10; it was
// written out by hand at each direct route), for every route: a virtual's,
// a bridge's and the hub's Mixer route (HubSinkPairForKey). `channels` is what the open
// ASKS for: the box's own setting (EmuDeviceOutChannelsStored), or 2 for an
// aggregate's member, which plays stereo. A box set to two channels has no
// 3/4, and the router offers none, so a 3/4 stored while it was set to four
// reads as 1/2.
//
// Decided on what was ASKED, not on what OPENED: a box set to four that
// opens stereo (above 96 kHz) keeps 3/4 here, and EmuSinkPairByteOffset
// then plays that route as silence rather than landing it on 1/2.
static __inline int EmuSinkPairFor(int channels, const wchar_t* sink_key) {
    return (channels == 4) ? EmuSinkPairStored(sink_key) : 0;
}

// The pair as it is written wherever it is shown: "1/2" or "3/4".
static __inline const wchar_t* EmuSinkPairText(int pair) {
    return (pair == 1) ? L"3/4" : L"1/2";
}

// Where the stereo signal starts inside one 24-bit frame of an OPENED stream
// of `opened_channels`, for `pair`. -1: that pair is not in the stream - 3/4
// chosen, but the device opened stereo (above 96 kHz) - and the route must
// play SILENCE, never land on 1/2 under a 3/4 label.
static __inline int EmuSinkPairByteOffset(int opened_channels, int pair) {
    if (opened_channels == 4) return (pair == 1) ? 6 : 0;
    return (pair == 1) ? -1 : 0;
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_SINK_LAYOUT_H
