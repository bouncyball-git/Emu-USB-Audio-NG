// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hal_sim.c - a stand-in for the HAL plug-in's IO cycle, against a box's
// region in a running emusbk-hubd (the macOS plan, step 2).
//
// It does what Core Audio's IO thread will do through the plug-in, without
// installing anything: map the region (macos/shared/emusbk_hal_region.h),
// derive the device clock from hubd's anchors, wake once per IO buffer on
// that clock, read the input a safety offset behind "now" and write the
// output a safety offset ahead of it. What it measures is what step 3 has
// to get right:
//
//   clock        the anchors' rate against nominal (ppm) and their scatter
//                about a fitted line (us): is frTimeStamp a usable clock?
//   input        frames that were not in the capture ring when read
//   output       frames written for positions hubd had already filled
//                (late), and the frames hubd filled with nothing (hubd's
//                out_missing): is the output safety offset enough?
//   round trip   --loopback with a cable from outputs 1/2 to inputs 1/2: a
//                click once a second, found in the capture, in frames.
//
//   hal_sim [--hash=XXXXXXXX] [--buffer=512] [--safety-in=FRAMES]
//           [--safety-out=FRAMES] [--tone=HZ] [--amp=0.05] [--loopback]
//           [--seconds=20] [--wav=PATH]

#include "../shared/emusbk_hal_region.h"
#include "../../engine/emusbk_engine.h"
#include "../../engine/emusbk_contract.h"

#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static mach_timebase_info_data_t g_tb;
static double TicksPerSec(void) { return 1e9 * (double)g_tb.denom / (double)g_tb.numer; }

// ---- the clock: a least-squares line through the anchors seen ---------------
#define MAX_ANCHORS 200000
static double g_af[MAX_ANCHORS], g_ah[MAX_ANCHORS];
static int    g_na;

static void AnchorAdd(uint64_t f, uint64_t h) {
    if (g_na > 0 && g_af[g_na - 1] == (double)f) return;
    if (g_na < MAX_ANCHORS) { g_af[g_na] = (double)f; g_ah[g_na] = (double)h; g_na++; }
}

// frames per tick by least squares over the anchors; residual max in us.
static void ClockFit(double* rate_fps, double* resid_max_us, double* resid_rms_us) {
    double sf = 0, sh = 0, shh = 0, shf = 0, a, b, mx = 0, ss = 0;
    int i;
    const double h0 = g_na ? g_ah[0] : 0, f0 = g_na ? g_af[0] : 0;
    *rate_fps = 0; *resid_max_us = 0; *resid_rms_us = 0;
    if (g_na < 3) return;
    for (i = 0; i < g_na; i++) {
        const double h = g_ah[i] - h0, f = g_af[i] - f0;
        sf += f; sh += h; shh += h * h; shf += h * f;
    }
    b = (g_na * shf - sh * sf) / (g_na * shh - sh * sh);     // frames per tick
    a = (sf - b * sh) / g_na;
    for (i = 0; i < g_na; i++) {
        const double h = g_ah[i] - h0, f = g_af[i] - f0;
        const double r_us = (f - (a + b * h)) / (b * TicksPerSec()) * 1e6;   // frames -> us
        if (fabs(r_us) > mx) mx = fabs(r_us);
        ss += r_us * r_us;
    }
    *rate_fps = b * TicksPerSec();
    *resid_max_us = mx;
    *resid_rms_us = sqrt(ss / g_na);
}

// ---- WAV (Float32) of the capture, optional --------------------------------
static FILE* g_wav;
static uint32_t g_wav_frames, g_wav_ch, g_wav_rate;
static void WavHeader(void) {
    const uint32_t data = g_wav_frames * g_wav_ch * 4, riff = 36 + data;
    const uint16_t fmt = 3, ch = (uint16_t)g_wav_ch, bits = 32, align = (uint16_t)(g_wav_ch * 4);
    const uint32_t fmt_len = 16, rate = g_wav_rate, bps = g_wav_rate * align;
    fseek(g_wav, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, g_wav); fwrite(&riff, 4, 1, g_wav); fwrite("WAVEfmt ", 1, 8, g_wav);
    fwrite(&fmt_len, 4, 1, g_wav); fwrite(&fmt, 2, 1, g_wav); fwrite(&ch, 2, 1, g_wav);
    fwrite(&rate, 4, 1, g_wav); fwrite(&bps, 4, 1, g_wav); fwrite(&align, 2, 1, g_wav);
    fwrite(&bits, 2, 1, g_wav); fwrite("data", 1, 4, g_wav); fwrite(&data, 4, 1, g_wav);
    fseek(g_wav, 0, SEEK_END);
}

int main(int argc, char** argv) {
    unsigned hash = 0;
    int buffer = 512, safety_in = -1, safety_out = -1, seconds = 20, loopback = 0;
    double tone = 440.0, amp = 0.05;
    const char* wav = NULL;
    char name[80];
    EmuShm m;
    EmuHalRegion* r;
    uint64_t gen, f, h, n;
    int i;

    for (i = 1; i < argc; i++) {
        if (sscanf(argv[i], "--hash=%x", &hash) == 1) continue;
        if (sscanf(argv[i], "--buffer=%d", &buffer) == 1) continue;
        if (sscanf(argv[i], "--safety-in=%d", &safety_in) == 1) continue;
        if (sscanf(argv[i], "--safety-out=%d", &safety_out) == 1) continue;
        if (sscanf(argv[i], "--tone=%lf", &tone) == 1) continue;
        if (sscanf(argv[i], "--amp=%lf", &amp) == 1) continue;
        if (sscanf(argv[i], "--seconds=%d", &seconds) == 1) continue;
        if (strncmp(argv[i], "--wav=", 6) == 0) { wav = argv[i] + 6; continue; }
        if (strcmp(argv[i], "--loopback") == 0) { loopback = 1; continue; }
        fprintf(stderr, "usage: hal_sim [--hash=XXXXXXXX] [--buffer=512] [--safety-in=F] [--safety-out=F]\n"
                        "               [--tone=HZ] [--amp=A] [--loopback] [--seconds=N] [--wav=PATH]\n");
        return 2;
    }
    mach_timebase_info(&g_tb);
    if (buffer < 16 || buffer > 4096) buffer = 512;

    if (!hash) {                                   // the first box present
        EmusbkDeviceInfo d[8];
        int nd = 8;
        if (EngineEnumerateDevices(d, &nd) != 0 || nd < 1) { fprintf(stderr, "hal_sim: no box\n"); return 1; }
        hash = EmuFnv1aHashW(d[0].instance_id);
    }
    EmuHalRegionNameA(hash, name, sizeof(name));
    if (!EmuShmOpen(&m, name, 1)) { fprintf(stderr, "hal_sim: no region %s (is emusbk-hubd running?)\n", name); return 1; }
    r = (EmuHalRegion*)EmuShmMap(&m, sizeof(EmuHalRegion), 1);
    if (!EmuHalRegionValid(r, sizeof(EmuHalRegion))) { fprintf(stderr, "hal_sim: %s is not ABI %u\n", name, EMU_HAL_ABI); return 1; }
    printf("hal_sim: %s  %s  uid %s\n", name, r->name, r->uid);

    // Wait for a timeline with enough anchors to know its rate.
    for (i = 0; i < 300; i++) {
        if (atomic_load(&r->in_live) && EmuHalClockRead(r, &f, &h, &n) && n >= 50) break;
        usleep(10000);
    }
    if (i == 300) { fprintf(stderr, "hal_sim: no clock (is the box's capture running?)\n"); return 1; }
    {
        const int rate = (int)atomic_load(&r->rate_hz);
        const int ich = (int)atomic_load(&r->in_channels), och = (int)atomic_load(&r->out_channels);
        const uint32_t lead = atomic_load(&r->out_lead_frames);
        uint64_t s0, k, cycles = (uint64_t)seconds * (uint64_t)rate / (uint64_t)buffer;
        uint64_t in_read = 0, in_missing = 0, out_written = 0, out_late = 0, late_cycles = 0;
        uint64_t out_missing0 = atomic_load(&r->out_missing), out_frames0 = atomic_load(&r->out_frames);
        uint64_t wake_late_max = 0, last_click = 0, click_pos[64];
        int nclicks = 0, found = 0;
        long rt_sum = 0, rt_min = 1L << 30, rt_max = -1;
        double phase = 0;
        float* ib = (float*)calloc((size_t)buffer * EMU_HAL_MAX_CH, sizeof(float));
        float* ob = (float*)calloc((size_t)buffer * EMU_HAL_MAX_CH, sizeof(float));
        if (safety_in < 0)  safety_in  = rate / 500;               // 2 ms
        if (safety_out < 0) safety_out = (int)lead + rate / 500;   // the fill lead + 2 ms (measured)
        gen = atomic_load(&r->generation);
        printf("hal_sim: %d Hz, %d in / %d out ch, buffer %d, safety in %d out %d (hubd fills %u ahead)%s\n",
               rate, ich, och, buffer, safety_in, safety_out, lead, loopback ? ", loopback" : "");
        if (wav) {
            g_wav = fopen(wav, "wb");
            g_wav_ch = (uint32_t)ich; g_wav_rate = (uint32_t)rate;
            if (g_wav) WavHeader();
        }
        atomic_store(&r->client_pid, (uint32_t)getpid());
        atomic_store(&r->client_buffer_frames, (uint32_t)buffer);
        (void)EmuThreadRealtime();

        EmuHalClockRead(r, &f, &h, &n);
        AnchorAdd(f, h);
        s0 = (f / (uint64_t)buffer + 2) * (uint64_t)buffer;       // a cycle boundary just ahead
        for (k = 0; k < cycles; k++) {
            const uint64_t s = s0 + k * (uint64_t)buffer;
            uint64_t wake, now;
            uint32_t ok;
            int j;
            if (atomic_load(&r->generation) != gen) { printf("hal_sim: the timeline restarted - stopping\n"); break; }
            // The clock: the latest anchor, extrapolated at the fitted rate
            // (nominal until the fit has enough points).
            if (EmuHalClockRead(r, &f, &h, &n)) AnchorAdd(f, h);
            {
                double fps, rmx, rrms;
                ClockFit(&fps, &rmx, &rrms);
                if (fps <= 0) fps = rate;
                wake = h + (uint64_t)(((double)s - (double)f) / fps * TicksPerSec());
            }
            mach_wait_until(wake);
            now = mach_absolute_time();
            if (now > wake && now - wake > wake_late_max) wake_late_max = now - wake;

            // Input: the buffer that ended safety_in frames ago.
            ok = EmuHalRingRead(&r->capture, s - (uint64_t)buffer - (uint64_t)safety_in, ib, (uint32_t)buffer, (uint32_t)ich);
            in_read += (uint64_t)buffer; in_missing += (uint64_t)buffer - ok;
            if (g_wav) { fwrite(ib, sizeof(float), (size_t)buffer * (size_t)ich, g_wav); g_wav_frames += (uint32_t)buffer; }
            if (loopback && nclicks > found) {
                // Look for the oldest click not yet found in this input buffer.
                const uint64_t base = s - (uint64_t)buffer - (uint64_t)safety_in;
                for (j = 0; j < buffer; j++) {
                    if (fabsf(ib[(size_t)j * (size_t)ich]) > 0.1f) {
                        const long rt = (long)(base + (uint64_t)j) - (long)click_pos[found % 64];
                        if (rt > 0 && rt < rate) {
                            rt_sum += rt; if (rt < rt_min) rt_min = rt; if (rt > rt_max) rt_max = rt;
                            found++;
                        }
                        break;
                    }
                }
            }

            // Output: the buffer that starts safety_out frames from now.
            {
                const uint64_t pos = s + (uint64_t)safety_out;
                const uint64_t filled = atomic_load(&r->out_fill_pos);
                memset(ob, 0, sizeof(float) * (size_t)buffer * (size_t)och);
                if (loopback) {
                    if (pos >= last_click + (uint64_t)rate || last_click == 0) {
                        ob[0] = 0.5f; if (och > 1) ob[1] = 0.5f;     // one-frame click on 1/2
                        last_click = pos;
                        click_pos[nclicks % 64] = pos;
                        nclicks++;
                    }
                } else {
                    for (j = 0; j < buffer; j++) {
                        const float v = (float)(sin(phase) * amp);
                        ob[(size_t)j * (size_t)och] = v;
                        if (och > 1) ob[(size_t)j * (size_t)och + 1] = v;
                        phase += 2.0 * M_PI * tone / rate;
                        if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
                    }
                }
                EmuHalRingWrite(&r->play, pos, ob, (uint32_t)buffer, (uint32_t)och);
                out_written += (uint64_t)buffer;
                if (filled > pos) {
                    const uint64_t late = filled - pos > (uint64_t)buffer ? (uint64_t)buffer : filled - pos;
                    out_late += late; late_cycles++;
                }
            }
            atomic_store(&r->client_heartbeat, mach_absolute_time());
            atomic_store(&r->client_in_read, in_read);
            atomic_store(&r->client_in_missing, in_missing);
            atomic_store(&r->client_out_written, out_written);
            atomic_store(&r->client_out_late, out_late);

            if ((k + 1) % (uint64_t)(2 * rate / buffer) == 0 || k + 1 == cycles) {
                double fps, rmx, rrms;
                ClockFit(&fps, &rmx, &rrms);
                printf("t=%5.1fs clock %.3f Hz (%+.1f ppm) scatter max %.0f rms %.0f us | in missing %llu/%llu"
                       " | out late %llu (%llu cycles), hubd unfilled %llu/%llu | wake late max %.0f us",
                       (double)(k + 1) * buffer / rate, fps, (fps / rate - 1.0) * 1e6, rmx, rrms,
                       (unsigned long long)in_missing, (unsigned long long)in_read,
                       (unsigned long long)out_late, (unsigned long long)late_cycles,
                       (unsigned long long)(atomic_load(&r->out_missing) - out_missing0),
                       (unsigned long long)(atomic_load(&r->out_frames) - out_frames0),
                       (double)wake_late_max / TicksPerSec() * 1e6);
                if (loopback && found)
                    printf(" | round trip %ld..%ld frames (mean %.1f, %d clicks)", rt_min, rt_max,
                           (double)rt_sum / found, found);
                printf("\n");
                fflush(stdout);
            }
        }
        atomic_store(&r->client_pid, 0);
        if (g_wav) { WavHeader(); fclose(g_wav); }
    }
    EmuShmClose(&m);
    return 0;
}
