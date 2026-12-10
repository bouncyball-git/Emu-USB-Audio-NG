// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_usb.sys version header
//
// Thin compatibility shim — defers to emusbk_version.h (the project-wide
// single source of truth). The macro names here (RC_VERSION_STR,
// RC_FILENAME_STR, etc.) are kept because drv_driver.c's DbgPrint lines
// already consume them.

#ifndef VERSION

#include "../../../engine/emusbk_version.h"

#define RC_FILENAME_STR  "emusbk_usb.sys"

#define RC_VERSION       EMUSBK_SYS_VERSION_COMMA
#define RC_VERSION_STR   EMUSBK_SYS_VERSION_STR

// Marker so this file is treated as included.
#define VERSION 1

#endif
