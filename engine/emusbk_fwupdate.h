// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_fwupdate.h - flashing a box's firmware, the way E-MU's own updater
// does it (UFU updater.exe 1.1.0.0 with EMU_USB_AUDIO_2007-11-19_v8.04.pkg).
//
// RECOVERED from updater.exe and emusba10.sys, then CAPTURED with USBPcap
// while the stock updater flashed two 0404s (8.04 -> 8.04 and 4.03 -> 8.04,
// 2026-10-29). The whole account is docs/emu-control-surface.md, "The
// flashing protocol"; the short of it:
//
//   Start   0xC3 / 0x04  wValue = size >> 16, wIndex = size & 0xFFFF, 8 bytes in:
//                        u32 status (0 = ok), u32 part size (0x40 on every box seen)
//   Part    0x43 / 0x05  the image in order, part size bytes each, the last short
//   Status  0xC3 / 0x00  4 bytes in after EVERY part: u32 0 = ok
//   Finish  0xC3 / 0x06  4 bytes in - and the box reboots: one box answered 0,
//                        the other dropped off the bus mid-request. Either is
//                        success; the box coming back and reporting its
//                        version is the real check.
//
// The image is sent EXACTLY as the .pkg holds it - encrypted, decoded by the
// box's bootloader - so this code never looks inside it. It only checks that
// the file is one we have seen flash correctly (EmuFwFindImage, by SHA-256):
// a damaged or foreign file is never sent to a box.
//
// TIMING: the first part takes ~0.9 s (the box erasing), every later one
// ~1.1 ms plus ~0.15 ms for its status. The whole 8.04 image went in 5.4-5.6 s.
//
// This file is the protocol and the image check only. Keeping everything
// else off the box for the duration - streams, the hub's polling - is the
// caller's job (windows/panel/emusbk_fwflash.cpp).

#ifndef EMUSBK_FWUPDATE_H
#define EMUSBK_FWUPDATE_H

#include <stddef.h>
#include "emusbk_transport.h"     // EmuTransport

#ifdef __cplusplus
extern "C" {
#endif

// The requests, as captured.
#define EMU_FW_RT_IN           0xC3u    // IN  | VENDOR | OTHER
#define EMU_FW_RT_OUT          0x43u    // OUT | VENDOR | OTHER
#define EMU_FW_REQ_STATUS      0x00u
#define EMU_FW_REQ_START       0x04u
#define EMU_FW_REQ_PART        0x05u
#define EMU_FW_REQ_FINISH      0x06u

// The part size the updater uses when the box's Start reply carries none.
#define EMU_FW_PART_DEFAULT    64u
// The largest part sent: what every box asked for (0x40), and the most a
// host-to-device control transfer may carry through our transport, which
// refuses a longer one BEFORE sending it (transport_win.c). A box asking for
// more is refused before a single byte is written, rather than trusted.
#define EMU_FW_PART_MAX        64u

// The largest image accepted at all (the 8.04 package is 228 336 bytes).
#define EMU_FW_IMAGE_MAX       (512u * 1024u)

// One firmware image this project has seen flash correctly.
typedef struct EmuFwImage {
    unsigned char sha256[32];
    unsigned      size;
    int           major, minor;      // what the box reports after it (0xC3/0x01)
    int           year, month, day;  // its build date, as the box reports it
    const char*   file_name;         // as E-MU shipped it
} EmuFwImage;

// The models E-MU's updater flashes with these images: 0202, 0404, Tracker
// Pre. NOT the 0204 - it is not in the updater's database, and its own
// firmware (0.00, 2010) exists nowhere we know of.
int EmuFwPidSupported(unsigned pid);

// The known image this data is, or NULL. Compares size, then SHA-256.
const EmuFwImage* EmuFwFindImage(const unsigned char* data, size_t len);

// The newest known image (by build date): what the panel names as the one
// to use, with its SHA-256.
const EmuFwImage* EmuFwLatestImage(void);

// SHA-256 of `len` bytes (FIPS 180-4), portable.
void EmuFwSha256(const void* data, size_t len, unsigned char out[32]);

// Progress: `done` of `total` parts written and acknowledged. Called from the
// flashing thread after every part.
typedef void (*EmuFwProgressFn)(void* user, unsigned done, unsigned total);

#define EMU_FW_OK              0
#define EMU_FW_BAD_ARG       (-1)
#define EMU_FW_START_FAILED  (-2)  // Start refused or not answered: NOTHING was written
#define EMU_FW_PART_SIZE     (-3)  // the box asked for a part size out of range: nothing written
#define EMU_FW_PART_FAILED   (-4)  // a part or its status failed: the box is HALF-WRITTEN

typedef struct EmuFwOutcome {
    unsigned part_size;      // what the box asked for (or the default)
    unsigned parts_total;
    unsigned parts_done;     // acknowledged with status 0
    int      wrote_any;      // 1 once the first part went out - the box is no longer intact
    int      finish_reply;   // 1 = Finish answered 0, 0 = the box left the bus first (fine)
    unsigned box_status;     // the non-zero status that stopped it, if any
    unsigned os_error;       // the transport's OS code where a transfer failed
} EmuFwOutcome;

// Flash `img` (len bytes) to the box behind `t`. Nothing else may talk to
// the box meanwhile. On EMU_FW_OK the box is rebooting: it leaves the bus
// and comes back as a new connection a few hundred ms later.
int EmuFwFlash(EmuTransport* t, const unsigned char* img, unsigned len,
               EmuFwProgressFn progress, void* user, EmuFwOutcome* out);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_FWUPDATE_H
