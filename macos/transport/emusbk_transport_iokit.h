// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_transport_iokit.h - what only the Mac host of the transport needs
// beyond engine/emusbk_transport.h: the interface ownership inside a box
// shared between handles. The twin of linux/transport/
// emusbk_transport_usbfs.h, for the same yield-and-take-back logic: a box's
// direction belongs to the host's own engine until the hub opens one on
// it; the transport refuses the second non-zero alt with EMU_TR_BUSY and
// records the attempt, and the host polls these.

#ifndef EMUSBK_TRANSPORT_IOKIT_H
#define EMUSBK_TRANSPORT_IOKIT_H

#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

// 1 if a handle other than the owner was refused a non-zero alt on this
// interface of the box at `device_path` within the last `within_ms`.
int EmuIokitIfaceContended(const wchar_t* device_path, unsigned iface, unsigned within_ms);

// 1 if some handle currently streams on this interface (holds its alt).
int EmuIokitIfaceOwned(const wchar_t* device_path, unsigned iface);

// The hardware completion time (mach ticks: the frTimeStamp of its last
// processed frame) of the request the engine REAPED most recently on
// endpoint `ep` of this box, and how many such requests there have been.
// The engine's packet callbacks for a request run after its reap, so a
// callback that sees *seq move is looking at a new request's packets, and
// the stamp is when that request's last frame reached the host. 0 = none
// yet (or the box is gone). For the clock anchor (macos/shared/
// emusbk_hal_region.h): the time the USB stack recorded, never a callback's.
int EmuIokitLastStamp(const wchar_t* device_path, unsigned ep,
                      unsigned long long* host_ticks, unsigned long long* seq);

#ifdef __cplusplus
}
#endif
#endif
