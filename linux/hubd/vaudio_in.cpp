// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// vaudio_in.cpp - a virtual endpoint's INPUT side: the capture node.
//
// What the ASIO virtual's input channels carry on Windows, the source
// node carries here: whatever the matrix routes INTO the virtual - a
// box's capture row (the hub's capture engine publishes that ring under
// the box's hw_ key), Mixer Out (the bus ring of the mix the sink is
// set to), or another virtual. Resolved from the routing store the way
// VirtualEndpointDriver::ResolveSourceVirtualName does, read the way its
// BridgeFillInputs does: one cushion behind the writer, the hub's gate
// against starvation, silence when the source is absent, not streaming
// or at another rate.
//
// C++ for the hub's helpers (the mix ring name, the cushion rule); the
// rest of the endpoint is vaudio.c.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "vaudio.h"

#include <spa/param/audio/format-utils.h>
#include <stdio.h>
#include <string.h>

#include "../../engine/emusbk_settings.h"
#include "../../hub/emusbk_hub_internal.h"
#include "../../hub/emusbk_ring_io.h"

// Defined in the hub's members unit, not in its internal header.
int  HubSinkMixFor(const wchar_t* col_key);
void HubMixerOutRingName(int mix, wchar_t* out, size_t cch);

// =====================================================================
// Which ring feeds this virtual's input
// =====================================================================

// The source's ring name into `out`, 1 if anything routes into vin_<name>.
static int ResolveSource(const Vaudio* v, wchar_t* out, size_t cch) {
    wchar_t val[100];
    DWORD d = 0;
    out[0] = 0;
    _snwprintf_s(val, _countof(val), _TRUNCATE, L"vin_%ls", v->name);
    // Mixer Out first: the bus ring of the mix this sink is set to.
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, L"Software\\emusbk\\Routing\\MixerOut", val, &d) && d == 1) {
        HubMixerOutRingName(HubSinkMixFor(val), out, cch);
        return 1;
    }
    // Else any other row: a capture row (hw_<key>) or a virtual.
    EmuSettingsKey root;
    if (!EmuSettingsOpen(EMU_SETTINGS_USER, L"Software\\emusbk\\Routing", &root)) return 0;
    for (unsigned i = 0; ; i++) {
        wchar_t row[80], key[200];
        if (!EmuSettingsEnumSubkey(&root, i, row, _countof(row))) break;
        if (_wcsicmp(row, v->name) == 0) continue;          // self-loop forbidden
        if (_wcsicmp(row, L"MixerOut") == 0) continue;      // handled above
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"Software\\emusbk\\Routing\\%ls", row);
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, val, &d) && d == 1) {
            wcsncpy_s(out, cch, row, _TRUNCATE);
            EmuSettingsClose(&root);
            return 1;
        }
    }
    EmuSettingsClose(&root);
    return 0;
}

static void Detach(Vaudio* v) {
    pthread_mutex_lock(&v->src_m);
    if (v->src_view) { EmuShmUnmap(&v->src_shm); v->src_view = NULL; }
    EmuShmClose(&v->src_shm);
    v->src_name[0] = 0;
    pthread_mutex_unlock(&v->src_m);
}

static void Attach(Vaudio* v, const wchar_t* src, int quiet) {
    char map_name[80];
    EmuShm h;
    const EmuVirtualSharedState* view;
    EmuVirtualStateMapNameA(src, map_name, sizeof(map_name));
    memset(&h, 0, sizeof(h));
    if (!EmuShmOpen(&h, map_name, 0)) return;               // source host not running yet
    view = (const EmuVirtualSharedState*)EmuShmMap(&h, sizeof(EmuVirtualSharedState), 0);
    if (!view) { EmuShmClose(&h); return; }
    pthread_mutex_lock(&v->src_m);
    v->src_shm     = h;
    v->src_view    = view;
    v->src_rpos    = (unsigned long)view->ring_wpos;   // one cushion behind on the first read
    v->src_starved = 0;
    v->src_primed  = 0;
    wcsncpy_s(v->src_name, _countof(v->src_name), src, _TRUNCATE);
    pthread_mutex_unlock(&v->src_m);
    if (!quiet) fprintf(stderr, "hubd: %ls input <- %ls\n", v->name, src);
}

// Every second: does the routing still name the same source, and is
// its ring there. Cheap; the hub scans the same store at 2 Hz.
extern "C" void VaudioInTick(Vaudio* v) {
    wchar_t want[80];
    const int have = ResolveSource(v, want, _countof(want));
    if (!have) {
        if (v->src_name[0]) { fprintf(stderr, "hubd: %ls input: unrouted\n", v->name); Detach(v); }
        return;
    }
    if (v->src_name[0] && _wcsicmp(v->src_name, want) != 0) Detach(v);
    // A source that stopped may have been REPLACED: its producer unlinks the
    // segment when it closes (EmuShmClose), and its next run - the hub's bus
    // restarting, a virtual's client starting again - creates a new one under
    // the same name. The mapping still held is the dead one, marked stopped
    // as it was let go, so a stopped source is opened again by name each
    // second (found on the Mac, 2026-11-29: Mixer Out into a virtual read
    // silence for ever after the bus restarted; the same code here).
    if (v->src_view && !v->src_view->streaming) {
        wchar_t same[80];
        wcsncpy_s(same, _countof(same), v->src_name, _TRUNCATE);
        Detach(v);
        Attach(v, same, 1);
        return;
    }
    if (!v->src_view) Attach(v, want, 0);
}

// =====================================================================
// The source stream (PipeWire's data thread)
// =====================================================================

static void SourceProcess(void* data) {
    Vaudio* v = (Vaudio*)data;
    struct pw_buffer* pb = pw_stream_dequeue_buffer(v->source);
    struct spa_data* d;
    unsigned long frames;
    LONG* out;
    long have = 0;
    if (!pb) return;
    d = &pb->buffer->datas[0];
    if (!d->data) { pw_stream_queue_buffer(v->source, pb); return; }
    frames = pb->requested ? (unsigned long)pb->requested : (unsigned long)v->quantum;
    if (frames * 8 > d->maxsize) frames = d->maxsize / 8;
    out = (LONG*)d->data;

    if (pthread_mutex_trylock(&v->src_m) == 0) {
        const EmuVirtualSharedState* sv = v->src_view;
        if (sv && sv->streaming && sv->sample_rate != 0 &&
            EmuReadRate(sv->sample_rate) != v->rate_hz) sv = NULL;   // another rate: silence
        if (sv && sv->streaming) {
            const unsigned long w = (unsigned long)sv->ring_wpos;
            const unsigned long cushion =
                HubCushionForView(sv, sv->sample_rate, v->rate_hz, (long)v->quantum) * 3ul / 2ul;
            unsigned long dropped = 0;
            if (!v->src_primed) { v->src_rpos = w - cushion; v->src_primed = 1; }
            const unsigned long avail = EmuRingBacklog(w, &v->src_rpos, cushion, &dropped);
            const int gate = EmuRingGate(&v->src_starved, avail, frames, cushion);
            if (gate < 0) v->in_starves++;
            if (gate > 0) have = (long)frames;
            EmuRingTakeI32(sv, &v->src_rpos, out, (long)frames, have);
        } else {
            memset(out, 0, frames * 8);
        }
        pthread_mutex_unlock(&v->src_m);
    } else {
        memset(out, 0, frames * 8);
    }
    if (have == 0) v->in_silence++;
    v->in_cycles++;
    d->chunk->offset = 0;
    d->chunk->stride = 8;
    d->chunk->size   = (uint32_t)(frames * 8);
    pw_stream_queue_buffer(v->source, pb);
}

static void SourceStateChanged(void* data, enum pw_stream_state old, enum pw_stream_state state, const char* error) {
    Vaudio* v = (Vaudio*)data;
    (void)old;
    v->source_streaming = (state == PW_STREAM_STATE_STREAMING);
    VaudioUpdateClaim(v);
    fprintf(stderr, "hubd: %ls capture: %s%s%s\n", v->name, pw_stream_state_as_string(state),
            error ? " - " : "", error ? error : "");
}

static struct pw_stream_events kSourceEvents;
static void SourceEventsInit(void) {
    memset(&kSourceEvents, 0, sizeof(kSourceEvents));
    kSourceEvents.version       = PW_VERSION_STREAM_EVENTS;
    kSourceEvents.state_changed = SourceStateChanged;
    kSourceEvents.process       = SourceProcess;
}

extern "C" int VaudioInUp(Vaudio* v, struct pw_core* core) {
    char nm[80], node_name[128], desc[160], latency[32], q[16], group[64];
    struct pw_properties* props;
    uint8_t buffer[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod* params[1];
    struct spa_audio_info_raw ai;

    SourceEventsInit();
    pthread_mutex_init(&v->src_m, NULL);
    EmuWideToUtf8(v->name, nm, sizeof(nm));
    snprintf(node_name, sizeof(node_name), "emusbk.vaudio.%s.capture", nm);
    snprintf(desc, sizeof(desc), "%s in (E-MU virtual)", nm);
    snprintf(latency, sizeof(latency), "%d/%d", v->quantum, v->rate_hz);
    snprintf(q, sizeof(q), "%d", v->quantum);
    snprintf(group, sizeof(group), "emusbk-vaudio-in-%.40s", nm);
    props = pw_properties_new(
        PW_KEY_MEDIA_CLASS,        "Audio/Source",
        PW_KEY_NODE_NAME,          node_name,
        PW_KEY_NODE_DESCRIPTION,   desc,
        PW_KEY_NODE_NICK,          nm,
        PW_KEY_NODE_VIRTUAL,       "true",
        PW_KEY_DEVICE_API,         "emusbk",
        PW_KEY_DEVICE_ICON_NAME,   "audio-card",
        PW_KEY_AUDIO_CHANNELS,     "2",
        "audio.position",          "FL,FR",
        PW_KEY_NODE_LATENCY,       latency,
        PW_KEY_NODE_FORCE_QUANTUM, q,
        PW_KEY_NODE_GROUP,         group,
        NULL);
    if (!props) return 0;
    v->source_clock = VaudioClockNew(core, node_name, group);
    v->source = pw_stream_new(core, "emusbk virtual in", props);
    if (!v->source) { VaudioClockFree(&v->source_clock); return 0; }
    pw_stream_add_listener(v->source, &v->source_hook, &kSourceEvents, v);
    memset(&ai, 0, sizeof(ai));
    ai.format      = SPA_AUDIO_FORMAT_S32_LE;
    ai.rate        = (uint32_t)v->rate_hz;
    ai.channels    = 2;
    ai.position[0] = SPA_AUDIO_CHANNEL_FL;
    ai.position[1] = SPA_AUDIO_CHANNEL_FR;
    params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &ai);
    if (pw_stream_connect(v->source, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                          (enum pw_stream_flags)(PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
                          params, 1) < 0) {
        pw_stream_destroy(v->source);
        v->source = NULL;
        VaudioClockFree(&v->source_clock);
        return 0;
    }
    VaudioInTick(v);
    return 1;
}

extern "C" void VaudioInDown(Vaudio* v) {
    if (v->source) { pw_stream_destroy(v->source); v->source = NULL; }
    VaudioClockFree(&v->source_clock);
    Detach(v);
    pthread_mutex_destroy(&v->src_m);
}
