// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_box_label.h - what a box is called OUTSIDE the panel on the Mac:
// in Core Audio (Sound settings, Control Center, every app's device list)
// and in CoreMIDI. Exactly what the panel's Devices list shows (the
// model's DeviceLabelLoad, model/emusbk_model.c): the name the box was
// renamed to in the panel, unless "Show original names" is ticked, else its
// own name, "0404 (2)" (engine/emusbk_devname.h). So four 0404s are four
// names, not four "0404 USB".
//
// Safe there, where it is not on Windows: Core Audio and CoreMIDI key a
// device by its UID / unique id (the box's identity), never by its name,
// so a rename orphans nothing. The model's "0404 USB" (the family name)
// stays what the plug-in groups and measures by.
//
// hubd computes it for the plug-in (its XPC list's "label") and posts
// EMUSBK_NAMES_NOTIFY when a name moves; the MIDI driver computes it the
// same way and listens for that.
#ifndef EMUSBK_BOX_LABEL_H
#define EMUSBK_BOX_LABEL_H

#include "../../engine/emusbk_devname.h"

#define EMUSBK_NAMES_NOTIFY      "com.emusbk.names"
#define EMUSBK_BOX_LABEL_MAX     32                   // model/emusbk_model.h EMU_DEV_LABEL_MAX
#define EMUSBK_BOX_LABEL_ORIGINAL L"ShowOriginal"     // EMU_DEV_LABEL_SHOW_ORIGINAL

// devs[idx]'s name, one of the `n` boxes connected now.
static __inline void EmuBoxLabelW(const EmusbkDeviceInfo* devs, int n, int idx, wchar_t* out, size_t cch) {
    DWORD orig = 0;
    if (!out || !cch) return;
    out[0] = 0;
    if (!devs || idx < 0 || idx >= n) return;
    if (!(EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W, EMUSBK_BOX_LABEL_ORIGINAL, &orig) && orig)) {
        wchar_t vn[32], got[80];
        swprintf(vn, 32, EMUSBK_HW_KEY_FMT_W, EmuFnv1aHashW(devs[idx].instance_id));
        if (EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_DEVLABELS_W, vn, got, 80)) {
            const size_t len = wcslen(got);
            size_t k;
            int ok = len > 0 && len <= EMUSBK_BOX_LABEL_MAX;   // as the model refuses an edited one
            for (k = 0; ok && k < len; k++) if (got[k] < 0x20) ok = 0;
            // Copied, not swprintf'd: in the "C" locale (MIDIServer's) Apple's
            // swprintf writes nothing for a name with a character past ASCII.
            if (ok) { wcsncpy(out, got, cch - 1); out[cch - 1] = 0; return; }
        }
    }
    EmuDeviceDisplayNameW(devs, n, idx, out, cch);
}

#endif
