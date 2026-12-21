// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hubd.c - the hub daemon: every E-mu box a PipeWire device.
//
// Item 4 of docs/linux-plan.md: one process owns the boxes through the
// usbfs transport and publishes each as a playback node (Audio/Sink)
// and a capture node (Audio/Source). The box is the CLOCK: the playback
// node is a driver stream, and the engine's USB thread triggers a graph
// cycle every quantum of frames it has consumed - the graph runs at the
// box's rate, on the box's feedback-tracked pacing, exactly the role the
// device has under ASIO on Windows and under the HAL plug-in on the Mac.
//
// The audio path per box:
//
//   apps -> PipeWire graph -> sink process()  -> ring_out -> engine OUT -> USB
//   USB  -> engine IN     -> ring_in         -> source process() -> graph -> apps
//
// process() runs on PipeWire's data thread; the engine callbacks on the
// USB threads; the rings are the only thing between them. Double
// buffered: the playback ring is primed with one quantum of silence, a
// cycle is triggered every quantum consumed, so the graph always has a
// full quantum of time to deliver the next one. Latency = two quanta +
// the engine's pipeline (UrbsInFlight ms) + the box.
//
// The format on the graph side is S24_LE interleaved at the box's rate
// and channel count - the packets' own layout, so the rings hold wire
// bytes and the copies are memcpy. PipeWire converts for every app.
//
// Item 5, in the same process: the hub (hub/*.cpp, unchanged) runs its
// supervisor here as it does inside the Windows panel; the virtual
// endpoints are PipeWire nodes (vaudio.c, vaudio_in.cpp); a box hands a
// direction to the hub or to a virtual's direct route through the
// transport's ownership (OnHandoverTimer); each box runs with its own
// settings from the store (the ASIO dialog's keys, applied at open, on
// change, or by a restart); boxes come and go through libudev; the app
// talks to the daemon over D-Bus (dbus.c). One PipeWire context for
// everything: one core, one RT data thread, every stream on it.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/latency-utils.h>
#include <spa/utils/result.h>

#include <libudev.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../engine/emusbk_engine.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_boxctl.h"   // EmuBoxReadFirmware
#include "../../hub/emusbk_hub.h"
#include "../transport/emusbk_transport_usbfs.h"
#include "../../engine/emusbk_settings.h"
#include "../../model/emusbk_model.h"
#include "ring.h"
#include "vaudio.h"
#include "dbus.h"
#include "rates.h"

#define HUBD_VERSION "0.6"

void EmusbkHubNudge(void);      // the hub's members unit; not in its header

#define HUBD_MAX_BOXES 16

typedef struct Box {
    int                present;          // a box in this slot (slots are never moved)
    EmusbkDeviceInfo   info;
    char               port[32];         // "3-5", from the instance id
    // The box's own firmware, "8.04 (19.11.07)", read ONCE when the box is
    // added: firmware cannot change while the device is plugged in, so it
    // is never polled. Empty when the read failed. engine/emusbk_fwinfo.h.
    char               firmware[32];
    int                rate_hz;
    int                channels;         // asked; the engines may answer 2
    int                quantum;          // frames per graph cycle
    int                prefer_1ms;       // HS-4 (1 ms) rather than HS-3 (0.5 ms)
    int                urbs;             // UrbsInFlight

    // ---- who holds each direction: the daemon's engine (a PipeWire
    //      device) or the hub (a mixer destination / a capture row). The
    //      hub asks by opening an engine, the transport refuses it while
    //      ours streams, and OnHandoverTimer yields; when the hub closes
    //      its engine the interface is free and ours returns.
    int                out_yielded;
    int                in_yielded;

    // ---- an engine that ENDED BY ITSELF (audit 2 LX2): its thread sets
    //      *_ended when EngineRun returns (reset before each start), and
    //      OnHandoverTimer reopens the direction (BoxReviveDirection);
    //      *_revive_wait paces a reopen that failed.
    volatile int       out_ended;
    volatile int       in_ended;
    int                out_revive_wait;
    int                in_revive_wait;

    // ---- a USB thread that OUTLIVED ITS JOIN (audit 2 LX1). Its packet
    //      callback still reads the rings and the node's stream, so the
    //      engine is leaked, BoxDown frees nothing, the slot is never
    //      reused (BoxAdd), and nothing opens on this box again
    //      (OnHandoverTimer, BoxRestart, the Up functions) until the daemon
    //      restarts.
    int                stuck;

    // ---- the per-device settings (Software\emusbk\Devices\<id>, what the
    //      settings page stores): the box controls as last sent to the
    //      wire (-1 = never), whether an engine setting changed since the
    //      open (applied by a restart), and the S/PDIF auto-sync state.
    int                ctl_hp_source;
    int                ctl_soft_limit;
    int                ctl_spdif_fmt;
    int                ctl_clock;
    int                settings_stale;
    unsigned           sync_rate;        // the detected S/PDIF rate seen last
    int                sync_stable;      // consecutive reads at that rate

    // ---- playback: the graph feeds the box; the box drives the graph
    struct pw_stream*  sink;
    struct spa_hook    sink_listener;
    Ring               ring_out;
    EmusbkEngine*      eng_out;
    EmuThread          th_out;
    int                out_channels;
    int                out_bpf;
    unsigned           since_trigger;    // frames consumed since the last cycle
    volatile int       sink_streaming;
    unsigned           underruns;        // packets the ring could not fill
    unsigned           overruns;         // cycles the ring could not take
    unsigned           cycles;

    // ---- capture: the box feeds the graph
    struct pw_stream*  source;
    struct spa_hook    source_listener;
    Ring               ring_in;
    EmusbkEngine*      eng_in;
    EmuThread          th_in;
    int                in_channels;
    int                in_bpf;
    unsigned           in_since_trigger; // frames captured since the last cycle
    volatile int       source_streaming;
    unsigned           in_cycles;
    unsigned           in_trig_busy;     // trigger refused (rc < 0)
    unsigned           in_not_driving;   // trigger skipped: not driving / not streaming
    unsigned long long in_frames;        // frames the capture engine reported
    unsigned           in_underruns;     // cycles with too little captured
    unsigned           in_overruns;      // packets the ring could not take
    unsigned           src_calls;        // source process() calls
} Box;

static struct pw_main_loop* g_loop;
static struct pw_context*   g_ctx;       // ONE context, one core: every stream on it
static struct pw_core*      g_core;
static Box   g_boxes[HUBD_MAX_BOXES];
static int   g_n_boxes;

#define HUBD_MAX_SLOTS 32
static Vaudio g_vaudio[HUBD_MAX_SLOTS];      // indexed by slot
static int    g_quantum  = 256;

// =====================================================================
// The virtual endpoints: the slot table, as the panel writes it
// =====================================================================

// The bus rate the mixer runs at, from the same setting the hub reads.
static int BusRate(void) {
    DWORD r = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, L"Software\\emusbk\\Mixer", L"Rate", &r) &&
        EmuRateId((int)r) >= 0) return (int)r;
    return 48000;
}

// One pass over VirtualSlots\<n>: a node for every virtual slot with a
// name, none for the rest. A renamed slot is a new endpoint (its ring
// is keyed by name, as on Windows).
static void ScanSlots(void) {
    int i;
    const int rate = BusRate();
    for (i = 0; i < HUBD_MAX_SLOTS; i++) {
        wchar_t key[80], name[80] = L"";
        DWORD kind = EMU_SLOT_VIRTUAL;
        Vaudio* v = &g_vaudio[i];
        swprintf(key, _countof(key), L"SOFTWARE\\emusbk\\VirtualSlots\\%d", i);
        EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"Name", name, _countof(name));
        EmuSettingsGetDword(EMU_SETTINGS_MACHINE, key, L"Kind", &kind);
        if (name[0] && kind == EMU_SLOT_VIRTUAL) {
            if (v->alive && (wcscmp(v->name, name) != 0 || v->rate_hz != rate)) { VaudioInDown(v); VaudioDown(v); }
            if (!v->alive && VaudioUp(v, g_core, name, i, rate, g_quantum)) {
                VaudioInUp(v, g_core);
            }
            if (v->alive) { VaudioInTick(v); VaudioTick(v); }
        } else if (v->alive) {
            fprintf(stderr, "hubd: %ls: slot %d gone\n", v->name, i);
            VaudioInDown(v);
            VaudioDown(v);
        }
    }
}

// The box a hw_ key names (vaudio.h): the direct route's target.
const EmusbkDeviceInfo* HubdDeviceByKey(const wchar_t* hw_key) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        wchar_t key[32];
        if (!g_boxes[i].present) continue;
        swprintf(key, _countof(key), EMUSBK_HW_KEY_FMT_W, EmuFnv1aHashW(g_boxes[i].info.instance_id));
        if (_wcsicmp(key, hw_key) == 0) return &g_boxes[i].info;
    }
    return NULL;
}

static void BoxCheckEngineSettings(Box* b);
static void BoxApplyControls(Box* b, int force);
static void BoxSpdifAutoSync(Box* b);

static void OnSlotTimer(void* data, uint64_t expirations) {
    int i;
    (void)data; (void)expirations;
    ScanSlots();
    for (i = 0; i < g_n_boxes; i++) {
        if (!g_boxes[i].present) continue;
        BoxCheckEngineSettings(&g_boxes[i]);
        BoxApplyControls(&g_boxes[i], 0);
        BoxSpdifAutoSync(&g_boxes[i]);
    }
}

// =====================================================================
// The engine callbacks (USB threads)
// =====================================================================

static int OutPacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    Box* b = (Box*)user;
    const size_t got = RingRead(&b->ring_out, buf, bytes);
    if (got < bytes) {
        memset(buf + got, 0, bytes - got);
        b->underruns++;
    }
    b->since_trigger += frames;
    if (b->since_trigger >= (unsigned)b->quantum) {
        b->since_trigger -= (unsigned)b->quantum;
        if (b->sink_streaming && pw_stream_is_driving(b->sink)) {
            pw_stream_trigger_process(b->sink);
            b->cycles++;
        }
    }
    return 0;
}

static int InPacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    Box* b = (Box*)user;
    const size_t want = (size_t)frames * (size_t)b->in_bpf;
    const size_t n = want < bytes ? want : bytes;
    if (RingWrite(&b->ring_in, buf, n) < n) b->in_overruns++;
    // The capture node drives itself from the captured frames, as the
    // playback node does from the consumed ones: each direction is its
    // own driver, both on the box's clock, so a client capturing from a
    // box whose sink has nothing linked still gets every cycle. When a
    // duplex client links both, PipeWire folds one under the other.
    b->in_since_trigger += frames;
    b->in_frames += frames;
    if (b->in_since_trigger >= (unsigned)b->quantum) {
        b->in_since_trigger -= (unsigned)b->quantum;
        if (b->source_streaming && pw_stream_is_driving(b->source)) {
            if (pw_stream_trigger_process(b->source) < 0) b->in_trig_busy++;
            b->in_cycles++;
        } else {
            b->in_not_driving++;
        }
    }
    return 0;
}

static EMU_THREAD_PROC(OutThread) {
    Box* b = (Box*)arg;
    EngineRun(b->eng_out, EMUSBK_ENGINE_RUN_FOREVER);
    b->out_ended = 1;          // stopped or died: OnHandoverTimer tells which
    return NULL;
}
static EMU_THREAD_PROC(InThread) {
    Box* b = (Box*)arg;
    EngineRun(b->eng_in, EMUSBK_ENGINE_RUN_FOREVER);
    b->in_ended = 1;
    return NULL;
}

// =====================================================================
// The stream callbacks (PipeWire's data thread)
// =====================================================================

static void SinkProcess(void* data) {
    Box* b = (Box*)data;
    struct pw_buffer* pb = pw_stream_dequeue_buffer(b->sink);
    struct spa_data* d;
    if (!pb) return;
    d = &pb->buffer->datas[0];
    if (d->data && d->chunk->size) {
        const unsigned char* src = (const unsigned char*)d->data + d->chunk->offset;
        const size_t n = d->chunk->size;
        if (RingWrite(&b->ring_out, src, n) < n) b->overruns++;
    }
    pw_stream_queue_buffer(b->sink, pb);
}

static void SourceProcess(void* data) {
    Box* b = (Box*)data;
    struct pw_buffer* pb = pw_stream_dequeue_buffer(b->source);
    struct spa_data* d;
    size_t want, got;
    if (!pb) return;
    d = &pb->buffer->datas[0];
    if (!d->data) { pw_stream_queue_buffer(b->source, pb); return; }
    want = (pb->requested ? (size_t)pb->requested : (size_t)b->quantum) * (size_t)b->in_bpf;
    b->src_calls++;
    if (want > d->maxsize) want = d->maxsize;
    got = RingRead(&b->ring_in, (unsigned char*)d->data, want);
    if (got < want) {
        memset((unsigned char*)d->data + got, 0, want - got);
        b->in_underruns++;
    }
    d->chunk->offset = 0;
    d->chunk->stride = b->in_bpf;
    d->chunk->size   = (uint32_t)want;
    pw_stream_queue_buffer(b->source, pb);
}

static void SinkStateChanged(void* data, enum pw_stream_state old, enum pw_stream_state state, const char* error) {
    Box* b = (Box*)data;
    (void)old;
    b->sink_streaming = (state == PW_STREAM_STATE_STREAMING);
    fprintf(stderr, "hubd: %s playback: %s%s%s\n", b->info.family_name,
            pw_stream_state_as_string(state), error ? " - " : "", error ? error : "");
}
static void SourceStateChanged(void* data, enum pw_stream_state old, enum pw_stream_state state, const char* error) {
    Box* b = (Box*)data;
    (void)old;
    b->source_streaming = (state == PW_STREAM_STATE_STREAMING);
    fprintf(stderr, "hubd: %s capture: %s%s%s\n", b->info.family_name,
            pw_stream_state_as_string(state), error ? " - " : "", error ? error : "");
}

static const struct pw_stream_events kSinkEvents = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = SinkStateChanged,
    .process       = SinkProcess,
};
static const struct pw_stream_events kSourceEvents = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = SourceStateChanged,
    .process       = SourceProcess,
};

// =====================================================================
// Bringing a box up
// =====================================================================

static const char* PositionsFor(int channels) {
    return channels == 4 ? "FL,FR,AUX0,AUX1" : "FL,FR";
}

static struct pw_properties* NodeProps(const Box* b, int playback, int channels) {
    char name[96], desc[128], group[48], latency[32], rate[32];
    snprintf(name,    sizeof(name),    "emusbk.%s.%s", b->port, playback ? "playback" : "capture");
    snprintf(desc,    sizeof(desc),    "E-MU %s (%s)", b->info.family_name, b->port);
    snprintf(group,   sizeof(group),   "emusbk-%s-%s", b->port, playback ? "playback" : "capture");
    snprintf(latency, sizeof(latency), "%d/%d", b->quantum, b->rate_hz);
    snprintf(rate,    sizeof(rate),    "1/%d", b->rate_hz);
    return pw_properties_new(
        PW_KEY_MEDIA_CLASS,       playback ? "Audio/Sink" : "Audio/Source",
        PW_KEY_NODE_NAME,         name,
        PW_KEY_NODE_DESCRIPTION,  desc,
        PW_KEY_NODE_NICK,         b->info.family_name,
        PW_KEY_NODE_GROUP,        group,
        PW_KEY_NODE_LATENCY,      latency,
        PW_KEY_NODE_RATE,         rate,
        PW_KEY_NODE_VIRTUAL,      "false",
        PW_KEY_DEVICE_API,        "emusbk",
        PW_KEY_DEVICE_ICON_NAME,  "audio-card",
        PW_KEY_AUDIO_CHANNELS,    channels == 4 ? "4" : "2",
        "audio.position",         PositionsFor(channels),
        // The box is the clock, and each direction is its own driver on
        // it (measured 2026-09-13: a capture node that merely FOLLOWED the
        // playback node lost 60 % of its cycles whenever the playback node
        // had nothing linked). Both run whether or not anything is linked;
        // playback wins the election when a duplex client joins them.
        PW_KEY_NODE_ALWAYS_PROCESS, "true",
        PW_KEY_PRIORITY_DRIVER,     playback ? "2000" : "1900",
        NULL);
}

static struct pw_stream* MakeStream(Box* b, int playback, int channels) {
    struct pw_properties* props = NodeProps(b, playback, channels);
    struct pw_stream* s;
    uint8_t buffer[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod* params[1];
    struct spa_audio_info_raw ai;
    enum pw_stream_flags flags = PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS;
    char q[16];
    if (!props) return NULL;
    snprintf(q, sizeof(q), "%d", b->quantum);
    pw_properties_set(props, PW_KEY_NODE_FORCE_QUANTUM, q);
    s = pw_stream_new(g_core, playback ? "emusbk playback" : "emusbk capture", props);
    if (!s) return NULL;
    pw_stream_add_listener(s, playback ? &b->sink_listener : &b->source_listener,
                           playback ? &kSinkEvents : &kSourceEvents, b);

    memset(&ai, 0, sizeof(ai));
    ai.format   = SPA_AUDIO_FORMAT_S24_LE;
    ai.rate     = (uint32_t)b->rate_hz;
    ai.channels = (uint32_t)channels;
    ai.position[0] = SPA_AUDIO_CHANNEL_FL;
    ai.position[1] = SPA_AUDIO_CHANNEL_FR;
    if (channels == 4) { ai.position[2] = SPA_AUDIO_CHANNEL_AUX0; ai.position[3] = SPA_AUDIO_CHANNEL_AUX1; }
    params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &ai);

    flags |= PW_STREAM_FLAG_DRIVER;
    {
        const int rc = pw_stream_connect(s, playback ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT,
                                         PW_ID_ANY, flags, params, 1);
        if (rc < 0) {
        fprintf(stderr, "hubd: %s: pw_stream_connect failed: %s\n", b->info.family_name, spa_strerror(rc));
        pw_stream_destroy(s);
        return NULL;
        }
    }
    return s;
}

static EmusbkEngine* OpenEngine(Box* b, int iface, int channels, int* got_channels) {
    EmusbkEngineCfg cfg;
    EmusbkEngineInfo info;
    EmusbkEngine* e;
    unsigned char alt = 0;
    int rate_id = 0;
    // The setting, plus the contract's per-model rule (EmuHs3StallsCapture:
    // the 0204 at a fractional rate must not PLAY on a 0.5 ms alt; its
    // capture stays on the setting - both on 1 ms gives paired IN errors).
    const int ch = EmuPickAlt(b->rate_hz, channels,
                              b->prefer_1ms || (iface == 1 && EmuHs3StallsCapture(b->info.pid, b->rate_hz)),
                              &alt, &rate_id);
    memset(&cfg, 0, sizeof(cfg));
    cfg.iface           = (unsigned char)iface;
    cfg.alt             = alt;
    cfg.rate_id         = rate_id;
    cfg.urbs_in_flight  = b->urbs;
    cfg.pkt_offset_adj  = -1;
    cfg.expect_channels = ch;
    e = EngineOpenByPath(&cfg, b->info.interface_path,
                         iface == 1 ? OutPacketCb : InPacketCb, b);
    if (!e) return NULL;
    EngineGetInfo(e, &info);
    *got_channels = info.channels;
    return e;
}

// Open a direction's engine and start its USB thread. The stream stays;
// its ring is emptied and, for playback, primed again.
// A join that timed out (audit 2 LX1): EngineClose would free the buffers
// the thread is still in, and it used to run regardless. Leak the engine,
// and mark the box so nothing is freed or reopened under the thread.
static void BoxThreadStuck(Box* b, EmusbkEngine** eng, const char* what) {
    fprintf(stderr, "hubd: %s %s: the USB thread did not stop; leaving it its engine, "
                    "buffers and node until the daemon restarts\n",
            b->info.family_name, what);
    *eng = NULL;               // deliberately leaked
    b->stuck = 1;
}

static int BoxOutEngineUp(Box* b) {
    int ch = 0;
    if (b->stuck) return 0;
    b->eng_out = OpenEngine(b, 1, b->channels, &ch);
    if (!b->eng_out) return 0;
    atomic_store(&b->ring_out.head, 0); atomic_store(&b->ring_out.tail, 0);
    RingWriteZero(&b->ring_out, (size_t)b->quantum * (size_t)b->out_bpf);
    b->since_trigger = 0;
    b->out_ended = 0;
    if (!EmuThreadStart(&b->th_out, OutThread, b)) { EngineClose(b->eng_out); b->eng_out = NULL; return 0; }
    return 1;
}
static void BoxOutEngineDown(Box* b) {
    if (b->stuck && !b->eng_out) return;     // already given up on (BoxThreadStuck)
    if (b->eng_out) EngineRequestStop(b->eng_out);
    if (EmuThreadValid(&b->th_out)) {
        if (!EmuThreadJoin(&b->th_out, 3000)) { BoxThreadStuck(b, &b->eng_out, "playback"); return; }
        EmuThreadClose(&b->th_out);
    }
    if (b->eng_out) { EngineClose(b->eng_out); b->eng_out = NULL; }
}
static int BoxInEngineUp(Box* b) {
    int ch = 0;
    if (b->stuck) return 0;
    b->eng_in = OpenEngine(b, 2, b->in_channels, &ch);
    if (!b->eng_in) return 0;
    atomic_store(&b->ring_in.head, 0); atomic_store(&b->ring_in.tail, 0);
    b->in_since_trigger = 0;
    b->in_ended = 0;
    if (!EmuThreadStart(&b->th_in, InThread, b)) { EngineClose(b->eng_in); b->eng_in = NULL; return 0; }
    return 1;
}
static void BoxInEngineDown(Box* b) {
    if (b->stuck && !b->eng_in) return;      // already given up on (BoxThreadStuck)
    if (b->eng_in) EngineRequestStop(b->eng_in);
    if (EmuThreadValid(&b->th_in)) {
        if (!EmuThreadJoin(&b->th_in, 3000)) { BoxThreadStuck(b, &b->eng_in, "capture"); return; }
        EmuThreadClose(&b->th_in);
    }
    if (b->eng_in) { EngineClose(b->eng_in); b->eng_in = NULL; }
}

// =====================================================================
// The per-device settings
// =====================================================================

// What the command line pinned (-1 = not given: the store decides).
static struct { int rate, buffer, channels, poll_us, urbs; } g_cli = { -1, -1, -1, -1, -1 };

static void DeviceKeyPath(const Box* b, wchar_t* out, size_t cch) {
    wchar_t safe[128];
    SanitiseInstanceForKey(b->info.instance_id, safe, _countof(safe));
    swprintf(out, cch, L"Software\\emusbk\\Devices\\%ls", safe);
}

// The engine settings, as the DLL's constructor loads them: the rate
// and the channel mode pick the alt, the buffer is the box's quantum,
// URBs and the poll mode go into the engine config.
static void BoxReadEngineSettings(const Box* b, int* rate, int* quantum, int* channels, int* prefer_1ms, int* urbs) {
    const wchar_t* id = b->info.instance_id;
    DWORD v = 0;
    *rate = g_cli.rate;
    if (*rate <= 0) { *rate = 48000; if (ReadDeviceDword(id, L"SampleRate", &v) && EmuRateId((int)v) >= 0) *rate = (int)v; }
    *quantum = g_cli.buffer;
    if (*quantum <= 0) { *quantum = 256; if (ReadDeviceDword(id, L"PreferredBufferFrames", &v) && v >= 16 && v <= 8192) *quantum = (int)v; }
    *channels = g_cli.channels;
    if (*channels <= 0) { *channels = 2; if (ReadDeviceDword(id, L"OutputChannels", &v) && (v == 2 || v == 4)) *channels = (int)v; }
    *prefer_1ms = g_cli.poll_us < 0 ? -1 : (g_cli.poll_us >= 1000);
    if (*prefer_1ms < 0) { *prefer_1ms = 0; if (ReadDeviceDword(id, L"UsbPollModeUs", &v)) *prefer_1ms = (v >= 1000); }
    *urbs = g_cli.urbs;
    if (*urbs <= 0) { *urbs = 8; if (ReadDeviceDword(id, L"UrbsInFlight", &v) && v >= 2 && v <= 32) *urbs = (int)v; }
}

// The box-control keys with their defaults, per model, as the DLL's
// constructor writes them (the model's EnsureDeviceKey does the engine
// settings): the app's device page shows every value from the first run.
static void BoxEnsureControlKeys(const Box* b) {
    wchar_t key[200];
    DWORD v;
    DeviceKeyPath(b, key, _countof(key));
    if (b->info.pid == 0x3F19) {
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"HeadphoneSource", &v)) EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"HeadphoneSource", 0);
    }
    if (b->info.pid == 0x3F04) {
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"ClockSource",   &v)) EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"ClockSource",   0);
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"AutoSyncSpdif", &v)) EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"AutoSyncSpdif", 1);
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"SpdifFormat",   &v)) EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"SpdifFormat",   0);
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"SoftLimit",     &v)) EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"SoftLimit",     0);
    }
}

static void BoxLoadEngineSettings(Box* b) {
    BoxReadEngineSettings(b, &b->rate_hz, &b->quantum, &b->channels, &b->prefer_1ms, &b->urbs);
    b->settings_stale = 0;
}

// An engine setting changed in the store since the open? Once, and
// then a restart applies it - changing a running box's rate or buffer
// restarts its stream, which is also what a DAW sees on Windows.
static void BoxCheckEngineSettings(Box* b) {
    int rate, quantum, channels, prefer_1ms, urbs;
    BoxReadEngineSettings(b, &rate, &quantum, &channels, &prefer_1ms, &urbs);
    const int stale = rate != b->rate_hz || quantum != b->quantum || channels != b->channels ||
                      prefer_1ms != b->prefer_1ms || urbs != b->urbs;
    if (stale && !b->settings_stale) {
        fprintf(stderr, "hubd: %s: engine settings changed (%d Hz, %d frames, %d ch, %s, %d URBs): restart the box to apply\n",
                b->info.family_name, rate, quantum, channels, prefer_1ms ? "1 ms" : "0.5 ms", urbs);
    }
    b->settings_stale = stale;
}

// The S/PDIF input: the detected rate (EU 14 sel 0x01, uint32 LE Hz)
// and the PLL lock bit (sel 0x03 byte 0). 0404 only.
static int SpdifRead(const Box* b, unsigned* rate_hz, int* locked) {
    unsigned char r[4] = {0}, l[4] = {0};
    if (EngineGetExtensionUnit(b->info.interface_path, 14, 0x01, r, 4) != 0) return 0;
    *rate_hz = (unsigned)r[0] | ((unsigned)r[1] << 8) | ((unsigned)r[2] << 16) | ((unsigned)r[3] << 24);
    *locked = (EngineGetExtensionUnit(b->info.interface_path, 14, 0x03, l, 4) == 0) && (l[0] & 1);
    return 1;
}

// The box controls, on the wire as the DLL pushes them: at open (force)
// and whenever the store's value differs from what was last sent. The
// same units, selectors, lengths and values as emusbk_asio.cpp - the
// length is part of the address on this hardware.
static void BoxApplyControls(Box* b, int force) {
    const wchar_t* id   = b->info.instance_id;
    const wchar_t* path = b->info.interface_path;
    DWORD v = 0;
    int want;
    if (b->info.pid == 0x3F19) {                       // 0204: the headphone source
        want = (ReadDeviceDword(id, L"HeadphoneSource", &v) && v) ? 1 : 0;
        if (force || want != b->ctl_hp_source) {
            const unsigned char payload[2] = { 0x01, (unsigned char)(want ? 0x02 : 0x01) };
            if (EngineSetExtensionUnit(path, 14, 0x04, payload, 2) == 0) {
                b->ctl_hp_source = want;
                fprintf(stderr, "hubd: %s: headphone source -> %s\n", b->info.family_name, want ? "Aux 3/4" : "Main Out 1/2");
            }
        }
    }
    if (b->info.pid == 0x3F04) {                       // 0404: limiter, S/PDIF format, sync source
        want = (ReadDeviceDword(id, L"SoftLimit", &v) && v) ? 1 : 0;
        if (force || want != b->ctl_soft_limit) {
            const unsigned char on = (unsigned char)want;
            if (EngineSetExtensionUnit(path, 15, 0x03, &on, 1) == 0) {
                b->ctl_soft_limit = want;
                fprintf(stderr, "hubd: %s: soft limiter -> %s\n", b->info.family_name, want ? "on" : "off");
            }
        }
        want = (ReadDeviceDword(id, L"SpdifFormat", &v) && v) ? 1 : 0;
        if (force || want != b->ctl_spdif_fmt) {
            const unsigned char fmt = want ? 0x03u : 0x01u;    // AES PRO is THREE
            if (EngineSetExtensionUnit(path, 14, 0x05, &fmt, 1) == 0) {
                b->ctl_spdif_fmt = want;
                fprintf(stderr, "hubd: %s: S/PDIF format -> %s\n", b->info.family_name, want ? "AES PRO" : "S/PDIF");
            }
        }
        want = (ReadDeviceDword(id, L"ClockSource", &v) && v) ? 1 : 0;
        if (force || want != b->ctl_clock) {
            unsigned rate = 0; int locked = 0;
            if (want && !(SpdifRead(b, &rate, &locked) && rate != 0)) {
                // No signal: stay Internal, and say so in the store, as the DLL does.
                wchar_t key[200];
                DeviceKeyPath(b, key, _countof(key));
                fprintf(stderr, "hubd: %s: refusing External clock: no S/PDIF signal - staying Internal\n", b->info.family_name);
                EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"ClockSource", 0);
                want = 0;
            }
            {
                const unsigned char src = (unsigned char)want;
                if (EngineSetExtensionUnit(path, 13, 0x02, &src, 1) == 0) {
                    b->ctl_clock = want;
                    fprintf(stderr, "hubd: %s: sync source -> %s\n", b->info.family_name, want ? "External" : "Internal");
                }
            }
        }
    }
}

static int BoxRestart(Box* b);

// S/PDIF auto-sync (0404, External clock, AutoSyncSpdif on): when the
// input carries a rate the box is not running at and the PLL is not
// locked, and that rate has been stable for three reads, the box
// restarts at it - the SpdifWatcher's rule, 750 ms apart. Unverified
// on Linux until an 0404 is on this machine.
static void BoxSpdifAutoSync(Box* b) {
    DWORD v = 0;
    unsigned rate = 0; int locked = 0;
    if (b->info.pid != 0x3F04 || b->ctl_clock != 1) return;
    if (!(ReadDeviceDword(b->info.instance_id, L"AutoSyncSpdif", &v) && v)) return;
    if (b->out_yielded || b->in_yielded) return;
    if (!SpdifRead(b, &rate, &locked) || rate == 0 || locked || EmuRateId((int)rate) < 0) { b->sync_stable = 0; return; }
    if (rate == b->sync_rate) b->sync_stable++; else { b->sync_rate = rate; b->sync_stable = 1; }
    if (b->sync_stable >= 3 && (int)rate != b->rate_hz) {
        wchar_t key[200];
        DeviceKeyPath(b, key, _countof(key));
        fprintf(stderr, "hubd: %s: S/PDIF auto-sync: input at %u Hz, box at %d Hz - restarting\n", b->info.family_name, rate, b->rate_hz);
        EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"SampleRate", (DWORD)rate);
        b->sync_stable = 0;
        BoxRestart(b);
    }
}

static int BoxUp(Box* b) {
    const char* col;
    // The instance id is "usb:<port>:<vid>:<pid>"; the port names the node.
    {
        char inst[128];
        EmuWideToAscii(b->info.instance_id, inst, sizeof(inst));
        col = strchr(inst, ':');
        snprintf(b->port, sizeof(b->port), "%.31s", col ? col + 1 : inst);
        col = strchr(b->port, ':');
        if (col) b->port[col - b->port] = 0;
    }

    // Playback first: the engine, then the driver node.
    b->eng_out = OpenEngine(b, 1, b->channels, &b->out_channels);
    if (!b->eng_out) {
        fprintf(stderr, "hubd: %s: playback engine failed to open\n", b->info.family_name);
        return 0;
    }
    b->out_bpf = b->out_channels * 3;
    if (!RingInit(&b->ring_out, (size_t)b->quantum * 4 * (size_t)b->out_bpf)) return 0;
    RingWriteZero(&b->ring_out, (size_t)b->quantum * (size_t)b->out_bpf);   // one quantum of headroom
    b->sink = MakeStream(b, 1, b->out_channels);
    if (!b->sink) return 0;

    // Capture: four channels if the box has them, else two.
    b->eng_in = OpenEngine(b, 2, b->channels, &b->in_channels);
    if (!b->eng_in && b->channels == 4) b->eng_in = OpenEngine(b, 2, 2, &b->in_channels);
    if (b->eng_in) {
        b->in_bpf = b->in_channels * 3;
        if (!RingInit(&b->ring_in, (size_t)b->quantum * 4 * (size_t)b->in_bpf)) return 0;
        b->source = MakeStream(b, 0, b->in_channels);
    } else {
        fprintf(stderr, "hubd: %s: no capture engine (playback only)\n", b->info.family_name);
    }

    b->out_ended = 0;
    b->in_ended  = 0;
    b->out_revive_wait = 0;
    b->in_revive_wait  = 0;
    if (!EmuThreadStart(&b->th_out, OutThread, b)) return 0;
    if (b->eng_in && !EmuThreadStart(&b->th_in, InThread, b)) return 0;
    b->out_yielded = 0;
    b->in_yielded  = 0;
    fprintf(stderr, "hubd: %s (%s) up: %d Hz, %d out / %d in channels, quantum %d, %s, %d URBs\n",
            b->info.family_name, b->port, b->rate_hz, b->out_channels, b->in_channels,
            b->quantum, b->prefer_1ms ? "1 ms" : "0.5 ms", b->urbs);
    return 1;
}

static void BoxDown(Box* b) {
    BoxOutEngineDown(b);
    BoxInEngineDown(b);
    // A thread that did not stop still reads the rings and the streams
    // (audit 2 LX1): they stay, the slot with them (see Box.stuck).
    if (b->stuck) return;
    if (b->sink)   { pw_stream_destroy(b->sink);   b->sink = NULL; }
    if (b->source) { pw_stream_destroy(b->source); b->source = NULL; }
    RingFree(&b->ring_out);
    RingFree(&b->ring_in);
}

// Everything down, the settings read again, everything up: a short gap
// in the audio, the DAW-reopens-the-device moment of Windows. Not while
// a direction is with another client - its engine would not open.
static int BoxRestart(Box* b) {
    if (b->stuck) return 0;                    // see Box.stuck (audit 2 LX1)
    if (b->out_yielded || b->in_yielded) {
        fprintf(stderr, "hubd: %s: restart deferred, a direction is with another client\n", b->info.family_name);
        return 0;
    }
    fprintf(stderr, "hubd: %s: restarting\n", b->info.family_name);
    BoxDown(b);
    BoxLoadEngineSettings(b);
    if (!BoxUp(b)) { BoxDown(b); fprintf(stderr, "hubd: %s: did not come back\n", b->info.family_name); return 0; }
    BoxApplyControls(b, 1);
    return 1;
}

// The handover, one direction. Contended = the hub was refused within
// the last two seconds (it retries every 500 ms); free = nobody holds
// the interface and nobody has asked for three seconds.
static void HandoverDirection(Box* b, int iface, int* yielded, struct pw_stream* stream,
                              EmusbkEngine** eng, int (*up)(Box*), void (*down)(Box*),
                              const char* what) {
    const int contended = EmuUsbfsIfaceContended(b->info.interface_path, (unsigned)iface, 2000);
    if (!*yielded) {
        if (contended && *eng) {
            fprintf(stderr, "hubd: %s %s: yielded to another client\n", b->info.family_name, what);
            if (stream) pw_stream_set_active(stream, false);
            down(b);
            *yielded = 1;
        }
    } else {
        const int owned = EmuUsbfsIfaceOwned(b->info.interface_path, (unsigned)iface);
        if (!owned && !EmuUsbfsIfaceContended(b->info.interface_path, (unsigned)iface, 3000)) {
            if (up(b)) {
                if (stream) pw_stream_set_active(stream, true);
                *yielded = 0;
                fprintf(stderr, "hubd: %s %s: back from the other client\n", b->info.family_name, what);
            }
        }
    }
}

// AN ENGINE THAT ENDED BY ITSELF is reopened (audit 2 LX2; the Windows
// bridge's BA1). The engine ends on its own when the pipeline dies (a
// burst of URB errors) or the device goes and comes back faster than a
// rescan can see - a box still listed, so Rescan has nothing to do. Nothing
// looked: the direction kept an engine that no longer ran, and its node
// stayed up and silent until the daemon was restarted.
//
// Down (the thread has ended, so the join returns at once), then up again
// in the same tick; a box not ready yet is tried again about once a second
// (four 250 ms ticks), its node inactive meanwhile, as while yielded. A
// YIELDED direction is the hub's and is left to HandoverDirection, and a
// box with no capture engine at all has no source and nothing to revive.
static void BoxReviveDirection(Box* b, int yielded, struct pw_stream* stream,
                               EmusbkEngine** eng, volatile int* ended, int* wait,
                               int (*up)(Box*), void (*down)(Box*), const char* what) {
    if (yielded || !stream) return;
    if (*eng) {
        const int lost = EngineDeviceLost(*eng);
        if (!lost && !*ended) return;
        fprintf(stderr, "hubd: %s %s: engine ended (%s); reopening\n",
                b->info.family_name, what, lost ? "device lost" : "thread exited");
        pw_stream_set_active(stream, false);
        down(b);
        *wait = 0;
    }
    if (*wait > 0) { (*wait)--; return; }
    if (up(b)) {
        pw_stream_set_active(stream, true);
        fprintf(stderr, "hubd: %s %s: reopened\n", b->info.family_name, what);
    } else {
        *wait = 3;              // this tick + three = about a second
    }
}

static void OnHandoverTimer(void* data, uint64_t expirations) {
    int i;
    (void)data; (void)expirations;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        if (!b->present || b->stuck) continue;   // a stuck box opens nothing (audit 2 LX1)
        BoxReviveDirection(b, b->out_yielded, b->sink, &b->eng_out, &b->out_ended,
                           &b->out_revive_wait, BoxOutEngineUp, BoxOutEngineDown, "playback");
        BoxReviveDirection(b, b->in_yielded, b->source, &b->eng_in, &b->in_ended,
                           &b->in_revive_wait, BoxInEngineUp, BoxInEngineDown, "capture");
        HandoverDirection(b, 1, &b->out_yielded, b->sink, &b->eng_out, BoxOutEngineUp, BoxOutEngineDown, "playback");
        if (b->source || b->in_yielded) {
            HandoverDirection(b, 2, &b->in_yielded, b->source, &b->eng_in, BoxInEngineUp, BoxInEngineDown, "capture");
        }
    }
}

// =====================================================================
// Housekeeping
// =====================================================================

static void OnQuit(void* data, int signal_number) {
    (void)data; (void)signal_number;
    pw_main_loop_quit(g_loop);
}

// SIGHUP: apply changed engine settings, box by box (the D-Bus restart
// call does the same for one box).
static void OnRestart(void* data, int signal_number) {
    int i;
    (void)data; (void)signal_number;
    for (i = 0; i < g_n_boxes; i++) if (g_boxes[i].present && g_boxes[i].settings_stale) BoxRestart(&g_boxes[i]);
}

static void OnStatsTimer(void* data, uint64_t expirations) {
    int i;
    EmusbkHubStatus hs;
    for (i = 0; i < HUBD_MAX_SLOTS; i++) {
        const Vaudio* v = &g_vaudio[i];
        if (!v->alive) continue;
        fprintf(stderr, "hubd: %-12ls out: streaming=%d cycles=%u frames=%llu | in: src=%ls cycles=%u silence=%u starves=%u | direct: %ls cycles=%u under=%u over=%u\n",
                v->name, v->streaming, v->cycles, v->frames,
                v->src_name[0] ? v->src_name : L"-", v->in_cycles, v->in_silence, v->in_starves,
                v->direct_eng ? v->direct_key : L"-", v->direct_cycles, v->direct_underruns, v->direct_overruns);
    }
    (void)data; (void)expirations;
    memset(&hs, 0, sizeof(hs));
    hs.struct_size = sizeof(hs);
    if (EmusbkHubGetStatus(&hs) == 0) {
        fprintf(stderr, "hubd: hub running=%d mixer_active=%d dest_kind=%d dest=%ls key=%ls "
                        "members=%d live=%d streaming=%d bus=%d Hz pump=%d/%d captures=%d/%d dests=%d/%d\n",
                hs.running, hs.mixer_active, hs.dest_kind, hs.dest_name, hs.dest_hw_key,
                hs.n_members, hs.n_live_members, hs.n_streaming_members, hs.bus_rate_hz,
                hs.pump_running, hs.pump_state, hs.n_capture_routes, hs.n_capture_active,
                hs.n_dests, hs.n_dests_running);
    }
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        EmusbkEngineStats so, si;
        if (!b->present) continue;
        memset(&so, 0, sizeof(so)); memset(&si, 0, sizeof(si));
        if (b->eng_out) EngineGetStats(b->eng_out, &so);
        if (b->eng_in)  EngineGetStats(b->eng_in,  &si);
        fprintf(stderr, "hubd: %-12s cycles=%u out: ring=%zu/%zu under=%u over=%u urb_err=%u fb_bad=%u | "
                        "in: cycles=%u ring=%zu under=%u over=%u urb_err=%u hdr_bad=%u src_calls=%u trig_busy=%u not_driving=%u in_frames=%llu urbs=%u\n",
                b->info.family_name, b->cycles,
                RingUsed(&b->ring_out) / (size_t)(b->out_bpf ? b->out_bpf : 1),
                (size_t)b->quantum * 3,
                b->underruns, b->overruns, so.data_urbs_errored, so.fb_packets_invalid,
                b->in_cycles, b->in_bpf ? RingUsed(&b->ring_in) / (size_t)b->in_bpf : 0,
                b->in_underruns, b->in_overruns, si.data_urbs_errored, si.in_hdr_bad,
                b->src_calls, b->in_trig_busy, b->in_not_driving, b->in_frames, si.data_urbs_completed);
    }
}

// =====================================================================
// Boxes coming and going (libudev), and what D-Bus asks of the boxes
// =====================================================================

static struct udev*         g_udev;
static struct udev_monitor* g_udev_mon;
static struct spa_source*   g_udev_io;
static struct spa_source*   g_rescan;

// A box into a free slot: its device key with the defaults, its
// settings, its engines and nodes, its controls on the wire.
static int BoxAdd(const EmusbkDeviceInfo* info) {
    int i;
    Box* b = NULL;
    // Never a stuck slot: its thread still uses it (audit 2 LX1).
    for (i = 0; i < g_n_boxes; i++) if (!g_boxes[i].present && !g_boxes[i].stuck) { b = &g_boxes[i]; break; }
    if (!b) {
        if (g_n_boxes >= HUBD_MAX_BOXES) return 0;
        b = &g_boxes[g_n_boxes++];
    }
    memset(b, 0, sizeof(*b));
    b->info = *info;
    b->ctl_hp_source = b->ctl_soft_limit = b->ctl_spdif_fmt = b->ctl_clock = -1;
    // The device key with its defaults, as the panel materialises it,
    // so the app's device page has every value from the first run.
    EnsureDeviceKey(b->info.instance_id, b->info.family_name);
    BoxEnsureControlKeys(b);
    BoxLoadEngineSettings(b);
    if (!BoxUp(b)) { BoxDown(b); return 0; }
    // Once, here: the device is known good and nothing streams on it yet.
    // A failed read leaves firmware empty and the app shows nothing rather
    // than a wrong number - this is information, never a gate.
    {
        EmuFirmwareInfo fw;
        if (EmuBoxReadFirmware(b->info.interface_path, &fw) == 0) {
            if (fw.date_raw)
                snprintf(b->firmware, sizeof(b->firmware), "%d.%02d (%02d.%02d.%02d)",
                         fw.major, fw.minor, fw.day, fw.month, fw.year % 100);
            else
                snprintf(b->firmware, sizeof(b->firmware), "%d.%02d", fw.major, fw.minor);
        }
    }
    b->present = 1;
    BoxApplyControls(b, 1);
    return 1;
}

// Enumerate, and reconcile with what runs: a box no longer there goes
// down (its engines already died with the device), a new one comes up.
// The hub is nudged so a destination that was absent is retried now,
// and the bus tells the app.
static void Rescan(void) {
    EmusbkDeviceInfo devs[HUBD_MAX_BOXES];
    int n = HUBD_MAX_BOXES, i, j, changed = 0;
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        int found = 0;
        if (!b->present) continue;
        for (j = 0; j < n; j++) if (wcscmp(devs[j].instance_id, b->info.instance_id) == 0) { found = 1; break; }
        if (!found) {
            fprintf(stderr, "hubd: %s (%s) gone\n", b->info.family_name, b->port);
            BoxDown(b);
            b->present = 0;
            changed = 1;
        }
    }
    for (j = 0; j < n; j++) {
        int have = 0;
        for (i = 0; i < g_n_boxes; i++) {
            if (g_boxes[i].present && wcscmp(g_boxes[i].info.instance_id, devs[j].instance_id) == 0) { have = 1; break; }
        }
        if (!have) {
            if (BoxAdd(&devs[j])) changed = 1;
            else fprintf(stderr, "hubd: %s: did not come up\n", devs[j].family_name);
        }
    }
    if (changed) {
        EmusbkHubNudge();
        HubdDbusEmitBoxesChanged();
    }
}

static void OnRescanTimer(void* data, uint64_t expirations) {
    struct timespec off = { 0, 0 };
    (void)data; (void)expirations;
    pw_loop_update_timer(pw_main_loop_get_loop(g_loop), g_rescan, &off, &off, false);   // one-shot
    Rescan();
}

// Any USB device event arms one rescan half a second later: a box
// enumerates in several steps and udev's uaccess ACL is applied by then.
static void OnUdev(void* data, int fd, uint32_t mask) {
    struct udev_device* d;
    (void)data; (void)fd; (void)mask;
    d = udev_monitor_receive_device(g_udev_mon);
    if (!d) return;
    {
        const char* act = udev_device_get_action(d);
        const char* vid = udev_device_get_sysattr_value(d, "idVendor");
        if (!vid) vid = udev_device_get_property_value(d, "ID_VENDOR_ID");
        if (act && (!vid || strcmp(vid, "041e") == 0)) {
            struct timespec iv = { 0, 500000000 };
            pw_loop_update_timer(pw_main_loop_get_loop(g_loop), g_rescan, &iv, NULL, false);
        }
    }
    udev_device_unref(d);
}

static int HotplugStart(struct pw_loop* loop) {
    g_udev = udev_new();
    if (!g_udev) return 0;
    g_udev_mon = udev_monitor_new_from_netlink(g_udev, "udev");
    if (!g_udev_mon) return 0;
    udev_monitor_filter_add_match_subsystem_devtype(g_udev_mon, "usb", "usb_device");
    udev_monitor_enable_receiving(g_udev_mon);
    g_udev_io = pw_loop_add_io(loop, udev_monitor_get_fd(g_udev_mon), SPA_IO_IN, false, OnUdev, NULL);
    g_rescan  = pw_loop_add_timer(loop, OnRescanTimer, NULL);
    return 1;
}

static void HotplugStop(struct pw_loop* loop) {
    if (g_udev_io) pw_loop_destroy_source(loop, g_udev_io);
    if (g_rescan)  pw_loop_destroy_source(loop, g_rescan);
    if (g_udev_mon) udev_monitor_unref(g_udev_mon);
    if (g_udev)     udev_unref(g_udev);
}

// ---- the D-Bus host side

static void BoxKeyA(const Box* b, char* out, size_t cch) {
    snprintf(out, cch, "hw_%08x", EmuFnv1aHashW(b->info.instance_id));
}

static int DbusListBoxes(HubdBoxInfo* out, int cap) {
    int i, n = 0;
    for (i = 0; i < g_n_boxes && n < cap; i++) {
        const Box* b = &g_boxes[i];
        HubdBoxInfo* o = &out[n];
        if (!b->present) continue;
        memset(o, 0, sizeof(*o));
        BoxKeyA(b, o->key, sizeof(o->key));
        snprintf(o->name, sizeof(o->name), "%s", b->info.family_name);
        snprintf(o->port, sizeof(o->port), "%s", b->port);
        snprintf(o->firmware, sizeof(o->firmware), "%s", b->firmware);
        EmuWideToUtf8(b->info.instance_id, o->instance, sizeof(o->instance));
        o->rate_hz        = b->rate_hz;
        o->quantum        = b->quantum;
        o->out_channels   = b->out_channels;
        o->in_channels    = b->in_channels;
        o->urbs           = b->urbs;
        o->prefer_1ms     = b->prefer_1ms;
        o->out_yielded    = b->out_yielded;
        o->in_yielded     = b->in_yielded;
        o->settings_stale = b->settings_stale;
        n++;
    }
    return n;
}

static int DbusRestartBox(const char* key) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        char k[16];
        if (!g_boxes[i].present) continue;
        BoxKeyA(&g_boxes[i], k, sizeof(k));
        if (strcasecmp(k, key) == 0) return BoxRestart(&g_boxes[i]) ? 0 : -2;
    }
    return -1;
}

static int DbusRestartAll(void) {
    int i, n = 0;
    for (i = 0; i < g_n_boxes; i++) if (g_boxes[i].present && BoxRestart(&g_boxes[i])) n++;
    return n;
}

static void Usage(void) {
    fprintf(stderr,
        "emusbk-hubd [--rate=HZ] [--buffer=FRAMES] [--channels=2|4] [--poll=500|1000] [--urbs=N]\n"
        "  every E-mu box present becomes a PipeWire playback and capture device, the\n"
        "  box driving the graph. Each box runs with its own settings from the store\n"
        "  (Devices/<id>: SampleRate, PreferredBufferFrames, OutputChannels, UsbPollModeUs,\n"
        "  UrbsInFlight); an option given here pins that value for every box instead.\n"
        "  SIGHUP restarts the boxes whose settings changed.\n");
}

int main(int argc, char** argv) {
    struct pw_loop* loop;
    struct spa_source* timer;
    struct spa_source* handover;
    struct spa_source* slots;
    int i;

    for (i = 1; i < argc; i++) {
        if (sscanf(argv[i], "--rate=%d", &g_cli.rate) == 1) continue;
        if (sscanf(argv[i], "--buffer=%d", &g_cli.buffer) == 1) continue;
        if (sscanf(argv[i], "--channels=%d", &g_cli.channels) == 1) continue;
        if (sscanf(argv[i], "--poll=%d", &g_cli.poll_us) == 1) continue;
        if (sscanf(argv[i], "--urbs=%d", &g_cli.urbs) == 1) continue;
        Usage();
        return 2;
    }

    pw_init(&argc, &argv);
    g_loop = pw_main_loop_new(NULL);
    if (!g_loop) { fprintf(stderr, "hubd: no main loop\n"); return 1; }
    loop = pw_main_loop_get_loop(g_loop);
    pw_loop_add_signal(loop, SIGINT,  OnQuit, NULL);
    pw_loop_add_signal(loop, SIGTERM, OnQuit, NULL);
    pw_loop_add_signal(loop, SIGHUP,  OnRestart, NULL);

    g_ctx  = pw_context_new(loop, NULL, 0);
    g_core = g_ctx ? pw_context_connect(g_ctx, NULL, 0) : NULL;
    if (!g_core) { fprintf(stderr, "hubd: no PipeWire (is it running?)\n"); return 1; }

    // BEFORE a single node exists: the graph must be allowed to run at
    // the rates our boxes use, or a box at anything but 48 kHz streams
    // 8 % short with no error anywhere (see rates.h).
    {
        char note[160];
        const int ok = HubdRatesEnsure(g_core, loop, EMUSBK_RATES, EMUSBK_RATE_COUNT,
                                       note, sizeof(note));
        fprintf(stderr, "hubd: graph rates: %s%s\n", note,
                ok ? "" : "  <-- a box at an unallowed rate will underrun silently");
    }

    // The boxes present now; the ones to come arrive through udev.
    if (!HotplugStart(loop)) fprintf(stderr, "hubd: no udev monitor; boxes plugged in later are not seen\n");
    Rescan();
    {
        int up = 0;
        for (i = 0; i < g_n_boxes; i++) if (g_boxes[i].present) up++;
        if (up == 0) fprintf(stderr, "hubd: no E-mu box present; waiting for one\n");
    }

    // The hub: its supervisor reads the routing store on its own tick and
    // runs the mixer bus, the destinations and the capture rows, as it
    // does inside the Windows panel.
    {
        const int rc = EmusbkHubStart();
        fprintf(stderr, "hubd: hub start -> %d (0 = running, 1 = another process has it)\n", rc);
    }

    timer = pw_loop_add_timer(loop, OnStatsTimer, NULL);
    {
        struct timespec iv = { 5, 0 };
        pw_loop_update_timer(loop, timer, &iv, &iv, false);
    }
    handover = pw_loop_add_timer(loop, OnHandoverTimer, NULL);
    {
        struct timespec iv = { 0, 250000000 };
        pw_loop_update_timer(loop, handover, &iv, &iv, false);
    }
    g_quantum = g_cli.buffer > 0 ? g_cli.buffer : 256;
    {
        HubdDbusHost host = { DbusListBoxes, DbusRestartBox, DbusRestartAll };
        HubdDbusStart(loop, &host, HUBD_VERSION);
    }
    ScanSlots();
    slots = pw_loop_add_timer(loop, OnSlotTimer, NULL);
    {
        struct timespec iv = { 1, 0 };
        pw_loop_update_timer(loop, slots, &iv, &iv, false);
    }

    pw_main_loop_run(g_loop);

    fprintf(stderr, "hubd: stopping\n");
    // THE LOOP STAYS ENTERED WHILE THE STREAMS GO (2026-12-21). Once
    // pw_main_loop_run has left it, PipeWire runs what its audio thread
    // sends to this loop in the audio thread itself, under this loop's
    // lock, while pw_stream_destroy waits here for the audio thread's: the
    // daemon hung at its stop, 15 of 15 (PipeWire 1.6.12), its nodes left
    // in the graph. Entered, such a call is only queued.
    pw_loop_enter(loop);
    HubdDbusStop();
    HotplugStop(loop);
    EmusbkHubStop();
    for (i = 0; i < HUBD_MAX_SLOTS; i++) if (g_vaudio[i].alive) { VaudioInDown(&g_vaudio[i]); VaudioDown(&g_vaudio[i]); }
    for (i = 0; i < g_n_boxes; i++) if (g_boxes[i].present) BoxDown(&g_boxes[i]);
    pw_loop_destroy_source(loop, timer);
    pw_loop_destroy_source(loop, handover);
    pw_loop_destroy_source(loop, slots);
    pw_core_disconnect(g_core);
    pw_context_destroy(g_ctx);
    pw_loop_leave(loop);
    pw_main_loop_destroy(g_loop);
    pw_deinit();
    return 0;
}
