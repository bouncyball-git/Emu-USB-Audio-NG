// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// asioduptest.cpp - duptest's measurement through ANY ASIO driver, so a box
// can be judged on the factory driver too (docs/findings.md, section 7).
//
//   asioduptest --list
//   asioduptest --name "<entry>" --info            (opens it, plays nothing)
//   asioduptest --name "<entry>" [--rates 96000,176400,192000] [--cycles 3]
//               [--seconds 8] [--buffer FRAMES]
//
// The tones, the blocks, the limit and the verdicts ARE duptest's: its source
// is included, with its main() renamed, so there is one judge and not two.
// Cable: Line Out 1 (left) to Input 1. The tones go to outputs 1 and 2.
//
// What differs from duptest: the driver starts both directions itself, so
// there is no "rec first / play first", and the USB counters are out of reach.
// Instead `missed` counts buffers the driver skipped (its sample position
// jumped) and `late` the callbacks over 1.5 buffers after the one before.
// DAMAGE WITH EITHER OF THEM ABOVE 0 MAY BE THE COMPUTER, NOT THE BOX.
//
// Exit code: 0 all clean, 3 some not, 1 the test could not run, 2 bad arguments.

#define main DuptestMain
#include "duptest.cpp"
#undef main

#include <windows.h>
#include <objbase.h>
#include "../../asio/asio_sdk.h"
#include "../../asio/emusbk_iasio.h"

static IASIO*          s_asio;
static ASIOBufferInfo  s_bi[4];          // in 1, in 2, out 1, out 2
static ASIOSampleType  s_type[4];
static int             s_nin;
static long            s_frames;
static Play            s_play;
static Rec             s_rec;
static volatile LONG   s_run, s_reset;
static long            s_calls, s_missed, s_late;
static long long       s_last_pos;
static LARGE_INTEGER   s_last_t, s_freq;

static void Put(void* buf, long i, ASIOSampleType t, int v) {
    if (t == ASIOSTInt24LSB) {
        unsigned char* p = (unsigned char*)buf + (size_t)i * 3;
        p[0] = (unsigned char)(v & 255);
        p[1] = (unsigned char)((v >> 8) & 255);
        p[2] = (unsigned char)((v >> 16) & 255);
    } else {
        ((int*)buf)[i] = v * 256;
    }
}

static void Get(const void* buf, long i, ASIOSampleType t, unsigned char* to) {
    const unsigned char* p = (const unsigned char*)buf +
        (size_t)i * (t == ASIOSTInt24LSB ? 3u : 4u) + (t == ASIOSTInt24LSB ? 0u : 1u);
    to[0] = p[0]; to[1] = p[1]; to[2] = p[2];
}

static void Switch(long index, ASIOBool) {
    if (!s_run) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    ASIOSamples sp = {};
    ASIOTimeStamp ts = {};
    if (s_asio->getSamplePosition(&sp, &ts) == ASE_OK) {
        const long long pos = ((long long)sp.hi << 32) | sp.lo;
        if (s_calls > 1 && pos != s_last_pos + s_frames) s_missed++;
        s_last_pos = pos;
    }
    ASIOSampleRate rate = 0;
    s_asio->getSampleRate(&rate);
    if (s_calls > 1 && rate > 0 &&
        (double)(now.QuadPart - s_last_t.QuadPart) / (double)s_freq.QuadPart >
            1.5 * (double)s_frames / rate) s_late++;
    s_last_t = now;
    s_calls++;

    for (long i = 0; i < s_frames; i++) {
        const int v = (int)lrint(kAmp * (sin(s_play.ph[0]) + sin(s_play.ph[1])));
        for (int k = 0; k < 2; k++) {
            s_play.ph[k] += s_play.st[k];
            if (s_play.ph[k] > 2 * kPi) s_play.ph[k] -= 2 * kPi;
        }
        Put(s_bi[s_nin].buffers[index], i, s_type[s_nin], v);
        Put(s_bi[s_nin + 1].buffers[index], i, s_type[s_nin + 1], v);
        if (s_rec.n + 6 <= s_rec.b.size()) {
            unsigned char* to = &s_rec.b[s_rec.n];
            for (int c = 0; c < 2; c++) {
                const int from = c < s_nin ? c : 0;
                Get(s_bi[from].buffers[index], i, s_type[from], to + c * 3);
            }
            s_rec.n += 6;
        }
    }
    s_asio->outputReady();
}

static ASIOTime* SwitchTime(ASIOTime* t, long index, ASIOBool direct) {
    Switch(index, direct);
    return t;
}

static void RateChanged(ASIOSampleRate) {}

static long Message(long selector, long value, void*, double*) {
    switch (selector) {
        case kAsioSelectorSupported:
            return value == kAsioEngineVersion || value == kAsioResetRequest ||
                   value == kAsioSupportsTimeInfo;
        case kAsioEngineVersion:    return 2;
        case kAsioSupportsTimeInfo: return 1;
        case kAsioResetRequest:     InterlockedIncrement(&s_reset); return 1;
        default:                    return 0;
    }
}

static void PumpFor(DWORD ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (now >= end) return;
        MsgWaitForMultipleObjects(0, NULL, FALSE, (DWORD)(end - now), QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}

static int List(void) {
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO", 0, KEY_READ, &k) != ERROR_SUCCESS) {
        printf("no ASIO drivers\n");
        return 1;
    }
    for (DWORD i = 0;; i++) {
        char n[256];
        DWORD c = sizeof(n);
        if (RegEnumKeyExA(k, i, n, &c, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        printf("%s\n", n);
    }
    RegCloseKey(k);
    return 0;
}

static int AsioUsage(void) {
    printf("asioduptest --list | --name \"<entry>\" [--info] [--rates 96000,176400,192000]\n"
           "            [--cycles 3] [--seconds 8] [--buffer FRAMES]\n");
    return 2;
}

int main(int argc, char** argv) {
    const char* name = NULL;
    int cycles = 3, info = 0;
    long buffer = 0;
    double seconds = 8;
    std::vector<int> rates;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "--list")) return List();
        if (!strcmp(a, "--info")) { info = 1; continue; }
        if (i + 1 >= argc) return AsioUsage();
        const char* val = argv[++i];
        if      (!strcmp(a, "--name"))    name = val;
        else if (!strcmp(a, "--cycles"))  cycles = atoi(val);
        else if (!strcmp(a, "--seconds")) seconds = atof(val);
        else if (!strcmp(a, "--buffer"))  buffer = atol(val);
        else if (!strcmp(a, "--rates")) {
            for (const char* p = val; *p;) {
                char* e = NULL;
                const long r = strtol(p, &e, 10);
                if (e == p || r < 8000 || r > 192000) return AsioUsage();
                rates.push_back((int)r);
                p = *e == ',' ? e + 1 : e;
            }
        }
        else return AsioUsage();
    }
    if (!name || cycles < 1 || seconds < 0.2 || seconds > 60 || buffer < 0) return AsioUsage();
    if (rates.empty()) { rates.push_back(96000); rates.push_back(176400); rates.push_back(192000); }

    char key[320], id[64] = "";
    wchar_t wid[64] = L"";
    _snprintf_s(key, sizeof(key), _TRUNCATE, "SOFTWARE\\ASIO\\%s", name);
    DWORD bytes = sizeof(id);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, "CLSID", RRF_RT_REG_SZ, NULL, id, &bytes) != ERROR_SUCCESS) {
        printf("no ASIO entry \"%s\" (see --list)\n", name);
        return 1;
    }
    MultiByteToWideChar(CP_ACP, 0, id, -1, wid, 64);
    CLSID clsid;
    if (FAILED(CLSIDFromString(wid, &clsid)) || FAILED(CoInitialize(NULL))) { printf("bad CLSID\n"); return 1; }
    HRESULT hr = CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, clsid, (void**)&s_asio);
    if (FAILED(hr) || !s_asio) { printf("cannot load the driver (0x%08lx)\n", (unsigned long)hr); return 1; }
    if (s_asio->init(GetDesktopWindow()) != ASIOTrue) {
        char why[256] = "";
        s_asio->getErrorMessage(why);
        printf("the driver refused to start: %.200s\n", why);
        s_asio->Release();
        return 1;
    }
    QueryPerformanceFrequency(&s_freq);
    long nin = 0, nout = 0;
    char drv[256] = "";
    s_asio->getDriverName(drv);
    s_asio->getChannels(&nin, &nout);
    printf("%.200s, driver version %ld, %ld in / %ld out, %.1f s a start\n", drv,
           s_asio->getDriverVersion(), nin, nout, seconds);
    if (nin < 1 || nout < 2) { printf("needs 1 input and 2 outputs\n"); s_asio->Release(); return 1; }
    s_nin = nin >= 2 ? 2 : 1;

    if (info) {
        for (int dir = 1; dir >= 0; dir--)
            for (long c = 0; c < (dir ? nin : nout); c++) {
                ASIOChannelInfo ci = {};
                ci.channel = c; ci.isInput = dir;
                if (s_asio->getChannelInfo(&ci) == ASE_OK)
                    printf("  %-3s %ld: %-31.31s type %ld\n", dir ? "in" : "out", c + 1, ci.name, ci.type);
            }
        ASIOSampleRate now = 0;
        s_asio->getSampleRate(&now);
        printf("  rate now %.0f; can:", now);
        static const int all[] = { 44100, 48000, 88200, 96000, 176400, 192000 };
        for (int r : all) printf(" %d=%s", r, s_asio->canSampleRate(r) == ASE_OK ? "yes" : "no");
        long mn = 0, mx = 0, pref = 0, gran = 0;
        s_asio->getBufferSize(&mn, &mx, &pref, &gran);
        printf("\n  buffer min %ld max %ld preferred %ld step %ld\n", mn, mx, pref, gran);
        ASIOClockSource cs[8] = {};
        long ncs = 8;
        if (s_asio->getClockSources(cs, &ncs) == ASE_OK)
            for (long i = 0; i < ncs && i < 8; i++)
                printf("  clock %ld: %.31s%s\n", cs[i].index, cs[i].name, cs[i].isCurrentSource ? " (in use)" : "");
        s_asio->Release();
        return 0;
    }

    std::vector<int> bad(rates.size(), 0), silent(rates.size(), 0);
    int failed = 0;
    for (int c = 0; c < cycles && !failed; c++) {
        for (size_t k = 0; k < rates.size() && !failed; k++) {
            const int rate = rates[k];
            const ASIOError se = s_asio->setSampleRate(rate);
            ASIOSampleRate got = 0;
            s_asio->getSampleRate(&got);
            if (se != ASE_OK || (int)(got + 0.5) != rate) {
                printf("%2d %6d the driver refused the rate (rc %ld, it says %.0f)\n", c + 1, rate, se, got);
                failed = 1;
                break;
            }
            long mn = 0, mx = 0, pref = 0, gran = 0;
            s_asio->getBufferSize(&mn, &mx, &pref, &gran);
            s_frames = buffer ? buffer : pref;

            memset(s_bi, 0, sizeof(s_bi));
            for (int i = 0; i < s_nin + 2; i++) {
                s_bi[i].isInput    = i < s_nin ? ASIOTrue : ASIOFalse;
                s_bi[i].channelNum = i < s_nin ? i : i - s_nin;
                ASIOChannelInfo ci = {};
                ci.channel = s_bi[i].channelNum; ci.isInput = s_bi[i].isInput;
                if (s_asio->getChannelInfo(&ci) != ASE_OK ||
                    (ci.type != ASIOSTInt32LSB && ci.type != ASIOSTInt24LSB)) {
                    printf("channel %d: sample type %ld is not supported\n", i, ci.type);
                    failed = 1;
                }
                s_type[i] = ci.type;
            }
            if (failed) break;

            s_play = {};
            s_play.st[0] = 2 * kPi * 1000.0 / rate;
            s_play.st[1] = 2 * kPi * (rate / 20 * 7) / rate;
            s_rec.n = 0;
            s_rec.b.assign((size_t)((kSettleS + seconds + 1.0) * rate) * 6, 0);
            s_calls = s_missed = s_late = 0;
            InterlockedExchange(&s_reset, 0);

            ASIOCallbacks cb = { Switch, RateChanged, Message, SwitchTime };
            ASIOError e = s_asio->createBuffers(s_bi, s_nin + 2, s_frames, &cb);
            if (e != ASE_OK) {
                printf("%2d %6d createBuffers(%ld) failed (%ld)\n", c + 1, rate, s_frames, e);
                failed = 1;
                break;
            }
            for (int i = s_nin; i < s_nin + 2; i++)
                for (int b = 0; b < 2; b++)
                    memset(s_bi[i].buffers[b], 0,
                           (size_t)s_frames * (s_type[i] == ASIOSTInt24LSB ? 3u : 4u));
            InterlockedExchange(&s_run, 1);
            e = s_asio->start();
            if (e == ASE_OK) PumpFor((DWORD)((kSettleS + seconds) * 1000.0));
            InterlockedExchange(&s_run, 0);
            if (e == ASE_OK) s_asio->stop();
            PumpFor(50);                                   // a last callback leaves
            s_asio->disposeBuffers();
            if (e != ASE_OK) {
                printf("%2d %6d start failed (%ld)\n", c + 1, rate, e);
                failed = 1;
                break;
            }

            const Verdict a = Judge(s_rec, rate, 0), b = Judge(s_rec, rate, 1);
            const Verdict& v = b.tone_db > a.tone_db ? b : a;
            if (strcmp(v.word, "CLEAN") != 0) bad[k]++;
            if (!strcmp(v.word, "SILENT")) silent[k]++;
            printf("%2d %6d %-8s in%d %7.1f dBFS  damaged %4d of %d  slip %+.1f  per second",
                   c + 1, rate, v.word, &v == &b ? 2 : 1, v.tone_db, v.damaged, v.blocks, v.slip);
            for (size_t s = 0; s < v.per_second.size(); s++) printf(" %d", v.per_second[s]);
            printf("  | buffer %ld, missed %ld, late %ld, recorded %.2f s, resets %ld\n", s_frames,
                   s_missed, s_late, (double)(s_rec.n / 6) / rate, s_reset);
            fflush(stdout);
        }
    }
    s_asio->Release();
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
