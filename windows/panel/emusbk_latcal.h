// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_latcal.h — a unit's own latency calibration ("Calibrate latency" on
// the panel's device menu). Shared by the measurement (emusbk_latcal.cpp)
// and the dialog (emusbk_panel_latcal.c), which shows the progress and saves
// the result (engine/emusbk_contract.h, "A UNIT'S OWN CALIBRATION"). Both run
// in the PANEL's process since the suite's split by job
// (docs/hub-move-plan.md, step 4); the hub service measured before.
//
// How it runs:
//   1. The dialog calls EmusbkLatCalStart (the box's instance id). The
//      measurement opens the box's own ASIO entry through COM, exactly as a
//      DAW does, and plays noise out of output 1 while metering input 1: the
//      LEVEL phase. The dialog shows the level and tells the user which way
//      to turn the gain.
//   2. The dialog calls EmusbkLatCalProceed. For every rate the box runs, and
//      each poll form that rate has, the stream is started four times - the
//      first only lets the box settle after the rate change (its first start
//      afterwards lands anywhere; measured 2026-09-26), the other three are
//      measured by cross-correlation - and their median taken.
//   3. DONE. The dialog shows measured against in-use per row and SAVES the
//      rows that passed. The measurement itself never writes the store.
//
// The status block is a named section the measurement creates and the dialog
// maps READ-ONLY - kept as it was when the two were in different processes.
// A read-only view must be read with plain loads (an Interlocked op writes,
// and faults on it): the writer brackets every update with `seq` (odd while
// writing), and the reader copies until it sees the same even value before
// and after.

#ifndef EMUSBK_LATCAL_H
#define EMUSBK_LATCAL_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EMUSBK_LATCAL_SECTION_NAME  L"Local\\emusbk_latcal_v1"

// phase
#define EMUSBK_LATCAL_IDLE       0
#define EMUSBK_LATCAL_LEVEL      1   // noise out, input metered; waiting for PROCEED
#define EMUSBK_LATCAL_MEASURING  2
#define EMUSBK_LATCAL_DONE       3   // rows hold the results
#define EMUSBK_LATCAL_FAILED     4   // message says why; no rows to save
#define EMUSBK_LATCAL_CANCELLED  5

// row state
#define EMUSBK_LATCAL_ROW_PENDING  0
#define EMUSBK_LATCAL_ROW_RUNNING  1
#define EMUSBK_LATCAL_ROW_OK       2
#define EMUSBK_LATCAL_ROW_FAILED   3

#define EMUSBK_LATCAL_MAX_ROWS 12    // 6 rates x 2 poll forms

typedef struct EmusbkLatCalRow {
    LONG rate_hz;
    LONG alts_1ms;       // 0 = the 0.5 ms form, 1 = the 1 ms form
    LONG state;          // EMUSBK_LATCAL_ROW_*
    LONG residual;       // measured: what EmuHwLatencyFrames should use
    LONG residual_used;  // what getLatencies used while measuring
    LONG corr_milli;     // median correlation x 1000
    LONG spread;         // max - min of the measured lags, frames
    LONG lags[3];        // the measured starts' round trips, frames
} EmusbkLatCalRow;

typedef struct EmusbkLatCalStatus {
    LONG  struct_size;            // sizeof(EmusbkLatCalStatus)
    volatile LONG seq;            // odd while the DLL is writing
    LONG  phase;                  // EMUSBK_LATCAL_*
    LONG  level_db10;             // input 1 peak over the last ~0.2 s, dBFS x 10
    LONG  out_db10;               // what is being sent, dBFS x 10
    LONG  n_rows;
    LONG  cur_row;                // -1 before the first
    WCHAR instance_id[128];       // the box being measured
    WCHAR message[160];           // one line for the dialog
    EmusbkLatCalRow rows[EMUSBK_LATCAL_MAX_ROWS];
} EmusbkLatCalStatus;

// The input level the LEVEL phase asks for, dBFS: loud enough that the
// correlation has something to find, clear of clipping.
#define EMUSBK_LATCAL_LEVEL_LO_DB  (-30)
#define EMUSBK_LATCAL_LEVEL_HI_DB  (-3)
// What the dialog tells the user to aim for: inside the window with room
// either side, so the noise's peaks stay well clear of clipping.
#define EMUSBK_LATCAL_LEVEL_AIM_DB (-12)

// The measurement (emusbk_latcal.cpp). Start: 0 = started, -1 = one is
// already running, -2 = bad argument, -3 = could not start. Proceed: leave the
// LEVEL phase and measure; 0 = done, -1 = not in the level phase. Cancel:
// always 0. Shutdown, for the panel's exit: cancel and wait up to `ms`;
// 0 = ended (or never ran), 1 = still running (left, never terminated).
int __cdecl EmusbkLatCalStart(const wchar_t* instance_id);
int __cdecl EmusbkLatCalProceed(void);
int __cdecl EmusbkLatCalCancel(void);
int __cdecl EmusbkLatCalShutdown(unsigned int ms);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_LATCAL_H
