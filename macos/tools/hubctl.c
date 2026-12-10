// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubctl.c - the control app's view of emusbk-hubd from a shell, through the
// same client the Swift app links (macos/app/hubclient.h): every EmuHubApi
// entry and what the Mac adds (the macOS plan, step 4).
//
//   hubctl version | status | boxes | nudge
//   hubctl restart <hw_key> | restart-all
//   hubctl dump <hw_key> [probe] the box's USB descriptors ("Dump descriptor")
//   hubctl load-prof on|off
//   hubctl rec-arm <base path> <fmt> | rec-start | rec-pause on|off | rec-stop | rec-unarm | rec-status
//   hubctl watch [seconds]       print each "changed" the daemon pushes
//
// Exit status 0 on success, 1 when the daemon does not answer or refuses.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../app/hubclient.h"
#include "../../hub/emusbk_hub.h"

static EmuModel g_model;

static int Status(void) {
    EmusbkHubStatus s;
    int i;
    memset(&s, 0, sizeof(s));
    s.struct_size = sizeof(s);
    if (g_model.hub_api.get_status(&s) != 0) { fprintf(stderr, "hubctl: no daemon\n"); return 1; }
    printf("running %d  mixer_active %d  bus %d Hz (stored %d)  members %d (live %d, streaming %d)\n",
           s.running, s.mixer_active, s.bus_rate_hz, s.bus_rate_stored_hz,
           s.n_members, s.n_live_members, s.n_streaming_members);
    printf("dest %ls [%ls]  dests %d/%d  pump running %d state %d  captures %d/%d  underruns %u\n",
           s.dest_name, s.dest_hw_key, s.n_dests_running, s.n_dests, s.pump_running, s.pump_state,
           s.n_capture_active, s.n_capture_routes, s.underruns);
    printf("load profiling %d  pull %d us mean / %d max (budget %d, over %d)  dest %d us mean / %d max\n",
           s.load_prof_on, s.pull_us_mean, s.pull_us_max, s.pull_budget_us, s.pull_over, s.dest_us_mean, s.dest_us_max);
    for (i = 0; i < s.n_mem_info && i < EMUSBK_MAX_MIXER_MEMBERS; i++)
        printf("  member %-16ls rate %d live %d backlog %d/%d drift %+d ppm starves %u\n",
               s.mem_info[i].name, s.mem_info[i].rate, s.mem_info[i].live,
               s.mem_backlog[i], s.mem_target[i], s.mem_drift_ppm[i], s.mem_starves[i]);
    for (i = 0; i < s.n_mesh && i < EMUSBK_MAX_MESH_ROWS; i++)
        printf("  route  %-16ls -> %-16ls kind %d rate %d live %d\n",
               s.mesh[i].src, s.mesh[i].dst, s.mesh[i].kind, s.mesh[i].rate, s.mesh[i].live);
    return 0;
}

static int Boxes(void) {
    HubdBoxInfo b[48];                          // EMU_HAL_MAX_DEVICES
    const int n = HubClientListBoxes(b, (int)(sizeof(b) / sizeof(b[0])));
    int i;
    if (n < 0) { fprintf(stderr, "hubctl: no daemon\n"); return 1; }
    for (i = 0; i < n; i++)
        printf("%s  %-10s fw %-16s %6d Hz  %4d frames  %d out / %d in  %d URBs  %d ms requests  %s poll  %ld dropouts%s%s%s%s\n",
               b[i].key, b[i].name, b[i].firmware[0] ? b[i].firmware : "?", b[i].rate_hz, b[i].quantum,
               b[i].out_channels, b[i].in_channels, b[i].urbs, b[i].request_ms, b[i].prefer_1ms ? "1 ms" : "0.5 ms",
               b[i].dropouts, b[i].out_yielded ? "  [playback with the hub]" : "", b[i].in_yielded ? "  [capture with the hub]" : "",
               b[i].idle ? "  [idle]" : "", b[i].settings_stale ? "  [settings changed]" : "");
    if (n == 0) printf("(no boxes)\n");
    return 0;
}

static int RecStatus(void) {
    EmusbkHubRecStatus r;
    memset(&r, 0, sizeof(r));
    r.struct_size = sizeof(r);
    if (g_model.hub_api.rec_status(&r) != 0) { fprintf(stderr, "hubctl: no daemon\n"); return 1; }
    printf("state %d  format %d  rate %d  next %d  frames %llu  bytes %llu  dropped %llu  %ls\n",
           r.state, r.format, r.rate, r.next_index, (unsigned long long)r.frames,
           (unsigned long long)r.bytes, (unsigned long long)r.dropped, r.path);
    return 0;
}

static void OnChanged(void* ctx) {
    (void)ctx;
    printf("changed\n");
    fflush(stdout);
}

static int OnOff(const char* s) { return s && (strcmp(s, "on") == 0 || strcmp(s, "1") == 0); }

int main(int argc, char** argv) {
    const char* cmd = argc > 1 ? argv[1] : "status";
    HubClientInstall(&g_model);

    if (strcmp(cmd, "version") == 0) {
        char v[64];
        if (!HubClientVersion(v, sizeof(v))) { fprintf(stderr, "hubctl: no daemon\n"); return 1; }
        printf("emusbk-hubd %s\n", v);
        return 0;
    }
    if (strcmp(cmd, "status") == 0)     return Status();
    if (strcmp(cmd, "boxes") == 0)      return Boxes();
    if (strcmp(cmd, "rec-status") == 0) return RecStatus();
    if (strcmp(cmd, "nudge") == 0)      { g_model.hub_api.nudge(); return HubClientPresent() ? 0 : 1; }
    if (strcmp(cmd, "restart") == 0 && argc > 2) {
        const int st = HubClientRestartBox(argv[2]);
        printf("%s\n", st == 0 ? "restarted" : st == -2 ? "deferred: a direction is with the hub" : "no such box");
        return st == 0 ? 0 : 1;
    }
    if (strcmp(cmd, "dump") == 0 && argc > 2) {
        char why[128];
        char* t = HubClientDumpDescriptor(argv[2], argc > 3 && strcmp(argv[3], "probe") == 0, why, sizeof(why));
        if (!t) { fprintf(stderr, "hubctl: %s\n", why); return 1; }
        fputs(t, stdout);
        free(t);
        return 0;
    }
    if (strcmp(cmd, "restart-all") == 0) { printf("%d restarted\n", HubClientRestartAll()); return 0; }
    if (strcmp(cmd, "load-prof") == 0 && argc > 2) { g_model.hub_api.set_load_prof(OnOff(argv[2])); return 0; }
    if (strcmp(cmd, "rec-arm") == 0 && argc > 3) {
        wchar_t w[1024];
        EmuUtf8ToWide(argv[2], w, sizeof(w) / sizeof(w[0]));
        printf("rec_arm -> %d\n", g_model.hub_api.rec_arm(w, atoi(argv[3])));
        return 0;
    }
    if (strcmp(cmd, "rec-start") == 0)  { printf("rec_start -> %d\n", g_model.hub_api.rec_start()); return 0; }
    if (strcmp(cmd, "rec-pause") == 0 && argc > 2) { g_model.hub_api.rec_pause(OnOff(argv[2])); return 0; }
    if (strcmp(cmd, "rec-stop") == 0)   { g_model.hub_api.rec_stop(); return 0; }
    if (strcmp(cmd, "rec-unarm") == 0)  { g_model.hub_api.rec_unarm(); return 0; }
    if (strcmp(cmd, "watch") == 0) {
        const int secs = argc > 2 ? atoi(argv[2]) : 30;
        HubClientOnChanged(dispatch_get_main_queue(), OnChanged, NULL);
        printf("watching %d s\n", secs);
        fflush(stdout);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)secs * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(0); });
        dispatch_main();
    }
    fprintf(stderr, "usage: hubctl version|status|boxes|nudge|restart <hw_key>|restart-all|load-prof on|off|\n"
                    "              dump <hw_key> [probe]|rec-arm <path> <fmt>|rec-start|rec-pause on|off|rec-stop|rec-unarm|rec-status|watch [s]\n");
    return 2;
}
