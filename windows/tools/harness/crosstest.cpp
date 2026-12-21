// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// crosstest.cpp - one box plays, ANOTHER records, on the bare engine: is
// playing only, or recording only, clean at 176.4 / 192 kHz? duptest cannot
// say, because its box always does both (docs/findings.md, section 7).
//
//   crosstest --play 3f04:192000 --rec 3f19:96000 [--cycles 6] [--seconds 8]
//   crosstest --selftest                     (no box: proves the judge)
//   crosstest --make FILE --rate 192000 [--seconds 14]    (the tones, raw)
//   crosstest --judge FILE --rate 96000                   (a raw recording)
//
// Builds on Windows (build.ps1) and on Linux (build-duptest.sh). --make and
// --judge are for a driver that is not ours: the files are raw 24-bit little
// endian, 2 channels, ALSA's S24_3LE (crosstest-alsa.sh uses them).
//
// Cable: Line Out 1 (left) of the box that plays to Input 1 of the one that
// records. Stop the audio service first, or the open is refused.
//
// The streams, the 5 ms blocks and the -60 dBFS limit are duptest's, whose
// source is included with its main() renamed. Two things differ:
//
// - The high tone is 33.6 kHz at every rate, so a 96 kHz recording holds it.
// - The boxes run on their own crystals, so the tones do not come back at
//   their nominal frequencies. The difference is measured first (the median
//   step of the high tone's phase from block to block, which a few slips do
//   not move), both tones are fitted at the corrected frequencies, and only
//   what leaves that straight line counts as slip.
//
// Exit code: 0 all clean, 3 some not, 1 the test could not run, 2 bad arguments.

#define main DuptestMain
#include "duptest.cpp"
#undef main

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

static const double kHigh = 33600.0;

struct CrossPlay {
    Play              tone;
    std::atomic<long> frames;
};

static int CrossPlayCb(void* user, unsigned char* buf, unsigned long bytes,
                       unsigned int frames) {
    CrossPlay* p = (CrossPlay*)user;
    const int rc = PlayCb(&p->tone, buf, bytes, frames);
    p->frames += (long)frames;
    return rc;
}

struct CrossVerdict {
    Verdict v;
    double  ppm, floor_db, worst_db;
};

// One pass: fit {sin, cos} x {1 kHz, high} + a constant in every block, at
// the nominal frequencies x `scale`. Phases are referred to the block's start.
struct Fit {
    std::vector<double> low, high, rest;    // phase, phase, remainder RMS
    double              level;
};

static void FitBlocks(const Rec& rec, int rate, int ch, double scale, Fit* out) {
    const size_t total = rec.n / 6, skip = (size_t)(kSettleS * rate);
    const int m = rate / kBlocksPS;
    const int n = total > skip ? (int)((total - skip) / (size_t)m) : 0;
    const double f[2] = { 1000.0 * scale, kHigh * scale };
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
    out->low.clear(); out->high.clear(); out->rest.clear();
    out->level = 0;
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
        out->level += sqrt(c[0] * c[0] + c[1] * c[1]);
        out->low.push_back(atan2(c[1], c[0]));
        out->high.push_back(atan2(c[3], c[2]));
        out->rest.push_back(sqrt(e2 / m));
    }
    if (n) out->level /= n;
}

static double Wrap(double p) { return p - 2 * kPi * floor(p / (2 * kPi) + 0.5); }

static double Median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + (ptrdiff_t)(v.size() / 2), v.end());
    return v[v.size() / 2];
}

static CrossVerdict CrossJudge(const Rec& rec, int rate, int ch) {
    CrossVerdict r;
    r.v.word = "SHORT"; r.v.tone_db = -999; r.v.blocks = r.v.damaged = 0; r.v.slip = 0;
    r.ppm = 0; r.floor_db = r.worst_db = -999;
    const int m = rate / kBlocksPS;
    const double block_s = (double)m / rate;
    double scale = 1.0;
    Fit fit;
    // Three rounds: the first is within a fraction of a ppm already, the
    // others take out what fitting at a wrong frequency did to it.
    for (int round = 0; round < 3; round++) {
        FitBlocks(rec, rate, ch, scale, &fit);
        if (fit.high.size() < 20) return r;
        std::vector<double> d;
        const double want = 2 * kPi * kHigh * scale * block_s;
        for (size_t i = 1; i < fit.high.size(); i++)
            d.push_back(Wrap(fit.high[i] - fit.high[i - 1] - want));
        scale *= 1.0 + Median(d) / want;
    }
    FitBlocks(rec, rate, ch, scale, &fit);

    const int n = (int)fit.rest.size();
    const double limit = 8388607.0 * 1e-3;                 // -60 dBFS
    const double want = 2 * kPi * 1000.0 * scale * block_s;
    double moved = 0, worst = 0;
    r.v.blocks = n;
    r.v.per_second.assign((size_t)((n + kBlocksPS - 1) / kBlocksPS), 0);
    for (int i = 0; i < n; i++) {
        if (i) moved += Wrap(fit.low[(size_t)i] - fit.low[(size_t)i - 1] - want);
        if (fit.rest[(size_t)i] > worst) worst = fit.rest[(size_t)i];
        if (fit.rest[(size_t)i] > limit) {
            r.v.damaged++;
            r.v.per_second[(size_t)(i / kBlocksPS)]++;
        }
    }
    r.ppm       = (scale - 1.0) * 1e6;
    r.floor_db  = DbFs(Median(fit.rest));
    r.worst_db  = DbFs(worst);
    r.v.tone_db = DbFs(fit.level);
    r.v.slip    = moved / (2 * kPi * 1000.0 * scale / rate);
    r.v.word    = r.v.tone_db < -60.0 ? "SILENT" : r.v.damaged ? "DAMAGED" : "CLEAN";
    return r;
}

// A made-up recording: both tones `ppm` off, noise at about -90 dBFS, and at
// 3 s `lost` samples missing (negative: repeated).
static void Fake(Rec* rec, int rate, double ppm, int lost) {
    const size_t n = (size_t)((kSettleS + 8.0) * rate);
    rec->b.assign(n * 6, 0);
    rec->n = n * 6;
    unsigned seed = 1;
    for (size_t i = 0; i < n; i++) {
        double t = (double)i;
        if (i >= (size_t)(3 * rate)) t += lost;
        const double w = 2 * kPi * (1.0 + ppm * 1e-6) / rate * t;
        seed = seed * 1664525u + 1013904223u;
        const double noise = ((double)(seed >> 8) / 16777216.0 - 0.5) * 8388607.0 * 1e-4;
        const int v = (int)lrint(kAmp * (sin(w * 1000.0) + sin(w * kHigh)) + noise);
        unsigned char* p = &rec->b[i * 6];
        p[0] = (unsigned char)(v & 255);
        p[1] = (unsigned char)((v >> 8) & 255);
        p[2] = (unsigned char)((v >> 16) & 255);
    }
}

static int SelfTest(void) {
    static const int    rates[] = { 96000, 176400, 192000 };
    static const double ppms[]  = { 0, 50, -120 };
    static const int    losts[] = { 0, 1, 24, -45 };
    int failed = 0;
    for (int rate : rates)
        for (double ppm : ppms)
            for (int lost : losts) {
                Rec rec;
                Fake(&rec, rate, ppm, lost);
                const CrossVerdict r = CrossJudge(rec, rate, 0);
                // A cut can fall on a block's edge, where no block holds it:
                // 3 s is one, so move the judge's blocks off it by the settle
                // skip. It is not (0.5 s is a whole number of blocks), so the
                // slip alone must tell.
                const bool ok = fabs(r.ppm - ppm) < 0.2 && fabs(r.v.slip - lost) < 0.2 &&
                                r.v.damaged <= (lost ? 1 : 0);
                if (!ok) failed++;
                printf("%6d %+5.0f ppm, %+3d lost: %-7s measured %+8.2f ppm, slip %+7.2f, "
                       "damaged %d, floor %.1f dBFS  %s\n", rate, ppm, lost, r.v.word, r.ppm,
                       r.v.slip, r.v.damaged, r.floor_db, ok ? "ok" : "FAILED");
            }
    // A click inside a block must be seen.
    for (int rate : rates) {
        Rec rec;
        Fake(&rec, rate, 50, 0);
        const size_t at = (size_t)(2.0012 * rate);
        for (size_t i = at; i < at + 24; i++) memset(&rec.b[i * 6], 0, 3);
        const CrossVerdict r = CrossJudge(rec, rate, 0);
        const bool ok = r.v.damaged == 1 && fabs(r.v.slip) < 0.2;
        if (!ok) failed++;
        printf("%6d 24 samples silent: %s, damaged %d, worst %.1f dBFS  %s\n", rate, r.v.word,
               r.v.damaged, r.worst_db, ok ? "ok" : "FAILED");
    }
    printf("%s\n", failed ? "SELF-TEST FAILED" : "self-test passed");
    return failed ? 1 : 0;
}

static FILE* OpenFile(const char* name, const char* mode) {
    FILE* f = NULL;
#ifdef _WIN32
    if (fopen_s(&f, name, mode) != 0) f = NULL;
#else
    f = fopen(name, mode);
#endif
    if (!f) printf("cannot open %s\n", name);
    return f;
}

static void SetTones(Play* p, int rate) {
    p->ph[0] = p->ph[1] = 0;
    p->st[0] = 2 * kPi * 1000.0 / rate;
    p->st[1] = 2 * kPi * kHigh / rate;
}

static int MakeFile(const char* name, int rate, double seconds) {
    FILE* f = OpenFile(name, "wb");
    if (!f) return 1;
    Play play;
    SetTones(&play, rate);
    std::vector<unsigned char> b((size_t)(rate / 10) * 6);
    int rc = 0;
    for (int i = 0; i < (int)(seconds * 10) && !rc; i++) {
        PlayCb(&play, b.data(), (unsigned long)b.size(), (unsigned)(rate / 10));
        if (fwrite(b.data(), 1, b.size(), f) != b.size()) rc = 1;
    }
    if (fclose(f) != 0) rc = 1;
    if (rc) printf("cannot write %s\n", name);
    return rc;
}

static void PrintVerdict(const CrossVerdict& r, int in) {
    printf("%-8s in%d %7.1f dBFS  damaged %4d of %d  slip %+.1f  per second", r.v.word, in,
           r.v.tone_db, r.v.damaged, r.v.blocks, r.v.slip);
    for (size_t s = 0; s < r.v.per_second.size(); s++) printf(" %d", r.v.per_second[s]);
    printf("  | clocks %+.2f ppm, remainder %.1f typical %.1f worst dBFS", r.ppm, r.floor_db,
           r.worst_db);
}

static int JudgeFile(const char* name, int rate) {
    FILE* f = OpenFile(name, "rb");
    if (!f) return 1;
    Rec rec;
    rec.n = 0;
    rec.b.assign((size_t)rate * 6 * 61, 0);                // a minute at most
    rec.n = fread(rec.b.data(), 1, rec.b.size(), f);
    fclose(f);
    const CrossVerdict a = CrossJudge(rec, rate, 0), b = CrossJudge(rec, rate, 1);
    const CrossVerdict& r = b.v.tone_db > a.v.tone_db ? b : a;
    PrintVerdict(r, &r == &b ? 2 : 1);
    printf("\n");
    return strcmp(r.v.word, "CLEAN") != 0 ? 3 : 0;
}

static int CrossUsage(void) {
    printf("crosstest --play PID:RATE --rec PID:RATE [--cycles 6] [--seconds 8] | --selftest |\n"
           "          --make FILE --rate RATE [--seconds 14] | --judge FILE --rate RATE\n");
    return 2;
}

static bool ParseEnd(const char* s, unsigned* pid, int* rate) {
    char* e = NULL;
    *pid = (unsigned)strtoul(s, &e, 16);
    if (e == s || *e != ':') return false;
    *rate = atoi(e + 1);
    return EmuRateId(*rate) >= 0;
}

int main(int argc, char** argv) {
    unsigned pid[2] = { 0, 0 };                            // 0 records, 1 plays
    int rate[2] = { 0, 0 }, cycles = 6, file_rate = 0;
    double seconds = 0;
    const char *make = NULL, *judge = NULL;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "--selftest")) return SelfTest();
        if (i + 1 >= argc) return CrossUsage();
        const char* val = argv[++i];
        if      (!strcmp(a, "--play"))    { if (!ParseEnd(val, &pid[1], &rate[1])) return CrossUsage(); }
        else if (!strcmp(a, "--rec"))     { if (!ParseEnd(val, &pid[0], &rate[0])) return CrossUsage(); }
        else if (!strcmp(a, "--cycles"))  cycles = atoi(val);
        else if (!strcmp(a, "--seconds")) seconds = atof(val);
        else if (!strcmp(a, "--make"))    make = val;
        else if (!strcmp(a, "--judge"))   judge = val;
        else if (!strcmp(a, "--rate"))    file_rate = atoi(val);
        else return CrossUsage();
    }
    if (make || judge) {
        if (EmuRateId(file_rate) < 0 || file_rate < 88200 || seconds < 0 || seconds > 600)
            return CrossUsage();
        return make ? MakeFile(make, file_rate, seconds > 0 ? seconds : 14.0)
                    : JudgeFile(judge, file_rate);
    }
    if (!(seconds > 0)) seconds = 8;
    if (!pid[0] || !pid[1] || pid[0] == pid[1] || cycles < 1 || seconds < 0.2 || seconds > 60 ||
        rate[0] < 88200 || rate[1] < 88200) {
        printf("two different boxes, both at 88200 or above (the 33.6 kHz tone)\n");
        return CrossUsage();
    }

    EmusbkDeviceInfo devs[8];
    int n = (int)(sizeof(devs) / sizeof(devs[0])), id[2] = { -1, -1 };
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    for (int d = 0; d < 2; d++) {
        for (int i = 0; i < n; i++) if (devs[i].pid == pid[d]) { id[d] = i; break; }
        if (id[d] < 0) { printf("no box with product id %04x\n", pid[d]); return 1; }
    }
    printf("%s plays at %d, %s records at %d, %.1f s a start\n", devs[id[1]].family_name, rate[1],
           devs[id[0]].family_name, rate[0], seconds);

#ifndef _WIN32
    // Linux only, as in duptest: our handles keep ALSA from taking the boxes
    // back between two starts.
    EmuTransport* hold[2] = { NULL, NULL };
    for (int d = 0; d < 2; d++) {
        int err = 0;
        hold[d] = EmuTransportOpen(devs[id[d]].interface_path, &err);
        if (!hold[d]) {
            printf("open failed (%d)\n", err);
            if (d) EmuTransportClose(hold[0]);
            return 1;
        }
    }
#endif

    int bad = 0;
    for (int c = 0; c < cycles; c++) {
        CrossPlay play;
        SetTones(&play.tone, rate[1]);
        play.frames = 0;
        Rec rec;
        rec.n = 0;
        rec.b.assign((size_t)((kSettleS + seconds + 1.0) * rate[0]) * 6, 0);

        EmusbkEngine* eng[2] = { NULL, NULL };
        for (int d = 1; d >= 0; d--) {
            unsigned char alt = 0;
            int rate_id = -1;
            // The product's choice for a box that does one direction only.
            EmuPickAlt(rate[d], 2, d ? EmuPlaybackPrefer1ms(pid[d], rate[d], 2, 1, 0)
                                     : EmuCapturePrefer1ms(pid[d], rate[d], 1),
                       &alt, &rate_id);
            EmusbkEngineCfg cfg;
            memset(&cfg, 0, sizeof(cfg));
            cfg.iface           = d ? 1 : 2;
            cfg.alt             = alt;
            cfg.rate_id         = rate_id;
            cfg.pkt_offset_adj  = -1;
            cfg.expect_channels = 2;
            eng[d] = EngineOpenByPath(&cfg, devs[id[d]].interface_path, d ? CrossPlayCb : RecCb,
                                      d ? (void*)&play : (void*)&rec);
            if (!eng[d]) break;
        }
        if (!eng[0] || !eng[1]) {
            printf("%2d OPENFAIL - is the audio service or a host still running?\n", c + 1);
            if (eng[0]) EngineClose(eng[0]);
            if (eng[1]) EngineClose(eng[1]);
            return 1;
        }
        // The tone first, and the recording once it really plays; it outlasts
        // the recording, so neither end of it is in what is judged.
        Job job[2] = { { eng[0], kSettleS + seconds }, { eng[1], kSettleS + seconds + 4.0 } };
        EmuThread th[2];
        int up[2] = { 0, 0 };
        up[1] = EmuThreadStart(&th[1], RunProc, &job[1]);
        const long enough = (long)(0.3 * rate[1]);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (up[1] && play.frames < enough && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (play.frames >= enough) up[0] = EmuThreadStart(&th[0], RunProc, &job[0]);
        else printf("%2d the playback did not start\n", c + 1);
        const unsigned wait_ms = (unsigned)((kSettleS + seconds) * 1000.0) + 15000u;
        for (int d = 0; d < 2; d++) {
            if (!up[d]) continue;
            if (!EmuThreadJoin(&th[d], wait_ms)) {
                printf("%2d a stream did not stop\n", c + 1);
                fflush(stdout);
                _Exit(1);                                  // it still uses the buffers
            }
            EmuThreadClose(&th[d]);
        }
        EmusbkEngineStats si, so;
        EngineGetStats(eng[0], &si);
        EngineGetStats(eng[1], &so);
        EngineClose(eng[0]);
        EngineClose(eng[1]);
        if (!up[0] || !up[1]) return 1;

        const CrossVerdict a = CrossJudge(rec, rate[0], 0), b = CrossJudge(rec, rate[0], 1);
        const CrossVerdict& r = b.v.tone_db > a.v.tone_db ? b : a;
        if (strcmp(r.v.word, "CLEAN") != 0) bad++;
        printf("%2d ", c + 1);
        PrintVerdict(r, &r == &b ? 2 : 1);
        printf(", usb err in %u out %u, bad headers %u\n", si.data_urbs_errored,
               so.data_urbs_errored, si.in_hdr_bad);
        fflush(stdout);
    }
#ifndef _WIN32
    EmuTransportClose(hold[0]);
    EmuTransportClose(hold[1]);
#endif
    printf("not clean: %d of %d\n", bad, cycles);
    return bad ? 3 : 0;
}
