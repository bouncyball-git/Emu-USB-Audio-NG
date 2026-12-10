// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_spdif_watcher.cpp — see header for what this does and why.
//
// Polling protocol details:
//   GET_CUR EU 14 sel 0x01 (CN=0) → uint32 LE Hz of detected S/PDIF
//                                   input rate. 0 = no signal.
//   GET_CUR EU 12 sel 0x03 (CN=0) byte[0] → the box's own rate-id.
//   Lock = EmuSpdifLocked(rate, rate-id): there is NO lock bit (EU 14
//   sel 0x03 reads 0x01 in every state - see engine/emusbk_boxctl.h).
//
// SET (when auto-sync triggers):
//   SET_CUR EU 12 sel 0x03 (CN=0) = rate-id 0..5 (44.1/48/88.2/96/
//                                                176.4/192).
//
// Hysteresis: 3 consecutive reads of the same rate before we act, so
// the brief "no signal" blip when the user wiggles the cable doesn't
// bounce the device through a SET_CUR storm. Tested values from the
// --watch capture: real source-rate transitions happen in <100 ms,
// cable-disconnect blips are ~250-500 ms — 3 reads × 250 ms = 750 ms
// stability window cleanly distinguishes the two.
//
// Threading: one worker thread, joined in Destroy; a critical section for
// the auto-sync state because it has multiple correlated fields (callback
// ptr, run state).

#include "emusbk_spdif_watcher.h"
#include "../kernel/transport/emusbk_ioctl.h"
#include "../../engine/emusbk_contract.h"   // EmuRateId, EmuSpdifLocked

#include <stdio.h>
#include <string.h>
#include <stdint.h>

// -------- internal types --------

#define POLL_INTERVAL_MS    250
#define HYSTERESIS_COUNT    3

struct SpdifWatcher {
    // The device's CreateFileW path. Owned (allocated copy).
    wchar_t*       device_path;

    // Handle held while the worker is running. Opened on Start, closed
    // on Stop. NULL when stopped.
    HANDLE         dev_handle;

    // Worker thread state.
    HANDLE         worker;
    HANDLE         stop_event;
    volatile LONG  running;          // 0/1; set with InterlockedExchange

    // (No published snapshot of the reading since suite split 5b-3: the
    // settings page that read it is the control panel's, and it reads the
    // hub service's box status block.)

    // Auto-sync state — guarded by `lock`.
    CRITICAL_SECTION lock;
    int              auto_sync_on;
    SpdifAutoSyncCb  cb;
    void*            cb_user;
    uint32_t         last_observed_rate;  // for hysteresis
    int              stable_count;

    // Signal-loss detection - guarded by the same `lock`. `absent_count`
    // counts consecutive polls reading no signal; `lost_fired` latches so
    // one outage produces one callback rather than four per second.
    SpdifSignalLostCb lost_cb;
    void*             lost_user;
    int               absent_count;
    int               lost_fired;

    // Set when a Stop() join timed out. The worker still holds a pointer
    // to this struct, so Destroy must leak it rather than free memory the
    // thread is about to touch.
    volatile LONG    worker_stuck;
};

// -------- helpers --------

// Issue a class-specific GET_CUR control transfer through the driver.
// Returns the number of bytes received, or -1 on STALL/error.
static int do_get_cur(HANDLE h, uint8_t entity, uint8_t selector,
                      uint8_t* out, int outlen) {
    if (h == NULL || h == INVALID_HANDLE_VALUE) return -1;
    EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.Setup.bmRequestType = 0xA1;
    hdr.Setup.bRequest      = 0x81;                              // GET_CUR
    hdr.Setup.wValue        = (USHORT)((selector << 8) | 0);     // CS<<8 | CN=0
    hdr.Setup.wIndex        = (USHORT)((entity   << 8) | 0);     // entity<<8 | iface=0
    hdr.Setup.wLength       = (USHORT)outlen;
    hdr.TimeoutMs           = 1000;
    DWORD got = 0;
    if (!DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                         &hdr, sizeof(hdr), out, outlen, &got, NULL)) {
        return -1;
    }
    return (int)got;
}

// Map an exact Hz value to an ALSA EMU_QUIRK_SR_* rate-id, or -1 if
// the rate isn't one of the six standard rates.
static int hz_to_rate_id(uint32_t hz) {
    return EmuRateId((int)hz);                 // one table, the contract's
}

// Read EU 14 sel 0x01 + EU 12 sel 0x03 byte[0], and decide whether to fire
// the auto-sync or the signal-lost callback.
static void poll_once(SpdifWatcher* w) {
    HANDLE h = w->dev_handle;
    if (h == NULL || h == INVALID_HANDLE_VALUE) return;   // device unavailable

    // EU 14 sel 0x01 — detected rate (uint32 LE Hz).
    uint8_t buf_rate[4] = {0};
    int got_rate = do_get_cur(h, 14, 1, buf_rate, 4);
    uint32_t rate_hz = 0;
    if (got_rate >= 4) {
        rate_hz = (uint32_t)buf_rate[0]
                | ((uint32_t)buf_rate[1] << 8)
                | ((uint32_t)buf_rate[2] << 16)
                | ((uint32_t)buf_rate[3] << 24);
    }

    // EU 12 sel 0x03 byte[0] — the box's own rate-id, which is what lock
    // is made of (there is no lock bit; see the file header).
    uint8_t buf_rid[4] = {0};
    int got_rid = do_get_cur(h, 12, 3, buf_rid, 4);
    int locked = EmuSpdifLocked(rate_hz, got_rid >= 1, buf_rid[0]);

    // A box that did not ANSWER is no information. It reads as "no signal"
    // above so no reader finds a clock the box is not showing, but it must
    // not drive a decision: not an auto-sync, and not the signal-lost revert,
    // which would take a slaved box off External because a read timed out.
    // (The hub service applies the same rule to its own poll.)
    if (got_rate < 4) return;

    // Auto-sync decision under lock.
    //
    // The trigger is "auto-sync is on AND signal present AND the box is
    // NOT locked AND rate has been stable for 3 reads" — we don't keep a
    // cached rate-id to compare against, because such a cache can diverge
    // from the device's true rate-id (another process changed it, or a
    // prior session left it). The box is asked every time, and lock is
    // derived from what it says.
    EnterCriticalSection(&w->lock);
    int auto_on        = w->auto_sync_on;
    SpdifAutoSyncCb cb = w->cb;
    void* cb_user      = w->cb_user;

    int should_fire = 0;
    int new_rate_id = -1;
    uint32_t new_rate_hz = 0;

    if (auto_on && cb && rate_hz != 0 && !locked) {
        if (rate_hz == w->last_observed_rate) {
            if (w->stable_count < HYSTERESIS_COUNT) w->stable_count++;
        } else {
            w->stable_count = 1;
            w->last_observed_rate = rate_hz;
        }

        if (w->stable_count >= HYSTERESIS_COUNT) {
            int rid = hz_to_rate_id(rate_hz);
            if (rid >= 0) {
                should_fire = 1;
                new_rate_id = rid;
                new_rate_hz = rate_hz;
                // Reset the stable counter so we don't immediately
                // re-fire on the next tick. If the SET_CUR doesn't
                // achieve lock, we'll re-fire after another 750 ms
                // of stable detection.
                w->stable_count = 0;
            }
        }
    } else {
        // auto off, or no signal, or already locked — clear stability
        // tracking so a future "fix me!" trigger starts fresh.
        w->last_observed_rate = rate_hz;
        w->stable_count = 0;
    }

    // Signal-loss edge, tracked independently of auto-sync: the guard it
    // feeds is about the HARDWARE, not about following a rate, so it must
    // work with auto-sync switched off. Same 3-poll hysteresis as above so
    // a single dropped read cannot drag the clock source out from under a
    // working session.
    int fire_lost = 0;
    if (rate_hz == 0) {
        if (w->absent_count < HYSTERESIS_COUNT) w->absent_count++;
        if (w->absent_count >= HYSTERESIS_COUNT && !w->lost_fired && w->lost_cb) {
            w->lost_fired = 1;
            fire_lost = 1;
        }
    } else {
        w->absent_count = 0;
        w->lost_fired   = 0;
    }
    SpdifSignalLostCb lost_cb   = w->lost_cb;
    void*             lost_user = w->lost_user;
    LeaveCriticalSection(&w->lock);

    if (should_fire) cb(cb_user, new_rate_id, new_rate_hz);
    if (fire_lost)   lost_cb(lost_user);
}

// Synchronous SET_CUR via the watcher's handle. Used by the driver
// to push a rate-id into the device firmware without going through
// the engine's open path.
int SpdifWatcher_SetDeviceRateId(SpdifWatcher* w, int rate_id) {
    if (!w || rate_id < 0 || rate_id > 5) return 0;
    HANDLE h = w->dev_handle;
    if (h == NULL || h == INVALID_HANDLE_VALUE) return 0;
    UCHAR buf[sizeof(EMUSBK_CONTROL_TRANSFER_IN_HEADER) + 1];
    EMUSBK_CONTROL_TRANSFER_IN_HEADER* hdr =
        (EMUSBK_CONTROL_TRANSFER_IN_HEADER*)buf;
    memset(buf, 0, sizeof(buf));
    hdr->Setup.bmRequestType = 0x21;                            // class, H->D, iface
    hdr->Setup.bRequest      = 0x01;                            // SET_CUR
    hdr->Setup.wValue        = (USHORT)((0x03 << 8) | 0);       // CS=3, CN=0
    hdr->Setup.wIndex        = (USHORT)((12 << 8) | 0);         // entity 12, iface 0
    hdr->Setup.wLength       = 1;
    hdr->TimeoutMs           = 1000;
    buf[sizeof(*hdr)] = (UCHAR)rate_id;
    DWORD got = 0;
    if (!DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                         buf, sizeof(*hdr) + 1, NULL, 0, &got, NULL)) {
        return 0;
    }
    return 1;
}

// -------- worker thread --------

static DWORD WINAPI worker_thread(LPVOID param) {
    SpdifWatcher* w = (SpdifWatcher*)param;
    while (InterlockedCompareExchange(&w->running, 1, 1)) {
        poll_once(w);
        if (WaitForSingleObject(w->stop_event, POLL_INTERVAL_MS) == WAIT_OBJECT_0) {
            break;
        }
    }
    return 0;
}

// -------- public API --------

SpdifWatcher* SpdifWatcher_Create(const wchar_t* device_path) {
    if (!device_path || !device_path[0]) return NULL;
    SpdifWatcher* w = (SpdifWatcher*)calloc(1, sizeof(SpdifWatcher));
    if (!w) return NULL;
    size_t len = wcslen(device_path);
    w->device_path = (wchar_t*)malloc((len + 1) * sizeof(wchar_t));
    if (!w->device_path) { free(w); return NULL; }
    memcpy(w->device_path, device_path, (len + 1) * sizeof(wchar_t));
    w->dev_handle      = NULL;
    w->stop_event      = CreateEventW(NULL, TRUE, FALSE, NULL);
    InitializeCriticalSection(&w->lock);
    return w;
}

void SpdifWatcher_Destroy(SpdifWatcher* w) {
    if (!w) return;
    SpdifWatcher_Stop(w);
    if (w->worker_stuck) {
        // Deliberate leak — see worker_stuck. One struct + one thread
        // handle for the life of the process beats a use-after-free in
        // a thread we could not join.
        return;
    }
    if (w->stop_event) { CloseHandle(w->stop_event); w->stop_event = NULL; }
    if (w->device_path) { free(w->device_path); w->device_path = NULL; }
    DeleteCriticalSection(&w->lock);
    free(w);
}

void SpdifWatcher_Start(SpdifWatcher* w) {
    if (!w || !w->stop_event || !w->device_path) return;
    // NOT OVER A WORKER THAT NEVER EXITED (audit 2 W1). A timed-out Stop()
    // clears `running` and leaves that worker alive, reading dev_handle and
    // waiting on stop_event; starting again reset the event under it,
    // opened a new handle into the field it reads (leaking the first), and
    // ran a second worker on the same struct. This watcher stays stopped.
    if (InterlockedCompareExchange(&w->worker_stuck, 0, 0)) return;
    if (InterlockedCompareExchange(&w->running, 1, 0) != 0) return; // already running
    ResetEvent(w->stop_event);
    // Re-arm loss detection, so a stop/start cycle reports an absent input
    // again rather than staying latched from the previous run.
    EnterCriticalSection(&w->lock);
    w->absent_count = 0;
    w->lost_fired   = 0;
    LeaveCriticalSection(&w->lock);
    // Open our own handle. SHARE_READ|WRITE so the engine's separate
    // open of the same interface doesn't conflict — the kernel driver
    // accepts multiple opens for control transfers.
    w->dev_handle = CreateFileW(w->device_path,
                                GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    if (w->dev_handle == INVALID_HANDLE_VALUE) {
        w->dev_handle = NULL;
        InterlockedExchange(&w->running, 0);
        return;
    }
    w->worker = CreateThread(NULL, 0, worker_thread, w, 0, NULL);
    if (!w->worker) {
        CloseHandle(w->dev_handle);
        w->dev_handle = NULL;
        InterlockedExchange(&w->running, 0);
    }
}

void SpdifWatcher_Stop(SpdifWatcher* w) {
    if (!w) return;
    if (InterlockedCompareExchange(&w->running, 0, 1) != 1) return; // not running
    if (w->stop_event) SetEvent(w->stop_event);
    if (w->worker) {
        // The worker polls with 1 s control-transfer timeouts, so a
        // healthy thread exits well inside this. If it does NOT, we must
        // not close its handles or let Destroy free the struct out from
        // under it — flag it and leave everything alone.
        if (WaitForSingleObject(w->worker, 10000) != WAIT_OBJECT_0) {
            InterlockedExchange(&w->worker_stuck, 1);
            return;
        }
        CloseHandle(w->worker);
        w->worker = NULL;
    }
    if (w->dev_handle) {
        CloseHandle(w->dev_handle);
        w->dev_handle = NULL;
    }
}

void SpdifWatcher_SetAutoSync(SpdifWatcher* w, int on) {
    if (!w) return;
    EnterCriticalSection(&w->lock);
    w->auto_sync_on = on ? 1 : 0;
    if (!on) {
        // Reset hysteresis so next time auto goes back on we re-evaluate.
        w->stable_count = 0;
        w->last_observed_rate = 0;
    }
    LeaveCriticalSection(&w->lock);
}

void SpdifWatcher_SetCallback(SpdifWatcher* w, SpdifAutoSyncCb cb, void* user) {
    if (!w) return;
    EnterCriticalSection(&w->lock);
    w->cb      = cb;
    w->cb_user = user;
    LeaveCriticalSection(&w->lock);
}

void SpdifWatcher_SetSignalLostCallback(SpdifWatcher* w,
                                        SpdifSignalLostCb cb,
                                        void* user) {
    if (!w) return;
    EnterCriticalSection(&w->lock);
    w->lost_cb   = cb;
    w->lost_user = user;
    LeaveCriticalSection(&w->lock);
}
