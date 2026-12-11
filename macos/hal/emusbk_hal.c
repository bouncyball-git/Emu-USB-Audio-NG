// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hal.c - the Core Audio HAL plug-in: every E-mu box a Core Audio
// device, its audio through hubd's region.
//
// docs/macos-plan.md, order of work step 3 (the shape: "Revisiting the
// shape", owner 2026-11-29). The plug-in has NO USB code. emusbk-hubd owns
// the boxes; each box's region (macos/shared/emusbk_hal_region.h) carries
// its capture and playback as tagged frame-indexed rings on the box's own
// timeline, and its clock as (timeline position, frTimeStamp) anchors. The
// plug-in is that region seen as an AudioServerPlugIn device:
//
//   ReadInput   reads the capture ring at the cycle's input sample time
//   WriteMix    writes the playback ring at the cycle's output sample time
//   ZTS         a period boundary on the timeline and its host time, from
//               the latest anchor, updated only when the period ADVANCES and
//               only ever forward (the reference driver's measured rules,
//               its FINDINGS "Timing")
//
// Core Audio's sample time S is the region's position S + offset, `offset`
// fixed at the first StartIO (and moved, with a new seed, only when hubd
// starts a new timeline or hands over a new segment).
//
// FINDING THE BOXES: hal_source.c. hubd's Mach service com.emusbk.hubd
// (step 3b) - the list, each region handed over as a descriptor and mapped
// here, a push when a box comes or goes - else hubd's directory segment by
// name (step 3a: a test host running as the user). The sandboxed driver
// helper runs as _coreaudiod and cannot open hubd's 0600 segments by name,
// so in Core Audio it is the service. Polled every 250 ms besides, for
// liveness. Nothing below Poll depends on how a mapping arrived.
//
// THREADS. Core Audio calls the property functions from many threads and
// the IO functions (GetZeroTimeStamp, *IOOperation) from each device's IO
// thread. The device table is guarded by g_lock, which the IO thread never
// takes: what the IO path reads (the region pointer, base, the published
// channel counts) is fixed while the device runs. No allocation, no lock,
// no logging on the IO thread.
//
// Mappings are NEVER unmapped (the reference's correction 6): an IO thread
// may hold the pointer at any moment. A box that comes back after an unplug
// has a new segment; the old mapping is left where it is.
//
// VOLUME AND MUTE. Every device has a volume and a mute control each way it
// has channels - what Control Center's Sound slider, the volume keys and
// Sound settings' input level need (without a control macOS greys them).
// The boxes' own feature unit (volume/mute on the 0404 and the Tracker Pre)
// does nothing (docs/emu-control-surface.md, "tested, vestigial"), so the
// gain is applied here, on the IO thread, to what a client writes and
// reads: amplitude = scalar squared (0 silent, 1 untouched - a client that
// wants the box's own level loses nothing at full volume), reported as
// -64..0 dB, ramped across one buffer when it moves. Kept per device UID in
// the host's storage, so a level outlives coreaudiod restarts.

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#include "../../engine/emusbk_os.h"
#include "../shared/emusbk_hal_region.h"
#include "../shared/emusbk_latency.h"
#include "hal_source.h"

#include "../../engine/emusbk_version.h"
#define EMUSBK_HAL_VERSION   EMUSBK_MAC_HAL_VERSION_STR
#define MANUFACTURER         "E-MU Systems (emusbk)"
#define MAX_DEVICES          EMU_HAL_MAX_DEVICES
// Object IDs: the plug-in is kAudioObjectPlugInObject (1); device slot i is
// 2 + 7i, then its input stream, its output stream, its output volume and
// mute, its input volume and mute. A slot belongs to one box (by hash) for
// the life of the process, so its IDs never change.
#define OBJ_STRIDE           7u
#define OBJ_DEVICE(i)        ((AudioObjectID)(2u + OBJ_STRIDE * (i)))
#define OBJ_IN_STREAM(i)     ((AudioObjectID)(OBJ_DEVICE(i) + ROLE_IN_STREAM))
#define OBJ_OUT_STREAM(i)    ((AudioObjectID)(OBJ_DEVICE(i) + ROLE_OUT_STREAM))
#define OBJ_ROLE(i, role)    ((AudioObjectID)(OBJ_DEVICE(i) + (role)))
enum { ROLE_DEVICE = 0, ROLE_IN_STREAM, ROLE_OUT_STREAM, ROLE_OUT_VOLUME, ROLE_OUT_MUTE, ROLE_IN_VOLUME, ROLE_IN_MUTE };
#define ROLE_IS_STREAM(r)    ((r) == ROLE_IN_STREAM || (r) == ROLE_OUT_STREAM)
#define ROLE_IS_CONTROL(r)   ((r) >= ROLE_OUT_VOLUME)
#define ROLE_IS_VOLUME(r)    ((r) == ROLE_OUT_VOLUME || (r) == ROLE_IN_VOLUME)
#define ROLE_IS_INPUT(r)     ((r) == ROLE_IN_STREAM || (r) == ROLE_IN_VOLUME || (r) == ROLE_IN_MUTE)
// The volume's dB range as Core Audio sees it (amplitude = scalar squared).
#define VOL_MIN_DB           (-64.0f)
#define VOL_MAX_DB           0.0f
// The zero-timestamp period. The HAL caps a client's IO buffer at 3/8 of it
// (the reference measured: max buffer = min(4096, period * 3/8)), so 8192
// allows 3072, and it is far inside the region's 65536-frame rings.
#define ZTS_PERIOD           8192u
// Latencies, in frames. Core Audio's model: a frame written at output
// sample time S is heard at S + output latency, an input frame stamped S was
// at the converter at S - input latency; so a loopback cable from outputs
// 1/2 to inputs 1/2 measures their SUM, in sample times, end to end.
//
// THE 0404, MEASURED (2026-11-29, ca_test --loopback through Core Audio, 6-7
// engine starts per rate, UrbsInFlight 8, 0.5 ms poll): the round trip per
// rate below, constant to the frame within a run and spread 68-198 us from
// one start to the next (how the box's buffers settle as a stream starts -
// the same spread whichever way hubd places its playback, two were tried).
// Later the same day: the box moves between latency STATES, mostly at a
// rate change, -0.15 .. +0.55 ms around these figures (docs/macos-plan.md,
// 2b; Windows found the same, "inside the box"). The figures are means
// inside every state measured: accurate to about +-0.3 ms.
// The output latency is the converter's 15 frames (the reference's figure on
// the same CA0189 family); the input latency is the rest.
//
// Other models: the reference's Tracker Pre figures (ADC 53 frames + one
// capture request, DAC 15) until each is measured the same way.
//
// THE 1 MS POLL SETTING IS NOT IN THESE (measured 2026-11-30, the panel's
// "Calibrate latency" on the same 0404): its round trip is 2.2-2.4 ms
// longer at every rate (44.1k 223, 48k 243, 88.2k 379, 96k 395 frames), and
// the 0.5 ms rows within -24..+22 frames of the table - its latency states.
// A unit's calibration (EmuHalRegion.cal_round_trip) covers both settings;
// without one, the 1 ms setting under-reports.
// The table and the converters' figures: shared/emusbk_latency.h (hubd
// builds an aggregate's figure on the same ones).
#define ADC_LATENCY_FRAMES   EMU_ADC_LATENCY_FRAMES
#define DAC_LATENCY_FRAMES   EMU_DAC_LATENCY_FRAMES
// Without a new anchor for this long the clock runs on the host clock at
// the nominal rate, so Core Audio's IO thread never stalls on a timeline
// that stopped (capture yielded to the hub, a USB hiccup).
#define ANCHOR_STALE_MS      50u
// The rates the boxes run at (engine/emusbk_contract.h EmuRateId). Above
// 96 kHz a box runs two channels whatever its mode.
static const Float64 kRates[] = { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 };

static os_log_t Log(void) {
    static os_log_t l;
    if (!l) l = os_log_create("com.emusbk.hal", "plugin");
    return l;
}
#define LOG(...) os_log(Log(), __VA_ARGS__)

typedef struct Device {
    // ---- the table (g_lock)
    int           used;               // the slot belongs to `hash`
    int           present;            // in the device list
    int           alive;              // its region is live (hubd beating, a stream up)
    uint32_t      hash;
    uint64_t      created;            // the mapped region's `created`
    EmuHalRegion* r;                  // never unmapped
    CFStringRef   uid, name, model;
    char          label[64];          // the panel's name for it (hubd's list); "" = the region's
    int           virt;               // a virtual endpoint (EMU_HAL_KIND_VIRTUAL): one rate, no box latency
    Float64       rate;               // published
    UInt32        in_ch, out_ch;      // published; 0 = no stream that way
    UInt32        safety_in, safety_out, lat_in, lat_out;
    UInt32        cal;                // the unit's own round trip (hubd's cal_round_trip), 0 = none
    UInt32        agg_rt, agg_out;    // an aggregate's figure as last published (hubd's)
    UInt32        io_clients;
    int           pending_change;     // a configuration change is requested
    _Atomic int   remapped;           // `r` swapped under a running stream: the IO thread re-seeds

    // ---- the IO thread's (fixed while running, except as noted)
    // Region position = Core Audio sample time + offset. SIGNED: after a new
    // segment (hubd restarted) the region's positions start near one ring
    // while Core Audio's sample time is already far past - unsigned, the
    // base wrapped and the clock froze (measured).
    int64_t       offset;
    uint64_t      generation;         // the region timeline `base` is on
    uint64_t      period_count;       // ZTS: the latest period published
    uint64_t      anchor_host;        // ZTS: its host time
    uint64_t      seed;
    _Atomic uint64_t cycles;

    // ---- volume and mute: the table's under g_lock, the gains the IO
    // thread's targets (float bits), each `now` its own
    Float32       vol[2];             // scalar 0..1: [0] output, [1] input
    UInt32        mute[2];
    int           stored;             // the levels read from the host's storage
    _Atomic uint32_t gain_bits[2];    // amplitude: vol squared, 0 when muted
    float         gain_now[2];        // the IO thread's: where the last buffer ended
} Device;

static pthread_mutex_t          g_lock = PTHREAD_MUTEX_INITIALIZER;
static Device                   g_dev[MAX_DEVICES];
static AudioServerPlugInHostRef g_host;
static UInt32                   g_refs;
static dispatch_queue_t         g_queue;
static dispatch_source_t        g_timer;
static double                   g_ticks_per_sec;

static double TicksPerSec(void) {
    if (g_ticks_per_sec == 0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        g_ticks_per_sec = 1e9 * (double)tb.denom / (double)tb.numer;
    }
    return g_ticks_per_sec;
}

static Device* DeviceFor(AudioObjectID id, int* role) {
    // role: ROLE_DEVICE, a stream, a control
    unsigned i;
    if (id < 2) return NULL;
    i = (id - 2u) / OBJ_STRIDE;
    if (i >= MAX_DEVICES || !g_dev[i].used) return NULL;
    if (role) *role = (int)((id - 2u) % OBJ_STRIDE);
    return &g_dev[i];
}

// =====================================================================
// Volume and mute
// =====================================================================

static float GainOf(Float32 vol, UInt32 mute) {
    const float v = vol < 0 ? 0.0f : vol > 1 ? 1.0f : vol;
    return mute ? 0.0f : v * v;
}

static void PublishGain(Device* d, int in) {
    union { float f; uint32_t u; } g;
    g.f = GainOf(d->vol[in], d->mute[in]);
    atomic_store_explicit(&d->gain_bits[in], g.u, memory_order_relaxed);
}

static Float32 ScalarToDb(Float32 s) {
    if (s <= 0) return VOL_MIN_DB;
    if (s > 1) s = 1;
    {
        const Float32 db = 40.0f * log10f(s);          // 20 log10(s^2)
        return db < VOL_MIN_DB ? VOL_MIN_DB : db;
    }
}

static Float32 DbToScalar(Float32 db) {
    if (db >= VOL_MAX_DB) return 1.0f;
    if (db <= VOL_MIN_DB) return 0.0f;                  // the bottom of the range is silence
    return powf(10.0f, db / 40.0f);
}

// The IO thread: `frames` x `ch` floats times the gain, ramped from where
// the last buffer ended when it moved (no zipper, no click).
static void ApplyGain(Device* d, int in, float* buf, UInt32 frames, UInt32 ch) {
    union { float f; uint32_t u; } g;
    float now = d->gain_now[in];
    UInt32 i, c;
    g.u = atomic_load_explicit(&d->gain_bits[in], memory_order_relaxed);
    if (g.f == 1.0f && now == 1.0f) return;             // full volume: untouched
    if (g.f == now) {
        for (i = 0; i < frames * ch; i++) buf[i] *= now;
    } else {
        const float step = (g.f - now) / (float)(frames ? frames : 1);
        for (i = 0; i < frames; i++) {
            now += step;
            for (c = 0; c < ch; c++) buf[i * ch + c] *= now;
        }
        d->gain_now[in] = g.f;
    }
}

// The host's storage: one dictionary per device UID.
static CFStringRef StorageKey(const Device* d) {
    return d->uid ? CFStringCreateWithFormat(NULL, NULL, CFSTR("levels %@"), d->uid) : NULL;
}

static Float32 DictFloat(CFDictionaryRef dict, CFStringRef k, Float32 dflt) {
    CFNumberRef n = (CFNumberRef)CFDictionaryGetValue(dict, k);
    Float32 v = dflt;
    if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberFloat32Type, &v);
    return v;
}

// g_queue, without g_lock (a host call): this device's levels, as stored.
static void LoadLevels(unsigned slot) {
    CFStringRef key;
    CFPropertyListRef v = NULL;
    Device* d = &g_dev[slot];
    pthread_mutex_lock(&g_lock);
    key = StorageKey(d);
    pthread_mutex_unlock(&g_lock);
    if (!key || !g_host) { if (key) CFRelease(key); return; }
    g_host->CopyFromStorage(g_host, key, &v);
    CFRelease(key);
    pthread_mutex_lock(&g_lock);
    if (v && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
        d->vol[0]  = DictFloat((CFDictionaryRef)v, CFSTR("out"), 1.0f);
        d->vol[1]  = DictFloat((CFDictionaryRef)v, CFSTR("in"), 1.0f);
        d->mute[0] = DictFloat((CFDictionaryRef)v, CFSTR("out mute"), 0) != 0;
        d->mute[1] = DictFloat((CFDictionaryRef)v, CFSTR("in mute"), 0) != 0;
        PublishGain(d, 0);
        PublishGain(d, 1);
        LOG("box hw_%08x: levels out %.2f%s, in %.2f%s", d->hash, d->vol[0], d->mute[0] ? " (muted)" : "",
            d->vol[1], d->mute[1] ? " (muted)" : "");
    }
    pthread_mutex_unlock(&g_lock);
    if (v) CFRelease(v);
}

// g_queue: this device's levels into the host's storage.
static void SaveLevels(void* ctx) {
    const unsigned slot = (unsigned)(uintptr_t)ctx;
    Device* d = &g_dev[slot];
    CFStringRef key;
    CFMutableDictionaryRef dict;
    Float32 v[4];
    CFStringRef names[4] = { CFSTR("out"), CFSTR("in"), CFSTR("out mute"), CFSTR("in mute") };
    int k;
    pthread_mutex_lock(&g_lock);
    key = StorageKey(d);
    v[0] = d->vol[0]; v[1] = d->vol[1]; v[2] = (Float32)d->mute[0]; v[3] = (Float32)d->mute[1];
    pthread_mutex_unlock(&g_lock);
    if (!key || !g_host) { if (key) CFRelease(key); return; }
    dict = CFDictionaryCreateMutable(NULL, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (k = 0; k < 4 && dict; k++) {
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberFloat32Type, &v[k]);
        if (n) { CFDictionarySetValue(dict, names[k], n); CFRelease(n); }
    }
    if (dict) { g_host->WriteToStorage(g_host, key, dict); CFRelease(dict); }
    CFRelease(key);
}

// Does this control exist: the device has channels that way.
static int ControlExists(const Device* d, int role) {
    return ROLE_IS_CONTROL(role) && (ROLE_IS_INPUT(role) ? d->in_ch : d->out_ch) != 0;
}

// =====================================================================
// Where the regions come from: hal_source.c (hubd's Mach service, else its
// directory segment)
// =====================================================================

static int Fresh(uint64_t beat) {
    const uint64_t now = mach_absolute_time();
    return beat && now >= beat && (double)(now - beat) / TicksPerSec() * 1000.0 < EMU_HAL_HEARTBEAT_STALE_MS;
}

// =====================================================================
// The device table, kept in step with the directory (g_queue)
// =====================================================================

static CFStringRef CFStr(const char* s) {
    return CFStringCreateWithCString(kCFAllocatorDefault, s ? s : "", kCFStringEncodingUTF8);
}

// Frames per playback request (hubd fills one at a time): what the output
// safety offset adds beyond the lead, with 1 ms for wake jitter - lead + 2 ms
// at 1 ms requests, the step-2 measurement.
static UInt32 OutRequestFrames(const EmuHalRegion* r, Float64 rate) {
    const UInt32 f = atomic_load(&r->out_request_frames);
    return f ? f : (UInt32)(rate / 1000.0);
}

// A region's channel count as the plug-in carries it: the rings have
// EMU_HAL_MAX_CH lanes and the ring calls clamp to them, so a larger count
// would publish a layout the audio does not have. Describe and ShapeChanged
// both read through this, or a count above the cap would read as a change
// on every poll.
static UInt32 RegionCh(const _Atomic uint32_t* n) {
    const UInt32 c = atomic_load(n);
    return c > EMU_HAL_MAX_CH ? EMU_HAL_MAX_CH : c;
}

// What a device publishes, from its region. Under g_lock.
static void Describe(Device* d) {
    const EmuHalRegion* r = d->r;
    const UInt32 rate = atomic_load(&r->rate_hz);
    if (d->uid)   CFRelease(d->uid);
    if (d->name)  CFRelease(d->name);
    if (d->model) CFRelease(d->model);
    d->uid   = CFStr(r->uid);
    // Named as the panel names it ("0404 (2)", or what it was renamed to):
    // the region's "0404 USB" stays the model's, for the model UID and the
    // 0404's latency table below.
    d->name  = CFStr(d->label[0] ? d->label : r->name);
    // An emusbk aggregate is a virtual to the plug-in: hubd ticks its
    // timeline, one rate set through hubd, no box latency of its own.
    d->virt  = r->kind == EMU_HAL_KIND_VIRTUAL || r->kind == EMU_HAL_KIND_AGGREGATE;
    if (r->kind == EMU_HAL_KIND_AGGREGATE) {
        d->model = CFStr("com.emusbk.model.aggregate");
    } else if (d->virt) {
        d->model = CFStr("com.emusbk.model.virtual");
    } else {
        // The model UID groups every unit of a family; no spaces in it.
        char m[96];
        size_t k;
        snprintf(m, sizeof(m), "com.emusbk.model.%s", r->name);
        for (k = 0; m[k]; k++) if (m[k] == ' ') m[k] = '-';
        d->model = CFStr(m);
    }
    d->rate  = rate ? (Float64)rate : 48000.0;
    d->in_ch  = RegionCh(&r->in_channels);
    d->out_ch = RegionCh(&r->out_channels);
    // The safety offsets measured in step 2 (docs/macos-plan.md): input 2 ms
    // behind the newest anchor, output 2 ms beyond hubd's fill lead.
    // Capture arrives a whole request at a time, so the input safety offset is
    // one request + 1 ms (2 ms at 1 ms requests, the step-2 measurement; at 4
    // ms requests a 2 ms offset read frames not yet delivered - measured).
    d->safety_in  = OutRequestFrames(r, d->rate) + (UInt32)(d->rate / 1000.0);
    d->safety_out = atomic_load(&r->out_lead_frames) + OutRequestFrames(r, d->rate) + (UInt32)(d->rate / 1000.0);
    d->lat_out = DAC_LATENCY_FRAMES;
    d->lat_in  = (UInt32)(d->rate / 1000.0) + ADC_LATENCY_FRAMES;   // a capture request, the ADC
    if (d->virt) {
        // No converter, no USB: what a virtual adds is its safety offsets and
        // the hub's cushions on the far side, which no device latency covers.
        d->lat_out = d->lat_in = 0;
    } else if (strcmp(r->name, "0404 USB") == 0 && Emu0404RoundTrip((uint32_t)d->rate)) {   // measured: the round trip
        d->lat_in = Emu0404RoundTrip((uint32_t)d->rate) - d->lat_out;
    }
    // AN AGGREGATE: hubd's figure (the hub's buffering on top of its boxes',
    // adev.c) - the whole round trip and its output part.
    if (r->kind == EMU_HAL_KIND_AGGREGATE) {
        const UInt32 rt = atomic_load(&r->cal_round_trip), out = atomic_load(&r->agg_out_frames);
        if (rt && out <= rt && rt < (UInt32)(d->rate / 10.0)) { d->lat_out = out; d->lat_in = rt - out; }
    }
    // THE UNIT'S OWN CALIBRATION ("Calibrate latency": macos/app/latcal.h)
    // replaces the model's figure: its measured round trip at this rate and
    // poll setting, the converter's output latency kept and the rest input.
    // Only a plausible one (under 50 ms), as the Windows readers take it.
    d->cal = d->virt ? 0 : atomic_load(&r->cal_round_trip);
    d->agg_rt  = r->kind == EMU_HAL_KIND_AGGREGATE ? atomic_load(&r->cal_round_trip) : 0;
    d->agg_out = r->kind == EMU_HAL_KIND_AGGREGATE ? atomic_load(&r->agg_out_frames) : 0;
    if (d->cal > d->lat_out && d->cal < (UInt32)(d->rate / 20.0)) d->lat_in = d->cal - d->lat_out;
}

// The published shape differs from the region's: a rate or a channel count
// moved (hubd restarted the box). Under g_lock.
static int ShapeChanged(const Device* d) {
    const UInt32 rate = atomic_load(&d->r->rate_hz);
    const Float64 r = rate ? (Float64)rate : d->rate;
    return (rate && (Float64)rate != d->rate) ||
           OutRequestFrames(d->r, r) + (UInt32)(r / 1000.0) != d->safety_in ||
           RegionCh(&d->r->in_channels) != d->in_ch ||
           RegionCh(&d->r->out_channels) != d->out_ch ||
           atomic_load(&d->r->out_lead_frames) + OutRequestFrames(d->r, r) + (UInt32)(r / 1000.0)
               != d->safety_out ||                              // the URB count or the request length moved
           (!d->virt && atomic_load(&d->r->cal_round_trip) != d->cal) ||   // a calibration saved or reset
           (d->r->kind == EMU_HAL_KIND_AGGREGATE &&                       // an aggregate's figure moved
            (atomic_load(&d->r->cal_round_trip) != d->agg_rt || atomic_load(&d->r->agg_out_frames) != d->agg_out));
}

static void NotifyDeviceList(void) {
    const AudioObjectPropertyAddress a[2] = {
        { kAudioPlugInPropertyDeviceList,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
        { kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
    };
    if (g_host) g_host->PropertiesChanged(g_host, kAudioObjectPlugInObject, 2, a);
}

static void NotifyAlive(AudioObjectID dev) {
    const AudioObjectPropertyAddress a = {
        kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (g_host) g_host->PropertiesChanged(g_host, dev, 1, &a);
}

static void Poll(void* ctx) {
    HalSourceBox list[MAX_DEVICES];
    struct { uint32_t hash; uint64_t created; EmuHalRegion* r; } want[MAX_DEVICES];
    unsigned i, k, n_want = 0;
    int n, list_changed = 0;
    AudioObjectID alive_changed[MAX_DEVICES], config_change[MAX_DEVICES], gone_dead[MAX_DEVICES], renamed[MAX_DEVICES];
    unsigned n_alive = 0, n_config = 0, n_gone = 0, n_renamed = 0;
    unsigned char arrived[MAX_DEVICES] = { 0 };
    (void)ctx;
    n = HalSourceList(list, (int)MAX_DEVICES);

    // Which boxes need a (new) mapping - first sight, or a new segment after
    // a replug - decided under the lock, MAPPED WITHOUT IT: the XPC source
    // waits for hubd's reply, and every property call takes g_lock.
    pthread_mutex_lock(&g_lock);
    for (k = 0; k < (unsigned)n; k++) {
        Device* d = NULL;
        for (i = 0; i < MAX_DEVICES; i++) if (g_dev[i].used && g_dev[i].hash == list[k].hash) { d = &g_dev[i]; break; }
        if (d && d->created == list[k].created) continue;                     // mapped already
        want[n_want].hash = list[k].hash; want[n_want].created = list[k].created; want[n_want].r = NULL;
        n_want++;
    }
    pthread_mutex_unlock(&g_lock);
    for (k = 0; k < n_want; k++) want[k].r = HalSourceMap(want[k].hash, want[k].created);

    pthread_mutex_lock(&g_lock);
    for (k = 0; k < n_want; k++) {
        Device* d = NULL;
        if (!want[k].r) continue;
        for (i = 0; i < MAX_DEVICES; i++) if (g_dev[i].used && g_dev[i].hash == want[k].hash) { d = &g_dev[i]; break; }
        if (!d) {
            for (i = 0; i < MAX_DEVICES; i++) if (!g_dev[i].used) { d = &g_dev[i]; break; }
            if (!d) continue;                               // more boxes than slots
            memset(d, 0, sizeof(*d));
            d->used = 1;
            d->hash = want[k].hash;
            d->vol[0] = d->vol[1] = 1.0f;                 // until the stored levels are read
            d->gain_now[0] = d->gain_now[1] = 1.0f;
            PublishGain(d, 0);
            PublishGain(d, 1);
        }
        // An older mapping stays where it is (an IO thread may still hold it).
        // Under a RUNNING stream the swap is atomic and the IO thread is told
        // to re-seed: the new segment is a new timeline, so the stream goes on
        // after about a second (the new one settling) instead of dying with
        // the old hubd.
        __atomic_store_n(&d->r, want[k].r, __ATOMIC_RELEASE);
        if (d->io_clients) {
            atomic_store(&d->remapped, 1);
            atomic_store(&want[k].r->client_pid, (uint32_t)getpid());
            LOG("box hw_%08x: new segment under a running stream - continuing on it", d->hash);
        }
        d->created = want[k].created;
        // First sight: publish what the region says. A NEW segment for a box
        // already published (hubd restarted, the box replugged) keeps what
        // was published; if the shape differs, the check below asks for a
        // configuration change - Core Audio must be told before a rate, a
        // channel count or a safety offset changes under it.
        if (d->rate == 0) Describe(d);
        LOG("box hw_%08x: %{public}s, %u Hz, %u in / %u out (via %{public}s)", d->hash, d->r->name,
            (unsigned)d->rate, (unsigned)d->in_ch, (unsigned)d->out_ch, HalSourceKind());
    }
    // Present = in the source's list with a mapping of that very segment.
    for (i = 0; i < MAX_DEVICES; i++) {
        Device* d = &g_dev[i];
        int present = 0;
        if (!d->used) continue;
        for (k = 0; k < (unsigned)n; k++)
            if (list[k].hash == d->hash && list[k].created == d->created && d->r) { present = 1; break; }
        if (d->present != present) {
            // A device that LEAVES is said to be dead first, while coreaudiod
            // still has the object - told after the list change, the notice
            // came too late ("HostInterface_PropertiesChanged: the object is
            // not valid", measured at an unplug) and a client watching its
            // device's liveness was never told it died.
            if (!present && d->alive) { d->alive = 0; gone_dead[n_gone++] = OBJ_DEVICE(i); }
            if (present) arrived[i] = 1;        // coreaudiod reads its liveness as it makes the object
            d->present = present;
            list_changed = 1;
        }
    }
    // The name (hubd's label): a rename in the panel, the numbers moved.
    for (i = 0; i < MAX_DEVICES; i++) {
        Device* d = &g_dev[i];
        if (!d->used || !d->present || !d->r) continue;
        for (k = 0; k < (unsigned)n; k++) {
            if (list[k].hash != d->hash || strcmp(list[k].label, d->label) == 0) continue;
            snprintf(d->label, sizeof(d->label), "%s", list[k].label);
            if (d->name) CFRelease(d->name);
            d->name = CFStr(d->label[0] ? d->label : d->r->name);
            if (!arrived[i]) renamed[n_renamed++] = OBJ_DEVICE(i);   // a new object reads its name itself
            LOG("box hw_%08x: named \"%{public}s\"", d->hash, d->label[0] ? d->label : d->r->name);
            break;
        }
    }
    // Liveness and shape, every pass.
    for (i = 0; i < MAX_DEVICES; i++) {
        Device* d = &g_dev[i];
        int alive;
        if (!d->used || !d->r) continue;
        // Alive = hubd beats for a box that is present. NOT "streaming": an
        // idle box (its engines stopped until a client starts) is alive, and
        // StartIO wakes it.
        alive = d->present && Fresh(atomic_load(&d->r->heartbeat));
        if (alive != d->alive) {
            d->alive = alive;
            // Not for an absent device (no object of coreaudiod's), nor one
            // listed in this very pass: coreaudiod creates that object after
            // the list notice and reads IsAlive itself - a notice sent now
            // arrives before the object exists ("the object is not valid",
            // measured at a replug).
            if (d->present && !arrived[i]) alive_changed[n_alive++] = OBJ_DEVICE(i);
        }
        if (d->present && !d->pending_change && atomic_load(&d->r->rate_hz) && ShapeChanged(d)) {
            d->pending_change = 1;
            config_change[n_config++] = OBJ_DEVICE(i);
        }
    }
    {
        unsigned need[MAX_DEVICES], n_need = 0;
        for (i = 0; i < MAX_DEVICES; i++)
            if (g_dev[i].used && g_dev[i].uid && !g_dev[i].stored) { g_dev[i].stored = 1; need[n_need++] = i; }
        pthread_mutex_unlock(&g_lock);
        for (k = 0; k < n_need; k++) LoadLevels(need[k]);   // before the device is listed: its first level is right
    }
    // Leaving: dead, THEN gone. Arriving or changing: in the list, THEN alive.
    for (k = 0; k < n_gone; k++) NotifyAlive(gone_dead[k]);
    if (list_changed) NotifyDeviceList();
    for (k = 0; k < n_alive; k++) NotifyAlive(alive_changed[k]);
    for (k = 0; k < n_renamed; k++) {
        const AudioObjectPropertyAddress a = {
            kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        if (g_host) g_host->PropertiesChanged(g_host, renamed[k], 1, &a);
    }
    for (k = 0; k < n_config; k++)
        if (g_host) g_host->RequestDeviceConfigurationChange(g_host, config_change[k], 1, NULL);
}

// The source says the list may have moved (on g_queue).
static void Changed(void) { Poll(NULL); }

// =====================================================================
// IUnknown and the plug-in's life
// =====================================================================

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* out);
static ULONG AddRef(void* driver) { (void)driver; return ++g_refs; }
static ULONG Release(void* driver) { (void)driver; return g_refs ? --g_refs : 0; }

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
    (void)driver;
    g_host = host;
    LOG("emusbk HAL plug-in %{public}s, pid %d", EMUSBK_HAL_VERSION, getpid());
    g_queue = dispatch_queue_create("com.emusbk.hal.poll", DISPATCH_QUEUE_SERIAL);
    HalSourceStart(g_queue, Changed);                  // hubd's service, else its directory
    dispatch_sync_f(g_queue, NULL, Poll);              // the boxes present now
    g_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_queue);
    dispatch_source_set_timer(g_timer, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC),
                              250 * NSEC_PER_MSEC, 25 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler_f(g_timer, Poll);
    dispatch_resume(g_timer);
    return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                             const AudioServerPlugInClientInfo* client, AudioObjectID* out) {
    (void)d; (void)desc; (void)client; (void)out;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id) {
    (void)d; (void)id;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id,
                                const AudioServerPlugInClientInfo* client) {
    (void)d; (void)client;
    return DeviceFor(id, NULL) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id,
                                   const AudioServerPlugInClientInfo* client) {
    (void)d; (void)client;
    return DeviceFor(id, NULL) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

// The shape moved (Poll asked): publish the region's rate and channels.
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef drv, AudioObjectID id,
                                                 UInt64 action, void* info) {
    Device* d;
    (void)drv; (void)action; (void)info;
    pthread_mutex_lock(&g_lock);
    d = DeviceFor(id, NULL);
    if (d && d->r) {
        Describe(d);
        LOG("box hw_%08x: now %u Hz, %u in / %u out", d->hash, (unsigned)d->rate,
            (unsigned)d->in_ch, (unsigned)d->out_ch);
    }
    if (d) d->pending_change = 0;
    pthread_mutex_unlock(&g_lock);
    return d ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef drv, AudioObjectID id,
                                               UInt64 action, void* info) {
    Device* d;
    (void)drv; (void)action; (void)info;
    pthread_mutex_lock(&g_lock);
    d = DeviceFor(id, NULL);
    if (d) d->pending_change = 0;
    pthread_mutex_unlock(&g_lock);
    return kAudioHardwareNoError;
}

// =====================================================================
// Properties
// =====================================================================

static void FillFormat(const Device* d, UInt32 ch, AudioStreamBasicDescription* f) {
    memset(f, 0, sizeof(*f));
    f->mSampleRate       = d->rate;
    f->mFormatID         = kAudioFormatLinearPCM;
    f->mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f->mBytesPerPacket   = 4u * ch;
    f->mFramesPerPacket  = 1;
    f->mBytesPerFrame    = 4u * ch;
    f->mChannelsPerFrame = ch;
    f->mBitsPerChannel   = 32;
}

static UInt32 StreamsIn(const Device* d, AudioObjectPropertyScope scope, AudioObjectID* ids, UInt32 cap,
                        unsigned slot) {
    UInt32 n = 0;
    if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeInput) && d->in_ch) {
        if (ids && n < cap) ids[n] = OBJ_IN_STREAM(slot);
        n++;
    }
    if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput) && d->out_ch) {
        if (ids && n < cap) ids[n] = OBJ_OUT_STREAM(slot);
        n++;
    }
    return n;
}

// The device's controls (scope-filtered as for streams): output volume and
// mute, input volume and mute - each only where the device has channels.
static UInt32 ControlsIn(const Device* d, AudioObjectPropertyScope scope, AudioObjectID* ids, UInt32 cap,
                         unsigned slot) {
    static const int roles[] = { ROLE_OUT_VOLUME, ROLE_OUT_MUTE, ROLE_IN_VOLUME, ROLE_IN_MUTE };
    UInt32 n = 0, k;
    for (k = 0; k < 4; k++) {
        const int in = ROLE_IS_INPUT(roles[k]);
        if (!ControlExists(d, roles[k])) continue;
        if (scope != kAudioObjectPropertyScopeGlobal &&
            scope != (in ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput)) continue;
        if (ids && n < cap) ids[n] = OBJ_ROLE(slot, roles[k]);
        n++;
    }
    return n;
}

// Owned objects: the streams, then the controls.
static UInt32 OwnedIn(const Device* d, AudioObjectPropertyScope scope, AudioObjectID* ids, UInt32 cap, unsigned slot) {
    const UInt32 ns = StreamsIn(d, scope, ids, cap, slot);
    return ns + ControlsIn(d, scope, ids && ns < cap ? ids + ns : NULL, ns < cap ? cap - ns : 0, slot);
}

static Boolean HasProperty(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t client,
                           const AudioObjectPropertyAddress* a) {
    int role = 0;
    Boolean r = false;
    (void)drv; (void)client;
    if (!a) return false;
    pthread_mutex_lock(&g_lock);
    if (id == kAudioObjectPlugInObject) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner: case kAudioObjectPropertyManufacturer:
            case kAudioObjectPropertyOwnedObjects: case kAudioPlugInPropertyDeviceList:
            case kAudioPlugInPropertyTranslateUIDToDevice: case kAudioPlugInPropertyResourceBundle:
                r = true; break;
            default: break;
        }
    } else if (DeviceFor(id, &role) && DeviceFor(id, &role)->present) {
        if (role == 0) {
            switch (a->mSelector) {
                case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner: case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects:
                case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID:
                case kAudioDevicePropertyTransportType: case kAudioDevicePropertyRelatedDevices:
                case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning: case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: case kAudioDevicePropertyLatency:
                case kAudioDevicePropertyStreams: case kAudioObjectPropertyControlList:
                case kAudioDevicePropertySafetyOffset: case kAudioDevicePropertyNominalSampleRate:
                case kAudioDevicePropertyAvailableNominalSampleRates: case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyPreferredChannelsForStereo: case kAudioDevicePropertyZeroTimeStampPeriod:
                    r = true; break;
                default: break;
            }
        } else if (ROLE_IS_CONTROL(role)) {
            if (ControlExists(DeviceFor(id, &role), role)) {
                switch (a->mSelector) {
                    case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass:
                    case kAudioObjectPropertyOwner: case kAudioObjectPropertyOwnedObjects:
                    case kAudioControlPropertyScope: case kAudioControlPropertyElement:
                        r = true; break;
                    case kAudioLevelControlPropertyScalarValue: case kAudioLevelControlPropertyDecibelValue:
                    case kAudioLevelControlPropertyDecibelRange:
                    case kAudioLevelControlPropertyConvertScalarToDecibels:
                    case kAudioLevelControlPropertyConvertDecibelsToScalar:
                        r = ROLE_IS_VOLUME(role); break;
                    case kAudioBooleanControlPropertyValue:
                        r = !ROLE_IS_VOLUME(role); break;
                    default: break;
                }
            }
        } else {
            switch (a->mSelector) {
                case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner: case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection: case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel: case kAudioStreamPropertyLatency:
                case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
                case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
                    r = true; break;
                default: break;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t client,
                                   const AudioObjectPropertyAddress* a, Boolean* out) {
    int role = 0;
    if (!a || !out) return kAudioHardwareIllegalOperationError;
    if (!HasProperty(drv, id, client, a)) return kAudioHardwareUnknownPropertyError;
    *out = false;
    if (id != kAudioObjectPlugInObject && DeviceFor(id, &role)) {
        // The rate and the formats can be "set" to what they are: a client
        // that sets them before starting is common. Anything else is
        // refused in SetPropertyData - the rate is hubd's (the box's setting).
        if ((role == 0 && a->mSelector == kAudioDevicePropertyNominalSampleRate) ||
            (ROLE_IS_STREAM(role) && (a->mSelector == kAudioStreamPropertyVirtualFormat ||
                                      a->mSelector == kAudioStreamPropertyPhysicalFormat)) ||
            (ROLE_IS_CONTROL(role) && (a->mSelector == kAudioLevelControlPropertyScalarValue ||
                                       a->mSelector == kAudioLevelControlPropertyDecibelValue ||
                                       a->mSelector == kAudioBooleanControlPropertyValue)))
            *out = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t client,
                                    const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q,
                                    UInt32* out) {
    int role = 0;
    Device* d;
    OSStatus st = kAudioHardwareNoError;
    (void)qsize; (void)q;
    if (!a || !out) return kAudioHardwareIllegalOperationError;
    if (!HasProperty(drv, id, client, a)) return kAudioHardwareUnknownPropertyError;
    pthread_mutex_lock(&g_lock);
    if (id == kAudioObjectPlugInObject) {
        switch (a->mSelector) {
            case kAudioObjectPropertyManufacturer: case kAudioPlugInPropertyResourceBundle:
                *out = sizeof(CFStringRef); break;
            case kAudioObjectPropertyOwnedObjects: case kAudioPlugInPropertyDeviceList: {
                UInt32 n = 0, i;
                for (i = 0; i < MAX_DEVICES; i++) if (g_dev[i].used && g_dev[i].present) n++;
                *out = n * (UInt32)sizeof(AudioObjectID);
                break;
            }
            default: *out = sizeof(UInt32); break;     // classes, owner, TranslateUIDToDevice
        }
    } else if ((d = DeviceFor(id, &role)) != NULL) {
        const unsigned slot = (unsigned)(d - g_dev);
        if (role == 0) {
            switch (a->mSelector) {
                case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer:
                case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID:
                    *out = sizeof(CFStringRef); break;
                case kAudioDevicePropertyStreams:
                    *out = StreamsIn(d, a->mScope, NULL, 0, slot) * (UInt32)sizeof(AudioObjectID);
                    break;
                case kAudioObjectPropertyOwnedObjects:
                    *out = OwnedIn(d, kAudioObjectPropertyScopeGlobal, NULL, 0, slot) * (UInt32)sizeof(AudioObjectID);
                    break;
                case kAudioObjectPropertyControlList:
                    *out = ControlsIn(d, kAudioObjectPropertyScopeGlobal, NULL, 0, slot) * (UInt32)sizeof(AudioObjectID);
                    break;
                case kAudioDevicePropertyRelatedDevices: *out = sizeof(AudioObjectID); break;
                case kAudioDevicePropertyNominalSampleRate: *out = sizeof(Float64); break;
                case kAudioDevicePropertyAvailableNominalSampleRates:
                    *out = (UInt32)(sizeof(kRates) / sizeof(kRates[0])) * (UInt32)sizeof(AudioValueRange);
                    break;
                case kAudioDevicePropertyPreferredChannelsForStereo: *out = 2 * sizeof(UInt32); break;
                default: *out = sizeof(UInt32); break;
            }
        } else if (ROLE_IS_CONTROL(role)) {
            switch (a->mSelector) {
                case kAudioObjectPropertyOwnedObjects: *out = 0; break;
                case kAudioLevelControlPropertyDecibelRange: *out = sizeof(AudioValueRange); break;
                case kAudioLevelControlPropertyScalarValue: case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    *out = sizeof(Float32); break;
                default: *out = sizeof(UInt32); break;         // classes, owner, scope, element, the mute
            }
        } else {
            switch (a->mSelector) {
                case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
                    *out = sizeof(AudioStreamBasicDescription); break;
                case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
                    *out = (UInt32)(sizeof(kRates) / sizeof(kRates[0])) * (UInt32)sizeof(AudioStreamRangedDescription);
                    break;
                default: *out = sizeof(UInt32); break;
            }
        }
    } else {
        st = kAudioHardwareBadObjectError;
    }
    pthread_mutex_unlock(&g_lock);
    return st;
}

#define PUT(type, v) do { if (size < sizeof(type)) { st = kAudioHardwareBadPropertySizeError; break; } \
                          *(type*)data = (v); *outSize = sizeof(type); } while (0)
#define PUT_CF(v) do { if (size < sizeof(CFStringRef)) { st = kAudioHardwareBadPropertySizeError; break; } \
                       *(CFStringRef*)data = (v); if (v) CFRetain(v); *outSize = sizeof(CFStringRef); } while (0)

static OSStatus GetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t client,
                                const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q,
                                UInt32 size, UInt32* outSize, void* data) {
    int role = 0;
    Device* d;
    OSStatus st = kAudioHardwareNoError;
    if (!a || !outSize || !data) return kAudioHardwareIllegalOperationError;
    if (!HasProperty(drv, id, client, a)) return kAudioHardwareUnknownPropertyError;
    pthread_mutex_lock(&g_lock);
    if (id == kAudioObjectPlugInObject) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID); break;
            case kAudioObjectPropertyClass:     PUT(AudioClassID, kAudioPlugInClassID); break;
            case kAudioObjectPropertyOwner:     PUT(AudioObjectID, kAudioObjectUnknown); break;
            case kAudioObjectPropertyManufacturer: PUT_CF(CFSTR(MANUFACTURER)); break;
            case kAudioPlugInPropertyResourceBundle: PUT_CF(CFSTR("")); break;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList: {
                AudioObjectID* ids = (AudioObjectID*)data;
                UInt32 cap = size / (UInt32)sizeof(AudioObjectID), n = 0, i;
                for (i = 0; i < MAX_DEVICES && n < cap; i++)
                    if (g_dev[i].used && g_dev[i].present) ids[n++] = OBJ_DEVICE(i);
                *outSize = n * (UInt32)sizeof(AudioObjectID);
                break;
            }
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                AudioObjectID match = kAudioObjectUnknown;
                UInt32 i;
                if (qsize != sizeof(CFStringRef) || !q) { st = kAudioHardwareIllegalOperationError; break; }
                for (i = 0; i < MAX_DEVICES; i++) {
                    if (g_dev[i].used && g_dev[i].present && g_dev[i].uid &&
                        CFStringCompare(*(const CFStringRef*)q, g_dev[i].uid, 0) == kCFCompareEqualTo) {
                        match = OBJ_DEVICE(i); break;
                    }
                }
                PUT(AudioObjectID, match);
                break;
            }
            default: st = kAudioHardwareUnknownPropertyError; break;
        }
    } else if ((d = DeviceFor(id, &role)) != NULL) {
        const unsigned slot = (unsigned)(d - g_dev);
        if (role == 0) {
            switch (a->mSelector) {
                case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID); break;
                case kAudioObjectPropertyClass:     PUT(AudioClassID, kAudioDeviceClassID); break;
                case kAudioObjectPropertyOwner:     PUT(AudioObjectID, kAudioObjectPlugInObject); break;
                case kAudioObjectPropertyName:      PUT_CF(d->name); break;
                case kAudioObjectPropertyManufacturer: PUT_CF(CFSTR(MANUFACTURER)); break;
                case kAudioDevicePropertyDeviceUID: PUT_CF(d->uid); break;
                case kAudioDevicePropertyModelUID:  PUT_CF(d->model); break;
                case kAudioDevicePropertyTransportType:
                    PUT(UInt32, d->virt ? kAudioDeviceTransportTypeVirtual : kAudioDeviceTransportTypeUSB); break;
                case kAudioDevicePropertyRelatedDevices: PUT(AudioObjectID, OBJ_DEVICE(slot)); break;
                case kAudioDevicePropertyClockDomain: PUT(UInt32, 0); break;   // its own crystal; not shared
                case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, d->alive ? 1u : 0u); break;
                case kAudioDevicePropertyDeviceIsRunning: PUT(UInt32, d->io_clients ? 1u : 0u); break;
                case kAudioDevicePropertyDeviceCanBeDefaultDevice: PUT(UInt32, 1); break;
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT(UInt32, 1); break;
                case kAudioDevicePropertyIsHidden: PUT(UInt32, 0); break;
                case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, ZTS_PERIOD); break;
                case kAudioDevicePropertyLatency:
                    PUT(UInt32, a->mScope == kAudioObjectPropertyScopeInput ? d->lat_in : d->lat_out); break;
                case kAudioDevicePropertySafetyOffset:
                    PUT(UInt32, a->mScope == kAudioObjectPropertyScopeInput ? d->safety_in : d->safety_out); break;
                case kAudioDevicePropertyNominalSampleRate: PUT(Float64, d->rate); break;
                case kAudioDevicePropertyAvailableNominalSampleRates: {
                    AudioValueRange* v = (AudioValueRange*)data;
                    UInt32 cap = size / (UInt32)sizeof(AudioValueRange), k2;
                    // Every rate, a virtual's too: a source virtual runs at its
                    // program's rate (the mixer resamples it); hubd refuses one
                    // that something routes into at another.
                    for (k2 = 0; k2 < cap && k2 < sizeof(kRates) / sizeof(kRates[0]); k2++)
                        v[k2].mMinimum = v[k2].mMaximum = kRates[k2];
                    *outSize = k2 * (UInt32)sizeof(AudioValueRange);
                    break;
                }
                case kAudioDevicePropertyPreferredChannelsForStereo:
                    if (size < 2 * sizeof(UInt32)) { st = kAudioHardwareBadPropertySizeError; break; }
                    ((UInt32*)data)[0] = 1; ((UInt32*)data)[1] = 2;
                    *outSize = 2 * sizeof(UInt32);
                    break;
                case kAudioObjectPropertyControlList:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioDevicePropertyStreams: {
                    const UInt32 cap = size / (UInt32)sizeof(AudioObjectID);
                    const UInt32 n =
                        a->mSelector == kAudioDevicePropertyStreams
                            ? StreamsIn(d, a->mScope, (AudioObjectID*)data, cap, slot)
                        : a->mSelector == kAudioObjectPropertyControlList
                            ? ControlsIn(d, kAudioObjectPropertyScopeGlobal, (AudioObjectID*)data, cap, slot)
                            : OwnedIn(d, kAudioObjectPropertyScopeGlobal, (AudioObjectID*)data, cap, slot);
                    *outSize = (n < cap ? n : cap) * (UInt32)sizeof(AudioObjectID);
                    break;
                }
                default: st = kAudioHardwareUnknownPropertyError; break;
            }
        } else if (ROLE_IS_CONTROL(role)) {
            const int in = ROLE_IS_INPUT(role);
            const int vol = ROLE_IS_VOLUME(role);
            switch (a->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    PUT(AudioClassID, vol ? kAudioLevelControlClassID : kAudioBooleanControlClassID); break;
                case kAudioObjectPropertyClass:
                    PUT(AudioClassID, vol ? kAudioVolumeControlClassID : kAudioMuteControlClassID); break;
                case kAudioObjectPropertyOwner:     PUT(AudioObjectID, OBJ_DEVICE(slot)); break;
                case kAudioObjectPropertyOwnedObjects: *outSize = 0; break;
                case kAudioControlPropertyScope:
                    PUT(AudioObjectPropertyScope, in ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput); break;
                case kAudioControlPropertyElement:  PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain); break;
                case kAudioLevelControlPropertyScalarValue: PUT(Float32, d->vol[in]); break;
                case kAudioLevelControlPropertyDecibelValue: PUT(Float32, ScalarToDb(d->vol[in])); break;
                case kAudioLevelControlPropertyDecibelRange: {
                    AudioValueRange v = { VOL_MIN_DB, VOL_MAX_DB };
                    PUT(AudioValueRange, v);
                    break;
                }
                // In and out in the same Float32 (the caller's value on the way in).
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                    if (size < sizeof(Float32)) { st = kAudioHardwareBadPropertySizeError; break; }
                    *(Float32*)data = ScalarToDb(*(Float32*)data); *outSize = sizeof(Float32); break;
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    if (size < sizeof(Float32)) { st = kAudioHardwareBadPropertySizeError; break; }
                    *(Float32*)data = DbToScalar(*(Float32*)data); *outSize = sizeof(Float32); break;
                case kAudioBooleanControlPropertyValue: PUT(UInt32, d->mute[in]); break;
                default: st = kAudioHardwareUnknownPropertyError; break;
            }
        } else {
            const int in = (role == ROLE_IN_STREAM);
            const UInt32 ch = in ? d->in_ch : d->out_ch;
            switch (a->mSelector) {
                case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID); break;
                case kAudioObjectPropertyClass:     PUT(AudioClassID, kAudioStreamClassID); break;
                case kAudioObjectPropertyOwner:     PUT(AudioObjectID, OBJ_DEVICE(slot)); break;
                case kAudioStreamPropertyIsActive:  PUT(UInt32, 1); break;
                case kAudioStreamPropertyDirection: PUT(UInt32, in ? 1u : 0u); break;
                case kAudioStreamPropertyTerminalType:
                    PUT(UInt32, in ? kAudioStreamTerminalTypeLine : kAudioStreamTerminalTypeLine); break;
                case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1); break;
                case kAudioStreamPropertyLatency: PUT(UInt32, 0); break;
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat: {
                    AudioStreamBasicDescription f;
                    FillFormat(d, ch, &f);
                    PUT(AudioStreamBasicDescription, f);
                    break;
                }
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats: {
                    // The format at EVERY rate the device takes: Core Audio
                    // offers a device only the rates its streams list too
                    // (with the current one alone, a program, Audio MIDI
                    // Setup or an exclusive open saw one rate).
                    AudioStreamRangedDescription* v = (AudioStreamRangedDescription*)data;
                    const UInt32 cap = size / (UInt32)sizeof(AudioStreamRangedDescription);
                    UInt32 k2;
                    for (k2 = 0; k2 < cap && k2 < sizeof(kRates) / sizeof(kRates[0]); k2++) {
                        FillFormat(d, ch, &v[k2].mFormat);
                        v[k2].mFormat.mSampleRate = kRates[k2];
                        v[k2].mSampleRateRange.mMinimum = v[k2].mSampleRateRange.mMaximum = kRates[k2];
                    }
                    *outSize = k2 * (UInt32)sizeof(AudioStreamRangedDescription);
                    break;
                }
                default: st = kAudioHardwareUnknownPropertyError; break;
            }
        }
    } else {
        st = kAudioHardwareBadObjectError;
    }
    pthread_mutex_unlock(&g_lock);
    return st;
}

// A client's rate for the device. The box's rate is its own setting (its
// device key, hubd's): another is forwarded to hubd, which stores it and
// restarts the box; the new rate is published by a configuration change
// once the box is back (Poll's shape check). The HAL allows that: a rate
// change may complete asynchronously.
static OSStatus RequestRate(Device* d, Float64 want) {
    unsigned k2;
    int known = 0;
    for (k2 = 0; k2 < sizeof(kRates) / sizeof(kRates[0]); k2++) if (want == kRates[k2]) known = 1;
    if (!known) return kAudioDeviceUnsupportedFormatError;
    if (want == d->rate) return kAudioHardwareNoError;
    return HalSourceSetRate(d->hash, (int)want) ? kAudioHardwareNoError : kAudioHardwareUnsupportedOperationError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t client,
                                const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q,
                                UInt32 size, const void* data) {
    int role = 0;
    Device* d;
    OSStatus st = kAudioHardwareUnknownPropertyError;
    (void)drv; (void)client; (void)qsize; (void)q;
    if (!a || !data) return kAudioHardwareIllegalOperationError;
    pthread_mutex_lock(&g_lock);
    d = DeviceFor(id, &role);
    if (d && role == 0 && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        st = RequestRate(d, size >= sizeof(Float64) ? *(const Float64*)data : 0);
    } else if (d && ROLE_IS_STREAM(role) && (a->mSelector == kAudioStreamPropertyVirtualFormat ||
                                             a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        // The format as it is, or at another of the rates (Audio MIDI
        // Setup's Format menu sets the stream's): that is a rate change.
        AudioStreamBasicDescription f, w;
        FillFormat(d, role == ROLE_IN_STREAM ? d->in_ch : d->out_ch, &f);
        if (size < sizeof(w)) {
            st = kAudioDeviceUnsupportedFormatError;
        } else {
            memcpy(&w, data, sizeof(w));
            const Float64 want = w.mSampleRate;
            w.mSampleRate = f.mSampleRate;
            st = memcmp(&w, &f, sizeof(f)) == 0 ? RequestRate(d, want) : kAudioDeviceUnsupportedFormatError;
        }
    } else if (d && ControlExists(d, role)) {
        const int in = ROLE_IS_INPUT(role);
        const unsigned slot = (unsigned)(d - g_dev);
        AudioObjectPropertyAddress ch[2] = {
            { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
        };
        UInt32 n_ch = 0;
        if (ROLE_IS_VOLUME(role) && size >= sizeof(Float32) &&
            (a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue)) {
            Float32 v = *(const Float32*)data;
            v = a->mSelector == kAudioLevelControlPropertyDecibelValue ? DbToScalar(v) : (v < 0 ? 0 : v > 1 ? 1 : v);
            st = kAudioHardwareNoError;
            if (v != d->vol[in]) { d->vol[in] = v; n_ch = 2; }
        } else if (!ROLE_IS_VOLUME(role) && size >= sizeof(UInt32) && a->mSelector == kAudioBooleanControlPropertyValue) {
            const UInt32 m = *(const UInt32*)data ? 1u : 0u;
            st = kAudioHardwareNoError;
            if (m != d->mute[in]) { d->mute[in] = m; ch[0].mSelector = kAudioBooleanControlPropertyValue; n_ch = 1; }
        }
        if (n_ch) {
            PublishGain(d, in);
            pthread_mutex_unlock(&g_lock);
            if (g_host) g_host->PropertiesChanged(g_host, id, n_ch, ch);
            dispatch_async_f(g_queue, (void*)(uintptr_t)slot, SaveLevels);
            return st;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return st;
}

// =====================================================================
// IO
// =====================================================================

static OSStatus StartIO(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client) {
    Device* d;
    OSStatus st = kAudioHardwareNoError;
    (void)drv; (void)client;
    pthread_mutex_lock(&g_lock);
    d = DeviceFor(id, NULL);
    // A box hubd stopped because no client used it (IdleStopSeconds): ask it
    // to start, and wait until its timeline has settled (hubd answers then,
    // up to 3 s) - OUTSIDE g_lock, which every property call takes.
    if (d && d->present && d->r && d->io_clients == 0 &&
        !(atomic_load(&d->r->in_live) && atomic_load(&d->r->in_settled))) {
        const uint32_t hash = d->hash;
        int ws;
        pthread_mutex_unlock(&g_lock);
        ws = HalSourceWake(hash);
        LOG("box hw_%08x: StartIO on an idle box - hubd: %d", hash, ws);
        pthread_mutex_lock(&g_lock);
        d = DeviceFor(id, NULL);
    }
    if (!d || !d->present || !d->r) {
        st = kAudioHardwareBadObjectError;
    } else if (d->io_clients == 0) {
        uint64_t f = 0, h = 0, n = 0;
        if (!d->alive || !EmuHalClockRead(d->r, &f, &h, &n)) {
            st = kAudioHardwareNotRunningError;          // no timeline to run on (yet)
        } else {
            // Core Audio's sample time 0 is the newest anchor's position. On a
            // timeline not yet settled the clock runs on the host clock and
            // seeds itself once it is (generation 0 matches no timeline, so
            // GetZeroTimeStamp takes its new-timeline path then).
            d->offset       = (int64_t)f;
            d->generation   = atomic_load(&d->r->in_settled) ? atomic_load(&d->r->generation) : 0;
            d->period_count = 0;
            d->anchor_host  = h;
            d->seed++;
            {
                union { float f; uint32_t u; } g;
                int k3;
                for (k3 = 0; k3 < 2; k3++) {                   // no ramp from an old level at the start
                    g.u = atomic_load(&d->gain_bits[k3]);
                    d->gain_now[k3] = g.f;
                }
            }
            atomic_store(&d->r->client_pid, (uint32_t)getpid());
            atomic_store(&d->r->client_heartbeat, mach_absolute_time());   // "in use" from now
            atomic_store(&d->r->client_buffer_frames, 0);
            d->io_clients = 1;
            LOG("box hw_%08x: StartIO (base %llu)", d->hash, (unsigned long long)f);
        }
    } else {
        d->io_clients++;
    }
    pthread_mutex_unlock(&g_lock);
    return st;
}

static OSStatus StopIO(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client) {
    Device* d;
    (void)drv; (void)client;
    pthread_mutex_lock(&g_lock);
    d = DeviceFor(id, NULL);
    if (d && d->io_clients) {
        if (--d->io_clients == 0) {
            if (d->r) atomic_store(&d->r->client_pid, 0);
            LOG("box hw_%08x: StopIO after %llu cycles", d->hash,
                (unsigned long long)atomic_load(&d->cycles));
        }
    }
    pthread_mutex_unlock(&g_lock);
    return d ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client,
                                 Float64* sample_time, UInt64* host_time, UInt64* seed) {
    Device* d = DeviceFor(id, NULL);
    EmuHalRegion* r;
    uint64_t f = 0, h = 0, n = 0, gen;
    double ticks_per_frame;
    (void)drv; (void)client;
    if (!d || !sample_time || !host_time || !seed) return kAudioHardwareBadObjectError;
    r = __atomic_load_n(&d->r, __ATOMIC_ACQUIRE);
    if (!r) return kAudioHardwareBadObjectError;
    // A new segment under the running stream (hubd restarted): its timeline
    // is a new one whatever its generation number says - re-seed on it.
    if (atomic_exchange(&d->remapped, 0)) d->generation = ~0ull;
    // Frames to host time at the rate of the timeline the anchors are on -
    // the region's, not the published one: between hubd restarting a box at
    // a new rate and the configuration change that publishes it, converting
    // at the old rate put the boundary up to a period's worth of error late,
    // and the forward-only ratchet kept it (measured: an 817 us step, a rate
    // estimate slow to settle).
    {
        const uint32_t rr = atomic_load_explicit(&r->rate_hz, memory_order_relaxed);
        const double rate = rr ? (double)rr : d->rate;
        ticks_per_frame = rate > 0 ? TicksPerSec() / rate : 0;
    }

    gen = atomic_load_explicit(&r->generation, memory_order_relaxed);
    if (!EmuHalClockRead(r, &f, &h, &n)) {
        h = 0;                                  // no anchor: the host clock below
    } else if (gen != d->generation && !atomic_load_explicit(&r->in_settled, memory_order_relaxed)) {
        h = 0;                                  // not settled yet (below): the host clock
    } else {
        // (A new timeline is not seeded until hubd says it runs at its
        // nominal rate - EmuHalRegion.in_settled: a capture stream's start is
        // irregular, and on some starts the box runs a phase ramp ~4000 ppm
        // fast for up to 1.6 s (measured). Seeded inside it, Core Audio's
        // rate estimate was 0.1-0.2 % off for seconds and the step at the
        // seam was up to a millisecond. Until settled the clock runs on the
        // host clock, below.)
        if (gen != d->generation) {
            // hubd started a new timeline (the capture engine reopened, a new
            // rate). Re-seed on it: the sample time steps one period, and the
            // new boundary sits at the newest anchor - or just after the last
            // host time published, if the host clock carried that past the
            // anchor meanwhile - so the host time is forward AND not in the
            // future (a zero timestamp ahead of now threw Core Audio's wake
            // 74 ms out, measured). A new seed tells Core Audio to discard
            // its rate estimate, so the size of this step does not matter,
            // only its direction. One glitch, which a new timeline is.
            const uint64_t want_host = h > d->anchor_host ? h : d->anchor_host + 1;
            const uint64_t ahead = (uint64_t)((double)(want_host - h) / ticks_per_frame);
            const uint64_t fb = f + ahead;                  // the new boundary, on the new timeline
            d->period_count++;
            d->offset      = (int64_t)fb - (int64_t)(d->period_count * (uint64_t)ZTS_PERIOD);
            d->anchor_host = want_host;
            d->generation  = gen;
            d->seed++;
        } else if ((int64_t)f - d->offset >= 0) {
            const uint64_t p = (uint64_t)((int64_t)f - d->offset) / ZTS_PERIOD;
            // Only when the period ADVANCES, and the host time only forward:
            // Core Audio derives the rate from consecutive pairs, so a pair
            // re-derived within one period hands it scheduling jitter as
            // clock (the reference's measured lesson).
            if (p > d->period_count) {
                const uint64_t boundary = (uint64_t)((int64_t)(p * (uint64_t)ZTS_PERIOD) + d->offset);
                const uint64_t back = (uint64_t)((double)(f - boundary) * ticks_per_frame);
                const uint64_t bh = h > back ? h - back : h;
                d->period_count = p;
                if (bh > d->anchor_host) d->anchor_host = bh;
            }
        }
    }
    // No anchor for a while (capture paused, hubd gone): run on the host
    // clock at the nominal rate so the IO thread never waits on a timeline
    // that has stopped. The ratchet keeps it monotonic when anchors return.
    if (ticks_per_frame > 0) {
        const uint64_t now = mach_absolute_time();
        const uint64_t tpp = (uint64_t)(ticks_per_frame * (double)ZTS_PERIOD);
        const double since_ms = h ? (double)(now - h) / TicksPerSec() * 1000.0 : 1e9;
        if (since_ms > ANCHOR_STALE_MS && tpp > 0) {
            while (now >= d->anchor_host + tpp) { d->anchor_host += tpp; d->period_count++; }
        }
    }
    *sample_time = (Float64)(d->period_count * (uint64_t)ZTS_PERIOD);
    *host_time   = d->anchor_host;
    *seed        = d->seed;
    return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client,
                                  UInt32 op, Boolean* will, Boolean* in_place) {
    (void)drv; (void)client;
    if (!DeviceFor(id, NULL) || !will || !in_place) return kAudioHardwareBadObjectError;
    *will = (op == kAudioServerPlugInIOOperationReadInput || op == kAudioServerPlugInIOOperationWriteMix);
    *in_place = true;
    return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo* cyc) {
    (void)drv; (void)client; (void)op; (void)frames; (void)cyc;
    return DeviceFor(id, NULL) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

// The audio path. Addressed by the cycle's sample times on the region's
// timeline: where a frame lands is when Core Audio says it plays or was
// captured, never arrival order. No lock, no allocation, no logging.
static OSStatus DoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID id, AudioObjectID stream,
                              UInt32 client, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo* cyc, void* main_buf, void* second) {
    Device* d = DeviceFor(id, NULL);
    EmuHalRegion* r;
    int on_timeline;
    (void)drv; (void)stream; (void)client; (void)second;
    if (!d) return kAudioHardwareBadObjectError;
    r = __atomic_load_n(&d->r, __ATOMIC_ACQUIRE);
    if (!r) return kAudioHardwareBadObjectError;
    if (!main_buf || !cyc) return kAudioHardwareNoError;
    // Only on the region's CURRENT timeline - the one this IO thread's clock
    // is seeded on. Between a new timeline (a rate change, hubd restarted, a
    // start before the timeline settled) and the re-seed, `base` belongs to
    // the old one: a write there would leave frames tagged with positions the
    // new timeline may reach later with nothing written over them, and hubd
    // would play them back then. So: input silence, output not written.
    on_timeline = d->generation == atomic_load_explicit(&r->generation, memory_order_relaxed);
    if (op == kAudioServerPlugInIOOperationReadInput) {
        const double s = cyc->mInputTime.mSampleTime;
        if (s < 0 || !d->in_ch || !on_timeline) {
            memset(main_buf, 0, (size_t)frames * (d->in_ch ? d->in_ch : 1) * sizeof(float));
            if (d->in_ch && !on_timeline)
                atomic_fetch_add_explicit(&r->client_in_missing, frames, memory_order_relaxed);
        } else {
            const int64_t pos = (int64_t)(s + 0.5) + d->offset;
            const uint32_t ok = pos >= 0
                ? EmuHalRingRead(&r->capture, (uint64_t)pos, (float*)main_buf, frames, d->in_ch) : 0;
            if (pos < 0) memset(main_buf, 0, (size_t)frames * d->in_ch * sizeof(float));
            ApplyGain(d, 1, (float*)main_buf, frames, d->in_ch);
            atomic_fetch_add_explicit(&r->client_in_read, frames, memory_order_relaxed);
            if (ok < frames)
                atomic_fetch_add_explicit(&r->client_in_missing, frames - ok, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&d->cycles, 1, memory_order_relaxed);
    } else if (op == kAudioServerPlugInIOOperationWriteMix && d->out_ch && on_timeline) {
        const double s = cyc->mOutputTime.mSampleTime;
        const int64_t spos = s >= 0 ? (int64_t)(s + 0.5) + d->offset : -1;
        if (spos >= 0) {
            const uint64_t pos = (uint64_t)spos;
            const uint64_t filled = atomic_load_explicit(&r->out_fill_pos, memory_order_relaxed);
            ApplyGain(d, 0, (float*)main_buf, frames, d->out_ch);   // the mix buffer is ours to change (in place)
            EmuHalRingWrite(&r->play, pos, (const float*)main_buf, frames, d->out_ch);
            atomic_fetch_add_explicit(&r->client_out_written, frames, memory_order_relaxed);
            // Late = behind hubd's fill on the CURRENT timeline; a write still
            // on the one before (the clock not re-seeded yet) is not late, it
            // is for a timeline that is gone.
            if (filled > pos && pos >= atomic_load_explicit(&r->clk_first_frames, memory_order_relaxed))
                atomic_fetch_add_explicit(&r->client_out_late,
                                          filled - pos > frames ? frames : filled - pos, memory_order_relaxed);
        }
    }
    atomic_store_explicit(&r->client_heartbeat, mach_absolute_time(), memory_order_relaxed);
    atomic_store_explicit(&r->client_buffer_frames, cyc->mNominalIOBufferFrameSize, memory_order_relaxed);
    return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client,
                               UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo* cyc) {
    (void)drv; (void)client; (void)op; (void)frames; (void)cyc;
    return DeviceFor(id, NULL) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

// =====================================================================
// The interface and the factory
// =====================================================================

static AudioServerPlugInDriverInterface g_iface = {
    NULL,
    QueryInterface, AddRef, Release,
    Initialize, CreateDevice, DestroyDevice, AddDeviceClient, RemoveDeviceClient,
    PerformDeviceConfigurationChange, AbortDeviceConfigurationChange,
    HasProperty, IsPropertySettable, GetPropertyDataSize, GetPropertyData, SetPropertyData,
    StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation, BeginIOOperation, DoIOOperation,
    EndIOOperation,
};
static AudioServerPlugInDriverInterface* g_iface_ptr = &g_iface;
static AudioServerPlugInDriverRef        g_driver    = &g_iface_ptr;

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* out) {
    CFUUIDRef want = CFUUIDCreateFromUUIDBytes(NULL, iid);
    HRESULT r = E_NOINTERFACE;
    (void)driver;
    if (!out) { if (want) CFRelease(want); return E_POINTER; }
    *out = NULL;
    if (want && (CFEqual(want, IUnknownUUID) || CFEqual(want, kAudioServerPlugInDriverInterfaceUUID))) {
        AddRef(g_driver);
        *out = g_driver;
        r = S_OK;
    }
    if (want) CFRelease(want);
    return r;
}

void* EmusbkHalFactory(CFAllocatorRef allocator, CFUUIDRef type);
void* EmusbkHalFactory(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!type || !CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    return g_driver;
}
