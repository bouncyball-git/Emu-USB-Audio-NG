// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_coreaudio.c — the Mac Player's devices (emusbk_netplayd.h),
// the Windows Player's emusbk_netplayd_wasapi.c on Core Audio.
//
// OUTPUT: an AUHAL output unit on the device, fed Float32 stereo at the
// STREAM's rate - AUHAL converts to the device's rate itself, as Windows'
// shared mode does. The render callback pulls from the receiver
// (net/emusbk_netrecv.c) and hands its servo the device's backlog: how far
// ahead of now this buffer will play, from the callback's own timestamp -
// continuous, as WASAPI's loop reads it off IAudioClock.
//
// INPUT: an AUHAL input unit. AUHAL does not convert the sample rate on
// the way in, so the device's own rate is taken and an AudioConverter
// brings it to the stream's when the two differ; a mono device feeds both
// channels, a wider one its first two.
//
// EXCLUSIVE (Windows' exclusive mode, docs/vaux-plan.md step 1): each
// device is listed twice, the exclusive id being the shared one behind
// NP_EXCL_PREFIX, as Windows' are. Opened exclusive, the device is this
// process's alone (Core Audio's hog mode; others are silent meanwhile and
// the system default moves off it) and runs at the STREAM's rate, so
// nothing converts it; a rate it does not take is refused. When the last
// exclusive stream of this process on it closes, its rate goes back to
// what it was and the hog is released.
//
// THE MICROPHONE: macOS guards every input device (ours too) behind the
// microphone permission, asked of the user once per program identity -
// again after every ad-hoc-signed build. An input unit opened before the
// answer WAITS in Core Audio until it comes (2026-12-10: the Netplay 27
// minutes, its session answering no one; hubd, a daemon with no dialog to
// show, for good - its agent leaked). So NpCaCaptureOpen asks where the
// permission stands first, which does not wait, and refuses at once
// unless it is granted; the hub asks again in a few seconds. Windows
// needs none of this: a capture without access fails there at once.
//
// A device that goes (unplugged, its driver gone) is seen through its
// IsAlive property; the session asks NpCaFailed / NpCaCaptureFailed.
//
// THREE BUILDS of this one file, as the Windows backend has: the Netplay's;
// hubd's, for a Vaux whose far side is a device of this Mac
// (hub/emusbk_hub_vaux.cpp); and the panel's, NP_LIST_ONLY - NpCaList alone,
// so the Vaux dialog lists this Mac's devices with the very ids hubd opens.

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "emusbk_netplayd.h"

#define NP_MAX_FRAMES 8192          // the largest block either callback handles

// An exclusive id = this + the device's UID (Windows' prefix; a UID that
// begins with it is not expected).
#define NP_EXCL_PREFIX   "x|"

// The rates an exclusive entry is offered at, in the order LIST gives
// them (Windows' kRates).
static const UInt32 kRates[] = { 32000, 44100, 48000, 88200, 96000, 176400, 192000, 384000 };

// ---- properties ---------------------------------------------------------

static AudioObjectPropertyAddress Addr(AudioObjectPropertySelector s,
                                       AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a;
    a.mSelector = s;
    a.mScope    = sc;
    a.mElement  = kAudioObjectPropertyElementMain;
    return a;
}

static void CfToUtf8(CFStringRef s, char* out, int cap) {
    out[0] = 0;
    if (s && !CFStringGetCString(s, out, cap, kCFStringEncodingUTF8)) out[0] = 0;
}

static AudioObjectID DefaultDevice(int input) {
    AudioObjectPropertyAddress a = Addr(input ? kAudioHardwarePropertyDefaultInputDevice
                                              : kAudioHardwarePropertyDefaultOutputDevice,
                                        kAudioObjectPropertyScopeGlobal);
    AudioObjectID d = kAudioObjectUnknown;
    UInt32 sz = sizeof(d);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, &d) != noErr)
        return kAudioObjectUnknown;
    return d;
}

static void DeviceUid(AudioObjectID d, char* out, int cap) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal);
    CFStringRef s = NULL;
    UInt32 sz = sizeof(s);
    out[0] = 0;
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &s) == noErr && s) {
        CfToUtf8(s, out, cap);
        CFRelease(s);
    }
}

static void DeviceName(AudioObjectID d, char* out, int cap) {
    AudioObjectPropertyAddress a = Addr(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal);
    CFStringRef s = NULL;
    UInt32 sz = sizeof(s);
    out[0] = 0;
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &s) == noErr && s) {
        CfToUtf8(s, out, cap);
        CFRelease(s);
    }
}

#ifndef NP_LIST_ONLY
// The device with this UID ("" = the default for the direction).
static AudioObjectID DeviceFor(const char* uid, int input) {
    AudioObjectPropertyAddress a = Addr(kAudioHardwarePropertyTranslateUIDToDevice,
                                        kAudioObjectPropertyScopeGlobal);
    AudioObjectID d = kAudioObjectUnknown;
    CFStringRef s;
    UInt32 sz = sizeof(d);
    if (!uid || !uid[0]) return DefaultDevice(input);
    s = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
    if (!s) return kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(s), &s, &sz, &d) != noErr)
        d = kAudioObjectUnknown;
    CFRelease(s);
    return d;
}

#endif /* !NP_LIST_ONLY */

static unsigned Channels(AudioObjectID d, int input) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyStreamConfiguration,
                                        input ? kAudioObjectPropertyScopeInput
                                              : kAudioObjectPropertyScopeOutput);
    UInt32 sz = 0, i;
    unsigned n = 0;
    AudioBufferList* bl;
    if (AudioObjectGetPropertyDataSize(d, &a, 0, NULL, &sz) != noErr || sz == 0) return 0;
    bl = (AudioBufferList*)malloc(sz);
    if (!bl) return 0;
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, bl) == noErr)
        for (i = 0; i < bl->mNumberBuffers; i++) n += bl->mBuffers[i].mNumberChannels;
    free(bl);
    return n;
}

static Float64 NominalRate(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyNominalSampleRate,
                                        kAudioObjectPropertyScopeGlobal);
    Float64 r = 0;
    UInt32 sz = sizeof(r);
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &r) != noErr) return 0;
    return r;
}

// Does the device run at `rate` (one of its nominal rates or ranges)?
static int TakesRate(AudioObjectID d, UInt32 rate) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyAvailableNominalSampleRates,
                                        kAudioObjectPropertyScopeGlobal);
    UInt32 sz = 0, i, n;
    AudioValueRange* r;
    int ok = 0;
    if (AudioObjectGetPropertyDataSize(d, &a, 0, NULL, &sz) != noErr || sz < sizeof(AudioValueRange))
        return 0;
    r = (AudioValueRange*)malloc(sz);
    if (!r) return 0;
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, r) == noErr) {
        n = sz / (UInt32)sizeof(AudioValueRange);
        for (i = 0; i < n && !ok; i++)
            ok = r[i].mMinimum <= (Float64)rate + 0.5 && (Float64)rate - 0.5 <= r[i].mMaximum;
    }
    free(r);
    return ok;
}

// Can this process have the device alone (hog mode settable)?
static int CanHog(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyHogMode, kAudioObjectPropertyScopeGlobal);
    Boolean settable = false;
    return AudioObjectHasProperty(d, &a) &&
           AudioObjectIsPropertySettable(d, &a, &settable) == noErr && settable;
}

// The format the device itself carries in that direction (its first
// stream's physical format), as EMUNET_FMT_*; 0 = unknown.
static unsigned PhysicalFormat(AudioObjectID d, int input) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyStreams,
                                        input ? kAudioObjectPropertyScopeInput
                                              : kAudioObjectPropertyScopeOutput);
    AudioObjectPropertyAddress pf = Addr(kAudioStreamPropertyPhysicalFormat,
                                         kAudioObjectPropertyScopeGlobal);
    AudioStreamID st[8];
    AudioStreamBasicDescription f;
    UInt32 sz = sizeof(st);
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, st) != noErr || sz < sizeof(AudioStreamID))
        return 0;
    sz = sizeof(f);
    if (AudioObjectGetPropertyData(st[0], &pf, 0, NULL, &sz, &f) != noErr ||
        f.mFormatID != kAudioFormatLinearPCM)
        return 0;
    if (f.mFormatFlags & kAudioFormatFlagIsFloat) return f.mBitsPerChannel == 32 ? EMUNET_FMT_F32 : 0;
    if (f.mBitsPerChannel == 16) return EMUNET_FMT_S16;
    if (f.mBitsPerChannel == 24) {
        const UInt32 per = f.mChannelsPerFrame ? f.mBytesPerFrame / f.mChannelsPerFrame : 0;
        return per == 4 ? EMUNET_FMT_S24_32 : EMUNET_FMT_S24;
    }
    if (f.mBitsPerChannel == 32) return EMUNET_FMT_S32;
    return 0;
}

#ifndef NP_LIST_ONLY
static UInt32 BufferFrames(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyBufferFrameSize,
                                        kAudioObjectPropertyScopeGlobal);
    UInt32 n = 0, sz = sizeof(n);
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &n) != noErr) return 0;
    return n;
}

static int IsAlive(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyDeviceIsAlive,
                                        kAudioObjectPropertyScopeGlobal);
    UInt32 v = 0, sz = sizeof(v);
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &v) != noErr) return 0;
    return v != 0;
}

static AudioStreamBasicDescription FloatFormat(Float64 rate, unsigned ch) {
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate       = rate;
    f.mFormatID         = kAudioFormatLinearPCM;
    f.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    f.mFramesPerPacket  = 1;
    f.mChannelsPerFrame = ch;
    f.mBitsPerChannel   = 32;
    f.mBytesPerFrame    = 4 * ch;
    f.mBytesPerPacket   = 4 * ch;
    return f;
}

static AudioUnit NewHalUnit(void) {
    AudioComponentDescription cd;
    AudioComponent c;
    AudioUnit u = NULL;
    memset(&cd, 0, sizeof(cd));
    cd.componentType         = kAudioUnitType_Output;
    cd.componentSubType      = kAudioUnitSubType_HALOutput;
    cd.componentManufacturer = kAudioUnitManufacturer_Apple;
    c = AudioComponentFindNext(NULL, &cd);
    if (!c || AudioComponentInstanceNew(c, &u) != noErr) return NULL;
    return u;
}

static void DisposeUnit(AudioUnit u) {
    if (!u) return;
    AudioOutputUnitStop(u);
    AudioUnitUninitialize(u);
    AudioComponentInstanceDispose(u);
}

static double TicksToNs(uint64_t t) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)t * tb.numer / tb.denom;
}

// ---- the microphone permission ------------------------------------------------
//
// AVCaptureDevice's, through the Objective-C runtime (this file is C, and
// built into hubd as well as the Netplay). AVAuthorizationStatus:
// 0 not determined, 1 restricted, 2 denied, 3 authorized.
extern const void* AVMediaTypeAudio;     // NSString* const (AVFoundation)

static long MicStatus(void) {
    Class c = objc_getClass("AVCaptureDevice");
    if (!c) return 3;                    // no AVFoundation: nothing to ask
    return ((long (*)(id, SEL, const void*))objc_msgSend)(
        (id)c, sel_registerName("authorizationStatusForMediaType:"), AVMediaTypeAudio);
}

// GETTING ASKED. A program with a window asks for itself (the Netplay at
// launch, AVFoundation's request); a daemon cannot that way. A REAL input
// open makes macOS ask - and waits for the answer - so it is made on a
// thread of its own that nothing waits on, ONCE per run: the caller has
// been refused and asks again later, and opens when macOS says it may.
// Measured 2026-12-10: an ad-hoc-signed hubd is a new program every build -
// it read "denied" from the old one's entry and every Allow was forgotten
// (asked again at each open). Signed with a fixed identity (macos/Makefile,
// "emusbk local signing"; a Developer ID for release) the answer is kept -
// and AVFoundation inside the daemon STILL reads "denied" (it is wrong
// there; Core Audio's own check, the one an open waits on, is right). So
// the probe is timed: back within a second, nothing was asked - the answer
// is stored, and from then on inputs open (they cannot wait any more).
// Slow, a dialog was shown: probed once more at once; slow again, the
// answer is not kept (an ad-hoc build) and nothing more is asked this run.
// Denied on purpose, an open goes ahead and reads silence: the two answers
// cannot be told apart here.
static volatile int g_mic_probed;
static volatile int g_mic_settled;       // a probe came back without asking

static void* MicProbeThread(void* arg) {
    AudioObjectID dev = (AudioObjectID)(uintptr_t)arg;
    UInt32 on = 1, off = 0;
    int tries;
    for (tries = 0; tries < 2; tries++) {
        const uint64_t t0 = mach_absolute_time();
        AudioUnit u = NewHalUnit();
        if (!u) break;
        AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &on, sizeof(on));
        AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &off, sizeof(off));
        // This is where macOS asks the user, and waits for the answer.
        AudioUnitSetProperty(u, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof(dev));
        DisposeUnit(u);
        if (TicksToNs(mach_absolute_time() - t0) < 1e9) {
            __atomic_store_n(&g_mic_settled, 1, __ATOMIC_RELEASE);
            NpLog("microphone: settled, inputs open");
            break;
        }
        NpLog("microphone: the Mac asked (%s)", tries ? "the answer is not kept - not asked again this run"
                                                      : "asking once more, to see it was kept");
    }
    return NULL;
}

static void MicProbe(AudioObjectID dev) {
    pthread_t th;
    pthread_attr_t at;
    int expected = 0;
    if (dev == kAudioObjectUnknown) return;
    if (!__atomic_compare_exchange_n(&g_mic_probed, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;                          // once a run
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &at, MicProbeThread, (void*)(uintptr_t)dev);
    pthread_attr_destroy(&at);
}

// ---- exclusive: the hog, held per device ----------------------------------
//
// Setting kAudioDevicePropertyHogMode TOGGLES this process's hold, so the
// hold is counted here: an output and an input of one device (or two Vaux
// in hubd) share it, and the last to close gives it back - with the rate
// the device ran at before.

// The UID behind an id, and whether the id asks for exclusive mode.
static const char* ParseId(const char* id, int* exclusive) {
    const size_t n = strlen(NP_EXCL_PREFIX);
    *exclusive = 0;
    if (id && strncmp(id, NP_EXCL_PREFIX, n) == 0) {
        *exclusive = 1;
        return id + n;
    }
    return id;
}

typedef struct {
    AudioObjectID dev;
    int           refs;
    Float64       old_rate;      // put back when the last closes
} NpHog;

#define NP_MAX_HOGS 16
static NpHog g_hogs[NP_MAX_HOGS];
static pthread_mutex_t g_hog_lock = PTHREAD_MUTEX_INITIALIZER;

static pid_t HogOwner(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyHogMode, kAudioObjectPropertyScopeGlobal);
    pid_t p = -1;
    UInt32 sz = sizeof(p);
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &p) != noErr) return -1;
    return p;
}

// The toggle: taken when free, released when ours.
static void HogToggle(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyHogMode, kAudioObjectPropertyScopeGlobal);
    pid_t p = getpid();
    AudioObjectSetPropertyData(d, &a, 0, NULL, sizeof(p), &p);
}

static void SetRate(AudioObjectID d, Float64 r) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyNominalSampleRate,
                                        kAudioObjectPropertyScopeGlobal);
    AudioObjectSetPropertyData(d, &a, 0, NULL, sizeof(r), &r);
}

// The device alone, at `rate`. 0 = refused, `err` says why.
static int HogTake(AudioObjectID d, UInt32 rate, char* err, int errcap) {
    NpHog* h = NULL;
    Float64 old;
    int i, waited;
    pthread_mutex_lock(&g_hog_lock);
    for (i = 0; i < NP_MAX_HOGS; i++) if (g_hogs[i].refs && g_hogs[i].dev == d) h = &g_hogs[i];
    if (h) {
        // Already ours: the other stream set the rate, and this one must agree.
        if ((UInt32)(NominalRate(d) + 0.5) != rate) {
            snprintf(err, (size_t)errcap, "the device runs at %.0f Hz for another exclusive stream",
                     NominalRate(d));
            pthread_mutex_unlock(&g_hog_lock);
            return 0;
        }
        h->refs++;
        pthread_mutex_unlock(&g_hog_lock);
        return 1;
    }
    for (i = 0; i < NP_MAX_HOGS && !h; i++) if (!g_hogs[i].refs) h = &g_hogs[i];
    if (!h) {
        snprintf(err, (size_t)errcap, "too many exclusive devices");
        goto refused;
    }
    if (!TakesRate(d, rate)) {
        snprintf(err, (size_t)errcap, "the device does not take %u Hz in exclusive mode", (unsigned)rate);
        goto refused;
    }
    if (HogOwner(d) != -1 && HogOwner(d) != getpid()) {
        snprintf(err, (size_t)errcap, "another program has the device in exclusive mode");
        goto refused;
    }
    if (HogOwner(d) == -1) HogToggle(d);
    if (HogOwner(d) != getpid()) {
        snprintf(err, (size_t)errcap, "the device would not go exclusive");
        goto refused;
    }
    old = NominalRate(d);
    if ((UInt32)(old + 0.5) != rate) {
        // The change is the driver's to make: waited for, up to 2 s.
        SetRate(d, (Float64)rate);
        for (waited = 0; waited < 2000 && (UInt32)(NominalRate(d) + 0.5) != rate; waited += 20)
            usleep(20000);
        if ((UInt32)(NominalRate(d) + 0.5) != rate) {
            SetRate(d, old);
            HogToggle(d);
            snprintf(err, (size_t)errcap, "the device did not change to %u Hz", (unsigned)rate);
            goto refused;
        }
    }
    h->dev      = d;
    h->refs     = 1;
    h->old_rate = old;
    pthread_mutex_unlock(&g_hog_lock);
    return 1;
refused:
    pthread_mutex_unlock(&g_hog_lock);
    return 0;
}

static void HogRelease(AudioObjectID d) {
    int i;
    pthread_mutex_lock(&g_hog_lock);
    for (i = 0; i < NP_MAX_HOGS; i++) {
        NpHog* h = &g_hogs[i];
        if (!h->refs || h->dev != d) continue;
        if (--h->refs == 0) {
            // Its rate back while it is still ours, then the hold.
            if (h->old_rate > 0 && (UInt32)(NominalRate(d) + 0.5) != (UInt32)(h->old_rate + 0.5))
                SetRate(d, h->old_rate);
            if (HogOwner(d) == getpid()) HogToggle(d);
        }
        break;
    }
    pthread_mutex_unlock(&g_hog_lock);
}

#endif /* !NP_LIST_ONLY */

// ---- the list -------------------------------------------------------------

int NpCaList(EmuNetEndpoint* eps, int max) {
    AudioObjectPropertyAddress a = Addr(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    UInt32 sz = 0, n, i;
    AudioObjectID* devs;
    AudioObjectID defs[2];
    int count = 0, dir;
    defs[0] = DefaultDevice(0);
    defs[1] = DefaultDevice(1);
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &sz) != noErr || !sz)
        return 0;
    devs = (AudioObjectID*)malloc(sz);
    if (!devs) return 0;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, devs) != noErr) {
        free(devs);
        return 0;
    }
    n = sz / sizeof(AudioObjectID);
    // Outputs first, then inputs, as the Windows Player lists them.
    for (dir = 0; dir < 2; dir++) {
        for (i = 0; i < n && count < max; i++) {
            EmuNetEndpoint* e = &eps[count];
            const unsigned ch = Channels(devs[i], dir);
            if (!ch) continue;
            memset(e, 0, sizeof(*e));
            DeviceUid(devs[i], e->id, (int)sizeof(e->id));
            if (!e->id[0]) continue;
            DeviceName(devs[i], e->name, (int)sizeof(e->name));
            e->api       = EMUNET_API_COREAUDIO;
            e->direction = dir ? EMUNET_DIR_IN : EMUNET_DIR_OUT;
            e->mode      = EMUNET_MODE_SHARED;
            // Any rate: converted to the device's (AUHAL out, a converter in).
            e->flags     = EMUNET_EPF_ANY_RATE;
            if (devs[i] == defs[dir]) e->flags |= EMUNET_EPF_DEFAULT;
            e->formats   = EMUNET_FMT_S16 | EMUNET_FMT_S24 | EMUNET_FMT_S24_32 |
                           EMUNET_FMT_S32 | EMUNET_FMT_F32;
            e->rate      = (EmuNetU32)(NominalRate(devs[i]) + 0.5);
            e->channels  = ch;
            count++;
            // The same device, exclusive: at the rates it runs at as they
            // are, in the format it carries.
            if (count < max && CanHog(devs[i])) {
                EmuNetEndpoint* x = &eps[count];
                unsigned r;
                *x = *e;
                x->mode    = EMUNET_MODE_EXCLUSIVE;
                x->flags  &= ~(unsigned)(EMUNET_EPF_ANY_RATE | EMUNET_EPF_DEFAULT);
                x->n_rates = 0;
                for (r = 0; r < sizeof(kRates) / sizeof(kRates[0]); r++)
                    if (x->n_rates < EMUNET_MAX_RATES && TakesRate(devs[i], kRates[r]))
                        x->rates[x->n_rates++] = kRates[r];
                x->formats = PhysicalFormat(devs[i], dir);
                if (!x->formats) x->formats = EMUNET_FMT_F32;
                if (x->n_rates &&
                    snprintf(x->id, sizeof(x->id), "%s%s", NP_EXCL_PREFIX, e->id) < (int)sizeof(x->id))
                    count++;
            }
        }
    }
    free(devs);
    return count;
}

#ifndef NP_LIST_ONLY
// ---- output -----------------------------------------------------------------

struct NpOut {
    AudioUnit      au;
    AudioObjectID  dev;
    EmuNetRecv*    recv;
    double         rate;
    double*        scratch;         // NP_MAX_FRAMES stereo, int32-magnitude
    int            hog;             // exclusive: HogTake'n, released at close
    volatile int   failed;
};

static OSStatus OnAlive(AudioObjectID id, UInt32 n, const AudioObjectPropertyAddress* a, void* ref) {
    volatile int* failed = (volatile int*)ref;
    (void)n; (void)a;
    if (!IsAlive(id)) {
        __atomic_store_n(failed, 1, __ATOMIC_RELEASE);
        NpLog("device %u is gone", (unsigned)id);
    }
    return noErr;
}

static OSStatus Render(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts,
                       UInt32 bus, UInt32 frames, AudioBufferList* io) {
    NpOut* o = (NpOut*)ref;
    float* out = (float*)io->mBuffers[0].mData;
    double backlog = 0.0;
    UInt32 i;
    (void)fl; (void)bus;
    if (!out || frames > NP_MAX_FRAMES) {
        if (out) memset(out, 0, io->mBuffers[0].mDataByteSize);
        return noErr;
    }
    // What the device still holds ahead of this block: the time until its
    // first frame plays, at the stream's rate.
    if (ts && (ts->mFlags & kAudioTimeStampHostTimeValid)) {
        const uint64_t now = mach_absolute_time();
        if (ts->mHostTime > now) backlog = TicksToNs(ts->mHostTime - now) * o->rate / 1e9;
    }
    EmuNetRecvRead(o->recv, o->scratch, frames, backlog, EmuNetNowNs());
    for (i = 0; i < frames * 2u; i++) {
        double v = o->scratch[i] * (1.0 / 2147483648.0);
        if (v > 1.0) v = 1.0;
        if (v < -1.0) v = -1.0;
        out[i] = (float)v;
    }
    return noErr;
}

NpOut* NpCaOpen(const char* id, EmuNetU32 rate, unsigned bytes, EmuNetRecv* recv,
                NpOpened* opened, char* err, int errcap) {
    NpOut* o;
    AudioStreamBasicDescription f;
    AURenderCallbackStruct cb;
    AudioObjectPropertyAddress alive = Addr(kAudioDevicePropertyDeviceIsAlive,
                                            kAudioObjectPropertyScopeGlobal);
    UInt32 maxf = NP_MAX_FRAMES;
    OSStatus st;
    int excl;
    (void)bytes;
    id = ParseId(id, &excl);
    o = (NpOut*)calloc(1, sizeof(*o));
    if (!o) { snprintf(err, (size_t)errcap, "out of memory"); return NULL; }
    o->dev     = DeviceFor(id, 0);
    o->recv    = recv;
    o->rate    = (double)rate;
    o->scratch = (double*)calloc((size_t)NP_MAX_FRAMES * 2u, sizeof(double));
    if (o->dev == kAudioObjectUnknown || !Channels(o->dev, 0)) {
        snprintf(err, (size_t)errcap, "no such output");
        goto fail;
    }
    if (excl) {
        if (!HogTake(o->dev, rate, err, errcap)) goto fail;
        o->hog = 1;
    }
    if (!o->scratch || !(o->au = NewHalUnit())) {
        snprintf(err, (size_t)errcap, "Core Audio's output unit is not available");
        goto fail;
    }
    f = FloatFormat((Float64)rate, 2);
    cb.inputProc       = Render;
    cb.inputProcRefCon = o;
    if ((st = AudioUnitSetProperty(o->au, kAudioOutputUnitProperty_CurrentDevice,
                                   kAudioUnitScope_Global, 0, &o->dev, sizeof(o->dev))) != noErr ||
        (st = AudioUnitSetProperty(o->au, kAudioUnitProperty_StreamFormat,
                                   kAudioUnitScope_Input, 0, &f, sizeof(f))) != noErr ||
        (st = AudioUnitSetProperty(o->au, kAudioUnitProperty_MaximumFramesPerSlice,
                                   kAudioUnitScope_Global, 0, &maxf, sizeof(maxf))) != noErr ||
        (st = AudioUnitSetProperty(o->au, kAudioUnitProperty_SetRenderCallback,
                                   kAudioUnitScope_Input, 0, &cb, sizeof(cb))) != noErr ||
        (st = AudioUnitInitialize(o->au)) != noErr) {
        snprintf(err, (size_t)errcap, "the output would not open (%d)", (int)st);
        goto fail;
    }
    AudioObjectAddPropertyListener(o->dev, &alive, OnAlive, (void*)&o->failed);
    if ((st = AudioOutputUnitStart(o->au)) != noErr) {
        AudioObjectRemovePropertyListener(o->dev, &alive, OnAlive, (void*)&o->failed);
        snprintf(err, (size_t)errcap, "the output would not start (%d)", (int)st);
        goto fail;
    }
    if (opened) {
        const Float64 dr = NominalRate(o->dev);
        opened->device_rate   = (EmuNetU32)(dr + 0.5);
        opened->device_frames = dr > 0 ? (EmuNetU32)(BufferFrames(o->dev) * (double)rate / dr + 0.5) : 0;
        opened->mode          = excl ? EMUNET_MODE_EXCLUSIVE : EMUNET_MODE_SHARED;
        opened->format        = excl && PhysicalFormat(o->dev, 0) ? PhysicalFormat(o->dev, 0)
                                                                  : EMUNET_FMT_F32;
    }
    return o;
fail:
    DisposeUnit(o->au);
    if (o->hog) HogRelease(o->dev);
    free(o->scratch);
    free(o);
    return NULL;
}

int NpCaFailed(NpOut* o) {
    return o ? __atomic_load_n(&o->failed, __ATOMIC_ACQUIRE) : 1;
}

int NpCaClose(NpOut* o) {
    AudioObjectPropertyAddress alive = Addr(kAudioDevicePropertyDeviceIsAlive,
                                            kAudioObjectPropertyScopeGlobal);
    if (!o) return 1;
    // AudioOutputUnitStop returns once the IO thread is out of Render.
    DisposeUnit(o->au);
    AudioObjectRemovePropertyListener(o->dev, &alive, OnAlive, (void*)&o->failed);
    if (o->hog) HogRelease(o->dev);
    free(o->scratch);
    free(o);
    return 1;
}

// ---- input ------------------------------------------------------------------

struct NpIn {
    AudioUnit          au;
    AudioObjectID      dev;
    NpCapSink          sink;
    void*              user;
    unsigned           dev_ch;           // 1 or 2: what the unit delivers
    double             dev_rate, rate;
    float*             cap;              // NP_MAX_FRAMES x dev_ch, as rendered
    float*             st;               // NP_MAX_FRAMES stereo, at the device's rate
    AudioConverterRef  conv;             // NULL when the rates agree
    const float*       conv_src;         // the block the converter is fed
    UInt32             conv_src_frames;
    float*             conv_out;         // stereo, at the stream's rate
    UInt32             conv_cap;
    EmuNetI32*         out;              // stereo int32 for the sink
    int                hog;              // exclusive: HogTake'n, released at close
    volatile int       failed;
    volatile unsigned long glitches;
};

#define NP_CONV_DRY ((OSStatus)'dry!')   // the converter's feed is used up

static OSStatus ConvFeed(AudioConverterRef c, UInt32* packets, AudioBufferList* bl,
                         AudioStreamPacketDescription** desc, void* ref) {
    NpIn* in = (NpIn*)ref;
    (void)c; (void)desc;
    if (!in->conv_src || !in->conv_src_frames) {
        *packets = 0;
        return NP_CONV_DRY;
    }
    bl->mBuffers[0].mData           = (void*)in->conv_src;
    bl->mBuffers[0].mDataByteSize   = in->conv_src_frames * 8u;
    bl->mBuffers[0].mNumberChannels = 2;
    *packets = in->conv_src_frames;
    in->conv_src = NULL;
    in->conv_src_frames = 0;
    return noErr;
}

static void Deliver(NpIn* in, const float* stereo, UInt32 frames) {
    UInt32 i;
    // Full scale is 2^31, as the output's 1/2^31: a 24-bit sample from the
    // device lands on its own value, not one below it.
    for (i = 0; i < frames * 2u; i++) {
        const double v = (double)stereo[i] * 2147483648.0;
        in->out[i] = v >= 2147483647.0 ? 2147483647 : v <= -2147483648.0 ? (EmuNetI32)(-2147483647 - 1)
                                                                          : (EmuNetI32)v;
    }
    in->sink(in->user, in->out, frames);
}

static OSStatus Capture(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts,
                        UInt32 bus, UInt32 frames, AudioBufferList* unused) {
    NpIn* in = (NpIn*)ref;
    AudioBufferList bl;
    UInt32 i;
    OSStatus st;
    (void)unused;
    if (frames > NP_MAX_FRAMES) return noErr;
    bl.mNumberBuffers              = 1;
    bl.mBuffers[0].mNumberChannels = in->dev_ch;
    bl.mBuffers[0].mDataByteSize   = frames * 4u * in->dev_ch;
    bl.mBuffers[0].mData           = in->cap;
    if ((st = AudioUnitRender(in->au, fl, ts, bus, frames, &bl)) != noErr) return st;
    // Stereo, a mono device in both channels.
    if (in->dev_ch == 1) {
        for (i = 0; i < frames; i++) in->st[i * 2] = in->st[i * 2 + 1] = in->cap[i];
    } else {
        memcpy(in->st, in->cap, (size_t)frames * 8u);
    }
    if (!in->conv) {
        Deliver(in, in->st, frames);
        return noErr;
    }
    // The device's rate to the stream's: everything this block makes.
    in->conv_src        = in->st;
    in->conv_src_frames = frames;
    for (;;) {
        AudioBufferList ob;
        UInt32 got = in->conv_cap;
        ob.mNumberBuffers              = 1;
        ob.mBuffers[0].mNumberChannels = 2;
        ob.mBuffers[0].mDataByteSize   = got * 8u;
        ob.mBuffers[0].mData           = in->conv_out;
        st = AudioConverterFillComplexBuffer(in->conv, ConvFeed, in, &got, &ob, NULL);
        if (got) Deliver(in, in->conv_out, got);
        if (st != noErr || got < in->conv_cap) break;   // dry: the block is used up
    }
    return noErr;
}

static OSStatus OnOverload(AudioObjectID id, UInt32 n, const AudioObjectPropertyAddress* a, void* ref) {
    NpIn* in = (NpIn*)ref;
    (void)id; (void)n; (void)a;
    __atomic_add_fetch(&in->glitches, 1, __ATOMIC_RELAXED);
    return noErr;
}

static OSStatus OnInAlive(AudioObjectID id, UInt32 n, const AudioObjectPropertyAddress* a, void* ref) {
    NpIn* in = (NpIn*)ref;
    (void)n; (void)a;
    if (!IsAlive(id)) {
        __atomic_store_n(&in->failed, 1, __ATOMIC_RELEASE);
        NpLog("input device %u is gone", (unsigned)id);
    }
    return noErr;
}

static void InListeners(NpIn* in, int add) {
    AudioObjectPropertyAddress alive = Addr(kAudioDevicePropertyDeviceIsAlive,
                                            kAudioObjectPropertyScopeGlobal);
    AudioObjectPropertyAddress over  = Addr(kAudioDeviceProcessorOverload,
                                            kAudioObjectPropertyScopeGlobal);
    if (add) {
        AudioObjectAddPropertyListener(in->dev, &alive, OnInAlive, in);
        AudioObjectAddPropertyListener(in->dev, &over, OnOverload, in);
    } else {
        AudioObjectRemovePropertyListener(in->dev, &alive, OnInAlive, in);
        AudioObjectRemovePropertyListener(in->dev, &over, OnOverload, in);
    }
}

static void FreeIn(NpIn* in) {
    if (!in) return;
    DisposeUnit(in->au);
    if (in->hog) HogRelease(in->dev);
    if (in->conv) AudioConverterDispose(in->conv);
    free(in->cap); free(in->st); free(in->conv_out); free(in->out);
    free(in);
}

NpIn* NpCaCaptureOpen(const char* id, EmuNetU32 rate, unsigned bytes,
                      NpCapSink sink, void* user, NpOpened* opened,
                      char* err, int errcap) {
    NpIn* in;
    AudioStreamBasicDescription f;
    AURenderCallbackStruct cb;
    UInt32 on = 1, off = 0, maxf = NP_MAX_FRAMES;
    unsigned ch;
    OSStatus st;
    int excl;
    (void)bytes;
    id = ParseId(id, &excl);
    // Not without the microphone: the open would wait for the user's answer.
    {
        const long mic = MicStatus();
        if (mic != 3 && !__atomic_load_n(&g_mic_settled, __ATOMIC_ACQUIRE)) {
            if (mic != 1) MicProbe(DeviceFor(id, 1));      // 1 = restricted: nothing to ask
            snprintf(err, (size_t)errcap, "this program has no microphone access - allow it "
                                          "when the Mac asks, or in System Settings, Privacy & "
                                          "Security, Microphone");
            return NULL;
        }
    }
    in = (NpIn*)calloc(1, sizeof(*in));
    if (!in) { snprintf(err, (size_t)errcap, "out of memory"); return NULL; }
    in->dev  = DeviceFor(id, 1);
    in->sink = sink;
    in->user = user;
    in->rate = (double)rate;
    ch = in->dev != kAudioObjectUnknown ? Channels(in->dev, 1) : 0;
    if (!ch) { snprintf(err, (size_t)errcap, "no such input"); goto fail; }
    in->dev_ch   = ch >= 2 ? 2 : 1;
    // Exclusive: the device at the stream's rate, so no converter below.
    if (excl) {
        if (!HogTake(in->dev, rate, err, errcap)) goto fail;
        in->hog = 1;
    }
    in->dev_rate = NominalRate(in->dev);
    if (in->dev_rate <= 0) { snprintf(err, (size_t)errcap, "the input has no rate"); goto fail; }
    // A converter's output for one block: the ratio, and room to spare.
    in->conv_cap = (UInt32)((double)NP_MAX_FRAMES * in->rate / in->dev_rate) + 64u;
    in->cap      = (float*)calloc((size_t)NP_MAX_FRAMES * in->dev_ch, sizeof(float));
    in->st       = (float*)calloc((size_t)NP_MAX_FRAMES * 2u, sizeof(float));
    in->conv_out = (float*)calloc((size_t)in->conv_cap * 2u, sizeof(float));
    in->out      = (EmuNetI32*)calloc((size_t)(in->conv_cap > NP_MAX_FRAMES ? in->conv_cap : NP_MAX_FRAMES) * 2u,
                                      sizeof(EmuNetI32));
    if (!in->cap || !in->st || !in->conv_out || !in->out || !(in->au = NewHalUnit())) {
        snprintf(err, (size_t)errcap, "Core Audio's input unit is not available");
        goto fail;
    }
    if ((UInt32)(in->dev_rate + 0.5) != rate) {
        const AudioStreamBasicDescription src = FloatFormat(in->dev_rate, 2);
        const AudioStreamBasicDescription dst = FloatFormat((Float64)rate, 2);
        if ((st = AudioConverterNew(&src, &dst, &in->conv)) != noErr) {
            in->conv = NULL;
            snprintf(err, (size_t)errcap, "no converter %.0f -> %u Hz (%d)", in->dev_rate,
                     (unsigned)rate, (int)st);
            goto fail;
        }
    }
    f = FloatFormat(in->dev_rate, in->dev_ch);
    cb.inputProc       = Capture;
    cb.inputProcRefCon = in;
    if ((st = AudioUnitSetProperty(in->au, kAudioOutputUnitProperty_EnableIO,
                                   kAudioUnitScope_Input, 1, &on, sizeof(on))) != noErr ||
        (st = AudioUnitSetProperty(in->au, kAudioOutputUnitProperty_EnableIO,
                                   kAudioUnitScope_Output, 0, &off, sizeof(off))) != noErr ||
        (st = AudioUnitSetProperty(in->au, kAudioOutputUnitProperty_CurrentDevice,
                                   kAudioUnitScope_Global, 0, &in->dev, sizeof(in->dev))) != noErr ||
        (st = AudioUnitSetProperty(in->au, kAudioUnitProperty_StreamFormat,
                                   kAudioUnitScope_Output, 1, &f, sizeof(f))) != noErr ||
        (st = AudioUnitSetProperty(in->au, kAudioUnitProperty_MaximumFramesPerSlice,
                                   kAudioUnitScope_Global, 0, &maxf, sizeof(maxf))) != noErr ||
        (st = AudioUnitSetProperty(in->au, kAudioOutputUnitProperty_SetInputCallback,
                                   kAudioUnitScope_Global, 0, &cb, sizeof(cb))) != noErr ||
        (st = AudioUnitInitialize(in->au)) != noErr) {
        snprintf(err, (size_t)errcap, "the input would not open (%d)", (int)st);
        goto fail;
    }
    InListeners(in, 1);
    if ((st = AudioOutputUnitStart(in->au)) != noErr) {
        InListeners(in, 0);
        snprintf(err, (size_t)errcap, "the input would not start (%d)", (int)st);
        goto fail;
    }
    if (opened) {
        opened->device_rate   = (EmuNetU32)(in->dev_rate + 0.5);
        opened->device_frames = (EmuNetU32)(BufferFrames(in->dev) * in->rate / in->dev_rate + 0.5);
        opened->mode          = excl ? EMUNET_MODE_EXCLUSIVE : EMUNET_MODE_SHARED;
        opened->format        = excl && PhysicalFormat(in->dev, 1) ? PhysicalFormat(in->dev, 1)
                                                                   : EMUNET_FMT_F32;
    }
    return in;
fail:
    FreeIn(in);
    return NULL;
}

int NpCaCaptureFailed(NpIn* c) {
    return c ? __atomic_load_n(&c->failed, __ATOMIC_ACQUIRE) : 1;
}

unsigned long NpCaCaptureGlitches(NpIn* c) {
    return c ? __atomic_load_n(&c->glitches, __ATOMIC_RELAXED) : 0;
}

int NpCaCaptureClose(NpIn* c) {
    if (!c) return 1;
    AudioOutputUnitStop(c->au);         // returns once the IO thread is out of Capture
    InListeners(c, 0);
    FreeIn(c);
    return 1;
}
#endif /* !NP_LIST_ONLY */
