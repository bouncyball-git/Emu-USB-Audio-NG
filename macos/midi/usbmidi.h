// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// usbmidi.h - USB-MIDI 1.0 event packets (USB Device Class Definition for
// MIDI Devices 1.0, section 4): the framing on the 0404's MIDI interface.
//
// Every 32-bit packet is <cable << 4 | CIN> and three MIDI bytes; the Code
// Index Number says how many of the three count. The 0404 has one embedded
// jack each way (cable 0) on bulk endpoints 0x05 OUT / 0x85 IN, under the
// vendor class byte, so no macOS class driver binds it (emusbk_midi.c).
//
// Pure byte work, no OS: tools/midi_test.c runs it without hardware.
#ifndef EMUSBK_USBMIDI_H
#define EMUSBK_USBMIDI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bytes -> packets. One per output stream: it carries running status and a
// SysEx across calls (CoreMIDI may split one SysEx over several packets).
typedef struct UsbMidiEncoder {
    uint8_t cable;          // 0..15, shifted into every packet
    uint8_t running;        // channel status for running status, 0 = none
    uint8_t buf[3];         // the message being collected
    uint8_t n;              // bytes in buf
    uint8_t need;           // bytes a complete message has (status included)
    uint8_t sysex;          // inside F0 ... F7
} UsbMidiEncoder;

void UsbMidiEncoderInit(UsbMidiEncoder* e, unsigned cable);

// Feed one byte; 1 = a packet was completed into out[4], 0 = not yet (or
// the byte was dropped: a stray data byte, an undefined status).
int UsbMidiEncode(UsbMidiEncoder* e, uint8_t byte, uint8_t out[4]);

// The MIDI bytes a packet carries, into out[0..2]: their count (0 for a
// reserved CIN or a padding packet of zeros). The cable is ignored: the
// 0404 has one.
unsigned UsbMidiDecode(const uint8_t pkt[4], uint8_t out[3]);

#ifdef __cplusplus
}
#endif
#endif
