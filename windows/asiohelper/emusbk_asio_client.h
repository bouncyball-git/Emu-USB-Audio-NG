// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio_client.h — a third-party ASIO driver as a Vaux's device here
// (docs/vaux-plan.md, item 9): the same calls as the Windows-audio backend
// (windows/netplayd/emusbk_netplayd.h), the driver hosted in a helper
// process (emusbk_asiohelper.exe, emusbk_asio_ipc.h).
//
// TWO BUILDS of emusbk_asio_client.c: the audio service's, whole; the
// panel's, NP_LIST_ONLY (windows/panel/emusbk_panel_asiolist.c), the list
// alone - the Vaux dialog offers the very ids the service opens.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "../netplayd/emusbk_netplayd.h"    // NpOpened, NpCapSink, EmuNetEndpoint

// 1 = `id` names an ASIO pair (EMU_ASIO_ID_PREFIX), not a Windows endpoint.
int NpAsioIsId(const char* id);
// The same for an id as the settings keep it (UTF-16), and the driver's
// name into `out`. 0 = not an ASIO pair.
int NpAsioDriverOf(const wchar_t* id, wchar_t* out, size_t cch);

// Every third-party 64-bit ASIO driver's stereo pairs, outputs and inputs,
// into `eps` (api EMUNET_API_ASIO, mode EMUNET_MODE_DRIVER); how many. This
// suite's own driver is left out. Each driver is asked by a helper process
// of its own, given a few seconds: one that hangs is left out, not waited on.
int NpAsioList(EmuNetEndpoint* eps, int max);

#ifndef NP_LIST_ONLY
typedef struct NpAsioStream NpAsioStream;
// As NpWasapiOpen / NpWasapiCaptureOpen (emusbk_netplayd.h). The driver is
// run at `rate` or the open fails: the source dictates the driver's rate
// (owner, 2026-12-08). Two pairs of one driver share its helper, at one rate.
// `opened->mode` is EMUNET_MODE_DRIVER and `device_frames` one bufferSwitch.
NpAsioStream* NpAsioOpen(const char* id, EmuNetU32 rate, EmuNetRecv* recv,
                         NpOpened* opened, char* err, int errcap);
NpAsioStream* NpAsioCaptureOpen(const char* id, EmuNetU32 rate, NpCapSink sink, void* user,
                                NpOpened* opened, char* err, int errcap);
// Nonzero once the helper has failed, ended or stopped ticking.
int           NpAsioFailed(NpAsioStream* s);
// Nonzero when it failed because the driver asked to be reset (its settings
// changed): nothing is wrong, and it may be opened again at once.
int           NpAsioResetAsked(NpAsioStream* s);
// An input's blocks lost for want of room (the helper's count).
unsigned long NpAsioGlitches(NpAsioStream* s);
// 1 = closed (always: the pump holds no stream while it waits).
int           NpAsioClose(NpAsioStream* s);
#endif

#ifdef __cplusplus
}
#endif
