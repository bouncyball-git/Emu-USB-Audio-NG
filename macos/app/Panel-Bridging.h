// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// Panel-Bridging.h - what the Swift app sees of the C side: the panel's
// model (panel_core.h), which wraps the shared model and the hub client.
#include "panel_core.h"
#include "panel_mixer.h"
#include "latcal.h"
#include "panel_agg.h"
#include "panel_net.h"
#include "../hubd/fw_flash.h"       // HUBD_FW_*: the firmware dialog
