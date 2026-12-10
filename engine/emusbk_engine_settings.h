// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_engine_settings.h - the ENGINE SETTINGS every open of a box obeys.
//
// A box's page stores two settings that reach the hardware itself: the URB
// depth (UrbsInFlight) and the USB poll (UsbPollModeUs, which picks the 0.5
// or 1 ms alts). The box's own ASIO driver has always opened with them. The
// hub, a virtual's direct route and a bridge's direct route forced 8 URBs
// and 0.5 ms instead (until 2026-10-27), so a box played with what its page
// said only on its own entry, and an aggregate - whose members only the hub
// and those routes ever open - never did.
//
// THE RULE (owner, 2026-10-27): no route forces an engine setting.
//   - A box that is a member of an aggregate opens with the AGGREGATE's
//     settings. The aggregate is one device; its page fans the same values
//     out to the members' own keys, but only to members connected at the
//     time, so its own key is the one that cannot be stale.
//   - Any other box opens with its OWN settings.
// The rate and the buffer are not here: an open runs at its route's rate,
// and a buffer is an ASIO host's (no hub route has one).
//
// Read exactly as the box's own driver reads them - by the same readers
// (emusbk_box_settings.h): the settings key, then the pre-multi-device root
// key, then the default; out-of-range values are ignored. The caller says which aggregate, when the
// box is in one - each opener already knows (the hub by EmuAggregateOwnerOf,
// the virtual and the bridge by the route they resolved).

#ifndef EMUSBK_ENGINE_SETTINGS_H
#define EMUSBK_ENGINE_SETTINGS_H

#include "emusbk_settings.h"
#include "emusbk_contract.h"
#include "emusbk_box_settings.h"   // the lookup - one copy with the driver's

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EmuEngineSettings {
    int urbs;        // URBs in flight, EMU_URBS_MIN..EMU_URBS_MAX
    int poll_us;     // EMU_POLL_US_05 or EMU_POLL_US_1
} EmuEngineSettings;

// `agg_name`: the aggregate the box is a member of, or NULL / "" for a box
// on its own. `instance_id`: the box's, for its own key (unused for a
// member).
static __inline void EmuEngineSettingsFor(const wchar_t* agg_name,
                                          const wchar_t* instance_id,
                                          EmuEngineSettings* out) {
    wchar_t key[220];
    out->urbs    = EMU_URBS_DEFAULT;
    out->poll_us = EMU_POLL_US_DEFAULT;
    key[0] = L'\0';
    if (agg_name && agg_name[0]) {
        EmuAggregateSettingsKeyW(agg_name, key, sizeof(key) / sizeof(key[0]));
    } else if (instance_id && instance_id[0]) {
        EmuDeviceSettingsKeyW(instance_id, key, sizeof(key) / sizeof(key[0]));
    }
    // The box settings' readers (emusbk_box_settings.h): the lookup and
    // the checks the box's own driver applies.
    out->urbs    = EmuBoxSetUrbs(key, out->urbs);
    out->poll_us = EmuBoxSetPollUs(key, out->poll_us);
}

#ifdef __cplusplus
}
#endif

#endif /* EMUSBK_ENGINE_SETTINGS_H */
