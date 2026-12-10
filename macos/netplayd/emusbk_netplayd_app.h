// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_app.h — the Netplay program's own parts on the Mac,
// apart from emusbk_netplayd.h (the device backend, which hubd and the
// panel build too): the session side's face to the app
// (emusbk_netplayd.c) and the configuration (emusbk_netplayd_cfg.c). The
// app itself - the menu bar item, its menu, dialogs and panel - is Swift
// (macos/netplay/), over these calls.
//
// THE WINDOWS NETPLAY'S INTERFACE (windows/netplayd/emusbk_netplayd_app.h)
// call for call; the differences are the Mac's: UTF-8 paths and text, a
// callback where Windows posts a window message, and a file for the
// registry key.
//
// Owner, 2026-12-06: the Netplay only listens - it never calls out - and a
// computer connects only when its address is on the ALLOWED LIST, edited
// from the menu bar item's menu and kept in the configuration. This
// computer always may.
#pragma once

#include "emusbk_netplayd.h"
#include "../../net/emusbk_netallow.h"
#include "../../net/emusbk_netplay_id.h"

#ifdef __cplusplus
extern "C" {
#endif

// One allowed entry: an address (mask all ones) or a network - the shared
// rule's (net/emusbk_netallow.h), which a hub's listening Vauxes use too.
typedef EmuNetAllow NpNet;
#define NP_ALLOWED_MAX  EMUNET_ALLOWED_MAX

// ---- the session side (emusbk_netplayd.c) ----------------------------------

// The log file, appended to; NULL or "" = none. Before NpServerStart.
void   NpLogOpen(const char* path);
// One line to the log (NpLog's, for Swift: it cannot call a C variadic).
void   NpLogLine(const char* line);
// The locks and the session's start state. Once, first.
void   NpInit(void);
// Called (on a session thread) when an address not on the list knocks -
// once, then again only 10 minutes later. Windows posts the tray a
// message; the app hops to its main queue.
typedef void (*NpRefusedFn)(void* ctx, EmuNetU32 ip);
// Listen on `port` and start the threads; a port that is taken is tried
// again for `wait_ms` (an earlier Netplay still letting go of it). 0 =
// listening; else the port is in use. Again after NpServerStop, on another
// port.
int    NpServerStart(EmuNetU16 port, unsigned wait_ms, unsigned drop_pct, NpRefusedFn refused,
                     void* ctx);
// Stop the threads and close the sockets. 1 = stopped. 0 = a thread would
// not stop (bounded join): it keeps what it uses, nothing is freed, and
// the Netplay must not listen again in this run.
int    NpServerStop(void);
// The end of the network, once, as the program leaves.
void   NpServerShutdown(void);

// The allowed list the session code checks, replaced whole. A session
// whose address leaves it is ended.
void   NpAllowedSet(const NpNet* list, int n);
int    NpAllowedGet(NpNet* list, int max);
// Addresses refused in the last 10 minutes and still not allowed, newest
// first: the menu's "Allow <address>".
int    NpRefusedGet(EmuNetU32* ips, int max);

typedef struct {
    int       active;      // a client holds the session
    EmuNetU32 peer;        // ...its address
    int       out_on;      // it plays to this computer's output
    int       in_on;       // this computer's input goes to it
    // Each open stream, for the panel: the stream's format, the device's
    // rate and mode (shared: Core Audio converts), the device's name.
    EmuNetU32 out_rate, out_dev_rate;
    unsigned  out_bits;
    int       out_exclusive, out_paced;
    char      out_name[EMUNET_NAME_MAX];
    EmuNetU32 in_rate, in_dev_rate;
    unsigned  in_bits;
    int       in_exclusive;
    char      in_name[EMUNET_NAME_MAX];
} NpState;
void   NpStateGet(NpState* s);

// The two strips, as the mixer's (owner, 2026-12-06): OUT on what this
// computer plays, IN on its input before it is sent. Fader (centi-dB,
// EMUSBK_STRIP_GAIN_MIN = -inf .. +6 dB), balance (-100..+100), mute,
// mono and its source (EMUSBK_MONO_*), the hub's rules
// (model/emusbk_strip_dsp.h). Dim is the mixer master's: it MOVES the
// fader to EMUSBK_MASTER_DIM_CDB and back, so the audio never sees it.
// At unity - 0 dB, centre, nothing pressed - the samples pass bit for bit.
#define NP_STRIP_OUT  0
#define NP_STRIP_IN   1
typedef struct {
    long gain_cdb;
    long pan;
    long mute;
    long dim;
    long dim_prev_cdb;      // the fader before dim took it down
    long mono;
    long mono_src;
} NpStripCfg;
void   NpStripSet(int which, const NpStripCfg* c);   // what the audio applies; dim not read

// The meters: each strip's peak per channel since the last call, in
// centi-dBFS after the strip and before the int32 clamp
// (EMUSBK_PEAK_SILENT = nothing), and whether the clamp was needed. Reset
// by the call. Measured only between NpMetersEnable(1) and
// NpMetersEnable(0) - while the panel is open (owner, 2026-12-06); off,
// the audio paths do not look at the samples for them.
void   NpMetersEnable(int on);
void   NpPeaksTake(int which, long cdb[2], int clip[2]);

// ---- the configuration (emusbk_netplayd_cfg.c) ------------------------------
// ~/Library/Application Support/emusbk Netplay/netplay.ini - its own file,
// apart from the suite's settings.ini: the Netplay is installed on Macs
// without the suite, and removing the suite must not take its list with
// it. Lines of "Name = value"; the names are the Windows registry
// values'. The file, the login item and the port lock are named in
// net/emusbk_netplay_id.h: the hub reads them too (its port yields to
// ours).
unsigned NpCfgPort(void);                    // the stored port, or the default
int      NpCfgSetPort(unsigned port);        // 1 = saved
int      NpCfgLoadAllowed(NpNet* list, int max);
int      NpCfgSaveAllowed(const NpNet* list, int n);   // 1 = saved
void     NpCfgStrip(int which, NpStripCfg* out);   // absent = unity, centre, nothing pressed
int      NpCfgSetStrip(int which, const NpStripCfg* c);   // 1 = saved
// "Start at login": a LaunchAgent in ~/Library/LaunchAgents that starts
// `exe` (this copy, by its full path), as Windows' Run value.
int      NpCfgRunAtLogon(void);              // the agent exists
int      NpCfgSetRunAtLogon(int on, const char* exe);   // 1 = done
// The agent starts THIS copy (`exe`): an uninstall removes only its own.
int      NpCfgRunAtLogonIs(const char* exe);
// The directory everything lives in (made if missing), and the log's path.
const char* NpCfgDir(void);
// "192.168.1.20" or "192.168.1.0/24" (spaces around it ignored). 1 = valid.
int      NpParseNet(const char* s, NpNet* out);
void     NpFormatNet(const NpNet* n, char* out, size_t cap);
void     NpFormatIp(EmuNetU32 ip, char* out, size_t cap);

// One Netplay per port, as Windows' named mutex: an flock on the port's
// lock file, held while this Netplay listens there. The hub looks for it
// too (EmuNetplayHolds). 1 = this process holds it now (`*fd` >= 0); 0 =
// another Netplay holds it.
int      NpPortLock(unsigned port, int* fd);
void     NpPortUnlock(int fd);

#ifdef __cplusplus
}
#endif
