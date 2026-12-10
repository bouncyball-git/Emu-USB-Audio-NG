// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_spdif_watcher.h — background poller for the 0404's S/PDIF input.
//
// What it does:
//   Polls EU 14 selector 0x01 (detected input rate, uint32 LE Hz) and
//   EU 12 selector 0x03 byte[0] (the box's own rate-id) every 250 ms via
//   the same EMUSBK_IOCTL_CONTROL_TRANSFER plumbing the panel uses, and
//   derives lock from the two with EmuSpdifLocked (engine/
//   emusbk_contract.h) - there is no lock bit on this hardware. It keeps
//   no readable snapshot (the settings page reads the hub service's box
//   status block instead).
//
//   When auto-sync is enabled and the detected rate has been stable for
//   3 consecutive reads AND the box is not locked to it, the
//   watcher fires a callback the driver can use to
//   issue SET_CUR(EU 12 sel 0x03) with the matching rate-id and trigger
//   an ASIO reset request to the host.
//
// Lifecycle:
//   Owned by EmuAsioDriver. Constructed once in EmuAsioDriver's ctor
//   (only on devices where m_supports_multi_clock is true), started and
//   stopped by RefreshSpdifWatcherRunState as the channel mode changes
//   (4-ch is what exposes S/PDIF), destroyed with the driver.
//   Safe to start/stop repeatedly.
//
// Why a separate file:
//   Keeps the threading and control-transfer plumbing isolated from the
//   1k+ ASIO-protocol surface in emusbk_asio.cpp; makes the watcher
//   testable in isolation if we ever want to.

#pragma once

#include <windows.h>
#include <stdint.h>

struct EmusbkEngine;   // forward — engine is needed only for its handle helper

// Opaque to the rest of the driver. Definition in the .cpp.
struct SpdifWatcher;

// Callback fired when the watcher decides the device rate-id should be
// updated to track a new S/PDIF input rate. The callback is invoked on
// the watcher's worker thread, not the UI thread — implementations
// should marshal back to the panel/driver as needed (the driver's
// implementation does its SET_CUR + asioMessage(kAsioResetRequest) on
// the worker thread directly, since both paths are thread-safe).
//
// `new_rate_id` is in the standard ALSA EMU_QUIRK_SR_* range:
// 0=44.1, 1=48, 2=88.2, 3=96, 4=176.4, 5=192. `new_rate_hz` is the
// actual rate (44100 / 48000 / etc.) for logging.
typedef void (*SpdifAutoSyncCb)(void* user_data,
                                int   new_rate_id,
                                uint32_t new_rate_hz);

// Callback fired when the digital input has read ABSENT for three
// consecutive polls (~750 ms). Fired ONCE per outage - it re-arms only
// after a signal is seen again - and, like the auto-sync callback, it
// runs on the watcher's worker thread.
//
// This exists because selecting External clock with no valid input is
// NOT RECOVERABLE IN SOFTWARE on this hardware. The device stops its
// S/PDIF transmitter and keeps it stopped through 2-channel playback,
// 4-channel playback, idle, and setting the source back to Internal;
// only a physical power cycle restores it. Measured twice. So the
// driver has to leave External the moment the signal goes, rather than
// discovering afterwards that it cannot get back.
//
// Note it also fires when a signal was NEVER present - three polls after
// Start is enough. That is deliberate: a persisted "External" setting
// with the cable unplugged is exactly the state we must not sit in.
typedef void (*SpdifSignalLostCb)(void* user_data);

// Construct a watcher bound to a device-interface path (the same
// `\\?\USB#VID_041E...` string the driver uses to CreateFileW). The
// watcher opens its own HANDLE on Start() and closes it on Stop() so
// the driver doesn't have to share its engine's handle.
SpdifWatcher* SpdifWatcher_Create(const wchar_t* device_path);
void          SpdifWatcher_Destroy(SpdifWatcher* w);

// Start / stop the polling thread. Idempotent.
void SpdifWatcher_Start(SpdifWatcher* w);
void SpdifWatcher_Stop(SpdifWatcher* w);

// Toggle auto-sync. When ON, the watcher will fire its callback when
// the detected rate is stable for 3 consecutive reads AND differs from
// the rate the driver last committed. Default: OFF.
void SpdifWatcher_SetAutoSync(SpdifWatcher* w, int on);


// Wire the auto-sync callback. Must be set before Start() if you want
// the watcher to fire it.
void SpdifWatcher_SetCallback(SpdifWatcher* w, SpdifAutoSyncCb cb, void* user_data);

// Wire the signal-lost callback. Independent of auto-sync: this one
// fires whether or not auto-sync is enabled, because it guards the
// hardware rather than tracking a rate.
void SpdifWatcher_SetSignalLostCallback(SpdifWatcher* w,
                                        SpdifSignalLostCb cb,
                                        void* user_data);

// Directly issue SET_CUR(EU 12, sel 0x03, rate_id) on the device using
// the watcher's open handle. `rate_id` must be 0..5 (44.1/48/88.2/96/
// 176.4/192). Returns 1 on success, 0 on failure (handle closed,
// STALL, etc.). Used by the driver's auto-sync callback to make an idle
// box re-lock without needing the engine to re-open. (The page's one-shot
// on External used it too until suite split 5b; the hub service sends that
// now.) Safe to call from any thread.
int SpdifWatcher_SetDeviceRateId(SpdifWatcher* w, int rate_id);
