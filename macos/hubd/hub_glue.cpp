// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hub_glue.cpp - the hub's device claim, for the C daemon (emusbk_hubd.c).
//
// The daemon's own engines and the hub's paths run in ONE process here, so
// they carry the same pid in a box's device block (EmuSharedState). A host's
// claim (HubDevHostClaim) cannot be told from the hub's by pid, and the
// hub's last release clears the block whenever the owner is this process -
// measured 2026-11-29: the hub let go of the 0404's playback while the
// daemon's capture still streamed, the block read idle, and the hub's box
// controls sent a rate id under the running capture.
//
// So the daemon claims through the hub's own REFCOUNTED claim: the flags
// clear only when the last holder in the process lets go, whichever it is.
// On the Mac that is the honest description too - the daemon is the hub's
// host process, and its engines are paths of that process.

#include "../../hub/emusbk_hub_internal.h"

extern "C" void HubdDevClaim(unsigned int hash, EmuSharedState* d, int rate) {
    HubDevClaimAdd(hash, d, rate);
}

extern "C" void HubdDevRelease(unsigned int hash, EmuSharedState* d) {
    HubDevClaimRelease(hash, d);
}

// ---- for the virtual endpoints (vdev.c) -------------------------------------
// The input side of a virtual reads its source ring the way the hub's own
// consumers do: one cushion behind the writer, sized by the hub's rule
// (HubCushionForView), and Mixer Out resolved to the bus ring of the mix the
// virtual's input column is set to. These are C++; vdev.c is C.

extern "C" unsigned long HubdCushionForView(const EmuVirtualSharedState* v, long v_rate,
                                            int dst_rate, long period) {
    return HubCushionForView(v, v_rate, dst_rate, period);
}

extern "C" void HubdMixRingFor(const wchar_t* col_key, wchar_t* out, size_t cch) {
    HubMixerOutRingName(HubSinkMixFor(col_key), out, cch);
}
