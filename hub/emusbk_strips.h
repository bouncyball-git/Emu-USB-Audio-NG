// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_strips.h — the mixer's per-member channel strips: the live
// control + metering block shared between the routing hub (which does
// the DSP) and the panel (which draws faders and meters).
//
// Why shared memory rather than the registry: a fader has to respond
// NOW. The hub's config poll runs at 2 Hz — fine for routing changes,
// useless for a fader drag or a mute button. So:
//
//   registry (HKCU\Software\emusbk\Mixer\Strips\<member>)  = persistence
//   this block                                             = live control
//
// The hub creates the block, fills in the member list, and seeds each
// strip from the registry whenever membership changes. The panel writes
// control fields directly (they take effect on the next bus period) and
// mirrors them to the registry so they survive a restart. Peaks flow the
// other way: the hub writes them, the panel reads-and-clears.
//
// Concurrency: every field is a 32-bit aligned LONG, written by exactly
// one side, so plain reads/writes are atomic and no lock is needed. The
// `generation` counter lets the panel notice that the hub rebuilt the
// member list under it.

#ifndef EMUSBK_STRIPS_H
#define EMUSBK_STRIPS_H

#include "../engine/emusbk_os.h"

#include "../engine/emusbk_limits.h"

#ifdef __cplusplus
extern "C" {
#endif

// _v2: the peak fields changed UNITS (raw int32 magnitude -> centi-dBFS,
// see below). Offsets did not move, so a stale reader would have found
// plausible-looking numbers in the right places and drawn a confident,
// wrong meter. Renaming the mapping makes a version mismatch fail the
// way it should — the panel simply does not attach and says the hub is
// not running — instead of failing silently.
// _v3: master_pan/mute/dim were added ahead of strip[], so every strip's
// offset moved. A stale reader would index into the middle of a
// neighbour and show its fader as this one's.
// _v4: the master went PER MIX — the nine master_* scalars became
// master[EMUSBK_MIX_COUNT], four times the size, again ahead of strip[].
// Same reasoning: the offsets moved, so the name must move with them.
//
// The member capacity is BAKED INTO THE NAME. strip[] is sized from it,
// so changing the capacity changes this layout — deriving the name means
// a rebuilt hub and a stale panel cannot open the same section at all,
// rather than agreeing on a name while disagreeing on the stride.
#define EMUSBK_STRIPS_MAP_NAME \
    L"Local\\emusbk_hub_strips_v4_" EMUSBK_WSTR(EMUSBK_MAX_MIXER_MEMBERS)

#define EMUSBK_STRIPS_MAX        EMUSBK_MAX_MIXER_MEMBERS
#define EMUSBK_STRIP_NAME_CCH    80

// Peak level, in CENTI-dBFS (dB x 100), 0 = full scale.
//
// Not a raw sample magnitude: magnitudes cannot express an over. The
// mixer bus is 64-bit float and a member whose rate differs from the
// bus is rebuilt by the SRC, whose output legitimately overshoots full
// scale on material mastered flat to 0 dBFS (measured: up to +3 dB).
// Stored as a magnitude in a LONG, every one of those readings had to
// be saturated to INT32_MAX, so the meter showed 0.0 dBFS for a signal
// 3 dB over and there was no way to see how hot anything really was.
//
// dB also puts the resolution where a meter needs it: near silence,
// where a linear magnitude has almost none.
#define EMUSBK_PEAK_SILENT   (-100000)   // = -1000 dB; "no signal"
#define EMUSBK_PEAK_MAX_CDB  ( 6000)     // clamp; the meter tops out at +6

// Gain is stored in CENTI-dB (dB × 100) so it stays an exact integer
// across the registry and the shared block. The bottom of the range is
// treated as -infinity (true silence), not as -60 dB.
#define EMUSBK_STRIP_GAIN_MIN    (-6000)   // = -inf
// +6 dB of boost, matching the meter's headroom above full scale: a
// fader that can push further than the meter can show would put a
// channel into a region with no indication of how far over it is.
// Gains already saved above this are clamped down on load.
#define EMUSBK_STRIP_GAIN_MAX    (  600)   // = +6 dB
#define EMUSBK_STRIP_GAIN_UNITY  ( 0)

// Pan is a stereo BALANCE control (members are stereo): -100 = hard
// left (right channel silent) … 0 = untouched … +100 = hard right.
// Linear taper, which is what DAW balance controls use — a
// constant-power law would raise the level of a centred stereo source.
#define EMUSBK_STRIP_PAN_MIN     (-100)
#define EMUSBK_STRIP_PAN_MAX     ( 100)

typedef struct EmusbkStrip {
    WCHAR name[EMUSBK_STRIP_NAME_CCH];  // member virtual's name; hub-written
    volatile LONG in_use;               // 1 = this slot is a live member
    volatile LONG gain_cdb;             // panel-written control fields
    volatile LONG pan;
    volatile LONG mute;
    volatile LONG solo;
    volatile LONG peak_l;               // hub-written, post-fader, read-and-
    volatile LONG peak_r;               // clear by the meter UI (centi-dBFS,
                                        // EMUSBK_PEAK_SILENT = nothing)
    volatile LONG streaming;            // member is publishing audio
    // Sticky per-channel clip: this strip's POST-FADER level passed full
    // scale on its own. Distinct from the master latch, which only says
    // the SUM overflowed — that can happen with every channel individually
    // well behaved, and this one names the channel to pull down.
    // Per STEREO CHANNEL, not one flag for the pair: a strip is stereo
    // and the two sides clip independently, so a single latch could not
    // say whether it was the left, the right, or both. Same total size
    // as the old `clip` + one reserved word, so strip[] does not move.
    volatile LONG clip_l;
    volatile LONG clip_r;
    // Which mix this member feeds: 0..EMUSBK_MIX_COUNT-1 for one of
    // them, or EMUSBK_MIX_ALL for every mix at once. Panel-written.
    // Taken from the reserved words rather than appended, so the strip
    // stride - and therefore every strip's offset - is unchanged.
    volatile LONG mix;
    // Fold this member to mono: both channels become 0.5 x (L + R).
    //
    // HALVED, not summed. A mono button is a compatibility check - you
    // press it to hear what collapses - so the level of CENTRED material
    // must not change when you do, or a phase problem is indistinguishable
    // from a loudness change. Summing would lift it 6 dB; dividing by
    // root two would lift it 3. Only halving leaves it alone, and it also
    // takes an out-of-phase pair to true silence, which is the thing the
    // check exists to reveal.
    //
    // The cost is that UNCORRELATED material - reverb tails, spaced mics,
    // detuned pads - drops about 3 dB, because independent signals add in
    // power rather than amplitude. That is not a fault; it is the answer:
    // it shows how much of the sound lives in the sides.
    //
    // Applied BEFORE the balance coefficients, so with mono on the
    // balance control becomes a real PAN - see the pump.
    volatile LONG mono;
    // WHICH SIGNAL the Mono button puts on both sides. FOLD is the
    // check above. LEFT and RIGHT are for a SOURCE that is mono - a mic
    // on one input of a stereo pair - which the fold would halve
    // (measured: a left-only mic came out 6 dB down, 2026-09-14); they
    // copy that one channel to both sides at full level. The balance
    // stays a pan in every case. Persisted per strip as `MonoSrc`.
    // Took the first reserved word, so the block's layout is unchanged.
    volatile LONG mono_src;             // EMUSBK_MONO_*
    LONG reserved[1];
} EmusbkStrip;

#define EMUSBK_MONO_FOLD   0
#define EMUSBK_MONO_LEFT   1
#define EMUSBK_MONO_RIGHT  2

// One mix's master strip. There are EMUSBK_MIX_COUNT of them and they
// are wholly independent: each sums its own members and has its own
// fader, balance, mute, dim and meters. The panel shows ONE at a time
// (EmusbkStripBlock::master_sel); the hub runs all of them every period.
//
// Splitting these out of the block, rather than appending a second set
// of master_* scalars, is what keeps "the master" one thing in the code:
// every site that used to touch g_strips->master_gain_cdb now touches
// m->gain_cdb for whichever mix it is working on, and the compiler finds
// any site that forgot to say which.
typedef struct EmusbkMasterMix {
    // Peaks, centi-dBFS, read-and-clear. Sampled BEFORE the int32 clamp:
    // measured after, they could never read above 0.0 and the meter
    // would say "exactly full scale" for every overload, which is the
    // one case worth seeing.
    volatile LONG peak_l;
    volatile LONG peak_r;

    // Output gain, applied to this mix's sum just before it is clamped
    // to int32. Panel-written, same centi-dB scale and range as a strip.
    //
    // The bus sums at unity with 53 bits of headroom, so nothing warns
    // you when a mix exceeds full scale — it is invisible right up to
    // the clamp, which hard-clips it in one step. This is the control
    // that lets you pull it back.
    volatile LONG gain_cdb;

    // Balance / mute / dim. Same scales as a strip's pan and mute, so
    // the panel's controls and the hub's gain maths are shared rather
    // than duplicated for the master.
    volatile LONG pan;
    volatile LONG mute;
    // Dim MOVES THE FADER to EMUSBK_MASTER_DIM_CDB rather than applying
    // a hidden offset on top of it, so the level you see is the level
    // you get. `dim` is only the button's lit state; the audio path
    // knows nothing about it.
    volatile LONG dim;
    // Where the fader was before dim took it down, restored on release.
    // Lives here rather than in the panel so a second panel instance —
    // or one restarted while dimmed — restores the same value instead
    // of stranding the mix at the dim level.
    volatile LONG dim_prev_cdb;

    // Sticky clip latch: the hub sets it whenever this mix's sum needed
    // clamping; the panel reads-and-clears it (click the indicator).
    // Latched rather than momentary because a clip is typically one
    // buffer long and would be missed between 60 ms meter ticks.
    // Per stereo channel, like the strips above: the meter has two lanes
    // and they clip independently.
    volatile LONG clip_l;
    volatile LONG clip_r;

    // Fold this mix to mono. Same law and same ordering as a strip's -
    // halved, and ahead of the balance - so the master's balance becomes
    // a pan for the folded mix exactly as a member's does.
    volatile LONG mono;
    // WHICH SIGNAL the master's Mono button puts on both sides, the same
    // three choices a member has (EMUSBK_MONO_*) and the same menu. The
    // MEANING differs because the input differs: a member's Left rescues
    // a mono SOURCE that the fold would halve, while a master's Left is
    // a monitoring choice - listen to one side of the mix - because a
    // mix is a stereo sum and has no mono source to rescue. Persisted as
    // `MasterMonoSrc`; took the first reserved word, so the layout of
    // everything before it is unchanged.
    volatile LONG mono_src;             // EMUSBK_MONO_*

    LONG reserved[2];
} EmusbkMasterMix;

typedef struct EmusbkStripBlock {
    volatile LONG generation;   // bumped when the hub rebuilds the list
    volatile LONG count;        // strips in use

    // Which mix the panel's master strip is currently SHOWING.
    //
    // Panel-written. It does NOT change what anyone hears: all four
    // mixes are summed and metered every period regardless, and the one
    // that reaches the hardware is fixed. A selector that silenced the
    // three mixes you were not looking at would be a very surprising
    // control.
    //
    // The hub reads it for exactly one thing: the WAV RECORDER takes the
    // mix being shown, so what you are metering is what lands in the
    // file. That is the one place where "which mix am I looking at" has
    // a consequence beyond the display.
    volatile LONG master_sel;

    LONG reserved[3];
    EmusbkMasterMix master[EMUSBK_MIX_COUNT];
    EmusbkStrip strip[EMUSBK_STRIPS_MAX];
} EmusbkStripBlock;

// Master fader position while dimmed — an ABSOLUTE level, not a
// reduction: engaging dim drives the fader here and releasing it puts
// the fader back where it was.
#define EMUSBK_MASTER_DIM_CDB (-2000)

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_STRIPS_H
