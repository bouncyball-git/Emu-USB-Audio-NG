// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_host_posix.cpp - what the hub expects its host to define, for
// the POSIX hosts (linux/hubd and macos/hubd; it was linux/hubd/hub_host.cpp
// until the Mac needed the same two definitions). On Windows the hub's host
// defines these itself (windows/shared/emusbk_slots.cpp), and this file is not in its source list
// (Get-EmuHubSources) - the guard below says so twice. Both read the slot
// table through the settings store.

#ifndef _WIN32

#include "emusbk_hub_internal.h"
#include "../engine/emusbk_settings.h"
#include "../engine/emusbk_limits.h"

// The slot table's size. On Windows it is the length of the CLSID table
// each slot registers under (32); the model's EMU_MODEL_MAX_SLOTS is the
// same number, and the panel's slot pool is sized by it.
extern const int kEmuVirtualSlotCount = 32;

// VirtualSlots\<slot>\Kind: each known kind as itself, anything else as
// VIRTUAL, so a slot written by a future build degrades to the oldest
// meaning rather than to nothing. A missing value is VIRTUAL too: the
// slots written before kinds existed carry none.
int ReadVirtualSlotKind(int slot) {
    wchar_t key[80];
    DWORD v = 0;
    _snwprintf_s(key, _countof(key), _TRUNCATE, L"SOFTWARE\\emusbk\\VirtualSlots\\%d", slot);
    if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &v)) return EMU_SLOT_VIRTUAL;
    if (v == EMU_SLOT_BRIDGE)    return EMU_SLOT_BRIDGE;
    if (v == EMU_SLOT_AGGREGATE) return EMU_SLOT_AGGREGATE;
    return EMU_SLOT_VIRTUAL;
}

#endif /* !_WIN32 */
