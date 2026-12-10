// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netsys.h — the Vaux's platform shim: sockets, a clock, and
// the two atomics the receiver's ring needs. One implementation per
// platform (emusbk_netsys_win.c: Winsock 2, also the Windows 98 build;
// emusbk_netsys_posix.c: Linux and the Mac).
//
// Deliberately NOT engine/emusbk_os.h: that header's Windows half uses
// Vista APIs (SRW locks, INIT_ONCE, GetTickCount64) and the Windows 98
// Player must compile everything in net/. IPv4 only, for the same
// reason - and nothing newer than Winsock 2 (no getaddrinfo, no
// inet_pton).
#ifndef EMUSBK_NETSYS_H
#define EMUSBK_NETSYS_H

#include <stddef.h>
#include "emusbk_net_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

// A socket. Winsock's SOCKET is pointer-sized and a POSIX descriptor is
// an int; both fit. EMUNET_BAD_SOCK is "none".
typedef size_t EmuSock;
#define EMUNET_BAD_SOCK ((EmuSock)~(size_t)0)

// Once per process, before any other call. 0 = ok.
int  EmuNetInit(void);
void EmuNetShutdown(void);

// IPv4 addresses are host-order u32 throughout (192.168.1.20 =
// 0xC0A80114). `host` is a dotted address or a name. 0 = ok.
int  EmuNetResolve(const char* host, EmuNetU32* ip_out);
void EmuNetIpToStr(EmuNetU32 ip, char* out, size_t cap);

// TCP. Listen on every interface. Accept waits up to `timeout_ms`;
// EMUNET_BAD_SOCK on timeout or error.
EmuSock EmuTcpListen(EmuNetU16 port);
EmuSock EmuTcpAccept(EmuSock ls, unsigned timeout_ms, EmuNetU32* peer_ip);
EmuSock EmuTcpConnect(EmuNetU32 ip, EmuNetU16 port, unsigned timeout_ms);
EmuNetU32 EmuSockPeerIp(EmuSock s);
// All `n` bytes or nothing. 0 = sent, -1 = the connection failed.
int  EmuSockSendAll(EmuSock s, const void* p, int n);
// Waits up to `timeout_ms` for the FIRST byte; once some have arrived it
// waits for the rest (up to the timeout per wait). 1 = all `n` read,
// 0 = timeout before any byte, -1 = error, closed, or a timeout part-way
// (the stream's framing is lost).
int  EmuSockRecvAll(EmuSock s, void* p, int n, unsigned timeout_ms);

// UDP. Bind on every interface (port 0 = any). The receive buffer is
// raised so a scheduling hiccup on the receiving thread does not drop
// packets the network delivered.
EmuSock EmuUdpBind(EmuNetU16 port);
// Set the IP don't-fragment bit, so a datagram larger than the path's
// MTU fails or is dropped instead of being split and reassembled. The
// jumbo probe needs it: without it a 9000-byte probe crosses a
// 1500-byte network in fragments and "passes". 0 = ok.
int  EmuUdpSetDontFragment(EmuSock s, int on);
// Bytes sent, or -1 (EMSGSIZE included: the datagram is over the local
// MTU with don't-fragment set).
int  EmuUdpSendTo(EmuSock s, EmuNetU32 ip, EmuNetU16 port, const void* p, int n);
// Bytes received, 0 = timeout, -1 = error.
int  EmuUdpRecvFrom(EmuSock s, void* buf, int cap, unsigned timeout_ms,
                    EmuNetU32* ip, EmuNetU16* port);

void EmuSockClose(EmuSock s);

// A monotonic clock in nanoseconds.
unsigned long long EmuNetNowNs(void);

// This computer's OS for a HELLO_ACK's `os`, the same words from a Netplay
// and from a hub (owner, 2026-12-07): "Windows 10.0.22631 (64-bit)",
// "macOS 15.1 (64-bit)", "Linux 6.8.0 (64-bit)". Always terminated.
void EmuNetOsString(char* out, int cap);

// The receiver ring's two cursors cross threads: one writer, one reader.
// Load with acquire and store with release semantics, so the frames
// written before a cursor moves are visible to the thread that sees it
// move.
EmuNetU32 EmuNetLoadAcquire(const volatile EmuNetU32* p);
void      EmuNetStoreRelease(volatile EmuNetU32* p, EmuNetU32 v);

#ifdef __cplusplus
}
#endif
#endif /* EMUSBK_NETSYS_H */
