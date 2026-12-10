// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netsys_posix.c — emusbk_netsys.h on BSD sockets: Linux and the Mac.
//
// The twin of emusbk_netsys_win.c, call for call. Differences that matter:
// - Waits are poll(), not select(): a descriptor past FD_SETSIZE would
//   overrun an fd_set, and a daemon can hold many.
// - A send to a peer that has gone must fail, not kill the process with
//   SIGPIPE: MSG_NOSIGNAL on Linux, SO_NOSIGPIPE on the Mac (set on every
//   TCP socket this file makes).
// - Don't-fragment is IP_MTU_DISCOVER = IP_PMTUDISC_DO on Linux and
//   IP_DONTFRAG on the Mac.
// - Names resolve through gethostbyname for the same reason as Windows'
//   (one behaviour on every platform; IPv4 only, as the protocol is).

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>   // EmuNetOsString: kern.osproductversion
#else
#include <sys/utsname.h>  // EmuNetOsString
#endif

#include "emusbk_netsys.h"

#define EMUNET_UDP_RCVBUF  (1024 * 1024)

#ifdef MSG_NOSIGNAL
#define EMU_SEND_FLAGS MSG_NOSIGNAL
#else
#define EMU_SEND_FLAGS 0
#endif

static int FD(EmuSock s) { return (int)s; }

static void NoSigPipe(int fd) {
#ifdef SO_NOSIGPIPE
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
    (void)fd;
#endif
}

int EmuNetInit(void) { return 0; }
void EmuNetShutdown(void) {}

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
    snprintf(out, cap, "%u.%u.%u.%u",
             (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
}

static void SetAddr(struct sockaddr_in* sa, EmuNetU32 ip, EmuNetU16 port) {
    memset(sa, 0, sizeof(*sa));
    sa->sin_family      = AF_INET;
    sa->sin_port        = htons(port);
    sa->sin_addr.s_addr = htonl(ip);
}

// 1 = ready, 0 = timeout, -1 = error. Retried across a signal.
static int WaitSock(int fd, int for_write, unsigned timeout_ms) {
    struct pollfd p;
    int r;
    p.fd      = fd;
    p.events  = for_write ? POLLOUT : POLLIN;
    p.revents = 0;
    do {
        r = poll(&p, 1, (int)timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return -1;
    if (r == 0) return 0;
    // An error or hang-up still reads as "ready": the call that follows
    // fails or reads 0 bytes, and says so in its own terms.
    return 1;
}

static void SetNoDelay(int fd) {
    // The control channel carries small records that someone is waiting
    // on (the probe's answer, the endpoint list); Nagle would hold them.
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

EmuSock EmuTcpListen(EmuNetU16 port) {
    struct sockaddr_in sa;
    int on = 1;
    const int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return EMUNET_BAD_SOCK;
    // A Player restarted at once can bind its port again (Windows has no
    // TIME_WAIT hold on a listener; POSIX does).
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    SetAddr(&sa, INADDR_ANY, port);
    if (bind(s, (struct sockaddr*)&sa, sizeof(sa)) < 0 || listen(s, 4) < 0) {
        close(s);
        return EMUNET_BAD_SOCK;
    }
    return (EmuSock)s;
}

EmuSock EmuTcpAccept(EmuSock ls, unsigned timeout_ms, EmuNetU32* peer_ip) {
    struct sockaddr_in sa;
    socklen_t len = (socklen_t)sizeof(sa);
    int c;
    if (WaitSock(FD(ls), 0, timeout_ms) != 1) return EMUNET_BAD_SOCK;
    c = accept(FD(ls), (struct sockaddr*)&sa, &len);
    if (c < 0) return EMUNET_BAD_SOCK;
    NoSigPipe(c);
    SetNoDelay(c);
    if (peer_ip) *peer_ip = ntohl(sa.sin_addr.s_addr);
    return (EmuSock)c;
}

EmuSock EmuTcpConnect(EmuNetU32 ip, EmuNetU16 port, unsigned timeout_ms) {
    struct sockaddr_in sa;
    int err = 0, fl;
    socklen_t elen = (socklen_t)sizeof(err);
    const int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return EMUNET_BAD_SOCK;
    NoSigPipe(s);
    SetAddr(&sa, ip, port);
    // Non-blocking for the connect alone, so a host that does not answer
    // costs `timeout_ms` and not the system's own minute and more.
    fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    if (connect(s, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
        if (errno != EINPROGRESS ||
            WaitSock(s, 1, timeout_ms) != 1 ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 ||
            err != 0) {
            close(s);
            return EMUNET_BAD_SOCK;
        }
    }
    fcntl(s, F_SETFL, fl & ~O_NONBLOCK);
    SetNoDelay(s);
    return (EmuSock)s;
}

EmuNetU32 EmuSockPeerIp(EmuSock s) {
    struct sockaddr_in sa;
    socklen_t len = (socklen_t)sizeof(sa);
    if (getpeername(FD(s), (struct sockaddr*)&sa, &len) < 0) return 0;
    return ntohl(sa.sin_addr.s_addr);
}

int EmuSockSendAll(EmuSock s, const void* p, int n) {
    const char* b = (const char*)p;
    while (n > 0) {
        const ssize_t k = send(FD(s), b, (size_t)n, EMU_SEND_FLAGS);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        b += k;
        n -= (int)k;
    }
    return 0;
}

int EmuSockRecvAll(EmuSock s, void* p, int n, unsigned timeout_ms) {
    char* b = (char*)p;
    int got = 0;
    while (got < n) {
        const int w = WaitSock(FD(s), 0, timeout_ms);
        ssize_t k;
        if (w < 0) return -1;
        if (w == 0) return got == 0 ? 0 : -1;
        k = recv(FD(s), b + got, (size_t)(n - got), 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        got += (int)k;
    }
    return 1;
}

EmuSock EmuUdpBind(EmuNetU16 port) {
    struct sockaddr_in sa;
    int rcv = EMUNET_UDP_RCVBUF;
    const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return EMUNET_BAD_SOCK;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
    SetAddr(&sa, INADDR_ANY, port);
    if (bind(s, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
        close(s);
        return EMUNET_BAD_SOCK;
    }
    return (EmuSock)s;
}

int EmuUdpSetDontFragment(EmuSock s, int on) {
#if defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
    int v = on ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT;
    return setsockopt(FD(s), IPPROTO_IP, IP_MTU_DISCOVER, &v, sizeof(v)) < 0 ? -1 : 0;
#elif defined(IP_DONTFRAG)
    int v = on ? 1 : 0;
    return setsockopt(FD(s), IPPROTO_IP, IP_DONTFRAG, &v, sizeof(v)) < 0 ? -1 : 0;
#else
    (void)s; (void)on;
    return -1;
#endif
}

int EmuUdpSendTo(EmuSock s, EmuNetU32 ip, EmuNetU16 port, const void* p, int n) {
    struct sockaddr_in sa;
    ssize_t k;
    SetAddr(&sa, ip, port);
    do {
        k = sendto(FD(s), p, (size_t)n, 0, (struct sockaddr*)&sa, sizeof(sa));
    } while (k < 0 && errno == EINTR);
    return k < 0 ? -1 : (int)k;
}

int EmuUdpRecvFrom(EmuSock s, void* buf, int cap, unsigned timeout_ms,
                   EmuNetU32* ip, EmuNetU16* port) {
    struct sockaddr_in sa;
    socklen_t len = (socklen_t)sizeof(sa);
    const int w = WaitSock(FD(s), 0, timeout_ms);
    ssize_t k;
    if (w <= 0) return w;
    k = recvfrom(FD(s), buf, (size_t)cap, 0, (struct sockaddr*)&sa, &len);
    if (k < 0) {
        // A signal, or an ICMP "port unreachable" for an earlier send
        // (ECONNREFUSED on a connected socket; POSIX's form of Winsock's
        // reset quirk). Neither is the socket failing: nothing this time.
        if (errno == EINTR || errno == ECONNREFUSED || errno == EAGAIN) return 0;
        return -1;
    }
    if (ip)   *ip   = ntohl(sa.sin_addr.s_addr);
    if (port) *port = ntohs(sa.sin_port);
    return (int)k;
}

void EmuSockClose(EmuSock s) {
    if (s != EMUNET_BAD_SOCK) close(FD(s));
}

unsigned long long EmuNetNowNs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

void EmuNetOsString(char* out, int cap) {
    if (!out || cap <= 0) return;
#ifdef __APPLE__
    // The Mac Netplay's own words, moved here for the hub too.
    char v[64] = "";
    size_t len = sizeof(v);
    if (sysctlbyname("kern.osproductversion", v, &len, NULL, 0) == 0 && v[0])
        snprintf(out, (size_t)cap, "macOS %s (%d-bit)", v, (int)(sizeof(void*) * 8));
    else
        snprintf(out, (size_t)cap, "macOS (%d-bit)", (int)(sizeof(void*) * 8));
#else
    struct utsname u;
    if (uname(&u) == 0 && u.release[0])
        snprintf(out, (size_t)cap, "%s %s (%d-bit)", u.sysname, u.release, (int)(sizeof(void*) * 8));
    else
        snprintf(out, (size_t)cap, "Linux (%d-bit)", (int)(sizeof(void*) * 8));
#endif
}

EmuNetU32 EmuNetLoadAcquire(const volatile EmuNetU32* p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

void EmuNetStoreRelease(volatile EmuNetU32* p, EmuNetU32 v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
