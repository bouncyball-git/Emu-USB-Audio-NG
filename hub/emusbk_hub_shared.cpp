// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_shared.cpp — the rules BOTH sides of the process line follow: the device block's write rule for a non-hub holder, the MixerOut ring names, the slot name reader.
//
// The hub and the ASIO entries each call these: an entry in a DAW's
// process writes the device block by the same rule the hub's claim does,
// and a virtual reads the MixerOut ring the hub writes, by the same name.
// So they hold NO hub state - no pump, no claim table, no supervisor -
// and build into the shared static library every binary links
// (docs/hub-move-plan.md, step 1) instead of into the hub. Moved here
// unchanged from emusbk_hub_members.cpp and emusbk_hub_config.cpp
// (2026-10-31).

#include "emusbk_hub_internal.h"

// Read VirtualSlots\<slot>\Name (machine scope: the installer writes
// the slot table). Returns 1 if a non-empty Name is found (slot is
// active), 0 otherwise. Used by the DLL's registration and by
// emusbk_virtual.cpp to enumerate peer virtuals, as well as by the hub.
int ReadVirtualSlotName(int slot, wchar_t* out, size_t out_chars) {
    wchar_t key[80];
    if (!out || out_chars == 0) return 0;
    _snwprintf_s(key, _countof(key), _TRUNCATE,
                 EMUSBK_REG_VIRTUALSLOTS_W L"\\%d", slot);
    return EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", out, out_chars);
}

// Which mix a sink is routed to.
//
// Keyed by the ROUTING COLUMN KEY - `hw_<hash>` for a device, or
// `vin_<name>` for a virtual input - which is exactly what the panel
// writes under, so the sink has one identity across the two processes.
//
// Absent means Mix0, which is what every destination did before there
// was a choice, and out-of-range is clamped rather than trusted: this
// value indexes an accumulator, and the registry is user-writable.
//
// Called from the SUPERVISOR, never the audio thread.
int HubSinkMixFor(const wchar_t* col_key) {
    if (!col_key || !col_key[0]) return 0;
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W L"\\SinkMix", col_key, &v)) {
        return 0;
    }
    return (v < (DWORD)EMUSBK_MIX_COUNT) ? (int)v : 0;
}

// The ring name for a mix. Mix 0 is the bare "MixerOut" - see the
// HubPump field comment - and the rest take a suffix. ONE function, so
// the producer and both kinds of consumer cannot disagree on the name.
void HubMixerOutRingName(int mix, wchar_t* out, size_t cch) {
    if (mix <= 0 || mix >= EMUSBK_MIX_COUNT) {
        wcsncpy_s(out, cch, L"MixerOut", _TRUNCATE);
    } else {
        swprintf(out, cch, L"MixerOut#%d", mix);
    }
}

// A HOST'S claim on a device it opened directly - a virtual endpoint's
// direct route, running in the DAW's process. Not the hub's claim:
// hub_claim stays clear, because "another application holds the
// playback side" is what a hardware ASIO entry must be able to tell
// from "the hub has this device", and there is no refcount to keep,
// because this process holds the device exactly once. What it shares
// with the hub's claim (HubDevClaimAdd) is the RULE the block is written
// by: everything set on acquire, and on release only what is still ours
// cleared. The virtual used to write the flags itself and clear them
// unconditionally on close, so a hub capture on the same device - its
// record side, a legitimate second holder - had streaming and
// buffers_created wiped by a DAW closing its playback route (audit H7).
void HubDevHostClaim(EmuSharedState* d, int rate, int frames) {
    if (!d) return;
    InterlockedExchange(&d->device_lost, 0);
    if (rate   > 0) InterlockedExchange(&d->sample_rate,   rate);
    if (frames > 0) InterlockedExchange(&d->buffer_frames, frames);
    InterlockedExchange(&d->buffers_created, 1);
    InterlockedExchange(&d->streaming,       1);
    InterlockedExchange(&d->owner_pid, (LONG)EmuProcessId());
}

void HubDevHostRelease(EmuSharedState* d) {
    if (!d) return;
    const LONG me = (LONG)EmuProcessId();
    const int  mine = InterlockedCompareExchange(&d->owner_pid, 0, me) == me;
    // Still ours, and the hub is not also holding it: then the stream
    // the flags describe was ours, and it is over. If the hub holds a
    // claim, the flags are its to clear when its count reaches zero.
    if (mine && InterlockedCompareExchange(&d->hub_claim, 0, 0) == 0) {
        InterlockedExchange(&d->streaming,       0);
        InterlockedExchange(&d->buffers_created, 0);
        InterlockedExchange(&d->buffer_frames,   0);   // as HubDevClaimRelease
    }
}

// The hardware ASIO entry's halves of the same rule - the block's last
// writer outside it (audit H7). It differs from a virtual's direct route
// in one way: its BUFFERS outlive its STREAM. A host creates them once
// and may start and stop inside them many times (an ASIO host does, per
// track), so the block reads "Open" from createBuffers to disposeBuffers
// and "Streaming" from start to stop; start claims with HubDevHostClaim
// above, and these are the other three edges.
//
// The sharing is real: an output-only host never opens the capture
// interface, so it can stream a device's playback while the hub captures
// from it. The entry wrote the flags itself, and its stop() set
// streaming=0 under the hub's running capture - the panel showed the
// device idle with the hub on it, the exact symptom H7 fixed for the
// virtual.

// Does someone other than this process hold the block? The hub by its
// claim, any other process by its pid. While they do, the flags describe
// THEIR stream, and are not ours to write.
static int HubDevHeldByOther(EmuSharedState* d) {
    const LONG me    = (LONG)EmuProcessId();
    const LONG owner = InterlockedCompareExchange(&d->owner_pid, 0, 0);
    return InterlockedCompareExchange(&d->hub_claim, 0, 0) != 0 ||
           (owner != 0 && owner != me);
}

// createBuffers (frames > 0) and disposeBuffers (frames == 0).
void HubDevHostBuffers(EmuSharedState* d, int frames) {
    if (!d || HubDevHeldByOther(d)) return;
    InterlockedExchange(&d->buffers_created, frames > 0 ? 1 : 0);
    InterlockedExchange(&d->buffer_frames,   frames > 0 ? frames : 0);
}

// stop(): the stream ends, the buffers stay. Release the pid if it is
// still ours; clear streaming only if it is and the hub holds nothing -
// otherwise it is the hub's to clear when its count reaches zero, which
// it does for an owner of 0 (HubDevClaimRelease).
void HubDevHostStop(EmuSharedState* d) {
    if (!d) return;
    const LONG me = (LONG)EmuProcessId();
    const int  mine = InterlockedCompareExchange(&d->owner_pid, 0, me) == me;
    if (mine && InterlockedCompareExchange(&d->hub_claim, 0, 0) == 0) {
        InterlockedExchange(&d->streaming, 0);
    }
}
