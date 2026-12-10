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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emusbk_netplayd.h"

#define NP_MAX_FRAMES 8192          // the largest block either callback handles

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
    (void)bytes;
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
        opened->mode          = EMUNET_MODE_SHARED;
        opened->format        = EMUNET_FMT_F32;
    }
    return o;
fail:
    DisposeUnit(o->au);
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
    for (i = 0; i < frames * 2u; i++) {
        double v = stereo[i];
        if (v > 1.0) v = 1.0;
        if (v < -1.0) v = -1.0;
        in->out[i] = (EmuNetI32)(v * 2147483647.0);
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
    (void)bytes;
    in = (NpIn*)calloc(1, sizeof(*in));
    if (!in) { snprintf(err, (size_t)errcap, "out of memory"); return NULL; }
    in->dev  = DeviceFor(id, 1);
    in->sink = sink;
    in->user = user;
    in->rate = (double)rate;
    ch = in->dev != kAudioObjectUnknown ? Channels(in->dev, 1) : 0;
    if (!ch) { snprintf(err, (size_t)errcap, "no such input"); goto fail; }
    in->dev_ch   = ch >= 2 ? 2 : 1;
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
        opened->mode          = EMUNET_MODE_SHARED;
        opened->format        = EMUNET_FMT_F32;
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
