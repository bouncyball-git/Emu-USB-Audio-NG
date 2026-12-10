// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_transport_usbfs.h - what only the Linux host of the transport
// needs to know beyond engine/emusbk_transport.h: the interface
// ownership inside a box shared between handles, so the daemon's own
// engines can yield a direction to the hub and take it back.
//
// A box is a PipeWire device until the hub wants a direction of it (Mixer
// Out routed to it, or its capture row ticked). The hub asks by opening
// an engine; the transport refuses the second non-zero alt on that
// interface with EBUSY (the Windows sharing violation) and records the
// attempt; the daemon polls these, releases its engine, and the hub's
// next retry succeeds. When the hub closes its engine the interface is
// unowned and uncontended again, and the daemon's engine returns.

#ifndef EMUSBK_TRANSPORT_USBFS_H
#define EMUSBK_TRANSPORT_USBFS_H

#ifdef __cplusplus
extern "C" {
#endif

// 1 if a handle other than the owner was refused a non-zero alt on this
// interface of the box at `device_path` within the last `within_ms`.
int EmuUsbfsIfaceContended(const wchar_t* device_path, unsigned iface, unsigned within_ms);

// 1 if some handle currently streams on this interface (holds its alt).
int EmuUsbfsIfaceOwned(const wchar_t* device_path, unsigned iface);

#ifdef __cplusplus
}
#endif
#endif
