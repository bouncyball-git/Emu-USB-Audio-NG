// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubhost.cpp — minimal host for the routing hub, so the hub can be run
// under AddressSanitizer without the rest of the hub service.
//
// It LINKS the hub (the HUB library, Get-EmuSources HUBHOST), as the hub
// service does since the 2026-11 suite split by job (step 3); it used
// to load the hub from a DLL named with --dll. An ASan
// build (harness/build-asan.ps1) links ASan-built libraries, so it is an
// instrumented hub. Stop the hub service first - one hub per session:
//
//     hubhost-asan.exe --seconds 30
//
// It does exactly what the hub service does with the hub and nothing else:
// EmusbkHubStart, poll EmusbkHubGetStatus once a second, EmusbkHubStop.
// Feed it by running asiohost --tone on a virtual whose MixerIn cell
// is checked; the hub then mixes, resamples and pumps as configured.
//
// --prof switches the hub's load profiler on and prints the pull's
// mean, peak and over-budget count every second. That is how an
// audio-thread claim gets checked: 2026-09-04 audit, H2 (converter construction on
// the pull) was withdrawn on this readout, peak 1-2 ms against a 5.3 ms
// budget on a cross-rate join, same with the construction moved off
// the thread. Note the hub discounts the first 64 periods of a pump
// from these figures (HUB_PULL_WARMUP); a claim about the FIRST period
// needs a build with that set to 0.
//
// Ctrl-C stops cleanly so the shutdown path (supervisor join, pump and
// capture teardown) is exercised too — that teardown is where the
// thread-lifetime bugs lived, so it is the interesting part.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>   // _wtoi

#include "../../../hub/emusbk_hub.h"

static volatile LONG g_quit = 0;

static BOOL WINAPI CtrlHandler(DWORD type) {
    (void)type;
    InterlockedExchange(&g_quit, 1);
    return TRUE;   // handled; main loop exits and runs the normal teardown
}

static const wchar_t* PumpStateName(int s) {
    switch (s) {
        case EMUSBK_HUB_PUMP_IDLE:         return L"idle";
        case EMUSBK_HUB_PUMP_RUNNING:      return L"running";
        case EMUSBK_HUB_PUMP_DEV_ABSENT:   return L"device-absent";
        case EMUSBK_HUB_PUMP_OPEN_FAILED:  return L"open-failed";
        case EMUSBK_HUB_PUMP_DEV_LOST:     return L"device-lost";
        case EMUSBK_HUB_PUMP_DEV_RELEASED: return L"released(idle)";
        case EMUSBK_HUB_PUMP_DEV_BUSY:     return L"DEVICE-BUSY(other app)";
        default:                           return L"unknown";
    }
}

int wmain(int argc, wchar_t** argv) {
    int seconds = 30;
    int prof    = 0;   // --prof: the pull's cost against its budget, per second

    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"--seconds") && i + 1 < argc) seconds = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--prof"))               prof = 1;
        else {
            wprintf(L"usage: hubhost [--seconds N] [--prof]\n");
            return 2;
        }
    }

    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    int rc = EmusbkHubStart();
    wprintf(L"EmusbkHubStart -> %d %s\n", rc,
            rc == 0 ? L"(this process owns the hub)" :
            rc == 1 ? L"(another process already runs it - stop the hub service)" :
                      L"(failed)");
    if (rc != 0) return rc;

    // The load profiler is off by default in the hub (the measurement
    // itself is gated, not just the display). Switching it on here is
    // what makes the pull's peak and over-budget count readable below;
    // it is the instrument the audio-thread work (2026-09-04 audit, Phase 1) is
    // verified with.
    if (prof) EmusbkHubSetLoadProf(1);

    int max_seen = 0;
    for (int t = 0; t < seconds && !g_quit; t++) {
        Sleep(1000);
        EmusbkHubStatus st;
        memset(&st, 0, sizeof(st));
        st.struct_size = sizeof(st);
        if (EmusbkHubGetStatus(&st) == 0) {
            wprintf(L"[%2d] members=%d streaming=%d rate=%d dest=%d pump=%s "
                    L"captures=%d underruns=%u dest=%s\n",
                    t + 1, st.n_members, st.n_streaming_members, st.bus_rate_hz,
                    st.dest_kind, PumpStateName(st.pump_state),
                    st.n_capture_active, st.underruns,
                    st.dest_name[0] ? st.dest_name : L"(none)");
            // Pull cost: mean and high-water mark in microseconds against
            // the period budget, and how many periods overran it since
            // the pump started (warm-up excluded). The max is what
            // matters - one 200 ms period drops audio regardless of the
            // mean - so it is repeated in the final line.
            if (prof && st.load_prof_on) {
                wprintf(L"     pull: mean=%d us max=%d us budget=%d us over=%d\n",
                        st.pull_us_mean, st.pull_us_max, st.pull_budget_us,
                        st.pull_over);
                if (st.pull_us_max > max_seen) max_seen = st.pull_us_max;
            }
            // Multi-destination: the only place the drift servo is
            // visible. sync=NO with running>0 means audio flows but is
            // NOT being rate-corrected — clean now, periodic glitches
            // later, so it must be read as a failure, not a warm-up.
            if (st.n_dests > 0) {
                wprintf(L"     multi: dests=%d run=%d fb=%d track=%s conv=%s "
                        L"xtal=%d ppm backlog=%d/%d\n",
                        st.n_dests, st.n_dests_running, st.dest_fb_valid,
                        st.dest_sync_locked ? L"YES" : L"NO",
                        st.dest_sync_converged ? L"YES" : L"filling",
                        st.dest_max_drift_ppm, st.dest_min_backlog,
                        st.dest_backlog_target);
                for (int k = 0; k < st.n_dest_info; k++) {
                    wprintf(L"        %-16s backlog=%5d/%-5d ppm=%+5d %s"
                            L" under=%u\n",
                            st.dest_info[k].name,
                            st.dest_info[k].backlog, st.dest_info[k].target,
                            st.dest_info[k].applied_ppm,
                            st.dest_info[k].saturated ? L"SAT" : L"   ",
                            st.dest_info[k].underruns);
                }
            }
        }
    }

    if (prof) wprintf(L"pull max over the run: %d us\n", max_seen);
    wprintf(L"stopping hub...\n");
    EmusbkHubStop();
    wprintf(L"stopped. (ASan reports come at exit)\n");
    return 0;
}
