// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_core.c - the control panel's model for the Swift app; see panel_core.h.
//
// What each page does is the Linux app's (linux/app/devicespage.cpp,
// routerpage.cpp, matrixwidget.cpp, statuspage.cpp), call for call, so the
// two panels read and write the same store the same way.

#include "panel_core.h"
#include "hubclient.h"
#include "panel_internal.h"
#include "panel_agg.h"

#include <libproc.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>

#include "../../model/emusbk_model.h"
#include "../../model/emusbk_status_view.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_limits.h"
#include "../../engine/emusbk_settings.h"
#include "../../engine/emusbk_contract.h"
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#include <wchar.h>
#include "../../engine/emusbk_box_settings.h"
#include "../../hub/emusbk_box_status_block.h"
#include "../../engine/emusbk_fwupdate.h"
#include "../../engine/emusbk_box_hold.h"
#include "../../hub/emusbk_aggregate_cfg.h"

static EmuModel   g_m;

EmuModel* PanelModel(void) { return &g_m; }
static HubdBoxInfo g_boxes[48];               // EMU_HAL_MAX_DEVICES
static int        g_n_boxes = -1;            // -1: the daemon did not answer

static void U8(const wchar_t* w, char* out, int cap) {
    if (cap <= 0) return;
    EmuWideToUtf8(w ? w : L"", out, (size_t)cap);
}

// =====================================================================
// Life
// =====================================================================

void PanelInit(void) {
    // Wide text the UTF-8 way. Apple's swprintf, in the C library's default
    // "C" locale, refuses any character past ASCII and writes nothing: every
    // Status row carrying the shared formatters' "\u2014" (an empty cell)
    // came out blank - the Sources and Sinks tables showed headers only.
    // LC_CTYPE alone: numbers keep their "." point.
    if (!setlocale(LC_CTYPE, "UTF-8")) setlocale(LC_CTYPE, "en_US.UTF-8");
    memset(&g_m, 0, sizeof(g_m));
    HubClientInstall(&g_m);
    PanelReload();
    PanelHubTick();
}

void PanelReload(void) {
    VirtualsEnumerate(&g_m);
    DevicesEnumerate(&g_m);
    // MEMBERSHIP for every device before anything reads a row (Windows
    // DevListPopulate fills it the same way; the model leaves it to the panel).
    memset(g_m.dev_aggregated, 0, sizeof(g_m.dev_aggregated));
    for (int d = 0; d < g_m.n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
        wchar_t hk[32], owner[80];
        DevHwKey(&g_m, d, hk, 32);
        g_m.dev_aggregated[d] = AggregateOwnerOf(&g_m, hk, owner, 80) ? 1 : 0;
    }
    RoutingLoadAll(&g_m);
    PanelAggEnforceClockRule();
}

int PanelHubTick(void) {
    memset(&g_m.hub, 0, sizeof(g_m.hub));
    g_m.hub.struct_size = sizeof(g_m.hub);
    // The client keeps the hub's C convention: 0 = filled (hubclient.h).
    g_m.hub_valid = g_m.hub_api.get_status && g_m.hub_api.get_status(&g_m.hub) == 0;
    g_n_boxes = HubClientListBoxes(g_boxes, (int)(sizeof(g_boxes) / sizeof(g_boxes[0])));
    return g_m.hub_valid;
}

void PanelVersion(char* out, int cap) {
    if (cap > 0 && !HubClientVersion(out, (size_t)cap)) out[0] = 0;
}

int PanelBusRunning(void) { return g_m.hub_valid && g_m.hub.pump_running; }

void PanelOnChanged(dispatch_queue_t q, void (*cb)(void* ctx), void* ctx) {
    HubClientOnChanged(q, cb, ctx);
}

// =====================================================================
// Devices (devicespage.cpp)
// =====================================================================

int PanelDevCount(void) { return g_m.n_devs; }

static const HubdBoxInfo* BoxFor(const char* key) {
    int i;
    for (i = 0; i < g_n_boxes; i++) if (strcasecmp(g_boxes[i].key, key) == 0) return &g_boxes[i];
    return NULL;
}

static void DeviceKey(const wchar_t* instance, wchar_t* out, size_t cch);
void PanelDeviceKey(const wchar_t* instance, wchar_t* out, size_t cch) {
    DeviceKey(instance, out, cch);
}

static void DeviceKey(const wchar_t* instance, wchar_t* out, size_t cch) {
    wchar_t safe[128];
    SanitiseInstanceForKey(instance, safe, sizeof(safe) / sizeof(safe[0]));
    swprintf(out, cch, EMUSBK_REG_DEVICES_FMT_W, safe);
}

static int Dword(const wchar_t* inst, const wchar_t* name, int dflt) {
    DWORD v = 0;
    return ReadDeviceDword(inst, name, &v) ? (int)v : dflt;
}

static void DevCells(int i, PanelDev* d);

int PanelDevGet(int i, PanelDev* d) {
    const EmusbkDeviceInfo* dev;
    const EmuDeviceCaps* caps;
    const wchar_t* inst;
    wchar_t key[40] = L"";
    const HubdBoxInfo* hb;
    if (i < 0 || i >= g_m.n_devs || !d) return 0;
    memset(d, 0, sizeof(*d));
    dev  = &g_m.devs[i];
    inst = dev->instance_id;
    caps = EmuDeviceCapsForPid(dev->pid);

    snprintf(d->name, sizeof(d->name), "%s", dev->family_name);
    DevHwKey(&g_m, i, key, sizeof(key) / sizeof(key[0]));
    U8(key, d->key, sizeof(d->key));
    U8(inst, d->uid, sizeof(d->uid));
    d->present = g_m.dev_present[i];
    snprintf(d->state, sizeof(d->state), "%s",
             !d->present ? "not connected" : g_m.dev_aggregated[i] ? "in an aggregate" : "connected");

    d->rate         = (int)IdleDefaultRate(inst);
    d->buffer       = (int)IdleDefaultBuffer(inst);
    d->urbs         = (int)IdleDefaultUrbs(inst);
    d->poll_us      = Dword(inst, L"UsbPollModeUs", 500) >= 1000 ? 1000 : 500;
    d->channels     = Dword(inst, L"OutputChannels", 2) == 4 ? 4 : 2;
    d->request_ms   = Dword(inst, L"UsbRequestMs", 1);
    if (d->request_ms != 2 && d->request_ms != 4) d->request_ms = 1;
    d->hp_source    = Dword(inst, L"HeadphoneSource", 0);
    d->clock_source = Dword(inst, L"ClockSource", 0);
    d->spdif_format = Dword(inst, L"SpdifFormat", 0);
    d->soft_limit   = Dword(inst, L"SoftLimit", 0) != 0;
    d->force_buffer = Dword(inst, EMU_BOXSET_FORCE_BUFFER, 0) != 0;
    d->auto_sync    = Dword(inst, EMU_BOXSET_AUTOSYNC, 1) != 0;       // on by default, as the page

    d->has_hp    = caps && caps->supports_hp_source;
    d->has_clock = caps && caps->supports_multi_clock;
    d->has_spdif = caps && caps->supports_spdif_format;
    d->has_limit = caps && caps->supports_soft_limit;
    d->has_4ch   = caps && caps->supports_4ch;
    // The headphone source and the S/PDIF format describe channels 3-4: in
    // stereo mode they read as their defaults (the contract's rule, the one
    // the ASIO dialog and the Linux page grey by).
    if (!EmuHpSourceApplies(caps, d->channels))    d->hp_source = 0;
    if (!EmuSpdifFormatApplies(caps, d->channels)) d->spdif_format = 0;

    // The poll choice, by the contract's rules (devicespage.cpp's).
    if (EmuForcesHs3(d->rate, d->channels)) {
        d->poll_forced = 500;
        snprintf(d->poll_note, sizeof(d->poll_note),
                 "%.1f kHz with %d channels needs more than one millisecond's worth of data per "
                 "transaction, so only the 0.5 ms form exists.", d->rate / 1000.0, d->channels);
    } else if (EmuHs3StallsCapture(dev->pid, d->rate)) {
        d->poll_forced = 1000;
        snprintf(d->poll_note, sizeof(d->poll_note),
                 "This box stops capturing when it plays on the 0.5 ms form at a fractional rate, "
                 "and the daemon runs both directions, so playback uses 1 ms here.");
    }

    hb = BoxFor(d->key);
    if (hb) {
        snprintf(d->firmware, sizeof(d->firmware), "%s", hb->firmware);
        d->running        = 1;
        d->idle           = hb->idle;
        d->out_with_hub   = hb->out_yielded;
        d->in_with_hub    = hb->in_yielded;
        d->settings_stale = hb->settings_stale;
        d->dropouts       = hb->dropouts;
        d->client         = hb->client;
    } else {
        d->dropouts = -1;
    }
    DevCells(i, d);
    return 1;
}

int PanelDevApply(int i, const PanelDev* s) {
    const EmusbkDeviceInfo* dev;
    const EmuDeviceCaps* caps;
    wchar_t key[240];
    if (i < 0 || i >= g_m.n_devs || !s) return 0;
    dev  = &g_m.devs[i];
    caps = EmuDeviceCapsForPid(dev->pid);
    DeviceKey(dev->instance_id, key, sizeof(key) / sizeof(key[0]));
#define PUT(name, v) EmuSettingsSetDword(EMU_SETTINGS_USER, key, name, (DWORD)(v))
    PUT(L"SampleRate",            s->rate);
    PUT(L"PreferredBufferFrames", s->buffer);
    PUT(L"UrbsInFlight",          s->urbs);
    PUT(L"UsbPollModeUs",         s->poll_us);
    PUT(L"OutputChannels",        (caps && caps->supports_4ch) ? s->channels : 2);
    PUT(L"UsbRequestMs",          s->request_ms);
    // Only what this model has: a value for a control the box has not got
    // would be sent, and a STALL is how this firmware says "no such control".
    if (caps && caps->supports_hp_source)    PUT(L"HeadphoneSource", EmuHpSourceApplies(caps, s->channels) ? s->hp_source : 0);
    if (caps && caps->supports_multi_clock)  PUT(L"ClockSource",     s->clock_source);
    if (caps && caps->supports_spdif_format) PUT(L"SpdifFormat",     EmuSpdifFormatApplies(caps, s->channels) ? s->spdif_format : 0);
    if (caps && caps->supports_soft_limit)   PUT(L"SoftLimit",       s->soft_limit ? 1 : 0);
    if (caps && caps->supports_multi_clock)  PUT(EMU_BOXSET_AUTOSYNC, s->auto_sync ? 1 : 0);
    PUT(EMU_BOXSET_FORCE_BUFFER, s->force_buffer ? 1 : 0);
#undef PUT
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
    return 1;
}

int PanelDevRestart(int i) {
    wchar_t key[40] = L"";
    char k[40];
    if (i < 0 || i >= g_m.n_devs) return -1;
    DevHwKey(&g_m, i, key, sizeof(key) / sizeof(key[0]));
    U8(key, k, sizeof(k));
    return HubClientRestartBox(k);
}

// ---- the Windows Devices list's cells -----------------------------------------

int  PanelShowOriginalNames(void)       { return DeviceLabelsShowOriginal(); }
void PanelSetShowOriginalNames(int on)  { DeviceLabelsSetShowOriginal(on); PanelReload(); }

int PanelDevRename(int i, const char* name) {
    wchar_t w[80];
    int code;
    if (i < 0 || i >= g_m.n_devs) return -1;
    EmuUtf8ToWide(name ? name : "", w, 80);
    code = DeviceLabelCheck(&g_m, i, w);
    if (code != EMU_NAME_OK) return code;
    if (!DeviceLabelSet(&g_m, i, w)) return -2;
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
    PanelReload();
    return 0;
}

// Forget a disconnected box (Windows ForgetDeviceAction): its slot - its
// number is free again, and it is new hardware if it ever returns - and
// everything keyed to its identity: its routing row, its column in every
// other row, its settings, its panel name, its output delay.
int PanelDevForget(int i) {
    wchar_t key[240], inst[128], hk[40], rk[200];
    int s;
    if (i < 0 || i >= g_m.n_devs || g_m.dev_present[i]) return 0;
    wcsncpy_s(inst, 128, g_m.devs[i].instance_id, _TRUNCATE);
    for (s = 0; s < EMUSBK_MAX_DEVICES; s++) {
        wchar_t sk[64], bound[128] = L"";
        swprintf(sk, 64, EMUSBK_REG_SLOTS_W L"\\%d", s);
        if (EmuSettingsGetString(EMU_SETTINGS_MACHINE, sk, L"InstanceId", bound, 128) && _wcsicmp(bound, inst) == 0)
            EmuSettingsDeleteKey(EMU_SETTINGS_MACHINE, sk);
    }
    DevHwKey(&g_m, i, hk, 40);
    swprintf(rk, 200, EMUSBK_REG_ROUTING_W L"\\%ls", hk);
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, rk);
    RoutingColValueDelete(hk);
    OutDelayClear(&g_m, hk);
    DeviceKey(inst, key, sizeof(key) / sizeof(key[0]));
    EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
    DeviceLabelForget(inst);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
    PanelReload();
    return 1;
}

// The Devices list's "In use by", "Status", "Channels" and tint, from what the
// daemon says of the box (devtab.c's DevListWriteDeviceCells, in the Mac's
// terms: a box is the hub's, Core Audio's, or nobody's).
// Does the hub play box i (the mixer's output into it) right now - the
// model's rule, the Router's tint (MatrixColHubOwned).
static int HubPlays(int i) {
    wchar_t hk[40];
    // An aggregate's member has no column of its own (its index would land
    // in the aggregates' block): the hub names it among its destinations
    // when it plays it - for the aggregate, or mirrored.
    if (i < EMU_MODEL_MAX_DEVS && g_m.dev_aggregated[i]) {
        const EmusbkHubStatus* h = &g_m.hub;
        if (!g_m.hub_valid || !h->pump_running || h->pump_state != EMUSBK_HUB_PUMP_RUNNING) return 0;
        DevHwKey(&g_m, i, hk, 40);
        return h->dest_all_keys[0] ? wcsstr(h->dest_all_keys, hk) != NULL : _wcsicmp(h->dest_hw_key, hk) == 0;
    }
    return MatrixColHubOwned(&g_m, 1 + g_m.n_virtuals + i);
}

// Does the hub capture box i into the mixer right now: a hardware member,
// by the hub's name for the box ("0404 (2)"), streaming.
static int HubCaptures(int i) {
    const EmusbkHubStatus* h = &g_m.hub;
    int k;
    if (!g_m.hub_valid) return 0;
    for (k = 0; k < h->n_mem_info && k < EMUSBK_MAX_MIXER_MEMBERS; k++)
        if (h->mem_is_hw[k] && h->mem_info[k].live == EMU_MEMBER_STREAMING &&
            _wcsicmp(h->mem_info[k].name, g_m.dev_name[i]) == 0) return 1;
    return 0;
}

// A member of an aggregate a program streams on: the hub runs EVERY member
// for it (each pair's destination and capture), whether hubd's own engine
// handed the box over (out_with_hub) or the box was idle and the hub simply
// opened it - which left three of four members reading Idle (2026-11-30).
static int MemberStreams(int i) {
    wchar_t hk[40], owner[80];
    int streaming = 0;
    if (i >= EMU_MODEL_MAX_DEVS || !g_m.dev_aggregated[i] || !g_m.dev_present[i]) return 0;
    DevHwKey(&g_m, i, hk, 40);
    if (!AggregateOwnerOf(&g_m, hk, owner, 80)) return 0;
    AggregateLiveState(owner, &streaming, NULL, NULL);
    return streaming;
}

static void DevCells(int i, PanelDev* d) {
    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(g_m.devs[i].pid);
    U8(g_m.dev_label[i][0] ? g_m.dev_label[i] : L"", d->label, sizeof(d->label));
    if (!d->label[0]) snprintf(d->label, sizeof(d->label), "%s", d->name);
    {
        // The list's Device cell carries the output delay (the Windows row:
        // "  (+%.1fms)"); the settings window's title does not.
        wchar_t key[40];
        DevHwKey(&g_m, i, key, 40);
        d->out_delay_us = (long)OutDelayAppliedUs(key);
    }
    snprintf(d->in_use, sizeof(d->in_use), "-");
    if (!d->present) {
        snprintf(d->status, sizeof(d->status), "Disconnected");
        d->tint = PANEL_TINT_RED;
    } else if (d->out_with_hub || d->in_with_hub || HubPlays(i) || HubCaptures(i) || MemberStreams(i)) {
        // THE HUB HAS IT - handed over by hubd (it was running), or opened
        // by the hub straight away (it was idle: nothing to hand over, so
        // hubd's own report said "idle" while the mixer played the box).
        // Named as Windows names it (HubOwnerLabelFor): the Router tick that
        // holds it, its direction spelled out.
        const int col = 1 + g_m.n_virtuals + i;
        char who[160] = "";
        if (i < EMU_MODEL_MAX_DEVS && g_m.dev_aggregated[i]) {
            PanelAggMemberLabel(i, who, sizeof(who));    // "<aggregate> 3/4 - synced"
        } else {
            if (col < EMU_MODEL_MATRIX_N && g_m.routing[0][col]) snprintf(who, sizeof(who), "Mixer->DST");
            if (col < EMU_MODEL_MATRIX_N && g_m.routing[col][0])
                snprintf(who + strlen(who), sizeof(who) - strlen(who), "%sSRC->Mixer", who[0] ? " + " : "");
        }
        snprintf(d->status, sizeof(d->status), "Streaming");
        snprintf(d->in_use, sizeof(d->in_use), "%s", who[0] ? who : "emusbk hub");
        d->tint = PANEL_TINT_GREEN;
    } else if (d->running && !d->idle && d->client) {
        snprintf(d->status, sizeof(d->status), "Streaming");
        snprintf(d->in_use, sizeof(d->in_use), "Core Audio");
        d->tint = PANEL_TINT_GREEN;
    } else if (d->running && !d->idle) {
        // No program has it: the daemon keeps its engines up for
        // a few seconds after the last one - 10 s after use, 5 s unused (hubd IdleSeconds), so the next start is
        // instant and clean. Open, as Windows says of a box opened but not
        // streaming; held by nobody.
        snprintf(d->status, sizeof(d->status), "Open");
        d->tint = PANEL_TINT_YELLOW;
    } else {
        snprintf(d->status, sizeof(d->status), "Idle");
    }
    // NOT ANSWERING (2026-12-01): hubd's box thread has backed this box off
    // because its control requests time out (the status block's
    // not_answering). It may still be listed as streaming - its pipes can
    // outlive its control endpoint - but nothing the panel or the hub sends
    // it lands; on Windows only the S/PDIF row said so, and never for a 0204.
    // Usually a replug or a power cycle clears it.
    if (d->present && EmusbkBoxNotAnswering(EmuFnv1aHashW(g_m.devs[i].instance_id))) {
        snprintf(d->status, sizeof(d->status), "Not answering");
        d->tint = PANEL_TINT_RED;
    }
    // A member says which aggregate and pair it is, and its clock role,
    // whatever it is doing (Windows: AggregateMemberLabel in its In use).
    if (d->present && i < EMU_MODEL_MAX_DEVS && g_m.dev_aggregated[i] && strcmp(d->in_use, "-") == 0)
        PanelAggMemberLabel(i, d->in_use, sizeof(d->in_use));
    snprintf(d->channels_text, sizeof(d->channels_text), "%d/%d",
             (d->channels == 4 && caps && caps->supports_4ch_in) ? 4 : 2, d->channels);
    d->in_ch_4 = (caps && caps->supports_4ch_in) ? 4 : 2;

    // The S/PDIF readout, in the settings page's words (PanelRefreshSpdifStatus).
    if (!caps || !caps->supports_multi_clock) {
        snprintf(d->spdif, sizeof(d->spdif), "absent on this device");
    } else {
        EmusbkBoxStatusRow row;
        if (!d->present || !EmusbkBoxStatusRead(EmuFnv1aHashW(g_m.devs[i].instance_id), &row))
            snprintf(d->spdif, sizeof(d->spdif), d->present ? "unknown - hub service not running" : "-");
        else if (!row.spdif_read)
            snprintf(d->spdif, sizeof(d->spdif), "unknown - the device is not answering");
        else if (row.spdif_rate_hz == 0)
            snprintf(d->spdif, sizeof(d->spdif), "no signal");
        // THE CLOCK THE BOX IS ON: what the hub last SENT it (an aggregate on
        // hardware sync sets its slaves to External, overriding the stored
        // choice - Windows: "a box an aggregate clocks shows what the HUB
        // sent it"); the stored one only before the hub has sent any. Rates
        // compared as the lock is derived - the box's rate-id against the
        // input's - not against the stored rate, which an aggregate overrides.
        else if (row.clock_sent >= 0 ? row.clock_sent == 1 : d->clock_source != 0)
            snprintf(d->spdif, sizeof(d->spdif), "%ld Hz (%s)", (long)row.spdif_rate_hz, row.spdif_locked ? "locked" : "not locked");
        else
            snprintf(d->spdif, sizeof(d->spdif), "%ld Hz (Internal, rates %s)", (long)row.spdif_rate_hz,
                     row.spdif_locked ? "match" : "differ");
    }
}

int PanelDevDumpDescriptor(int i, int probe, char* path, int cap) {
    PanelDev d;
    char why[128];
    char* text;
    const char* tmp = getenv("TMPDIR");
    FILE* f;
    if (cap > 0) path[0] = 0;
    if (!PanelDevGet(i, &d) || !d.present) { snprintf(path, (size_t)cap, "the device is not connected"); return 0; }
    text = HubClientDumpDescriptor(d.key, probe, why, sizeof(why));
    if (!text) { snprintf(path, (size_t)cap, "%s", why); return 0; }
    snprintf(path, (size_t)cap, "%s/emusbk_descriptor_%d_%llu.txt", (tmp && tmp[0]) ? tmp : "/tmp",
             (int)getpid(), (unsigned long long)EmuTickMs());
    f = fopen(path, "w");
    if (!f) { free(text); snprintf(path, (size_t)cap, "the report could not be written"); return 0; }
    fputs(text, f);
    fclose(f);
    free(text);
    return 1;
}

// ---- Update firmware ------------------------------------------------------------

int PanelFwBlocked(int i) {
    PanelDev d;
    if (!PanelDevGet(i, &d) || !d.present) return 1;
    if (!EmuFwPidSupported(g_m.devs[i].pid)) return 2;
    if (i < EMU_MODEL_MAX_DEVS && g_m.dev_aggregated[i]) return 3;    // an aggregate member (Windows DEV_FW_MEMBER)
    if (strcmp(d.in_use, "-") != 0 || d.out_with_hub || d.in_with_hub) return 4;
    return 0;
}

static void Hex(const unsigned char* d, char* out) {
    int k;
    for (k = 0; k < 32; k++) snprintf(out + 2 * k, 3, "%02X", d[k]);
}

void PanelFwIntro(int i, char* out, int cap) {
    PanelDev d;
    const EmuFwImage* latest = EmuFwLatestImage();
    char sha[65] = "";
    if (!PanelDevGet(i, &d)) d.label[0] = 0;
    if (latest) Hex(latest->sha256, sha);
    snprintf(out, (size_t)cap, "Write E-MU firmware to %s. Choose the firmware file to flash.\n\n"
             "The latest firmware in the wild is v%d.%02d, SHA-256:\n%s",
             d.label[0] ? d.label : "this box", latest ? latest->major : 0, latest ? latest->minor : 0, sha);
}

void PanelFwCurrent(int i, char* out, int cap) {
    EmusbkBoxStatusRow row;
    EmuFirmwareInfo fw;
    if (i >= 0 && i < g_m.n_devs && EmusbkBoxStatusRead(EmuFnv1aHashW(g_m.devs[i].instance_id), &row) &&
        EmusbkBoxFirmware(&row, &fw))
        snprintf(out, (size_t)cap, "This box runs firmware %d.%02d (built %02d.%02d.%04d).",
                 fw.major, fw.minor, fw.day, fw.month, fw.year);
    else
        snprintf(out, (size_t)cap, "This box's firmware version could not be read.");
}

// The whole file, or NULL (and why, in `why`).
static unsigned char* FwRead(const char* path, unsigned* len, const char** why) {
    FILE* f = fopen(path, "rb");
    long n;
    unsigned char* buf;
    *len = 0;
    *why = "The file could not be read.";
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (long)EMU_FW_IMAGE_MAX) {
        fclose(f);
        *why = n <= 0 ? "The file is empty - it will not be sent."
                      : "The file is too large to be a firmware image - it will not be sent.";
        return NULL;
    }
    buf = (unsigned char*)malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
    fclose(f);
    *len = (unsigned)n;
    return buf;
}

int PanelFwCheckFile(const char* path, char* out, int cap) {
    unsigned len;
    const char* why;
    unsigned char* buf = FwRead(path, &len, &why);
    unsigned char d[32];
    char sha[65];
    const EmuFwImage* known;
    if (!buf) { snprintf(out, (size_t)cap, "%s", why); return 0; }
    known = EmuFwFindImage(buf, len);
    EmuFwSha256(buf, len, d);
    Hex(d, sha);
    free(buf);
    if (!known) {
        snprintf(out, (size_t)cap, "SHA-256 does NOT match a known firmware - it will not be sent.\n%s", sha);
        return 0;
    }
    snprintf(out, (size_t)cap, "SHA-256 OK: E-MU USB Audio firmware %d.%02d (built %02d.%02d.%04d).\n%s",
             known->major, known->minor, known->day, known->month, known->year, sha);
    return 1;
}

int PanelFwFileVersion(const char* path) {
    unsigned len;
    const char* why;
    unsigned char* buf = FwRead(path, &len, &why);
    const EmuFwImage* known = buf ? EmuFwFindImage(buf, len) : NULL;
    free(buf);
    return known ? (known->major << 8) | known->minor : -1;
}

int PanelFwStart(int i, const char* path) {
    PanelDev d;
    unsigned len;
    const char* why;
    unsigned char* buf;
    int rc;
    if (!PanelDevGet(i, &d) || !d.present) return HUBD_FW_START_NOT_FOUND;
    buf = FwRead(path, &len, &why);
    if (!buf) return -2;
    rc = HubClientFwStart(d.key, buf, len);
    free(buf);
    return rc;
}

int PanelFwStatusGet(int* phase, unsigned* done, unsigned* total, int* intact, int* version_after,
                     char* message, int cap) {
    HubdFwStatus s;
    if (!HubClientFwStatus(&s)) return 0;
    *phase = s.phase; *done = s.parts_done; *total = s.parts_total;
    *intact = s.box_intact; *version_after = s.version_after;
    snprintf(message, (size_t)cap, "%s", s.message);
    return 1;
}

int PanelBufferChoices(int rate, int* out, int cap) {
    static const int r[6] = { 44100, 48000, 88200, 96000, 176400, 192000 };
    static const int c[6][7] = {
        {  44,  88, 176,  352,  704, 1408,  2816 }, {  48,  96, 192,  384,  768, 1536,  3072 },
        {  88, 176, 352,  704, 1408, 2816,  5632 }, {  96, 192, 384,  768, 1536, 3072,  6144 },
        { 176, 352, 704, 1408, 2816, 5632, 11264 }, { 192, 384, 768, 1536, 3072, 6144, 12288 },
    };
    int k, n = 0;
    for (k = 0; k < 6; k++) {
        if (r[k] != rate) continue;
        for (n = 0; n < 7 && n < cap; n++) out[n] = c[k][n];
        break;
    }
    return n;
}

// ---- Output delay -----------------------------------------------------------------

static int DevKey(int i, wchar_t* key) {
    if (i < 0 || i >= g_m.n_devs) return 0;
    DevHwKey(&g_m, i, key, 40);
    return key[0] != 0;
}

int PanelDelayGet(int i, int* listener, long* us, long* mm) {
    wchar_t key[40];
    int mode = EMU_DELAY_MODE_TIME, have;
    unsigned long v = 0;
    *listener = 0; *us = 0; *mm = 0;
    if (!DevKey(i, key)) return 0;
    have = OutDelayGet(key, &mode, &v, NULL);
    if (!have) return 0;
    if (mode == EMU_DELAY_MODE_LISTENER) { *listener = 1; *mm = (long)v; }
    else if (mode == EMU_DELAY_MODE_DISTANCE) *us = (long)OutDelayUsForMm(v, OutDelayTempC10());   // an old setting
    else *us = (long)v;
    return 1;
}

void PanelDelaySet(int i, int listener, long us, long mm) {
    wchar_t key[40];
    if (!DevKey(i, key)) return;
    if (listener)     OutDelaySet(&g_m, key, EMU_DELAY_MODE_LISTENER, (unsigned long)(mm < 0 ? 0 : mm));
    else if (us <= 0) OutDelayClear(&g_m, key);       // no delay is no setting
    else              OutDelaySet(&g_m, key, EMU_DELAY_MODE_TIME, (unsigned long)us);
    PanelReload();
}

long PanelDelayUsForMm(long mm, int t)  { return (long)OutDelayUsForMm((unsigned long)(mm < 0 ? 0 : mm), t); }
long PanelDelayMmForUs(long us, int t)  { return (long)OutDelayMmForUs((unsigned long)(us < 0 ? 0 : us), t); }
long PanelDelayMaxUs(void)              { return (long)EMU_DELAY_MAX_US_MODEL; }
int  PanelDelayImperial(void)           { return OutDelayImperial(); }
void PanelDelaySetImperial(int on)      { OutDelaySetImperial(on ? 1 : 0); }
int  PanelDelayTempC10(void)            { return OutDelayTempC10(); }
void PanelDelaySetTempC10(int c10)      { if (c10 != OutDelayTempC10()) OutDelaySetTempC10(&g_m, c10); }

int PanelDelayFarthest(int i, long* far_mm, char* name, int cap) {
    int d, others = 0;
    *far_mm = 0;
    if (cap > 0) name[0] = 0;
    for (d = 0; d < g_m.n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
        wchar_t hk[40];
        int md = 0;
        unsigned long v = 0;
        if (d == i || !DevKey(d, hk)) continue;
        if (!OutDelayGet(hk, &md, &v, NULL) || md != EMU_DELAY_MODE_LISTENER) continue;
        others++;
        if ((long)v > *far_mm) { *far_mm = (long)v; U8(g_m.dev_label[d], name, cap); }
    }
    return others;
}

// ---- Notifications ----------------------------------------------------------------

int PanelNotices(char* out, int cap) {
    static wchar_t buf[20 * 400];
    if (cap <= 0) return 0;
    out[0] = 0;
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, L"RecentNotices", buf, sizeof(buf) / sizeof(buf[0])))
        return 0;
    U8(buf, out, cap);
    return (int)strlen(out);
}

void PanelNoticesClear(void) {
    EmuSettingsSetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, L"RecentNotices", L"");
}

#define NOTICE_MAX 20

void PanelNoticeRecord(const char* title, const char* text) {
    static wchar_t old[NOTICE_MAX * 400], out[NOTICE_MAX * 400];
    wchar_t t[80], x[320];
    wchar_t* p;
    size_t o;
    int kept = 0;
    EmuUtf8ToWide(title ? title : "", t, 80);
    EmuUtf8ToWide(text ? text : "", x, 320);
    // Tabs and line breaks flattened: neither may split a record.
    for (p = t; *p; p++) if (*p == L'\t' || *p == L'\n' || *p == L'\r') *p = L' ';
    for (p = x; *p; p++) if (*p == L'\t' || *p == L'\n' || *p == L'\r') *p = L' ';
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, L"RecentNotices", old,
                              sizeof(old) / sizeof(old[0])))
        old[0] = 0;
    _snwprintf_s(out, sizeof(out) / sizeof(out[0]), _TRUNCATE, L"%lld\t%ls\t%ls\n",
                 (long long)time(NULL), t, x);
    o = wcslen(out);
    // The older ones after it, up to the limit.
    for (p = old; *p && kept < NOTICE_MAX - 1; kept++) {
        wchar_t* nl = wcschr(p, L'\n');
        size_t len = nl ? (size_t)(nl - p) + 1 : wcslen(p);
        if (o + len + 1 >= sizeof(out) / sizeof(out[0])) break;
        wmemcpy(out + o, p, len);
        o += len;
        out[o] = 0;
        p += len;
    }
    EmuSettingsSetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, L"RecentNotices", out);
}

int PanelNoticeTake(char* title, int tcap, char* text, int xcap) {
    wchar_t rec[600], msg[400];
    const wchar_t* ttl = NULL;
    if (tcap > 0) title[0] = 0;
    if (xcap > 0) text[0] = 0;

    if (g_m.routing_dropped) {
        _snwprintf_s(msg, 400, _TRUNCATE,
                     L"%d capture route%ls removed: a device's input reaches the Mixer column and "
                     L"nothing else. Tick the device into Mixer, and take it from the Mixer row.",
                     g_m.routing_dropped, g_m.routing_dropped == 1 ? L"" : L"s");
        g_m.routing_dropped = 0;
        ttl = L"Routing updated";
    } else if (EmuSettingsGetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, EMUSBK_REG_HOST_NOTICE_VALUE,
                                    rec, 600) && rec[0]) {
        wchar_t* f[4] = { NULL, NULL, NULL, NULL };
        wchar_t* p = rec;
        const wchar_t* said;
        unsigned long stamp, now_s;
        int nf = 0;
        EmuSettingsDeleteValue(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W, EMUSBK_REG_HOST_NOTICE_VALUE);
        // Four '|' fields, then the text - the REST of the line.
        for (; nf < 4 && p; nf++) {
            wchar_t* bar;
            f[nf] = p;
            bar = wcschr(p, L'|');
            if (bar) { *bar = 0; p = bar + 1; } else p = NULL;
        }
        said = p;
        stamp = f[0] ? wcstoul(f[0], NULL, 10) : 0;
        now_s = (unsigned long)((unsigned long long)time(NULL) & 0xFFFFFFFFull);
        if (nf != 4 || !said || (unsigned long)(now_s - stamp) > 60ul) return 0;   // old news
        {
            wchar_t subj[64];
            if (wcsncmp(f[2], L"hw_", 3) == 0) ModelHwKeyName(&g_m, f[2], subj, 64);
            else wcsncpy_s(subj, 64, f[2], _TRUNCATE);
            ttl = f[1][0] == EMU_HOST_NOTICE_CLOCK   ? L"Aggregate clock" :
                  f[1][0] == EMU_HOST_NOTICE_RATE    ? L"Rate not tried" :
                  f[1][0] == EMU_HOST_NOTICE_LOST    ? L"Device lost" :
                  f[1][0] == EMU_HOST_NOTICE_LIMITED ? L"Device opened with a limit"
                                                     : L"Device not opened";
            if (f[1][0] == EMU_HOST_NOTICE_CLOCK || f[1][0] == EMU_HOST_NOTICE_RATE)
                _snwprintf_s(msg, 400, _TRUNCATE, L"%ls: %ls", subj, said);
            else
                _snwprintf_s(msg, 400, _TRUNCATE, L"%ls, %ls: %ls", f[3], subj, said);
        }
    }
    if (!ttl) return 0;
    U8(ttl, title, tcap);
    U8(msg, text, xcap);
    PanelNoticeRecord(title, text);
    return 1;
}

// =====================================================================
// The matrix (matrixwidget.cpp)
// =====================================================================

int PanelMatrixRows(void) { return MatrixRowCount(&g_m); }
int PanelMatrixCols(void) { return MatrixColCount(&g_m); }

void PanelMatrixRowName(int r, char* out, int cap) {
    wchar_t buf[128] = L"";
    MatrixRowHeaderText(&g_m, r, buf, sizeof(buf) / sizeof(buf[0]));
    U8(buf, out, cap);
}

void PanelMatrixColName(int c, char* out, int cap) {
    wchar_t buf[128] = L"";
    MatrixColHeaderText(&g_m, c, buf, sizeof(buf) / sizeof(buf[0]));
    U8(buf, out, cap);
}

static int CellFlowing(int r, int c);
static int MatrixIndexDisconnected(int idx);
static int CellStalled(int r, int c);

int PanelMatrixCell(int r, int c) {
    int f = 0;
    if (r < 0 || c < 0 || r >= MatrixRowCount(&g_m) || c >= MatrixColCount(&g_m)) return PANEL_CELL_ABSENT;
    if (MatrixCellAbsentNv(r, c, g_m.n_virtuals)) return PANEL_CELL_ABSENT;
    if (MatrixCellForbidden(&g_m, r, c)) return PANEL_CELL_FORBIDDEN;
    if (g_m.routing[r][c]) f |= PANEL_CELL_ROUTED;
    if (g_m.routing[r][c] == 2) f |= PANEL_CELL_HELD;
    if (!g_m.routing[r][c] && MatrixCellCycleKind(&g_m, r, c)) f |= PANEL_CELL_CYCLE;
    if (g_m.routing[r][c]) f |= CellStalled(r, c) ? PANEL_CELL_STALLED : CellFlowing(r, c) ? PANEL_CELL_FLOWING : 0;
    return f;
}

void PanelMatrixClick(int r, int c) {
    const int f = PanelMatrixCell(r, c);
    if (f & (PANEL_CELL_ABSENT | PANEL_CELL_FORBIDDEN)) return;
    // The model owns the rules: the single-source eviction, the loop
    // refusal, the suspended-cell bookkeeping and the store write.
    MatrixApplyClick(&g_m, r, c);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

// ---- the Windows matrix's states (emusbk_panel_matrix.c) ----------------------

int PanelMatrixRowKind(int r) {
    if (r <= 0) return PANEL_ROW_MIXER;
    if (MatrixColIsAggregate(&g_m, r)) return PANEL_ROW_AGGREGATE;
    if (MatrixColIsVaux(&g_m, r)) return PANEL_ROW_VAUX;
    if (r - 1 < g_m.n_virtuals) return g_m.virtuals[r - 1].kind == EMU_SLOT_BRIDGE ? PANEL_ROW_BRIDGE : PANEL_ROW_ENDPOINT;
    return PANEL_ROW_DEVICE;
}
int PanelMatrixColKind(int c) { return PanelMatrixRowKind(c); }     // the matrix is square

int PanelMatrixRowVirt(int r) {
    const int k = PanelMatrixRowKind(r);
    return (k == PANEL_ROW_ENDPOINT || k == PANEL_ROW_BRIDGE || k == PANEL_ROW_VAUX) ? r - 1 : -1;
}

int PanelMatrixRowDev(int r) {
    int pb = 0;
    if (PanelMatrixRowKind(r) != PANEL_ROW_DEVICE) return -1;
    return MatrixCellDevice(&g_m, r, 0, &pb);
}

int PanelMatrixRowAgg(int r) {
    if (PanelMatrixRowKind(r) != PANEL_ROW_AGGREGATE) return -1;
    return r - MatrixAggColFirst(&g_m);
}

// The hub's name for something, as the panel shows it, against a header.
static int ShownIs(const wchar_t* hub_name, const char* header) {
    wchar_t shown[160];
    char a[200];
    size_t n = strlen(header);
    ModelShownLabel(&g_m, hub_name, shown, sizeof(shown) / sizeof(shown[0]));
    U8(shown, a, sizeof(a));
    return strncmp(a, header, n) == 0 && (a[n] == 0 || a[n] == ' ');
}

// Carrying audio now (the Windows matrix's MatrixCellFlowing, from the hub's
// status): a member into the mixer that streams, the mix into a destination
// the pump is playing, a mesh route the hub reports live.
// Is this ticked cell carrying audio - the Router's green tint. The Windows
// matrix's rules (MatrixCellFlowing): a Mixer Out -> box cell while the hub
// really plays the box (the model's MatrixColHubOwned: its pump running, the
// box among its destinations); -> a virtual while a host has it open with
// its inputs made; a source into the mixer only while it streams AND the
// mix reaches a listener. The Mac lit every Mixer Out cell while the bus
// merely ran, so an idle route looked live beside a Status page saying
// "routed, idle".
static int MixHasListener(void) {
    int c;
    for (c = 1; c < MatrixColCount(&g_m); c++)
        if (g_m.routing[0][c] == 1 && CellFlowing(0, c)) return 1;
    return 0;
}

// Is row r, ticked into the Mixer column, streaming into the mix? By name
// against the hub's member list (Windows' MatrixMixMemberStreaming).
static int MixMemberStreaming(int r) {
    const EmusbkHubStatus* h = &g_m.hub;
    char rn[160];
    int i;
    PanelMatrixRowName(r, rn, sizeof(rn));
    for (i = 0; i < h->n_mem_info && i < EMUSBK_MAX_MIXER_MEMBERS; i++)
        if (ShownIs(h->mem_info[i].name, rn)) return h->mem_info[i].live == EMU_MEMBER_STREAMING;
    return 0;
}

// Does anything flow INTO the mix? Any ticked Mixer In cell whose source
// streams (owner, 2026-12-07: a Mixer Out cell is green only with BOTH ends
// live - the hub's always-running mix lit every taken sink, a Vaux's above
// all, with nothing in it). Asked of the members directly, not through
// CellFlowing(r, 0), which asks about the listener and would come back here.
static const EmusbkHubVauxInfo* VauxRow(int c);

static int MixHasSource(void) {
    int r;
    if (!g_m.hub_valid) return 0;
    for (r = 1; r < MatrixRowCount(&g_m) && r < EMU_MODEL_MATRIX_N; r++) {
        if (g_m.routing[r][0] != 1) continue;            // unticked, or held by a rate clash
        if (MatrixCellForbidden(&g_m, r, 0)) continue;
        if (MatrixIndexDisconnected(r)) continue;
        // A Vaux row streams into the mix while its session runs, sound or
        // not: a source only while its input plays (EmuStatusNetInPlaying).
        if (MatrixColIsVaux(&g_m, r) && !EmuStatusNetInPlaying(&g_m.hub, VauxRow(r))) continue;
        if (MixMemberStreaming(r)) return 1;
    }
    return 0;
}

// The hub's agent row for Vaux column (or row) c, or NULL.
static const EmusbkHubVauxInfo* VauxRow(int c) {
    wchar_t key[100];
    if (!g_m.hub_valid || !MatrixColIsVaux(&g_m, c)) return NULL;
    _snwprintf_s(key, 100, _TRUNCATE, EMUSBK_NET_COL_PREFIX_W L"%ls", g_m.vaux[c - MatrixNetColFirst(&g_m)]);
    return EmuStatusNetRow(&g_m.hub, key);
}

static int CellFlowing(int r, int c) {
    const EmusbkHubStatus* h = &g_m.hub;
    char rn[160], cn[160];
    int i;
    if (!g_m.hub_valid || !g_m.routing[r][c] || g_m.routing[r][c] == 2) return 0;
    if (MatrixCellForbidden(&g_m, r, c)) return 0;
    // A LISTENING Vaux's column whose source runs at another rate than the
    // session's sends nothing (EmuStatusListenRateOff, Windows' rule): no
    // cell into it is green, whatever feeds it.
    if (MatrixColIsVaux(&g_m, c) && EmuStatusListenRateOff(h, VauxRow(c))) return 0;
    // A Vaux's ROW carries audio only while its input plays (packets arrive,
    // EmuStatusNetInPlaying, Windows' rule): not green on a stopped sender.
    if (r >= 1 && MatrixColIsVaux(&g_m, r) && !EmuStatusNetInPlaying(h, VauxRow(r))) return 0;
    PanelMatrixRowName(r, rn, sizeof(rn));
    PanelMatrixColName(c, cn, sizeof(cn));
    if (c == 0) {
        if (!MixHasListener()) return 0;
        return MixMemberStreaming(r);
    }
    if (r == 0) {
        // BOTH ENDS (owner, 2026-12-07): the hub runs the mix whether
        // anything feeds it or not, so a sink taking it says nothing flows.
        if (!MixHasSource()) return 0;
        // A Vaux: green once its far side is PLAYING the mix.
        if (MatrixColIsVaux(&g_m, c)) return EmuStatusNetPlaying(VauxRow(c));
        if (c - 1 >= g_m.n_virtuals) return MatrixColHubOwned(&g_m, c);
        for (i = 0; i < h->n_vin_info && i < EMUSBK_MAX_DESTINATIONS; i++)
            if (ShownIs(h->vin_info[i].name, cn)) return h->vin_info[i].owner_pid > 0 && h->vin_info[i].host_inputs > 0;
        return 0;
    }
    for (i = 0; i < h->n_mesh && i < EMUSBK_MAX_MESH_ROWS; i++)
        if (h->mesh[i].live == EMU_MEMBER_STREAMING && ShownIs(h->mesh[i].src, rn) && ShownIs(h->mesh[i].dst, cn)) return 1;
    return 0;
}

// Ticked but not carrying, and why: a rate clash (held), or a box at either
// end not connected.
static int CellStalled(int r, int c) {
    int pb = 0;
    const int dev = MatrixCellDevice(&g_m, r, c, &pb);
    if (g_m.routing[r][c] == 2) return 1;
    return dev >= 0 && dev < g_m.n_devs && !g_m.dev_present[dev];
}

int PanelMatrixCellMix(int r, int c) {
    if (r != 0 || c <= 0 || c >= MatrixColCount(&g_m) || !g_m.routing[r][c]) return -1;
    return RoutingSinkMixGet(&g_m, c);
}

void PanelMatrixSetCellMix(int c, int mix) {
    if (c <= 0) return;
    RoutingSinkMixSet(&g_m, c, mix < 0 ? 0 : mix > EMUSBK_MIX_COUNT - 1 ? EMUSBK_MIX_COUNT - 1 : mix);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

// The PAIR a routed cell plays on or reads from, where the box has two (a
// 4-channel box: 1/2 and 3/4) - the Windows matrix's selector
// (MatrixCellIsPairSink / MatrixCellIsPairSrc): a cell READING a 4-channel
// row chooses its capture pair, a cell FEEDING a 4-channel column its
// playback pair. A cell is never both (box x box is no route). One pair:
// the mixer's mirroring to several is for aggregates, which the Mac has
// not got (Apple's instead).
static int CellPairSrc(int r, int c) {
    return r > 0 && c >= 0 && g_m.routing[r][c] && RoutingSrcPairCount(&g_m, r) > 1;
}
static int CellPairSink(int r, int c) {
    return c > 0 && r >= 0 && g_m.routing[r][c] && RoutingSinkPairCount(&g_m, c) > 1;
}

int PanelMatrixCellPairCount(int r, int c) {
    if (r < 0 || c < 0 || r >= MatrixRowCount(&g_m) || c >= MatrixRowCount(&g_m)) return 0;
    if (CellPairSrc(r, c)) return RoutingSrcPairCount(&g_m, r);
    if (CellPairSink(r, c)) return RoutingSinkPairCount(&g_m, c);
    return 0;
}

int PanelMatrixCellPair(int r, int c) {
    if (!PanelMatrixCellPairCount(r, c)) return -1;
    return CellPairSrc(r, c) ? RoutingSrcPairGet(&g_m, r) : RoutingSinkPairGet(&g_m, c);
}

void PanelMatrixSetCellPair(int r, int c, int pair) {
    const int n = PanelMatrixCellPairCount(r, c);
    if (!n || pair < 0 || pair >= n) return;
    if (CellPairSrc(r, c)) RoutingSrcPairSet(&g_m, r, pair);
    else                   RoutingSinkPairSet(&g_m, c, pair);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

// MIRRORING (Windows MatrixPairMirrors): the MIXER's cell into an aggregate
// ticks any number of pairs - one mix out of several boxes. Only the mixer:
// a direct route packs one program into one box.
int PanelMatrixCellMirrors(int r, int c) {
    return r == 0 && PanelMatrixCellPairCount(r, c) > 1 && MatrixColIsAggregate(&g_m, c);
}

unsigned PanelMatrixCellPairMask(int r, int c) {
    if (!PanelMatrixCellPairCount(r, c)) return 0;
    return PanelMatrixCellMirrors(r, c) ? RoutingSinkPairMaskGet(&g_m, c) : (1u << PanelMatrixCellPair(r, c));
}

// A mirror tick toggled; the last one stays (a route lands somewhere).
void PanelMatrixToggleCellPair(int r, int c, int pair) {
    unsigned want;
    if (!PanelMatrixCellMirrors(r, c) || pair < 0 || pair >= PanelMatrixCellPairCount(r, c)) return;
    want = RoutingSinkPairMaskGet(&g_m, c) ^ (1u << pair);
    if (!want) return;
    RoutingSinkPairMaskSet(&g_m, c, want);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

// An aggregate pair's words in the menu: its box ("0404 (2)") and, on
// hardware sync, " (clock master)" for the master's - only the master's
// pair is bit-transparent. "" where the column is no aggregate.
void PanelMatrixPairNote(int r, int c, int pair, char* out, int cap) {
    const int col = (r > 0 && MatrixColIsAggregate(&g_m, r)) ? r : c;   // the aggregate end
    wchar_t mem[512], k[64], nm[80] = L"", master[64] = L"";
    const wchar_t* name;
    const wchar_t* p;
    int i = 0;
    if (cap <= 0) return;
    out[0] = 0;
    if (!MatrixColIsAggregate(&g_m, col)) return;
    name = g_m.aggregates[col - MatrixAggColFirst(&g_m)].name;
    if (!AggregateMembersGet(name, mem, 512)) return;
    for (p = mem; *p; i++) {
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (i == pair && len < 64) {
            wmemcpy(k, p, len);
            k[len] = 0;
            ModelHwKeyName(&g_m, k, nm, 80);
            break;
        }
        if (!e) break;
        p = e + 1;
    }
    {
        EmusbkAggSyncView v;
        AggregateMasterGet(name, master, 64);
        EmusbkAggSyncRead(name, mem, master, &v);
        U8(nm, out, cap);
        if (v.hw_mode && v.master == pair)
            snprintf(out + strlen(out), (size_t)(cap - (int)strlen(out)), " (clock master)");
    }
}

// A right-click anywhere in a ROUTED cell: back to neutral (Windows
// WM_RBUTTONDOWN in emusbk_panel_matrix.c) - both selectors where it has
// two: Mix0, and 1/2 alone (mirror ticks reset with it). Never the route:
// unrouting is the left button's. Nothing written where it is neutral
// already, and nothing on an empty cell - its column's mix is not shown
// there. 1 = something changed.
int PanelMatrixResetCell(int r, int c) {
    int did = 0;
    if (r < 0 || c < 0 || r >= MatrixRowCount(&g_m) || c >= MatrixRowCount(&g_m) || !g_m.routing[r][c]) return 0;
    if (r == 0 && c > 0 && RoutingSinkMixGet(&g_m, c) != 0) {
        RoutingSinkMixSet(&g_m, c, 0);
        did = 1;
    }
    if (CellPairSink(r, c) && (RoutingSinkPairGet(&g_m, c) != 0 || RoutingSinkPairMaskGet(&g_m, c) != 1u)) {
        RoutingSinkPairSet(&g_m, c, 0);              // one pair: clears the mirrors
        did = 1;
    }
    if (CellPairSrc(r, c) && RoutingSrcPairGet(&g_m, r) != 0) {
        RoutingSrcPairSet(&g_m, r, 0);
        did = 1;
    }
    if (did && g_m.hub_api.nudge) g_m.hub_api.nudge();
    return did;
}

// RULE A: does row/column `idx` name a box or an aggregate a program has
// open on its own Core Audio device? Then the hub yields it and every route
// on it is kept but PAUSED until the program lets go (Windows
// MatrixIndexHeldByHost - the hub's own two questions).
static int MatrixIndexHeld(int idx, wchar_t* what, size_t cch) {
    const int d = idx - 1 - g_m.n_virtuals;
    if (d >= 0 && d < g_m.n_devs_routable && d < EMU_MODEL_MAX_DEVS && idx < MatrixAggColFirst(&g_m)) {
        if (!g_m.dev_present[d] || !EmuBoxHeldByHostHash(EmuFnv1aHashW(g_m.devs[d].instance_id))) return 0;
        wcsncpy_s(what, cch, g_m.dev_label[d][0] ? g_m.dev_label[d] : g_m.dev_name[d], _TRUNCATE);
        return 1;
    }
    if (MatrixColIsAggregate(&g_m, idx)) {
        const wchar_t* name = g_m.aggregates[idx - MatrixAggColFirst(&g_m)].name;
        if (!EmuAggregateHeldByHost(name)) return 0;
        wcsncpy_s(what, cch, name, _TRUNCATE);
        return 1;
    }
    return 0;
}

// A row or column that is a box bound but not connected (Windows
// MatrixIndexIsDisconnectedDev): an aggregate's index is NOT a device's.
static int MatrixIndexDisconnected(int idx) {
    const int d = idx - 1 - g_m.n_virtuals;
    if (idx >= MatrixAggColFirst(&g_m)) return 0;
    return d >= 0 && d < g_m.n_devs_routable && !g_m.dev_present[d];
}

// The line that explains the mix selector, for any routed Mixer Out cell.
static void MixTipLine(int c, wchar_t* out, size_t cch) {
    swprintf(out, cch, L"\n\nMix%d goes out here \x2014 click the label to send a different mix. "
                       L"The dot is the route; the label is which mix travels it.",
             RoutingSinkMixGet(&g_m, c));
}

// Tooltip text for body cell (r, c): what the cell shows now and what a
// click would do - Windows MatrixBuildCellTip, branch for branch, in the
// Mac's words where the Mac differs (a Core Audio device, not an ASIO entry;
// rule A: a program on a box takes it from the hub).
// ---- a Vaux's tooltip lines (Windows' MatrixVauxWhere / MatrixVauxState) --

static int VauxMode(int c) {
    EmuVauxCfg cfg;
    return VauxGet(g_m.vaux[c - MatrixNetColFirst(&g_m)], &cfg) ? (int)cfg.mode : (int)EMUSBK_VAUX_MODE_NETWORK;
}

// Where Vaux `c` connects: the Netplay, this computer, or listening; its
// output and input, the latency.
static void VauxWhere(int c, wchar_t* out, size_t cch) {
    EmuVauxCfg cfg;
    wchar_t lat[40];
    if (!VauxGet(g_m.vaux[c - MatrixNetColFirst(&g_m)], &cfg)) {
        memset(&cfg, 0, sizeof(cfg));
    } else if (cfg.mode == EMUSBK_VAUX_MODE_LISTEN) {
        // The hub's port, or who connected; the latency is the other Vaux's.
        wchar_t w[160], note[200];
        if (!g_m.hub_valid) {
            wcsncpy_s(w, 160, L"the audio service is not running", _TRUNCATE);
            note[0] = 0;
        } else {
            EmuStatusListenText(&g_m.hub, VauxRow(c), w, 160, note, 200);
        }
        swprintf(out, cch, L"Listening: another computer's Vaux connects here\n%ls%ls%ls", w,
                 note[0] ? L"\n" : L"", note);
        return;
    }
    if (cfg.latency_ms) swprintf(lat, 40, L"%lu ms", (unsigned long)cfg.latency_ms);
    else                wcsncpy_s(lat, 40, L"the default", _TRUNCATE);
    if (cfg.mode == EMUSBK_VAUX_MODE_LOCAL) {
        swprintf(out, cch, L"This computer\nOutput: %ls\nInput: %ls\nLatency: %ls",
                 !cfg.endpoint[0] ? L"the system default" : cfg.endpoint_name[0] ? cfg.endpoint_name : cfg.endpoint,
                 !cfg.input[0] ? L"the system default" : cfg.input_name[0] ? cfg.input_name : cfg.input, lat);
        return;
    }
    if (!cfg.host[0]) {
        wcsncpy_s(out, cch, L"No Netplay address yet \x2014 double-click its name to set it.", _TRUNCATE);
        return;
    }
    swprintf(out, cch, L"Netplay at %ls:%lu\nOutput: %ls\nInput: %ls\nLatency: %ls", cfg.host,
             (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT),
             !cfg.endpoint[0] ? L"the Netplay's default" : cfg.endpoint_name[0] ? cfg.endpoint_name : cfg.endpoint,
             !cfg.input[0] ? L"the Netplay's default" : cfg.input_name[0] ? cfg.input_name : cfg.input, lat);
}

// Its state, with the numbers while it streams: the output (what its
// column sends), then the input (what its row receives).
static void VauxState(int c, wchar_t* out, size_t cch) {
    const EmusbkHubVauxInfo* r;
    const EmusbkHubVauxIn* q;
    int mode;
    if (!g_m.hub_valid) {
        wcsncpy_s(out, cch, L"the audio service is not running", _TRUNCATE);
        return;
    }
    r = VauxRow(c);
    q = r ? &g_m.hub.net_in[r - g_m.hub.net_info] : NULL;
    mode = VauxMode(c);
    if (r && r->state == EMUSBK_HUB_NET_STREAMING) {
        int o = swprintf(out, cch, L"%d Hz", r->rate);
        if (o > 0 && r->remote_state && mode == (int)EMUSBK_VAUX_MODE_LISTEN) {
            // No Player reports back to a listening Vaux: what was sent only.
            o += swprintf(out + o, cch - (size_t)o, L"\nOutput: %ls \x2014 %u packets sent",
                          EmuStatusNetStateFor(r, mode), r->packets);
        } else if (o > 0 && r->remote_state) {
            o += swprintf(out + o, cch - (size_t)o, L"\nOutput: %ls \x2014 %u packets sent, %u lost, "
                          L"%u underruns, servo %+d ppm", EmuStatusNetStateFor(r, mode), r->packets,
                          r->remote_lost, r->remote_underruns, r->remote_ppm);
        }
        if (o > 0 && q && q->on)
            swprintf(out + o, cch - (size_t)o, L"\nInput: %ls \x2014 %u packets in, %u lost, %u underruns, "
                     L"servo %+d ppm", q->state == EMUNET_ST_PLAYING ? L"playing" : L"buffering",
                     q->packets, q->lost, q->underruns, q->servo_ppm);
    } else {
        wcsncpy_s(out, cch, EmuStatusNetStateFor(r, mode), _TRUNCATE);
    }
}

// A Vaux's name, as a row or a column: what it is, where it connects, how
// it is doing (Windows' MatrixBuildNetHeaderTip). "" for any other name.
void PanelMatrixHeaderTip(int i, char* out, int cap) {
    wchar_t where[400], state[300], w[1200];
    int mode;
    if (cap <= 0) return;
    out[0] = 0;
    if (i < 0 || i >= MatrixColCount(&g_m) || !MatrixColIsVaux(&g_m, i)) return;
    mode = VauxMode(i);
    VauxWhere(i, where, 400);
    if (VauxRow(i)) VauxState(i, state, 300);
    else wcsncpy_s(state, 300, L"not routed \x2014 tick a cell on its row or column", _TRUNCATE);
    swprintf(w, 1200, L"Vaux %ls: %ls\n\n%ls\n\nState: %ls\n\n"
             L"Click the name to select it for Edit or Delete endpoint; double-click opens its settings.",
             g_m.vaux[i - MatrixNetColFirst(&g_m)],
             mode == (int)EMUSBK_VAUX_MODE_LOCAL
                 ? L"an audio device of this computer, both ways - its column plays on it, its row is what it records."
             : mode == (int)EMUSBK_VAUX_MODE_LISTEN
                 ? L"listening, both ways - its column plays on the computer that connects here, its row is what "
                   L"that computer sends."
                 : L"a Netplay on another computer, both ways - its column plays there, its row is that "
                   L"computer's input.",
             where, state);
    U8(w, out, cap);
}

void PanelMatrixCellTip(int r, int c, char* out, int cap) {
    wchar_t rl[64], cl[64], w[900], extra[200];
    const int nv = g_m.n_virtuals;
    if (cap <= 0) return;
    out[0] = 0;
    w[0] = 0;
    if (r < 0 || c < 0 || r >= MatrixRowCount(&g_m) || c >= MatrixColCount(&g_m)) return;
    MatrixRowHeaderText(&g_m, r, rl, 64);
    MatrixColHeaderText(&g_m, c, cl, 64);
    // The hardware area is empty space: no tip over blank canvas.
    if (MatrixCellAbsentNv(r, c, nv)) return;

    if (g_m.routing[r][c]) {
        wchar_t what[96];
        if (MatrixIndexHeld(r, what, 96) || MatrixIndexHeld(c, what, 96)) {
            swprintf(w, 900, L"%ls \x2192 %ls\n\nPAUSED - a program has %ls open through its own Core Audio device.\n"
                             L"The route is kept and starts again when it closes.", rl, cl, what);
            goto done;
        }
    }
    if (g_m.routing[r][c] && (MatrixIndexDisconnected(r) || MatrixIndexDisconnected(c))) {
        swprintf(w, 900, L"%ls \x2192 %ls\n\nINACTIVE - the device is disconnected.\n"
                         L"The routing is kept and resumes when it is connected again. Use Forget device "
                         L"on the Devices tab to drop it for good.", rl, cl);
        goto done;
    }
    if (g_m.routing[r][c] == 2) {
        const int dev = MatrixCellDevice(&g_m, r, c, NULL);
        int v_row = -1, vr = 0, bus = 0;
        const wchar_t* vn;
        MatrixDeviceClash(&g_m, dev, &v_row, &vr, &bus, NULL);
        vn = v_row > 0 ? g_m.virtuals[v_row - 1].name : L"the source";
        swprintf(w, 900, L"%ls \x2192 %ls\n\nHELD \x2014 input and output of one device must run at the same rate.\n\n"
                         L"%ls is playing to this device at %d Hz, while its input is being captured at %d Hz. "
                         L"The device has ONE clock and cannot do both, so the route you ticked LAST is held rather "
                         L"than fighting for it \x2014 the one that was already working keeps working.\n\n"
                         L"Change the rate in the application feeding %ls, or the Mixer bus rate, so the two agree. "
                         L"This route then resumes on its own.", rl, cl, vn, vr, bus, vn);
        goto done;
    }
    if (MatrixCellForbidden(&g_m, r, c)) {
        if (r == 0 && c == 0)
            swprintf(w, 900, L"Blocked: the mixer output cannot feed the mixer input\n(that would be a feedback loop).");
        else if (r >= 1 && c >= 1 && c <= nv && r == c)
            swprintf(w, 900, L"Blocked: %ls cannot feed its own input (self-loop).", rl);
        else if (r >= 1 && MatrixColIsVaux(&g_m, r))
            // The one Vaux rule: its input straight into an AGGREGATE is not
            // built yet (a box is).
            swprintf(w, 900, L"What %ls receives cannot go straight to %ls yet.\n"
                             L"Tick %ls into Mixer, then send the Mixer to %ls.", rl, cl, rl, cl);
        goto done;
    }
    // Mixer Out -> a VAUX: the mix to its far side.
    if (r == 0 && MatrixColIsVaux(&g_m, c)) {
        wchar_t where[400];
        VauxWhere(c, where, 400);
        if (g_m.routing[r][c]) {
            wchar_t state[300];
            VauxState(c, state, 300);
            swprintf(w, 900, L"Mixer \x2192 %ls: %ls\n\n%ls\nClick the dot to remove.", cl, state, where);
            MixTipLine(c, extra, 200);
            wcsncat_s(w, 900, extra, _TRUNCATE);
        } else {
            swprintf(w, 900, L"Click to send the mix to %ls.\n\n%ls", cl, where);
        }
        goto done;
    }
    // Mixer Out -> hardware or an aggregate: the hub plays the mix there.
    if (r == 0 && c > nv) {
        if (g_m.routing[r][c]) {
            const wchar_t* st = L"configured (hub starting or device busy)";
            if (MatrixColHubOwned(&g_m, c)) st = L"STREAMING now - the hub holds this device";
            else if (g_m.hub_valid && g_m.hub.pump_state == EMUSBK_HUB_PUMP_DEV_ABSENT) st = L"device not connected";
            swprintf(w, 900, L"Mixer \x2192 %ls: %ls.\nWhile checked, the hub streams the mix to this device. "
                             L"A program that opens the device itself takes it over, and this route waits until "
                             L"it closes.\nClick the dot to remove.", cl, st);
            MixTipLine(c, extra, 200);
            wcsncat_s(w, 900, extra, _TRUNCATE);
        } else {
            swprintf(w, 900, L"Click to send the mix to %ls.\nThe hub then holds this device while nothing else "
                             L"has it open, and the hub service must stay running.", cl);
        }
        goto done;
    }
    // Virtual row -> hardware column: ONE hardware output per virtual, and
    // the cell looks like the Mixer row's where several are allowed.
    if (r >= 1 && r - 1 < nv && c > nv) {
        const int n_cols = 1 + nv + g_m.n_devs_routable;
        int other = -1, c2;
        for (c2 = 1 + nv; c2 < n_cols; c2++) if (c2 != c && g_m.routing[r][c2]) { other = c2; break; }
        if (g_m.routing[r][c]) {
            swprintf(w, 900, L"Active route: %ls \x2192 %ls.\nOne hardware output per virtual \x2014 picking another "
                             L"moves it.\nFor several devices at once use the Mixer column and row.\nClick to remove.", rl, cl);
        } else if (other >= 0) {
            wchar_t ol[64];
            MatrixColHeaderText(&g_m, other, ol, 64);
            swprintf(w, 900, L"Click to MOVE %ls's output from %ls to %ls.\nA virtual drives only one device: two "
                             L"direct outputs have no drift correction and slowly slip apart.\nFor several at once, "
                             L"use the Mixer column and row.", rl, ol, cl);
        } else {
            swprintf(w, 900, L"Click to route %ls \x2192 %ls.\nOne hardware output per virtual. For several devices "
                             L"at once, tick %ls into Mixer and route the Mixer row to each.", rl, cl, rl);
        }
        goto done;
    }
    if (g_m.routing[r][c]) {
        swprintf(w, 900, L"Active route: %ls \x2192 %ls.\n%ls", rl, cl,
                 r == 0 ? L"Click the dot to remove it." : L"Click to remove it.");
        if (r == 0 && c > 0) { MixTipLine(c, extra, 200); wcsncat_s(w, 900, extra, _TRUNCATE); }
        goto done;
    }
    switch (MatrixCellCycleKind(&g_m, r, c)) {
    case 1:
        swprintf(w, 900, L"Reverse of the active route %ls \x2192 %ls.\nClick to FLIP the direction (becomes %ls \x2192 %ls).",
                 cl, rl, rl, cl);
        goto done;
    case 2:
        swprintf(w, 900, L"Blocked: %ls \x2192 %ls would close a feedback loop\nthrough the existing routes.", rl, cl);
        goto done;
    default: break;
    }
    if (c == 0)
        swprintf(w, 900, L"Click to add %ls to the mixer sum.\nThe mix plays wherever the Mixer row routes to.", rl);
    else
        swprintf(w, 900, L"Click to route %ls \x2192 %ls.\nEach destination has one source - this replaces %ls's "
                         L"current one.", rl, cl, cl);
done:
    U8(w, out, cap);
}

void PanelRoutingReset(const int* rows, int n) {
    if (n > 0) RoutingResetRows(&g_m, rows, n);
    else       RoutingResetAll(&g_m);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

int PanelHoldDevices(void) {
    DWORD v = 0;
    return EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"HoldDevice", &v) && v;
}

void PanelSetHoldDevices(int on) {
    MixerWriteDword(L"HoldDevice", on ? 1 : 0);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

// =====================================================================
// The virtual endpoints (routerpage.cpp)
// =====================================================================

int PanelVirtCount(void) { return g_m.n_virtuals; }

void PanelVirtName(int i, char* out, int cap) {
    if (i < 0 || i >= g_m.n_virtuals) { if (cap > 0) out[0] = 0; return; }
    U8(g_m.virtuals[i].name, out, cap);
}

void PanelVirtSuggest(char* out, int cap) {
    wchar_t s[80] = L"";
    VirtualSuggestName(&g_m, EMU_SLOT_VIRTUAL, s, sizeof(s) / sizeof(s[0]));
    U8(s, out, cap);
}

int PanelVirtAdd(const char* name) {
    wchar_t w[80] = L"";
    int code;
    const int slot = FirstEmptyVirtualSlot();
    if (slot < 0) return -1;
    EmuUtf8ToWide(name ? name : "", w, sizeof(w) / sizeof(w[0]));
    code = VirtualNameCheck(&g_m, w);
    if (code != EMU_NAME_OK) return code;
    if (!VirtualSlotWrite(slot, w, EMU_SLOT_VIRTUAL)) return -2;
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
    PanelReload();
    return 0;
}

const char* PanelNameRefusal(int code) {
    switch (code) {
    case EMU_NAME_EMPTY:     return "The name is empty.";
    case EMU_NAME_TOO_LONG:  return "That name is too long.";
    case EMU_NAME_BAD_CHAR:  return "A name cannot contain \\ / \" & | ^ < > % !.";
    case EMU_NAME_RESERVED:  return "That name is reserved for the mixer or a device.";
    case EMU_NAME_DUPLICATE: return "An endpoint is already called that.";
    case -1:                 return "Every endpoint slot is in use.";
    case -2:                 return "The endpoint could not be written to the settings store.";
    default:                 return "";
    }
}

void PanelVirtRemove(int i) {
    wchar_t name[80];
    int slot;
    if (i < 0 || i >= g_m.n_virtuals) return;
    wcsncpy_s(name, 80, g_m.virtuals[i].name, _TRUNCATE);
    slot = g_m.virtuals[i].slot_idx;
    // The routing, the strip and the sink mix are all keyed by the NAME:
    // purge them with the slot, or the next endpoint to take the name
    // inherits a stranger's routes.
    VirtualPurgeRouting(name);
    VirtualSlotDelete(slot);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
    PanelReload();
}

int PanelVirtFreeSlots(void) { return CountCreatableOfKind(EMU_SLOT_VIRTUAL); }

int PanelVirtBatchPreview(const char* typed, int count, char* out, int cap) {
    wchar_t w[80], names[32][80];
    char a[100], b[100];
    int n;
    if (cap <= 0) return 0;
    out[0] = 0;
    EmuUtf8ToWide(typed ? typed : "", w, 80);
    n = VirtualBatchNames(&g_m, w, count < 1 ? 1 : count, names, 32);
    if (n <= 0) return 0;
    U8(names[0], a, sizeof(a));
    if (n == 1) {
        snprintf(out, (size_t)cap, "Creates: %s", a);
    } else if (n == 2) {
        U8(names[1], b, sizeof(b));
        snprintf(out, (size_t)cap, "Creates: %s, %s  (2 endpoints)", a, b);
    } else {                        // "A, B ... Z"
        char second[100];
        U8(names[1], second, sizeof(second));
        U8(names[n - 1], b, sizeof(b));
        snprintf(out, (size_t)cap, "Creates: %s, %s \u2026 %s  (%d endpoints)", a, second, b, n);
    }
    return n;
}

int PanelVirtAddBatch(const char* typed, int count) {
    wchar_t w[80], names[32][80];
    int n, i;
    EmuUtf8ToWide(typed ? typed : "", w, 80);
    n = VirtualBatchNames(&g_m, w, count < 1 ? 1 : count, names, 32);
    if (n <= 0) return EMU_NAME_EMPTY;
    for (i = 0; i < n; i++) {
        const int code = VirtualNameCheck(&g_m, names[i]);
        const int slot = FirstEmptyVirtualSlot();
        if (code != EMU_NAME_OK) { PanelReload(); return code; }
        if (slot < 0) { PanelReload(); return -1; }
        if (!VirtualSlotWrite(slot, names[i], EMU_SLOT_VIRTUAL)) { PanelReload(); return -2; }
        VirtualsEnumerate(&g_m);                // the next check sees this one
    }
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
    PanelReload();
    return 0;
}

int PanelVirtRename(int i, const char* name) {
    wchar_t w[80], old[80];
    int code;
    if (i < 0 || i >= g_m.n_virtuals) return -1;
    EmuUtf8ToWide(name ? name : "", w, 80);
    wcsncpy_s(old, 80, g_m.virtuals[i].name, _TRUNCATE);
    if (wcscmp(old, w) == 0) return 0;
    code = VirtualNameCheck(&g_m, w);
    if (code != EMU_NAME_OK) return code;
    if (!VirtualSlotWrite(g_m.virtuals[i].slot_idx, w, g_m.virtuals[i].kind)) return -2;
    // Routing and mixer settings follow the new name (the Windows panel's order).
    VirtualRenameState(old, w);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
    PanelReload();
    return 0;
}

void PanelEndpointSettingsGet(int i, int* ms, int* force) {
    unsigned long m = 0;
    int f = 0;
    if (i >= 0 && i < g_m.n_virtuals) EndpointSettingsGet(g_m.virtuals[i].name, &m, &f);
    if (ms) *ms = (int)m;
    if (force) *force = f;
}

void PanelEndpointSettingsSet(int i, int ms, int force) {
    if (i < 0 || i >= g_m.n_virtuals) return;
    EndpointSettingsSet(g_m.virtuals[i].name, (unsigned long)(ms < 0 ? 0 : ms), force);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

// =====================================================================
// The bus rate
// =====================================================================

int  PanelBusRate(void)       { return MixerBusRateHz(); }
int  PanelBusRateCount(void)  { return EMU_MIXER_RATE_COUNT; }
int  PanelBusRateAt(int i)    { return (i >= 0 && i < EMU_MIXER_RATE_COUNT) ? kMixerRates[i] : 0; }
void PanelBusRateSet(int hz) {
    if (!MixerRateIsValid((DWORD)hz) || hz == MixerBusRateHz()) return;
    MixerRateSet((DWORD)hz);
    if (g_m.hub_api.nudge) g_m.hub_api.nudge();
}

// =====================================================================
// Status (statuspage.cpp)
// =====================================================================

#define ADD(...) do { if (n < cap) n += snprintf(out + n, (size_t)(cap - n), __VA_ARGS__); } while (0)

// The process a pid is, by its executable's name ("emusbk-hubd").
static void PidName(int pid, wchar_t* out, size_t cch) {
    char n[64] = "";
    if (pid <= 0 || proc_name(pid, n, sizeof(n)) <= 0) { wcsncpy_s(out, cch, L"", _TRUNCATE); return; }
    // hubd hosts every virtual for the Core Audio program playing into it -
    // the program is who the column means, and macOS does not name it here.
    if (strcmp(n, "emusbk-hubd") == 0) { wcsncpy_s(out, cch, L"Core Audio", _TRUNCATE); return; }
    EmuUtf8ToWide(n, out, cch);
}

// The mix a SINK takes: the column whose header names it.
static int SinkMixFor(const wchar_t* name) {
    int c;
    char want[200], cn[200];
    U8(name, want, sizeof(want));
    for (c = 1; c < MatrixColCount(&g_m); c++) {
        PanelMatrixColName(c, cn, sizeof(cn));
        if (strcmp(cn, want) == 0) return RoutingSinkMixGet(&g_m, c);
    }
    return -1;
}

static void AddW(char* out, int cap, int* n, const wchar_t* w) {
    char a[1024];
    U8(w, a, sizeof(a));
    if (*n < cap) *n += snprintf(out + *n, (size_t)(cap - *n), "%s", a);
}

// The Windows panel's Status text (emusbk_panel_status.c, HubStatusTick), its
// sections and its rows - the rows through the shared formatters
// (model/emusbk_status_view.h), so the columns line up as they do there. The
// colours are the page's (the same per-line rules).
int PanelStatusText(char* out, int cap) {
    const EmusbkHubStatus* h = &g_m.hub;
    wchar_t row[400], host[64], mixname[80];
    char a[256];
    int n = 0, i, phys = 0, virt = 0, n_sinks, n_sink_live = 0;
    if (cap <= 0) return 0;
    out[0] = 0;
    if (!g_m.hub_valid) {
        ADD("Hub service\n  not running - the launchd job com.emusbk.hubd does not answer.\n"
            "  Start it with the button below, or reinstall E-MU USB.\n");
        return n;
    }
    {
        wchar_t nrt[200];
        if (EmuStatusNotRealtimeText(h->audio_threads_not_rt, nrt, sizeof(nrt) / sizeof(nrt[0]))) {
            U8(nrt, a, sizeof(a));
            ADD("PROBLEM  %s\n\n", a);
        }
    }

    // ---- Mixer -------------------------------------------------------------
    ADD("Mixer\n");
    ADD("  Rate      %d Hz, %s\n", h->bus_rate_hz, h->pump_running ? "running" : "idle");
    ADD("  Sources   %d member%s, %d streaming\n", h->n_members, h->n_members == 1 ? "" : "s", h->n_streaming_members);
    for (i = 0; i < h->n_mem_info && i < EMUSBK_MAX_MIXER_MEMBERS; i++) (h->mem_is_hw[i] ? phys++ : virt++);
    if (phys) {
        AddW(out, cap, &n, EMU_STATUS_PHYS_HDR);
        for (i = 0; i < h->n_mem_info && i < EMUSBK_MAX_MIXER_MEMBERS; i++) {
            if (!h->mem_is_hw[i]) continue;
            ModelShownLabel(&g_m, h->mem_info[i].name, mixname, 80);
            EmuStatusFmtPhys(row, 400, mixname, PanelStripMixFor(h->mem_info[i].name), h->mem_backlog[i], h->mem_target[i],
                             h->mem_drift_ppm[i], h->mem_servoed[i], (long)h->mem_starves[i], (long)h->mem_urb_errors[i],
                             EmuStatusLivenessWord(h->mem_info[i].live));
            AddW(out, cap, &n, row);
        }
    }
    if (virt) {
        AddW(out, cap, &n, EMU_STATUS_VIRT_HDR);
        for (i = 0; i < h->n_mem_info && i < EMUSBK_MAX_MIXER_MEMBERS; i++) {
            if (h->mem_is_hw[i]) continue;
            PidName(h->mem_owner_pid[i], host, 64);
            EmuStatusFmtVirt(row, 400, h->mem_info[i].name, PanelStripMixFor(h->mem_info[i].name), host,
                             h->mem_info[i].rate, (long)h->mem_starves[i], EmuStatusLivenessWord(h->mem_info[i].live));
            AddW(out, cap, &n, row);
        }
    }
    // SINKS AS THE ROUTER SHOWS THEM - Windows' count (emusbk_panel_status.c):
    // a row per sink, an aggregate ONE (the hub folds its members), and the
    // pump's own when it plays a single box that has no row - not n_dests,
    // which counts boxes and said "5 sinks" over Agg1 and a 0204.
    {
        const int hw_sink = h->dest_kind == EMUSBK_HUB_DEST_HARDWARE && h->dest_name[0];
        const int hw_live = hw_sink && h->pump_state == EMUSBK_HUB_PUMP_RUNNING;
        const int pump_row = hw_sink && (h->n_dest_info == 0 || (hw_live && h->n_dests == 1));
        n_sinks = 0;
        if (pump_row) { n_sinks++; if (hw_live) n_sink_live++; }
        for (i = 0; i < h->n_dest_info && i < EMUSBK_MAX_DESTINATIONS; i++) {
            n_sinks++;
            if (h->dest_info[i].target >= 0) n_sink_live++;
        }
        for (i = 0; i < h->n_vin_info && i < EMUSBK_MAX_DESTINATIONS; i++) {
            n_sinks++;
            if (h->vin_info[i].owner_pid > 0 && h->vin_info[i].host_inputs > 0) n_sink_live++;
        }
        ADD("  Sinks     %d sink%s, %d streaming\n", n_sinks, n_sinks == 1 ? "" : "s", n_sink_live);
        if (h->n_dest_info > 0 || pump_row) AddW(out, cap, &n, EMU_STATUS_PHYS_HDR);
        if (pump_row) {
            // It paces the bus: the reference, no buffer or correction to
            // report, and no dropouts (it has no cushion to under-run).
            ModelShownLabel(&g_m, h->dest_name, mixname, 80);
            EmuStatusFmtPhys(row, 400, mixname, SinkMixFor(mixname), 0, -1, 0, 0, -1L,
                             hw_live ? (long)h->pump_urb_errors : -1L,
                             hw_live ? L"   streaming, master clock" : L"   routed, idle");
            AddW(out, cap, &n, row);
        }
    }
    if (h->n_dest_info > 0) {
        for (i = 0; i < h->n_dest_info && i < EMUSBK_MAX_DESTINATIONS; i++) {
            // The Windows row (emusbk_panel_status.c): LIVE (a target - a
            // consumer wound round its cushion) reads its figures and the
            // running wording; idle, dashes and WHY it is not running. Every
            // row read "routed, idle" before, under "2 streaming".
            const int live = h->dest_info[i].target >= 0;
            wchar_t note[96];
            ModelShownLabel(&g_m, h->dest_info[i].name, mixname, 80);
            EmuStatusFmtPhys(row, 400, mixname, SinkMixFor(mixname), h->dest_info[i].backlog, h->dest_info[i].target,
                             h->dest_info[i].applied_ppm, live, live ? (long)h->dest_info[i].underruns : -1L,
                             live ? (long)h->dest_info[i].urb_errors : -1L,
                             live ? EmuStatusDestLiveNote(note, 96, h->dest_info[i].saturated, h->dest_state[i])
                                  : EmuStatusDestNote(h->dest_state[i]));
            AddW(out, cap, &n, row);
        }
    }
    if (h->n_vin_info > 0) {
        AddW(out, cap, &n, EMU_STATUS_VIRT_HDR);
        for (i = 0; i < h->n_vin_info && i < EMUSBK_MAX_DESTINATIONS; i++) {
            PidName(h->vin_info[i].owner_pid, host, 64);
            EmuStatusFmtVirt(row, 400, h->vin_info[i].name, SinkMixFor(h->vin_info[i].name), host, h->vin_rates[i], -1,
                             h->vin_info[i].owner_pid > 0 ? (h->vin_info[i].host_inputs > 0 ? L"streaming" : L"idle") : L"no host");
            AddW(out, cap, &n, row);
        }
    }
    if (n_sinks == 0) ADD("    none \u2014 the mix goes nowhere\n");

    // ---- Mesh: routes that do not pass through the mixer -------------------
    // A virtual played straight into a box is the Mac's own (hubd plays it,
    // vdev.c - the hub's row for it reads idle whatever happens): from the
    // Router, with hubd's word for it. The hub's other rows (virtual ->
    // virtual, a box's capture -> virtual) are the hub's, as reported.
    ADD("\nMesh\n");
    {
        int r, c, any = 0;
        for (r = 1; r < MatrixRowCount(&g_m); r++) {
            char rn[160], cn[160];
            if (PanelMatrixRowKind(r) != PANEL_ROW_ENDPOINT) continue;
            for (c = 1; c < MatrixColCount(&g_m); c++) {
                const HubdBoxInfo* bx = NULL;
                char key[16];
                int k;
                if (!g_m.routing[r][c] || PanelMatrixColKind(c) != PANEL_ROW_DEVICE) continue;
                PanelMatrixRowName(r, rn, sizeof(rn));
                PanelMatrixColName(c, cn, sizeof(cn));
                {
                    wchar_t wk[40];
                    DevHwKey(&g_m, c - 1 - g_m.n_virtuals, wk, 40);
                    U8(wk, key, sizeof(key));
                }
                for (k = 0; k < g_n_boxes; k++) if (strcmp(g_boxes[k].key, key) == 0) bx = &g_boxes[k];
                ADD("      %-14s \u2192  %-16s %s\n", rn, cn,
                    !bx ? "not connected" : bx->direct ? "streaming, the box's clock" :
                    bx->program ? "paused, a program has the box" : "idle");
                any = 1;
            }
        }
        for (i = 0; i < h->n_mesh && i < EMUSBK_MAX_MESH_ROWS; i++) {
            wchar_t src[160], dst[160];
            char sa[200], da[200];
            if (h->mesh[i].kind == 0) continue;           // virtual -> box: drawn above, from hubd
            ModelShownLabel(&g_m, h->mesh[i].src, src, 160);
            ModelShownLabel(&g_m, h->mesh[i].dst, dst, 160);
            U8(src, sa, sizeof(sa));
            U8(dst, da, sizeof(da));
            ADD("      %-14s \u2192  %-16s %s\n", sa, da,
                h->mesh[i].live == 2 ? "streaming" : h->mesh[i].live == 1 ? "idle" : "no host");
            any = 1;
        }
        if (!any) ADD("    none\n");
    }

    // ---- Vauxes: a device here, a Player elsewhere, or a listening port
    // (Windows' status pane, docs/vaux-plan.md). Each: where it connects and
    // its state in the Router's words (EmuStatusNetStateFor), then each
    // direction's numbers while it streams. hubd runs an agent while a
    // route touches the Vaux (a listening one always), so one with no agent
    // row is not routed.
    ADD("\nVaux\n");
    if (g_m.n_vaux <= 0) ADD("    none \u2014 Add endpoint makes one\n");
    for (i = 0; i < g_m.n_vaux && i < EMUSBK_MAX_VAUX; i++) {
        wchar_t nkey[100], wwhere[300], wnote[200];
        char name[100], where[300], state[100], note[200];
        EmuVauxCfg ncfg;
        const EmusbkHubVauxInfo* nr;
        const EmusbkHubVauxIn* nq;
        const EmusbkHubVauxDirect* nx;
        const EmusbkHubVauxPaced* np;
        int nlocal, nlisten;
        if (!VauxGet(g_m.vaux[i], &ncfg)) memset(&ncfg, 0, sizeof(ncfg));
        nlocal  = ncfg.mode == EMUSBK_VAUX_MODE_LOCAL;
        nlisten = ncfg.mode == EMUSBK_VAUX_MODE_LISTEN;
        _snwprintf_s(nkey, 100, _TRUNCATE, EMUSBK_NET_COL_PREFIX_W L"%ls", g_m.vaux[i]);
        nr = EmuStatusNetRow(h, nkey);
        nq = nr ? &h->net_in[nr - h->net_info] : NULL;
        nx = nr ? &h->net_direct[nr - h->net_info] : NULL;
        np = nr ? &h->net_paced[nr - h->net_info] : NULL;
        U8(g_m.vaux[i], name, sizeof(name));
        wnote[0] = 0;
        if (nlisten) {
            // The hub's port, or who connected (item 8).
            EmuStatusListenText(h, nr, wwhere, 300, wnote, 200);
        } else if (nlocal) {
            wcsncpy_s(wwhere, 300, L"this computer", _TRUNCATE);
        } else if (ncfg.host[0]) {
            _snwprintf_s(wwhere, 300, _TRUNCATE, L"%ls:%lu", ncfg.host,
                         (unsigned long)(ncfg.port ? ncfg.port : EMUNET_DEFAULT_PORT));
        } else {
            wcsncpy_s(wwhere, 300, L"no Netplay address", _TRUNCATE);
        }
        U8(wwhere, where, sizeof(where));
        U8(wnote, note, sizeof(note));
        U8((!nlocal && !nlisten && !ncfg.host[0] && !nr) ? L"no Netplay address"
           : !nr ? L"not routed" : EmuStatusNetStateFor(nr, (int)ncfg.mode), state, sizeof(state));
        ADD("      %-14s %-24s %s\n", name, where, state);
        if (note[0]) ADD("        %s\n", note);
        if (nr && nr->state == EMUSBK_HUB_NET_STREAMING) {
            if (nr->remote_state && nlisten) {
                // No Player reports back to a listening Vaux.
                ADD("        out %d Hz, %u packets sent\n", nr->rate, nr->packets);
            } else if (nr->remote_state) {
                ADD("        out %d Hz, %u packets sent, %u lost, %u underruns, servo %+d ppm\n",
                    nr->rate, nr->packets, nr->remote_lost, nr->remote_underruns, nr->remote_ppm);
                // Paced: the far side's clock leads, its servo idle (0
                // above) - the take's correction and the level it holds.
                if (np && np->on)
                    ADD("        paced on the %s's clock: buffer %d / %d, correction %+d ppm%s, "
                        "source short %u\n", nlocal ? "device" : "Netplay", np->backlog, np->target,
                        np->ppm, np->saturated ? " (at its limit)" : "", np->src_starves);
            }
            if (nq && nq->on)
                ADD("        in  %d Hz %s, %u packets, %u lost, %u late, %u underruns, servo %+d ppm, "
                    "device glitches %u\n", nr->rate, nq->state == EMUNET_ST_PLAYING ? "playing" : "buffering",
                    nq->packets, nq->lost, nq->late, nq->underruns, nq->servo_ppm, nq->remote_glitches);
            // Its input straight into a box: the figures the Physical
            // sinks table gives a mixer output.
            if (nx && nx->on) {
                char box[100];
                U8(nx->box, box, sizeof(box));
                ADD("        to  %s %d Hz, buffer %d / %d, correction %+d ppm%s, dropouts %u, USB err %u\n",
                    box, nx->rate, nx->backlog, nx->target, nx->applied_ppm,
                    nx->saturated ? " (at its limit)" : "", nx->underruns, nx->urb_errors);
            }
        }
    }

    // ---- Direct: a program on a box's own device (Windows: a host on its
    // own ASIO entry) - the box is the program's, the hub's routes on it wait.
    ADD("\nDirect\n");
    {
        int any = 0;
        for (i = 0; i < g_n_boxes; i++) {
            const HubdBoxInfo* x = &g_boxes[i];
            wchar_t wk[32], wl[EMUSBK_DEV_NAME_CCH];
            char label[96];
            if (!x->program) continue;
            EmuAsciiToWide(x->key, wk, 32);
            ModelHwKeyName(&g_m, wk, wl, EMUSBK_DEV_NAME_CCH);
            U8(wl[0] ? wl : wk, label, sizeof(label));
            ADD("      %-14s a Core Audio program   %d Hz, %d out / %d in\n", label, x->rate_hz, x->out_channels,
                x->in_channels);
            any = 1;
        }
        if (!any) ADD("    none \u2014 nothing is holding a device directly\n");
    }
    return n;
}

int PanelShowLoad(void) {
    DWORD v = 0;
    return EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"ShowLoad", &v) && v;
}

void PanelSetShowLoad(int on) {
    MixerWriteDword(L"ShowLoad", on ? 1 : 0);
    if (g_m.hub_api.set_load_prof) g_m.hub_api.set_load_prof(on ? 1 : 0);
}

int PanelSummary(char* out, int cap) {
    int n = 0;
    if (cap <= 0) return 0;
    out[0] = 0;
    if (!g_m.hub_valid) { ADD("emusbk-hubd is not running"); return n; }
    ADD("%d box%s, %d virtual%s · bus %d Hz", g_n_boxes > 0 ? g_n_boxes : 0, g_n_boxes == 1 ? "" : "es",
        g_m.n_virtuals, g_m.n_virtuals == 1 ? "" : "s", g_m.hub.bus_rate_hz);
    if (g_m.hub.n_streaming_members) ADD(" · %d streaming", g_m.hub.n_streaming_members);
    return n;
}

// The hub service's pid (emusbk-hubd), 0 when it is not running - for the
// Status page's "Hub service:" tooltip ("Running, pid N", as Windows says it).
int PanelHubdPid(void) {
    int pids[4096];
    const int n = proc_listallpids(pids, (int)sizeof(pids));
    int i;
    for (i = 0; i < n; i++) {
        char nm[64];
        if (pids[i] > 0 && proc_name(pids[i], nm, sizeof(nm)) > 0 && strcmp(nm, "emusbk-hubd") == 0) return pids[i];
    }
    return 0;
}

// =====================================================================
// What the pages show, as one number (the app redraws only when it moves)
// =====================================================================

static unsigned SigBytes(unsigned h, const void* p, size_t n) {
    const unsigned char* b = (const unsigned char*)p;
    size_t i;
    for (i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}
static unsigned SigStr(unsigned h, const char* s) { return SigBytes(h, s, strlen(s) + 1); }
static unsigned SigInt(unsigned h, int v)         { return SigBytes(h, &v, sizeof(v)); }

// EVERYTHING the Devices and Router pages draw from the model and the hub:
// each row's cells, the aggregates' rows, every Router cell's state, mix and
// pair, the row and column names, the switches beside them. The app polls
// this every 750 ms and republishes only when it changed (owner,
// 2026-12-01: "why can't we just update if any changes are waiting?") - an
// unchanged page is not redrawn, and an open menu is not rebuilt.
unsigned PanelShownSig(void) {
    unsigned h = 2166136261u;
    char t[256];
    int i, r, c, R, C;
    h = SigInt(h, g_m.hub_valid);
    h = SigInt(h, PanelShowOriginalNames());
    h = SigInt(h, PanelHoldDevices());
    for (i = 0; i < PanelDevCount(); i++) {
        PanelDev d;
        if (!PanelDevGet(i, &d)) continue;
        h = SigStr(h, d.label); h = SigStr(h, d.in_use); h = SigStr(h, d.status);
        h = SigStr(h, d.channels_text); h = SigStr(h, d.uid);
        h = SigInt(h, d.tint); h = SigInt(h, d.present); h = SigInt(h, d.rate);
        h = SigInt(h, d.buffer); h = SigInt(h, d.urbs);
    }
    for (i = 0; i < PanelAggCount(); i++) {
        PanelAgg g;
        if (!PanelAggGet(i, &g)) continue;
        h = SigStr(h, g.name); h = SigStr(h, g.in_use); h = SigStr(h, g.status); h = SigStr(h, g.clock);
        h = SigInt(h, g.tint); h = SigInt(h, g.show_rate); h = SigInt(h, g.buffer); h = SigInt(h, g.urbs);
        h = SigInt(h, g.n_members);
    }
    R = PanelMatrixRows();
    C = PanelMatrixCols();
    h = SigInt(h, R); h = SigInt(h, C);
    for (r = 0; r < R; r++) { PanelMatrixRowName(r, t, sizeof(t)); h = SigStr(h, t); }
    for (c = 0; c < C; c++) { PanelMatrixColName(c, t, sizeof(t)); h = SigStr(h, t); }
    for (r = 0; r < R; r++)
        for (c = 0; c < C; c++) {
            h = SigInt(h, PanelMatrixCell(r, c));
            h = SigInt(h, PanelMatrixCellMix(r, c));
            h = SigInt(h, (int)PanelMatrixCellPairMask(r, c));
        }
    return h;
}

// The Status page's text, as one number: it is live readings, so it moves on
// its own - asked only while that page shows.
unsigned PanelStatusSig(void) {
    static char text[32768];
    PanelStatusText(text, sizeof(text));
    return SigStr(2166136261u, text);
}
