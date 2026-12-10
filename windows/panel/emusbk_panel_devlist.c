// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_devlist.c — this computer's audio devices, for the Vaux
// dialog (emusbk_panel_vaux.c): the Netplay's Windows-audio backend
// built for its device list alone (NP_LIST_ONLY). A Vaux whose far side is
// a device here stores the ids NpWasapiList gives, and the hub service
// opens them with the same backend - one list, one id format, three
// programs. The streams are not in this build: they play from the
// receiver, which the panel does not link.
#define NP_LIST_ONLY 1
#include "../netplayd/emusbk_netplayd_wasapi.c"
