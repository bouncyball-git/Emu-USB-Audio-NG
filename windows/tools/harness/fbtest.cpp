// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// fbtest.cpp — watch a device's playback FEEDBACK endpoint live.
//
// Why this exists: the multi-destination drift servo's feed-forward term
// is freqm/freqn, and on all three E-mu boxes it read exactly 0 ppm —
// three independent crystals reporting precisely nominal, which is not
// credible. This opens a device directly (no ASIO, no hub; --index N for
// one, otherwise every box in turn - one the hub streams refuses the
// open, the driver's per-interface claim) and prints
// the raw feedback bytes and the decoded state every second, so the
// question "does freqm ever move, and what is the device actually
// sending?" gets an answer instead of a theory.
//
//   fbtest [--index N] [--rate HZ] [--seconds N]
//
// Reads:
//   raw      fb_last_raw, the value straight off EP 0x81 before shifting
//   freqn    nominal Q16.16 frames per microframe for the rate
//   freqm    what the decoder currently believes the device runs at
//   ppm      (freqm/freqn - 1) * 1e6  — the feed-forward term itself
//   seen/bad feedback packets decoded / rejected by the validity window

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../engine/emusbk_engine.h"

static volatile LONG g_stop;

static int SilenceCb(void* user, unsigned char* buf, unsigned long bytes,
                     unsigned int frames) {
    (void)user; (void)frames;
    memset(buf, 0, bytes);          // silence: we only care about feedback
    return g_stop ? 1 : 0;
}

struct RunCtx { EmusbkEngine* eng; double seconds; };

static DWORD WINAPI RunProc(LPVOID p) {
    RunCtx* c = (RunCtx*)p;
    EngineRun(c->eng, c->seconds);
    return 0;
}

static void PickAlt(int rate_hz, unsigned char* alt, int* rate_id) {
    if      (rate_hz == 44100)  { *alt = 2;  *rate_id = 0; }
    else if (rate_hz == 48000)  { *alt = 4;  *rate_id = 1; }
    else if (rate_hz == 88200)  { *alt = 6;  *rate_id = 2; }
    else if (rate_hz == 96000)  { *alt = 8;  *rate_id = 3; }
    else if (rate_hz == 176400) { *alt = 9;  *rate_id = 4; }
    else if (rate_hz == 192000) { *alt = 10; *rate_id = 5; }
    else                        { *alt = 4;  *rate_id = 1; }
}

int wmain(int argc, wchar_t** argv) {
    int index = -1, rate = 96000, seconds = 20;
    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"--index") && i + 1 < argc)   index = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--rate") && i + 1 < argc)  rate = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--seconds") && i + 1 < argc) seconds = _wtoi(argv[++i]);
        else { wprintf(L"unknown arg: %s\n", argv[i]); return 2; }
    }

    EmusbkDeviceInfo devs[8];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0 || n == 0) {
        wprintf(L"no emusbk devices\n");
        return 1;
    }
    int first = index >= 0 ? index : 0;
    int last  = index >= 0 ? index : n - 1;
    if (first < 0 || last >= n) { wprintf(L"bad --index\n"); return 2; }

    for (int d = first; d <= last; d++) {
        wprintf(L"\n=== [%d] %S  @ %d Hz ===\n", d, devs[d].family_name, rate);

        EmusbkEngineCfg cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.iface = 1;
        PickAlt(rate, &cfg.alt, &cfg.rate_id);
        cfg.expect_channels = 2;   // PickAlt only picks stereo alts
        cfg.pkt_offset_adj = -1;
        cfg.urbs_in_flight = 8;

        g_stop = 0;
        EmusbkEngine* eng = EngineOpenByPath(&cfg, devs[d].interface_path,
                                             SilenceCb, NULL);
        if (!eng) { wprintf(L"  open failed\n"); continue; }

        RunCtx ctx = { eng, (double)seconds + 5.0 };
        HANDLE th = CreateThread(NULL, 0, RunProc, &ctx, 0, NULL);
        if (!th) { EngineClose(eng); continue; }

        // `enc` says which fraction encoding the box uses: 65536 is
        // Q16.16 as the spec has it (0204), 64000 is the CA0189's
        // (Tracker Pre, 0404) - the engine reads a nominal word in
        // either as nominal, so `ppm` is 0 for both; `raw` still shows
        // the bytes as sent (0x..0C80 vs 0x..0CCC at 22.05).
        wprintf(L"   t   raw        freqn      freqm      ppm    seen   bad  enc\n");
        unsigned int prev_m = 0;
        int moved = 0;
        for (int t = 0; t < seconds; t++) {
            Sleep(1000);
            unsigned int fn = 0, fm = 0, seen = 0, bad = 0, raw = 0, enc = 0;
            EngineGetFeedbackDiag(eng, &fn, &fm, &seen, &bad, &raw, &enc);
            const double ppm = fn ? ((double)fm / (double)fn - 1.0) * 1e6 : 0.0;
            wprintf(L"  %2d   %-10u %-10u %-10u %6.1f %6u %5u  %s\n",
                    t + 1, raw, fn, fm, ppm, seen, bad,
                    enc ? L"64000" : L"65536");
            if (t > 0 && fm != prev_m) moved = 1;
            prev_m = fm;
        }
        InterlockedExchange(&g_stop, 1);
        if (WaitForSingleObject(th, 8000) != WAIT_OBJECT_0) {
            // The run thread still uses the engine: closing it now would
            // free it under that thread. Leave both and stop here.
            wprintf(L"  the stream did not stop within 8 s; engine left open, exiting\n");
            return 1;
        }
        CloseHandle(th);
        EngineClose(eng);

        wprintf(L"  -> freqm %s during the run\n",
                moved ? L"MOVED (device reports a real, drifting rate)"
                      : L"NEVER MOVED (constant value)");
    }
    return 0;
}
