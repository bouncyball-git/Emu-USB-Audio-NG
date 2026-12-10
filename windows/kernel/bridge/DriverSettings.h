// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*++

Module Name:

    DriverSettings.h

Abstract:

    Identity of emusbk_bridge.sys: the GUIDs, tag and circuit names that
    distinguish this driver from the AudioCodec sample it started from.
    Every value here is UNIQUE to the bridge - the sample's were replaced
    in phase 1 so that ACX, the endpoint builder and trace sessions can
    never confuse the two.

Environment:

    Kernel mode

--*/

// Component ID of the capture circuit (vendor specific, identifies the circuit instance).
// {8E2B4C61-5A7F-4D93-B0E1-3C6F9A2D7B14}
DEFINE_GUID(CODEC_CAPTURE_COMPONENT_GUID, 0x8e2b4c61, 0x5a7f, 0x4d93, 0xb0, 0xe1, 0x3c, 0x6f, 0x9a, 0x2d, 0x7b, 0x14);

// Custom name GUID for the capture circuit's bridge pin.
// {4F7A9D23-1B6E-4C58-9E02-7D3A5B8C1F66}
DEFINE_GUID(MIC_CUSTOM_NAME, 0x4f7a9d23, 0x1b6e, 0x4c58, 0x9e, 0x02, 0x7d, 0x3a, 0x5b, 0x8c, 0x1f, 0x66);

// Component ID of the render circuit.
// {A1C3E5F7-2D4B-4E6A-8C0D-9F1B3E5A7C29}
DEFINE_GUID(CODEC_RENDER_COMPONENT_GUID, 0xa1c3e5f7, 0x2d4b, 0x4e6a, 0x8c, 0x0d, 0x9f, 0x1b, 0x3e, 0x5a, 0x7c, 0x29);

// System container guid - this value is fixed by Windows.
DEFINE_GUID(SYSTEM_CONTAINER_GUID, 0x00000000, 0x0000, 0x0000, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF);

// The bridge has no physical enclosure, so it lives in the system container.
DEFINE_GUID(DEVICE_CONTAINER_GUID, 0x00000000, 0x0000, 0x0000, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF);

// Pool tag: 'EBdg' (shows as "gdBE" in !poolused, little-endian).
#define DRIVER_TAG (ULONG) 'gdBE'

// The idle timeout in msec for power policy structure:
#define IDLE_TIMEOUT_MSEC (ULONG) 10000

// Circuit names. These MUST match KSNAME_Microphone / KSNAME_Speaker in
// emusbk_bridge.inf.in: the INF's AddInterface lines register the
// endpoint under this reference string.
DECLARE_CONST_UNICODE_STRING(captureCircuitName, L"Microphone0");
DECLARE_CONST_UNICODE_STRING(renderCircuitName, L"Speaker0");
