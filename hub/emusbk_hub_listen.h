// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_listen.h — the hub's port for its LISTENING Vauxes (item 8,
// docs/vaux-plan.md, decisions 8 and 9): another computer's hub connects
// there with a Vaux in network mode, picks one of this hub's listening
// Vauxes by name, and the connection is handed to that Vaux's agent
// (emusbk_hub_vaux.cpp), which runs the session.
//
// Only the Vaux files include this (emusbk_hub_vaux.cpp and
// emusbk_hub_listen.cpp): it brings the net/ codec with it. Windows and
// the Mac, as the agents.
#ifndef EMUSBK_HUB_LISTEN_H
#define EMUSBK_HUB_LISTEN_H

#include "emusbk_hub_internal.h"
#include "../net/emusbk_netctl.h"
#include "../net/emusbk_netrecv.h"
#include "../net/emusbk_rtp.h"

// One connection. Made by the listener when a hub connects; once its first
// OPEN names a Vaux it is handed to that Vaux's agent, which owns it until
// HubListenRelease.
typedef struct HubListenConn {
    EmuSock     ctl;
    EmuLock     send_lock;        // ctl's writes: the session's thread and the network thread's PROBE_ACK
    EmuSock     udp;              // the port's audio socket - the listener's, never closed here
    EmuNetU32   ip;               // the connecting hub
    EmuNetU32   token;            // the session's SSRC
    unsigned    version;          // the session's protocol version
    EmuNetOpen  first;            // the OPEN that named the Vaux: its agent answers it
    // The network thread's side, under the listener's lock (the calls below):
    EmuNetRecv* recv;             // the remote hub's output into the Vaux's row; NULL = none open
    unsigned    bytes;            // ...its sample size
    unsigned    fpp;              // ...the most frames in a packet
    EmuRtpSeq   seq;
    int         here_known;       // where the Vaux's column goes (the remote's EMUNET_PT_HERE)
    EmuNetU32   here_ip;
    EmuNetU16   here_port;
    int         in_table;         // the network thread routes its datagrams
    EmuNetI32   scratch[EMUNET_AUDIO_MAX_JUMBO / 2];   // one packet unpacked: network thread only
} HubListenConn;

// A listening Vaux's place at the port, held by its agent for the agent's
// life (HubListenAttach .. HubListenDetach).
typedef struct HubListenSlot {
    char            name[EMUNET_ID_MAX];   // the Vaux's name in UTF-8: its endpoint id
    EmuEvent        ready;                 // auto-reset: a connection was handed over
    HubListenConn*  pending;               // ...this one, not yet taken (the listener's lock)
    int             busy;                  // a session runs (the listener's lock)
    int             attached;
} HubListenSlot;

// ---- the supervisor's ---------------------------------------------------------
// Every pass: listen on `port` while `want`, closed otherwise; the allowed
// list read again. A port taken by another program is tried again on later
// passes. Stop: closed, at the hub's end, after every agent.
void HubListenManage(int want, unsigned port);
void HubListenStop(void);
int  HubListenState(unsigned* port);       // EMUSBK_HUB_LISTEN_*; *port the one asked for

// ---- the agent's --------------------------------------------------------------
// Its place, attached for the agent's life. 0 = no room (the agent stays
// idle and the Vaux is not offered).
int  HubListenAttach(HubListenSlot* s, const wchar_t* name);
void HubListenDetach(HubListenSlot* s);
// The connection handed over, or NULL. The slot is busy until Release,
// which ends the connection: out of the network thread's table, its socket
// closed, freed.
HubListenConn* HubListenTake(HubListenSlot* s);
void HubListenRelease(HubListenSlot* s, HubListenConn* c);
// The receiver the network thread writes the remote output into (NULL =
// none; it no longer writes the old one once this returns), with its
// sample size and the most frames a packet. The sequence starts again.
void HubListenSetRecv(HubListenConn* c, EmuNetRecv* r, unsigned bytes, unsigned fpp);
// Where the column's packets go: 1 = the remote has said (EMUNET_PT_HERE).
int  HubListenGetHere(HubListenConn* c, EmuNetU32* ip, EmuNetU16* port);
void HubListenSeqGet(HubListenConn* c, EmuNetU32* received, EmuNetU32* lost, EmuNetU32* late);
// A control record to the remote (the send lock taken). 0 = sent.
int  HubListenCtlSend(HubListenConn* c, int type, const EmuNetW* w);
void HubListenSendError(HubListenConn* c, unsigned code, const char* msg);
// May `ip` connect? The hub's allowed list (net/emusbk_netallow.h's rule).
int  HubListenAllowed(EmuNetU32 ip);
// The LIST a session answers with: every attached Vaux, as an output and an
// input.
void HubListenEncodeList(EmuNetW* w, unsigned version);

#endif /* EMUSBK_HUB_LISTEN_H */
