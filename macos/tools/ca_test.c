// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// ca_test.c - a real Core Audio client of the installed emusbk plug-in
// (the macOS plan, step 3c). Unlike hal_host this goes through
// coreaudiod, the sandboxed driver helper and the public HAL API, the way
// any app does.
//
//   ca_test --list                      the devices Core Audio sees (all of them)
//   ca_test [--uid=UID] [--buffer=256] [--seconds=20] [--tone=440] [--amp=0.05]
//
// The IOProc plays a tone on outputs 1/2 and meters the input. Reported
// every 2 s: IO cycles, input/output frames, discontinuities (an input or
// output sample time that does not follow the last), overloads (Core
// Audio's processor-overload notification), the input peak - and, when the
// device's region can be opened by name (the user's own segments), the
// plug-in's and hubd's own counters: input frames missing, output frames
// late, frames hubd filled with silence.

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../engine/emusbk_os.h"
#include "../shared/emusbk_hal_region.h"

static AudioObjectPropertyAddress Addr(AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = { s, sc, kAudioObjectPropertyElementMain };
    return a;
}

static void Str(AudioObjectID id, AudioObjectPropertySelector s, char* out, size_t cap) {
    AudioObjectPropertyAddress a = Addr(s, kAudioObjectPropertyScopeGlobal);
    CFStringRef v = NULL;
    UInt32 sz = sizeof(v);
    out[0] = 0;
    if (AudioObjectGetPropertyData(id, &a, 0, NULL, &sz, &v) == 0 && v) {
        CFStringGetCString(v, out, (CFIndex)cap, kCFStringEncodingUTF8);
        CFRelease(v);
    }
}

static UInt32 U32(AudioObjectID id, AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = Addr(s, sc);
    UInt32 v = 0, sz = sizeof(v);
    if (AudioObjectGetPropertyData(id, &a, 0, NULL, &sz, &v) != 0) return 0xFFFFFFFFu;
    return v;
}

static UInt32 Channels(AudioObjectID id, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyStreamConfiguration, sc);
    UInt32 sz = 0, n = 0, i;
    AudioBufferList* bl;
    if (AudioObjectGetPropertyDataSize(id, &a, 0, NULL, &sz) != 0 || sz == 0) return 0;
    bl = (AudioBufferList*)malloc(sz);
    if (AudioObjectGetPropertyData(id, &a, 0, NULL, &sz, bl) == 0)
        for (i = 0; i < bl->mNumberBuffers; i++) n += bl->mBuffers[i].mNumberChannels;
    free(bl);
    return n;
}

static int List(const char* want_uid, AudioObjectID* found) {
    AudioObjectPropertyAddress a = Addr(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    UInt32 sz = 0, i, n;
    AudioObjectID ids[64];
    *found = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &sz) != 0) return 0;
    if (sz > sizeof(ids)) sz = sizeof(ids);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, ids) != 0) return 0;
    n = sz / (UInt32)sizeof(AudioObjectID);
    for (i = 0; i < n; i++) {
        char name[128], uid[200], man[128];
        Float64 rate = 0;
        AudioValueRange br = { 0, 0 };
        UInt32 s = sizeof(rate);
        AudioObjectPropertyAddress ra = Addr(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
        AudioObjectPropertyAddress ba = Addr(kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeGlobal);
        Str(ids[i], kAudioObjectPropertyName, name, sizeof(name));
        Str(ids[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
        Str(ids[i], kAudioObjectPropertyManufacturer, man, sizeof(man));
        AudioObjectGetPropertyData(ids[i], &ra, 0, NULL, &s, &rate);
        s = sizeof(br);
        AudioObjectGetPropertyData(ids[i], &ba, 0, NULL, &s, &br);
        if (!want_uid) {
            printf("%3u  %-28s %-24s %6.0f Hz  in %u out %u  buffer %.0f..%.0f  safety in %u out %u  uid %s\n",
                   (unsigned)ids[i], name, man, rate, (unsigned)Channels(ids[i], kAudioObjectPropertyScopeInput),
                   (unsigned)Channels(ids[i], kAudioObjectPropertyScopeOutput), br.mMinimum, br.mMaximum,
                   (unsigned)U32(ids[i], kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput),
                   (unsigned)U32(ids[i], kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput), uid);
        }
        if (!*found && ((want_uid && strcmp(uid, want_uid) == 0) ||
                        (!want_uid && strncmp(uid, "emu~", 4) == 0) ||
                        (want_uid && !want_uid[0] && strstr(man, "emusbk"))))
            *found = ids[i];
        if (!*found && !want_uid && strstr(man, "emusbk")) *found = ids[i];
    }
    return (int)n;
}

// ---- the IOProc ------------------------------------------------------------------
static struct {
    double phase, tone, amp, rate;
    _Atomic uint64_t cycles, in_frames, out_frames, in_disc, out_disc, overloads;
    Float64 next_in, next_out;
    _Atomic int peak_bits;                  // float bits of |max|
    _Atomic uint64_t first_cycle;           // mach time of the first IO cycle
    // --loopback: a one-frame click on outputs 1/2 once a second at a known
    // output sample time, found in inputs 1/2 (a cable from outputs 1/2 to
    // inputs 1/2), the difference in sample time recorded.
    int     loopback;
    double  next_click;                     // output sample time of the next click
    double  last_click;                     // output sample time of the last one written
    double  last_found;                     // input sample time of the last detection
    float   thresh;
    _Atomic uint64_t clicks, found;
    double  rt_sum, rt_min, rt_max;         // round trip, frames
    double  in_peak_click;                  // the detected clicks' level
} g;

static OSStatus Proc(AudioObjectID dev, const AudioTimeStamp* now, const AudioBufferList* in,
                     const AudioTimeStamp* in_t, AudioBufferList* out, const AudioTimeStamp* out_t, void* ctx) {
    UInt32 b, i;
    (void)dev; (void)now; (void)ctx;
    if (atomic_fetch_add(&g.cycles, 1) == 0) atomic_store(&g.first_cycle, mach_absolute_time());
    if (in && in->mNumberBuffers) {
        const AudioBuffer* ab = &in->mBuffers[0];
        const UInt32 frames = ab->mDataByteSize / (sizeof(float) * (ab->mNumberChannels ? ab->mNumberChannels : 1));
        float pk = 0;
        union { float f; int i; } u;
        if (g.next_in != 0 && fabs(in_t->mSampleTime - g.next_in) > 0.5) atomic_fetch_add(&g.in_disc, 1);
        g.next_in = in_t->mSampleTime + frames;
        for (i = 0; i < ab->mDataByteSize / sizeof(float); i++) {
            const float v = fabsf(((const float*)ab->mData)[i]);
            if (v > pk) pk = v;
        }
        u.i = atomic_load(&g.peak_bits);
        if (pk > u.f) { u.f = pk; atomic_store(&g.peak_bits, u.i); }
        if (g.loopback && g.last_click > 0) {
            const UInt32 ch = ab->mNumberChannels ? ab->mNumberChannels : 1;
            for (i = 0; i < frames; i++) {
                const float v = fabsf(((const float*)ab->mData)[i * ch]);
                const double at = in_t->mSampleTime + i;
                if (v > g.thresh && at - g.last_found > g.rate * 0.5) {
                    const double rt = at - g.last_click;
                    g.last_found = at;
                    if (rt > 0 && rt < g.rate * 0.5) {
                        g.rt_sum += rt;
                        if (g.rt_min == 0 || rt < g.rt_min) g.rt_min = rt;
                        if (rt > g.rt_max) g.rt_max = rt;
                        if (v > g.in_peak_click) g.in_peak_click = v;
                        atomic_fetch_add(&g.found, 1);
                    }
                    break;
                }
            }
        }
        atomic_fetch_add(&g.in_frames, frames);
    }
    if (out) {
        for (b = 0; b < out->mNumberBuffers; b++) {
            AudioBuffer* ab = &out->mBuffers[b];
            const UInt32 ch = ab->mNumberChannels ? ab->mNumberChannels : 1;
            const UInt32 frames = ab->mDataByteSize / (sizeof(float) * ch);
            float* p = (float*)ab->mData;
            double ph = g.phase;
            if (b == 0) {
                if (g.next_out != 0 && fabs(out_t->mSampleTime - g.next_out) > 0.5) atomic_fetch_add(&g.out_disc, 1);
                g.next_out = out_t->mSampleTime + frames;
                atomic_fetch_add(&g.out_frames, frames);
            }
            for (i = 0; i < frames; i++) {
                float v = (float)(sin(ph) * g.amp);
                UInt32 c;
                if (g.loopback) {
                    const double at = out_t->mSampleTime + i;
                    v = 0;
                    if (g.next_click == 0) g.next_click = at + g.rate;     // the first one second in
                    if (b == 0 && at >= g.next_click) {
                        v = (float)g.amp;
                        g.last_click = at;
                        g.next_click = at + g.rate;
                        atomic_fetch_add(&g.clicks, 1);
                    } else if (b != 0 && at == g.last_click) {
                        v = (float)g.amp;
                    }
                }
                for (c = 0; c < ch; c++) p[i * ch + c] = c < 2 ? v : 0.0f;
                ph += 2.0 * M_PI * g.tone / g.rate;
                if (ph > 2.0 * M_PI) ph -= 2.0 * M_PI;
            }
            if (b == out->mNumberBuffers - 1) g.phase = ph;
        }
    }
    return 0;
}

static OSStatus OnOverload(AudioObjectID id, UInt32 n, const AudioObjectPropertyAddress* a, void* ctx) {
    (void)id; (void)n; (void)a; (void)ctx;
    atomic_fetch_add(&g.overloads, 1);
    return 0;
}

// The device's region by name, read-only - only possible for the user's own
// segments, which is fine for a test tool. NULL = not available.
static EmuHalRegion* Region(const char* uid) {
    EmuShm dm, m;
    EmuHalDirectory* dir;
    unsigned i;
    char rn[80];
    if (!EmuShmOpen(&dm, EMU_HAL_DIR_NAME, 0)) return NULL;
    dir = (EmuHalDirectory*)EmuShmMap(&dm, sizeof(EmuHalDirectory), 0);
    for (i = 0; dir && i < EMU_HAL_DIR_MAX; i++) {
        const uint32_t h = atomic_load(&dir->box[i].hw_hash);
        if (!h || !atomic_load(&dir->box[i].present)) continue;
        EmuHalRegionNameA(h, rn, sizeof(rn));
        if (EmuShmOpen(&m, rn, 0)) {
            EmuHalRegion* t = (EmuHalRegion*)EmuShmMap(&m, sizeof(EmuHalRegion), 0);
            if (t && strcmp(t->uid, uid) == 0) return t;
            EmuShmClose(&m);
        }
    }
    return NULL;
}

int main(int argc, char** argv) {
    const char* want = NULL;
    int buffer = 256, seconds = 20, list = 0, i;
    double set_rate = 0;
    AudioObjectID dev = 0;
    AudioDeviceIOProcID pid = NULL;
    char name[128], uid[200];
    EmuHalRegion* r;
    uint64_t r_in_miss0 = 0, r_out_late0 = 0, r_hub_miss0 = 0, r_hub_frames0 = 0;
    g.tone = 440; g.amp = 0.05; g.thresh = 0.02f;
    for (i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--uid=", 6) == 0) { want = argv[i] + 6; continue; }
        if (sscanf(argv[i], "--buffer=%d", &buffer) == 1) continue;
        if (sscanf(argv[i], "--seconds=%d", &seconds) == 1) continue;
        if (sscanf(argv[i], "--tone=%lf", &g.tone) == 1) continue;
        if (sscanf(argv[i], "--amp=%lf", &g.amp) == 1) continue;
        if (strcmp(argv[i], "--list") == 0) { list = 1; continue; }
        if (strcmp(argv[i], "--loopback") == 0) { g.loopback = 1; continue; }
        if (sscanf(argv[i], "--rate=%lf", &set_rate) == 1) continue;
        fprintf(stderr, "usage: ca_test [--list] [--uid=UID] [--buffer=N] [--seconds=N] [--tone=HZ] [--amp=A]\n");
        return 2;
    }
    if (list) { List(NULL, &dev); return 0; }
    List(want ? want : NULL, &dev);
    if (!dev) { fprintf(stderr, "ca_test: no emusbk device (is the plug-in installed and hubd running?)\n"); return 1; }
    Str(dev, kAudioObjectPropertyName, name, sizeof(name));
    Str(dev, kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
    {
        AudioObjectPropertyAddress ra = Addr(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
        AudioObjectPropertyAddress ba = Addr(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
        AudioObjectPropertyAddress oa = Addr(kAudioDeviceProcessorOverload, kAudioObjectPropertyScopeGlobal);
        UInt32 s = sizeof(g.rate), bf = (UInt32)buffer, got = 0;
        AudioObjectGetPropertyData(dev, &ra, 0, NULL, &s, &g.rate);
        if (set_rate > 0 && set_rate != g.rate) {
            // As an app does: set the nominal rate, then wait for the device
            // to report it (the change completes asynchronously).
            mach_timebase_info_data_t tb;
            uint64_t t0;
            OSStatus st = AudioObjectSetPropertyData(dev, &ra, 0, NULL, sizeof(set_rate), &set_rate);
            int k;
            mach_timebase_info(&tb);
            t0 = mach_absolute_time();
            printf("ca_test: set rate %.0f -> %.0f Hz: status %d\n", g.rate, set_rate, (int)st);
            for (k = 0; k < 100 && st == 0; k++) {
                s = sizeof(g.rate);
                AudioObjectGetPropertyData(dev, &ra, 0, NULL, &s, &g.rate);
                if (g.rate == set_rate) break;
                usleep(50000);
            }
            printf("ca_test: the device reports %.0f Hz after %.0f ms\n", g.rate,
                   (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6);
            usleep(1500000);        // the new timeline settles before IO (as a DAW would wait on its own)
        }
        if (AudioObjectSetPropertyData(dev, &ba, 0, NULL, sizeof(bf), &bf) != 0)
            fprintf(stderr, "ca_test: could not set the buffer to %d\n", buffer);
        s = sizeof(got);
        AudioObjectGetPropertyData(dev, &ba, 0, NULL, &s, &got);
        AudioObjectAddPropertyListener(dev, &oa, OnOverload, NULL);
        printf("ca_test: device %u \"%s\" (%s), %.0f Hz, buffer %u, in %u / out %u ch, safety in %u out %u, latency in %u out %u\n",
               (unsigned)dev, name, uid, g.rate, (unsigned)got,
               (unsigned)Channels(dev, kAudioObjectPropertyScopeInput), (unsigned)Channels(dev, kAudioObjectPropertyScopeOutput),
               (unsigned)U32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput),
               (unsigned)U32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput),
               (unsigned)U32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput),
               (unsigned)U32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput));
    }
    r = Region(uid);
    if (r) {
        r_in_miss0 = atomic_load(&r->client_in_missing); r_out_late0 = atomic_load(&r->client_out_late);
        r_hub_miss0 = atomic_load(&r->out_missing); r_hub_frames0 = atomic_load(&r->out_frames);
    }
    {
        mach_timebase_info_data_t tb;
        uint64_t t0, t1, t2;
        mach_timebase_info(&tb);
        t0 = mach_absolute_time();
        if (AudioDeviceCreateIOProcID(dev, Proc, NULL, &pid) != 0) { fprintf(stderr, "ca_test: no IOProc\n"); return 1; }
        t1 = mach_absolute_time();
        if (AudioDeviceStart(dev, pid) != 0) { fprintf(stderr, "ca_test: could not start IO on the device\n"); return 1; }
        t2 = mach_absolute_time();
        while (!atomic_load(&g.first_cycle) && (mach_absolute_time() - t2) * tb.numer / tb.denom < 10000000000ull) usleep(1000);
        printf("ca_test: CreateIOProcID %.1f ms, AudioDeviceStart %.1f ms, first IO cycle %.1f ms after\n",
               (double)(t1 - t0) * tb.numer / tb.denom / 1e6, (double)(t2 - t1) * tb.numer / tb.denom / 1e6,
               atomic_load(&g.first_cycle)
                   ? ((double)atomic_load(&g.first_cycle) - (double)t2) * tb.numer / tb.denom / 1e6   // < 0: before Start returned
                   : -1.0);
    }
    for (i = 2; i <= seconds; i += 2) {
        union { float f; int i; } u;
        sleep(2);
        u.i = atomic_exchange(&g.peak_bits, 0);
        printf("t=%3ds cycles %llu  in %llu / out %llu frames  discontinuities in %llu out %llu  overloads %llu  input peak %.1f dBFS",
               i, (unsigned long long)atomic_load(&g.cycles), (unsigned long long)atomic_load(&g.in_frames),
               (unsigned long long)atomic_load(&g.out_frames), (unsigned long long)atomic_load(&g.in_disc),
               (unsigned long long)atomic_load(&g.out_disc), (unsigned long long)atomic_load(&g.overloads),
               u.f > 0 ? 20 * log10(u.f) : -144.0);
        if (g.loopback) {
            const uint64_t fnd = atomic_load(&g.found);
            const UInt32 lin = U32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput);
            const UInt32 lout = U32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
            printf(" | loopback: %llu/%llu clicks found", (unsigned long long)fnd,
                   (unsigned long long)atomic_load(&g.clicks));
            if (fnd)
                printf(", round trip %.0f..%.0f frames (mean %.1f = %.3f ms) at %.1f dBFS; published latency out %u + in %u = %u",
                       g.rt_min, g.rt_max, g.rt_sum / fnd, g.rt_sum / fnd / g.rate * 1000.0,
                       20 * log10(g.in_peak_click), (unsigned)lout, (unsigned)lin, (unsigned)(lout + lin));
        }
        if (r)
            printf(" | plug-in: in missing %llu, out late %llu | hubd unfilled %llu/%llu",
                   (unsigned long long)(atomic_load(&r->client_in_missing) - r_in_miss0),
                   (unsigned long long)(atomic_load(&r->client_out_late) - r_out_late0),
                   (unsigned long long)(atomic_load(&r->out_missing) - r_hub_miss0),
                   (unsigned long long)(atomic_load(&r->out_frames) - r_hub_frames0));
        printf("\n");
        fflush(stdout);
    }
    AudioDeviceStop(dev, pid);
    AudioDeviceDestroyIOProcID(dev, pid);
    return 0;
}
