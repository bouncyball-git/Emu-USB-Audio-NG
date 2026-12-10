// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_mixer_view.h - the mixer's NUMBERS, shared by every panel.
//
// The strip block (hub/emusbk_strips.h) says what the mixer IS; this
// says how a panel turns it into a picture and a drag back into a
// value. It is here rather than in a panel because two panels that
// answer these questions differently are two different mixers wearing
// the same name: a fader whose travel maps to another taper does not
// land where it did on the other platform, and a meter on another scale
// reads a different level for the same signal. Carved out of
// windows/panel/emusbk_panel_mixer.c 2026-09-15, when the Qt mixer
// needed the same answers; the reasoning behind each rule is kept with
// it rather than left behind.
//
// Plain C and no platform types, so the Win32 panel, the Qt app and a
// Swift app all include it.

#ifndef EMUSBK_MIXER_VIEW_H
#define EMUSBK_MIXER_VIEW_H

#include "../hub/emusbk_strips.h"     // EMUSBK_PEAK_SILENT, EMUSBK_MIX_*
#include "../engine/emusbk_contract.h" // EmuReadCount: the block is another process's

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------
// The meter's scale and its ballistics.
//
// The top of the scale is +6 dB, not 0: the mixer bus is float and
// routinely runs above full scale between a hot member and the master
// fader that brings it back, and a meter that stops at 0 cannot show
// the headroom being used.
// ---------------------------------------------------------------------
#define EMU_METER_FLOOR_DB   (-60.0)
#define EMU_METER_TOP_DB     (  6.0)
#define EMU_METER_TIMER_MS   50                 // the tick these rates assume
#define EMU_METER_DECAY_DB   1.5                // per tick (~20 Hz), PPM-ish
#define EMU_METER_HOLD_TICKS 20                 // the peak mark holds ~1 s
#define EMU_CLIP_HOLD_MS     2500

// One channel's meter, between ticks.
typedef struct {
    double display_db;   // the bar
    double hold_db;      // the peak mark
    int    hold_ticks;
} EmuMeterState;

// The centi-dBFS a strip publishes, as dB. The silent sentinel is not
// zero: in centi-dBFS zero means FULL SCALE.
static __inline double EmuPeakToDb(long peak_cdb) {
    if (peak_cdb <= EMUSBK_PEAK_SILENT) return -999.0;
    return (double)peak_cdb / 100.0;
}

// Advance one channel by one tick, given the level measured since the
// last one.
//
// Attack is instant and the fall is at the PPM rate, but the bar never
// falls BELOW the level currently being measured. Without that clamp a
// dead-steady tone still jitters a whole decay step every tick: the
// tiny fluctuation in a held peak means each tick either snaps up to
// the new value or subtracts a full step, so the bar can never sit
// still. The peak mark holds, then falls at the same rate.
static __inline void EmuMeterStep(EmuMeterState* m, double db) {
    if (!m) return;
    if (db > m->display_db) {
        m->display_db = db;
    } else {
        m->display_db -= EMU_METER_DECAY_DB;
        if (m->display_db < db) m->display_db = db;
    }
    if (m->display_db < EMU_METER_FLOOR_DB) m->display_db = EMU_METER_FLOOR_DB;

    if (db >= m->hold_db) {
        m->hold_db    = db;
        m->hold_ticks = EMU_METER_HOLD_TICKS;
    } else if (m->hold_ticks > 0) {
        m->hold_ticks--;
    } else {
        m->hold_db -= EMU_METER_DECAY_DB;
        if (m->hold_db < EMU_METER_FLOOR_DB) m->hold_db = EMU_METER_FLOOR_DB;
    }
}

// ---------------------------------------------------------------------
// The fader law: travel <-> gain, the way a console fader behaves
// rather than a straight line.
//
// Mapping travel linearly onto dB spends over half the throw on
// -60..-27 dB, a range nobody mixes in, and leaves the useful +/-10 dB
// around unity squeezed into a few pixels. Piecewise linear between the
// knots below, chosen so the dB-per-travel slope falls monotonically as
// the fader rises: about 250 dB per throw at the bottom, down to 24 near
// unity. Fine control where mixing happens, a quick collapse to silence
// at the bottom. Unity sits at 0.75 of the travel, where consoles put
// it.
//
// ONE table drives BOTH directions - the drag maps travel to dB, the
// drawing maps dB back to a thumb position. Deriving them separately is
// how a fader ends up not landing where you dropped it.
// ---------------------------------------------------------------------
typedef struct { double pos; double cdb; } EmuFaderKnot;

static const EmuFaderKnot EMU_FADER_LAW[] = {
    { 0.00, -6000.0 },   /* -inf  */
    { 0.04, -5000.0 },
    { 0.10, -4000.0 },
    { 0.18, -3000.0 },
    { 0.29, -2000.0 },
    { 0.45, -1000.0 },
    { 0.58,  -500.0 },
    { 0.75,     0.0 },   /* unity */
    { 1.00,   600.0 },   /* +6 dB */
};
#define EMU_FADER_LAW_N ((int)(sizeof(EMU_FADER_LAW) / sizeof(EMU_FADER_LAW[0])))

// Travel (0 at the bottom, 1 at the top) -> centi-dB.
static __inline long EmuFaderDbFromPos(double pos) {
    int i;
    if (pos <= EMU_FADER_LAW[0].pos) return (long)EMU_FADER_LAW[0].cdb;
    for (i = 1; i < EMU_FADER_LAW_N; i++) {
        if (pos <= EMU_FADER_LAW[i].pos) {
            const double span = EMU_FADER_LAW[i].pos - EMU_FADER_LAW[i - 1].pos;
            const double f    = span > 0.0 ? (pos - EMU_FADER_LAW[i - 1].pos) / span : 0.0;
            const double v    = EMU_FADER_LAW[i - 1].cdb +
                                f * (EMU_FADER_LAW[i].cdb - EMU_FADER_LAW[i - 1].cdb);
            return (long)(v >= 0.0 ? v + 0.5 : v - 0.5);
        }
    }
    return (long)EMU_FADER_LAW[EMU_FADER_LAW_N - 1].cdb;
}

// Centi-dB -> travel.
static __inline double EmuFaderPosFromDb(long cdb) {
    const double v = (double)cdb;
    int i;
    if (v <= EMU_FADER_LAW[0].cdb) return EMU_FADER_LAW[0].pos;
    for (i = 1; i < EMU_FADER_LAW_N; i++) {
        if (v <= EMU_FADER_LAW[i].cdb) {
            const double span = EMU_FADER_LAW[i].cdb - EMU_FADER_LAW[i - 1].cdb;
            const double f    = span > 0.0 ? (v - EMU_FADER_LAW[i - 1].cdb) / span : 0.0;
            return EMU_FADER_LAW[i - 1].pos +
                   f * (EMU_FADER_LAW[i].pos - EMU_FADER_LAW[i - 1].pos);
        }
    }
    return EMU_FADER_LAW[EMU_FADER_LAW_N - 1].pos;
}

// Where a level sits on the meter: 0 = floor, 1 = top of scale.
//
// Deliberately the SAME taper as the fader, not a uniform dB scale. The
// meter and the fader stand side by side in one vertical band, so with
// different laws their 0 dB marks sat at different heights - 91 %
// against 75 % - which reads as a misprint. Sharing the law lines them
// up at 0 by construction, and at every other level too: a bar at
// -10 dBFS is exactly as high as a fader set to -10 dB.
static __inline double EmuMeterFrac(double db) {
    if (db < EMU_METER_FLOOR_DB) db = EMU_METER_FLOOR_DB;
    if (db > EMU_METER_TOP_DB)   db = EMU_METER_TOP_DB;
    return EmuFaderPosFromDb((long)(db * 100.0));
}

// ---------------------------------------------------------------------
// Mixes: their names, their colours, and which strips belong to one.
// ---------------------------------------------------------------------

// Is this strip in the mix the panel is showing? EMUSBK_MIX_ALL is in
// every one; anything out of range reads as the first mix, which is
// where a strip with no stored choice already sits.
static __inline int EmuMixStripInMix(long mix, int want) {
    if (mix == EMUSBK_MIX_ALL) return 1;
    if (mix < 0 || mix >= EMUSBK_MIX_COUNT) mix = 0;
    return (int)mix == want;
}

// Every member the hub has published, shown or not. Meters, clip
// latches and peak decay all run over THIS: a strip hidden by the mix
// filter is still mixing, and coming back to it should not find its
// meter frozen at whatever it read when you looked away.
static __inline int EmuMixStripCountAll(const EmusbkStripBlock* blk) {
    if (!blk) return 0;
    return EmuReadCount(blk->count, EMUSBK_STRIPS_MAX);
}

// How many strips are on SCREEN, which is what a column index counts.
// With the mix filter on that is the members of the mix being shown, so
// the channel area becomes the mix you are working on rather than every
// source in the system; with it off, a column is its own strip index.
static __inline int EmuMixVisibleCount(const EmusbkStripBlock* blk,
                                       int filter_on, int want_mix) {
    const int n = EmuMixStripCountAll(blk);
    int i, seen = 0;
    if (!filter_on) return n;
    for (i = 0; i < n; i++) {
        if (EmuMixStripInMix(blk->strip[i].mix, want_mix)) seen++;
    }
    return seen;
}

// The strip a visible column addresses, or -1. A COLUMN IS NOT A STRIP
// INDEX once the filter is on, and treating one as the other is how a
// fader moves a strip the user is not looking at.
static __inline int EmuMixVisibleStripIdx(const EmusbkStripBlock* blk,
                                          int filter_on, int want_mix, int col) {
    const int n = EmuMixStripCountAll(blk);
    int i, seen = 0;
    if (col < 0) return -1;
    if (!filter_on) return col < n ? col : -1;
    for (i = 0; i < n; i++) {
        if (!EmuMixStripInMix(blk->strip[i].mix, want_mix)) continue;
        if (seen == col) return i;
        seen++;
    }
    return -1;
}

// The readout under the balance knob: centre, or how far to one side.
// It is what places a folded (mono) strip in the field, so both panels
// must say it the same way.
static __inline void EmuPanLabelW(long pan, wchar_t* out, size_t cch) {
    if (!out || cch == 0) return;
    if (pan == 0)     wcsncpy_s(out, cch, L"C", _TRUNCATE);
    else if (pan < 0) swprintf(out, cch, L"L%ld", -pan);
    else              swprintf(out, cch, L"R%ld", pan);
}

// The mix's colour as 0xRRGGBB, so each panel can make its own native
// colour of it. The Mac's palette (owner, 2026-12-07: the Windows strips
// follow the Mac's): every mix has a colour, Mix0 included, shown as a
// DOT on a plain button and in the mix lists - not as a lit body. These
// are the macOS system colours' light-appearance values; the Mac app
// takes the system colours themselves (WinLook.swift NSColor.mix), which
// also adapt to dark mode.
static __inline unsigned EmuMixColorRgb(int mix) {
    switch (mix) {
    case 1:              return 0xAF52DEu;   /* purple */
    case 2:              return 0xFF9500u;   /* orange */
    case 3:              return 0x30B0C7u;   /* teal   */
    case EMUSBK_MIX_ALL: return 0xFF2D55u;   /* pink   */
    default:             return 0x28CD41u;   /* Mix0, green */
    }
}

#ifdef __cplusplus
}
#endif

#endif /* EMUSBK_MIXER_VIEW_H */
