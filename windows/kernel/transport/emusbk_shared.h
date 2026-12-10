// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*! \file emusbk_shared.h
 *
 * Iso transfer descriptor types shared between the emusbk kernel driver
 * and any user-mode helper that needs to inspect a libusbK-style packet
 * array. Trimmed down from libusbK's lusbk_shared.h:
 *
 *   - DROPPED: pipe / power policy macros (no runtime get/set surface in
 *              emusbk — see step 4 of the strip).
 *   - DROPPED: WINUSB_PIPE_INFORMATION / WINUSB_PIPE_INFORMATION_EX (kernel
 *              uses WDF_USB_PIPE_INFORMATION; user-mode uses our own
 *              EMUSBK_PIPE_INFO_OUT in emusbk_ioctl.h).
 *   - DROPPED: WINUSB_SETUP_PACKET (replaced by EMUSBK_SETUP_PACKET in
 *              emusbk_ioctl.h).
 *   - DROPPED: every KISO_* descriptor, KISO_WUSB_PACKET,
 *              KISOCH_PACKET_INFORMATION (unused in
 *              kernel; user-mode helpers compute these locally).
 *   - DROPPED: DEVICE_SPEED / LowSpeed / FullSpeed / HighSpeed (the kernel
 *              uses the SDK's UsbLowSpeed / UsbHighSpeed enum via
 *              USB_DEVICE_SPEED in <usbspec.h>).
 *
 *   - KEPT:    USBD_PIPE_TYPE only (idempotent #ifndef shield; the kernel
 *              build gets the same enum from <usbdi.h>, so the block is
 *              skipped there — it exists for user-mode includers).
 */

#ifndef __EMUSBK_SHARED_H_
#define __EMUSBK_SHARED_H_

// Same compile-time-assert macro libusbK used.
#if defined(_MSC_VER) && _MSC_VER >= 1600
#define USBK_C_ASSERT(name,x) typedef char C_ASSERT_ ## name ## _COUNTER_ [(x) ? 1 : -1];
#else
#define USBK_C_ASSERT(name,x) C_ASSERT(x)
#endif

#ifndef __USB_H__

//! Values used in the bmAttributes field of a USB_ENDPOINT_DESCRIPTOR.
//
// Only defined if <usb.h> hasn't already provided this. drv_private.h
// includes <ntddk.h> + <usbdi.h> which transitively define the same
// enum, so in the emusbk kernel build this block is skipped.
typedef enum _USBD_PIPE_TYPE
{
    UsbdPipeTypeControl,
    UsbdPipeTypeIsochronous,
    UsbdPipeTypeBulk,
    UsbdPipeTypeInterrupt,
} USBD_PIPE_TYPE;

#endif // __USB_H__

// The libusbK KISO_* transfer descriptors used to live here. They went
// with the iso path rewrite: the wire format is EMUSBK_ISO_REQUEST /
// EMUSBK_ISO_PACKET in emusbk_ioctl.h now.

#endif // __EMUSBK_SHARED_H_
