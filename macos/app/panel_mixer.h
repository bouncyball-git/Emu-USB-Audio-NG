// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_mixer.h - the Mac panel's mixer, recorder and presets (docs/
// macos-plan.md, step 5): the Windows panel's mixer page and presets page
// over the same shared pieces, for the Swift app.
//
// THE MIXER is the hub's strips block (hub/emusbk_strips.h): the hub - in
// emusbk-hubd, running as this user - creates it and does the DSP; the panel
// writes the controls into it (they take effect on the next bus period) and
// mirrors them to the settings store, under the same keys the Windows panel
// uses (Mixer\Strips\<member>, the master's under Mixer with a per-mix
// suffix), so they survive a restart and the hub seeds the block from them.
// Peaks flow the other way: read-and-clear.
//
// THE RECORDER is the hub's (EmuHubApi rec_*), reached through hubd.
// PRESETS are the model's files (PresetSaveFile / PresetLoadFile), in
// ~/Library/Application Support/emusbk/Presets/<name>.emuset.
//
// Main thread only, like panel_core.

#ifndef EMUSBK_APP_PANEL_MIXER_H
#define EMUSBK_APP_PANEL_MIXER_H

#ifdef __cplusplus
extern "C" {
#endif

// ---- the mixer ------------------------------------------------------------------
enum {
    PANEL_MIX_COUNT = 4,          // EMUSBK_MIX_COUNT
    PANEL_MIX_ALL   = 4,          // a member feeding every mix (EMUSBK_MIX_ALL)
    PANEL_GAIN_MIN  = -6000,      // centi-dB; the bottom is -infinity
    PANEL_GAIN_MAX  = 600,
    PANEL_PEAK_SILENT = -100000,  // centi-dBFS: no signal
};
enum {                            // what a control writes
    PANEL_F_GAIN = 1, PANEL_F_PAN, PANEL_F_MUTE, PANEL_F_SOLO, PANEL_F_MIX,
    PANEL_F_MONO, PANEL_F_MONO_SRC, PANEL_F_DIM,
};

typedef struct PanelStrip {
    int  index;                   // the block's slot (a handle for PanelMixSet)
    char name[96];
    int  gain_cdb, pan, mute, solo, mix, mono, mono_src, streaming;
    int  peak_l, peak_r;          // centi-dBFS since the last read
    int  clip_l, clip_r;          // latched over (cleared by PanelMixClearClips)
} PanelStrip;

typedef struct PanelMaster {
    int  mix;                     // which of the PANEL_MIX_COUNT
    int  gain_cdb, pan, mute, dim, mono, mono_src;
    int  peak_l, peak_r, clip_l, clip_r;
} PanelMaster;

// 1 once the hub's strips block is there (the mixer has run since hubd started).
int  PanelMixReady(void);
// The live members (in_use), peaks read-and-cleared. Count.
int  PanelMixStrips(PanelStrip* out, int cap);
// The master of the mix on screen (the block's master_sel), peaks read-and-cleared.
int  PanelMixMaster(PanelMaster* out);
int  PanelMixSelected(void);
void PanelMixSelect(int mix);
// Write one control: index = a strip's slot, or -1 for the master shown.
// The block takes it at once (the next bus period); `persist` also saves
// it to the store - a fader drag writes the block on every move and saves
// once, on release (each save rewrites the settings file).
void PanelMixSet(int index, int field, int value, int persist);
void PanelMixClearClips(void);

// The Windows mixer's look and feel, from the shared model/emusbk_mixer_view.h
// (one table, one ballistics, both panels):
typedef struct PanelMeter { double display_db, hold_db; int hold_ticks; } PanelMeter;   // = EmuMeterState
enum { PANEL_METER_TICK_MS = 50 };            // the tick the ballistics assume
void     PanelMeterStep(PanelMeter* m, int peak_cdb);   // one tick, the peak since the last
double   PanelMeterFrac(double db);           // the bar's height, 0..1 (-60 .. +6 dB)
double   PanelFaderPos(int cdb);              // the fader law: gain -> travel 0..1 (unity at 0.75)
int      PanelFaderCdb(double pos);           // ...and back
void     PanelPanLabel(int pan, char* out, int cap);    // "C", "L40", "R12"
unsigned PanelMixColor(int mix);              // 0xRRGGBB: Mix0 green, Mix1 purple, Mix2 orange, Mix3 teal, All pink

// The bottom row's settings: the buffer targets (0 = Auto), Filter by mix,
// and whether the bus rate follows S/PDIF in (then the combo is off).
int  PanelCushion(int input);
void PanelSetCushion(int input, int frames);
int  PanelShowMixOnly(void);
void PanelSetShowMixOnly(int on);
int  PanelBusRateFollowed(void);

// ---- the recorder --------------------------------------------------------------
typedef struct PanelRec {
    int  state;                   // 0 idle, 1 armed, 2 recording, 3 paused
    int  format;                  // 0 24-bit PCM, 1 32-bit float
    int  rate, next_index;
    long long frames, dropped;
    char path[1024];              // the current or last file
} PanelRec;
int  PanelRecGet(PanelRec* out);  // 1 if the daemon answered
int  PanelRecArm(const char* base_path, int format);   // 0 = armed
int  PanelRecStart(void);
void PanelRecPause(int paused);
void PanelRecStop(void);
void PanelRecUnarm(void);

// ---- presets -------------------------------------------------------------------
// The folder, created if missing.
void PanelPresetFolder(char* out, int cap);
// The saved presets' names, sorted, joined by '\n'. Count.
int  PanelPresetList(char* out, int cap);
int  PanelPresetSave(const char* name);    // 1 = saved
// Load: the model's loader, which may ask before changing the rack - `confirm`
// is called (on this thread) with the question, 1 = go ahead - and reports
// through `notify`. 1 = applied.
int  PanelPresetLoad(const char* name,
                     int  (*confirm)(const char* text, int destructive),
                     void (*notify)(const char* text, int warning));
int  PanelPresetDelete(const char* name);  // 1 = deleted

#ifdef __cplusplus
}
#endif
#endif
