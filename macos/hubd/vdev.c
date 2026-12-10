// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// vdev.c - the virtual endpoints as Core Audio devices; see vdev.h.

#include "vdev.h"
#include "hal_box.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_limits.h"
#include "../../engine/emusbk_settings.h"
#include "../../hub/emusbk_ring_io.h"
#include "../../hub/emusbk_servo.h"

// hub_glue.cpp: the hub's cushion rule and its mix ring names (C++).
unsigned long HubdCushionForView(const EmuVirtualSharedState* v, long v_rate, int dst_rate, long period);
void          HubdMixRingFor(const wchar_t* col_key, wchar_t* out, size_t cch);

#define TICK_NS          1000000ull     // the timeline's tick while a client streams: 1 ms
// ...and while none does: every 20 ms (50 wakeups a second, not 1000 -
// measured 2026-11-29, hubd idle at 5.5 % of a core with one virtual at
// 1 ms, ~3 % without). Positions follow the host clock, so a slow tick just
// covers more frames; the anchors stay on the same line. A client's pid is
// in the region from its StartIO, so the next tick (20 ms at most) is fast.
#define IDLE_TICK_NS     20000000ull
// A client whose last IO operation is older is not streaming: well past one
// IO cycle at the largest buffer (3072 frames, 70 ms at 44.1 kHz).
#define CLIENT_STALE_MS  250ull
#define STALL_MS         100ull         // the thread was off this long: skip ahead, do not replay
#define SCRATCH_FRAMES   1024u

typedef struct Vdev {
    int       used;
    wchar_t   name[80];
    int       slot;
    int       rate_hz;
    uint32_t  hash;              // the region's: FNV-1a of the UID "emusbk~virtual~<name>"
    char      uid[128];
    char      name_a[64];
    HalBox    hal;               // its region, kind VIRTUAL

    // ---- the member ring the hub reads (what apps play)
    EmuShm                 shm;
    EmuVirtualSharedState* view;
    EmuEvent               open_evt;
    int                    claimed;

    // ---- the timeline (the thread's)
    // The line positions follow: `base` (fractional) at host time `t0`, then
    // `rate_eff` frames a second - the nominal rate, steered by the input's
    // servo (below) so the device keeps pace with its source's clock.
    uint64_t  t0;
    double    base;
    double    rate_eff;
    uint64_t  in_pos;            // the next input frame written to `capture`
    uint64_t  out_pos;           // the next output frame taken from `play`

    // ---- the direct route: this virtual's row ticked at one box's column.
    //      While `direct`, the timeline is the BOX's - its anchors copied, its
    //      positions + `delta` - and the box's own playback engine fills its
    //      packets from our play ring (HalBoxRedirect). Changed by the main
    //      queue under g_m; `direct_lost` set by the thread when the box's
    //      timeline restarted under it (the main queue undoes the redirect).
    int                 direct;
    int                 direct_lost;
    const EmuHalRegion* dr;          // the box's region
    HalBox*             direct_hal;  // the box's side, for the redirect
    uint32_t            direct_box;  // its hash
    char                direct_name[64];
    int64_t             delta;       // our position = the box's + delta
    uint64_t            dgen;        // the box timeline's generation we follow
    uint64_t            dcount;      // its anchors copied so far
    char                direct_wait[96];  // why a ticked route is not running (logged once)
    uint32_t            clocks_box;       // the box this route has set to our rate (HubdBoxRunAt), 0 = none
    int                 awaiting;    // the route waits only for its box to wake (VdevWake)
    uint32_t            await_box;

    // ---- the input's source (swapped by the main queue under g_m)
    EmuShm                       src_shm;
    const EmuVirtualSharedState* src_view;
    wchar_t                      src_name[80];
    unsigned long                src_rpos;
    int                          src_starved, src_primed;

    // ---- counters
    // ---- the input's servo: the source's backlog behind our cursor, its
    //      phase recovered from the commit stamp, held at the cushion by
    //      the shared PI law (hub/emusbk_servo.h) acting on our clock
    int       srv_have;          // a sample this tick
    double    srv_sample, srv_cushion, srv_ema, srv_integ;
    uint64_t  srv_last;          // host ticks of the last step
    int       srv_ppm, srv_sat;

    unsigned long long ticks, stalls, in_starves, in_silent, out_frames, out_missing;
} Vdev;

static Vdev                      g_v[VDEV_MAX];
// A virtual's OWN rate, per slot (0 = not chosen yet): what a Core Audio
// client asked for, kept across bus rate changes. CLAUDE2.md "Sample rate &
// clocking": Mixer In takes a source at any rate and resamples it onto the
// bus, so a source virtual keeps its program's rate and a bus change never
// touches it. Only a virtual something routes INTO follows that source (a
// destination takes its source's rate): SinkRate.
static int                       g_own_rate[VDEV_MAX];
static pthread_mutex_t           g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_t                 g_th;
static int                       g_th_up;
static mach_timebase_info_data_t g_tb;

// =====================================================================
// The clock: positions on an exact line from (t0, base) at rate_hz
// =====================================================================

static uint64_t NsToTicks(uint64_t ns) { return (uint64_t)((__uint128_t)ns * g_tb.denom / g_tb.numer); }
static uint64_t TicksToNs(uint64_t t)  { return (uint64_t)((__uint128_t)t * g_tb.numer / g_tb.denom); }

static double PosAtD(const Vdev* v, uint64_t host) {
    if (host <= v->t0) return v->base;
    return v->base + (double)TicksToNs(host - v->t0) * v->rate_eff / 1e9;
}

static uint64_t PosAt(const Vdev* v, uint64_t host) { return (uint64_t)PosAtD(v, host); }

static uint64_t HostAt(const Vdev* v, uint64_t pos) {
    const double ns = ((double)pos - v->base) * 1e9 / v->rate_eff;
    return ns >= 0 ? v->t0 + NsToTicks((uint64_t)ns) : v->t0 - NsToTicks((uint64_t)-ns);
}

// A new slope from `now` on: the line goes on from where it stands, so no
// position repeats or jumps - only the rate the next ones come at.
static void Reanchor(Vdev* v, uint64_t now, double rate) {
    v->base     = PosAtD(v, now);
    v->t0       = now;
    v->rate_eff = rate;
}

static void ServoReset(Vdev* v) {
    v->srv_have = 0;
    v->srv_ema = v->srv_integ = 0.0;
    v->srv_last = 0;
    v->srv_ppm = v->srv_sat = 0;
}

// One step of the input's servo, after the tick's input was taken. The
// backlog grows when the source runs faster than we read: the law answers
// with a ratio under 1 (it is written for a converter, output per input),
// and our clock runs at nominal / ratio - faster - until it holds. With no
// source streaming, back to nominal. Thread, under g_m.
static void ServoStep(Vdev* v, uint64_t now) {
    double dt, alpha, ratio, factor;
    if (!v->srv_have) {
        if (v->rate_eff != (double)v->rate_hz) Reanchor(v, now, (double)v->rate_hz);
        if (v->srv_last) ServoReset(v);
        return;
    }
    v->srv_have = 0;
    if (!v->srv_last) { v->srv_last = now; v->srv_ema = v->srv_sample; return; }
    dt = (double)TicksToNs(now - v->srv_last) / 1e9;
    v->srv_last = now;
    if (dt <= 0.0 || dt > 0.5) return;                    // a stall: no step on it
    alpha = dt / 0.1;                                     // ~100 ms smoothing whatever the tick
    if (alpha > 1.0) alpha = 1.0;
    EmusbkEmaStep(&v->srv_ema, v->srv_sample, alpha);
    ratio  = EmusbkServoRatio(1.0, v->srv_ema, v->srv_cushion, dt, (double)v->rate_hz, &v->srv_integ, &v->srv_sat);
    factor = 1.0 / ratio;
    v->srv_ppm = EmusbkServoPpm(factor);
    Reanchor(v, now, (double)v->rate_hz * factor);
}

// =====================================================================
// The thread: every millisecond, every virtual
// =====================================================================

// The input frames [in_pos, in_pos + n): the source one cushion behind its
// writer, the hub's gate against starvation (vaudio_in.cpp's SourceProcess),
// silence when there is no source, it is not streaming or runs at another
// rate.
static void FillInput(Vdev* v, float* out, uint32_t n) {
    LONG tmp[SCRATCH_FRAMES * 2];
    const EmuVirtualSharedState* sv = v->src_view;
    long have = 0;
    uint32_t i;
    if (sv && sv->streaming && sv->sample_rate != 0 && EmuReadRate(sv->sample_rate) != v->rate_hz) sv = NULL;
    if (sv && sv->streaming) {
        const unsigned long w = (unsigned long)sv->ring_wpos;
        const unsigned long cushion =
            HubdCushionForView(sv, sv->sample_rate, v->rate_hz, (long)(v->rate_hz / 1000)) * 3ul / 2ul;
        unsigned long dropped = 0, avail;
        int gate;
        if (!v->src_primed) { v->src_rpos = w - cushion; v->src_primed = 1; }
        avail = EmuRingBacklog(w, &v->src_rpos, cushion, &dropped);
        gate  = EmuRingGate(&v->src_starved, avail, n, cushion);
        if (gate < 0) v->in_starves++;
        if (gate > 0) have = (long)n;
        EmuRingTakeI32(sv, &v->src_rpos, tmp, (long)n, have);
        {
            // The servo's input: what is left behind the cursor, with the
            // producer's phase inside its period from the commit stamp - a
            // backlog read in whole commits is a staircase the PI cannot
            // see through (hub/emusbk_servo.h, "THE BACKLOG IS SAMPLED IN
            // WHOLE PERIODS").
            LONGLONG stamp = 0;
            unsigned long per = 0;
            const unsigned long w2 = EmuRingReadHead(sv, &stamp, &per);
            const double raw = (double)(unsigned long)(w2 - v->src_rpos);
            const int srate = EmuReadRate(sv->sample_rate);
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            v->srv_sample = (stamp && per && srate > 0 && q.QuadPart > stamp)
                ? EmusbkServoBacklogCont(raw, (double)(q.QuadPart - stamp) / 1e6,
                                         (double)per * 1000.0 / (double)srate, (double)per)
                : raw;
            v->srv_cushion = (double)cushion;
            v->srv_have = 1;
        }
    }
    if (!have) { memset(out, 0, (size_t)n * 2 * sizeof(float)); v->in_silent += n; return; }
    for (i = 0; i < n * 2; i++) out[i] = (float)tmp[i] * (1.0f / 2147483648.0f);
}

static LONG ToI32(float f) {
    if (f >= 1.0f)  return 0x7FFFFFFF;
    if (f <= -1.0f) return (LONG)0x80000000;
    return (LONG)(f * 2147483648.0f);
}

// The claim the hub reads: "started" while a Core Audio client streams on
// the device (its IO cycles keep `client_heartbeat` fresh), and the input
// channels it holds - what makes the hub run a capture row into this
// virtual (vaudio.c's VaudioUpdateClaim).
static void UpdateClaim(Vdev* v, int streaming) {
    if (!v->view) return;
    if (streaming && !v->claimed) {
        InterlockedExchange(&v->view->host_inputs, 2);
        EmuRingPublishOwner(v->view, (LONG)v->rate_hz, (LONG)(v->rate_hz / 1000));
        v->claimed = 1;
    } else if (!streaming && v->claimed) {
        InterlockedExchange(&v->view->host_inputs, 0);
        EmuRingReleaseOwner(v->view);
        v->claimed = 0;
    }
}

// One virtual's tick. 1 if a client is on it (the clock should tick fast).
// A new timeline on the host clock (the device's own, or back from a direct
// route). Under g_m. The plug-in re-seeds on the new generation.
static void HostClockRestart(Vdev* v, uint64_t now) {
    EmuHalRegion* r = v->hal.r;
    const uint64_t base = EmuHalTimelineReset(r);
    v->in_pos = v->out_pos = base;
    v->base     = (double)base;
    v->t0       = now;
    v->rate_eff = (double)v->rate_hz;
    ServoReset(v);
    v->direct = 0;
    v->dr     = NULL;
    atomic_store(&r->out_fill_pos, base);
    EmuHalClockPublish(r, base, now);
}

// Onto the box's clock: a new timeline whose positions are the box's + delta,
// its anchors the box's. The output safety offset becomes the box's pipeline
// (its lead and request), which the plug-in republishes. Under g_m; the box
// region settled and anchored (the caller checked).
static int EnterDirect(Vdev* v, const EmuHalRegion* br, uint64_t now) {
    EmuHalRegion* r = v->hal.r;
    uint64_t f = 0, host = 0, count = 0, base, box_now;
    if (!EmuHalClockRead(br, &f, &host, &count) || count < 20) return 0;
    box_now = f + (now > host ? (uint64_t)((__uint128_t)TicksToNs(now - host) * (uint64_t)v->rate_hz / 1000000000ull) : 0);
    base = EmuHalTimelineReset(r);
    v->delta  = (int64_t)base - (int64_t)box_now;
    v->in_pos = v->out_pos = base;
    v->dr     = br;
    v->dgen   = atomic_load(&br->generation);
    v->dcount = count;
    atomic_store(&r->out_fill_pos, base);
    EmuHalClockPublish(r, (uint64_t)((int64_t)f + v->delta), host);
    v->direct = 1;
    v->direct_lost = 0;
    return 1;
}

static int Tick(Vdev* v, uint64_t now) {
    EmuHalRegion* r = v->hal.r;
    float  f[SCRATCH_FRAMES * 2];
    LONG   s[SCRATCH_FRAMES * 2];
    const uint32_t per  = (uint32_t)(v->rate_hz / 1000);
    uint64_t target, end, ch;
    uint32_t pid;
    int streaming;

    if (!r) return 0;
    v->ticks++;
    if (v->direct) {
        // The box's clock: its newest anchor, moved onto our positions, and
        // "now" extrapolated from it. A box timeline that restarted (a rate
        // change, its capture reopened) is not ours any more: back to the
        // host clock at once; the main queue undoes the redirect.
        const EmuHalRegion* br = v->dr;
        uint64_t f = 0, host = 0, count = 0;
        if (atomic_load_explicit(&br->generation, memory_order_relaxed) != v->dgen ||
            !atomic_load_explicit(&br->in_live, memory_order_relaxed) ||
            !EmuHalClockRead(br, &f, &host, &count)) {
            HostClockRestart(v, now);
            v->direct_lost = 1;
            target = PosAt(v, now);
        } else {
            if (count != v->dcount) {
                EmuHalClockPublish(r, (uint64_t)((int64_t)f + v->delta), host);
                v->dcount = count;
            }
            target = (uint64_t)((int64_t)f + v->delta) +
                     (now > host ? (uint64_t)((__uint128_t)TicksToNs(now - host) * (uint64_t)v->rate_hz / 1000000000ull) : 0);
        }
    } else {
        target = PosAt(v, now);
    }

    // Off the CPU too long (a stall, a sleep): the frames behind are gone
    // for both sides, so begin again at "now" rather than replay them.
    if (target > v->in_pos + (uint64_t)v->rate_hz * STALL_MS / 1000ull) {
        v->stalls++;
        v->in_pos = target;
        if (v->out_pos < target) v->out_pos = target;
    }

    if (!v->direct) EmuHalClockPublish(r, target, HostAt(v, target));
    atomic_store_explicit(&r->heartbeat, now, memory_order_relaxed);

    pid = atomic_load_explicit(&r->client_pid, memory_order_relaxed);
    ch  = atomic_load_explicit(&r->client_heartbeat, memory_order_relaxed);
    streaming = pid != 0 && ch != 0 &&
                (now <= ch || TicksToNs(now - ch) < CLIENT_STALE_MS * 1000000ull);  // <=: beat after our read
    UpdateClaim(v, streaming);

    // The device's input, up to "now": the plug-in reads a safety offset behind.
    while (v->in_pos < target) {
        uint32_t n = (uint32_t)(target - v->in_pos);
        if (n > SCRATCH_FRAMES) n = SCRATCH_FRAMES;
        FillInput(v, f, n);
        EmuHalRingWrite(&r->capture, v->in_pos, f, n, 2);
        v->in_pos += n;
        atomic_fetch_add_explicit(&r->in_frames, n, memory_order_relaxed);
    }
    if (!v->direct) ServoStep(v, now);                    // on a direct route the box's crystal is the clock

    // The device's output, up to "now" + one tick: the plug-in wrote these
    // at least its safety offset ahead (lead + one request + 1 ms). On a
    // direct route the box's engine is the reader that moves the fill
    // position and counts; this pass only copies to the member ring.
    end = target + per;
    while (v->out_pos < end) {
        uint32_t n = (uint32_t)(end - v->out_pos), i, got;
        if (n > SCRATCH_FRAMES) n = SCRATCH_FRAMES;
        got = EmuHalRingRead(&r->play, v->out_pos, f, n, 2);
        // Missing = a gap in what the client wrote: frames it has written
        // PAST but not these. Before its first write lands (a client's first
        // cycles after StartIO) nothing is missing, it has not begun.
        if (!v->direct && streaming && got < n &&
            atomic_load_explicit(&r->play.frontier, memory_order_relaxed) >= v->out_pos + n)
            v->out_missing += n - got;
        v->out_pos += n;
        if (!v->direct) atomic_store_explicit(&r->out_fill_pos, v->out_pos, memory_order_relaxed);
        if (v->claimed) {
            for (i = 0; i < n * 2; i++) s[i] = ToI32(f[i]);
            EmuRingWriteI32(v->view, s, n);
        }
        v->out_frames += n;
    }
    if (!v->direct) {
        atomic_store_explicit(&r->out_frames, v->out_frames, memory_order_relaxed);
        atomic_store_explicit(&r->out_missing, v->out_missing, memory_order_relaxed);
    }
    return pid != 0;
}

static void* Thread(void* arg) {
    thread_time_constraint_policy_data_t p;
    uint64_t next;
    (void)arg;
    pthread_setname_np("emusbk virtual clock");
    p.period      = (uint32_t)NsToTicks(TICK_NS);
    p.computation = (uint32_t)NsToTicks(TICK_NS / 5);
    p.constraint  = (uint32_t)NsToTicks(TICK_NS / 2);
    p.preemptible = 1;
    if (thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                          (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS)
        fprintf(stderr, "hubd: virtual clock: no time-constraint policy - runs at normal priority\n");
    next = mach_absolute_time();
    for (;;) {
        const uint64_t now = mach_absolute_time();
        int i, busy = 0;
        if (pthread_mutex_trylock(&g_m) == 0) {
            for (i = 0; i < VDEV_MAX; i++) if (g_v[i].used && Tick(&g_v[i], now)) busy = 1;
            pthread_mutex_unlock(&g_m);
        } else {
            busy = 1;                                    // the table is changing: look again soon
        }
        next += NsToTicks(busy ? TICK_NS : IDLE_TICK_NS);
        if (next < now) next = now + NsToTicks(TICK_NS);      // behind: no burst of catch-up ticks
        mach_wait_until(next);
    }
    return NULL;
}

// =====================================================================
// The input's source: whatever the matrix routes into vin_<name>
// =====================================================================

// vaudio_in.cpp's ResolveSource: Mixer Out first (the bus ring of the mix
// this column is set to), else any other row - a box's capture row or a
// virtual. 1 with the ring's name in `out`.
static int ResolveSource(const Vdev* v, wchar_t* out, size_t cch) {
    wchar_t val[100];
    DWORD d = 0;
    EmuSettingsKey root;
    unsigned i;
    out[0] = 0;
    _snwprintf_s(val, _countof(val), _TRUNCATE, L"vin_%ls", v->name);
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, L"Software\\emusbk\\Routing\\MixerOut", val, &d) && d == 1) {
        HubdMixRingFor(val, out, cch);
        return 1;
    }
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, L"Software\\emusbk\\Routing", &root)) return 0;
    for (i = 0; ; i++) {
        wchar_t row[80], key[200];
        if (!EmuSettingsEnumSubkey(&root, i, row, _countof(row))) break;
        if (_wcsicmp(row, v->name) == 0) continue;          // no self-loop
        if (_wcsicmp(row, L"MixerOut") == 0) continue;      // handled above
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"Software\\emusbk\\Routing\\%ls", row);
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, val, &d) && d == 1) {
            wcsncpy_s(out, cch, row, _TRUNCATE);
            EmuSettingsClose(&root);
            return 1;
        }
    }
    EmuSettingsClose(&root);
    return 0;
}

static void SourceDetach(Vdev* v) {
    pthread_mutex_lock(&g_m);
    if (v->src_view) { EmuShmUnmap(&v->src_shm); v->src_view = NULL; }
    EmuShmClose(&v->src_shm);
    memset(&v->src_shm, 0, sizeof(v->src_shm));
    v->src_name[0] = 0;
    pthread_mutex_unlock(&g_m);
}

static void SourceAttach(Vdev* v, const wchar_t* src, int quiet) {
    char map_name[80];
    EmuShm h;
    const EmuVirtualSharedState* view;
    EmuVirtualStateMapNameA(src, map_name, sizeof(map_name));
    memset(&h, 0, sizeof(h));
    if (!EmuShmOpen(&h, map_name, 0)) return;               // its producer is not up yet
    view = (const EmuVirtualSharedState*)EmuShmMap(&h, sizeof(EmuVirtualSharedState), 0);
    if (!view) { EmuShmClose(&h); return; }
    pthread_mutex_lock(&g_m);
    v->src_shm     = h;
    v->src_view    = view;
    v->src_starved = 0;
    v->src_primed  = 0;
    ServoReset(v);                                        // a new source: a new loop
    wcsncpy_s(v->src_name, _countof(v->src_name), src, _TRUNCATE);
    pthread_mutex_unlock(&g_m);
    if (!quiet) fprintf(stderr, "hubd: %ls input <- %ls\n", v->name, src);
}

static void SourceTick(Vdev* v) {
    wchar_t want[80];
    if (!ResolveSource(v, want, _countof(want))) {
        if (v->src_name[0]) { fprintf(stderr, "hubd: %ls input: unrouted\n", v->name); SourceDetach(v); }
        return;
    }
    if (v->src_name[0] && _wcsicmp(v->src_name, want) != 0) SourceDetach(v);
    // A source that stopped may have been REPLACED: its producer unlinks the
    // segment when it closes (EmuShmClose), and the next run - the hub's bus
    // restarting, a virtual's client starting again - creates a new one under
    // the same name. The mapping still held is the dead one, marked stopped
    // as it was let go, so a stopped source is opened again by name each
    // second (measured 2026-11-29: Mixer Out into a virtual read silence
    // for ever after the bus restarted).
    if (v->src_view && !v->src_view->streaming) {
        wchar_t same[80];
        wcsncpy_s(same, _countof(same), v->src_name, _TRUNCATE);
        SourceDetach(v);
        SourceAttach(v, same, 1);
        return;
    }
    if (!v->src_view) SourceAttach(v, want, 0);
}

// =====================================================================
// The direct route (main queue)
// =====================================================================

// The first hw_ column ticked in this virtual's row, or empty (vaudio.c's
// DirectResolve).
static void DirectResolve(const Vdev* v, wchar_t* out, size_t cch) {
    wchar_t key[200];
    EmuSettingsKey h;
    unsigned i;
    out[0] = 0;
    _snwprintf_s(key, _countof(key), _TRUNCATE, L"Software\\emusbk\\Routing\\%ls", v->name);
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return;
    for (i = 0; ; i++) {
        wchar_t vname[80];
        int is_dword = 0;
        DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, i, vname, _countof(vname), &is_dword, &data)) break;
        if (!is_dword || data != 1) continue;
        if (wcsncmp(vname, L"hw_", 3) == 0) { wcsncpy_s(out, cch, vname, _TRUNCATE); break; }
    }
    EmuSettingsClose(&h);
}

// Off the box: its packets from its own region again, then our timeline back
// on the host clock (if the thread has not already put it there).
static void DirectLeave(Vdev* v, const char* why) {
    if (v->direct_hal) HalBoxRedirect(v->direct_hal, NULL, 0);
    pthread_mutex_lock(&g_m);
    if (v->direct) HostClockRestart(v, mach_absolute_time());
    v->direct_lost = 0;
    pthread_mutex_unlock(&g_m);
    if (v->direct_hal)
        fprintf(stderr, "hubd: %s: direct route to %s closed (%s)\n", v->name_a, v->direct_name, why);
    v->direct_hal  = NULL;
    v->direct_box  = 0;
}

static void DirectWait(Vdev* v, const char* why) {
    if (strcmp(v->direct_wait, why) == 0) return;           // said once
    snprintf(v->direct_wait, sizeof(v->direct_wait), "%s", why);
    if (why[0]) fprintf(stderr, "hubd: %s: direct route waits - %s\n", v->name_a, why);
}

// Every second: is the row ticked at a box, can that box carry it now, and
// does the route need to open, close or move. The box must be up on its own
// playback engine (not with the hub), on a settled timeline, at our rate - a
// direct route never resamples (CLAUDE2.md, Sample rate & clocking).
static void DirectTick(Vdev* v) {
    wchar_t want[32];
    HalBox* bh = NULL;
    int brate = 0, playing = 0, idle = 0, ok = 0;
    uint32_t bhash = 0;
    const char* bname = "";
    DirectResolve(v, want, _countof(want));
    if (want[0]) bh = HubdBoxForKey(want, &brate, &playing, &idle, &bname, &bhash);
    // A DIRECT ROUTE OBEYS ITS SOURCE'S RATE (CLAUDE2.md, Sample rate &
    // clocking): the box on it is set to ours - while a client streams on us
    // (live-gated: an idle endpoint clocks nothing), and unless a Core Audio
    // client has the box itself (rule A) or the hub has it. It used to wait
    // for the box to happen to run at the bus rate, so a box a program had
    // last set to 88.2 kHz never carried a route at 48 again.
    if (bh && want[0] && brate != v->rate_hz && v->claimed && HubdBoxRunAt(bhash, v->rate_hz)) {
        v->clocks_box = bhash;
        HubdBoxForKey(want, &brate, &playing, &idle, &bname, &bhash);   // as it runs now
    }
    if (v->clocks_box && (!want[0] || !bh || bhash != v->clocks_box || !v->claimed)) {
        HubdBoxRunFree(v->clocks_box);                                    // the route let go of it
        v->clocks_box = 0;
    }
    if (!want[0])                         DirectWait(v, "");
    else if (!bh)                         DirectWait(v, "the box is not here");
    else if (brate != v->rate_hz)         DirectWait(v, v->claimed ? "the box is held at another rate (a program on it, or the hub)"
                                                                       : "the box runs at another rate than the bus (no client on this endpoint yet)");
    else if (!playing)                    DirectWait(v, "the box's playback is not running here (idle, or with the hub)");
    else if (!bh->r || !atomic_load(&bh->r->in_live) || !atomic_load(&bh->r->in_settled))
                                          DirectWait(v, "the box's timeline has not settled");
    else { ok = 1; DirectWait(v, ""); }

    // THE OUTPUT SAFETY OFFSET the plug-in publishes is lead + request + 1 ms.
    // While a direct route is set up to a box at our rate, it is the BOX's
    // pipeline whether the route runs yet or not: changed at the moment the
    // route opens, it was a configuration change, which Core Audio applies by
    // restarting the client's IO - a glitch under a client that had just
    // started (measured: two StartIOs 140 ms apart, 5504 frames late).
    {
        uint32_t lead = (uint32_t)(v->rate_hz / 1000), req = lead;
        if (bh && brate == v->rate_hz && bh->r && atomic_load(&bh->r->out_lead_frames)) {
            lead = atomic_load(&bh->r->out_lead_frames);
            req  = atomic_load(&bh->r->out_request_frames);
            if (!req) req = (uint32_t)(v->rate_hz / 1000);
        }
        if (v->hal.r && (atomic_load(&v->hal.r->out_lead_frames) != lead ||
                         atomic_load(&v->hal.r->out_request_frames) != req)) {
            atomic_store(&v->hal.r->out_request_frames, req);
            atomic_store(&v->hal.r->out_lead_frames, lead);
        }
    }

    // A client streams on us and the route names an idle box: wake it.
    if (bh && v->claimed && !playing) HubdBoxKeepAwake(bhash);

    if (v->direct_hal && (v->direct_lost || !ok || bhash != v->direct_box))
        DirectLeave(v, v->direct_lost ? "the box's timeline restarted" : "the route or the box changed");
    // Waiting only for the box to wake, with no client on us yet: "not
    // settled", so a client's StartIO waits for the route (VdevWake) instead
    // of starting on the host clock and switching under its feet - a ~0.2 s
    // glitch, measured. Anything else - running, refused, a client already
    // streaming - is settled at once: nothing must be left waiting on it.
    // "Waiting for the box" = asleep, or up but its timeline not settled yet;
    // never while its playback is with the hub (that is no wait, it is a
    // refusal) or the rates differ.
    v->awaiting  = !ok && bh && brate == v->rate_hz && !v->claimed &&
                   (idle || (playing && bh->r && !(atomic_load(&bh->r->in_live) && atomic_load(&bh->r->in_settled))));
    v->await_box = v->awaiting ? bhash : 0;
    if (!v->direct_hal && ok) {
        int entered;
        pthread_mutex_lock(&g_m);
        entered = EnterDirect(v, bh->r, mach_absolute_time());
        pthread_mutex_unlock(&g_m);
        if (entered) {
            HalBoxRedirect(bh, v->hal.r, v->delta);          // our position = the box's + delta
            v->direct_hal = bh;
            v->direct_box = bhash;
            snprintf(v->direct_name, sizeof(v->direct_name), "%s", bname);
            fprintf(stderr, "hubd: %s: direct route to %s open (%d Hz, the box's clock)\n",
                    v->name_a, bname, v->rate_hz);
        }
    }
}

static void SettledMark(Vdev* v) {
    if (v->hal.r) atomic_store(&v->hal.r->in_settled, (v->awaiting && !v->direct_hal) ? 0u : 1u);
}

static Vdev* ByHash(uint32_t hash) {
    int i;
    for (i = 0; i < VDEV_MAX; i++) if (g_v[i].used && g_v[i].hash == hash) return &g_v[i];
    return NULL;
}

int VdevWake(uint32_t hash) {
    Vdev* v = ByHash(hash);
    if (!v) return 2;
    DirectTick(v);
    SettledMark(v);
    if (!v->awaiting) return 0;
    fprintf(stderr, "hubd: %s: a client starts - waking %s for its direct route\n", v->name_a, v->direct_name[0] ? v->direct_name : "the box");
    HubdBoxKeepAwake(v->await_box);
    return 1;
}

int VdevSettled(uint32_t hash) {
    Vdev* v = ByHash(hash);
    if (!v) return 1;
    // Looked at on every poll (20 ms) rather than the 1 s scan, so the route
    // opens the moment the box's timeline settles.
    DirectTick(v);
    SettledMark(v);
    return v->hal.r ? (int)atomic_load(&v->hal.r->in_settled) : 1;
}

int VdevDirectHolds(uint32_t box_hash) {
    int i;
    for (i = 0; i < VDEV_MAX; i++)
        if (g_v[i].used && g_v[i].direct_hal && g_v[i].direct_box == box_hash && g_v[i].claimed) return 1;
    return 0;
}

void VdevBoxClosing(uint32_t box_hash) {
    int i;
    for (i = 0; i < VDEV_MAX; i++)
        if (g_v[i].used && g_v[i].direct_hal && g_v[i].direct_box == box_hash) DirectLeave(&g_v[i], "the box went away");
}

// =====================================================================
// Up / down (main queue)
// =====================================================================

// The ring a rate change carries over (VdevDown -> VdevUp), so a reader keeps
// the one it has open. See VdevScan.
typedef struct VdevRing {
    EmuShm                 shm;
    EmuVirtualSharedState* view;
    EmuEvent               open_evt;
} VdevRing;

static int VdevUp(Vdev* v, const wchar_t* name, int slot, int rate, VdevRing* keep) {
    char map_name[80], evt_name[80];
    wchar_t uid[128];
    int existed = 0;
    EmuHalRegion* r;
    uint64_t base;

    memset(v, 0, sizeof(*v));
    wcsncpy_s(v->name, _countof(v->name), name, _TRUNCATE);
    v->slot    = slot;
    v->rate_hz = rate;
    _snwprintf_s(uid, _countof(uid), _TRUNCATE, L"emusbk~virtual~%ls", name);
    v->hash = EmuFnv1aHashW(uid);
    EmuWideToUtf8(uid, v->uid, sizeof(v->uid));
    EmuWideToUtf8(name, v->name_a, sizeof(v->name_a));

    // The ring the hub reads, and the event it reads as "open" (vaudio.c) -
    // carried over from before a rate change, else made.
    if (keep && keep->view) {
        v->shm      = keep->shm;
        v->view     = keep->view;
        v->open_evt = keep->open_evt;
        memset(keep, 0, sizeof(*keep));
    } else {
        EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
        if (!EmuShmCreate(&v->shm, map_name, sizeof(EmuVirtualSharedState), &existed)) {
            fprintf(stderr, "hubd: %s: no shared ring\n", v->name_a);
            return 0;
        }
        v->view = (EmuVirtualSharedState*)EmuShmMap(&v->shm, sizeof(EmuVirtualSharedState), 1);
        if (!v->view) { EmuShmClose(&v->shm); return 0; }
        if (!existed) memset(v->view, 0, sizeof(*v->view));
        EmuVirtualOpenEventNameA(name, evt_name, sizeof(evt_name));
        EmuEventCreateNamed(&v->open_evt, 1, evt_name);
    }

    // The device: a region like a box's, its timeline ours.
    if (!HalBoxOpen(&v->hal, EMU_HAL_KIND_VIRTUAL, v->hash, v->name_a, uid, L"")) {
        fprintf(stderr, "hubd: %s: no HAL region\n", v->name_a);
        EmuShmUnmap(&v->shm); EmuShmClose(&v->shm); EmuEventClose(&v->open_evt);
        return 0;
    }
    r = v->hal.r;
    HalDirSet(&v->hal, v->hash, 1);                       // the test hosts' path too (EMU_HAL_DIR_MAX shared with boxes)
    base = EmuHalTimelineReset(r);
    v->in_pos = v->out_pos = base;
    v->base     = (double)base;
    v->rate_eff = (double)rate;
    v->t0       = mach_absolute_time();
    atomic_store(&r->out_fill_pos, base);
    atomic_store(&r->rate_hz, (uint32_t)rate);
    atomic_store(&r->in_channels, 2);
    atomic_store(&r->out_channels, 2);
    // hubd takes output one tick past "now", a tick at a time: the plug-in's
    // output safety offset is lead + one request + 1 ms = 3 ms, its input
    // one 2 ms (a tick's frames land at once, then 1 ms of wake jitter).
    atomic_store(&r->out_lead_frames, (uint32_t)(rate / 1000));
    atomic_store(&r->out_request_frames, (uint32_t)(rate / 1000));
    atomic_store(&r->in_settled, 1);
    EmuHalClockPublish(r, base, v->t0);
    atomic_store(&r->in_live, 1);
    atomic_store(&r->out_live, 1);

    if (!g_th_up) {
        if (g_tb.denom == 0) mach_timebase_info(&g_tb);
        g_th_up = pthread_create(&g_th, NULL, Thread, NULL) == 0;
        if (!g_th_up) fprintf(stderr, "hubd: virtual clock: no thread\n");
    }
    pthread_mutex_lock(&g_m);
    v->used = 1;
    pthread_mutex_unlock(&g_m);
    fprintf(stderr, "hubd: %s (virtual, slot %d) up: %d Hz, 2 in / 2 out, uid %s\n",
            v->name_a, slot, rate, v->uid);
    SourceTick(v);
    return 1;
}

// `keep` (a rate change): the ring and its open event are handed over, not
// closed - released as a client stopping would release them.
static void VdevDown(Vdev* v, VdevRing* keep) {
    if (v->direct_hal) DirectLeave(v, "the virtual went away");   // the box stops reading our ring first
    pthread_mutex_lock(&g_m);
    v->used = 0;                                  // the thread no longer ticks it
    pthread_mutex_unlock(&g_m);
    SourceDetach(v);
    if (keep && v->view) {
        UpdateClaim(v, 0);
        keep->shm      = v->shm;
        keep->view     = v->view;
        keep->open_evt = v->open_evt;
        v->view = NULL;
    } else {
        if (v->view) { UpdateClaim(v, 0); EmuShmUnmap(&v->shm); v->view = NULL; }
        EmuShmClose(&v->shm);
        EmuEventClose(&v->open_evt);
    }
    HalDirSet(&v->hal, v->hash, 0);
    HalBoxClose(&v->hal);
    fprintf(stderr, "hubd: %s (virtual) down\n", v->name_a);
}

// The bus rate the mixer runs at, from the setting the hub reads.
static int BusRate(void) {
    DWORD r = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, L"Software\\emusbk\\Mixer", L"Rate", &r) && EmuRateId((int)r) >= 0)
        return (int)r;
    return 48000;
}

// The rate this virtual must run at as a DESTINATION, 0 = none (free): the
// bus's when the mixer's output feeds it, a box's or another virtual's when
// that routes straight into it.
static int SinkRate(const wchar_t* name, int bus) {
    EmuSettingsKey h;
    wchar_t sub[96], vin[96];
    unsigned i;
    int rate = 0;
    _snwprintf_s(vin, _countof(vin), _TRUNCATE, L"vin_%ls", name);
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, L"Software\\emusbk\\Routing", &h)) return 0;
    for (i = 0; !rate && EmuSettingsEnumSubkey(&h, i, sub, _countof(sub)); i++) {
        wchar_t key[200];
        DWORD on = 0;
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"Software\\emusbk\\Routing\\%ls", sub);
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, vin, &on) || on != 1) continue;
        if (wcscmp(sub, L"MixerOut") == 0) {
            rate = bus;
        } else if (wcsncmp(sub, L"hw_", 3) == 0) {
            int br = 0, pl = 0, id = 0;
            const char* bn = "";
            uint32_t bh = 0;
            if (HubdBoxForKey(sub, &br, &pl, &id, &bn, &bh) && br > 0) rate = br;
        } else {
            int k;
            for (k = 0; k < VDEV_MAX; k++)
                if (g_v[k].used && wcscmp(g_v[k].name, sub) == 0) rate = g_v[k].rate_hz;
        }
    }
    EmuSettingsClose(&h);
    return rate;
}

// A Core Audio client asks virtual `hash` for `rate` (the plug-in forwards
// kAudioDevicePropertyNominalSampleRate): its own rate from now on, applied
// by the next VdevScan. 0 = taken, 2 = refused (something routes into it at
// another rate), 3 = no such virtual.
int VdevSetRate(uint32_t hash, int rate) {
    int i;
    for (i = 0; i < VDEV_MAX; i++) {
        Vdev* v = &g_v[i];
        int sink;
        if (!v->used || v->hash != hash) continue;
        if (rate == v->rate_hz) return 0;
        sink = SinkRate(v->name, BusRate());
        if (sink && sink != rate) return 2;
        g_own_rate[i] = rate;
        fprintf(stderr, "hubd: %s: a Core Audio client asked for %d Hz\n", v->name_a, rate);
        return 0;
    }
    return 3;
}

int VdevScan(void) {
    const int bus = BusRate();
    int i, changed = 0;
    for (i = 0; i < VDEV_MAX; i++) {
        wchar_t key[80], name[80] = L"";
        DWORD kind = EMU_SLOT_VIRTUAL;
        Vdev* v = &g_v[i];
        _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", i);
        EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", name, _countof(name));
        EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &kind);
        if (name[0] && kind == EMU_SLOT_VIRTUAL) {
            // Its rate: a source's own, or a destination's source's
            // (SinkRate); a new rate is a new timeline, a renamed slot a new
            // endpoint (its ring is keyed by name, its rate chosen anew).
            //
            // A NEW RATE KEEPS THE RING. Closing it unlinked the segment and
            // the new one was made under the same name, but the mixer's member
            // still held the old mapping - matched by name and ring, so
            // "carried" - and read a ring nobody wrote: the strip silent
            // after a program set the virtual's rate (a player in exclusive mode,
            // a 44.1 kHz track) until a re-tick opened it again. On Windows
            // the section outlives a rate change; the ring carries its rate
            // (EmuRingPublishOwner) and the mixer follows it per pull.
            VdevRing keep;
            int rate;
            memset(&keep, 0, sizeof(keep));
            if (v->used && wcscmp(v->name, name) != 0) { VdevDown(v, NULL); g_own_rate[i] = 0; changed = 1; }
            rate = SinkRate(name, bus);
            if (!rate) rate = g_own_rate[i] ? g_own_rate[i] : bus;
            if (v->used && v->rate_hz != rate) {
                fprintf(stderr, "hubd: %ls: %d Hz -> %d Hz\n", name, v->rate_hz, rate);
                VdevDown(v, &keep);
                changed = 1;
            }
            if (!v->used && VdevUp(v, name, i, rate, &keep)) { if (!g_own_rate[i]) g_own_rate[i] = rate; changed = 1; }
            if (keep.view) {                       // the up failed: let it go
                EmuShmUnmap(&keep.shm); EmuShmClose(&keep.shm); EmuEventClose(&keep.open_evt);
            }
            if (v->used) { SourceTick(v); DirectTick(v); SettledMark(v); }
        } else if (v->used) {
            VdevDown(v, NULL);
            changed = 1;
        }
    }
    return changed;
}

// =====================================================================
// The XPC answers, stats, shutdown (main queue)
// =====================================================================

int VdevList(HubdXpcBox* out, int cap) {
    int i, n = 0;
    for (i = 0; i < VDEV_MAX && n < cap; i++) {
        const Vdev* v = &g_v[i];
        if (!v->used || !v->hal.r) continue;
        memset(&out[n], 0, sizeof(out[n]));
        out[n].hash    = v->hash;
        out[n].created = v->hal.r->created;
        snprintf(out[n].name, sizeof(out[n].name), "%s", v->name_a);
        snprintf(out[n].uid, sizeof(out[n].uid), "%s", v->uid);
        n++;
    }
    return n;
}

int VdevRegion(uint32_t hash, int* fd, uint64_t* size, uint64_t* created) {
    int i;
    for (i = 0; i < VDEV_MAX; i++) {
        const Vdev* v = &g_v[i];
        if (!v->used || !v->hal.r || v->hash != hash || v->hal.map.fdp <= 0) continue;
        *fd      = v->hal.map.fdp - 1;
        *size    = sizeof(EmuHalRegion);
        *created = v->hal.r->created;
        return 1;
    }
    return 0;
}

int VdevRate(uint32_t hash) {
    int i;
    for (i = 0; i < VDEV_MAX; i++) if (g_v[i].used && g_v[i].hash == hash) return g_v[i].rate_hz;
    return 0;
}

void VdevStats(void) {
    int i;
    for (i = 0; i < VDEV_MAX; i++) {
        const Vdev* v = &g_v[i];
        const EmuHalRegion* r = v->hal.r;
        if (!v->used || !r) continue;
        const EmuVirtualSharedState* sv = v->src_view;
        fprintf(stderr, "hubd: %-11s virtual %d Hz %s%s%s | in <- %ls (%s %d Hz wpos %lu): starves=%llu silent=%llu "
                        "servo backlog %.0f/%.0f %+d ppm%s | "
                        "out: frames=%llu missing=%llu | client pid=%u in_missing=%llu out_late=%llu | ticks=%llu stalls=%llu\n",
                v->name_a, v->rate_hz, v->claimed ? "STREAMING" : "idle",
                v->direct_hal ? ", direct -> " : "", v->direct_hal ? v->direct_name : "",
                v->src_name[0] ? v->src_name : L"(nothing)",
                sv ? (sv->streaming ? "streaming" : "stopped") : "unmapped",
                sv ? EmuReadRate(sv->sample_rate) : 0, sv ? (unsigned long)sv->ring_wpos : 0ul,
                v->in_starves, v->in_silent, v->srv_ema, v->srv_cushion, v->srv_ppm, v->srv_sat ? " SATURATED" : "",
                (unsigned long long)atomic_load(&r->out_frames), (unsigned long long)atomic_load(&r->out_missing),
                (unsigned)atomic_load(&r->client_pid),
                (unsigned long long)atomic_load(&r->client_in_missing),
                (unsigned long long)atomic_load(&r->client_out_late),
                v->ticks, v->stalls);
    }
}

void VdevShutdown(void) {
    int i;
    for (i = 0; i < VDEV_MAX; i++) if (g_v[i].used) VdevDown(&g_v[i], NULL);
}
