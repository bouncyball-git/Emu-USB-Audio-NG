// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_version.h
//
// Single source of truth for emusbk suite version numbers. Included from
// the ASIO DLL (.cpp + .rc), and reserved for future kernel-side use to
// gate the IOCTL ABI.
//
// VERSIONING POLICY
// -----------------
// emusbk_usb.sys (kernel) and emusbk_asio.dll (user-mode) are versioned
// INDEPENDENTLY. Bump only what changed:
//
//   - Kernel `DriverVer` lives in emusbk_usb.inf + emusbk_sys.vcxproj. It is
//     what Windows PnP uses to pick the "newer driver" when multiple INFs
//     match the same hardware ID. Bump when emusbk_usb.sys, the INF model
//     section, or any in-driver behavior changes.
//
//   - EMUSBK_ASIO_VERSION_* (this file) controls the ASIO DLL's Win32
//     VS_VERSION_INFO resource and the About-tab string. Bump when the
//     DLL changes — UI fixes, ASIO callback wiring, etc.
//
//   - EMUSBK_ABI_VERSION is the kernel<->user-mode contract version
//     (IOCTL surface + shared-memory layout). It bumps ONLY when the
//     two sides need to recompile in lockstep. The DLL is expected to
//     query the kernel's ABI on first open via IOCTL_EMUSBK_GET_ABI
//     (not yet implemented — reserved) and refuse to load on mismatch
//     with a clear "DLL expects ABI N, kernel reports ABI M" message.
//     This protects users from "I updated only the DLL, now nothing
//     works" failure modes.
//
// DATES. Every binary of the suite carries the date its version number was
// set, and that date moves ONLY with the number: a rebuild of the same
// version is the same file, byte for byte, so nothing may stamp the build
// clock (no __DATE__ / __TIME__). The user-mode binaries and the suite take
// theirs from the *_VERSION_DATE beside their number here, so a bump edits
// THREE lines: REV, STR and DATE. The two drivers' date is their INF
// DriverVer date (DateStamp in the vcxproj - by hand for the transport, by
// kernel/bridge/stamp.ps1 for the bridge, which keeps it unless the build
// number moves), and the panel's About page reads it from the installed
// driver. The panel shows every one of these in its About "Date" column.
//
// rc.exe is a minimal preprocessor — only #include / #define / simple
// integer arithmetic. Do not put C/C++ syntax beyond that here.

#ifndef EMUSBK_VERSION_H
#define EMUSBK_VERSION_H

// ---------------------------------------------------------------------
// ABI version (kernel <-> ASIO DLL contract)
// ---------------------------------------------------------------------
#define EMUSBK_ABI_VERSION 1

// ---------------------------------------------------------------------
// emusbk_usb.sys (kernel driver) version
//
// MUST stay in sync with the DriverVer line in emusbk_usb.inf and the
// <TimeStamp> elements in emusbk_sys.vcxproj. Those two are what
// Windows PnP uses for "newer driver wins"; this header is what gets
// stamped into emusbk_usb.sys's PE version resource and what DbgPrint
// emits at DriverEntry time.
// ---------------------------------------------------------------------
#define EMUSBK_SYS_VERSION_MAJOR 1
#define EMUSBK_SYS_VERSION_MINOR 0
#define EMUSBK_SYS_VERSION_BUILD 0
#define EMUSBK_SYS_VERSION_REV   24

#define EMUSBK_SYS_VERSION_STR   "1.0.0.24"
#define EMUSBK_SYS_VERSION_COMMA EMUSBK_SYS_VERSION_MAJOR,EMUSBK_SYS_VERSION_MINOR,EMUSBK_SYS_VERSION_BUILD,EMUSBK_SYS_VERSION_REV

// ---------------------------------------------------------------------
// ASIO DLL version (independent of kernel DriverVer)
// ---------------------------------------------------------------------
#define EMUSBK_ASIO_VERSION_MAJOR 1
#define EMUSBK_ASIO_VERSION_MINOR 0
#define EMUSBK_ASIO_VERSION_BUILD 2
#define EMUSBK_ASIO_VERSION_REV   155

// String form for About-tab + VS_VERSION_INFO StringFileInfo block.
#define EMUSBK_ASIO_VERSION_STR   "1.0.2.155"
#define EMUSBK_ASIO_VERSION_DATE  "2026-12-10"   // the day this number was set

// Comma form for VS_VERSION_INFO FILEVERSION / PRODUCTVERSION.
#define EMUSBK_ASIO_VERSION_COMMA EMUSBK_ASIO_VERSION_MAJOR,EMUSBK_ASIO_VERSION_MINOR,EMUSBK_ASIO_VERSION_BUILD,EMUSBK_ASIO_VERSION_REV

// ---------------------------------------------------------------------
// emusbk_panel.exe version
//
// Versioned separately from the DLL: the panel is replaceable on its own
// and a UI-only change should not imply the audio path moved. It was
// previously a hardcoded string in emusbk_panel.rc with no
// VS_VERSION_INFO resource at all, so Explorer showed the exe as
// version-less — awkward for the planned installer and signing work.
// ---------------------------------------------------------------------
#define EMUSBK_PANEL_VERSION_MAJOR 1
#define EMUSBK_PANEL_VERSION_MINOR 0
#define EMUSBK_PANEL_VERSION_BUILD 3
#define EMUSBK_PANEL_VERSION_REV   158

#define EMUSBK_PANEL_VERSION_STR   "1.0.3.158"
#define EMUSBK_PANEL_VERSION_DATE  "2026-12-11"  // the day this number was set
#define EMUSBK_PANEL_VERSION_COMMA EMUSBK_PANEL_VERSION_MAJOR,EMUSBK_PANEL_VERSION_MINOR,EMUSBK_PANEL_VERSION_BUILD,EMUSBK_PANEL_VERSION_REV

// ---------------------------------------------------------------------
// emusbk_bridgedev.exe version
//
// Versioned separately from the panel even though the two are built and
// deployed together, for the same reason the panel is versioned
// separately from the DLL: the number should say when THIS BINARY
// changed. The helper changes about once a year - it creates, removes
// and renames bridge device nodes and nothing else - so tying it to the
// panel would march it through a hundred revisions it had no part in,
// and the About page would then be unable to answer the one question it
// is there for ("is the deployed helper the one I think it is?").
//
// Bump this when emusbk_bridgedev.c changes, or when the binary changes
// for any other reason that ships - its resource or the flag profile.
// 1.0.0.2 (2026-09-05): stripped prod build, debug flag in the resource.
// 1.0.0.4 (2026-09-18): a rename whose node restart Windows DEFERRED to a
//                       reboot now fails and says so - the driver keeps the
//                       old name, so that bridge would carry no audio.
// 1.0.0.5 (2026-09-18): a failed create reports the REAL error: the cleanup
//                       Remove is SetupAPI too and was clearing it first.
// 1.0.0.6 (2026-09-18): a failed create also lists the driver candidates and
//                       names the SCM trap behind error 2; `create <name>
//                       --no-install` registers a node without installing.
// ---------------------------------------------------------------------
#define EMUSBK_BRIDGEDEV_VERSION_MAJOR 1
#define EMUSBK_BRIDGEDEV_VERSION_MINOR 0
#define EMUSBK_BRIDGEDEV_VERSION_BUILD 0
#define EMUSBK_BRIDGEDEV_VERSION_REV   7

#define EMUSBK_BRIDGEDEV_VERSION_STR   "1.0.0.7"
#define EMUSBK_BRIDGEDEV_VERSION_DATE  "2026-10-24"  // the day this number was set
#define EMUSBK_BRIDGEDEV_VERSION_COMMA EMUSBK_BRIDGEDEV_VERSION_MAJOR,EMUSBK_BRIDGEDEV_VERSION_MINOR,EMUSBK_BRIDGEDEV_VERSION_BUILD,EMUSBK_BRIDGEDEV_VERSION_REV

// ---------------------------------------------------------------------
// emusbk_hubd.exe version — the routing hub's own process
// (docs/windows-hubd-plan.md). Built and deployed with the panel, versioned
// on its own for the reason bridgedev is: the number says when THIS binary
// changed. Bump it when emusbk_hubd.c, the units it links
// (emusbk_asio_locate.c, emusbk_process_qos.c, emusbk_bridge_agent.c, the
// model and the engine) or its resource change.
// 1.0.0.1 (2026-09-16): first build - hosts the hub, stops on --stop.
// 1.0.0.2 (2026-09-16): the command pipe and the wake event (step 4).
// 1.0.0.3 (2026-09-17): the bridge agents move in from the panel (step 5).
// 1.0.0.4 (2026-09-17): direct Bridge -> hardware route - a measured floor,
//                       and a dry-out refills in one gap.
// 1.0.0.5 (2026-09-17): links engine/emusbk_boxctl.c (step 6; the box
//                       controls themselves run in the hub, in the DLL).
// 1.0.0.6 (2026-09-17): a bridge's direct route plays the router's 1/2 | 3/4
//                       pair of a four-channel box.
// 1.0.0.7 (2026-09-17): publishes its audio threads running without MMCSS
//                       (step 7); the bridge pumps leave MMCSS on every exit.
// ---------------------------------------------------------------------
#define EMUSBK_HUBD_VERSION_MAJOR 1
#define EMUSBK_HUBD_VERSION_MINOR 0
#define EMUSBK_HUBD_VERSION_BUILD 0
#define EMUSBK_HUBD_VERSION_REV   121

#define EMUSBK_HUBD_VERSION_STR   "1.0.0.121"
#define EMUSBK_HUBD_VERSION_DATE  "2026-12-11"   // the day this number was set
#define EMUSBK_HUBD_VERSION_COMMA EMUSBK_HUBD_VERSION_MAJOR,EMUSBK_HUBD_VERSION_MINOR,EMUSBK_HUBD_VERSION_BUILD,EMUSBK_HUBD_VERSION_REV

// ---------------------------------------------------------------------
// emusbk_asiohelper.exe version — one third-party ASIO driver in a process
// of its own, for a Vaux whose far side is that driver (docs/vaux-plan.md,
// item 9). Built and deployed with the panel and the hub service, which
// start it; its own number for the reason bridgedev has one. Bump it when
// windows/asiohelper/emusbk_asiohelper.cpp, emusbk_asio_ipc.h (the hub's
// client must be rebuilt with it) or its resource change.
// 1.0.0.1 (2026-12-08): first build - --serve (every channel, any pair to
//                       a slot, the rate the source asks) and --probe.
// 1.0.0.2 (2026-12-08): its log, %LOCALAPPDATA%\emusbk\asiohelper.log - why
//                       a helper refused or ended, the driver's messages.
// 1.0.0.3 (2026-12-08): the driver's init() gets no window - the RME driver
//                       subclassed ours with a thunk in the heap, which
//                       Windows will not run (DEP, and CFG), ending the
//                       helper before the first bufferSwitch; a crash and
//                       the first switch are logged.
// 1.0.0.4 (2026-12-08): ONE helper per driver on the desktop: a second
//                       (the audio service's and the Netplay's) waits 2 s
//                       and refuses - RME's multi-client driver let both in
//                       at different rates; a negative channel count from a
//                       driver counts as none (it had indexed the format
//                       table before its start); built beside the Netplay.
// 1.0.0.7 (2026-12-10): static analysis clean - one size_t channel count
//                       for the buffer tables and the loop that fills
//                       them; a failed CoInitialize refuses (probe and
//                       serve) instead of going on without COM.
// ---------------------------------------------------------------------
#define EMUSBK_ASIOHELPER_VERSION_MAJOR 1
#define EMUSBK_ASIOHELPER_VERSION_MINOR 0
#define EMUSBK_ASIOHELPER_VERSION_BUILD 0
#define EMUSBK_ASIOHELPER_VERSION_REV   7

#define EMUSBK_ASIOHELPER_VERSION_STR   "1.0.0.7"
#define EMUSBK_ASIOHELPER_VERSION_DATE  "2026-12-10"   // the day this number was set
#define EMUSBK_ASIOHELPER_VERSION_COMMA EMUSBK_ASIOHELPER_VERSION_MAJOR,EMUSBK_ASIOHELPER_VERSION_MINOR,EMUSBK_ASIOHELPER_VERSION_BUILD,EMUSBK_ASIOHELPER_VERSION_REV

// ---------------------------------------------------------------------
// emusbk_netplayd.exe version — the Netplay (docs/vaux-plan.md), the
// program on the OTHER machine that is a Vaux's far side. Its file, its sources and these macros share the
// netplayd stem. Its own number: it ships apart from the suite. Bump it
// when windows/netplayd/, net/ or the hub units it links (the servo, the
// resamplers) change.
// 1.0.0.1 (2026-10-30): stage 1 - console, Windows audio, RTP over UDP
//                       with the TCP control channel and the jumbo probe.
// 1.0.0.2 (2026-11-24): protocol 2 - inputs, sent back over RTP; every
//                       device listed shared AND exclusive.
// 1.0.0.3 (2026-11-24): while one client plays, another may say HELLO and
//                       list the endpoints (the panel's Find); only OPEN
//                       is refused busy.
// 1.0.0.4 (2026-12-05): OPEN's PACED flag - the client follows this
//                       device's clock, so an output plays as it came: no
//                       servo, no converter, bit-exact.
// 1.0.0.5 (2026-12-05): renamed emusbk_netplay.exe, "emusbk Netplay".
// 1.0.0.6 (2026-12-06): in the notification area, no console - its menu,
//                       the allowed list (a computer not on it is refused
//                       EMUNET_E_NOT_ALLOWED), the port, Start with
//                       Windows, the log in %LOCALAPPDATA%\emusbk.
// 1.0.0.7 (2026-12-06): the file is emusbk_netplayd.exe again (owner).
// 1.0.0.8 (2026-12-06): an amber icon of its own; Apply on both dialogs;
//                       a new port is taken in place (no restart), and one
//                       in use leaves it where it was (owner).
// 1.0.0.9 (2026-12-06): its own setup (windows/installer/netplay.iss):
//                       --quit and --autostart on|off for it; a setup's
//                       Restart Manager closes it as its Quit does.
// 1.0.0.10 (2026-12-06): the icon's left click opens a panel - each
//                       stream's rate, bit depth, device rate, mode and
//                       device; stereo meters both ways; an output volume
//                       (0 dB = the samples untouched), saved (owner).
// 1.0.0.11 (2026-12-06): the panel's volume becomes two mixer strips, Out
//                       and In - vertical meters, the mixer's fader,
//                       balance knob, M D and Mono (owner); the hub's
//                       strip rules shared as model/emusbk_strip_dsp.h;
//                       unity = bit for bit; the old Volume moves into
//                       the Out strip.
// 1.0.0.12 (2026-12-06): the allowed list's rules shared with the hub's
//                       listening Vauxes (net/emusbk_netallow.h); no change
//                       in what it allows.
// 1.0.0.13 (2026-12-07): its registry names and port mutex named in
//                       net/emusbk_netplay_id.h, where the hub reads them
//                       (its listening port yields to the Netplay's 47000);
//                       no change in what the Netplay does.
// 1.0.0.14 (2026-12-07): its OS words moved to net/ (EmuNetOsString), where
//                       the hub says the same; it sends what it sent.
// 1.0.0.15 (2026-12-07): its refusal and stop reasons say "the Netplay",
//                       not "the Player".
// 1.0.0.16 (2026-12-08): a double-click resets the fader and centres the
//                       knob, as the Mac's and the panel's mixer do; the
//                       right click keeps only Mono's source list.
// 1.0.0.17 (2026-12-08): a third-party ASIO driver as its device, any
//                       stereo pair each way, hosted by emusbk_asiohelper.exe
//                       beside it (the audio service's client); the drivers'
//                       pairs listed from a cache a thread refreshes; the
//                       tray's panel says "ASIO" for the mode.
// 1.0.0.19 (2026-12-10, audit 3 N2): a capture thread that did not stop
//                       keeps the input's packet state; no input opens
//                       over it until the Netplay restarts (Windows and Mac).
// 1.0.0.20 (2026-12-10, audit 3 N3): --quit with no Netplay running exits
//                       0 (none left), not 1 (Windows).
// 1.0.0.21 (2026-12-10, audit 3 A1): a third-party ASIO driver's pair just
//                       closed is not reopened in the same slot until the
//                       helper's switch count moves (Windows).
// 1.0.0.22 (2026-12-10, macos-plan item 5): exclusive (hog) mode on the
//                       Mac - each device listed twice, as on Windows (Mac).
// 1.0.0.23 (2026-12-10): asks for the microphone at launch, and an input is
//                       refused at once until it is allowed - it waited in
//                       Core Audio for the user's answer, 27 minutes once (Mac).
// 1.0.0.24 (2026-12-10): with no access, a real open on a thread of its own
//                       gets macOS to ask (a rebuilt program reads "denied"
//                       from its old entry and is never asked otherwise) (Mac).
// 1.0.0.25 (2026-12-10): the probe gone again - an input opens only with
//                       access granted; the app asks at launch (Mac).
// 1.0.0.26 (2026-12-11): a real open on a thread of its own, once a run,
//                       gets macOS to ask; signed with the local certificate
//                       (this Mac only) the answer is kept (Mac).
// 1.0.0.27 (2026-12-11): the probe timed - back at once, the answer is stored
//                       and inputs open (Mac).
// ---------------------------------------------------------------------
#define EMUSBK_NETPLAYD_VERSION_MAJOR 1
#define EMUSBK_NETPLAYD_VERSION_MINOR 0
#define EMUSBK_NETPLAYD_VERSION_BUILD 0
#define EMUSBK_NETPLAYD_VERSION_REV   27

#define EMUSBK_NETPLAYD_VERSION_STR   "1.0.0.27"
#define EMUSBK_NETPLAYD_VERSION_DATE  "2026-12-10"   // the day this number was set
#define EMUSBK_NETPLAYD_VERSION_COMMA EMUSBK_NETPLAYD_VERSION_MAJOR,EMUSBK_NETPLAYD_VERSION_MINOR,EMUSBK_NETPLAYD_VERSION_BUILD,EMUSBK_NETPLAYD_VERSION_REV

// The Netplay's own setup (netplay.iss, RETIRED 2026-12-09: the Netplay is
// a component of the suite's setup since, sharing its folder and its ASIO
// helper) had this Inno Setup AppId. Kept, FIXED FOREVER: the suite's
// setup finds an install of it by it and removes it when the Netplay is
// chosen (build-installer.ps1 hands it to emusbk.iss), and the panel's
// About page finds a Netplay that setup installed (emusbk_panel_about.c).
#define EMUSBK_NETPLAYD_APPID         "58AE12B1-16F7-4D15-8D67-864BFB066FC3"

// ---------------------------------------------------------------------
// THE MAC'S PARTS (macos/) - each its own number, as Windows' components:
// their sources are the Mac's, so they never share a Windows number (a
// Windows-only change must not move them, a Mac-only one must). Bump the
// part whose code changed. The Makefile stamps each bundle's Info.plist
// from these (CFBundleShortVersionString = _STR, CFBundleVersion = _REV);
// hubd and the HAL plug-in also log theirs. The Netplay is not here: the
// Mac's is the same program as Windows' (EMUSBK_NETPLAYD_*). The Mac's
// package takes the SUITE's number (below), as Windows' setup does.
// 1.0.0.1 (2026-12-09): each part's first number (owner) - "0.1" typed in
//                       by hand before, the package's too.
// PANEL 1.0.0.2 (2026-12-09): Scan network as Windows' - every accepted
//                       connect asked Find's question (a refusing Netplay
//                       listed), 1,000 connects at once, this Mac on an
//                       interface with a gateway first.
// PANEL 1.0.0.3 (2026-12-09): the Vaux dialog's address row as Windows' -
//                       the address, the port, Find endpoints and Scan
//                       network on one line, as wide as the drop-downs; the
//                       labels' column fixed, so no far side moves them.
// PANEL 1.0.0.4 (2026-12-09): the Vaux dialog's address field as wide as
//                       a network with its bits, not the rest of the row -
//                       the dialog 106 points narrower; no placeholder.
// PANEL 1.0.0.5 (2026-12-09): a Vaux's lists show only what the far side
//                       offers now - a saved choice not offered falls back
//                       to the first item, Apply on (Windows panel
//                       1.0.3.155 the same).
// PANEL 1.0.0.6 (2026-12-09): no status-line note about a dropped choice
//                       (owner) - Apply on says it (Windows 1.0.3.156).
// HUBD 1.0.0.2, PANEL 1.0.0.7 (2026-12-10, audit 3 M2): the firmware start
//                       refuses an aggregate's member (HUBD_FW_START_MEMBER,
//                       appended) and a box an aggregate holds, as Windows'
//                       flasher does; the app says which.
// HAL 1.0.0.2 (2026-12-10, audit 3 H2 H3): a send to hubd from Core Audio's
//                       threads (StartIO's wake, a rate request, the first
//                       hello) holds its own reference to the connection,
//                       which the invalid-connection handler on the
//                       plug-in's queue could release under it; the
//                       semaphores those calls wait on are released.
// HUBD 1.0.0.3, PANEL 1.0.0.8 (2026-12-10, audit 3 S1): the settings
//                       file's key copy refuses a copy onto itself (0, so a
//                       rename's caller does not delete the key), and frees
//                       a destination string only after its copy is made.
// HUBD 1.0.0.4, PANEL 1.0.0.9 (2026-12-10, audit 3 DC): dead code out - the
//                       hub resampler's hist_head (hubd), and
//                       PanelMatrixColHubOwned / PanelMixColor, which no
//                       Swift called (app). Nothing behaves differently.
// HUBD 1.0.0.5, PANEL 1.0.0.10, MIDI 1.0.0.2 (2026-12-10, audit 3 T1 L1): the
//                       IOKit transport's reap cap leaves a request IOKit
//                       never returned ABANDONED - its slot never
//                       re-submitted or freed, the caller's request never
//                       written late (all three link the transport); the
//                       hub's listen port opens no more after one of its
//                       threads leaked (hubd).
// HUBD 1.0.0.6, PANEL 1.0.0.11 (2026-12-10, audit 3 V1 S2 S3): a Vaux whose
//                       agent was leaked starts no second agent while the
//                       first still runs, and comes back once it ends
//                       (hubd); the settings file skips an overlong line
//                       whole and lists any number of subkeys without a
//                       duplicate (both).
// PANEL 1.0.0.12 (2026-12-10, audit 3 on the Mac, plan item 11): the
//                       Router's right-click resets a routed cell as
//                       Windows' does (Mix0, pair 1/2 alone, never the
//                       route); the unused PanelNetStatus* rows are gone
//                       (the Status page's Vaux section is PanelStatusText's).
// PANEL 1.0.0.13 (2026-12-10, plan item 11 on the box): --selftest runs a
//                       Vaux to this Mac's Netplay and a listening Vaux,
//                       and Apply/Restart on the first CONNECTED box.
// HUBD 1.0.0.7 (Windows hubd 1.0.0.120), PANEL 1.0.0.14 (2026-12-10, plan
//                       item 5): a network Vaux's input OPEN is answered
//                       while the agent streams - it waited up to 2 s for the
//                       Player's device open with nothing sent, running the
//                       Player's output dry (an underrun per open). The
//                       self-test checks the output across the input's open.
// HUBD 1.0.0.8, PANEL 1.0.0.15, NETPLAY 1.0.0.22, HAL 1.0.0.3 (2026-12-10,
//                       plan item 5): exclusive (hog) mode in the Core Audio
//                       backend - a Vaux on this Mac's devices (hubd), the
//                       Vaux dialog's list (panel), the Netplay; the plug-in
//                       lists its stream formats at every rate (Core Audio
//                       offered a device only its current one) and takes a
//                       stream format at another rate as a rate change.
// HUBD 1.0.0.9, NETPLAY 1.0.0.23, PANEL 1.0.0.16 (2026-12-10): an input is
//                       opened only with the microphone permission granted -
//                       before the user's answer the open WAITED in Core
//                       Audio (the Netplay's "stall"; hubd's agent for a
//                       Vaux on this Mac's input, for good). --selftest opens
//                       one in hubd.
// HUBD 1.0.0.10-12 (2026-12-10): a rebuilt hubd reads "denied" from
//                       its old entry (System Settings shows it on) and is
//                       never asked again - a real open on a thread of its
//                       own gets the dialog; the agent never waits for it;
//                       once it came back, opens go ahead (a daemon's status
//                       stays "denied" after the user allowed it).
// HUBD 1.0.0.13 (2026-12-10): all of that undone - every Allow given to hubd
//                       was forgotten by its next open, and each asking open
//                       hung its agent: an input opens only with access
//                       granted, and nothing asks.
// HUBD 1.0.0.14 (2026-12-11): signed with a fixed identity on this Mac
//                       (macos/Makefile's local certificate, never the
//                       package); a real open on a thread of its own, ONCE a
//                       run, gets macOS to ask - the answer is now kept.
// HUBD 1.0.0.15 (2026-12-11): AVFoundation in the daemon reads "denied" even
//                       with the answer kept; the probe is timed instead -
//                       back within a second, nothing was asked: inputs open.
// HAL 1.0.0.4 (2026-12-11, audit 3 H1): a region's channel counts are
//                       clamped to the rings' EMU_HAL_MAX_CH lanes where the
//                       plug-in publishes them and where it checks them for
//                       a change, as the ring calls already clamp.
// HUBD 1.0.0.16, PANEL 1.0.0.17 (2026-12-11, audit 3 nit): the model's
//                       routing keys give the empty key for a negative row
//                       or column, as for one past the last (both link the
//                       model). HUBD also (audit 3 M1): a box on External
//                       clock is opened at its locked S/PDIF rate, and the
//                       mixer bus follows it once it has held, as on
//                       Windows - the box status block those read is the
//                       Mac service's too.
// PANEL 1.0.0.18 (2026-12-11, audit 3, the Swift read): Identify refuses a
//                       second run while one speaks, as Windows does; a C
//                       struct's char array is read no further than its
//                       own size; the latency columns sum Core Audio's
//                       readings without a UInt32 overflow trap.
// HUBD 1.0.0.17, PANEL 1.0.0.19 (2026-12-11, audit 3, the C read): HUBD
//                       (MC1, MC2): an aggregate's clock master is worked
//                       out on the main queue, not by its 1 ms thread from
//                       the settings files every tick of the start's hold;
//                       member keys parsed only past a real "hw_". PANEL
//                       (MC3, MC4): Renumber counts a member listed twice
//                       once (a longer Members list overran its plan); a
//                       Router cell's mix is read only inside the matrix.
// ---------------------------------------------------------------------
#define EMUSBK_MAC_HUBD_VERSION_STR    "1.0.0.17"      // emusbk-hubd (macos/hubd)
#define EMUSBK_MAC_HUBD_VERSION_REV    17
#define EMUSBK_MAC_HUBD_VERSION_DATE   "2026-12-11"   // the day this number was set
#define EMUSBK_MAC_PANEL_VERSION_STR   "1.0.0.19"     // E-MU USB.app (macos/app)
#define EMUSBK_MAC_PANEL_VERSION_REV   19
#define EMUSBK_MAC_PANEL_VERSION_DATE  "2026-12-11"
#define EMUSBK_MAC_HAL_VERSION_STR     "1.0.0.4"      // emusbk.driver, the Core Audio plug-in (macos/hal)
#define EMUSBK_MAC_HAL_VERSION_REV     4
#define EMUSBK_MAC_HAL_VERSION_DATE    "2026-12-11"
#define EMUSBK_MAC_MIDI_VERSION_STR    "1.0.0.2"      // emusbk.plugin, the CoreMIDI driver (macos/midi)
#define EMUSBK_MAC_MIDI_VERSION_REV    2
#define EMUSBK_MAC_MIDI_VERSION_DATE   "2026-12-10"

// ---------------------------------------------------------------------
// The SUITE - the packaged installer (windows/installer). Its own number,
// bumped once per installer RELEASE, apart from the components inside it:
// those keep theirs, and the installer's Ready page lists every one of
// them read from the files it carries. Never derived from a component's
// number, because a release that changes only the panel and a release
// that changes only a driver must still be told apart.
//
// RESTARTED at 1.0.0.1 on 2026-10-15 (the owner) after the installer's
// development builds reached 1.0.0.14. Setup only compares it for EQUALITY
// (Repair or "Install version X"), so a machine still holding one of those
// builds is offered this one as an install over it, not refused.
// ---------------------------------------------------------------------
#define EMUSBK_SUITE_VERSION_MAJOR 1
#define EMUSBK_SUITE_VERSION_MINOR 0
#define EMUSBK_SUITE_VERSION_BUILD 0
#define EMUSBK_SUITE_VERSION_REV   15

#define EMUSBK_SUITE_VERSION_STR   "1.0.0.15"
#define EMUSBK_SUITE_VERSION_DATE  "2026-12-11"  // the day this number was set

// The packaged installer's Inno Setup AppId - its identity, FIXED FOREVER:
// a new one would install beside the old suite instead of upgrading it.
// Windows files the install under the uninstall key "{<this>}_is1", and
// its DisplayVersion is the installed suite's version - which is where the
// panel's About page reads it, NOT from EMUSBK_SUITE_VERSION_STR: a panel
// unchanged across releases is not rebuilt (its version moves only with
// its code), so a compiled-in suite number would go stale. A development
// install (install.ps1) records this file's suite number as
// HKLM\SOFTWARE\emusbk\DevSuiteVersion, which the page shows first, as a
// development install; the package's install and uninstall clear it
// (Set-/Clear-EmuDevSuiteVersion in EmuSetup.psm1). One copy:
// installer/build-installer.ps1 hands this to emusbk.iss.
#define EMUSBK_SUITE_APPID         "827E8FF4-1EC3-4F49-99BB-7B415192F471"

// emusbk_bridge.sys version: MAJOR.MINOR.BUILD here, the REVISION from
// kernel/bridge/buildnum.txt, which kernel/bridge/build.ps1 raises ONLY
// WHEN THE BUILT DRIVER CHANGES (owner, 2026-10-15: a version moves when the
// code does): a Release build at the current number whose bytes match
// kernel/bridge/buildhash.txt keeps it. It used to rise on EVERY build
// (1.0.0.128 by then) because pnputil skips the file copy when DriverVer is
// unchanged - which only matters when the bytes differ, and then it moves.
// stamp.ps1 writes 1.0.BUILD.N into the INF DriverVer and into the
// generated kernel/bridge/emubridge_buildnum.h that Resources.rc reads.
#define EMUSBK_BRIDGE_VERSION_MAJOR 1
#define EMUSBK_BRIDGE_VERSION_MINOR 0
#define EMUSBK_BRIDGE_VERSION_BUILD 1

// Wide form, for code that fills the About label at run time. rc.exe's
// preprocessor does not concatenate adjacent string literals inside a
// control's text field (RC2116), so the label cannot be built in the .rc
// — it is set from the panel instead, from this one macro.
// Hidden from rc.exe: token pasting is beyond its minimal preprocessor.
#ifndef RC_INVOKED
#  define EMUSBK_WIDEN2(x) L##x
#  define EMUSBK_WIDEN(x)  EMUSBK_WIDEN2(x)
#  define EMUSBK_PANEL_VERSION_STRW EMUSBK_WIDEN(EMUSBK_PANEL_VERSION_STR)
#  define EMUSBK_ASIO_VERSION_STRW  EMUSBK_WIDEN(EMUSBK_ASIO_VERSION_STR)
#  define EMUSBK_PANEL_VERSION_DATEW EMUSBK_WIDEN(EMUSBK_PANEL_VERSION_DATE)
#endif

#endif // EMUSBK_VERSION_H
