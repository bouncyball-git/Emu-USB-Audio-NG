// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_box_settings.h - A BOX'S STORED SETTINGS, read and checked one way.
//
// The settings page writes them under the box's settings key
// (EmuDeviceSettingsKeyW - HKCU\Software\emusbk\Devices\<id>); the box's
// ASIO driver, the hub (the engine settings), the panel's model and the
// page itself read them. Every reader used to carry its own lookup and its
// own checks - the driver's LoadDwordEx and Load*, the hub's
// EmuEngineSettingsDword, the model's ReadDeviceDword - and they had
// drifted (the model took any positive rate or buffer, and no fallback).
// Suite split step 5b-1 (2026-11-01): this is the one copy.
//
// THE LOOKUP: the box's key, then the pre-multi-device root key
// (EMUSBK_REG_ROOT_W - a single-device install's settings, inherited by
// the first box), then the caller's default. A value outside its range,
// or not a DWORD, counts as not there.

#ifndef EMUSBK_BOX_SETTINGS_H
#define EMUSBK_BOX_SETTINGS_H

#include "emusbk_settings.h"
#include "emusbk_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

// The value names.
#define EMU_BOXSET_BUFFER_FRAMES  L"PreferredBufferFrames"
#define EMU_BOXSET_POLL_US        L"UsbPollModeUs"
#define EMU_BOXSET_URBS           L"UrbsInFlight"
#define EMU_BOXSET_RATE           L"SampleRate"
#define EMU_BOXSET_FORCE_BUFFER   L"ForceBufferSize"
#define EMU_BOXSET_OUT_CHANNELS   L"OutputChannels"
#define EMU_BOXSET_CLOCK          L"ClockSource"
#define EMU_BOXSET_AUTOSYNC       L"AutoSyncSpdif"
#define EMU_BOXSET_SOFT_LIMIT     L"SoftLimit"
#define EMU_BOXSET_HP_SOURCE      L"HeadphoneSource"
#define EMU_BOXSET_SPDIF_FORMAT   L"SpdifFormat"

// The defaults: what a box opens with before anything is stored, and what
// fills in a new box's key (the driver's EnsureSettingsKey, the model's
// PanelEnsureDword). 384 frames is 8 ms at 48 kHz.
#define EMU_BOXSET_DEFAULT_BUFFER_FRAMES  384
#define EMU_BOXSET_DEFAULT_RATE           48000
#define EMU_BOXSET_DEFAULT_OUT_CHANNELS   2
#define EMU_BOXSET_DEFAULT_POLL_US        EMU_POLL_US_DEFAULT
#define EMU_BOXSET_DEFAULT_URBS           EMU_URBS_DEFAULT

// 1 = found in range (*out set), 0 = not there.
static __inline int EmuBoxSettingFind(const wchar_t* key, const wchar_t* name,
                                      DWORD lo, DWORD hi, DWORD* out) {
    DWORD v = 0;
    if (key && key[0] && EmuSettingsGetDword(EMU_SETTINGS_USER, key, name, &v) &&
        v >= lo && v <= hi) {
        *out = v;
        return 1;
    }
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, name, &v) &&
        v >= lo && v <= hi) {
        *out = v;
        return 1;
    }
    return 0;
}

// The stored value in [lo, hi], or `def`.
static __inline int EmuBoxSettingInt(const wchar_t* key, const wchar_t* name,
                                     DWORD lo, DWORD hi, int def) {
    DWORD v = 0;
    return EmuBoxSettingFind(key, name, lo, hi, &v) ? (int)v : def;
}

// Written to the box's key (created if need be); with no key, to the root
// key, as the driver's unbound instance always did.
static __inline void EmuBoxSettingPut(const wchar_t* key, const wchar_t* name, DWORD v) {
    (void)EmuSettingsSetDword(EMU_SETTINGS_USER, (key && key[0]) ? key : EMUSBK_REG_ROOT_W,
                              name, v);
}

// ---- one checked reader per setting; `def` is what the caller holds ----

static __inline int EmuBoxSetBufferFrames(const wchar_t* key, int def) {
    return EmuBoxSettingInt(key, EMU_BOXSET_BUFFER_FRAMES,
                            EMUSBK_BUFFER_FRAMES_MIN, EMUSBK_BUFFER_FRAMES_MAX, def);
}
static __inline int EmuBoxSetUrbs(const wchar_t* key, int def) {
    return EmuBoxSettingInt(key, EMU_BOXSET_URBS, EMU_URBS_MIN, EMU_URBS_MAX, def);
}
// 0.5 or 1 ms - nothing between.
static __inline int EmuBoxSetPollUs(const wchar_t* key, int def) {
    const int v = EmuBoxSettingInt(key, EMU_BOXSET_POLL_US, EMU_POLL_US_05, EMU_POLL_US_1, def);
    return (v == EMU_POLL_US_05 || v == EMU_POLL_US_1) ? v : def;
}
// A rate from the table, or `def` (0 = "none stored").
static __inline int EmuBoxSetRateHz(const wchar_t* key, int def) {
    const int v = EmuBoxSettingInt(key, EMU_BOXSET_RATE, 44100, 192000, def);
    return EmuRateId(v) >= 0 ? v : def;
}
// 2 or 4 - and 4 only where the model has a 4-channel mode.
static __inline int EmuBoxSetOutChannels(const wchar_t* key, int def, int supports_4ch_out) {
    int v = EmuBoxSettingInt(key, EMU_BOXSET_OUT_CHANNELS, 1, 8, def);
    if (v == 4 && !supports_4ch_out) v = 2;
    if (v != 2 && v != 4) v = 2;
    return v;
}
// 0 Internal / 1 External - and Internal on a model with one clock.
static __inline int EmuBoxSetClock(const wchar_t* key, int def, int supports_multi_clock) {
    const int v = EmuBoxSettingInt(key, EMU_BOXSET_CLOCK, 0, 1, def);
    return supports_multi_clock ? v : 0;
}
// The on/off settings (Force, auto-sync, soft limit, headphone source,
// S/PDIF format): 0 or 1.
static __inline int EmuBoxSet01(const wchar_t* key, const wchar_t* name, int def) {
    return EmuBoxSettingInt(key, name, 0, 1, def);
}

// THE BOX'S OWN LATENCY CALIBRATION for (rate, poll form), or
// EMU_LATENCY_CAL_NONE. The box's key ONLY - never the root key the
// settings fall back to, since a calibration belongs to one box - and only
// a plausible value (EmuLatencyCalFromStored).
static __inline long EmuBoxLatencyCal(const wchar_t* key, int rate_hz, int alts_1ms) {
    wchar_t name[32];
    DWORD v = 0;
    if (!key || !key[0] || rate_hz <= 0) return EMU_LATENCY_CAL_NONE;
    EmuLatencyCalValueName(name, rate_hz, alts_1ms);
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, name, &v)) return EMU_LATENCY_CAL_NONE;
    return EmuLatencyCalFromStored((unsigned long)v, rate_hz);
}

#ifdef __cplusplus
}
#endif

#endif /* EMUSBK_BOX_SETTINGS_H */
