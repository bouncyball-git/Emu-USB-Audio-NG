// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_settings.h - the settings store, read side.
//
// The hub reads its configuration - routing rows, mixer settings, channel
// strips, per-device settings, the virtual slot names - from a persistent
// store the panel writes. On Windows that store is the registry, and the
// KEY STRINGS in the shared code are the registry paths verbatim
// ("Software\\emusbk\\Routing\\<row>"): they are the contract between the
// panel and the hub, documented in CLAUDE2.md, and renaming them buys
// nothing. The Mac side maps the "Software\\emusbk\\" prefix onto its own
// store (a property list) and keeps the rest of the path as the key.
//
// Two scopes, because Windows has two: USER (HKCU - everything the user
// sets) and MACHINE (HKLM - the virtual slot table the installer writes).
// On the Mac both are the user's.
//
// Read side only. The writers are the panel (Windows, Win32 for now) and
// will move behind the same header with the model extraction
// (docs/macos-plan.md item 3).
//
// Values are DWORDs and strings; that is all the store has ever held.
// Enumeration is index-based so the hub's loops keep their shape: a
// value that is not a DWORD comes back with *is_dword = 0, exactly as
// RegEnumValueW's type check saw it.

#ifndef EMUSBK_SETTINGS_H
#define EMUSBK_SETTINGS_H

#include "emusbk_os.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EMU_SETTINGS_USER    0
#define EMU_SETTINGS_MACHINE 1

#ifdef _WIN32

typedef struct EmuSettingsKey { HKEY h; } EmuSettingsKey;

static __inline HKEY EmuSettingsRoot_(int scope) {
    return scope == EMU_SETTINGS_MACHINE ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
}

// 1 = present as a DWORD, *out filled. 0 = absent, wrong type, or no key.
static __inline int EmuSettingsGetDword(int scope, const wchar_t* key,
                                        const wchar_t* name, DWORD* out) {
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(EmuSettingsRoot_(scope), key, name, RRF_RT_REG_DWORD,
                     NULL, &v, &cb) != ERROR_SUCCESS) return 0;
    *out = v;
    return 1;
}

// 1 = present as a string and non-empty; out always terminated.
static __inline int EmuSettingsGetString(int scope, const wchar_t* key,
                                         const wchar_t* name, wchar_t* out, size_t cch) {
    HKEY h = NULL;
    DWORD type = 0, bytes;
    LSTATUS ls;
    size_t chars;
    if (!out || cch == 0) return 0;
    out[0] = L'\0';
    if (RegOpenKeyExW(EmuSettingsRoot_(scope), key, 0, KEY_QUERY_VALUE, &h) != ERROR_SUCCESS) return 0;
    bytes = (DWORD)(cch * sizeof(wchar_t));
    ls = RegQueryValueExW(h, name, NULL, &type, (BYTE*)out, &bytes);
    RegCloseKey(h);
    if (ls != ERROR_SUCCESS || type != REG_SZ) { out[0] = L'\0'; return 0; }
    // RegQueryValueExW does not guarantee a terminator. Terminate at the
    // RETURNED length, not merely at the end of the buffer - a short,
    // unterminated value otherwise leaves the caller reading whatever
    // uninitialised stack sits past `bytes`.
    chars = (size_t)bytes / sizeof(wchar_t);
    if (chars >= cch) chars = cch - 1;
    out[chars] = L'\0';
    return out[0] != L'\0';
}

// Open a key for enumeration. 1 = it exists.
static __inline int EmuSettingsOpen(int scope, const wchar_t* key, EmuSettingsKey* k) {
    k->h = NULL;
    return RegOpenKeyExW(EmuSettingsRoot_(scope), key, 0,
                         KEY_QUERY_VALUE | KEY_ENUMERATE_SUB_KEYS, &k->h) == ERROR_SUCCESS;
}

// The idx-th value: 1 = got one (name filled; *is_dword says whether
// *value is meaningful), 0 = no more.
static __inline int EmuSettingsEnumValue(EmuSettingsKey* k, unsigned idx,
                                         wchar_t* name, size_t cch,
                                         int* is_dword, DWORD* value) {
    DWORD ncch = (DWORD)cch;
    DWORD type = 0, data = 0, cb = sizeof(data);
    LSTATUS ls = RegEnumValueW(k->h, idx, name, &ncch, NULL, &type, (BYTE*)&data, &cb);
    if (ls == ERROR_NO_MORE_ITEMS) return 0;
    if (ls != ERROR_SUCCESS && ls != ERROR_MORE_DATA) return 0;
    *is_dword = (ls == ERROR_SUCCESS && type == REG_DWORD);
    *value    = *is_dword ? data : 0;
    return 1;
}

// The idx-th subkey: 1 = got one, 0 = no more.
static __inline int EmuSettingsEnumSubkey(EmuSettingsKey* k, unsigned idx,
                                          wchar_t* name, size_t cch) {
    DWORD ncch = (DWORD)cch;
    return RegEnumKeyExW(k->h, idx, name, &ncch, NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
}

static __inline void EmuSettingsClose(EmuSettingsKey* k) {
    if (k->h) { RegCloseKey(k->h); k->h = NULL; }
}

// ---- write side (the panel's) -------------------------------------------
// Every write creates the key if it is missing; 1 = done.
static __inline int EmuSettingsEnsureKey(int scope, const wchar_t* key) {
    HKEY h = NULL;
    if (RegCreateKeyExW(EmuSettingsRoot_(scope), key, 0, NULL, 0, KEY_WRITE, NULL, &h, NULL)
        != ERROR_SUCCESS) return 0;
    RegCloseKey(h);
    return 1;
}
static __inline int EmuSettingsSetDword(int scope, const wchar_t* key, const wchar_t* name, DWORD v) {
    HKEY h = NULL;
    LSTATUS ls;
    if (RegCreateKeyExW(EmuSettingsRoot_(scope), key, 0, NULL, 0, KEY_SET_VALUE, NULL, &h, NULL)
        != ERROR_SUCCESS) return 0;
    ls = RegSetValueExW(h, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    RegCloseKey(h);
    return ls == ERROR_SUCCESS;
}
static __inline int EmuSettingsSetString(int scope, const wchar_t* key, const wchar_t* name, const wchar_t* v) {
    HKEY h = NULL;
    LSTATUS ls;
    if (RegCreateKeyExW(EmuSettingsRoot_(scope), key, 0, NULL, 0, KEY_SET_VALUE, NULL, &h, NULL)
        != ERROR_SUCCESS) return 0;
    ls = RegSetValueExW(h, name, 0, REG_SZ, (const BYTE*)v,
                        (DWORD)((wcslen(v) + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return ls == ERROR_SUCCESS;
}
// 1 = the value is gone (absent counts as gone).
static __inline int EmuSettingsDeleteValue(int scope, const wchar_t* key, const wchar_t* name) {
    HKEY h = NULL;
    LSTATUS ls;
    if (RegOpenKeyExW(EmuSettingsRoot_(scope), key, 0, KEY_SET_VALUE, &h) != ERROR_SUCCESS) return 1;
    ls = RegDeleteValueW(h, name);
    RegCloseKey(h);
    return ls == ERROR_SUCCESS || ls == ERROR_FILE_NOT_FOUND;
}
// The key and everything under it. 1 = gone (absent counts as gone).
static __inline int EmuSettingsDeleteKey(int scope, const wchar_t* key) {
    LSTATUS ls = RegDeleteTreeW(EmuSettingsRoot_(scope), key);
    return ls == ERROR_SUCCESS || ls == ERROR_FILE_NOT_FOUND;
}
// Everything UNDER the key goes, the key itself stays (a watcher may
// hold it open). 1 = done (absent counts as done).
static __inline int EmuSettingsClearKey(int scope, const wchar_t* key) {
    HKEY h = NULL;
    LSTATUS ls;
    if (RegCreateKeyExW(EmuSettingsRoot_(scope), key, 0, NULL, REG_OPTION_NON_VOLATILE,
                        KEY_ALL_ACCESS, NULL, &h, NULL) != ERROR_SUCCESS) return 0;
    ls = RegDeleteTreeW(h, NULL);
    RegCloseKey(h);
    return ls == ERROR_SUCCESS || ls == ERROR_FILE_NOT_FOUND;
}
// Copy a key tree onto another (a rename is copy + delete). 1 = done.
//
// The destination is opened KEY_ALL_ACCESS, not KEY_WRITE: RegCopyTreeW
// returns ERROR_ACCESS_DENIED with anything less (measured 2026-09-12;
// the documentation says KEY_CREATE_SUB_KEY | KEY_SET_VALUE suffice, and
// it is wrong). KEY_WRITE here cost every rename its routing and strip
// for a week, silently - the copy failed, so the delete was skipped and
// the state stayed under the old name. macos/tools/os_test.c checks it.
static __inline int EmuSettingsCopyKey(int scope, const wchar_t* from, const wchar_t* to) {
    HKEY src = NULL, dst = NULL;
    LSTATUS ls;
    if (RegOpenKeyExW(EmuSettingsRoot_(scope), from, 0, KEY_READ, &src) != ERROR_SUCCESS) return 0;
    if (RegCreateKeyExW(EmuSettingsRoot_(scope), to, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &dst, NULL)
        != ERROR_SUCCESS) { RegCloseKey(src); return 0; }
    ls = RegCopyTreeW(src, NULL, dst);
    RegCloseKey(dst); RegCloseKey(src);
    return ls == ERROR_SUCCESS;
}

// ---- change notification ---------------------------------------------------
// A watch on a key: armed once, then "did anything under it change since
// the last check" polled with EmuSettingsWatchChanged. A key that does
// not exist yet arms when it appears (the check re-arms).
typedef struct EmuSettingsWatch {
    HKEY     key;
    EmuEvent evt;
} EmuSettingsWatch;

static __inline int EmuSettingsWatchArm(EmuSettingsWatch* w, int scope, const wchar_t* key) {
    if (!EmuEventValid(&w->evt) && !EmuEventCreate(&w->evt, 0)) return 0;   // auto-reset
    if (!w->key &&
        RegOpenKeyExW(EmuSettingsRoot_(scope), key, 0, KEY_NOTIFY, &w->key) != ERROR_SUCCESS) {
        w->key = NULL;
        return 0;
    }
    if (RegNotifyChangeKeyValue(w->key, TRUE,
                                REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET |
                                REG_NOTIFY_THREAD_AGNOSTIC,
                                w->evt.h, TRUE) != ERROR_SUCCESS) {
        RegCloseKey(w->key);       // deleted under us: reopen next check
        w->key = NULL;
        return 0;
    }
    return 1;
}
// 1 = a change was signalled since the last call (the watch re-arms itself).
static __inline int EmuSettingsWatchChanged(EmuSettingsWatch* w, int scope, const wchar_t* key) {
    int changed = 0;
    if (!w->key) {
        changed = 1;                 // never armed, or the key went away
        EmuSettingsWatchArm(w, scope, key);
    } else if (EmuEventIsSet(&w->evt)) {
        changed = 1;
        EmuSettingsWatchArm(w, scope, key);
    }
    return changed;
}
static __inline void EmuSettingsWatchClose(EmuSettingsWatch* w) {
    if (w->key) { RegCloseKey(w->key); w->key = NULL; }
    EmuEventClose(&w->evt);
}

// IS THE SYSTEM-AUDIO BRIDGE AVAILABLE ON THIS MACHINE?
//
// On Windows a bridge is a device node of emusbk_bridge.sys, and the
// driver is an OPTIONAL part of the install (the packaged installer's
// "System-audio bridge" component). Without it a bridge slot can still
// exist - settings kept across an uninstall, or the component unticked on
// an upgrade - but nothing can ever make it a Windows audio device, so the
// model leaves such slots out (VirtualsEnumerate) and offers no way to
// create one (CountCreatableOfKind). The slots themselves are kept, names
// and routing intact, for the day the driver comes back.
//
// Available = the driver PACKAGE is staged in the DriverStore (what a
// bridge node needs in order to be created, even before the first one
// exists), or the service is registered (a node has bound to it). The
// uninstaller removes both. Cheap enough to ask on every enumeration: one
// directory probe, one registry open, and only when a bridge slot exists.
static __inline int EmuBridgeAvailable(void) {
    wchar_t pat[MAX_PATH];
    const UINT n = GetSystemWindowsDirectoryW(pat, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 80) {
        wcscat_s(pat, MAX_PATH,
                 L"\\System32\\DriverStore\\FileRepository\\emusbk_bridge.inf_*");
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd,
                                    FindExSearchLimitToDirectories, NULL, 0);
        if (f != INVALID_HANDLE_VALUE) {
            FindClose(f);
            return 1;
        }
    }
    HKEY k = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Services\\emusbk_bridge",
                      0, KEY_QUERY_VALUE, &k) == ERROR_SUCCESS) {
        RegCloseKey(k);
        return 1;
    }
    return 0;
}

#else  /* !_WIN32: engine/emusbk_settings_file.c (Linux and the Mac) */

// See the Windows twin above. Nothing here is an optional driver, so the
// bridge kind is always available - which is what it has always been.
static inline int EmuBridgeAvailable(void) { return 1; }

typedef struct EmuSettingsKey { void* impl; } EmuSettingsKey;
int  EmuSettingsGetDword(int scope, const wchar_t* key, const wchar_t* name, DWORD* out);
int  EmuSettingsGetString(int scope, const wchar_t* key, const wchar_t* name, wchar_t* out, size_t cch);
int  EmuSettingsOpen(int scope, const wchar_t* key, EmuSettingsKey* k);
int  EmuSettingsEnumValue(EmuSettingsKey* k, unsigned idx, wchar_t* name, size_t cch, int* is_dword, DWORD* value);
int  EmuSettingsEnumSubkey(EmuSettingsKey* k, unsigned idx, wchar_t* name, size_t cch);
void EmuSettingsClose(EmuSettingsKey* k);

int  EmuSettingsEnsureKey(int scope, const wchar_t* key);
int  EmuSettingsSetDword(int scope, const wchar_t* key, const wchar_t* name, DWORD v);
int  EmuSettingsSetString(int scope, const wchar_t* key, const wchar_t* name, const wchar_t* v);
int  EmuSettingsDeleteValue(int scope, const wchar_t* key, const wchar_t* name);
int  EmuSettingsDeleteKey(int scope, const wchar_t* key);
int  EmuSettingsClearKey(int scope, const wchar_t* key);
int  EmuSettingsCopyKey(int scope, const wchar_t* from, const wchar_t* to);

typedef struct EmuSettingsWatch { void* impl; EmuEvent evt; } EmuSettingsWatch;
int  EmuSettingsWatchArm(EmuSettingsWatch* w, int scope, const wchar_t* key);
int  EmuSettingsWatchChanged(EmuSettingsWatch* w, int scope, const wchar_t* key);
void EmuSettingsWatchClose(EmuSettingsWatch* w);

#endif

#ifdef __cplusplus
}
#endif
#endif /* EMUSBK_SETTINGS_H */
