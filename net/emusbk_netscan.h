// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netscan.h — SCAN NETWORK's rules (Windows and the Mac panels,
// 2026-12-08): which ports, which hosts. ONE copy; each panel does the
// connects its platform's way (windows/panel/emusbk_panel_netscan.c,
// macos/app/panel_net.c PanelNetSweep).
//
// No discovery message exists in the protocol, so a scan asks the network
// the way Find asks one address: a TCP connect to the port on every host of
// each subnet the computer is on - all at once, non-blocking, a short time
// to answer - then Find's own HELLO and LIST to each that accepted.
//
// THE PORTS (owner, 2026-12-08): 47000, 47001 and 47002 on every host - a
// Netplay's default, a hub's beside a Netplay (emusbk_netplay_id.h), and
// one more - so every Netplay and listening hub is found wherever it sits.
// A port of the dialog's own outside them is asked ALONE instead.
//
// Plain C, header-only.
#ifndef EMUSBK_NETSCAN_H
#define EMUSBK_NETSCAN_H

#include <string.h>
#include "emusbk_net_proto.h"

#define EMUNET_SCAN_PORT_FIRST  EMUNET_DEFAULT_PORT   // 47000
#define EMUNET_SCAN_PORT_COUNT  3                     // ...47001, 47002
#define EMUNET_SCAN_MAX_PORTS   (EMUNET_SCAN_PORT_COUNT + 1)
#define EMUNET_SCAN_CONNECT_MS  600     // a LAN answers a connect in milliseconds
#define EMUNET_SCAN_MAX_HOSTS   2048    // addresses, every subnet together
#define EMUNET_SCAN_MAX_FOUND   32      // Netplays and hubs listed
#define EMUNET_SCAN_MAX_SUBNETS 8

// Is `port` one of the three a scan asks by default?
static __inline int EmuNetScanStdPort(unsigned port) {
    return port >= EMUNET_SCAN_PORT_FIRST && port < EMUNET_SCAN_PORT_FIRST + EMUNET_SCAN_PORT_COUNT;
}

// The ports to ask, into `ports` (room for EMUNET_SCAN_MAX_PORTS): the
// three - or, when the dialog's port `extra` is another valid one, THAT
// PORT ALONE (owner, 2026-12-09: whoever sets a port of their own knows
// what they need). How many.
static __inline int EmuNetScanPorts(unsigned extra, unsigned* ports) {
    int n = 0, i;
    if (extra > 0 && extra <= 65535 && !EmuNetScanStdPort(extra)) {
        ports[n++] = extra;
        return n;
    }
    for (i = 0; i < EMUNET_SCAN_PORT_COUNT; i++) ports[n++] = EMUNET_SCAN_PORT_FIRST + (unsigned)i;
    return n;
}

// THE ADDRESS FIELD SAYS WHICH (owner, 2026-12-09): "Address or Net/Mask".
// A network - "192.168.1.0/24" or "192.168.1.0/255.255.255.0" (host bits
// allowed: 192.168.1.7/24 is 192.168.1.0/24) - is for Scan network; an IP
// address or a computer name is for Find endpoints; empty is for neither.
// The widest network a scan takes: /21, 2,046 hosts (EMUNET_SCAN_MAX_HOSTS).
#define EMUNET_SCAN_MIN_BITS 21
#define EMUNET_SCAN_MAX_BITS 30

// "a.b.c.d" at *p, advancing past it. 1 = four octets of 0-255.
static __inline int EmuNetScanDotted(const char** p, EmuNetU32* out) {
    EmuNetU32 v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        unsigned o = 0;
        int d = 0;
        if (i > 0) {
            if (**p != '.') return 0;
            (*p)++;
        }
        while (**p >= '0' && **p <= '9' && d < 4) { o = o * 10 + (unsigned)(**p - '0'); (*p)++; d++; }
        if (d == 0 || d > 3 || o > 255) return 0;
        v = (v << 8) | o;
    }
    *out = v;
    return 1;
}

// Is `s` a network ("a.b.c.d/bits" or "a.b.c.d/m.m.m.m", a contiguous
// mask)? 1 = yes: its network address (host order) in *net, its prefix
// length in *bits. Leading and trailing blanks allowed.
static __inline int EmuNetScanParseNet(const char* s, EmuNetU32* net, int* bits) {
    EmuNetU32 addr, mask;
    const char* q;
    int b = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (!EmuNetScanDotted(&s, &addr) || *s++ != '/') return 0;
    for (q = s; *q && *q != '.'; q++) {}
    if (*q == '.') {                                    // a dotted mask
        EmuNetU32 m;
        if (!EmuNetScanDotted(&s, &mask)) return 0;
        for (m = mask; m & 0x80000000u; m <<= 1) b++;
        if (b < 32 && (EmuNetU32)(mask << b) != 0) return 0;   // not contiguous
    } else {
        int d = 0;
        while (*s >= '0' && *s <= '9' && d < 3) { b = b * 10 + (*s - '0'); s++; d++; }
        if (d == 0 || b > 32) return 0;
        mask = b ? 0xFFFFFFFFu << (32 - b) : 0;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (*s) return 0;
    *net  = addr & mask;
    *bits = b;
    return 1;
}

// THE CHECKER (owner, 2026-12-09): what the address field holds - nothing;
// a network (EmuNetScanParseNet: Scan network); an IPv4 address or a
// computer / domain name (Find endpoints); or none of them (both off, and
// OK refuses it).
//   An IP: four octets 0-255, nothing else. Digits and dots that are not
//     one ("10.0.0", "256.1.1.1") are refused, not taken for a name.
//   A name (RFC 1123): labels of 1-63 letters, digits and hyphens, no
//     hyphen first or last, 253 characters at most, one trailing dot
//     allowed; the last label not all digits. An underscore is allowed too
//     - some local computer names carry one.
enum { EMUNET_ADDR_EMPTY = 0, EMUNET_ADDR_NET, EMUNET_ADDR_HOST, EMUNET_ADDR_BAD };

static __inline int EmuNetAddrKind(const char* s, EmuNetU32* net, int* bits) {
    const char* e;
    const char* p;
    char buf[256];
    size_t len;
    int has_slash = 0, only_ipchars = 1, label = 0, label_digits = 1, prev = '.';
    EmuNetU32 n = 0;
    int b = 0;
    if (!s) return EMUNET_ADDR_EMPTY;
    while (*s == ' ' || *s == '\t') s++;
    for (e = s; *e; e++) {}
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
    len = (size_t)(e - s);
    if (len == 0) return EMUNET_ADDR_EMPTY;
    if (len >= sizeof(buf)) return EMUNET_ADDR_BAD;
    memcpy(buf, s, len);
    buf[len] = '\0';
    for (p = buf; *p; p++) {
        if (*p == '/') has_slash = 1;
        if (!((*p >= '0' && *p <= '9') || *p == '.')) only_ipchars = 0;
    }
    if (has_slash) {
        if (!EmuNetScanParseNet(buf, &n, &b)) return EMUNET_ADDR_BAD;
        if (net) *net = n;
        if (bits) *bits = b;
        return EMUNET_ADDR_NET;
    }
    if (only_ipchars) {                                 // an IP, or nothing
        p = buf;
        return EmuNetScanDotted(&p, &n) && *p == '\0' ? EMUNET_ADDR_HOST : EMUNET_ADDR_BAD;
    }
    if (buf[len - 1] == '.') buf[--len] = '\0';         // "host.example.com."
    if (len == 0 || len > 253) return EMUNET_ADDR_BAD;
    for (p = buf; ; p++) {
        const int c = (unsigned char)*p;
        if (c == '.' || c == '\0') {
            if (label == 0 || prev == '-') return EMUNET_ADDR_BAD;
            if (c == '\0') return label_digits ? EMUNET_ADDR_BAD : EMUNET_ADDR_HOST;
            label = 0;
            label_digits = 1;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '_') {
            if (c == '-' && label == 0) return EMUNET_ADDR_BAD;
            if (++label > 63) return EMUNET_ADDR_BAD;
            if (!(c >= '0' && c <= '9')) label_digits = 0;
        } else {
            return EMUNET_ADDR_BAD;
        }
        prev = c;
    }
}

// The hosts of a typed network: [*first, *last]. 0 = not scannable: wider
// than EMUNET_SCAN_MIN_BITS, or a /31 or /32 (no hosts to scan).
static __inline int EmuNetScanNetRange(EmuNetU32 net, int bits, EmuNetU32* first, EmuNetU32* last) {
    EmuNetU32 mask;
    if (bits < EMUNET_SCAN_MIN_BITS || bits > EMUNET_SCAN_MAX_BITS) return 0;
    mask   = 0xFFFFFFFFu << (32 - bits);
    *first = (net & mask) + 1;
    *last  = ((net & mask) | ~mask) - 1;
    return 1;
}

// The hosts one interface's address `addr` with netmask `mask` (host
// order) puts in a scan: [*first, *last], and the prefix length scanned in
// *bits. 0 = none: a link-local 169.254 address (no DHCP answer: nothing
// there) or a point-to-point link. A subnet wider than /22 is scanned as
// the /24 around the address (a /16 would be 65,000 hosts).
static __inline int EmuNetScanRange(EmuNetU32 addr, EmuNetU32 mask, EmuNetU32* net,
                                    EmuNetU32* first, EmuNetU32* last, int* bits) {
    EmuNetU32 m;
    int b = 0;
    if ((addr >> 16) == 0xA9FEu) return 0;
    for (m = mask; m & 0x80000000u; m <<= 1) b++;
    if (b < 22) { mask = 0xFFFFFF00u; b = 24; }
    if (b > 30) return 0;
    *net   = addr & mask;
    *first = *net + 1;
    *last  = (*net | ~mask) - 1;
    *bits  = b;
    return 1;
}

#endif /* EMUSBK_NETSCAN_H */
