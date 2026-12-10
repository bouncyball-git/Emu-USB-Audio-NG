// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netallow.h — who may connect: the ALLOWED LIST's rules, in ONE
// copy (docs/vaux-plan.md): the Netplay's (decision 7) and a hub's
// listening Vauxes' (decision 9) read and write their lists with these.
//
// An entry is an IPv4 address ("192.168.1.20") or a network
// ("192.168.1.0/24"). This computer (127.0.0.0/8) is always allowed, and
// an empty list = this computer only.
//
// Plain C, header-only, nothing newer than C89 and <wchar.h>: the Netplay
// builds it for Windows 98 too.
#ifndef EMUSBK_NETALLOW_H
#define EMUSBK_NETALLOW_H

#include <stddef.h>
#include <wchar.h>
#include "emusbk_net_proto.h"

// One entry. `ip` is stored already masked; both in host order, as the
// net/ shim gives addresses.
typedef struct {
    EmuNetU32 ip;
    EmuNetU32 mask;
} EmuNetAllow;
#define EMUNET_ALLOWED_MAX  32

// One decimal number of at most `digits` digits at *p, advanced past it.
// -1 = none there, or a longer one.
static __inline long EmuNetAllowNum_(const wchar_t** p, int digits) {
    long v = 0;
    int n = 0;
    while (**p >= L'0' && **p <= L'9' && n < digits) {
        v = v * 10 + (**p - L'0');
        (*p)++;
        n++;
    }
    if (!n || (**p >= L'0' && **p <= L'9')) return -1;
    return v;
}

// One entry, the whole of `s` (spaces and tabs around it allowed). 1 = an
// entry, 0 = not one.
static __inline int EmuNetAllowParse(const wchar_t* s, EmuNetAllow* out) {
    EmuNetU32 ip = 0;
    long bits = 32;
    int i;
    if (!s || !out) return 0;
    while (*s == L' ' || *s == L'\t') s++;
    for (i = 0; i < 4; i++) {
        const long b = EmuNetAllowNum_(&s, 3);
        if (b < 0 || b > 255) return 0;
        ip = (ip << 8) | (EmuNetU32)b;
        if (i < 3) {
            if (*s != L'.') return 0;
            s++;
        }
    }
    if (*s == L'/') {
        s++;
        bits = EmuNetAllowNum_(&s, 2);
        if (bits < 0 || bits > 32) return 0;
    }
    while (*s == L' ' || *s == L'\t') s++;
    if (*s) return 0;
    out->mask = bits == 0 ? 0u : (0xFFFFFFFFu << (32 - bits));
    out->ip   = ip & out->mask;
    return 1;
}

// An entry as text: "a.b.c.d", or "a.b.c.d/bits" for a network. `cch` of
// 20 holds any.
static __inline void EmuNetAllowFormat(const EmuNetAllow* e, wchar_t* out, size_t cch) {
    wchar_t buf[24];
    size_t o = 0, k;
    int i, bits = 0;
    EmuNetU32 m = e->mask;
    while (m & 0x80000000u) { bits++; m <<= 1; }
    for (i = 3; i >= 0; i--) {
        const unsigned b = (unsigned)(e->ip >> (8 * i)) & 255u;
        if (b >= 100) buf[o++] = (wchar_t)(L'0' + b / 100);
        if (b >= 10)  buf[o++] = (wchar_t)(L'0' + (b / 10) % 10);
        buf[o++] = (wchar_t)(L'0' + b % 10);
        if (i) buf[o++] = L'.';
    }
    if (bits != 32) {
        buf[o++] = L'/';
        if (bits >= 10) buf[o++] = (wchar_t)(L'0' + bits / 10);
        buf[o++] = (wchar_t)(L'0' + bits % 10);
    }
    buf[o] = L'\0';
    if (!out || !cch) return;
    for (k = 0; k + 1 < cch && buf[k]; k++) out[k] = buf[k];
    out[k] = L'\0';
}

// May `ip` connect? This computer always; else an entry that holds it.
static __inline int EmuNetAllowMatch(const EmuNetAllow* list, int n, EmuNetU32 ip) {
    int i;
    if ((ip >> 24) == 127u) return 1;
    for (i = 0; i < n; i++) {
        if ((ip & list[i].mask) == list[i].ip) return 1;
    }
    return 0;
}

// A whole list in ONE string, entries apart by commas, semicolons or
// white space (the hub's setting, EMUSBK_VAUX_LISTEN_ALLOWED_W). What is
// not an entry, and a repeat, is skipped. How many went into `list`.
static __inline int EmuNetAllowParseList(const wchar_t* s, EmuNetAllow* list, int max) {
    int n = 0;
    if (!s) return 0;
    while (*s && n < max) {
        wchar_t one[48];
        size_t k = 0;
        EmuNetAllow e;
        while (*s == L',' || *s == L';' || *s == L' ' || *s == L'\t' ||
               *s == L'\r' || *s == L'\n') {
            s++;
        }
        while (*s && *s != L',' && *s != L';' && *s != L' ' && *s != L'\t' &&
               *s != L'\r' && *s != L'\n') {
            if (k + 1 < sizeof(one) / sizeof(one[0])) one[k++] = *s;
            s++;
        }
        one[k] = L'\0';
        if (k && EmuNetAllowParse(one, &e)) {
            int i, dup = 0;
            for (i = 0; i < n && !dup; i++) dup = list[i].ip == e.ip && list[i].mask == e.mask;
            if (!dup) list[n++] = e;
        }
    }
    return n;
}

// ...and back: the entries apart by ", ". `cch` of EMUNET_ALLOWED_MAX * 22
// holds any list.
static __inline void EmuNetAllowFormatList(const EmuNetAllow* list, int n, wchar_t* out,
                                           size_t cch) {
    size_t o = 0;
    int i;
    if (!out || !cch) return;
    out[0] = L'\0';
    for (i = 0; i < n; i++) {
        wchar_t one[24];
        size_t k;
        EmuNetAllowFormat(&list[i], one, sizeof(one) / sizeof(one[0]));
        if (i) {
            if (o + 3 >= cch) break;
            out[o++] = L',';
            out[o++] = L' ';
        }
        for (k = 0; one[k] && o + 1 < cch; k++) out[o++] = one[k];
        out[o] = L'\0';
    }
}

#endif /* EMUSBK_NETALLOW_H */
