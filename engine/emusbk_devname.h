// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_devname.h - what a box is CALLED. One name per box, everywhere.
//
// "0404 (2)": the model's short name and the box's number among the boxes
// of that model. The panel's Devices list, the routing matrix, the mixer
// strips and the Status page show exactly that, and a DAW lists the same
// box as "ASIO 0404 (2) (emusbk)". Every box is numbered, a lone one too,
// so a name never changes when a second box of its model arrives.
//
// THE NUMBER BELONGS TO THE BOX, not to a socket or to plug-in order. It
// is handed out once, by the ASIO registration (DllRegisterServer), and
// stored in the box's slot beside its identity:
//
//   HKLM\SOFTWARE\emusbk\Slots\<i>\InstanceId   the box (emusbk_identity.h)
//   HKLM\SOFTWARE\emusbk\Slots\<i>\Pid          its model
//   HKLM\SOFTWARE\emusbk\Slots\<i>\Number       its number
//   HKLM\SOFTWARE\emusbk\Slots\<i>\FriendlyName the ASIO name, derived
//
// A new box takes the LOWEST number its model's slots leave free; forget
// a box and its number is free again. Boxes registered together are
// numbered in instance-id order, so the result never depends on the order
// Windows happened to enumerate them in.
//
// A box with no slot - setup run without the ASIO option, or more boxes
// than slots - is named by the same rule computed on the spot
// (EmuDeviceDisplayNameW), so it gets the number registration would give
// it. The panel and the hub therefore agree with each other and, once it
// runs, with the registration.
//
// The model's FULL name (EmuFamilyNameForPid, "0404 USB") is not a
// display name. Presets record boxes by it and match on it, and the
// per-device DeviceName value carries it; it stays what it is.

#ifndef EMUSBK_DEVNAME_H
#define EMUSBK_DEVNAME_H

#include "emusbk_os.h"
#include "emusbk_contract.h"
#include "emusbk_settings.h"
#include "emusbk_transport.h"
#include "emusbk_limits.h"
#include <string.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

// Room for any name below, ASIO form included.
#define EMUSBK_DEV_NAME_CCH   48

// Numbers are 1..EMUSBK_DEV_NUMBER_MAX. Far above any rig: the slot table
// holds EMUSBK_MAX_DEVICES boxes of all models together.
#define EMUSBK_DEV_NUMBER_MAX 32

// The model's short name, keyed by USB PID beside EmuFamilyNameForPid.
// "USB" is dropped - every box is one - and the Tracker Pre is "Tracker".
static __inline const wchar_t* EmuModelShortNameW(unsigned pid) {
    switch (pid) {
        case 0x3F02: return L"0202";
        case 0x3F04: return L"0404";
        case 0x3F0A: return L"Tracker";
        case 0x3F19: return L"0204";
        default:     return L"E-mu";
    }
}

// "0404 (2)" - what the panel and the hub show.
static __inline void EmuDeviceNameW(unsigned pid, int number,
                                    wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    swprintf(out, cch, L"%ls (%d)", EmuModelShortNameW(pid),
             number > 0 ? number : 1);
}

// "ASIO 0404 (2) (emusbk)" - what a DAW lists. The same name, dressed.
static __inline void EmuDeviceAsioNameW(unsigned pid, int number,
                                        wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    swprintf(out, cch, L"ASIO %ls (%d) (emusbk)", EmuModelShortNameW(pid),
             number > 0 ? number : 1);
}

// "ASIO Aggr1 (emusbk)" - what a DAW lists for an AGGREGATE named "Aggr1":
// dressed like a box's entry. Only its ASIO host key, Description, CLSID
// label and getDriverName; the aggregate's own name stays the key of its
// rings, its settings and its routes. (Virtual endpoints keep their bare
// names.) Up to 78 characters for a 64-character name.
static __inline void EmuAggregateAsioNameW(const wchar_t* name,
                                           wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    swprintf(out, cch, L"ASIO %ls (emusbk)", name ? name : L"");
}

// Does `name` end in "(emusbk)" - the mark of this driver's ASIO entries?
// An endpoint called that could be registered under the same HKLM\SOFTWARE
// \ASIO key as a box's or an aggregate's entry, and one would overwrite the
// other; so no endpoint may be (VirtualNameCheck, PresetNameIsSafe).
static __inline int EmuNameLooksLikeAsioEntry(const wchar_t* name) {
    static const wchar_t kMark[] = L"(emusbk)";
    const size_t ml = sizeof(kMark) / sizeof(kMark[0]) - 1;
    if (!name) return 0;
    const size_t nl = wcslen(name);
    return nl >= ml && _wcsicmp(name + nl - ml, kMark) == 0;
}

// The (k+1)-th number `used` leaves free, k counting from 0. `used` has
// EMUSBK_DEV_NUMBER_MAX + 1 entries, indexed by number. 0 when none.
static __inline int EmuNthFreeNumber(const unsigned char* used, int k) {
    for (int n = 1; n <= EMUSBK_DEV_NUMBER_MAX; n++) {
        if (used[n]) continue;
        if (k == 0) return n;
        k--;
    }
    return 0;
}

// What slot `slot` records: the box, its model and its number. 1 only
// when all three are there - a slot written before numbers existed has
// no Pid or Number and answers 0. `inst` may be NULL.
static __inline int EmuSlotRead(int slot, wchar_t* inst, size_t inst_cch,
                                unsigned* pid, int* number) {
    wchar_t key[64];
    wchar_t id[128];
    swprintf(key, sizeof(key) / sizeof(key[0]), EMUSBK_REG_SLOTS_W L"\\%d", slot);
    DWORD p = 0, n = 0;
    if (inst && inst_cch) inst[0] = L'\0';
    if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"InstanceId",
                              id, sizeof(id) / sizeof(id[0]))) return 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Pid", &p) || p == 0) return 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Number", &n) ||
        n < 1 || n > EMUSBK_DEV_NUMBER_MAX) return 0;
    if (inst && inst_cch) swprintf(inst, inst_cch, L"%ls", id);
    if (pid)    *pid    = (unsigned)p;
    if (number) *number = (int)n;
    return 1;
}

// The model and number the slots give the box with this identity. 1 when
// a complete slot names it.
static __inline int EmuSlotNumberFor(const wchar_t* instance_id,
                                     unsigned* pid, int* number) {
    if (!instance_id || !instance_id[0]) return 0;
    for (int s = 0; s < EMUSBK_MAX_DEVICES; s++) {
        wchar_t inst[128];
        unsigned p = 0;
        int n = 0;
        if (!EmuSlotRead(s, inst, sizeof(inst) / sizeof(inst[0]), &p, &n)) continue;
        if (_wcsicmp(inst, instance_id) != 0) continue;
        if (pid)    *pid    = p;
        if (number) *number = n;
        return 1;
    }
    return 0;
}

// THE number of devs[idx], one of the `n` boxes connected now.
//
// Its slot's, when it has one. Otherwise the number registration would
// give it: the numbers this model's slots hold are taken, and the boxes
// of the model WITHOUT a slot share out the rest lowest first, in
// instance-id order - the order DllRegisterServer numbers new boxes in.
static __inline int EmuDeviceNumber(const EmusbkDeviceInfo* devs, int n, int idx) {
    if (!devs || idx < 0 || idx >= n) return 1;
    unsigned p = 0;
    int num = 0;
    if (EmuSlotNumberFor(devs[idx].instance_id, &p, &num) && p == devs[idx].pid) {
        return num;
    }
    unsigned char used[EMUSBK_DEV_NUMBER_MAX + 1];
    memset(used, 0, sizeof(used));
    for (int s = 0; s < EMUSBK_MAX_DEVICES; s++) {
        wchar_t inst[128];
        if (EmuSlotRead(s, inst, sizeof(inst) / sizeof(inst[0]), &p, &num) &&
            p == devs[idx].pid) {
            used[num] = 1;
        }
    }
    int k = 0;   // unslotted boxes of this model that come before us
    for (int i = 0; i < n; i++) {
        if (i == idx || devs[i].pid != devs[idx].pid) continue;
        unsigned pi = 0;
        int ni = 0;
        if (EmuSlotNumberFor(devs[i].instance_id, &pi, &ni) && pi == devs[i].pid) continue;
        if (_wcsicmp(devs[i].instance_id, devs[idx].instance_id) < 0) k++;
    }
    const int got = EmuNthFreeNumber(used, k);
    return got > 0 ? got : 1;
}

// THE name of devs[idx], one of the `n` boxes connected now: "0404 (2)".
static __inline void EmuDeviceDisplayNameW(const EmusbkDeviceInfo* devs, int n, int idx,
                                           wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    if (!devs || idx < 0 || idx >= n) { swprintf(out, cch, L"%ls", L"E-mu"); return; }
    EmuDeviceNameW(devs[idx].pid, EmuDeviceNumber(devs, n, idx), out, cch);
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_DEVNAME_H
