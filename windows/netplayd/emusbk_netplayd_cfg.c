// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_cfg.c — the Netplay's configuration on Windows (owner,
// 2026-12-06): its port and its allowed list in HKCU\Software\emusbk
// Netplay, and "Start with Windows" as a value under the user's Run key.
// Read and written by the tray (emusbk_netplayd_tray.c) only.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "emusbk_netplayd_app.h"
#include "../../net/emusbk_net_proto.h"
#include "../../hub/emusbk_strips.h"

// ---- addresses -----------------------------------------------------------------
// The rules are net/emusbk_netallow.h's, ONE copy with the hub's listening
// Vauxes.

int NpParseNet(const wchar_t* s, NpNet* out) {
    return EmuNetAllowParse(s, out);
}

void NpFormatIp(EmuNetU32 ip, wchar_t* out, size_t cch) {
    _snwprintf_s(out, cch, _TRUNCATE, L"%u.%u.%u.%u",
                 (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
}

void NpFormatNet(const NpNet* n, wchar_t* out, size_t cch) {
    EmuNetAllowFormat(n, out, cch);
}

// ---- the registry -----------------------------------------------------------------

unsigned NpCfgPort(void) {
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, NP_REG_PORT_W, RRF_RT_REG_DWORD, NULL,
                     &v, &cb) != ERROR_SUCCESS || v == 0 || v > 65535) {
        return EMUNET_DEFAULT_PORT;
    }
    return (unsigned)v;
}

int NpCfgSetPort(unsigned port) {
    const DWORD v = port == EMUNET_DEFAULT_PORT ? 0 : (DWORD)port;
    return RegSetKeyValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, NP_REG_PORT_W, REG_DWORD,
                           &v, sizeof(v)) == ERROR_SUCCESS;
}

int NpCfgLoadAllowed(NpNet* list, int max) {
    // 32 entries of at most "255.255.255.255/32" each: 20 characters with
    // the terminator. Room to spare for a hand-edited value.
    wchar_t buf[2048];
    DWORD cb = sizeof(buf) - 2 * sizeof(wchar_t);
    const wchar_t* p;
    int n = 0;
    memset(buf, 0, sizeof(buf));
    if (RegGetValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, NP_REG_ALLOWED_W, RRF_RT_REG_MULTI_SZ,
                     NULL, buf, &cb) != ERROR_SUCCESS) {
        return 0;
    }
    // The two terminators past the data are the memset's: a value written
    // without them still ends.
    for (p = buf; *p && n < max; p += wcslen(p) + 1) {
        NpNet e;
        int k, dup = 0;
        if (!NpParseNet(p, &e)) continue;       // a hand-edited line that is not one
        for (k = 0; k < n && !dup; k++) dup = list[k].ip == e.ip && list[k].mask == e.mask;
        if (!dup) list[n++] = e;
    }
    return n;
}

int NpCfgSaveAllowed(const NpNet* list, int n) {
    wchar_t buf[NP_ALLOWED_MAX * 24 + 2];
    size_t o = 0;
    int i;
    if (n > NP_ALLOWED_MAX) n = NP_ALLOWED_MAX;
    for (i = 0; i < n; i++) {
        NpFormatNet(&list[i], buf + o, _countof(buf) - o - 1);
        o += wcslen(buf + o) + 1;
    }
    buf[o++] = L'\0';                            // the list's end
    if (n == 0) buf[o++] = L'\0';                // an empty MULTI_SZ is two
    return RegSetKeyValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, NP_REG_ALLOWED_W, REG_MULTI_SZ,
                           buf, (DWORD)(o * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// ---- the strips -------------------------------------------------------------

static const wchar_t* const kStripField[7] = {
    L"Gain", L"Pan", L"Mute", L"Dim", L"DimPrev", L"Mono", L"MonoSrc"
};

static int StripValueGet(int which, int field, long* out) {
    wchar_t name[24];
    DWORD v = 0, cb = sizeof(v);
    _snwprintf_s(name, _countof(name), _TRUNCATE, L"%s%s",
                 which == NP_STRIP_IN ? L"In" : L"Out", kStripField[field]);
    if (RegGetValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, name, RRF_RT_REG_DWORD, NULL, &v, &cb) !=
        ERROR_SUCCESS) {
        return 0;
    }
    *out = (long)(LONG)v;                        // stored as the signed value's bits
    return 1;
}

static long Clamp(long v, long lo, long hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

void NpCfgStrip(int which, NpStripCfg* c) {
    long* const f[7] = { &c->gain_cdb, &c->pan, &c->mute, &c->dim, &c->dim_prev_cdb,
                         &c->mono, &c->mono_src };
    int i, have_gain;
    memset(c, 0, sizeof(*c));
    c->gain_cdb     = EMUSBK_STRIP_GAIN_UNITY;
    c->dim_prev_cdb = EMUSBK_STRIP_GAIN_UNITY;
    c->mono_src     = EMUSBK_MONO_FOLD;
    for (i = 0; i < 7; i++) StripValueGet(which, i, f[i]);
    have_gain = StripValueGet(which, 0, &c->gain_cdb);
    if (which == NP_STRIP_OUT && !have_gain) {
        // 1.0.0.10's output volume, once: tenths of a dB down, or mute.
        DWORD v = 0, cb = sizeof(v);
        if (RegGetValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, NP_REG_VOLUME_W, RRF_RT_REG_DWORD, NULL,
                         &v, &cb) == ERROR_SUCCESS) {
            if (v == 0xFFFFFFFFu) c->mute = 1;
            else                  c->gain_cdb = -(long)(v > 600u ? 600u : v) * 10L;
        }
    }
    // Anyone could have written these.
    c->gain_cdb     = Clamp(c->gain_cdb, EMUSBK_STRIP_GAIN_MIN, EMUSBK_STRIP_GAIN_MAX);
    c->dim_prev_cdb = Clamp(c->dim_prev_cdb, EMUSBK_STRIP_GAIN_MIN, EMUSBK_STRIP_GAIN_MAX);
    c->pan          = Clamp(c->pan, EMUSBK_STRIP_PAN_MIN, EMUSBK_STRIP_PAN_MAX);
    c->mute         = c->mute != 0;
    c->dim          = c->dim != 0;
    c->mono         = c->mono != 0;
    c->mono_src     = Clamp(c->mono_src, EMUSBK_MONO_FOLD, EMUSBK_MONO_RIGHT);
}

int NpCfgSetStrip(int which, const NpStripCfg* c) {
    const long v[7] = { c->gain_cdb, c->pan, c->mute, c->dim, c->dim_prev_cdb, c->mono,
                        c->mono_src };
    int i, ok = 1;
    for (i = 0; i < 7; i++) {
        wchar_t name[24];
        const DWORD d = (DWORD)(LONG)v[i];
        _snwprintf_s(name, _countof(name), _TRUNCATE, L"%s%s",
                     which == NP_STRIP_IN ? L"In" : L"Out", kStripField[i]);
        if (RegSetKeyValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, name, REG_DWORD, &d, sizeof(d)) !=
            ERROR_SUCCESS) {
            ok = 0;
        }
    }
    // The Out strip now carries the old volume: it is not read again.
    if (ok && which == NP_STRIP_OUT) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, NP_REG_KEY_W, NP_REG_VOLUME_W);
    }
    return ok;
}

int NpCfgRunAtLogon(void) {
    return RegGetValueW(HKEY_CURRENT_USER, NP_RUN_KEY_W, NP_RUN_VALUE_W, RRF_RT_REG_SZ, NULL,
                        NULL, NULL) == ERROR_SUCCESS;
}

int NpCfgSetRunAtLogon(int on) {
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 4];
    DWORD len;
    if (!on) {
        const LSTATUS r = RegDeleteKeyValueW(HKEY_CURRENT_USER, NP_RUN_KEY_W, NP_RUN_VALUE_W);
        return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
    }
    // This copy of the program, by its full path, quoted; no arguments - the
    // port comes from the configuration.
    len = GetModuleFileNameW(NULL, exe, _countof(exe));
    if (!len || len >= _countof(exe)) return 0;
    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\"", exe);
    return RegSetKeyValueW(HKEY_CURRENT_USER, NP_RUN_KEY_W, NP_RUN_VALUE_W, REG_SZ, cmd,
                           (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
