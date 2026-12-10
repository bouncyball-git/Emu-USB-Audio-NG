// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*! \file emusbk_guid.h
 *
 * Device interface GUID for the emusbk kernel driver.
 *
 * The GUID storage is defined in drv_device.c. Any other TU that needs to
 * reference EmusbkDeviceGuid (kernel or user-mode) includes this header.
 *
 * The same GUID must appear in emusbk_usb.inf under the [Device_AddReg] section's
 * DeviceInterfaceGUIDs entry — that is what causes Windows to publish the
 * interface so user-mode CM_Get_Device_Interface_List can find it.
 */

#ifndef __EMUSBK_GUID_H__
#define __EMUSBK_GUID_H__

// {73CDF6FF-CDDD-43C3-A50D-27E2382B8353}
//
// Symbolic form for the .inf:
//   {73CDF6FF-CDDD-43C3-A50D-27E2382B8353}
//
// Generated 2026-04-27.

extern const GUID EmusbkDeviceGuid;

#define EMUSBK_DEVICE_GUID_STRING_A  "{73CDF6FF-CDDD-43C3-A50D-27E2382B8353}"

#endif // __EMUSBK_GUID_H__
