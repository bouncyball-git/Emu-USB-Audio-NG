// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_slots.cpp — the endpoint slot table's kind reader and its size, on Windows.
//
// The ASIO DLL registers one COM class per slot, and the hub walks the
// same slots for virtuals, bridges and aggregates. So this is in the
// shared static library both link (docs/hub-move-plan.md, step 1), moved
// unchanged from emusbk_asio_dll.cpp (2026-10-31). The slot NAME reader
// is the hub's, platform-neutral (hub/emusbk_hub_shared.cpp); Linux
// defines these two itself (hub/emusbk_hub_host_posix.cpp).

#include <windows.h>
#include <stdio.h>

#include "../../engine/emusbk_limits.h"     // EMU_SLOT_*, EMUSBK_VIRT_SLOT_HI
#include "../../engine/emusbk_contract.h"   // EMUSBK_REG_VIRTUALSLOTS_W

// How many endpoint slots exist: bridges and virtuals share one pool
// (emusbk_limits.h). The DLL's CLSID table for them must have exactly
// this many entries - emusbk_asio_dll.cpp checks that at compile time.
extern const int kEmuVirtualSlotCount = EMUSBK_VIRT_SLOT_HI;

// KIND of an endpoint slot: EMU_SLOT_VIRTUAL or EMU_SLOT_BRIDGE.
//
// Virtuals and BRIDGES (system-audio endpoints, kernel/bridge/README.md)
// share ONE pool of slots, because everything downstream is keyed by the
// bare NAME - the ring hash, the routing keys, the matrix labels, the
// mixer member list. The CLSID is only a consequence of being a slot,
// and only for virtuals. Sharing the pool means the matrix arrays, all
// sized 1 + MAX_VIRT_SLOTS + MAX_DEVS, need no second index space to
// keep in step.
//
// Absent or unreadable reads as VIRTUAL, so every slot written before
// this existed keeps its meaning.
int ReadVirtualSlotKind(int slot) {
    wchar_t key[80];
    _snwprintf_s(key, _countof(key), _TRUNCATE, L"%s\\%d", EMUSBK_REG_VIRTUALSLOTS_W, slot);
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"Kind",
                     RRF_RT_REG_DWORD, NULL, &v, &cb) != ERROR_SUCCESS) {
        return EMU_SLOT_VIRTUAL;
    }
    // Each known kind returned as itself; anything else reads as
    // VIRTUAL, so a slot written by a future build degrades to the
    // oldest meaning rather than to nothing.
    //
    // AGGREGATE used to fall into that else-branch, which made every
    // test for it dead code - the registration skip, and the hub's
    // slot-kind filter. It cost nothing while aggregates carried no
    // audio and would have cost the whole feature the moment they did.
    if (v == EMU_SLOT_BRIDGE)    return EMU_SLOT_BRIDGE;
    if (v == EMU_SLOT_AGGREGATE) return EMU_SLOT_AGGREGATE;
    return EMU_SLOT_VIRTUAL;
}
