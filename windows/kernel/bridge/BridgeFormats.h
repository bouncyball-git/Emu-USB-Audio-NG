// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*++

Module Name:

    BridgeFormats.h

Abstract:

    The data formats emusbk_bridge.sys advertises. Replaces the sample's
    AudioFormats.h (which carried every Dolby/DTS passthrough format of
    an HDMI codec) with the one family this driver speaks:

        stereo, 32-bit container, interleaved, PCM

    That is byte-for-byte the ring format in asio/emusbk_virtual.h, so
    the bridge never converts in kernel mode - Windows converts on its
    side before a sample reaches us, which it has to do for any endpoint
    whose format differs from an application's anyway.

    BRIDGE_VALID_BITS is the one open question of phase 2 (PLAN.md): 32
    valid bits is what the ring carries; 24-in-32 is the shape Microsoft's
    own table proves the endpoint builder accepts. Start at 32; if the
    endpoint refuses to open, drop to 24 and the agent shifts.

Environment:

    Kernel mode

--*/

#pragma once

#define BRIDGE_CHANNELS      2
#define BRIDGE_CONTAINER_BITS 32
#define BRIDGE_VALID_BITS    32

#define BRIDGE_FORMAT(name, rate)                                             \
static                                                                        \
KSDATAFORMAT_WAVEFORMATEXTENSIBLE name =                                      \
{                                                                             \
    {                                                                         \
        sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE),                            \
        0,                                                                    \
        0,                                                                    \
        0,                                                                    \
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),                                \
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),                               \
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)                     \
    },                                                                        \
    {                                                                         \
        {                                                                     \
            WAVE_FORMAT_EXTENSIBLE,                                           \
            BRIDGE_CHANNELS,                                                  \
            rate,                                                             \
            (rate) * BRIDGE_CHANNELS * (BRIDGE_CONTAINER_BITS / 8),           \
            BRIDGE_CHANNELS * (BRIDGE_CONTAINER_BITS / 8),                    \
            BRIDGE_CONTAINER_BITS,                                            \
            sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)               \
        },                                                                    \
        BRIDGE_VALID_BITS,                                                    \
        KSAUDIO_SPEAKER_STEREO,                                               \
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM)                                \
    }                                                                         \
};

// All six rates the hardware and the virtual endpoints support. 48 kHz
// is listed first everywhere: it is what shared mode picks unless told
// otherwise. A shorter list was rejected - a bridge is a first-class
// matrix endpoint and `Bridge1 -> 0204` is a DIRECT route that never
// resamples, so a rate the bridge lacks is a route that is silent.
BRIDGE_FORMAT(BridgePcm48000,  48000)
BRIDGE_FORMAT(BridgePcm44100,  44100)
BRIDGE_FORMAT(BridgePcm96000,  96000)
BRIDGE_FORMAT(BridgePcm88200,  88200)
BRIDGE_FORMAT(BridgePcm192000, 192000)
BRIDGE_FORMAT(BridgePcm176400, 176400)
