// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_process_qos.h — keep Windows from power-throttling this process.
//
// For the two processes that host audio: emusbk_panel.exe (the hub's
// fallback host and the bridge agents) and emusbk_hubd.exe (the hub's own
// process). Never for the DLL, which lives inside a DAW and must not
// change a host's process-wide settings.

#ifndef EMUSBK_PROCESS_QOS_H
#define EMUSBK_PROCESS_QOS_H

#ifdef __cplusplus
extern "C" {
#endif

// HighQoS, and always honour this process's timer-resolution requests.
// Call it FIRST, before any thread or timer exists — see the definition.
void EmuOptOutOfPowerThrottling(void);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_PROCESS_QOS_H
