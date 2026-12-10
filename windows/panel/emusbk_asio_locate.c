// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio_locate.c — where the registered emusbk_asio.dll is.
// Linked into emusbk_panel.exe and emusbk_hubd.exe; see the header.

#include "emusbk_asio_locate.h"

#include <objbase.h>     // StringFromGUID2
#include <stdio.h>
#include <stdlib.h>      // _countof
#include <wchar.h>

// =====================================================================
// First slot CLSID — duplicated from emusbk_asio_dll.cpp.
// We need it to look up the DLL path from
// HKLM\SOFTWARE\Classes\CLSID\{guid}\InprocServer32. Stable forever
// because changing it would break every host's saved driver picks.
//   {B7E4D5A1-2F3D-4A8B-9C1E-7D5A8C3F2E4B}
// The other seven hardware slots are the same GUID with Data1 counting
// up (CLSID_EmuAsio_Slot[] in emusbk_asio_dll.cpp: ...A1 to ...A8).
// =====================================================================
const GUID kEmuAsioSlot0 = {
    0xB7E4D5A1, 0x2F3D, 0x4A8B,
    { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B }
};
#define EMU_ASIO_HW_SLOTS 8

// InprocServer32 of one CLSID, terminated. 1 = found.
static int ClsidServerPath(const GUID* g, wchar_t* out, size_t cch) {
    if (!g || !out || cch == 0) return 0;
    wchar_t guid_str[64];
    if (!StringFromGUID2(g, guid_str, (int)_countof(guid_str))) return 0;

    wchar_t key[256];
    swprintf(key, _countof(key),
             L"SOFTWARE\\Classes\\CLSID\\%s\\InprocServer32", guid_str);

    HKEY h;
    LONG rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_READ, &h);
    if (rc != ERROR_SUCCESS) return 0;

    DWORD type = 0;
    DWORD size = (DWORD)(cch * sizeof(wchar_t));
    out[0] = L'\0';
    rc = RegQueryValueExW(h, NULL, NULL, &type, (LPBYTE)out, &size);
    RegCloseKey(h);
    if (rc != ERROR_SUCCESS) return 0;
    if (type != REG_SZ && type != REG_EXPAND_SZ) return 0;
    // RegQueryValueExW does not promise a terminator; this string goes
    // straight into a regsvr32 command line. Terminate at the returned length.
    size_t chars = (size_t)size / sizeof(wchar_t);
    if (chars >= cch) chars = cch - 1;
    out[chars] = L'\0';
    return out[0] != L'\0';
}

int ResolveRegisteredAsioDllPath(wchar_t* out, size_t cch) {
    if (!out || cch == 0) return 0;
    // EVERY hardware slot, slot 0 first. Slot 0 alone was the rule, and
    // slot 0 can be EMPTY while the DLL is registered: a box keeps the
    // slot it was first given, so after identity drift the bound boxes
    // can all sit on later slots (measured 2026-09-20: the 0204 on 5, the
    // Tracker Pre on 4, slot 0 unused) - and the hub then refused to start
    // on a machine where every DAW still loaded the DLL fine.
    for (int i = 0; i < EMU_ASIO_HW_SLOTS; i++) {
        GUID g = kEmuAsioSlot0;
        g.Data1 += (unsigned long)i;
        if (ClsidServerPath(&g, out, cch)) return 1;
    }
    return 0;
}

int ResolveAsioDllPath(wchar_t* out, size_t cch) {
    if (!out || cch == 0) return 0;
    if (ResolveRegisteredAsioDllPath(out, cch)) return 1;

    // NOTHING REGISTERED: the copy deployed beside this exe.
    //
    // The registration is ASIO's - the entries a DAW lists - and it is
    // optional: the packaged installer's "Register ASIO drivers" can be
    // left unticked, and then no CLSID exists at all. With nothing
    // registered no DAW loads ANY copy, so the rule the header states - the
    // file the DAWs load - has nothing to disagree with; the deployed one
    // beside us is the only candidate, and the one to register. Both
    // installers put it there. (Until the suite split the hub service and
    // the panel LOADED it, as the engine; neither does now.)
    wchar_t self[MAX_PATH];
    const DWORD n = GetModuleFileNameW(NULL, self, (DWORD)_countof(self));
    if (n == 0 || n >= _countof(self)) return 0;
    wchar_t* bs = wcsrchr(self, L'\\');
    if (!bs) return 0;
    bs[1] = L'\0';
    if (wcslen(self) + wcslen(L"emusbk_asio.dll") + 1 > cch) return 0;
    wcscpy_s(out, cch, self);
    wcscat_s(out, cch, L"emusbk_asio.dll");
    if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES) {
        out[0] = L'\0';
        return 0;
    }
    return 1;
}
