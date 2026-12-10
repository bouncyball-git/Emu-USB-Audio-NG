// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// latcal.h - "Calibrate latency" on the Mac: a unit's own round trip,
// measured through Core Audio as a program sees the box, and saved per rate
// and poll form in the unit's settings. The Windows design and words
// (windows/panel/emusbk_latcal.h, emusbk_latcal.cpp): a LEVEL phase that
// plays noise out of Line Out 1 and meters Input 1 until Continue; then every
// rate the box runs at both USB poll settings, four starts each - the first
// only settles the box after the rate change, the other three measured by
// cross-correlation, their median taken, passing when they agree to 8
// frames; DONE shows measured against in use, and nothing is stored until
// Save.
//
// WHAT IS STORED, ON THE MAC: the round trip itself, frames - Core Audio's
// output latency + input latency for that unit, rate and poll setting - under
// the Windows value names (EmuLatencyCalValueName, the unit's key). hubd
// publishes the one for the box's rate and poll setting in its region
// (EmuHalRegion.cal_round_trip), and the plug-in reports it in place of the
// model's figure. Core Audio's sample times are the measure: a frame written
// at output sample time S comes back at input sample time S + the round trip
// when the published latencies are right, so the lag found IS the figure.
//
// One calibration at a time, on a thread of its own; the dialog reads the
// status (PanelLatCalGet) on a timer. Start, Save, Reset, Any: main thread
// (the model's); Get, Proceed, Cancel: any.

#ifndef EMUSBK_APP_LATCAL_H
#define EMUSBK_APP_LATCAL_H

#ifdef __cplusplus
extern "C" {
#endif

enum {                               // phase (emusbk_latcal.h's)
    PANEL_LATCAL_IDLE = 0, PANEL_LATCAL_LEVEL, PANEL_LATCAL_MEASURING,
    PANEL_LATCAL_DONE, PANEL_LATCAL_FAILED, PANEL_LATCAL_CANCELLED,
};
enum {                               // row state
    PANEL_LATCAL_ROW_PENDING = 0, PANEL_LATCAL_ROW_RUNNING, PANEL_LATCAL_ROW_OK, PANEL_LATCAL_ROW_FAILED,
};
#define PANEL_LATCAL_MAX_ROWS   12   // 6 rates x 2 poll forms
#define PANEL_LATCAL_LEVEL_LO_DB  (-30)
#define PANEL_LATCAL_LEVEL_HI_DB  (-3)
#define PANEL_LATCAL_LEVEL_AIM_DB (-12)

typedef struct PanelLatCalRow {
    int  rate_hz;
    int  alts_1ms;                   // 0 = the 0.5 ms poll setting, 1 = 1 ms
    int  state;
    long residual;                   // measured: the round trip, frames
    long residual_used;              // what Core Audio was told while measuring
    long corr_milli;
    long spread;                     // max - min of the three, frames (-1 = fewer than three)
    long lags[3];
} PanelLatCalRow;

typedef struct PanelLatCal {
    int  phase;
    int  level_db10;                 // Input 1's peak over the last ~0.2 s, dBFS x 10
    int  n_rows, cur_row;
    char message[200];
    PanelLatCalRow rows[PANEL_LATCAL_MAX_ROWS];
} PanelLatCal;

// Device i (the panel's list). 0 started; -1 one is running; -2 not a
// connected box; -3 could not start (the reason in the status message);
// -4 the hub has the box (a route or the mixer plays it).
int  PanelLatCalStart(int i);
int  PanelLatCalProceed(void);       // leave the level phase: 0, or -1 not in it
void PanelLatCalCancel(void);
void PanelLatCalGet(PanelLatCal* out);
// Save the rows that passed into device i's settings and nudge the daemon:
// the count. Reset: remove them all. Any: 1 if it has measured figures.
int  PanelLatCalSave(int i);
void PanelLatCalReset(int i);
int  PanelLatCalAny(int i);

#ifdef __cplusplus
}
#endif
#endif
