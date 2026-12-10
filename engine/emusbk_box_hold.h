// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_box_hold.h - Rule A (CLAUDE2.md): is a HOST holding this box's own
// ASIO entry open?
//
// A host that opens "ASIO 0404 (2) (emusbk)" raises the box's held signal
// (EMUSBK_BOX_HELD_EVT_FMT_A, EmuAsioDriver::init) for as long as it has the
// driver open; it dies with the host's process. While it exists, everything
// the hub does with that box yields: the pump and the multi-destination
// consumers (the supervisor's scan), the captures, the bridges' and the
// virtuals' direct routes, Identify and the latency calibration. They all
// ask HERE, so they cannot answer differently.
//
// Opened and closed, never held: holding the handle would keep the signal
// alive after the host let go. Cheap - one named-object lookup - but a
// kernel call all the same: supervisor and route-watcher ticks only, never
// an audio callback.

#ifndef EMUSBK_BOX_HOLD_H
#define EMUSBK_BOX_HOLD_H

#include "emusbk_os.h"
#include "emusbk_contract.h"
#include <stdlib.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

// By the box's identity hash - EmuFnv1aHashW(instance id), the hash in its
// hw_ key.
static __inline int EmuBoxHeldByHostHash(unsigned int hash) {
    char name[80];
    EmuBoxHeldEventNameA(hash, name, sizeof(name));
    return EmuEventExists(name);
}

// The box's firmware is being updated (EMUSBK_BOX_FWBUSY_EVT_FMT_A): nothing
// may open it, a host's own entry included.
static __inline int EmuBoxFwBusyHash(unsigned int hash) {
    char name[80];
    EmuBoxFwBusyEventNameA(hash, name, sizeof(name));
    return EmuEventExists(name);
}

// By its hw_ key ("hw_1a2b3c4d"). 0 for anything that is not one.
static __inline int EmuBoxHeldByHost(const wchar_t* hw_key) {
    if (!hw_key || wcsncmp(hw_key, L"hw_", 3) != 0) return 0;
    wchar_t* end = NULL;
    const unsigned long h = wcstoul(hw_key + 3, &end, 16);
    if (end == hw_key + 3) return 0;
    return EmuBoxHeldByHostHash((unsigned int)h);
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_BOX_HOLD_H
