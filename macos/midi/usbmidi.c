// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// usbmidi.c - USB-MIDI 1.0 event packets (usbmidi.h).

#include "usbmidi.h"
#include <string.h>

// CIN (the low nibble of byte 0) -> how many of the three bytes are MIDI.
// 0x0 and 0x1 are reserved (misc / cable events): nothing.
static const uint8_t kCinLen[16] = { 0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1 };

void UsbMidiEncoderInit(UsbMidiEncoder* e, unsigned cable) {
    memset(e, 0, sizeof(*e));
    e->cable = (uint8_t)((cable & 0x0F) << 4);
}

static int Emit(UsbMidiEncoder* e, uint8_t cin, const uint8_t* b, unsigned n, uint8_t out[4]) {
    out[0] = (uint8_t)(e->cable | cin);
    out[1] = n > 0 ? b[0] : 0;
    out[2] = n > 1 ? b[1] : 0;
    out[3] = n > 2 ? b[2] : 0;
    return 1;
}

// A complete message in buf: its CIN.
static uint8_t MessageCin(uint8_t status, unsigned n) {
    if (status < 0xF0) return (uint8_t)(status >> 4);      // channel voice: 0x8..0xE
    return n == 3 ? 0x3 : n == 2 ? 0x2 : 0x5;              // system common by length
}

int UsbMidiEncode(UsbMidiEncoder* e, uint8_t b, uint8_t out[4]) {
    if (b >= 0xF8) {                                        // real time: anywhere, alone
        if (b == 0xF9 || b == 0xFD) return 0;               // undefined
        return Emit(e, 0xF, &b, 1, out);
    }
    if (b == 0xF0) {                                        // SysEx starts
        e->sysex = 1;
        e->running = 0;
        e->buf[0] = b;
        e->n = 1;
        return 0;
    }
    if (b == 0xF7) {                                        // SysEx ends with the bytes still held
        int r = 0;
        if (e->sysex) {
            e->buf[e->n++] = b;
            r = Emit(e, (uint8_t)(e->n == 1 ? 0x5 : e->n == 2 ? 0x6 : 0x7), e->buf, e->n, out);
        }
        e->sysex = 0;
        e->n = 0;
        return r;
    }
    if (b & 0x80) {                                         // any other status ends a SysEx (unterminated: dropped)
        e->sysex = 0;
        e->n = 0;
        if (b < 0xF0) {                                     // channel voice: 2 or 3 bytes, running status
            e->running = b;
            e->buf[0] = b;
            e->n = 1;
            e->need = (uint8_t)(((b & 0xF0) == 0xC0 || (b & 0xF0) == 0xD0) ? 2 : 3);
            return 0;
        }
        e->running = 0;                                     // system common cancels running status
        switch (b) {
        case 0xF1: case 0xF3: e->buf[0] = b; e->n = 1; e->need = 2; return 0;
        case 0xF2:            e->buf[0] = b; e->n = 1; e->need = 3; return 0;
        case 0xF6:            return Emit(e, 0x5, &b, 1, out);  // tune request: one byte
        default:              return 0;                     // F4, F5: undefined
        }
    }
    // A data byte.
    if (e->sysex) {
        e->buf[e->n++] = b;
        if (e->n == 3) {
            e->n = 0;
            return Emit(e, 0x4, e->buf, 3, out);            // SysEx continues
        }
        return 0;
    }
    if (e->n == 0) {
        if (!e->running) return 0;                          // stray: no status to belong to
        e->buf[0] = e->running;                             // running status: the status again
        e->n = 1;
        e->need = (uint8_t)(((e->running & 0xF0) == 0xC0 || (e->running & 0xF0) == 0xD0) ? 2 : 3);
    }
    e->buf[e->n++] = b;
    if (e->n < e->need) return 0;
    e->n = 0;
    return Emit(e, MessageCin(e->buf[0], e->need), e->buf, e->need, out);
}

unsigned UsbMidiDecode(const uint8_t pkt[4], uint8_t out[3]) {
    const unsigned n = kCinLen[pkt[0] & 0x0F];
    unsigned i;
    for (i = 0; i < n; i++) out[i] = pkt[1 + i];
    return n;
}
