// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_listen.cpp — the hub's port for its LISTENING Vauxes (item 8,
// docs/vaux-plan.md, decisions 8 and 9).
//
// One of the routing hub's translation units; its calls are in
// emusbk_hub_listen.h.
//
// ONE PORT FOR THE HUB (owner, 2026-12-06), default 47000 like a Netplay's,
// 47001 beside a Netplay that holds 47000 (owner, 2026-12-07; the rule is
// net/emusbk_netplay_id.h's) - open while at least one Vaux listens. To the hub that
// connects it is a protocol-2 Player, so the Vaux in network mode at the
// other end needs nothing new:
//
//     remote hub's Vaux ──TCP──► accept ──► a connection thread:
//                                             HELLO, LIST, the probe, OPEN
//                                             └─ the first OPEN names a Vaux:
//                                                handed to that Vaux's agent
//     remote hub's RTP  ──UDP──► the network thread ──► the session's
//                                 (by SSRC = token,     receiver, its HERE,
//                                  and the address)     the probe's answer
//
// The agent then runs the session (emusbk_hub_vaux.cpp): the remote hub's
// output into the Vaux's row, the Vaux's column back as its input.
//
// WHO (owner): the hub's allowed list (EMUSBK_VAUX_LISTEN_ALLOWED_W, the
// rule in net/emusbk_netallow.h). An address not on it is answered
// EMUNET_E_NOT_ALLOWED to its first record and closed, before anything
// else; the agent checks again once a second while a session runs.
//
// Threads: the accept thread, the network thread, and a connection thread
// per hub that has not yet named a Vaux (at most LISTEN_MAX_CONNS). Every
// one is joined, boundedly, when the port closes; one that will not stop is
// left what it uses (feedback: bounded joins check their result).

#include "emusbk_hub_listen.h"
#include "../net/emusbk_netallow.h"
#include "../engine/emusbk_version.h"
#ifndef _WIN32
#include <unistd.h>
#endif

#define LISTEN_MAX_CONNS     4      // connections not yet handed over, at once; more are closed
#define LISTEN_IDLE_MS    5000      // ...one that says nothing for this long is closed
#define LISTEN_JOIN_MS    3000      // the accept and network threads' stop (their waits are 250 ms)
#define LISTEN_RETRY_MS   5000      // a port another program holds, tried again after
#define LISTEN_TABLE      (HUB_MAX_VAUX + LISTEN_MAX_CONNS)

// Everything below the lock is the listener's shared state: the agents,
// the connection threads and the network thread meet here.
static EmuLock          g_lock;
static int              g_inited;
static HubListenSlot*   g_slots[HUB_MAX_VAUX];
static HubListenConn*   g_table[LISTEN_TABLE];       // the connections whose datagrams are routed
static EmuNetAllow      g_allow[EMUNET_ALLOWED_MAX];
static int              g_n_allow;
static EmuNetU32        g_token_seq;

// The supervisor's alone.
static EmuSock          g_tcp = EMUNET_BAD_SOCK;
static EmuSock          g_udp = EMUNET_BAD_SOCK;
static int              g_open;                      // the threads run on g_port
static unsigned         g_port;
static unsigned         g_want_port;
static int              g_state = EMUSBK_HUB_LISTEN_OFF;
static unsigned long long g_retry_at;
static int              g_net_up;
static EmuThread        g_accept_thread;
static EmuThread        g_net_thread;
static EmuEvent         g_stop;                      // manual-reset: the threads stop
// An accept or network thread that did not stop (HubListenClose leaked it)
// still runs on g_stop and g_workers[]: no port opens again until the hub
// service restarts - a reset g_stop would set it running beside the new
// ones (audit 3 L1). The aggregate capture worker's g_agg_cap_stuck rule.
static int              g_stuck;

// Sessions holding g_udp (handed over and not yet released). The port's
// socket is closed only at 0; a session whose agent would not stop keeps
// it (leaked) rather than send on a closed handle.
static volatile LONG    g_users;

// The connection threads: joinable (POSIX closes a thread only after its
// join), reaped by the accept thread as they finish.
typedef struct {
    EmuThread     t;
    int           used;                              // the accept thread's
    volatile LONG done;                              // the thread's last write
} HubListenWorker;
static HubListenWorker  g_workers[LISTEN_MAX_CONNS];

typedef struct {
    HubListenConn* c;
    int            refuse;                           // not on the allowed list
    int            worker;
} HubListenJob;

// ---- small parts ----------------------------------------------------------

static int HubListenStopping(void) {
    return EmuEventIsSet(&g_stop);
}

static void HubListenConnFree(HubListenConn* c) {
    if (!c) return;
    EmuSockClose(c->ctl);
    EmuLockDelete(&c->send_lock);
    free(c);
}

// Under g_lock.
static void HubListenTableAdd(HubListenConn* c) {
    for (int i = 0; i < LISTEN_TABLE; i++) {
        if (!g_table[i]) {
            g_table[i] = c;
            c->in_table = 1;
            return;
        }
    }
}

// Under g_lock.
static void HubListenTableRemove(HubListenConn* c) {
    for (int i = 0; i < LISTEN_TABLE; i++) {
        if (g_table[i] == c) g_table[i] = NULL;
    }
    c->in_table = 0;
}

// A token no routed connection has: the SSRC both sides' RTP carries.
// Under g_lock.
static EmuNetU32 HubListenNewToken(void) {
    for (;;) {
        const unsigned long long ns = EmuNetNowNs();
        EmuNetU32 t = (EmuNetU32)ns ^ (EmuNetU32)(ns >> 32) ^ (++g_token_seq * 2654435761u);
        int used = t == 0;
        for (int i = 0; !used && i < LISTEN_TABLE; i++) used = g_table[i] && g_table[i]->token == t;
        if (!used) return t;
    }
}

// Who this hub is, for HELLO_ACK: the computer's name, and what answers.
static void HubListenFillHelloAck(EmuNetHelloAck* a, unsigned version, EmuNetU32 token) {
    memset(a, 0, sizeof(*a));
    a->version = version;
    a->token   = token;
#ifdef _WIN32
    {
        wchar_t w[MAX_COMPUTERNAME_LENGTH + 1];
        DWORD cch = (DWORD)_countof(w);
        if (!GetComputerNameW(w, &cch) || !EmuWideToUtf8(w, a->name, sizeof(a->name))) {
            EmuNetStrCopy(a->name, (int)sizeof(a->name), "emusbk");
        }
    }
#else
    if (gethostname(a->name, sizeof(a->name) - 1) != 0) {
        EmuNetStrCopy(a->name, (int)sizeof(a->name), "emusbk");
    }
    a->name[sizeof(a->name) - 1] = '\0';
#endif
    // "emusbk hub, " and the OS in a Netplay's own words (owner,
    // 2026-12-07): a client says which it reached, then the OS, alike.
    {
        char os[96];
        EmuNetOsString(os, (int)sizeof(os));
        snprintf(a->os, sizeof(a->os), "%s%s", EMUNET_HUB_OS_SEP, os);
    }
}

static void HubListenSendErrorTo(EmuSock s, unsigned code, const char* msg) {
    EmuNetU8 buf[256];
    EmuNetW w;
    EmuNetError e;
    e.code = code;
    EmuNetStrCopy(e.message, (int)sizeof(e.message), msg);
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    EmuNetEncError(&w, &e);
    EmuNetCtlSend(s, EMUNET_MSG_ERROR, &w);
}

// ---- the agents' calls ---------------------------------------------------------

int HubListenCtlSend(HubListenConn* c, int type, const EmuNetW* w) {
    EmuLockEnter(&c->send_lock);
    const int r = EmuNetCtlSend(c->ctl, type, w);
    EmuLockLeave(&c->send_lock);
    return r;
}

void HubListenSendError(HubListenConn* c, unsigned code, const char* msg) {
    EmuLockEnter(&c->send_lock);
    HubListenSendErrorTo(c->ctl, code, msg);
    EmuLockLeave(&c->send_lock);
}

int HubListenAllowed(EmuNetU32 ip) {
    if (!g_inited) return (ip >> 24) == 127u;
    EmuLockEnter(&g_lock);
    const int ok = EmuNetAllowMatch(g_allow, g_n_allow, ip);
    EmuLockLeave(&g_lock);
    return ok;
}

int HubListenAttach(HubListenSlot* s, const wchar_t* name) {
    int ok = 0;
    memset(s, 0, sizeof(*s));
    if (!g_inited) return 0;                 // the supervisor makes the lock first
    EmuWideToUtf8(name, s->name, sizeof(s->name));
    if (!s->name[0] || !EmuEventCreate(&s->ready, 0)) return 0;
    EmuLockEnter(&g_lock);
    for (int i = 0; i < HUB_MAX_VAUX && !ok; i++) {
        if (!g_slots[i]) {
            g_slots[i] = s;
            ok = 1;
        }
    }
    EmuLockLeave(&g_lock);
    if (!ok) {
        EmuEventClose(&s->ready);
        return 0;
    }
    s->attached = 1;
    return 1;
}

// A connection handed over and never taken (its agent stopping): ended here.
static void HubListenEnd(HubListenConn* c) {
    EmuLockEnter(&g_lock);
    HubListenTableRemove(c);
    EmuLockLeave(&g_lock);
    HubListenConnFree(c);
    InterlockedDecrement(&g_users);
}

void HubListenDetach(HubListenSlot* s) {
    HubListenConn* p;
    if (!s->attached) return;
    EmuLockEnter(&g_lock);
    for (int i = 0; i < HUB_MAX_VAUX; i++) {
        if (g_slots[i] == s) g_slots[i] = NULL;
    }
    p = s->pending;
    s->pending = NULL;
    EmuLockLeave(&g_lock);
    if (p) HubListenEnd(p);
    EmuEventClose(&s->ready);
    s->attached = 0;
}

HubListenConn* HubListenTake(HubListenSlot* s) {
    HubListenConn* c;
    EmuLockEnter(&g_lock);
    c = s->pending;
    s->pending = NULL;
    if (c) s->busy = 1;
    EmuLockLeave(&g_lock);
    return c;
}

void HubListenRelease(HubListenSlot* s, HubListenConn* c) {
    EmuLockEnter(&g_lock);
    s->busy = 0;
    if (c) HubListenTableRemove(c);          // the network thread no longer sees it
    EmuLockLeave(&g_lock);
    if (!c) return;
    HubListenConnFree(c);
    InterlockedDecrement(&g_users);
}

void HubListenSetRecv(HubListenConn* c, EmuNetRecv* r, unsigned bytes, unsigned fpp) {
    EmuLockEnter(&g_lock);
    c->recv  = r;
    c->bytes = bytes;
    c->fpp   = fpp;
    EmuRtpSeqReset(&c->seq);
    EmuLockLeave(&g_lock);
}

int HubListenGetHere(HubListenConn* c, EmuNetU32* ip, EmuNetU16* port) {
    EmuLockEnter(&g_lock);
    const int known = c->here_known;
    *ip   = c->here_ip;
    *port = c->here_port;
    EmuLockLeave(&g_lock);
    return known;
}

void HubListenSeqGet(HubListenConn* c, EmuNetU32* received, EmuNetU32* lost, EmuNetU32* late) {
    EmuLockEnter(&g_lock);
    *received = c->seq.received;
    *lost     = c->seq.lost;
    *late     = c->seq.late;
    EmuLockLeave(&g_lock);
}

// Every attached Vaux as an output (the remote hub plays into its row) and
// an input (its column comes back). A v1 session knows outputs only.
static int HubListenCountList(unsigned version) {
    int n = 0;
    for (int i = 0; i < HUB_MAX_VAUX; i++) {
        if (g_slots[i]) n += version >= 2 ? 2 : 1;
    }
    return n;
}

void HubListenEncodeList(EmuNetW* w, unsigned version) {
    EmuLockEnter(&g_lock);
    EmuNetPutU16(w, (unsigned)HubListenCountList(version));
    for (int i = 0; i < HUB_MAX_VAUX; i++) {
        if (!g_slots[i]) continue;
        const unsigned last = version >= 2 ? (unsigned)EMUNET_DIR_IN : (unsigned)EMUNET_DIR_OUT;
        for (unsigned dir = (unsigned)EMUNET_DIR_OUT; dir <= last; dir++) {
            EmuNetEndpoint e;
            memset(&e, 0, sizeof(e));
            EmuNetStrCopy(e.id, (int)sizeof(e.id), g_slots[i]->name);
            EmuNetStrCopy(e.name, (int)sizeof(e.name), g_slots[i]->name);
            e.api       = EMUNET_API_VAUX;
            // The rate is the connecting hub's (vaux-plan.md): any is taken.
            e.flags     = EMUNET_EPF_ANY_RATE;
            e.channels  = 2;
            e.direction = dir;
            e.mode      = EMUNET_MODE_SHARED;
            e.formats   = EMUNET_FMT_S24;
            EmuNetEncEndpoint(w, version, &e);
        }
    }
    EmuLockLeave(&g_lock);
}

// The first OPEN names the Vaux: hand the connection to its agent. 0 =
// handed over; else the EMUNET_E_* to answer, with `why`.
static unsigned HubListenHandOver(HubListenConn* c, const EmuNetOpen* m, char* why, int cap) {
    HubListenSlot* s = NULL;
    unsigned rc = EMUNET_OK;
    EmuLockEnter(&g_lock);
    if (!m->id[0]) {
        // "" = the default: the only listening Vaux, when there is one.
        int n = 0;
        for (int i = 0; i < HUB_MAX_VAUX; i++) {
            if (g_slots[i]) { s = g_slots[i]; n++; }
        }
        if (n != 1) s = NULL;
    } else {
        for (int i = 0; i < HUB_MAX_VAUX && !s; i++) {
            if (g_slots[i] && strcmp(g_slots[i]->name, m->id) == 0) s = g_slots[i];
        }
    }
    if (!s) {
        rc = EMUNET_E_NO_ENDPOINT;
        if (m->id[0]) snprintf(why, (size_t)cap, "no listening Vaux named %s on this computer", m->id);
        else snprintf(why, (size_t)cap, "name a Vaux: this computer has more than one listening, or none");
    } else if (s->busy || s->pending) {
        rc = EMUNET_E_BUSY;
        snprintf(why, (size_t)cap, "%s is in a session with another computer", s->name);
    } else {
        c->first   = *m;
        s->pending = c;
        InterlockedIncrement(&g_users);
        EmuEventSet(&s->ready);
    }
    EmuLockLeave(&g_lock);
    return rc;
}

// ---- the connection thread ---------------------------------------------------------

// Not on the allowed list. Its first record is read before the answer: an
// ERROR sent at once, and the socket closed while the client was still
// sending, would draw a reset - and a reset throws away what it had not
// read yet, the ERROR with it. Then it is let hang up.
static void HubListenRefuse(HubListenConn* c, EmuNetU8* buf, int cap) {
    char ipstr[32], msg[EMUNET_NAME_MAX];
    int type = 0, len = 0;
    EmuNetIpToStr(c->ip, ipstr, sizeof(ipstr));
    EMU_DBG_PRINTF("[emusbk_hub] listen: refused %s - not on the allowed list\n", ipstr);
    if (EmuNetCtlRecv(c->ctl, 2000, &type, buf, cap, &len) != 1) return;
    snprintf(msg, sizeof(msg), "%s is not on this hub's allowed list: allow it in a listening "
             "Vaux's settings on that computer", ipstr);
    HubListenSendErrorTo(c->ctl, EMUNET_E_NOT_ALLOWED, msg);
    const unsigned long long t0 = EmuTickMs();
    while (!HubListenStopping() && EmuTickMs() - t0 < 1000 &&
           EmuNetCtlRecv(c->ctl, 100, &type, buf, cap, &len) >= 0) {
    }
}

static EMU_THREAD_PROC(HubListenConnProc) {
    HubListenJob* j = (HubListenJob*)arg;
    HubListenConn* c = j->c;
    const int refuse = j->refuse, worker = j->worker;
    EmuNetU8* buf = (EmuNetU8*)malloc(EMUNET_CTL_MAX_PAYLOAD);
    EmuNetU8* out = (EmuNetU8*)malloc(EMUNET_CTL_MAX_PAYLOAD);
    int handed = 0;
    unsigned long long last = EmuTickMs();
    char ipstr[32];
    free(j);
    EmuNetIpToStr(c->ip, ipstr, sizeof(ipstr));
    if (!buf || !out) goto done;
    if (refuse) {
        HubListenRefuse(c, buf, EMUNET_CTL_MAX_PAYLOAD);
        goto done;
    }
    while (!HubListenStopping() && EmuTickMs() - last < LISTEN_IDLE_MS) {
        int type = 0, len = 0;
        EmuNetR rd;
        EmuNetW w;
        const int r = EmuNetCtlRecv(c->ctl, 200, &type, buf, EMUNET_CTL_MAX_PAYLOAD, &len);
        if (r < 0) break;
        if (r == 0) continue;
        last = EmuTickMs();
        EmuNetRInit(&rd, buf, len);
        if (type == EMUNET_MSG_HELLO) {
            EmuNetHello h;
            EmuNetHelloAck a;
            if (c->version) continue;               // said already
            EmuNetDecHello(&rd, &h);
            const unsigned version = EmuNetSessionVersion(h.version);
            if (!version) {
                HubListenSendErrorTo(c->ctl, EMUNET_E_VERSION, "protocol version not supported");
                break;
            }
            EmuLockEnter(&g_lock);
            c->version = version;
            c->token   = HubListenNewToken();
            HubListenTableAdd(c);                   // its probe is answered from now
            EmuLockLeave(&g_lock);
            HubListenFillHelloAck(&a, version, c->token);
            EmuNetWInit(&w, out, EMUNET_CTL_MAX_PAYLOAD);
            EmuNetEncHelloAck(&w, &a);
            if (HubListenCtlSend(c, EMUNET_MSG_HELLO_ACK, &w) != 0) break;
            EMU_DBG_PRINTF("[emusbk_hub] listen: hello from %s \"%s\" (protocol %u)\n",
                           ipstr, h.name, version);
        } else if (!c->version) {
            HubListenSendErrorTo(c->ctl, EMUNET_E_PROTOCOL, "HELLO first");
            break;
        } else if (type == EMUNET_MSG_LIST_REQ) {
            EmuNetWInit(&w, out, EMUNET_CTL_MAX_PAYLOAD);
            HubListenEncodeList(&w, c->version);
            if (HubListenCtlSend(c, EMUNET_MSG_LIST, &w) != 0) break;
        } else if (type == EMUNET_MSG_OPEN) {
            EmuNetOpen m;
            EmuNetOpenAck a;
            EmuNetDecOpen(&rd, &m);
            memset(&a, 0, sizeof(a));
            a.direction = m.direction ? m.direction : EMUNET_DIR_OUT;
            a.result = HubListenHandOver(c, &m, a.message, (int)sizeof(a.message));
            if (a.result == EMUNET_OK) {
                // Its agent answers the OPEN and runs the session.
                EMU_DBG_PRINTF("[emusbk_hub] listen: %s opens %s\n", ipstr,
                               m.id[0] ? m.id : "(the only listening Vaux)");
                handed = 1;
                break;
            }
            EMU_DBG_PRINTF("[emusbk_hub] listen: %s refused: %s\n", ipstr, a.message);
            EmuNetWInit(&w, out, EMUNET_CTL_MAX_PAYLOAD);
            EmuNetEncOpenAck(&w, &a);
            if (HubListenCtlSend(c, EMUNET_MSG_OPEN_ACK, &w) != 0) break;
        } else if (type == EMUNET_MSG_CLOSE) {
            break;
        }
        // STATUS_REQ (a keep-alive at most) and a newer peer's messages: skipped.
    }
done:
    if (!handed) {
        EmuLockEnter(&g_lock);
        HubListenTableRemove(c);
        EmuLockLeave(&g_lock);
        HubListenConnFree(c);
    }
    free(out);
    free(buf);
    InterlockedExchange(&g_workers[worker].done, 1);
    return 0;
}

// ---- the accept and network threads --------------------------------------------------

// Finished connection threads joined and their places freed. Accept thread.
static void HubListenReap(void) {
    for (int i = 0; i < LISTEN_MAX_CONNS; i++) {
        HubListenWorker* k = &g_workers[i];
        if (!k->used || !InterlockedCompareExchange(&k->done, 0, 0)) continue;
        if (!EmuThreadJoin(&k->t, 0)) continue;     // its last lines: next time
        EmuThreadClose(&k->t);
        k->used = 0;
    }
}

static void HubListenServe(EmuSock s, EmuNetU32 ip) {
    int wi = -1;
    HubListenReap();
    for (int i = 0; i < LISTEN_MAX_CONNS && wi < 0; i++) {
        if (!g_workers[i].used) wi = i;
    }
    HubListenConn* c = wi >= 0 ? (HubListenConn*)calloc(1, sizeof(HubListenConn)) : NULL;
    HubListenJob*  j = c ? (HubListenJob*)malloc(sizeof(HubListenJob)) : NULL;
    if (!j) {
        // Too many at once (or no memory): closed unanswered.
        free(c);
        EmuSockClose(s);
        return;
    }
    c->ctl = s;
    c->udp = g_udp;
    c->ip  = ip;
    EmuLockInit(&c->send_lock);
    EmuRtpSeqReset(&c->seq);
    j->c      = c;
    j->refuse = !HubListenAllowed(ip);
    j->worker = wi;
    InterlockedExchange(&g_workers[wi].done, 0);
    if (!EmuThreadStart(&g_workers[wi].t, HubListenConnProc, j)) {
        free(j);
        HubListenConnFree(c);
        return;
    }
    g_workers[wi].used = 1;
}

static EMU_THREAD_PROC(HubListenAcceptProc) {
    const EmuSock tcp = (EmuSock)(size_t)arg;
    while (!HubListenStopping()) {
        EmuNetU32 ip = 0;
        const EmuSock s = EmuTcpAccept(tcp, 250, &ip);
        if (s == EMUNET_BAD_SOCK) {
            HubListenReap();
            continue;
        }
        HubListenServe(s, ip);
    }
    return 0;
}

// Every datagram on the port: a probe answered, a HERE noted, audio into
// the session's receiver - only from the connection's own address with its
// own token.
static EMU_THREAD_PROC(HubListenNetProc) {
    const EmuSock udp = (EmuSock)(size_t)arg;
    EmuNetU8* pkt = (EmuNetU8*)malloc(EMUNET_UDP_MAX + 64);
    void* rt;
    if (!pkt) return 0;
    // The receivers it writes are what the Vaux's rows play from: it runs
    // as the hub's other audio threads do.
    rt = EmuThreadRealtime();
    while (!HubListenStopping()) {
        EmuNetU32 ip = 0;
        EmuNetU16 port = 0;
        EmuRtpPacket p;
        const int n = EmuUdpRecvFrom(udp, pkt, EMUNET_UDP_MAX + 64, 250, &ip, &port);
        if (n <= 0 || EmuRtpParse(pkt, n, &p) != 0) continue;
        EmuLockEnter(&g_lock);
        HubListenConn* c = NULL;
        for (int i = 0; i < LISTEN_TABLE && !c; i++) {
            if (g_table[i] && g_table[i]->token == p.ssrc && g_table[i]->ip == ip) c = g_table[i];
        }
        if (c && p.pt == EMUNET_PT_PROBE) {
            EmuNetU8 b[16];
            EmuNetW w;
            EmuNetR r;
            EmuNetRInit(&r, p.payload, p.payload_bytes);
            const EmuNetU32 id = EmuNetGetU32(&r);
            EmuNetWInit(&w, b, (int)sizeof(b));
            EmuNetPutU32(&w, id);
            EmuNetPutU16(&w, (unsigned)n);
            // Sent UNDER g_lock on purpose (audit 3 L2, kept): the lock is
            // what keeps `c` alive - every free takes it out of g_table
            // under g_lock first. The record is a few bytes into a kernel
            // send buffer of tens of KB, and probes come only while a
            // session sets up, so a peer that does not read would need
            // thousands unread before this could block.
            HubListenCtlSend(c, EMUNET_MSG_PROBE_ACK, &w);
        } else if (c && p.pt == EMUNET_PT_HERE) {
            // The latest one wins: a client whose socket moved says so.
            c->here_known = 1;
            c->here_ip    = ip;
            c->here_port  = port;
        } else if (c && c->recv &&
                   ((p.pt == EMUNET_PT_L24 && c->bytes == 3) ||
                    (p.pt == EMUNET_PT_L16 && c->bytes == 2))) {
            const int fb = 2 * (int)c->bytes;
            EmuNetU32 fill = 0;
            if (p.payload_bytes > 0 && p.payload_bytes % fb == 0 &&
                p.payload_bytes / (int)c->bytes <= (int)(sizeof(c->scratch) / sizeof(c->scratch[0])) &&
                p.payload_bytes / fb <= (int)c->fpp) {
                const int frames = p.payload_bytes / fb;
                if (EmuRtpSeqCheck(&c->seq, p.seq, p.ts, frames, &fill) == 0) {
                    EmuRtpUnpack(p.payload, frames * 2, (int)c->bytes, c->scratch);
                    EmuNetRecvWrite(c->recv, c->scratch, (unsigned)frames, fill, EmuNetNowNs());
                }
            }
        }
        EmuLockLeave(&g_lock);
    }
    EmuThreadRealtimeRevert(rt);
    free(pkt);
    return 0;
}

// ---- the supervisor's ---------------------------------------------------------------

// Stop the threads and close the port. A thread that will not stop keeps
// what it uses: its socket is left open (leaked), never closed under it.
static void HubListenClose(void) {
    int accept_joined = 1, net_joined = 1;
    if (!g_open) return;
    EmuEventSet(&g_stop);
    if (EmuThreadValid(&g_accept_thread)) {
        accept_joined = EmuThreadJoin(&g_accept_thread, LISTEN_JOIN_MS);
        if (accept_joined) EmuThreadClose(&g_accept_thread);
    }
    if (EmuThreadValid(&g_net_thread)) {
        net_joined = EmuThreadJoin(&g_net_thread, LISTEN_JOIN_MS);
        if (net_joined) EmuThreadClose(&g_net_thread);
    }
    // The connection threads: each ends within its 200 ms read.
    if (accept_joined) {
        for (int i = 0; i < LISTEN_MAX_CONNS; i++) {
            HubListenWorker* k = &g_workers[i];
            if (!k->used) continue;
            if (EmuThreadJoin(&k->t, LISTEN_JOIN_MS)) {
                EmuThreadClose(&k->t);
                k->used = 0;
            } else {
                EMU_DBG("[emusbk_hub] listen: a connection thread did not stop; leaking it\n");
            }
        }
    }
    if (!accept_joined || !net_joined) g_stuck = 1;
    if (accept_joined) EmuSockClose(g_tcp);
    else EMU_DBG("[emusbk_hub] listen: the accept thread did not stop; leaking it\n");
    if (net_joined && InterlockedCompareExchange(&g_users, 0, 0) == 0) EmuSockClose(g_udp);
    else EMU_DBG("[emusbk_hub] listen: the audio socket is still in use; leaking it\n");
    g_tcp  = EMUNET_BAD_SOCK;
    g_udp  = EMUNET_BAD_SOCK;
    g_open = 0;
    EMU_DBG_PRINTF("[emusbk_hub] listen: port %u closed\n", g_port);
}

void HubListenManage(int want, unsigned port) {
    if (!g_inited) {
        EmuLockInit(&g_lock);
        if (!EmuEventCreate(&g_stop, 1)) return;
        g_inited = 1;
    }
    if (!want) {
        HubListenClose();
        g_state = EMUSBK_HUB_LISTEN_OFF;
        g_want_port = 0;
        return;
    }
    // The allowed list, every pass: an address taken off it is seen by its
    // session within a second.
    {
        static wchar_t s[EMUNET_ALLOWED_MAX * 24];
        EmuNetAllow l[EMUNET_ALLOWED_MAX];
        int n = 0;
        if (EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, EMUSBK_VAUX_LISTEN_ALLOWED_W,
                                 s, _countof(s))) {
            n = EmuNetAllowParseList(s, l, EMUNET_ALLOWED_MAX);
        }
        EmuLockEnter(&g_lock);
        if (n) memcpy(g_allow, l, (size_t)n * sizeof(l[0]));
        g_n_allow = n;
        EmuLockLeave(&g_lock);
    }
    if (g_open && g_port == port) return;
    HubListenClose();                       // another port: this one let go first
    if (g_stuck) {
        // Said once; the Vaux rows show the port closed.
        if (g_state != EMUSBK_HUB_LISTEN_OFF) {
            EMU_DBG("[emusbk_hub] listen: a thread of the last port did not stop - "
                    "no port opens until the audio service restarts\n");
        }
        g_state = EMUSBK_HUB_LISTEN_OFF;
        g_want_port = port;
        return;
    }
    if (port != g_want_port) g_retry_at = 0;
    g_want_port = port;
    if (EmuTickMs() < g_retry_at) return;
    if (!g_net_up) {
        if (EmuNetInit() != 0) return;
        g_net_up = 1;
    }
    g_tcp = EmuTcpListen((EmuNetU16)port);
    g_udp = g_tcp != EMUNET_BAD_SOCK ? EmuUdpBind((EmuNetU16)port) : EMUNET_BAD_SOCK;
    if (g_tcp == EMUNET_BAD_SOCK || g_udp == EMUNET_BAD_SOCK) {
        EmuSockClose(g_tcp);
        EmuSockClose(g_udp);
        g_tcp = g_udp = EMUNET_BAD_SOCK;
        if (g_state != EMUSBK_HUB_LISTEN_PORT_BUSY) {
            EMU_DBG_PRINTF("[emusbk_hub] listen: port %u is in use - tried again every %u s\n",
                           port, LISTEN_RETRY_MS / 1000u);
        }
        g_state    = EMUSBK_HUB_LISTEN_PORT_BUSY;
        g_retry_at = EmuTickMs() + LISTEN_RETRY_MS;
        return;
    }
    EmuEventReset(&g_stop);
    if (!EmuThreadStart(&g_net_thread, HubListenNetProc, (void*)(size_t)g_udp)) {
        EmuSockClose(g_tcp);
        EmuSockClose(g_udp);
        g_tcp = g_udp = EMUNET_BAD_SOCK;
        g_retry_at = EmuTickMs() + LISTEN_RETRY_MS;
        return;
    }
    if (!EmuThreadStart(&g_accept_thread, HubListenAcceptProc, (void*)(size_t)g_tcp)) {
        g_open = 1;                         // the network thread runs: closed the usual way
        g_port = port;
        HubListenClose();
        g_retry_at = EmuTickMs() + LISTEN_RETRY_MS;
        return;
    }
    g_open  = 1;
    g_port  = port;
    g_state = EMUSBK_HUB_LISTEN_ON;
    EMU_DBG_PRINTF("[emusbk_hub] listen: port %u open (TCP control, UDP audio)\n", port);
}

void HubListenStop(void) {
    if (!g_inited) return;
    HubListenClose();
    g_state = EMUSBK_HUB_LISTEN_OFF;
    g_want_port = 0;
    if (g_net_up) {
        EmuNetShutdown();
        g_net_up = 0;
    }
}

int HubListenState(unsigned* port) {
    if (port) *port = g_want_port;
    return g_state;
}
