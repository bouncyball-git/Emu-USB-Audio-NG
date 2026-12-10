// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd.h — the Netplay for the Mac: what the session
// side (emusbk_netplayd.c) asks of its device backend. The Windows
// Player's interface (windows/netplayd/emusbk_netplayd.h) call for call,
// on Core Audio (emusbk_netplayd_coreaudio.c) instead of Windows audio.
//
// One mode so far: SHARED - the device stays every program's, and the
// stream's rate is converted to the device's (AUHAL on the way out, an
// AudioConverter on the way in). Exclusive (hog mode) is not offered.
#pragma once

#include "../../net/emusbk_netctl.h"
#include "../../net/emusbk_netrecv.h"

typedef struct NpOut NpOut;
typedef struct NpIn  NpIn;

// Fill up to `max` endpoints - every output and every input; returns how
// many.
int    NpCaList(EmuNetEndpoint* eps, int max);

// What an open reports back, for OPEN_ACK and the latency.
typedef struct {
    EmuNetU32 device_rate;
    EmuNetU32 device_frames;   // the device's own buffer, in stream frames
    unsigned  mode;            // EMUNET_MODE_*
    unsigned  format;          // EMUNET_FMT_* the device was opened with
} NpOpened;

// ---- output ------------------------------------------------------------
// Open endpoint `id` (a device UID; "" = the default output) for a stereo
// stream at `rate` and start playing from `recv`. NULL on failure, `err`
// says why.
NpOut* NpCaOpen(const char* id, EmuNetU32 rate, unsigned bytes, EmuNetRecv* recv,
                NpOpened* opened, char* err, int errcap);
// Nonzero once the device has failed (unplugged, gone).
int    NpCaFailed(NpOut* o);
// 1 = closed (Core Audio's stop waits for the IO thread, so always 1).
int    NpCaClose(NpOut* o);

// ---- input -------------------------------------------------------------
// Called on the IO thread with each block the device delivered, as
// interleaved stereo int32 at full scale (a mono device in both
// channels, a wider one's first two), already at the stream's rate.
typedef void (*NpCapSink)(void* user, const EmuNetI32* stereo, unsigned frames);

// Open input `id` ("" = the default input) at `rate` and start delivering
// to `sink`.
NpIn*  NpCaCaptureOpen(const char* id, EmuNetU32 rate, unsigned bytes,
                       NpCapSink sink, void* user, NpOpened* opened,
                       char* err, int errcap);
int    NpCaCaptureFailed(NpIn* c);
// Blocks the device reported overloaded (an input lost).
unsigned long NpCaCaptureGlitches(NpIn* c);
int    NpCaCaptureClose(NpIn* c);

// The Player's log: one line, timestamped, to stdout.
void   NpLog(const char* fmt, ...);
