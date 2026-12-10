// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_asiolist.c — the third-party ASIO drivers' stereo pairs, for
// the Vaux dialog (emusbk_panel_vaux.c): the audio service's ASIO client
// built for its list alone (NP_LIST_ONLY). Each driver is asked by
// emusbk_asiohelper.exe, so the panel loads no driver itself, and the ids it
// offers are the ones the service opens (docs/vaux-plan.md, item 9).
#define NP_LIST_ONLY 1
#include "../asiohelper/emusbk_asio_client.c"
