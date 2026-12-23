// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// fw_flash.h - "Update firmware..." on the Mac: the flash, in the daemon that
// holds the box (fw_flash.c). The protocol is engine/emusbk_fwupdate.h; the
// dialog macos/app/swift/FirmwareDialog.swift; the words and the order of
// the Windows flasher (windows/panel/emusbk_fwflash.cpp).
#ifndef EMUSBK_HUBD_FW_FLASH_H
#define EMUSBK_HUBD_FW_FLASH_H
#include <stdint.h>
#include <wchar.h>
#include "../../engine/emusbk_fwinfo.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {                                  // phase
    HUBD_FW_IDLE = 0, HUBD_FW_PREPARING, HUBD_FW_WRITING, HUBD_FW_RESTARTING, HUBD_FW_DONE, HUBD_FW_FAILED,
};
enum {                                  // fw_start's answer (the Windows EMUSBK_FW_START_*)
    HUBD_FW_START_OK = 0, HUBD_FW_START_RUNNING, HUBD_FW_START_UNKNOWN, HUBD_FW_START_MODEL,
    HUBD_FW_START_NOT_FOUND, HUBD_FW_START_IN_USE, HUBD_FW_START_BAD, HUBD_FW_START_FAILED,
    HUBD_FW_START_MEMBER,               // an aggregate's member (appended: an older app reads it as a failure)
};

typedef struct HubdFwStatus {
    int      phase;
    uint32_t hash;                      // the box
    unsigned parts_done, parts_total;
    int      box_intact;                // 1 = nothing was written (a failure left the box as it was)
    int      version_after;             // major << 8 | minor once it is back, -1 before
    char     message[300];
} HubdFwStatus;

// Main queue. The caller has checked the box and stopped everything of its
// own on it; this marks it held (the hub yields it, its box thread leaves it
// alone: the FWBUSY and HELD named events, as the Windows flasher makes
// them), copies the image and writes it on a thread of its own.
int  HubdFwBegin(uint32_t hash, const wchar_t* path, const unsigned char* img, unsigned len);
void HubdFwStatusGet(HubdFwStatus* out);        // any thread
int  HubdFwBusy(uint32_t hash);                 // 1 while this box is being updated (or restarting after)
// Main queue: a box arrived (its firmware read) - the updated one coming back.
void HubdFwBoxBack(uint32_t hash, const EmuFirmwareInfo* fw);
// Main queue, about once a second: the box that does not come back.
void HubdFwTick(void);

// THE BOX THAT COMES BACK HUNG. The 0202 reboots at Finish and re-enumerates
// in the same second, then answers no request until it is unplugged
// (Windows 2026-10-31, Linux 2026-12-23 twice: its alt setting timed out
// for a minute; the re-enumeration's own bus reset does not clear it). The
// 0404 and the Tracker Pre come back running. The daemon asks a returning
// box its firmware version before anything else and, if it does not
// answer, does not bring it up: the update stays RESTARTING, asks for the
// replug at once and waits up to two minutes for it; the box seen after
// the replug ends it Done. The same rule as the Windows flasher's WaitBack.
//
// 1 while the box with this hash is expected back from its update: its
// image went in whole and it has not been seen running since.
int  HubdFwAwaitingBox(uint32_t hash);
// Main queue: it came back and does not answer. Once per update.
void HubdFwBoxHung(uint32_t hash);

#ifdef __cplusplus
}
#endif
#endif
