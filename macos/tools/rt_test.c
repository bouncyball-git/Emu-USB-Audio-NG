// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// rt_test.c - a round trip through one channel of any Core Audio device:
// noise out of output channel K, found again on input channel J by
// cross-correlation, in Core Audio sample time. The lag is what the device's
// output + input latency should add to (macos/app/latcal.h, "WHAT IS
// STORED"), so it measures an aggregate's figure, and - one box's loopback
// against another's through the same aggregate - the alignment between them.
//
//   rt_test --list                         devices: id, name, channels, uid
//   rt_test --uid=UID [--out=K] [--in=J]   K, J 1-based (in defaults to out)
//           [--rate=HZ] [--runs=3] [--amp=0.05] [--seconds=1.5]
//   rt_test --uid=UID --scan               noise on each output, every input's level
//   ... --also=K2,K3:J3...                 the same noise out of these outputs too (K:J -
//                                          out K captured on in J), each
//                                          found on its own input IN THE SAME session -
//                                          the boxes' alignment (one session, one start)
//   ... --wait=S                           capture S seconds into the session (the
//                                          software clock aligns outputs after 25 s)
//   ... --profile                          per 4096-frame window: its own lag and
//                                          correlation - a lag that moves is
//                                          dropped or repeated frames
//
// One line per run: the lag in frames and ms, the correlation (under ~0.3 is
// not a measurement), the input's peak, and what the device publishes
// (latency and safety offset each way).

#include <CoreAudio/CoreAudio.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static AudioObjectPropertyAddress A(AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = { s, sc, kAudioObjectPropertyElementMain };
    return a;
}

static AudioObjectID Dev(const char* uid) {
    AudioObjectPropertyAddress a = A(kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    CFStringRef u = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
    AudioObjectID d = 0;
    UInt32 sz = sizeof(d);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(u), &u, &sz, &d);
    CFRelease(u);
    return d;
}

static UInt32 U32(AudioObjectID d, AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = A(s, sc);
    UInt32 v = 0, sz = sizeof(v);
    AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &v);
    return v;
}

static double Rate(AudioObjectID d) {
    AudioObjectPropertyAddress a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 r = 0;
    UInt32 sz = sizeof(r);
    AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &r);
    return r;
}

static int SetRate(AudioObjectID d, double hz) {
    AudioObjectPropertyAddress a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 r = hz;
    return AudioObjectSetPropertyData(d, &a, 0, NULL, sizeof(r), &r) == noErr;
}

static int Channels(AudioObjectID d, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = A(kAudioDevicePropertyStreamConfiguration, sc);
    UInt32 sz = 0, n = 0, i;
    AudioBufferList* l;
    if (AudioObjectGetPropertyDataSize(d, &a, 0, NULL, &sz) != noErr || !sz) return 0;
    l = (AudioBufferList*)malloc(sz);
    if (l && AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, l) == noErr)
        for (i = 0; i < l->mNumberBuffers; i++) n += l->mBuffers[i].mNumberChannels;
    free(l);
    return (int)n;
}

static void Str(AudioObjectID d, AudioObjectPropertySelector s, char* out, size_t cap) {
    AudioObjectPropertyAddress a = A(s, kAudioObjectPropertyScopeGlobal);
    CFStringRef v = NULL;
    UInt32 sz = sizeof(v);
    out[0] = 0;
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &v) == noErr && v) {
        CFStringGetCString(v, out, (CFIndex)cap, kCFStringEncodingUTF8);
        CFRelease(v);
    }
}

// ---- the stream: one interleaved buffer each way (the emusbk devices') ----
static struct {
    float *ref, *cap;
    float *cap2[8];                    // --also: each extra input's capture
    int    also[8], n_also;            // 0-based output channels
    int    also_in[8];                 // 0-based input each is captured on (= the output unless K:J)
    long   n;
    double t0, arm_at;
    atomic_int armed, done;
    atomic_long cycles;
    uint32_t lcg;
    int    out_ch, in_ch, scan;
    double amp;
    float  peak[64];
} g;

static OSStatus Proc(AudioObjectID dev, const AudioTimeStamp* now, const AudioBufferList* in,
                     const AudioTimeStamp* in_t, AudioBufferList* out, const AudioTimeStamp* out_t, void* ctx) {
    UInt32 f, k;
    (void)dev; (void)now; (void)ctx;
    if (in && in->mNumberBuffers && in->mBuffers[0].mData) {
        const AudioBuffer* ab = &in->mBuffers[0];
        const UInt32 ch = ab->mNumberChannels ? ab->mNumberChannels : 1, fr = ab->mDataByteSize / (4 * ch);
        const float* p = (const float*)ab->mData;
        for (f = 0; f < fr; f++) {
            for (k = 0; k < ch && k < 64; k++) if (fabsf(p[f * ch + k]) > g.peak[k]) g.peak[k] = fabsf(p[f * ch + k]);
            if (g.t0 > 0 && (UInt32)g.in_ch < ch) {
                const long i = (long)(in_t->mSampleTime + f - g.t0);
                if (i >= 0 && i < g.n) {
                    int a;
                    g.cap[i] = p[f * ch + g.in_ch];
                    for (a = 0; a < g.n_also; a++) if ((UInt32)g.also_in[a] < ch) g.cap2[a][i] = p[f * ch + g.also_in[a]];
                    if (i == g.n - 1) atomic_store(&g.done, 1);
                }
            }
        }
        atomic_fetch_add(&g.cycles, 1);
    }
    if (out && out->mNumberBuffers && out->mBuffers[0].mData) {
        AudioBuffer* ab = &out->mBuffers[0];
        const UInt32 ch = ab->mNumberChannels ? ab->mNumberChannels : 1, fr = ab->mDataByteSize / (4 * ch);
        float* p = (float*)ab->mData;
        memset(p, 0, ab->mDataByteSize);
        if ((UInt32)g.out_ch >= ch) return noErr;
        if (atomic_load(&g.armed) && g.t0 == 0 && out_t->mSampleTime >= g.arm_at) g.t0 = out_t->mSampleTime;
        for (f = 0; f < fr; f++) {
            float v;
            g.lcg = g.lcg * 1664525u + 1013904223u;
            v = (float)(((double)(int32_t)g.lcg / 2147483648.0) * g.amp);
            p[f * ch + g.out_ch] = v;
            {
                int a;
                for (a = 0; a < g.n_also; a++) if ((UInt32)g.also[a] < ch) p[f * ch + g.also[a]] = v;
            }
            if (g.t0 > 0 && g.ref) {
                const long i = (long)(out_t->mSampleTime + f - g.t0);
                if (i >= 0 && i < g.n) g.ref[i] = v;
            }
        }
    }
    return noErr;
}

// The lag search latcal uses (Windows' BestLagAt): skip the first quarter,
// an 8192-frame window, lags up to 200 ms.
static double BestLag(long n, long rate, long* lag) {
    long win = 8192, maxl = rate / 5, l, i;
    const long base = n / 4;
    double re = 0, best = -1;
    *lag = -1;
    if (win > n / 8) win = n / 8;
    if (maxl > n / 4) maxl = n / 4;
    if (win <= 0 || base + win + maxl > n) return -1;
    for (i = 0; i < win; i++) re += (double)g.ref[base + i] * g.ref[base + i];
    if (re <= 0) return -1;
    for (l = 0; l <= maxl; l++) {
        double dot = 0, ce = 0;
        for (i = 0; i < win; i++) { const double r = g.ref[base + i], c = g.cap[base + i + l]; dot += r * c; ce += c * c; }
        if (ce > 0) { const double k = dot / sqrt(re * ce); if (k > best) { best = k; *lag = l; } }
    }
    return best;
}

// The lag in one window [base, base+win), searched around `centre`.
static double LagAt(long base, long win, long centre, long span, long* lag) {
    double re = 0, best = -1;
    long l, i;
    *lag = -1;
    for (i = 0; i < win; i++) re += (double)g.ref[base + i] * g.ref[base + i];
    if (re <= 0) return -1;
    for (l = centre - span; l <= centre + span; l++) {
        double dot = 0, ce = 0;
        if (l < 0 || base + win + l > g.n) continue;
        for (i = 0; i < win; i++) { const double r = g.ref[base + i], c = g.cap[base + i + l]; dot += r * c; ce += c * c; }
        if (ce > 0) { const double k = dot / sqrt(re * ce); if (k > best) { best = k; *lag = l; } }
    }
    return best;
}

static double Db(float v) { return 20.0 * log10((double)v + 1e-9); }

static void List(void) {
    AudioObjectPropertyAddress a = A(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    UInt32 sz = 0, i;
    AudioObjectID* ids;
    AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &sz);
    ids = (AudioObjectID*)malloc(sz);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, ids);
    for (i = 0; i < sz / sizeof(AudioObjectID); i++) {
        char name[128], uid[160];
        Str(ids[i], kAudioObjectPropertyName, name, sizeof(name));
        Str(ids[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
        printf("%4u  %-28s %6.0f Hz  in %2d out %2d  uid %s\n", ids[i], name, Rate(ids[i]),
               Channels(ids[i], kAudioObjectPropertyScopeInput), Channels(ids[i], kAudioObjectPropertyScopeOutput), uid);
    }
    free(ids);
}

int main(int argc, char** argv) {
    const char* uid = NULL;
    int out_k = 1, in_k = 0, rate = 0, runs = 3, scan = 0, profile = 0, i;
    int also[8], also_in[8], n_also = 0;
    double amp = 0.05, secs = 1.5, wait = 1.0;
    AudioObjectID d;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--list")) { List(); return 0; }
        else if (!strncmp(argv[i], "--uid=", 6))     uid = argv[i] + 6;
        else if (!strncmp(argv[i], "--out=", 6))     out_k = atoi(argv[i] + 6);
        else if (!strncmp(argv[i], "--in=", 5))      in_k = atoi(argv[i] + 5);
        else if (!strncmp(argv[i], "--rate=", 7))    rate = atoi(argv[i] + 7);
        else if (!strncmp(argv[i], "--runs=", 7))    runs = atoi(argv[i] + 7);
        else if (!strncmp(argv[i], "--amp=", 6))     amp = atof(argv[i] + 6);
        else if (!strncmp(argv[i], "--seconds=", 10)) secs = atof(argv[i] + 10);
        else if (!strcmp(argv[i], "--scan"))         scan = 1;
        else if (!strcmp(argv[i], "--profile"))      profile = 1;
        else if (!strncmp(argv[i], "--wait=", 7))    wait = atof(argv[i] + 7);
        else if (!strncmp(argv[i], "--also=", 7)) {
            const char* q = argv[i] + 7;
            // K (out K -> in K) or K:J (out K -> in J: one box's output into another's input)
            while (*q && n_also < 8) {
                const char* c = strchr(q, ':');
                const char* comma = strchr(q, ',');
                also[n_also] = atoi(q) - 1;
                also_in[n_also] = (c && (!comma || c < comma)) ? atoi(c + 1) - 1 : also[n_also];
                n_also++;
                q = comma; if (!q) break; q++;
            }
        }
        else { fprintf(stderr, "rt_test: unknown option %s\n", argv[i]); return 2; }
    }
    if (!uid) { fprintf(stderr, "usage: rt_test --list | --uid=UID [--out=K] [--in=J] [--rate=HZ] [--runs=N] | --uid=UID --scan\n"); return 2; }
    if (!in_k) in_k = out_k;
    d = Dev(uid);
    if (!d) { fprintf(stderr, "rt_test: no device with uid %s\n", uid); return 1; }
    if (rate && fabs(Rate(d) - rate) > 0.5) {
        SetRate(d, rate);
        for (i = 0; i < 100 && fabs(Rate(d) - rate) > 0.5; i++) usleep(50000);
        if (fabs(Rate(d) - rate) > 0.5) { fprintf(stderr, "rt_test: the device did not take %d Hz\n", rate); return 1; }
        sleep(3);                                         // the boxes relock after a rate change
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (scan) {
        const int no = Channels(d, kAudioObjectPropertyScopeOutput), ni = Channels(d, kAudioObjectPropertyScopeInput);
        for (out_k = 0; out_k < no; out_k++) {
            AudioDeviceIOProcID pid = NULL;
            memset(&g, 0, sizeof(g));
            g.out_ch = out_k; g.in_ch = -1; g.amp = amp; g.lcg = 1;
            AudioDeviceCreateIOProcID(d, Proc, NULL, &pid);
            AudioDeviceStart(d, pid);
            usleep(1500000);
            memset(g.peak, 0, sizeof(g.peak));
            usleep(800000);
            AudioDeviceStop(d, pid);
            AudioDeviceDestroyIOProcID(d, pid);
            printf("out %d ->", out_k + 1);
            for (i = 0; i < ni && i < 64; i++) printf(" in%d %5.1f", i + 1, Db(g.peak[i]));
            printf("\n");
            usleep(200000);
        }
        return 0;
    }
    for (i = 0; i < runs; i++) {
        AudioDeviceIOProcID pid = NULL;
        AudioTimeStamp ts;
        long lag = -1;
        double c = -1;
        int w;
        memset(&g, 0, sizeof(g));
        g.out_ch = out_k - 1; g.in_ch = in_k - 1; g.amp = amp; g.lcg = 0x2545F491u + (uint32_t)i;
        g.n = (long)(secs * Rate(d));
        g.n_also = n_also;
        {
            int a;
            for (a = 0; a < n_also; a++) { g.also[a] = also[a]; g.also_in[a] = also_in[a]; g.cap2[a] = (float*)calloc((size_t)g.n, sizeof(float)); }
        }
        g.ref = (float*)calloc((size_t)g.n, sizeof(float));
        g.cap = (float*)calloc((size_t)g.n, sizeof(float));
        {
            // Proc writes cap and every cap2 unchecked: a run too long to
            // allocate stops here, not in the IO thread.
            int a, ok = g.n > 0 && g.ref && g.cap;
            for (a = 0; a < n_also; a++) if (!g.cap2[a]) ok = 0;
            if (!ok) { fprintf(stderr, "rt_test: no memory for a %.0f s run\n", secs); return 1; }
        }
        if (AudioDeviceCreateIOProcID(d, Proc, NULL, &pid) != noErr || AudioDeviceStart(d, pid) != noErr) {
            fprintf(stderr, "rt_test: the device did not start\n");
            return 1;
        }
        for (w = 0; w < 160 && atomic_load(&g.cycles) < 4; w++) usleep(50000);
        if (AudioDeviceGetCurrentTime(d, &ts) != noErr) ts.mSampleTime = 0;
        g.arm_at = ts.mSampleTime + wait * Rate(d);
        atomic_store(&g.armed, 1);
        for (w = 0; !atomic_load(&g.done) && w < (int)((secs + wait + 4) * 50); w++) usleep(20000);
        {
            const UInt32 lo = U32(d, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
            const UInt32 li = U32(d, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput);
            const UInt32 so = U32(d, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
            const UInt32 si = U32(d, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput);
            AudioDeviceStop(d, pid);
            AudioDeviceDestroyIOProcID(d, pid);
            if (atomic_load(&g.done)) c = BestLag(g.n, (long)Rate(d), &lag);
            {
                // The same session's other inputs: each lag, and its offset
                // from the first - the boxes' alignment.
                int a;
                for (a = 0; a < g.n_also && lag >= 0; a++) {
                    long l2;
                    float* keep = g.cap;
                    double c2;
                    g.cap = g.cap2[a];
                    c2 = BestLag(g.n, (long)Rate(d), &l2);
                    g.cap = keep;
                    printf("  same session: out %d -> in %d lag %ld frames (corr %.2f) - %+ld frames from out/in %d\n",
                           g.also[a] + 1, g.also_in[a] + 1, l2, c2, l2 - lag, out_k);
                    free(g.cap2[a]);
                }
            }
            if (profile && lag >= 0) {
                long b;
                printf("  windows of 4096 around %ld:", lag);
                for (b = 0; b + 4096 + lag + 200 < g.n; b += 4096) {
                    long wl;
                    const double wc = LagAt(b, 4096, lag, 200, &wl);
                    printf(" %ld(%.2f)", wl, wc);
                }
                printf("\n");
            }
            printf("%.0f Hz out %d -> in %d run %d: lag %ld frames (%.2f ms) corr %.2f peak %.1f dBFS | "
                   "published latency out %u in %u, safety out %u in %u\n",
                   Rate(d), out_k, in_k, i + 1, lag, lag >= 0 ? lag * 1000.0 / Rate(d) : -1.0, c,
                   Db(g.peak[in_k - 1 < 64 ? in_k - 1 : 0]), lo, li, so, si);
        }
        free(g.ref); free(g.cap);
        usleep(300000);
    }
    return 0;
}
