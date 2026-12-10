// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_fwinfo.h - the firmware version block, and how to read it.
//
// DECODED 2026-09-20 by capturing the native E-mu control panel with
// USBPcap and matching the bytes to the About box it was filling. This is
// the one piece of device information the project could not previously
// obtain: bcdDevice is 0x0100 on every model (a family constant), and
// GET_MEM / GET_STAT stall at every shape swept (448 of them on the 0404).
//
// The request is a VENDOR read with recipient OTHER - not device, not
// interface, which is why nothing standard finds it:
//
//     bmRequestType 0xC3   (IN | vendor | other)
//     bRequest      0x01
//     wValue        0x0000
//     wIndex        0x0000
//     wLength       32
//
// It is device-to-host and writes nothing, so it is safe to issue beside a
// running stream, exactly like the S/PDIF readouts.
//
// MEASURED on all three boxes here:
//
//     0404         8.04   built 19.11.07   tail all 00
//     Tracker Pre  8.04   built 19.11.07   tail all 00     (byte-identical)
//     0204         0.00   built 17.11.10   tail all FF, [10..11] = BB 40
//     0202         4.03   built 13.07.06   [8] = 01, rest 00   (2026-10-31)
//
// The 0204's 0.00 is THE DEVICE'S OWN ANSWER, not a misread - the bytes
// really are 00 00. Show it honestly rather than inventing a number.
//
// Do NOT read the 0204's 0xFF tail as evidence about its erased serial
// string: the Tracker Pre's serial is equally erased and its tail is all
// zeros, so the tail tracks the 2010 firmware generation, not serial
// health. See project-serial-string-erased-on-two-boxes.
//
// The decode below is shared rather than repeated: engine/emusbk_boxctl.c
// reads the block through the transport, engine/emusbk_descfmt.c prints it
// from the descriptor probe's own read callback, and the panels show it.
// One copy, so they cannot drift.

#ifndef EMUSBK_FWINFO_H
#define EMUSBK_FWINFO_H

#ifdef __cplusplus
extern "C" {
#endif

// The setup packet, as constants rather than magic numbers at each site.
#define EMU_FWINFO_BMREQUESTTYPE 0xC3u
#define EMU_FWINFO_BREQUEST      0x01u
#define EMU_FWINFO_WVALUE        0x0000u
#define EMU_FWINFO_WINDEX        0x0000u
#define EMU_FWINFO_LENGTH        32u

typedef struct EmuFirmwareInfo {
    int           valid;        // 0 when the read failed or was too short
    unsigned      bytes;        // how many bytes actually came back
    unsigned char raw[EMU_FWINFO_LENGTH];

    unsigned      version_raw;  // [6..7] little-endian
    int           major;        // high byte of version_raw
    int           minor;        // low byte  - PRINT WITH TWO DIGITS: 8.04

    unsigned      date_raw;     // [4..5] little-endian
    int           day;          // 1..31, 0 when date_raw is 0
    int           month;        // 1..12
    int           year;         // full year, e.g. 2007
} EmuFirmwareInfo;

// Decode the 32-byte reply. `n` is what the read returned; anything short
// of 8 bytes leaves the struct zeroed with valid = 0, because the version
// and the date both live in the first eight.
//
// The date is DOS-packed with a **2000** epoch, not the usual 1980:
// day = v & 0x1F, month = (v >> 5) & 0x0F, year = 2000 + ((v >> 9) & 0x7F).
// Confirmed against two independent dates - 0x0F73 -> 19.11.2007 and
// 0x1571 -> 17.11.2010 - so the epoch is measured, not fitted to one
// sample.
static __inline void EmuFirmwareDecode(const unsigned char* r, unsigned n,
                                       EmuFirmwareInfo* out) {
    unsigned i;
    if (!out) return;
    for (i = 0; i < EMU_FWINFO_LENGTH; i++) out->raw[i] = 0;
    out->valid = 0;
    out->bytes = 0;
    out->version_raw = out->date_raw = 0;
    out->major = out->minor = 0;
    out->day = out->month = out->year = 0;
    if (!r || n < 8) return;

    out->bytes = (n > EMU_FWINFO_LENGTH) ? EMU_FWINFO_LENGTH : n;
    for (i = 0; i < out->bytes; i++) out->raw[i] = r[i];

    out->date_raw    = (unsigned)r[4] | ((unsigned)r[5] << 8);
    out->version_raw = (unsigned)r[6] | ((unsigned)r[7] << 8);
    out->major = (int)((out->version_raw >> 8) & 0xFF);
    out->minor = (int)(out->version_raw & 0xFF);
    if (out->date_raw) {
        out->day   = (int)(out->date_raw & 0x1F);
        out->month = (int)((out->date_raw >> 5) & 0x0F);
        out->year  = 2000 + (int)((out->date_raw >> 9) & 0x7F);
    }
    out->valid = 1;
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_FWINFO_H
