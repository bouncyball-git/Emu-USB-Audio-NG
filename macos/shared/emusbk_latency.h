// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_latency.h - what a device reports to Core Audio as its latency, for
// the plug-in (macos/hal/emusbk_hal.c) and hubd (macos/hubd/adev.c), so the
// two can never disagree.
//
// THE FIGURE is the round trip in Core Audio sample time: a frame written at
// output sample time S comes back at input sample time S + (output latency +
// input latency) - what "Calibrate latency" measures and stores
// (macos/app/latcal.h).
//
// A BOX: the 0404's round trip on its own device at the 0.5 ms poll setting,
// measured by the panel's calibration (2026-11-29); the output latency is the
// converter's 15 frames, the input latency the rest. The 1 ms poll setting
// runs 2.2-2.4 ms longer; a unit's own calibration covers both.
//
// AN AGGREGATE (hubd's device, part 2 of "Aggregation" in docs/macos-plan.md):
// the hub's buffering sits on top of the boxes' - the Windows rule
// (EmuAggLatencyFrames, engine/emusbk_contract.h, measured on the ASIO
// endpoint) with the Mac endpoint's 1 ms period as its buffer - plus what the
// Mac's endpoint adds to it (hubd takes output a tick ahead, its own input
// read): measured through Agg1 on hardware sync (2026-12-01, loopbacks on the
// master and the first slave, the panel's noise correlation), the measured
// round trip minus the rule's.

#ifndef EMUSBK_LATENCY_H
#define EMUSBK_LATENCY_H

#include <stdint.h>

#define EMU_ADC_LATENCY_FRAMES   53u
#define EMU_DAC_LATENCY_FRAMES   15u

static const struct { uint32_t rate; uint32_t round_trip; } kEmu0404RoundTrip[] = {
    {  44100, 119 }, {  48000, 121 }, {  88200, 162 },
    {  96000, 169 }, { 176400, 259 }, { 192000, 241 },
};

// The 0404's own round trip at this rate (0.5 ms poll), 0 = not in the table.
static inline uint32_t Emu0404RoundTrip(uint32_t rate) {
    unsigned k;
    for (k = 0; k < sizeof(kEmu0404RoundTrip) / sizeof(kEmu0404RoundTrip[0]); k++)
        if (kEmu0404RoundTrip[k].rate == rate) return kEmu0404RoundTrip[k].round_trip;
    return 0;
}

// What the Mac's aggregate endpoint adds to the Windows rule, frames: the
// measured round trip minus the rule's (measured 2026-12-01 once the output
// commits follow the master's transfers and the inputs are trimmed and held -
// loopbacks on the master and the first slave, rt_test).
//
// HARDWARE SYNC - the rule 772 / 790 / 1466 / 1500; measured over stream
// restarts (each from another rate, so the slaves re-lock): 757-759,
// 821-822, 1448-1455, 1571-1575 - the same within a few frames every start.
// The 44.1 kHz family sits under the rule, the 48 over it. Above 96 kHz there
// is no hardware sync (EmusbkAggSyncPossibleAt).
static inline int32_t EmuMacAggSyncedExtra(uint32_t rate) {
    switch (rate) {
    case 44100: return -14;
    case 48000: return 32;
    case 88200: return -15;
    case 96000: return 73;
    default:    return 0;
    }
}

// THE SOFTWARE CLOCK - the rule (the slowest member's) 1607 / 1663 / 3018 /
// 3129; measured 2026-12-01 once the endpoint published the phase-aware
// input age the hub's converter holds (before, the converter pulled every
// session ~50 frames later over ~16 s and back-to-back sessions crept):
// three sessions each, within 2-6 frames of one another - 1601-1604,
// 1677-1678, 2998-3004; 96 kHz 3075-3194 across runs (the hub's output
// alignment pads by up to ~40 frames there - open, docs/macos-plan.md),
// the middle reported. 176.4 / 192 kHz not measured: the rule alone.
static inline int32_t EmuMacAggSoftExtra(uint32_t rate) {
    switch (rate) {
    case 44100: return -4;
    case 48000: return 15;
    case 88200: return -16;
    case 96000: return -19;
    default:    return 0;
    }
}

#endif
