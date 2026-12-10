// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_settings_page.h - A BOX'S (OR AN AGGREGATE'S) SETTINGS PAGE, in the
// control panel.
//
// Suite split step 5b (docs/hub-move-plan.md): the page used to be the ASIO
// driver's own dialog, run on a driver object - inside a DAW until step 5a,
// then in the panel through the DLL's exports. It moved here AS IT WAS: the
// same functions, the same member names (m_*), on this small class in place
// of the driver object. What did not move: the driver-only branches - a page
// in a DAW sending the box its controls itself and running its own S/PDIF
// watcher. Here the hub service applies the controls from the store and
// reads the input (the page's "service applies" mode, which is now the only
// one), and the page never talks to the box - except the About tab's
// firmware line until step 5c.
//
// The panel calls the two C entry points below; nothing else is public.

#ifndef EMUSBK_SETTINGS_PAGE_H
#define EMUSBK_SETTINGS_PAGE_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// Open the box's page, modal on `parent` (a NORMAL window, not always on
// top). `instance_id` the box's USB instance id; `shown_name` the name the
// panel shows for it (a rename), or NULL for its own. 0 = shown and closed,
// 1 = no such box enumerated, 3 = could not be shown.
int SettingsPageOpenBox(HWND parent, const wchar_t* instance_id, const wchar_t* shown_name);

// Open an AGGREGATE's page: its own settings, its name on the tab. 0 / 2 (no
// name) / 3, as above.
int SettingsPageOpenAggregate(HWND parent, const wchar_t* agg_name,
                              const wchar_t* members_csv, unsigned int n_pairs);

#ifdef __cplusplus
}
#endif

#endif /* EMUSBK_SETTINGS_PAGE_H */
