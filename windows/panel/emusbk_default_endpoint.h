// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_default_endpoint.h - make a bridge Windows' default playback and
// recording device. The second half of the first-run setup
// (FirstRunRoutingApply in model/emusbk_model.c routes the bridge; this
// points Windows at it). Used by the hub service, emusbk_hubd.c.

#ifndef EMUSBK_DEFAULT_ENDPOINT_H
#define EMUSBK_DEFAULT_ENDPOINT_H

#include <wchar.h>

// What was made the default, as bits.
#define EMU_DEFAULT_RENDER   1
#define EMU_DEFAULT_CAPTURE  2

// Make the bridge `bridge_name`'s endpoints ("Speakers" and "Microphone" of
// "Emusbk Audio <name>") the default for every role - console, multimedia
// and communications - for the directions in `want` (EMU_DEFAULT_* bits).
// Returns the bits that were set; an endpoint not active yet (its jack not
// plugged) is not set, and the caller may ask again for what is missing.
// Initialises COM on the calling thread for the call.
int DefaultEndpointsSetBridge(const wchar_t* bridge_name, int want);

// Is the endpoint behind this property store the bridge `bridge_name`'s
// (its device name "Emusbk Audio <name>", matched whole)? The one rule for
// finding a bridge's endpoint - the panel's lookup uses it too (audit 2
// BP1). `struct IPropertyStore` is the COM interface's own tag, so callers
// pass an IPropertyStore* without this header pulling in the COM headers.
struct IPropertyStore;
int DefaultEndpointIsBridge(struct IPropertyStore* ps, const wchar_t* bridge_name);

#endif /* EMUSBK_DEFAULT_ENDPOINT_H */
