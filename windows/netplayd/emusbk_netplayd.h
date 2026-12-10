// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd.h — the Netplay for Windows: what the session
// side (emusbk_netplayd.c) asks of a device backend. Windows audio
// (emusbk_netplayd_wasapi.c), both directions and both modes; a
// third-party ASIO driver is the second backend, behind the same calls
// (windows/asiohelper/emusbk_asio_client.h, 2026-12-08).
#pragma once

#include "../../net/emusbk_netctl.h"
#include "../../net/emusbk_netrecv.h"

typedef struct NpOut NpOut;
typedef struct NpIn  NpIn;

// Fill up to `max` endpoints - outputs and inputs, each in shared AND in
// exclusive mode (two ids for one device: docs/vaux-plan.md, step 1,
// owner 2026-11-24); returns how many.
int    NpWasapiList(EmuNetEndpoint* eps, int max);

// What an open reports back, for OPEN_ACK and the latency.
typedef struct {
    EmuNetU32 device_rate;
    EmuNetU32 device_frames;   // the device's own buffer, in stream frames
    unsigned  mode;            // EMUNET_MODE_*
    unsigned  format;          // EMUNET_FMT_* the device was opened with
} NpOpened;

// ---- output ------------------------------------------------------------
// Open endpoint `id` ("" = the default output) for a stereo stream at
// `rate` with `bytes` per sample on the wire (2 / 3), and start playing
// from `recv`. Shared: Windows converts the rate. Exclusive: the device
// takes the rate as it is or the open fails. NULL on failure, `err` says
// why.
NpOut* NpWasapiOpen(const char* id, EmuNetU32 rate, unsigned bytes, EmuNetRecv* recv,
                    NpOpened* opened, char* err, int errcap);
// Nonzero once the device has failed (unplugged, its format changed).
int    NpWasapiFailed(NpOut* o);
// 1 = closed. 0 = its thread would not stop and was left running: the
// caller must leave the `recv` it reads alive too (a bounded join that
// fails leaks; it never frees under a running thread).
int    NpWasapiClose(NpOut* o);

// ---- input -------------------------------------------------------------
// Called on the capture thread with each block the device delivered, as
// interleaved stereo int32 at full scale (a mono device in both
// channels, a wider one's first two).
typedef void (*NpCapSink)(void* user, const EmuNetI32* stereo, unsigned frames);

// Open input `id` ("" = the default input) at `rate` and start delivering
// to `sink`. Shared: Windows converts to the rate. Exclusive: the device
// at that rate as it is, or the open fails.
NpIn*  NpWasapiCaptureOpen(const char* id, EmuNetU32 rate, unsigned bytes,
                           NpCapSink sink, void* user, NpOpened* opened,
                           char* err, int errcap);
int    NpWasapiCaptureFailed(NpIn* c);
// Blocks the device reported it had lost (its discontinuity flag).
unsigned long NpWasapiCaptureGlitches(NpIn* c);
// As NpWasapiClose: 0 = its thread was left running, and so must `user`.
int    NpWasapiCaptureClose(NpIn* c);

// The Player's log: one line, timestamped. The program's own (emusbk_
// netplayd.c) goes to stdout and its log file; the hub defines its own.
void   NpLog(const char* fmt, ...);
