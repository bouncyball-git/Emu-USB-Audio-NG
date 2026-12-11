// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_internal.h - what the hub's translation units share.
//
// The hub was one 7,200-line file until 2026-09-05; it is now cut along
// its section seams (config, members, bus, destinations, aggregates,
// capture, supervisor, recorder, exports). Everything that crosses a
// seam is declared here: the shared constants and types, the globals,
// and the functions one unit calls in another. Anything not listed is
// private to its unit and stays static there.
//
// Internal to emusbk_asio.dll. The public surface is emusbk_hub.h.

#ifndef EMUSBK_HUB_INTERNAL_H
#define EMUSBK_HUB_INTERNAL_H

#include <math.h>             // log10 — peak levels are stored in dB

#include "../engine/emusbk_os.h"       // threads, events, locks, shared memory, tick, EMU_DBG*
#include "../engine/emusbk_engine.h"   // the streaming engine
#include "../engine/emusbk_contract.h" // shared state, ring names, hashes
#include "../engine/emusbk_settings.h" // the configuration the panel wrote
#include "../engine/emusbk_devname.h"  // what a box is called
#include "../engine/emusbk_box_hold.h" // rule A: a host holds a box's own entry
#include "../engine/emusbk_engine_settings.h" // the URB depth and poll every open obeys
// (emusbk_virtual.h no longer needed: the shared state, hashes and ring names are in the contract)
#include "emusbk_resampler.h" // swappable SRC (r8brain backend)
#include "emusbk_servo.h"
#include "emusbk_ring_io.h"   // the one ring reader / writer
#include "emusbk_delay.h"     // a box's output delay (the mixer's outputs)
#include "../engine/emusbk_ratemeter.h"     // multi-destination drift control law
#include "emusbk_strips.h"    // per-member channel strips (shared block)
#include "../model/emusbk_strip_dsp.h" // what a strip does to the sound: gain, balance, mono, peak dB
#include "emusbk_wavwriter.h" // master-bus file recorder
#include "emusbk_hub.h"
// EmuAggregateRingNameW / EmuAggregateReadMembers: the aggregate
// endpoint publishes one ring per member pair and we play them. The
// CONFIG contract only - the endpoint class is Windows/ASIO.
#include "emusbk_aggregate_cfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// timeBeginPeriod/timeEndPeriod for the pacer thread's 1 ms timer
// resolution (same requirement as the DAW-side silent timer).
#ifdef _WIN32
#pragma comment(lib, "winmm.lib")
#endif

// HKLM VirtualSlots\<slot>\Name and \Kind. The name reader is in
// emusbk_hub_shared.cpp; the kind reader and the slot count are the
// platform's (windows/shared/emusbk_slots.cpp, hub/emusbk_hub_host_posix.cpp).
int ReadVirtualSlotName(int slot, wchar_t* out, size_t out_chars);
int ReadVirtualSlotKind(int slot);   // EMU_SLOT_VIRTUAL / EMU_SLOT_BRIDGE

// (natural-order compare: EmuStrCmpNatural in emusbk_os.h - the SAME comparer the panel
                       // uses to order the routing matrix, so the mixer
                       // strips and the matrix columns cannot disagree.
extern const int kEmuVirtualSlotCount;

// ---------------------------------------------------------------------
// Constants and types, in the order the sections defined them.
// ---------------------------------------------------------------------
// What the supervisor decided the pump SHOULD look like this tick.
// Compared against the running pump's build parameters.
// Hardware destinations the bus can drive at once (multi-destination;
// see the per-device consumer section below): one engine per BOX, every
// box the hub tracks. Not EMUSBK_MAX_DESTINATIONS, which counts SINKS -
// an aggregate's members are one sink, one Router column, one status row
// (HubFoldAggRows) - and sized this list too, so an aggregate of four
// took every engine and a box ticked beside it never played (owner,
// 2026-12-01: "the aggregate is one box").
#define HUB_MAX_DESTS EMUSBK_MAX_DEVICES
// Vauxes the hub sends to at once - the limit the panel offers too.
#define HUB_MAX_VAUX EMUSBK_MAX_VAUX

typedef struct {
    int          hw_configured;    // MixerOut routes to a hardware column
    int          dev_idx;          // index into g_hub_devs, -1 = absent
    wchar_t      hw_key[32];       // "hw_<8hex>" of the destination

    // Multi-destination: every CONNECTED hardware column checked on the
    // MixerOut row. n_hw <= 1 leaves everything below unused and the hub
    // behaves exactly as it always has (device-paced, bit-transparent).
    // n_hw >= 2 forces the pacer and one consumer per device, because
    // two devices share no clock and neither may pace the other.
    int          n_hw;
    wchar_t      hw_keys[HUB_MAX_DESTS][32];
    int          hw_dev_idx[HUB_MAX_DESTS];
    // AN AGGREGATE ROUTE (MixerOut -> agg_<name>) adds EVERY connected
    // member, so the aggregate runs as one device at the bus rate - its
    // clock master always streams, and its S/PDIF carries the bus rate to
    // the members synced to it (owner, 2026-10-24). Only the member the
    // column's 1/2 | 3/4 cell chose plays the mix; the others play silence
    // and are there for the clock. hw_col is the routing column the
    // per-column settings (Mix) are keyed by: "agg_<name>" for those,
    // empty for an ordinary box, whose hw_ key IS its column. Any code
    // that moves hw_keys/hw_dev_idx entries moves these with them.
    int          hw_silent[HUB_MAX_DESTS];
    wchar_t      hw_col[HUB_MAX_DESTS][80];
    int          vin_configured;   // MixerOut routes to a virtual column
    wchar_t      vin_name[80];     // that virtual's name
    int          rate;             // bus rate: Mixer\Rate, or
                                   // EMUSBK_HUB_DEFAULT_RATE as fallback
    int          members_streaming; // members publishing audio right now
    int          hold_device;      // Mixer\HoldDevice: 1 = never release
    unsigned int members_sig;      // membership + liveness signature

    // Routed but NOT CONNECTED, for the status report ONLY: the absent
    // hw_ keys on the MixerOut row that an ASIO slot binding names, with
    // the name that binding gives the box. Never part of n_hw - a box
    // that is not there must not switch the bus to multi-destination -
    // and never part of dest_all_keys, which means "the hub holds it".
    // Stale port keys match no binding and stay out, as in the model.
    int          n_hw_absent;
    wchar_t      hw_absent_keys[HUB_MAX_DESTS][32];
    wchar_t      hw_absent_names[HUB_MAX_DESTS][40];
    // The aggregate column the absent key came through ("agg_<name>"),
    // empty for a plain box - so its row folds into the aggregate's
    // (HubFoldAggRows). Same for held keys below.
    wchar_t      hw_absent_cols[HUB_MAX_DESTS][80];

    // Routed, CONNECTED, and HELD by a host on the box's own ASIO entry
    // (rule A, CLAUDE2.md; EmuBoxHeldByHost): the hub yields it. For the
    // status report only, exactly like the absent list - never in n_hw,
    // never in dest_all_keys - with its own state, EMUSBK_HUB_PUMP_DEV_HELD.
    int          n_hw_held;
    wchar_t      hw_held_keys[HUB_MAX_DESTS][32];
    int          hw_held_dev_idx[HUB_MAX_DESTS];
    wchar_t      hw_held_cols[HUB_MAX_DESTS][80];
    // hw_key (above) names a HELD box: no destination is live and the
    // first routed one is held. Then the bus-wide pump_state is
    // EMUSBK_HUB_PUMP_DEV_HELD, not DEV_ABSENT - the box is right there.
    int          hw_key_held;
    // (VAUXES are not collected here any more: since the redesign's step
    // 2 a Vaux is an endpoint like a Vasio, `vin_<name>` on the MixerOut
    // row is a virtual sink to the bus, and its agent finds its own routes -
    // emusbk_hub_vaux.cpp.)
} HubDesired;

// Bus granularity. RATE-SCALED so the pacer period and every buffer
// derived from it stay roughly constant in TIME rather than in frames.
//
// A flat 256 frames is 5.3 ms at 48 kHz but 1.33 ms at 192 kHz, against
// a 1 ms timer granularity, with a cushion only two periods deep. That
// is exactly the observed failure curve: clean at 44.1/48, fine at
// 88.2, occasionally unsettled at 96, and crackling at 176.4/192.
// Scaling keeps ~5.3 ms at every rate.
#define HUB_BUS_PERIOD       EMUSBK_HUB_BUS_PERIOD   // base: 44.1 / 48 kHz (contract)

#define HUB_BUS_PERIOD_MAX   1024   // sizes the fixed scratch arrays

// From engine/emusbk_limits.h — see the warning there before changing it.
#define HUB_MAX_MEMBERS  EMUSBK_MAX_MIXER_MEMBERS

// Who paces the bus (HubPump.mode):
//   ENGINE — a hardware destination's OUT engine pulls via its packet
//            callback (device crystal is the clock).
//   PACER  — no hardware destination, OR two or more of them (no device
//            may pace then: they share no clock, so each becomes a
//            HubDest with its own cushion, converter and servo - no
//            master, none bit-transparent). A QPC-absolute-deadline
//            thread pulls at the bus rate so the MixerOut ring stays fed
//            (same proven pacing recipe as the DAW-side SilentTimerProc
//            — long-run-exact, no drift).
#define HUB_PUMP_MODE_ENGINE 0

#define HUB_PUMP_MODE_PACER  1

typedef struct {
    EmuShm                  map;
    EmuVirtualSharedState*  view;
    unsigned long           rpos;      // our cursor in the member's ring
    long                    src_rate;  // rate the resampler was built for
    EmusbkResampler*        rs;        // RATE converter: non-NULL when
                                       // member rate != bus rate
    // TRIM converter, in series after `rs`. Two are needed because no
    // single one can do both jobs: the fixed backend's ratio is set at
    // construction and cannot move, and the variable backend refuses
    // any nominal ratio outside +-200 ppm by construction
    // (emusbk_resampler_var.cpp). So `rs` changes the RATE and this
    // one tracks the CLOCK.
    //
    // Without it a cross-rate member walks - MEASURED at ~33 ppm on
    // 2026-08-20 - filling the queue until frames were dropped or
    // emptying it until the member starved. That measurement is why
    // cross-rate members were then banned at the endpoint, with
    // canSampleRate refusing every rate but the bus. This is the fix
    // that ban stood in for, so the ban goes with it.
    EmusbkResampler*        rs_trim;
    int                     starved;   // underrun hysteresis (see fill)
    wchar_t                 name[EMUSBK_STRIP_NAME_CCH];  // for its strip
    int                     strip_idx; // index into the shared strip block
    double                  cur_gl;    // gain actually applied last period
    double                  cur_gr;    // (ramp start for this one — no zipper)
    // Membership fade. A member joining or leaving mid-stream is a step
    // from (or to) silence at whatever the waveform happened to be — an
    // audible click. Both directions reuse the per-period gain ramp
    // above: joining starts the ramp at 0 instead of at its target, and
    // leaving retargets to 0 for one more period before release.
    //
    // One period is ~5.3 ms at EVERY rate — HubPeriodForRate scales the
    // period with the rate — so this is a fixed fade TIME, not a fixed
    // frame count that would shrink to 1.3 ms at 192 k.
    int                     leaving;   // ramp to silence, then retire
    volatile LONG           retired;   // pull finished the fade; safe to free

    // ---- Input drift servo (see HubMemberServo) ----
    //
    // A member's ring is written by ITS OWN clock — a capture device's
    // crystal, or a DAW's cadence — while this bus consumes at the bus
    // rate. Nothing made those agree: the cursor simply walked until it
    // starved (a silent period) or lapped (a resnap, i.e. a jump), every
    // few minutes, forever. Outputs had a servo for exactly this and
    // inputs did not.
    //
    // Same law and same discipline as HubDest: the RING backlog is the
    // elastic storage, smoothed because it is quantised to the period,
    // and a variable-ratio converter is trimmed in ppm to hold it at the
    // cushion.
    wchar_t                 ring[80];  // ring key ("hw_<hash>" / virtual name)
    // Times the runaway clamp threw frames away. A resnap is a HOLE in
    // the audio - it discards everything above the cushion in one go,
    // tens of ms - and it used to be entirely silent: no log, no
    // counter, nothing. The only evidence was a backlog that had
    // mysteriously halved between two 30 s samples, which is how it was
    // found (2026-08-24), and a click the user could hear.
    unsigned                resnaps;
    int                     on_bus_clock;  // shares the crystal that clocks
                                           // the bus: no drift is POSSIBLE,
                                           // so it keeps the exact copy path
    int                     servoed;   // running through the trim converter
    double                  integ;     // PI integrator, frame-seconds
    // The member's producer rate, MEASURED rather than inferred.
    //
    // The backlog this servo watches is the integral of the rate error,
    // so a PI on it alone has to integrate twice to find a constant that
    // is directly observable: how fast the producer's cursor advances,
    // against QPC. Measured in the harness (srctest test 7), handing the
    // loop that constant cuts settle from 81 s to 17 s and the excursion
    // from 62 to 25 frames, and stops the integrator carrying the whole
    // drift (125 ppm of trim authority spent holding a number it could
    // have been given).
    // The cursor AND the clock are sampled TOGETHER, in the fill.
    //
    // Sampling the cursor here and the time in the servo tick pairs a
    // count with a clock read from a different instant - the count's
    // interval ends at the last fill, the time's up to a period later.
    // On a 500 ms window that is ~10000 ppm of error per sample, which
    // averages down slowly and never quite goes. Measured 2026-08-23: it
    // made the steady-state trim WANDER MORE than no feed-forward at all
    // (tail spread 506 ppm against 196), which is the same mistake as
    // anchoring a schedule on when a callback ran instead of when it was
    // due. Take both readings at the same moment and the pairing is
    // exact.
    unsigned long           obs_wpos;  // producer cursor ...
    LARGE_INTEGER           obs_qpc;   // ... and the instant it was read
    unsigned long           meter_wpos;// what the servo tick last consumed
    LARGE_INTEGER           meter_qpc;
    EmusbkRateMeter         meter;
    double                  avail_ema; // smoothed ring backlog
    int                     ring_avail;    // raw backlog (diagnostic)
    int                     ring_cushion;  // its target
    int                     drift_ppm;     // last applied trim
    int                     servo_sat;     // trim on its rail
    int                     servo_clamped; // converter refused the ratio
    // Per-member starve COUNT. `starved` above is only a hysteresis
    // latch, so the bus-wide "starved N times" was the sole evidence a
    // member had ever lost - and with several members it never said
    // WHICH one. That is the question worth answering.
    unsigned int            starves;

    // HAS A PRODUCER EVER WRITTEN to this member since we joined it?
    //
    // A starve is only a dropout if there was a stream to drop. The
    // cursor is seeded one cushion BEHIND the write head, so a member
    // whose host writes nothing still reads as fed for a cushion's worth
    // of stale ring, drains it over the next few periods, and only then
    // takes the starve edge - counting a dropout for audio that never
    // played. `starves` is gated on this so the count means what it says.
    unsigned long           seed_w;    // the producer's cursor when we joined
    int                     ever_fed;  // and whether it has moved since
} HubMixSrc;

typedef struct {
    // Build parameters — the supervisor compares these against the
    // fresh HubDesired every tick and rebuilds on any mismatch.
    int          mode;             // HUB_PUMP_MODE_*
    wchar_t      hw_key[32];
    wchar_t      dev_path[256];
    wchar_t      vin_name[80];     // PACER: destination virtual
    int          rate;             // bus rate (Hz) this bus was built for
    // The width the engine actually opened, and which pair of it the
    // mix feeds. See HubPumpPacketCb.
    int          out_ch;           // 2 or 4, from EngineGetInfo
    int          out_pair;         // 0 = channels 1/2, 1 = 3/4
    int          pair_silent;      // supervisor: the pair is not in the stream, and was said
    unsigned int members_sig;
    int          play_1ms;         // the alt form opened with (HubPlaybackPrefer1ms)
    int          urbs;             // URBs in flight opened with (HubEngineUrbs)

    EmusbkEngine* engine;          // ENGINE mode only
    EmuThread     worker;
    EmuEvent      stop_evt;        // manual-reset; PacketCb/pacer poll it
    volatile LONG died;            // EngineRun exited without our stop

    // MixerOut ring producer (phase C): the bus is published into the
    // shared mapping named from the literal "MixerOut" so destination
    // virtuals consume it as an ordinary source. Always open while the
    // bus runs — a virtual destination added mid-run just works.
    // ONE MIXEROUT RING PER MIX. Every mix is summed and mastered every
    // period anyway; publishing each one is what lets a destination be
    // routed to something other than Mix0.
    //
    // Mix 0 keeps the bare name "MixerOut" - the name every existing
    // consumer opens, and the one a default install uses - so the
    // common path is exactly what it was. Only Mix1..3 take a suffix.
    EmuShm                 out_map[EMUSBK_MIX_COUNT];
    EmuVirtualSharedState* out_view[EMUSBK_MIX_COUNT];
    LONG                   out_cookie;

    // Which mix this pump packs TO THE WIRE in engine mode - the single
    // hardware destination's choice. Written by the supervisor from the
    // registry and read once per period by the audio thread, so the
    // registry is never touched on the audio path.
    volatile LONG          stage_mix;

    // ENGINE mode: the DEVICE's shared state (same mapping the hardware
    // ASIO driver publishes). While the pump streams, the hub is the
    // device's client and must say so — the panel's Devices tab reads
    // this for its "In use by" / Status / Rate / Buffer columns, and a
    // device held by the hub with nothing reported there is exactly how
    // "why can't my app open the 0204" became a mystery.
    EmuShm          dev_map;
    EmuSharedState* dev_view;
    unsigned int    dev_hash;       // claim refcount key

    HubMixSrc    mix[HUB_MAX_MEMBERS];
    int          n_mix;
    // Guards mix[]/n_mix between the pull (engine or pacer thread) and
    // the supervisor, which now edits membership IN PLACE instead of
    // rebuilding the whole pump. The supervisor does every blocking
    // step — opening mappings, closing resamplers — OUTSIDE this lock
    // and holds it only to splice already-prepared entries in or out,
    // so the audio thread never waits on I/O.
    EmuLock          mix_lock;
    int              mix_lock_ok;

    // Staging + accumulation scratch. Fixed to HUB_BUS_PERIOD; the
    // whole pump struct lives on the heap.
    int          period;                      // frames per pull, per rate
    LONG         stage[HUB_BUS_PERIOD_MAX * 2];   // interleaved int32 stereo
    long         stage_pos;                   // frames consumed of stage
    // ONE ACCUMULATOR PER MIX. A member sums into the one it is
    // assigned to, so the per-sample work is unchanged - each member is
    // still added exactly once - and only the zeroing and the master
    // stage multiply by the mix count. 16 KB each, four of them.
    double       acc[EMUSBK_MIX_COUNT][HUB_BUS_PERIOD_MAX * 2];
    // Which accumulators a member wrote THIS period. The pull clears
    // only those at the start of the next one, and the master stage
    // runs its per-frame math only for those; an idle mix costs a
    // silence write into its ring and nothing else (audit Phase 1: the
    // whole 64 KB was cleared and all four mixes were processed every
    // period, whether or not anything fed them).
    int          acc_used[EMUSBK_MIX_COUNT];
    double       pop[HUB_BUS_PERIOD_MAX * 2];
    double       trim[HUB_BUS_PERIOD_MAX * 2];   // SRC backlog-trim scratch

    unsigned int underruns;        // member starve TRANSITIONS (not ticks)

    // When this pump began, for telling a PRIMING resnap from a real
    // one. A pump rebuild carries its members across ("respliced:
    // carried=1"), and a carried member's read cursor still points at
    // audio queued for the OLD rate and period. The clamp discards it,
    // which is correct - that audio is for a configuration that no
    // longer exists - but it was logged in exactly the words a genuine
    // runaway uses, so a routine rate change read as a fault.
    ULONGLONG    started_ms;

    // PACER mode: the IDEAL QPC instant of the period the pull is
    // producing, set by the worker before each HubBusPull and written
    // into every mix ring's commit stamp (EmuRingCommitAt). Ideal, not
    // actual, so the worker's millisecond wait granularity never reaches
    // the consumers' phase measurement. Zero in ENGINE mode, where the
    // pull stamps the moment it ran.
    LONGLONG     pace_due_qpc;

    // Pulls so far: one per period the bus produced, whichever cadence
    // drove it. Frames per second = pulls * period / elapsed, which is
    // the bus rate measured directly rather than inferred through a
    // member's servo - the supervisor's 30 s trace prints it.
    volatile LONG pulls;
    volatile LONG out_frames;      // frames handed to the device (engine mode), exact
    volatile LONG out_packets;     // packets those frames went into
    // ENGINE mode's box, its OUTPUT DELAY (emusbk_delay.h): opened with the
    // pump, its `want` set by the supervisor from the box's stored delay.
    EmuDelayLine delay;
} HubPump;

// Supervisor ticks (500 ms each) to keep holding the hardware after the
// last member stops STREAMING — rides out track changes instead of
// re-opening the device on every gap.
#define HUB_IDLE_LINGER_TICKS  2

// Silence-based release. Members that keep their ASIO stream open while
// producing nothing (most ASIO hosts and DAWs) would otherwise
// hold the device forever, so the bus also watches its own output: after
// this long without a sample above the noise floor, the hardware is
// released even though the members are still "streaming".
//
// Threshold is ~-114 dBFS in int32 terms: far below anything audible,
// far above the ±1-2 LSB of dither a 24-bit source may emit at "silence".
#define HUB_SILENCE_RELEASE_MS   10000

#define HUB_SILENCE_THRESHOLD    4096

// Publish "the hub is streaming this device" into the device's shared
// state — the same mapping (and FNV-1a-of-instance-id name) the
// hardware ASIO driver uses, so every existing reader works unchanged.
// ---------------------------------------------------------------------
// Device claim refcount.
//
// The hub can hold ONE device through TWO independent paths at the same
// time: the playback pump (iface 1) and a capture engine (iface 2). Both
// publish into the SAME device shared block, so an unconditional
// "streaming = 0" on teardown of either one wipes the other's claim — the
// device is still held and refusing clients, while the panel reports it
// Idle. Reference-count the claim instead and clear only on the last
// release.
//
// NO LONGER supervisor-thread only. The panel's bridge agent holds a
// device for a direct Bridge -> hardware route, from its own thread, and
// it used to publish the claim by writing the flags itself. Two
// independent claim systems on one block: the agent set streaming, a
// capture tick added a refcount the agent knew nothing about, and the
// untick dropped that count to zero and cleared streaming out from under
// a route that was still playing. The Devices tab then read "Open" for a
// device with audio coming out of it, owned by nobody.
//
// So there is ONE table, it lives here, and everything - pump, capture,
// destination, and the agent through EmusbkHubDeviceClaim - goes through
// it. Which means it now needs a lock.
// ---------------------------------------------------------------------
// Distinct devices that can hold a claim at once. Claims are keyed by
// instance-id hash, and only a CONNECTED device can be claimed, so the
// true bound is the device table; twice that leaves room for a device
// re-enumerated under a new instance while its old claim drains. Sized
// from the table rather than written as a number (audit H12), and an
// overflow is now logged rather than silently uncounted - see
// HubDevClaimAdd.
#define HUB_CLAIM_SLOTS (2 * EMUSBK_MAX_DEVICES)

// ---------------------------------------------------------------------
// What counts as a mixer member — the SINGLE answer.
//
// Two kinds of source can be ticked into the MixerIn column:
//
//   * a VIRTUAL, whose ring is written by whatever host plays into it;
//   * a HARDWARE CAPTURE row, whose ring the hub itself publishes from
//     the device's iso IN stream (see HubCaptureCreate — the ring is
//     named after the hw_ row key, exactly like a virtual's).
//
// Hardware rows used to be silently ignored here, so ticking
// "<device> in -> Mixer In" stored a value nothing ever read: no strip,
// no audio, no owner, and a tick that stayed ticked. Worse, routing the
// device into a virtual instead did not help, because capture fills a
// virtual's INPUT ring while this scan reads its OUTPUT ring.
//
// Both consumers — the audio pump and the strip/status scan — go through
// this one function. They used to carry their own copy of the loop, which
// is precisely how a member could exist for the audio path but not the
// UI, or the reverse.
typedef struct {
    wchar_t ring[80];    // ring key: virtual name, or "hw_<hash>"
    wchar_t label[80];   // display name: "Vasio1", or "Tracker Pre in"
} HubMemberRef;

// The first periods of a pump are not the cost of a period.
//
// Measured: the first pull ran 228 ms against a 5.3 ms budget - 43x
// over - because that one call constructs the resamplers, first-touches
// the 64 KB accumulator and faults in the rings. A high-water mark that
// never decays then latches that number forever and the peak stops
// meaning anything about steady state, which is what it exists to
// report. So the first HUB_PULL_WARMUP periods feed neither the mean
// nor the peak nor the over count.
//
// This DISCOUNTS startup, it does not hide it: the warm-up is bounded
// and the over count that follows it is exact, so a genuinely slow
// period during playback still shows on the first occurrence.
#define HUB_PULL_WARMUP 64

typedef struct {
    wchar_t hw_key[32];
    wchar_t name[80];                // friendly family name, for status
    // WHICH RING this destination plays.
    //
    // Empty means the mixer bus - resolved per the sink's Mix setting,
    // which is what every destination did before aggregates existed and
    // is left byte-for-byte unchanged. Non-empty names a ring outright:
    // an aggregate's member pair, whose mix has no meaning.
    wchar_t src_ring[80];
    // The routing column the Mix is read under when it is not the box's
    // own hw_ key: "agg_<name>" for a member of a routed aggregate
    // (HubDesired.hw_col). Empty: the hw_ key is the column.
    wchar_t col_key[80];
    // A member of a routed aggregate that runs for the CLOCK and plays
    // silence (HubDesired.hw_silent). Flipped live when the column's pair
    // moves: the stream, its cursor and its servo all carry on, only the
    // samples on the wire are zero.
    volatile LONG silent;
    wchar_t dev_path[256];
    int     rate;                    // bus rate this consumer was built for
    // Times the runaway clamp threw frames away on the way OUT to this
    // device. Same reasoning as the member counter: a resnap is a hole,
    // and a silent hole is one nothing can be proved about.
    unsigned resnaps;
    // When THIS destination started. Not the pump's clock: a device can
    // be added to a pump that has been running for hours, and its first
    // read still finds a backlog queued before it existed.
    ULONGLONG started_ms;

    // MixerOut ring consumer state (mirrors HubMixSrc's read side).
    EmuShm                 in_map;
    EmuVirtualSharedState* in_view;
    unsigned long          rpos;
    int                    snapped;  // cursor placed at the live edge
    // PLACEMENT IS EXTERNAL for an aggregate's members.
    //
    // Each destination otherwise snaps its own cursor in its own packet
    // callback, and `ring_wpos` advances one whole period per publish -
    // so whichever member happens to read after the next publish places
    // itself exactly one period late. Measured on three devices: a clean
    // session snaps all members at w=16128, a bad one at 12032 / 12288 /
    // 12544, exactly 256 apart, and those tracks then play 5.3 ms apart
    // for the whole session.
    //
    // With this set the audio thread never snaps: it feeds silence until
    // the supervisor has placed every member of the aggregate together,
    // in one pass, from one thread. Costs a few milliseconds of silence
    // at session start.
    int                    ext_place;
    volatile LONG          placed;
    // HARDWARE SYNC, PLAYBACK (owner, 2026-10-20): NO CONVERTER in a
    // pinned member's path. `bypass` = the fill copies the ring straight
    // into `stage` - the box gets the host's samples, bit for bit. Latched
    // when the member is PLACED (HubAggPlaceCursors, from g_agg_pinned),
    // so it never switches on mid-stream; cleared by the sweep the moment
    // sync is lost, with `rs_reset`, which the audio thread (the owner of
    // `rs`) takes at the top of its next fill: ResamplerReset, so the
    // converter starts clean instead of playing audio from before.
    volatile LONG          bypass;
    volatile LONG          rs_reset;
    // A RE-placement (hardware sync returning) sets this with the cursor:
    // the packet callback drops the rest of its staged period, so every
    // member starts the new audio on its very next packet instead of when
    // its own stage happens to run out - up to a period apart, measured
    // as -125 / -128 / +19 frames after a re-alignment. Until it is taken
    // the member counts as unplaced (HubDestHeld), so no fresh audio is
    // staged and then thrown away.
    volatile LONG          restage;
    // PLACE AT THE FILL (2026-10-22): set with `placed`; the audio thread
    // takes it at the fill that starts the new audio and puts the cursor
    // where the producer's commit stamp says it should be at THAT instant
    // (HubDestTimedRpos). The supervisor's own placement lands up to a USB
    // transfer earlier than the consumption it is for, and each member's
    // fill comes at its own box's packet phase.
    volatile LONG          place_at_fill;
    // The lead the time placement used (HubDestTimedRpos); 0 = placed by
    // frames. While set, the bypass publishes its depth IN TIME against it
    // (ring_avail / ring_cushion), so the endpoint's pacer - which follows
    // the master's output depth when no inputs are open - holds exactly
    // what was placed rather than pulling it toward the frame cushion.
    unsigned long          lead;
    int                    lead_off;   // consecutive fills off the lead (HubDestFillDirect)
    unsigned long long     dbg_ms;     // debug builds: the once-a-second depth print
    // Debug builds: a time-locked starve's start (head, cursor) and its fills,
    // printed if the lap guard then fires on this locked output.
    unsigned long          dbg_sw, dbg_sr;
    long                   dbg_sf;
    // The producer's `streaming` was seen off since the last placement: a
    // NEW host session for a time-locked output (HubDestFill), which a stall
    // inside one session is not.
    int                    host_was_off;
    // The lead hold's own wait: shallower than the lead, the cursor held
    // still until the host's audio reaches it (HubDestFillDirect). Not a
    // starve - a time-locked starve keeps the cursor moving.
    int                    lead_hold;
    // For the sync guard (HubAggSyncGuard): a placement - a new session, a
    // new host buffer, a re-alignment - bumps `place_gen`, and the guard
    // takes its baseline again; the lead hold's SMALL corrections (about
    // its tolerance: a slow walk, which is what a box on the wrong clock
    // does) add up in `drift_corr`, which the guard adds back to the depth
    // it watches, so holding the lead never hides drift from it.
    volatile LONG          place_gen;
    long                   drift_corr;
    // SOFTWARE CLOCK START (aggregate members on the converter path,
    // 2026-10-22). A placement asks the servo - the integrator's owner, on
    // the supervisor - to start again (`servo_reseed`): from this box's
    // remembered long-window offset when the hub has one (HubDestServo).
    volatile LONG          servo_reseed;
    // The averaged placement (HubDestFill's TRIM, aggregate members): the
    // measure summed since `place_t0` (0 = not started), applied once the
    // window has run. Audio thread.
    ULONGLONG              place_t0;
    double                 place_sum;
    long                   place_n;
    // The producer's last commit stamp and period as this member last saw
    // them (HubDestFill): a changed period, or a gap of more than three, is
    // a new host session, and the member is placed again. Audio thread.
    LONGLONG               host_stamp;
    unsigned long          host_per;
    int                    starved;

    EmusbkResampler* rs;             // VAR backend; ratio driven by the servo
    EmusbkEngine*    engine;
    EmuThread        worker;
    EmuEvent         stop_evt;
    volatile LONG    died;

    EmuShm          dev_map;         // device shared state ("In use by")
    EmuSharedState* dev_view;
    unsigned int    dev_hash;        // claim refcount key

    // The width the engine actually opened, and which pair of it this
    // route feeds. See HubDestPacketCb.
    int    out_ch;                   // 2 or 4, from EngineGetInfo
    int    out_pair;                 // 0 = channels 1/2, 1 = 3/4
    int    pair_silent;              // supervisor: the pair is not in the stream, and was said
    int    play_1ms;                 // the alt form opened with (HubPlaybackPrefer1ms)
    int    urbs;                     // URBs in flight opened with (HubEngineUrbs)
    // THE ENDPOINT'S HARDWARE CLOCK (EmuAggClock): an aggregate member's
    // packet callback counts what it plays into `clk` and signals
    // `clk_evt` while `clk_on` - set by the supervisor while this member
    // is the pinned clock master (HubAggClockService). Opened once and
    // kept to the destroy, after the engine has stopped: the callback
    // reads them on the engine's thread.
    EmuShm       clk_map;
    EmuAggClock* clk;
    EmuEvent     clk_evt;
    volatile LONG clk_on;
    int    period;
    LONG   stage[HUB_BUS_PERIOD_MAX * 2];
    long   stage_pos;
    // Frames the LAST fill staged - what the packet callback plays before
    // it fills again. A period on the converter path; ONE USB TRANSFER on
    // the bypass (HubDestFillDirect), so a hardware-synced member needs a
    // transfer of lead rather than a 5 ms period of it. Set by the fill
    // that staged them, so a switch between the paths never plays past
    // what was written.
    long   stage_len;
    double pop[HUB_BUS_PERIOD_MAX * 2];
    LONG   push[HUB_BUS_PERIOD_MAX * 2];

    // Drift servo state (see HubDestServo).
    double integ;              // PI integrator, frame-seconds
    int    drift_ppm;          // last APPLIED ratio (feed-forward + trim)
    int    ff_ppm;             // MEASURED crystal offset (feed-forward only)
    int    ring_avail;         // its ring's backlog, frames (raw, quantised) - MixerOut,
                               // or an aggregate pair's; while `lead` is set, the
                               // depth IN TIME against it (HubDestFillDirect)
    double avail_ema;          // smoothed backlog — what the servo reads:
                               // ring with its phase recovered + converter
                               // queue, centred on the cushion
    double store_ema;          // smoothed ring + converter, NO phase term:
                               // the aggregate alignment pass compares
                               // members on this, as it always did
    int    place_pending;      // a priming resnap happened; the next fill's
                               // measurement moves the cursor so that the
                               // measure IS the target (see HubDestFill)
    int    place_done;         // ...and once it has, the priming clamp stands
                               // down: the placed ring legitimately sits above
                               // the clamp's threshold, and the two fought
    int    in_priming;         // the fill's view of "first second since start";
                               // the servo reads this rather than the clock
    // The device's rate, MEASURED from what it demands.
    //
    // Unlike a mixer member - where the observable is a sampled cursor,
    // and the measurement proved too noisy to be worth acting on - a
    // destination is told exactly how many frames the device wants, in
    // its packet callback. That count is exact and spans the whole
    // interval, so it pairs cleanly with one clock read. Same signal the
    // bridge servo uses, and that one works.
    volatile LONG   drain;     // frames demanded since the last servo tick
    LARGE_INTEGER   meter_qpc;
    EmusbkRateMeter meter;
    EmusbkRateStamp meter_stamp;                 // {frames, QPC} paired on the packet thread
    LONGLONG        meter_last_frames, meter_last_qpc;
    int    mix;                // which mix this sink is routed to
    int    ring_cushion;       // its target: HubCushionForDest plus align_bias, or
                               // the lead while one is set (HubDestFillDirect)
    // ALIGNMENT PADDING, aggregates only; 0 everywhere else. Set ONCE
    // (see HubAggCalibrate) and never adjusted again while the member
    // set holds - the version that recomputed it per tick chased its
    // own measurement and railed every trim.
    int    align_bias;
    int    queue_frames;       // converter output depth (diagnostic only)
    int    servo_clamped;      // ratio fell outside the converter's window
    int    servo_saturated;    // trim on its rail — converging, or stuck
    int    servo_settled;      // a valid feedback measurement has arrived

    unsigned int underruns;
    // The box's OUTPUT DELAY (emusbk_delay.h) - a MIXER destination's only
    // (src_ring empty); an aggregate endpoint's destinations have none, so
    // their line stays unopened and does nothing.
    EmuDelayLine delay;
} HubDest;

// The law itself lives in emusbk_servo.h so srctest can close the loop
// against it with no hardware. Only the plumbing is here.
#define HUB_SERVO_DT_S      0.5                    // supervisor tick

// Sized by DEVICES, not by EMU_AGG_MAX_PAIRS.
//
// This table holds every aggregate's destinations at once, not one
// aggregate's - so the mixer's 4-destination ceiling is the wrong
// number and it fails in the worst way: a second streaming aggregate
// finds no free slot and its pairs simply never open, with nothing said
// anywhere. A machine cannot have more aggregate destinations than it
// has devices, so that is the honest bound.
#define HUB_MAX_AGG_DESTS  EMUSBK_MAX_DEVICES

#define HUB_AGGCAP_CHUNK   512      // frames moved per pair per pass

typedef struct {
    wchar_t owner[80];
    int     pair;
    wchar_t hw_key[32];
    int     rate;

    EmuShm                 in_map;      // the member's capture ring
    EmuVirtualSharedState* in_view;
    unsigned long          rpos;
    int                    snapped;

    EmusbkResampler* rs;

    EmuShm                 out_map;     // the aligned ring we publish
    EmuVirtualSharedState* out_view;

    // THE MASTER IS COPIED, NOT CONVERTED.
    //
    // Its capture comes off the same crystal the endpoint's cadence
    // follows, so there is nothing for a converter to correct: the two
    // rates are the same rate. Running one anyway would resample the
    // one member the clock-master setting exists to leave alone, which
    // made the master transparent on output and not on input - half a
    // promise, and the half nobody could see.
    //
    // Tracked per tick from g_agg_pinned, so a change of clock (hardware
    // sync established or lost) switches this member between copy and
    // convert live. Every member is pinned while the aggregate is
    // hardware-synced: they all run on the master's crystal.
    int    pinned;

    // Servo state. `age` is the endpoint's, read from its stats block.
    //
    // SERVOED ON THE SMOOTHED AGE, not the raw one. The endpoint
    // publishes a cursor distance that moves by a whole period every
    // period, so the raw value is quantised to exactly the step the
    // loop is trying to null - feed a PI that and it winds up against
    // its own quantisation. Every other servo here already smooths
    // (HubMixSrc/HubDest keep avail_ema); this one did not, and the
    // reference implementation for this whole problem - zita-ajbridge -
    // averages its loop error over a quarter second before using it.
    double age_ema;
    double integ;
    int    ppm;
    int    age;
    int    target;
    int    settled;      // the endpoint has published an age at least once
    int    saturated;
    unsigned resnaps;
    // When the endpoint's age last went live (a placement), 0 = not live:
    // the servo holds while the endpoint averages and trims (HubAggCapServo).
    ULONGLONG live_since;
} HubAggCap;

// How long after a member set changes before its depths mean anything.
// The dest servo's time constant is 16 s and it starts by filling a
// cushion from empty; sampling before it has arrived would freeze a
// transient as if it were steady state.
#define HUB_AGG_SETTLE_MS  25000

// One capture per CONNECTED device: HubManageCaptures keys its slots by
// device index, so this is the device table's size or the devices past
// it can never be captured. It was a flat 4 against a table of 8, and a
// fifth device's capture route silently did nothing (audit H12).
#define HUB_MAX_CAPTURES  EMUSBK_MAX_DEVICES

typedef struct {
    wchar_t       hw_key[32];       // row key = ring name
    wchar_t       dev_path[256];
    int           rate;             // device's last-set rate
    // The width the engine actually opened, and which pair of it this
    // capture reads. See HubCaptureCb: a 4-channel frame is 12 bytes,
    // and the callback must not assume otherwise.
    int           in_ch;            // 2 or 4, from EngineGetInfo
    int           in_pair;          // 0 = channels 1/2, 1 = 3/4
    int           cap_1ms;          // the alt form opened with (HubCapturePrefer1ms)
    int           urbs;             // URBs in flight opened with (HubEngineUrbs)
    EmusbkEngine* engine;
    EmuThread     worker;
    EmuEvent      stop_evt;
    volatile LONG died;
    EmuShm                 map;     // the hw_<hash> ring
    EmuVirtualSharedState* view;
    // The DEVICE's shared state — the same mapping the hardware ASIO
    // driver uses. The playback pump has always published this (see
    // HubDevStateOpen); capture did not, so a device the hub was actively
    // capturing showed as "Idle" in the panel's device list while
    // simultaneously refusing every other client with SetAlt BUSY. One
    // piece of state, two readers, disagreeing.
    EmuShm                 dev_map;
    EmuSharedState*        dev_view;
    unsigned int           dev_hash;   // claim refcount key
    unsigned int           tap_hash;   // the box's hash from hw_key, for the host's capture tap
    // The ring's OPEN-TOKEN event. VirtualRingLiveness judges "is a host
    // present" by this event, not by the section existing — so without it
    // every reader called a running capture "no host", the member counted
    // as not streaming, and the mixer bus never started. The capture IS
    // the host of this ring and has to say so the same way an app does.
    EmuEvent               open_evt;
} HubCapture;

// ---------------------------------------------------------------------
// Globals shared across units. Defined in the unit named.
// ---------------------------------------------------------------------
// emusbk_hub_config.cpp
extern const wchar_t* const kRoutingKeyFmt;
extern const wchar_t* const kMixerKey;
extern EmuRwLock g_hub_lock;
extern EmuSingleton g_hub_mutex;
extern EmuThread g_hub_thread;
extern EmuEvent g_hub_stop;
extern int g_hub_running;
extern int g_hub_foreign;
extern EmusbkHubStatus g_hub_snapshot;
extern EmusbkDeviceInfo g_hub_devs[EMUSBK_MAX_DEVICES];
extern int g_hub_n_devs;
// What each of g_hub_devs is CALLED - "0404 (2)" - filled with it by
// HubRefreshDevices. The label of its strip, its rows and its lines, the
// same name the panel shows (engine/emusbk_devname.h).
extern wchar_t g_hub_dev_name[EMUSBK_MAX_DEVICES][EMUSBK_DEV_NAME_CCH];
// emusbk_hub_members.cpp
extern HubPump* g_pump;
extern unsigned int g_pump_backoff;
extern unsigned int g_pump_fails;
extern int g_pump_fail_state;
extern unsigned int g_pump_idle_linger;
extern EmusbkStripBlock* g_strips;
extern volatile ULONGLONG g_last_signal_ms[EMUSBK_MIX_COUNT];
extern volatile LONG g_silence_released[EMUSBK_MIX_COUNT];
extern EmuEvent g_hub_wake;
// Set g_hub_wake from outside the hub's own threads, only while it runs
// (audit 2 H4): see the definition.
void HubWakeFromOutside(void);
extern volatile LONG g_cushion_in_frames;
extern volatile LONG g_cushion_out_frames;
// emusbk_hub_rec.cpp
extern volatile LONG g_rec_active;
extern float g_rec_scratch[HUB_BUS_PERIOD_MAX * 2];
// emusbk_hub_bus.cpp
extern volatile LONG g_pull_us_mean_x16;
extern volatile LONG g_pull_us_max;
extern volatile LONG g_pull_budget_us;
extern volatile LONG g_pull_over;
extern volatile LONG g_dest_us_mean_x16;
extern volatile LONG g_dest_us_max;
extern volatile LONG g_dest_over;
extern volatile LONG g_dest_warm;
extern volatile LONG g_load_prof;
// emusbk_hub_dest.cpp
extern HubDest* g_dests[HUB_MAX_DESTS];
// emusbk_hub_agg.cpp
extern HubDest* g_agg_dests[HUB_MAX_AGG_DESTS];
extern wchar_t g_agg_owner[HUB_MAX_AGG_DESTS][80];
extern int g_agg_pair [HUB_MAX_AGG_DESTS];
extern int g_agg_pinned[HUB_MAX_AGG_DESTS];
extern int g_agg_is_ref[HUB_MAX_AGG_DESTS];
extern int g_agg_sync_seen[HUB_MAX_AGG_DESTS];
extern int g_agg_sync_hold[HUB_MAX_AGG_DESTS];
// Sweeps (500 ms each) a sync returning mid-session must hold before the
// members pin and re-align: a box that has just switched its clock is
// still settling (emusbk_hub_supervisor.cpp, the aggregate sweep).
#define HUB_SYNC_SETTLE_TICKS 6
extern HubAggCap* g_agg_caps[HUB_MAX_AGG_DESTS];
// emusbk_hub_capture.cpp
extern HubCapture* g_caps[HUB_MAX_CAPTURES];

// ---------------------------------------------------------------------
// Functions called across units. Defined in the unit named.
// ---------------------------------------------------------------------
// emusbk_hub_config.cpp
int ReadRoutingDword(const wchar_t* row, const wchar_t* value, DWORD* out);
unsigned long HubOutputDelayUs(const wchar_t* hw_key);   // a box's output delay, us
int VirtualRingLiveness(const wchar_t* name);
int HubDeviceClockedRate(const wchar_t* hw_key);
void HubRefreshDevices(void);
int HubFindDeviceByHwKey(const wchar_t* hw_key);
int HubValidRate(int hz);
int HubPickAlt(int prefer_1ms, int rate_hz, int channels, unsigned char* alt, int* rate_id);
// The 1 ms preference for a PLAYBACK open on this device: the contract's
// rule (EmuPlaybackPrefer1ms) over the box's poll setting
// (HubEngineSettingsByHwKey), with duplex = a capture row wanted on it.
// The pump and the destinations record what they opened with and the
// supervisor rebuilds them when this answer changes.
int HubPlaybackPrefer1ms(const wchar_t* hw_key, int rate_hz);
// The same for a CAPTURE open (EmuCapturePrefer1ms).
int HubCapturePrefer1ms(const wchar_t* hw_key, int rate_hz);
// emusbk_hub_capture.cpp: the URB depth and poll a box is opened with - its
// aggregate's for a member, else its own (engine/emusbk_engine_settings.h).
void HubEngineSettingsByHwKey(const wchar_t* hw_key, EmuEngineSettings* out);
// Its URB depth alone, for the rebuild checks.
int HubEngineUrbs(const wchar_t* hw_key);
// emusbk_hub_members.cpp
int HubPeriodForRate(int rate_hz);
int HubPumpPriming(const HubPump* p);
void HubStripsOpen(void);
void HubStripsClose(void);
unsigned long HubCushionForView(const EmuVirtualSharedState* v, long v_rate, int bus_rate, long period);
unsigned long HubCushionForMember(const EmuVirtualSharedState* v, long v_rate, int bus_rate, long period);
unsigned long HubCushionForDest(const EmuVirtualSharedState* v, long v_rate, int bus_rate, long period);
void HubBusOpenOutRing(HubPump* p);
void HubBusCloseOutRing(HubPump* p);
void HubBusOutRingsRelease(void);         // the keeper handles, at the hub's stop
void HubDevClaimAdd(unsigned int hash, EmuSharedState* d, int rate);
void HubDevClaimRelease(unsigned int hash, EmuSharedState* d);
// emusbk_hub_shared.cpp - the non-hub holder's claim (a virtual's direct
// route, a hardware ASIO entry): same block, same write rule, no
// hub_claim, no refcount. See the definition.
void HubDevHostClaim(EmuSharedState* d, int rate, int frames);
void HubDevHostRelease(EmuSharedState* d);
void HubDevHostBuffers(EmuSharedState* d, int frames);
void HubDevHostStop(EmuSharedState* d);
void HubDevStateOpen(HubPump* p, const wchar_t* instance_id);
void HubDevStateClose(HubPump* p);
void HubPumpDisconnectMembers(HubPump* p);
int HubEnumMembers(HubMemberRef* out, int max);
void HubPumpConnectMembers(HubPump* p);
void HubPumpBindStrips(HubPump* p);
void HubPumpRefreshMembers(HubPump* p);
void HubPumpRenewRemade(HubPump* p);     // a member whose ring was made again (POSIX)
void HubPumpSweepRetired(HubPump* p);
void HubStripsPublish(wchar_t names[][80], const int* live, int n);
// emusbk_hub_rec.cpp
void HubRecPush(const float* interleaved, long n, int rate);
// The bus came up at `rate`: if a take is open at another rate, stop it,
// exactly as Stop does (back to ARMED). Control side only (audit H8).
void HubRecOnBusRate(int rate);
// What EmusbkHubRecGetStatus returns, full size. wait = 0 never blocks and
// returns 0 while a control call holds the recorder (see the definition).
int HubComposeRecStatus(EmusbkHubRecStatus* out, int wait);
// emusbk_hub.cpp
// What EmusbkHubGetStatus returns, full size.
void HubComposeStatus(EmusbkHubStatus* out);
// The status block (emusbk_hub_status_block.h): opened before the
// supervisor starts, published by it once per pass, closed after it is
// joined. Windows only; no-ops elsewhere.
void HubStatusBlockOpen(void);
void HubStatusBlockPublish(void);
void HubStatusBlockClose(void);
// emusbk_hub_boxctl.cpp - the boxes' vendor controls and the 0404's S/PDIF
// input, for every connected box, on their own thread (Start/Stop from the
// hub's). Windows and the Mac, and the calls are guarded: linux/hubd applies
// its own.
void HubBoxCtlStart(void);
void HubBoxCtlStop(void);
// emusbk_hub_vaux.cpp - the Vauxes' agents (docs/vaux-plan.md), one
// thread each, every network call on it: both directions of one session to
// the Player. Manage: supervisor, once per pass, after the pump - starts,
// rebuilds and stops agents to match the routes that touch each Vaux,
// its settings and its sources' rates. Windows and the Mac for now (Linux
// when its build links net/); the calls are guarded.
void HubManageVaux(void);
void HubVauxDestroyAll(void);
// The agents' rows (EmusbkHubStatus.net_info / net_in), on the supervisor's
// thread.
void HubVauxFillStatus(EmusbkHubStatus* out);
// emusbk_hub_listen.cpp - the hub's port for its LISTENING Vauxes (item 8);
// its calls are in emusbk_hub_listen.h, which only the Vaux files include.
// emusbk_hub_config.cpp - the Vauxes' names (HKCU EMUSBK_REG_VAUX_W
// subkeys), A-Z, as the model lists them. Any platform: the mixer's members
// and the status mesh read Vaux rows wherever the hub runs. How many.
int HubVauxNames(wchar_t names[][80], int max);
// emusbk_hub_bus.cpp
void HubNoteLap(int priming, const char* kind, const wchar_t* name, unsigned* resnaps, unsigned long dropped, unsigned long avail, unsigned long cushion);
void HubBusPull(HubPump* p);
int HubPumpPacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames);
void HubPumpDestroy(void);
int HubPumpCreate(const HubDesired* d, int mode);
// emusbk_hub_dest.cpp
LONG HubSatI32(double v);
void HubDestFill(HubDest* d);
int HubDestPacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames);
// An aggregate member's cursor, placed IN TIME: `lead` (the cushion plus
// half the host's period) behind where the producer is at `now`, from the
// head `w` and its commit stamp. *e_out (may be NULL) gets the phase used.
unsigned long HubDestTimedRpos(const HubDest* d, unsigned long w,
                               LONGLONG stamp, unsigned long per,
                               LONGLONG now, LONGLONG freq,
                               unsigned long* lead_out, unsigned long* e_out);
// How long a member's engine must have run before it is placed: past its
// start, when it fills all its URBs at once and the first plays at once,
// every refill plays a fixed pipeline later.
#define HUB_AGG_PLACE_WARM_MS 200
// How long a NEW session of an aggregate that can be hardware-synced at its
// rate waits, unplaced and silent, for its slaves to lock AT that rate
// before it is placed on the software clock instead (HubAggPlaceCursors).
// Measured: they lock 0.4-0.6 s after a rate change.
#define HUB_AGG_SYNC_WAIT_MS 2000
// An aggregate's streams are cycled after a re-lock at most this often
// (HubAggPlaceCursors, THE SECOND START): bounds a slave that keeps losing
// its lock from cycling the set again and again.
#define HUB_AGG_RELOCK_CYCLE_GAP_MS 15000
// How long a software-clock member's servo measure is averaged before its
// cursor is trimmed onto the target (HubDestFill): many host periods at any
// buffer (47 at 1024 frames, 48 kHz), and short against the servo's 16 s.
#define HUB_AGG_PLACE_AVG_MS  1000
// ...of which the first part is not averaged: the converter starts empty
// and its queue is still building, so those readings are not the cycle.
#define HUB_AGG_PLACE_SKIP_MS 300
void HubDestDestroyIn(HubDest** tbl, int slot);
int HubDestCreateIn(HubDest** tbl, int slot, const wchar_t* hw_key, int dev_idx, int rate,
                    const wchar_t* src_ring, const wchar_t* col_key, int silent);
void HubDestDestroy(int slot);
// col_key: the routing column the Mix is read under, NULL/empty = hw_key
// (HubDest.col_key). silent: starts as a clock-only member (HubDest.silent)
// - set before its stream starts, so it never plays a packet of the mix.
int HubDestCreate(int slot, const wchar_t* hw_key, int dev_idx, int rate,
                  const wchar_t* col_key, int silent);
void HubDestsDestroyAll(void);
void HubDestServo(HubDest* d);
// Identify: a box's spoken name mixed into the stream the hub plays to it
// (emusbk_hub_dest.cpp). Mix: the stream's audio thread, once per period.
// Forget: supervisor, when that stream is torn down, before the join.
// Service: supervisor, once per pass.
void HubClipMix(const void* self, LONG* stage, long frames);
void HubClipForget(const void* consumer);
void HubClipService(void);
// emusbk_hub_agg.cpp
void HubAggDestroyAll(void);
int HubAggregateMemberRate(const wchar_t* hw_key);
int HubAggResolveDest(const wchar_t* agg_name, wchar_t* out_hw, size_t cch);
void HubAggCapDestroyAll(void);
void HubAggCalibrate(void);
void HubAggCapServo(HubAggCap* c);
void HubAggPublishStats(int slot);
void HubAggClockService(int slot);   // the endpoint's hardware clock (EmuAggClock)
// Hardware sync's drift guard, on the supervisor tick (emusbk_hub_agg.cpp).
void HubAggSyncGuard(void);
// Hardware mode: mute the members without the master's clock, and let them
// play again once it has settled - on the supervisor tick, before the guard
// (emusbk_hub_agg.cpp).
void HubAggMuteSweep(void);
// Hardware sync RETURNED mid-session: place every stage of this
// aggregate afresh, as at the start of a session (emusbk_hub_agg.cpp).
void HubAggRealign(const wchar_t* owner);
// A tray balloon about an aggregate's clock (EMU_HOST_NOTICE_CLOCK). No-op
// off Windows, where nothing reads it.
void HubClockNotice(const wchar_t* agg_name, const wchar_t* text);
void HubManageAggregates(void);
// emusbk_hub_bus.cpp
void HubMemberServo(HubPump* p, HubMixSrc* s);
// emusbk_hub_config.cpp
int HubQueryVirtualRate(const wchar_t* name);
int HubQueryVirtualOwner(const wchar_t* name);
int HubQueryVirtualHostInputs(const wchar_t* name);
int HubQueryVirtualStarves(const wchar_t* name);
// emusbk_hub_capture.cpp
int HubCaptureCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames);
int HubCaptureCreate(int idx, const wchar_t* hw_key, const wchar_t* dev_path, int rate);
void HubCaptureDestroyAll(void);
void HubCaptureRestartByKey(const wchar_t* hw_key);   // closed now, re-opened next pass
int HubSinkPairForKey(const wchar_t* key);
int HubSourcePairForKey(const wchar_t* key);
int HubDeviceInChannelsByHwKey(const wchar_t* hw_key);
int HubDeviceOutChannelsByHwKey(const wchar_t* hw_key);
unsigned int HubDevicePidByHwKey(const wchar_t* hw_key);   // 0 when absent
int HubCaptureWantedForHwKey(const wchar_t* hw_key);        // its capture will run: a routing row or an aggregate member
int HubConsumerMeshLive(const wchar_t* value_name);
int HubCaptureWanted(const wchar_t* hw_key, const wchar_t* instance_id, int* want_hz);
// The rate to open a box at: its stored setting, or the source's when it
// is on External and locked; 0 when it has no valid stored rate.
int HubDeviceOpenRate(const wchar_t* instance_id);
void HubManageCaptures(EmusbkHubStatus* st);
// emusbk_hub_supervisor.cpp
EMU_THREAD_PROC(HubSupervisorProc);

#endif // EMUSBK_HUB_INTERNAL_H
