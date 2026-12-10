// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_iasio.h - the IASIO COM interface and this driver's private future()
// selectors: what a HOST needs, without the driver class behind it.
//
// Split out of emusbk_asio.h (2026-11-01) so the panel's latency calibration
// (windows/panel/emusbk_latcal.cpp), which opens a box's own ASIO entry
// through COM exactly as a DAW does, never includes the driver class.

#pragma once

#include "asio_sdk.h"

// ---------- IASIO COM interface ----------
//
// This is the canonical IASIO ABI as defined by Steinberg. The vtable order
// matters — every ASIO host expects exactly this layout. Do not reorder.

class IASIO : public IUnknown {
public:
    virtual ASIOBool   init(void* sysHandle) = 0;
    virtual void       getDriverName(char* name) = 0;
    virtual long       getDriverVersion() = 0;
    virtual void       getErrorMessage(char* string) = 0;
    virtual ASIOError  start() = 0;
    virtual ASIOError  stop() = 0;
    virtual ASIOError  getChannels(long* numInputChannels, long* numOutputChannels) = 0;
    virtual ASIOError  getLatencies(long* inputLatency, long* outputLatency) = 0;
    virtual ASIOError  getBufferSize(long* minSize, long* maxSize, long* preferredSize, long* granularity) = 0;
    virtual ASIOError  canSampleRate(ASIOSampleRate sampleRate) = 0;
    virtual ASIOError  getSampleRate(ASIOSampleRate* sampleRate) = 0;
    virtual ASIOError  setSampleRate(ASIOSampleRate sampleRate) = 0;
    virtual ASIOError  getClockSources(ASIOClockSource* clocks, long* numSources) = 0;
    virtual ASIOError  setClockSource(long reference) = 0;
    virtual ASIOError  getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) = 0;
    virtual ASIOError  getChannelInfo(ASIOChannelInfo* info) = 0;
    virtual ASIOError  createBuffers(ASIOBufferInfo* bufferInfos, long numChannels,
                                     long bufferSize, ASIOCallbacks* callbacks) = 0;
    virtual ASIOError  disposeBuffers() = 0;
    virtual ASIOError  controlPanel() = 0;
    virtual ASIOError  future(long selector, void* opt) = 0;
    virtual ASIOError  outputReady() = 0;
};

// ---------- This driver's private future() selectors ----------
//
// ASIO lets a driver answer selectors of its own through future(): a host
// that does not know them never sends them, and a driver that does not know
// one answers ASE_NotPresent. These are for the panel's latency calibration,
// which drives a box's own entry as a host does and needs three things no
// host asks for. Values far outside Steinberg's ("EM" in the top bytes).
// Each answers ASE_SUCCESS when it was understood. Only the hardware entry
// (EmuAsioDriver) knows them.
//
//   CAL_POLL       opt = long*: run the next start() on this poll form (500
//                  or 1000 us), without touching the stored setting.
//   CAL_RESIDUAL   opt = long*: receives the residual getLatencies() uses at
//                  the current rate, poll form and channel mode - this unit's
//                  calibration if it has one, else the model's table.
//   THREADS_STUCK  opt = long*: receives 1 if a stop() left engine workers
//                  running, which still call the host's bufferSwitch - so its
//                  data must be leaked, not freed (audit 2 A5). Ask after
//                  stop(), before Release().
#define EMUSBK_ASIO_FUTURE_CAL_POLL      0x454D0001L
#define EMUSBK_ASIO_FUTURE_CAL_RESIDUAL  0x454D0002L
#define EMUSBK_ASIO_FUTURE_THREADS_STUCK 0x454D0003L
