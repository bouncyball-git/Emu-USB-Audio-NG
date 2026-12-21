// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// vaudio.c - see vaudio.h.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "vaudio.h"

#include <spa/param/audio/format-utils.h>
#include <stdio.h>
#include <string.h>

#include "../../hub/emusbk_ring_io.h"
#include "../../engine/emusbk_settings.h"
#include "ring.h"

static int SinkCreate(Vaudio* v, int driver);
static void DirectEngineDown(Vaudio* v);
static void DirectRingFree(Vaudio* v);

// =====================================================================
// The stream (PipeWire's data thread)
// =====================================================================

// Every quantum the graph gives us goes into the ring as the virtual's
// ASIO buffer switch would: int32 interleaved stereo, one commit per
// period, the commit stamped with the clock so the hub's cushion and
// servo see the same signal they see from a DAW.
static void VaudioProcess(void* data) {
    Vaudio* v = (Vaudio*)data;
    struct pw_buffer* pb = pw_stream_dequeue_buffer(v->sink);
    struct spa_data* d;
    if (!pb) return;
    d = &pb->buffer->datas[0];
    if (d->data && d->chunk->size >= 8 && v->view && v->streaming) {
        const unsigned long n = d->chunk->size / 8;          // S32 x 2
        // The period the hub sizes this member's cushion from is the one
        // the graph actually delivers, whatever its driver's quantum.
        if ((unsigned long)v->view->buffer_frames != n) InterlockedExchange(&v->view->buffer_frames, (LONG)n);
        EmuRingWriteI32(v->view, (const LONG*)((const unsigned char*)d->data + d->chunk->offset), n);
        v->frames += n;
        v->cycles++;
        if (v->direct_eng) {
            const unsigned char* src = (const unsigned char*)d->data + d->chunk->offset;
            if (RingWrite(v->direct_ring, src, n * 8) < n * 8) v->direct_overruns++;
        }
    }
    pw_stream_queue_buffer(v->sink, pb);
}

// =====================================================================
// The direct route: the engine's packet callback (its USB thread)
// =====================================================================

// The ring holds S32 stereo as the sink delivers it; the box wants its
// packed 24-bit frames. Convert per packet; silence on a shortfall.
static int DirectPacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    Vaudio* v = (Vaudio*)user;
    LONG tmp[512 * 2];
    unsigned f, c;
    unsigned long want;
    if (frames > 512) { memset(buf, 0, bytes); frames = 512; }   // never: a packet is at most 1 ms
    want = (unsigned long)frames * 8;
    {
        const size_t got = RingRead(v->direct_ring, (unsigned char*)tmp, want);
        if (got < want) { memset((unsigned char*)tmp + got, 0, want - got); if (v->streaming) v->direct_underruns++; }
    }
    for (f = 0; f < frames; f++) {
        for (c = 0; c < (unsigned)v->direct_channels; c++) {
            const LONG s = (c < 2) ? tmp[f * 2 + c] : 0;
            unsigned char* o = buf + (size_t)f * (size_t)v->direct_bpf + c * 3;
            if ((size_t)(o - buf) + 3 > bytes) break;
            o[0] = (unsigned char)(s >> 8);
            o[1] = (unsigned char)(s >> 16);
            o[2] = (unsigned char)(s >> 24);
        }
    }
    v->direct_since += frames;
    if (v->direct_since >= (unsigned)v->quantum) {
        v->direct_since -= (unsigned)v->quantum;
        if (v->streaming && v->sink && pw_stream_is_driving(v->sink)) {
            pw_stream_trigger_process(v->sink);
            v->direct_cycles++;
        }
    }
    return 0;
}

static EMU_THREAD_PROC(DirectThread) {
    Vaudio* v = (Vaudio*)arg;
    EngineRun(v->direct_eng, EMUSBK_ENGINE_RUN_FOREVER);
    v->direct_ended = 1;       // stopped or died: VaudioTick tells which
    return NULL;
}

// The endpoint's claim: a Windows virtual is ONE device for both
// directions, started once; here the two nodes stream independently, so
// the block says "started" while either does (the hub reads that flag
// for the member's liveness AND for a capture route's consumer).
void VaudioUpdateClaim(Vaudio* v) {
    const int want = v->streaming || v->source_streaming;
    if (!v->view) return;
    // The input channels the host opened: what makes the hub run a capture
    // row for this consumer (a DAW that records from the virtual on
    // Windows; here, a client linked to the source node).
    InterlockedExchange(&v->view->host_inputs, v->source_streaming ? 2 : 0);
    if (want && !v->claimed) {
        EmuRingPublishOwner(v->view, (LONG)v->rate_hz, (LONG)v->quantum);
        v->claimed = 1;
    } else if (!want && v->claimed) {
        EmuRingReleaseOwner(v->view);
        v->claimed = 0;
    }
}

static void VaudioStateChanged(void* data, enum pw_stream_state old, enum pw_stream_state state, const char* error) {
    Vaudio* v = (Vaudio*)data;
    (void)old;
    v->streaming = (state == PW_STREAM_STATE_STREAMING);
    VaudioUpdateClaim(v);
    fprintf(stderr, "hubd: %ls: %s%s%s\n", v->name, pw_stream_state_as_string(state),
            error ? " - " : "", error ? error : "");
}

static const struct pw_stream_events kVaudioEvents = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = VaudioStateChanged,
    .process       = VaudioProcess,
};

// =====================================================================
// Up / down
// =====================================================================

// A TIMER OF ITS OWN for a virtual's node (2026-12-21): a system-timer
// driver in PipeWire, tied to the node by `group`.
//
// A node that belongs to no driver is put under any one that is active, a
// box some program records from included, and brings its forced quantum and
// rate: the 0404's capture at 96 kHz then ran at 256 frames of 176.4 kHz
// and delivered 1.45 s of every 4, and the virtual was fed at the same
// wrong speed. The sink and the source have one each: nodes of one group
// run together, and a sink that is played to would make the source look
// listened to (VaudioUpdateClaim). No priority.driver, so that PipeWire
// gives these timers to nobody else, and a box linked in still leads.
//
// Refused (a configuration without the factory) = as before.
struct pw_proxy* VaudioClockNew(struct pw_core* core, const char* node_name, const char* group) {
    char name[160];
    struct pw_properties* props;
    struct pw_proxy* p;
    snprintf(name, sizeof(name), "%s.clock", node_name);
    props = pw_properties_new(
        "factory.name",     "support.node.driver",
        PW_KEY_NODE_NAME,   name,
        PW_KEY_NODE_GROUP,  group,
        NULL);
    if (!props) return NULL;
    p = (struct pw_proxy*)pw_core_create_object(core, "spa-node-factory", PW_TYPE_INTERFACE_Node,
                                                PW_VERSION_NODE, &props->dict, 0);
    pw_properties_free(props);
    if (!p) fprintf(stderr, "hubd: %s: no timer\n", name);
    return p;
}

void VaudioClockFree(struct pw_proxy** clock) {
    if (*clock) { pw_proxy_destroy(*clock); *clock = NULL; }
}

// The sink node: a plain member sink (a follower of its own timer,
// VaudioClockNew, at the mixer's quantum), or a DRIVER when the
// virtual runs its own engine on a box. Recreated on the change - a
// client linked to it reconnects, which is the cost of a re-route.
static int SinkCreate(Vaudio* v, int driver) {
    char nm[80], node_name[128], desc[160], latency[32], q[16], group[64];
    struct pw_properties* props;
    uint8_t buffer[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod* params[1];
    struct spa_audio_info_raw ai;
    enum pw_stream_flags flags = PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS;
    if (v->sink) { pw_stream_destroy(v->sink); v->sink = NULL; v->streaming = 0; VaudioUpdateClaim(v); }
    VaudioClockFree(&v->sink_clock);
    EmuWideToUtf8(v->name, nm, sizeof(nm));
    snprintf(node_name, sizeof(node_name), "emusbk.vaudio.%s", nm);
    snprintf(desc, sizeof(desc), "%s (E-MU virtual)", nm);
    snprintf(latency, sizeof(latency), "%d/%d", v->quantum, v->rate_hz);
    snprintf(q, sizeof(q), "%d", v->quantum);
    snprintf(group, sizeof(group), "emusbk-vaudio-%.40s", nm);
    props = pw_properties_new(
        PW_KEY_MEDIA_CLASS,      "Audio/Sink",
        PW_KEY_NODE_NAME,        node_name,
        PW_KEY_NODE_DESCRIPTION, desc,
        PW_KEY_NODE_NICK,        nm,
        PW_KEY_NODE_VIRTUAL,     "true",
        PW_KEY_DEVICE_API,       "emusbk",
        PW_KEY_DEVICE_ICON_NAME, "audio-card",
        PW_KEY_AUDIO_CHANNELS,   "2",
        "audio.position",        "FL,FR",
        // The period we want from the timer that drives this node: the
        // mixer's own quantum, so the member ring fills in the steps the
        // hub's cushion expects.
        PW_KEY_NODE_LATENCY,       latency,
        PW_KEY_NODE_FORCE_QUANTUM, q,
        PW_KEY_NODE_GROUP,         group,
        NULL);
    if (!props) return 0;
    if (!driver) {
        v->sink_clock = VaudioClockNew(v->core, node_name, group);
    } else {
        pw_properties_set(props, PW_KEY_NODE_ALWAYS_PROCESS, "true");
        pw_properties_set(props, PW_KEY_PRIORITY_DRIVER, "1800");
        flags |= PW_STREAM_FLAG_DRIVER;
    }
    v->sink = pw_stream_new(v->core, "emusbk virtual", props);
    if (!v->sink) { VaudioClockFree(&v->sink_clock); return 0; }
    pw_stream_add_listener(v->sink, &v->sink_hook, &kVaudioEvents, v);
    memset(&ai, 0, sizeof(ai));
    ai.format      = SPA_AUDIO_FORMAT_S32_LE;
    ai.rate        = (uint32_t)v->rate_hz;
    ai.channels    = 2;
    ai.position[0] = SPA_AUDIO_CHANNEL_FL;
    ai.position[1] = SPA_AUDIO_CHANNEL_FR;
    params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &ai);
    if (pw_stream_connect(v->sink, PW_DIRECTION_INPUT, PW_ID_ANY, flags, params, 1) < 0) {
        fprintf(stderr, "hubd: %s: pw_stream_connect failed\n", nm);
        pw_stream_destroy(v->sink);
        v->sink = NULL;
        VaudioClockFree(&v->sink_clock);
        return 0;
    }
    v->sink_driving = driver;
    return 1;
}

int VaudioUp(Vaudio* v, struct pw_core* core, const wchar_t* name, int slot, int rate_hz, int quantum) {
    char map_name[80], evt_name[80], nm[80];
    int existed = 0;

    // Not over a stuck direct route (audit 2 LX1): the memset below would
    // rewrite the struct its thread still reads. The slot stays down until
    // the daemon restarts.
    if (v->direct_stuck) return 0;
    memset(v, 0, sizeof(*v));
    wcsncpy_s(v->name, _countof(v->name), name, _TRUNCATE);
    v->slot    = slot;
    v->rate_hz = rate_hz;
    v->quantum = quantum;
    EmuWideToUtf8(name, nm, sizeof(nm));

    // The ring the hub reads, and the event it reads as "open".
    EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
    if (!EmuShmCreate(&v->shm, map_name, sizeof(EmuVirtualSharedState), &existed)) {
        fprintf(stderr, "hubd: %s: no shared ring\n", nm);
        return 0;
    }
    v->view = (EmuVirtualSharedState*)EmuShmMap(&v->shm, sizeof(EmuVirtualSharedState), 1);
    if (!v->view) { EmuShmClose(&v->shm); return 0; }
    if (!existed) memset(v->view, 0, sizeof(*v->view));
    EmuVirtualOpenEventNameA(name, evt_name, sizeof(evt_name));
    EmuEventCreateNamed(&v->open_evt, 1, evt_name);

    v->core = core;
    if (!SinkCreate(v, 0)) return 0;
    v->alive = 1;
    fprintf(stderr, "hubd: %s up (slot %d, %d Hz)\n", nm, slot, rate_hz);
    return 1;
}

// =====================================================================
// The direct route: bring-up and tear-down (the main loop)
// =====================================================================

// The first hw_ column ticked in this virtual's row, or empty.
static void DirectResolve(const Vaudio* v, wchar_t* out, size_t cch) {
    wchar_t key[200];
    EmuSettingsKey h;
    unsigned i;
    out[0] = 0;
    swprintf(key, _countof(key), L"Software\\emusbk\\Routing\\%ls", v->name);
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return;
    for (i = 0; ; i++) {
        wchar_t vname[80];
        int is_dword = 0; DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, i, vname, _countof(vname), &is_dword, &data)) break;
        if (!is_dword || data != 1) continue;
        if (wcsncmp(vname, L"hw_", 3) == 0) { wcsncpy_s(out, cch, vname, _TRUNCATE); break; }
    }
    EmuSettingsClose(&h);
}

// Order: the engine first (its callback stops triggering the sink), the
// sink second (its process callback stops feeding the ring), the ring last.
static void DirectEngineDown(Vaudio* v) {
    if (v->direct_stuck) return;               // already given up on
    if (v->direct_eng) EngineRequestStop(v->direct_eng);
    if (EmuThreadValid(&v->direct_th)) {
        // A join that timed out (audit 2 LX1): EngineClose would free the
        // buffers the thread is still in, and it used to run regardless.
        if (!EmuThreadJoin(&v->direct_th, 3000)) {
            fprintf(stderr, "hubd: %ls: the direct route's USB thread did not stop; "
                            "leaving it its engine, ring and node until the daemon "
                            "restarts\n", v->name);
            v->direct_eng   = NULL;        // deliberately leaked
            v->direct_stuck = 1;
            return;
        }
        EmuThreadClose(&v->direct_th);
    }
    if (v->direct_eng) { EngineClose(v->direct_eng); v->direct_eng = NULL; }
}
static void DirectRingFree(Vaudio* v) {
    if (v->direct_stuck) return;               // the stuck thread reads it
    if (v->direct_ring) { RingFree(v->direct_ring); free(v->direct_ring); v->direct_ring = NULL; }
}
static void DirectDown(Vaudio* v) {
    if (!v->direct_eng && !v->sink_driving) return;
    DirectEngineDown(v);
    if (v->direct_stuck) return;               // its sink and ring stay with the thread
    if (v->sink) { pw_stream_destroy(v->sink); v->sink = NULL; v->streaming = 0; VaudioUpdateClaim(v); }
    DirectRingFree(v);
    fprintf(stderr, "hubd: %ls: direct route to %s closed\n", v->name, v->direct_dev.family_name);
    // Back to a plain member sink.
    SinkCreate(v, 0);
}

// Open the virtual's own engine on the box and drive the sink from it.
// Refused while the box's own engine streams there: the box yields on
// contention within a quarter second, and the next tick gets it.
static int DirectUp(Vaudio* v, const EmusbkDeviceInfo* dev) {
    EmusbkEngineCfg cfg;
    EmusbkEngineInfo info;
    unsigned char alt = 0;
    int rate_id = 0;
    const int ch = EmuPickAlt(v->rate_hz, 2, EmuHs3StallsCapture(dev->pid, v->rate_hz), &alt, &rate_id);
    memset(&cfg, 0, sizeof(cfg));
    cfg.iface = 1; cfg.alt = alt; cfg.rate_id = (unsigned char)rate_id;
    cfg.urbs_in_flight = 8; cfg.pkt_offset_adj = -1; cfg.expect_channels = ch;
    v->direct_dev = *dev;
    v->direct_eng = EngineOpenByPath(&cfg, dev->interface_path, DirectPacketCb, v);
    if (!v->direct_eng) return 0;
    EngineGetInfo(v->direct_eng, &info);
    v->direct_channels = info.channels;
    v->direct_bpf      = info.bytes_per_frame;
    v->direct_ring = (Ring*)calloc(1, sizeof(Ring));
    if (!v->direct_ring || !RingInit(v->direct_ring, (size_t)v->quantum * 4 * 8)) {
        EngineClose(v->direct_eng); v->direct_eng = NULL; free(v->direct_ring); v->direct_ring = NULL; return 0;
    }
    RingWriteZero(v->direct_ring, (size_t)v->quantum * 8);
    v->direct_since = 0;
    // The ring is only fed while the sink exists: create it before the
    // engine thread starts consuming.
    if (!SinkCreate(v, 1)) { EngineClose(v->direct_eng); v->direct_eng = NULL; DirectRingFree(v); return 0; }
    v->direct_ended = 0;
    if (!EmuThreadStart(&v->direct_th, DirectThread, v)) { DirectDown(v); return 0; }
    fprintf(stderr, "hubd: %ls: direct route to %s open (%d Hz)\n", v->name, dev->family_name, v->rate_hz);
    return 1;
}

void VaudioTick(Vaudio* v) {
    wchar_t want[32];
    if (v->direct_stuck) return;               // nothing opens over a stuck thread (LX1)
    // A DIRECT ROUTE WHOSE ENGINE ENDED BY ITSELF (audit 2 LX2; the Windows
    // bridge's BA1): the pipeline died, or the box went and came back
    // faster than a rescan could see. Nothing looked, so the route kept an
    // engine that no longer ran and its sink stayed silent. Closed here, and
    // reopened below in the same tick while the route is still ticked; a
    // box not back yet is tried again on the next tick, as a refused open
    // already is.
    if (v->direct_eng && (EngineDeviceLost(v->direct_eng) || v->direct_ended)) {
        fprintf(stderr, "hubd: %ls: direct route engine ended (%s); reopening\n", v->name,
                EngineDeviceLost(v->direct_eng) ? "device lost" : "thread exited");
        DirectDown(v);
    }
    DirectResolve(v, want, _countof(want));
    if (v->direct_eng && (!want[0] || _wcsicmp(want, v->direct_key) != 0)) {
        DirectDown(v);
        v->direct_key[0] = 0;
    }
    if (want[0] && !v->direct_eng) {
        const EmusbkDeviceInfo* dev = HubdDeviceByKey(want);
        wcsncpy_s(v->direct_key, _countof(v->direct_key), want, _TRUNCATE);
        if (dev) DirectUp(v, dev);            // refused = the box has not yielded yet: next tick
    }
}

void VaudioDown(Vaudio* v) {
    DirectEngineDown(v);
    // A direct route's thread that did not stop still reads the sink, the
    // ring and this struct (audit 2 LX1): all of it stays, and VaudioUp
    // refuses the slot. Only `alive` drops, so the host stops ticking it.
    if (v->direct_stuck) { v->alive = 0; return; }
    if (v->sink) { pw_stream_destroy(v->sink); v->sink = NULL; }
    VaudioClockFree(&v->sink_clock);
    DirectRingFree(v);
    if (v->view) { if (v->claimed) EmuRingReleaseOwner(v->view); v->claimed = 0; EmuShmUnmap(&v->shm); v->view = NULL; }
    EmuShmClose(&v->shm);
    EmuEventClose(&v->open_evt);
    v->alive = 0;
}
