// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_vaux.cpp — the Vauxes' agents (docs/vaux-plan.md).
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.
//
// A VAUX IS AN ENDPOINT LIKE A VASIO (the redesign's step 2,
// 2026-11-24) whose far side is a Netplay on another machine - a
// bridge whose far side is the network. It has a row and a column with a
// Vasio's keys, `<name>` and `vin_<name>`, and this agent plays both of
// its halves over ONE session to the Player:
//
//     source ring ──► agent ──RTP/UDP──► Player ──► its output
//     (whatever the column is fed from)
//
//     Player's input ──RTP/UDP──► agent ──► ring `<name>` ──► consumers
//                                        (the row's: Mixer In, a Vasio, ...)
//                     └──────── TCP control ────────┘
//
// THE OUTPUT reads its source as a bridge does (BridgeResolveSource): the
// mix's MixerOut ring when the Mixer Out cell feeds it, else the ring of
// the row that does - another endpoint, a box's capture, an aggregate's
// clock master. It sends the frames as they are produced, at the source's
// rate; the Player's servo absorbs the two clocks. It lets them out
// SMOOTHLY: the ring advances a producer period at a time, and the agent
// releases the frames over the period after the commit, by the commit's
// stamp (EmuRingPhaseFrames), so the Player sees a packet a millisecond.
//
// THE INPUT arrives as RTP on the same UDP socket - the "here I am" packet
// (EMUNET_PT_HERE) tells the Player where - into the receiver the Player
// itself uses (net/emusbk_netrecv.c: a cushion, a servo, a resampler), and
// out on this agent's own 1 ms timer into a ring named after the Vaux,
// in a bridge's terms: the open event, `streaming`, `sample_rate`, the
// commit stamp. So the mixer, the capture gate and the Vasio and bridge
// consumers take it as any endpoint's, with nothing new on their side.
// While the output runs the ring also says `host_inputs`: an endpoint
// taking input is what makes the hub count it as a listening sink.
//
// ONE RATE, LIKE A BOX (owner, 2026-11-24): the session runs at the rate
// the output's source streams at, or at the Mixer's when nothing is sent;
// a change restarts the session.
//
// EVERY NETWORK CALL IS ON THE AGENT'S THREAD. Connecting to a machine
// that does not answer costs seconds; the supervisor only starts and
// stops threads, and its stop is a bounded join that leaks rather than
// waits on a stuck socket (feedback: bounded joins check their result).
//
// Windows and the Mac (the socket shims: net/emusbk_netsys_win.c and
// net/emusbk_netsys_posix.c, the Mac's hubd linking net/ since 2026-12-01);
// the supervisor's calls are guarded until the Linux build links it too.

#include "emusbk_hub_internal.h"
#include "emusbk_hub_listen.h"
#include "emusbk_servo.h"
#include "../net/emusbk_netctl.h"
#include "../net/emusbk_netrecv.h"
#include "../net/emusbk_rtp.h"
#include "../net/emusbk_netplay_id.h"   // the listening port's default yields to a Netplay's

// ---- a LISTENING Vaux (item 8, 2026-12-06) ---------------------------------
//
// Another computer's hub connects to this one (emusbk_hub_listen.cpp: one
// port for the hub) and names this Vaux; the listener hands the connection
// here and the session runs on the paths above, roles turned round:
//
//     remote hub's output ──RTP──► the listener's network thread ──►
//         receiver (as they came) ──► ring `<name>` on the sender's clock
//         (the input's schedule, as a Netplay's input)
//     source ring ──► agent ──RTP──► the remote hub (its input; it follows
//         this clock, as it follows a Netplay's input)
//
// The remote hub chooses the rate (its OPEN), as a Netplay's client does;
// the column goes back only while its source runs at that rate. Nothing is
// paced from here: the remote's output is answered "not paced", so it
// sends as its source makes it and this side follows.

// ---- a LOCAL far side (item 7, 2026-12-05) ------------------------------
//
// A Vaux whose far side is an audio device of THIS computer
// (EMUSBK_VAUX_MODE_LOCAL) runs the same session with the network taken
// out: the device is opened here, by the Netplay's own backend, and the two
// receivers the network fed are fed directly - the output's by the take
// loop, the input's by the device's capture thread. Everything else - the
// source, the pace block, the input's schedule on the device's clock, the
// ring, the status - is the network session's, unchanged.
//
// Windows: the Netplay's Windows-audio backend, linked into the hub library
// (windows/netplayd/emusbk_netplayd_wasapi.c). The Mac: the Mac Netplay's
// Core Audio backend, the same calls (NpCa*), linked into hubd
// (macos/netplayd/emusbk_netplayd_coreaudio.c). Linux not yet: a local Vaux
// there refuses to open and says why.
#if defined(_WIN32) || defined(__APPLE__)
#include <stdarg.h>
#include <stdio.h>
#ifdef _WIN32
extern "C" {
#include "../windows/netplayd/emusbk_netplayd.h"
#include "../windows/asiohelper/emusbk_asio_client.h"
}
// Windows audio, or a third-party ASIO driver hosted by its helper process
// (item 9, windows/asiohelper): the id says which (NpAsioIsId). One handle
// for either; the backend's own object is what a stuck thread keeps, so the
// handle is always freed.
typedef struct { NpOut* w; NpAsioStream* a; } HubDevOut;
typedef struct { NpIn*  w; NpAsioStream* a; } HubDevIn;
static HubDevOut* HubDevOutOpen(const char* id, EmuNetU32 rate, unsigned bytes, EmuNetRecv* r,
                                NpOpened* op, char* err, int errcap) {
    HubDevOut* d = (HubDevOut*)calloc(1, sizeof(*d));
    if (!d) { EmuNetStrCopy(err, errcap, "out of memory"); return NULL; }
    if (NpAsioIsId(id)) d->a = NpAsioOpen(id, rate, r, op, err, errcap);
    else                d->w = NpWasapiOpen(id, rate, bytes, r, op, err, errcap);
    if (!d->a && !d->w) { free(d); return NULL; }
    return d;
}
static int HubDevOutFailed(HubDevOut* d) {
    return d && (d->a ? NpAsioFailed(d->a) : NpWasapiFailed(d->w));
}
// Failed only because its ASIO driver asked to be reset: open it again at once.
static int HubDevOutReset(HubDevOut* d) {
    return d && d->a && NpAsioResetAsked(d->a);
}
static int HubDevOutClose(HubDevOut* d) {
    int r;
    if (!d) return 1;
    r = d->a ? NpAsioClose(d->a) : NpWasapiClose(d->w);
    free(d);
    return r;
}
static HubDevIn* HubDevInOpen(const char* id, EmuNetU32 rate, unsigned bytes, NpCapSink sink,
                              void* user, NpOpened* op, char* err, int errcap) {
    HubDevIn* d = (HubDevIn*)calloc(1, sizeof(*d));
    if (!d) { EmuNetStrCopy(err, errcap, "out of memory"); return NULL; }
    if (NpAsioIsId(id)) d->a = NpAsioCaptureOpen(id, rate, sink, user, op, err, errcap);
    else                d->w = NpWasapiCaptureOpen(id, rate, bytes, sink, user, op, err, errcap);
    if (!d->a && !d->w) { free(d); return NULL; }
    return d;
}
static int HubDevInFailed(HubDevIn* d) {
    return d && (d->a ? NpAsioFailed(d->a) : NpWasapiCaptureFailed(d->w));
}
static int HubDevInReset(HubDevIn* d) {
    return d && d->a && NpAsioResetAsked(d->a);
}
static unsigned long HubDevInGlitches(HubDevIn* d) {
    return !d ? 0 : d->a ? NpAsioGlitches(d->a) : NpWasapiCaptureGlitches(d->w);
}
static int HubDevInClose(HubDevIn* d) {
    int r;
    if (!d) return 1;
    r = d->a ? NpAsioClose(d->a) : NpWasapiCaptureClose(d->w);
    free(d);
    return r;
}
#else
extern "C" {
#include "../macos/netplayd/emusbk_netplayd.h"
}
typedef NpOut HubDevOut;
typedef NpIn  HubDevIn;
#define HubDevOutOpen        NpCaOpen
#define HubDevOutFailed      NpCaFailed
#define HubDevOutClose       NpCaClose
#define HubDevInOpen         NpCaCaptureOpen
#define HubDevInFailed       NpCaCaptureFailed
#define HubDevInGlitches     NpCaCaptureGlitches
#define HubDevInClose        NpCaCaptureClose
static int HubDevOutReset(HubDevOut*) { return 0; }   // no ASIO driver here
static int HubDevInReset(HubDevIn*)   { return 0; }
#endif

// The backend's log line, the Netplay's console there; the hub's debug
// output here.
extern "C" void NpLog(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    EMU_DBG_PRINTF("[emusbk_hub] vaux device: %s\n", line);
    (void)line;
}
#else
typedef struct NpOut NpOut;
typedef struct NpIn  NpIn;
typedef NpOut HubDevOut;
typedef NpIn  HubDevIn;
typedef struct {
    EmuNetU32 device_rate;
    EmuNetU32 device_frames;
    unsigned  mode;
    unsigned  format;
} NpOpened;
typedef void (*NpCapSink)(void* user, const EmuNetI32* stereo, unsigned frames);
static const char kHubDevNone[] = "a device of this computer is not supported here yet";
static NpOut* HubDevOutOpen(const char*, EmuNetU32, unsigned, EmuNetRecv*, NpOpened*,
                            char* err, int errcap) {
    EmuNetStrCopy(err, errcap, kHubDevNone);
    return NULL;
}
static int HubDevOutFailed(NpOut*) { return 0; }
static int HubDevOutReset(NpOut*) { return 0; }
static int HubDevOutClose(NpOut*) { return 1; }
static NpIn* HubDevInOpen(const char*, EmuNetU32, unsigned, NpCapSink, void*, NpOpened*,
                          char* err, int errcap) {
    EmuNetStrCopy(err, errcap, kHubDevNone);
    return NULL;
}
static int HubDevInFailed(NpIn*) { return 0; }
static int HubDevInReset(NpIn*) { return 0; }
static unsigned long HubDevInGlitches(NpIn*) { return 0; }
static int HubDevInClose(NpIn*) { return 1; }
#endif

#define NET_CONNECT_MS   1500    // TCP connect
#define NET_REPLY_MS     2000    // the Player's answer to HELLO / OPEN
#define NET_PROBE_MS      300    // per probe try, three tries
#define NET_RETRY_MS     3000    // between failed sessions
#define NET_RESET_RETRY_MS 250   // after an ASIO driver's reset request: nothing
                                 // failed, so opened again at once (owner,
                                 // 2026-12-09); the old helper has ended by then
                                 // (NpAsioClose waits for it)
#define NET_REFUSED_RETRY_MS 5000 // after a refusal: allowing this computer on the
                                 // Netplay connects within this, without flooding it
#define NET_STATUS_MS    1000    // status request = the keep-alive, and HERE's
#define NET_JOIN_MS      4000    // longer than any single wait above
#define NET_SEND_FAILS     50    // consecutive failed sends end the session
#define NET_DEFAULT_LATENCY_MS 20   // the input's cushion when none is set (the Player's own default)
#define NET_IN_MAX_BLOCK  512    // the input's block, frames (1 ms; 384 at 384 kHz)
#define NET_IN_STALL_BLOCKS 64   // further behind than this: start the timeline again

// The agent's states are the status's (EmusbkHubVauxInfo): one copy.
#define HUB_NET_IDLE        EMUSBK_HUB_NET_IDLE
#define HUB_NET_CONNECTING  EMUSBK_HUB_NET_CONNECTING
#define HUB_NET_STREAMING   EMUSBK_HUB_NET_STREAMING
#define HUB_NET_FAILED      EMUSBK_HUB_NET_FAILED
#define HUB_NET_REFUSED     EMUSBK_HUB_NET_REFUSED

// Build parameters: the supervisor compares them every pass and rebuilds
// the agent when one moves.
typedef struct {
    wchar_t   name[80];                   // the Vaux: its row key and its ring
    wchar_t   col[84];                    // "net_<name>": its status row's id
    unsigned  mode;                       // EMUSBK_VAUX_MODE_*: a Netplay, or a device here
    wchar_t   host[256];
    unsigned  port;
    wchar_t   out_ep[EMUNET_ID_MAX];      // the Player's output ("" = its default)
    wchar_t   in_ep[EMUNET_ID_MAX];       // the Player's input ("" = its default)
    unsigned  latency_ms;                 // both cushions; 0 = the defaults
    int       rate;                       // the session's, both directions
    wchar_t   src[80];                    // the ring the output sends; "" = no output
    int       in_on;                      // a listening consumer reads the row
} HubVauxCfg;

typedef struct {
    HubVauxCfg cfg;

    EmuThread thread;
    EmuEvent  stop;                       // manual-reset
    // The supervisor's word on the input, every pass (cfg.in_on was only
    // the first): the thread opens or stops it to match.
    volatile LONG want_in;
    // ...and on the output: the ring its column is fed from, "" = nothing
    // routed in (cfg.src was only the first). Written under `src_lock` by
    // the supervisor, `src_gen` bumped; the thread copies it when the
    // generation moves and opens, stops or switches the output inside the
    // session - so re-routing the column never interrupts the input.
    EmuLock       src_lock;
    wchar_t       want_src[80];
    int           want_follow;            // ...and it can follow the Player's clock (HubVauxSourceFollows)
    volatile LONG src_gen;
    volatile LONG out_open;               // the session's output is open (status)

    // The Player answered EMUNET_E_NOT_ALLOWED this session. The agent
    // thread's alone: set by HubVauxExpect, read when the session ends.
    int           refused;
    // A device here ended because its ASIO driver asked to be reset: the
    // next session opens after NET_RESET_RETRY_MS, not NET_RETRY_MS. The
    // agent thread's alone, like `refused`.
    int           reset;
    // The input's OPEN is answered while the loop streams (the output does
    // not wait on a device opening far away): its OPEN_ACK, set aside by
    // whoever reads the control socket - HubVauxPollControl, or an output's
    // open waiting for its own - for the loop to take. `in_ack_skip`: acks
    // of OPENs given up on (timed out, or the route went), dropped as they
    // come. The agent thread's alone.
    int           in_ack_ready;
    int           in_ack_skip;
    EmuNetOpenAck in_ack;

    // Published by the thread for the status.
    volatile LONG state;                  // HUB_NET_*
    volatile LONG packets;                // sent this session
    volatile LONG resnaps;                // the ring lapped us
    volatile LONG remote_state;           // EMUNET_ST_* from the Player's STATUS
    volatile LONG remote_lost;
    volatile LONG remote_underruns;
    volatile LONG remote_ppm;
    volatile LONG remote_backlog;         // the Player's smoothed total (STATUS)
    volatile LONG status_seq;             // STATUS records read, for the paced loop
    // PACED output (the redesign's step 3): the Player's device is the
    // clock, this agent its consumer, the source following both.
    volatile LONG paced_on;
    volatile LONG paced_target;           // the Player's backlog it holds; 0 until latched
    volatile LONG paced_ppm;              // the take rate's correction
    volatile LONG paced_sat;              // ...on its rail
    volatile LONG src_starves;            // the source short when a take was due
    volatile LONG in_on;                  // the session carries the input
    volatile LONG in_state;               // the receiver's EMUNET_ST_*
    volatile LONG in_packets;
    volatile LONG in_lost;
    volatile LONG in_late;
    volatile LONG in_underruns;
    volatile LONG in_ppm;
    volatile LONG in_remote_glitches;

    // A LISTENING Vaux: its place at the hub's port for the agent's life,
    // and its session's figures for the status.
    HubListenSlot listen;
    volatile LONG sess_rate;              // the session's rate: the connecting hub's
    volatile LONG peer_ip;                // ...its address; 0 = nobody connected
    volatile LONG src_rate_off;           // the column's source rate when it is not the session's

    // The thread's own.
    char      host_a[256];
    char      out_a[EMUNET_ID_MAX];
    char      in_a[EMUNET_ID_MAX];
    EmuNetU8  ctl_buf[EMUNET_CTL_MAX_PAYLOAD];
    EmuNetU8  pkt[EMUNET_UDP_MAX];
    EmuNetU8  rx[EMUNET_UDP_MAX + 64];
    LONG      frames[(EMUNET_AUDIO_MAX_JUMBO / 6) * 2];   // one packet out, stereo
    EmuNetI32 in_pcm[EMUNET_AUDIO_MAX_JUMBO / 2];         // one packet in, unpacked
    double    in_dbl[NET_IN_MAX_BLOCK * 2];               // one block out of the receiver
    LONG      in_blk[NET_IN_MAX_BLOCK * 2];               // ...as the ring takes it
} HubVaux;

static HubVaux* g_nets[HUB_MAX_VAUX];

// Agents that did not stop in time (HubVauxDestroy leaked them): one still
// owns ring <name> and may write it, so no new agent of that name starts
// while it runs (audit 3 V1). Each pass frees the ones that have since
// ended (HubVauxReapLeaked) - an agent held up by a slow driver load
// elsewhere ends seconds later, and its Vaux comes back then. Supervisor's
// thread only. Full, no agent starts at all: more stuck agents than Vauxes
// is no state to start more in.
static HubVaux* g_net_leaked[HUB_MAX_VAUX];
static int      g_net_leaked_full;

static void HubVauxFree(HubVaux* n);

static int HubVauxLeakedName(const wchar_t* name) {
    if (g_net_leaked_full) return 1;
    for (int i = 0; i < HUB_MAX_VAUX; i++) {
        if (g_net_leaked[i] && wcscmp(g_net_leaked[i]->cfg.name, name) == 0) return 1;
    }
    return 0;
}

static void HubVauxReapLeaked(void) {
    for (int i = 0; i < HUB_MAX_VAUX; i++) {
        HubVaux* n = g_net_leaked[i];
        if (!n || !EmuThreadJoin(&n->thread, 0)) continue;
        EmuThreadClose(&n->thread);
        g_net_leaked[i] = NULL;
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: the leaked agent ended after all\n", n->cfg.name);
        HubVauxFree(n);
    }
}

// A LOCAL far side's input hand-over: the capture thread writes the
// receiver once it is set (`ready`), the agent reads it on its schedule.
// Allocated per open, and leaked with the capture thread if that one will
// not stop.
typedef struct {
    volatile LONG ready;
    EmuNetRecv*   recv;
    volatile LONG blocks;                   // capture blocks delivered: the status's packets
} HubVauxLocalIn;

// A session's local devices; `on` = this Vaux's far side is here.
struct HubVauxLocal {
    int            on;
    HubDevOut*     out;
    EmuNetRecv*    out_recv;                // what `out` plays, fed by the take loop
    HubDevIn*      in;
    HubVauxLocalIn* in_ctx;
};

// ---- what a Vaux wants -------------------------------------------------

// Who feeds the Vaux's column, vin_<name>: the same rule a Vasio and a
// bridge apply to their own (one source, the column being a radio). Fills
// the RING to read - the mix's MixerOut ring for the Mixer Out cell, an
// aggregate row's clock master, else the row's own key - and `*is_mix`.
// 0 = nothing routed in.
static int HubVauxResolveSource(const wchar_t* name, wchar_t* out, size_t cch, int* is_mix) {
    wchar_t vin[100];
    DWORD v = 0;
    out[0] = L'\0';
    *is_mix = 0;
    _snwprintf_s(vin, _countof(vin), _TRUNCATE, L"vin_%ls", name);
    if (ReadRoutingDword(L"MixerOut", vin, &v) && v == 1) {
        // WHICH mix: each Mixer Out cell carries its own selection.
        HubMixerOutRingName(HubSinkMixFor(vin), out, cch);
        *is_mix = 1;
        return 1;
    }
    EmuSettingsKey root;
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_ROUTING_W, &root)) return 0;
    int found = 0;
    for (unsigned i = 0; !found && i < 4096u; i++) {
        wchar_t row[128];
        if (!EmuSettingsEnumSubkey(&root, i, row, _countof(row))) break;
        if (_wcsicmp(row, name) == 0 || _wcsicmp(row, L"MixerOut") == 0) continue;
        v = 0;
        if (!ReadRoutingDword(row, vin, &v) || v != 1) continue;
        if (wcsncmp(row, L"agg_", 4) == 0) {
            // An aggregate's capture is published under its clock master;
            // a host holding the aggregate leaves nothing to read.
            wchar_t master[40];
            if (!EmuAggregateResolveSource(row + 4, master, _countof(master))) continue;
            wcsncpy_s(out, cch, master, _TRUNCATE);
        } else {
            wcsncpy_s(out, cch, row, _TRUNCATE);
        }
        found = 1;
    }
    EmuSettingsClose(&root);
    return found;
}

// Does a LISTENING consumer read the Vaux's row? The same question the
// hub asks before it captures a box (HubConsumerMeshLive): the mix reaching
// somewhere, or an endpoint streaming and taking input. Only then is the
// Player's input asked for - it holds that machine's device.
static int HubVauxRowListened(const wchar_t* name) {
    wchar_t key[200];
    EmuSettingsKey h;
    int yes = 0;
    _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, name);
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return 0;
    for (unsigned idx = 0; !yes; idx++) {
        wchar_t vname[80];
        int is_dword = 0;
        DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
        if (!is_dword || data != 1) continue;
        if (HubConsumerMeshLive(vname) == 2) yes = 1;
        // A BOX (step 2b): speakers are always listening - while the box is
        // connected and no host holds it on its own entry, as the mixer's
        // hardware sinks are judged (HubMixerHasSink).
        if (wcsncmp(vname, L"hw_", 3) == 0 && HubFindDeviceByHwKey(vname) >= 0 &&
            !EmuBoxHeldByHost(vname)) yes = 1;
    }
    EmuSettingsClose(&h);
    return yes;
}

// The box this Vaux's row plays into directly (step 2b), by its hw_
// key: connected and not held by a host. A row's hardware destinations are
// exclusive (MatrixApplyClick), so there is at most one. 0 = none.
static int HubVauxDirectBox(const wchar_t* name, wchar_t* hw, size_t cch, int* dev_idx) {
    wchar_t key[200];
    EmuSettingsKey h;
    int found = 0;
    hw[0] = L'\0';
    *dev_idx = -1;
    _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, name);
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return 0;
    for (unsigned idx = 0; !found; idx++) {
        wchar_t vname[80];
        int is_dword = 0;
        DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
        // == 1: a 2 is a route the panel HOLDS for a rate clash.
        if (!is_dword || data != 1 || wcsncmp(vname, L"hw_", 3) != 0) continue;
        const int di = HubFindDeviceByHwKey(vname);
        if (di < 0 || EmuBoxHeldByHost(vname)) continue;
        wcsncpy_s(hw, cch, vname, _TRUNCATE);
        *dev_idx = di;
        found = 1;
    }
    EmuSettingsClose(&h);
    return found;
}

// The Mixer's rate as the user set it (the bus's rule: Mixer\Rate, else the
// default) - the session's rate when nothing is sent.
static int HubVauxMixerRate(void) {
    DWORD rate = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, L"Rate", &rate) &&
        HubValidRate((int)rate)) {
        return (int)rate;
    }
    return EMUSBK_HUB_DEFAULT_RATE;
}

// The hub's port for its listening Vauxes (one for all, owner): the one
// set, else 47000 - or 47001 beside a Netplay that holds 47000 (owner,
// 2026-12-07: the hub yields). Asked every pass: a Netplay started by
// hand moves the hub to 47001 within half a second, inside the Netplay's
// own 3 s retry of a taken port.
static unsigned HubVauxListenPort(void) {
    DWORD v = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_VAUX_W, EMUSBK_VAUX_LISTEN_PORT_W, &v) &&
        v > 0 && v < 65536) {
        return (unsigned)v;
    }
    return EmuNetHubDefaultPort();
}

// What Vaux `name` wants this pass. 0 = no agent: no Host, or nothing
// routed in and nobody listening. A LISTENING Vaux always has one: it is
// offered at the port whether anything is routed or not.
static int HubVauxWanted(const wchar_t* name, HubVauxCfg* out) {
    wchar_t key[200];
    DWORD v = 0;
    int is_mix = 0, src_rate = 0;
    memset(out, 0, sizeof(*out));
    wcsncpy_s(out->name, _countof(out->name), name, _TRUNCATE);
    _snwprintf_s(out->col, _countof(out->col), _TRUNCATE, EMUSBK_NET_COL_PREFIX_W L"%ls", name);
    EmuVauxSettingsKeyW(name, key, _countof(key));
    // The far side: a device of this computer needs no address; a Netplay
    // does, and without one there is nothing to connect to.
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_MODE_W, &v) &&
        (v == EMUSBK_VAUX_MODE_LOCAL || v == EMUSBK_VAUX_MODE_LISTEN)) {
        out->mode = (unsigned)v;
    }
    if (out->mode == EMUSBK_VAUX_MODE_LISTEN) {
        // The hub's port, so moving it rebuilds the agent; the rate is the
        // connecting hub's (0 here, so a source's rate never rebuilds it).
        out->port = HubVauxListenPort();
        HubVauxResolveSource(name, out->src, _countof(out->src), &is_mix);
        // Whether the row reaches a listener here: not to open anything (the
        // remote hub opens it), but for what this side reports - "playing"
        // only while something here takes it (HubVauxListenStatus).
        out->in_on = HubVauxRowListened(name);
        return 1;
    }
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_HOST_W,
                              out->host, _countof(out->host))) {
        out->host[0] = L'\0';
    }
    if (out->mode == EMUSBK_VAUX_MODE_NETWORK && !out->host[0]) return 0;
    v = 0;
    out->port = EMUNET_DEFAULT_PORT;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_PORT_W, &v) &&
        v > 0 && v < 65536) {
        out->port = (unsigned)v;
    }
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_ENDPOINT_W,
                              out->out_ep, _countof(out->out_ep))) {
        out->out_ep[0] = L'\0';
    }
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, EMUSBK_VAUX_INPUT_W,
                              out->in_ep, _countof(out->in_ep))) {
        out->in_ep[0] = L'\0';
    }
    v = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_VAUX_LATENCY_W, &v) && v <= 2000) {
        out->latency_ms = (unsigned)v;
    }

    HubVauxResolveSource(name, out->src, _countof(out->src), &is_mix);
    out->in_on = HubVauxRowListened(name);
    if (!out->src[0] && !out->in_on) return 0;

    // ONE RATE: the source's while it streams - the bus's for the mix -
    // else the Mixer's.
    if (out->src[0]) {
        if (is_mix) src_rate = g_pump ? g_pump->rate : 0;
        else if (VirtualRingLiveness(out->src) == 2) src_rate = HubQueryVirtualRate(out->src);
    }
    out->rate = HubValidRate(src_rate) ? src_rate : HubVauxMixerRate();
    return 1;
}

// What makes the session itself different. NOT `in_on` and NOT `src`: a
// listener coming or going opens or stops the input inside the running
// session (STOP), and a column fed, unfed or fed from elsewhere opens,
// stops or switches the output the same way - so neither direction ever
// interrupts the other. The RATE stays: both directions share it, so a
// source at another rate is a new session.
static int HubVauxSameConfig(const HubVauxCfg* a, const HubVauxCfg* b) {
    return wcscmp(a->name, b->name) == 0 &&
           a->mode == b->mode &&
           wcscmp(a->host, b->host) == 0 &&
           a->port == b->port &&
           wcscmp(a->out_ep, b->out_ep) == 0 &&
           wcscmp(a->in_ep, b->in_ep) == 0 &&
           a->latency_ms == b->latency_ms &&
           a->rate == b->rate;
}

// The supervisor: the column's current source, and whether it can follow
// the Player's clock, for the thread to follow. Either moving is a new
// generation: a source that gains or loses another consumer on a clock is
// opened the other way.
static void HubVauxSetSource(HubVaux* n, const wchar_t* src, int follow) {
    EmuLockEnter(&n->src_lock);
    if (_wcsicmp(n->want_src, src) != 0 || n->want_follow != follow) {
        wcsncpy_s(n->want_src, _countof(n->want_src), src, _TRUNCATE);
        n->want_follow = follow;
        InterlockedIncrement(&n->src_gen);
    }
    EmuLockLeave(&n->src_lock);
}

// ---- the agent thread ------------------------------------------------------

static int HubVauxStopping(HubVaux* n) {
    return EmuEventIsSet(&n->stop);
}

// Wait for one record of `want`, skipping others, in short slices so a
// stop is seen. 1 = got it (`*len` set), 0 = timeout, stop, error, or an
// ERROR from the Player (logged).
static int HubVauxExpect(HubVaux* n, EmuSock ctl, int want, unsigned timeout_ms, int* len) {
    unsigned waited = 0;
    while (waited < timeout_ms && !HubVauxStopping(n)) {
        int type = 0;
        int r = EmuNetCtlRecv(ctl, 100, &type, n->ctl_buf, (int)sizeof(n->ctl_buf), len);
        if (r < 0) return 0;
        if (r == 0) { waited += 100; continue; }
        if (type == want) return 1;
        if (type == EMUNET_MSG_ERROR) {
            EmuNetR rd;
            EmuNetError e;
            EmuNetRInit(&rd, n->ctl_buf, *len);
            EmuNetDecError(&rd, &e);
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: Netplay error %u: %s\n",
                           n->cfg.name, e.code, e.message);
            if (e.code == EMUNET_E_NOT_ALLOWED) n->refused = 1;
            return 0;
        }
    }
    return 0;
}

// The jumbo probe (docs/vaux-plan.md): one datagram at the jumbo size,
// don't-fragment set, answered over TCP. The audio bytes per packet to use.
static unsigned HubVauxProbe(HubVaux* n, EmuSock ctl, EmuSock udp, EmuNetU32 ip,
                            EmuNetU32 token) {
    int tries;
    memset(n->pkt, 0, sizeof(n->pkt));
    for (tries = 0; tries < 3 && !HubVauxStopping(n); tries++) {
        const EmuNetU32 id = 0x5000u + (EmuNetU32)tries;
        int len = 0;
        EmuRtpWriteHeader(n->pkt, EMUNET_PT_PROBE, 0, 0, 0, token);
        n->pkt[12] = (EmuNetU8)(id >> 24); n->pkt[13] = (EmuNetU8)(id >> 16);
        n->pkt[14] = (EmuNetU8)(id >> 8);  n->pkt[15] = (EmuNetU8)id;
        // Over the LOCAL MTU, don't-fragment fails the send at once.
        if (EmuUdpSendTo(udp, ip, (EmuNetU16)n->cfg.port, n->pkt, (int)sizeof(n->pkt)) !=
            (int)sizeof(n->pkt)) {
            return EMUNET_AUDIO_MAX_STD;
        }
        if (HubVauxExpect(n, ctl, EMUNET_MSG_PROBE_ACK, NET_PROBE_MS, &len)) {
            EmuNetR rd;
            EmuNetU32 got;
            unsigned bytes;
            EmuNetRInit(&rd, n->ctl_buf, len);
            got   = EmuNetGetU32(&rd);
            bytes = EmuNetGetU16(&rd);
            if (got == id && bytes == sizeof(n->pkt)) return EMUNET_AUDIO_MAX_JUMBO;
        }
    }
    return EMUNET_AUDIO_MAX_STD;
}

// One OPEN and its answer. 1 = open. `flags` (EMUNET_OPEN_*) are asked
// for; `*honoured` (may be NULL) gets the ones the Player says it does.
// An input's OPEN_ACK, read by whoever was reading the control socket.
static void HubVauxInAck(HubVaux* n, const EmuNetOpenAck* a) {
    if (n->in_ack_skip > 0) { n->in_ack_skip--; return; }
    n->in_ack = *a;
    n->in_ack_ready = 1;
}

static int HubVauxOpenSend(HubVaux* n, EmuSock ctl, unsigned dir, const char* id, unsigned fpp,
                           unsigned flags) {
    EmuNetU8 out[512];
    EmuNetW w;
    EmuNetOpen op;
    memset(&op, 0, sizeof(op));
    op.flags = flags;
    EmuNetStrCopy(op.id, (int)sizeof(op.id), id);
    op.rate              = (EmuNetU32)n->cfg.rate;
    op.channels          = 2;
    op.bytes_per_sample  = 3;
    op.frames_per_packet = fpp;
    op.latency_ms        = dir == EMUNET_DIR_OUT ? n->cfg.latency_ms : 0;
    op.direction         = dir;
    EmuNetWInit(&w, out, (int)sizeof(out));
    EmuNetEncOpen(&w, &op);
    return EmuNetCtlSend(ctl, EMUNET_MSG_OPEN, &w) == 0;
}

// The Player's answer to an OPEN: 1 = open.
static int HubVauxOpenAcked(HubVaux* n, unsigned dir, const EmuNetOpenAck* oa, unsigned fpp,
                            unsigned flags, unsigned* honoured) {
    (void)n; (void)dir; (void)fpp;          // in the debug build's lines only
    if (oa->result != EMUNET_OK) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: %s refused (%u): %s\n", n->cfg.name,
                       dir == EMUNET_DIR_IN ? "input" : "output", oa->result, oa->message);
        return 0;
    }
    if (honoured) *honoured = oa->flags & flags;
    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: %s open, %d Hz, %u frames/packet, "
                   "device %lu Hz %s, latency %lu frames%s\n", n->cfg.name,
                   dir == EMUNET_DIR_IN ? "input" : "output", n->cfg.rate, fpp,
                   (unsigned long)oa->device_rate,
                   oa->mode == EMUNET_MODE_EXCLUSIVE ? "exclusive" : "shared",
                   (unsigned long)oa->latency_frames,
                   (oa->flags & flags & EMUNET_OPEN_PACED) ? ", paced" : "");
    return 1;
}

// The OUTPUT's open, waited for (at a session's start, or routed in while
// it runs). The input's is not: see `in_ack`. One of its acks met here is
// set aside, and the wait goes on.
static int HubVauxOpen(HubVaux* n, EmuSock ctl, unsigned dir, const char* id, unsigned fpp,
                      unsigned flags, unsigned* honoured) {
    EmuNetOpenAck oa;
    EmuNetR rd;
    int len = 0, tries;
    if (honoured) *honoured = 0;
    if (!HubVauxOpenSend(n, ctl, dir, id, fpp, flags)) return 0;
    for (tries = 0; tries < 3; tries++) {
        if (!HubVauxExpect(n, ctl, EMUNET_MSG_OPEN_ACK, NET_REPLY_MS, &len)) return 0;
        memset(&oa, 0, sizeof(oa));
        EmuNetRInit(&rd, n->ctl_buf, len);
        EmuNetDecOpenAck(&rd, &oa);
        if (oa.direction == dir) return HubVauxOpenAcked(n, dir, &oa, fpp, flags, honoured);
        if (oa.direction == EMUNET_DIR_IN) HubVauxInAck(n, &oa);
    }
    return 0;
}

// ---- PACED output (the redesign's step 3) ----------------------------------
//
// The Player's device is the clock. The agent takes from its source on a
// schedule steered by the backlog the Player reports - the hub's servo law
// (hub/emusbk_servo.h) on that backlog, latched as a destination's target is
// - and publishes its read cursor in the source's PACE block, as a Vasio on a
// box publishes it (VirtualEndpointDriver::PacePublish), so the source - a
// Vasio routed to no box - holds its ring at the agent's cushion on the
// remote crystal. The Player plays the frames as they come: nothing in the
// path resamples.
#define NET_PACE_STATUS_MS   250   // STATUS while paced: the loop's input
#define NET_PACE_LATCH_MS   2000   // the Player playing this long before its backlog is the target

// Can this source follow the Player's clock? A Vasio can: its timer follows
// a pace block (EmuVirtualPace). The mix, a box's capture, a bridge (its
// driver's clock) and another Vaux (its own timer) cannot. Nor can a
// Vasio with another consumer on a clock: one routed to a box or an
// aggregate runs on that box's crystal, and one routed into another
// virtual's input may be claimed by it - the first live claim paces, and
// the other consumer would drift. The Mixer reads with its own converter
// and claims nothing, so a Mixer tick does not count.
static int HubVauxSourceFollows(const wchar_t* np, const wchar_t* src) {
    wchar_t me[100], key[200];
    EmuSettingsKey h;
    int kind_ok = 0, ok = 1;
    for (int i = 0; src && src[0] && i < kEmuVirtualSlotCount; i++) {
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;
        if (_wcsicmp(name, src) != 0) continue;
        kind_ok = ReadVirtualSlotKind(i) == EMU_SLOT_VIRTUAL;
        break;
    }
    if (!kind_ok) return 0;
    _snwprintf_s(me, _countof(me), _TRUNCATE, L"vin_%ls", np);
    _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, src);
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return 1;   // no row: nothing else
    for (unsigned idx = 0; ok; idx++) {
        wchar_t vname[80];
        int is_dword = 0;
        DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
        if (!is_dword || data != 1) continue;
        if (_wcsicmp(vname, me) == 0) continue;
        if (wcsncmp(vname, L"hw_", 3) == 0 || wcsncmp(vname, L"agg_", 4) == 0 ||
            wcsncmp(vname, L"vin_", 4) == 0) {
            ok = 0;
        }
    }
    EmuSettingsClose(&h);
    return ok;
}

// The source's pace block, held by the session while paced, and its take
// signal.
typedef struct {
    EmuShm          map;
    EmuVirtualPace* p;
    EmuEvent        take;
    LONG            cookie;
} HubVauxPace;

static void HubVauxPaceOpen(HubVauxPace* pc, const wchar_t* src) {
    char name[80];
    memset(pc, 0, sizeof(*pc));
    EmuVirtualPaceMapNameA(src, name, sizeof(name));
    if (!EmuShmCreate(&pc->map, name, sizeof(EmuVirtualPace), NULL)) return;
    pc->p = (EmuVirtualPace*)EmuShmMap(&pc->map, sizeof(EmuVirtualPace), 1);
    if (!pc->p) { EmuShmClose(&pc->map); return; }
    InterlockedExchange(&pc->p->struct_size, (LONG)sizeof(EmuVirtualPace));
    // THE TAKE SIGNAL (auto-reset), as a Vasio consumer makes it. Not
    // optional: a source that once had a lockstep consumer keeps the event
    // open, and renders on it whenever the consumer's block is at least its
    // own - a consumer that never signals would leave it timing out on
    // every block.
    EmuVirtualPaceEventNameA(src, name, sizeof(name));
    EmuEventCreateNamed(&pc->take, 0, name);
    // Ours among this process's consumers: the hub has one per Vaux.
    pc->cookie = (LONG)((uintptr_t)pc >> 4) | 1;
}

// Every pass: the claim (a live one is left alone, a stale one taken over),
// the cursor and its time as a pair inside the seqlock - only when a take
// moved it, or the source would read a pass with nothing due as a take just
// made - then the level to hold, our block, what we need before the next
// take, and the beat.
static void HubVauxPacePublish(HubVauxPace* pc, unsigned long rpos, int took, LONG target,
                              LONG block, LONG need) {
    EmuVirtualPace* p = pc->p;
    if (!p) return;
    const LONG me  = (LONG)EmuProcessId();
    const LONG now = (LONG)EmuTickMs();
    if (!(p->consumer_pid == me && p->consumer_cookie == pc->cookie)) {
        const LONG holder = p->consumer_pid;
        if (holder != 0 && (LONG)(now - p->beat_ms) <= (LONG)EMU_VPACE_STALE_MS) return;
        if (InterlockedCompareExchange(&p->consumer_pid, me, holder) != holder) return;
        InterlockedExchange(&p->consumer_cookie, pc->cookie);
        if (p->seq & 1) InterlockedIncrement(&p->seq);
        took = 1;                         // a new claim starts with the pair
    }
    if (took) {
        LARGE_INTEGER q, f;
        QueryPerformanceCounter(&q);
        QueryPerformanceFrequency(&f);
        const LONG t_us = (LONG)(ULONGLONG)((double)q.QuadPart * 1e6 / (double)f.QuadPart);
        InterlockedIncrement(&p->seq);                    // odd: writing
        InterlockedExchange(&p->rpos, (LONG)rpos);
        InterlockedExchange(&p->rtime_us, t_us);
        InterlockedIncrement(&p->seq);                    // even: done
    }
    InterlockedExchange(&p->target, target);
    InterlockedExchange(&p->cblock, block);
    InterlockedExchange(&p->need, need);
    InterlockedExchange(&p->clocked, 1);
    InterlockedExchange(&p->beat_ms, now);
    // The take, signalled - last, once everything above is in place: a
    // source in lockstep renders now.
    if (took) EmuEventSet(&pc->take);
}

// Open the output for `src`: PACED when the source can follow and the Player
// says it plays paced. Paced, the take runs on the Player's clock whatever
// happens to the pace block below - that only lets the source follow. 1 =
// open; *paced says how.
static void HubVauxPaceClose(HubVauxPace* pc);
static int HubVauxLocalOutOpen(HubVaux* n, HubVauxLocal* lo, unsigned fpp, int paced);
static int HubVauxOpenOut(HubVaux* n, EmuSock ctl, HubVauxLocal* lo, unsigned fpp,
                         const wchar_t* src, int want, int* paced, HubVauxPace* pace) {
    unsigned hon = 0;
    *paced = 0;
    if (lo->on) {
        // A device here: paced whenever the source can follow - nothing to
        // ask, the receiver it plays from is ours.
        if (!HubVauxLocalOutOpen(n, lo, fpp, want)) return 0;
        hon = want ? EMUNET_OPEN_PACED : 0;
    } else if (!HubVauxOpen(n, ctl, EMUNET_DIR_OUT, n->out_a, fpp,
                           want ? EMUNET_OPEN_PACED : 0, &hon)) {
        return 0;
    }
    if (want && (hon & EMUNET_OPEN_PACED)) {
        *paced = 1;
        HubVauxPaceOpen(pace, src);
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: paced - %ls follows the far side's clock\n",
                       n->cfg.name, src);
    }
    InterlockedExchange(&n->paced_on, *paced);
    InterlockedExchange(&n->paced_target, 0);
    InterlockedExchange(&n->paced_ppm, 0);
    InterlockedExchange(&n->paced_sat, 0);
    InterlockedExchange(&n->src_starves, 0);
    return 1;
}

static void HubVauxPaceClose(HubVauxPace* pc) {
    EmuVirtualPace* p = pc->p;
    if (p && p->consumer_pid == (LONG)EmuProcessId() && p->consumer_cookie == pc->cookie) {
        // The source goes back to its own timer.
        InterlockedExchange(&p->clocked, 0);
        InterlockedExchange(&p->consumer_cookie, 0);
        InterlockedExchange(&p->consumer_pid, 0);
    }
    EmuEventClose(&pc->take);
    EmuShmClose(&pc->map);                  // unmaps the view too
    pc->p = NULL;
}

// Read the Player's replies without waiting. 0 = the session is gone, or
// a device of it failed (a new session opens it again).
static int HubVauxPollControl(HubVaux* n, EmuSock ctl) {
    for (;;) {
        int type = 0, len = 0;
        int r = EmuNetCtlRecv(ctl, 0, &type, n->ctl_buf, (int)sizeof(n->ctl_buf), &len);
        if (r < 0) return 0;
        if (r == 0) return 1;
        if (type == EMUNET_MSG_STATUS) {
            EmuNetR rd;
            EmuNetStatus st;
            EmuNetRInit(&rd, n->ctl_buf, len);
            EmuNetDecStatus(&rd, &st);
            InterlockedExchange(&n->remote_state, (LONG)st.state);
            InterlockedExchange(&n->remote_lost, (LONG)st.lost);
            InterlockedExchange(&n->remote_underruns, (LONG)st.underruns);
            InterlockedExchange(&n->remote_ppm, (LONG)st.servo_ppm);
            InterlockedExchange(&n->remote_backlog, (LONG)st.backlog_frames);
            InterlockedExchange(&n->in_remote_glitches, (LONG)st.in_glitches);
            InterlockedIncrement(&n->status_seq);
        } else if (type == EMUNET_MSG_OPEN_ACK) {
            EmuNetR rd;
            EmuNetOpenAck oa;
            memset(&oa, 0, sizeof(oa));
            EmuNetRInit(&rd, n->ctl_buf, len);
            EmuNetDecOpenAck(&rd, &oa);
            if (oa.direction == EMUNET_DIR_IN) HubVauxInAck(n, &oa);
        } else if (type == EMUNET_MSG_ERROR) {
            EmuNetR rd;
            EmuNetError e;
            EmuNetRInit(&rd, n->ctl_buf, len);
            EmuNetDecError(&rd, &e);
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: Netplay error %u: %s\n",
                           n->cfg.name, e.code, e.message);
            if (e.code == EMUNET_E_DEVICE) return 0;
            // Taken off the Netplay's allowed list mid-session: it closes
            // the session; the status says why, not "not answering".
            if (e.code == EMUNET_E_NOT_ALLOWED) {
                n->refused = 1;
                return 0;
            }
        }
    }
}

// The frames the output may let out by now, as an absolute ring position:
// the head, less what of its last period the producer has not yet "made"
// in time (see the file header). The head itself when the stamp is
// unknown.
static unsigned long HubVauxReleasedEnd(const EmuVirtualSharedState* v, int rate) {
    LONGLONG stamp = 0;
    unsigned long per = 0;
    const unsigned long w = EmuRingReadHead(v, &stamp, &per);
    LARGE_INTEGER now, freq;
    unsigned long phase;
    if (!stamp || !per) return w;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    phase = EmuRingPhaseFrames(now.QuadPart, freq.QuadPart, stamp, per, rate);
    return phase >= per ? w : w - (per - phase);
}

// ---- the LOCAL far side's devices (see the top of the file) ----------------

static void HubVauxLocalSink(void* user, const EmuNetI32* stereo, unsigned frames) {
    HubVauxLocalIn* li = (HubVauxLocalIn*)user;
    if (!InterlockedCompareExchange(&li->ready, 0, 0)) return;   // the first block: not yet
    EmuNetRecvWrite(li->recv, stereo, frames, 0, EmuNetNowNs());
    InterlockedIncrement(&li->blocks);
}

// A receiver's cushion: the Vaux's latency, or the default, and never under
// two of the chunks it is written in.
static unsigned HubVauxCushion(const HubVauxCfg* c, unsigned unit) {
    const unsigned lat = c->latency_ms ? c->latency_ms : NET_DEFAULT_LATENCY_MS;
    const unsigned cu  = (unsigned)((unsigned long long)c->rate * lat / 1000u);
    return cu < unit * 2u ? unit * 2u : cu;
}

// The output device, playing from a receiver this agent writes `fpp` frames
// at a time. Paced: the frames as they come, the take loop following the
// device's clock; else the receiver's own servo and converter absorb the
// two clocks, as a Netplay's do.
static int HubVauxLocalOutOpen(HubVaux* n, HubVauxLocal* lo, unsigned fpp, int paced) {
    char err[EMUNET_NAME_MAX];
    NpOpened op;
    HubDevOut* o;
    EmuNetRecv* r = EmuNetRecvOpen((EmuNetU32)n->cfg.rate, fpp, HubVauxCushion(&n->cfg, fpp));
    if (!r) return 0;
    EmuNetRecvSetPaced(r, paced);
    memset(&op, 0, sizeof(op));
    err[0] = '\0';
    o = HubDevOutOpen(n->out_a, (EmuNetU32)n->cfg.rate, 3, r, &op, err, (int)sizeof(err));
    if (!o) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output device refused: %s\n", n->cfg.name, err);
        EmuNetRecvClose(r);
        return 0;
    }
    lo->out      = o;
    lo->out_recv = r;
    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output device open, %d Hz, device %lu Hz %s, "
                   "buffer %lu frames%s\n", n->cfg.name, n->cfg.rate,
                   (unsigned long)op.device_rate,
                   op.mode == EMUNET_MODE_EXCLUSIVE ? "exclusive"
                 : op.mode == EMUNET_MODE_DRIVER    ? "ASIO" : "shared",
                   (unsigned long)op.device_frames, paced ? ", paced" : "");
    return 1;
}

static void HubVauxLocalOutClose(HubVauxLocal* lo) {
    if (!lo->out && !lo->out_recv) return;
    // A render thread that will not stop still reads the receiver: both left.
    if (HubDevOutClose(lo->out)) EmuNetRecvClose(lo->out_recv);
    lo->out      = NULL;
    lo->out_recv = NULL;
}

// The input device, delivering into a paced receiver the input's schedule
// reads (*recv) exactly as it reads the network's.
static int HubVauxLocalInOpen(HubVaux* n, HubVauxLocal* lo, unsigned block, EmuNetRecv** recv) {
    char err[EMUNET_NAME_MAX];
    NpOpened op;
    HubDevIn* in;
    EmuNetRecv* r;
    unsigned unit;
    HubVauxLocalIn* li = (HubVauxLocalIn*)calloc(1, sizeof(*li));
    if (!li) return 0;
    memset(&op, 0, sizeof(op));
    err[0] = '\0';
    in = HubDevInOpen(n->in_a, (EmuNetU32)n->cfg.rate, 3, HubVauxLocalSink, li, &op,
                      err, (int)sizeof(err));
    if (!in) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: input device refused: %s\n", n->cfg.name, err);
        free(li);
        return 0;
    }
    // It delivers a device period at a time: the whole buffer in exclusive
    // mode (one buffer, one period) and from an ASIO driver (one
    // bufferSwitch), half of it shared (the buffer is asked for as two
    // periods).
    unit = op.mode == EMUNET_MODE_SHARED ? (unsigned)op.device_frames / 2u
                                         : (unsigned)op.device_frames;
    if (unit < block) unit = block;
    r = EmuNetRecvOpen((EmuNetU32)n->cfg.rate, unit, HubVauxCushion(&n->cfg, unit));
    if (!r) {
        if (HubDevInClose(in)) free(li);
        return 0;
    }
    EmuNetRecvSetPaced(r, 1);
    li->recv = r;
    InterlockedExchange(&li->ready, 1);     // a full barrier: `recv` is seen first
    lo->in     = in;
    lo->in_ctx = li;
    *recv      = r;
    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: input device open, %d Hz %s, %u frames a period\n",
                   n->cfg.name, n->cfg.rate,
                   op.mode == EMUNET_MODE_EXCLUSIVE ? "exclusive"
                 : op.mode == EMUNET_MODE_DRIVER    ? "ASIO" : "shared", unit);
    return 1;
}

static void HubVauxLocalInClose(HubVauxLocal* lo) {
    if (!lo->in) return;
    // A capture thread that will not stop still writes the receiver: both left.
    if (HubDevInClose(lo->in)) {
        EmuNetRecvClose(lo->in_ctx->recv);
        free(lo->in_ctx);
    }
    lo->in     = NULL;
    lo->in_ctx = NULL;
}

// The STATUS a Netplay would send, read from the devices here: the paced
// loop's servo input and the status's figures, as HubVauxPollControl publishes
// them. 0 = a device failed (the session ends; the next one opens it again).
static int HubVauxLocalPoll(HubVaux* n, HubVauxLocal* lo) {
    if (lo->out_recv) {
        EmuNetRecvStats rs;
        if (HubDevOutFailed(lo->out)) {
            n->reset = HubDevOutReset(lo->out);
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output device %s\n", n->cfg.name,
                           n->reset ? "asked to be reset" : "failed");
            return 0;
        }
        EmuNetRecvGetStats(lo->out_recv, &rs);
        InterlockedExchange(&n->remote_state, (LONG)rs.state);
        InterlockedExchange(&n->remote_lost, (LONG)rs.overruns);
        InterlockedExchange(&n->remote_underruns, (LONG)rs.underruns);
        InterlockedExchange(&n->remote_ppm, (LONG)rs.servo_ppm);
        InterlockedExchange(&n->remote_backlog, (LONG)rs.backlog_frames);
    }
    if (lo->in) {
        if (HubDevInFailed(lo->in)) {
            n->reset = HubDevInReset(lo->in);
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: input device %s\n", n->cfg.name,
                           n->reset ? "asked to be reset" : "failed");
            return 0;
        }
        InterlockedExchange(&n->in_remote_glitches, (LONG)HubDevInGlitches(lo->in));
        InterlockedExchange(&n->in_packets, lo->in_ctx->blocks);
    }
    InterlockedIncrement(&n->status_seq);
    return 1;
}

// End one direction, the session kept.
static void HubVauxSendStop(EmuSock ctl, unsigned dir) {
    EmuNetU8 out[8];
    EmuNetW w;
    if (ctl == EMUNET_BAD_SOCK) return;     // a listening Vaux: the remote asks, never told
    EmuNetWInit(&w, out, (int)sizeof(out));
    EmuNetPutU8(&w, dir);
    EmuNetCtlSend(ctl, EMUNET_MSG_STOP, &w);
}

static void HubVauxSendHere(EmuSock udp, EmuNetU32 ip, EmuNetU16 port, EmuNetU32 token) {
    EmuNetU8 here[EMUNET_RTP_HDR_BYTES];
    EmuRtpWriteHeader(here, EMUNET_PT_HERE, 0, 0, 0, token);
    EmuUdpSendTo(udp, ip, port, here, (int)sizeof(here));
}

// The Player's input, every datagram waiting: into the receiver.
static void HubVauxDrainInput(HubVaux* n, EmuSock udp, EmuNetU32 ip, EmuNetU32 token,
                             EmuNetRecv* recv, EmuRtpSeq* seq) {
    for (;;) {
        EmuNetU32 from = 0;
        EmuNetU16 port = 0;
        EmuRtpPacket p;
        EmuNetU32 fill = 0;
        int bytes, frames;
        const int got = EmuUdpRecvFrom(udp, n->rx, (int)sizeof(n->rx), 0, &from, &port);
        if (got <= 0) return;
        // Only the session's Player, with the session's token.
        if (from != ip || EmuRtpParse(n->rx, got, &p) != 0 || p.ssrc != token) continue;
        if (p.pt == EMUNET_PT_L24) bytes = 3;
        else if (p.pt == EMUNET_PT_L16) bytes = 2;
        else continue;
        if (p.payload_bytes <= 0 || p.payload_bytes % (2 * bytes) != 0 ||
            p.payload_bytes / bytes > (int)(sizeof(n->in_pcm) / sizeof(n->in_pcm[0]))) {
            continue;
        }
        frames = p.payload_bytes / (2 * bytes);
        if (EmuRtpSeqCheck(seq, p.seq, p.ts, frames, &fill) < 0) continue;
        EmuRtpUnpack(p.payload, frames * 2, bytes, n->in_pcm);
        EmuNetRecvWrite(recv, n->in_pcm, (unsigned)frames, fill, EmuNetNowNs());
        InterlockedExchange(&n->in_packets, (LONG)seq->received);
        InterlockedExchange(&n->in_lost, (LONG)seq->lost);
        InterlockedExchange(&n->in_late, (LONG)seq->late);
    }
}

static LONG HubVauxSat32(double v) {
    if (v >= 2147483647.0)  return 2147483647;
    if (v <= -2147483648.0) return -2147483647 - 1;
    return (LONG)(v >= 0.0 ? v + 0.5 : v - 0.5);
}

// The output stopped inside the session (its column emptied, or the way it
// is paced has to change - the stream loop opens it again): the Player told,
// the source's pace block let go, the Vaux no longer a sink taking input.
static void HubVauxOutStop(HubVaux* n, EmuSock ctl, HubVauxLocal* lo, EmuVirtualSharedState* own,
                          int* out_on, int* paced, HubVauxPace* pace) {
    if (lo->on) HubVauxLocalOutClose(lo);
    else        HubVauxSendStop(ctl, EMUNET_DIR_OUT);
    HubVauxPaceClose(pace);
    *out_on = 0;
    *paced  = 0;
    InterlockedExchange(&n->out_open, 0);
    InterlockedExchange(&n->paced_on, 0);
    InterlockedExchange(&n->remote_state, 0);
    if (own) InterlockedExchange(&own->host_inputs, 0);
}

// ---- a LISTENING Vaux's session (item 8; see the top of the file) ------------

// What the remote hub has asked for: the session thread's alone.
typedef struct {
    int       on;
    int       out_req;            // it opened its input: the Vaux's column goes to it
    int       in_req;             // it opened its output: it plays into the Vaux's row
    int       in_reopen;          // ...a second OPEN of that: the stream starts again
    unsigned  in_bytes;           // ...its sample size
    unsigned  in_fpp;             // ...the most frames in a packet
    unsigned  in_latency_ms;      // ...the cushion it asked for, 0 = the default
    unsigned  in_cushion;         // ...what it got, in frames (its OPEN_ACK and STATUS)
    unsigned long long heard;     // the remote's latest record
    unsigned long long checked;   // the allowed list's last look
    unsigned long long counted;   // the input's counts last read
} HubVauxListenSess;

// The most frames in a packet a session takes: what one packet's buffers hold.
#define NET_LISTEN_MAX_FPP  ((unsigned)(EMUNET_AUDIO_MAX_JUMBO / 6))

static void HubVauxListenAck(HubListenConn* lc, unsigned dir, unsigned result, const char* msg,
                             int rate, unsigned latency_frames) {
    EmuNetU8 buf[512];
    EmuNetW w;
    EmuNetOpenAck a;
    memset(&a, 0, sizeof(a));
    a.result         = result;
    EmuNetStrCopy(a.message, (int)sizeof(a.message), msg ? msg : "");
    a.device_rate    = (EmuNetU32)rate;
    a.latency_frames = latency_frames;
    a.direction      = dir;
    a.mode           = EMUNET_MODE_SHARED;
    a.device_format  = EMUNET_FMT_S24;
    a.flags          = 0;                    // never paced: the remote sends as its source makes it
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    EmuNetEncOpenAck(&w, &a);
    HubListenCtlSend(lc, EMUNET_MSG_OPEN_ACK, &w);
}

// An OPEN from the remote hub: checked, and noted for the stream loop. Its
// output (into the Vaux's row) is answered when the loop has opened the
// receiver; its input (the Vaux's column) at once - what is sent is the
// loop's to decide, as the column is routed.
static void HubVauxListenOpenReq(HubVaux* n, HubVauxListenSess* ls, HubListenConn* lc,
                                 const EmuNetOpen* m, int rate, unsigned fpp) {
    const unsigned dir = m->direction ? m->direction : EMUNET_DIR_OUT;
    const char* why = NULL;
    unsigned code = EMUNET_E_FORMAT;
    char msg[EMUNET_NAME_MAX];
    if (m->id[0] && strcmp(m->id, n->listen.name) != 0) {
        code = EMUNET_E_NO_ENDPOINT;
        snprintf(msg, sizeof(msg), "this session is with %s: one Vaux a session", n->listen.name);
        why = msg;
    } else if (dir != EMUNET_DIR_OUT && (dir != EMUNET_DIR_IN || lc->version < 2)) {
        code = EMUNET_E_PROTOCOL;
        why  = "no such direction";
    } else if (m->channels != 2 || m->latency_ms > 2000 ||
               !(m->bytes_per_sample == 3 || (dir == EMUNET_DIR_OUT && m->bytes_per_sample == 2))) {
        why = "stereo, L24 (L16 too into the Vaux), latency up to 2000 ms";
    } else if ((int)m->rate != rate) {
        snprintf(msg, sizeof(msg), "this session runs at %d Hz", rate);
        why = msg;
    } else if (m->frames_per_packet == 0 || m->frames_per_packet > NET_LISTEN_MAX_FPP ||
               (dir == EMUNET_DIR_IN && m->frames_per_packet != fpp)) {
        snprintf(msg, sizeof(msg), "%u frames a packet, as the session's first stream", fpp);
        why = msg;
    }
    if (why) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: open refused: %s\n", n->cfg.name, why);
        HubVauxListenAck(lc, dir, code, why, rate, 0);
        return;
    }
    if (dir == EMUNET_DIR_IN) {
        ls->out_req = 1;
        HubVauxListenAck(lc, dir, EMUNET_OK, "", rate, fpp);
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: the remote hub takes the column, %d Hz, "
                       "%u frames/packet\n", n->cfg.name, rate, fpp);
        return;
    }
    if (ls->in_req) ls->in_reopen = 1;      // a second OPEN replaces the stream
    ls->in_req        = 1;
    ls->in_bytes      = m->bytes_per_sample;
    ls->in_fpp        = m->frames_per_packet;
    ls->in_latency_ms = m->latency_ms;
}

// The receiver the remote's output plays into, handed to the listener's
// network thread, and the OPEN answered. 1 = open.
static int HubVauxListenInOpen(HubVaux* n, HubVauxListenSess* ls, HubListenConn* lc, int rate,
                               EmuNetRecv** recv) {
    const unsigned lat = ls->in_latency_ms ? ls->in_latency_ms : NET_DEFAULT_LATENCY_MS;
    unsigned cushion = (unsigned)((unsigned long long)rate * lat / 1000u);
    EmuNetRecv* r;
    (void)n;                                // its name, in the debug build's line
    if (cushion < ls->in_fpp * 2u) cushion = ls->in_fpp * 2u;
    ls->in_reopen = 0;
    r = EmuNetRecvOpen((EmuNetU32)rate, ls->in_fpp, cushion);
    if (!r) {
        ls->in_req = 0;
        HubVauxListenAck(lc, EMUNET_DIR_OUT, EMUNET_E_DEVICE, "out of memory", rate, 0);
        return 0;
    }
    // As they came: the input's schedule follows the remote's clock.
    EmuNetRecvSetPaced(r, 1);
    HubListenSetRecv(lc, r, ls->in_bytes, ls->in_fpp);
    ls->in_cushion = cushion;
    HubVauxListenAck(lc, EMUNET_DIR_OUT, EMUNET_OK, "", rate, cushion);
    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: the remote hub plays into the row, %d Hz, L%u, "
                   "%u frames/packet, cushion %u frames\n", n->cfg.name, rate, ls->in_bytes * 8u,
                   ls->in_fpp, cushion);
    *recv = r;
    return 1;
}

// The STATUS a Netplay would send: the row's receiver as its OUT stream,
// the column as its IN.
static void HubVauxListenStatus(HubVaux* n, const HubVauxListenSess* ls, HubListenConn* lc,
                                EmuNetRecv* recv, int out_on, unsigned fpp) {
    EmuNetStatus st;
    EmuNetU8 buf[128];
    EmuNetW w;
    memset(&st, 0, sizeof(st));
    if (recv) {
        EmuNetRecvStats rs;
        EmuNetRecvGetStats(recv, &rs);
        st.state          = rs.state;
        // A Netplay's "playing" means its device plays it; ours, that the
        // row it lands in reaches a listener here (owner, 2026-12-07: the
        // remote's Router is green only when audio flows somewhere). The
        // remote's output is not paced by us, so its servo never reads this.
        if (st.state == EMUNET_ST_PLAYING && !n->want_in) st.state = EMUNET_ST_UNHEARD;
        st.underruns      = rs.underruns;
        st.overruns       = rs.overruns;
        st.backlog_frames = rs.backlog_frames;
        st.servo_ppm      = rs.servo_ppm;
        st.latency_frames = ls->in_cushion;
        HubListenSeqGet(lc, &st.packets, &st.lost, &st.late);
    }
    if (out_on) {
        EmuNetU32 ip;
        EmuNetU16 port;
        st.in_state   = HubListenGetHere(lc, &ip, &port) ? EMUNET_ST_PLAYING : EMUNET_ST_BUFFERING;
        st.in_packets = (EmuNetU32)n->packets;
        st.in_frames  = st.in_packets * fpp;
    }
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    EmuNetEncStatus(&w, &st);
    HubListenCtlSend(lc, EMUNET_MSG_STATUS, &w);
}

// The remote hub's records, without waiting; then its keep-alive, the
// allowed list and the input's counts. 0 = the session is over: it closed
// or went silent, or its address left the allowed list.
static int HubVauxListenPoll(HubVaux* n, HubVauxListenSess* ls, HubListenConn* lc, int rate,
                             unsigned fpp, EmuNetRecv* recv, int out_on) {
    const unsigned long long now = EmuTickMs();
    for (;;) {
        int type = 0, len = 0;
        EmuNetR rd;
        const int r = EmuNetCtlRecv(lc->ctl, 0, &type, n->ctl_buf, (int)sizeof(n->ctl_buf), &len);
        if (r < 0) {
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: the remote hub went away\n", n->cfg.name);
            return 0;
        }
        if (r == 0) break;
        ls->heard = now;
        EmuNetRInit(&rd, n->ctl_buf, len);
        if (type == EMUNET_MSG_OPEN) {
            EmuNetOpen m;
            EmuNetDecOpen(&rd, &m);
            HubVauxListenOpenReq(n, ls, lc, &m, rate, fpp);
        } else if (type == EMUNET_MSG_STOP) {
            const unsigned dir = EmuNetGetU8(&rd);
            if (dir == EMUNET_DIR_OUT)     ls->in_req  = 0;
            else if (dir == EMUNET_DIR_IN) ls->out_req = 0;
        } else if (type == EMUNET_MSG_STATUS_REQ) {
            HubVauxListenStatus(n, ls, lc, recv, out_on, fpp);
        } else if (type == EMUNET_MSG_LIST_REQ) {
            // The record is read: its buffer holds the answer.
            EmuNetW w;
            EmuNetWInit(&w, n->ctl_buf, (int)sizeof(n->ctl_buf));
            HubListenEncodeList(&w, lc->version);
            HubListenCtlSend(lc, EMUNET_MSG_LIST, &w);
        } else if (type == EMUNET_MSG_CLOSE) {
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: closed by the remote hub\n", n->cfg.name);
            return 0;
        }
        // HELLO again, and a newer peer's messages: skipped.
    }
    if (now - ls->heard > EMUNET_SESSION_TIMEOUT_MS) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: the remote hub went silent\n", n->cfg.name);
        return 0;
    }
    if (now - ls->checked >= 1000) {
        ls->checked = now;
        if (!HubListenAllowed(lc->ip)) {
            HubListenSendError(lc, EMUNET_E_NOT_ALLOWED,
                               "this computer was taken off the hub's allowed list");
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: ended - taken off the allowed list\n",
                           n->cfg.name);
            return 0;
        }
    }
    if (now - ls->counted >= NET_PACE_STATUS_MS) {
        EmuNetU32 got = 0, lost = 0, late = 0, hip;
        EmuNetU16 hport;
        ls->counted = now;
        HubListenSeqGet(lc, &got, &lost, &late);
        InterlockedExchange(&n->in_packets, (LONG)got);
        InterlockedExchange(&n->in_lost, (LONG)lost);
        InterlockedExchange(&n->in_late, (LONG)late);
        // The column: playing once the remote has said where it goes.
        InterlockedExchange(&n->remote_state,
                            !out_on ? 0
                            : HubListenGetHere(lc, &hip, &hport) ? EMUNET_ST_PLAYING
                                                                 : EMUNET_ST_BUFFERING);
    }
    return 1;
}

// One session: connect, hello, probe, open what is routed, then run both
// directions until the stop, a failure, or the Player going away. A
// LISTENING Vaux's (`lc`, the connection the listener handed over): the
// remote hub's requests instead, on the same paths.
// 1 = stopped on request.
static int HubVauxSession(HubVaux* n, EmuPreciseTimer* timer, HubListenConn* lc) {
    // The session's own copy: a listening Vaux runs at the connecting hub's
    // rate (its first OPEN), never the supervisor's.
    HubVauxCfg cs = n->cfg;
    if (lc) cs.rate = (int)lc->first.rate;
    const HubVauxCfg* c = &cs;
    EmuSock ctl = EMUNET_BAD_SOCK, udp = EMUNET_BAD_SOCK;
    EmuShm src_map, own_map;
    EmuVirtualSharedState* src = NULL;      // what the output sends
    EmuVirtualSharedState* own = NULL;      // the Vaux's ring: the input
    EmuEvent open_evt;
    EmuNetRecv* recv = NULL;
    EmuRtpSeq seq_in;
    EmuNetU32 ip = 0, token = 0;
    unsigned version = 1, audio_max, fpp = 0;
    int len = 0, ok = 0, fails = 0;
    // The OUTPUT's source as this session follows it (n->want_src, copied
    // when n->src_gen moves); "" = nothing routed in. The loop opens, stops
    // and switches the output to match - `out_on` = open on the Player.
    wchar_t cur_src[80];
    int     cur_follow;                     // ...and whether it can follow (n->want_follow)
    LONG    seen_gen;
    int out_on = 0;
    int paced  = 0;                         // the output runs on the Player's clock
    HubVauxPace pace;                        // ...and its source's pace block
    int in_on = 0;                          // the input is open (the loop opens it)
    const unsigned block = c->rate >= 1000 ? (unsigned)(c->rate / 1000) : 1u;
    const unsigned in_lat = c->latency_ms ? c->latency_ms : NET_DEFAULT_LATENCY_MS;
    HubVauxLocal lo;                         // a device of this computer as the far side
    HubVauxListenSess ls;                    // ...or a hub that connected to this one
    memset(&src_map, 0, sizeof(src_map));
    memset(&own_map, 0, sizeof(own_map));
    memset(&open_evt, 0, sizeof(open_evt));
    memset(&pace, 0, sizeof(pace));
    memset(&lo, 0, sizeof(lo));
    memset(&ls, 0, sizeof(ls));
    lo.on = c->mode == EMUSBK_VAUX_MODE_LOCAL;
    ls.on = lc != NULL;
    EmuRtpSeqReset(&seq_in);
    EmuLockEnter(&n->src_lock);
    wcsncpy_s(cur_src, _countof(cur_src), n->want_src, _TRUNCATE);
    cur_follow = n->want_follow;
    seen_gen = n->src_gen;
    EmuLockLeave(&n->src_lock);

    n->refused = 0;
    InterlockedExchange(&n->state, HUB_NET_CONNECTING);
    if (ls.on) {
        // A hub that connected here: hello and probe done at the port; its
        // first OPEN, the one that named this Vaux, sets the rate and the
        // packet, and is answered as any later one.
        const unsigned dir = lc->first.direction ? lc->first.direction : EMUNET_DIR_OUT;
        version = lc->version;
        token   = lc->token;
        fpp     = lc->first.frames_per_packet;
        if (!HubValidRate(c->rate) || fpp == 0 || fpp > NET_LISTEN_MAX_FPP) {
            HubVauxListenAck(lc, dir, EMUNET_E_FORMAT,
                             "a rate the hub runs at, and a packet it holds", c->rate, 0);
            goto done;
        }
        InterlockedExchange(&n->sess_rate, c->rate);
        ls.heard = ls.checked = ls.counted = EmuTickMs();
        HubVauxListenOpenReq(n, &ls, lc, &lc->first, c->rate, fpp);
        goto local_ready;
    }
    if (lo.on) {
        // A device here: nothing to connect to, say hello to or probe. It
        // takes what a protocol-2 Player takes, a packet a block.
        version = 2;
        fpp     = block;
        goto local_ready;
    }
    if (EmuNetResolve(n->host_a, &ip) != 0) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: cannot resolve %s\n", c->name, n->host_a);
        goto done;
    }
    ctl = EmuTcpConnect(ip, (EmuNetU16)c->port, NET_CONNECT_MS);
    if (ctl == EMUNET_BAD_SOCK) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: no Netplay at %s:%u\n",
                       c->name, n->host_a, c->port);
        goto done;
    }

    // ---- hello -----------------------------------------------------------
    {
        EmuNetU8 out[256];
        EmuNetW w;
        EmuNetHello h;
        EmuNetHelloAck a;
        EmuNetR rd;
        h.version = EMUNET_PROTO_VERSION;
        EmuNetStrCopy(h.name, (int)sizeof(h.name), "emusbk hub");
        EmuNetWInit(&w, out, (int)sizeof(out));
        EmuNetEncHello(&w, &h);
        if (EmuNetCtlSend(ctl, EMUNET_MSG_HELLO, &w) != 0 ||
            !HubVauxExpect(n, ctl, EMUNET_MSG_HELLO_ACK, NET_REPLY_MS, &len)) {
            goto done;
        }
        EmuNetRInit(&rd, n->ctl_buf, len);
        EmuNetDecHelloAck(&rd, &a);
        token   = a.token;
        version = EmuNetSessionVersion(a.version);
        if (!version) goto done;
    }
    if (version < 2) {
        // An older Player plays but has no inputs: the row stays silent.
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: the Netplay speaks protocol 1 - no input\n",
                       c->name);
        if (!cur_src[0]) goto done;
    }

    udp = EmuUdpBind(0);
    if (udp == EMUNET_BAD_SOCK) goto done;
    // Every datagram with don't-fragment: a stream that outgrows the path
    // fails visibly instead of being split.
    EmuUdpSetDontFragment(udp, 1);
    audio_max = HubVauxProbe(n, ctl, udp, ip, token);
    if (HubVauxStopping(n)) goto done;
    fpp = (unsigned)EmuRtpFramesPerPacket((unsigned)c->rate, 2, 3, audio_max);

local_ready:
    // ---- open --------------------------------------------------------------
    // The output here, when something is routed in (a refusal ends the
    // session, as it always did); later changes, and the input, in the
    // stream loop. A listening Vaux's: when the remote asks, in the loop.
    if (cur_src[0] && !ls.on) {
        if (!HubVauxOpenOut(n, ctl, &lo, fpp, cur_src, cur_follow, &paced, &pace)) goto done;
        out_on = 1;
    }

    // ---- the Vaux's own ring -------------------------------------------
    // Made whenever the session runs, input or not: it is how the hub sees
    // the Vaux as a live endpoint - a sink taking input while the
    // output runs (host_inputs), a source while the input does.
    {
        char map_name[80], evt_name[80];
        EmuVirtualStateMapNameA(c->name, map_name, sizeof(map_name));
        if (EmuShmCreate(&own_map, map_name, sizeof(EmuVirtualSharedState), NULL)) {
            own = (EmuVirtualSharedState*)EmuShmMap(&own_map, sizeof(EmuVirtualSharedState), 1);
        }
        if (!own) goto done;
        InterlockedExchange(&own->host_inputs, out_on ? 2 : 0);
        EmuRingPublishOwner(own, c->rate, (LONG)block);
        EmuVirtualOpenEventNameA(c->name, evt_name, sizeof(evt_name));
        EmuEventCreateNamed(&open_evt, 1, evt_name);
    }

    // ---- stream ------------------------------------------------------------
    {
        unsigned long rpos = 0;
        int src_placed = 0;
        LARGE_INTEGER qpc, qf;
        EmuNetU16 seq;
        EmuNetU32 ts;
        ULONGLONG last_status = 0, last_src_try = 0, in_retry_at = 0, out_retry_at = 0;
        int first = 1;
        // The input's OPEN sent, its answer not yet in (see `in_ack`).
        int in_opening = 0;
        ULONGLONG in_open_at = 0;
        n->in_ack_ready = 0;
        n->in_ack_skip  = 0;
        // THE INPUT'S SCHEDULE (the redesign's step 3b, 2026-12-05): blocks
        // into the ring at the REMOTE device's rate. The frames are copied as
        // they came (the receiver paced); the schedule's rate is the hub's
        // servo law on the receiver's backlog, so the ring moves on the
        // Player's crystal and its readers - each with a converter of its
        // own, or a Vasio's timer that locks to its source - meet that clock
        // once, not twice. `in_due` = frames due by `in_last_qpc`.
        LONGLONG in_last_qpc = 0;
        double in_due = 0.0, in_rate_f = 1.0, in_integ = 0.0;
        unsigned long long produced = 0;
        ULONGLONG last_here = 0;
        // PACED: the take schedule. Frames owed to the Player by now, at the
        // rate times the servo's ratio; the servo on the backlog STATUS
        // reports, against what it held once playing (latched, as a hub
        // destination latches its own). The ratio and integrator are the
        // Player's crystal against this PC's: kept across a reset.
        const LONG pc_late = (LONG)((unsigned long long)c->rate * in_lat / 1000u) > (LONG)(2u * fpp)
                                 ? (LONG)((unsigned long long)c->rate * in_lat / 1000u)
                                 : (LONG)(2u * fpp);   // owed past the Player's cushion: written off
        int pc_reset = 1, pc_latched = 0, pc_short = 0;
        double pc_due = 0.0, pc_ratio = 1.0, pc_integ = 0.0, pc_target = 0.0;
        LONGLONG pc_last_qpc = 0;
        ULONGLONG pc_play_since = 0, pc_servo_ms = 0;
        LONG pc_seen_status = 0, pc_seen_under = 0;
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&qpc);
        seq = (EmuNetU16)qpc.LowPart;
        ts  = (EmuNetU32)(qpc.LowPart * 2654435761u);
        in_last_qpc = qpc.QuadPart;
        InterlockedExchange(&n->packets, 0);
        // The Player's counts are per session too: its own restart at OPEN.
        InterlockedExchange(&n->remote_state, 0);
        InterlockedExchange(&n->remote_lost, 0);
        InterlockedExchange(&n->remote_underruns, 0);
        InterlockedExchange(&n->remote_ppm, 0);
        InterlockedExchange(&n->in_on, 0);
        InterlockedExchange(&n->in_state, 0);
        InterlockedExchange(&n->in_packets, 0);
        InterlockedExchange(&n->in_lost, 0);
        InterlockedExchange(&n->in_late, 0);
        InterlockedExchange(&n->in_underruns, 0);
        InterlockedExchange(&n->in_ppm, 0);
        InterlockedExchange(&n->in_remote_glitches, 0);
        InterlockedExchange(&n->out_open, out_on);
        InterlockedExchange(&n->state, HUB_NET_STREAMING);

        while (!EmuEventWaitPrecise(&n->stop, timer, 1)) {
            // ---- output: follows its column inside the session ---------
            if (n->src_gen != seen_gen) {
                wchar_t now_src[80];
                int now_follow, moved;
                EmuLockEnter(&n->src_lock);
                wcsncpy_s(now_src, _countof(now_src), n->want_src, _TRUNCATE);
                now_follow = n->want_follow;
                seen_gen = n->src_gen;
                EmuLockLeave(&n->src_lock);
                moved = _wcsicmp(now_src, cur_src) != 0;
                if (moved) {
                    // Another source, or none: the old one's ring is let go
                    // and the new one placed at its live edge.
                    if (src) EmuShmUnmap(&src_map);
                    EmuShmClose(&src_map);
                    src          = NULL;
                    src_placed   = 0;
                    last_src_try = 0;
                    HubVauxPaceClose(&pace);          // the old source back on its timer
                    // The old source's rate no longer says anything: the
                    // new one is measured once its ring is found.
                    InterlockedExchange(&n->src_rate_off, 0);
                }
                if (moved || now_follow != cur_follow) {
                    if (!now_src[0]) {
                        if (out_on) {
                            HubVauxOutStop(n, ctl, &lo, own, &out_on, &paced, &pace);
                            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output stopped\n", c->name);
                        }
                    } else {
                        if (moved) {
                            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output from %ls\n",
                                           c->name, now_src);
                        }
                        if (out_on && now_follow != cur_follow) {
                            // Paced and not are two ways of opening (the
                            // source gained or lost another consumer on a
                            // clock): the stream starts again below, the
                            // new way.
                            HubVauxOutStop(n, ctl, &lo, own, &out_on, &paced, &pace);
                            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output reopened %s\n",
                                           c->name, now_follow ? "to follow the far side"
                                                               : "free-running");
                        } else if (out_on && paced && moved) {
                            HubVauxPaceOpen(&pace, now_src);
                        }
                    }
                    wcsncpy_s(cur_src, _countof(cur_src), now_src, _TRUNCATE);
                    cur_follow   = now_follow;
                    out_retry_at = 0;
                }
            }
            if (ls.on) {
                // A listening Vaux's column goes while the remote has asked
                // for it (its input open) and something is routed in.
                if (out_on && !ls.out_req) {
                    HubVauxOutStop(n, ctl, &lo, own, &out_on, &paced, &pace);
                    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output stopped (the remote hub's input closed)\n",
                                   c->name);
                } else if (cur_src[0] && !out_on && ls.out_req) {
                    out_on     = 1;
                    first      = 1;
                    src_placed = 0;
                    InterlockedExchange(&n->packets, 0);
                    InterlockedExchange(&n->paced_on, 0);
                    InterlockedExchange(&n->out_open, 1);
                    InterlockedExchange(&own->host_inputs, 2);
                    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: output from %ls to the remote hub\n",
                                   c->name, cur_src);
                }
            } else if (cur_src[0] && !out_on && EmuTickMs() >= out_retry_at) {
                // Routed in while the session ran: opened here. A refusal
                // leaves the input playing and asks again in a while.
                if (HubVauxOpenOut(n, ctl, &lo, fpp, cur_src, cur_follow, &paced, &pace)) {
                    out_on = 1;
                    first  = 1;                 // a new stream for the Player
                    src_placed = 0;             // placed again, for the new stream's way
                    pc_reset   = 1;
                    InterlockedExchange(&n->packets, 0);
                    InterlockedExchange(&n->out_open, 1);
                    InterlockedExchange(&own->host_inputs, 2);
                } else {
                    out_retry_at = EmuTickMs() + NET_RETRY_MS;
                }
            }
            if (out_on && !src && EmuTickMs() - last_src_try >= 1000) {
                // A source whose producer is not running has no ring yet:
                // looked for once a second, the Player meanwhile buffering.
                char map_name[80];
                last_src_try = EmuTickMs();
                EmuVirtualStateMapNameA(cur_src, map_name, sizeof(map_name));
                if (EmuShmOpen(&src_map, map_name, 0)) {
                    src = (EmuVirtualSharedState*)
                        EmuShmMap(&src_map, sizeof(EmuVirtualSharedState), 0);
                    if (!src) EmuShmClose(&src_map);
                }
            }
            // A source let go may have been made again under its name (POSIX:
            // its producer unlinks the segment on close - the bus rebuilt, a
            // client re-opening): ours released while the name holds a live
            // one is the cue, once a second (HubPumpRenewRemade, the mixer's
            // side of the same thing). On Windows the name gives the same
            // section back, released as well, and nothing moves.
            if (out_on && src && !EmuReadFlag(src->streaming) &&
                EmuTickMs() - last_src_try >= 1000) {
                char map_name[80];
                EmuShm nm;
                last_src_try = EmuTickMs();
                EmuVirtualStateMapNameA(cur_src, map_name, sizeof(map_name));
                if (EmuShmOpen(&nm, map_name, 0)) {
                    EmuVirtualSharedState* v = (EmuVirtualSharedState*)
                        EmuShmMap(&nm, sizeof(EmuVirtualSharedState), 0);
                    if (v && EmuReadFlag(v->streaming)) {
                        EmuShmClose(&src_map);
                        src_map    = nm;
                        src        = v;
                        src_placed = 0;             // from the new ring's live edge
                        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: its source was made again - reopened\n",
                                       c->name);
                    } else {
                        EmuShmClose(&nm);
                    }
                }
            }
            // A listening Vaux sends its column only at the session's rate
            // (the remote hub's): another rate is not resampled, it is not
            // sent, and the status says why.
            int send_ok = 1;
            if (ls.on && src && out_on) {
                const int sr = EmuReadRate(src->sample_rate);
                send_ok = sr == c->rate;
                InterlockedExchange(&n->src_rate_off, (send_ok || !sr) ? 0 : sr);
                if (!send_ok) src_placed = 0;       // from the live edge once it matches
            }
            if (src && out_on && send_ok) {
                const unsigned long end = HubVauxReleasedEnd(src, c->rate);
                // PACED: the level the source holds ahead of our cursor - two
                // of the larger of its block and ours, plus the slack for what
                // is not the host (PacePublish's rule) - capped well inside the
                // ring.
                LONG pc_level = 0;
                if (paced) {
                    const int pb = EmuReadBufferFrames(src->buffer_frames);
                    LONG big = (LONG)(pb > (int)fpp ? pb : (int)fpp);
                    pc_level = 2 * big + (LONG)((double)c->rate * EMU_VPACE_SLACK_MS / 1000.0);
                    if (pc_level > (LONG)(EMU_VRING_FRAMES / 4)) pc_level = (LONG)(EMU_VRING_FRAMES / 4);
                }
                if (!src_placed) {
                    // From the live edge: what is already in the ring was
                    // meant for an earlier moment. Paced, one level behind it,
                    // so the first takes find what they need while the source
                    // settles onto our clock (the ring's older frames - a
                    // moment of warm-up, the Vasio consumer's own start).
                    rpos = end - (unsigned long)pc_level;
                    src_placed = 1;
                    pc_reset   = 1;
                }
                // SIGNED distance. The release point can step back a few
                // frames when a commit lands later than its stamp; that is
                // "nothing new yet", never a lap - as unsigned it would read
                // as one and the resnap would replay audio. A real lap or a
                // source rebuilt with its head elsewhere is far off in
                // either direction: start again from the live edge.
                const long d = (long)(end - rpos);
                if (d > (long)(EMU_VRING_FRAMES / 2) || d < -(long)(EMU_VRING_FRAMES / 2)) {
                    rpos = end - (unsigned long)pc_level;     // paced: one level behind, as placed
                    InterlockedIncrement(&n->resnaps);
                }
                // How much goes now. Free-running: all the source has let out
                // (-1, no limit). Paced: the packets the Player's clock has
                // made due.
                long budget = -1;
                int  took   = 0;
                if (paced) {
                    QueryPerformanceCounter(&qpc);
                    if (pc_reset) {
                        pc_reset       = 0;
                        pc_due         = 0.0;
                        pc_last_qpc    = qpc.QuadPart;
                        pc_latched     = 0;
                        pc_play_since  = 0;
                        pc_short       = 0;
                        pc_seen_status = n->status_seq;
                        pc_seen_under  = n->remote_underruns;
                    }
                    // The servo, on each STATUS (NET_PACE_STATUS_MS apart).
                    if (n->status_seq != pc_seen_status) {
                        const ULONGLONG now_ms = EmuTickMs();
                        const LONG rst = n->remote_state, run = n->remote_underruns;
                        pc_seen_status = n->status_seq;
                        if (rst != EMUNET_ST_PLAYING || run != pc_seen_under) {
                            // Buffering, or it ran dry since: what it holds is
                            // no level to keep. Latched again once it plays.
                            pc_seen_under = run;
                            pc_latched    = 0;
                            pc_play_since = 0;
                            InterlockedExchange(&n->paced_target, 0);
                        } else if (!pc_latched) {
                            if (!pc_play_since) {
                                pc_play_since = now_ms;
                            } else if (now_ms - pc_play_since >= NET_PACE_LATCH_MS) {
                                pc_target   = (double)n->remote_backlog;
                                pc_latched  = 1;
                                pc_servo_ms = now_ms;
                                InterlockedExchange(&n->paced_target, (LONG)pc_target);
                                EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: paced, the Netplay holds %ld frames\n",
                                               c->name, (long)n->remote_backlog);
                            }
                        } else {
                            double dt = (double)(now_ms - pc_servo_ms) / 1000.0;
                            int sat = 0;
                            pc_servo_ms = now_ms;
                            if (dt > 2.0) dt = 2.0;          // a stalled reply, not a step
                            if (dt > 0.0) {
                                // Over target: the Player's clock is slower
                                // than ours - the ratio under 1, fewer due.
                                pc_ratio = EmusbkServoRatio(1.0, (double)n->remote_backlog, pc_target,
                                                            dt, (double)c->rate, &pc_integ, &sat);
                                InterlockedExchange(&n->paced_ppm, (LONG)EmusbkServoPpm(pc_ratio));
                                InterlockedExchange(&n->paced_sat, sat);
                            }
                        }
                    }
                    pc_due += (double)(qpc.QuadPart - pc_last_qpc) * (double)c->rate * pc_ratio /
                              (double)qf.QuadPart;
                    pc_last_qpc = qpc.QuadPart;
                    if (pc_due > (double)(NET_IN_STALL_BLOCKS * fpp)) {
                        // The thread was held far past its tick: the schedule
                        // starts again here rather than catching up a burst.
                        pc_due = (double)fpp;
                    }
                    budget = (long)(pc_due / (double)fpp);
                }
                // Where the packets go: the Player's port, or - a listening
                // Vaux - wherever the remote hub's HERE came from, out of the
                // port's own socket (the remote's firewall lets the reply in).
                EmuSock   to_sock  = udp;
                EmuNetU32 to_ip    = ip;
                EmuNetU16 to_port  = (EmuNetU16)c->port;
                int       to_known = 1;
                if (ls.on) {
                    to_sock  = lc->udp;
                    to_known = HubListenGetHere(lc, &to_ip, &to_port);
                }
                while ((long)(end - rpos) >= (long)fpp && budget != 0) {
                    int hdr, bytes;
                    if (budget > 0) {
                        budget--;
                        pc_due -= (double)fpp;
                        took = 1;
                    }
                    EmuRingTakeI32(src, &rpos, n->frames, (long)fpp, (long)fpp);
                    if (lo.on) {
                        // A device here: straight into the receiver it plays.
                        EmuNetRecvWrite(lo.out_recv, (const EmuNetI32*)n->frames, fpp, 0,
                                        EmuNetNowNs());
                        InterlockedIncrement(&n->packets);
                        continue;
                    }
                    hdr = EmuRtpWriteHeader(n->pkt, EMUNET_PT_L24, first, seq, ts, token);
                    EmuRtpPack((const EmuNetI32*)n->frames, (int)(fpp * 2u), 3, n->pkt + hdr);
                    bytes = hdr + (int)(fpp * 6u);
                    if (!to_known) {
                        // Not yet told where: dropped, its number still
                        // counted, so the remote sees a gap as loss, not time.
                    } else if (EmuUdpSendTo(to_sock, to_ip, to_port, n->pkt, bytes) == bytes) {
                        fails = 0;
                        InterlockedIncrement(&n->packets);
                    } else if (++fails >= NET_SEND_FAILS) {
                        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: sends failing\n", c->name);
                        goto done;
                    }
                    first = 0;
                    seq++;
                    ts += fpp;
                }
                if (paced) {
                    if (budget > 0 && pc_due > (double)pc_late) {
                        // Due, and the source has not got it - its own
                        // scheduling, made up on the next passes - for longer
                        // than the Player's cushion: the Player has run dry
                        // already. Written off, the shortage counted once.
                        pc_due -= (double)budget * (double)fpp;
                        if (!pc_short) InterlockedIncrement(&n->src_starves);
                        pc_short = 1;
                    } else if (took) {
                        pc_short = 0;
                    }
                    // What it fills to on a take: the whole level, not one
                    // packet - we take only what it has let out in time
                    // (HubVauxReleasedEnd), up to a block behind its head, so
                    // a level of one packet would leave every take waiting a
                    // block and the schedule falling behind.
                    HubVauxPacePublish(&pace, rpos, took, pc_level, (LONG)fpp, pc_level);
                }
            }

            // ---- input: opened and stopped as listeners come and go ---
            {
                // A listening Vaux's: while the remote hub plays into it
                // (its output open); a second OPEN of that starts it again
                // (closed below, opened on the next pass - or just opened,
                // when nothing was open yet).
                if (ls.on && ls.in_reopen && !in_on) ls.in_reopen = 0;
                const int want = ls.on ? (ls.in_req && !ls.in_reopen)
                                       : (n->want_in && version >= 2);
                // A refusal (the device does not take the rate in exclusive
                // mode, it is busy) is not the session's end: the output
                // carries on, and the input is asked again in a while.
                // Network: the OPEN goes now and its answer is taken on a
                // later pass, the output streaming meanwhile - waited for
                // here, the Player's device open (0.5 s on a Mac, more when
                // Core Audio is slow) ran the Player's output dry.
                unsigned cushion = (unsigned)((unsigned long long)c->rate * in_lat / 1000u);
                int opened = -1;                    // -1: nothing decided this pass
                if (cushion < fpp * 2u) cushion = fpp * 2u;
                if (want && !in_on && !in_opening && EmuTickMs() >= in_retry_at) {
                    if (lo.on) {
                        opened = HubVauxLocalInOpen(n, &lo, block, &recv);
                    } else if (ls.on) {
                        // Refused (no memory): answered so, and not asked
                        // again until the remote opens it again.
                        opened = HubVauxListenInOpen(n, &ls, lc, c->rate, &recv);
                    } else if (HubVauxOpenSend(n, ctl, EMUNET_DIR_IN, n->in_a, fpp, 0)) {
                        n->in_ack_ready = 0;
                        in_opening = 1;
                        in_open_at = EmuTickMs();
                    } else {
                        opened = 0;
                    }
                }
                if (in_opening) {
                    if (!want) {
                        // Unrouted before the answer: the Player opens it
                        // and is told to stop it (in order, on one socket).
                        in_opening = 0;
                        n->in_ack_skip++;
                        HubVauxSendStop(ctl, EMUNET_DIR_IN);
                    } else if (n->in_ack_ready) {
                        n->in_ack_ready = 0;
                        in_opening = 0;
                        opened = HubVauxOpenAcked(n, EMUNET_DIR_IN, &n->in_ack, fpp, 0, NULL) &&
                                 (recv = EmuNetRecvOpen((EmuNetU32)c->rate, fpp, cushion)) != NULL;
                    } else if (EmuTickMs() - in_open_at >= NET_REPLY_MS) {
                        in_opening = 0;
                        n->in_ack_skip++;
                        opened = 0;
                    }
                }
                if (opened >= 0) {
                    if (opened) {
                        if (!lo.on && !ls.on) {
                            // As they came: the schedule below follows the
                            // Player's clock instead of a converter doing it.
                            // (A device here: HubVauxLocalInOpen made it so.)
                            EmuNetRecvSetPaced(recv, 1);
                            EmuRtpSeqReset(&seq_in);
                            HubVauxSendHere(udp, ip, (EmuNetU16)c->port, token);
                        }
                        QueryPerformanceCounter(&qpc);
                        in_last_qpc = qpc.QuadPart;
                        in_due      = 0.0;
                        // Another device may sit behind the input now: its
                        // crystal is found again, from nominal.
                        in_rate_f   = 1.0;
                        in_integ    = 0.0;
                        produced    = 0;
                        in_on    = 1;
                        InterlockedExchange(&n->in_packets, 0);
                        InterlockedExchange(&n->in_lost, 0);
                        InterlockedExchange(&n->in_late, 0);
                        InterlockedExchange(&n->in_on, 1);
                    } else {
                        if (!lo.on && !ls.on && recv == NULL) HubVauxSendStop(ctl, EMUNET_DIR_IN);
                        if (!ls.on) in_retry_at = EmuTickMs() + NET_RETRY_MS;
                    }
                }
                if (!want && in_on) {
                    if (lo.on) {
                        HubVauxLocalInClose(&lo);    // the receiver is its: closed with it
                    } else if (ls.on) {
                        // The network thread lets go of it first.
                        HubListenSetRecv(lc, NULL, 0, 0);
                        EmuNetRecvClose(recv);
                        ls.in_reopen = 0;
                    } else {
                        HubVauxSendStop(ctl, EMUNET_DIR_IN);
                        EmuNetRecvClose(recv);
                    }
                    recv  = NULL;
                    in_on = 0;
                    InterlockedExchange(&n->in_on, 0);
                    InterlockedExchange(&n->in_state, 0);
                }
            }

            // ---- input: the Player's, into the ring on ITS clock --------
            if (in_on) {
                const double fps = (double)c->rate * in_rate_f;      // the schedule's rate
                // A device here writes the receiver from its own thread, a
                // listening Vaux's the listener's network thread.
                if (!lo.on && !ls.on) HubVauxDrainInput(n, udp, ip, token, recv, &seq_in);
                QueryPerformanceCounter(&qpc);
                in_due += (double)(qpc.QuadPart - in_last_qpc) * fps / (double)qf.QuadPart;
                in_last_qpc = qpc.QuadPart;
                if (in_due - (double)produced > (double)(NET_IN_STALL_BLOCKS * block)) {
                    // The thread was held far past its tick: the timeline
                    // starts again here rather than catching up a burst.
                    produced = (unsigned long long)(in_due / block) * block;
                }
                while ((double)(produced + block) <= in_due) {
                    EmuNetRecvStats rs;
                    double lvl, tgt;
                    unsigned f;
                    // Frames past "now": none - a block is made once due.
                    EmuNetRecvRead(recv, n->in_dbl, block, 0.0, EmuNetNowNs());
                    // Exact: the receiver copied int32s into doubles.
                    for (f = 0; f < block * 2u; f++) n->in_blk[f] = HubVauxSat32(n->in_dbl[f]);
                    produced += block;
                    // Stamped with the IDEAL instant the schedule reached this
                    // block's end - `in_due` stood at its value at `qpc` - so
                    // the readers' phase sees neither the network's jitter nor
                    // ours (EmuRingCommitAt).
                    EmuRingWriteI32At(own, n->in_blk, block,
                                      qpc.QuadPart - (LONGLONG)((in_due - (double)produced) *
                                                                (double)qf.QuadPart / fps));
                    // The schedule follows the Player: its backlog over the
                    // target means the Player's clock is faster than ours, so
                    // more is due. EmusbkServoRatio's answer is a converter's
                    // (under 1 when over target: fewer out per in); for a
                    // schedule that consumes, its inverse. Held while the
                    // receiver buffers or warms up.
                    if (EmuNetRecvLevel(recv, &lvl, &tgt)) {
                        const double r = EmusbkServoRatio(1.0, lvl, tgt, (double)block / (double)c->rate,
                                                          (double)c->rate, &in_integ, NULL);
                        in_rate_f = 1.0 / r;
                    }
                    EmuNetRecvGetStats(recv, &rs);
                    InterlockedExchange(&n->in_state, (LONG)rs.state);
                    InterlockedExchange(&n->in_underruns, (LONG)rs.underruns);
                    InterlockedExchange(&n->in_ppm, (LONG)EmusbkServoPpm(in_rate_f));
                }
            }

            // ---- control: status (the keep-alive) and HERE -------------
            if (lo.on) {
                // A device here: its figures read at the paced STATUS rate,
                // whatever the output does - nothing to ask, nothing to keep
                // alive.
                if (EmuTickMs() - last_status >= (ULONGLONG)NET_PACE_STATUS_MS) {
                    last_status = EmuTickMs();
                    if (!HubVauxLocalPoll(n, &lo)) goto done;
                }
                continue;
            }
            if (ls.on) {
                // A hub that connected here asks; this side answers.
                if (!HubVauxListenPoll(n, &ls, lc, c->rate, fpp, recv, out_on)) goto done;
                continue;
            }
            // Paced, STATUS is the servo's input, asked for four times as often.
            if (EmuTickMs() - last_status >= (ULONGLONG)(paced ? NET_PACE_STATUS_MS : NET_STATUS_MS)) {
                last_status = EmuTickMs();
                if (EmuNetCtlSend(ctl, EMUNET_MSG_STATUS_REQ, NULL) != 0) goto done;
            }
            if (in_on && EmuTickMs() - last_here >= NET_STATUS_MS) {
                last_here = EmuTickMs();
                HubVauxSendHere(udp, ip, (EmuNetU16)c->port, token);
            }
            if (!HubVauxPollControl(n, ctl)) goto done;
        }
        ok = 1;                                     // stopped on request
        if (!lo.on && !ls.on) EmuNetCtlSend(ctl, EMUNET_MSG_CLOSE, NULL);
    }

done:
    // A device here first: its threads read and write the receivers.
    if (lo.on) {
        HubVauxLocalInClose(&lo);
        recv = NULL;                            // the input's, closed with its device
        HubVauxLocalOutClose(&lo);
    }
    // A listening Vaux's: the network thread lets go of the receiver before
    // it is closed below. (The connection itself is its agent's to release.)
    if (ls.on) HubListenSetRecv(lc, NULL, 0, 0);
    // The open token goes FIRST, so no reader sees a live host for a ring
    // that is going; then the stream claim.
    EmuEventClose(&open_evt);
    if (own) {
        InterlockedExchange(&own->host_inputs, 0);
        EmuRingReleaseOwner(own);
    }
    EmuShmClose(&own_map);                  // unmaps the view too
    if (src) EmuShmUnmap(&src_map);
    EmuShmClose(&src_map);
    HubVauxPaceClose(&pace);                 // the source back on its own timer
    EmuNetRecvClose(recv);
    EmuSockClose(udp);
    EmuSockClose(ctl);
    InterlockedExchange(&n->in_on, 0);
    InterlockedExchange(&n->out_open, 0);
    InterlockedExchange(&n->paced_on, 0);
    if (!ok) InterlockedExchange(&n->state, n->refused ? HUB_NET_REFUSED : HUB_NET_FAILED);
    return ok;
}

// A LISTENING Vaux's life: offered at the hub's port, a session for each hub
// that connects and names it, one at a time, until the stop.
static void HubVauxListenRun(HubVaux* n, EmuPreciseTimer* timer) {
    if (!HubListenAttach(&n->listen, n->cfg.name)) {
        InterlockedExchange(&n->state, HUB_NET_FAILED);
        while (!EmuEventWait(&n->stop, 1000)) {
        }
        return;
    }
    InterlockedExchange(&n->state, HUB_NET_IDLE);
    while (!HubVauxStopping(n)) {
        EmuEvent* waits[2] = { &n->stop, &n->listen.ready };
        if (EmuEventWaitAny(waits, 2, 1000) == 0) break;
        HubListenConn* lc = HubListenTake(&n->listen);
        if (!lc) continue;
        {
            char ipstr[32];
            EmuNetIpToStr(lc->ip, ipstr, sizeof(ipstr));
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: a hub at %s connected (%lu Hz)\n",
                           n->cfg.name, ipstr, (unsigned long)lc->first.rate);
            (void)ipstr;
        }
        InterlockedExchange(&n->peer_ip, (LONG)lc->ip);
        const int stopped = HubVauxSession(n, timer, lc);
        HubListenRelease(&n->listen, lc);
        InterlockedExchange(&n->peer_ip, 0);
        InterlockedExchange(&n->sess_rate, 0);
        InterlockedExchange(&n->src_rate_off, 0);
        // Listening again: no session's figures left on its row.
        InterlockedExchange(&n->in_state, 0);
        InterlockedExchange(&n->in_packets, 0);
        InterlockedExchange(&n->in_lost, 0);
        InterlockedExchange(&n->in_late, 0);
        InterlockedExchange(&n->in_underruns, 0);
        InterlockedExchange(&n->in_ppm, 0);
        InterlockedExchange(&n->packets, 0);
        InterlockedExchange(&n->remote_state, 0);
        InterlockedExchange(&n->state, HUB_NET_IDLE);
        if (stopped) break;
    }
    HubListenDetach(&n->listen);
}

static EMU_THREAD_PROC(HubVauxProc) {
    HubVaux* n = (HubVaux*)arg;
    EmuPreciseTimer timer;
    void* rt;
    memset(&timer, 0, sizeof(timer));
    if (EmuNetInit() != 0) {
        InterlockedExchange(&n->state, HUB_NET_FAILED);
        return 0;
    }
    EmuPreciseTimerOpen(&timer);
    // Its sends are what the Player's cushion waits on, and its ring what
    // the consumers read: it runs as the hub's other audio threads do.
    rt = EmuThreadRealtime();
    if (n->cfg.mode == EMUSBK_VAUX_MODE_LISTEN) {
        HubVauxListenRun(n, &timer);
    } else while (!HubVauxStopping(n)) {
        n->reset = 0;
        if (HubVauxSession(n, &timer, NULL)) break;
        // A failed session (no Player, busy, gone): try again later. Not on
        // the Netplay's allowed list: a little later, so its log and tray
        // are not knocked on every 3 s while nobody has allowed us yet. An
        // ASIO driver that only asked to be reset: at once.
        if (EmuEventWait(&n->stop, n->refused ? NET_REFUSED_RETRY_MS
                                   : n->reset ? NET_RESET_RETRY_MS : NET_RETRY_MS)) break;
    }
    EmuThreadRealtimeRevert(rt);
    EmuPreciseTimerClose(&timer);
    EmuNetShutdown();
    return 0;
}

// ---- the supervisor's side -------------------------------------------------

static void HubVauxDestroy(int slot) {
    HubVaux* n = g_nets[slot];
    if (!n) return;
    g_nets[slot] = NULL;
    EmuEventSet(&n->stop);
    if (EmuThreadValid(&n->thread)) {
        if (!EmuThreadJoin(&n->thread, NET_JOIN_MS)) {
            // Stuck (the network stack, a driver's load): leave it the
            // object it uses, and its name to nobody else until it ends
            // (HubVauxLeakedName, HubVauxReapLeaked).
            int i = 0;
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: agent did not exit; leaking it - "
                           "no agent of this name while it runs\n", n->cfg.name);
            while (i < HUB_MAX_VAUX && g_net_leaked[i]) i++;
            if (i < HUB_MAX_VAUX) g_net_leaked[i] = n;
            else g_net_leaked_full = 1;           // and this one is never freed
            return;
        }
        EmuThreadClose(&n->thread);
    }
    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: stopped\n", n->cfg.name);
    HubVauxFree(n);
}

// An agent whose thread has ended (joined and closed): the rest of it.
static void HubVauxFree(HubVaux* n) {
    EmuEventClose(&n->stop);
    EmuLockDelete(&n->src_lock);
    free(n);
}

static void HubVauxCreate(int slot, const HubVauxCfg* cfg) {
    HubVaux* n = (HubVaux*)calloc(1, sizeof(HubVaux));
    if (!n) return;
    n->cfg = *cfg;
    n->want_in = cfg->in_on;
    EmuLockInit(&n->src_lock);
    wcsncpy_s(n->want_src, _countof(n->want_src), cfg->src, _TRUNCATE);
    // A listening Vaux's column is never paced: the remote follows this side.
    n->want_follow = cfg->mode == EMUSBK_VAUX_MODE_LISTEN ? 0
                                                          : HubVauxSourceFollows(cfg->name, cfg->src);
    n->src_gen = 1;
    // The wire is UTF-8; convert once, here, off the agent's thread.
    EmuWideToUtf8(n->cfg.host, n->host_a, sizeof(n->host_a));
    EmuWideToUtf8(n->cfg.out_ep, n->out_a, sizeof(n->out_a));
    EmuWideToUtf8(n->cfg.in_ep, n->in_a, sizeof(n->in_a));
    if (!EmuEventCreate(&n->stop, 1)) { EmuLockDelete(&n->src_lock); free(n); return; }
    if (!EmuThreadStart(&n->thread, HubVauxProc, n)) {
        EmuEventClose(&n->stop);
        EmuLockDelete(&n->src_lock);
        free(n);
        return;
    }
    g_nets[slot] = n;
    if (n->cfg.mode == EMUSBK_VAUX_MODE_LISTEN) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: agent started (listening on port %u, output %ls)\n",
                       n->cfg.name, n->cfg.port, n->cfg.src[0] ? n->cfg.src : L"none");
    } else if (n->cfg.mode == EMUSBK_VAUX_MODE_LOCAL) {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: agent started (a device here, %d Hz, output %ls, input %s)\n",
                       n->cfg.name, n->cfg.rate,
                       n->cfg.src[0] ? n->cfg.src : L"none", n->cfg.in_on ? "on" : "off");
    } else {
        EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: agent started (%ls:%u, %d Hz, output %ls, input %s)\n",
                       n->cfg.name, n->cfg.host, n->cfg.port, n->cfg.rate,
                       n->cfg.src[0] ? n->cfg.src : L"none", n->cfg.in_on ? "on" : "off");
    }
}

// ---- a Vaux's input straight into a box (the redesign's step 2b) ------
//
// A Vasio's direct route into a box is played by its own driver, in its
// host; a bridge's by its agent. A Vaux's is played HERE: a hub
// destination reading the Vaux's ring (HubDestCreateIn with a source
// ring - the aggregate endpoints' kind, placed by itself, with its own
// cushion, servo and converter), the box opened at the Vaux's rate.
// The Player's device and the box have two crystals, so the converter takes
// up their difference; the remote clock leading instead is step 3.
// Supervisor thread only, like the agents.
static HubDest* g_net_dests[HUB_MAX_VAUX];
static wchar_t  g_net_dest_np[HUB_MAX_VAUX][80];    // whose ring it plays
static ULONGLONG g_net_dest_quiet[HUB_MAX_VAUX];    // since when nothing arrives, 0 = arriving

// A direct route plays its box only while audio ARRIVES on the Vaux's row
// (owner, 2026-12-08: every player closed on both computers, the box stayed
// "Streaming" for the Vaux's row - the far side sent nothing, the session
// ran on, and a Vasio's route lets its box go when its program closes).
// Arriving = the agent's input runs and its receiver plays: packets keep
// the cushion filled. Let go after this long without, so a network
// hiccup's underrun does not close the box.
#define NET_DIRECT_QUIET_MS 3000

static int HubVauxRowArriving(const wchar_t* name) {
    for (int i = 0; i < HUB_MAX_VAUX; i++) {
        const HubVaux* n = g_nets[i];
        if (n && wcscmp(n->cfg.name, name) == 0) {
            return n->in_on && n->in_state == EMUNET_ST_PLAYING;
        }
    }
    return 0;
}

static void HubVauxDestDestroy(int slot) {
    if (!g_net_dests[slot]) return;
    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: direct route to %ls stopped\n",
                   g_net_dest_np[slot], g_net_dests[slot]->hw_key);
    HubDestDestroyIn(g_net_dests, slot);
    g_net_dest_np[slot][0] = L'\0';
    g_net_dest_quiet[slot] = 0;
}

static void HubManageNetDests(wchar_t names[][80], int nn) {
    int i, k;
    struct { wchar_t hw[32]; int dev; int rate; } want[HUB_MAX_VAUX];
    for (k = 0; k < nn; k++) {
        want[k].hw[0] = L'\0';
        want[k].dev   = -1;
        want[k].rate  = 0;
        // Only while the Vaux's session runs: its ring is what is
        // played, and its rate is the box's.
        if (!HubVauxDirectBox(names[k], want[k].hw, _countof(want[k].hw), &want[k].dev)) continue;
        if (VirtualRingLiveness(names[k]) < 2) { want[k].hw[0] = L'\0'; continue; }
        want[k].rate = HubQueryVirtualRate(names[k]);
        if (!HubValidRate(want[k].rate)) { want[k].hw[0] = L'\0'; continue; }
        // ...and only while audio arrives on the row: opened when it does,
        // let go NET_DIRECT_QUIET_MS after it stopped.
        {
            int slot = -1;
            for (i = 0; i < HUB_MAX_VAUX; i++) {
                if (g_net_dests[i] && wcscmp(g_net_dest_np[i], names[k]) == 0) { slot = i; break; }
            }
            if (HubVauxRowArriving(names[k])) {
                if (slot >= 0) g_net_dest_quiet[slot] = 0;
            } else if (slot < 0) {
                want[k].hw[0] = L'\0';                      // nothing yet: not opened
            } else {
                if (!g_net_dest_quiet[slot]) g_net_dest_quiet[slot] = EmuTickMs();
                if (EmuTickMs() - g_net_dest_quiet[slot] >= NET_DIRECT_QUIET_MS) {
                    EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: nothing arrives - its box let go\n",
                                   names[k]);
                    want[k].hw[0] = L'\0';
                }
            }
        }
    }
    // Stop what is no longer wanted, or wanted otherwise (another box, a
    // new rate): it starts again below.
    for (i = 0; i < HUB_MAX_VAUX; i++) {
        HubDest* d = g_net_dests[i];
        int keep = 0;
        if (!d) continue;
        for (k = 0; k < nn; k++) {
            if (wcscmp(names[k], g_net_dest_np[i]) != 0) continue;
            keep = want[k].hw[0] && _wcsicmp(want[k].hw, d->hw_key) == 0 &&
                   want[k].rate == d->rate;
            break;
        }
        if (!keep) HubVauxDestDestroy(i);
    }
    for (k = 0; k < nn; k++) {
        int have = 0, free_slot = -1;
        if (!want[k].hw[0]) continue;
        for (i = 0; i < HUB_MAX_VAUX; i++) {
            if (g_net_dests[i] && wcscmp(g_net_dest_np[i], names[k]) == 0) have = 1;
            if (!g_net_dests[i] && free_slot < 0) free_slot = i;
        }
        if (have || free_slot < 0) continue;
        // A failed open (the box busy, its ring not there yet) is tried
        // again on the next pass, as the mixer's destinations are.
        if (HubDestCreateIn(g_net_dests, free_slot, want[k].hw, want[k].dev, want[k].rate,
                            names[k], NULL, 0)) {
            wcsncpy_s(g_net_dest_np[free_slot], _countof(g_net_dest_np[0]), names[k], _TRUNCATE);
            g_net_dest_quiet[free_slot] = 0;
            EMU_DBG_PRINTF("[emusbk_hub] vaux %ls: direct route to %ls @ %d Hz\n",
                           names[k], want[k].hw, want[k].rate);
        }
    }
    // The servo, every pass, as for the mixer's destinations; and the box's
    // pair, live, as the router's cell picks it.
    for (i = 0; i < HUB_MAX_VAUX; i++) {
        HubDest* d = g_net_dests[i];
        if (!d) continue;
        d->out_pair = HubSinkPairForKey(d->hw_key);
        HubDestServo(d);
    }
}

void HubManageVaux(void) {
    // Static: eight configurations are some 17 KB, too much for a stack
    // frame (C6262), and only the supervisor's thread ever calls this.
    static wchar_t   names[HUB_MAX_VAUX][80];
    static HubVauxCfg want[HUB_MAX_VAUX];
    int wanted[HUB_MAX_VAUX];
    const int nn = HubVauxNames(names, HUB_MAX_VAUX);
    int i, k;
    for (k = 0; k < nn; k++) wanted[k] = HubVauxWanted(names[k], &want[k]);

    // Stop the agents whose Vaux is gone, no longer touched by a route,
    // or whose settings, source or rate moved (they start again below).
    for (i = 0; i < HUB_MAX_VAUX; i++) {
        HubVaux* n = g_nets[i];
        int keep = 0;
        if (!n) continue;
        for (k = 0; k < nn; k++) {
            if (wanted[k] && wcscmp(want[k].name, n->cfg.name) == 0) {
                keep = HubVauxSameConfig(&n->cfg, &want[k]);
                // Both directions follow their routes inside the session.
                if (keep) {
                    InterlockedExchange(&n->want_in, want[k].in_on);
                    HubVauxSetSource(n, want[k].src,
                                     want[k].mode == EMUSBK_VAUX_MODE_LISTEN
                                         ? 0 : HubVauxSourceFollows(want[k].name, want[k].src));
                }
                break;
            }
        }
        if (!keep) HubVauxDestroy(i);
    }

    // The hub's port for its listening Vauxes: open while one listens. After
    // the agents that stop (a new port stopped every listening one, so none
    // still uses the old port's socket), before those that start (they take
    // their place at it).
    {
        int any = 0;
        for (k = 0; k < nn && !any; k++) any = wanted[k] && want[k].mode == EMUSBK_VAUX_MODE_LISTEN;
        HubListenManage(any, HubVauxListenPort());
    }

    HubVauxReapLeaked();                    // a leaked agent that ended gives its name back
    for (k = 0; k < nn; k++) {
        int have = 0, free_slot = -1;
        if (!wanted[k]) continue;
        for (i = 0; i < HUB_MAX_VAUX; i++) {
            if (g_nets[i] && wcscmp(g_nets[i]->cfg.name, want[k].name) == 0) have = 1;
            if (!g_nets[i] && free_slot < 0) free_slot = i;
        }
        if (have || free_slot < 0) continue;
        if (HubVauxLeakedName(want[k].name)) continue;    // its old agent still runs
        HubVauxCreate(free_slot, &want[k]);
    }

    // After the agents: a direct route plays the ring a running session
    // publishes.
    HubManageNetDests(names, nn);
}

void HubVauxDestroyAll(void) {
    // The destinations first: they read the agents' rings.
    for (int i = 0; i < HUB_MAX_VAUX; i++) HubVauxDestDestroy(i);
    for (int i = 0; i < HUB_MAX_VAUX; i++) HubVauxDestroy(i);
    // The port last: the listening agents used its socket.
    HubListenStop();
}

// The agents' rows for the status. On the supervisor's thread, the one
// that creates and destroys them, so every g_nets[] entry read here lives.
void HubVauxFillStatus(EmusbkHubStatus* out) {
    int k = 0;
    for (int i = 0; i < HUB_MAX_VAUX && k < EMUSBK_MAX_VAUX; i++) {
        const HubVaux* n = g_nets[i];
        if (!n) continue;
        EmusbkHubVauxInfo*   r = &out->net_info[k];
        EmusbkHubVauxIn*     q = &out->net_in[k];
        EmusbkHubVauxDirect* x = &out->net_direct[k];
        EmusbkHubVauxPaced*  y = &out->net_paced[k];
        EmusbkHubVauxListen* z = &out->net_listen[k];
        k++;
        memset(r, 0, sizeof(*r));
        memset(q, 0, sizeof(*q));
        memset(x, 0, sizeof(*x));
        memset(y, 0, sizeof(*y));
        memset(z, 0, sizeof(*z));
        const int listening = n->cfg.mode == EMUSBK_VAUX_MODE_LISTEN;
        if (listening) {
            z->on        = 1;
            z->connected = n->state == HUB_NET_STREAMING;
            z->peer_ip   = (unsigned int)n->peer_ip;
            // Only while the column is open: the figure is measured inside
            // the send loop and kept when the output stops (the remote's
            // input closed), where it would tell of a rate nothing uses.
            z->src_rate  = n->out_open ? (int)n->src_rate_off : 0;
        }
        if (n->out_open && n->paced_on) {
            y->on          = 1;
            y->backlog     = (int)n->remote_backlog;
            y->target      = (int)n->paced_target;
            y->ppm         = (int)n->paced_ppm;
            y->saturated   = (int)n->paced_sat;
            y->src_starves = (unsigned int)n->src_starves;
        }
        // Its direct route into a box, if one runs (step 2b): the figures a
        // mixer destination reports, read the same way (HubManagePump's rows).
        for (int j = 0; j < HUB_MAX_VAUX; j++) {
            const HubDest* d = g_net_dests[j];
            if (!d || wcscmp(g_net_dest_np[j], n->cfg.name) != 0) continue;
            x->on          = 1;
            wcsncpy_s(x->hw_key, _countof(x->hw_key), d->hw_key, _TRUNCATE);
            wcsncpy_s(x->box, _countof(x->box), d->name[0] ? d->name : d->hw_key, _TRUNCATE);
            x->rate        = d->rate;
            x->backlog     = (int)(d->avail_ema + 0.5);
            x->target      = d->ring_cushion;
            x->applied_ppm = d->drift_ppm;
            x->saturated   = d->servo_saturated;
            x->underruns   = d->underruns;
            if (d->engine) {
                EmusbkEngineStats es;
                EngineGetStats(d->engine, &es);
                x->urb_errors = es.data_urbs_errored;
            }
            break;
        }
        wcsncpy_s(r->col, _countof(r->col), n->cfg.col, _TRUNCATE);
        r->state            = (int)n->state;
        r->rate             = listening ? (int)n->sess_rate : n->cfg.rate;
        r->packets          = (unsigned int)n->packets;
        r->resnaps          = (unsigned int)n->resnaps;
        r->remote_state     = n->out_open ? (int)n->remote_state : 0;
        r->remote_lost      = (unsigned int)n->remote_lost;
        r->remote_underruns = (unsigned int)n->remote_underruns;
        r->remote_ppm       = (int)n->remote_ppm;
        q->on               = (int)n->in_on;
        q->state            = (int)n->in_state;
        q->packets          = (unsigned int)n->in_packets;
        q->lost             = (unsigned int)n->in_lost;
        q->late             = (unsigned int)n->in_late;
        q->underruns        = (unsigned int)n->in_underruns;
        q->servo_ppm        = (int)n->in_ppm;
        q->remote_glitches  = (unsigned int)n->in_remote_glitches;
    }
    out->n_net_info = k;
    {
        unsigned port = 0;
        out->listen_state = HubListenState(&port);
        out->listen_port  = out->listen_state != EMUSBK_HUB_LISTEN_OFF ? (int)port : 0;
    }
}
