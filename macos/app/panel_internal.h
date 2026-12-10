// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_internal.h - what the panel's C files share and Swift does not see.
#ifndef EMUSBK_APP_PANEL_INTERNAL_H
#define EMUSBK_APP_PANEL_INTERNAL_H
#include "../../model/emusbk_model.h"
// The one model the panel draws (panel_core.c).
EmuModel* PanelModel(void);
// Which mix a mixer member feeds (the strips block), -1 if it has no strip.
int PanelStripMixFor(const wchar_t* name);
// A device's settings key (Devices\<instance>), as the daemon reads it.
void PanelDeviceKey(const wchar_t* instance, wchar_t* out, size_t cch);
#endif
