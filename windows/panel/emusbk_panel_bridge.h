// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_bridge.h — the system-audio BRIDGES as the panel sees them.
//
// A bridge is a Windows audio endpoint that appears in the routing matrix
// like a virtual: it gets a slot, a name, a ring, a row and a column. See
// kernel/bridge/README.md for the whole design.
//
// The AGENTS that carry each bridge's audio run in the hub service since
// 2026-09-17 (emusbk_bridge_agent.h, docs/windows-hubd-plan.md step 5). The
// panel keeps the Windows session probes and reads the agents' readouts
// from the bridge status block the service publishes
// (emusbk_bridge_status.h).

#ifndef EMUSBK_PANEL_BRIDGE_H
#define EMUSBK_PANEL_BRIDGE_H

#include <windows.h>

// Period of the panel's refresh timer.
//
// It used to drive the bridge agents too, and every timing in the direct
// Bridge -> hardware path with them. The agents moved into the service,
// which keeps that cadence as BRIDGE_AGENT_TICK_MS (emusbk_bridge_agent.h,
// where the history of the number is told). This one is now only the
// panel's redraw and hotplug interval.
#define PANEL_REFRESH_PERIOD_MS   750

/* One audio session on a bridge endpoint.

   A session with NO process is Windows' own System Sounds session -
   every endpoint has one and it belongs to the audio engine, not to any
   application. `system` marks it so the reader is not left wondering
   what an ownerless session is. */
#define BR_MAX_SESSIONS 12

typedef struct {
    wchar_t       name[64];   /* exe without path, or "System sounds" */
    unsigned long pid;        /* 0 for the system-sounds session */
    int           active;     /* AudioSessionStateActive */
    int           system;     /* IsSystemSoundsSession */
    /* WHICH session, when one process has several on the endpoint - an app
       that opens streams under different session GUIDs gets one each
       (a player has two on its output device, measured 2026-09-17).
       FNV-1a of IAudioSessionControl2::GetSessionInstanceIdentifier; 0 =
       not available. Pid and name alone cannot tell such sessions apart. */
    unsigned int  sid;
} BridgeSession;

/* Copies up to max_out sessions; returns how many. Same cached probe as
   BridgeSessionInfo. */
int BridgeSessionList(const wchar_t* bridge_name, BridgeSession* out,
                      int max_out);

/* The app holding a bridge endpoint EXCLUSIVELY, without .exe.
   Returns 0 (and an empty string) in shared mode, when several apps are
   active, or when nothing is. Cached for ~2 s - the probe creates a
   short-lived shared-mode client and the caller is a 250 ms timer. */
int BridgeExclusiveOwner(const wchar_t* bridge_name, wchar_t* out, size_t cch);

/* Mode and activity for the Status pane: *exclusive is 1 when one
   app holds the endpoint, *n_active counts ACTIVE sessions, and
   owner names the app only when there is exactly one AND it is
   exclusive. Any out-param may be NULL. */
int BridgeSessionInfo(const wchar_t* bridge_name, int* exclusive,
                      int* n_active, wchar_t* owner, size_t cch);

// The agents' readouts, from the service. Each returns 0 when no agent
// serves that bridge - including when the service is not running.

// "streaming" or "idle" for a bridge whose agent has a driver instance
// bound; 0 when it has none, which is the one bridge-specific way to be
// silent with everything else apparently healthy (driver not installed, or
// more bridges than device nodes).
int BridgeAgentSource(const wchar_t* name, wchar_t* out, size_t cch);

// Dropped periods for one bridge, plus the rate it is running at.
int BridgeAgentDropouts(const wchar_t* name, int* r_starved, int* r_periods,
                        int* c_starved, int* c_periods, int* rate);

// The clock servo's state for a bridge's direct hardware route. Returns 0
// when that bridge has no such route.
int BridgeAgentClock(const wchar_t* name, wchar_t* hw_key, size_t kcch,
                     int* ppm, int* dev_ppm, int* cushion);

// Audio threads of the hub service's own module - the bridge agents' - that
// run without MMCSS right now, from the bridge status block; 0 when no
// service publishes one. The hub's threads are counted in its own status.
int BridgeServiceThreadsNotRealtime(void);

// The whole row the service publishes for this bridge
// (emusbk_bridge_status.h), for its settings page. 1 = an agent serves it;
// *out zeroed otherwise.
struct EmusbkBridgeStatusRow;
int BridgeAgentStatusRow(const wchar_t* name, struct EmusbkBridgeStatusRow* out);

// One direction of a bridge - its speaker (capture 0) or its mic (1) - as
// its settings page shows it. 0 = no such active endpoint (*out zeroed).
typedef struct {
    int           present;     /* the endpoint exists and is active */
    unsigned long cfg_rate;    /* Windows' Default format (Sound settings), 0 = unread */
    int           cfg_bits;    /* its valid bits */
    int           cfg_ch;
    unsigned long run_rate;    /* streaming at now, as the agent sees it; 0 = not */
    int           exclusive;   /* a program holds the endpoint exclusively */
    int           mode_known;  /* `exclusive` is an answer: 0 = shared OR not known */
    int           n_sess;
    BridgeSession sess[BR_MAX_SESSIONS];
} BridgeEndpointInfo;
int BridgeEndpointProbe(const wchar_t* bridge_name, int capture, BridgeEndpointInfo* out);

#endif // EMUSBK_PANEL_BRIDGE_H
