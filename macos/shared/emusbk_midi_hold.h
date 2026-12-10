// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_midi_hold.h - the MIDI driver lets go of a box's MIDI interface for
// a firmware flash.
//
// A flash must be the only traffic on the box (hubd/fw_flash.c). The MIDI
// driver (macos/midi/emusbk_midi.c) runs in MIDIServer, another process,
// and keeps a bulk read pending on interface 3 of every 0404. Before it
// writes, hubd sets this Darwin notification's state to the IORegistry
// entry id of the box's USB device and posts it; the driver closes that
// box's interface and keeps it closed while the state names it. hubd then
// opens the interface itself - which succeeds only once nobody else has it,
// so the release is proven, not assumed - and holds it, idle, through the
// flash. After it (done, failed, or the box gone and back as a new entry)
// hubd sets the state to 0 and posts again; the driver takes its boxes back.
#ifndef EMUSBK_MIDI_HOLD_H
#define EMUSBK_MIDI_HOLD_H

#define EMUSBK_MIDI_HOLD_NOTIFY   "com.emusbk.midi.hold"
#define EMUSBK_MIDI_IFACE_SUBCLASS 3      // the 0404's MIDIStreaming interface (class 0xFF, subclass 3)

#endif
