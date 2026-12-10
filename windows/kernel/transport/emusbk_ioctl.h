// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*! \file emusbk_ioctl.h
 *
 * IOCTL codes and on-the-wire structs shared between the emusbk kernel
 * driver and any user-mode helper.
 *
 * Targets x64 only. (libusb-style 32-bit thunks are not supported.)
 *
 * Function code range 0xA00..0xA09 deliberately distinct from the libusbK
 * range 0x800..0x916 so a stale call from old user-mode code surfaces as
 * STATUS_INVALID_DEVICE_REQUEST instead of dispatching to a handler that
 * happens to share a function code.
 *
 * Required prior #includes (TU-dependent):
 *   kernel:   <ntddk.h>, <wdf.h> (provides CTL_CODE, METHOD_*, FILE_*)
 *   user:     <windows.h> + <winioctl.h>
 */

#ifndef __EMUSBK_IOCTL_H__
#define __EMUSBK_IOCTL_H__

// =====================================================================
// IOCTL codes
// =====================================================================

#define EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA00, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define EMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA01, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define EMUSBK_IOCTL_SET_ALT_INTERFACE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA02, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define EMUSBK_IOCTL_GET_CURRENT_ALT_SETTING \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA03, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define EMUSBK_IOCTL_QUERY_PIPE_INFO \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA04, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define EMUSBK_IOCTL_CONTROL_TRANSFER \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA05, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define EMUSBK_IOCTL_RESET_PIPE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA06, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define EMUSBK_IOCTL_ABORT_PIPE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA07, METHOD_BUFFERED, FILE_ANY_ACCESS)

// Audio OUT (host -> device, e.g. EP 0x01). Kernel reads from user buffer.
#define EMUSBK_IOCTL_ISO_SUBMIT_OUT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA08, METHOD_IN_DIRECT, FILE_ANY_ACCESS)

// Audio IN / feedback (device -> host, e.g. EP 0x81). Kernel writes to user buffer.
#define EMUSBK_IOCTL_ISO_SUBMIT_IN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA09, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)

// EMUSBK_IOCTL_RESET_DEVICE — USB PORT reset (a real power-on reset).
//
// This is the only reset that actually reaches the hardware. Measured
// 2026-08-17: `pnputil /remove-device` + `/scan-devices` rebuilds the
// Windows devnode but leaves firmware state untouched — a sample rate of
// 192 kHz set beforehand still read back as 192 kHz afterwards. A bus
// reset drives the device back to its power-on state, which is what the
// panel's "Reset device" button needs.
//
// There is no vendor reset CONTROL REQUEST on these devices (confirmed
// against ALSA, the descriptors, and the macOS driver); the port reset is
// a bus-level operation only a driver can issue, which is why user-mode
// tools cannot do it.
//
//   Input:  none
//   Output: none
//
// All pipes are stopped before the reset and restarted after, per the
// requirements of WdfUsbTargetDeviceResetPortSynchronously. Anything
// streaming loses its I/O — the caller is expected to have warned the user.
#define EMUSBK_IOCTL_RESET_DEVICE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA0A, METHOD_BUFFERED, FILE_ANY_ACCESS)


// =====================================================================
// Wire-format USB setup packet (8 bytes, byte-packed).
// Identical layout to WDF_USB_CONTROL_SETUP_PACKET.WindowsControlSetupPacket
// and to libusb's libusb_control_setup. Defined locally so the user-mode
// caller can build the header without pulling in WDF/usb specs.
// =====================================================================

#include <pshpack1.h>
typedef struct _EMUSBK_SETUP_PACKET {
    UCHAR  bmRequestType;
    UCHAR  bRequest;
    USHORT wValue;
    USHORT wIndex;
    USHORT wLength;
} EMUSBK_SETUP_PACKET;
#include <poppack.h>


// =====================================================================
// Per-IOCTL input / output schemas.
// =====================================================================

// EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR
//   Input:  none
//   Output: USB_DEVICE_DESCRIPTOR (18 bytes)
//
// EMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR
//   Input:  none (only config index 0 supported)
//   Output: full configuration descriptor blob with all sub-descriptors
//           inlined; total length is the wTotalLength field of the leading
//           USB_CONFIGURATION_DESCRIPTOR.

// EMUSBK_IOCTL_SET_ALT_INTERFACE input.
// InterfaceNumber is matched against bInterfaceNumber from the interface
// descriptor (Interface_GetContextByNumber). On the E-mu boxes the whole
// IAD group binds as one child, so callers pass 1 for playback and 2 for
// capture — the two interfaces are claimed independently.
typedef struct _EMUSBK_SET_ALT_INTERFACE_IN {
    UCHAR InterfaceNumber;
    UCHAR AlternateSetting;
    UCHAR Reserved[2];
} EMUSBK_SET_ALT_INTERFACE_IN;

// EMUSBK_IOCTL_GET_CURRENT_ALT_SETTING
//   Input:  EMUSBK_GET_ALT_IN { InterfaceNumber }
//   Output: UCHAR (the current alt setting value from the descriptor)
typedef struct _EMUSBK_GET_ALT_IN {
    UCHAR InterfaceNumber;
    UCHAR Reserved[3];
} EMUSBK_GET_ALT_IN;

// EMUSBK_IOCTL_QUERY_PIPE_INFO
//   Input:  EMUSBK_QUERY_PIPE_IN { AlternateSettingIndex, PipeIndex }
//             AlternateSettingIndex is the *index* into the alt setting
//             array (0..AltCount-1), not the bAlternateSetting value.
//             PipeIndex is 0..NumEndpoints-1 within that alt setting.
//   Output: EMUSBK_PIPE_INFO_OUT
typedef struct _EMUSBK_QUERY_PIPE_IN {
    UCHAR  InterfaceNumber;
    UCHAR  AlternateSettingIndex;
    UCHAR  PipeIndex;
    UCHAR  Reserved;
} EMUSBK_QUERY_PIPE_IN;

// USBD pipe type values (matching <usbspec.h> USBD_PIPE_TYPE) so user-mode
// does not need to include kernel headers.
#define EMUSBK_PIPE_TYPE_CONTROL      0
#define EMUSBK_PIPE_TYPE_ISOCHRONOUS  1
#define EMUSBK_PIPE_TYPE_BULK         2
#define EMUSBK_PIPE_TYPE_INTERRUPT    3

typedef struct _EMUSBK_PIPE_INFO_OUT {
    UCHAR  PipeId;                  // endpoint address (0x01, 0x81, ...)
    UCHAR  PipeType;                // EMUSBK_PIPE_TYPE_*
    USHORT MaximumPacketSize;       // wMaxPacketSize.bits[0..10]
    UCHAR  Interval;                // bInterval (microframes at HS, frames at FS)
    UCHAR  Reserved[3];
    ULONG  MaximumBytesPerInterval; // includes high-bandwidth multiplier at HS
} EMUSBK_PIPE_INFO_OUT;

// EMUSBK_IOCTL_CONTROL_TRANSFER
//   Layout for HOST -> DEVICE (Setup.bmRequestType bit 7 == 0):
//     Input buffer:  EMUSBK_CONTROL_TRANSFER_IN_HEADER
//                  + payload[Setup.wLength]
//     Output buffer: empty
//
//   Layout for DEVICE -> HOST (Setup.bmRequestType bit 7 == 1):
//     Input buffer:  EMUSBK_CONTROL_TRANSFER_IN_HEADER (no payload)
//     Output buffer: payload[Setup.wLength]
//
// Timeout = 0 falls back to the default pipe's TimeoutPolicy (5000 ms,
// set in drv_pipe.c).
typedef struct _EMUSBK_CONTROL_TRANSFER_IN_HEADER {
    EMUSBK_SETUP_PACKET Setup;     // 8 bytes
    ULONG               TimeoutMs; // 0 = default
    ULONG               Reserved;
} EMUSBK_CONTROL_TRANSFER_IN_HEADER;

// EMUSBK_IOCTL_RESET_PIPE / ABORT_PIPE input.
typedef struct _EMUSBK_PIPE_IN {
    UCHAR PipeId;
    UCHAR Reserved[3];
} EMUSBK_PIPE_IN;


// =====================================================================
// Iso submit
//
// Two IOCTLs differ only by buffer method:
//   EMUSBK_IOCTL_ISO_SUBMIT_OUT — METHOD_IN_DIRECT  (kernel reads OutputBuffer)
//   EMUSBK_IOCTL_ISO_SUBMIT_IN  — METHOD_OUT_DIRECT (kernel writes OutputBuffer)
//
// Both pass the same input layout. The user-mode caller selects the right
// IOCTL based on the pipe direction (high bit of PipeId).
//
// Wire layout:
//   InputBuffer  (METHOD_BUFFERED for the input side of either method):
//       EMUSBK_ISO_SUBMIT_IN { Request user pointer + RequestSize }
//   OutputBuffer (locked via MDL by I/O manager per method):
//       audio data (host->device for OUT, device->host for IN)
//
// The kernel calls WdfRequestProbeAndLockUserBufferForWrite on
// EMUSBK_ISO_SUBMIT_IN.Request so the completion path can write per-packet
// Length and Status back to the user struct.
// =====================================================================

// Per-packet descriptor. Layout-identical to libusbK KISO_PACKET (8 bytes).
typedef struct _EMUSBK_ISO_PACKET {
    ULONG  Offset;    // [in]  byte offset into the audio buffer
    USHORT Length;    // [out] actual bytes transferred this packet
    USHORT Status;    // [out] USBD_STATUS truncated to 16 bits
} EMUSBK_ISO_PACKET, *PEMUSBK_ISO_PACKET;

#define EMUSBK_ISO_FLAG_NONE             0x00000000U

// Use the StartFrame value as the requested submission frame. Without this
// flag, the URB submits ASAP. With the flag, StartFrame must be within the
// USBD_ISO_START_FRAME_RANGE window of the current frame number.
#define EMUSBK_ISO_FLAG_SET_START_FRAME  0x00000001U

typedef struct _EMUSBK_ISO_REQUEST {
    UCHAR  PipeId;             // [in]  endpoint address (0x01, 0x81, ...)
    UCHAR  Reserved0;
    USHORT NumberOfPackets;    // [in]  1..1024 (HS) / 1..255 (FS)
    ULONG  Flags;              // [in]  EMUSBK_ISO_FLAG_*
    UINT   StartFrame;         // [in/out] when SET_START_FRAME, requested frame;
                               //          on completion, the actual scheduled frame
    UINT   UrbStatus;          // [out] URB header status (USBD_STATUS_*)
    USHORT ErrorCount;         // [out] number of packets that did not return success
    USHORT Reserved1;
    EMUSBK_ISO_PACKET Packets[1]; // [in/out] NumberOfPackets entries
} EMUSBK_ISO_REQUEST, *PEMUSBK_ISO_REQUEST;

// Total bytes for an iso request with N packets.
#define EMUSBK_ISO_REQUEST_SIZE(N) \
    (sizeof(EMUSBK_ISO_REQUEST) - sizeof(EMUSBK_ISO_PACKET) + \
     (N) * sizeof(EMUSBK_ISO_PACKET))

// Input buffer for EMUSBK_IOCTL_ISO_SUBMIT_OUT / IN.
//
// Request is a raw user-mode pointer. The kernel probes it and locks the
// EMUSBK_ISO_REQUEST (size = RequestSize) for write. RequestSize must equal
// EMUSBK_ISO_REQUEST_SIZE(NumberOfPackets) and is checked in kernel.
typedef struct _EMUSBK_ISO_SUBMIT_IN {
    PVOID  Request;
    ULONG  RequestSize;
    ULONG  Reserved;
} EMUSBK_ISO_SUBMIT_IN, *PEMUSBK_ISO_SUBMIT_IN;

#endif // __EMUSBK_IOCTL_H__
