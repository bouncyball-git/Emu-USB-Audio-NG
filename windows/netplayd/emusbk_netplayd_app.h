// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_app.h — the Netplay program's own parts on Windows,
// apart from emusbk_netplayd.h (the device backend, which the hub service
// and the panel include too): the session side's face to the tray
// (emusbk_netplayd.c), the configuration (emusbk_netplayd_cfg.c) and the
// tray itself (emusbk_netplayd_tray.c).
//
// Owner, 2026-12-06: the Netplay only listens - it never calls out - and a
// computer connects only when its address is on the ALLOWED LIST, edited
// from the tray icon's menu and kept in the configuration. This computer
// always may.
#pragma once

#include <windows.h>
#include "emusbk_netplayd.h"
#include "../../net/emusbk_netallow.h"
#include "../../net/emusbk_netplay_id.h"

// One allowed entry: an address (mask all ones) or a network - the shared
// rule's (net/emusbk_netallow.h), which a hub's listening Vauxes use too.
typedef EmuNetAllow NpNet;
#define NP_ALLOWED_MAX  EMUNET_ALLOWED_MAX

// ---- the session side (emusbk_netplayd.c) ----------------------------------

// The log file, appended to; NULL or "" = none. Before NpServerStart.
void   NpLogOpen(const wchar_t* path);
// The locks and the session's start state. Once, first.
void   NpInit(void);
// Listen on `port` and start the threads; a port that is taken is tried
// again for `wait_ms` (an earlier Netplay still letting go of it). 0 =
// listening; else the port is in use. Again after NpServerStop, on another
// port. `notify_wnd` gets `notify_msg` (lParam = the address) when an
// address not on the list knocks - once, then again only 10 minutes later.
int    NpServerStart(EmuNetU16 port, unsigned wait_ms, unsigned drop_pct, HWND notify_wnd,
                     UINT notify_msg);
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
    // Each open stream, for the tray's panel: the stream's format, the
    // device's rate and mode (shared: Windows converts), the device's name.
    EmuNetU32 out_rate, out_dev_rate;
    unsigned  out_bits;
    unsigned  out_mode;        // EMUNET_MODE_*: shared, exclusive or an ASIO driver
    int       out_paced;
    char      out_name[EMUNET_NAME_MAX];
    EmuNetU32 in_rate, in_dev_rate;
    unsigned  in_bits;
    unsigned  in_mode;         // EMUNET_MODE_*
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
// HKCU\Software\emusbk Netplay - its own key, apart from the suite's
// (HKCU\Software\emusbk): the Netplay is installed on computers without
// the suite, and a suite uninstall must not take its list with it.
// The key, the port value, the Run value and the port mutex are named in
// net/emusbk_netplay_id.h: the hub reads them too (its port yields to ours).
#define NP_REG_KEY_W     EMUNET_NETPLAY_REG_KEY_W
#define NP_REG_PORT_W    EMUNET_NETPLAY_PORT_W   // DWORD; absent or 0 = EMUNET_DEFAULT_PORT
#define NP_REG_ALLOWED_W L"Allowed"     // REG_MULTI_SZ: "a.b.c.d" or "a.b.c.d/bits"
// The strips: "Out" or "In" + Gain, Pan, Mute, Dim, DimPrev, Mono,
// MonoSrc, each a DWORD holding the signed value. 1.0.0.10's single output
// volume, "Volume" (tenths of a dB down; 0xFFFFFFFF = mute), is read once
// into the Out strip when it has no Gain yet, and deleted at its next save.
#define NP_REG_VOLUME_W  L"Volume"
#define NP_RUN_KEY_W     EMUNET_NETPLAY_RUN_KEY_W
#define NP_RUN_VALUE_W   EMUNET_NETPLAY_RUN_VALUE_W

unsigned NpCfgPort(void);                    // the stored port, or the default
int      NpCfgSetPort(unsigned port);        // 1 = saved
int      NpCfgLoadAllowed(NpNet* list, int max);
int      NpCfgSaveAllowed(const NpNet* list, int n);   // 1 = saved
void     NpCfgStrip(int which, NpStripCfg* out);   // absent = unity, centre, nothing pressed
int      NpCfgSetStrip(int which, const NpStripCfg* c);   // 1 = saved
int      NpCfgRunAtLogon(void);              // the Run value exists
int      NpCfgSetRunAtLogon(int on);         // 1 = done
// "192.168.1.20" or "192.168.1.0/24" (spaces around it ignored). 1 = valid.
int      NpParseNet(const wchar_t* s, NpNet* out);
void     NpFormatNet(const NpNet* n, wchar_t* out, size_t cch);
void     NpFormatIp(EmuNetU32 ip, wchar_t* out, size_t cch);

// ---- the tray's panel (emusbk_netplayd_flyout.c) ----------------------------
// A left click on the icon (owner, 2026-12-06): what it is doing, each
// stream's format and device, stereo meters, the output volume. It closes
// when it loses the focus. The right click keeps the menu.
void     NpFlyoutToggle(HINSTANCE inst, HWND tray_wnd, UINT tray_uid);
// Open it (the keyboard's select on the icon): as the toggle, never closes.
void     NpFlyoutShow(HINSTANCE inst, HWND tray_wnd, UINT tray_uid);
// The tray's one state line (emusbk_netplayd_tray.c): the panel's first.
void     NpTrayStateText(wchar_t* out, size_t cch);
