// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio_locate.h — where the registered emusbk_asio.dll is.
//
// NOTHING LOADS IT any more (suite split, docs/hub-move-plan.md): the hub
// service links the hub statically and the settings page is the panel's.
// The panel asks for the DLL's PATH only - to run regsvr32 on it (Refresh
// ASIO registrations, the endpoint and aggregate slot edits) and to show
// the registered file's version on the settings page's About tab. It is
// the REGISTERED file, never a copy found by some other rule: the one every
// DAW loads.
//
// Only when NOTHING is registered - ASIO registration is optional in the
// packaged installer - is the copy deployed beside the exe used
// (ResolveAsioDllPath): it is then the one regsvr32 should register.

#ifndef EMUSBK_ASIO_LOCATE_H
#define EMUSBK_ASIO_LOCATE_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// The first ASIO slot's CLSID — duplicated from emusbk_asio_dll.cpp.
extern const GUID kEmuAsioSlot0;

// The REGISTERED DLL's full path: the InprocServer32 of the first of the
// eight hardware slot CLSIDs that is registered. 1 = *out holds it
// (terminated), 0 = no hardware slot registered at all.
int ResolveRegisteredAsioDllPath(wchar_t* out, size_t cch);

// The DLL to register: the registered one, else emusbk_asio.dll beside
// this exe if it is there. 1 = *out holds it, 0 = neither.
int ResolveAsioDllPath(wchar_t* out, size_t cch);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_ASIO_LOCATE_H
