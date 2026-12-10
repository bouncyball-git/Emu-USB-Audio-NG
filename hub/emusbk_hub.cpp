// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub.cpp — the routing hub's exports: start, stop, status.
//
// The hub is several translation units sharing emusbk_hub_internal.h,
// which also maps them; this one holds what the panel calls. The hub
// as a whole is the lifecycle, the config supervisor, the mixer bus
// (sum + SRC + channel strips), the mixer→hardware pump, the MixerOut
// ring, and one capture engine per device.
//
// The hub runs INSIDE the host process that calls EmusbkHubStart
// (today emusbk_panel.exe, tray-resident) and owns everything that
// must not depend on a DAW being open. Currently:
//
// Everything here runs whether or not a DAW is open, which is the
// whole point: the mix reaches hardware, and hardware capture reaches
// virtuals, with only the tray panel running.
//
// Cadence has two modes: when a hardware destination is routed, the
// OUT engine's packet callback pulls the bus (the device crystal is
// the clock); otherwise a QPC absolute-deadline pacer thread does,
// so the MixerOut ring keeps feeding virtual consumers. Member-side
// cushions absorb producer jitter in both cases.
//
// The member-consumption math (cushion / watermark / underrun
// hysteresis, SRC branch policies) came from the DAW-side mixer that
// this replaced; it is production-verified and should only change
// with measurements in hand.

#include "emusbk_hub_internal.h"
#include "emusbk_hub_status_block.h"

#ifdef _WIN32
// Rule A: exists while this hub runs and yields boxes to their hosts
// (EMUSBK_HUB_YIELDS_EVT_NAME_A). Start creates it, Stop closes it.
static EmuEvent g_hub_yields;
#endif

// =====================================================================
// The status block — this hub's status for a process that does not host
// it. Format, seqlock and liveness rules: emusbk_hub_status_block.h.
//
// No lock of its own. Open runs in Start before the supervisor exists,
// Publish only on the supervisor thread, Close in Stop after the
// supervisor is joined (or on Start's failure path, where it never ran).
// =====================================================================
#ifdef _WIN32
static_assert(offsetof(EmusbkHubStatusBlock, seq) == 0,
              "seq leads the block: Open clears everything after it");
static_assert(sizeof(EmusbkHubStatusBlock) + sizeof(EmusbkHubStatus) +
              sizeof(EmusbkHubRecStatus) <= EMUSBK_HUB_STATUS_MAP_BYTES,
              "the status block no longer fits its section: raise "
              "EMUSBK_HUB_STATUS_MAP_BYTES and rename the section");

static EmuShm                g_status_map;
static EmusbkHubStatusBlock* g_status_blk;
// Static rather than on the supervisor's stack: the status struct is
// ~13 KB and the supervisor already carries one.
static EmusbkHubStatus       g_pub_status;
static EmusbkHubRecStatus    g_pub_rec;
static int                   g_pub_rec_have;
static LONG                  g_pub_heartbeat;

// Mark the block mid-write. From whatever `seq` holds — never from zero,
// see the header — so the sequence keeps rising across hub restarts.
static LONG HubStatusBlockBegin(EmusbkHubStatusBlock* b) {
    const LONG odd = (LONG)((ULONG)b->seq | 1u);
    InterlockedExchange(&b->seq, odd);
    return odd;
}
static void HubStatusBlockCommit(EmusbkHubStatusBlock* b, LONG odd) {
    InterlockedExchange(&b->seq, (LONG)((ULONG)odd + 1u));
}
#endif

void HubStatusBlockOpen(void) {
#ifdef _WIN32
    if (g_status_blk) return;
    if (!EmuShmCreate(&g_status_map, EMUSBK_HUB_STATUS_MAP_NAME,
                      EMUSBK_HUB_STATUS_MAP_BYTES, NULL)) return;
    EmusbkHubStatusBlock* b = (EmusbkHubStatusBlock*)
        EmuShmMap(&g_status_map, EMUSBK_HUB_STATUS_MAP_BYTES, 1);
    if (!b) {
        EmuShmClose(&g_status_map);
        return;
    }
    // The section can outlive the hub that made it while a reader holds
    // it, so clear what an earlier hub left — everything but `seq`. With
    // no magic, a reader finds nothing until the first publish.
    const LONG odd = HubStatusBlockBegin(b);
    memset((char*)b + sizeof(b->seq), 0,
           EMUSBK_HUB_STATUS_MAP_BYTES - sizeof(b->seq));
    HubStatusBlockCommit(b, odd);
    g_pub_rec_have  = 0;
    g_pub_heartbeat = 0;
    g_status_blk    = b;
#endif
}

void HubStatusBlockPublish(void) {
#ifdef _WIN32
    EmusbkHubStatusBlock* b = g_status_blk;
    if (!b) return;
    HubComposeStatus(&g_pub_status);
    // Busy recorder: publish its last status again. That is one pass old
    // at most; waiting for the lock could be seconds.
    EmusbkHubRecStatus rec;
    if (HubComposeRecStatus(&rec, 0)) {
        g_pub_rec      = rec;
        g_pub_rec_have = 1;
    }
    g_pub_heartbeat = (LONG)((ULONG)g_pub_heartbeat + 1u);

    const LONG status_off = (LONG)sizeof(EmusbkHubStatusBlock);
    const LONG rec_off    = status_off + (LONG)sizeof(EmusbkHubStatus);
    const LONG odd = HubStatusBlockBegin(b);
    b->magic           = EMUSBK_HUB_STATUS_MAGIC;
    b->block_bytes     = (LONG)EMUSBK_HUB_STATUS_MAP_BYTES;
    b->publisher_pid   = (LONG)EmuProcessId();
    b->heartbeat       = g_pub_heartbeat;
    b->status_offset   = status_off;
    b->status_size     = (LONG)sizeof(EmusbkHubStatus);
    b->rec_offset      = rec_off;
    b->rec_size        = g_pub_rec_have ? (LONG)sizeof(EmusbkHubRecStatus) : 0;
    b->publish_tick_ms = EmuTickMs();
    memcpy((char*)b + status_off, &g_pub_status, sizeof(g_pub_status));
    if (g_pub_rec_have) {
        memcpy((char*)b + rec_off, &g_pub_rec, sizeof(g_pub_rec));
    }
    HubStatusBlockCommit(b, odd);
#endif
}

void HubStatusBlockClose(void) {
#ifdef _WIN32
    EmusbkHubStatusBlock* b = g_status_blk;
    if (!b) return;
    // Withdraw the status before unmapping: a reader still holding the
    // section must not go on seeing a hub that has stopped.
    const LONG odd = HubStatusBlockBegin(b);
    b->magic = 0;
    HubStatusBlockCommit(b, odd);
    g_status_blk = NULL;
    EmuShmClose(&g_status_map);
#endif
}

// =====================================================================
// Exports.
// =====================================================================
extern "C" EMUSBK_HUB_API int __cdecl EmusbkHubStart(void) {
    EmuRwLockEnterExclusive(&g_hub_lock);
    if (g_hub_running) {
        EmuRwLockLeaveExclusive(&g_hub_lock);
        return 0;                      // idempotent within this process
    }
    if (EmuThreadValid(&g_hub_thread)) {
        // A Stop is in flight: running is already 0 but the supervisor
        // has not been joined and still owns the singleton mutex.
        EmuRwLockLeaveExclusive(&g_hub_lock);
        return 2;
    }

    // Machine-wide singleton. bInitialOwner is irrelevant to the claim
    // (we never Wait on it) — existence of the named object IS the
    // claim; it lives exactly as long as the owning process keeps the
    // handle, so a crashed hub auto-releases.
    EmuSingleton mtx;
    const int claim = EmuSingletonAcquire(&mtx, L"Local\\emusbk_hub_v1");
    if (claim < 0) {
        EmuRwLockLeaveExclusive(&g_hub_lock);
        return 2;
    }
    if (claim == 0) {
        g_hub_foreign = 1;
        EmuRwLockLeaveExclusive(&g_hub_lock);
        EMU_DBG("[emusbk_hub] start refused: another process runs the hub\n");
        return 1;
    }

    EmuEvent stop, wake;
    EmuEventCreate(&stop, 1);
    EmuEventCreate(&wake, 0);                               // auto-reset
    // Start the silence clock "expired": with nothing playing yet, the
    // hub must not grab the hardware just because a DAW is open.
    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        g_last_signal_ms[m] = EmuTickMs() - HUB_SILENCE_RELEASE_MS - 1;
        InterlockedExchange(&g_silence_released[m], 0);   // a fresh hub is not released
    }
    g_pump_idle_linger = 0;
    g_hub_wake         = wake;
    // Open the strip block BEFORE the supervisor exists — it reads g_strips
    // on its very first pass, and a NULL there costs a cycle of metering.
    HubStripsOpen();
    HubStatusBlockOpen();
    EmuThread thr;
    memset(&thr, 0, sizeof(thr));
    if (EmuEventValid(&stop) && EmuEventValid(&wake)) {
        EmuThreadStart(&thr, HubSupervisorProc, NULL);
    }
    if (!EmuThreadValid(&thr)) {
        HubStatusBlockClose();
        HubStripsClose();
        EmuEventClose(&stop);
        EmuEventClose(&g_hub_wake);        // the same object as `wake`
        EmuSingletonRelease(&mtx);
        EmuRwLockLeaveExclusive(&g_hub_lock);
        return 2;
    }

    g_hub_mutex   = mtx;
    g_hub_stop    = stop;
    g_hub_thread  = thr;
    g_hub_running = 1;
    g_hub_foreign = 0;
    EmuRwLockLeaveExclusive(&g_hub_lock);
#if defined(_WIN32) || defined(__APPLE__)
    // The boxes' vendor controls (docs/windows-hubd-plan.md step 6): only
    // where the hub is hosted, so exactly one process applies them - the
    // Windows hub service, the Mac's emusbk-hubd. Not on Linux: linux/hubd
    // applies its own.
    HubBoxCtlStart();
#endif
#ifdef _WIN32
    // RULE A (CLAUDE2.md): this hub yields a box to a host on its own
    // entry, so a host's start() may wait for it to let go - say so for as
    // long as the hub runs (EMUSBK_HUB_YIELDS_EVT_NAME_A).
    EmuEventCreateNamed(&g_hub_yields, 1, EMUSBK_HUB_YIELDS_EVT_NAME_A);
#endif
    EMU_DBG_PRINTF("[emusbk_hub] started (pid=%u)\n", EmuProcessId());
    return 0;
}

extern "C" EMUSBK_HUB_API void __cdecl EmusbkHubStop(void) {
    EmuRwLockEnterExclusive(&g_hub_lock);
    if (!g_hub_running) {
        EmuRwLockLeaveExclusive(&g_hub_lock);
        return;
    }
    EmuThread    thr  = g_hub_thread;
    EmuEvent     stop = g_hub_stop;
    EmuSingleton mtx  = g_hub_mutex;
    // g_hub_stop / g_hub_wake stay published until the supervisor is
    // joined: it re-reads both every iteration to build its wait array,
    // and a NULL handle there makes WaitForMultipleObjects fail
    // immediately — a hot spin that never sees the stop signal.
    g_hub_running = 0;
    EmuRwLockLeaveExclusive(&g_hub_lock);

#if defined(_WIN32) || defined(__APPLE__)
    // First, and independently of the supervisor: it has its own thread,
    // event and block, and a supervisor that fails to join below must not
    // leave it running.
    HubBoxCtlStop();
#endif
#ifdef _WIN32
    // No hub, no yield: a host must not wait for a release nobody makes.
    if (EmuEventValid(&g_hub_yields)) EmuEventClose(&g_hub_yields);
    memset(&g_hub_yields, 0, sizeof(g_hub_yields));
#endif
    EmuEventSet(&stop);
    // The supervisor destroys the pump (joins the engine worker) on
    // its way out — allow for that before we bail.
    if (!EmuThreadJoin(&thr, 10000)) {
        // Supervisor did not exit. It still reads g_hub_stop, g_hub_wake
        // and the strip block every 500 ms, and writes the status block,
        // so closing or unmapping any of them now would be a
        // use-after-free. Leave the whole set alive (leaked) and report
        // the hub as stopped.
        EMU_DBG("[emusbk_hub] stop: supervisor did not exit; leaking state\n");
        return;
    }

    EmuRwLockEnterExclusive(&g_hub_lock);
    memset(&g_hub_thread, 0, sizeof(g_hub_thread));
    memset(&g_hub_stop,   0, sizeof(g_hub_stop));
    memset(&g_hub_mutex,  0, sizeof(g_hub_mutex));
    EmuRwLockLeaveExclusive(&g_hub_lock);

    EmuThreadClose(&thr);
    EmuEventClose(&stop);
    EmuEventClose(&g_hub_wake);
    // Closing the (possibly owned) mutex handle destroys the named
    // object once no other handles exist — no ReleaseMutex needed, and
    // ReleaseMutex would fail anyway when Stop runs on a different
    // thread than Start.
    EmuSingletonRelease(&mtx);
    HubStatusBlockClose();
    HubStripsClose();
    EMU_DBG("[emusbk_hub] stopped\n");
}

// The status EmusbkHubGetStatus returns, at full size. The export and the
// status block (emusbk_hub_status_block.h) both take it from here, so what
// another process reads cannot differ from what the call returns.
void HubComposeStatus(EmusbkHubStatus* out) {
    EmuRwLockEnterShared(&g_hub_lock);
    *out = g_hub_snapshot;
    out->running     = g_hub_running;
    out->foreign_hub = g_hub_foreign;
    EmuRwLockLeaveShared(&g_hub_lock);
    // Live, not from the supervisor's snapshot: these are written by
    // the audio thread every period, and the snapshot is up to half a
    // second stale by definition.
    out->pull_us_mean   = (int)(g_pull_us_mean_x16 / 16);
    out->pull_us_max    = (int)g_pull_us_max;
    out->pull_budget_us = (int)g_pull_budget_us;
    out->pull_over      = (int)g_pull_over;
    out->dest_us_mean   = (int)(g_dest_us_mean_x16 / 16);
    out->dest_us_max    = (int)g_dest_us_max;
    out->dest_over      = (int)g_dest_over;
    out->load_prof_on   = (int)g_load_prof;
    // Live too, and from THIS module's engine copy - the one the hub's
    // threads joined through (step 7).
    out->audio_threads_not_rt = EmusbkAudioThreadsNotRealtime();

    out->struct_size = sizeof(*out);
}

extern "C" EMUSBK_HUB_API int __cdecl EmusbkHubGetStatus(
        EmusbkHubStatus* out) {
    if (!out || out->struct_size < sizeof(unsigned int)) return 2;
    unsigned int caller_size = out->struct_size;

    // On the HEAP: the struct passed 16 KB with the Vauxes' direct
    // routes (2026-12-05, C6262), and any thread may call this, so a static
    // copy would be shared between callers.
    EmusbkHubStatus* snap = (EmusbkHubStatus*)malloc(sizeof(EmusbkHubStatus));
    if (!snap) return 2;
    HubComposeStatus(snap);

    unsigned int copy = caller_size < sizeof(*snap) ? caller_size
                                                    : (unsigned int)sizeof(*snap);
    memcpy(out, snap, copy);
    free(snap);
    out->struct_size = caller_size;
    return 0;
}
