// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// dbus.c - see dbus.h.
//
// sd-bus on the session bus, pumped from the PipeWire main loop: the
// bus's fd as an io source, and a short timer for sd-bus's own timeouts.
// Every reply is built on the main thread from the hub's status calls,
// which are the same calls the Windows panel makes.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dbus.h"

#include <systemd/sd-bus.h>
#include <stdio.h>
#include <string.h>

#include "../../engine/emusbk_os.h"
#include "../../hub/emusbk_hub.h"

// Defined in the hub's members unit, not declared in its header.
void EmusbkHubNudge(void);

#define HUBD_BUS_NAME  "org.emusbk.Hub1"
#define HUBD_BUS_PATH  "/org/emusbk/Hub1"
#define HUBD_BUS_IFACE "org.emusbk.Hub1"

static sd_bus*            g_bus;
static sd_bus_slot*       g_slot;
static struct pw_loop*    g_loop;
static struct spa_source* g_io;
static struct spa_source* g_tick;
static HubdDbusHost       g_host;
static char               g_version[32];

// ---- dict helpers: one {sv} entry each -------------------------------

static int DictInt(sd_bus_message* m, const char* k, int v)               { return sd_bus_message_append(m, "{sv}", k, "i", v); }
static int DictUint(sd_bus_message* m, const char* k, unsigned v)         { return sd_bus_message_append(m, "{sv}", k, "u", v); }
static int DictU64(sd_bus_message* m, const char* k, unsigned long long v){ return sd_bus_message_append(m, "{sv}", k, "t", (uint64_t)v); }
static int DictBool(sd_bus_message* m, const char* k, int v)              { return sd_bus_message_append(m, "{sv}", k, "b", v ? 1 : 0); }
static int DictStr(sd_bus_message* m, const char* k, const char* v)       { return sd_bus_message_append(m, "{sv}", k, "s", v ? v : ""); }
static int DictWStr(sd_bus_message* m, const char* k, const wchar_t* v) {
    char tmp[512];
    EmuWideToUtf8(v ? v : L"", tmp, sizeof(tmp));
    return DictStr(m, k, tmp);
}

// ---- methods ----------------------------------------------------------

static int MethodGetStatus(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    EmusbkHubStatus st;
    sd_bus_message* reply = NULL;
    int r;
    (void)userdata; (void)err;
    memset(&st, 0, sizeof(st));
    st.struct_size = sizeof(st);
    EmusbkHubGetStatus(&st);
    if ((r = sd_bus_message_new_method_return(m, &reply)) < 0) return r;
    if ((r = sd_bus_message_open_container(reply, 'a', "{sv}")) < 0) goto out;
    DictBool(reply, "running",             st.running);
    DictBool(reply, "foreign_hub",         st.foreign_hub);
    DictBool(reply, "mixer_active",        st.mixer_active);
    DictInt (reply, "dest_kind",           st.dest_kind);
    DictWStr(reply, "dest_name",           st.dest_name);
    DictWStr(reply, "dest_hw_key",         st.dest_hw_key);
    DictWStr(reply, "dest_all_names",      st.dest_all_names);
    DictWStr(reply, "dest_all_keys",       st.dest_all_keys);
    DictInt (reply, "n_members",           st.n_members);
    DictInt (reply, "n_live_members",      st.n_live_members);
    DictInt (reply, "n_streaming_members", st.n_streaming_members);
    DictInt (reply, "bus_rate_hz",         st.bus_rate_hz);
    DictInt (reply, "n_capture_routes",    st.n_capture_routes);
    DictInt (reply, "n_capture_active",    st.n_capture_active);
    DictBool(reply, "pump_running",        st.pump_running);
    DictInt (reply, "pump_state",          st.pump_state);
    DictInt (reply, "vin_rate",            st.vin_rate);
    DictBool(reply, "vin_configured",      st.vin_configured);
    DictInt (reply, "n_dests",             st.n_dests);
    DictInt (reply, "n_dests_running",     st.n_dests_running);
    DictInt (reply, "dest_max_drift_ppm",  st.dest_max_drift_ppm);
    DictBool(reply, "dest_sync_locked",    st.dest_sync_locked);
    DictBool(reply, "dest_sync_converged", st.dest_sync_converged);
    DictInt (reply, "dest_min_backlog",    st.dest_min_backlog);
    DictInt (reply, "dest_backlog_target", st.dest_backlog_target);
    DictInt (reply, "dest_fb_valid",       st.dest_fb_valid);
    DictUint(reply, "underruns",           st.underruns);
    DictUint(reply, "dest_underruns",      st.dest_underruns);
    DictUint(reply, "dest_urb_errors",     st.dest_urb_errors);
    DictInt (reply, "audio_threads_not_rt", st.audio_threads_not_rt);
    if ((r = sd_bus_message_close_container(reply)) < 0) goto out;
    r = sd_bus_send(NULL, reply, NULL);
out:
    sd_bus_message_unref(reply);
    return r;
}

static int MethodListBoxes(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    HubdBoxInfo boxes[16];
    sd_bus_message* reply = NULL;
    int n, i, r;
    (void)userdata; (void)err;
    n = g_host.list_boxes ? g_host.list_boxes(boxes, 16) : 0;
    if ((r = sd_bus_message_new_method_return(m, &reply)) < 0) return r;
    if ((r = sd_bus_message_open_container(reply, 'a', "a{sv}")) < 0) goto out;
    for (i = 0; i < n; i++) {
        const HubdBoxInfo* b = &boxes[i];
        if ((r = sd_bus_message_open_container(reply, 'a', "{sv}")) < 0) goto out;
        DictStr (reply, "key",            b->key);
        DictStr (reply, "name",           b->name);
        DictStr (reply, "port",           b->port);
        DictStr (reply, "instance",       b->instance);
        DictStr (reply, "firmware",       b->firmware);
        DictInt (reply, "rate_hz",        b->rate_hz);
        DictInt (reply, "quantum",        b->quantum);
        DictInt (reply, "out_channels",   b->out_channels);
        DictInt (reply, "in_channels",    b->in_channels);
        DictInt (reply, "urbs",           b->urbs);
        DictBool(reply, "prefer_1ms",     b->prefer_1ms);
        DictBool(reply, "out_yielded",    b->out_yielded);
        DictBool(reply, "in_yielded",     b->in_yielded);
        DictBool(reply, "settings_stale", b->settings_stale);
        if ((r = sd_bus_message_close_container(reply)) < 0) goto out;
    }
    if ((r = sd_bus_message_close_container(reply)) < 0) goto out;
    r = sd_bus_send(NULL, reply, NULL);
out:
    sd_bus_message_unref(reply);
    return r;
}

static int MethodRestartBox(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    const char* key = NULL;
    int r = sd_bus_message_read(m, "s", &key);
    (void)userdata; (void)err;
    if (r < 0) return r;
    return sd_bus_reply_method_return(m, "i", g_host.restart_box ? g_host.restart_box(key) : -1);
}

static int MethodRestartAll(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    (void)userdata; (void)err;
    return sd_bus_reply_method_return(m, "i", g_host.restart_all ? g_host.restart_all() : 0);
}

static int MethodNudge(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    (void)userdata; (void)err;
    EmusbkHubNudge();
    return sd_bus_reply_method_return(m, "");
}

static int MethodSetLoadProf(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    int on = 0;
    int r = sd_bus_message_read(m, "b", &on);
    (void)userdata; (void)err;
    if (r < 0) return r;
    EmusbkHubSetLoadProf(on);
    return sd_bus_reply_method_return(m, "");
}

static int MethodRecArm(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    const char* path = NULL;
    int fmt = 0;
    wchar_t wpath[MAX_PATH];
    int r = sd_bus_message_read(m, "si", &path, &fmt);
    (void)userdata; (void)err;
    if (r < 0) return r;
    EmuUtf8ToWide(path ? path : "", wpath, _countof(wpath));
    return sd_bus_reply_method_return(m, "i", EmusbkHubRecArm(wpath, fmt));
}

static int MethodRecUnarm(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    (void)userdata; (void)err;
    EmusbkHubRecUnarm();
    return sd_bus_reply_method_return(m, "");
}

static int MethodRecStart(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    (void)userdata; (void)err;
    return sd_bus_reply_method_return(m, "i", EmusbkHubRecStart());
}

static int MethodRecPause(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    int paused = 0;
    int r = sd_bus_message_read(m, "b", &paused);
    (void)userdata; (void)err;
    if (r < 0) return r;
    EmusbkHubRecPause(paused);
    return sd_bus_reply_method_return(m, "");
}

static int MethodRecStop(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    (void)userdata; (void)err;
    EmusbkHubRecStop();
    return sd_bus_reply_method_return(m, "");
}

static int MethodRecStatus(sd_bus_message* m, void* userdata, sd_bus_error* err) {
    EmusbkHubRecStatus st;
    sd_bus_message* reply = NULL;
    int r;
    (void)userdata; (void)err;
    memset(&st, 0, sizeof(st));
    st.struct_size = sizeof(st);
    EmusbkHubRecGetStatus(&st);
    if ((r = sd_bus_message_new_method_return(m, &reply)) < 0) return r;
    if ((r = sd_bus_message_open_container(reply, 'a', "{sv}")) < 0) goto out;
    DictInt (reply, "state",      st.state);
    DictInt (reply, "format",     st.format);
    DictInt (reply, "rate",       st.rate);
    DictInt (reply, "next_index", st.next_index);
    DictU64 (reply, "frames",     st.frames);
    DictU64 (reply, "bytes",      st.bytes);
    DictU64 (reply, "dropped",    st.dropped);
    DictWStr(reply, "path",       st.path);
    if ((r = sd_bus_message_close_container(reply)) < 0) goto out;
    r = sd_bus_send(NULL, reply, NULL);
out:
    sd_bus_message_unref(reply);
    return r;
}

static int PropVersion(sd_bus* bus, const char* path, const char* iface, const char* prop,
                       sd_bus_message* reply, void* userdata, sd_bus_error* err) {
    (void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", g_version);
}

static const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("GetStatus",   "",   "a{sv}",  MethodGetStatus,   SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListBoxes",   "",   "aa{sv}", MethodListBoxes,   SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RestartBox",  "s",  "i",      MethodRestartBox,  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RestartAll",  "",   "i",      MethodRestartAll,  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Nudge",       "",   "",       MethodNudge,       SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetLoadProf", "b",  "",       MethodSetLoadProf, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RecArm",      "si", "i",      MethodRecArm,      SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RecUnarm",    "",   "",       MethodRecUnarm,    SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RecStart",    "",   "i",      MethodRecStart,    SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RecPause",    "b",  "",       MethodRecPause,    SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RecStop",     "",   "",       MethodRecStop,     SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RecStatus",   "",   "a{sv}",  MethodRecStatus,   SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("Version", "s", PropVersion, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_SIGNAL("BoxesChanged", "", 0),
    SD_BUS_VTABLE_END
};

// ---- the loop -----------------------------------------------------------

static void Pump(void) {
    int r;
    if (!g_bus) return;
    do { r = sd_bus_process(g_bus, NULL); } while (r > 0);
}
static void OnBusIo(void* data, int fd, uint32_t mask)  { (void)data; (void)fd; (void)mask; Pump(); }
static void OnBusTick(void* data, uint64_t expirations)  { (void)data; (void)expirations; Pump(); }

int HubdDbusStart(struct pw_loop* loop, const HubdDbusHost* host, const char* version) {
    int r;
    struct timespec iv = { 0, 200000000 };
    g_loop = loop;
    g_host = *host;
    snprintf(g_version, sizeof(g_version), "%s", version ? version : "");
    if ((r = sd_bus_open_user(&g_bus)) < 0) {
        fprintf(stderr, "hubd: dbus: no session bus (%d)\n", r);
        g_bus = NULL;
        return 0;
    }
    if ((r = sd_bus_add_object_vtable(g_bus, &g_slot, HUBD_BUS_PATH, HUBD_BUS_IFACE, kVtable, NULL)) < 0 ||
        (r = sd_bus_request_name(g_bus, HUBD_BUS_NAME, 0)) < 0) {
        fprintf(stderr, "hubd: dbus: %s failed (%d)\n", g_slot ? "request name" : "object", r);
        HubdDbusStop();
        return 0;
    }
    g_io   = pw_loop_add_io(loop, sd_bus_get_fd(g_bus), SPA_IO_IN, false, OnBusIo, NULL);
    g_tick = pw_loop_add_timer(loop, OnBusTick, NULL);
    pw_loop_update_timer(loop, g_tick, &iv, &iv, false);
    Pump();
    fprintf(stderr, "hubd: dbus: %s on the session bus\n", HUBD_BUS_NAME);
    return 1;
}

void HubdDbusEmitBoxesChanged(void) {
    if (!g_bus) return;
    sd_bus_emit_signal(g_bus, HUBD_BUS_PATH, HUBD_BUS_IFACE, "BoxesChanged", "");
    Pump();
}

void HubdDbusStop(void) {
    if (g_io)   { pw_loop_destroy_source(g_loop, g_io);   g_io = NULL; }
    if (g_tick) { pw_loop_destroy_source(g_loop, g_tick); g_tick = NULL; }
    if (g_slot) { sd_bus_slot_unref(g_slot); g_slot = NULL; }
    if (g_bus)  { sd_bus_release_name(g_bus, HUBD_BUS_NAME); sd_bus_flush(g_bus); sd_bus_unref(g_bus); g_bus = NULL; }
}
