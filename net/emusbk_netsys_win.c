// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netsys_win.c — emusbk_netsys.h on Winsock 2.
//
// Also the Windows 98 build's: Winsock 2 ships with 98, and nothing here
// is newer than it. That is why names resolve through gethostbyname
// rather than getaddrinfo, and why the deprecation warnings for it are
// silenced below rather than the call modernised.

// gethostbyname: the only resolver Windows 98 has. /sdl makes the
// deprecation an error; this file is the one place it is accepted.
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "emusbk_netsys.h"

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

// Winsock 2's UDP quirk: an ICMP "port unreachable" for an earlier send
// fails the NEXT recvfrom with WSAECONNRESET. Off where the ioctl exists
// (Windows 2000 and later); a failure is ignored.
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#define EMUNET_UDP_RCVBUF  (1024 * 1024)

static SOCKET S(EmuSock s) { return (SOCKET)s; }

int EmuNetInit(void) {
    WSADATA wd;
    return WSAStartup(MAKEWORD(2, 2), &wd) == 0 ? 0 : -1;
}

void EmuNetShutdown(void) {
    WSACleanup();
}

// Dotted quad only; anything else is not an address.
static int ParseDotted(const char* s, EmuNetU32* out) {
    EmuNetU32 ip = 0;
    int part;
    for (part = 0; part < 4; part++) {
        unsigned v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (unsigned)(*s - '0');
            if (v > 255 || ++digits > 3) return -1;
            s++;
        }
        if (digits == 0) return -1;
        ip = (ip << 8) | v;
        if (part < 3) {
            if (*s != '.') return -1;
            s++;
        }
    }
    if (*s != '\0') return -1;
    *out = ip;
    return 0;
}

int EmuNetResolve(const char* host, EmuNetU32* ip_out) {
    struct hostent* he;
    if (!host || !*host || !ip_out) return -1;
    if (ParseDotted(host, ip_out) == 0) return 0;
    he = gethostbyname(host);
    if (!he || he->h_addrtype != AF_INET || he->h_length != 4 || !he->h_addr_list[0])
        return -1;
    {
        const unsigned char* a = (const unsigned char*)he->h_addr_list[0];
        *ip_out = ((EmuNetU32)a[0] << 24) | ((EmuNetU32)a[1] << 16) |
                  ((EmuNetU32)a[2] << 8)  |  (EmuNetU32)a[3];
    }
    return 0;
}

void EmuNetIpToStr(EmuNetU32 ip, char* out, size_t cap) {
    if (!out || cap == 0) return;
    _snprintf_s(out, cap, _TRUNCATE, "%u.%u.%u.%u",
                (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
}

static void SetAddr(struct sockaddr_in* sa, EmuNetU32 ip, EmuNetU16 port) {
    memset(sa, 0, sizeof(*sa));
    sa->sin_family      = AF_INET;
    sa->sin_port        = htons(port);
    sa->sin_addr.s_addr = htonl(ip);
}

// 1 = ready, 0 = timeout, -1 = error.
static int WaitSock(SOCKET s, int for_write, unsigned timeout_ms) {
    fd_set fs;
    struct timeval tv;
    int r;
    FD_ZERO(&fs);
    FD_SET(s, &fs);
    tv.tv_sec  = (long)(timeout_ms / 1000);
    tv.tv_usec = (long)((timeout_ms % 1000) * 1000);
    r = select(0, for_write ? NULL : &fs, for_write ? &fs : NULL, NULL, &tv);
    if (r == SOCKET_ERROR) return -1;
    return r > 0 ? 1 : 0;
}

static void SetNoDelay(SOCKET s) {
    // The control channel carries small records that someone is waiting
    // on (the probe's answer, the endpoint list); Nagle would hold them.
    BOOL on = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, sizeof(on));
}

EmuSock EmuTcpListen(EmuNetU16 port) {
    struct sockaddr_in sa;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return EMUNET_BAD_SOCK;
    SetAddr(&sa, INADDR_ANY, port);
    if (bind(s, (struct sockaddr*)&sa, sizeof(sa)) == SOCKET_ERROR ||
        listen(s, 4) == SOCKET_ERROR) {
        closesocket(s);
        return EMUNET_BAD_SOCK;
    }
    return (EmuSock)s;
}

EmuSock EmuTcpAccept(EmuSock ls, unsigned timeout_ms, EmuNetU32* peer_ip) {
    struct sockaddr_in sa;
    int len = (int)sizeof(sa);
    SOCKET c;
    if (WaitSock(S(ls), 0, timeout_ms) != 1) return EMUNET_BAD_SOCK;
    c = accept(S(ls), (struct sockaddr*)&sa, &len);
    if (c == INVALID_SOCKET) return EMUNET_BAD_SOCK;
    SetNoDelay(c);
    if (peer_ip) *peer_ip = ntohl(sa.sin_addr.s_addr);
    return (EmuSock)c;
}

EmuSock EmuTcpConnect(EmuNetU32 ip, EmuNetU16 port, unsigned timeout_ms) {
    struct sockaddr_in sa;
    u_long nb = 1;
    int err = 0, elen = (int)sizeof(err);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return EMUNET_BAD_SOCK;
    SetAddr(&sa, ip, port);
    // Non-blocking for the connect alone, so a host that does not answer
    // costs `timeout_ms` and not Windows' own 21 seconds.
    ioctlsocket(s, FIONBIO, &nb);
    if (connect(s, (struct sockaddr*)&sa, sizeof(sa)) == SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK ||
            WaitSock(s, 1, timeout_ms) != 1 ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &elen) == SOCKET_ERROR ||
            err != 0) {
            closesocket(s);
            return EMUNET_BAD_SOCK;
        }
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    SetNoDelay(s);
    return (EmuSock)s;
}

EmuNetU32 EmuSockPeerIp(EmuSock s) {
    struct sockaddr_in sa;
    int len = (int)sizeof(sa);
    if (getpeername(S(s), (struct sockaddr*)&sa, &len) == SOCKET_ERROR) return 0;
    return ntohl(sa.sin_addr.s_addr);
}

int EmuSockSendAll(EmuSock s, const void* p, int n) {
    const char* b = (const char*)p;
    while (n > 0) {
        int k = send(S(s), b, n, 0);
        if (k == SOCKET_ERROR || k == 0) return -1;
        b += k;
        n -= k;
    }
    return 0;
}

int EmuSockRecvAll(EmuSock s, void* p, int n, unsigned timeout_ms) {
    char* b = (char*)p;
    int got = 0;
    while (got < n) {
        int w = WaitSock(S(s), 0, timeout_ms);
        int k;
        if (w < 0) return -1;
        if (w == 0) return got == 0 ? 0 : -1;
        k = recv(S(s), b + got, n - got, 0);
        if (k == SOCKET_ERROR || k == 0) return -1;
        got += k;
    }
    return 1;
}

EmuSock EmuUdpBind(EmuNetU16 port) {
    struct sockaddr_in sa;
    int rcv = EMUNET_UDP_RCVBUF;
    DWORD ret = 0;
    BOOL off = FALSE;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return EMUNET_BAD_SOCK;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&rcv, sizeof(rcv));
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), NULL, 0, &ret, NULL, NULL);
    SetAddr(&sa, INADDR_ANY, port);
    if (bind(s, (struct sockaddr*)&sa, sizeof(sa)) == SOCKET_ERROR) {
        closesocket(s);
        return EMUNET_BAD_SOCK;
    }
    return (EmuSock)s;
}

int EmuUdpSetDontFragment(EmuSock s, int on) {
    DWORD v = on ? 1u : 0u;
    return setsockopt(S(s), IPPROTO_IP, IP_DONTFRAGMENT, (const char*)&v, sizeof(v))
           == SOCKET_ERROR ? -1 : 0;
}

int EmuUdpSendTo(EmuSock s, EmuNetU32 ip, EmuNetU16 port, const void* p, int n) {
    struct sockaddr_in sa;
    int k;
    SetAddr(&sa, ip, port);
    k = sendto(S(s), (const char*)p, n, 0, (struct sockaddr*)&sa, sizeof(sa));
    return k == SOCKET_ERROR ? -1 : k;
}

int EmuUdpRecvFrom(EmuSock s, void* buf, int cap, unsigned timeout_ms,
                   EmuNetU32* ip, EmuNetU16* port) {
    struct sockaddr_in sa;
    int len = (int)sizeof(sa);
    int w = WaitSock(S(s), 0, timeout_ms);
    int k;
    if (w <= 0) return w;
    k = recvfrom(S(s), (char*)buf, cap, 0, (struct sockaddr*)&sa, &len);
    if (k == SOCKET_ERROR) {
        int e = WSAGetLastError();
        // A datagram larger than `cap` (not ours: nothing we send is) or
        // the UDP reset quirk on a system without the ioctl. Neither is
        // the socket failing; report "nothing this time".
        if (e == WSAEMSGSIZE || e == WSAECONNRESET) return 0;
        return -1;
    }
    if (ip)   *ip   = ntohl(sa.sin_addr.s_addr);
    if (port) *port = ntohs(sa.sin_port);
    return k;
}

void EmuSockClose(EmuSock s) {
    if (s != EMUNET_BAD_SOCK) closesocket(S(s));
}

unsigned long long EmuNetNowNs(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    unsigned long long f, v;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    f = (unsigned long long)freq.QuadPart;
    v = (unsigned long long)c.QuadPart;
    // Split so the multiply cannot overflow at any uptime.
    return (v / f) * 1000000000ull + ((v % f) * 1000000000ull) / f;
}

void EmuNetOsString(char* out, int cap) {
    // GetVersionEx answers what the manifest lets it; ntdll tells the truth.
    // (The Netplay's own words since 1.0.0.1, moved here for the hub too.)
    typedef LONG (WINAPI *RtlGetVersionFn)(OSVERSIONINFOW*);
    OSVERSIONINFOW v;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    RtlGetVersionFn fn = ntdll ? (RtlGetVersionFn)(void*)GetProcAddress(ntdll, "RtlGetVersion")
                               : NULL;
    if (!out || cap <= 0) return;
    memset(&v, 0, sizeof(v));
    v.dwOSVersionInfoSize = sizeof(v);
    if (fn && fn(&v) == 0)
        _snprintf_s(out, (size_t)cap, _TRUNCATE, "Windows %lu.%lu.%lu (%d-bit)",
                    v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber,
                    (int)(sizeof(void*) * 8));
    else
        _snprintf_s(out, (size_t)cap, _TRUNCATE, "Windows (%d-bit)", (int)(sizeof(void*) * 8));
}

EmuNetU32 EmuNetLoadAcquire(const volatile EmuNetU32* p) {
    // A locked compare-exchange that never changes the value: a full
    // barrier on every x86 Windows ever ran on, 98 included.
    return (EmuNetU32)InterlockedCompareExchange((volatile LONG*)p, 0, 0);
}

void EmuNetStoreRelease(volatile EmuNetU32* p, EmuNetU32 v) {
    InterlockedExchange((volatile LONG*)p, (LONG)v);
}
