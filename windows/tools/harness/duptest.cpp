// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// duptest.cpp - playback and recording together on the bare engine, judged
// through an analog loopback. The same source builds on Windows
// (build.ps1) and on Linux (build-duptest.sh), so one box can be compared on
// both systems: the engine and the judge are the same, only the USB
// transport underneath differs.
//
// Why it exists (docs/findings.md, section 7): on Linux the 0204 and
// the 0404 damage the sound at 176.4 / 192 kHz in duplex while every USB
// counter reads clean. asiohost measures level and delay and does not see
// it, and neither does a 1 kHz tone: the second, high tone shows it.
//
//   duptest --pid 3f04 [--rates 96000,176400,192000] [--cycles 3]
//           [--seconds 8] [--first both|rec|play] [--half-ms] [--raw DIR]
//
// Cable: Line Out 1 (left) to Input 1. No ASIO and no hub: stop the audio
// service and close every host first, or the open is refused.
//
// Each start plays 1 kHz plus a tone at 0.35 x rate, -26 dBFS each, on both
// channels, and records. The first half second is not judged. The rest is
// cut into 5 ms blocks; the two tones are fitted in each, and a block whose
// remainder is above -60 dBFS RMS is DAMAGED. `slip` is how far the 1 kHz
// tone moved over the run, in samples: lost or repeated audio leaves it off
// zero. A start whose 1 kHz tone is under -60 dBFS is SILENT.
//
// Verdicts: CLEAN, DAMAGED, SILENT, SHORT (too little recorded), OPENFAIL.
// Exit code: 0 all clean, 3 some not, 1 the test could not run, 2 bad arguments.

#include "../../../engine/emusbk_engine.h"
#include "../../../engine/emusbk_contract.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

static const double kPi       = 3.14159265358979323846;
static const double kAmp      = 8388607.0 * 0.0501187;   // -26 dBFS
static const double kSettleS  = 0.5;
static const int    kBlocksPS = 200;                     // 5 ms

struct Play {
    double ph[2], st[2];
};

struct Rec {
    std::vector<unsigned char> b;
    size_t n;
};

static int PlayCb(void* user, unsigned char* buf, unsigned long bytes,
                  unsigned int frames) {
    Play* p = (Play*)user;
    (void)bytes;
    for (unsigned i = 0; i < frames; i++) {
        const int v = (int)lrint(kAmp * (sin(p->ph[0]) + sin(p->ph[1])));
        for (int k = 0; k < 2; k++) {
            p->ph[k] += p->st[k];
            if (p->ph[k] > 2 * kPi) p->ph[k] -= 2 * kPi;
        }
        for (int c = 0; c < 2; c++) {
            *buf++ = (unsigned char)(v & 255);
            *buf++ = (unsigned char)((v >> 8) & 255);
            *buf++ = (unsigned char)((v >> 16) & 255);
        }
    }
    return 0;
}

static int RecCb(void* user, unsigned char* buf, unsigned long bytes,
                 unsigned int frames) {
    Rec* r = (Rec*)user;
    (void)frames;
    if (r->n + bytes <= r->b.size()) {
        memcpy(&r->b[r->n], buf, bytes);
        r->n += bytes;
    }
    return 0;
}

struct Job {
    EmusbkEngine* eng;
    double        seconds;
};

static EMU_THREAD_PROC(RunProc) {
    Job* j = (Job*)arg;
    EngineRun(j->eng, j->seconds);
    return 0;
}

static double Sample(const Rec& r, size_t frame, int ch) {
    const unsigned char* y = &r.b[frame * 6 + (size_t)ch * 3];
    const unsigned u = ((unsigned)y[0] << 8) | ((unsigned)y[1] << 16) |
                       ((unsigned)y[2] << 24);
    return (double)((int)u >> 8);
}

static double DbFs(double v) {
    return 20.0 * log10((v > 1e-3 ? v : 1e-3) / 8388607.0);
}

struct Verdict {
    const char*      word;
    double           tone_db;
    int              blocks, damaged;
    double           slip;
    std::vector<int> per_second;
};

// Least squares of {sin, cos} x {1 kHz, high} + a constant in every block.
// The basis is the same for all of them, so the normal matrix is inverted
// once (5 x 5, Gauss-Jordan).
static Verdict Judge(const Rec& rec, int rate, int ch) {
    Verdict v;
    v.word = "SHORT"; v.tone_db = -999; v.blocks = v.damaged = 0; v.slip = 0;
    const size_t total = rec.n / 6, skip = (size_t)(kSettleS * rate);
    const int m = rate / kBlocksPS;
    if (total < skip + (size_t)m * 20) return v;
    const int n = (int)((total - skip) / (size_t)m);

    const double f[2] = { 1000.0, (double)(rate / 20 * 7) };
    std::vector<double> B((size_t)m * 5);
    double N[5][10] = {};
    for (int t = 0; t < m; t++) {
        double* b = &B[(size_t)t * 5];
        for (int k = 0; k < 2; k++) {
            b[2 * k]     = sin(2 * kPi * f[k] / rate * t);
            b[2 * k + 1] = cos(2 * kPi * f[k] / rate * t);
        }
        b[4] = 1.0;
        for (int i = 0; i < 5; i++)
            for (int j = 0; j < 5; j++) N[i][j] += b[i] * b[j];
    }
    for (int i = 0; i < 5; i++) N[i][5 + i] = 1.0;
    for (int i = 0; i < 5; i++) {
        const double d = N[i][i];
        for (int j = 0; j < 10; j++) N[i][j] /= d;
        for (int k = 0; k < 5; k++) {
            if (k == i) continue;
            const double q = N[k][i];
            for (int j = 0; j < 10; j++) N[k][j] -= q * N[i][j];
        }
    }

    const double limit = 8388607.0 * 1e-3;                 // -60 dBFS
    const double step  = 2 * kPi * 1000.0 / rate;
    double phase = 0, first = 0, level = 0;
    v.blocks = n;
    v.per_second.assign((size_t)((n + kBlocksPS - 1) / kBlocksPS), 0);
    for (int i = 0; i < n; i++) {
        const size_t at = skip + (size_t)i * (size_t)m;
        double r[5] = {}, c[5] = {}, e2 = 0;
        for (int t = 0; t < m; t++) {
            const double x = Sample(rec, at + (size_t)t, ch);
            for (int k = 0; k < 5; k++) r[k] += B[(size_t)t * 5 + (size_t)k] * x;
        }
        for (int k = 0; k < 5; k++)
            for (int j = 0; j < 5; j++) c[k] += N[k][5 + j] * r[j];
        for (int t = 0; t < m; t++) {
            double x = Sample(rec, at + (size_t)t, ch);
            for (int k = 0; k < 5; k++) x -= B[(size_t)t * 5 + (size_t)k] * c[k];
            e2 += x * x;
        }
        level += sqrt(c[0] * c[0] + c[1] * c[1]);
        double p = atan2(c[1], c[0]) - step * (double)m * i;
        if (i == 0) { first = phase = p; }
        else {
            p += 2 * kPi * floor((phase - p) / (2 * kPi) + 0.5);
            phase = p;
        }
        if (sqrt(e2 / m) > limit) {
            v.damaged++;
            v.per_second[(size_t)(i / kBlocksPS)]++;
        }
    }
    v.tone_db = DbFs(level / n);
    v.slip    = (phase - first) / step;
    v.word    = v.tone_db < -60.0 ? "SILENT" : v.damaged ? "DAMAGED" : "CLEAN";
    return v;
}

static int Usage(void) {
    printf("duptest --pid 3f04|3f19|3f0a|3f02 [--rates 96000,176400,192000]\n"
           "        [--cycles 3] [--seconds 8] [--first both|rec|play]\n"
           "        [--half-ms] [--raw DIR]\n");
    return 2;
}

int main(int argc, char** argv) {
    unsigned pid = 0;
    int cycles = 3, half_ms = 0, only = -1;
    double seconds = 8;
    const char* raw = NULL;
    std::vector<int> rates;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* val = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--half-ms")) { half_ms = 1; continue; }
        if (!val) return Usage();
        i++;
        if      (!strcmp(a, "--pid"))     pid = (unsigned)strtoul(val, NULL, 16);
        else if (!strcmp(a, "--cycles"))  cycles = atoi(val);
        else if (!strcmp(a, "--seconds")) seconds = atof(val);
        else if (!strcmp(a, "--raw"))     raw = val;
        else if (!strcmp(a, "--first")) {
            if      (!strcmp(val, "both")) only = -1;
            else if (!strcmp(val, "rec"))  only = 0;
            else if (!strcmp(val, "play")) only = 1;
            else return Usage();
        }
        else if (!strcmp(a, "--rates")) {
            for (const char* p = val; *p;) {
                char* e = NULL;
                const long r = strtol(p, &e, 10);
                if (e == p) return Usage();
                rates.push_back((int)r);
                p = *e == ',' ? e + 1 : e;
            }
        }
        else return Usage();
    }
    if (!pid || cycles < 1 || seconds < 0.2 || seconds > 600) return Usage();
    if (rates.empty()) { rates.push_back(96000); rates.push_back(176400); rates.push_back(192000); }

    EmusbkDeviceInfo devs[8];
    int n = (int)(sizeof(devs) / sizeof(devs[0])), id = -1;
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    for (int i = 0; i < n; i++) if (devs[i].pid == pid) { id = i; break; }
    if (id < 0) { printf("no box with product id %04x\n", pid); return 1; }

#ifndef _WIN32
    // Linux only: our handle keeps ALSA from taking the box back between two
    // starts. On Windows nothing else wants it.
    int err = 0;
    EmuTransport* hold = EmuTransportOpen(devs[id].interface_path, &err);
    if (!hold) { printf("open failed (%d)\n", err); return 1; }
#endif

    printf("%s, %s alts below 176.4 kHz, %.1f s a start\n", devs[id].family_name,
           half_ms ? "0.5 ms" : "1 ms", seconds);
    std::vector<int> bad(rates.size(), 0), silent(rates.size(), 0);
    int failed = 0;
    for (int c = 0; c < cycles && !failed; c++) {
        for (size_t k = 0; k < rates.size() && !failed; k++) {
            const int rate = rates[k], play_first = only >= 0 ? only : (c & 1);
            if (EmuRateId(rate) < 0) {
                printf("no such rate: %d\n", rate);
                failed = 1;
                break;
            }
            Play play = {};
            play.st[0] = 2 * kPi * 1000.0 / rate;
            play.st[1] = 2 * kPi * (rate / 20 * 7) / rate;
            Rec rec;
            rec.n = 0;
            rec.b.assign((size_t)((kSettleS + seconds + 1.0) * rate) * 6, 0);

            EmusbkEngine* eng[2] = { NULL, NULL };         // 0 recording, 1 playback
            for (int s = 0; s < 2; s++) {
                const int out = (s == 0) == (play_first != 0);
                // The product's own choice of alt, the 0204's rule included.
                unsigned char alt = 0;
                int rate_id = -1;
                EmuPickAlt(rate, 2, out ? EmuPlaybackPrefer1ms(pid, rate, 2, !half_ms, 1)
                                        : EmuCapturePrefer1ms(pid, rate, !half_ms),
                           &alt, &rate_id);
                EmusbkEngineCfg cfg;
                memset(&cfg, 0, sizeof(cfg));
                cfg.iface           = out ? 1 : 2;
                cfg.alt             = alt;
                cfg.rate_id         = rate_id;
                cfg.pkt_offset_adj  = -1;
                cfg.expect_channels = 2;
                eng[out] = EngineOpenByPath(&cfg, devs[id].interface_path,
                                            out ? PlayCb : RecCb,
                                            out ? (void*)&play : (void*)&rec);
                if (!eng[out]) break;
            }
            if (!eng[0] || !eng[1]) {
                printf("%2d %6d OPENFAIL - is the audio service or a host still running?\n", c + 1, rate);
                if (eng[0]) EngineClose(eng[0]);
                if (eng[1]) EngineClose(eng[1]);
                failed = 1;
                break;
            }
            Job job[2] = { { eng[0], kSettleS + seconds }, { eng[1], kSettleS + seconds + 0.1 } };
            EmuThread th[2];
            int up[2];
            for (int s = 0; s < 2; s++) up[s] = EmuThreadStart(&th[s], RunProc, &job[s]);
            const unsigned wait_ms = (unsigned)((kSettleS + seconds) * 1000.0) + 10000u;
            for (int s = 0; s < 2; s++) {
                if (!up[s]) { printf("cannot start a thread\n"); failed = 1; continue; }
                if (!EmuThreadJoin(&th[s], wait_ms)) {
                    // It still uses the engine and the buffers: leave them
                    // all where they are and end the process.
                    printf("%2d %6d a stream did not stop\n", c + 1, rate);
                    fflush(stdout);
                    _Exit(1);
                }
                EmuThreadClose(&th[s]);
            }
            EmusbkEngineStats si, so;
            EngineGetStats(eng[0], &si);
            EngineGetStats(eng[1], &so);
            EngineClose(eng[0]);
            EngineClose(eng[1]);

            if (raw) {
                char fn[512];
                snprintf(fn, sizeof(fn), "%s/%04x-%02d-%02d-%d.raw", raw, pid, c + 1, (int)k + 1, rate);
                FILE* o = NULL;
#ifdef _WIN32
                if (fopen_s(&o, fn, "wb") != 0) o = NULL;
#else
                o = fopen(fn, "wb");
#endif
                if (!o) printf("cannot write %s\n", fn);
                else { fwrite(rec.b.data(), 1, rec.n, o); fclose(o); }
            }
            // The cable may end in either input: judge the louder one.
            const Verdict a = Judge(rec, rate, 0), b = Judge(rec, rate, 1);
            const Verdict& v = b.tone_db > a.tone_db ? b : a;
            if (strcmp(v.word, "CLEAN") != 0) bad[k]++;
            if (!strcmp(v.word, "SILENT")) silent[k]++;
            printf("%2d %6d %-4s first %-8s in%d %7.1f dBFS  damaged %4d of %d  slip %+.1f  per second",
                   c + 1, rate, play_first ? "play" : "rec", v.word, &v == &b ? 2 : 1,
                   v.tone_db, v.damaged, v.blocks, v.slip);
            for (size_t s = 0; s < v.per_second.size(); s++) printf(" %d", v.per_second[s]);
            printf("  | usb err in %u out %u, bad headers %u\n", si.data_urbs_errored,
                   so.data_urbs_errored, si.in_hdr_bad);
            fflush(stdout);
        }
    }
#ifndef _WIN32
    EmuTransportClose(hold);
#endif
    if (failed) return 1;
    int any = 0;
    printf("\nnot clean:");
    for (size_t k = 0; k < rates.size(); k++) {
        printf("  %d: %d of %d (%d silent)", rates[k], bad[k], cycles, silent[k]);
        any += bad[k];
    }
    printf("\n");
    return any ? 3 : 0;
}
