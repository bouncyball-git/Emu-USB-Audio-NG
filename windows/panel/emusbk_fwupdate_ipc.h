// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_fwupdate_ipc.h - "Update firmware..." on the panel's device menu:
// what the dialog (emusbk_panel_fwupdate.c) and the flasher
// (emusbk_fwflash.cpp) share. The flashing itself is engine/emusbk_fwupdate.h.
//
// Both run in the PANEL's process since the suite's split by job
// (docs/hub-move-plan.md, step 3); the hub service ran the flasher before,
// which is why the two still talk through the sections below rather than
// through memory - kept as they were, so the checks are the ones that ran.
//
// How it runs:
//   1. The dialog reads the .pkg the user picked, checks it is a known image
//      (EmuFwFindImage), writes it into the JOB section below, and calls
//      EmusbkFwUpdateStart (the box's instance id, the image's length). The
//      flasher copies the image out of the section and checks everything
//      again before it returns - the dialog may close the section then.
//   2. The flasher runs on its own thread and reports through the STATUS
//      block, which the dialog maps READ-ONLY (plain loads: an Interlocked op
//      writes, and faults on a read-only view). The writer brackets every
//      update with `seq` (odd while writing); the reader copies until it sees
//      the same even value before and after.
//   3. DONE: the box rebooted and reported its new version. FAILED: message
//      says why, and `box_intact` whether the box was left as it was.
//
// Nothing here can be cancelled once the first part is written: a half-
// written box is worse than a slow one, so the dialog offers no Cancel, and
// the panel refuses to exit while an update runs (EmusbkFwUpdateRunning).

#ifndef EMUSBK_FWUPDATE_IPC_H
#define EMUSBK_FWUPDATE_IPC_H

#include <windows.h>

#include "../../engine/emusbk_contract.h"   // EmuSharedState, EmuDeviceStateMapNameA
#include "../../engine/emusbk_box_hold.h"   // EmuBoxHeldByHostHash

#ifdef __cplusplus
extern "C" {
#endif

#define EMUSBK_FWJOB_SECTION_NAME     L"Local\\emusbk_fwjob_v1"
#define EMUSBK_FWUPDATE_SECTION_NAME  L"Local\\emusbk_fwupdate_v1"

// The largest image the job carries (engine/emusbk_fwupdate.h, EMU_FW_IMAGE_MAX).
#define EMUSBK_FWJOB_IMAGE_MAX        (512u * 1024u)

typedef struct EmusbkFwJob {
    LONG  struct_size;              // sizeof(EmusbkFwJob)
    LONG  image_len;
    WCHAR instance_id[128];         // the box the panel means
    BYTE  image[EMUSBK_FWJOB_IMAGE_MAX];
} EmusbkFwJob;

// phase
#define EMUSBK_FW_IDLE        0
#define EMUSBK_FW_PREPARING   1   // claiming the box, quieting the hub's polling
#define EMUSBK_FW_WRITING     2   // parts_done of parts_total
#define EMUSBK_FW_RESTARTING  3   // Finish sent; waiting for the box to come back
#define EMUSBK_FW_DONE        4   // version_after holds what it reports now
#define EMUSBK_FW_FAILED      5   // message says why; box_intact says how bad

// EmusbkFwUpdateStart's result.
#define EMUSBK_FW_START_OK            0
#define EMUSBK_FW_START_RUNNING     (-1)   // one is already running
#define EMUSBK_FW_START_BAD         (-2)   // no instance id / bad length
#define EMUSBK_FW_START_NO_JOB      (-3)   // the job section is missing or does not match
#define EMUSBK_FW_START_UNKNOWN     (-4)   // not an image we know (EmuFwFindImage)
#define EMUSBK_FW_START_MODEL       (-5)   // not a model this image is for
#define EMUSBK_FW_START_NOT_FOUND   (-6)   // the box is not connected
#define EMUSBK_FW_START_IN_USE      (-7)   // something holds the box (a DAW, a route, the mixer)
#define EMUSBK_FW_START_FAILED      (-8)   // could not start (thread, memory)
#define EMUSBK_FW_START_MEMBER      (-9)   // the box is a member of an aggregate

// A BOX IN USE IS NOT UPDATED (owner, 2026-10-29) - "in use" meaning open,
// playing or not. One answer for the panel's menu and dialog and for the
// service, which asks it again before anything is sent.
//
// The device block: streaming, buffers created, an owner, or the hub's
// claim. A block whose owner is dead is NOT in use: a killed DAW leaves its
// flags set and only the owner clears them (emusbk_panel_devtab.c,
// DevStatusOf), and the panel's own read view keeps that block alive.
// No block at all means nothing has opened the box.
static __inline int EmusbkFwBlockBusy(unsigned int hash) {
    char name[80];
    EmuDeviceStateMapNameA(hash, name, sizeof(name));
    HANDLE m = OpenFileMappingA(FILE_MAP_READ, FALSE, name);
    if (!m) return 0;
    int busy = 0;
    const volatile EmuSharedState* s = (const volatile EmuSharedState*)
        MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(EmuSharedState));
    if (s) {
        // A read-only view: plain loads (an Interlocked op writes, and faults).
        busy = s->streaming || s->buffers_created || s->owner_pid > 0 || s->hub_claim;
        const LONG owner = s->owner_pid;
        if (busy && owner > 0) {
            HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)owner);
            DWORD code = 0;
            if (p) {
                if (GetExitCodeProcess(p, &code) && code != STILL_ACTIVE) busy = 0;
                CloseHandle(p);
            } else if (GetLastError() == ERROR_INVALID_PARAMETER) {
                busy = 0;                        // no such process
            }
        }
        UnmapViewOfFile((LPCVOID)s);
    }
    CloseHandle(m);
    return busy;
}

// In use: a host has the box's own ASIO entry open (rule A - from init(),
// before any buffers), or its device block says so.
static __inline int EmusbkFwBoxInUse(unsigned int hash) {
    return EmuBoxHeldByHostHash(hash) || EmusbkFwBlockBusy(hash);
}

typedef struct EmusbkFwStatus {
    LONG  struct_size;              // sizeof(EmusbkFwStatus)
    volatile LONG seq;              // odd while the service is writing
    LONG  phase;                    // EMUSBK_FW_*
    LONG  parts_done;
    LONG  parts_total;
    LONG  version_before;           // the 0xC3/0x01 version word (major << 8 | minor), -1 unknown
    LONG  version_after;            // likewise, once the box is back
    LONG  box_intact;               // FAILED only: 1 = nothing was written
    WCHAR instance_id[128];         // the box being flashed
    WCHAR message[240];             // one line for the dialog
} EmusbkFwStatus;

// The flasher (emusbk_fwflash.cpp). Start the update of the box with this
// instance id from the image in the job section: one of EMUSBK_FW_START_*,
// at once; the flash runs on and reports through the status block. Running:
// 1 while an update is preparing, writing, or waiting for the box to return.
int __cdecl EmusbkFwUpdateStart(const wchar_t* instance_id, int image_len);
int __cdecl EmusbkFwUpdateRunning(void);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_FWUPDATE_IPC_H
