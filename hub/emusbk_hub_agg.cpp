// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_agg.cpp — aggregate output, aligned capture and output alignment.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include "emusbk_hub_internal.h"

#include "../engine/emusbk_notice.h"    // EmuNoticePost: the panel's tray notice (a no-op off Windows)
#if defined(_WIN32) || defined(__APPLE__)
#include "emusbk_box_status_block.h"   // EmusbkAggSyncRead: hardware sync's rule
#endif

// =====================================================================
// AGGREGATE OUTPUT — one destination per member pair.
//
// The whole of phase 2 is HubManageAggregates (below) plus the ring the
// endpoint publishes. An aggregate is not a new audio path: each member
// pair is an ordinary HubDest reading an ordinary ring, so on the software
// clock it inherits the cushion, the variable-ratio converter and the drift
// servo that multi-destination was built and hardware-verified with.
//
// Its own table rather than the mixer's, because the two are rebuilt by
// different owners on different conditions — and they can never contend
// for a device, since a member of an aggregate is removed from the
// matrix and so can never be a mixer destination.
//
// THE CLOCK (owner, 2026-10-20): on the SOFTWARE clock every member is
// servoed to the endpoint's own cadence and nothing is bit-transparent.
// HARDWARE-SYNCED (0404s sharing the master's clock over S/PDIF) every
// member is PINNED at unity and the endpoint's cadence follows the master
// (g_agg_pinned, g_agg_is_ref; the sweep in emusbk_hub_supervisor.cpp).
// =====================================================================


HubDest* g_agg_dests[HUB_MAX_AGG_DESTS];
wchar_t  g_agg_owner[HUB_MAX_AGG_DESTS][80];   // aggregate name
int      g_agg_pair [HUB_MAX_AGG_DESTS];       // pair within it
// Output-alignment calibration state, one per slot. See HubAggCalibrate:
// armed when a member set changes, sampled once it has settled, then
// left alone.
static ULONGLONG g_agg_align_since[HUB_MAX_AGG_DESTS];
static int      g_agg_align_done [HUB_MAX_AGG_DESTS];
// PINNED: this slot's converter stays at unity and is never servoed, so it
// plays exactly what the host produced. Every member of a hardware-SYNCED
// aggregate (owner, 2026-10-20): they all run on the master's crystal, so
// there is no rate difference to correct. None while on the software clock.
int g_agg_pinned[HUB_MAX_AGG_DESTS];
// REFERENCE: this slot is the MASTER - the one the ENDPOINT's cadence
// follows (published as out_master; its transfers are counted for the
// endpoint, HubAggClockService). Set only while synced.
int g_agg_is_ref[HUB_MAX_AGG_DESTS];
// The sweep has judged this slot's clock at least once - so a change to
// pinned is a sync RETURNING mid-session, not the session's first one.
int g_agg_sync_seen[HUB_MAX_AGG_DESTS];
// Consecutive sweeps a returning sync has held (the sweep's settle rule).
int g_agg_sync_hold[HUB_MAX_AGG_DESTS];
// Published as out_realign: bumped by HubAggRealign.
static LONG g_agg_realign_gen[HUB_MAX_AGG_DESTS];
// MUTED (owner, 2026-11-19): hardware mode, and this member's box does not
// have the master's clock - or has not held it HUB_SYNC_SETTLE_TICKS sweeps
// since it lost it. Its output is held silent (not placed) and the endpoint
// drops its inputs (out_muted). The sweep sets and clears it
// (HubAggMuteSweep); a member created while its siblings play starts muted,
// so a box coming back also settles before it is placed.
int g_agg_muted[HUB_MAX_AGG_DESTS];
// Consecutive sweeps this member has had the master's clock.
static int g_agg_clock_ticks[HUB_MAX_AGG_DESTS];
// The drift guard caught this member locked to some other clock
// (HubAggSyncTrip): muted until its clock drops and comes back - a cable
// moved, a new chance.
static int g_agg_guard_muted[HUB_MAX_AGG_DESTS];


static void HubAggCapDestroy(int slot);
static void HubAggSyncGuardRearm(int slot);

static void HubAggDestroySlot(int i) {
    HubDestDestroyIn(g_agg_dests, i);
    HubAggCapDestroy(i);
    // A member leaving changes what "deepest" means, so the whole
    // aggregate is re-armed rather than keeping biases measured against
    // a set that no longer exists.
    for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
        if (g_agg_dests[j] && g_agg_owner[i][0] &&
            _wcsicmp(g_agg_owner[j], g_agg_owner[i]) == 0) {
            g_agg_dests[j]->align_bias = 0;
            g_agg_align_done[j]  = 0;
            g_agg_align_since[j] = EmuTickMs();
        }
    }
    g_agg_align_done[i]  = 0;
    g_agg_align_since[i] = EmuTickMs();
    g_agg_pinned[i]      = 0;
    g_agg_is_ref[i]      = 0;
    g_agg_sync_seen[i]   = 0;
    g_agg_sync_hold[i]   = 0;
    g_agg_muted[i]       = 0;
    g_agg_clock_ticks[i] = 0;
    g_agg_guard_muted[i] = 0;
    g_agg_owner[i][0] = L'\0';
    g_agg_pair[i]     = -1;
}

// Does this member's box have the master's clock at its session's rate
// (EmusbkAggMemberHasClock - the rule, once)? 0 for a member not in the
// aggregate's records.
static int HubAggSlotHasClock(int slot) {
#if defined(_WIN32) || defined(__APPLE__)
    HubDest* d = g_agg_dests[slot];
    if (!d || !g_agg_owner[slot][0]) return 0;
    EmusbkAggSyncView v;
    EmuAggregateSyncState(g_agg_owner[slot], &v);
    const unsigned int h = EmusbkHwKeyHash(d->hw_key);
    for (int mi = 0; mi < v.n; mi++) {
        if (v.hash[mi] == h) return EmusbkAggMemberHasClock(&v, mi, d->rate);
    }
    return 0;
#else
    // No box status block here (Windows' service and the Mac's hubd publish
    // one; Linux does not yet): nobody is muted for want of a clock nothing reads.
    (void)slot;
    return 1;
#endif
}

// ONE BOX WITHOUT THE CLOCK IS MUTED, NOT THE AGGREGATE MOVED (owner,
// 2026-11-19). Once a supervisor sweep, for every pinned member, placed or
// not: no clock (or the guard's verdict) mutes it at once - a placed member
// is un-placed, which holds it silent (HubDestHeld) - and the clock must
// then hold HUB_SYNC_SETTLE_TICKS sweeps before it plays again: a box that
// has just locked is still settling (measured, placed at once the boxes
// drifted to +19 / -35 / -125 / -225 frames apart). HubAggPlaceCursors then
// places it on the late-member path, at the others' position. The guard's
// mute is re-armed by the clock dropping: a person moving a cable.
//
// NOT BEFORE THE SESSION PLAYS: until the aggregate's first placement the
// start waits for every member's lock itself (HubAggPlaceCursors), and a
// mute set meanwhile would add the settle to every rate-change start.
static int HubAggOwnerPlaying(const wchar_t* owner) {
    for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
        if (g_agg_dests[j] && _wcsicmp(g_agg_owner[j], owner) == 0 &&
            InterlockedCompareExchange(&g_agg_dests[j]->placed, 0, 0)) {
            return 1;
        }
    }
    return 0;
}

void HubAggMuteSweep(void) {
    for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
        HubDest* d = g_agg_dests[i];
        if (!d || !g_agg_owner[i][0]) continue;
        if (!g_agg_pinned[i]) {                  // the software clock mutes nobody
            g_agg_muted[i] = g_agg_clock_ticks[i] = g_agg_guard_muted[i] = 0;
            continue;
        }
        const int playing = HubAggOwnerPlaying(g_agg_owner[i]);
        const int raw = HubAggSlotHasClock(i);
        if (!raw && g_agg_guard_muted[i]) {
            g_agg_guard_muted[i] = 0;
            EMU_DBG_PRINTF("[emusbk_hub] %ls pair %d: clock dropped - drift guard re-armed\n",
                           g_agg_owner[i], g_agg_pair[i]);
        }
        const int has = raw && !g_agg_guard_muted[i];
        if (has) {
            if (g_agg_clock_ticks[i] < 1000000) g_agg_clock_ticks[i]++;
        } else {
            g_agg_clock_ticks[i] = 0;
        }
        // A PLACED member is muted whatever its siblings do - the last one
        // still placed (the master gone, every slave losing it in turn) must
        // not go on playing pinned without a clock.
        if (!has && (playing || InterlockedCompareExchange(&d->placed, 0, 0))) {
            if (!g_agg_muted[i]) {
                EMU_DBG_PRINTF("[emusbk_hub] %ls pair %d: no master's clock - muted\n",
                               g_agg_owner[i], g_agg_pair[i]);
            }
            g_agg_muted[i] = 1;
            if (InterlockedCompareExchange(&d->placed, 0, 0)) {
                InterlockedExchange(&d->placed, 0);
                HubAggSyncGuardRearm(i);
            }
        } else if (g_agg_muted[i] && g_agg_clock_ticks[i] >= HUB_SYNC_SETTLE_TICKS) {
            g_agg_muted[i] = 0;
            EMU_DBG_PRINTF("[emusbk_hub] %ls pair %d: the master's clock held - joins\n",
                           g_agg_owner[i], g_agg_pair[i]);
        }
    }
}

void HubAggDestroyAll(void) {
    for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) HubAggDestroySlot(i);
}

// Is this aggregate pair being published right now, and at what rate?
// Returns 0 when nothing has it open, which is the ordinary state — an
// aggregate exists in the registry all the time and streams only while
// a host has it.
static int HubAggPairRate(const wchar_t* ring) {
    // A HOST MUST STILL BE THERE, and `streaming` cannot answer that.
    //
    // stop() clears it on a clean exit; a host that is KILLED never runs
    // stop(), and the section outlives it because this process keeps it
    // mapped. The hub then believed an aggregate was streaming for ever:
    // it held every member's capture and playback open, so the next real
    // session found one interface already claimed and its input sat dead
    // at age 0 for the whole run. That is the entire dead-pair symptom
    // the six-rate sweep chased, and it survived a panel restart because
    // the panel is what re-created the claim.
    //
    // The open EVENT is the liveness token this project already built
    // for exactly this - the OS closes it when the process dies, however
    // it dies. Probed by opening and closing it, never by holding it:
    // holding it would make it report ourselves.
    {
        char evt_name[80];
        EmuVirtualOpenEventNameA(ring, evt_name, sizeof(evt_name));
        if (!EmuEventExists(evt_name)) return 0;   // nobody has this endpoint open
    }

    char map_name[80];
    EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));
    EmuShm h;
    if (!EmuShmOpen(&h, map_name, 0)) return 0;
    int rate = 0;
    EmuVirtualSharedState* v = (EmuVirtualSharedState*)
        EmuShmMap(&h, sizeof(EmuVirtualSharedState), 0);
    if (v) {
        if (v->streaming) rate = EmuReadRate(v->sample_rate);
    }
    EmuShmClose(&h);
    return rate;
}


// Is this device a member of an aggregate a host is STREAMING, and at
// what rate? Returns 0 when it is not, which is every ordinary device.
//
// This is how an aggregate member's capture gets opened at all: a member
// is removed from the routing matrix by construction, so HubCaptureWanted
// - which reads routing - can never want it. Asking the ENDPOINT instead
// of the registry also gets the gating right for free: the capture runs
// while a host holds the aggregate and stops when it lets go, so a
// configured-but-unused aggregate never claims anyone's hardware.
int HubAggregateMemberRate(const wchar_t* hw_key) {
    if (!hw_key || !hw_key[0]) return 0;
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        if (ReadVirtualSlotKind(i) != EMU_SLOT_AGGREGATE) continue;
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;
        wchar_t keys[EMU_AGG_MAX_PAIRS][32];
        const int n = EmuAggregateReadMembers(name, keys, EMU_AGG_MAX_PAIRS);
        for (int p = 0; p < n; p++) {
            if (_wcsicmp(keys[p], hw_key) != 0) continue;
            wchar_t ring[80];
            EmuAggregateRingNameW(name, p, ring, _countof(ring));
            const int rate = HubAggPairRate(ring);
            if (HubValidRate(rate)) return rate;
        }
    }
    return 0;
}


// Moved to the aggregate config readers (windows/shared/emusbk_aggregate_cfg.cpp,
// declared in emusbk_aggregate_cfg.h), so the hub's `Mixer Out -> aggregate`
// and a virtual's direct route resolve through ONE piece of code.
//
// They ask the same question and must never answer it differently: the
// gate is "is a host holding this endpoint", and the day one copy learns
// something the other has not is the day two owners claim one device.
int HubAggResolveDest(const wchar_t* agg_name,
                             wchar_t* out_hw, size_t cch) {
    // The SINK resolver: a destination lands on the pair the matrix
    // cell chose (a capture, on the pair its row chose) - never on the
    // clock master as such.
    return EmuAggregateResolveSink(agg_name, out_hw, cch);
}


// =====================================================================
// ALIGNED CAPTURE — the input half's drift correction.
//
// Chain: device -> HubCapture (hw_ ring) -> THIS -> aligned ring ->
// the aggregate endpoint.
//
// WHY IT EXISTS, measured rather than assumed. Each member's capture
// ring is filled by that device's own crystal while the endpoint
// consumes at its own timer (the SOFTWARE clock - the case this stage is
// for; hardware-synced, every pair is copied, not converted, see
// HubAggCap.pinned), and nothing in between corrected the
// difference: on three devices the members' input ages walked 141
// frames (2.9 ms) apart in three minutes and one starved. Three
// free-running crystals cannot be held by one cursor rate - so each
// pair gets a variable-ratio converter, trimmed in ppm, exactly as a
// mixer member does. The mixer is where conversion belongs, and this is
// the same node wearing a different hat.
//
// THE OBSERVABLE COMES FROM THE CONSUMER. A destination servo can read
// its own converter queue, but here the queue is drained by another
// PROCESS, so the depth that matters is how far the endpoint's cursor
// trails our ring - which the endpoint publishes as `in_age`. We hold
// that at the cushion it snapped to.
// =====================================================================


HubAggCap*       g_agg_caps[HUB_MAX_AGG_DESTS];
static EmuLock          g_agg_cap_cs;
static int              g_agg_cap_cs_ok;
static EmuThread        g_agg_cap_thread;
static EmuEvent         g_agg_cap_stop;
// A worker that did not stop within its join: leaked, and no other is ever
// started beside it - two workers would pump the same pairs.
static int              g_agg_cap_stuck;

static void HubAggCapLock(void)   { if (g_agg_cap_cs_ok) EmuLockEnter(&g_agg_cap_cs); }
static void HubAggCapUnlock(void) { if (g_agg_cap_cs_ok) EmuLockLeave(&g_agg_cap_cs); }

// Move whatever this pair's capture has produced through the converter
// and into the aligned ring. Runs on the aligned-capture worker.
static void HubAggCapPump(HubAggCap* c) {
    if (!c || !c->in_view || !c->out_view || !c->rs) return;

    // THE BOX'S STAMP, carried forward (2026-10-22). The aligned ring used
    // to be stamped when this pump committed - every 2 ms, at no particular
    // phase to each box's 1 ms USB completions - so two members at the same
    // aligned age could hold audio up to a transfer apart, and the
    // endpoint's placement (which reads the stamp) put them there:
    // measured, -47 frames between two synced 0404s, all of it input age.
    // Stamped with the capture's own commit instant, a frame's stamp says
    // when the box delivered it, whatever this pump's phase.
    LONGLONG      hq   = 0;
    unsigned long hper = 0;
    const unsigned long w = EmuRingReadHead(c->in_view, &hq, &hper);
    static LONGLONG qpf_cached = 0;
    if (!qpf_cached) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        qpf_cached = f.QuadPart;
    }
    if (!c->snapped) {
        // Start at the live edge: a capture ring that has been running
        // while nobody read it is full of history, and pushing that
        // through the converter would spend minutes of servo authority
        // draining audio nobody wants.
        c->rpos    = w;
        c->snapped = 1;
        return;
    }

    unsigned long avail = w - c->rpos;               // unsigned: wrap-safe
    if (avail > EMU_VRING_FRAMES / 2) {
        // Lapped or stalled. Losing the data is already done; what must
        // not happen is pushing a ring's worth through the converter.
        c->rpos = w;
        c->resnaps++;
        return;
    }

    while (avail > 0) {
        int take = (int)(avail > HUB_AGGCAP_CHUNK ? HUB_AGGCAP_CHUNK : avail);
        LONG in[HUB_AGGCAP_CHUNK * 2];
        EmuRingTakeI32(c->in_view, &c->rpos, in, take, take);
        avail -= (unsigned long)take;

        // This chunk ends `avail` frames before the head the box stamped,
        // so it belongs that much earlier (0 = no stamp: commit now).
        LONGLONG stamp = 0;
        if (hq && qpf_cached > 0 && c->rate > 0) {
            stamp = hq - (LONGLONG)((double)avail * (double)qpf_cached /
                                    (double)c->rate);
        }

        if (c->pinned) {
            // STRAIGHT THROUGH. Same samples, same order, no filter -
            // a pinned member's input is bit-transparent, as its output
            // is.
            EmuRingWriteI32At(c->out_view, in, (unsigned long)take, stamp);
            continue;
        }

        ResamplerPushInt32Stereo(c->rs, in, take);

        // Pop everything the converter has, straight into the ring.
        for (;;) {
            const int q = ResamplerQueuedFrames(c->rs);
            if (q <= 0) break;
            const int want = q > HUB_AGGCAP_CHUNK ? HUB_AGGCAP_CHUNK : q;
            double popd[HUB_AGGCAP_CHUNK * 2];
            const int got = ResamplerPopStereo(c->rs, popd, want);
            if (got <= 0) break;
            for (int k = 0; k < got * 2; k++) in[k] = HubSatI32(popd[k]);
            // The input chunk's instant: the converter's own delay is a
            // constant, which the servo's target absorbs.
            EmuRingWriteI32At(c->out_view, in, (unsigned long)got, stamp);
        }
    }
}

static EMU_THREAD_PROC(HubAggCapWorker) {
    (void)arg;
    // 1 ms - one USB transfer: the box commits its capture once per
    // transfer, so this is the finest interval that does anything. It was
    // 2 ms, and every millisecond the pump sits on is input age a
    // hardware-synced aggregate must carry to match its master's own
    // latency (2026-10-22). The work per pass is a copy per member.
    HANDLE mmcss = EmusbkAudioThreadJoin();
    EmuTimerResolutionBegin();
    // Through the precise timer, not a plain timed wait: while a process's
    // windows are covered Windows 11 stops honouring the 1 ms tick
    // requested above, which turned its poll (2 ms then) into one wake per
    // 15.9 ms tick - lumps too far apart for a cushion under that (the hub
    // pacer was measured doing exactly this, 2026-09-15; see
    // EmuEventWaitPrecise). This thread runs in emusbk_hubd.exe now, which
    // the shell starts and which has no window - the fix for that same
    // throttle - but a WINDOWLESS CHILD was measured throttled too, so the
    // precise wait stays whoever hosts it. The resolution request stays as
    // well, for the fallback path.
    EmuPreciseTimer pt;
    EmuPreciseTimerOpen(&pt);
    while (!EmuEventWaitPrecise(&g_agg_cap_stop, &pt, 1)) {
        HubAggCapLock();
        for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
            if (g_agg_caps[i]) HubAggCapPump(g_agg_caps[i]);
        }
        HubAggCapUnlock();
    }
    EmuPreciseTimerClose(&pt);
    EmuTimerResolutionEnd();
    EmusbkAudioThreadLeave(mmcss);
    return 0;
}

static void HubAggCapDestroy(int slot) {
    HubAggCapLock();
    HubAggCap* c = g_agg_caps[slot];
    g_agg_caps[slot] = NULL;
    HubAggCapUnlock();
    if (!c) return;

    // CLEAR THE PUBLISHED FIGURES. They describe a destination that no
    // longer exists, and a member switched off was still showing its
    // last depth and trim - the same stale-number trap the idle sinks
    // were fixed for. Better to print nothing than the numbers from
    // before the device left.
    {
        wchar_t ring[100];
        EmuAggregateRingNameW(c->owner, c->pair, ring, _countof(ring));
        char map_name[80];
        EmuAggPairStatsMapNameA(ring, map_name, sizeof(map_name));
        EmuShm h;
        if (EmuShmOpen(&h, map_name, 1)) {
            EmuAggPairStats* s = (EmuAggPairStats*)
                EmuShmMap(&h, sizeof(EmuAggPairStats), 1);
            if (s) {
                InterlockedExchange(&s->out_live,   0);
                InterlockedExchange(&s->out_avail,  0);
                InterlockedExchange(&s->out_queue,  0);
                InterlockedExchange(&s->out_ppm,    0);
                InterlockedExchange(&s->out_target, 0);
            }
            EmuShmClose(&h);
        }
    }
    if (c->out_view) {
        EmuRingReleaseOwner(c->out_view);
    }
    EmuShmClose(&c->out_map);           // unmaps the views too
    EmuShmClose(&c->in_map);
    if (c->rs) ResamplerClose(c->rs);
    free(c);
}

static int HubAggCapCreate(int slot, const wchar_t* owner, int pair,
                           const wchar_t* hw_key, int rate) {
    HubAggCap* c = (HubAggCap*)calloc(1, sizeof(HubAggCap));
    if (!c) return 0;
    wcsncpy_s(c->owner, _countof(c->owner), owner, _TRUNCATE);
    wcsncpy_s(c->hw_key, _countof(c->hw_key), hw_key, _TRUNCATE);
    c->pair = pair;
    c->rate = rate;

    // SOURCE first: with no capture ring there is nothing to align, and
    // building the rest would publish an aligned ring carrying silence
    // that the endpoint would happily record.
    char map_name[80];
    EmuVirtualStateMapNameA(hw_key, map_name, sizeof(map_name));
    if (!EmuShmOpen(&c->in_map, map_name, 0)) { free(c); return 0; }
    c->in_view = (EmuVirtualSharedState*)
        EmuShmMap(&c->in_map, sizeof(EmuVirtualSharedState), 0);
    if (!c->in_view) { EmuShmClose(&c->in_map); free(c); return 0; }

    wchar_t ring[100];
    EmuAggregateInRingNameW(owner, pair, ring, _countof(ring));
    EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));
    if (!EmuShmCreate(&c->out_map, map_name, sizeof(EmuVirtualSharedState), NULL)) {
        EmuShmClose(&c->in_map);
        free(c);
        return 0;
    }
    c->out_view = (EmuVirtualSharedState*)
        EmuShmMap(&c->out_map, sizeof(EmuVirtualSharedState), 1);
    if (!c->out_view) {
        EmuShmClose(&c->out_map);
        EmuShmClose(&c->in_map);
        free(c);
        return 0;
    }
    // Producer granularity, which is what the endpoint sizes its own
    // cushion from: we deliver whatever the capture produced, in USB
    // completion units of about a millisecond.
    EmuRingPublishOwner(c->out_view, rate, rate > 0 ? rate / 1000 : 48);

    // Near-unity variable ratio. It must be the VAR backend: a fixed
    // one cannot be retuned at all, which is a loop that silently never
    // tracks.
    c->rs = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, (double)rate, (double)rate);
    if (!c->rs) {
        EmuRingReleaseOwner(c->out_view);
        EmuShmClose(&c->out_map);
        EmuShmClose(&c->in_map);
        free(c);
        return 0;
    }

    c->pinned = g_agg_pinned[slot];
    HubAggCapLock();
    g_agg_caps[slot] = c;
    HubAggCapUnlock();
    EMU_DBG_PRINTF("[emusbk_hub] aligned capture: %ls pair %d <- %ls @ %d Hz\n",
                   owner, pair, hw_key, rate);
    return 1;
}

// Stop the aligned-capture worker. Bounded, and the RESULT matters: the
// thread touches every cap and its converter, so one that does not exit is
// leaked (and marked, g_agg_cap_stuck), never terminated.
static void HubAggCapWorkerStop(void) {
    if (!EmuThreadValid(&g_agg_cap_thread)) return;
    EmuEventSet(&g_agg_cap_stop);
    if (EmuThreadJoin(&g_agg_cap_thread, 5000)) {
        EmuThreadClose(&g_agg_cap_thread);
    } else {
        EMU_DBG("[emusbk_hub] aligned-capture worker did not exit; leaking\n");
        memset(&g_agg_cap_thread, 0, sizeof(g_agg_cap_thread));   // leaked, forgotten
        g_agg_cap_stuck = 1;
    }
}

void HubAggCapDestroyAll(void) {
    for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) HubAggCapDestroy(i);
    HubAggCapWorkerStop();
    // Not under a leaked worker, which still waits on it.
    if (!g_agg_cap_stuck) EmuEventClose(&g_agg_cap_stop);
}

// =====================================================================
// OUTPUT ALIGNMENT — measured once, then left alone.
//
// Members of one aggregate sit at different output depths (`avail +
// queue`, the whole distance a frame waits), and a host is told ONE
// latency for all of them, so the shallow ones must be padded to the
// deepest or their tracks play early by the difference.
//
// THE FIRST VERSION RAN AWAY, and the shape of that failure is the
// reason this one looks like it does. It recomputed `deepest` every
// tick from the current depths — so raising a shallow member's target
// raised its depth, which raised `deepest`, which raised everyone
// else's target. Measured on three devices: the spread went 250 -> 808
// frames in 45 s with all three trims railed at +500 ppm.
//
// So the target here is not a function of what it controls. Each
// member's bias is computed ONCE, from depths sampled after the servos
// have settled, and then never touched while the member set holds. The
// servos walk to the new targets over a few seconds and stay there.
// Nothing feeds back, so nothing can chase itself.
// =====================================================================


// The depth the alignment pass measures: ring backlog plus what the
// converter is holding, both SMOOTHED. Returns -1 while either average
// is unseeded, which means this destination has not filled yet and
// calibrating against it would freeze its start transient into a bias.
static int HubDestDepth(const HubDest* d) {
    // `store_ema` is ring + converter as one sum, taken at every fill
    // after the pulls; it replaced `avail_ema` plus a smoothed converter
    // depth when avail_ema became the servo's phase-aware measure
    // (2026-09-10) and measures the same quantity, with less noise.
    if (d->store_ema <= 0.0) return -1;
    return (int)(d->store_ema + 0.5);
}

void HubAggCalibrate(void) {
    // EXPERIMENT (EMU_AGG_NO_ALIGN): padding a member's cushion moves
    // its CONTENT position by exactly the bias, so equalising depth and
    // preserving alignment may be in conflict. Two of six tracked runs
    // started ~120 frames out with coherent placement, which is the
    // signature this switch tests.
    static int disabled = -1;
    if (disabled < 0) {
        char b[8];
        disabled = EmuGetEnv("EMU_AGG_NO_ALIGN", b, sizeof(b)) ? 1 : 0;
    }
    if (disabled) return;

    const ULONGLONG now = EmuTickMs();

    for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
        if (!g_agg_dests[i] || !g_agg_owner[i][0] || g_agg_align_done[i]) {
            continue;
        }

        // Every member of THIS aggregate must be present and settled.
        // Calibrating against a member that arrived ten seconds ago
        // freezes its fill transient into a permanent bias.
        int n_seen = 0, ready = 1;
        for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
            if (!g_agg_dests[j]) continue;
            if (_wcsicmp(g_agg_owner[j], g_agg_owner[i]) != 0) continue;
            n_seen++;
            if (now - g_agg_align_since[j] < HUB_AGG_SETTLE_MS) ready = 0;
        }
        if (!ready) continue;

        // One member is aligned with itself, and biasing it would add
        // latency for nothing.
        if (n_seen < 2) {
            g_agg_dests[i]->align_bias = 0;
            g_agg_align_done[i] = 1;
            continue;
        }

        // THE REFERENCE IS THE DEEPEST MEMBER.
        //
        // It was the clock master, when a master could sit beside
        // servoed members: a master has no servo, so a bias on it was a
        // target nothing could act on, and everyone else was moved to it.
        // Since "hardware sync or nothing" (owner, 2026-10-20) a master
        // exists only while EVERY member is pinned, and pinned members are
        // never padded (below) - so that branch picked a reference nothing
        // used, and was removed (2026-10-29). Only the software clock pads.
        int reference = 0, ref_settled = 1;
        for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
            if (!g_agg_dests[j]) continue;
            if (_wcsicmp(g_agg_owner[j], g_agg_owner[i]) != 0) continue;
            // SMOOTHED, not instantaneous (store_ema, see HubDestDepth):
            // ring_avail is quantised to the period and queue_frames
            // sawtooths across one, so the sum of the two raw values is
            // the noisiest quantity in the hub, and this pass reads it
            // once.
            const int depth = HubDestDepth(g_agg_dests[j]);
            if (depth < 0) { ref_settled = 0; break; }  // not filled yet
            if (depth > reference) reference = depth;
        }
        if (!ref_settled) continue;   // wait for a later tick
        for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
            if (!g_agg_dests[j]) continue;
            if (_wcsicmp(g_agg_owner[j], g_agg_owner[i]) != 0) continue;
            HubDest* d = g_agg_dests[j];
            // NEVER PADDED: no servo, so a bias is a target nothing can
            // act on. While synced that is every member.
            if (g_agg_pinned[j]) {
                d->align_bias       = 0;
                g_agg_align_done[j] = 1;
                continue;
            }
            const int mine = HubDestDepth(d);
            if (mine < 0) continue;            // not filled yet
            int bias = reference - mine;
            if (bias < 0)    bias = 0;
            if (bias > 4096) bias = 4096;   // a bad reading cannot inflate
            d->align_bias       = bias;     // latency without bound
            g_agg_align_done[j] = 1;
            EMU_DBG_PRINTF("[emusbk_hub] align %ls pair %d (%ls): "
                           "depth=%d ref=%d (deepest) bias=%+d\n",
                           g_agg_owner[j], g_agg_pair[j], d->hw_key,
                           mine, reference, bias);
        }
    }
}

// The trim, on the supervisor tick. Reads the age the ENDPOINT
// published — the only observable that spans the process boundary — and
// holds it at the cushion the endpoint snapped to.
void HubAggCapServo(HubAggCap* c) {
    if (!c || !c->rs) return;
    if (c->pinned) {
        // Nothing to hold: the copy path has no ratio, and the age is
        // held by the endpoint's cadence following the master, whose
        // crystal this member shares. Reported as unity so the trace does
        // not show a stale trim.
        c->ppm     = 0;
        c->integ   = 0.0;
        c->settled = 1;
        return;
    }

    wchar_t ring[100];
    EmuAggregateRingNameW(c->owner, c->pair, ring, _countof(ring));
    char map_name[80];
    EmuAggPairStatsMapNameA(ring, map_name, sizeof(map_name));
    EmuShm h;
    if (!EmuShmOpen(&h, map_name, 0)) return;   // no host: nothing to hold
    LONG age = 0, live = 0;
    const EmuAggPairStats* s = (const EmuAggPairStats*)
        EmuShmMap(&h, sizeof(EmuAggPairStats), 0);
    if (s) {
        age  = EmuReadCounter(s->in_age);   // the endpoint's block, its claim
        live = EmuReadFlag(s->in_live);
    }
    EmuShmClose(&h);
    if (!live) { c->settled = 0; c->live_since = 0; return; }
    // STILL WHILE THE ENDPOINT TRIMS. Every placement of the endpoint's
    // input cursors is followed, on the software clock, by an averaged trim
    // of each pair onto the target (AggregateEndpointDriver::FillInputs,
    // 300 ms + 1 s). Integrating the age meanwhile stored up the very offset
    // the trim then removed, and the loop spent seconds unwinding it - the
    // members 2 -> 26 frames apart over 3 s after a trim that had put them
    // together (traced 2026-10-22). So nothing is integrated or smoothed
    // until just after the trim; the ratio stays as it is, which keeps a
    // rejoining pair's crystal correction.
    {
        const ULONGLONG now = EmuTickMs();
        if (!c->live_since) c->live_since = now;
        if (now - c->live_since <
            (ULONGLONG)(HUB_AGG_PLACE_SKIP_MS + HUB_AGG_PLACE_AVG_MS + 500)) {
            c->age_ema = 0.0;
            return;
        }
    }

    // TARGET = the input age the endpoint snapped to (EmuAggInputAge:
    // EMU_AGG_CUSHION_BUFFERS of its buffer, at least EMU_AGG_SOFT_IN_MIN_MS).
    // Read from the endpoint's own published buffer and rate rather than
    // assumed: it is the host that chose them, and a target derived from
    // the wrong buffer is a permanent offset no integrator can remove.
    int target = c->target;
    {
        wchar_t oring[100];
        EmuAggregateRingNameW(c->owner, c->pair, oring, _countof(oring));
        char nm[80];
        EmuVirtualStateMapNameA(oring, nm, sizeof(nm));
        EmuShm hb;
        if (EmuShmOpen(&hb, nm, 0)) {
            const EmuVirtualSharedState* v = (const EmuVirtualSharedState*)
                EmuShmMap(&hb, sizeof(LONG) * 4, 0);
            if (v) {
                const int bf = EmuReadBufferFrames(v->buffer_frames);
                const int rt = EmuReadRate(v->sample_rate);
                if (bf > 0) {
                    // The contract's rule, the one the endpoint snaps to -
                    // its time floor included (EmuAggInputAge). This servo
                    // runs on the software clock only.
                    target = (int)EmuAggInputAge(0, rt > 0 ? rt : 48000,
                                                 (unsigned long)bf);
                }
            }
            EmuShmClose(&hb);
        }
    }
    if (target <= 0) target = 512;
    c->target = target;
    c->age    = (int)age;

    // ~2 s time constant at the 0.5 s supervisor tick: slow against the
    // period-sized steps in the raw figure, fast against a crystal
    // offset, which is a constant.
    EmusbkEmaStep(&c->age_ema, (double)age, 0.25);

    const double ratio = EmusbkServoRatio(1.0, c->age_ema, (double)target,
                                          HUB_SERVO_DT_S, (double)c->rate,
                                          &c->integ, &c->saturated);
    if (ResamplerSetRatio(c->rs, ratio) == 0) {
        c->ppm = EmusbkServoPpm(ratio);
        c->settled = 1;
    }
}

// THE ENDPOINT'S HARDWARE CLOCK (EmuAggClock): counted by the member that is
// the PINNED clock master, and by nothing else - on the software clock the
// endpoint keeps its own timer, because no single crystal is the time. Once
// a supervisor pass, for every member. The endpoint creates the block when it
// starts, so one that is not there yet is tried again next pass; once
// opened it stays with the destination to its destroy (HubDestDestroyIn).
//
// `live` and `rate` are written every pass while counting, not only when it
// starts: an endpoint that starts a new session re-creates the block's
// contents with `live` clear, and would otherwise pace on its timer for
// good while this member kept counting.
void HubAggClockService(int slot) {
    HubDest* d = g_agg_dests[slot];
    if (!d || !g_agg_owner[slot][0]) return;
    const int want = g_agg_is_ref[slot] && g_agg_pinned[slot];
    if (want && !d->clk) {
        char map[80], evt[80];
        EmuAggClockNamesA(g_agg_owner[slot], map, sizeof(map), evt, sizeof(evt));
        if (EmuShmOpen(&d->clk_map, map, 1)) {
            EmuAggClock* k = (EmuAggClock*)EmuShmMap(&d->clk_map, sizeof(EmuAggClock), 1);
            if (k && InterlockedCompareExchange(&k->struct_size, 0, 0) >=
                         (LONG)sizeof(EmuAggClock) &&
                EmuEventCreateNamed(&d->clk_evt, 0, evt)) {
                d->clk = k;
            } else {
                EmuEventClose(&d->clk_evt);
                EmuShmClose(&d->clk_map);
            }
        }
    }
    if (!d->clk) return;
    if (want) {
        InterlockedExchange(&d->clk->rate, (LONG)d->rate);
        if (!InterlockedExchange(&d->clk_on, 1)) {
            EMU_DBG_PRINTF("[emusbk_hub] %ls pair %d: counting the master's clock "
                           "for the endpoint\n", g_agg_owner[slot], g_agg_pair[slot]);
        }
        InterlockedExchange(&d->clk->live, 1);
    } else if (InterlockedExchange(&d->clk_on, 0)) {
        InterlockedExchange(&d->clk->live, 0);
        EMU_DBG_PRINTF("[emusbk_hub] %ls pair %d: no longer the endpoint's clock\n",
                       g_agg_owner[slot], g_agg_pair[slot]);
    }
}

// Publish one aggregate destination's depth into its pair's stats block.
//
// The hub is the only thing that knows these: the endpoint publishes
// into a ring and never learns what happened to it. The panel's
// aggregate rows and alignment line are computed from them, and the
// endpoint's pacer steers on the master's (PaceScale, on its timer).
// getLatencies does NOT read them any more - it reports the contract's
// rule (EmuAggLatencyFrames, since 2026-10-22).
void HubAggPublishStats(int slot) {
    HubDest* d = g_agg_dests[slot];
    if (!d || !g_agg_owner[slot][0]) return;
    wchar_t ring[80];
    EmuAggregateRingNameW(g_agg_owner[slot], g_agg_pair[slot],
                          ring, _countof(ring));
    char map_name[80];
    EmuAggPairStatsMapNameA(ring, map_name, sizeof(map_name));
    // OPEN, never create: the endpoint creates these when it starts, so
    // a block we cannot open means no host is holding this aggregate -
    // and publishing depths for one nobody is playing would leave a
    // section behind with numbers in it that describe nothing.
    EmuShm h;
    if (!EmuShmOpen(&h, map_name, 1)) return;
    EmuAggPairStats* s = (EmuAggPairStats*)
        EmuShmMap(&h, sizeof(EmuAggPairStats), 1);
    if (s) {
        InterlockedExchange(&s->out_avail,     (LONG)d->ring_avail);
        InterlockedExchange(&s->out_queue,     (LONG)d->queue_frames);
        InterlockedExchange(&s->out_underruns, (LONG)d->underruns);
        InterlockedExchange(&s->out_ppm,       (LONG)d->drift_ppm);
        InterlockedExchange(&s->out_live,      1);
        InterlockedExchange(&s->out_target,    (LONG)d->ring_cushion);
        InterlockedExchange(&s->out_master,    (LONG)g_agg_is_ref[slot]);
        InterlockedExchange(&s->out_realign,   g_agg_realign_gen[slot]);
        InterlockedExchange(&s->out_muted,     (LONG)(g_agg_pinned[slot] && g_agg_muted[slot]));
    }
    EmuShmClose(&h);
}

// Place every member of an aggregate's output cursors TOGETHER.
//
// One thread, one pass, one read of each ring's write position. The
// members are all fed by a single publish call in the endpoint, so their
// counters advance in lockstep; reading them in one tight loop is what
// makes "the same w" mean "the same instant". A member that placed
// itself from its own callback could only ever be right by luck.
//
// THE OBVIOUS ALTERNATIVE DOES NOT WORK, and it is worth saying why: a
// late member cannot copy a sibling's cursor, because rpos advances a
// whole period per callback, so any cross-thread read of it inherits
// exactly the one-period error this exists to remove. The read has to be
// of the RING counter, not of another cursor, and it has to happen off
// the audio threads.
//
// THE SECOND START (owner, 2026-11-20). The first session after a rate change
// left its members 6-59 frames off the master for the whole session - the
// boxes' own re-lock, invisible here (both the outputs' depths and the
// inputs' ages read the same for every member, in 8 starts of 8), and gone
// at the next start at the same rate (measured: -13 -> 0 -> +2, -21 -> +1 ->
// +1). So a hardware-synced session that starts at ANOTHER RATE than this
// aggregate's last placed one - or whose first placement had to wait for its
// members to lock, which is how a rate change shows when there is no record
// yet (a service just started) - closes every member's output and capture
// once, when they have all locked, and lets the next pass open them again:
// the second start, before any audio. Costs the start about a second. The
// wait alone was not enough: measured, five rate-change starts in six found
// the slaves already locked by the time the members were warm. Once per
// HUB_AGG_RELOCK_CYCLE_GAP_MS per aggregate; the record is by name because
// the cycle frees the slots.
struct HubAggRelock {
    wchar_t            name[80];
    int                waited;      // this placement waited for the clock
    int                last_rate;   // the last placed session's rate; 0 = none yet
    unsigned long long cycled_ms;   // the last cycle; 0 = never
    unsigned long long nolock_said_ms;  // "not every member locked" last said; 0 = never
};
static HubAggRelock g_agg_relock[HUB_MAX_AGG_DESTS];

static HubAggRelock* HubAggRelockFor(const wchar_t* owner) {
    HubAggRelock* free_rec = NULL;
    for (int r = 0; r < HUB_MAX_AGG_DESTS; r++) {
        if (g_agg_relock[r].name[0] && _wcsicmp(g_agg_relock[r].name, owner) == 0) {
            return &g_agg_relock[r];
        }
        if (!g_agg_relock[r].name[0] && !free_rec) free_rec = &g_agg_relock[r];
    }
    if (!free_rec) free_rec = &g_agg_relock[0];   // full: reuse (only ever a few)
    memset(free_rec, 0, sizeof(*free_rec));
    wcsncpy_s(free_rec->name, _countof(free_rec->name), owner, _TRUNCATE);
    return free_rec;
}

// THE SECOND START FOR A MEMBER THAT REJOINS (2026-11-20). A box back in a
// running session (switched on again, its input back) re-locks as at a rate
// change, and came back off the master by the same in-box offset (measured
// on a chain: -29 frames, for the session). So, about to be placed on the
// late-member path under hardware sync, its output and capture are closed
// once and the next pass opens them again; the rebuilt member skips the
// clock's settle (it settled before the cycle). Once per
// HUB_AGG_RELOCK_CYCLE_GAP_MS per box; by key, because the cycle frees its
// slot.
struct HubAggRejoin {
    wchar_t            key[32];
    unsigned long long cycled_ms;   // 0 = never
};
static HubAggRejoin g_agg_rejoin[HUB_MAX_AGG_DESTS];

static HubAggRejoin* HubAggRejoinFor(const wchar_t* key) {
    HubAggRejoin* free_rec = NULL;
    for (int r = 0; r < HUB_MAX_AGG_DESTS; r++) {
        if (g_agg_rejoin[r].key[0] && _wcsicmp(g_agg_rejoin[r].key, key) == 0) {
            return &g_agg_rejoin[r];
        }
        if (!g_agg_rejoin[r].key[0] && !free_rec) free_rec = &g_agg_rejoin[r];
    }
    if (!free_rec) {                                // full: the oldest goes
        free_rec = &g_agg_rejoin[0];
        for (int r = 1; r < HUB_MAX_AGG_DESTS; r++) {
            if (g_agg_rejoin[r].cycled_ms < free_rec->cycled_ms) free_rec = &g_agg_rejoin[r];
        }
    }
    memset(free_rec, 0, sizeof(*free_rec));
    wcsncpy_s(free_rec->key, _countof(free_rec->key), key, _TRUNCATE);
    return free_rec;
}

// Cycled for a rejoin within `ms`: its rebuilt member is not settled again.
static int HubAggRejoinCycledWithin(const wchar_t* key, unsigned long long ms) {
    for (int r = 0; r < HUB_MAX_AGG_DESTS; r++) {
        if (g_agg_rejoin[r].key[0] && _wcsicmp(g_agg_rejoin[r].key, key) == 0) {
            return g_agg_rejoin[r].cycled_ms && EmuTickMs() - g_agg_rejoin[r].cycled_ms < ms;
        }
    }
    return 0;
}

// All or nothing: if one member's ring is not mapped yet, nobody is
// placed. A partial placement is the failure this replaces.
static void HubAggPlaceCursors(void) {
    for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
        HubDest* d0 = g_agg_dests[i];
        if (!d0 || !g_agg_owner[i][0] || d0->placed) continue;

        int n = 0, ready = 1, n_placed = 0;
        int idx[HUB_MAX_AGG_DESTS];
        for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
            HubDest* d = g_agg_dests[j];
            if (!d) continue;
            if (_wcsicmp(g_agg_owner[j], g_agg_owner[i]) != 0) continue;
            if (!d->in_view) { ready = 0; break; }   // ring not up yet
            // PAST ITS ENGINE'S START (HUB_AGG_PLACE_WARM_MS). Placed in the
            // tick that created it, a member's first audio met an engine
            // filling all its URBs at once, and reached the DAC anywhere
            // within that pipeline (8 URBs, 8 ms then) of the time it was placed for -
            // measured, starts up to 380 frames apart at 48 kHz.
            if (!d->placed &&
                EmuTickMs() - d->started_ms < (ULONGLONG)HUB_AGG_PLACE_WARM_MS) {
                ready = 0;
                break;
            }
            if (d->placed) n_placed++;
            idx[n++] = j;
        }
        if (!ready || n == 0) continue;

        // WAIT FOR THE WHOLE SET. Destinations appear over successive
        // ticks, and placing each partial group as it arrives re-places
        // members that are already streaming - measured, pair 0 was
        // placed three times in 2 ms, discarding a cushion each time.
        // Placement is meaningful only when every member it has to agree
        // with is there.
        //
        // A member that arrives LATE (a power-cycled box rejoining) is
        // placed on its own against the others' current position, which
        // is the best available: re-placing the survivors to suit it
        // would put a hole in audio that is already playing.
        //
        // THE CONNECTED SET (2026-11-19): a member switched off is not waited
        // for. Hardware mode carries on without it (it is muted), so a
        // placement with nothing placed - the master back after an outage, a
        // re-alignment - can come while it is off, and waiting for all the
        // configured members would hold every one of them silent until it
        // came back.
        {
            wchar_t keys[EMU_AGG_MAX_PAIRS][32];
            const int n_keys = EmuAggregateReadMembers(g_agg_owner[i], keys,
                                                       EMU_AGG_MAX_PAIRS);
            int want_n = 0;
            for (int p = 0; p < n_keys; p++) {
                if (HubFindDeviceByHwKey(keys[p]) >= 0) want_n++;
            }
            if (n_placed == 0 && want_n > 0 && n < want_n) continue;
        }

        // A NEW SESSION WAITS FOR THE CLOCK AT ITS RATE (2026-10-31). In
        // hardware mode at this rate (EmuAggregateClockMaster) the members
        // are placed once every one of them has the master's clock AT the
        // rate (EmusbkAggMemberHasClock): placed while the slaves were still
        // re-locking after a rate change, a session's alignment was set on
        // clocks about to move (measured: 1-1.5 ms late for the whole
        // session). The members are held silent meanwhile, as they are until
        // any placement. Bounded by HUB_AGG_SYNC_WAIT_MS from their creation;
        // then whoever has the clock starts and the rest are held (`hold`,
        // below) until they lock - NEVER the software clock (owner,
        // 2026-11-19). With the master gone nobody has it: silent. A late
        // member (n_placed > 0) joins the live set as it is.
        if (n_placed == 0) {
            const int rate = d0->rate;
            wchar_t m[64];
            const int synced = EmuAggregateClockMaster(g_agg_owner[i], rate,
                                                       m, _countof(m));
            if (synced) {
                HubAggRelock* rl = HubAggRelockFor(g_agg_owner[i]);
                int all = 1;
                for (int k = 0; k < n && all; k++) all = HubAggSlotHasClock(idx[k]);
                if (!all &&
                    EmuTickMs() - d0->started_ms < (ULONGLONG)HUB_AGG_SYNC_WAIT_MS) {
                    rl->waited = 1;                   // a re-lock (THE SECOND START)
                    continue;                         // still re-locking: wait
                }
                // Once every 10 s, not every pass: with the master switched
                // off this held for the whole outage and filled the log (50
                // lines in 15 s, measured on the Mac).
                if (!all && (!rl->nolock_said_ms || EmuTickMs() - rl->nolock_said_ms >= 10000ull)) {
                    rl->nolock_said_ms = EmuTickMs();
                    EMU_DBG_PRINTF("[emusbk_hub] %ls: not every member locked at %d Hz "
                                   "after %d ms - the rest muted until they are\n",
                                   g_agg_owner[i], rate, HUB_AGG_SYNC_WAIT_MS);
                }
                const unsigned long long now = EmuTickMs();
                const int rate_moved = rl->last_rate > 0 && rl->last_rate != rate;
                if (all && (rl->waited || rate_moved) &&
                    (!rl->cycled_ms || now - rl->cycled_ms >= HUB_AGG_RELOCK_CYCLE_GAP_MS)) {
                    // THE SECOND START: every member closed now, opened again
                    // by the next pass at the same rate, its boxes locked.
                    EMU_DBG_PRINTF("[emusbk_hub] %ls: members re-locked at %d Hz (%s) - "
                                   "their streams restart once before the session plays\n",
                                   g_agg_owner[i], rate,
                                   rate_moved ? "a new rate" : "waited for the clock");
                    rl->waited    = 0;
                    rl->last_rate = rate;
                    rl->cycled_ms = now;
                    wchar_t keys[HUB_MAX_AGG_DESTS][32];
                    int n_keys = 0;
                    for (int k = 0; k < n; k++) {
                        wcsncpy_s(keys[n_keys++], _countof(keys[0]),
                                  g_agg_dests[idx[k]]->hw_key, _TRUNCATE);
                    }
                    for (int k = 0; k < n; k++) HubAggDestroySlot(idx[k]);
                    for (int k = 0; k < n_keys; k++) HubCaptureRestartByKey(keys[k]);
                    return;                           // the slots are gone: this pass ends
                }
                rl->waited    = 0;
                rl->last_rate = rate;
            }
            for (int k = 0; k < n; k++) {
                const int j = idx[k];
                g_agg_pinned[j] = synced;
                g_agg_is_ref[j] = synced && _wcsicmp(m, g_agg_dests[j]->hw_key) == 0;
                g_agg_dests[j]->integ     = 0.0;
                g_agg_dests[j]->drift_ppm = 0;
                if (g_agg_caps[j]) {
                    // The input half switches with it (as in the sweep).
                    g_agg_caps[j]->pinned = synced;
                    g_agg_caps[j]->integ  = 0.0;
                }
            }
        } else {
            // A LATE MEMBER JOINS THE LIVE SET AS IT IS (2026-11-19): the
            // clock the placed members run on now, not the verdict at its
            // creation, which may be a whole outage old. The sweep judges
            // only placed members, so nothing else would refresh it.
            int live_pinned = 0, live_ref = 0;
            wchar_t m[64] = L"";
            for (int k = 0; k < n; k++) {
                if (g_agg_dests[idx[k]]->placed) { live_pinned = g_agg_pinned[idx[k]]; break; }
            }
            if (live_pinned) {
                live_ref = EmuAggregateClockMaster(g_agg_owner[i], d0->rate, m, _countof(m));
            }
            for (int k = 0; k < n; k++) {
                const int j = idx[k];
                if (g_agg_dests[j]->placed) continue;
                g_agg_pinned[j] = live_pinned;
                g_agg_is_ref[j] = live_pinned && live_ref &&
                                  _wcsicmp(m, g_agg_dests[j]->hw_key) == 0;
                g_agg_dests[j]->integ     = 0.0;
                g_agg_dests[j]->drift_ppm = 0;
                if (g_agg_caps[j]) {
                    g_agg_caps[j]->pinned = live_pinned;
                    g_agg_caps[j]->integ  = 0.0;
                }
            }
        }

        // A MEMBER WITHOUT THE MASTER'S CLOCK IS NOT PLAYED while the set
        // is pinned (owner, 2026-11-19): pinned - no converter - it would
        // slip against the others. Held silent, as every member is until
        // placed: muted by the sweep (HubAggMuteSweep, which also wants the
        // clock to have SETTLED), or without the clock this instant. Placed
        // on its own once it is neither: the late-member path.
        int hold[HUB_MAX_AGG_DESTS] = {};
        for (int k = 0; k < n; k++) {
            const int j = idx[k];
            if (g_agg_dests[j]->placed || !g_agg_pinned[j]) continue;
            hold[k] = g_agg_muted[j] || !HubAggSlotHasClock(j);
        }

        // THE TIGHT LOOP. Nothing between the reads but the reads - each
        // head with its commit stamp, then ONE clock reading for them all.
        unsigned long w[HUB_MAX_AGG_DESTS];
        LONGLONG      wq[HUB_MAX_AGG_DESTS];
        unsigned long wper[HUB_MAX_AGG_DESTS];
        for (int k = 0; k < n; k++) {
            w[k] = EmuRingReadHead(g_agg_dests[idx[k]]->in_view, &wq[k], &wper[k]);
        }
        LARGE_INTEGER now_q, qpf;
        QueryPerformanceCounter(&now_q);
        QueryPerformanceFrequency(&qpf);
        for (int k = 0; k < n; k++) {
            HubDest* d = g_agg_dests[idx[k]];
            if (d->placed) continue;      // never re-place a live member
            if (hold[k]) continue;        // not counted yet: held silent
            // THE SECOND START FOR A MEMBER THAT REJOINS (above).
            if (n_placed > 0 && g_agg_pinned[idx[k]]) {
                HubAggRejoin* rj = HubAggRejoinFor(d->hw_key);
                const unsigned long long nowr = EmuTickMs();
                if (!rj->cycled_ms || nowr - rj->cycled_ms >= HUB_AGG_RELOCK_CYCLE_GAP_MS) {
                    rj->cycled_ms = nowr;
                    wchar_t key[32];
                    wcsncpy_s(key, _countof(key), d->hw_key, _TRUNCATE);
                    EMU_DBG_PRINTF("[emusbk_hub] %ls pair %d (%ls) rejoins - its streams "
                                   "restart once before it plays\n",
                                   g_agg_owner[idx[k]], g_agg_pair[idx[k]], key);
                    HubAggDestroySlot(idx[k]);
                    HubCaptureRestartByKey(key);
                    return;                       // a slot is gone: this pass ends
                }
            }
            // NO CONVERTER for a pinned member (hardware sync): latched
            // here, while it plays silence, so the switch is never
            // mid-stream. Before `placed`, like the cursor - and before the
            // cursor itself, whose lead depends on it.
            InterlockedExchange(&d->bypass, (LONG)g_agg_pinned[idx[k]]);
            // IN TIME (HubDestTimedRpos). Set here as well as at the fill:
            // this is the cursor a fill that somehow skipped the
            // placement would read from, and it is within a USB transfer
            // of the one the fill computes.
            unsigned long lead = 0, e = 0;
            d->rpos    = HubDestTimedRpos(d, w[k], wq[k], wper[k],
                                          now_q.QuadPart, qpf.QuadPart,
                                          &lead, &e);
            d->lead       = wper[k] ? lead : 0;
            d->drift_corr = 0;
            d->snapped    = 1;
            InterlockedIncrement(&d->place_gen);   // the guard's new baseline
            // ...and exactly at the fill that starts the new audio, the
            // instant consumption begins (HubDest.place_at_fill).
            InterlockedExchange(&d->place_at_fill, 1);
            // NOT STARVED: the cursor is where the time says it should be,
            // possibly short of a cushion in frames. A starve left over from
            // before a re-placement (HubAggRealign) would wait for a full
            // cushion - for the host's next commit - and undo exactly the
            // phase just added. The audio thread does not touch it while
            // the member is held (HubDestHeld), so it is ours until `placed`.
            d->starved = 0;
            d->lead_hold = 0;   // nor the lead hold's own wait (HubDestFillDirect)
            // Every member starts the new audio on its next packet, not
            // when its own staged period runs out (HubDest.restage).
            // Before `placed`: the callback takes it only once placed.
            InterlockedExchange(&d->restage, 1);
            // LAST, and with a fence: the audio thread reads `placed`
            // before it touches rpos, so publishing it after the cursor
            // is what makes the handover safe without a lock.
            InterlockedExchange(&d->placed, 1);
            EMU_DBG_PRINTF("[emusbk_hub] place PASS %ls pair %d: w=%lu "
                           "lead=%lu phase=%lu rpos=%lu\n",
                           g_agg_owner[idx[k]], g_agg_pair[idx[k]],
                           w[k], lead, e, d->rpos);
        }
    }
}

void HubManageAggregates(void) {
    if (!g_agg_cap_cs_ok) {
        EmuLockInit(&g_agg_cap_cs);
        g_agg_cap_cs_ok = 1;
    }
    // ---- what SHOULD be running -------------------------------------
    struct {
        wchar_t owner[80];
        wchar_t ring[80];
        wchar_t hw_key[32];
        int     pair;
        int     rate;
        int     dev_idx;
    } want[HUB_MAX_AGG_DESTS] = {};          // only [0, n_want) is read (C6001)
    int n_want = 0;

    for (int i = 0; i < kEmuVirtualSlotCount && n_want < HUB_MAX_AGG_DESTS; i++) {
        if (ReadVirtualSlotKind(i) != EMU_SLOT_AGGREGATE) continue;
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;

        wchar_t keys[EMU_AGG_MAX_PAIRS][32];
        const int n_mem = EmuAggregateReadMembers(name, keys,
                                                  EMU_AGG_MAX_PAIRS);
        for (int p = 0; p < n_mem && n_want < HUB_MAX_AGG_DESTS; p++) {
            wchar_t ring[80];
            EmuAggregateRingNameW(name, p, ring, _countof(ring));
            const int rate = HubAggPairRate(ring);
            if (!HubValidRate(rate)) continue;      // not streaming
            const int di = HubFindDeviceByHwKey(keys[p]);
            if (di < 0) continue;                   // member not connected
            wcsncpy_s(want[n_want].owner, 80, name, _TRUNCATE);
            wcsncpy_s(want[n_want].ring,  80, ring, _TRUNCATE);
            wcsncpy_s(want[n_want].hw_key, 32, keys[p], _TRUNCATE);
            want[n_want].pair    = p;
            want[n_want].rate    = rate;
            want[n_want].dev_idx = di;
            n_want++;
        }
    }

    // ---- retire what is no longer wanted -----------------------------
    //
    // Retire FIRST. A member that moved from one aggregate to another,
    // or a rate that changed, needs its device free before the
    // replacement can open it — the kernel claim is per interface and
    // the second open would simply be refused.
    for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
        HubDest* d = g_agg_dests[i];
        if (!d) continue;
        int keep = 0;
        for (int k = 0; k < n_want; k++) {
            // The engine settings too: the aggregate's page moving the
            // poll or the URB depth rebuilds its members, as a box's own
            // Apply restarts its stream.
            if (g_agg_pair[i] == want[k].pair &&
                _wcsicmp(g_agg_owner[i], want[k].owner) == 0 &&
                _wcsicmp(d->hw_key, want[k].hw_key) == 0 &&
                d->rate == want[k].rate && !d->died &&
                d->play_1ms == HubPlaybackPrefer1ms(d->hw_key, d->rate) &&
                d->urbs == HubEngineUrbs(d->hw_key)) {
                keep = 1;
                break;
            }
        }
        if (!keep) HubAggDestroySlot(i);
    }

    // ---- start what is missing ---------------------------------------
    for (int k = 0; k < n_want; k++) {
        int have = 0, free_slot = -1;
        for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
            if (!g_agg_dests[i]) { if (free_slot < 0) free_slot = i; continue; }
            if (g_agg_pair[i] == want[k].pair &&
                _wcsicmp(g_agg_owner[i], want[k].owner) == 0) {
                have = 1;
                break;
            }
        }
        if (have) {
            // The destination is up but its aligned capture may not be
            // — the capture engine is opened by a different manager on
            // the same tick, so it commonly loses the race once.
            for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
                if (!g_agg_dests[i] || g_agg_caps[i]) continue;
                if (g_agg_pair[i] != want[k].pair ||
                    _wcsicmp(g_agg_owner[i], want[k].owner) != 0) continue;
                HubAggCapCreate(i, want[k].owner, want[k].pair,
                                want[k].hw_key, want[k].rate);
            }
            continue;
        }
        if (free_slot < 0) continue;
        if (HubDestCreateIn(g_agg_dests, free_slot, want[k].hw_key,
                            want[k].dev_idx, want[k].rate, want[k].ring, NULL, 0)) {
            g_agg_dests[free_slot]->ext_place = 1;   // placed in one pass
            wcsncpy_s(g_agg_owner[free_slot], 80, want[k].owner, _TRUNCATE);
            g_agg_pair[free_slot]      = want[k].pair;
            g_agg_align_done[free_slot]  = 0;
            g_agg_align_since[free_slot] = EmuTickMs();
            // THE CLOCK AS IT IS NOW, before the member is placed: a
            // session that starts hardware-synced gets the playback
            // bypass from its very first placement (latched there), and
            // the sweep then finds nothing to change.
            {
                wchar_t m[64];
                const int syn = EmuAggregateClockMaster(want[k].owner, want[k].rate,
                                                        m, _countof(m));
                g_agg_pinned[free_slot] = syn;
                g_agg_is_ref[free_slot] = syn && _wcsicmp(m, want[k].hw_key) == 0;
                // A BOX COMING BACK while its siblings play (a power-cycled
                // member): muted until its clock has settled
                // (HubAggMuteSweep), exactly like one that lost it mid-session.
                g_agg_muted[free_slot] = 0;
                g_agg_clock_ticks[free_slot] = 0;
                g_agg_guard_muted[free_slot] = 0;
                if (syn) {
                    for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
                        if (j == free_slot || !g_agg_dests[j] ||
                            _wcsicmp(g_agg_owner[j], want[k].owner) != 0) continue;
                        if (InterlockedCompareExchange(&g_agg_dests[j]->placed, 0, 0)) {
                            g_agg_muted[free_slot] = 1;
                            break;
                        }
                    }
                    // Rebuilt by a rejoin's second start: its clock settled
                    // before the cycle, and is not waited for twice.
                    if (HubAggRejoinCycledWithin(want[k].hw_key, 5000)) {
                        g_agg_muted[free_slot] = 0;
                    }
                }
            }
            g_agg_sync_seen[free_slot] = 0;
            g_agg_sync_hold[free_slot] = 0;
            // The INPUT half of the same pair. Failure is not fatal to
            // the output: the usual cause is the capture engine not yet
            // open, and the next tick retries.
            HubAggCapCreate(free_slot, want[k].owner, want[k].pair,
                            want[k].hw_key, want[k].rate);
            EMU_DBG_PRINTF("[emusbk_hub] aggregate dest: %ls pair %d -> "
                           "%ls @ %d Hz\n", want[k].owner, want[k].pair,
                           want[k].hw_key, want[k].rate);
        }
        // Place cursors the moment every member's ring is up - the
        // members are silent until this runs, so it wants to be as
        // close to their creation as possible rather than a tick later.
        HubAggPlaceCursors();

        // The worker runs only while something needs pumping: started
        // here, stopped below once no pair is left.
        if (!g_agg_cap_stuck && !EmuThreadValid(&g_agg_cap_thread)) {
            if (!EmuEventValid(&g_agg_cap_stop)) {
                EmuEventCreate(&g_agg_cap_stop, 1);
            }
            if (EmuEventValid(&g_agg_cap_stop)) {
                EmuEventReset(&g_agg_cap_stop);
                EmuThreadStart(&g_agg_cap_thread, HubAggCapWorker, NULL);
            }
        }
        // A failed create is left for the next tick: the usual cause is
        // the device still being released by whatever held it, and a
        // retry 500 ms later costs nothing. No backoff state, unlike the
        // pump — an aggregate is opened by a person pressing play, not
        // by a routing key that may sit wrong for hours.
    }

    // EVERY TICK as well, not only beside a creation: HubAggRealign marks
    // live members unplaced when hardware sync returns, and they are
    // placed here on the next tick. Called only from the create branch
    // above, a re-aligned aggregate stayed unplaced - silent - for good
    // (measured, 2026-10-20). Cheap: a placed member is skipped at once.
    HubAggPlaceCursors();

    // NOTHING LEFT TO PUMP: the worker stops. It wakes every millisecond
    // with Pro Audio priority, and it used to run from the first aggregate
    // session to the end of the service for nothing (2026-10-29). Started
    // again by the next session's first pair, above.
    {
        int any = 0;
        HubAggCapLock();
        for (int i = 0; i < HUB_MAX_AGG_DESTS && !any; i++) any = (g_agg_caps[i] != NULL);
        HubAggCapUnlock();
        if (!any) HubAggCapWorkerStop();
    }
}

// =====================================================================
// HARDWARE SYNC'S DRIFT GUARD (owner, 2026-10-20).
//
// "Synced" is read off registers (EmusbkAggSyncRead): every other member
// on External and locked. Lock says only that the box's input carries the
// box's own rate - not WHOSE clock that is. A member fed by some other
// device at the same rate looks exactly as synced, and pinned at unity it
// would walk away from the master at that device's offset until a ring
// ran dry. So the claim is checked against the one thing that cannot lie:
// a pinned member's input age (or, with no inputs open, its output depth)
// must stay where it settled. It moves only if its crystal is not the
// master's.
//
// TRIPPED: THAT MEMBER IS MUTED (owner, 2026-11-19: hardware mode never
// falls back to the software clock) and the user is told which box and why.
// RE-ARMED when that member's clock drops (a cable moved - a new chance,
// HubAggMuteSweep) or the session ends. It used to create an aggregate-wide
// marker that sent every member to the software clock.
// =====================================================================

void HubClockNotice(const wchar_t* agg_name, const wchar_t* text) {
    // The one record writer (engine/emusbk_notice.h).
    EmuNoticePost(EMU_HOST_NOTICE_CLOCK, agg_name, L"emusbk", text);
}

#if defined(_WIN32) || defined(__APPLE__)
#define HUB_SYNC_GUARD_ARM_MS  10000u   // pinned this long before the base is taken
#define HUB_SYNC_GUARD_MS      4        // walk tolerated, in ms of audio

static double    g_agg_guard_ema [HUB_MAX_AGG_DESTS];
// The base, taken once armed. Set to -1.0 where it is dropped, but "taken"
// is g_agg_guard_has_base: the reading is a difference, so may be negative.
static double    g_agg_guard_base[HUB_MAX_AGG_DESTS];
static int       g_agg_guard_has_base[HUB_MAX_AGG_DESTS];
static ULONGLONG g_agg_guard_t0  [HUB_MAX_AGG_DESTS];   // pinned since; 0 = not pinned
// The member's placement generation the baseline belongs to (HubDest.
// place_gen): a new session, a new host buffer or a re-placement moves the
// ages ON PURPOSE, and a baseline compared across it reads as drift -
// measured, a 384-frame session after a 1024 one inside one hub tick
// tripped the guard and dropped hardware sync for nothing.
static LONG      g_agg_guard_gen [HUB_MAX_AGG_DESTS];

static void HubAggSyncTrip(int slot, double walk_frames) {
    if (g_agg_guard_muted[slot]) return;                  // already tripped
    g_agg_guard_muted[slot] = 1;                          // the sweep mutes it
    const int pair = g_agg_pair[slot];
    const int rate = g_agg_dests[slot] ? g_agg_dests[slot]->rate : 0;
    EMU_DBG_PRINTF("[emusbk_hub] %ls: pair %d walked %.0f frames from the master - "
                   "not its clock; muted\n", g_agg_owner[slot], pair, walk_frames);
    wchar_t text[300];
    // A tray balloon holds 256 characters, name included.
    _snwprintf_s(text, _countof(text), _TRUNCATE,
                 L"The box on %d/%d drifted %.1f ms from the master: its S/PDIF IN is not "
                 L"the master's clock. It is muted until its cable is changed.",
                 pair * 2 + 1, pair * 2 + 2,
                 rate > 0 ? walk_frames * 1000.0 / (double)rate : 0.0);
    HubClockNotice(g_agg_owner[slot], text);
}

// One member's guard reading: its input age, which is unquantised and is the
// alignment itself (`*is_in` 1); else its output depth plus what the lead hold
// took back (HubDest.drift_corr), or holding the lead would hide the very walk
// the guard looks for. -1 when nothing is measured yet.
static double HubAggGuardReading(int slot, int* is_in) {
    HubDest* d = g_agg_dests[slot];
    *is_in = 0;
    if (!d) return -1.0;
    {
        wchar_t ring[100];
        EmuAggregateRingNameW(g_agg_owner[slot], g_agg_pair[slot], ring, _countof(ring));
        char map_name[80];
        EmuAggPairStatsMapNameA(ring, map_name, sizeof(map_name));
        EmuShm h;
        double obs = -1.0;
        if (EmuShmOpen(&h, map_name, 0)) {
            const EmuAggPairStats* s = (const EmuAggPairStats*)
                EmuShmMap(&h, sizeof(EmuAggPairStats), 0);
            if (s && EmuReadFlag(s->in_live)) obs = (double)EmuReadCounter(s->in_age);
            EmuShmClose(&h);
        }
        if (obs >= 0.0) {
            *is_in = 1;
            return obs;
        }
    }
    const int depth = HubDestDepth(d);
    return depth >= 0 ? (double)depth + (double)d->drift_corr : -1.0;
}

static LONG g_agg_guard_rgen[HUB_MAX_AGG_DESTS];   // the master's place_gen, as g_agg_guard_gen

void HubAggSyncGuard(void) {
    const ULONGLONG now = EmuTickMs();

    for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
        HubDest* d = g_agg_dests[i];
        // A muted member is not playing: nothing of it to watch, and its
        // placement when it joins takes a new baseline (place_gen).
        if (!d || !g_agg_owner[i][0] || !g_agg_pinned[i] || g_agg_is_ref[i] ||
            g_agg_muted[i] || g_agg_guard_muted[i]) {
            g_agg_guard_t0[i]       = 0;
            g_agg_guard_base[i]     = -1.0;
            g_agg_guard_has_base[i] = 0;
            continue;
        }
        // AGAINST THE MASTER (2026-11-19). The walk that means "not the
        // master's clock" is this member moving away from the master; the
        // member's own reading also moves with everything that moves every
        // box at once - measured, a system latency spike emptied 5 ms of
        // every box's input together (240 frames), and this guard, reading
        // the member alone, said "drifted 4.0 ms from the master" and muted
        // a healthy box for the session. So the reading is the member's
        // minus the master's, of the same kind, taken in the same sweep; no
        // master reading of that kind, no verdict this sweep.
        int r = -1;
        for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
            if (j != i && g_agg_dests[j] && g_agg_is_ref[j] &&
                _wcsicmp(g_agg_owner[j], g_agg_owner[i]) == 0) {
                r = j;
                break;
            }
        }
        if (r < 0) continue;                           // the master gone: the sweep mutes
        int in_i = 0, in_r = 0;
        const double own = HubAggGuardReading(i, &in_i);
        const double ref = HubAggGuardReading(r, &in_r);
        if (own < 0.0 || ref < 0.0 || in_i != in_r) continue;   // nothing comparable yet
        const double obs = own - ref;

        {
            // Either side placed again moves the difference on purpose.
            const LONG gen  = InterlockedCompareExchange(&d->place_gen, 0, 0);
            const LONG rgen = InterlockedCompareExchange(&g_agg_dests[r]->place_gen, 0, 0);
            if (gen != g_agg_guard_gen[i] || rgen != g_agg_guard_rgen[i]) {
                g_agg_guard_gen[i]  = gen;
                g_agg_guard_rgen[i] = rgen;
                g_agg_guard_t0[i]   = 0;               // a new baseline
            }
        }
        if (!g_agg_guard_t0[i]) {
            g_agg_guard_t0[i]       = now;
            g_agg_guard_base[i]     = -1.0;
            g_agg_guard_has_base[i] = 0;
            g_agg_guard_ema[i]      = obs;
            continue;
        }
        // ~5 s time constant at the 0.5 s tick: a lump of USB arrival is
        // noise, a crystal offset is a ramp.
        g_agg_guard_ema[i] += 0.1 * (obs - g_agg_guard_ema[i]);
        if (now - g_agg_guard_t0[i] < HUB_SYNC_GUARD_ARM_MS) continue;
        if (!g_agg_guard_has_base[i]) {
            g_agg_guard_base[i]     = g_agg_guard_ema[i];
            g_agg_guard_has_base[i] = 1;
            continue;
        }
        const double walk  = g_agg_guard_ema[i] - g_agg_guard_base[i];
        const double limit = (double)d->rate * HUB_SYNC_GUARD_MS / 1000.0;
        if (walk > limit || walk < -limit) {
            HubAggSyncTrip(i, walk < 0 ? -walk : walk);
        }
    }
}
// A re-alignment is a deliberate step in every member's ages: the guard's
// base must be taken again after it, not compared across it.
static void HubAggSyncGuardRearm(int slot) {
    g_agg_guard_t0[slot]       = 0;
    g_agg_guard_base[slot]     = -1.0;
    g_agg_guard_has_base[slot] = 0;
}
#else
void HubAggSyncGuard(void) {}
static void HubAggSyncGuardRearm(int slot) { (void)slot; }
#endif

// =====================================================================
// RE-ALIGN WHEN HARDWARE SYNC RETURNS (owner, 2026-10-20).
//
// Measured: a 0.7 s interruption of sync mid-session (a member switched
// to Internal and back) left the two boxes 21 ms apart - for good, because
// once synced nothing is servoed and nothing pulls them back. So the
// moment an aggregate is synced again, every stage is placed afresh, as
// at the start of a session:
//
//   * OUTPUTS - every member marked unplaced (it plays silence and leaves
//     its cursor alone); HubAggPlaceCursors places them all from one read
//     on the NEXT tick, so no audio thread is mid-read when its cursor
//     moves;
//   * the INPUT copy stage - each pair re-snaps to its box's capture live
//     edge, dropping whatever offset a converter interlude left behind;
//   * the ENDPOINT - out_realign is bumped, and it snaps every input
//     cursor together on its next period.
//
// The cost is one short gap at the moment sync comes back, instead of a
// permanent offset between the recorded tracks.
// =====================================================================
void HubAggRealign(const wchar_t* owner) {
    if (!owner || !owner[0]) return;
    EMU_DBG_PRINTF("[emusbk_hub] %ls: hardware sync returned - re-aligning\n", owner);
    for (int j = 0; j < HUB_MAX_AGG_DESTS; j++) {
        HubDest* d = g_agg_dests[j];
        if (!d || _wcsicmp(g_agg_owner[j], owner) != 0) continue;
        InterlockedExchange(&d->placed, 0);
        g_agg_realign_gen[j]++;
        HubAggSyncGuardRearm(j);
        HubAggCapLock();
        if (g_agg_caps[j]) g_agg_caps[j]->snapped = 0;
        HubAggCapUnlock();
    }
}
