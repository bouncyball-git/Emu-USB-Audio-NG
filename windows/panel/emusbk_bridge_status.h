// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_bridge_status.h — the bridge agents' readouts, published by the
// hub service (emusbk_hubd.exe) for the panel.
//
// docs/windows-hubd-plan.md, step 5. The agents moved out of the panel into
// the service, so the three things the Status pane asked of them in-process
// - where each bridge's audio is (BridgeAgentSource), what it has dropped
// (BridgeAgentDropouts) and its direct hardware route's clock
// (BridgeAgentClock) - are published here once per agent tick, one fixed
// row per agent slot, together with the playback rate the panel's session
// probe compares against the endpoint's configured rate.
//
// Writer: emusbk_bridge_agent.c, on the service's agent tick. Reader:
// emusbk_panel_bridge.c. Same rules as the hub's status block
// (hub/emusbk_hub_status_block.h): one writer, a seqlock `seq` that is odd
// while writing and never restarts from zero, a heartbeat, and a publish
// tick for staleness.
//
// A layout change renames the section (_v2), so an old reader and a new
// writer never agree on a name while disagreeing on a stride.

#ifndef EMUSBK_BRIDGE_STATUS_H
#define EMUSBK_BRIDGE_STATUS_H

#include <windows.h>
#include <string.h>

#include "../../engine/emusbk_limits.h"   // EMUSBK_MAX_BRIDGES

#ifdef __cplusplus
extern "C" {
#endif

// v2 (2026-12-05): the settings page's fields appended to the row.
#define EMUSBK_BRIDGE_STATUS_MAP_NAME  "Local\\emusbk_bridge_status_v2"
#define EMUSBK_BRIDGE_STATUS_MAGIC     0x53524245L     // "EBRS"
// Older than this and the readouts are not believed (the service is stuck
// or gone); the agent tick is 750 ms.
#define EMUSBK_BRIDGE_STATUS_STALE_MS  5000u

typedef struct EmusbkBridgeStatusRow {
    WCHAR name[80];          // the bridge this agent serves; empty = free row
    LONG  bound;             // a driver instance is bound to it
    LONG  render_rate;       // Windows is playing into it: that rate, else 0
    LONG  capture_rate;      // Windows is recording from it: that rate, else 0
    // Dropped and delivered periods since the current stream in each
    // direction started (the agent's per-stream baseline already applied).
    LONG  r_starved, r_periods;
    LONG  c_starved, c_periods;
    // Its direct hardware route, when it has one.
    LONG  has_clock;
    WCHAR clock_hw_key[32];
    LONG  clock_ppm;         // trim applied to the endpoint's clock
    LONG  clock_dev_ppm;     // the device's measured rate offset
    LONG  clock_cushion;     // ring backlog the servo holds, frames
    // (v2) For the bridge's settings page (emusbk_panel_bridgeset.c).
    LONG  play_ovr_ms;       // the playback buffer its agent applies, 0 = Auto
    LONG  rec_ovr_ms;        // the recording buffer its agent applies, 0 = Auto
    LONG  render_period;     // frames Windows writes at a time, 0 = not playing
    LONG  cap_target;        // backlog the mic's servo holds, frames; 0 = not measured yet
    LONG  cap_src_rate;      // what feeds the mic runs at, 0 = nothing / not recording
} EmusbkBridgeStatusRow;

typedef struct EmusbkBridgeStatusBlock {
    volatile LONG seq;       // seqlock: odd while the service writes
    LONG      magic;         // EMUSBK_BRIDGE_STATUS_MAGIC once published
    LONG      publisher_pid;
    LONG      heartbeat;     // publishes since that service started, from 1
    LONG      n_rows;        // EMUSBK_MAX_BRIDGES as the writer knew it
    LONG      row_size;      // sizeof(EmusbkBridgeStatusRow) as the writer knew it
    // Audio threads of the BRIDGE AGENTS (their pumps and their hardware
    // routes) running without MMCSS right now - the hub's own threads, in
    // the same service since the suite's split, are counted in the hub's
    // status block instead (EmusbkHubStatus::audio_threads_not_rt). Was reserved[0]: same size,
    // same offsets, and an older service wrote it as zero.
    LONG      audio_threads_not_rt;
    LONG      reserved;
    ULONGLONG publish_tick_ms;
    EmusbkBridgeStatusRow row[EMUSBK_MAX_BRIDGES];
} EmusbkBridgeStatusBlock;

// A consistent copy of the block, if a service published one recently.
// 1 = *out holds it; 0 = no service, an incompatible build, a stale block,
// or the writer was mid-copy on every attempt (then *out is unspecified).
static __inline int EmusbkBridgeStatusRead(EmusbkBridgeStatusBlock* out) {
    int ok = 0, attempt;
    HANDLE map = OpenFileMappingA(FILE_MAP_READ, FALSE, EMUSBK_BRIDGE_STATUS_MAP_NAME);
    if (!map) return 0;
    const EmusbkBridgeStatusBlock* b = (const EmusbkBridgeStatusBlock*)
        MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(EmusbkBridgeStatusBlock));
    if (!b) {
        CloseHandle(map);
        return 0;
    }
    for (attempt = 0; attempt < 8; attempt++) {
        const LONG s1 = b->seq;
        if (s1 & 1) {                          // mid-publish: a memcpy long
            Sleep(1);
            continue;
        }
        memcpy(out, b, sizeof(*out));
        if (b->seq != s1) continue;            // moved under us: torn
        ok = out->magic == EMUSBK_BRIDGE_STATUS_MAGIC &&
             out->n_rows == (LONG)EMUSBK_MAX_BRIDGES &&
             out->row_size == (LONG)sizeof(EmusbkBridgeStatusRow) &&
             GetTickCount64() - out->publish_tick_ms <= EMUSBK_BRIDGE_STATUS_STALE_MS;
        break;
    }
    UnmapViewOfFile((LPVOID)b);
    CloseHandle(map);
    if (ok) {
        // Shared memory: terminate every string before anyone reads it.
        for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
            out->row[i].name[_countof(out->row[i].name) - 1] = L'\0';
            out->row[i].clock_hw_key[_countof(out->row[i].clock_hw_key) - 1] = L'\0';
        }
    }
    return ok;
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_BRIDGE_STATUS_H
