// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_fwflash.cpp - "Update firmware..." from the panel's device menu:
// the flashing itself. The protocol is engine/emusbk_fwupdate.h, the dialog
// emusbk_panel_fwupdate.c and what the two share emusbk_fwupdate_ipc.h; the
// captures it is built on are docs/emu-control-surface.md, "The flashing
// protocol".
//
// Runs in the PANEL's process, on a worker thread of its own (since the
// suite's split by job, docs/hub-move-plan.md step 3 - the hub service ran
// it before): a utility, which has its own access to the box. The hub
// service is reached only through named objects and shared memory, so
// nothing here depends on it running.
//
// THE FLASH MUST BE THE ONLY TRAFFIC ON THE BOX. Everything that could reach
// it is shut out first, in an order that leaves no gap:
//   1. A HOST already holding the box's own entry (rule A's event) means it
//      is in use: refused before anything is touched.
//   2. The FWBUSY event: from here a host's own entry refuses the box at
//      init() and start() (emusbk_asio.cpp), and the hub service's box
//      thread sends it nothing and reads nothing from it - a stream opened
//      mid-flash would send its alt setting and rate to a box in its
//      bootloader. Then rule A's question is asked again, for a host that
//      arrived in between.
//   3. Rule A's HELD event, created here as a host would: the hub yields the
//      box - its routes, the bridges' and virtuals' direct routes, the
//      captures, Identify, the calibration all ask that one event.
//   4. The box thread's pass that may have been talking to the box when the
//      FWBUSY event appeared is waited out: its heartbeat moves once a pass
//      (BoxThreadLetGo).
//   5. Then the box must be IDLE by its device block - nothing streaming,
//      no buffers, no owner, no hub claim. A box something still holds is
//      refused, never taken from it.
// All of it is undone in reverse when the flash is over - and the box thread
// then treats the box as freshly connected, because the reboot put every
// setting back to its power-up default. If this process dies on the way,
// Windows closes both events with it: nothing stays held.
//
// Nothing can cancel a flash once its first part is written: a half-written
// box is worse than a late one. The panel's Exit is refused while it runs
// (EmusbkFwUpdateRunning).

#include "emusbk_fwupdate_ipc.h"
#include "emusbk_hubd_ipc.h"                 // EMUSBK_HUBD_WAKE_NAME
#include "../../engine/emusbk_fwupdate.h"
#include "../../engine/emusbk_engine.h"      // EngineEnumerateDevices
#include "../../engine/emusbk_boxctl.h"      // EmuBoxReadFirmware
#include "../../engine/emusbk_box_hold.h"    // rule A's question, and the fwbusy one
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_limits.h"      // EMUSBK_MAX_DEVICES
#include "../../hub/emusbk_box_status_block.h" // the box thread's heartbeat
#include "../../hub/emusbk_aggregate_cfg.h"  // EmuAggregateOwnerOf: a member is not updated

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

// The hub service's supervisor runs a pass now: it yields the box at once
// rather than on its next tick. No service: nothing to wake.
void HubWake() {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, EMUSBK_HUBD_WAKE_NAME);
    if (!e) return;
    SetEvent(e);
    CloseHandle(e);
}

int ProcessAlive(LONG pid) {
    if (pid <= 0) return 0;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!p) return GetLastError() != ERROR_INVALID_PARAMETER;   // no such process
    DWORD code = 0;
    const int alive = GetExitCodeProcess(p, &code) && code == STILL_ACTIVE;
    CloseHandle(p);
    return alive;
}

// 4. The hub service's box thread lets go of the box. It skips every box
// whose FWBUSY event exists (step 2), checking at that box's turn in each
// pass - so the pass running when the event appeared may have checked a
// moment before and be talking to the box now. Once its heartbeat has moved
// that pass is complete, and every later one sees the event. 1 = let go:
// the heartbeat moved, or no box thread is running at all (no block, or
// its publisher is gone - one that starts later sees the event on its first
// pass). 0 = a box thread that is alive did not come round within wait_ms.
int BoxThreadLetGo(unsigned wait_ms) {
    LONG hb0 = 0, pid0 = 0;
    if (!EmusbkBoxStatusHeartbeat(&hb0, &pid0) || !ProcessAlive(pid0)) return 1;
    const ULONGLONG t0 = GetTickCount64();
    for (;;) {
        Sleep(20);
        LONG hb = 0, pid = 0;
        if (EmusbkBoxStatusHeartbeat(&hb, &pid)) {
            if (hb != hb0 || pid != pid0) return 1;     // a pass ended, or a new hub
        } else if (!ProcessAlive(pid0)) {
            return 1;                                    // the service ended
        }
        if (GetTickCount64() - t0 >= wait_ms) return 0;
    }
}

SRWLOCK         g_lock    = SRWLOCK_INIT;   // start / shutdown / the thread handle
HANDLE          g_section = NULL;
EmusbkFwStatus* g_st      = NULL;
HANDLE          g_thread  = NULL;

// The job, copied out of the panel's section by Start.
wchar_t         g_inst[128];
unsigned char*  g_image   = NULL;
unsigned        g_len     = 0;

int EnsureSection() {
    if (g_st) return 1;
    g_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                   (DWORD)sizeof(EmusbkFwStatus), EMUSBK_FWUPDATE_SECTION_NAME);
    if (!g_section) return 0;
    g_st = (EmusbkFwStatus*)MapViewOfFile(g_section, FILE_MAP_ALL_ACCESS, 0, 0,
                                          sizeof(EmusbkFwStatus));
    if (!g_st) { CloseHandle(g_section); g_section = NULL; return 0; }
    return 1;
}

// Every write of the block is bracketed: odd seq = a write in progress. One
// writer at a time - Start before the worker exists, then the worker alone.
void Begin() { InterlockedIncrement(&g_st->seq); }
void End()   { InterlockedIncrement(&g_st->seq); }

void Publish(LONG phase, const wchar_t* msg) {
    Begin();
    g_st->phase = phase;
    if (msg) wcsncpy_s(g_st->message, _countof(g_st->message), msg, _TRUNCATE);
    End();
}

void Fail(int box_intact, const wchar_t* msg) {
    Begin();
    g_st->phase      = EMUSBK_FW_FAILED;
    g_st->box_intact = box_intact;
    wcsncpy_s(g_st->message, _countof(g_st->message), msg, _TRUNCATE);
    End();
}

void Progress(void* /*user*/, unsigned done, unsigned total) {
    Begin();
    g_st->parts_done  = (LONG)done;
    g_st->parts_total = (LONG)total;
    End();
}

int ThreadRunning() {
    return g_thread && WaitForSingleObject(g_thread, 0) == WAIT_TIMEOUT;
}

// The box by its instance id among those connected now: its interface path
// and model. 0 when it is not connected.
int FindBox(const wchar_t* inst, wchar_t* path, size_t cch, unsigned* pid) {
    EmusbkDeviceInfo devs[EMUSBK_MAX_DEVICES];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) return 0;
    for (int i = 0; i < n; i++) {
        if (_wcsicmp(devs[i].instance_id, inst) != 0) continue;
        wcsncpy_s(path, cch, devs[i].interface_path, _TRUNCATE);
        if (pid) *pid = devs[i].pid;
        return 1;
    }
    return 0;
}

// A MEMBER OF AN AGGREGATE IS NOT UPDATED (owner, 2026-10-29): it belongs to
// the aggregate, playing or not - take it out of the aggregate first.
int BoxIsMember(const wchar_t* inst) {
    wchar_t hk[32];
    _snwprintf_s(hk, _countof(hk), _TRUNCATE, EMUSBK_HW_KEY_FMT_W, EmuFnv1aHashW(inst));
    return EmuAggregateOwnerOf(hk, NULL, 0);
}

LONG VersionWord(const EmuFirmwareInfo* fw) {
    return fw && fw->valid ? (LONG)((fw->major << 8) | fw->minor) : -1;
}

// The box rebooted: wait for it to be connected again and answer its
// firmware read. Up to WAITBACK_MS - the captures saw it back in under
// 0.3 s, but Windows re-enumerating and re-binding the driver takes longer.
//
// BOUNDED BY THE CLOCK, not by a count of attempts (2026-10-31). A box that
// is back on the bus but answers nothing makes each firmware read wait out
// its own 1 s timeout, and 37 attempts of that ran close to a minute while
// the dialog said "restarting". The text the dialog shows during the wait
// promises the same 20 s (EMUSBK_FW_RESTARTING, below).
//
// THE BOX THAT COMES BACK HUNG (2026-12-23). The 0202 reboots at Finish and
// re-enumerates, then answers nothing until it is unplugged - on Windows
// (2026-10-31) and twice on Linux; the re-enumeration's own bus reset does
// not clear it. The 0404 and the Tracker Pre come back running. So a box
// that is CONNECTED but has not answered HUNG_READS reads in a row is asked
// for the replug at once, and the wait becomes the replug's (REPLUG_MS): the
// box after the replug ends the update Done. The same rule as the Linux and
// Mac services (macos/hubd/fw_flash.h, HubdFwBoxHung).
#define WAITBACK_MS 20000u
#define REPLUG_MS   120000u
#define HUNG_READS  2
int WaitBack(const wchar_t* inst, EmuFirmwareInfo* fw) {
    ULONGLONG deadline = GetTickCount64() + WAITBACK_MS;
    int silent = 0, hung = 0;
    Sleep(1500);                              // let it leave the bus first
    while (GetTickCount64() < deadline) {
        wchar_t path[512];
        if (FindBox(inst, path, _countof(path), NULL)) {
            if (EmuBoxReadFirmware(path, fw) == 0) return 1;
            if (!hung && ++silent >= HUNG_READS) {
                hung = 1;
                deadline = GetTickCount64() + REPLUG_MS;
                Publish(EMUSBK_FW_RESTARTING, L"The firmware was written and the box restarted, but it does "
                                              L"not answer. Unplug the box and plug it in again: its new "
                                              L"version shows here when it is back.");
            }
        } else {
            silent = 0;                       // not connected (being replugged): waited for
        }
        Sleep(500);
    }
    return 0;
}

DWORD WINAPI Worker(LPVOID) {
    const unsigned int hash = EmuFnv1aHashW(g_inst);
    char  evname[80];
    HANDLE ev_busy = NULL, ev_held = NULL;
    wchar_t m[240];

    // 0. Made a member since the start was accepted.
    if (BoxIsMember(g_inst)) {
        Fail(1, L"This box is a member of an aggregate - take it out of the aggregate first.");
        goto out;
    }
    // 1. A host holds the box's own entry: it is in use. Nothing touched.
    if (EmuBoxHeldByHostHash(hash)) {
        Fail(1, L"A program has this box open. Close it and try again.");
        goto out;
    }
    // 2. From here no host's entry opens it; then ask again, for one that
    // opened it in between.
    EmuBoxFwBusyEventNameA(hash, evname, sizeof(evname));
    ev_busy = CreateEventA(NULL, TRUE, FALSE, evname);
    if (!ev_busy) {
        Fail(1, L"Could not lock the box for the update.");
        goto out;
    }
    if (EmuBoxHeldByHostHash(hash)) {
        Fail(1, L"A program opened this box just now. Close it and try again.");
        goto out;
    }
    // 3. The hub yields it, as to a host.
    EmuBoxHeldEventNameA(hash, evname, sizeof(evname));
    ev_held = CreateEventA(NULL, TRUE, FALSE, evname);
    if (!ev_held) {
        Fail(1, L"Could not lock the box for the update.");
        goto out;
    }
    HubWake();
    // 4. The box thread lets go of it (it has skipped the box since step 2).
    if (!BoxThreadLetGo(5000)) {
        Fail(1, L"The hub service did not let go of the box. Try again.");
        goto out;
    }
    // 5. And it must be idle: nothing streaming, nothing claiming it. The
    // block only - the held event is now our own.
    if (EmusbkFwBlockBusy(hash)) {
        Fail(1, L"This box is in use - stop audio playing to or from it (the mixer, "
                L"a route, an aggregate) and try again.");
        goto out;
    }

    {
        wchar_t path[512];
        unsigned pid = 0;
        if (!FindBox(g_inst, path, _countof(path), &pid)) {
            Fail(1, L"The box is not connected.");
            goto out;
        }
        if (!EmuFwPidSupported(pid)) {
            Fail(1, L"This firmware is not for this model.");
            goto out;
        }
        EmuFirmwareInfo before;
        (void)EmuBoxReadFirmware(path, &before);
        Begin();
        g_st->version_before = VersionWord(&before);
        End();

        EmuTransport* t = EmuTransportOpen(path, NULL);
        if (!t) {
            Fail(1, L"Could not open the box.");
            goto out;
        }
        Publish(EMUSBK_FW_WRITING, L"Writing the firmware - do not disconnect or "
                                   L"switch off the box.");
        EmuFwOutcome o;
        const int rc = EmuFwFlash(t, g_image, g_len, Progress, NULL, &o);
        EmuTransportClose(t);

        if (rc != EMU_FW_OK) {
            if (rc == EMU_FW_PART_FAILED || o.wrote_any) {
                _snwprintf_s(m, _countof(m), _TRUNCATE,
                    L"The update stopped at part %u of %u (status %u, error %u). The "
                    L"box's firmware is incomplete: do not switch it off - run the "
                    L"update again.", o.parts_done + 1, o.parts_total, o.box_status,
                    o.os_error);
                Fail(0, m);
            } else {
                _snwprintf_s(m, _countof(m), _TRUNCATE,
                    L"The box did not start the update (status %u, error %u). Nothing "
                    L"was changed.", o.box_status, o.os_error);
                Fail(1, m);
            }
            goto out;
        }

        // The 0202 comes back answering nothing until it is replugged
        // (WaitBack): say what to do while waiting, not only after.
        Publish(EMUSBK_FW_RESTARTING, L"The box is restarting\x2026 If it does not come back "
                                      L"within 20 seconds, unplug the box and plug it in again.");
        EmuFirmwareInfo after;
        if (!WaitBack(g_inst, &after)) {
            Fail(0, L"The firmware was written, but the box did not come back. Switch "
                    L"it off and on again; if it still does not appear, run the update "
                    L"again.");
            goto out;
        }
        Begin();
        g_st->version_after = VersionWord(&after);
        End();
        _snwprintf_s(m, _countof(m), _TRUNCATE,
            L"Done. The box now runs firmware %d.%02d (built %02d.%02d.%04d).",
            after.major, after.minor, after.day, after.month, after.year);
        Publish(EMUSBK_FW_DONE, m);
    }

out:
    // Undone: the box thread takes the box back first, as freshly connected
    // (and a host's own entry may open it again - one event is both), then
    // the hub.
    if (ev_busy) CloseHandle(ev_busy);
    if (ev_held) CloseHandle(ev_held);
    HubWake();
    free(g_image);
    g_image = NULL;
    g_len   = 0;
    return 0;
}

} // namespace

// ---------------------------------------------------------------------
// Entry points, for the panel's dialog (emusbk_panel_fwupdate.c) and its Exit.
// ---------------------------------------------------------------------

// Start updating the box with this instance id, from the image the panel put
// in the job section (EMUSBK_FWJOB_SECTION_NAME). Everything is checked again
// here; the panel's checks are for its dialog only. Returns one of
// EMUSBK_FW_START_*; the flash runs on, and reports through the status block.
extern "C" int __cdecl EmusbkFwUpdateStart(const wchar_t* instance_id, int image_len) {
    if (!instance_id || !instance_id[0] || image_len <= 0 ||
        (unsigned)image_len > EMUSBK_FWJOB_IMAGE_MAX) {
        return EMUSBK_FW_START_BAD;
    }
    AcquireSRWLockExclusive(&g_lock);
    int rc = EMUSBK_FW_START_OK;
    HANDLE job_map = NULL;
    const EmusbkFwJob* job = NULL;
    unsigned char* copy = NULL;

    if (ThreadRunning()) { rc = EMUSBK_FW_START_RUNNING; goto done; }
    if (!EnsureSection()) { rc = EMUSBK_FW_START_FAILED; goto done; }

    // THE JOB: the panel's section, read-only, copied out at once.
    job_map = OpenFileMappingW(FILE_MAP_READ, FALSE, EMUSBK_FWJOB_SECTION_NAME);
    if (job_map) {
        job = (const EmusbkFwJob*)MapViewOfFile(job_map, FILE_MAP_READ, 0, 0, sizeof(EmusbkFwJob));
    }
    if (!job || job->struct_size != (LONG)sizeof(EmusbkFwJob) || job->image_len != image_len ||
        _wcsnicmp(job->instance_id, instance_id, _countof(job->instance_id)) != 0) {
        rc = EMUSBK_FW_START_NO_JOB;
        goto done;
    }
    copy = (unsigned char*)malloc((size_t)image_len);
    if (!copy) { rc = EMUSBK_FW_START_FAILED; goto done; }
    memcpy(copy, job->image, (size_t)image_len);

    // ONLY AN IMAGE WE HAVE SEEN FLASH CORRECTLY, by SHA-256 - checked on the
    // copy, the bytes that will be sent.
    if (!EmuFwFindImage(copy, (size_t)image_len)) { rc = EMUSBK_FW_START_UNKNOWN; goto done; }
    {
        wchar_t path[512];
        unsigned pid = 0;
        if (!FindBox(instance_id, path, _countof(path), &pid)) { rc = EMUSBK_FW_START_NOT_FOUND; goto done; }
        if (!EmuFwPidSupported(pid)) { rc = EMUSBK_FW_START_MODEL; goto done; }
        if (BoxIsMember(instance_id)) { rc = EMUSBK_FW_START_MEMBER; goto done; }
        if (EmusbkFwBoxInUse(EmuFnv1aHashW(instance_id))) { rc = EMUSBK_FW_START_IN_USE; goto done; }
    }

    if (g_thread) { CloseHandle(g_thread); g_thread = NULL; }
    wcsncpy_s(g_inst, _countof(g_inst), instance_id, _TRUNCATE);
    free(g_image);
    g_image = copy;
    g_len   = (unsigned)image_len;
    copy    = NULL;
    Begin();
    {
        const LONG seq = g_st->seq;
        memset(g_st, 0, sizeof(*g_st));
        g_st->seq            = seq;              // still odd: mid-write
        g_st->struct_size    = (LONG)sizeof(*g_st);
        g_st->phase          = EMUSBK_FW_PREPARING;
        g_st->version_before = -1;
        g_st->version_after  = -1;
        g_st->box_intact     = 1;
        wcsncpy_s(g_st->instance_id, _countof(g_st->instance_id), g_inst, _TRUNCATE);
        wcsncpy_s(g_st->message, _countof(g_st->message), L"Preparing the box\x2026", _TRUNCATE);
    }
    End();
    g_thread = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
    if (!g_thread) {
        free(g_image);
        g_image = NULL;
        g_len   = 0;
        Fail(1, L"Could not start the update.");
        rc = EMUSBK_FW_START_FAILED;
    }

done:
    free(copy);
    if (job) UnmapViewOfFile((LPCVOID)job);
    if (job_map) CloseHandle(job_map);
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

// Is an update running - preparing, writing, or waiting for the rebooted box?
// The panel refuses its Exit while it is: the writing is never cut short, and
// ending the process would cut it.
extern "C" int __cdecl EmusbkFwUpdateRunning(void) {
    AcquireSRWLockExclusive(&g_lock);
    const int running = ThreadRunning();
    ReleaseSRWLockExclusive(&g_lock);
    return running;
}
