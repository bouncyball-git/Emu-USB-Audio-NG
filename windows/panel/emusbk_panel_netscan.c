// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_netscan.c — SCAN NETWORK's connects on Windows (2026-12-08):
// see emusbk_panel_netscan.h. The Mac's is PanelNetSweep in
// macos/app/panel_net.c; both take their rules from net/emusbk_netscan.h.
//
// Every (address, port) is a non-blocking connect, up to SCAN_BATCH of them
// open at once - Windows has no small descriptor limit - and select() waits
// EMUNET_SCAN_CONNECT_MS for them: a /24 on three ports is one round.

// select() over a whole batch: Winsock's fd_set holds FD_SETSIZE sockets.
#define FD_SETSIZE 1024
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emusbk_panel_netscan.h"

#define SCAN_BATCH 1000          // under FD_SETSIZE
#define SCAN_MAX_SELF 32         // this computer's own addresses

void PanelNetIpText(EmuNetU32 ip, wchar_t* out, size_t cch) {
    _snwprintf_s(out, cch, _TRUNCATE, L"%u.%u.%u.%u", (ip >> 24) & 0xFFu, (ip >> 16) & 0xFFu,
                 (ip >> 8) & 0xFFu, ip & 0xFFu);
}

// Which of the `n` targets accept a connect: `open[i]` set for each.
typedef struct {
    SOCKET s[SCAN_BATCH];
    int    idx[SCAN_BATCH];
    fd_set w, e;
} SweepWork;

static void Sweep(const EmuNetU32* ips, const unsigned* ports, int n, unsigned char* open) {
    SweepWork* sw = (SweepWork*)malloc(sizeof(SweepWork));
    SOCKET* s;
    int* idx;
    fd_set* w;
    fd_set* e;
    if (!sw) return;
    s   = sw->s;
    idx = sw->idx;
    w   = &sw->w;
    e   = &sw->e;
    for (int base = 0; base < n; base += SCAN_BATCH) {
        int k = 0, left;
        ULONGLONG t0;
        for (int i = base; i < n && i < base + SCAN_BATCH; i++) {
            struct sockaddr_in sa;
            u_long nb = 1;
            const SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd == INVALID_SOCKET) continue;
            ioctlsocket(fd, FIONBIO, &nb);
            memset(&sa, 0, sizeof(sa));
            sa.sin_family      = AF_INET;
            sa.sin_port        = htons((u_short)ports[i]);
            sa.sin_addr.s_addr = htonl(ips[i]);
            if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) == 0) {
                open[i] = 1;
                closesocket(fd);
                continue;
            }
            if (WSAGetLastError() != WSAEWOULDBLOCK) {
                closesocket(fd);
                continue;
            }
            s[k] = fd;
            idx[k++] = i;
        }
        t0 = GetTickCount64();
        left = k;
        while (left > 0) {
            const ULONGLONG spent = GetTickCount64() - t0;
            struct timeval tv;
            int r;
            if (spent >= EMUNET_SCAN_CONNECT_MS) break;
            FD_ZERO(w);
            FD_ZERO(e);
            for (int j = 0; j < k; j++) {
                if (s[j] == INVALID_SOCKET) continue;
                FD_SET(s[j], w);             // writable: connected
                FD_SET(s[j], e);             // an exception: refused
            }
            tv.tv_sec  = (long)((EMUNET_SCAN_CONNECT_MS - spent) / 1000);
            tv.tv_usec = (long)(((EMUNET_SCAN_CONNECT_MS - spent) % 1000) * 1000);
            r = select(0, NULL, w, e, &tv);
            if (r <= 0) break;
            for (int j = 0; j < k; j++) {
                if (s[j] == INVALID_SOCKET) continue;
                if (FD_ISSET(s[j], w))       open[idx[j]] = 1;
                else if (!FD_ISSET(s[j], e)) continue;
                closesocket(s[j]);
                s[j] = INVALID_SOCKET;
                left--;
            }
        }
        for (int j = 0; j < k; j++) {
            if (s[j] != INVALID_SOCKET) closesocket(s[j]);
        }
    }
    free(sw);
}

int PanelNetScanSweep(EmuNetU32 only_net, int only_bits, unsigned extra, PanelScanHits* out) {
    ULONG size = 32 * 1024;
    IP_ADAPTER_ADDRESSES* aa = NULL;
    EmuNetU32* hosts;
    EmuNetU32* ips;
    unsigned* ports;
    unsigned char* open;
    EmuNetU32 self[SCAN_MAX_SELF];
    int n_hosts = 0, n = 0, n_self = 0;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    EmuNetU32 only_first = 0, only_last = 0;
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->n_ports = EmuNetScanPorts(extra, out->ports);
    if (only_bits && !EmuNetScanNetRange(only_net, only_bits, &only_first, &only_last)) return -2;
    for (int tries = 0; tries < 3 && rc == ERROR_BUFFER_OVERFLOW; tries++) {
        free(aa);
        aa = (IP_ADAPTER_ADDRESSES*)malloc(size);
        if (!aa) return -1;
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                  GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS, NULL,
                                  aa, &size);
    }
    if (rc != NO_ERROR) { free(aa); return -1; }
    hosts = (EmuNetU32*)malloc(EMUNET_SCAN_MAX_HOSTS * sizeof(EmuNetU32));
    ips   = (EmuNetU32*)malloc(EMUNET_SCAN_MAX_HOSTS * EMUNET_SCAN_MAX_PORTS * sizeof(EmuNetU32));
    ports = (unsigned*)malloc(EMUNET_SCAN_MAX_HOSTS * EMUNET_SCAN_MAX_PORTS * sizeof(unsigned));
    open  = (unsigned char*)calloc(EMUNET_SCAN_MAX_HOSTS * EMUNET_SCAN_MAX_PORTS, 1);
    if (!hosts || !ips || !ports || !open) {
        free(hosts); free(ips); free(ports); free(open); free(aa);
        return -1;
    }
    // The adapters with a gateway first (pass 0), the rest after: this
    // computer is listed on the first of its addresses that answers.
    for (int pass = 0; pass < 2; pass++) {
        for (IP_ADAPTER_ADDRESSES* a = aa; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if ((a->FirstGatewayAddress != NULL) != (pass == 0)) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
                const struct sockaddr_in* sin = (const struct sockaddr_in*)u->Address.lpSockaddr;
                EmuNetU32 addr, mask, net, first, last;
                int bits, dup = 0;
                wchar_t sub[32];
                const size_t used = wcslen(out->subnets);
                if (!sin || sin->sin_family != AF_INET || u->OnLinkPrefixLength > 32) continue;
                addr = ntohl(sin->sin_addr.s_addr);
                if (n_self < SCAN_MAX_SELF) self[n_self++] = addr;
                if (only_bits) continue;             // a typed network: its hosts below
                mask =u->OnLinkPrefixLength ? 0xFFFFFFFFu << (32 - u->OnLinkPrefixLength) : 0;
                if (!EmuNetScanRange(addr, mask, &net, &first, &last, &bits)) continue;
                // The same subnet on two adapters (cable and Wi-Fi): once.
                for (int k = 0; k < out->n_subnets; k++) if (out->subnet_net[k] == net) dup = 1;
                if (dup || out->n_subnets >= EMUNET_SCAN_MAX_SUBNETS) continue;
                out->subnet_net[out->n_subnets++] = net;
                PanelNetIpText(net, sub, _countof(sub));
                _snwprintf_s(out->subnets + used, _countof(out->subnets) - used, _TRUNCATE,
                             L"%s%s/%d", used ? L", " : L"", sub, bits);
                for (EmuNetU32 h = first; h <= last && n_hosts < EMUNET_SCAN_MAX_HOSTS; h++) {
                    hosts[n_hosts++] = h;
                }
            }
        }
    }
    free(aa);
    if (only_bits) {
        wchar_t sub[32];
        PanelNetIpText(only_first - 1, sub, _countof(sub));
        _snwprintf_s(out->subnets, _countof(out->subnets), _TRUNCATE, L"%s/%d", sub, only_bits);
        out->n_subnets     = 1;
        out->subnet_net[0] = only_first - 1;
        for (EmuNetU32 h = only_first; h <= only_last && n_hosts < EMUNET_SCAN_MAX_HOSTS; h++) {
            hosts[n_hosts++] = h;
        }
    }
    // Every host on every port, host by host: the hits come out in address order.
    for (int i = 0; i < n_hosts; i++) {
        for (int p = 0; p < out->n_ports; p++) {
            ips[n]   = hosts[i];
            ports[n] = out->ports[p];
            n++;
        }
    }
    Sweep(ips, ports, n, open);
    for (int i = 0; i < n && out->n < PANEL_SCAN_MAX_HITS; i++) {
        int is_self = 0, seen = 0;
        if (!open[i]) continue;
        for (int k = 0; k < n_self; k++) if (self[k] == ips[i]) is_self = 1;
        // This computer: once per port (hosts[] is in adapter order).
        for (int k = 0; is_self && k < out->n; k++) {
            if (out->hit[k].here && out->hit[k].port == ports[i]) seen = 1;
        }
        if (seen) continue;
        out->hit[out->n].ip   = ips[i];
        out->hit[out->n].port = ports[i];
        out->hit[out->n].here = is_self;
        out->n++;
    }
    out->scanned = n_hosts;
    free(hosts); free(ips); free(ports); free(open);
    return out->n;
}
