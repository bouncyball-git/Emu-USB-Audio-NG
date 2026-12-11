// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hal_host.c - load the emusbk HAL plug-in the way coreaudiod does, outside
// coreaudiod, and drive it (the macOS plan, step 3a).
//
// Nothing is installed: the bundle is loaded from the build directory through
// CFPlugIn (the factory for kAudioServerPlugInTypeUUID, then QueryInterface
// for kAudioServerPlugInDriverInterfaceUUID), with a host interface of our
// own. Then:
//
//   1. every object and property the HAL would read is dumped, through the
//      driver's own HasProperty / GetPropertyDataSize / GetPropertyData;
//   2. IO cycles are run as Core Audio's IO thread runs them, timed ONLY from
//      the plug-in's GetZeroTimeStamp: the wake time of a cycle is the latest
//      zero timestamp extrapolated at the rate its successive pairs imply;
//      the input range is one buffer ending the input safety offset before
//      "now", the output range starts one buffer plus the output safety
//      offset after it (the reference measured that Core Audio writes that
//      far ahead: write lead = 2 x buffer + safety + jitter);
//   3. the zero timestamps are checked as Core Audio would see them: the
//      sample time only advances in whole periods, the host time only
//      forward, the seed constant, and each new pair where the previous
//      predicted it (the jitter);
//   4. the region's counters say what reached where: input frames missing,
//      output frames late (the plug-in's own counts), output frames hubd
//      filled with nothing.
//
//   hal_host [--bundle=PATH] [--buffer=512] [--seconds=20] [--tone=440] [--amp=0.05]
//            [--list]   (dump only, no IO)

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../engine/emusbk_os.h"
#include "../shared/emusbk_hal_region.h"

static AudioServerPlugInDriverRef g_drv;
static unsigned g_props_changed, g_config_requests;
static volatile int g_reconfigured;        // the IO loop re-reads the device, as coreaudiod would
static double g_tps;

// ---- the host interface ---------------------------------------------------------
static OSStatus HostPropertiesChanged(AudioServerPlugInHostRef h, AudioObjectID obj, UInt32 n,
                                      const AudioObjectPropertyAddress* a) {
    UInt32 i;
    (void)h;
    for (i = 0; i < n; i++) {
        const UInt32 s = a[i].mSelector;
        printf("  [host] PropertiesChanged obj %u '%c%c%c%c'\n", (unsigned)obj,
               (char)(s >> 24), (char)(s >> 16), (char)(s >> 8), (char)s);
    }
    g_props_changed++;
    return 0;
}
static OSStatus HostCopyFromStorage(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef* out) {
    (void)h; (void)k; if (out) *out = NULL; return 0;
}
static OSStatus HostWriteToStorage(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef d) {
    (void)h; (void)k; (void)d; return 0;
}
static OSStatus HostDeleteFromStorage(AudioServerPlugInHostRef h, CFStringRef k) {
    (void)h; (void)k; return 0;
}
static OSStatus HostRequestConfigChange(AudioServerPlugInHostRef h, AudioObjectID dev, UInt64 action, void* info) {
    (void)h;
    g_config_requests++;
    printf("  [host] RequestDeviceConfigurationChange dev %u action %llu: performing\n",
           (unsigned)dev, (unsigned long long)action);
    {
        const OSStatus st = (*g_drv)->PerformDeviceConfigurationChange(g_drv, dev, action, info);
        g_reconfigured = 1;
        return st;
    }
}
static AudioServerPlugInHostInterface g_host = {
    HostPropertiesChanged, HostCopyFromStorage, HostWriteToStorage, HostDeleteFromStorage,
    HostRequestConfigChange,
};

// ---- property helpers -------------------------------------------------------------
static OSStatus Get(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                    void* out, UInt32 cap, UInt32* got) {
    AudioObjectPropertyAddress a = { sel, scope, kAudioObjectPropertyElementMain };
    UInt32 size = 0, sz = 0;
    OSStatus st;
    if (!(*g_drv)->HasProperty(g_drv, obj, getpid(), &a)) return kAudioHardwareUnknownPropertyError;
    st = (*g_drv)->GetPropertyDataSize(g_drv, obj, getpid(), &a, 0, NULL, &size);
    if (st) return st;
    if (size > cap) size = cap;
    st = (*g_drv)->GetPropertyData(g_drv, obj, getpid(), &a, 0, NULL, size, &sz, out);
    if (got) *got = sz;
    return st;
}
static UInt32 U32(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
    UInt32 v = 0xFFFFFFFFu, got = 0;
    if (Get(obj, sel, scope, &v, sizeof(v), &got) || got != sizeof(v)) return 0xFFFFFFFFu;
    return v;
}
static void Str(AudioObjectID obj, AudioObjectPropertySelector sel, char* out, size_t cap) {
    CFStringRef s = NULL;
    UInt32 got = 0;
    out[0] = 0;
    if (Get(obj, sel, kAudioObjectPropertyScopeGlobal, &s, sizeof(s), &got) == 0 && s) {
        CFStringGetCString(s, out, (CFIndex)cap, kCFStringEncodingUTF8);
        CFRelease(s);
    }
}
static void PrintFormat(const char* what, const AudioStreamBasicDescription* f) {
    printf("      %-16s %.0f Hz, %u ch, %u bits, flags 0x%x, %u bytes/frame\n", what, f->mSampleRate,
           (unsigned)f->mChannelsPerFrame, (unsigned)f->mBitsPerChannel, (unsigned)f->mFormatFlags,
           (unsigned)f->mBytesPerFrame);
}

typedef struct { AudioObjectID id, in_stream, out_stream; UInt32 in_ch, out_ch, safety_in, safety_out;
                 Float64 rate; char uid[160]; char name[80]; } Dev;

static int Dump(Dev* devs, int cap) {
    AudioObjectID ids[16];
    UInt32 got = 0, i, n;
    char s[200];
    int nd = 0;
    Str(kAudioObjectPlugInObject, kAudioObjectPropertyManufacturer, s, sizeof(s));
    printf("plug-in: class '%c%c%c%c', manufacturer \"%s\"\n",
           (char)(U32(kAudioObjectPlugInObject, kAudioObjectPropertyClass, 0) >> 24),
           (char)(U32(kAudioObjectPlugInObject, kAudioObjectPropertyClass, 0) >> 16),
           (char)(U32(kAudioObjectPlugInObject, kAudioObjectPropertyClass, 0) >> 8),
           (char)(U32(kAudioObjectPlugInObject, kAudioObjectPropertyClass, 0)), s);
    if (Get(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal,
            ids, sizeof(ids), &got)) got = 0;
    n = got / (UInt32)sizeof(AudioObjectID);
    printf("devices: %u\n", (unsigned)n);
    for (i = 0; i < n && nd < cap; i++) {
        Dev* d = &devs[nd];
        AudioObjectID st[4];
        UInt32 sg = 0, k;
        Float64 rate = 0;
        AudioValueRange rr = { 0, 0 };
        UInt32 pref[2] = { 0, 0 };
        memset(d, 0, sizeof(*d));
        d->id = ids[i];
        Str(d->id, kAudioObjectPropertyName, d->name, sizeof(d->name));
        Str(d->id, kAudioDevicePropertyDeviceUID, d->uid, sizeof(d->uid));
        Str(d->id, kAudioDevicePropertyModelUID, s, sizeof(s));
        Get(d->id, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate, sizeof(rate), NULL);
        Get(d->id, kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal, &rr, sizeof(rr), NULL);
        Get(d->id, kAudioDevicePropertyPreferredChannelsForStereo, kAudioObjectPropertyScopeGlobal, pref, sizeof(pref), NULL);
        d->rate = rate;
        d->safety_in  = U32(d->id, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput);
        d->safety_out = U32(d->id, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
        printf("  device %u: \"%s\"\n    uid %s\n    model %s\n", (unsigned)d->id, d->name, d->uid, s);
        printf("    transport '%c%c%c%c' alive %u running %u default %u/%u hidden %u clock domain %u\n",
               (char)(U32(d->id, kAudioDevicePropertyTransportType, 0) >> 24),
               (char)(U32(d->id, kAudioDevicePropertyTransportType, 0) >> 16),
               (char)(U32(d->id, kAudioDevicePropertyTransportType, 0) >> 8),
               (char)(U32(d->id, kAudioDevicePropertyTransportType, 0)),
               (unsigned)U32(d->id, kAudioDevicePropertyDeviceIsAlive, 0),
               (unsigned)U32(d->id, kAudioDevicePropertyDeviceIsRunning, 0),
               (unsigned)U32(d->id, kAudioDevicePropertyDeviceCanBeDefaultDevice, 0),
               (unsigned)U32(d->id, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, 0),
               (unsigned)U32(d->id, kAudioDevicePropertyIsHidden, 0),
               (unsigned)U32(d->id, kAudioDevicePropertyClockDomain, 0));
        printf("    rate %.0f (available %.0f..%.0f)  ZTS period %u  stereo %u/%u\n", rate, rr.mMinimum,
               rr.mMaximum, (unsigned)U32(d->id, kAudioDevicePropertyZeroTimeStampPeriod, 0),
               (unsigned)pref[0], (unsigned)pref[1]);
        printf("    safety offset in %u / out %u frames, latency in %u / out %u frames\n",
               (unsigned)d->safety_in, (unsigned)d->safety_out,
               (unsigned)U32(d->id, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput),
               (unsigned)U32(d->id, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput));
        if (Get(d->id, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeGlobal, st, sizeof(st), &sg)) sg = 0;
        for (k = 0; k < sg / sizeof(AudioObjectID); k++) {
            AudioStreamBasicDescription f;
            AudioStreamRangedDescription rf;
            const UInt32 dir = U32(st[k], kAudioStreamPropertyDirection, 0);
            printf("    stream %u: %s, owner %u, active %u, starting channel %u, terminal 0x%x\n",
                   (unsigned)st[k], dir ? "input" : "output",
                   (unsigned)U32(st[k], kAudioObjectPropertyOwner, 0),
                   (unsigned)U32(st[k], kAudioStreamPropertyIsActive, 0),
                   (unsigned)U32(st[k], kAudioStreamPropertyStartingChannel, 0),
                   (unsigned)U32(st[k], kAudioStreamPropertyTerminalType, 0));
            if (!Get(st[k], kAudioStreamPropertyVirtualFormat, 0, &f, sizeof(f), NULL)) PrintFormat("virtual", &f);
            if (!Get(st[k], kAudioStreamPropertyPhysicalFormat, 0, &f, sizeof(f), NULL)) PrintFormat("physical", &f);
            if (!Get(st[k], kAudioStreamPropertyAvailableVirtualFormats, 0, &rf, sizeof(rf), NULL))
                PrintFormat("available", &rf.mFormat);
            if (dir) { d->in_stream = st[k]; d->in_ch = f.mChannelsPerFrame; }
            else     { d->out_stream = st[k]; d->out_ch = f.mChannelsPerFrame; }
        }
        // UID -> device, as Core Audio resolves a saved default device.
        {
            CFStringRef q = CFStringCreateWithCString(NULL, d->uid, kCFStringEncodingUTF8);
            AudioObjectPropertyAddress a = { kAudioPlugInPropertyTranslateUIDToDevice,
                                             kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            AudioObjectID back = 0;
            UInt32 bs = 0;
            (*g_drv)->GetPropertyData(g_drv, kAudioObjectPlugInObject, getpid(), &a, sizeof(q), &q,
                                      sizeof(back), &bs, &back);
            printf("    TranslateUIDToDevice(uid) -> %u %s\n", (unsigned)back, back == d->id ? "(ok)" : "(WRONG)");
            CFRelease(q);
        }
        nd++;
    }
    return nd;
}

// The current region of the device with this UID, read-only, by the
// directory (for the counters; the plug-in has its own mapping). Leaked on
// purpose: a test tool, and an old one is still valid memory.
static EmuHalRegion* OpenRegionFor(const char* uid) {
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
            if (t && strncmp(t->uid, uid, sizeof(t->uid)) == 0 && t->created == atomic_load(&dir->box[i].created)) return t;
            EmuShmClose(&m);
        }
    }
    return NULL;
}

// ---- the IO thread, as Core Audio runs it ------------------------------------------
static void Run(Dev* d, int buffer, int seconds, double tone, double amp) {
    AudioServerPlugInIOCycleInfo cyc;
    Float64 zs = 0, zs0 = 0; UInt64 zh = 0, zh0 = 0, seed = 0, seed0 = 0;
    double tpf = g_tps / d->rate;                         // host ticks per frame, refined below
    uint64_t c, cycles = (uint64_t)seconds * (uint64_t)d->rate / (uint64_t)buffer, k;
    unsigned zts_pairs = 0, zts_backwards = 0, zts_bad_step = 0, seed_changes = 0;
    int trace_left = 0;
    uint64_t last_late = 0;
    double zts_jitter_max_us = 0, wake_late_max_us = 0, phase = 0;
    float* ib = calloc((size_t)buffer * 4, sizeof(float));
    float* ob = calloc((size_t)buffer * 4, sizeof(float));
    EmuHalRegion* r = NULL;
    uint64_t in_miss0 = 0, out_late0 = 0, hub_miss0 = 0, hub_frames0 = 0;
    OSStatus st;

    if (!ib || !ob) { fprintf(stderr, "hal_host: out of memory\n"); free(ib); free(ob); return; }

    // The region, read-only, for the counters the plug-in and hubd keep.
    r = OpenRegionFor(d->uid);
    if (r) {
        in_miss0 = atomic_load(&r->client_in_missing); out_late0 = atomic_load(&r->client_out_late);
        hub_miss0 = atomic_load(&r->out_missing); hub_frames0 = atomic_load(&r->out_frames);
    }

    st = (*g_drv)->StartIO(g_drv, d->id, 1);
    printf("StartIO -> %d; running %u\n", (int)st, (unsigned)U32(d->id, kAudioDevicePropertyDeviceIsRunning, 0));
    if (st) return;
    (*g_drv)->GetZeroTimeStamp(g_drv, d->id, 1, &zs0, &zh0, &seed0);
    zs = zs0; zh = zh0; seed = seed0;
    (void)EmuThreadRealtime();
    printf("IO: buffer %d, input %d..%d frames behind now, output %d..%d ahead\n", buffer,
           buffer + (int)d->safety_in, (int)d->safety_in, buffer + (int)d->safety_out, 2 * buffer + (int)d->safety_out);

    c = (uint64_t)zs + (uint64_t)buffer;                  // the first cycle: one buffer in
    for (k = 0; k < cycles; k++, c += (uint64_t)buffer) {
        Float64 s; UInt64 h, sd;
        uint64_t wake, now;
        int j;
        // A configuration change: coreaudiod stops IO, applies it and starts
        // again with the device's new shape. Here: re-read the rate and the
        // safety offsets, restart the rate estimate, carry on.
        if (g_reconfigured) {
            Float64 nr = 0;
            g_reconfigured = 0;
            Get(d->id, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &nr, sizeof(nr), NULL);
            d->safety_in  = U32(d->id, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput);
            d->safety_out = U32(d->id, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
            printf("  [io] reconfigured: %.0f Hz -> %.0f Hz, safety in %u out %u\n", d->rate, nr,
                   (unsigned)d->safety_in, (unsigned)d->safety_out);
            d->rate = nr;
            tpf = g_tps / d->rate;
            (*g_drv)->GetZeroTimeStamp(g_drv, d->id, 1, &zs0, &zh0, &seed0);
            zs = zs0; zh = zh0; seed = seed0;
            c = ((uint64_t)zs / (uint64_t)buffer + 1) * (uint64_t)buffer;
            if (r) { in_miss0 = atomic_load(&r->client_in_missing); out_late0 = atomic_load(&r->client_out_late); }
            zts_pairs = 0; zts_jitter_max_us = 0;
        }
        // Wake when the device reaches sample c, by the latest zero timestamp.
        wake = zh + (uint64_t)(((double)c - zs) * tpf);
        mach_wait_until(wake);
        now = mach_absolute_time();
        if (now > wake && (double)(now - wake) / g_tps * 1e6 > wake_late_max_us)
            wake_late_max_us = (double)(now - wake) / g_tps * 1e6;
        (*g_drv)->GetZeroTimeStamp(g_drv, d->id, 1, &s, &h, &sd);
        if (sd != seed) {
            // A new timeline: Core Audio starts its rate estimate again.
            seed_changes++; seed = sd; zs = zs0 = s; zh = zh0 = h;
            zts_pairs = 0; zts_jitter_max_us = 0;
            // A new segment (hubd restarted)? Follow it for the counters.
            {
                EmuHalRegion* nr = OpenRegionFor(d->uid);
                if (nr && nr != r && (!r || nr->created != r->created)) {
                    r = nr;
                    in_miss0 = atomic_load(&r->client_in_missing); out_late0 = atomic_load(&r->client_out_late);
                    hub_miss0 = atomic_load(&r->out_missing); hub_frames0 = atomic_load(&r->out_frames);
                    printf("  [io] following a new segment of the device\n");
                }
            }
            // ...and its cycles from the new timeline's position, as Core
            // Audio resynchronises its IO cycle on a new seed.
            c = ((uint64_t)zs / (uint64_t)buffer + 1) * (uint64_t)buffer;
            wake_late_max_us = 0;
            trace_left = 12;
            continue;
        }
        else if (s != zs) {
            const double frames = s - zs;
            const double predicted = (double)zh + frames * tpf;
            const double jit = fabs((double)h - predicted) / g_tps * 1e6;
            zts_pairs++;
            if (h < zh) zts_backwards++;
            if (fmod(frames, 8192.0) != 0) zts_bad_step++;
            if (jit > zts_jitter_max_us) zts_jitter_max_us = jit;
            // The rate, as Core Audio derives it: from the whole run of pairs.
            if (s > zs0) tpf = ((double)h - (double)zh0) / (s - zs0);
            zs = s; zh = h;
        }

        memset(&cyc, 0, sizeof(cyc));
        cyc.mIOCycleCounter = k;
        cyc.mNominalIOBufferFrameSize = (UInt32)buffer;
        cyc.mCurrentTime.mSampleTime = (Float64)c;
        cyc.mCurrentTime.mHostTime   = now;
        cyc.mCurrentTime.mFlags      = kAudioTimeStampSampleHostTimeValid;
        cyc.mInputTime  = cyc.mCurrentTime;
        cyc.mOutputTime = cyc.mCurrentTime;
        cyc.mInputTime.mSampleTime  = (Float64)c - buffer - d->safety_in;
        cyc.mOutputTime.mSampleTime = (Float64)c + buffer + d->safety_out;
        cyc.mMainHostTicksPerFrame = cyc.mDeviceHostTicksPerFrame = tpf;

        if (d->in_stream) {
            (*g_drv)->BeginIOOperation(g_drv, d->id, 1, kAudioServerPlugInIOOperationReadInput, (UInt32)buffer, &cyc);
            (*g_drv)->DoIOOperation(g_drv, d->id, d->in_stream, 1, kAudioServerPlugInIOOperationReadInput,
                                    (UInt32)buffer, &cyc, ib, NULL);
            (*g_drv)->EndIOOperation(g_drv, d->id, 1, kAudioServerPlugInIOOperationReadInput, (UInt32)buffer, &cyc);
        }
        if (d->out_stream) {
            for (j = 0; j < buffer; j++) {
                const float v = (float)(sin(phase) * amp);
                ob[(size_t)j * d->out_ch] = v;
                if (d->out_ch > 1) ob[(size_t)j * d->out_ch + 1] = v;
                phase += 2.0 * M_PI * tone / d->rate;
                if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
            }
            if (getenv("HAL_HOST_TRACE") && r && atomic_load(&r->client_out_late) != last_late) {
                last_late = atomic_load(&r->client_out_late);
                trace_left = trace_left > 0 ? trace_left : 1;
            }
            if (getenv("HAL_HOST_TRACE") && r && trace_left > 0) {
                const uint64_t pos = (uint64_t)cyc.mOutputTime.mSampleTime;   // CA sample time
                printf("  [trace] t=%.3f k=%llu seeds=%u c=%llu zs=%.0f out_s=%llu fill_pos=%llu first=%llu gen=%llu settled=%u late_total=%llu\n",
                       (double)(mach_absolute_time() - zh0) / g_tps, (unsigned long long)k, seed_changes,
                       (unsigned long long)c, zs, (unsigned long long)pos,
                       (unsigned long long)atomic_load(&r->out_fill_pos),
                       (unsigned long long)atomic_load(&r->clk_first_frames),
                       (unsigned long long)atomic_load(&r->generation),
                       (unsigned)atomic_load(&r->in_settled),
                       (unsigned long long)atomic_load(&r->client_out_late));
                trace_left--;
            }
            (*g_drv)->BeginIOOperation(g_drv, d->id, 1, kAudioServerPlugInIOOperationWriteMix, (UInt32)buffer, &cyc);
            (*g_drv)->DoIOOperation(g_drv, d->id, d->out_stream, 1, kAudioServerPlugInIOOperationWriteMix,
                                    (UInt32)buffer, &cyc, ob, NULL);
            (*g_drv)->EndIOOperation(g_drv, d->id, 1, kAudioServerPlugInIOOperationWriteMix, (UInt32)buffer, &cyc);
        }

        if ((k + 1) % (uint64_t)(2 * d->rate / buffer) == 0 || k + 1 == cycles) {
            printf("t=%5.1fs zts: %u pairs, rate %.3f Hz, jitter max %.0f us, backwards %u, bad steps %u, seeds %u",
                   (double)(k + 1) * buffer / d->rate, zts_pairs, g_tps / tpf, zts_jitter_max_us,
                   zts_backwards, zts_bad_step, seed_changes);
            if (r)
                printf(" | in missing %llu | out late %llu, hubd unfilled %llu/%llu",
                       (unsigned long long)(atomic_load(&r->client_in_missing) - in_miss0),
                       (unsigned long long)(atomic_load(&r->client_out_late) - out_late0),
                       (unsigned long long)(atomic_load(&r->out_missing) - hub_miss0),
                       (unsigned long long)(atomic_load(&r->out_frames) - hub_frames0));
            printf(" | wake late max %.0f us\n", wake_late_max_us);
            fflush(stdout);
        }
    }
    st = (*g_drv)->StopIO(g_drv, d->id, 1);
    printf("StopIO -> %d; running %u\n", (int)st, (unsigned)U32(d->id, kAudioDevicePropertyDeviceIsRunning, 0));
}

int main(int argc, char** argv) {
    const char* bundle = "build/emusbk.driver";
    int buffer = 512, seconds = 20, list = 0, watch = 0, i, nd;
    double tone = 440, amp = 0.05;
    CFURLRef url;
    CFPlugInRef plug;
    CFArrayRef factories;
    IUnknownVTbl** iu;
    Dev devs[8];

    for (i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--bundle=", 9) == 0) { bundle = argv[i] + 9; continue; }
        if (sscanf(argv[i], "--buffer=%d", &buffer) == 1) continue;
        if (sscanf(argv[i], "--seconds=%d", &seconds) == 1) continue;
        if (sscanf(argv[i], "--tone=%lf", &tone) == 1) continue;
        if (sscanf(argv[i], "--amp=%lf", &amp) == 1) continue;
        if (strcmp(argv[i], "--list") == 0) { list = 1; continue; }
        if (sscanf(argv[i], "--watch=%d", &watch) == 1) continue;
        fprintf(stderr, "usage: hal_host [--bundle=PATH] [--buffer=N] [--seconds=N] [--tone=HZ] [--amp=A] [--list]\n");
        return 2;
    }
    // Run divides by the buffer and allocates from it: 0 was a division
    // by zero, a negative one a wrapped allocation.
    if (buffer < 16 || buffer > 8192) { fprintf(stderr, "hal_host: --buffer must be 16..8192\n"); return 2; }
    if (seconds < 1) { fprintf(stderr, "hal_host: --seconds must be at least 1\n"); return 2; }
    {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        g_tps = 1e9 * (double)tb.denom / (double)tb.numer;
    }
    url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8*)bundle, (CFIndex)strlen(bundle), true);
    plug = url ? CFPlugInCreate(NULL, url) : NULL;
    if (!plug) { fprintf(stderr, "hal_host: cannot load %s\n", bundle); return 1; }
    factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plug);
    if (!factories || CFArrayGetCount(factories) < 1) { fprintf(stderr, "hal_host: no AudioServerPlugIn factory\n"); return 1; }
    iu = (IUnknownVTbl**)CFPlugInInstanceCreate(NULL, (CFUUIDRef)CFArrayGetValueAtIndex(factories, 0),
                                                kAudioServerPlugInTypeUUID);
    if (!iu || (*iu)->QueryInterface(iu, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID),
                                     (LPVOID*)&g_drv) != S_OK || !g_drv) {
        fprintf(stderr, "hal_host: no driver interface\n"); return 1;
    }
    printf("hal_host: loaded %s\n", bundle);
    if ((*g_drv)->Initialize(g_drv, &g_host) != 0) { fprintf(stderr, "hal_host: Initialize failed\n"); return 1; }
    nd = Dump(devs, 8);
    if (watch > 0) {
        // Sit, as coreaudiod does between clients: the plug-in's
        // notifications print as they come; then look again.
        printf("watching for %d s...\n", watch);
        fflush(stdout);
        sleep((unsigned)watch);
        printf("after watching:\n");
        nd = Dump(devs, 8);
        return nd == 0 ? 1 : 0;
    }
    if (list || nd == 0) return nd == 0 ? 1 : 0;
    Run(&devs[0], buffer, seconds, tone, amp);
    printf("host: %u property notifications, %u configuration changes\n", g_props_changed, g_config_requests);
    return 0;
}
