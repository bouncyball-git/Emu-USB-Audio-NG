// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// adev.c - the emusbk aggregates as Core Audio devices; see adev.h.

#include "adev.h"
#include "hal_box.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_limits.h"
#include "../../engine/emusbk_settings.h"
#include "../../hub/emusbk_ring_io.h"
#include "../../hub/emusbk_aggregate_cfg.h"
#include "../../engine/emusbk_box_settings.h"
#include "../../engine/emusbk_engine_settings.h"
#include "../../engine/emusbk_devname.h"
#include "../shared/emusbk_latency.h"

#define TICK_NS          1000000ull     // while held: every millisecond, as a virtual
#define IDLE_TICK_NS     20000000ull    // while nobody holds any: 50 a second
#define CLIENT_STALE_MS  250ull         // a client's IO older than this is not streaming
#define HOLD_GRACE_MS    3000ull        // ...and the hold goes this long after it stopped
#define CLOCK_STALE_MS   100ull         // the master's count stopped: back to the host clock
#define STALL_MS         100ull
#define SCRATCH_FRAMES   512u
#define NPAIR            EMU_AGG_MAX_PAIRS
#define NCH              (NPAIR * 2)

typedef struct AdevPair {
    wchar_t ring[100];                      // "<name>#<pair>"
    // What the device plays: the hub plays it to the member.
    EmuShm                 out_shm;
    EmuVirtualSharedState* out;
    // The pair's stats block: in_* ours, out_* the hub's (out_muted, out_realign).
    EmuShm                 st_shm;
    struct EmuAggPairStats*       st;
    // The hub's aligned capture (main queue maps it, the thread reads it, g_m).
    EmuShm                       in_shm;
    const EmuVirtualSharedState* in;
    unsigned long rpos;
    int           placed, starved;
    LONG          realign;
    unsigned long long starves, silent;
    // The software clock's input trim (FillInputs): this pair's ages summed.
    double        trim_sum;
    long          trim_n;
    int           trim_due;     // placed since the trim began: the trim may move it
    // The hold on the master (hardware sync, after the trim): the difference
    // between this pair's age and the master's, summed over a short window.
    double        hold_sum;
    long          hold_n;
    // The pair's "open" event: the hub plays a pair only while ITS event
    // exists (HubAggPairRate), and reads pair 0's as "a host holds it".
    EmuEvent      open_evt;
} AdevPair;

typedef struct Adev {
    int       used;
    wchar_t   name[80];
    char      name_a[64];
    int       slot, rate_hz, n;
    wchar_t   members[512];             // the Members value the device was built on
    uint32_t  member_hash[NPAIR];       // each member's hw_ hash, in channel order
    uint32_t  hash;                     // FNV-1a of the UID "emusbk~aggregate~<name>"
    char      uid[128];
    HalBox    hal;                      // its region, kind AGGREGATE
    AdevPair  p[NPAIR];

    // ---- the hold (main queue; `held` read by the thread)
    int       held;
    // A client's start waits for the master's clock (hardware sync), so it
    // never starts on the host's and jumps (AdevSettled): since when.
    int       awaiting;
    uint64_t  await_since;

    // ---- the master's clock, counted by the hub (EmuAggClock): ours to create
    EmuShm        clk_shm;
    EmuAggClock*  clk;

    // ---- the software clock's input trim after a placement (the thread's)
    uint64_t  trim_since;               // mach time of the last placement, 0 = none due
    // ---- the hold on the master after it (hardware sync): until when, and
    //      the current window's start
    uint64_t  hold_until, hold_win;
    // ---- the timeline (the thread's)
    uint64_t  t0;
    double    base;
    uint64_t  in_pos, out_pos;
    int       hw;                       // following the master's count
    int64_t   delta;                    // our position = the count + delta
    uint64_t  clk_total;                // the count, unwrapped
    LONG      clk_last;
    uint64_t  clk_host;                 // mach time of the latest count
    _Atomic uint64_t last_client;       // mach time a client's IO was last fresh
    uint64_t  last_target;              // "now" on the timeline at the last tick
    // The clock master's pair, -1 = none (software): MasterPair's answer,
    // worked out on the main queue (AdevUp, every AdevScan) - it reads the
    // settings, which the 1 ms thread's hold must not do every tick.
    _Atomic int master_k;

    unsigned long long ticks, stalls, out_frames, clock_changes;
} Adev;

static Adev                      g_a[ADEV_MAX];
static pthread_mutex_t           g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_t                 g_th;
static int                       g_th_up;
static mach_timebase_info_data_t g_tb;

static uint64_t NsToTicks(uint64_t ns) { return (uint64_t)((__uint128_t)ns * g_tb.denom / g_tb.numer); }
static uint64_t TicksToNs(uint64_t t)  { return (uint64_t)((__uint128_t)t * g_tb.numer / g_tb.denom); }
static uint64_t FramesIn(uint64_t ticks, int rate) {
    return (uint64_t)((__uint128_t)TicksToNs(ticks) * (uint64_t)rate / 1000000000ull);
}

// =====================================================================
// The clock
// =====================================================================

// The host clock's line: `base` at `t0`, the nominal rate.
static uint64_t PosAt(const Adev* v, uint64_t host) {
    if (host <= v->t0) return (uint64_t)v->base;
    return (uint64_t)(v->base + (double)TicksToNs(host - v->t0) * (double)v->rate_hz / 1e9);
}
static uint64_t HostAt(const Adev* v, uint64_t pos) {
    const double ns = ((double)pos - v->base) * 1e9 / (double)v->rate_hz;
    return ns >= 0 ? v->t0 + NsToTicks((uint64_t)ns) : v->t0 - NsToTicks((uint64_t)-ns);
}

// A new timeline: the plug-in re-seeds on the new generation; every input
// pair is placed again on it.
static uint64_t NewTimeline(Adev* v) {
    EmuHalRegion* r = v->hal.r;
    const uint64_t base = EmuHalTimelineReset(r);
    int k;
    v->in_pos = v->out_pos = base;
    atomic_store(&r->out_fill_pos, base);
    for (k = 0; k < v->n; k++) v->p[k].placed = 0;
    v->clock_changes++;
    return base;
}

// A client is running on the timeline: a change of clock must CONTINUE it,
// not start a new one - a new generation is a discontinuity in every
// program (measured: one when the master was switched off, one when it came
// back). Before a client runs (a start waiting for the master), a new
// timeline costs nothing.
static int ClientOn(const Adev* v) {
    return v->hal.r && atomic_load(&v->hal.r->client_pid) && atomic_load(&v->hal.r->in_settled) && v->last_target;
}

// Every input pair placed again: the clock under them changed.
static void Replace(Adev* v) {
    int k;
    for (k = 0; k < v->n; k++) v->p[k].placed = 0;
    v->clock_changes++;
}

static void HostClock(Adev* v, uint64_t now) {
    if (ClientOn(v)) {
        // On from where the master's count left it, at the nominal rate: the
        // Windows endpoint's timer taking over (the master gone, silent).
        v->base = (double)v->last_target;
        Replace(v);
    } else {
        v->base = (double)NewTimeline(v);
    }
    v->t0 = now;
    v->hw = 0;
    EmuHalClockPublish(v->hal.r, (uint64_t)v->base, now);
}

// The hub's latest count of the master's frames, read twice to be sure the
// pair belongs together (it writes the instant, then adds the frames).
static int ClockRead(const Adev* v, LONG* frames, uint64_t* host) {
    int i;
    if (!v->clk || !InterlockedCompareExchange(&v->clk->live, 0, 0) ||
        InterlockedCompareExchange(&v->clk->rate, 0, 0) != v->rate_hz) return 0;
    for (i = 0; i < 4; i++) {
        const LONGLONG q1 = InterlockedCompareExchange64(&v->clk->qpc, 0, 0);
        const LONG     f1 = InterlockedCompareExchange(&v->clk->frames, 0, 0);
        const LONGLONG q2 = InterlockedCompareExchange64(&v->clk->qpc, 0, 0);
        const LONG     f2 = InterlockedCompareExchange(&v->clk->frames, 0, 0);
        if (q1 == q2 && f1 == f2 && q1 > 0) {
            *frames = f1;
            *host   = NsToTicks((uint64_t)q1);           // the hub's QPC is mach time in ns
            return 1;
        }
    }
    return 0;
}

// Onto the master's count: a new timeline whose positions are the count +
// delta, its anchors the count's instants.
static void MasterClock(Adev* v, uint64_t now, LONG f, uint64_t host) {
    // Continuing (a client runs): the count joins the line where it stands.
    const uint64_t base = ClientOn(v) ? (Replace(v), v->last_target) : NewTimeline(v);
    v->clk_last  = f;
    v->clk_total = 0;
    v->clk_host  = host;
    v->delta     = (int64_t)base - (int64_t)(now > host ? FramesIn(now - host, v->rate_hz) : 0);
    v->hw        = 1;
    EmuHalClockPublish(v->hal.r, (uint64_t)v->delta, host);
    atomic_store(&v->hal.r->in_settled, 1);      // a start that waited for this one goes now
}

// "Now" on the timeline, the clock chosen and its anchor published.
static uint64_t ClockTick(Adev* v, uint64_t now) {
    LONG f = 0;
    uint64_t host = 0;
    const int have = v->held && ClockRead(v, &f, &host) &&
                     (now <= host || TicksToNs(now - host) < CLOCK_STALE_MS * 1000000ull);
    if (have && !v->hw) {
        MasterClock(v, now, f, host);
        fprintf(stderr, "hubd: %s: on the clock master's crystal (hardware sync)\n", v->name_a);
    } else if (!have && v->hw) {
        HostClock(v, now);
        fprintf(stderr, "hubd: %s: on the host clock (software)\n", v->name_a);
    }
    if (v->hw) {
        if (f != v->clk_last) {
            v->clk_total += (uint32_t)(f - v->clk_last);
            v->clk_last   = f;
            v->clk_host   = host;
            EmuHalClockPublish(v->hal.r, (uint64_t)((int64_t)v->clk_total + v->delta), host);
        }
        v->last_target = (uint64_t)((int64_t)v->clk_total + v->delta) +
                         (now > v->clk_host ? FramesIn(now - v->clk_host, v->rate_hz) : 0);
        return v->last_target;
    }
    {
        const uint64_t t = PosAt(v, now);
        EmuHalClockPublish(v->hal.r, t, HostAt(v, t));
        v->last_target = t;
        return t;
    }
}

// =====================================================================
// The thread
// =====================================================================

static LONG ToI32(float x) {
    if (x >= 1.0f)  return 0x7FFFFFFF;
    if (x <= -1.0f) return (LONG)0x80000000;
    return (LONG)(x * 2147483648.0f);
}

// The input frames [in_pos, in_pos + n): each pair from the hub's aligned
// ring, the contract's age behind its head (EmuAggInputAge), the head's
// phase from its commit stamp so the pairs line up in TIME, not only in
// frames. The age read back goes to the stats block: on the software clock
// the hub's converter for the pair holds it there.
#define HOLD_MS      5000ull      // Windows' kAggAlignMs
#define HOLD_WIN_MS  250ull
#define TRIM_SKIP_MS 300ull       // Windows' kAggTrimSkipMs / HUB_AGG_PLACE_SKIP_MS
#define TRIM_AVG_MS  1000ull      // kAggTrimAvgMs / HUB_AGG_PLACE_AVG_MS


// The trim's end: EVERY pair's cursor moved once by its mean age minus the
// target - the Windows input TRIM on the software clock, and on hardware
// sync its locked start trim, which moves the MASTER too (2026-12-01): held
// only on the master's age, the slaves were aligned but the master's own
// age - where its placement happened to land, 175 frames one start, 340 the
// next - set the round trip, which moved by up to 1.3 ms from one stream
// restart to the next (96 kHz, measured). One crystal: every pair on one
// target age is every pair aligned AND the same latency every start.
static void TrimApply(Adev* v, unsigned long age) {
    int k;
    for (k = 0; k < v->n; k++) {
        AdevPair* p = &v->p[k];
        double mean;
        long adj;
        // ONLY THE PAIRS PLACED SINCE THE TRIM BEGAN (2026-12-01): a member
        // that rejoins mid-session starts a trim, and it moved every pair -
        // the master's input +4 then +3 frames at two rejoins, the round
        // trip 823 -> 819 -> 816 (measured). Windows' start trim is read
        // once and is "NOT A TRACKER": a returning member never moves the
        // ones still playing.
        if (!p->placed || !p->trim_due || p->trim_n <= 0) { p->trim_due = 0; continue; }
        p->trim_due = 0;
        mean = p->trim_sum / (double)p->trim_n;
        adj  = (long)(mean - (double)age + (mean >= (double)age ? 0.5 : -0.5));
        if (adj > 2 || adj < -2) {                 // any real offset moves (Windows' ttol)
            p->rpos += (unsigned long)adj;
            fprintf(stderr, "hubd: %s pair %d input TRIM: age %.0f -> target %lu, cursor %+ld (n=%ld)\n",
                    v->name_a, k, mean, age, adj, p->trim_n);
        }
    }
    v->trim_since = 0;
    // Hardware-synced, the slaves are then HELD ON THE MASTER for a while.
    if (v->hw) {
        const uint64_t now = mach_absolute_time();
        v->hold_until = now + (uint64_t)((double)HOLD_MS * 1e6 * g_tb.denom / g_tb.numer);
        v->hold_win   = now;
        for (k = 0; k < v->n; k++) { v->p[k].hold_sum = 0; v->p[k].hold_n = 0; }
    }
}

// THE SLAVES ON THE MASTER, FOR HOLD_MS AFTER THE TRIM (Windows'
// kAggAlignMs, 2026-10-22): a session started just after a rate change meets
// a slave still re-locking to the master's new rate, and within its first
// seconds its ring steps by 50-90 frames against the master's and stays there
// (measured on the Mac too: +87 and +44 frames at 48 kHz, after 44.1). Each
// pair's age is noisy, but the DIFFERENCE between two pairs' ages read at one
// instant is steady; so each window of HOLD_WIN_MS, a slave whose mean
// difference from the master is past a quarter transfer is moved onto it.
// Main queue only (it reads the settings): the thread reads v->master_k.
static int MasterPair(const Adev* v) {
    wchar_t m[64] = L"";
    int k;
    if (!EmuAggregateClockMaster(v->name, v->rate_hz, m, 64)) return -1;
    if (wcsncmp(m, L"hw_", 3) != 0) return -1;            // no master stored: nothing to parse
    {
        const uint32_t mh = (uint32_t)wcstoul(m + 3, NULL, 16);
        for (k = 0; k < v->n; k++) if (v->member_hash[k] == mh) return k;
    }
    return -1;
}

static void HoldTick(Adev* v, const long* ages, const int* have, unsigned long per) {
    const uint64_t now = mach_absolute_time();
    const int mi = atomic_load_explicit(&v->master_k, memory_order_relaxed);
    int k;
    if (now >= v->hold_until || mi < 0 || mi >= v->n || !have[mi]) { if (now >= v->hold_until) v->hold_until = 0; return; }
    for (k = 0; k < v->n; k++) {
        if (k == mi || !have[k]) continue;
        v->p[k].hold_sum += (double)(ages[k] - ages[mi]);
        v->p[k].hold_n++;
    }
    if (TicksToNs(now - v->hold_win) / 1000000ull < HOLD_WIN_MS) return;
    for (k = 0; k < v->n; k++) {
        AdevPair* p = &v->p[k];
        if (k == mi || p->hold_n < 50) { p->hold_sum = 0; p->hold_n = 0; continue; }
        {
            const double d = p->hold_sum / (double)p->hold_n;
            const long adj = (long)(d + (d >= 0 ? 0.5 : -0.5));
            if (labs(adj) > (long)(per / 4) && labs(adj) <= (long)(per * 3)) {
                p->rpos += (unsigned long)adj;            // its age onto the master's
                fprintf(stderr, "hubd: %s pair %d held on the master: %+ld frames\n", v->name_a, k, adj);
            }
        }
        p->hold_sum = 0;
        p->hold_n = 0;
    }
    v->hold_win = now;
}

static void FillInputs(Adev* v, float* out, uint32_t n, uint32_t per) {
    LONG tmp[SCRATCH_FRAMES * 2];
    const unsigned long age = EmuAggInputAge(v->hw, v->rate_hz, per);
    const uint32_t ch = (uint32_t)v->n * 2;
    LARGE_INTEGER q;
    int k;
    uint32_t i;
    long ages[NPAIR];
    int  aged[NPAIR];
    QueryPerformanceCounter(&q);
    memset(out, 0, (size_t)n * ch * sizeof(float));
    memset(aged, 0, sizeof(aged));
    for (k = 0; k < v->n; k++) {
        AdevPair* p = &v->p[k];
        const EmuVirtualSharedState* in = p->in;
        LONGLONG stamp = 0;
        unsigned long hper = 0, w, avail;
        long have = 0;
        int gate;
        if (!v->held || !in || !in->streaming) { p->placed = 0; p->silent += n; continue; }
        if (p->st) {
            // MUTED (no master's clock): silence, and placed again once it plays.
            if (InterlockedCompareExchange(&p->st->out_muted, 0, 0)) { p->placed = 0; p->silent += n; continue; }
            // Hardware sync RETURNED mid-session: every pair placed afresh.
            {
                const LONG g = InterlockedCompareExchange(&p->st->out_realign, 0, 0);
                if (g != p->realign) { p->realign = g; p->placed = 0; }
            }
        }
        w = EmuRingReadHead(in, &stamp, &hper);
        if (!p->placed) {
            const unsigned long ph = EmuRingPhaseFrames(q.QuadPart, 1000000000LL, stamp, hper, v->rate_hz);
            unsigned long back = age + n;
            if (ph < back) back -= ph; else back = n;        // never ahead of the head
            p->rpos    = w - back;
            p->placed  = 1;
            p->starved = 0;
            p->trim_due = 1;
            // Every pair's trim starts over: a placement moves what the
            // others are measured against (Windows CapturePlace).
            {
                int j;
                v->trim_since = mach_absolute_time();
                for (j = 0; j < v->n; j++) { v->p[j].trim_sum = 0; v->p[j].trim_n = 0; }
            }
        }
        avail = w - p->rpos;
        if (avail > EMU_VRING_FRAMES / 2) { p->placed = 0; p->silent += n; continue; }   // lapped: next tick
        gate = EmuRingGate(&p->starved, avail, n, age);
        if (gate < 0) p->starves++;
        if (gate > 0) have = (long)n; else p->silent += n;
        EmuRingTakeI32(in, &p->rpos, tmp, (long)n, have);
        // THE SOFTWARE CLOCK'S INPUTS START ON TARGET (Windows FillInputs,
        // 2026-10-22): every pair is placed at the target together, but each
        // box's capture is still settling its first transfers, and the pairs'
        // ages - which the recorded tracks follow - sat apart until the hub's
        // timid input servo walked them together (measured on the Mac:
        // 0404 (2) 5.7 ms behind 0404 (1) at 96 kHz). So each pair's age is
        // averaged over TRIM_AVG_MS after a TRIM_SKIP_MS settle, and its
        // cursor moves ONCE by mean - target: the pairs together, and on the
        // latency the program was told. Hardware-synced the shared crystal
        // holds them, and nothing moves.
        if (have && hper) {
            // This pair's age now, for the hold on the master.
            const unsigned long ph = EmuRingPhaseFrames(q.QuadPart, 1000000000LL, stamp, hper, v->rate_hz);
            if (ph < 2ul * hper) { ages[k] = (long)(w + ph - p->rpos); aged[k] = 1; }
        }
        if (v->trim_since && have) {
            const uint64_t el = TicksToNs(mach_absolute_time() - v->trim_since) / 1000000ull;
            const unsigned long ph = EmuRingPhaseFrames(q.QuadPart, 1000000000LL, stamp, hper, v->rate_hz);
            if (el >= TRIM_SKIP_MS && hper && ph < 2ul * hper) {
                p->trim_sum += (double)(long)(w + ph - p->rpos);
                p->trim_n++;
            }
        }
        // THE AGE THE HUB HOLDS IS THE PHASE-AWARE ONE (2026-12-01), as
        // Windows publishes it (head + phase - cursor, live only when the
        // phase can be read): the hub's input converter holds `in_age` at
        // the target this endpoint placed and trimmed on. Published without
        // the phase, it read ~50 frames under the trimmed age, and the
        // converter spent every software-clock session pulling the input
        // that much later - the round trip rose 1674 -> 1723 frames over
        // 16 s at +71 ppm, and back-to-back sessions crept on (measured).
        if (p->st) {
            const unsigned long ph = (have && hper)
                ? EmuRingPhaseFrames(q.QuadPart, 1000000000LL, stamp, hper, v->rate_hz) : ~0ul;
            if (ph < 2ul * hper) {
                InterlockedExchange(&p->st->in_age, (LONG)(w + ph - p->rpos));
                InterlockedExchange(&p->st->in_live, 1);
            } else {
                InterlockedExchange(&p->st->in_age, 0);
                InterlockedExchange(&p->st->in_live, 0);
            }
        }
        if (!have) continue;
        for (i = 0; i < n; i++) {
            out[(size_t)i * ch + (size_t)k * 2]     = (float)tmp[i * 2]     * (1.0f / 2147483648.0f);
            out[(size_t)i * ch + (size_t)k * 2 + 1] = (float)tmp[i * 2 + 1] * (1.0f / 2147483648.0f);
        }
    }
    if (v->trim_since &&
        TicksToNs(mach_absolute_time() - v->trim_since) / 1000000ull >= TRIM_SKIP_MS + TRIM_AVG_MS)
        TrimApply(v, age);
    else if (v->hw && v->hold_until)
        HoldTick(v, ages, aged, per);
}

// One aggregate's tick. 1 if it is held (the clock should tick fast).
static int Tick(Adev* v, uint64_t now) {
    EmuHalRegion* r = v->hal.r;
    float  f[SCRATCH_FRAMES * NCH];
    LONG   s[SCRATCH_FRAMES * 2];
    const uint32_t per = (uint32_t)(v->rate_hz / 1000);
    const uint32_t ch  = (uint32_t)v->n * 2;
    uint64_t target, end, cb;
    uint32_t pid;

    if (!r) return 0;
    v->ticks++;
    target = ClockTick(v, now);
    if (target > v->in_pos + (uint64_t)v->rate_hz * STALL_MS / 1000ull) {
        v->stalls++;
        v->in_pos = target;
        if (v->out_pos < target) v->out_pos = target;
    }
    atomic_store_explicit(&r->heartbeat, now, memory_order_relaxed);

    pid = atomic_load_explicit(&r->client_pid, memory_order_relaxed);
    cb  = atomic_load_explicit(&r->client_heartbeat, memory_order_relaxed);
    if (pid != 0 && cb != 0 && (now <= cb || TicksToNs(now - cb) < CLIENT_STALE_MS * 1000000ull))
        atomic_store_explicit(&v->last_client, now, memory_order_relaxed);

    while (v->in_pos < target) {
        uint32_t n = (uint32_t)(target - v->in_pos);
        if (n > SCRATCH_FRAMES) n = SCRATCH_FRAMES;
        FillInputs(v, f, n, per);
        EmuHalRingWrite(&r->capture, v->in_pos, f, n, ch);
        v->in_pos += n;
        atomic_fetch_add_explicit(&r->in_frames, n, memory_order_relaxed);
    }

    // The output up to "now" + one tick, each pair to its ring - while held
    // (the hub plays them only then), and silence with it when the client
    // has not written (the hub keeps every member fed through the grace).
    //
    // IN WHOLE PERIODS OF `per` FRAMES, EACH STAMPED WITH ITS OWN INSTANT -
    // as a paced ASIO host commits (2026-12-01). The hub reads a commit of
    // another size, or stamps more than three periods apart, as a NEW
    // SESSION (HubDestFill: `fresh`) and places the member again. Committed
    // a tick's worth at a time - 47, 48 or 49 frames with the timer's
    // jitter, 44 or 45 always at 44.1 kHz - every fill looked like a new
    // session: the members were placed again and again, the averaged output
    // trim (HUB_AGG_PLACE_*, "place TRIM") never completed, and on the
    // software clock each box kept the output depth its first transfers left
    // it - measured 5.7 ms between two boxes at 96 kHz. A period's stamp is
    // the instant its last frame belongs to, from the timeline (`target` is
    // now), not the moment it happened to be written.
    //
    // THE INSTANT OF ITS FIRST FRAME, not its last (2026-12-01). This
    // endpoint takes output a tick ahead, so a period's END lies in the
    // future; the hub's placement reads its phase as "now minus the newest
    // stamp" and clamps a future stamp to 0 - so a start landed on phase 0,
    // or on a real phase when it happened to read just after the stamp
    // passed: the round trip took one of two values a period apart (96 kHz:
    // 1542 or 1628 frames, measured). A period's start is now or just past,
    // so the phase is continuous and every start lands alike.
    //
    // HARDWARE-SYNCED, IN STEP WITH THE MASTER'S TRANSFERS (2026-12-01): the
    // periods are committed against the master's played count as it stood
    // at its latest transfer - not against "now" extrapolated on the host
    // clock - and stamped with that transfer's instant, as the Windows
    // endpoint fires a host period per period of frames the master played.
    // On this endpoint's own 1 ms timer the commits slid against the
    // master's transfers, and the hub's placement, which lands on a
    // transfer, took a different one each start: the round trip moved by
    // ~0.6 ms from one stream restart to the next at every rate (measured).
    {
        const uint64_t base = v->hw ? (uint64_t)((int64_t)v->clk_total + v->delta) : target;
        const uint64_t t_at = v->hw ? v->clk_host : now;
    end = base + per;
    while (v->out_pos + per <= end) {
        const uint32_t n = per;
        const int64_t  ahead = (int64_t)v->out_pos - (int64_t)base;
        const LONGLONG stamp = (LONGLONG)TicksToNs(t_at) + (LONGLONG)(ahead * 1000000000LL / v->rate_hz);
        uint32_t i;
        int k;
        EmuHalRingRead(&r->play, v->out_pos, f, n, ch);
        v->out_pos += n;
        atomic_store_explicit(&r->out_fill_pos, v->out_pos, memory_order_relaxed);
        if (v->held) {
            for (k = 0; k < v->n; k++) {
                if (!v->p[k].out) continue;
                for (i = 0; i < n; i++) {
                    s[i * 2]     = ToI32(f[(size_t)i * ch + (size_t)k * 2]);
                    s[i * 2 + 1] = ToI32(f[(size_t)i * ch + (size_t)k * 2 + 1]);
                }
                EmuRingWriteI32At(v->p[k].out, s, n, stamp > 0 ? stamp : 1);
            }
        }
        v->out_frames += n;
    }
    }
    atomic_store_explicit(&r->out_frames, v->out_frames, memory_order_relaxed);
    return v->held;
}

static void* Thread(void* arg) {
    thread_time_constraint_policy_data_t p;
    uint64_t next;
    (void)arg;
    pthread_setname_np("emusbk aggregate clock");
    p.period      = (uint32_t)NsToTicks(TICK_NS);
    p.computation = (uint32_t)NsToTicks(TICK_NS / 5);
    p.constraint  = (uint32_t)NsToTicks(TICK_NS / 2);
    p.preemptible = 1;
    if (thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                          (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS)
        fprintf(stderr, "hubd: aggregate clock: no time-constraint policy - runs at normal priority\n");
    next = mach_absolute_time();
    for (;;) {
        const uint64_t now = mach_absolute_time();
        int i, busy = 0;
        if (pthread_mutex_trylock(&g_m) == 0) {
            for (i = 0; i < ADEV_MAX; i++) if (g_a[i].used && Tick(&g_a[i], now)) busy = 1;
            pthread_mutex_unlock(&g_m);
        } else {
            busy = 1;
        }
        next += NsToTicks(busy ? TICK_NS : IDLE_TICK_NS);
        if (next < now) next = now + NsToTicks(TICK_NS);
        mach_wait_until(next);
    }
    return NULL;
}

// =====================================================================
// The hold (main queue)
// =====================================================================

static void Hold(Adev* v) {
    char evt[80];
    const LONG per = (LONG)(v->rate_hz / 1000);
    int k;
    if (v->held) return;
    // The rate and granularity first, `streaming` last (EmuRingPublishOwner):
    // the hub sizes each member's cushion from them. Then each pair's open
    // event, as the endpoint has one per pair ring.
    for (k = 0; k < v->n; k++) {
        if (v->p[k].out) EmuRingPublishOwner(v->p[k].out, (LONG)v->rate_hz, per);
        EmuVirtualOpenEventNameA(v->p[k].ring, evt, sizeof(evt));
        EmuEventCreateNamed(&v->p[k].open_evt, 1, evt);
    }
    pthread_mutex_lock(&g_m);
    v->held = 1;
    atomic_store(&v->last_client, mach_absolute_time());
    pthread_mutex_unlock(&g_m);
    fprintf(stderr, "hubd: %s: held by a Core Audio client - the hub runs its %d members\n", v->name_a, v->n);
}

static void Release(Adev* v) {
    int k;
    if (!v->held) return;
    pthread_mutex_lock(&g_m);
    v->held = 0;
    pthread_mutex_unlock(&g_m);
    v->awaiting = 0;
    if (v->hal.r) atomic_store(&v->hal.r->in_settled, 0);     // the next start wakes us again
    for (k = 0; k < v->n; k++) {
        EmuEventClose(&v->p[k].open_evt);
        if (v->p[k].out) EmuRingReleaseOwner(v->p[k].out);
        if (v->p[k].st) InterlockedExchange(&v->p[k].st->in_live, 0);
    }
    fprintf(stderr, "hubd: %s: released - its members are ordinary boxes again\n", v->name_a);
}

// The hub's aligned capture ring for each pair: opened once it exists, and
// opened AGAIN when it stopped (the hub makes a new one per session, under
// the same name, as vdev.c's SourceTick explains).
static void InputsTick(Adev* v) {
    int k;
    for (k = 0; k < v->n; k++) {
        AdevPair* p = &v->p[k];
        wchar_t ring[110];
        char map[80];
        EmuShm h;
        const EmuVirtualSharedState* view;
        if (p->in && p->in->streaming) continue;
        if (p->in) {
            pthread_mutex_lock(&g_m);
            p->in = NULL;
            pthread_mutex_unlock(&g_m);
            EmuShmClose(&p->in_shm);
        }
        if (!v->held) continue;
        EmuAggregateInRingNameW(v->name, k, ring, _countof(ring));
        EmuVirtualStateMapNameA(ring, map, sizeof(map));
        memset(&h, 0, sizeof(h));
        if (!EmuShmOpen(&h, map, 0)) continue;
        view = (const EmuVirtualSharedState*)EmuShmMap(&h, sizeof(EmuVirtualSharedState), 0);
        if (!view) { EmuShmClose(&h); continue; }
        pthread_mutex_lock(&g_m);
        p->in_shm = h;
        p->in     = view;
        p->placed = 0;
        pthread_mutex_unlock(&g_m);
    }
}

// =====================================================================
// Up / down (main queue)
// =====================================================================

static int AdevUp(Adev* v, const wchar_t* name, int slot, int rate, const wchar_t* members) {
    wchar_t uid[128];
    char map[80], evt[80];
    EmuHalRegion* r;
    int k, existed = 0;
    wchar_t keys[NPAIR][32] = { { 0 } };     // zeroed: a key under 3 characters parses as 0 below, not past its end
    const int n = EmuAggregateReadMembers(name, keys, NPAIR);
    if (n < 1) return 0;

    memset(v, 0, sizeof(*v));
    wcsncpy_s(v->name, _countof(v->name), name, _TRUNCATE);
    wcsncpy_s(v->members, _countof(v->members), members, _TRUNCATE);
    v->slot    = slot;
    v->rate_hz = rate;
    v->n       = n;
    for (k = 0; k < n; k++) v->member_hash[k] = (uint32_t)wcstoul(keys[k] + 3, NULL, 16);   // "hw_<hex>"
    _snwprintf_s(uid, _countof(uid), _TRUNCATE, L"emusbk~aggregate~%ls", name);
    v->hash = EmuFnv1aHashW(uid);
    EmuWideToUtf8(uid, v->uid, sizeof(v->uid));
    EmuWideToUtf8(name, v->name_a, sizeof(v->name_a));

    // Per pair: the ring the hub plays, and the stats block (ours to make).
    for (k = 0; k < n; k++) {
        AdevPair* p = &v->p[k];
        EmuAggregateRingNameW(name, k, p->ring, _countof(p->ring));
        EmuVirtualStateMapNameA(p->ring, map, sizeof(map));
        if (EmuShmCreate(&p->out_shm, map, sizeof(EmuVirtualSharedState), &existed)) {
            p->out = (EmuVirtualSharedState*)EmuShmMap(&p->out_shm, sizeof(EmuVirtualSharedState), 1);
            if (p->out && !existed) memset(p->out, 0, sizeof(*p->out));
            if (p->out) EmuRingReleaseOwner(p->out);        // a leftover claim from before a restart
        }
        EmuAggPairStatsMapNameA(p->ring, map, sizeof(map));
        if (EmuShmCreate(&p->st_shm, map, sizeof(struct EmuAggPairStats), &existed)) {
            p->st = (struct EmuAggPairStats*)EmuShmMap(&p->st_shm, sizeof(struct EmuAggPairStats), 1);
            if (p->st) {
                memset(p->st, 0, sizeof(*p->st));
                InterlockedExchange(&p->st->struct_size, (LONG)sizeof(struct EmuAggPairStats));
            }
        }
        if (!p->out) fprintf(stderr, "hubd: %s pair %d: no ring\n", v->name_a, k);
    }
    // The master's clock block: the hub writes it once it counts.
    EmuAggClockNamesA(name, map, sizeof(map), evt, sizeof(evt));
    if (EmuShmCreate(&v->clk_shm, map, sizeof(EmuAggClock), &existed)) {
        v->clk = (EmuAggClock*)EmuShmMap(&v->clk_shm, sizeof(EmuAggClock), 1);
        if (v->clk) {
            memset(v->clk, 0, sizeof(*v->clk));
            InterlockedExchange(&v->clk->struct_size, (LONG)sizeof(EmuAggClock));
        }
    }

    if (!HalBoxOpen(&v->hal, EMU_HAL_KIND_AGGREGATE, v->hash, v->name_a, uid, L"")) {
        fprintf(stderr, "hubd: %s: no HAL region\n", v->name_a);
        for (k = 0; k < n; k++) { EmuShmClose(&v->p[k].out_shm); EmuShmClose(&v->p[k].st_shm); }
        EmuShmClose(&v->clk_shm);
        return 0;
    }
    r = v->hal.r;
    if (g_tb.denom == 0) mach_timebase_info(&g_tb);
    atomic_store(&r->rate_hz, (uint32_t)rate);
    atomic_store(&r->in_channels, (uint32_t)(n * 2));
    atomic_store(&r->out_channels, (uint32_t)(n * 2));
    // As a virtual's: output taken one tick past "now", a tick at a time.
    atomic_store(&r->out_lead_frames, (uint32_t)(rate / 1000));
    atomic_store(&r->out_request_frames, (uint32_t)(rate / 1000));
    // NOT SETTLED while nobody holds it: a client's StartIO then asks hubd to
    // start it (the plug-in wakes only a device that is not settled), so the
    // hold begins at the start, not at the next scan (AdevWake / AdevSettled).
    atomic_store(&r->in_settled, 0);
    HostClock(v, mach_absolute_time());
    atomic_store(&r->in_live, 1);
    atomic_store(&r->out_live, 1);

    atomic_store(&v->master_k, MasterPair(v));

    if (!g_th_up) {
        g_th_up = pthread_create(&g_th, NULL, Thread, NULL) == 0;
        if (!g_th_up) fprintf(stderr, "hubd: aggregate clock: no thread\n");
    }
    pthread_mutex_lock(&g_m);
    v->used = 1;
    pthread_mutex_unlock(&g_m);
    fprintf(stderr, "hubd: %s (aggregate, slot %d) up: %d Hz, %d in / %d out, members %ls, uid %s\n",
            v->name_a, slot, rate, n * 2, n * 2, members, v->uid);
    return 1;
}

static void AdevDown(Adev* v) {
    int k;
    Release(v);
    pthread_mutex_lock(&g_m);
    v->used = 0;
    pthread_mutex_unlock(&g_m);
    for (k = 0; k < v->n; k++) {
        AdevPair* p = &v->p[k];
        if (p->in) { EmuShmClose(&p->in_shm); p->in = NULL; }
        if (p->st) InterlockedExchange(&p->st->in_live, 0);
        EmuShmClose(&p->st_shm);
        EmuShmClose(&p->out_shm);
        p->st = NULL;
        p->out = NULL;
    }
    EmuShmClose(&v->clk_shm);
    v->clk = NULL;
    HalBoxClose(&v->hal);
    fprintf(stderr, "hubd: %s (aggregate) down\n", v->name_a);
}

// THE AGGREGATE'S RATE IS ITS OWN SETTING (Aggregates\<name>\SampleRate),
// as its page and its Devices row read it - 48 kHz when never set. A Core
// Audio client choosing a rate stores it there, as the ASIO endpoint's
// setSampleRate does; the members follow the aggregate, never their own.
static int AggRate(const wchar_t* name) {
    wchar_t key[220];
    EmuAggregateSettingsKeyW(name, key, _countof(key));
    return EmuBoxSetRateHz(key, 48000);
}

static Adev* BySlot(int slot) {
    int i;
    for (i = 0; i < ADEV_MAX; i++) if (g_a[i].used && g_a[i].slot == slot) return &g_a[i];
    return NULL;
}

static Adev* ByHash(uint32_t hash) {
    int i;
    for (i = 0; i < ADEV_MAX; i++) if (g_a[i].used && g_a[i].hash == hash) return &g_a[i];
    return NULL;
}

// =====================================================================
// THE LATENCY a program is told (shared/emusbk_latency.h)
// =====================================================================

// A member's identity and model by its hw_ key, from the device slots.
static int MemberSlot(const wchar_t* hk, wchar_t* inst, size_t cch, unsigned* pid) {
    int s;
    for (s = 0; s < EMUSBK_MAX_DEVICES; s++) {
        wchar_t k[32];
        int num = 0;
        if (!EmuSlotRead(s, inst, cch, pid, &num)) continue;
        EmuHwKeyW(EmuFnv1aHashW(inst), k, 32);
        if (_wcsicmp(k, hk) == 0) return 1;
    }
    return 0;
}

// The aggregate's round trip and its output part, frames: the Windows rule
// (EmuAggLatencyFrames) with this endpoint's 1 ms period as its buffer and
// the engine settings the hub opens every member with, plus what this
// endpoint adds (EmuMacAggSyncedExtra), plus - hardware-synced - how far the
// master's own calibration lies from the model's figure: its converters and
// its USB timing are the aggregate's. On the SOFTWARE clock the slowest
// member's figure, as Windows takes it, plus this endpoint's measured term.
static void Latency(const Adev* v, uint32_t* rt, uint32_t* outp) {
    const int rate = v->rate_hz;
    const long per = rate >= 1000 ? rate / 1000 : 1;
    wchar_t m[64], keys[NPAIR][32];
    EmuEngineSettings es;
    DWORD c = 0;
    long ovr = 0, in = 0, out = 0;
    int alts, synced, k;
    *rt = *outp = 0;
    if (rate <= 0) return;
    synced = EmuAggregateClockMaster(v->name, rate, m, 64);
    EmuEngineSettingsFor(v->name, NULL, &es);
    alts = EmuStreamsOn1msAlts(es.poll_us == EMU_POLL_US_1, rate, 2);
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"OutCushionFrames", &c)) ovr = EmuCushionOverride(c);
    if (synced) {
        wchar_t inst[128], key[240];
        unsigned pid = 0;
        EmuAggLatencyFrames(1, rate, per, EMUSBK_PID_0404, EMU_LATENCY_CAL_NONE, ovr, es.urbs, alts, &in, &out);
        out += EmuMacAggSyncedExtra((uint32_t)rate);
        if (MemberSlot(m, inst, 128, &pid) && Emu0404RoundTrip((uint32_t)rate)) {
            long cal;
            EmuDeviceSettingsKeyW(inst, key, 240);
            cal = EmuBoxLatencyCal(key, rate, alts);
            if (cal != EMU_LATENCY_CAL_NONE && cal > 0) {
                // The model's figure at this poll setting: the table (0.5 ms)
                // plus what the 1 ms form adds to the bare box.
                long i0 = 0, o0 = 0, i1 = 0, o1 = 0, expect, delta;
                EmuHwLatencyFrames(EMUSBK_PID_0404, rate, 0, EMU_LATENCY_CAL_NONE, per, per * es.urbs, &i0, &o0);
                EmuHwLatencyFrames(EMUSBK_PID_0404, rate, alts, EMU_LATENCY_CAL_NONE, per, per * es.urbs, &i1, &o1);
                expect = (long)Emu0404RoundTrip((uint32_t)rate) + (i1 + o1) - (i0 + o0);
                delta  = cal - expect;
                if (delta > rate / 200)  delta = rate / 200;             // 5 ms: a bad calibration cannot run away
                if (delta < -rate / 200) delta = -rate / 200;
                in += delta;
            }
        }
    } else {
        const int n = EmuAggregateReadMembers(v->name, keys, NPAIR);
        for (k = 0; k < n; k++) {
            wchar_t inst[128];
            unsigned pid = 0;
            long i = 0, o = 0;
            if (!MemberSlot(keys[k], inst, 128, &pid) || !pid) continue;
            EmuAggLatencyFrames(0, rate, per, pid, EMU_LATENCY_CAL_NONE, ovr, es.urbs, alts, &i, &o);
            if (i + o > in + out) { in = i; out = o; }
        }
        out += EmuMacAggSoftExtra((uint32_t)rate);
    }
    if (in < 0) in = 0;
    if (out < 0) out = 0;
    *rt   = (uint32_t)(in + out);
    *outp = (uint32_t)out;
}

// Published when it moved: the plug-in tells Core Audio (a configuration
// change - so only on a real change).
static void LatencyPublish(Adev* v) {
    uint32_t rt, out;
    if (!v->hal.r) return;
    Latency(v, &rt, &out);
    if (atomic_load(&v->hal.r->cal_round_trip) == rt && atomic_load(&v->hal.r->agg_out_frames) == out) return;
    atomic_store(&v->hal.r->agg_out_frames, out);
    atomic_store(&v->hal.r->cal_round_trip, rt);
    fprintf(stderr, "hubd: %s: latency %u frames round trip (%u out, %u in) at %d Hz\n",
            v->name_a, rt, out, rt - out, v->rate_hz);
}

int AdevScan(void) {
    int slot, i, changed = 0;
    int seen[ADEV_MAX] = { 0 };
    for (slot = 0; slot < 32; slot++) {
        wchar_t key[80], name[80] = L"", members[512] = L"";
        DWORD kind = 0;
        Adev* v;
        int rate;
        _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", slot);
        if (!EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &kind) || kind != EMU_SLOT_AGGREGATE) continue;
        EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", name, _countof(name));
        if (!name[0] || !EmuAggregateReadMembersCsv(name, members, _countof(members))) continue;
        rate = AggRate(name);
        v = BySlot(slot);
        // Renamed, its members or their order moved, or a new rate: a new device.
        if (v && (wcscmp(v->name, name) != 0 || wcscmp(v->members, members) != 0 || v->rate_hz != rate)) {
            fprintf(stderr, "hubd: %s: rebuilt (%s)\n", v->name_a,
                    wcscmp(v->name, name) != 0 ? "renamed" : v->rate_hz != rate ? "rate" : "members");
            AdevDown(v);
            v = NULL;
            changed = 1;
        }
        if (!v) {
            for (i = 0; i < ADEV_MAX && g_a[i].used; i++) {}
            if (i < ADEV_MAX && AdevUp(&g_a[i], name, slot, rate, members)) { v = &g_a[i]; changed = 1; }
        }
        if (!v) continue;
        seen[v - g_a] = 1;
        // The hold: from a client's StartIO (AdevWake) - or found streaming
        // (hubd restarted under it) - until its IO has been gone the grace.
        {
            const uint64_t now = mach_absolute_time(), lc = atomic_load(&v->last_client);
            const uint32_t pid = v->hal.r ? atomic_load(&v->hal.r->client_pid) : 0;
            const uint64_t cb  = v->hal.r ? atomic_load(&v->hal.r->client_heartbeat) : 0;
            if (!v->held && pid && cb && now > cb && TicksToNs(now - cb) < CLIENT_STALE_MS * 1000000ull) {
                Hold(v);                                    // found streaming (hubd restarted under it)
                atomic_store(&v->hal.r->in_settled, 1);
            }
            else if (v->held && (!lc || TicksToNs(now - lc) > HOLD_GRACE_MS * 1000000ull)) Release(v);
        }
        InputsTick(v);
        LatencyPublish(v);
        atomic_store(&v->master_k, MasterPair(v));          // the master moved in the panel: within a second
    }
    for (i = 0; i < ADEV_MAX; i++) {
        if (g_a[i].used && !seen[i]) { AdevDown(&g_a[i]); changed = 1; }
    }
    return changed;
}

// A client's StartIO. Held from now. On HARDWARE SYNC the start waits until
// the timeline follows the master's count (1 = starting; the XPC service
// then polls AdevSettled): started on the host's clock it would jump to the
// master's half a second later - a new timeline, a discontinuity in every
// program (measured: one in and one out at each start). The Windows endpoint
// follows the master from its first period for the same reason.
int AdevWake(uint32_t hash) {
    Adev* v = ByHash(hash);
    wchar_t m[64];
    if (!v) return 2;
    Hold(v);
    InputsTick(v);
    if (v->hw || !EmuAggregateClockMaster(v->name, v->rate_hz, m, 64)) {
        atomic_store(&v->hal.r->in_settled, 1);      // the software clock: the host's line, now
        return 0;
    }
    v->awaiting    = 1;
    v->await_since = mach_absolute_time();
    return 1;
}

#define AWAIT_MASTER_MS 2500ull

// The XPC service's poll while a start waits: settled once on the master's
// clock - or, past AWAIT_MASTER_MS (a master switched off, a slave not
// locked yet), on the host's, the session starting anyway.
int AdevSettled(uint32_t hash) {
    Adev* v = ByHash(hash);
    if (!v || !v->hal.r) return 1;
    if (v->awaiting && !v->hw && TicksToNs(mach_absolute_time() - v->await_since) > AWAIT_MASTER_MS * 1000000ull) {
        fprintf(stderr, "hubd: %s: the master's clock did not come in %llu ms - starting on the host's\n",
                v->name_a, AWAIT_MASTER_MS);
        atomic_store(&v->hal.r->in_settled, 1);
    }
    if (atomic_load(&v->hal.r->in_settled)) v->awaiting = 0;
    return (int)atomic_load(&v->hal.r->in_settled);
}

int AdevHoldsBox(uint32_t box_hash) {
    int i, k;
    for (i = 0; i < ADEV_MAX; i++) {
        const Adev* v = &g_a[i];
        if (!v->used || !v->held) continue;
        for (k = 0; k < v->n; k++) if (v->member_hash[k] == box_hash) return 1;
    }
    return 0;
}

int AdevSetRate(uint32_t hash, int rate) {
    Adev* v = ByHash(hash);
    if (!v) return 3;
    if (rate == v->rate_hz) return 0;
    {
        wchar_t key[220];
        EmuAggregateSettingsKeyW(v->name, key, _countof(key));
        if (!EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"SampleRate", (DWORD)rate)) return 3;
    }
    fprintf(stderr, "hubd: %s: a Core Audio client asked for %d Hz (the aggregate's rate now)\n", v->name_a, rate);
    return 0;
}

int AdevRate(uint32_t hash) {
    const Adev* v = ByHash(hash);
    return v ? v->rate_hz : 0;
}

int AdevList(HubdXpcBox* out, int cap) {
    int i, n = 0;
    for (i = 0; i < ADEV_MAX && n < cap; i++) {
        const Adev* v = &g_a[i];
        if (!v->used || !v->hal.r) continue;
        memset(&out[n], 0, sizeof(out[n]));
        out[n].hash    = v->hash;
        out[n].created = v->hal.r->created;
        snprintf(out[n].name, sizeof(out[n].name), "%s", v->name_a);
        snprintf(out[n].label, sizeof(out[n].label), "%s", v->name_a);
        snprintf(out[n].uid, sizeof(out[n].uid), "%s", v->uid);
        n++;
    }
    return n;
}

int AdevRegion(uint32_t hash, int* fd, uint64_t* size, uint64_t* created) {
    const Adev* v = ByHash(hash);
    if (!v || !v->hal.r || v->hal.map.fdp <= 0) return 0;
    *fd      = v->hal.map.fdp - 1;
    *size    = sizeof(EmuHalRegion);
    *created = v->hal.r->created;
    return 1;
}

void AdevStats(void) {
    int i, k;
    for (i = 0; i < ADEV_MAX; i++) {
        const Adev* v = &g_a[i];
        char pairs[400] = "";
        if (!v->used || !v->hal.r) continue;
        for (k = 0; k < v->n; k++) {
            const AdevPair* p = &v->p[k];
            const size_t at = strlen(pairs);
            snprintf(pairs + at, sizeof(pairs) - at, " | %d/%d: in %s age %ld starves %llu%s",
                     k * 2 + 1, k * 2 + 2, p->in ? (p->in->streaming ? "live" : "stopped") : "-",
                     p->st ? (long)p->st->in_age : -1L, p->starves,
                     p->st && p->st->out_muted ? " MUTED" : "");
        }
        fprintf(stderr, "hubd: %-11s aggregate %d Hz %s %s clock (changes %llu) | client pid=%u | ticks=%llu stalls=%llu%s\n",
                v->name_a, v->rate_hz, v->held ? "HELD" : "idle", v->hw ? "master's" : "host",
                v->clock_changes, (unsigned)atomic_load(&v->hal.r->client_pid), v->ticks, v->stalls, pairs);
    }
}

void AdevShutdown(void) {
    int i;
    for (i = 0; i < ADEV_MAX; i++) if (g_a[i].used) AdevDown(&g_a[i]);
}
