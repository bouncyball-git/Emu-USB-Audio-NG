// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hubd.c - the Mac hub host: owns every E-mu box, runs the hub.
//
// docs/macos-plan.md, "Revisiting the shape" (owner, 2026-11-29): the hub
// runs in its own user process, as on Windows (emusbk_hubd.exe) and Linux
// (linux/hubd), and a thin HAL plug-in (step 3) publishes the boxes and
// the virtual endpoints to Core Audio. This is step 1 of the order of work
// there: the boxes, both directions in one process, their settings, IOKit
// hotplug and the hub in-process. Nothing is published to Core Audio yet.
//
// What a box is here, until the plug-in exists: each direction belongs to
// the daemon's OWN engine (later: the box's Core Audio device; now: silence
// or a test tone out, a level meter in) until the hub wants it. The hub asks
// by opening an engine; the IOKit transport refuses the second non-zero alt
// on that interface (EMU_TR_BUSY) and records the attempt; the 250 ms tick
// yields the direction, and takes it back once the hub has let go and not
// asked again for three seconds - linux/hubd's handover, the same rules.
//
// While its own engines stream a box, the daemon holds the box's device
// block (EmuSharedState) through the hub's refcounted claim (hub_glue.cpp
// says why not a host's): that is how the hub's box controls
// (hub/emusbk_hub_boxctl.cpp, which runs here as in the Windows hub
// service) know the box is busy and never re-rate it under a stream, and
// how a panel sees it in use.
//
// Structure, Linux's with the Mac's parts:
//   main loop      one libdispatch serial queue (the main queue): signals,
//                  the timers, the hotplug notifications - so box up/down
//                  never runs twice at once, as on pw_main_loop.
//   engines        one thread each (EngineRun); the packet callbacks only
//                  touch the box's counters and the tone's phase.
//   hotplug        IOServiceAddMatchingNotification on IOUSBHostDevice per
//                  model (idVendor + idProduct: idVendor alone matches
//                  nothing), first-match and terminated, arming one rescan
//                  half a second later.
//   settings       the per-device key (model's EnsureDeviceKey) read at
//                  open; a change is noticed within a second and applied by
//                  SIGHUP (restart the boxes whose settings changed).

#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>

#include <math.h>
#include <signal.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "../../engine/emusbk_engine.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_boxctl.h"
#include "../../hub/emusbk_hub.h"
#include "../../model/emusbk_model.h"
#include "../../engine/emusbk_settings.h"
#include "../transport/emusbk_transport_iokit.h"
#include "hal_box.h"
#include "hubd_xpc.h"
#include "vdev.h"
#include "adev.h"
#include "../../hub/emusbk_aggregate_cfg.h"   // EmuAggregateOwnerOf: a member has no device of its own
#include "fw_flash.h"
#include "../../engine/emusbk_fwupdate.h"
#include "../shared/emusbk_box_label.h"
#include "../../engine/emusbk_box_hold.h"
#include <notify.h>

#include "../../engine/emusbk_version.h"
#define HUBD_VERSION   EMUSBK_MAC_HUBD_VERSION_STR
#define HUBD_MAX_BOXES 16

void EmusbkHubNudge(void);      // the hub's members unit; not in its header
// The hub's refcounted device claim, for this C file (hub_glue.cpp).
void HubdDevClaim(unsigned int hash, EmuSharedState* d, int rate);
void HubdDevRelease(unsigned int hash, EmuSharedState* d);

typedef struct Box {
    int                present;          // a box in this slot (slots are never moved)
    EmusbkDeviceInfo   info;
    unsigned int       hash;             // EmuFnv1aHashW(instance_id): hw_%08x
    char               firmware[32];     // read once when the box is added
    char               label[64];        // its name outside the panel (../shared/emusbk_box_label.h), UTF-8
    // RULE A (CLAUDE2.md "Rule A"): a program on the box's own device wins
    // over every hub route on it. Raised while a Core Audio client uses the
    // box (and HOLD_GRACE_MS after, so a gap between tracks does not hand
    // it over), the per-box HELD event the hub tests (EmuBoxHeldByHostHash).
    EmuEvent           held_ev;
    int                held;
    unsigned long long client_seen_ms;
    uint64_t           client_io;        // the client's frames moved, at the last tick
    // A virtual's direct route clocks the box (CLAUDE2.md "Any direct route
    // obeys the source's sample rate"): the rate it runs at for that, over
    // its own setting, until the route lets go. 0 = none. Never stored.
    int                rate_override;
    int                rate_hz;
    int                stored_rate_hz;   // the setting; rate_hz may be the S/PDIF input's
    int                channels;         // asked; the engines may answer 2
    int                buffer_frames;    // PreferredBufferFrames (the device's quantum later)
    int                prefer_1ms;
    int                urbs;
    int                req_ms;           // UsbRequestMs: 1, 2 or 4 ms per USB request
    int                settings_stale;
    // URB errors - what the Windows settings page calls Dropouts: the
    // engines' data_urbs_errored, those of engines already closed kept here,
    // since the box was added. The panel's Info row (list_boxes "dropouts").
    unsigned long      dropouts;
    // ---- idle: the box's own engines are stopped while no Core Audio
    //      client uses it (IdleStopSeconds after the last one, 0 = never),
    //      and started again when the plug-in asks (XPC "start").
    int                idle;
    int                idle_stop_s;     // the box's own IdleStopSeconds; -1 = none set: automatic
    int                used;            // a client, a route or the hub used it since it came up
    unsigned long long last_client_ms;  // EmuTickMs of the last sign of a client

    // ---- who holds each direction (linux/hubd's rules)
    int                out_yielded;
    int                in_yielded;
    volatile int       out_ended;        // EngineRun returned (stopped or died)
    volatile int       in_ended;
    int                out_revive_wait;
    int                in_revive_wait;
    int                stuck;            // a USB thread outlived its join: nothing reopens

    // ---- the device block, held while our own engines stream
    EmuShm             dev_map;
    EmuSharedState*    dev;
    int                dev_claimed;

    // ---- playback (our own engine)
    EmusbkEngine*      eng_out;
    EmuThread          th_out;
    int                out_channels;
    double             phase;
    volatile unsigned long long out_frames;

    // ---- capture (our own engine)
    EmusbkEngine*      eng_in;
    EmuThread          th_in;
    int                in_channels;
    volatile unsigned long long in_frames;
    // The capture TAP (EmusbkHubSetCaptureTap): while the box's capture is
    // with the hub, the hub's capture engine - same process, same transport,
    // so the same request stamps - hands every packet here, and the region
    // goes on being fed as by our own engine: the box's Core Audio device
    // keeps its input and its clock. Set on the main queue; the tap runs on
    // the hub's capture thread.
    _Atomic int        tap_on;
    _Atomic int        tap_busy;
    int                tap_started;      // the tap's thread: a timeline begun for it
    volatile int       in_peak[4];       // |sample| max since the last stats line (24-bit)

    // ---- the box's Core Audio side: its HAL region (hal_box.c)
    HalBox             hal;

    // ---- the stats line's previous counts
    unsigned long long out_frames_last, in_frames_last;
    unsigned long long stats_ms_last;
} Box;

static Box g_boxes[HUBD_MAX_BOXES];
static int g_n_boxes;
static double g_tb_ns;          // mach ticks -> ns, set in main

static void ArmRescan(void);
static int  BoxLabelsRefresh(void);
static int  ClientActive(const struct Box* b);
static int  BoxRateAgreesWithHub(const struct Box* b);
static void LabelsChanged(void);
static void Rescan(void);

// What the command line pinned (-1 = not given: the store decides).
static struct { int rate, buffer, channels, poll_us, urbs; } g_cli = { -1, -1, -1, -1, -1 };
static double g_tone_hz;            // 0 = our own playback plays silence
static double g_tone_amp = 0.05;
static int    g_no_hub;
static int    g_stats_s = 5;
static int    g_hub_started;

// =====================================================================
// The engine callbacks (USB threads)
// =====================================================================

static int OutPacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    Box* b = (Box*)user;
    const int ch = b->out_channels > 0 ? b->out_channels : 2;
    if (g_tone_hz <= 0) {
        // The box's Core Audio device: what a client wrote for the timeline
        // position this packet will play at (silence where nothing was).
        HalBoxOutPacket(&b->hal, buf, bytes, frames);
    } else {
        // A tone on the first pair only; a second pair stays silent.
        const double dphase = 2.0 * M_PI * g_tone_hz / (double)b->rate_hz;
        unsigned int i;
        memset(buf, 0, bytes);
        for (i = 0; i < frames && (unsigned long)(i + 1) * (unsigned long)ch * 3 <= bytes; i++) {
            const int v = (int)(sin(b->phase) * g_tone_amp * 8388607.0);
            unsigned char* f = buf + (size_t)i * (size_t)ch * 3;
            int c;
            for (c = 0; c < 2 && c < ch; c++) {
                f[c * 3 + 0] = (unsigned char)(v & 0xFF);
                f[c * 3 + 1] = (unsigned char)((v >> 8) & 0xFF);
                f[c * 3 + 2] = (unsigned char)((v >> 16) & 0xFF);
            }
            b->phase += dphase;
            if (b->phase > 2.0 * M_PI) b->phase -= 2.0 * M_PI;
        }
    }
    b->out_frames += frames;
    return 0;
}

static int InPacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    Box* b = (Box*)user;
    const int ch = b->in_channels > 0 ? b->in_channels : 2;
    const unsigned long n = (unsigned long)frames * (unsigned long)ch * 3;
    unsigned long i;
    int c = 0;
    for (i = 0; i + 2 < n && i + 2 < bytes; i += 3) {
        int v = (int)buf[i] | ((int)buf[i + 1] << 8) | ((int)(signed char)buf[i + 2] << 16);
        if (v < 0) v = -v;
        if (c < 4 && v > b->in_peak[c]) b->in_peak[c] = v;
        if (++c == ch) c = 0;
    }
    HalBoxInPacket(&b->hal, buf, frames);    // into the region, at its timeline position
    b->in_frames += frames;
    return 0;
}

// The hub's capture thread, every packet of every box it captures.
static void __cdecl OnCaptureTap(unsigned int hash, const unsigned char* wire, unsigned int frames,
                                 unsigned int channels) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        if (b->hash != hash || !b->present) continue;
        if (!atomic_load(&b->tap_on)) return;
        atomic_store(&b->tap_busy, 1);                 // seq_cst: TapOff's wait sees it
        if (atomic_load(&b->tap_on)) {
            if (!b->tap_started || b->hal.in_channels != (int)channels) {
                HalBoxInStart(&b->hal, b->rate_hz, (int)channels);   // a new timeline, the hub's engine's
                b->in_channels = (int)channels;
                b->tap_started = 1;
            }
            HalBoxInPacket(&b->hal, wire, frames);
            b->in_frames += frames;
        }
        atomic_store(&b->tap_busy, 0);
        return;
    }
}

static void TapOn(Box* b) {
    b->tap_started = 0;
    atomic_store(&b->tap_on, 1);
}

// Off, and back only once no packet is still in it (a packet is microseconds).
static void TapOff(Box* b) {
    int k;
    atomic_store(&b->tap_on, 0);
    for (k = 0; k < 200 && atomic_load(&b->tap_busy); k++) usleep(500);
    if (b->tap_started) HalBoxInStop(&b->hal);
    b->tap_started = 0;
}

static EMU_THREAD_PROC(OutThread) {
    Box* b = (Box*)arg;
    EngineRun(b->eng_out, EMUSBK_ENGINE_RUN_FOREVER);
    b->out_ended = 1;
    return 0;
}
static EMU_THREAD_PROC(InThread) {
    Box* b = (Box*)arg;
    EngineRun(b->eng_in, EMUSBK_ENGINE_RUN_FOREVER);
    b->in_ended = 1;
    return 0;
}

// =====================================================================
// The device block: held while our own engines stream the box
// =====================================================================

static void DevBlockOpen(Box* b) {
    char name[80];
    if (b->dev) return;
    EmuDeviceStateMapNameA(b->hash, name, sizeof(name));
    if (!EmuShmCreate(&b->dev_map, name, sizeof(EmuSharedState), NULL)) return;
    b->dev = (EmuSharedState*)EmuShmMap(&b->dev_map, sizeof(EmuSharedState), 1);
    if (!b->dev) EmuShmClose(&b->dev_map);
}

static void DevBlockClose(Box* b) {
    if (!b->dev) return;
    if (b->dev_claimed) HubdDevRelease(b->hash, b->dev);
    b->dev_claimed = 0;
    EmuShmClose(&b->dev_map);   // unmaps the view too
    b->dev = NULL;
}

// One claim while either own engine runs, released when neither does - on
// the edges only, because the claim is the hub's refcounted one
// (hub_glue.cpp): the hub's paths on this box and ours each hold a count,
// and the block reads idle only when the last of them lets go.
static void DevBlockSync(Box* b) {
    const int ours = (b->eng_out && !b->out_yielded) || (b->eng_in && !b->in_yielded);
    if (!b->dev) return;
    if (ours && !b->dev_claimed) {
        HubdDevClaim(b->hash, b->dev, b->rate_hz);
        InterlockedExchange(&b->dev->buffer_frames, (LONG)b->buffer_frames);
        b->dev_claimed = 1;
    } else if (!ours && b->dev_claimed) {
        HubdDevRelease(b->hash, b->dev);
        b->dev_claimed = 0;
    }
}

// =====================================================================
// Engines up and down
// =====================================================================

// A closing engine's URB errors, kept in the box's count.
static void KeepDropouts(Box* b, EmusbkEngine* e) {
    EmusbkEngineStats st;
    if (!e) return;
    memset(&st, 0, sizeof(st));
    EngineGetStats(e, &st);
    b->dropouts += st.data_urbs_errored;
}
static unsigned long BoxDropouts(const Box* b) {
    unsigned long n = b->dropouts;
    EmusbkEngineStats st;
    if (b->eng_out) { memset(&st, 0, sizeof(st)); EngineGetStats(b->eng_out, &st); n += st.data_urbs_errored; }
    if (b->eng_in)  { memset(&st, 0, sizeof(st)); EngineGetStats(b->eng_in, &st);  n += st.data_urbs_errored; }
    return n;
}

static EmusbkEngine* OpenEngine(Box* b, int iface, int channels, int* got_channels) {
    EmusbkEngineCfg cfg;
    EmusbkEngineInfo info;
    EmusbkEngine* e;
    unsigned char alt = 0;
    int rate_id = 0;
    // The contract's per-model poll rules (EmuHs3StallsCapture): playback as
    // in duplex, since our capture is always opened beside it.
    const int prefer_1ms = iface == 1
        ? EmuPlaybackPrefer1ms(b->info.pid, b->rate_hz, channels, b->prefer_1ms, 1)
        : EmuCapturePrefer1ms(b->info.pid, b->rate_hz, b->prefer_1ms);
    const int ch = EmuPickAlt(b->rate_hz, channels, prefer_1ms, &alt, &rate_id);
    memset(&cfg, 0, sizeof(cfg));
    cfg.iface           = (unsigned char)iface;
    cfg.alt             = alt;
    cfg.rate_id         = rate_id;
    // UsbRequestMs: longer requests, fewer in flight, the same pipeline. The
    // kernel call that submits a request is most of what streaming costs here
    // (profiled 2026-11-29: ~13% of a core at 1 ms requests). A request is
    // req_ms bus frames: 2 packets each at 0.5 ms polling, 1 at 1 ms.
    {
        const int one_ms_alt = (alt <= 8 || (alt >= 11 && alt <= 14)) && (alt % 2) == 1;
        cfg.packets_per_urb = b->req_ms * (one_ms_alt ? 1 : 2);
        cfg.urbs_in_flight  = b->urbs / b->req_ms < 2 ? 2 : b->urbs / b->req_ms;
    }
    cfg.pkt_offset_adj  = -1;
    cfg.expect_channels = ch;
    e = EngineOpenByPath(&cfg, b->info.interface_path, iface == 1 ? OutPacketCb : InPacketCb, b);
    if (!e) return NULL;
    EngineGetInfo(e, &info);
    *got_channels = info.channels;
    return e;
}

static void BoxThreadStuck(Box* b, EmusbkEngine** eng, const char* what) {
    fprintf(stderr, "hubd: %s %s: the USB thread did not stop; leaving it its engine "
                    "until the daemon restarts\n", b->info.family_name, what);
    *eng = NULL;               // deliberately leaked
    b->stuck = 1;
}

static int BoxOutEngineUp(Box* b) {
    int ch = 0;
    if (b->stuck) return 0;
    b->eng_out = OpenEngine(b, 1, b->channels, &ch);
    if (!b->eng_out) return 0;
    b->out_channels = ch;
    b->out_ended = 0;
    {
        // The frame filled at a resubmit plays UrbsInFlight - 1 requests
        // later, half a request in on average (hal_box.c, the placement).
        // The frame filled at a resubmit is the FIRST of a request that plays
        // (in flight - 1) requests later, plus about half a millisecond -
        // measured with a loopback cable (2026-11-29): the old "(in flight -
        // 0.5) requests" was right at 1 ms requests only, and placed playback
        // 0.5 ms late at 2 ms, 1.45 ms late at 4, at every rate.
        const int inflight = b->urbs / b->req_ms < 2 ? 2 : b->urbs / b->req_ms;
        const uint32_t lead = (uint32_t)((((double)inflight - 1.0) * b->req_ms + 0.5) * (double)b->rate_hz / 1000.0);
        HalBoxOutStart(&b->hal, b->rate_hz, ch, lead);
        if (b->hal.r) atomic_store(&b->hal.r->out_request_frames, (uint32_t)(b->req_ms * b->rate_hz / 1000));
    }
    if (!EmuThreadStart(&b->th_out, OutThread, b)) {
        HalBoxOutStop(&b->hal);
        EngineClose(b->eng_out); b->eng_out = NULL; return 0;
    }
    return 1;
}
static void BoxOutEngineDown(Box* b) {
    if (b->stuck && !b->eng_out) return;
    if (b->eng_out) EngineRequestStop(b->eng_out);
    if (EmuThreadValid(&b->th_out)) {
        if (!EmuThreadJoin(&b->th_out, 3000)) { BoxThreadStuck(b, &b->eng_out, "playback"); return; }
        EmuThreadClose(&b->th_out);
    }
    HalBoxOutStop(&b->hal);
    if (b->eng_out) { KeepDropouts(b, b->eng_out); EngineClose(b->eng_out); b->eng_out = NULL; }
}
static int BoxInEngineUp(Box* b) {
    int ch = 0;
    if (b->stuck) return 0;
    b->eng_in = OpenEngine(b, 2, b->channels, &ch);
    if (!b->eng_in && b->channels == 4) b->eng_in = OpenEngine(b, 2, 2, &ch);
    if (!b->eng_in) return 0;
    b->in_channels = ch;
    b->in_ended = 0;
    HalBoxInStart(&b->hal, b->rate_hz, ch);     // a new timeline
    if (!EmuThreadStart(&b->th_in, InThread, b)) {
        HalBoxInStop(&b->hal);
        EngineClose(b->eng_in); b->eng_in = NULL; return 0;
    }
    return 1;
}
static void BoxInEngineDown(Box* b) {
    if (b->stuck && !b->eng_in) return;
    if (b->eng_in) EngineRequestStop(b->eng_in);
    if (EmuThreadValid(&b->th_in)) {
        if (!EmuThreadJoin(&b->th_in, 3000)) { BoxThreadStuck(b, &b->eng_in, "capture"); return; }
        EmuThreadClose(&b->th_in);
    }
    HalBoxInStop(&b->hal);
    if (b->eng_in) { KeepDropouts(b, b->eng_in); EngineClose(b->eng_in); b->eng_in = NULL; }
}

// =====================================================================
// The per-device settings (the ASIO dialog's keys, as linux/hubd reads them)
// =====================================================================

static void BoxReadEngineSettings(const Box* b, int* rate, int* frames, int* channels,
                                  int* prefer_1ms, int* urbs) {
    const wchar_t* id = b->info.instance_id;
    DWORD v = 0;
    *rate = g_cli.rate;
    if (*rate <= 0) { *rate = 48000; if (ReadDeviceDword(id, L"SampleRate", &v) && EmuRateId((int)v) >= 0) *rate = (int)v; }
    *frames = g_cli.buffer;
    if (*frames <= 0) { *frames = 256; if (ReadDeviceDword(id, L"PreferredBufferFrames", &v) && v >= 16 && v <= 8192) *frames = (int)v; }
    *channels = g_cli.channels;
    if (*channels <= 0) { *channels = 2; if (ReadDeviceDword(id, L"OutputChannels", &v) && (v == 2 || v == 4)) *channels = (int)v; }
    *prefer_1ms = g_cli.poll_us < 0 ? -1 : (g_cli.poll_us >= 1000);
    if (*prefer_1ms < 0) { *prefer_1ms = 0; if (ReadDeviceDword(id, L"UsbPollModeUs", &v)) *prefer_1ms = (v >= 1000); }
    *urbs = g_cli.urbs;
    if (*urbs <= 0) { *urbs = 8; if (ReadDeviceDword(id, L"UrbsInFlight", &v) && v >= 2 && v <= 32) *urbs = (int)v; }
}

static int ReadRequestMs(const Box* b) {
    DWORD v = 0;
    if (ReadDeviceDword(b->info.instance_id, L"UsbRequestMs", &v) && (v == 1 || v == 2 || v == 4)) return (int)v;
    return 1;
}

static void BoxLoadEngineSettings(Box* b) {
    DWORD v = 0;
    b->req_ms = ReadRequestMs(b);
    BoxReadEngineSettings(b, &b->stored_rate_hz, &b->buffer_frames, &b->channels, &b->prefer_1ms, &b->urbs);
    b->idle_stop_s = ReadDeviceDword(b->info.instance_id, L"IdleStopSeconds", &v) && v <= 3600 ? (int)v : -1;
    // Who owns the rate (CLAUDE1.md): on External and locked, the input's.
    b->rate_hz = g_cli.rate > 0 ? g_cli.rate : EmuBoxEffectiveRateHz(b->info.interface_path, b->stored_rate_hz);
    if (g_cli.rate <= 0 && b->rate_override > 0) b->rate_hz = b->rate_override;   // a direct route's clock
    b->settings_stale = 0;
}

// The unit's own calibration at the box's rate and poll setting, for the
// plug-in (EmuHalRegion.cal_round_trip; macos/app/latcal.h): 0 = none.
static void BoxPublishCal(Box* b) {
    long v;
    if (!b->hal.r) return;
    v = IdleLatencyCal(b->info.instance_id, b->rate_hz, b->prefer_1ms);
    atomic_store(&b->hal.r->cal_round_trip, v > 0 && v != EMU_LATENCY_CAL_NONE ? (uint32_t)v : 0u);
}

// An IDLE box's device, as it will open: its configured rate, channel
// counts and the playback figures its safety offsets come from - what the
// engines publish when they start (HalBoxOutStart / HalBoxInStart), here
// without them. Without this an idle box kept the shape it last streamed
// with: set to 4 channels, Core Audio (Audio MIDI Setup, Sound settings, a
// program choosing its layout as it opens the device) saw 2/2 until
// something played, and the first program then had the shape change under
// it. Four channels only up to 96 kHz (no 4-channel alts above:
// EmuForcesHs3's side of the matrix); four INPUTS only where the model has
// them (the 0404's S/PDIF in; the 0204's 4-channel mode is 2 in / 4 out).
static void BoxPublishIdleShape(Box* b) {
    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(b->info.pid);
    const int four = b->channels == 4 && b->rate_hz <= 96000;
    const int out = four && caps && caps->supports_4ch ? 4 : 2;
    const int in  = four && caps && caps->supports_4ch_in ? 4 : (caps ? caps->in_channels : 2);
    const int inflight = b->urbs / b->req_ms < 2 ? 2 : b->urbs / b->req_ms;
    EmuHalRegion* r = b->hal.r;
    if (!r || !b->idle || b->rate_hz <= 0) return;
    atomic_store(&r->out_request_frames, (uint32_t)(b->req_ms * b->rate_hz / 1000));
    atomic_store(&r->out_lead_frames,
                 (uint32_t)((((double)inflight - 1.0) * b->req_ms + 0.5) * (double)b->rate_hz / 1000.0));
    atomic_store(&r->out_channels, (uint32_t)out);
    atomic_store(&r->in_channels, (uint32_t)in);
    atomic_store(&r->rate_hz, (uint32_t)b->rate_hz);    // last: the plug-in reads the shape once a rate is there
    BoxPublishCal(b);
}

static void BoxCheckEngineSettings(Box* b) {
    int rate, frames, channels, prefer_1ms, urbs;
    BoxReadEngineSettings(b, &rate, &frames, &channels, &prefer_1ms, &urbs);
    const int req_ms = ReadRequestMs(b);
    const int stale = rate != b->stored_rate_hz || frames != b->buffer_frames || channels != b->channels ||
                      prefer_1ms != b->prefer_1ms || urbs != b->urbs || req_ms != b->req_ms;
    if (stale && b->idle && !HubdFwBusy(b->hash)) {
        // Nothing runs on an idle box: the settings are its own at once, and
        // Core Audio sees the shape it will open with.
        BoxLoadEngineSettings(b);
        BoxPublishIdleShape(b);
        fprintf(stderr, "hubd: %s: settings applied while idle (%d Hz, %d ch)\n", b->info.family_name, b->rate_hz,
                b->channels);
        return;
    }
    if (stale && !b->settings_stale) {
        fprintf(stderr, "hubd: %s: engine settings changed (%d Hz, %d frames, %d ch, %s, %d URBs, %d ms requests): "
                        "SIGHUP restarts the box to apply\n",
                b->info.family_name, rate, frames, channels, prefer_1ms ? "1 ms" : "0.5 ms", urbs, req_ms);
    }
    b->settings_stale = stale;
    BoxPublishCal(b);                       // Save / Reset to model in the panel: at once
}

// =====================================================================
// A box up and down
// =====================================================================

static int BoxUp(Box* b) {
    b->idle = 0;
    b->last_client_ms = EmuTickMs();         // the linger counts from here
    DevBlockOpen(b);
    if (!BoxOutEngineUp(b)) {
        fprintf(stderr, "hubd: %s: playback engine failed to open\n", b->info.family_name);
        return 0;
    }
    if (!BoxInEngineUp(b)) fprintf(stderr, "hubd: %s: no capture engine (playback only)\n", b->info.family_name);
    b->out_yielded = b->in_yielded = 0;
    b->out_revive_wait = b->in_revive_wait = 0;
    DevBlockSync(b);
    BoxPublishCal(b);
    fprintf(stderr, "hubd: %s (hw_%08x) up: %d Hz%s, %d out / %d in channels, %d frames, %s, %d URBs, %d ms requests\n",
            b->info.family_name, b->hash, b->rate_hz,
            b->rate_hz == b->stored_rate_hz ? "" : b->rate_override ? " (a direct route's)" : " (the S/PDIF input's)",
            b->out_channels, b->in_channels, b->buffer_frames,
            b->prefer_1ms ? "1 ms" : "0.5 ms", b->urbs, b->req_ms);
    return 1;
}

static void BoxDown(Box* b) {
    TapOff(b);
    BoxOutEngineDown(b);
    BoxInEngineDown(b);
    if (b->stuck) return;            // the thread still writes the counters; keep the slot
    DevBlockClose(b);
}

static int BoxRestart(Box* b) {
    if (b->stuck || HubdFwBusy(b->hash)) return 0;
    if (b->out_yielded || b->in_yielded) {
        fprintf(stderr, "hubd: %s: restart deferred, a direction is with the hub\n", b->info.family_name);
        return 0;
    }
    fprintf(stderr, "hubd: %s: restarting\n", b->info.family_name);
    BoxDown(b);
    BoxLoadEngineSettings(b);
    if (!BoxUp(b)) { BoxDown(b); fprintf(stderr, "hubd: %s: did not come back\n", b->info.family_name); return 0; }
    return 1;
}

// =====================================================================
// The 250 ms tick: handover and revival (linux/hubd's rules)
// =====================================================================

static void HandoverDirection(Box* b, int iface, int* yielded, EmusbkEngine** eng,
                              int (*up)(Box*), void (*down)(Box*), const char* what) {
    if (!*yielded) {
        // A virtual's direct route plays through this engine (vdev.h): the
        // box's playback stays with it, as a host's direct route holds a box
        // against the hub's Mixer Out on Windows. The hub retries; the route
        // lets go when its client stops.
        if (iface == 1 && VdevDirectHolds(b->hash)) return;
        // A member of a HELD aggregate (adev.h) is the hub's from the hold's
        // start: yielded at once rather than when the hub's open collides.
        if (*eng && (AdevHoldsBox(b->hash) ||
                     EmuIokitIfaceContended(b->info.interface_path, (unsigned)iface, 2000))) {
            fprintf(stderr, "hubd: %s %s: yielded to the hub%s\n", b->info.family_name, what,
                    AdevHoldsBox(b->hash) ? " (an aggregate holds it)" : "");
            down(b);
            *yielded = 1;
            if (iface == 2) TapOn(b);              // the hub's capture feeds the box's device now
        }
    } else if (!AdevHoldsBox(b->hash) &&
               !EmuIokitIfaceOwned(b->info.interface_path, (unsigned)iface) &&
               !EmuIokitIfaceContended(b->info.interface_path, (unsigned)iface, 3000) &&
               ((iface == 1 ? !b->in_yielded : !b->out_yielded) || BoxRateAgreesWithHub(b))) {
        if (iface == 2) TapOff(b);
        if (up(b)) {
            *yielded = 0;
            fprintf(stderr, "hubd: %s %s: back from the hub\n", b->info.family_name, what);
        } else if (iface == 2) {
            TapOn(b);                               // still the hub's: keep feeding from it
        }
    }
}

// Rule A on the Mac. On Windows a host opening a box's own ASIO entry
// raises the box's HELD event and the hub lets the box go and opens nothing
// on it until the host leaves; its routes wait, untouched. Here the host is
// a Core Audio client of the box's device - and nothing raised the event, so
// the hub took the box from under a playing program: the mixer's dest on a
// box a player played to at 88.2 kHz set the box to the bus's 48 kHz,
// and the program's audio came out distorted (measured 2026-11-30).
#define HOLD_GRACE_MS 3000ull
static void BoxHeldUpdate(Box* b) {
    const unsigned long long now = EmuTickMs();
    const EmuHalRegion* r = b->hal.r;
    const uint64_t io = r ? atomic_load(&r->client_out_written) + atomic_load(&r->client_in_read) : 0;
    int want;
    // A client that MOVES AUDIO: macOS starts and stops a device's IO now and
    // then without a cycle ("StopIO after 0 cycles", measured every few tens
    // of seconds on the default device) - taken for a program, each blip
    // paused the hub's routes on the box for the grace.
    if (ClientActive(b) && io != b->client_io) b->client_seen_ms = now;
    b->client_io = io;
    want = b->present && b->client_seen_ms && now - b->client_seen_ms < HOLD_GRACE_MS;
    if (want == b->held) return;
    if (want) {
        char name[80];
        EmuBoxHeldEventNameA(b->hash, name, sizeof(name));
        if (!EmuEventCreateNamed(&b->held_ev, 1, name)) return;
        b->held = 1;
        fprintf(stderr, "hubd: %s: a Core Audio client has it - the hub's routes on it wait (rule A)\n",
                b->info.family_name);
    } else {
        EmuEventClose(&b->held_ev);
        b->held = 0;
        fprintf(stderr, "hubd: %s: no Core Audio client - the hub's routes on it may run\n", b->info.family_name);
    }
    if (g_hub_started) EmusbkHubNudge();
}

// Taking a direction back from the hub while the hub still has the OTHER
// one: only at the hub's rate. A box has one clock; brought back at its own
// rate (88.2 kHz) under the hub's playback at the bus's 48 kHz, the box was
// switched under the hub and the mix came out at the wrong speed until the
// hub let go of that too (measured: a capture pair moved 3/4 and back).
static int BoxRateAgreesWithHub(const Box* b) {
    EmusbkHubStatus hs;
    if (!(b->out_yielded || b->in_yielded) || !g_hub_started) return 1;
    memset(&hs, 0, sizeof(hs));
    hs.struct_size = sizeof(hs);
    if (EmusbkHubGetStatus(&hs) != 0 || hs.bus_rate_hz <= 0) return 1;
    return hs.bus_rate_hz == b->rate_hz;
}

static void BoxReviveDirection(Box* b, int yielded, EmusbkEngine** eng, volatile int* ended,
                               int* wait, int (*up)(Box*), void (*down)(Box*), const char* what) {
    if (yielded) return;
    if (*eng) {
        const int lost = EngineDeviceLost(*eng);
        if (!lost && !*ended) return;
        fprintf(stderr, "hubd: %s %s: engine ended (%s); reopening\n",
                b->info.family_name, what, lost ? "device lost" : "thread exited");
        down(b);
        // A LOST device is usually an unplug, and IOKit terminates it
        // asynchronously: reopening at once met a box still half there and
        // spent up to 0.7 s of this queue on set-alt retries (measured
        // 2026-11-29). Rescan first and give the reopen a second; a box
        // that really left is taken down by the rescan before then.
        if (lost) { ArmRescan(); *wait = 4; return; }
        *wait = 0;
    }
    if (*wait > 0) { (*wait)--; return; }
    if (up(b)) fprintf(stderr, "hubd: %s %s: reopened\n", b->info.family_name, what);
    else       *wait = 3;              // about once a second
}

// A Core Audio client is using the box: the plug-in's StartIO set its pid
// and its IO cycles keep the heartbeat fresh.
static int ClientActive(const Box* b) {
    const EmuHalRegion* r = b->hal.r;
    uint64_t hb;
    if (!r || !atomic_load(&r->client_pid)) return 0;
    hb = atomic_load(&r->client_heartbeat);
    return hb && mach_absolute_time() >= hb && (double)(mach_absolute_time() - hb) * g_tb_ns < 2e9;
}

// HOW LONG A BOX STAYS OPEN with nobody on it - automatic (owner,
// 2026-11-30: 30 s was too long). A start on a stopped box waits up to ~1.6 s
// for its capture to settle (the 0404's start ramp), so the engines linger to
// keep a pause, a track change or a notification from paying that wait:
//   - used since it came up (a program, a direct route, the hub):  10 s;
//   - never used since it came up (just plugged in, hubd restarted, woken
//     and left):                                                    5 s.
// A box's own IdleStopSeconds, when set, still wins (0 = never stop).
#define IDLE_USED_S    10
#define IDLE_UNUSED_S  5
static int IdleSeconds(const Box* b) {
    if (b->idle_stop_s >= 0) return b->idle_stop_s;
    return b->used ? IDLE_USED_S : IDLE_UNUSED_S;
}

// The box's own engines down once no client has used it for IdleSeconds,
// unless a direction is with the hub (it is using the box) - 1 = idle now.
static int IdleCheck(Box* b) {
    const unsigned long long now = EmuTickMs();
    if (b->idle) return 1;
    if (ClientActive(b) || VdevDirectHolds(b->hash) || b->idle_stop_s == 0 || b->out_yielded || b->in_yielded) {
        b->last_client_ms = now;
        if (b->idle_stop_s != 0) b->used = 1;
        return 0;
    }
    if (now - b->last_client_ms < (unsigned long long)IdleSeconds(b) * 1000ull) return 0;
    fprintf(stderr, "hubd: %s: no Core Audio client for %d s - its engines stop until one starts\n",
            b->info.family_name, IdleSeconds(b));
    b->used = 0;
    BoxDown(b);
    b->idle = 1;
    BoxLoadEngineSettings(b);                // nothing runs: its own settings again (a direct route's rate gone)
    BoxPublishIdleShape(b);                  // what it opens with next
    return 1;
}

static void OnHandoverTick(void* ctx) {
    int i;
    (void)ctx;
    HubdFwTick();
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        if (!b->present || b->stuck) continue;
        BoxHeldUpdate(b);
        if (HubdFwBusy(b->hash)) { HalBoxHeartbeat(&b->hal); continue; }   // being updated: nothing touches it
        if (IdleCheck(b)) { HalBoxHeartbeat(&b->hal); continue; }   // nothing to revive or hand over
        BoxReviveDirection(b, b->out_yielded, &b->eng_out, &b->out_ended, &b->out_revive_wait,
                           BoxOutEngineUp, BoxOutEngineDown, "playback");
        BoxReviveDirection(b, b->in_yielded, &b->eng_in, &b->in_ended, &b->in_revive_wait,
                           BoxInEngineUp, BoxInEngineDown, "capture");
        HandoverDirection(b, 1, &b->out_yielded, &b->eng_out, BoxOutEngineUp, BoxOutEngineDown, "playback");
        HandoverDirection(b, 2, &b->in_yielded,  &b->eng_in,  BoxInEngineUp,  BoxInEngineDown,  "capture");
        DevBlockSync(b);
        HalBoxHeartbeat(&b->hal);
    }
    HalDirHeartbeat();
}

static void OnSettingsTick(void* ctx) {
    int i;
    (void)ctx;
    for (i = 0; i < g_n_boxes; i++) if (g_boxes[i].present) BoxCheckEngineSettings(&g_boxes[i]);
    if (VdevScan()) HubdXpcNotifyChanged();       // a virtual came, went or changed rate
    if (AdevScan()) HubdXpcNotifyChanged();       // an aggregate came, went, or its members moved
    if (BoxLabelsRefresh()) LabelsChanged();      // renamed in the panel
}

// =====================================================================
// Stats
// =====================================================================

static double PeakDb(int peak) {
    return peak > 0 ? 20.0 * log10((double)peak / 8388607.0) : -144.0;
}

static void OnStatsTick(void* ctx) {
    int i;
    (void)ctx;
    if (g_hub_started) {
        EmusbkHubStatus hs;
        memset(&hs, 0, sizeof(hs));
        hs.struct_size = sizeof(hs);
        if (EmusbkHubGetStatus(&hs) == 0) {
            fprintf(stderr, "hubd: hub running=%d mixer_active=%d dest=%ls members=%d bus=%d Hz "
                            "pump=%d/%d captures=%d/%d dests=%d/%d\n",
                    hs.running, hs.mixer_active, hs.dest_name, hs.n_members, hs.bus_rate_hz,
                    hs.pump_running, hs.pump_state, hs.n_capture_routes, hs.n_capture_active,
                    hs.n_dests, hs.n_dests_running);
        }
    }
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        EmusbkEngineStats so, si;
        unsigned long long now = EmuTickMs(), of = b->out_frames, inf = b->in_frames;
        double dt;
        int c, pk[4];
        if (!b->present) continue;
        dt = b->stats_ms_last ? (double)(now - b->stats_ms_last) / 1000.0 : 0.0;
        memset(&so, 0, sizeof(so)); memset(&si, 0, sizeof(si));
        if (b->eng_out) EngineGetStats(b->eng_out, &so);
        if (b->eng_in)  EngineGetStats(b->eng_in,  &si);
        for (c = 0; c < 4; c++) { pk[c] = b->in_peak[c]; b->in_peak[c] = 0; }
        fprintf(stderr, "hubd: %-11s out: %s %.0f fr/s urb_err=%u fb_bad=%u | in: %s %.0f fr/s "
                        "urb_err=%u hdr_bad=%u peak %.1f/%.1f dBFS%s\n",
                b->info.family_name,
                b->out_yielded ? "HUB " : (b->eng_out ? "own " : "down"),
                dt > 0 ? (double)(of - b->out_frames_last) / dt : 0.0,
                so.data_urbs_errored, so.fb_packets_invalid,
                b->in_yielded ? "HUB " : (b->eng_in ? "own " : "down"),
                dt > 0 ? (double)(inf - b->in_frames_last) / dt : 0.0,
                si.data_urbs_errored, si.in_hdr_bad, PeakDb(pk[0]), PeakDb(pk[1]),
                b->settings_stale ? " [settings changed]" : "");
        if (b->hal.r) {
            const EmuHalRegion* r = b->hal.r;
            fprintf(stderr, "hubd: %-11s hal: gen=%llu anchors=%llu | play: filled=%llu missing=%llu "
                            "unplaced=%llu lead=%u | client pid=%u in_missing=%llu out_late=%llu\n",
                    "",
                    (unsigned long long)atomic_load(&r->generation),
                    (unsigned long long)atomic_load(&r->clk_count),
                    (unsigned long long)atomic_load(&r->out_frames),
                    (unsigned long long)atomic_load(&r->out_missing),
                    (unsigned long long)atomic_load(&r->out_unplaced),
                    (unsigned)atomic_load(&r->out_lead_frames),
                    (unsigned)atomic_load(&r->client_pid),
                    (unsigned long long)atomic_load(&r->client_in_missing),
                    (unsigned long long)atomic_load(&r->client_out_late));
        }
        b->out_frames_last = of;
        b->in_frames_last  = inf;
        b->stats_ms_last   = now;
    }
    VdevStats();
    AdevStats();
}

// =====================================================================
// Boxes coming and going
// =====================================================================

// The attachment (interface path) of a box back from its firmware update
// that answered nothing: not asked again until it is replugged - a replug is
// a new registry entry, so a new path. Without it the retry below would
// wait out a second's timeout every 2 s on the main queue.
static wchar_t g_fw_hung_path[512];

static int BoxAdd(const EmusbkDeviceInfo* info) {
    int i;
    Box* b = NULL;
    // Back from a firmware update: asked one question first, and not brought
    // up while it answers nothing - the 0202 hangs after its reboot until it
    // is replugged, and bringing it up would wait out a minute of timeouts
    // here (fw_flash.h, HubdFwBoxHung).
    {
        const uint32_t h = EmuFnv1aHashW(info->instance_id);
        if (HubdFwAwaitingBox(h)) {
            EmuFirmwareInfo probe;
            if (wcscmp(g_fw_hung_path, info->interface_path) == 0) return 0;
            memset(&probe, 0, sizeof(probe));
            if (EmuBoxReadFirmware(info->interface_path, &probe) != 0 || !probe.valid) {
                fprintf(stderr, "hubd: %s: back from its update but not answering - it needs a replug\n",
                        info->family_name);
                wcsncpy(g_fw_hung_path, info->interface_path, 511);
                g_fw_hung_path[511] = 0;
                HubdFwBoxHung(h);
                return 0;
            }
        }
    }
    for (i = 0; i < g_n_boxes; i++) if (!g_boxes[i].present && !g_boxes[i].stuck) { b = &g_boxes[i]; break; }
    if (!b) {
        if (g_n_boxes >= HUBD_MAX_BOXES) return 0;
        b = &g_boxes[g_n_boxes++];
    }
    memset(b, 0, sizeof(*b));
    b->info = *info;
    b->hash = EmuFnv1aHashW(info->instance_id);
    EnsureDeviceKey(b->info.instance_id, b->info.family_name);
    {
        EmuFirmwareInfo fw;
        memset(&fw, 0, sizeof(fw));
        if (EmuBoxReadFirmware(b->info.interface_path, &fw) == 0) {
            if (fw.date_raw)
                snprintf(b->firmware, sizeof(b->firmware), "%d.%02d (%02d.%02d.%02d)",
                         fw.major, fw.minor, fw.day, fw.month, fw.year % 100);
            else
                snprintf(b->firmware, sizeof(b->firmware), "%d.%02d", fw.major, fw.minor);
        }
        HubdFwBoxBack(b->hash, &fw);           // the box an update just restarted, back
    }
    fprintf(stderr, "hubd: %s connected: %ls, firmware %s\n", b->info.family_name,
            b->info.instance_id, b->firmware[0] ? b->firmware : "?");
    BoxLoadEngineSettings(b);
    if (HalBoxOpen(&b->hal, EMU_HAL_KIND_BOX, b->hash, b->info.family_name, b->info.instance_id,
                   b->info.interface_path)) {
        char nm[80];
        EmuHalRegionNameA(b->hash, nm, sizeof(nm));
        fprintf(stderr, "hubd: %s: HAL region %s (%zu bytes)\n", b->info.family_name, nm, sizeof(EmuHalRegion));
        HalDirSet(&b->hal, b->hash, 1);
    } else {
        fprintf(stderr, "hubd: %s: no HAL region - the box has no Core Audio side\n", b->info.family_name);
    }
    if (!BoxUp(b)) {
        HubdFwBoxHung(b->hash);                // only while an update awaits it
        BoxDown(b);
        HalDirSet(&b->hal, b->hash, 0);
        if (!b->stuck) HalBoxClose(&b->hal);
        return 0;
    }
    b->present = 1;
    return 1;
}

// A box that is attached but did not come up is tried again: at boot hubd
// can reach a box before it answers (measured 2026-11-29: no firmware read,
// the playback engine refused; the hub's box control talked to it seconds
// later), and no hotplug event follows for a box that never left. Every 2 s,
// 15 times; then only a replug.
#define RETRY_MS    2000
#define RETRY_TRIES 15
static int g_retry_tries, g_retry_armed;

static void OnRetry(void* ctx) {
    (void)ctx;
    g_retry_armed = 0;
    Rescan();
}

// THE NUMBER BELONGS TO THE BOX (engine/emusbk_devname.h): handed out once
// and kept in the box's slot - Slots\<i>: InstanceId, Pid, Number - beside
// its identity. On Windows the ASIO registration writes the slot; the Mac has
// none, so hubd does, the first time it sees a box: with the number the box
// has at that moment (EmuDeviceNumber - the slots' numbers taken, the rest
// lowest first in instance-id order, which is what every box was called
// before slots existed here), so nothing is renamed by the slot itself.
// Without one a box's number was recomputed from the boxes connected NOW:
// one switched off renumbered the others (its "0404 (3)" passed to the box
// after it) - and a DAW keeps MIDI ports by name, the hub matches a box's
// mixer strip by it, the panel listed nothing for the box that was off and
// could not tell its model (2026-11-30). With the slot it keeps its number,
// shows as Disconnected, and Forget device frees the number.
static void SlotsEnsure(const EmusbkDeviceInfo* devs, int n) {
    int num[HUBD_MAX_BOXES], i;
    // Every number first, then the writes: each box's as it is now.
    for (i = 0; i < n && i < HUBD_MAX_BOXES; i++)
        num[i] = EmuSlotNumberFor(devs[i].instance_id, NULL, NULL) ? 0 : EmuDeviceNumber(devs, n, i);
    for (i = 0; i < n && i < HUBD_MAX_BOXES; i++) {
        wchar_t key[64], asio[64];
        int s;
        if (!num[i]) continue;
        for (s = 0; s < EMUSBK_MAX_DEVICES; s++) {
            EmuSettingsKey h;
            swprintf(key, 64, EMUSBK_REG_SLOTS_W L"\\%d", s);
            if (!EmuSettingsOpen(EMU_SETTINGS_MACHINE, key, &h)) break;          // a free slot
            EmuSettingsClose(&h);
        }
        if (s >= EMUSBK_MAX_DEVICES) {
            fprintf(stderr, "hubd: %s: no free device slot - its number is computed, not kept\n", devs[i].family_name);
            return;
        }
        EmuDeviceAsioNameW(devs[i].pid, num[i], asio, 64);
        EmuSettingsSetString(EMU_SETTINGS_MACHINE, key, L"InstanceId", devs[i].instance_id);
        EmuSettingsSetDword(EMU_SETTINGS_MACHINE, key, L"Pid", (DWORD)devs[i].pid);
        EmuSettingsSetDword(EMU_SETTINGS_MACHINE, key, L"Number", (DWORD)num[i]);
        EmuSettingsSetString(EMU_SETTINGS_MACHINE, key, L"FriendlyName", asio);
        fprintf(stderr, "hubd: %s: slot %d - number %d kept for this box from now on\n", devs[i].family_name, s, num[i]);
    }
}

static void Rescan(void) {
    EmusbkDeviceInfo devs[HUBD_MAX_BOXES];
    int n = HUBD_MAX_BOXES, i, j, changed = 0, failed = 0;
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    SlotsEnsure(devs, n);
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        int found = 0;
        if (!b->present) continue;
        for (j = 0; j < n; j++) {
            // The same box AND the same attachment: a replug inside one
            // rescan has a new registry entry, so its old engines are dead.
            if (wcscmp(devs[j].instance_id, b->info.instance_id) == 0 &&
                wcscmp(devs[j].interface_path, b->info.interface_path) == 0) { found = 1; break; }
        }
        if (!found) {
            fprintf(stderr, "hubd: %s (hw_%08x) gone\n", b->info.family_name, b->hash);
            if (b->held) { EmuEventClose(&b->held_ev); b->held = 0; b->client_seen_ms = 0; }
            VdevBoxClosing(b->hash);              // a direct route stops reading through it
            BoxDown(b);
            HalDirSet(&b->hal, b->hash, 0);
            if (!b->stuck) HalBoxClose(&b->hal);   // a stuck thread still writes into it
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
            if (BoxAdd(&devs[j])) { changed = 1; continue; }
            failed = 1;
            if (g_retry_tries < RETRY_TRIES)
                fprintf(stderr, "hubd: %s: did not come up - trying again in %d s (%d/%d)\n",
                        devs[j].family_name, RETRY_MS / 1000, g_retry_tries + 1, RETRY_TRIES);
            else
                fprintf(stderr, "hubd: %s: did not come up - giving up until it is replugged\n",
                        devs[j].family_name);
        }
    }
    if (!failed) g_retry_tries = 0;
    else if (g_retry_tries < RETRY_TRIES && !g_retry_armed) {
        g_retry_tries++;
        g_retry_armed = 1;
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)RETRY_MS * NSEC_PER_MSEC),
                         dispatch_get_main_queue(), NULL, OnRetry);
    }
    if (changed && g_hub_started) EmusbkHubNudge();
    if (changed) BoxLabelsRefresh();            // the numbers can move with a box that came or went
    if (changed) LabelsChanged();
}

// ---- the Mach service's answers (hubd_xpc.c), main queue ------------------

// Every present box's name as the panel shows it - for Core Audio (the
// plug-in's list) and CoreMIDI. 1 = one of them moved (a rename, a box
// came or went and the numbers moved, "Show original names").
static int BoxLabelsRefresh(void) {
    EmusbkDeviceInfo devs[HUBD_MAX_BOXES];
    int idx[HUBD_MAX_BOXES], n = 0, i, k, changed = 0;
    for (i = 0; i < g_n_boxes; i++) {
        if (!g_boxes[i].present) continue;
        devs[n] = g_boxes[i].info;
        idx[n++] = i;
    }
    for (k = 0; k < n; k++) {
        wchar_t w[EMUSBK_DEV_NAME_CCH + 16];
        char u[64];
        Box* b = &g_boxes[idx[k]];
        EmuBoxLabelW(devs, n, k, w, sizeof(w) / sizeof(w[0]));
        EmuWideToUtf8(w, u, sizeof(u));
        if (strcmp(u, b->label) != 0) {
            if (b->label[0]) fprintf(stderr, "hubd: %s (hw_%08x): now called \"%s\"\n", b->info.family_name, b->hash, u);
            snprintf(b->label, sizeof(b->label), "%s", u);
            changed = 1;
        }
    }
    return changed;
}

static void LabelsChanged(void) {
    HubdXpcNotifyChanged();                     // the plug-in fetches the list again
    notify_post(EMUSBK_NAMES_NOTIFY);           // the MIDI driver names its devices again
}

// A box in an aggregate (its slot and Members record) has NO DEVICE OF ITS
// OWN in Core Audio: the aggregate's device is the one programs use, and
// the box obeys the aggregate's settings - as on Windows, where a member's
// own ASIO entry refuses to open (EmuAsioDriver::init, EmuAggregateOwnerOf).
static int BoxIsMember(const Box* b) {
    wchar_t hk[32];
    swprintf(hk, 32, EMUSBK_HW_KEY_FMT_W, b->hash);
    return EmuAggregateOwnerOf(hk, NULL, 0);
}

static int XpcList(HubdXpcBox* out, int cap) {
    int i, n = 0;
    for (i = 0; i < g_n_boxes && n < cap; i++) {
        const Box* b = &g_boxes[i];
        if (!b->present || !b->hal.r || BoxIsMember(b)) continue;
        memset(&out[n], 0, sizeof(out[n]));
        out[n].hash    = b->hash;
        out[n].created = b->hal.r->created;
        snprintf(out[n].name, sizeof(out[n].name), "%s", b->info.family_name);
        snprintf(out[n].label, sizeof(out[n].label), "%s", b->label[0] ? b->label : b->info.family_name);
        EmuWideToUtf8(b->info.instance_id, out[n].uid, sizeof(out[n].uid));
        n++;
    }
    n += VdevList(out + n, cap - n);              // and the virtual endpoints
    return n + AdevList(out + n, cap - n);        // and the aggregates
}

static int XpcRegion(uint32_t hash, int* fd, uint64_t* size, uint64_t* created) {
    int i;
    if (VdevRegion(hash, fd, size, created)) return 1;
    if (AdevRegion(hash, fd, size, created)) return 1;
    for (i = 0; i < g_n_boxes; i++) {
        const Box* b = &g_boxes[i];
        if (!b->present || !b->hal.r || b->hash != hash || b->hal.map.fdp <= 0) continue;
        *fd      = b->hal.map.fdp - 1;
        *size    = sizeof(EmuHalRegion);
        *created = b->hal.r->created;
        return 1;
    }
    return 0;
}

// The plug-in's StartIO on an idle box: its engines up. 0 = running and
// settled now, 1 = starting (the service waits for XpcSettled), 2 = no such
// box, 3 = it did not start.
static int XpcWake(uint32_t hash) {
    int i;
    if (VdevRate(hash)) return VdevWake(hash);    // a virtual's timeline always runs; its direct route's box may not
    if (AdevRate(hash)) return AdevWake(hash);    // an aggregate's too: held from now, the hub runs its members
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        if (!b->present || b->hash != hash) continue;
        b->last_client_ms = EmuTickMs();
        if (HubdFwBusy(b->hash)) return 3;        // its firmware is being written
        if (b->idle) {
            fprintf(stderr, "hubd: %s: a Core Audio client starts - engines up\n", b->info.family_name);
            if (!BoxUp(b)) { BoxDown(b); b->idle = 1; return 3; }
        }
        return (b->hal.r && atomic_load(&b->hal.r->in_live) && atomic_load(&b->hal.r->in_settled)) ? 0 : 1;
    }
    return 2;
}

// ---- the control app's (hubd_xpc.h): the boxes and their restarts ----------

static int XpcListBoxes(HubdBoxInfo* out, int cap) {
    int i, n = 0;
    for (i = 0; i < g_n_boxes && n < cap; i++) {
        const Box* b = &g_boxes[i];
        HubdBoxInfo* o = &out[n];
        if (!b->present) continue;
        memset(o, 0, sizeof(*o));
        snprintf(o->key, sizeof(o->key), "hw_%08x", b->hash);
        snprintf(o->name, sizeof(o->name), "%s", b->info.family_name);
        EmuWideToUtf8(b->info.instance_id, o->instance, sizeof(o->instance));
        snprintf(o->firmware, sizeof(o->firmware), "%s", b->firmware);
        o->rate_hz        = b->rate_hz;
        o->quantum        = b->buffer_frames;
        o->out_channels   = b->eng_out ? b->out_channels : b->channels;
        o->in_channels    = b->in_channels;
        o->urbs           = b->urbs;
        o->request_ms     = b->req_ms;
        o->prefer_1ms     = b->prefer_1ms;
        o->out_yielded    = b->out_yielded;
        o->in_yielded     = b->in_yielded;
        o->idle           = b->idle;
        o->settings_stale = b->settings_stale;
        o->dropouts       = (long)BoxDropouts(b);
        o->client         = ClientActive(b) || VdevDirectHolds(b->hash);
        o->direct         = VdevDirectHolds(b->hash);
        o->program        = ClientActive(b);
        n++;
    }
    return n;
}

// 0 done, -1 no such box, -2 deferred (a direction is with the hub, or it
// did not come back) - the Linux daemon's RestartBox answers.
static int XpcRestartBox(const char* key) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        char k[16];
        if (!b->present) continue;
        snprintf(k, sizeof(k), "hw_%08x", b->hash);
        if (strcasecmp(k, key) != 0) continue;
        if (HubdFwBusy(b->hash)) return -2;
        if (b->idle) { BoxLoadEngineSettings(b); BoxPublishIdleShape(b); return 0; }   // the engines at the next start
        return BoxRestart(b) ? 0 : -2;
    }
    return -1;
}

static int XpcBoxPath(const char* key, wchar_t* path, int cap, char* family, int fcap) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        const Box* b = &g_boxes[i];
        char k[16];
        if (!b->present) continue;
        snprintf(k, sizeof(k), "hw_%08x", b->hash);
        if (strcmp(k, key) != 0) continue;
        wcsncpy(path, b->info.interface_path, (size_t)cap - 1);
        path[cap - 1] = 0;
        snprintf(family, (size_t)fcap, "%s", b->info.family_name);
        return 1;
    }
    return 0;
}

// "Update firmware...": the checks the Windows flasher makes, then the box
// stopped and handed to the flasher (fw_flash.c). HUBD_FW_START_*.
static int XpcFwStart(const char* key, const unsigned char* img, unsigned len) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        char k[16];
        if (!b->present) continue;
        snprintf(k, sizeof(k), "hw_%08x", b->hash);
        if (strcasecmp(k, key) != 0) continue;
        if (!EmuFwPidSupported(b->info.pid)) return HUBD_FW_START_MODEL;
        if (!EmuFwFindImage(img, len)) return HUBD_FW_START_UNKNOWN;
        // An aggregate's member, held or idle - the Windows flasher's rule
        // (BoxIsMember there too). The app's dialog refuses it first; this
        // is the check that guards the flash itself.
        if (BoxIsMember(b)) return HUBD_FW_START_MEMBER;
        // In use: a Core Audio program, the hub (a route, the mixer, a
        // capture), a virtual's direct route, an aggregate streaming through
        // it. Refused, never taken from it.
        if (ClientActive(b) || b->out_yielded || b->in_yielded || VdevDirectHolds(b->hash) ||
            AdevHoldsBox(b->hash) || b->stuck)
            return HUBD_FW_START_IN_USE;
        fprintf(stderr, "hubd: %s: firmware update - its engines stop\n", b->info.family_name);
        BoxDown(b);
        b->idle = 1;
        {
            const int rc = HubdFwBegin(b->hash, b->info.interface_path, img, len);
            if (rc != HUBD_FW_START_OK) b->last_client_ms = EmuTickMs();
            return rc;
        }
    }
    return HUBD_FW_START_NOT_FOUND;
}

static int XpcRestartAll(void) {
    int i, n = 0;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        if (!b->present) continue;
        if (b->idle) { BoxLoadEngineSettings(b); n++; continue; }
        if (BoxRestart(b)) n++;
    }
    return n;
}

// ---- for the direct route (vdev.h), main queue -----------------------------

HalBox* HubdBoxForKey(const wchar_t* hw_key, int* rate_hz, int* playing, int* idle, const char** name,
                      uint32_t* hash) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        wchar_t key[32];
        if (!b->present || b->stuck || !b->hal.r) continue;
        swprintf(key, sizeof(key) / sizeof(key[0]), EMUSBK_HW_KEY_FMT_W, b->hash);
        if (_wcsicmp(key, hw_key) != 0) continue;
        *rate_hz = b->rate_hz;
        *playing = b->eng_out && !b->out_yielded && !b->idle;
        *idle    = b->idle;
        *name    = b->info.family_name;
        *hash    = b->hash;
        return &b->hal;
    }
    return NULL;
}

// A direct route's source clocks the box (vdev.c DirectTick): run it at
// `rate` until HubdBoxRunFree - not stored, the box's own setting stays.
// Refused (0) while a Core Audio client uses the box (rule A: it is the
// client's), while the hub has a direction of it, or while it is flashed.
int HubdBoxRunAt(uint32_t hash, int rate) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        if (!b->present || b->hash != hash) continue;
        if (b->held || b->out_yielded || b->in_yielded || b->stuck || HubdFwBusy(hash) || EmuRateId(rate) < 0) return 0;
        if (b->rate_override == rate && b->rate_hz == rate) return 1;
        b->rate_override = rate;
        if (b->rate_hz == rate) return 1;
        fprintf(stderr, "hubd: %s: a direct route clocks it - %d Hz (its own setting %d Hz stays)\n",
                b->info.family_name, rate, b->stored_rate_hz);
        if (b->idle) { BoxLoadEngineSettings(b); BoxPublishIdleShape(b); return 1; }
        return BoxRestart(b);
    }
    return 0;
}

// The direct route let go: the box's own rate again the next time nothing
// runs on it (at once if nothing does now).
void HubdBoxRunFree(uint32_t hash) {
    int i;
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        if (!b->present || b->hash != hash || !b->rate_override) continue;
        b->rate_override = 0;
        if (b->idle) { BoxLoadEngineSettings(b); BoxPublishIdleShape(b); }
    }
}

void HubdBoxKeepAwake(uint32_t hash) {
    (void)XpcWake(hash);                  // up if idle; counts as a client now
}

static int XpcSettled(uint32_t hash) {
    int i;
    if (VdevRate(hash)) return VdevSettled(hash);
    if (AdevRate(hash)) return AdevSettled(hash);
    for (i = 0; i < g_n_boxes; i++) {
        const Box* b = &g_boxes[i];
        if (b->present && b->hash == hash)
            return b->hal.r && atomic_load(&b->hal.r->in_live) && atomic_load(&b->hal.r->in_settled);
    }
    return 0;
}

static int XpcSetRate(uint32_t hash, int rate) {
    int i;
    if (EmuRateId(rate) < 0) return 2;
    if (AdevRate(hash)) {
        // An aggregate: its own rate, rebuilt now so the device moves while
        // the client waits.
        const int r = AdevSetRate(hash, rate);
        if (r == 0 && AdevScan()) HubdXpcNotifyChanged();
        return r;
    }
    if (VdevRate(hash)) {
        // A virtual: its own rate, unless something routes into it (vdev.c
        // SinkRate). Applied now, so the device moves while the client waits.
        const int r = VdevSetRate(hash, rate);
        if (r == 0 && VdevScan()) HubdXpcNotifyChanged();
        return r;
    }
    for (i = 0; i < g_n_boxes; i++) {
        Box* b = &g_boxes[i];
        wchar_t safe[128], key[200];
        if (!b->present || b->hash != hash) continue;
        if (rate == b->stored_rate_hz && rate == b->rate_hz) return 0;      // already
        // Stored as the panel stores it: the box's own setting.
        SanitiseInstanceForKey(b->info.instance_id, safe, sizeof(safe) / sizeof(safe[0]));
        swprintf(key, sizeof(key) / sizeof(key[0]), EMUSBK_REG_DEVICES_FMT_W, safe);
        if (!EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"SampleRate", (DWORD)rate)) return 3;
        fprintf(stderr, "hubd: %s: a Core Audio client asked for %d Hz\n", b->info.family_name, rate);
        return BoxRestart(b) ? 0 : 3;
    }
    return 1;
}

// ---- hotplug: IOKit notifications on the main queue --------------------

static IONotificationPortRef g_notify;
static int g_rescan_armed;

static void OnRescan(void* ctx) {
    (void)ctx;
    g_rescan_armed = 0;
    Rescan();
}

static void ArmRescan(void) {
    if (g_rescan_armed) return;
    g_rescan_armed = 1;
    // A box enumerates in several steps, and its interfaces are published
    // after the device: half a second, as on Linux.
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC),
                     dispatch_get_main_queue(), NULL, OnRescan);
}

static void OnDeviceNotification(void* refcon, io_iterator_t it) {
    io_service_t s;
    int any = 0;
    (void)refcon;
    while ((s = IOIteratorNext(it)) != IO_OBJECT_NULL) { IOObjectRelease(s); any = 1; }   // drains = re-arms
    if (any) ArmRescan();
}

static int HotplugStart(void) {
    static const unsigned pids[] = { 0x3F02, 0x3F04, 0x3F0A, 0x3F19 };
    unsigned i;
    int k;
    g_notify = IONotificationPortCreate(kIOMainPortDefault);
    if (!g_notify) return 0;
    IONotificationPortSetDispatchQueue(g_notify, dispatch_get_main_queue());
    for (i = 0; i < sizeof(pids) / sizeof(pids[0]); i++) {
        for (k = 0; k < 2; k++) {
            CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
            SInt32 vid = 0x041E, pid = (SInt32)pids[i];
            CFNumberRef nv = CFNumberCreate(NULL, kCFNumberSInt32Type, &vid);
            CFNumberRef np = CFNumberCreate(NULL, kCFNumberSInt32Type, &pid);
            io_iterator_t it = IO_OBJECT_NULL;
            CFDictionarySetValue(m, CFSTR("idVendor"), nv);
            CFDictionarySetValue(m, CFSTR("idProduct"), np);
            CFRelease(nv); CFRelease(np);
            if (IOServiceAddMatchingNotification(g_notify, k ? kIOTerminatedNotification : kIOFirstMatchNotification,
                                                 m, OnDeviceNotification, NULL, &it) == KERN_SUCCESS) {
                io_service_t s;
                while ((s = IOIteratorNext(it)) != IO_OBJECT_NULL) IOObjectRelease(s);   // arm
            }
        }
    }
    return 1;
}

// =====================================================================
// Signals and main
// =====================================================================

static void Shutdown(void* ctx) {
    int i;
    (void)ctx;
    fprintf(stderr, "hubd: stopping\n");
    if (g_hub_started) EmusbkHubStop();
    VdevShutdown();
    AdevShutdown();
    for (i = 0; i < g_n_boxes; i++) {
        if (!g_boxes[i].present) continue;
        BoxDown(&g_boxes[i]);
        HalDirSet(&g_boxes[i].hal, g_boxes[i].hash, 0);
        if (!g_boxes[i].stuck) HalBoxClose(&g_boxes[i].hal);
    }
    HalDirClose();
    exit(0);
}

static void OnHup(void* ctx) {
    int i;
    (void)ctx;
    for (i = 0; i < g_n_boxes; i++) if (g_boxes[i].present && g_boxes[i].settings_stale) BoxRestart(&g_boxes[i]);
}

static void OnSignal(int sig, dispatch_function_t fn) {
    dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sig, 0,
                                                 dispatch_get_main_queue());
    signal(sig, SIG_IGN);
    dispatch_source_set_event_handler_f(s, fn);
    dispatch_resume(s);
}

static void Every(unsigned ms, dispatch_function_t fn) {
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC),
                              (uint64_t)ms * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler_f(t, fn);
    dispatch_resume(t);
}

static void Usage(void) {
    fprintf(stderr,
        "emusbk-hubd %s [--rate=HZ] [--buffer=FRAMES] [--channels=2|4] [--poll=500|1000] [--urbs=N]\n"
        "            [--tone=HZ] [--amp=0..1] [--no-hub] [--stats=SECONDS]\n"
        "  Owns every E-mu box present, both directions, and runs the routing hub.\n"
        "  Each box runs with its own settings from the store (Devices/<id>: SampleRate,\n"
        "  PreferredBufferFrames, OutputChannels, UsbPollModeUs, UrbsInFlight); an option\n"
        "  here pins that value for every box. Until the HAL plug-in exists a box's own\n"
        "  playback plays silence (or --tone on outputs 1/2) and its capture is metered.\n"
        "  SIGHUP restarts the boxes whose settings changed; SIGINT/SIGTERM stop.\n",
        HUBD_VERSION);
}

int main(int argc, char** argv) {
    int i, up = 0;
    // Wide text the UTF-8 way (Apple's swprintf writes nothing for a
    // character past ASCII in the "C" locale - the hub's status words carry
    // em dashes). LC_CTYPE only.
    if (!setlocale(LC_CTYPE, "UTF-8")) setlocale(LC_CTYPE, "en_US.UTF-8");
    for (i = 1; i < argc; i++) {
        if (sscanf(argv[i], "--rate=%d", &g_cli.rate) == 1) continue;
        if (sscanf(argv[i], "--buffer=%d", &g_cli.buffer) == 1) continue;
        if (sscanf(argv[i], "--channels=%d", &g_cli.channels) == 1) continue;
        if (sscanf(argv[i], "--poll=%d", &g_cli.poll_us) == 1) continue;
        if (sscanf(argv[i], "--urbs=%d", &g_cli.urbs) == 1) continue;
        if (sscanf(argv[i], "--tone=%lf", &g_tone_hz) == 1) continue;
        if (sscanf(argv[i], "--amp=%lf", &g_tone_amp) == 1) continue;
        if (sscanf(argv[i], "--stats=%d", &g_stats_s) == 1) continue;
        if (strcmp(argv[i], "--no-hub") == 0) { g_no_hub = 1; continue; }
        Usage();
        return 2;
    }
    if (g_tone_amp < 0) g_tone_amp = 0;
    if (g_tone_amp > 1) g_tone_amp = 1;
    setvbuf(stderr, NULL, _IOLBF, 0);
    {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        g_tb_ns = (double)tb.numer / (double)tb.denom;
    }
    fprintf(stderr, "hubd: emusbk-hubd %s, pid %d\n", HUBD_VERSION, (int)getpid());

    OnSignal(SIGINT,  Shutdown);
    OnSignal(SIGTERM, Shutdown);
    OnSignal(SIGHUP,  OnHup);

    if (!HalDirOpen()) fprintf(stderr, "hubd: no HAL directory - the plug-in cannot find the boxes\n");
    {
        const HubdXpcHost xh = { XpcList, XpcRegion, XpcSetRate, XpcWake, XpcSettled,
                                 XpcListBoxes, XpcRestartBox, XpcRestartAll, XpcBoxPath, XpcFwStart, HUBD_VERSION };
        HubdXpcStart(&xh);
    }
    if (!HotplugStart()) fprintf(stderr, "hubd: no IOKit notifications; boxes plugged in later are not seen\n");
    Rescan();
    VdevScan();
    for (i = 0; i < g_n_boxes; i++) if (g_boxes[i].present) up++;
    if (up == 0) fprintf(stderr, "hubd: no E-mu box present; waiting for one\n");

    // The hub AFTER our boxes hold their device blocks: its box controls
    // must find them busy on their first pass.
    if (!g_no_hub) {
        EmusbkHubSetCaptureTap(OnCaptureTap);      // a box's device keeps its input while the hub captures
        const int rc = EmusbkHubStart();
        g_hub_started = (rc == 0);
        fprintf(stderr, "hubd: hub start -> %d (0 = running, 1 = another process has it)\n", rc);
    }

    Every(250, OnHandoverTick);
    Every(1000, OnSettingsTick);
    if (g_stats_s > 0) Every((unsigned)g_stats_s * 1000u, OnStatsTick);
    dispatch_main();
}
