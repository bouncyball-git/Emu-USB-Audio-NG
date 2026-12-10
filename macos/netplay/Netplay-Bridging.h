// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// Netplay-Bridging.h - what the Netplay app (Swift) sees of the C side:
// the session and the configuration (emusbk_netplayd_app.h), the mixer's
// numbers for the strips (model/emusbk_mixer_view.h) and the version.
#include "../netplayd/emusbk_netplayd_app.h"
#include "../../model/emusbk_mixer_view.h"
#include "../../engine/emusbk_version.h"
