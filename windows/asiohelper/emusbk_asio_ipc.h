// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio_ipc.h — the shared memory between a Vaux's ASIO client (the
// audio service, emusbk_asio_client.c) and the helper process that hosts one
// third-party ASIO driver (emusbk_asiohelper.cpp). docs/vaux-plan.md, item 9.
//
// WHY A PROCESS: an ASIO driver loads into whatever process opens it. One
// that crashes or hangs must not take every other route down with it, so it
// runs in a helper of its own, one per driver, that the service starts and
// supervises: a crash ends the helper, a hang is caught by the client's
// watchdog and the helper is killed. Either way the Vaux's session fails and
// opens again a few seconds later, as it does for any device.
//
// THE CLOCK is the driver's bufferSwitch. Each one the helper moves one
// buffer through every open slot and sets the TICK event; the client's pump
// wakes on it, tops each output ring up and drains each input ring. Nothing
// here is resampled: the driver runs at the rate the Vaux asked (owner,
// 2026-12-08: the source dictates the driver's rate, never the other way).
//
// THE SLOTS: one per stream, any stereo pair of the driver (owner,
// 2026-12-08), so two Vauxes can share a driver through one helper. A slot is
// a single-producer single-consumer ring of interleaved stereo int32 (24-bit
// data left-justified, as the bus carries it): an output's writer is the
// client and its reader the helper, an input's the other way round. Each
// side moves only its own cursor, published with a full barrier after the
// samples it covers.
//
// One copy of this layout, built into both programs; `version` and `size`
// are checked by the helper, which refuses a mapping it does not know.
#pragma once

#include <windows.h>

#define EMU_ASIO_SHM_MAGIC    0x31534145UL    // "EAS1"
#define EMU_ASIO_SHM_VERSION  2              // 2: `reset` (2026-12-09)

#define EMU_ASIO_MAX_SLOTS    8
#define EMU_ASIO_RING_FRAMES  16384u          // a power of two; > any ASIO buffer
#define EMU_ASIO_RING_MASK    (EMU_ASIO_RING_FRAMES - 1u)
#define EMU_ASIO_DRIVER_MAX   128             // UTF-8, the driver's registry name
#define EMU_ASIO_ERR_MAX      160             // UTF-8

// The helper's state.
enum {
    EMU_ASIO_ST_STARTING = 0,   // loading and opening the driver
    EMU_ASIO_ST_RUNNING  = 1,   // started: bufferSwitch ticks
    EMU_ASIO_ST_FAILED   = 2    // `error` says why; the helper is ending
};

// The helper is told where its mapping is on its command line; its two
// events are named after it.
#define EMU_ASIO_TICK_SUFFIX  L"_tick"        // helper -> client, auto-reset
#define EMU_ASIO_CMD_SUFFIX   L"_cmd"         // client -> helper, auto-reset

typedef struct {
    volatile LONG used;          // client: 1 = a stream; set LAST on open, cleared FIRST on close
    LONG          is_input;      // client, before `used`: 1 = the driver's input to the client
    LONG          ch;            // client, before `used`: the pair's first channel, 0-based
    LONG          mono;          // client, before `used`: one channel only (a driver's odd last)
    volatile LONG wpos;          // the writer's cursor, frames; wraps (unsigned arithmetic)
    volatile LONG rpos;          // the reader's
    volatile LONG xruns;         // helper: an output short at a switch / an input with no room
    LONG          reserved;
    LONG          ring[EMU_ASIO_RING_FRAMES * 2];
} EmuAsioSlot;

typedef struct {
    ULONG         magic;         // EMU_ASIO_SHM_MAGIC
    ULONG         version;       // EMU_ASIO_SHM_VERSION
    ULONG         size;          // sizeof(EmuAsioShm)
    // The client's, written before the helper starts.
    char          driver[EMU_ASIO_DRIVER_MAX];
    LONG          rate;          // what the driver must run at
    DWORD         parent_pid;    // the helper ends when this process does
    volatile LONG quit;          // the client asks the helper to end (and sets CMD)
    // The helper's.
    volatile LONG state;         // EMU_ASIO_ST_*
    char          error[EMU_ASIO_ERR_MAX];
    LONG          buffer_frames; // one bufferSwitch
    LONG          n_in, n_out;   // the driver's channels
    LONG          in_latency, out_latency;   // getLatencies, frames
    LONG          in_format, out_format;     // EMUNET_FMT_* of channel 1 each way, 0 = none
    volatile LONG switches;      // bufferSwitch calls so far: the watchdog's
    volatile LONGLONG switch_qpc;            // QueryPerformanceCounter at the last one
    EmuAsioSlot   slot[EMU_ASIO_MAX_SLOTS];
    // The helper's, set BEFORE `state` goes FAILED: 1 = it ended because the
    // driver asked to be reset (its settings changed), not because anything
    // failed - the driver is fine and is opened again at once (owner,
    // 2026-12-09: a buffer change cost the 3 s retry, now about half a
    // second). Appended, so every field before it keeps its place.
    volatile LONG reset;
} EmuAsioShm;

// The id a Vaux stores for an ASIO pair: EMU_ASIO_ID_PREFIX "<driver>|<n>",
// n the pair's first channel counted from 1. The driver's name is its key
// under HKLM\SOFTWARE\ASIO, as every host shows it.
#define EMU_ASIO_ID_PREFIX    "asio:"
