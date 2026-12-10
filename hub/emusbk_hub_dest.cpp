// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_dest.cpp — per-device destination consumers of the MixerOut ring and their drift servo.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include "emusbk_hub_internal.h"
#include "../engine/emusbk_sink_layout.h"   // EmuSinkPairByteOffset: where (or whether) the pair lands

// =====================================================================
// Per-device destination consumers (multi-destination, phase 2).
//
// docs/multidest-plan.md: when TWO OR MORE hardware destinations are
// routed they share no clock, so no device can pace the bus. The bus
// switches to the QPC pacer and every device becomes an ORDINARY
// CONSUMER OF THE MixerOut RING — the same shape as a DAW-side virtual
// consumer, which is already production-verified.
//
//     members ──rings──► Σ bus (pacer) ──► MixerOut ring
//                                            ├── dest A: cushion → SRC → engine
//                                            └── dest B: cushion → SRC → engine
//
// Every device is treated identically ON PURPOSE. The tempting
// alternative — device A paces and stays bit-transparent, B is slaved
// and resampled — makes the two outputs differ in latency by B's SRC
// latency, and feeding both into one room is then comb filtering, which
// is worse than the resampling it avoided.
//
// The SINGLE-device case does not come through here at all: it keeps
// today's exact HUB_PUMP_MODE_ENGINE behaviour, device-paced and
// bit-transparent. Only adding a second destination changes anything.
//
// The ratio each consumer runs at is fixed at 1:1 here. The drift servo
// that measures each device's true rate and calls ResamplerSetRatio is
// the NEXT step; until it lands, a destination's SRC queue will slowly
// walk and the cushion logic absorbs it, exactly as it did before this
// existed.
// =====================================================================


HubDest* g_dests[HUB_MAX_DESTS];

LONG HubSatI32(double v) {
    if (v >=  2147483647.0) return  2147483647L;
    if (v <= -2147483648.0) return -2147483647L - 1L;
    return (LONG)v;
}

// Open the MixerOut ring read-only. The pump creates it; a consumer
// built before the pump simply finds nothing and retries next tick.
//
// WHICH ring depends on the mix this sink is routed to. Resolved here,
// at open time, because that is off the audio path and because a mix
// change has to re-snap the cushion anyway - so it is handled by
// rebuilding the consumer rather than by swapping a pointer under a
// running servo.
static void HubDestOpenInRing(HubDest* d) {
    char map_name[80];
    wchar_t ring[80];
    if (d->src_ring[0]) {
        // Named source: an aggregate member pair. It has no mix - the
        // Mix column belongs to the mixer bus - so leave d->mix at its
        // default rather than resolving a routing key that does not
        // exist for this sink.
        wcsncpy_s(ring, _countof(ring), d->src_ring, _TRUNCATE);
    } else {
        // Read under the routing COLUMN: an aggregate member's Mix is the
        // aggregate's ("agg_<name>"), not whatever its own hw_ key held
        // before it joined - which the router can no longer even show.
        d->mix = HubSinkMixFor(d->col_key[0] ? d->col_key : d->hw_key);
        HubMixerOutRingName(d->mix, ring, _countof(ring));
    }
    EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));
    if (!EmuShmOpen(&d->in_map, map_name, 0)) return;
    d->in_view = (EmuVirtualSharedState*)
        EmuShmMap(&d->in_map, sizeof(EmuVirtualSharedState), 0);
    if (!d->in_view) {
        EmuShmClose(&d->in_map);
    }
}

static void HubDestCloseInRing(HubDest* d) {
    d->in_view = NULL;
    EmuShmClose(&d->in_map);            // unmaps, then closes
}

// Pull one bus period from the MixerOut ring into the SRC, then pop a
// period of converted frames into the stage. Called from the device's
// packet callback when the stage runs dry, so it is on the audio path:
// no allocation beyond what the resampler already does, no logging.
// THE PINNED MEMBER'S FILL: no converter (owner, 2026-10-20 - "no software
// converters in the path of pinned HW-synced devices"). Its box runs on
// the same crystal as the host's cadence, so there is no rate difference
// to absorb: one period straight from the ring into `stage`, the int32
// samples the host wrote, untouched. The same cursor, cushion, lap clamp
// and starve gate as the converter path, so a starve is still silence and
// still counted, and the alignment pass and the drift guard still read a
// depth (store_ema, here the ring alone - there is no converter queue).
// Silence, not ours to fill: not placed yet, or placed again and the
// packet callback has not yet dropped the old stage (HubDest.restage).
static int HubDestHeld(const HubDest* d) {
    return d->ext_place && (!d->placed || d->restage);
}

// One USB transfer at the device's rate: what the bypass stages per fill.
// The converter path stages a whole period (5.3 ms) because the converter
// works in periods; a straight copy has no such reason, and every frame
// staged ahead is a frame of lead a hardware-synced member must carry.
static long HubDestDirectFrames(const HubDest* d) {
    long f = d->rate > 0 ? (long)d->rate / 1000 : 48;
    if (f < 1) f = 1;
    if (f > d->period) f = d->period;
    return f;
}

// PLACED IN TIME, not only in frames (2026-10-22). The host commits a whole
// buffer at once, so the head stands still for a period and then jumps;
// `w - cushion` taken at a random instant inside that period left the
// output anywhere from `cushion` to `cushion + buffer` behind the host -
// measured, a different round trip every start. The frames the host has
// made since its last commit (by the commit stamp) are added, so every
// start lands the same time behind it.
//
// HALF A HOST PERIOD on top of the cushion, every start. The frame-only
// placement had that much extra on AVERAGE, by chance, and it is margin
// that matters: the host commits only after it has rendered, so the
// backlog's low point is the cushion less a period less the render time.
// Kept, it leaves the margin and the average latency what they were and
// takes away only the randomness. With no stamp this is the frame-only
// placement it replaces.
//
// HARDWARE-SYNCED (the bypass), THE BARE DRIVER'S LEAD (owner, 2026-10-22:
// a synced aggregate has the latency of its master on its own). Nothing
// drifts, so the cushion's drift room is not needed - what is left is what
// the bare driver has: the host gets ONE WHOLE BUFFER to render (its
// double buffer), so the lead is two host periods, plus the one transfer
// the bypass stages at a time. Two periods because the head jumps a
// period at each commit and the commit can come a full period of render
// after its stamp.
//
// The rule itself is the contract's (EmuAggOutputLead): the aggregate's
// reported latency is built from it, in the driver and the panel too.
static unsigned long HubDestLeadFor(const HubDest* d, unsigned long per) {
    const EmuVirtualSharedState* v = d->in_view;
    const unsigned long cushion =
        HubCushionForDest(v, v ? v->sample_rate : 0, d->rate, d->period);
    return EmuAggOutputLead(d->bypass && per > 0, d->rate, per, cushion);
}

unsigned long HubDestTimedRpos(const HubDest* d, unsigned long w,
                               LONGLONG stamp, unsigned long per,
                               LONGLONG now, LONGLONG freq,
                               unsigned long* lead_out, unsigned long* e_out) {
    const EmuVirtualSharedState* v = d->in_view;
    const int pr = v ? EmuReadRate(v->sample_rate) : 0;
    const unsigned long lead = HubDestLeadFor(d, per);
    unsigned long e = EmuRingPhaseFrames(now, freq, stamp, per,
                                         pr > 0 ? pr : d->rate);
    if (e > lead) e = lead;
    if (lead_out) *lead_out = lead;
    if (e_out)    *e_out    = e;
    return w - lead + e;
}

// The fill that starts an aggregate member's audio places its cursor
// (HubDest.place_at_fill): consumption begins HERE, so this is the instant
// the time has to be read at. Audio thread; the member is placed and no
// longer held, so the cursor is this thread's.
static void HubDestPlaceAtFill(HubDest* d) {
    EmuVirtualSharedState* v = d->in_view;
    if (!v || !d->ext_place || !d->placed) return;
    if (!InterlockedExchange(&d->place_at_fill, 0)) return;
    LONGLONG      stamp = 0;
    unsigned long per   = 0;
    const unsigned long w = EmuRingReadHead(v, &stamp, &per);
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    unsigned long lead = 0;
    d->rpos    = HubDestTimedRpos(d, w, stamp, per, now.QuadPart, freq.QuadPart,
                                  &lead, NULL);
    d->lead     = per ? lead : 0;
    d->lead_off   = 0;
    d->drift_corr = 0;
    d->snapped    = 1;
    d->starved    = 0;
    d->host_was_off = 0;           // placed for THIS session (HubDestFill)
    d->lead_hold    = 0;
    InterlockedIncrement(&d->place_gen);
    if (!d->bypass) {
        // THE SOFTWARE CLOCK STARTS ON TARGET. The time placement puts the
        // ring right, but the servo's measure also holds the converter's
        // queue and a half-period convention, so it began off its target
        // and the loop - timid by design - spent ~30 s walking it there,
        // the latency climbing ~250 frames on the way (measured on this
        // build and the one before it). The existing place-by-the-measure
        // step (`place_pending`, in HubDestFill's measurement) moves the
        // cursor by exactly what the first reading is off, as it does after
        // a priming resnap; the smoothers restart with it; and the
        // servo is asked to restart its integrator (HubDestServo).
        //
        // ONE PERIOD MORE, FOR THE CONVERTER'S FIRST TOP-UP (2026-10-22). The
        // loop below pulls a period from the ring into the converter as soon
        // as this returns, so the ring started a period under the cushion:
        // every trim measured -(period + ~18) at every rate and buffer, and
        // moved the cursor back that far 1.3 s in - a period replayed on
        // every member. When the top-up took TWO pulls (a 0204 on its 1 ms
        // alt, queue 1023 against the 0404s' 513) the ring sat ~365 frames
        // deep, under one pull: it starved before the trim, its gate waited
        // for a whole cushion, and the trim averaged across that jump -
        // measured, 4 starts in 6 with that member's output ~900 frames late
        // and the servo at its rail for half a minute. The measure counts
        // the converter's queue, so it is the same whether one pull or two
        // were taken; only the ring differs. Not past the lap clamp (twice
        // the cushion), which would undo the placement - only a cushion set
        // by hand under half a host period plus a hub period gets that close.
        {
            const unsigned long c = HubCushionForDest(v, v->sample_rate, d->rate, d->period);
            const unsigned long p = (unsigned long)d->period;
            if ((w - d->rpos) + p <= 2ul * c) d->rpos -= p;
        }
        d->avail_ema     = 0.0;
        d->store_ema     = 0.0;
        d->place_pending = 1;
        d->place_done    = 0;
        d->place_t0      = 0;              // a fresh averaging window
        InterlockedExchange(&d->servo_reseed, 1);
    }
}

static void HubDestFillDirect(HubDest* d) {
    const long frames = HubDestDirectFrames(d);
    d->stage_len = frames;
    EmuVirtualSharedState* v = d->in_view;
    if (!v || HubDestHeld(d)) {
        memset(d->stage, 0, sizeof(LONG) * 2 * (size_t)frames);
        HubClipMix(d, d->stage, frames);
        return;
    }
    const unsigned long w = (unsigned long)v->ring_wpos;
    const unsigned long cushion =
        HubCushionForDest(v, v->sample_rate, d->rate, d->period);
    if (!d->snapped) {                // placement does this; a guard only
        d->rpos    = w - cushion;
        d->snapped = 1;
    }

    // PLACED IN TIME (HubDest.lead): the depth is measured in time too,
    // before this fill takes its frames - and HELD at the lead.
    //
    // Under hardware sync nothing servoes a member, so whatever moves its
    // depth stays moved: measured, a member's output 350 frames deep two
    // seconds into a correctly placed start (about its engine's 8 ms URB
    // queue: a transfer error and the engine pausing its consumption),
    // then 7 ms behind its partner for the rest of the session, with no
    // underrun anywhere. The audio is already lost when this sees it; what
    // it saves is the alignment and the latency. Off by more than three
    // transfers for eight fills running - not one late wake - the cursor
    // goes back onto the lead. Only while the host is committing: a host
    // that stopped makes its last stamp old, the depth read short, and
    // "correcting" that would replay audio already played.
    long eff = -1;
    if (d->lead) {
        LONGLONG      st  = 0;
        unsigned long per = 0;
        const unsigned long wh = EmuRingReadHead(v, &st, &per);
        static LONGLONG qpf = 0;
        if (!qpf) {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            qpf = f.QuadPart;
        }
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        const int pr = EmuReadRate(v->sample_rate);
        const unsigned long e = EmuRingPhaseFrames(q.QuadPart, qpf, st, per,
                                                   pr > 0 ? pr : d->rate);
        const int  live = per > 0 && e < 2ul * per;   // not a stalled host
        // THE LEAD FOLLOWS THE HOST'S BUFFER. A host that stops and starts
        // again at another size inside one hub tick keeps these
        // destinations, placed for the old size - measured, a 384 session
        // on leads sized for 256, 264 frames short of what it reported.
        if (live) {
            const unsigned long nl = HubDestLeadFor(d, per);
            if (nl != d->lead) {
                d->lead = nl;
                InterlockedIncrement(&d->place_gen);   // a new baseline
            }
        }
        eff = (long)(wh + e - d->rpos);
        const long dev = eff - (long)d->lead;
        const long tol = 3L * frames;
        // TIME-LOCKED (2026-11-19): a starve no longer holds this cursor - it
        // keeps time through it (below) - so the forward snap "back from a
        // starve" is gone with it: it placed the cursor off the timed
        // estimate after every host stall (measured 3-9 frames off). What
        // remains is this hold's own deliberate hold (`lead_hold`, set when
        // shallower than the lead) and the eight-fill tolerance.
        if (live && dev > 0 && (d->lead_hold || dev > tol)) {
            // DEEPER THAN THE LEAD: forward onto it - at once after this
            // hold's own wait, otherwise once it has held for eight fills,
            // not for one late wake.
            if (d->lead_hold || ++d->lead_off >= 8) {
                if (!d->lead_hold) {
                    d->resnaps++;
                    // A step about the tolerance is a walk caught at its
                    // first chance - what drift looks like - so the guard
                    // is told; a big one is an event (a skipped transfer).
                    if (dev <= 2L * tol) d->drift_corr += dev;
                    EMU_DBG_PRINTF("[emusbk_hub] dest %ls back on its lead: %+ld frames\n",
                                   d->name, dev);
                }
                d->rpos      = wh + e - d->lead;
                eff          = (long)d->lead;
                d->lead_off  = 0;
                d->lead_hold = 0;
                d->starved   = 0;
            }
        } else if (live && dev < -tol) {
            // SHALLOWER THAN THE LEAD: never back over audio already
            // played. Hold silence instead - the cursor still (`lead_hold`,
            // below) - until the host's audio has reached the lead, and the
            // branch above puts it there.
            if (++d->lead_off >= 8) {
                EMU_DBG_PRINTF("[emusbk_hub] dest %ls LEAD HOLD: depth %ld lead %lu (%+ld) "
                               "phase %lu per %lu starved %d\n", d->name, eff, d->lead, dev,
                               e, per, d->starved);
                d->lead_hold = 1;
                d->lead_off  = 0;
                if (dev >= -2L * tol) d->drift_corr += dev;   // as above
            }
        } else {
            d->lead_off = 0;
        }
#ifdef EMU_DEBUG
        // ONCE A SECOND: this output's depth in time against its lead - the
        // output half of the round trip (2026-11-19).
        {
            const unsigned long long nowd = EmuTickMs();
            if (nowd - d->dbg_ms >= 1000ull) {
                d->dbg_ms = nowd;
                EMU_DBG_PRINTF("[emusbk_hub] dest %ls depth %ld lead %lu (%+ld) starved %d "
                               "live %d\n", d->name, eff, d->lead, eff - (long)d->lead,
                               d->starved, live);
            }
        }
#endif
    }

    // THE TIME-LOCKED STARVE (a placed member, `lead` set; 2026-11-19). The
    // host's audio not there - a stall: the host's process held off - is
    // silence, and the cursor goes on with the box's playing, a fill at a
    // time. The endpoint publishes what its stall skipped (PublishSkip), so
    // when the host is back its audio is exactly where this cursor expects
    // it, and nothing is placed again off a timed estimate. The backlog is
    // SIGNED here: through a stall the cursor runs ahead of the head, which
    // the lap check below would read as a ring's worth behind. Only this
    // hold's own deliberate wait (`lead_hold`) keeps the cursor still.
    if (d->lead) {
        const long sb = (long)((unsigned long)v->ring_wpos - d->rpos);
        if (d->lead_hold || sb < (long)frames) {
            if (!d->lead_hold) {
                if (!d->starved) {
                    d->starved = 1;
                    d->underruns++;
                    d->dbg_sw  = (unsigned long)v->ring_wpos;
                    d->dbg_sr  = d->rpos;
                    d->dbg_sf  = 0;
                    EMU_DBG_PRINTF("[emusbk_hub] dest STARVE %ls (direct, keeps time): "
                                   "backlog %ld need %ld\n", d->name, sb, frames);
                }
                d->dbg_sf++;
                d->rpos += (unsigned long)frames;
            }
            memset(d->stage, 0, sizeof(LONG) * 2 * (size_t)frames);
            d->ring_avail   = (int)(eff >= 0 ? eff : 0);
            d->ring_cushion = (int)d->lead;
            d->queue_frames = 0;
            HubClipMix(d, d->stage, frames);
            return;
        }
        d->starved = 0;
    }

    unsigned long dropped;
#ifdef EMU_DEBUG
    const unsigned long dbg_w = (unsigned long)v->ring_wpos;
    const unsigned long dbg_r = d->rpos;
#endif
    const unsigned long avail = EmuRingBacklog((unsigned long)v->ring_wpos,
                                               &d->rpos, cushion, &dropped);
    if (dropped) {
        HubNoteLap(0, "dest ", d->name, &d->resnaps, dropped, avail + dropped, cushion);
#ifdef EMU_DEBUG
        if (d->lead) {
            EMU_DBG_PRINTF("[emusbk_hub] dest %ls LOCKED LAP: w %lu rpos %lu | starve began "
                           "w %lu rpos %lu, %ld fills since | eff %ld lead %lu hold %d\n",
                           d->name, dbg_w, dbg_r, d->dbg_sw, d->dbg_sr, d->dbg_sf, eff,
                           d->lead, d->lead_hold);
        }
#endif
    }
    d->ring_avail   = (int)avail;
    d->ring_cushion = (int)cushion + d->align_bias;
    if (d->lead && eff >= 0) {
        // Published in time against the lead, so the endpoint's pacer
        // (which follows the master's output depth when no inputs are
        // open) holds what was placed rather than the frame cushion.
        d->ring_avail   = (int)eff;
        d->ring_cushion = (int)d->lead;
    }
    const int gate = EmuRingGate(&d->starved, avail, (unsigned long)frames, cushion);
    if (gate < 0) {
        d->underruns++;
        EMU_DBG_PRINTF("[emusbk_hub] dest STARVE %ls (direct): avail=%lu need=%ld\n",
                       d->name, avail, frames);
    }
    EmuRingTakeI32(v, &d->rpos, d->stage, frames, gate > 0 ? frames : 0);

    d->queue_frames = 0;
    const unsigned long left = (unsigned long)v->ring_wpos - d->rpos;
    EmusbkEmaStep(&d->avail_ema, (double)left, 0.004);
    EmusbkEmaStep(&d->store_ema, (double)left, 0.004);
    HubClipMix(d, d->stage, frames);
}

void HubDestFill(HubDest* d) {
    const long frames = d->period;
    EmuVirtualSharedState* v = d->in_view;

    // Back from the bypass: the converter starts clean, here because this
    // thread owns it (the sweep asks; see HubDest.rs_reset).
    if (d->rs && InterlockedExchange(&d->rs_reset, 0)) {
        (void)ResamplerReset(d->rs);
    }
    // A NEW HOST SESSION re-places an aggregate member (2026-10-22). A host
    // that stops and starts again - at another buffer size, or after a
    // stall - inside one hub tick keeps these destinations, and they kept
    // the placement, the averaged trim and the servo state of the session
    // before: measured, the next session's latency walking by 100 frames
    // and more while the servo found the new cushion. Seen here, where the
    // producer's commits are: its period changed, or a commit came after a
    // gap of more than three periods.
    if (d->ext_place && d->placed && v && !HubDestHeld(d)) {
        LONGLONG      st  = 0;
        unsigned long per = 0;
        (void)EmuRingReadHead(v, &st, &per);
        // TIME-LOCKED (a hardware-synced member, HubDestFillDirect): a stall
        // inside one session is not a new session - the host's ring stays
        // locked to the master's count through it (the endpoint publishes
        // what it skipped) and this output keeps time - so the gap below
        // would re-place it off a timed estimate for nothing (measured, the
        // round trip 3-9 frames off after every stall). A new session is the
        // producer seen stopped and started again instead: its `streaming`
        // goes to 0 at stop, and this runs every transfer.
        const int locked = d->bypass && d->lead;
        if (!v->streaming) d->host_was_off = 1;
        if (per) {
            int fresh = (d->host_per && per != d->host_per);
            if (locked && d->host_was_off && v->streaming) fresh = 1;
            if (!locked && st && d->host_stamp && st != d->host_stamp) {
                static LONGLONG qpf = 0;
                if (!qpf) {
                    LARGE_INTEGER f;
                    QueryPerformanceFrequency(&f);
                    qpf = f.QuadPart;
                }
                const int pr = EmuReadRate(v->sample_rate);
                const double gap = (double)(st - d->host_stamp) *
                                   (double)(pr > 0 ? pr : d->rate) / (double)qpf;
                // THREE OF THE LONGER PERIOD - the producer's or this fill's
                // own (2026-12-01). Between two fills the producer's stamp
                // moves at least one HUB period, so a producer committing
                // in periods shorter than a third of it (the Mac's endpoint
                // at 1 ms; an ASIO host at a 64-frame buffer) read as a new
                // session on EVERY fill: the member placed again each time,
                // and the averaged trim (HUB_AGG_PLACE_*) never completed -
                // measured on the Mac, two software-clock boxes 5.7 ms apart.
                const double span = (double)(per > (unsigned long)d->period ? per : (unsigned long)d->period);
                if (gap > 3.0 * span) fresh = 1;
            }
            if (st) d->host_stamp = st;
            d->host_per = per;
            if (fresh) InterlockedExchange(&d->place_at_fill, 1);
        }
    }
    if (d->place_at_fill && !HubDestHeld(d)) HubDestPlaceAtFill(d);
    if (d->bypass) {
        HubDestFillDirect(d);
        return;
    }

    // Keep the converter's output queue at least one period deep. The
    // ratio is near unity so this is usually one push per pop; the loop
    // bound stops a pathological ratio from spinning here.
    for (int guard = 0; guard < 4; guard++) {
        if (!v || !d->rs) break;
        if (ResamplerQueuedFrames(d->rs) >= frames) break;

        // Not placed yet, and not ours to place: silence, and do NOT
        // count it as an underrun - nothing has gone wrong, the session
        // has not started.
        if (HubDestHeld(d)) break;

        const unsigned long w = (unsigned long)v->ring_wpos;
        if (!d->snapped) {
            const unsigned long cushion =
                HubCushionForDest(v, v->sample_rate, d->rate, d->period);
            d->rpos   = w - cushion;    // unsigned: wrap-safe
            d->snapped = 1;
            // PLACEMENT TRACE. Measured with a sliding-window
            // correlator, an aggregate's members start up to 140 frames
            // apart and either stay there for the whole session or take
            // ~90 s to converge - two different failures that a single
            // lag per session could not tell apart. `w` is the datum
            // that decides it: equal backlog only means equal CONTENT
            // position if the members' ring counters agree, and nothing
            // has ever checked that they do.
            EMU_DBG_PRINTF("[emusbk_hub] place SNAP %ls: w=%lu "
                           "cushion=%lu rpos=%lu\n",
                           d->name, w, cushion, d->rpos);
        }
        const unsigned long cushion =
            HubCushionForDest(v, v->sample_rate, d->rate, d->period);
        unsigned long dropped;
        unsigned long avail = EmuRingBacklog(w, &d->rpos, cushion, &dropped);
        // PRIMING, exactly as on the member side: within a second of
        // this destination starting, the backlog is audio queued before
        // it existed - the pump's start burst, 2304 frames in 36 ms
        // measured. The lap clamp above catches it only past TWICE the
        // cushion; a burst that stops short of that left the ring a few
        // hundred frames over and the servo draining it at 24 frames a
        // second (measured 2026-09-11: 56 s to settle, either way). In
        // the first second anything over cushion + a period IS the
        // burst, and the cursor is placed at the cushion outright.
        const int priming = (EmuTickMs() - d->started_ms < 1000u);
        d->in_priming = priming;             // for the servo, which does not read the clock
        // ...but not after a measured placement: that puts the ring up to
        // cushion + a period and a half, above this threshold, and the
        // clamp then undid the placement every fill for the whole
        // priming second (measured: fifty TRIMs in one start). The lap
        // clamp at twice the cushion remains the guard.
        // Not for an aggregate member: it is placed in time, after its
        // engine has warmed up (HubAggPlaceCursors), so no start burst
        // reaches it - and at a large host buffer the clamp fired at every
        // peak of the backlog, moving the cursor under the averaged
        // placement below.
        if (!dropped && priming && !d->place_done && !d->ext_place &&
            avail > cushion + (unsigned long)frames) {
            dropped = avail - cushion;
            d->rpos = w - cushion;
            avail   = cushion;
        }
        if (dropped) {
            // PLACE BY THE MEASURE, NOT BY THE CURSOR. The servo reads
            // ring-with-phase plus converter queue; placing the cursor a
            // cushion behind the head leaves two things it cannot see
            // to chance - the phase of the producer's tick against the
            // first fill (+-128 frames in the measure, random at start)
            // and whether the converter's first top-up took one pull or
            // two (+256). Measured: first readings of 382 to 607 against
            // a 512 target across four starts, each a transient the loop
            // then spent 10-60 s undoing. So the cursor is placed here
            // only roughly, and the fill's next measurement moves it by
            // exactly (measured - target), which makes the servo's first
            // reading the target whatever the phase and the queue did.
            d->place_pending = 1;
            // Measured 2026-08-24 - two devices added together both
            // resnapped 40 ms after their own dest start, and both logged
            // as faults because this was the one clamp site the first
            // priming fix missed.
            HubNoteLap(priming, "dest ",
                       d->name, &d->resnaps, dropped, avail + dropped, cushion);
            EMU_DBG_PRINTF("[emusbk_hub] place PRIME %ls: w=%lu "
                           "cushion=%lu rpos=%lu\n",
                           d->name, w, cushion, d->rpos);
            // THE SMOOTHERS AND THE INTEGRATOR START AGAIN. The first
            // fill lands inside the burst, so the backlog smoother was
            // being SEEDED at ~768 and then decayed at its own 1.3 s
            // constant; the servo's first ticks read 768, 666, 588, 534
            // - the smoother, not the ring, which sat on target since
            // this resnap - and drained a ring that needed nothing by
            // 70 frames, then spent a minute bringing it back. After a
            // resnap the ring IS the cushion and every sample before it
            // describes a ring that no longer exists: seed afresh on
            // the next fill, and carry no integrated error across.
            d->avail_ema = 0.0;
            d->store_ema = 0.0;
            d->integ     = 0.0;
        }
        // Publish the RING backlog for the drift servo. This — not the
        // converter's output queue — is the elastic storage that absorbs
        // drift. The output queue is a per-callback working buffer: the
        // loop above tops it up to one period and the pop below drains a
        // period, so it is clamped under HUB_BUS_PERIOD by construction
        // and can never reach a deeper target. Servoing on it pins the
        // trim at its rail forever (measured: queue sawtoothed 19..243
        // for 5.5 minutes and never trended up).
        d->ring_avail   = (int)avail;
        d->ring_cushion = (int)cushion + d->align_bias;

        const int gate = EmuRingGate(&d->starved, avail,
                                     (unsigned long)frames, cushion);
        if (gate < 0) {
            d->underruns++;
            // The edge, with the numbers: a starve is a silence the
            // device hears AND a period of phantom backlog (silence
            // pushed, cursor held), so its moment and its cause matter.
            EMU_DBG_PRINTF("[emusbk_hub] dest STARVE %ls: avail=%lu need=%ld "
                           "cushion=%lu w=%lu rpos=%lu\n",
                           d->name, avail, frames, cushion, w, d->rpos);
        }
        EmuRingTakeI32(v, &d->rpos, d->push, frames, gate > 0 ? frames : 0);
        ResamplerPushInt32Stereo(d->rs, d->push, (int)frames);
    }

    // THE SERVO'S MEASUREMENT: the elastic store AS A WHOLE, taken here,
    // after the pulls and before the pop, on every fill.
    //
    // It used to be the ring backlog alone, read inside the loop above
    // before each pull. That reading is wrong in two ways that hid each
    // other (the account is above EmusbkPacerIdealMs in emusbk_servo.h):
    //
    //   1. It is a multiple of the period - the pacer adds one per
    //      tick, a pull takes one - and so blind to where inside the
    //      period the tick fell, which is the very thing drift moves.
    //      For most of every period the PI saw an error of zero and
    //      held whatever trim it had: the "quiet lock" of 2026-09-10,
    //      both devices at 512/512 and -2 ppm while running 30-46 ppm
    //      slow. The pacer's ideal QPC grid gives that phase back.
    //   2. It is not the whole store. With the ratio a little under 1
    //      the converter's queue slowly empties until one fill has to
    //      pull TWICE, and the ring backlog drops by a whole period at
    //      once and stays there - a full-period sawtooth at a 30-100 s
    //      cadence that no 16 s loop can reject. Measured: 614 to 382
    //      in 5 s, twice the trim's entire authority. The frames did not
    //      vanish, they moved into the converter; the SUM of ring and
    //      converter queue is what the pacer fills and the device
    //      drains, and it moves only with the clocks.
    //
    // So: ring backlog with the phase recovered, plus the converter's
    // queue, less half a period so that the steady state - ring at the
    // cushion before its pull, queue mid-way - reads as the cushion.
    // The target and the panes are unchanged. The phase comes from the
    // producer's commit stamp (emusbk_contract.h): the pacer stamps its
    // ideal instant, an aggregate's host stamps when it committed, and
    // this code cannot tell the two apart - which is the point. Still
    // averaged here, on the audio thread, where every fill is seen.
    //
    // `store_ema` alongside is the same sum WITHOUT the phase term. The
    // aggregate alignment pass compares members on it, and it must keep
    // measuring what it was calibrated against: the phase-aware value
    // would hand a member whose servo holds its phase steady a
    // different depth from one that lets it wander, at equal content.
    if (v && d->rs && d->snapped && !HubDestHeld(d)) {
        LONGLONG      stamp = 0;
        unsigned long pper  = 0;
        const unsigned long w2  = EmuRingReadHead(v, &stamp, &pper);
        unsigned long       raw = w2 - d->rpos;
        // A consumer lapped between the loop's clamp and here reads a
        // wild number; bound it, the next fill's clamp resnaps anyway.
        // By HALF THE RING, as the member side bounds the same reading
        // (HubMemberMeasure) - not by eight of OUR periods. That was 2048
        // frames at 48 kHz, and a host with a 1024-frame buffer keeps a
        // 2048 cushion plus its own period in the ring: the reading was
        // clipped at the top of every cycle, the servo read the store as
        // ~70 frames short of what it was and kept filling it (traced
        // 2026-10-22; the climbing latency at a 1024 buffer).
        if (raw > (unsigned long)EMU_VRING_FRAMES / 2) raw = EMU_VRING_FRAMES / 2;
        const double queued = (double)ResamplerQueuedFrames(d->rs);
        double ring = (double)raw;
        if (stamp) {
            static double ms_per_qpc = 0.0;   // same value from every thread
            if (ms_per_qpc == 0.0) {
                LARGE_INTEGER f;
                QueryPerformanceFrequency(&f);
                ms_per_qpc = f.QuadPart ? 1000.0 / (double)f.QuadPart : 0.0;
            }
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            // The PRODUCER's period and rate: a host may commit 512 at
            // a time into a ring the hub drains 256 at a time.
            const double pf = pper ? (double)pper : (double)frames;
            const int    pr = EmuReadRate(v->sample_rate);
            const double pms = 1000.0 * pf / (double)(pr > 0 ? pr : d->rate);
            ring = EmusbkServoBacklogCont((double)raw,
                                          (double)(q.QuadPart - stamp) * ms_per_qpc,
                                          pms, pf);
        }
        // ONE FULL PERIOD OFF, NOT HALF. The sum is held at the cushion
        // plus this; the converter cycles between one and two periods,
        // and at its high point the ring is what is left. Half a period
        // off left the ring ~130 frames at the converter's peak just
        // before a tick - half the margin the cursor-only servo used to
        // keep - and a tick one period late starved it (measured
        // 2026-09-11, two starts of four: silence, and a period of
        // phantom backlog the loop then drained for a minute). A full
        // period off puts the ring back at 512 at that same worst
        // moment, the old margin, for 2.7 ms of latency on average.
        double meas  = ring + queued - (double)frames;
        double store = (double)raw + queued;
        if (d->place_pending && d->ring_cushion > 0) {
            // The placement's second half (see the priming resnap in the
            // loop above): move the cursor by what the measure is off
            // by. Forward drops frames not yet played, back re-reads
            // frames still in the ring - either is free before the
            // first period reaches the device, and after it the servo
            // starts with nothing to correct but the crystal.
            //
            // AN AGGREGATE MEMBER IS TRIMMED BY THE AVERAGE (2026-10-22).
            // The measure cycles with the host's period and the converter's
            // queue, and one reading lands anywhere on that cycle: traced at
            // a 1024 buffer, the first one sat ~90 frames above the mean,
            // and the servo then filled toward a target the start had
            // already "met" - +130 ppm against a box measured at +5, the
            // latency climbing for half a minute. So the measure is averaged
            // over HUB_AGG_PLACE_AVG_MS (many host periods at any buffer)
            // while the servo holds still (HubDestServo), and the cursor
            // moves once, by mean - target.
            int    trim_now = 1;
            double basis    = meas;
            if (d->ext_place) {
                const ULONGLONG nowt = EmuTickMs();
                if (!d->place_t0) {
                    d->place_t0  = nowt;
                    d->place_sum = 0.0;
                    d->place_n   = 0;
                }
                if (nowt - d->place_t0 >= (ULONGLONG)HUB_AGG_PLACE_SKIP_MS) {
                    d->place_sum += meas;
                    d->place_n++;
                }
                if (nowt - d->place_t0 < (ULONGLONG)HUB_AGG_PLACE_AVG_MS ||
                    d->place_n == 0) {
                    trim_now = 0;
                } else {
                    basis = d->place_sum / (double)d->place_n;
                }
            }
            if (trim_now) {
                const long adj = (long)(basis - (double)d->ring_cushion +
                                        (basis >= (double)d->ring_cushion ? 0.5 : -0.5));
                d->rpos += (unsigned long)adj;
                meas  -= (double)adj;
                store -= (double)adj;
                if (d->ext_place) {
                    // The smoother has been following the cycle all along;
                    // what it should hold now is the target the mean was
                    // just moved onto.
                    d->avail_ema = (double)d->ring_cushion;
                    if (d->store_ema > (double)adj) d->store_ema -= (double)adj;
                    d->place_t0 = 0;
                }
                d->place_pending = 0;
                d->place_done    = 1;
                EMU_DBG_PRINTF("[emusbk_hub] place TRIM %ls: measure %.0f -> target %d, "
                               "cursor %+ld (n=%ld, last %.0f, queue %d)\n", d->name, basis,
                               d->ring_cushion, adj, d->place_n, meas + (double)adj,
                               ResamplerQueuedFrames(d->rs));
            }
        }
        EmusbkEmaStep(&d->avail_ema, meas > 0.0 ? meas : 0.0, 0.004);
        EmusbkEmaStep(&d->store_ema, store > 0.0 ? store : 0.0, 0.004);
    }

    const int got = d->rs ? ResamplerPopStereo(d->rs, d->pop, (int)frames) : 0;
    for (long f = 0; f < frames; f++) {
        if (f < got) {
            d->stage[(size_t)f * 2]     = HubSatI32(d->pop[(size_t)f * 2]);
            d->stage[(size_t)f * 2 + 1] = HubSatI32(d->pop[(size_t)f * 2 + 1]);
        } else {
            d->stage[(size_t)f * 2] = d->stage[(size_t)f * 2 + 1] = 0;
        }
    }
    d->stage_len = frames;
    // The box's OUTPUT DELAY, after the converter: the servo above steers
    // the backlog as ever, and only what leaves is held back. A no-op for an
    // aggregate endpoint's destination, whose line is never opened.
    EmuDelayProcess(&d->delay, d->stage, frames);
    // A box saying its name, when Identify armed it for THIS sink: after
    // the converter, so it reaches this box alone.
    HubClipMix(d, d->stage, frames);
}

int HubDestPacketCb(void* user, unsigned char* buf,
                           unsigned long bytes, unsigned int frames) {
    HubDest* d = (HubDest*)user;
    if (EmuEventIsSet(&d->stop_evt)) return 1;

    // What the DEVICE asked for, for the rate meter. ACCUMULATED, not
    // sampled: the sum spans the whole interval between servo ticks,
    // so it pairs with the single clock read that drains it.
    InterlockedExchangeAdd(&d->drain, (LONG)frames);
    // ...and clocked here, where counted (see EmusbkRateStamp): the
    // "-43..+168 ppm" that made feed-forward unusable here was the tick's
    // QPC paired with the packet's count.
    EmusbkRateStampAdd(&d->meter_stamp, (LONG)frames);

    // THE CLOCK MASTER'S CRYSTAL, for a hardware-synced aggregate's
    // endpoint (EmuAggClock): what this transfer plays, counted and
    // signalled. The endpoint fires its host's periods off this count.
    if (InterlockedCompareExchange(&d->clk_on, 0, 0) && d->clk) {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        InterlockedExchange64(&d->clk->qpc, q.QuadPart);
        InterlockedExchangeAdd(&d->clk->frames, (LONG)frames);
        EmuEventSet(&d->clk_evt);
    }

    // FROM THE OPEN, not a constant.
    //
    // A 4-channel stream has 12-byte frames. Writing 6-byte ones into it
    // does NOT leave 3/4 silent - it misaligns every frame boundary, so
    // the device reads our L,R,L,R as one 4-channel frame and everything
    // is garbage. The open and this callback have to agree, and the only
    // authority on what was opened is the engine.
    //
    // The other pair is zeroed rather than left alone: the engine reuses
    // its buffer, so "not written" means "whatever the last period put
    // there".
    const unsigned int ch = (d->out_ch == 4) ? 4u : 2u;
    const unsigned int frame_bytes = ch * 3u;
    if ((unsigned long)frames * frame_bytes > bytes) {
        frames = (unsigned int)(bytes / frame_bytes);
    }
    // -1: a 3/4 the stream does not carry (stereo above 96 kHz). The ring is
    // still read, so the servo keeps its depth, and the packet goes out
    // silent (EmuSinkPairByteOffset).
    const int po = EmuSinkPairByteOffset((int)ch, d->out_pair);
    const unsigned int pair_off = (po > 0) ? (unsigned int)po : 0u;
    unsigned char* dst = buf;
    if (ch == 4) memset(buf, 0, (size_t)frames * frame_bytes);
    // RE-PLACED (HubAggRealign): drop the rest of the staged period - it
    // is silence - so the new audio starts on THIS packet, as on every
    // other member's next one. Only once the placement is visible: until
    // then the member is held silent and must keep its stage cycle.
    if (d->placed && d->restage) {
        InterlockedExchange(&d->restage, 0);
        d->stage_pos = d->stage_len;
    }
    for (unsigned int f = 0; f < frames; f++) {
        if (d->stage_pos >= d->stage_len) {
            // Timed exactly like the mixer's pull, and deliberately
            // NOT including the 24-bit packing below: that is per
            // frame and belongs to the wire, not to this stage.
            const int prof = (int)g_load_prof;
            LARGE_INTEGER a; a.QuadPart = 0;
            if (prof) QueryPerformanceCounter(&a);

            HubDestFill(d);
            d->stage_pos = 0;

            if (prof) {
                static LARGE_INTEGER freq;
                if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
                LARGE_INTEGER b;
                QueryPerformanceCounter(&b);
                if (freq.QuadPart > 0) {
                    const LONG us = (LONG)(((b.QuadPart - a.QuadPart)
                                            * 1000000) / freq.QuadPart);
                    // Read through Interlocked, as written (C28112).
                    if (InterlockedCompareExchange(&g_dest_warm, 0, 0) > 0) {
                        // Same warm-up as the pull: this fill builds
                        // the converter the next ones only use.
                        InterlockedDecrement(&g_dest_warm);
                    } else {
                        LONG m = InterlockedCompareExchange(&g_dest_us_mean_x16, 0, 0);
                        m = m + (((us * 16) - m) / 64);
                        InterlockedExchange(&g_dest_us_mean_x16, m);
                        if (us > InterlockedCompareExchange(&g_dest_us_max, 0, 0))
                            InterlockedExchange(&g_dest_us_max, us);
                        // Against the MIXER's budget: both stages carry
                        // one period of the same bus at the same rate.
                        const LONG bud = g_pull_budget_us;
                        if (bud > 0 && us > bud)
                            InterlockedIncrement(&g_dest_over);
                    }
                }
            }
        }
        const LONG l = d->stage[(size_t)d->stage_pos * 2];
        const LONG r = d->stage[(size_t)d->stage_pos * 2 + 1];
        EmuPack24Stereo(dst + pair_off, (int)l, (int)r);   // rounded, not truncated
        dst += frame_bytes;
        d->stage_pos++;
    }
    // A routed aggregate's member that is there for the CLOCK: everything
    // above ran - the ring was read, the cursor moved, the servo has its
    // depth - so moving the column's pair onto it is a flag flip, not a
    // reopen. Only the wire is silent.
    if (InterlockedCompareExchange(&d->silent, 0, 0) || po < 0) {
        memset(buf, 0, (size_t)frames * frame_bytes);
    }
    return 0;
}

static EMU_THREAD_PROC(HubDestWorker) {
    HubDest* d = (HubDest*)arg;
    EngineRun(d->engine, EMUSBK_ENGINE_RUN_FOREVER);
    if (!EmuEventIsSet(&d->stop_evt)) {
        InterlockedExchange(&d->died, 1);
    }
    return 0;
}

// Same strict order and the same refusal to TerminateThread as
// HubPumpDestroy: the worker is inside EngineRun holding `d`, so a
// timed-out join means abandon the object, never free under it.
// Create and destroy take the TABLE, not just an index.
//
// There are two now: the mixer's destinations, which the pump manages,
// and the aggregates', which HubManageAggregates does. Sharing one array
// would make each one's rebuild able to tear down the other's devices —
// and they are different devices by construction, because a member of an
// aggregate is not in the matrix at all.
void HubDestDestroyIn(HubDest** tbl, int slot) {
    HubDest* d = tbl[slot];
    if (!d) return;
    tbl[slot] = NULL;
    HubClipForget(d);                  // before the join: see HubClipMix
    EmuEventSet(&d->stop_evt);
    if (d->engine) EngineRequestStop(d->engine);   // same reason as above
    if (EmuThreadValid(&d->worker)) {
        if (!EmuThreadJoin(&d->worker, 5000)) {
            EMU_DBG("[emusbk_hub] dest worker did not exit; leaking dest\n");
            return;
        }
        EmuThreadClose(&d->worker);
    }
    if (d->engine) EngineClose(d->engine);
    // The endpoint's clock: no longer counted. After the engine, whose
    // callback is the only other user.
    if (d->clk) {
        if (InterlockedCompareExchange(&d->clk_on, 0, 0)) {
            InterlockedExchange(&d->clk->live, 0);
        }
        d->clk = NULL;
    }
    EmuShmClose(&d->clk_map);
    EmuEventClose(&d->clk_evt);
    if (d->dev_view) {
        EmuSharedState* s = d->dev_view;
        InterlockedExchange(&s->buffers_created, 0);
        // Symmetric with the open: the refcount clears streaming,
        // hub_claim and owner_pid, and ONLY when the last hub path on
        // this device lets go.
        HubDevClaimRelease(d->dev_hash, s);
        EmuShmUnmap(&d->dev_map);
        d->dev_view = NULL;
    }
    EmuShmClose(&d->dev_map);
    if (d->rs) ResamplerClose(d->rs);
    EmuDelayClose(&d->delay);          // after the join: the fill uses it
    HubDestCloseInRing(d);
    EmuEventClose(&d->stop_evt);
    free(d);
    EMU_DBG("[emusbk_hub] dest destroyed\n");
}

int HubDestCreateIn(HubDest** tbl, int slot, const wchar_t* hw_key,
                           int dev_idx, int rate, const wchar_t* src_ring,
                           const wchar_t* col_key, int silent) {
    HubDest* d = (HubDest*)calloc(1, sizeof(HubDest));
    if (!d) return 0;
    // Before the engine below exists, so its first packet already obeys it.
    d->silent = silent ? 1 : 0;
    wcsncpy_s(d->hw_key, _countof(d->hw_key), hw_key, _TRUNCATE);
    if (src_ring && src_ring[0]) {
        wcsncpy_s(d->src_ring, _countof(d->src_ring), src_ring, _TRUNCATE);
    }
    // Before the ring is opened below: it picks the Mix by this column.
    if (col_key && col_key[0]) {
        wcsncpy_s(d->col_key, _countof(d->col_key), col_key, _TRUNCATE);
    }
    wcsncpy_s(d->dev_path, _countof(d->dev_path),
              g_hub_devs[dev_idx].interface_path, _TRUNCATE);
    wcsncpy_s(d->name, _countof(d->name), g_hub_dev_name[dev_idx], _TRUNCATE);
    if (!d->name[0]) {
        wcsncpy_s(d->name, _countof(d->name), hw_key, _TRUNCATE);
    }
    d->rate      = rate;
    d->period    = HubPeriodForRate(rate);
    d->stage_len = d->period;
    d->stage_pos = d->stage_len;        // force a fill on the first packet

    if (!EmuEventCreate(&d->stop_evt, 1)) { free(d); return 0; }

    HubDestOpenInRing(d);
    if (!d->in_view) {                  // pump has not published yet
        EmuEventClose(&d->stop_evt);
        free(d);
        return 0;
    }

    // Near-unity variable-ratio converter, opened at the bus rate on
    // both sides. The servo retunes it later; it must be the VAR
    // backend because the fixed one cannot be retuned at all.
    d->rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, (double)rate, (double)rate);
    if (!d->rs) {
        HubDestCloseInRing(d);
        EmuEventClose(&d->stop_evt);
        free(d);
        return 0;
    }
    // THE MIXER'S destinations carry the box's output delay (src_ring empty;
    // an aggregate endpoint's play a host's audio, which has its own). The
    // first fill already obeys it. No memory: plays undelayed.
    if (!d->src_ring[0] && EmuDelayOpen(&d->delay, rate, d->period)) {
        InterlockedExchange(&d->delay.want,
                            EmuDelayFrames(&d->delay, HubOutputDelayUs(hw_key), rate));
        d->delay.cur = d->delay.want;  // no fade-in from nothing at the start
    }

    EmusbkEngineCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.iface = 1;
    d->play_1ms = HubPlaybackPrefer1ms(hw_key, rate);
    cfg.expect_channels =
        HubPickAlt(d->play_1ms, rate,
                   HubDeviceOutChannelsByHwKey(hw_key),
                   &cfg.alt, &cfg.rate_id);
    cfg.pkt_offset_adj  = -1;
    // The box's URB depth - its aggregate's for a member - as its page set
    // it (engine/emusbk_engine_settings.h); a constant 8 until 2026-10-27.
    d->urbs = HubEngineUrbs(hw_key);
    cfg.urbs_in_flight  = d->urbs;
    d->out_ch   = 2;
    d->out_pair = 0;
    d->engine = EngineOpenByPath(&cfg, d->dev_path, HubDestPacketCb, d);
    if (d->engine) {
        // ASK THE ENGINE rather than assume the request was granted:
        // HubPickAlt falls back to stereo where no 4-channel alt exists,
        // and the engine checks the descriptor on top of that. Guessing
        // here is exactly how the frame size and the stream come to
        // disagree.
        EmusbkEngineInfo ei;
        memset(&ei, 0, sizeof(ei));
        EngineGetInfo(d->engine, &ei);
        d->out_ch = (ei.channels == 4) ? 4 : 2;
        // By the channels ASKED for (HubSinkPairForKey): a 3/4 on a stream
        // that opened stereo plays silence in HubDestPacketCb.
        d->out_pair = HubSinkPairForKey(d->hw_key);
    }
    if (!d->engine) {
        ResamplerClose(d->rs);
        EmuDelayClose(&d->delay);
        HubDestCloseInRing(d);
        EmuEventClose(&d->stop_evt);
        free(d);
        return 0;
    }

    // We hold this device's iso pipe — say so, or "why can't my app open
    // the 0404" becomes a mystery all over again.
    {
        char map_name[80];
        snprintf(map_name, sizeof(map_name),
                 EMUSBK_DEVICE_STATE_MAP_FMT_A,
                 EmuFnv1aHashW(g_hub_devs[dev_idx].instance_id));
        if (EmuShmCreate(&d->dev_map, map_name, sizeof(EmuSharedState), NULL)) {
            d->dev_view = (EmuSharedState*)
                EmuShmMap(&d->dev_map, sizeof(EmuSharedState), 1);
            if (!d->dev_view) EmuShmClose(&d->dev_map);
        }
        if (d->dev_view) {
            EmuSharedState* s = d->dev_view;
            InterlockedExchange(&s->buffer_frames,   (LONG)d->period);
            InterlockedExchange(&s->buffers_created, 1);
            // Through the REFCOUNT, not around it. This path used to
            // write streaming/owner_pid/hub_claim directly, so it held
            // the device without the count knowing - and when a capture
            // on the same device released, the count fell to zero and
            // cleared streaming out from under a destination that was
            // still playing. The panel then showed "Open" for a device
            // with audio coming out of it.
            d->dev_hash = EmuFnv1aHashW(g_hub_devs[dev_idx].instance_id);
            HubDevClaimAdd(d->dev_hash, s, rate);
        }
    }

    if (!EmuThreadStart(&d->worker, HubDestWorker, d)) {
        EngineClose(d->engine);
        // The claim was added above, before the thread; a failure here
        // used to unmap the view and leave the refcount holding the
        // device for ever (audit H4).
        if (d->dev_view) {
            HubDevClaimRelease(d->dev_hash, d->dev_view);
            EmuShmUnmap(&d->dev_map);
            d->dev_view = NULL;
        }
        EmuShmClose(&d->dev_map);
        ResamplerClose(d->rs);
        EmuDelayClose(&d->delay);
        HubDestCloseInRing(d);
        EmuEventClose(&d->stop_evt);
        free(d);
        return 0;
    }
    tbl[slot] = d;
    EmusbkRateMeterReset(&d->meter);
    d->meter_qpc.QuadPart = 0;
    InterlockedExchange(&d->drain, 0);

    d->started_ms = EmuTickMs();
    EMU_DBG_PRINTF("[emusbk_hub] dest started: %ls @ %d Hz\n", hw_key, rate);
    return 1;
}

// The mixer pump's view of the pair above — every existing call site
// means "the mixer's destinations" and keeps saying exactly that.
void HubDestDestroy(int slot) { HubDestDestroyIn(g_dests, slot); }
int  HubDestCreate(int slot, const wchar_t* hw_key, int dev_idx,
                          int rate, const wchar_t* col_key, int silent) {
    return HubDestCreateIn(g_dests, slot, hw_key, dev_idx, rate, NULL, col_key, silent);
}

void HubDestsDestroyAll(void) {
    for (int i = 0; i < HUB_MAX_DESTS; i++) HubDestDestroy(i);
}

// =====================================================================
// Drift servo — the thing that turns "both devices play" into "both
// devices stay in sync". Runs on the supervisor tick (500 ms), which is
// far slower than anything it corrects: crystal drift is a constant,
// not an event.
//
// Two terms, per docs/multidest-plan.md:
//
//   FEED-FORWARD — freqm/freqn from this device's playback feedback
//   endpoint. That is the device's TRUE rate over the nominal rate we
//   opened at, i.e. exactly the converter ratio needed to turn bus
//   frames into device frames. It is a measurement, so it lands right
//   the first time instead of settling.
//
//   TRIM — a slow PI on the converter's output-queue depth, absorbing
//   what feed-forward misses: quantisation in the feedback value, and
//   the PC's own QPC drift, which paces the bus and is itself no better
//   than the devices' crystals.
//
// Sign: the queue grows when we produce output faster than the device
// eats it, i.e. when the ratio is too high — so the trim SUBTRACTS.
// Gains are deliberately timid; a 100-frame error corrects over about a
// minute, which is inaudible, and the servo has no deadline because
// nothing downstream is waiting on it.
// =====================================================================

// No fixed target here: the servo aims at d->ring_cushion, which is
// derived from the rate-scaled period. A constant would have gone stale
// the moment the period stopped being one.

// EACH BOX'S LAST MEASURED OFFSET (ppm against the PC's clock), kept for
// the hub process's life, so an aggregate member's servo on the software
// clock starts at it (HubDestServo) instead of finding it again from zero
// every session. A crystal moves by a few ppm with temperature, which the
// loop takes up. Only a reading over HUB_PPM_TRUST_S of the meter's window
// is kept: a five-second one is good to about a packet in five seconds,
// and at 192 kHz a 0404 read +6 and -64 by turns (2026-10-22).
// Supervisor thread only.
#define HUB_PPM_MEMORY 16
#define HUB_PPM_TRUST_S 20.0
static struct { wchar_t key[32]; double ppm; } g_dest_ppm_mem[HUB_PPM_MEMORY];

static int HubDestPpmRecall(const wchar_t* key, double* ppm) {
    for (int i = 0; i < HUB_PPM_MEMORY; i++) {
        if (g_dest_ppm_mem[i].key[0] && _wcsicmp(g_dest_ppm_mem[i].key, key) == 0) {
            *ppm = g_dest_ppm_mem[i].ppm;
            return 1;
        }
    }
    return 0;
}

static void HubDestPpmRemember(const wchar_t* key, double ppm) {
    int slot = -1;
    for (int i = 0; i < HUB_PPM_MEMORY; i++) {
        if (g_dest_ppm_mem[i].key[0] && _wcsicmp(g_dest_ppm_mem[i].key, key) == 0) {
            slot = i;
            break;
        }
        if (slot < 0 && !g_dest_ppm_mem[i].key[0]) slot = i;
    }
    if (slot < 0) slot = 0;          // full: more boxes than an aggregate holds
    wcsncpy_s(g_dest_ppm_mem[slot].key, _countof(g_dest_ppm_mem[slot].key),
              key, _TRUNCATE);
    g_dest_ppm_mem[slot].ppm = ppm;
}

void HubDestServo(HubDest* d) {
    if (!d || !d->rs || !d->engine) return;

    // FEED-FORWARD, measured from the device's own demand.
    //
    // The USB feedback endpoint - what this used to read - is dead on
    // these boxes: measured (etc/tools/harness/fbtest, 2026-08-14) as
    // a STATIC value quantised in ~40-90 ppm steps that never updates,
    // and occasionally latching an outlier (53 -> 655 ppm mid-run at
    // 176.4 kHz). Applied as a ratio bias it demands more correction
    // than the trim has authority for, so the loop saturates and never
    // converges. A wrong constant is worse than no constant, so it was
    // nailed to 1.0 - leaving the backlog PI to find the offset by
    // integrating twice, which takes minutes.
    //
    // The rate is directly observable without that endpoint:
    // HubDestPacketCb is told exactly how many frames the device
    // wants, and that is what the meter is fed.
    //
    // It is NOT applied by default - see the verdict below.
    // EMUSBK_HUB_DEST_FF_ON=1 applies it, which is how the A/B was run.
    // Re-tested 2026-09-11 on the paired sampling (EmusbkRateStamp, sd
    // 6.6 -> ~2 ppm): marginal on a clean start (settle 7 s against
    // 11-14, excursion 21 against 36-39 frames), nothing when a priming
    // burst starts the ring 400 frames over (56 s either way). Stays
    // off; the start transient is placement, not rate. Account in
    // emusbk_servo.h.
    static int dff_checked = 0, dff_on = 0, dtrace = 0;
    if (!dff_checked) {
        char buf[8];
        dff_on = (EmuGetEnv("EMUSBK_HUB_DEST_FF_ON", buf, sizeof(buf)) > 0 && buf[0] == '1');
        dtrace  = (EmuGetEnv("EMUSBK_HUB_SERVO_TRACE", buf, sizeof(buf)) > 0 && buf[0] == '1');
        dff_checked = 1;
    }

    // THE PRIMING SECOND: no measurement, no action. The first fill lands
    // inside the pump's start burst and the first metered interval
    // straddles the iso start gap - measured 2026-09-11, one start in
    // two: a first pair tens of thousands of ppm low passed the sanity
    // gate, clamped at -500 and owned the meter's 60 s window; and the
    // one servo tick that saw the burst-seeded smoother put -339 ppm on
    // a ring that needed nothing. After the second, the meter's first
    // pair only records and the smoother has been reseeded by the
    // priming resnap in HubDestFill.
    if (d->in_priming) {
        (void)InterlockedExchange(&d->drain, 0);
        EmusbkRateMeterReset(&d->meter);
        d->meter_last_qpc    = 0;
        d->meter_last_frames = 0;
        d->ff_ppm            = 0;
        d->drift_ppm         = 0;
        d->servo_saturated   = 0;
        return;
    }

    {
        // Count and clock as a pair from the packet thread (see
        // EmusbkRateStamp); the tick's own QPC against the packet's count
        // was the meter's noise.
        (void)InterlockedExchange(&d->drain, 0);
        EmusbkRateMeterFeedStamp(&d->meter, &d->meter_stamp,
                                 &d->meter_last_frames, &d->meter_last_qpc,
                                 (double)d->rate);
    }

    // The status pane's figure is a MEASUREMENT now, not a reading off
    // a dead endpoint, so it means something for the first time.
    double m_ppm = 0.0;
    const int m_valid = EmusbkRateMeterPpm(&d->meter, &m_ppm);
    d->ff_ppm = (int)(m_ppm >= 0 ? m_ppm + 0.5 : m_ppm - 0.5);

    // THE INTEGRATOR STARTS AT THE OFFSET, for an aggregate member on the
    // converter (HubDest.servo_reseed). Placement asks for a restart: from
    // the box's remembered offset if the hub has one, else zero. Not
    // continuous feed-forward - that was tried and left off above - but the
    // starting point the loop would otherwise integrate its way to.
    //
    // NOT FROM THE METER'S FIRST READING any more (2026-10-22). It was set
    // from it five seconds in, and at 192 kHz that reading alternates +6 /
    // -64 ppm on a box a few ppm off: one start in four took -88 ppm and
    // walked a member's output 170 frames over the next 15 s. The start
    // offset that seed was there to find was the placement's, which the
    // averaged trims now remove; what is left is the crystal, which the
    // loop finds by itself. Only a long-window reading is remembered.
    if (d->ext_place && !d->bypass) {
        if (InterlockedExchange(&d->servo_reseed, 0)) {
            double mem = 0.0;
            d->integ = HubDestPpmRecall(d->hw_key, &mem)
                           ? EmusbkServoIntegForPpm(mem, (double)d->rate) : 0.0;
        }
        if (m_valid && d->meter.secs >= HUB_PPM_TRUST_S) {
            HubDestPpmRemember(d->hw_key, m_ppm);
        }
        // STILL WHILE THE PLACEMENT IS AVERAGED (HubDestFill): the measure
        // is mid-cycle and about to be moved onto the target, so acting on
        // it now is acting on the error the placement is about to remove.
        // The converter runs at the seeded trim meanwhile - the error term
        // zero, the integrator untouched.
        if (d->place_pending) {
            double held = d->integ;
            const double r = EmusbkServoRatio(1.0, 0.0, 0.0, HUB_SERVO_DT_S,
                                              (double)d->rate, &held, NULL);
            (void)ResamplerSetRatio(d->rs, r);
            d->drift_ppm = EmusbkServoPpm(r);
            return;
        }
    }
    d->servo_settled = 1;      // the backlog loop always has a signal

    const double ff = dff_on ? EmusbkRateMeterRatio(&d->meter) : 1.0;

    d->queue_frames = ResamplerQueuedFrames(d->rs);   // diagnostic only

    // Nothing has filled the ring backlog yet (first ticks after start).
    // Servoing on a zero would slam the trim to its rail for no reason.
    //
    // Same clearing as the member side, for the same reason: these two
    // fields have one writer each, further down, so returning without
    // touching them leaves a stale reading that reads as live.
    if (d->ring_cushion <= 0) {
        d->drift_ppm       = 0;
        d->servo_saturated = 0;
        return;
    }
    // Nothing measured since the last resnap (the smoother reseeds on
    // the next fill, milliseconds away): hold rather than act on zero,
    // as the member side does.
    if (d->avail_ema <= 0.0) return;

    // Target the CUSHION, because that is what the measurement reports.
    //
    // ring_avail is written inside HubDestFill's pull loop, which runs
    // immediately BEFORE consuming a period — so every sample is taken
    // at the top of the sawtooth, never the middle. Aiming at
    // cushion - period/2 (the true mean) therefore built in a permanent
    // error of half a period against a peak-sampled signal: measured
    // 2048 against a 1536 target on two devices, with the servo holding
    // -290 ppm indefinitely and never arriving. The target must match
    // the sampling, not the underlying waveform.
    const double target = (double)d->ring_cushion;
    const double ratio = EmusbkServoRatio(ff, d->avail_ema, target,
                                          HUB_SERVO_DT_S, (double)d->rate,
                                          &d->integ, &d->servo_saturated);
    d->drift_ppm = EmusbkServoPpm(ratio);

    if (dtrace) {
        EMU_DBG_PRINTF("[emusbk_hub] dservo %ls avail=%.0f target=%d "
                       "ff=%+d ppm trim=%+d ppm%s\n",
                       d->hw_key, d->avail_ema, d->ring_cushion,
                       d->ff_ppm, d->drift_ppm,
                       dff_on ? " [ff ON]" : "");
    }

    if (ResamplerSetRatio(d->rs, ratio) != 0) {
        // Outside the converter's ±200 ppm window. Refusing is correct —
        // better a device that runs slightly off than one whose pitch
        // jumps because a feedback reading glitched — but it means we
        // are NOT tracking, so say so rather than let it look healthy.
        if (!d->servo_clamped) {
            EMU_DBG_PRINTF("[emusbk_hub] servo clamped on %ls: %d ppm "
                           "outside window; not tracking\n",
                           d->hw_key, d->drift_ppm);
        }
        d->servo_clamped = 1;
    } else {
        d->servo_clamped = 0;
    }
}

// =====================================================================
// IDENTIFY - a short clip (a box saying its own name) mixed into the
// stream the hub is ALREADY playing to that box.
//
// Who plays to a box is the supervisor's to know: the pump in ENGINE mode
// (one sink, played straight to the box) or a destination (several sinks,
// or an aggregate's member). So a request is only POSTED here, and the
// supervisor, on its next pass (it is nudged), finds the stream, converts
// the clip to that stream's rate and ARMS it - or reports that the hub is
// not playing that box, and the caller opens the box itself.
//
// THE AUDIO SIDE IS ONE FLAG AND ONE POINTER COMPARE. HubClipMix runs on
// a device's packet thread: it reads `armed`, compares `consumer` with
// itself, and adds frames from `pos` - no lock, no allocation, nothing
// dereferenced but the clip it was armed with. `consumer` is compared,
// never followed, and a consumer being torn down disarms the clip BEFORE
// its thread is joined (HubClipForget), so a new destination allocated
// at the same address can never inherit the voice.
//
// The clip's memory is freed by the supervisor one pass AFTER it was
// disarmed: an audio thread that read `armed` just before the disarm is
// done with its one period long before then.
// =====================================================================

// What the audio threads see.
static struct {
    volatile LONG armed;
    const void*   consumer;    // the HubDest* / HubPump* that plays it
    LONG*         pcm;         // interleaved stereo int32 at the consumer's rate
    long          frames;
    volatile LONG pos;         // frames played; the consumer's thread alone writes it
} g_clip_play;

// What the caller posts, under g_clip_lock.
static EmuLock       g_clip_lock;
static EmuOnce       g_clip_once = EMU_ONCE_INIT;
static float*        g_clip_req_pcm;     // mono, at g_clip_req_rate
static long          g_clip_req_frames;
static int           g_clip_req_rate;
static wchar_t       g_clip_req_key[32];
static volatile LONG g_clip_state;       // HUB_CLIP_*
static LONG*         g_clip_free_next;   // disarmed last pass: free on this one

static void HubClipInit(void) { EmuLockInit(&g_clip_lock); }

// Add the armed clip to one period of a stream's stage, if this stream is
// the one it was armed for. Audio thread.
void HubClipMix(const void* self, LONG* stage, long frames) {
    if (!g_clip_play.armed || g_clip_play.consumer != self) return;
    long pos = g_clip_play.pos;
    long n   = g_clip_play.frames - pos;
    if (n <= 0) return;
    if (n > frames) n = frames;
    const LONG* src = g_clip_play.pcm + (size_t)pos * 2;
    for (long i = 0; i < n * 2; i++) {
        const LONGLONG s = (LONGLONG)stage[i] + (LONGLONG)src[i];
        stage[i] = s > 2147483647LL ? 2147483647 : (s < -2147483647LL ? -2147483647 : (LONG)s);
    }
    InterlockedExchange(&g_clip_play.pos, pos + n);
}

// The stream `consumer` is being torn down: it plays nothing more.
// Supervisor thread, BEFORE the stream's thread is joined.
void HubClipForget(const void* consumer) {
    if (g_clip_play.armed && g_clip_play.consumer == consumer) {
        InterlockedExchange(&g_clip_play.armed, 0);
    }
}

int HubClipPost(const wchar_t* hw_key, const float* mono, long frames, int rate) {
    if (!hw_key || !hw_key[0] || !mono || frames <= 0 || rate <= 0) return -2;
    EmuOnceRun(&g_clip_once, HubClipInit);
    if (!g_hub_running) return HUB_CLIP_NOT_HELD;
    float* copy = (float*)malloc((size_t)frames * sizeof(float));
    if (!copy) return -3;
    memcpy(copy, mono, (size_t)frames * sizeof(float));
    EmuLockEnter(&g_clip_lock);
    const LONG st = InterlockedCompareExchange(&g_clip_state, 0, 0);
    if (st == HUB_CLIP_PENDING || st == HUB_CLIP_PLAYING) {
        EmuLockLeave(&g_clip_lock);
        free(copy);
        return -1;
    }
    free(g_clip_req_pcm);
    g_clip_req_pcm    = copy;
    g_clip_req_frames = frames;
    g_clip_req_rate   = rate;
    wcsncpy_s(g_clip_req_key, _countof(g_clip_req_key), hw_key, _TRUNCATE);
    InterlockedExchange(&g_clip_state, HUB_CLIP_PENDING);
    EmuLockLeave(&g_clip_lock);
    HubWakeFromOutside();              // the supervisor answers now, not in 500 ms (H4)
    return 0;
}

int HubClipState(void) {
    return (int)InterlockedCompareExchange(&g_clip_state, 0, 0);
}

// The clip, mono at `in_rate`, as interleaved stereo int32 at `out_rate`
// (malloc'd; the caller frees). Linear interpolation: a voice, not
// programme material. The one copy - Identify's own open of an idle box
// uses it too.
LONG* HubClipConvert(const float* in, long n_in, int in_rate,
                     int out_rate, long* n_out) {
    if (!in || n_in <= 0 || in_rate <= 0 || out_rate <= 0 || !n_out) return NULL;
    const double step = (double)in_rate / (double)out_rate;
    const long n = (long)((double)n_in / step);
    if (n <= 0) return NULL;
    LONG* out = (LONG*)malloc((size_t)n * 2 * sizeof(LONG));
    if (!out) return NULL;
    for (long i = 0; i < n; i++) {
        const double x = (double)i * step;
        const long k = (long)x;
        double s;
        if (k + 1 < n_in) {
            const double f = x - (double)k;
            s = in[k] + ((double)in[k + 1] - (double)in[k]) * f;
        } else {
            s = in[n_in - 1];
        }
        const LONG v = HubSatI32(s * 2147483647.0);
        out[(size_t)i * 2] = v;
        out[(size_t)i * 2 + 1] = v;
    }
    *n_out = n;
    return out;
}

// One supervisor pass: retire a finished clip, arm a posted one.
void HubClipService(void) {
    EmuOnceRun(&g_clip_once, HubClipInit);
    // Disarmed a pass ago: no audio thread is still reading it.
    free(g_clip_free_next);
    g_clip_free_next = NULL;

    if (g_clip_play.pcm) {
        // Finished, or its stream went away (HubClipForget disarmed it).
        if (!g_clip_play.armed || g_clip_play.pos >= g_clip_play.frames) {
            InterlockedExchange(&g_clip_play.armed, 0);
            g_clip_free_next     = g_clip_play.pcm;
            g_clip_play.pcm      = NULL;
            g_clip_play.consumer = NULL;
            InterlockedExchange(&g_clip_state, HUB_CLIP_DONE);
        }
        return;
    }
    if (InterlockedCompareExchange(&g_clip_state, 0, 0) != HUB_CLIP_PENDING) return;

    EmuLockEnter(&g_clip_lock);
    const void* consumer = NULL;
    int rate = 0;
    // One sink: the pump plays it straight to the box.
    if (g_pump && g_pump->mode == HUB_PUMP_MODE_ENGINE &&
        _wcsicmp(g_pump->hw_key, g_clip_req_key) == 0) {
        consumer = g_pump;
        rate     = g_pump->rate;
    }
    // Several sinks, or an aggregate's member: its destination does.
    for (int i = 0; !consumer && i < HUB_MAX_DESTS; i++) {
        if (g_dests[i] && _wcsicmp(g_dests[i]->hw_key, g_clip_req_key) == 0) {
            consumer = g_dests[i];
            rate     = g_dests[i]->rate;
        }
    }
    for (int i = 0; !consumer && i < HUB_MAX_AGG_DESTS; i++) {
        if (g_agg_dests[i] && _wcsicmp(g_agg_dests[i]->hw_key, g_clip_req_key) == 0) {
            consumer = g_agg_dests[i];
            rate     = g_agg_dests[i]->rate;
        }
    }
    LONG next = HUB_CLIP_NOT_HELD;
    if (consumer && rate > 0) {
        long n = 0;
        LONG* pcm = HubClipConvert(g_clip_req_pcm, g_clip_req_frames,
                                   g_clip_req_rate, rate, &n);
        if (pcm) {
            g_clip_play.pcm      = pcm;
            g_clip_play.frames   = n;
            g_clip_play.pos      = 0;
            g_clip_play.consumer = consumer;
            InterlockedExchange(&g_clip_play.armed, 1);   // last: publishes the rest
            next = HUB_CLIP_PLAYING;
            EMU_DBG_PRINTF("[emusbk_hub] identify: %ls in the stream @ %d Hz, %ld frames\n",
                           g_clip_req_key, rate, n);
        } else {
            next = HUB_CLIP_FAILED;
        }
    }
    free(g_clip_req_pcm);
    g_clip_req_pcm = NULL;
    InterlockedExchange(&g_clip_state, next);
    EmuLockLeave(&g_clip_lock);
}

// INPUT drift servo — the mirror of HubDestServo, for mixer members.
//
// Runs on the supervisor, at HUB_SERVO_DT_S, under the pump's mix lock.
// The plant and the law are the same as the output side; only the
// direction of the arrow differs, and the sign works out unchanged:
//
//   the member's ring backlog GROWS when its device runs fast relative
//   to the bus. err > 0 makes the trim negative, so the ratio (output
//   frames per input frame) falls, so producing one period of output
//   consumes MORE input, so the backlog drains. Correct without
//   inverting anything.
//
// No feed-forward term: there is no rate measurement to feed forward
// from. Capture endpoints declare ImplicitFeedbackData (no sync EP at
// all), and the playback feedback endpoint on these boxes was measured
// static and useless anyway. The backlog loop finds the offset by
// itself, exactly as it does for destinations.
