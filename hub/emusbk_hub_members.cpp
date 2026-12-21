// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_members.cpp — the pump's members: strips, cushions, the MixerOut ring, device claims, membership.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include "emusbk_hub_internal.h"

// =====================================================================
// Mixer→hardware pump.
//
// Pull model: whoever drives the cadence (the iso packet callback, or
// the pacer thread when no device is routed) drains a staging period,
// and pulls the next one from the bus — the sum of the member rings —
// when it runs dry.
// =====================================================================


// The contract's rule (EmuHubPeriodForRate): an aggregate's latency is
// built from it, in the driver and the panel as well as here.
int HubPeriodForRate(int rate_hz) {
    return (int)EmuHubPeriodForRate(rate_hz);
}

// The shared strip block must have a slot for every member the hub can
// carry, or members past the end silently lose their fader and meter.
static_assert(EMUSBK_STRIPS_MAX >= HUB_MAX_MEMBERS,
              "strip block is smaller than the hub's member capacity");


// Is this resnap just the pump priming? Within a second of a rebuild,
// a carried member's backlog is audio for the previous configuration
// and discarding it is the intended behaviour, not a fault worth
// counting. Measured 2026-08-24: the two resnaps a reroute produces
// land 55 and 240 ms after their 'bus started'.
int HubPumpPriming(const HubPump* p) {
    return p && (EmuTickMs() - p->started_ms) < 1000u;
}


HubPump*     g_pump;             // supervisor-thread-owned
unsigned int g_pump_backoff;     // ticks to skip after a failure
// Consecutive failed opens. The FIRST retry is immediate; only a second
// failure in a row earns the 4-tick wait.
//
// A flat 2 s was the right answer for "the device is busy or gone" and
// the wrong one for "we released it ourselves a millisecond ago" - which
// is the common case when a route moves between members of one
// aggregate, and it made a reorder take seconds to be heard. Retrying
// once at tick speed costs one extra open attempt against a genuinely
// busy device and removes 2 s from every self-inflicted transition.
unsigned int g_pump_fails;
int          g_pump_fail_state;  // EMUSBK_HUB_PUMP_* shown while backing off
unsigned int g_pump_idle_linger;


// ---------------------------------------------------------------------
// Channel strips (emusbk_strips.h): live control + metering block.
// Created once per hub run; survives pump rebuilds so a fader set while
// the device was released still applies when it comes back.
// ---------------------------------------------------------------------
static EmuShm            g_strip_map;
EmusbkStripBlock* g_strips;

static const wchar_t* const kStripsKeyFmt =
    EMUSBK_REG_MIXER_W L"\\Strips\\%ls";

// Registry value name for one mix's copy of a master setting.
//
// Mix0 keeps the UNSUFFIXED name the single master always used, so an
// existing installation's fader, balance and mute come back where the
// user left them instead of resetting to unity because the value grew a
// suffix. Mix1-3 take "<name>1".."<name>3" - the SUFFIX IS THE LABEL, so
// a value name says which mix it belongs to.
//
// That numbering changed with the renumbering: the suffix used to be
// mix+1, so what is now Mix1 was stored as "<name>2". Those keys are
// simply not read any more - the affected settings are the per-mix
// master gain, balance and mute, which fall back to their defaults.
static void HubMixValueName(wchar_t* out, size_t cch,
                            const wchar_t* base, int mix) {
    if (mix <= 0) {
        wcsncpy_s(out, cch, base, _TRUNCATE);
    } else {
        swprintf(out, cch, L"%ls%d", base, mix);
    }
}


void HubStripsOpen(void) {
    if (g_strips) return;
    if (!EmuShmCreateW(&g_strip_map, EMUSBK_STRIPS_MAP_NAME,
                       sizeof(EmusbkStripBlock), NULL)) return;
    EmusbkStripBlock* blk = (EmusbkStripBlock*)
        EmuShmMap(&g_strip_map, sizeof(EmusbkStripBlock), 1);
    if (!blk) {
        EmuShmClose(&g_strip_map);
        return;
    }
    // Zero through a LOCAL pointer, then publish. Readers key off
    // g_strips being non-NULL, so it must not become visible while the
    // block still holds whatever a previous mapping left behind.
    memset(blk, 0, sizeof(*blk));

    // Peaks are centi-dBFS now, so a zeroed block reads as 0 dBFS —
    // every meter pinned at full scale until the first tick cleared it.
    // Silence is a large negative number, not zero.
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        blk->master[m].peak_l = EMUSBK_PEAK_SILENT;
        blk->master[m].peak_r = EMUSBK_PEAK_SILENT;
    }
    for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
        blk->strip[i].peak_l = EMUSBK_PEAK_SILENT;
        blk->strip[i].peak_r = EMUSBK_PEAK_SILENT;
    }

    // Seed each mix's master from persistence. Zero (unity) is the right
    // default when a value is absent, which the memset already gives —
    // this only restores what the user actually set.
    //
    // Mix 1 keeps the ORIGINAL value names ("MasterGainCentiDb"), the
    // rest are suffixed ("MasterGainCentiDb2"). An existing installation
    // therefore comes back with its master exactly where it was left,
    // rather than silently at unity because the key grew a suffix.
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        wchar_t nm[64];
        DWORD v = 0;

        HubMixValueName(nm, _countof(nm), L"MasterGainCentiDb", m);
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, nm, &v)) {
            LONG cdb = (LONG)v;
            if (cdb < EMUSBK_STRIP_GAIN_MIN) cdb = EMUSBK_STRIP_GAIN_MIN;
            if (cdb > EMUSBK_STRIP_GAIN_MAX) cdb = EMUSBK_STRIP_GAIN_MAX;
            blk->master[m].gain_cdb = cdb;
        }
        HubMixValueName(nm, _countof(nm), L"MasterPan", m);
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, nm, &v)) {
            LONG pn = (LONG)v;
            if (pn < EMUSBK_STRIP_PAN_MIN) pn = EMUSBK_STRIP_PAN_MIN;
            if (pn > EMUSBK_STRIP_PAN_MAX) pn = EMUSBK_STRIP_PAN_MAX;
            blk->master[m].pan = pn;
        }
        HubMixValueName(nm, _countof(nm), L"MasterMute", m);
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, nm, &v)) {
            blk->master[m].mute = v ? 1 : 0;
        }
        HubMixValueName(nm, _countof(nm), L"MasterMono", m);
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, nm, &v)) {
            blk->master[m].mono = v ? 1 : 0;
        }
        HubMixValueName(nm, _countof(nm), L"MasterMonoSrc", m);
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, nm, &v)) {
            blk->master[m].mono_src = (v <= EMUSBK_MONO_RIGHT) ? (LONG)v
                                                               : EMUSBK_MONO_FOLD;
        }
        // Dim is deliberately NOT restored: it is a momentary monitoring
        // action, and coming back to a session quietly attenuated with no
        // memory of why is the kind of thing that gets chased as a fault.
    }

    // Which mix the panel was last showing. Purely a view setting, but
    // coming back to Mix1 every time when you work on Mix3 would be a
    // small irritation repeated forever.
    {
        DWORD v = 0;
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, L"MasterSel", &v) &&
            v < (DWORD)EMUSBK_MIX_COUNT) {
            blk->master_sel = (LONG)v;
        }
    }
    g_strips = blk;
}

void HubStripsClose(void) {
    g_strips = NULL;
    EmuShmClose(&g_strip_map);      // unmaps, then closes
}

// Seed one strip's controls from HKCU (the persistence side). Missing
// values mean the neutral default: unity gain, centred, unmuted.
static void HubStripLoadFromRegistry(EmusbkStrip* s, const wchar_t* name) {
    wchar_t key[240];
    _snwprintf_s(key, _countof(key), _TRUNCATE, kStripsKeyFmt, name);
    LONG gain = EMUSBK_STRIP_GAIN_UNITY, pan = 0, mute = 0, solo = 0;
    LONG mix = 0, mono = 0;
    DWORD v = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"GainCentiDb", &v)) {
        gain = (LONG)v;   // stored as a signed value in a REG_DWORD
        if (gain < EMUSBK_STRIP_GAIN_MIN) gain = EMUSBK_STRIP_GAIN_MIN;
        if (gain > EMUSBK_STRIP_GAIN_MAX) gain = EMUSBK_STRIP_GAIN_MAX;
    }
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"Pan", &v)) {
        pan = (LONG)v;
        if (pan < EMUSBK_STRIP_PAN_MIN) pan = EMUSBK_STRIP_PAN_MIN;
        if (pan > EMUSBK_STRIP_PAN_MAX) pan = EMUSBK_STRIP_PAN_MAX;
    }
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"Mute", &v)) {
        mute = v ? 1 : 0;
    }
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"Solo", &v)) {
        solo = v ? 1 : 0;
    }
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"Mix", &v)) {
        // Clamped, not trusted: a hand-edited or stale value out of
        // range would index off the end of the pump's accumulators.
        // Absent means Mix0, which is what every member had before
        // mixes existed.
        mix = (LONG)v;
        if (mix < 0 || mix > EMUSBK_MIX_ALL) mix = 0;
    }
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"Mono", &v)) {
        mono = v ? 1 : 0;
    }
    LONG mono_src = EMUSBK_MONO_FOLD;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"MonoSrc", &v)) {
        mono_src = (v <= EMUSBK_MONO_RIGHT) ? (LONG)v : EMUSBK_MONO_FOLD;
    }
    InterlockedExchange(&s->gain_cdb, gain);
    InterlockedExchange(&s->pan,      pan);
    InterlockedExchange(&s->mute,     mute);
    InterlockedExchange(&s->solo,     solo);
    InterlockedExchange(&s->mix,      mix);
    InterlockedExchange(&s->mono,     mono);
    InterlockedExchange(&s->mono_src, mono_src);
}

// Last time the bus saw signal, PER MIX (2026-12-09: each box is held by
// the mix it plays). Global (not per-pump) so tearing the pump down and
// rebuilding it in another mode does not reset the silence clock — that
// would ping-pong between released and held.
volatile ULONGLONG g_last_signal_ms[EMUSBK_MIX_COUNT];
// LATCHED once the device has been released for silence, and cleared
// only by real signal arriving in the audio path.
//
// Without it the release undid itself in ONE tick: the measured log
// showed `pump destroyed -> pacer` followed 0-16 ms later by
// `pump destroyed -> engine` on the same destination, ten seconds after
// the last activity, every time. Two complete device stop/starts for
// nothing, and audible - which is what "the sound switches some seconds
// after I moved a member" actually was. The move itself lands in ~30 ms.
//
// The reason it flapped is that tearing the bus down and rebuilding it
// as a pacer PRODUCES audio - the rebuild primes the ring and the first
// period reads as signal - so the very act of releasing satisfied the
// test for re-acquiring. A level test cannot break that loop on its own;
// something has to remember that the release already happened.
//
// Deliberately not "never release while a route is configured": that
// would hold the hardware for any routed sink, and freeing a device that
// a DAW holds open while playing nothing is the whole point of this
// mechanism.
volatile LONG g_silence_released[EMUSBK_MIX_COUNT];   // per mix, as above
// Signalled when the bus goes from silent to audible, so the supervisor
// re-opens the device immediately instead of on its next 500 ms tick.
//
// Also signalled from OUTSIDE, through EmusbkHubNudge, whenever the
// panel has just changed something the supervisor reads: an aggregate's
// membership or clock, a route, a pair. Those are all registry writes
// with no other notification, so without a nudge the audio moved up to
// half a second after the click - long enough to read as a fault rather
// than as a transition.
EmuEvent g_hub_wake;

// Wake the supervisor FROM OUTSIDE THE HUB (a nudge, a clip request) -
// only while it runs (audit 2 H4). EmusbkHubStop closes g_hub_wake after
// the join, and a set landing then signalled a closed handle, which the
// system may already have handed to some other object. Stop clears
// g_hub_running under g_hub_lock long before that close, so holding the
// lock shared here means the handle is either live or not touched. The
// hub's own threads (the bus pull) set it directly: they are joined before
// the close.
void HubWakeFromOutside(void) {
    EmuRwLockEnterShared(&g_hub_lock);
    if (g_hub_running && EmuEventValid(&g_hub_wake)) EmuEventSet(&g_hub_wake);
    EmuRwLockLeaveShared(&g_hub_lock);
}

extern "C" EMUSBK_HUB_API void __cdecl EmusbkHubNudge(void) {
    HubWakeFromOutside();
}

// Member-aware jitter cushion in BUS frames — port of CushionForView:
// two times the larger of the bus period and the producer's burst size
// (its published buffer_frames, rate-converted). Clamped so cushion +
// watermark headroom always fits the ring.
// User overrides for the two cushion depths, in frames. 0 = size it from
// the period as before. Written by the panel's Status page and refreshed
// by the supervisor scan, so they are plain ints read from the audio
// path - a torn read is not possible for an aligned int, and the worst a
// stale one costs is one period at the old target.
volatile LONG g_cushion_in_frames  = 0;
volatile LONG g_cushion_out_frames = 0;

// The producer's burst - its buffer, at the bus rate - or 0 when its block
// does not say.
static unsigned long HubViewBurst(const EmuVirtualSharedState* v,
                                  long v_rate, int bus_rate) {
    // Both from another process's block: a burst outside the driver's
    // own buffer limits, or a rate not in the table, reads as unset and
    // the cushion falls back to the period. Without this a stray value
    // sized the cushion to the ring's clamp and the member ran a third
    // of a ring late.
    const int v_frames = v ? EmuReadBufferFrames(v->buffer_frames) : 0;
    v_rate = EmuReadRate((LONG)v_rate);
    if (v_frames <= 0) return 0;
    double burst = (double)v_frames;
    if (v_rate > 0 && bus_rate > 0 && v_rate != bus_rate) {
        burst = burst * (double)bus_rate / (double)v_rate;
    }
    return (unsigned long)(burst + 0.5);
}

// Twice the burst or the period, whichever is larger, inside the ring:
// the contract's rule (EmuDestCushionFrames) with no user target.
unsigned long HubCushionForView(const EmuVirtualSharedState* v,
                                       long v_rate, int bus_rate,
                                       long period) {
    return EmuDestCushionFrames(HubViewBurst(v, v_rate, bus_rate), period, 0);
}

// MEMBER cushion: half again as deep as a destination's.
//
// Measured over an hour (2026-08-19, two hardware captures into the
// mixer): the input drift servo held the mean backlog within 3 frames of
// a 512 target with no net walk, and still starved 14 times per member.
// The starves were not drift - they were RIPPLE. `avail` swung 240..624
// about that 512, and a member starves when avail < one period; at a
// 256-frame period a dip to 240 is below it. Perfect average, still a
// dropout every ~4 minutes, each one a silent period spliced into the
// mix (the mix log's worst adjacent-sample step was +4 dBFS).
//
// A destination reads the MixerOut ring, which the pump writes smoothly
// once per period. A member reads a CAPTURE ring filled by USB
// completions in ~1 ms bursts, against a pull that is not phase-locked
// to them, so it ripples far harder. Same sizing rule could not serve
// both. Three periods puts the worst observed dip (272 below target) at
// ~496, comfortably clear of one period.
//
// The cost is ~5 ms of added input latency, which buys removing an
// audible tick every four minutes.
unsigned long HubCushionForMember(const EmuVirtualSharedState* v,
                                         long v_rate, int bus_rate,
                                         long period) {
    const LONG set = InterlockedCompareExchange(&g_cushion_in_frames, 0, 0);
    unsigned long c = set > 0 ? (unsigned long)set
                              : HubCushionForView(v, v_rate, bus_rate,
                                                  period) * 3ul / 2ul;
    // Never below one period, whatever the user picked: a target under
    // the starve threshold would starve continuously by construction.
    if (c < (unsigned long)period) c = (unsigned long)period;
    unsigned long maxc = EMU_VRING_FRAMES / 3 - (unsigned long)period;
    if (c > maxc) c = maxc;
    return c;
}

// The destination side of the same setting. Its default is unchanged -
// measured spotless at 2 periods over an hour - so this only diverges
// when the user asks it to.
unsigned long HubCushionForDest(const EmuVirtualSharedState* v,
                                       long v_rate, int bus_rate,
                                       long period) {
    // The contract's rule, which an aggregate's reported latency uses too.
    const LONG set = InterlockedCompareExchange(&g_cushion_out_frames, 0, 0);
    return EmuDestCushionFrames(HubViewBurst(v, v_rate, bus_rate), period, (long)set);
}

// Open + claim the MixerOut ring and publish the bus parameters.
// Fresh mappings are OS-zeroed; an existing one may carry a previous
// hub run's wpos — consumers resnap to the live edge on lap detection,
// so no zeroing pass is needed (mirrors the virtuals' Setup rule).
// The ring names (HubMixerOutRingName) and which mix a sink is routed to
// (HubSinkMixFor) are in emusbk_hub_shared.cpp: a virtual reads them too.
// THE MIXER OUT RINGS OUTLIVE THE BUS. A pump rebuild - any sink ticked or
// unticked - closes the rings and opens them again. On Windows the
// destinations' own handles keep the section, so the new pump writes the
// ring they already read. POSIX shared memory is unlinked by the process
// that created it when it closes: the new pump made a NEW segment under
// the name and every destination kept reading the old one - the boxes of
// an aggregate starving for good the moment a Vaux or a virtual was
// ticked beside it (macOS, 2026-12-01). Created once here, by a handle
// the hub holds until it stops, a pump's create finds the ring existing
// and its close never unlinks it: a Windows section's lifetime.
static EmuShm g_out_keep[EMUSBK_MIX_COUNT];
static int    g_out_kept;

static void HubOutRingsKeep(void) {
    if (g_out_kept) return;
    g_out_kept = 1;
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        wchar_t ring[32];
        char map_name[80];
        HubMixerOutRingName(m, ring, _countof(ring));
        EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));
        (void)EmuShmCreate(&g_out_keep[m], map_name, sizeof(EmuVirtualSharedState), NULL);
    }
}

// At the hub's stop, after the pump and every reader of the rings.
void HubBusOutRingsRelease(void) {
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) EmuShmClose(&g_out_keep[m]);
    g_out_kept = 0;
}

void HubBusOpenOutRing(HubPump* p) {
    LARGE_INTEGER qpc;
    HubOutRingsKeep();
    QueryPerformanceCounter(&qpc);
    p->out_cookie = (LONG)(qpc.u.LowPart ^ EmuProcessId());
    if (p->out_cookie == 0) p->out_cookie = 1;

    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        wchar_t ring[32];
        char map_name[80];
        HubMixerOutRingName(m, ring, _countof(ring));
        EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));
        if (!EmuShmCreate(&p->out_map[m], map_name,
                          sizeof(EmuVirtualSharedState), NULL)) continue;
        p->out_view[m] = (EmuVirtualSharedState*)
            EmuShmMap(&p->out_map[m], sizeof(EmuVirtualSharedState), 1);
        if (!p->out_view[m]) {
            EmuShmClose(&p->out_map[m]);
            continue;
        }
        EmuVirtualSharedState* o = p->out_view[m];
        // The hub singleton already guarantees one producer; the claim
        // fields are set anyway so ringmon and the dead-pid takeover
        // semantics read the same as any virtual's ring.
        InterlockedExchange(&o->owner_cookie, p->out_cookie);
        EmuRingPublishOwner(o, p->rate, (LONG)p->period);
    }
}

void HubBusCloseOutRing(HubPump* p) {
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        if (p->out_view[m]) {
            EmuVirtualSharedState* o = p->out_view[m];
            EmuRingReleaseOwner(o);
            EmuShmUnmap(&p->out_map[m]);
            p->out_view[m] = NULL;
        }
        EmuShmClose(&p->out_map[m]);
    }
}

static unsigned int     g_claim_hash[HUB_CLAIM_SLOTS];
static int              g_claim_refs[HUB_CLAIM_SLOTS];
static EmuLock          g_claim_cs;
static EmuOnce          g_claim_once = EMU_ONCE_INIT;

static void HubClaimInit(void) { EmuLockInit(&g_claim_cs); }
static void HubClaimLock(void) {
    EmuOnceRun(&g_claim_once, HubClaimInit);
    EmuLockEnter(&g_claim_cs);
}
static void HubClaimUnlock(void) { EmuLockLeave(&g_claim_cs); }

void HubDevClaimAdd(unsigned int hash, EmuSharedState* d, int rate) {
    HubClaimLock();
    {
        int free_slot = -1, found = 0;
        for (int i = 0; i < HUB_CLAIM_SLOTS; i++) {
            if (g_claim_refs[i] > 0 && g_claim_hash[i] == hash) { g_claim_refs[i]++; found = 1; break; }
            if (g_claim_refs[i] == 0 && free_slot < 0) free_slot = i;
        }
        if (!found && free_slot >= 0) { g_claim_hash[free_slot] = hash; g_claim_refs[free_slot] = 1; }
        if (!found && free_slot < 0) {
            // Every slot busy: more distinct devices claimed than can be
            // connected, which means a claim leaked. The flags below are
            // still written so the device reads busy, but nothing counts
            // this claim and its release will find no slot - say so,
            // rather than leave a device stuck "in use" with no trace.
            EMU_DBG_PRINTF("[emusbk_hub] CLAIM TABLE FULL (%d slots): device "
                           "%08x claimed uncounted - a claim has leaked\n",
                           HUB_CLAIM_SLOTS, hash);
        }
    }
    HubClaimUnlock();
    InterlockedExchange(&d->device_lost, 0);
    if (rate > 0) InterlockedExchange(&d->sample_rate, rate);
    InterlockedExchange(&d->streaming, 1);
    // A LIVE HOST THAT PLAYS THE BOX STAYS ITS OWNER (2026-12-21): a
    // virtual's direct route, whose box we now record. Taking its pid made
    // the block read idle when the recording ended, the player still
    // playing - and two seconds later the box thread sent the stored rate
    // under it (BoxIdleRate, BOX_REIDLE_MS): a 0204 driven at 176.4 kHz was
    // told 48. hub_claim says that we hold it as well. The pid of a host
    // that died is taken over.
    {
        const LONG me  = (LONG)EmuProcessId();
        const LONG was = InterlockedCompareExchange(&d->owner_pid, me, 0);
        if (was != 0 && was != me && !EmuProcessAlive((unsigned)was)) {
            InterlockedCompareExchange(&d->owner_pid, me, was);
        }
    }
    // Mark the KIND of claim, not just the owner. A hardware ASIO entry
    // that finds the capture interface busy needs to tell "the hub has
    // this device" (nothing to share - fail cleanly) from "another DAW
    // holds the record side" (playback is still worth having).
    InterlockedExchange(&d->hub_claim, 1);
    // buffers_created belongs to the claim too, or a path that sets it
    // separately leaves it behind when the claim goes and the row reads
    // "Open" for a device nobody holds.
    InterlockedExchange(&d->buffers_created, 1);
}

void HubDevClaimRelease(unsigned int hash, EmuSharedState* d) {
    int last = 0, found = 0;
    HubClaimLock();
    for (int i = 0; i < HUB_CLAIM_SLOTS; i++) {
        if (g_claim_refs[i] > 0 && g_claim_hash[i] == hash) {
            if (--g_claim_refs[i] == 0) last = 1;
            found = 1;
            break;
        }
    }
    HubClaimUnlock();
    if (!found) {
        // A release with no claim on record: the add overflowed the
        // table, or was never made. Clear the block as a last holder
        // would, since nothing else ever will (audit H12).
        EMU_DBG_PRINTF("[emusbk_hub] release of device %08x with no claim on "
                       "record - clearing it as the last holder\n", hash);
        last = 1;
    }
    if (!last) return;                 // another path still holds it
    InterlockedExchange(&d->hub_claim, 0);   // ours to clear, always
    // The rest is cleared unless a FOREIGN owner holds the block. A DAW
    // that took the device over after us - a virtual's direct route to
    // its playback side while we hold its record side - owns owner_pid
    // now, and streaming/buffers_created describe ITS stream; clearing
    // them here, as this used to, showed "Open" for a device with audio
    // coming out of it (audit H7). An owner of 0 is NOT foreign: a host
    // that released while we still held the device cleared its pid and
    // left the flags to us (HubDevHostRelease), so they are ours to
    // clear now - measured 2026-09-08, testing only "still ours" left
    // streaming=1 on an unowned, unclaimed block.
    const LONG me   = (LONG)EmuProcessId();
    LONG       was  = InterlockedCompareExchange(&d->owner_pid, 0, me);
    // A foreign owner that DIED while we held the box will never clear it.
    if (was != me && was != 0 && !EmuProcessAlive((unsigned)was) &&
        InterlockedCompareExchange(&d->owner_pid, 0, was) == was) {
        was = 0;
    }
    if (was == me || was == 0) {
        InterlockedExchange(&d->buffers_created, 0);
        // The buffer goes with the buffers. Left behind, an idle block
        // carried the last holder's size, and the ASIO dialog's page for
        // an idle device shows the block's figure over the saved one
        // whenever it is non-zero. sample_rate stays: a host's reset
        // cycle adopts it (EmuAsioDriver's constructor).
        InterlockedExchange(&d->buffer_frames, 0);
        InterlockedExchange(&d->streaming, 0);
    }
}

// A HOST'S claim on a device it opened directly - a virtual's direct
// route, a hardware ASIO entry - is HubDevHostClaim/Release/Buffers/Stop,
// the same write rule as the claim above from the other side of the
// process line; they are in emusbk_hub_shared.cpp.

// Claim a device on behalf of a caller OUTSIDE this DLL - the panel's
// bridge agent, which opens hardware directly for a Bridge -> device
// route. It used to write the flags itself, which is what put two
// independent claim systems on one block; routing it through the same
// refcount is the fix.
//
// The panel CREATES and holds the mapping (it may be the only holder for
// a bridge-only route), so this just opens it by name.
extern "C" EMUSBK_HUB_API
void EmusbkHubDeviceClaim(const wchar_t* instance_id, int rate,
                          int frames, int acquire) {
    if (!instance_id || !instance_id[0]) return;
    const unsigned int hash = EmuFnv1aHashW(instance_id);
    char map_name[80];
    snprintf(map_name, sizeof(map_name),
             EMUSBK_DEVICE_STATE_MAP_FMT_A, hash);
    EmuShm h;
    if (!EmuShmOpen(&h, map_name, 1)) return;
    EmuSharedState* d = (EmuSharedState*)
        EmuShmMap(&h, sizeof(EmuSharedState), 1);
    if (d) {
        if (acquire) {
            if (frames > 0) InterlockedExchange(&d->buffer_frames, frames);
            HubDevClaimAdd(hash, d, rate);
        } else {
            HubDevClaimRelease(hash, d);
        }
    }
    EmuShmClose(&h);
}

void HubDevStateOpen(HubPump* p, const wchar_t* instance_id) {
    char map_name[80];
    snprintf(map_name, sizeof(map_name), EMUSBK_DEVICE_STATE_MAP_FMT_A,
             EmuFnv1aHashW(instance_id));
    if (!EmuShmCreate(&p->dev_map, map_name, sizeof(EmuSharedState), NULL)) return;
    p->dev_view = (EmuSharedState*)
        EmuShmMap(&p->dev_map, sizeof(EmuSharedState), 1);
    if (!p->dev_view) {
        EmuShmClose(&p->dev_map);
        return;
    }
    EmuSharedState* d = p->dev_view;
    InterlockedExchange(&d->buffer_frames,   (LONG)p->period);
    InterlockedExchange(&d->buffers_created, 1);
    p->dev_hash = EmuFnv1aHashW(instance_id);
    HubDevClaimAdd(p->dev_hash, d, p->rate);
}

void HubDevStateClose(HubPump* p) {
    if (p->dev_view) {
        EmuSharedState* d = p->dev_view;
        InterlockedExchange(&d->buffers_created, 0);
        HubDevClaimRelease(p->dev_hash, d);
        EmuShmUnmap(&p->dev_map);
        p->dev_view = NULL;
    }
    EmuShmClose(&p->dev_map);
}

void HubPumpDisconnectMembers(HubPump* p) {
    for (int i = 0; i < p->n_mix; i++) {
        if (p->mix[i].rs)      ResamplerClose(p->mix[i].rs);
        if (p->mix[i].rs_trim) ResamplerClose(p->mix[i].rs_trim);
        EmuShmClose(&p->mix[i].map);        // unmaps the view too
    }
    memset(p->mix, 0, sizeof(p->mix));
    p->n_mix = 0;
}


// Sort [lo,hi) of the member list by LABEL, natural A-Z.
//
// StrCmpLogicalW compares embedded digit runs numerically, so Vasio2
// precedes Vasio10. Insertion sort: at most EMUSBK_STRIPS_MAX entries,
// and it runs on the 2 Hz supervisor tick, not on the audio path.
static void HubSortMemberRange(HubMemberRef* a, int lo, int hi) {
    for (int i = lo + 1; i < hi; i++) {
        HubMemberRef tmp = a[i];
        int j = i - 1;
        while (j >= lo && EmuStrCmpNatural(a[j].label, tmp.label) > 0) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = tmp;
    }
}

int HubEnumMembers(HubMemberRef* out, int max) {
    int n = 0;
    // ORDER: bridges A-Z, then virtuals A-Z, then Vauxes A-Z, then
    // hardware A-Z - the same
    // order the routing matrix lists them in (panel VirtualsEnumerate /
    // DevicesEnumerate). The mixer strips and the matrix columns are two
    // views of one set, and reading them in different orders means
    // matching every label by eye to pair them up.
    //
    // Slot order is deliberately NOT used: a slot index is allocation
    // order, so a bridge created after three virtuals sat between them,
    // and deleting an endpoint re-shuffled everything below it.
    //
    // Reordering is safe. Every consumer matches members BY NAME - the
    // pump's mix[], the trim, the status rows all say so explicitly - and
    // the strip indices are rebound immediately after HubStripsPublish.
    // The one visible effect is that members_sig changes once, on the
    // first tick after an upgrade, which splices the bus exactly as any
    // membership change does (fade out / fade in, no click).
    for (int pass = 0; pass < 2; pass++) {
        const int want_kind = pass ? EMU_SLOT_VIRTUAL : EMU_SLOT_BRIDGE;
        const int first     = n;
        for (int i = 0; i < kEmuVirtualSlotCount && n < max; i++) {
            wchar_t name[80];
            if (!ReadVirtualSlotName(i, name, _countof(name))) continue;
            // Kind defaults to VIRTUAL for slots written before bridges
            // existed, so legacy slots land in the second pass.
            if (ReadVirtualSlotKind(i) != want_kind) continue;
            DWORD v = 0;
            if (!ReadRoutingDword(name, L"MixerIn", &v) || v != 1) continue;
            wcsncpy_s(out[n].ring,  _countof(out[n].ring),  name, _TRUNCATE);
            wcsncpy_s(out[n].label, _countof(out[n].label), name, _TRUNCATE);
            n++;
        }
        HubSortMemberRange(out, first, n);
    }
    // Then the VAUXES (docs/vaux-plan.md, the redesign's step 2):
    // endpoints like a Vasio, after the Vasios as in the matrix, but no
    // slots - so not in the passes above. Their ring is named after them,
    // published by their agent (emusbk_hub_vaux.cpp) while the Player's
    // input streams; already A-Z.
    {
        wchar_t nps[EMUSBK_MAX_VAUX][80];
        const int nn = HubVauxNames(nps, EMUSBK_MAX_VAUX);
        for (int i = 0; i < nn && n < max; i++) {
            DWORD v = 0;
            if (!ReadRoutingDword(nps[i], L"MixerIn", &v) || v != 1) continue;
            wcsncpy_s(out[n].ring,  _countof(out[n].ring),  nps[i], _TRUNCATE);
            wcsncpy_s(out[n].label, _countof(out[n].label), nps[i], _TRUNCATE);
            n++;
        }
    }
    // Then hardware capture rows. Labelled "<family> in" to match the
    // mesh rows in the status pane rather than inventing a second name.
    const int hw_first = n;
    for (int d = 0; d < g_hub_n_devs && n < max; d++) {
        wchar_t hw_key[32];
        _snwprintf_s(hw_key, _countof(hw_key), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                   EmuFnv1aHashW(g_hub_devs[d].instance_id));
        DWORD v = 0;
        if (!ReadRoutingDword(hw_key, L"MixerIn", &v) || v != 1) continue;
        // The box's NAME ("0404 (2)"), which is also its strip's key
        // (Mixer\Strips\<label>): two boxes of one model sharing the
        // model's name shared one strip, and the second strip moved
        // nothing (HubPumpBindStrips binds by label, first match).
        wchar_t fam[EMUSBK_DEV_NAME_CCH];
        wcsncpy_s(fam, _countof(fam), g_hub_dev_name[d], _TRUNCATE);
        wcsncpy_s(out[n].ring, _countof(out[n].ring), hw_key, _TRUNCATE);
        // Plain name, no " in" suffix. The section it appears
        // under already says the direction — Sources in the status pane,
        // and the mixer has nothing but inputs — so the suffix repeated
        // what the context stated. `ring` still carries the hw_ key, so
        // identity is unaffected by how this reads.
        wcsncpy_s(out[n].label, _countof(out[n].label),
                  fam[0] ? fam : hw_key, _TRUNCATE);
        n++;
    }
    HubSortMemberRange(out, hw_first, n);

    // AND AGGREGATES, whose tick lives on their own row.
    //
    // Neither pass above can find one: the slot passes want BRIDGE or
    // VIRTUAL, and the hardware pass reads `hw_<hash>` rows - while an
    // aggregate is ticked at `Routing\agg_<name>\MixerIn`. Without this
    // the capture RAN (HubCaptureWanted says yes) and its ring was never
    // summed: a source that holds the hardware, produces samples, and
    // reaches nothing. Exactly the silent half-feature the capture work
    // was meant to remove.
    //
    // The RING is the master's hw_ key, because that is what the capture
    // publishes under; the LABEL is the aggregate's name, because that
    // is what the matrix row and the Status pane call it.
    const int agg_first = n;
    for (int i = 0; i < kEmuVirtualSlotCount && n < max; i++) {
        if (ReadVirtualSlotKind(i) != EMU_SLOT_AGGREGATE) continue;
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;

        wchar_t row[100];
        _snwprintf_s(row, _countof(row), _TRUNCATE, L"agg_%ls", name);
        DWORD v = 0;
        if (!ReadRoutingDword(row, L"MixerIn", &v) || v != 1) continue;

        wchar_t master[32];
        // THE SOURCE PAIR, not the master: which of the aggregate's
        // input pairs this member feeds the mixer from. The ring is
        // named by that member's hw_ key, which is what the pump opens.
        if (!EmuAggregateResolveSource(name, master, _countof(master))) {
            // A host holds it - every member belongs to the aggregate's
            // own pipeline, so it is not a mixer source right now.
            continue;
        }
        wcsncpy_s(out[n].ring,  _countof(out[n].ring),  master, _TRUNCATE);
        wcsncpy_s(out[n].label, _countof(out[n].label), name,   _TRUNCATE);
        n++;
    }
    HubSortMemberRange(out, agg_first, n);
    return n;
}

// Attach every live MixerIn member's ring, cursor one cushion behind
// the live edge (starting AT the edge made every jitter an underrun —
// the original bridge lesson).
void HubPumpConnectMembers(HubPump* p) {
    p->n_mix = 0;
    HubMemberRef refs[HUB_MAX_MEMBERS];
    const int n_refs = HubEnumMembers(refs, HUB_MAX_MEMBERS);
    for (int i = 0; i < n_refs && p->n_mix < HUB_MAX_MEMBERS; i++) {
        const wchar_t* name = refs[i].label;

        char map_name[80];
        EmuVirtualStateMapNameA(refs[i].ring, map_name, sizeof(map_name));
        EmuShm m;
        if (!EmuShmOpen(&m, map_name, 0)) continue;   // member's host not running
        EmuVirtualSharedState* v = (EmuVirtualSharedState*)
            EmuShmMap(&m, sizeof(EmuVirtualSharedState), 0);
        if (!v) { EmuShmClose(&m); continue; }

        HubMixSrc* s = &p->mix[p->n_mix++];
        s->map      = m;
        s->view     = v;
        s->rpos     = (unsigned long)v->ring_wpos
                      - HubCushionForMember(v, v->sample_rate, p->rate,
                                          p->period);
        s->src_rate = 0;
        s->rs       = NULL;                  // created lazily on rate mismatch
        s->rs_trim  = NULL;
        s->starved  = 0;
        // A starve is only a DROPOUT if there was a producer to drop out
        // of. The cursor above is seeded one cushion behind the write
        // head, so a member whose host writes nothing still looks fed for
        // a cushion's worth of stale ring, drains it, and only then takes
        // the starve edge - a dropout recorded for audio that never
        // played. Every pump rebuild minted a fresh one for every idle
        // member, which is why starting a player on Bridge2 (pacer ->
        // engine, so the bus rebuilds to take the device) put a dropout
        // on an unused Bridge1.
        //
        // Latched off the producer's own cursor MOVING, not off the
        // hysteresis latch: seeding `starved` differently cannot fix this
        // (the gate clears on the first pull, before the stale cushion
        // has drained) and on the resampler path, where `resume` is a
        // cushion but `avail` is the converter queue, it would hold a
        // live member silent for ever.
        s->seed_w   = (unsigned long)v->ring_wpos;
        s->ever_fed = 0;
        wcsncpy_s(s->name, _countof(s->name), name, _TRUNCATE);
        wcsncpy_s(s->ring, _countof(s->ring), refs[i].ring, _TRUNCATE);
        // Capturing the very device that clocks the bus is ONE crystal in
        // both directions: no drift is possible, so that member keeps the
        // exact copy path and stays bit-transparent. Everything else is
        // two clocks and gets the servo.
        s->on_bus_clock = (p->mode == HUB_PUMP_MODE_ENGINE) &&
                          (_wcsicmp(refs[i].ring, p->hw_key) == 0);
        s->integ     = 0.0;
        s->avail_ema = 0.0;
        s->strip_idx = p->n_mix - 1;
        // Ramp start = SILENCE, so the existing per-period ramp fades
        // the member in over ~5.3 ms. Seeded at its target instead, a
        // member joined at full level mid-waveform and clicked.
        s->cur_gl = s->cur_gr = 0.0;
        s->leaving = 0;
        s->retired = 0;
    }

    // Bind each connected member to its strip BY NAME. The strip list
    // is published by the supervisor from the CONFIGURED membership
    // (see HubStripsPublish), not from who happens to be running, so
    // the indices here are lookups rather than positions.
    for (int i = 0; i < p->n_mix; i++) {
        p->mix[i].strip_idx = -1;
        if (!g_strips) continue;
        for (int j = 0; j < EMUSBK_STRIPS_MAX; j++) {
            if (g_strips->strip[j].in_use &&
                _wcsicmp(g_strips->strip[j].name, p->mix[i].name) == 0) {
                p->mix[i].strip_idx = j;
                break;
            }
        }
    }
}

// Re-bind every member to its strip by name. Callers hold mix_lock.
void HubPumpBindStrips(HubPump* p) {
    for (int i = 0; i < p->n_mix; i++) {
        p->mix[i].strip_idx = -1;
        if (!g_strips) continue;
        for (int j = 0; j < EMUSBK_STRIPS_MAX; j++) {
            if (g_strips->strip[j].in_use &&
                _wcsicmp(g_strips->strip[j].name, p->mix[i].name) == 0) {
                p->mix[i].strip_idx = j;
                break;
            }
        }
    }
}

// Bring the member list up to date WITHOUT tearing the pump down.
//
// A membership change used to go through HubPumpDestroy + HubPumpCreate,
// which closes the engine, the device claim, the MixerOut ring and the
// worker thread, then reopens all of it — a full device stop/start for
// what is logically "one source joined or left". That gap is the click,
// and no amount of per-member fading hides it.
//
// Here instead: members that stayed are left completely untouched —
// same cursor, same resampler, same ramp state — so they never hear the
// change at all. Departures are marked `leaving` and fade out on the
// next pull; arrivals are opened here (blocking work, no lock held) and
// spliced in with their ramp at silence.
void HubPumpRefreshMembers(HubPump* p) {
    // --- Phase 1: what SHOULD be connected, and open anything new.
    //
    // Via HubEnumMembers, exactly like HubPumpConnectMembers. This used
    // to walk the virtual slots directly, which silently excluded
    // HARDWARE capture rows and cost real time to find:
    //   - a device ticked into Mixer In was never spliced in, because
    //     the pump is built on the tick BEFORE HubManageCaptures creates
    //     its ring, so the initial connect skipped it and the resplice
    //     could not see it. The mix then ran with zero members and the
    //     strip sat dead;
    //   - worse, phase 2 marks anything not in the wanted list as
    //     LEAVING, so a hardware member that HAD connected was faded out
    //     by the next unrelated membership change.
    // Changing the bus rate rebuilt the pump outright, which runs the
    // connect path instead and made the member appear — the "it works
    // if I change the rate" symptom.
    //
    // Note `ring` vs `label`: the same string for a virtual, different
    // for hardware ("hw_1a2b3c4d" vs "0204 USB in"). Presence is matched
    // on the LABEL, since that is what HubMixSrc::name holds; the
    // mapping is opened by the RING.
    HubMemberRef want[HUB_MAX_MEMBERS];
    const int    n_want = HubEnumMembers(want, HUB_MAX_MEMBERS);

    // Which of those are not already carried.
    //
    // An entry that is on its way OUT counts as present: re-ticking a
    // member mid-fade must resume THAT entry, not open a second one.
    // Two entries for one endpoint would both bind to its strip and
    // both mix its ring from different cursors — the same audio summed
    // against a time-shifted copy of itself, which combs rather than
    // clicks and would have been thoroughly confusing to chase.
    HubMixSrc fresh[HUB_MAX_MEMBERS] = {};   // only [0, n_fresh) is read; zeroed so the analyser agrees (C6001)
    int       n_fresh = 0;
    //
    // IDENTITY IS THE LABEL **AND** THE RING, not the label alone.
    //
    // For a device the two move together, so matching on either worked.
    // For an AGGREGATE they do not: the label is the aggregate's name
    // and never changes, while the ring is the resolved member's hw_
    // key - which is precisely what reordering the members changes.
    //
    // Matching on the label alone therefore judged the member "already
    // present" and CARRIED it, leaving its mapping open on the device
    // whose capture had just been stopped. The mix read a dead ring and
    // the input went silent until something unrelated forced a full pump
    // rebuild, which recreates every member from scratch.
    //
    // Measured: reorder at t=19047, capture moved to the new device by
    // t=19079, `respliced wanted=4 new=0 carried=3` - and the sound only
    // returned at t=29360 when the silence release happened to rebuild
    // the bus. Nine and a half seconds, and nothing in between was
    // waiting on anything.
    //
    // The comment above is the clue that was already there: the mapping
    // is opened by the RING, so the ring is part of what identifies it.
    for (int i = 0; i < n_want && n_fresh < HUB_MAX_MEMBERS; i++) {
        int present = 0;
        for (int j = 0; j < p->n_mix; j++) {
            if (_wcsicmp(p->mix[j].name, want[i].label) == 0 &&
                _wcsicmp(p->mix[j].ring, want[i].ring)  == 0) {
                present = 1;
                break;
            }
        }
        if (present) continue;

        char map_name[80];
        EmuVirtualStateMapNameA(want[i].ring, map_name, sizeof(map_name));
        EmuShm m;
        if (!EmuShmOpen(&m, map_name, 0)) continue;   // member's host not running
        EmuVirtualSharedState* v = (EmuVirtualSharedState*)
            EmuShmMap(&m, sizeof(EmuVirtualSharedState), 0);
        if (!v) { EmuShmClose(&m); continue; }

        HubMixSrc* s = &fresh[n_fresh++];
        memset(s, 0, sizeof(*s));
        s->map  = m;
        s->view = v;
        s->rpos = (unsigned long)v->ring_wpos
                  - HubCushionForMember(v, v->sample_rate, p->rate, p->period);
        s->seed_w   = (unsigned long)v->ring_wpos;   // see ConnectMembers
        s->ever_fed = 0;
        wcsncpy_s(s->name, _countof(s->name), want[i].label, _TRUNCATE);
        wcsncpy_s(s->ring, _countof(s->ring), want[i].ring, _TRUNCATE);
        s->on_bus_clock = (p->mode == HUB_PUMP_MODE_ENGINE) &&
                          (_wcsicmp(want[i].ring, p->hw_key) == 0);
        s->strip_idx = -1;
        s->cur_gl = s->cur_gr = 0.0;         // fade in
    }

    // --- Phase 2: splice. Lock held for assignments only.
    if (p->mix_lock_ok) EmuLockEnter(&p->mix_lock);
    for (int j = 0; j < p->n_mix; j++) {
        int wanted = 0;
        for (int i = 0; i < n_want; i++) {
            // The SAME pair of fields as the presence test above. If
            // these two disagreed, an aggregate whose ring moved would
            // be spliced in afresh AND kept as the old entry - two
            // members on one endpoint, both bound to its strip, summing
            // one source against a time-shifted copy of itself. That is
            // the comb the note above warns about, and keeping the two
            // tests identical is what prevents it.
            if (_wcsicmp(p->mix[j].name, want[i].label) == 0 &&
                _wcsicmp(p->mix[j].ring, want[i].ring)  == 0) {
                wanted = 1;
                break;
            }
        }
        if (!wanted) {
            p->mix[j].leaving = 1;           // fades out on the next pull
        } else if (p->mix[j].leaving) {
            // Re-ticked mid-departure: cancel the fade and let the ramp
            // carry it back up from wherever it got to. `retired` must
            // clear too, or the sweep below would delete a member that
            // is wanted again. Safe under the lock: the pull only sets
            // `retired` while `leaving` is true, and both are cleared
            // here before it can run.
            p->mix[j].leaving = 0;
            p->mix[j].retired = 0;
        }
    }
    for (int i = 0; i < n_fresh && p->n_mix < HUB_MAX_MEMBERS; i++) {
        p->mix[p->n_mix++] = fresh[i];
    }
    HubPumpBindStrips(p);
    const int now_mix = p->n_mix;
    if (p->mix_lock_ok) EmuLockLeave(&p->mix_lock);

    // Say what the resplice actually did. Without this the bus could run
    // at zero members while every OTHER line in the log looked healthy,
    // which is exactly how the hardware-member bug hid.
    EMU_DBG_PRINTF("[emusbk_hub] members respliced: wanted=%d new=%d carried=%d\n",
                   n_want, n_fresh, now_mix);
    (void)now_mix;   // referenced only inside EMU_DBG_PRINTF

    // Anything that could not be spliced (list full) must not leak.
    for (int i = 0; i < n_fresh; i++) {
        int placed = 0;
        for (int j = 0; j < p->n_mix; j++) {
            if (EmuShmSame(&p->mix[j].map, &fresh[i].map)) { placed = 1; break; }
        }
        if (!placed) {
            EmuShmClose(&fresh[i].map);
        }
    }
}

// Release members whose fade-out has completed. Supervisor thread: the
// pull only ever SETS `retired`, because closing a resampler and
// unmapping a section are not things the audio path may do.
void HubPumpSweepRetired(HubPump* p) {
    HubMixSrc dead[HUB_MAX_MEMBERS] = {};    // only [0, n_dead) is read (C6001)
    int n_dead = 0;

    if (p->mix_lock_ok) EmuLockEnter(&p->mix_lock);
    int w = 0;
    for (int r = 0; r < p->n_mix; r++) {
        if (p->mix[r].retired) {
            if (n_dead < HUB_MAX_MEMBERS) dead[n_dead++] = p->mix[r];
        } else {
            if (w != r) p->mix[w] = p->mix[r];
            w++;
        }
    }
    p->n_mix = w;
    if (n_dead) HubPumpBindStrips(p);        // indices moved
    if (p->mix_lock_ok) EmuLockLeave(&p->mix_lock);

    for (int i = 0; i < n_dead; i++) {
        if (dead[i].rs)      ResamplerClose(dead[i].rs);
        if (dead[i].rs_trim) ResamplerClose(dead[i].rs_trim);
        EmuShmClose(&dead[i].map);
    }
}

// A MEMBER WHOSE RING WAS MADE AGAIN UNDER ITS NAME. On Windows a section
// lives while any handle holds it, so a producer that stops and starts
// again (a client re-opening a Vaudio, a Vaux reconnecting to its
// Player, a capture restarting) opens the SAME ring the mix already maps.
// POSIX shared memory does not: the producer unlinks its segment when it
// closes, the next run creates a new one under the name, and the member
// keeps mapping the old one - matched by label and ring, so "carried" by
// every resplice, and summing a ring nobody writes. The strip goes
// silent, and with nothing audible the hub releases the hardware sinks,
// so the other destinations go quiet too; any re-tick cured it, because
// a rebuild opens the rings by name again.
//
// The test needs no identity: OUR ring released (its producer let it go,
// `streaming` 0) while the NAME holds a live one. On Windows the name
// gives back the same section, released as well, so nothing is touched.
// The member is renewed IN PLACE - the same slot and strip binding, its
// cursor placed on the new ring as a joiner's is, faded in - so there is
// never a second entry for one endpoint. Once a second, on the supervisor
// tick (vdev.c's SourceTick does the same for a virtual's source).
void HubPumpRenewRemade(HubPump* p) {
    static ULONGLONG last_ms;
    const ULONGLONG now = EmuTickMs();
    if (now - last_ms < 1000) return;
    last_ms = now;

    for (int j = 0; j < p->n_mix; j++) {
        HubMixSrc* m = &p->mix[j];
        if (m->leaving || !m->view) continue;
        if (EmuReadFlag(m->view->streaming)) continue;    // its producer holds it

        char map_name[80];
        EmuVirtualStateMapNameA(m->ring, map_name, sizeof(map_name));
        EmuShm nm;
        if (!EmuShmOpen(&nm, map_name, 0)) continue;
        EmuVirtualSharedState* v = (EmuVirtualSharedState*)
            EmuShmMap(&nm, sizeof(EmuVirtualSharedState), 0);
        if (!v || !EmuReadFlag(v->streaming)) { EmuShmClose(&nm); continue; }

        HubMixSrc fresh;
        memset(&fresh, 0, sizeof(fresh));
        fresh.map  = nm;
        fresh.view = v;
        fresh.rpos = (unsigned long)v->ring_wpos
                     - HubCushionForMember(v, v->sample_rate, p->rate, p->period);
        fresh.seed_w   = (unsigned long)v->ring_wpos;
        fresh.ever_fed = 0;
        wcsncpy_s(fresh.name, _countof(fresh.name), m->name, _TRUNCATE);
        wcsncpy_s(fresh.ring, _countof(fresh.ring), m->ring, _TRUNCATE);
        fresh.on_bus_clock = m->on_bus_clock;
        fresh.strip_idx    = m->strip_idx;
        fresh.cur_gl = fresh.cur_gr = 0.0;                // fade in

        HubMixSrc old;
        if (p->mix_lock_ok) EmuLockEnter(&p->mix_lock);
        old = *m;
        *m  = fresh;
        if (p->mix_lock_ok) EmuLockLeave(&p->mix_lock);

        if (old.rs)      ResamplerClose(old.rs);
        if (old.rs_trim) ResamplerClose(old.rs_trim);
        EmuShmClose(&old.map);
        EMU_DBG_PRINTF("[emusbk_hub] member %ls: its ring was made again - reopened\n",
                       fresh.name);
    }
}

// Publish the CONFIGURED member list (everything ticked in the MixerIn
// column, running or not) into the strip block. Keeping offline members
// visible matters: their faders stay on screen and adjustable, and a
// setting made before the app starts is already in place when it does.
// Existing control values are carried over by name so this can run on
// every scan without disturbing a fader the user is holding.
void HubStripsPublish(wchar_t names[][80], const int* live, int n) {
    if (!g_strips) return;
    if (n > EMUSBK_STRIPS_MAX) n = EMUSBK_STRIPS_MAX;

    int changed = (n != (int)g_strips->count);
    if (!changed) {
        // Bounded by the field: shared memory other processes write, with
        // no promise of a terminator (audit 2 H3) - here and below.
        for (int i = 0; i < n; i++) {
            if (_wcsnicmp(g_strips->strip[i].name, names[i],
                          _countof(g_strips->strip[i].name)) != 0) {
                changed = 1;
                break;
            }
        }
    }

    if (changed) {
        EmusbkStrip saved[EMUSBK_STRIPS_MAX];
        memcpy(saved, (const void*)g_strips->strip, sizeof(saved));
        int had = (int)g_strips->count;
        for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
            EmusbkStrip* s = &g_strips->strip[i];
            if (i < n) {
                int carried = 0;
                for (int j = 0; j < had && j < EMUSBK_STRIPS_MAX; j++) {
                    if (saved[j].in_use &&
                        _wcsnicmp(saved[j].name, names[i], _countof(saved[j].name)) == 0) {
                        // EVERY control the strip owns, or the ones left
                        // out stay with the SLOT: a carried strip landing
                        // in a slot another member vacated inherited that
                        // member's Mix and Mono, so a Mono set on one
                        // strip appeared to sit on whichever strip took
                        // the position after a member joined or left
                        // (2026-09-14). Mix and Mono were added after
                        // this list was written and never joined it.
                        InterlockedExchange(&s->gain_cdb, saved[j].gain_cdb);
                        InterlockedExchange(&s->pan,      saved[j].pan);
                        InterlockedExchange(&s->mute,     saved[j].mute);
                        InterlockedExchange(&s->solo,     saved[j].solo);
                        InterlockedExchange(&s->mix,      saved[j].mix);
                        InterlockedExchange(&s->mono,     saved[j].mono);
                        InterlockedExchange(&s->mono_src, saved[j].mono_src);
                        carried = 1;
                        break;
                    }
                }
                wcsncpy_s(s->name, _countof(s->name), names[i], _TRUNCATE);
                if (!carried) HubStripLoadFromRegistry(s, names[i]);
                InterlockedExchange(&s->peak_l, EMUSBK_PEAK_SILENT);
                InterlockedExchange(&s->peak_r, EMUSBK_PEAK_SILENT);
                // Clip is STICKY by design, which makes it stale when a
                // slot changes hands: dropping a member compacts the
                // list, so slots are reused routinely and an innocent
                // strip would show a red band it never earned.
                //
                // Cleared only when THIS SLOT's occupant changed —
                // clearing on every rebuild would also discard a real
                // clip belonging to a member that never moved, just
                // because some unrelated member joined or left.
                if (_wcsnicmp(saved[i].name, names[i], _countof(saved[i].name)) != 0) {
                    InterlockedExchange(&s->clip_l, 0);
                    InterlockedExchange(&s->clip_r, 0);
                }
                InterlockedExchange(&s->in_use, 1);
            } else {
                InterlockedExchange(&s->in_use, 0);
                s->name[0] = L'\0';
            }
        }
        InterlockedExchange(&g_strips->count, n);
        InterlockedIncrement(&g_strips->generation);
    }

    // Liveness is refreshed every scan regardless (it drives the
    // greyed-out name in the UI).
    for (int i = 0; i < n; i++) {
        InterlockedExchange(&g_strips->strip[i].streaming, live[i] == 2 ? 1 : 0);
    }
}

// Pull one bus period into p->stage — the Σ over all members. Started as
// a port of BridgeFillFromMixer (once in emusbk_virtual.cpp, since gone)
// with the output redirected from ASIO input halves to the staging buffer:
//   - matched-rate member: ring consumer with member-aware cushion,
//     2×cushion high watermark, and underrun hysteresis (silence until
//     the FULL cushion rebuilds — resuming at one bare period
//     limit-cycles against bursty producers; measured ~50% loss).
//   - mismatched member: drain its ring through r8brain into the bus
//     rate, same hysteresis on the converted queue, backlog trimmed
//     only beyond 2×cushion (back down TO the cushion, never into it).
//   - accumulate in double (exact for ≤8 unity int32 sources),
//     saturate to int32.
// =====================================================================
