// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hwhash.cpp — print each connected emusbk device's engine-reported
// instance_id and its FNV-1a hash (the hw_<hash> routing key). Diagnostic
// companion to asiohost for wiring capture routes by hand.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include "../../../engine/emusbk_engine.h"
#include "../../../engine/emusbk_contract.h"   // the hash, as the DLL and panel compute it
#define Fnv EmuFnv1aHashW

int wmain(void) {
    EmusbkDeviceInfo devs[16];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) {
        fprintf(stderr, "EngineEnumerateDevices failed\n");
        return 1;
    }
    printf("%d device(s)\n", n);
    for (int i = 0; i < n; i++) {
        wprintf(L"[%d] family=%hs\n    instance=%s\n    hw_%08x\n    path=%s\n",
                i, devs[i].family_name, devs[i].instance_id,
                Fnv(devs[i].instance_id), devs[i].interface_path);
    }
    return 0;
}
