// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// rates.h - make PipeWire's graph able to run at a box's rate.
//
// THE SILENT 8 %. PipeWire ships with `clock.allowed-rates = [ 48000 ]`,
// and a driver node whose format is any other rate still runs - at the
// graph's rate. Measured 2026-09-15 on the 0204 at 44.1 kHz: `pw-top`
// showed the node at `384 48000` with an S24LE 2 44100 format, so every
// cycle delivered 384 frames of GRAPH time (352.8 of the box's) while
// the engine consumed 384 of the box's. The deficit is 44100/48000, 8 %,
// and it showed as a playback ring underrunning and a capture ring
// overflowing for ever - about 100 packets a second - with not one USB
// error, no message, and every counter that watches the WIRE healthy.
// Adding the rate made both counters freeze at their startup transient.
//
// So the rate a box runs at must be in that list before its nodes are
// created. The packaged answer is the config drop-in
// (linux/packaging/70-emusbk-rates.conf, installed into
// pipewire.conf.d), which is how a pro-audio device is supposed to ask.
// This is the other half: the daemon reads the live list from the
// `settings` metadata and ADDS what it needs - never removes - so a
// daemon run from a build tree, or before the drop-in is installed, is
// not quietly 8 % short. Adding a rate changes nothing on its own:
// PipeWire switches a driver group's rate only when that driver asks.

#ifndef EMUSBK_HUBD_RATES_H
#define EMUSBK_HUBD_RATES_H

#include <pipewire/pipewire.h>

#ifdef __cplusplus
extern "C" {
#endif

// Union `want` into the graph's allowed rates. Returns 1 when every
// wanted rate is allowed afterwards, 0 when it could not be arranged
// (no settings metadata, or the set was refused); `note` is filled with
// one short line for the log either way. Blocks for at most ~600 ms on
// the loop's own iteration, so it belongs in startup, before the boxes
// open - a node created at a rate the graph cannot run is the bug above.
int HubdRatesEnsure(struct pw_core* core, struct pw_loop* loop,
                    const int* want, int n_want, char* note, size_t note_cb);

#ifdef __cplusplus
}
#endif

#endif
