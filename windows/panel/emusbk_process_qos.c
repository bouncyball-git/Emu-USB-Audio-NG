// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_process_qos.c — keep Windows from power-throttling this process.
// Linked into emusbk_panel.exe and emusbk_hubd.exe; see the header.

#include "emusbk_process_qos.h"

#include <windows.h>

// Tell Windows not to throttle this process for power: HighQoS, and
// always honour its timer-resolution requests.
//
// These processes HOST AUDIO, and Windows 11 throttles a windowed process
// whose window is covered, minimized or not in use - and a process started
// by such a window with it. Measured 2026-09-16 with probes side by side: a
// covered window without this had its 1 ms waits stretched to 15.8 ms in
// 50 of 50 seconds; with it, 0 of 50. Without it the same fixed work also
// ran 20-35% slower than in a process that had it, visible or covered, and
// MMCSS Pro Audio on the thread did not prevent that. The pacers already
// wait through a precise timer (EmuEventWaitPrecise), so this is for
// everything else in the process and for CPU speed.
//
// FIRST, before any thread asks for a timer: set later, to a process that
// already had, it did not help (measured 2026-09-15). One combined call,
// because Microsoft's reset example suggests a call REPLACES the set of
// controlled mechanisms, so two separate calls could undo each other; the
// fallback keeps the execution-speed part on a Windows without the timer
// flag (before Windows 11), which may reject the combined mask.
#ifndef PROCESS_POWER_THROTTLING_CURRENT_VERSION
#define PROCESS_POWER_THROTTLING_CURRENT_VERSION 1
#endif
#ifndef PROCESS_POWER_THROTTLING_EXECUTION_SPEED
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#endif
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
void EmuOptOutOfPowerThrottling(void) {
    PROCESS_POWER_THROTTLING_STATE s;
    ZeroMemory(&s, sizeof(s));
    s.Version     = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                    PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    s.StateMask   = 0;                  // the mechanisms OFF: HighQoS, honour timers
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                               &s, sizeof(s))) {
        s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        (void)SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                                    &s, sizeof(s));
    }
}
