// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_bus.cpp — the bus pull, the pump's cadence (engine callback or pacer), pump lifecycle, the member servo.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include "emusbk_hub_internal.h"
#include "../engine/emusbk_sink_layout.h"   // EmuSinkPairByteOffset: where (or whether) the pair lands

// Runs on whichever thread drives the cadence: the engine worker (via
// the packet callback) or the pacer thread.
// ---------------------------------------------------------------------
// Cost of one bus period.
//
// Two QPC reads per period, each some tens of nanoseconds against a
// budget of milliseconds - so the instrument is ~0.001% of what it
// measures and cannot be mistaken for the thing itself. That check
// matters here: this project has already had one measurement where the
// TOOL was the bottleneck and the device looked broken for it.
//
// Written by the audio thread and read by whoever asks for status;
// plain LONGs, one writer, so no lock.
// ---------------------------------------------------------------------
volatile LONG g_pull_us_mean_x16;   // EWMA, 4 fractional bits
volatile LONG g_pull_us_max;
volatile LONG g_pull_budget_us;
volatile LONG g_pull_over;          // periods that missed the budget
static volatile LONG g_pull_warm;          // periods still to discount

// The DESTINATION half - HubDestFill, per device, in multi-destination
// mode. Same shape as the mixer's, on a different thread.
volatile LONG g_dest_us_mean_x16;
volatile LONG g_dest_us_max;
volatile LONG g_dest_over;
volatile LONG g_dest_warm;

// OFF by default, and the switch gates the MEASUREMENT, not just the
// display: with it clear neither bracket reads a clock at all. The cost
// is around 0.002% of a period, so this is not a performance decision -
// it is that an instrument nobody asked for should not be running, and
// a reading nobody is looking at is not worth a single timer read.
volatile LONG g_load_prof;


// Called when a pump is built. The figures belong to ONE pump run - a
// peak carried across a rate change would be measured against a budget
// that no longer exists.
static void HubPullStatsReset(void) {
    InterlockedExchange(&g_pull_us_mean_x16, 0);
    InterlockedExchange(&g_pull_us_max, 0);
    InterlockedExchange(&g_pull_budget_us, 0);
    InterlockedExchange(&g_pull_over, 0);
    InterlockedExchange(&g_pull_warm, HUB_PULL_WARMUP);
    InterlockedExchange(&g_dest_us_mean_x16, 0);
    InterlockedExchange(&g_dest_us_max, 0);
    InterlockedExchange(&g_dest_over, 0);
    InterlockedExchange(&g_dest_warm, HUB_PULL_WARMUP);
}

// Turned on and off from the panel. Switching ON clears first: the
// counters stopped where they were left, and a peak from a minute ago
// under a different route would read as though it had just happened.
extern "C" EMUSBK_HUB_API void __cdecl EmusbkHubSetLoadProf(int on) {
    if (on) {
        HubPullStatsReset();
        InterlockedExchange(&g_load_prof, 1);
    } else {
        InterlockedExchange(&g_load_prof, 0);
    }
}

// Runaway bookkeeping shared by every clamp site. Within the priming
// window the discarded frames are audio queued before this consumer
// existed and nothing has gone wrong; past it a resnap is a HOLE in the
// audio, counted and logged as the fault it is. `kind` names the site
// in the log ("", "dest ", "converter ").
void HubNoteLap(int priming, const char* kind, const wchar_t* name,
                       unsigned* resnaps, unsigned long dropped,
                       unsigned long avail, unsigned long cushion) {
    // A production build compiles the trace away.
    (void)kind; (void)name; (void)dropped; (void)avail; (void)cushion;
    if (priming) {
        // `%s` for the narrow half, not `%hs`: in a NARROW format string
        // both mean char* on MSVC, but glibc reads the `h` as a length
        // modifier on `s`, which is undefined (it warns and ignores it).
        EMU_DBG_PRINTF("[emusbk_hub] priming %s%ls: discarding %lu frames "
                       "left from the previous bus\n", kind, name, dropped);
    } else {
        (*resnaps)++;
        EMU_DBG_PRINTF("[emusbk_hub] RESNAP %s%ls: dropped %lu frames "
                       "(avail %lu -> cushion %lu), resnap #%u\n",
                       kind, name, dropped, avail, cushion, *resnaps);
    }
}

// THE MEMBER SERVO'S MEASUREMENT: the elastic store as a whole, after
// the pulls and before the pop, on every pacer tick. The mirror of the
// block at the end of HubDestFill, with the arrow reversed - the host
// writes at its clock, the pacer drains at ours - and the same two
// defects in the old reading, which sampled the ring alone and only on
// the ticks that pulled: quantised to the host's commit, blind to the
// phase inside it, and a whole commit's step whenever a pull moved one
// into the converter. Measured on the input side as "arrived, then
// thrashed": mean backlog within 3 frames of target, trim -129..+387
// ppm (the comment that used to sit in the pull loop); on 2026-09-10,
// flat streaks of 41 s at one reading with the trim swinging -127..+49.
// The account is in emusbk_servo.h.
//
// The ring's frames are in the HOST's rate; a cross-rate member's slack
// lives in its converters, in bus frames. Both terms are brought to bus
// frames before they are summed, and half a bus period is taken off so
// the steady state reads as the cushion, as the old reading's did.
static void HubMemberMeasure(HubMixSrc* s, const EmuVirtualSharedState* v,
                             long vrate, int bus_rate, long frames,
                             EmusbkResampler* out_rs) {
    LONGLONG      stamp = 0;
    unsigned long pper  = 0;
    const unsigned long w2  = EmuRingReadHead(v, &stamp, &pper);
    unsigned long       raw = w2 - s->rpos;
    // Lapped or restarted: the pull's own clamp resnaps next tick; do
    // not hand the smoother half a ring meanwhile.
    if (raw > (unsigned long)EMU_VRING_FRAMES / 2) raw = EMU_VRING_FRAMES / 2;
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
        const long   pr  = vrate > 0 ? vrate : bus_rate;
        const double pf  = pper ? (double)pper : (double)frames;
        const double pms = 1000.0 * pf / (double)pr;
        ring = EmusbkServoBacklogCont((double)raw,
                                      (double)(q.QuadPart - stamp) * ms_per_qpc,
                                      pms, pf);
    }
    const double scale  = (vrate > 0 && bus_rate > 0)
                        ? (double)bus_rate / (double)vrate : 1.0;
    const double queued = out_rs ? (double)ResamplerQueuedFrames(out_rs) : 0.0;
    const double meas   = ring * scale + queued - 0.5 * (double)frames;
    // 0.01 per period, ~500 ms: the member side's alpha, kept. It was
    // chosen against the old reading's ripple; the new one has little,
    // and a faster smoother only helps a 16 s loop.
    EmusbkEmaStep(&s->avail_ema, meas > 0.0 ? meas : 0.0, 0.01);
}

void HubBusPull(HubPump* p) {
    InterlockedIncrement(&p->pulls);
    // The stage is sized statically. The period is bounded by the rate
    // table, but neither the analyser nor a future caller can see that
    // from here; clamped, an over-long period truncates instead of
    // writing past `stage` (C6386).
    const long frames = p->period > HUB_BUS_PERIOD_MAX ? HUB_BUS_PERIOD_MAX
                                                       : p->period;

    // Read ONCE for the whole period: a mid-period toggle would
    // otherwise time an exit against an entry that never happened.
    const int prof = (int)g_load_prof;
    LARGE_INTEGER t0;
    t0.QuadPart = 0;
    if (prof) QueryPerformanceCounter(&t0);
    double* pop = p->pop;      // ALSO the per-member contribution buffer:
                               // each member renders its period here, then
                               // the common strip tail below applies its
                               // fader/pan/mute and sums it into the
                               // accumulator of the MIX it belongs to.
    // Clear only what was written, and only the period's worth of it.
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        if (p->acc_used[m]) {
            memset(p->acc[m], 0, (size_t)frames * 2 * sizeof(double));
            p->acc_used[m] = 0;
        }
    }

    // Solo is mix-wide: if ANY strip is soloed, every non-soloed member
    // is silent. Resolved once per period so all members agree.
    int any_solo = 0;
    if (g_strips) {
        const int n = EmuReadCount(g_strips->count, EMUSBK_STRIPS_MAX);
        for (int i = 0; i < n; i++) {
            if (g_strips->strip[i].in_use && g_strips->strip[i].solo) {
                any_solo = 1;
                break;
            }
        }
    }

    // Membership can now change UNDER this loop: the supervisor edits
    // mix[] in place rather than tearing the whole pump down. It only
    // ever holds this lock to splice prepared entries, never across I/O.
    if (p->mix_lock_ok) EmuLockEnter(&p->mix_lock);
    for (int si = 0; si < p->n_mix; si++) {
        HubMixSrc* s = &p->mix[si];
        int contributed = 0;   // set once this member's period is in `pop`
        EmuVirtualSharedState* v = s->view;
        unsigned long w     = (unsigned long)v->ring_wpos;
        unsigned long avail = w - s->rpos;             // unsigned = wrap-safe

        // The producer's cursor has MOVED since we joined, so there is a
        // real stream behind this member and a starve of it is a real
        // dropout. Until then the backlog is only the stale ring the
        // seed put us behind, and running out of it is not a dropout -
        // see `ever_fed`.
        if (!s->ever_fed && w != s->seed_w) s->ever_fed = 1;

        // Another process's claim: a rate not in the table reads as
        // "unset", which takes the exact-copy path below rather than a
        // resampler at a ratio nobody asked for.
        long vrate  = EmuReadRate(v->sample_rate);
        int matched = (vrate == 0 || vrate == p->rate);

        // A member at the bus rate that does NOT share the bus clock is
        // the drift case: same nominal rate, two crystals. It goes
        // through the trim converter (see HubMemberServo) rather than
        // the exact copy below, which had no way to correct anything.
        const int servo_wanted = matched && !s->on_bus_clock;

        if (matched && !servo_wanted) {
            if (s->rs)      { ResamplerClose(s->rs);      s->rs = NULL; s->src_rate = 0; }
            if (s->rs_trim) { ResamplerClose(s->rs_trim); s->rs_trim = NULL; }
            s->servoed = 0;
            unsigned long cushion = HubCushionForMember(v, vrate, p->rate,
                                                     p->period);
            unsigned long dropped;
            avail = EmuRingBacklog(w, &s->rpos, cushion, &dropped);
            if (dropped) {
                HubNoteLap(HubPumpPriming(p), "", s->name, &s->resnaps,
                           dropped, avail + dropped, cushion);
            }
            s->ring_avail   = (int)avail;
            s->ring_cushion = (int)cushion;
            const int gate = EmuRingGate(&s->starved, avail,
                                         (unsigned long)frames, cushion);
            if (gate < 0 && s->ever_fed) { p->underruns++; s->starves++; }
            EmuRingTakeF64(v, &s->rpos, pop, frames, gate > 0 ? frames : 0);
            contributed = 1;
        } else if (servo_wanted) {
            // The producer's cursor and the clock, together. Only while
            // running normally: during a starve the ring is being primed
            // rather than tracking the producer, and those samples are
            // plausible enough to pass the meter's sanity gate while
            // being entirely unrepresentative.
            if (!s->starved) {
                s->obs_wpos = (unsigned long)w;
                QueryPerformanceCounter(&s->obs_qpc);
            }

            // SERVOED path: same rate, different crystal.
            //
            // Structurally identical to HubDestFill, because the problem
            // is identical with the arrow reversed: an elastic ring
            // between two clocks, held at a target depth by trimming a
            // near-unity converter. The converter is opened bus->bus, so
            // its nominal ratio is 1.0 and the whole correction is the
            // servo's few ppm.
            // `rs` is the RATE converter and there is no rate change on
            // this path, so it must not be here. It used to double as
            // the trim, which is what made the two 'was the other
            // backend' guards necessary - and fragile once a third
            // combination (both converters) existed.
            if (s->rs) {
                ResamplerClose(s->rs); s->rs = NULL; s->src_rate = 0;
            }
            if (!s->rs_trim) {
                s->rs_trim = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR,
                                        (double)p->rate, (double)p->rate);
                s->servoed  = 1;
                s->integ    = 0.0;                // never carry a stale term
                s->avail_ema = 0.0;
                EmusbkRateMeterReset(&s->meter);   // nor a stale rate
                s->meter_qpc.QuadPart = 0;
                if (!s->rs_trim) {
                    // No variable-ratio backend: fall through to silence
                    // rather than to the exact path, which would drift
                    // exactly as before while claiming to be corrected.
                    s->servoed = 0;
                    if (s->leaving) InterlockedExchange(&s->retired, 1);
                    continue;
                }
            }

            // Keep the converter's output queue one period deep, pulling
            // from the ring. The guard bounds a pathological ratio; it is
            // normally one push per pop.
            for (int guard = 0; guard < 4; guard++) {
                if (ResamplerQueuedFrames(s->rs_trim) >= (int)frames) break;
                const unsigned long wnow = (unsigned long)v->ring_wpos;
                const unsigned long cush =
                    HubCushionForMember(v, vrate, p->rate, p->period);
                unsigned long dropped;
                unsigned long av = EmuRingBacklog(wnow, &s->rpos, cush, &dropped);
                if (dropped) {
                    HubNoteLap(HubPumpPriming(p), "", s->name, &s->resnaps,
                               dropped, av + dropped, cush);
                }
                // Diagnostics only. THE servo measurement is taken after
                // this loop, by HubMemberMeasure: the ring and the
                // converter together, with the phase, on every tick.
                // Sampling the ring alone in here - only on the ticks
                // that pulled, quantised to the host's commit - is what
                // "arrived, then thrashed" was.
                s->ring_avail   = (int)av;
                s->ring_cushion = (int)cush;
                if (av == 0) break;               // nothing to push
                unsigned long take = av;
                if (take > 512ul) take = 512ul;
                LONG chunk[512 * EMU_VRING_CHANNELS];
                EmuRingTakeI32(v, &s->rpos, chunk, (long)take, (long)take);
                ResamplerPushInt32Stereo(s->rs_trim, chunk, (int)take);
            }

            HubMemberMeasure(s, v, vrate, p->rate, frames, s->rs_trim);

            // No hysteresis here: the queue is topped up to a period by
            // the loop above, so "under a period" is the whole story.
            const int queued = ResamplerQueuedFrames(s->rs_trim);
            const int gate = EmuRingGate(&s->starved, (unsigned long)queued,
                                         (unsigned long)frames,
                                         (unsigned long)frames);
            if (gate < 0 && s->ever_fed) { p->underruns++; s->starves++; }
            if (gate > 0) {
                const int got = ResamplerPopStereo(s->rs_trim, pop, (int)frames);
                for (long f = got; f < frames; f++) {
                    pop[(size_t)f * 2] = pop[(size_t)f * 2 + 1] = 0.0;
                }
                contributed = 1;
            }
        } else {
            if (s->rs && s->src_rate != vrate) {
                ResamplerClose(s->rs);
                s->rs = NULL;
            }
            if (!s->rs) {
                s->rs = ResamplerOpen((double)vrate, (double)p->rate);
                s->src_rate = vrate;
                s->integ     = 0.0;
                s->avail_ema = 0.0;
                EmusbkRateMeterReset(&s->meter);
                s->meter_qpc.QuadPart = 0;
                if (!s->rs) {
                    // Conversion unavailable — skip. A DEPARTING member
                    // must still be retired here: this `continue` jumps
                    // past the strip tail where that normally happens,
                    // so without it the entry would sit in the list for
                    // ever, pulled every period and never released.
                    if (s->leaving) InterlockedExchange(&s->retired, 1);
                    continue;
                }
            }
            // Drain the ring through the resampler; cap a lapped/stalled
            // backlog at half the ring.
            unsigned long cap = 2ul * EMU_VRING_FRAMES / 4;
            if (avail > EMU_VRING_FRAMES) {
                s->rpos = w - cap;
                avail   = cap;
            }
            while (avail > 0) {
                LONG chunk[256 * EMU_VRING_CHANNELS];
                unsigned long n = avail < 256ul ? avail : 256ul;
                EmuRingTakeI32(v, &s->rpos, chunk, (long)n, (long)n);
                ResamplerPushInt32Stereo(s->rs, chunk, (int)n);
                avail -= n;
            }
            // THE TRIM, in series after the rate converter. Opened
            // bus->bus so its nominal ratio is 1.0 and the whole of it
            // is the servo's few ppm - exactly the destination path's
            // shape, with the rate change done upstream.
            if (!s->rs_trim) {
                s->rs_trim = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR,
                                             (double)p->rate,
                                             (double)p->rate);
                s->servoed = (s->rs_trim != NULL);
                // No variable backend is not fatal here, unlike the
                // same-rate path: the rate conversion still works, it
                // just cannot track drift. Degrade rather than mute.
            }

            // Keep the trim one period deep from the rate converter, so
            // the slack accumulates UPSTREAM of the trim where the
            // servo can act on it.
            //
            // The interstage round is int32 because that is what the
            // push side takes. The error it adds sits near -186 dBFS,
            // two orders below the 24-bit floor this eventually meets,
            // so a double push API would buy nothing audible.
            if (s->rs_trim) {
                for (;;) {
                    const int q1 = ResamplerQueuedFrames(s->rs);
                    if (q1 <= 0) break;
                    const int take = q1 > 256 ? 256 : q1;
                    double mid[256 * EMU_VRING_CHANNELS];
                    LONG   midi[256 * EMU_VRING_CHANNELS];
                    const int got = ResamplerPopStereo(s->rs, mid, take);
                    if (got <= 0) break;
                    for (int k = 0; k < got * EMU_VRING_CHANNELS; k++) {
                        double x = mid[k];
                        if (x >  2147483647.0) x =  2147483647.0;
                        if (x < -2147483648.0) x = -2147483648.0;
                        midi[k] = (LONG)(x >= 0 ? x + 0.5 : x - 0.5);
                    }
                    ResamplerPushInt32Stereo(s->rs_trim, midi, got);
                }
            }

            EmusbkResampler* const out_rs = s->rs_trim ? s->rs_trim : s->rs;
            unsigned long cushion = HubCushionForMember(v, vrate, p->rate,
                                                     p->period);
            // The end of the chain IS the elastic storage now: the rate
            // converter is drained dry every period, so its queue is 0.
            int queued = ResamplerQueuedFrames(out_rs);
            // Publish what the elastic storage actually is on THIS path.
            //
            // A same-rate member is regulated on its RING backlog, and
            // that is what ring_avail means for it. Here the ring is
            // drained dry every period by design and the converter's
            // output queue holds the slack instead - so reporting the
            // ring would always read 0, which is exactly what the status
            // pane and the servo trace showed for a cross-rate member:
            // `avail=0 target=0`, indistinguishable from a member that
            // was not running at all.
            s->ring_avail   = queued;
            s->ring_cushion = (int)cushion;
            // The ring is empty here by construction, so the store is
            // the converter plus the host's phase since its last commit
            // (in bus frames); HubMemberMeasure does that sum.
            HubMemberMeasure(s, v, vrate, p->rate, frames, out_rs);
            // The producer cursor and the clock together, for the meter.
            if (!s->starved) {
                s->obs_wpos = (unsigned long)w;
                QueryPerformanceCounter(&s->obs_qpc);
            }
            const int gate = EmuRingGate(&s->starved, (unsigned long)queued,
                                         (unsigned long)frames, cushion);
            if (gate < 0 && s->ever_fed) { p->underruns++; s->starves++; }
            if (gate > 0) {
                int got = ResamplerPopStereo(out_rs, pop, (int)frames);
                for (long f = got; f < frames; f++) {   // short pop → silence
                    pop[(size_t)f * 2] = pop[(size_t)f * 2 + 1] = 0.0;
                }
                contributed = 1;
            }
            queued = ResamplerQueuedFrames(out_rs);
            if (queued > (int)(2ul * cushion)) {
                int drop = queued - (int)cushion;
                HubNoteLap(HubPumpPriming(p), "converter ", s->name,
                           &s->resnaps, (unsigned long)drop,
                           (unsigned long)queued, cushion);
                while (drop > 0) {
                    int n = drop < (int)frames ? drop : (int)frames;
                    // Trim into a scratch that is NOT the contribution
                    // buffer — `pop` holds this period's audio already.
                    ResamplerPopStereo(out_rs, p->trim, n);
                    drop -= n;
                }
            }
        }

        // ---- Channel strip: fader, balance, mute/solo, meter ----------
        // Applied identically to both branches, on the member's period
        // sitting in `pop`, then summed into the bus.
        double tgl = 1.0, tgr = 1.0;
        // Which mix this member feeds. Read ONCE per period, not per
        // sample: the panel can move it at any moment, and splitting a
        // period between two accumulators would put a discontinuity in
        // both. Read before `strip` is validated so the default survives
        // a member whose slot is not yet bound.
        int mix = 0;
        // Read once per period, like the mix: a flag that flipped
        // mid-period would put a discontinuity in the middle of a buffer.
        int mono = 0;
        // What Mono puts on both sides (EMUSBK_MONO_*), read with it.
        int mono_src = EMUSBK_MONO_FOLD;
        EmusbkStrip* strip = NULL;
        if (g_strips && s->strip_idx >= 0 && s->strip_idx < EMUSBK_STRIPS_MAX) {
            strip = &g_strips->strip[s->strip_idx];
            // A rebuild can reorder members; only trust the slot when it
            // still carries this member's name.
            // Bounded by the field: the block is shared memory other
            // processes write, and a name there carries no promise of a
            // terminator (audit 2 H3).
            if (_wcsnicmp(strip->name, s->name, _countof(strip->name)) != 0) strip = NULL;
            if (strip) {
                // Read, not trusted: this comes from another process
                // through shared memory, and an out-of-range value would
                // index off the end of acc[]. ALL is a legal value here
                // and nothing past it is; a stale or hand-edited number
                // lands on mix 0.
                const int mv = EmuReadIndex(strip->mix, EMUSBK_MIX_ALL + 1);
                mix  = mv < 0 ? 0 : mv;
                mono = strip->mono ? 1 : 0;
                // Same treatment: shared memory, clamped, a stray value
                // reads as the fold.
                const int ms = EmuReadIndex(strip->mono_src, EMUSBK_MONO_RIGHT + 1);
                mono_src = ms < 0 ? EMUSBK_MONO_FOLD : ms;
            }
        }
        if (!strip && g_strips) {
            // Stale index — RE-FIND BY NAME rather than fall back to a
            // default gain. This is the removal case: dropping a member
            // compacts the strip list, so every member after it shifts
            // slot and its cached index stops matching until the
            // supervisor rebinds. Any pull landing in that window used
            // to apply the fallback to members that were doing nothing
            // wrong — unity (a jump up) before, silence (a dropout)
            // after the last fix. Both are clicks, on the members that
            // STAYED, which is why removal was so much worse than
            // adding.
            //
            // A 16-entry name scan at bus rate is nothing next to the
            // SRC work already in this loop, and it makes the binding
            // self-healing instead of window-dependent.
            for (int j = 0; j < EMUSBK_STRIPS_MAX; j++) {
                if (g_strips->strip[j].in_use &&
                    _wcsnicmp(g_strips->strip[j].name, s->name,
                              _countof(g_strips->strip[j].name)) == 0) {
                    strip = &g_strips->strip[j];
                    s->strip_idx = j;          // cache for next period
                    break;
                }
            }
        }
        if (strip) {
            double g = EmuStripGainLinear(strip->gain_cdb);
            if (strip->mute || (any_solo && !strip->solo)) g = 0.0;
            const LONG pan = EmuReadRange(strip->pan, EMUSBK_STRIP_PAN_MIN,
                                          EMUSBK_STRIP_PAN_MAX);
            // Stereo BALANCE, linear taper (model/emusbk_strip_dsp.h).
            EmuStripBalance(g, pan, &tgl, &tgr);
        } else if (g_strips) {
            // Strips exist but this member has none — it has just been
            // dropped from the published list, or is not yet bound.
            // SILENCE, not unity: defaulting to 1.0 meant a member whose
            // fader sat at, say, -10 dB jumped to full gain for the
            // periods between the strip list being republished and the
            // pump rebinding. A step UP, on removal, which is the worst
            // possible moment for one.
            //
            // Unity is still the fallback when there is no strip block
            // at all (g_strips NULL): that is "the mixer UI never
            // opened", where playing at fader-less unity beats silence.
            tgl = 0.0;
            tgr = 0.0;
        }
        // A joining member's ramp starts at 0 (HubPumpConnectMembers),
        // so it fades in over this first period rather than being seeded
        // at its target. A LEAVING one is retargeted to silence and
        // released once the ramp has run.
        if (s->leaving) { tgl = 0.0; tgr = 0.0; }

        if (contributed) {
            // Ramp across the period instead of stepping — a jumped gain
            // is a click, and a fader drag is a burst of jumps.
            // The accumulators this member feeds: one, or all of them.
            // Collected once per period rather than branched per sample.
            double* dst[EMUSBK_MIX_COUNT];
            int n_dst = 0;
            if (mix == EMUSBK_MIX_ALL) {
                for (int k = 0; k < EMUSBK_MIX_COUNT; k++) {
                    dst[n_dst++] = p->acc[k];
                    p->acc_used[k] = 1;
                }
            } else {
                dst[n_dst++] = p->acc[mix];
                p->acc_used[mix] = 1;
            }
            const double stepl = (tgl - s->cur_gl) / (double)frames;
            const double stepr = (tgr - s->cur_gr) / (double)frames;
            double gl = s->cur_gl, gr = s->cur_gr;
            double pk_l = 0.0, pk_r = 0.0;
            int ch_clip_l = 0, ch_clip_r = 0;
            for (long f = 0; f < frames; f++) {
                double sl = pop[(size_t)f * 2];
                double sr = pop[(size_t)f * 2 + 1];
                // MONO FIRST, balance second.
                //
                // That ordering is the whole behaviour: once L and R are
                // the same signal, attenuating one side no longer tilts a
                // stereo image, it MOVES a single one - so the balance
                // control becomes a pan, which is what a console does when
                // you mono a stereo channel.
                //
                // Folding after the balance instead would leave the output
                // permanently centred and turn the knob into a "which
                // channel am I listening to" control, where turning it
                // does not move the sound.
                if (mono) {
                    // Fold for stereo material; Left or Right for a mono
                    // SOURCE on one input, which the fold would halve
                    // (see EmusbkStrip::mono_src).
                    EmuStripMono(mono_src, &sl, &sr);
                }
                double l = sl * gl;
                double r = sr * gr;
                for (int k = 0; k < n_dst; k++) {
                    dst[k][(size_t)f * 2]     += l;
                    dst[k][(size_t)f * 2 + 1] += r;
                }
                // Clip against the SIGNED bounds, not |value| against one
                // threshold. int32 is asymmetric: negative full scale is
                // -2147483648, magnitude 2147483648 — one MORE than the
                // positive limit. Comparing the absolute value flagged
                // every legal negative-full-scale sample as a clip, and a
                // 24-bit master at full scale becomes exactly INT_MIN once
                // shifted into int32, so ordinary loud music tripped it
                // constantly at unity gain.
                if (l >  2147483647.0 || l < -2147483648.0) ch_clip_l = 1;
                if (r >  2147483647.0 || r < -2147483648.0) ch_clip_r = 1;
                double al = l < 0 ? -l : l;
                double ar = r < 0 ? -r : r;
                if (al > pk_l) pk_l = al;
                if (ar > pk_r) pk_r = ar;
                gl += stepl;
                gr += stepr;
            }
            if (strip) {
                // Converted to centi-dBFS, which removes the saturation
                // this code used to need: a magnitude had to be clamped
                // to INT32_MAX to survive the cast to LONG, and every
                // over therefore arrived at the meter reading exactly
                // 0.0 dBFS. dB carries the overshoot intact.
                const LONG db_l = (LONG)EmuPeakCentiDb(pk_l);
                const LONG db_r = (LONG)EmuPeakCentiDb(pk_r);
                // Post-fader peaks, held until the meter UI reads and
                // clears them, so a poll can never miss a transient.
                if (db_l > strip->peak_l) {
                    InterlockedExchange(&strip->peak_l, db_l);
                }
                if (db_r > strip->peak_r) {
                    InterlockedExchange(&strip->peak_r, db_r);
                }
                // Per-channel clip: this strip is ON ITS OWN pushing past
                // full scale, so pulling THIS fader is the fix. The
                // master latch only says the SUM overflowed, which can
                // happen with every channel individually well behaved.
                //
                // Taken from the signed per-sample test above, NOT from
                // pk_* — pk_* is a magnitude, and |−2147483648| exceeds
                // full scale (2147483647) while being a perfectly legal sample.
                if (ch_clip_l) InterlockedExchange(&strip->clip_l, 1);
                if (ch_clip_r) InterlockedExchange(&strip->clip_r, 1);
            }
        }
        // Commit the ramp end ONLY if audio actually went through it.
        //
        // Outside this guard, a member that produced nothing still had
        // its ramp start advanced to full gain — so the fade-in was
        // spent on a silent period and the first audible period ran
        // from full to full, i.e. no fade at all. That is precisely the
        // rate-mismatched join: a 96 k source into a 48 k bus cannot
        // fill a whole period until the resampler has been primed, so
        // its first pull contributes nothing and it then entered at
        // level. Hence "sometimes", and hence only with a source whose
        // rate differs from the bus.
        if (contributed) {
            s->cur_gl = tgl;
            s->cur_gr = tgr;
        }
        // Fade-out finished: the member has been ramped to silence and
        // can be released. Flagged rather than freed here — closing a
        // resampler and unmapping a section on the audio thread is
        // exactly the kind of work this path must never do. The
        // supervisor sweeps it on its next tick.
        // Retire unconditionally: if this period contributed, the ramp
        // to silence has just run; if it did not, there was no audio to
        // fade and dropping it cannot click. Waiting for a contribution
        // that may never come — a host that stopped mid-departure —
        // would pin its section open indefinitely.
        if (s->leaving) InterlockedExchange(&s->retired, 1);
        if (strip) {
            InterlockedExchange(&strip->streaming, s->view->streaming ? 1 : 0);
        }
    }
    if (p->mix_lock_ok) EmuLockLeave(&p->mix_lock);

    // Saturating requantize, tracking each mix's master peaks (meter)
    // and whether anything was audible (silence release). Master gain
    // first, then the clamp. Gain BEFORE clamping is the whole point:
    // applied after, it would only scale down material that had already
    // been flat-topped.
    //
    // EVERY MIX RUNS, not only the one being played. Two reasons, and
    // both are about the UI telling the truth:
    //
    //   - the meters have to be live when you switch the master's Mix
    //     selector. A meter that only began moving after you looked at
    //     it would be useless for the thing you switch mixes to find out
    //     - which mix a source actually landed in.
    //   - the recorder can be pointed at any of them.
    //
    // Only OUT_MIX reaches the staging buffer. That is what "routed to
    // Mix1 for now" means: the other three are fully mixed and metered,
    // they simply have nowhere to go until the router grows mix
    // selections.
    // WHICH MIX GOES TO THE WIRE in engine mode. Read once per period
    // from a value the supervisor maintains, so a mid-period change
    // cannot splice two mixes into one buffer - the same rule the
    // recorder's mix follows, and for the same reason.
    //
    // Only meaningful with a single hardware destination, which is what
    // engine mode IS. With several the pump is a pacer and each device
    // picks its own ring; see HubDestCreateIn.
    int OUT_MIX = (int)p->stage_mix;
    if (OUT_MIX < 0 || OUT_MIX >= EMUSBK_MIX_COUNT) OUT_MIX = 0;

    // Decided once per period, not per sample: the flag can change under
    // us at any moment, and a mid-period switch would write a torn
    // half-buffer. Worst case we fill the scratch for a period that then
    // is not pushed, which costs nothing.
    const int rec_take = (frames <= HUB_BUS_PERIOD_MAX) &&
                         InterlockedCompareExchange(&g_rec_active, 0, 0) != 0;

    // The recorder follows the mix the master strip is SHOWING, so what
    // you are metering is what lands in the file. Read once, for the
    // same reason: switching mid-period would splice two different mixes
    // into one buffer, and the join would be audible in the take.
    int rec_mix = OUT_MIX;
    if (g_strips) {
        const int sel = EmuReadIndex(g_strips->master_sel, EMUSBK_MIX_COUNT);
        if (sel >= 0) rec_mix = sel;
    }

    // SILENCE DETECTION LOOKS AT EVERY MIX, not at the one being
    // staged, and keeps ONE CLOCK PER MIX.
    //
    // It used to read the staged mix, which was the only one that went
    // anywhere. With per-sink mix selection that is wrong in the mode
    // where it matters most: a pacer-mode pump always stages Mix0, so a
    // device routed to Mix2 would be judged silent by Mix0 and released
    // ten seconds into a take, and would not wake promptly when Mix2
    // started.
    //
    // Then it took the loudest of all four into one clock, so ANY mix
    // with signal held every box - a box on a silent mix stayed held
    // while another mix played (owner, 2026-12-09: a box with no signal
    // must not be held). Each mix now has its own clock and latch, and
    // the supervisor judges each box by the mix it plays.
    double mix_pk[EMUSBK_MIX_COUNT] = { 0.0 };
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        const double* macc = p->acc[m];

        double mgain_l = 1.0, mgain_r = 1.0;
        if (g_strips) {
            EmusbkMasterMix* mm = &g_strips->master[m];
            // Dim is NOT applied here: it moves the fader itself, so its
            // effect is already in gain_cdb. Attenuating again would dim
            // twice and make the meters disagree with the fader.
            double g = EmuStripGainLinear(mm->gain_cdb);
            if (mm->mute) g = 0.0;
            // Same linear balance law a strip uses: attenuate the far
            // side, never boost — a constant-power law would raise the
            // level of a centred stereo mix.
            // Clamped like a strip's pan: shared memory, any writer.
            const LONG mp = EmuReadRange(mm->pan, EMUSBK_STRIP_PAN_MIN,
                                         EMUSBK_STRIP_PAN_MAX);
            EmuStripBalance(g, mp, &mgain_l, &mgain_r);
        }

        const int to_stage = (m == OUT_MIX);
        const int to_rec   = rec_take && (m == rec_mix);
        // This mix's own ring, and where in it to write. Taken once per
        // mix rather than per frame; the cursor is advanced after the
        // frame loop so a consumer never sees a half-written period.
        EmuVirtualSharedState* const oring = p->out_view[m];
        const unsigned long owpos =
            oring ? (unsigned long)oring->ring_wpos : 0ul;
        const int mmono    = (g_strips && g_strips->master[m].mono) ? 1 : 0;
        // Read once per period beside the flag, and CLAMPED: it comes
        // from shared memory and a stray value must read as the fold.
        const int mmono_src = g_strips
            ? (EmuReadIndex(g_strips->master[m].mono_src, EMUSBK_MONO_RIGHT + 1) < 0
                   ? EMUSBK_MONO_FOLD
                   : EmuReadIndex(g_strips->master[m].mono_src, EMUSBK_MONO_RIGHT + 1))
            : EMUSBK_MONO_FOLD;

        LONG clipped_l = 0, clipped_r = 0;
        double mpk[2] = { 0.0, 0.0 };

        if (!p->acc_used[m]) {
            // Nobody fed this mix this period: its output is silence,
            // and silence needs no gain, fold, clamp or meter. What it
            // still needs is delivering, to every consumer that would
            // otherwise read stale frames - the stage, the recorder tap
            // and the mix's own ring, whose cursor advances below as
            // for any other period.
            if (to_stage) {
                memset(p->stage, 0, (size_t)frames * 2 * sizeof(LONG));
            }
            if (to_rec) {
                memset(g_rec_scratch, 0, (size_t)frames * 2 * sizeof(float));
            }
            if (oring) {
                for (long f = 0; f < frames; f++) {
                    const unsigned long slot =
                        (owpos + (unsigned long)f) & (EMU_VRING_FRAMES - 1);
                    oring->ring[slot * EMU_VRING_CHANNELS]     = 0;
                    oring->ring[slot * EMU_VRING_CHANNELS + 1] = 0;
                }
            }
        } else {
            for (long f = 0; f < frames; f++) {
                // Both channels in hand before either is scaled, because the
                // fold needs the pair. Same order as a strip: mono, then the
                // balance - so the master balance pans the folded mix.
                double fl = macc[(size_t)f * 2];
                double fr = macc[(size_t)f * 2 + 1];
                if (mmono) {
                    // Fold, or one side of the mix on both - the master's
                    // Mono menu, read once per period like the flag itself.
                    EmuStripMono(mmono_src, &fl, &fr);
                }
                for (int ch = 0; ch < 2; ch++) {
                    double d = (ch == 0 ? fl : fr) *
                               (ch == 0 ? mgain_l : mgain_r);
                    // Meter magnitude comes from the PRE-clamp value. Taken
                    // after, it can never exceed full scale, so every
                    // overload would meter as an unremarkable 0.0 dBFS.
                    double mg = d < 0 ? -d : d;
                    if (mg > mpk[ch]) mpk[ch] = mg;
                    // Recorder tap, PRE-clamp and pre-requantise. Float
                    // files then keep an over intact and it can be recovered
                    // by pulling gain down afterwards; taken three lines
                    // later it would already be flat-topped and gone.
                    // 2147483648.0 (not ...647) so that negative full scale
                    // maps exactly to -1.0.
                    if (to_rec) {
                        g_rec_scratch[(size_t)f * 2 + ch] =
                            (float)(d / 2147483648.0);
                    }
                    if (d >  2147483647.0) {
                        d =  2147483647.0;
                        if (ch == 0) clipped_l = 1; else clipped_r = 1;
                    }
                    if (d < -2147483648.0) {
                        d = -2147483648.0;
                        if (ch == 0) clipped_l = 1; else clipped_r = 1;
                    }
                    const LONG sv = (LONG)d;
                    if (to_stage) {
                        p->stage[(size_t)f * 2 + ch] = sv;
                    }
                    if (oring) {
                        const unsigned long slot =
                            (owpos + (unsigned long)f) & (EMU_VRING_FRAMES - 1);
                        oring->ring[slot * EMU_VRING_CHANNELS + ch] = sv;
                    }
                }
            }
        }

        // Cursor last, so a consumer that reads it sees a complete
        // period or nothing - the same publish order the single ring
        // always used. Stamped with the period's ideal instant in pacer
        // mode; in engine mode the device's callback IS the clock, and
        // now is as ideal as it gets.
        if (oring) {
            LONGLONG stamp = p->pace_due_qpc;
            if (!stamp) {
                LARGE_INTEGER q;
                QueryPerformanceCounter(&q);
                stamp = q.QuadPart;
            }
            EmuRingCommitAt(oring, owpos, (unsigned long)frames, stamp);
        }

        // The meter magnitudes this mix just produced also answer the
        // silence question, so nothing extra is measured for it.
        mix_pk[m] = (mpk[0] > mpk[1]) ? mpk[0] : mpk[1];

        if (g_strips) {
            EmusbkMasterMix* mm = &g_strips->master[m];
            const LONG mdb_l = (LONG)EmuPeakCentiDb(mpk[0]);
            const LONG mdb_r = (LONG)EmuPeakCentiDb(mpk[1]);
            if (mdb_l > mm->peak_l) InterlockedExchange(&mm->peak_l, mdb_l);
            if (mdb_r > mm->peak_r) InterlockedExchange(&mm->peak_r, mdb_r);
            // Sticky: a clip is usually one buffer long and would fall
            // between the panel's meter ticks if it were momentary. The
            // panel clears it when the user acknowledges.
            if (clipped_l) InterlockedExchange(&mm->clip_l, 1);
            if (clipped_r) InterlockedExchange(&mm->clip_r, 1);
        }
    }
    if (rec_take) HubRecPush(g_rec_scratch, frames, p->rate);
    // mpk is PRE-clamp, so it can exceed int32; saturate rather than
    // wrap, or a loud enough overload would read as silence.
    ULONGLONG now = 0;
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        const LONG peak = (mix_pk[m] >= 2147483647.0)
                              ? 2147483647L : (LONG)mix_pk[m];
        if (peak < HUB_SILENCE_THRESHOLD) continue;
        if (!now) now = EmuTickMs();
        // Silent → audible: wake the supervisor so the device opens now
        // rather than up to a poll period later.
        //
        // This is also the ONE place a mix's release latch is cleared -
        // real signal, measured in the audio path, is the only evidence
        // that re-taking the device is worth a stop/start.
        const int was_released =
            (InterlockedCompareExchange(&g_silence_released[m], 0, 1) == 1);
        if ((was_released ||
             now - g_last_signal_ms[m] > HUB_SILENCE_RELEASE_MS) &&
            EmuEventValid(&g_hub_wake)) {
            EmuEventSet(&g_hub_wake);
        }
        g_last_signal_ms[m] = now;
    }

    // Publish the period into the MixerOut ring (phase C): data first,
    // wpos advance after with a full fence — mirror of the virtuals'
    // BridgePublishHalf ordering.

    // ---- cost of this period -------------------------------------
    if (prof) {
        static LARGE_INTEGER freq;
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        if (freq.QuadPart > 0) {
            const LONG us = (LONG)(((t1.QuadPart - t0.QuadPart) * 1000000)
                                   / freq.QuadPart);
            const LONG budget = (p->rate > 0)
                ? (LONG)(((LONGLONG)frames * 1000000) / p->rate) : 0;
            if (budget > 0) InterlockedExchange(&g_pull_budget_us, budget);

            // Read the way they are written - through Interlocked - so
            // every access agrees (C28112).
            if (InterlockedCompareExchange(&g_pull_warm, 0, 0) > 0) {
                // Still warming: this period built things the next ones
                // will only use. Counting it would drown every figure.
                InterlockedDecrement(&g_pull_warm);
            } else {
                // EWMA over ~64 periods, in 1/16ths so the mean keeps a
                // fraction at the microsecond scale this lives at.
                LONG m = InterlockedCompareExchange(&g_pull_us_mean_x16, 0, 0);
                m = m + (((us * 16) - m) / 64);
                InterlockedExchange(&g_pull_us_mean_x16, m);
                // MAX matters because a mean inside budget with one
                // spike over it still drops audio, so it is a plain
                // high-water mark and is never decayed.
                if (us > InterlockedCompareExchange(&g_pull_us_max, 0, 0)) {
                    InterlockedExchange(&g_pull_us_max, us);
                }
                if (budget > 0 && us > budget) InterlockedIncrement(&g_pull_over);
            }
        }
    }
}

// Engine packet callback — fill `frames` of interleaved 24-bit packed
// LE stereo from the staging buffer, pulling a fresh bus period
// whenever it runs dry. Same int32→24-bit packing as the virtual
// driver's PacketCb (v>>8, v>>16, v>>24).
int HubPumpPacketCb(void* user, unsigned char* buf,
                           unsigned long bytes, unsigned int frames) {
    HubPump* p = (HubPump*)user;
    if (EmuEventIsSet(&p->stop_evt)) return 1;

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
    const unsigned int ch = (p->out_ch == 4) ? 4u : 2u;
    const unsigned int frame_bytes = ch * 3u;
    if ((unsigned long)frames * frame_bytes > bytes) {
        frames = (unsigned int)(bytes / frame_bytes);
    }
    // Where the pair sits in the frame - or -1, a 3/4 the stream does not
    // carry (stereo above 96 kHz): the period is still pulled, so the bus
    // keeps its clock, and the packet goes out silent (EmuSinkPairByteOffset).
    const int po = EmuSinkPairByteOffset((int)ch, p->out_pair);
    const unsigned int pair_off = (po > 0) ? (unsigned int)po : 0u;
    unsigned char* dst = buf;
    if (ch == 4) memset(buf, 0, (size_t)frames * frame_bytes);
    // Frames the bus produced, exactly - the bus-rate meter in the
    // supervisor's trace divides this by QPC time. Counting pulls
    // instead was 178 ppm coarse per 30 s at 44.1 kHz (one pull is a
    // whole period), which is no use against a 53 ppm question.
    InterlockedExchangeAdd(&p->out_frames, (LONG)frames);
    InterlockedIncrement(&p->out_packets);
    for (unsigned int f = 0; f < frames; f++) {
        if (p->stage_pos >= p->period) {
            HubBusPull(p);
            // The box's OUTPUT DELAY: the pull has published the MixerOut
            // ring already, so only the wire to this box is held back.
            EmuDelayProcess(&p->delay, p->stage, p->period);
            // A box saying its name, when Identify armed it for this
            // pump: after the pull, so it reaches the wire and not the
            // MixerOut ring.
            HubClipMix(p, p->stage, p->period);
            p->stage_pos = 0;
        }
        LONG l = p->stage[(size_t)p->stage_pos * 2];
        LONG r = p->stage[(size_t)p->stage_pos * 2 + 1];
        EmuPack24Stereo(dst + pair_off, (int)l, (int)r);   // rounded, not truncated
        dst += frame_bytes;
        p->stage_pos++;
    }
    if (po < 0) memset(buf, 0, (size_t)frames * frame_bytes);   // the pair is not here
    return 0;
}

static EMU_THREAD_PROC(HubPumpWorker) {
    HubPump* p = (HubPump*)arg;
    EngineRun(p->engine, EMUSBK_ENGINE_RUN_FOREVER);
    // Any exit we didn't request (device lost, an engine error) marks the
    // pump dead; the supervisor rebuilds it. Mirrors the DAW-side
    // WorkerProc contract.
    if (!EmuEventIsSet(&p->stop_evt)) {
        InterlockedExchange(&p->died, 1);
    }
    return 0;
}

// PACER-mode worker — pulls the bus at the bus rate with absolute QPC
// deadlines (the pacing fix from the ASIO host saga: subtracting the
// work time from the next wait keeps the LONG-RUN rate exact; naive
// wait-a-period-after-work runs slow by work/period). Consumers of the
// MixerOut ring servo their own long-run rate to ours, so drift-free
// production is all that's needed here.
static EMU_THREAD_PROC(HubPacerWorker) {
    HubPump* p = (HubPump*)arg;
    EmuTimerResolutionBegin();
    // Pro Audio, not merely TIME_CRITICAL. This thread IS the clock,
    // so it wants the real-time band (base ~24) rather than the top
    // of the normal one (15), where it is only equal to every other
    // time-critical thread on the machine. Same call the URB submit
    // loop and the bridge pumps use.
    HANDLE mmcss = EmusbkAudioThreadJoin();
    // THE WAIT, NOT THE SCHEDULE. The deadlines below are exact, but a
    // timed wait only wakes on the scheduler's tick, and Windows 11 stops
    // honouring the 1 ms tick requested above once the panel's window is
    // covered or minimized: this thread then woke once per 15.9 ms tick
    // for a 5.8 ms period, and even its 1 ms catch-up wait cost a whole
    // tick, so the bus ran at 0.365x and every destination starved
    // (measured 2026-09-15). The precise timer is not throttled. The
    // resolution request stays, for the fallback path.
    EmuPreciseTimer pt;
    EmuPreciseTimerOpen(&pt);

    LARGE_INTEGER fr, qpc;
    QueryPerformanceFrequency(&fr);
    const double ms_per_tick = 1000.0 / (double)fr.QuadPart;
    const double period_ms   = 1000.0 * p->period / (double)p->rate;
    QueryPerformanceCounter(&qpc);
    double next_ms = (double)qpc.QuadPart * ms_per_tick;

    for (;;) {
        next_ms += period_ms;
        QueryPerformanceCounter(&qpc);
        double now_ms = (double)qpc.QuadPart * ms_per_tick;
        double delta  = next_ms - now_ms;
        if (delta < 0.0) {
            // Late. Ordinary lateness is CAUGHT UP: run now and leave
            // next_ms on the ideal grid, so the long-run rate stays
            // exact. Anchoring to `now` handed every miss to the media
            // clock and the stream ran slow by the sum of them - the
            // lesson the bridge driver's schedule already carries. Only
            // a real stall re-anchors, because catching up on 100 ms
            // would burst that much audio at once.
            if (-delta > EMUSBK_PACER_REBASE_MS) next_ms = now_ms;
            // A whole period late is a stall somebody should see: the
            // destinations starve on exactly this, and the trace is
            // how "which thread" gets answered. Not the first pulls:
            // the thread starts ~25 ms after its grid does and catches
            // up in a burst, which is the start burst the destinations'
            // priming handles, not a stall.
            if (-delta > period_ms && p->pulls > 16) {
                EMU_DBG_PRINTF("[emusbk_hub] pacer LATE %.1f ms\n", -delta);
            }
            delta = 0.0;
        }
        DWORD wait_ms = (DWORD)(delta + 0.5);
        if (wait_ms < 1) wait_ms = 1;
        if (EmuEventWaitPrecise(&p->stop_evt, &pt, wait_ms)) break;
        // The period's IDEAL instant goes into every ring's commit
        // stamp: consumers measure their phase against the schedule,
        // not against when this thread happened to wake.
        p->pace_due_qpc = (LONGLONG)(next_ms / ms_per_tick + 0.5);
        HubBusPull(p);   // publishes into the MixerOut ring
    }

    EmuPreciseTimerClose(&pt);
    EmusbkAudioThreadLeave(mmcss);
    EmuTimerResolutionEnd();
    return 0;
}

// Tear down in the strict order stop → join → engine close → ring →
// members.
void HubPumpDestroy(void) {
    HubPump* p = g_pump;
    if (!p) return;
    g_pump = NULL;
    HubClipForget(p);                  // before the join: see HubClipMix
    EmuEventSet(&p->stop_evt);
    if (EmuThreadValid(&p->worker)) {
        if (!EmuThreadJoin(&p->worker, 5000)) {
            // Never TerminateThread here: the worker is inside EngineRun
            // and holds `p` (its packet callback reads p->stage, p->stop_evt
            // …). Killing it also strands the CRT heap lock. Everything
            // below would then free memory and handles the thread is still
            // using, so abandon the whole pump instead.
            EMU_DBG("[emusbk_hub] pump worker did not exit; leaking pump\n");
            return;
        }
        EmuThreadClose(&p->worker);
    }
    if (p->engine) EngineClose(p->engine);
    EmuDelayClose(&p->delay);          // after the join: the packet callback uses it
    HubDevStateClose(p);
    HubBusCloseOutRing(p);
    HubPumpDisconnectMembers(p);
    if (p->mix_lock_ok) {
        EmuLockDelete(&p->mix_lock);
        p->mix_lock_ok = 0;
    }
    EmuEventClose(&p->stop_evt);
    free(p);
    EMU_DBG("[emusbk_hub] pump destroyed\n");
}

// Undo a pump that never started, in the reverse of the order it was
// built. Every failure path in HubPumpCreate comes through here, so what
// the success path acquires and what a failure releases are the same
// list - they were not: a thread that failed to start left the device
// claim in the refcount (the device read "in use" until the panel
// restarted) and the mix_lock critical section never deleted (audit H4).
static void HubPumpAbandon(HubPump* p) {
    if (p->engine) { EngineClose(p->engine); p->engine = NULL; }
    EmuDelayClose(&p->delay);
    HubDevStateClose(p);            // releases the claim, if one was added
    HubBusCloseOutRing(p);
    HubPumpDisconnectMembers(p);
    if (p->mix_lock_ok) {
        EmuLockDelete(&p->mix_lock);
        p->mix_lock_ok = 0;
    }
    EmuEventClose(&p->stop_evt);
    free(p);
}

// Build + start the bus for the desired config at the resolved rate,
// in the given mode. Returns 1 on success (g_pump set), 0 on failure
// (state cleaned up).
int HubPumpCreate(const HubDesired* d, int mode) {
    HubPump* p = (HubPump*)calloc(1, sizeof(HubPump));
    if (!p) return 0;
    p->mode = mode;
    wcsncpy_s(p->hw_key, _countof(p->hw_key), d->hw_key, _TRUNCATE);
    wcsncpy_s(p->vin_name, _countof(p->vin_name), d->vin_name, _TRUNCATE);
    if (mode == HUB_PUMP_MODE_ENGINE) {
        wcsncpy_s(p->dev_path, _countof(p->dev_path),
                  g_hub_devs[d->dev_idx].interface_path, _TRUNCATE);
    }
    p->rate        = d->rate;
    p->period      = HubPeriodForRate(d->rate);
    p->members_sig = d->members_sig;
    p->stage_pos   = p->period;        // force a pull on first packet

    // Per-pump: a peak or an over count carried in from the previous
    // run would be measured against a budget that no longer applies.
    HubPullStatsReset();

    if (!EmuEventCreate(&p->stop_evt, 1)) { free(p); return 0; }
    EmuLockInit(&p->mix_lock);
    p->mix_lock_ok = 1;

    HubPumpConnectMembers(p);
    HubBusOpenOutRing(p);   // MixerOut ring — published in both modes

    if (mode == HUB_PUMP_MODE_ENGINE) {
        EmusbkEngineCfg cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.iface = 1;
        // FOUR CHANNELS WHEN THE DEVICE IS SET TO FOUR, so its second
        // pair is reachable at all. The mix is still stereo; which pair
        // it lands on is chosen in the matrix, and the other pair
        // receives silence - one engine carries both, and only one of
        // them can have the mix.
        //
        // HubPickAlt answers with what it could actually open: there is
        // no 4-channel alt at 176.4/192 kHz, so up there this comes back
        // 2 and the device runs stereo regardless of the setting.
        p->play_1ms = HubPlaybackPrefer1ms(p->hw_key, p->rate);
        cfg.expect_channels =
            HubPickAlt(p->play_1ms, p->rate,
                       HubDeviceOutChannelsByHwKey(p->hw_key),
                       &cfg.alt, &cfg.rate_id);
        cfg.pkt_offset_adj = -1;
        // The box's own URB depth (engine/emusbk_engine_settings.h); it
        // was a constant 8 until 2026-10-27.
        p->urbs = HubEngineUrbs(p->hw_key);
        cfg.urbs_in_flight = p->urbs;

        p->out_ch   = 2;
        p->out_pair = 0;
        // The box's OUTPUT DELAY, before the engine so its first packet
        // obeys it. No memory: plays undelayed.
        if (EmuDelayOpen(&p->delay, p->rate, p->period)) {
            InterlockedExchange(&p->delay.want,
                                EmuDelayFrames(&p->delay, HubOutputDelayUs(p->hw_key), p->rate));
            p->delay.cur = p->delay.want;
        }
        p->engine = EngineOpenByPath(&cfg, p->dev_path, HubPumpPacketCb, p);
        if (p->engine) {
            // The engine is the authority on what was opened - see the
            // note in HubPumpPacketCb about why guessing is fatal here.
            EmusbkEngineInfo ei;
            memset(&ei, 0, sizeof(ei));
            EngineGetInfo(p->engine, &ei);
            p->out_ch = (ei.channels == 4) ? 4 : 2;
            // By the channels ASKED for, as on every route
            // (HubSinkPairForKey): a 3/4 on a stream that opened stereo
            // plays silence in HubPumpPacketCb, not the mix on 1/2.
            p->out_pair = HubSinkPairForKey(p->hw_key);
        }
        if (!p->engine) {
            HubPumpAbandon(p);
            return 0;
        }
        // The engine opened ⇒ we hold the device's iso pipe. Announce it.
        HubDevStateOpen(p, g_hub_devs[d->dev_idx].instance_id);
    }
    if (!EmuThreadStart(&p->worker,
                        mode == HUB_PUMP_MODE_ENGINE ? HubPumpWorker
                                                     : HubPacerWorker,
                        p)) {
        HubPumpAbandon(p);
        return 0;
    }
    p->started_ms = EmuTickMs();
    g_pump = p;
    // A take open at the previous bus rate must not receive this one's
    // frames; stop it here, on the supervisor thread, before the first
    // pull can push anything.
    HubRecOnBusRate(p->rate);
    EMU_DBG_PRINTF("[emusbk_hub] bus started: mode=%s dest=%ls @ %d Hz, "
                   "%d member(s)\n",
                   mode == HUB_PUMP_MODE_ENGINE ? "engine" : "pacer",
                   mode == HUB_PUMP_MODE_ENGINE ? p->hw_key : p->vin_name,
                   p->rate, p->n_mix);
    return 1;
}

void HubMemberServo(HubPump* p, HubMixSrc* s) {
    // The TRIM converter is always the actuator. On a cross-rate
    // member `rs` is the rate converter sitting upstream of it, and
    // its ratio is fixed at construction - setting it would fail.
    if (!p || !s || !s->rs_trim || !s->servoed) return;
    // NOT WHILE THE PRODUCER IS NOT DELIVERING.
    //
    // `starved` is set when the fill finds less than a period in the
    // ring and cleared only once it is back above its cushion, so it is
    // exactly "there is nothing to servo toward". Asking an absent
    // producer to speed up changes nothing - and it is not merely
    // cosmetic: the trim PARKS at its rail, so when audio returns the
    // member runs 500 ppm fast until the 16-second loop unwinds it.
    //
    // Measured: two bridges with no application playing into them sat at
    // `ppm=+500 AT-RAIL` indefinitely, and started clean at +0 once this
    // gate was in.
    //
    // `starved` rather than `avail_ema <= 0`, which is nearly the same
    // test and not quite: a trickle that never fills the cushion reads
    // as a positive average while still being starved - caught at
    // ema=7.44 on the first tick after playback began. The latch says
    // what the average only implies.
    //
    // RESET TO UNITY ON THE WAY OUT. Both fields are written in exactly
    // one place, below, so an early return that skipped them left the
    // last measurement standing forever and every consumer reprinted it
    // as if current - an idle endpoint wearing the readout of a failing
    // one. The same rule this file applies to a row of zeros, inverted:
    // there zeros read as "measured and healthy" when nothing was
    // measured; here a stale number reads as a measured fault.
    if (s->ring_cushion <= 0 || s->starved) {
        if (s->drift_ppm != 0) {
            s->integ = 0.0;
            ResamplerSetRatio(s->rs_trim, 1.0);
        }
        s->drift_ppm = 0;
        s->servo_sat = 0;
        return;
    }
    // Nothing measured yet - the first ticks after a member joins.
    if (s->avail_ema <= 0.0) return;

    // Feed the meter from the producer cursor the fill sampled. A tick
    // whose pairing is not trustworthy is dropped inside the meter, not
    // here - a dropped sample costs precision, a wrong one correctness.
    {
        LARGE_INTEGER freq;
        const LARGE_INTEGER now = s->obs_qpc;   // the fill's own reading
        QueryPerformanceFrequency(&freq);
        if (s->meter_qpc.QuadPart != 0 && freq.QuadPart > 0 &&
            now.QuadPart > s->meter_qpc.QuadPart) {
            // Unsigned difference: the cursor wraps, as everything that
            // reads it in this file already assumes.
            // A cursor that has not moved means the fill did not run this
            // tick, not that the producer stopped - feeding it would
            // claim a rate of zero.
            const unsigned long moved = s->obs_wpos - s->meter_wpos;
            if (moved != 0)
            EmusbkRateMeterFeed(&s->meter, (double)moved,
                                (double)(now.QuadPart - s->meter_qpc.QuadPart)
                                    / (double)freq.QuadPart,
                                (double)p->rate);
        }
        s->meter_wpos = s->obs_wpos;
        s->meter_qpc  = now;
    }

    // EMUSBK_HUB_MEMBER_FF_ON=1 applies the meter's reading, which is
    // how the A/B below was run. Off by default.
    //
    // EMUSBK_HUB_SERVO_TRACE=1 logs every tick instead of every ~30 s,
    // because a 30 s interval cannot measure a settle that takes 17.
    // GetEnvironmentVariableA rather than getenv: this file builds with
    // /W4 /WX and the CRT deprecates getenv there.
    static int ff_checked = 0, ff_on = 0, trace = 0;
    if (!ff_checked) {
        char buf[8];
        ff_on = (EmuGetEnv("EMUSBK_HUB_MEMBER_FF_ON", buf, sizeof(buf)) > 0 && buf[0] == '1');
        trace  = (EmuGetEnv("EMUSBK_HUB_SERVO_TRACE", buf, sizeof(buf)) > 0 && buf[0] == '1');
        ff_checked = 1;
    }
    // MEASURED AND REJECTED. The meter below runs, and its reading is
    // published for the status pane, but it is NOT applied to the loop.
    // (The member meter still pairs the fill's cursor with the fill's
    // own QPC - obs_wpos/obs_qpc - which is already the right pairing;
    // the destination side's mismatch, fixed 2026-09-11, did not apply
    // here. The verdict below stands as measured.)
    //
    // A/B'd on hardware 2026-08-23, same route both ways:
    //
    //   member  (0204 capture -> mixer)   settle 155 -> 196 s, trim spread
    //                                     196 -> 231 ppm
    //   dest    (mix -> 0404)             settle 203 -> 194 s, spread
    //                                     156 -> 242 ppm, worst 87 -> 103 fr
    //   dest    (mix -> Tracker Pre)      settle unchanged, spread
    //                                     7 -> 87 ppm, worst 91 -> 111 fr
    //
    // The reason is visible in the ff-OFF runs, where the meter measures
    // without being applied: its range is -43..+168 ppm while the trim it
    // would inform settles at +-7. The measurement noise DWARFS the drift.
    // Feeding that to a loop whose 16-second time constant already finds
    // the constant perfectly well can only add jitter, and did.
    //
    // srctest test 7 predicted a 5x win and was right about the case it
    // simulates: 120 ppm of drift with a NOISELESS meter. Real hardware
    // here has a fraction of that drift and a measurement noisier than the
    // thing being measured. Same trap the note below already describes in
    // other words - a wrong constant is worse than no constant, and a noisy
    // one is a wrong constant that keeps changing.
    //
    // The BRIDGE is the exception and still applies it (see
    // panel/emusbk_panel_bridge.c): there the actuator is the producer's
    // own clock, so the measurement IS the correction, and nothing
    // resamples. Set EMUSBK_HUB_*_FF_ON=1 to re-run the experiment here.
    const double ff_meas = ff_on ? EmusbkRateMeterRatio(&s->meter) : 1.0;
    const double ratio = EmusbkServoRatio(ff_meas,                                          s->avail_ema,
                                          (double)s->ring_cushion,
                                          HUB_SERVO_DT_S, (double)p->rate,
                                          &s->integ, &s->servo_sat);
    s->drift_ppm = EmusbkServoPpm(ratio);

    if (trace) {
        // `meter` is the member's OWN rate against QPC, whether or not
        // it is applied (`ff` is what is applied: 0 unless FF_ON). The
        // two together say what the trim is made of.
        double mppm = 0.0;
        (void)EmusbkRateMeterPpm(&s->meter, &mppm);
        EMU_DBG_PRINTF("[emusbk_hub] mservo %ls avail=%.0f target=%d "
                       "ff=%+.0f ppm meter=%+.0f ppm trim=%+d ppm%s\n",
                       s->name, s->avail_ema, s->ring_cushion,
                       (ff_meas - 1.0) * 1e6, mppm, s->drift_ppm,
                       ff_on ? " [ff ON]" : "");
    }

    if (ResamplerSetRatio(s->rs_trim, ratio) != 0) {
        // Outside the converter's window. Refusing is right, but it
        // means we are NOT tracking — say so rather than look healthy.
        if (!s->servo_clamped) {
            EMU_DBG_PRINTF("[emusbk_hub] input servo clamped on %ls: %d ppm "
                           "outside window; not tracking\n",
                           s->name, s->drift_ppm);
        }
        s->servo_clamped = 1;
    } else {
        s->servo_clamped = 0;
    }
}
