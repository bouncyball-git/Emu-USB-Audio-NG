// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubclient.c - the control app's side of com.emusbk.hubd; see hubclient.h.

#include "hubclient.h"

#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <xpc/xpc.h>

#include "../../engine/emusbk_os.h"
#include "../../hub/emusbk_hub.h"

static pthread_mutex_t  g_m = PTHREAD_MUTEX_INITIALIZER;
static xpc_connection_t g_conn;
static dispatch_queue_t g_q;              // the connection's events
static dispatch_queue_t g_cb_q;
static void           (*g_cb)(void*);
static void*            g_cb_ctx;

static void FireChanged(void) {
    void (*cb)(void*);
    void* ctx;
    dispatch_queue_t q;
    pthread_mutex_lock(&g_m);
    cb = g_cb; ctx = g_cb_ctx; q = g_cb_q;
    pthread_mutex_unlock(&g_m);
    if (cb && q) dispatch_async(q, ^{ cb(ctx); });
}

static xpc_connection_t Conn(void);

// After the daemon's service went away (hubd booted out, being reinstalled)
// a watcher would hear nothing more until it called: while a change callback
// is registered, look again every 2 s, and say "changed" once it answers.
static void RetryWhileGone(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), g_q, ^{
        void (*cb)(void*);
        xpc_object_t m;
        xpc_connection_t c;
        pthread_mutex_lock(&g_m);
        cb = g_cb;
        pthread_mutex_unlock(&g_m);
        if (!cb) return;                                  // nobody is watching
        c = Conn();
        if (!c) { RetryWhileGone(); return; }
        m = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_string(m, "op", "hello");
        xpc_connection_send_message_with_reply(c, m, g_q, ^(xpc_object_t reply) {
            if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) FireChanged();
            // an error reply: the connection's handler sees INVALID and retries
        });
        xpc_release(m);
        xpc_release(c);
    });
}

// The connection, made on first use and again after it was invalidated (no
// daemon, or the daemon's service went away). An INTERRUPTED connection -
// the daemon restarted - is reused as it is: XPC reconnects by itself, and
// the next message reaches the new daemon.
static xpc_connection_t Conn(void) {
    xpc_connection_t c;
    pthread_mutex_lock(&g_m);
    if (!g_q) g_q = dispatch_queue_create("com.emusbk.hubclient", DISPATCH_QUEUE_SERIAL);
    if (!g_conn) {
        g_conn = xpc_connection_create_mach_service(HUBD_XPC_SERVICE, g_q, 0);
        if (g_conn) {
            xpc_connection_t mine = g_conn;
            xpc_connection_set_event_handler(mine, ^(xpc_object_t ev) {
                if (xpc_get_type(ev) == XPC_TYPE_DICTIONARY) {
                    const char* e = xpc_dictionary_get_string(ev, "event");
                    if (e && strcmp(e, "changed") == 0) FireChanged();
                    return;
                }
                if (ev == XPC_ERROR_CONNECTION_INTERRUPTED) {
                    // The daemon restarted: its list may be new. Say so once
                    // the next message has reconnected (hello, then notify).
                    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
                    xpc_dictionary_set_string(m, "op", "hello");
                    xpc_connection_send_message_with_reply(mine, m, g_q, ^(xpc_object_t r) {
                        if (xpc_get_type(r) == XPC_TYPE_DICTIONARY) FireChanged();
                    });
                    xpc_release(m);
                } else if (ev == XPC_ERROR_CONNECTION_INVALID) {
                    int watched;
                    pthread_mutex_lock(&g_m);
                    if (g_conn == mine) g_conn = NULL;          // made again on the next call
                    watched = g_cb != NULL;
                    pthread_mutex_unlock(&g_m);
                    xpc_release(mine);
                    if (watched) RetryWhileGone();
                }
            });
            xpc_connection_resume(g_conn);
        }
    }
    c = g_conn;
    if (c) xpc_retain(c);
    pthread_mutex_unlock(&g_m);
    return c;
}

// One request, its reply (to release), or NULL: no daemon, or an error the
// daemon answered with ("unknown op" from an older one, "not allowed").
static xpc_object_t Call(const char* op, void (^fill)(xpc_object_t m)) {
    xpc_connection_t c = Conn();
    xpc_object_t m, r;
    if (!c) return NULL;
    m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", op);
    if (fill) fill(m);
    r = xpc_connection_send_message_with_reply_sync(c, m);
    xpc_release(m);
    xpc_release(c);
    if (!r) return NULL;
    if (xpc_get_type(r) != XPC_TYPE_DICTIONARY || xpc_dictionary_get_string(r, "error")) {
        xpc_release(r);
        return NULL;
    }
    return r;
}

static int64_t CallStatus(const char* op, int64_t fallback, void (^fill)(xpc_object_t m)) {
    xpc_object_t r = Call(op, fill);
    int64_t st = fallback;
    if (r) { st = xpc_dictionary_get_int64(r, "status"); xpc_release(r); }
    return st;
}

char* HubClientDumpDescriptor(const char* hw_key, int probe, char* why, size_t why_cap) {
    xpc_connection_t c = Conn();
    xpc_object_t m, r;
    char* text = NULL;
    if (why && why_cap) why[0] = 0;
    if (!c) { if (why) snprintf(why, why_cap, "the daemon is not running"); return NULL; }
    m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", "dump_desc");
    xpc_dictionary_set_string(m, "key", hw_key ? hw_key : "");
    xpc_dictionary_set_bool(m, "probe", probe != 0);
    r = xpc_connection_send_message_with_reply_sync(c, m);
    xpc_release(m);
    xpc_release(c);
    if (r && xpc_get_type(r) == XPC_TYPE_DICTIONARY) {
        const char* t = xpc_dictionary_get_string(r, "text");
        const char* e = xpc_dictionary_get_string(r, "error");
        if (t) text = strdup(t);
        else if (why) snprintf(why, why_cap, "%s", e ? e : "no answer");
    } else if (why) {
        snprintf(why, why_cap, "the daemon is not running");
    }
    if (r) xpc_release(r);
    return text;
}

int HubClientFwStart(const char* hw_key, const void* image, size_t len) {
    return (int)CallStatus("fw_start", -1, ^(xpc_object_t m) {
        xpc_dictionary_set_string(m, "key", hw_key ? hw_key : "");
        xpc_dictionary_set_data(m, "image", image, len);
    });
}

int HubClientFwStatus(HubdFwStatus* out) {
    xpc_object_t r = Call("fw_status", NULL);
    const char* msg;
    memset(out, 0, sizeof(*out));
    out->version_after = -1;
    if (!r) return 0;
    out->phase         = (int)xpc_dictionary_get_int64(r, "phase");
    out->hash          = (uint32_t)xpc_dictionary_get_uint64(r, "hash");
    out->parts_done    = (unsigned)xpc_dictionary_get_int64(r, "done");
    out->parts_total   = (unsigned)xpc_dictionary_get_int64(r, "total");
    out->box_intact    = xpc_dictionary_get_bool(r, "intact");
    out->version_after = (int)xpc_dictionary_get_int64(r, "version_after");
    msg = xpc_dictionary_get_string(r, "message");
    snprintf(out->message, sizeof(out->message), "%s", msg ? msg : "");
    xpc_release(r);
    return 1;
}

static void CallVoid(const char* op, void (^fill)(xpc_object_t m)) {
    xpc_object_t r = Call(op, fill);
    if (r) xpc_release(r);
}

// A struct the daemon sent as bytes into the caller's: the prefix both know,
// zeros after it, struct_size the caller's (the hub's version-skew contract).
static int TakeStruct(xpc_object_t r, void* out, unsigned caller_size) {
    size_t n = 0;
    const void* d = r ? xpc_dictionary_get_data(r, "status", &n) : NULL;
    if (!d) return 0;
    memset(out, 0, caller_size);
    memcpy(out, d, n < caller_size ? n : caller_size);
    *(unsigned int*)out = caller_size;          // struct_size is the first member of both
    return 1;
}

// =====================================================================
// The EmuHubApi entries
// =====================================================================

static void ApiNudge(void) {
    // Not waited for: a routing edit is already in the file; this only makes
    // the daemon look now (the Linux proxy's asyncCall).
    xpc_connection_t c = Conn();
    xpc_object_t m;
    if (!c) return;
    m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", "nudge");
    xpc_connection_send_message(c, m);
    xpc_release(m);
    xpc_release(c);
}

// The daemon owns the hub's lifetime; an app that could stop it would take
// the audio away from every other client (the Linux proxy's rule). Start
// reports what is true - running when the daemon answers - and stop is not
// the app's to do.
static int  ApiStart(void) { return HubClientPresent(); }
static void ApiStop(void)  { }

static int ApiGetStatus(EmusbkHubStatus* out) {
    unsigned size;
    xpc_object_t r;
    int ok;
    if (!out) return -1;
    size = out->struct_size ? out->struct_size : (unsigned)sizeof(*out);
    r = Call("hub_status", NULL);
    ok = TakeStruct(r, out, size);
    if (r) xpc_release(r);
    if (!ok) { memset(out, 0, size); out->struct_size = size; return -1; }
    return 0;                                   // EmusbkHubGetStatus's success
}

static void ApiSetLoadProf(int on) {
    CallVoid("load_prof", ^(xpc_object_t m) { xpc_dictionary_set_bool(m, "on", on != 0); });
}

static int ApiRecArm(const wchar_t* base_path, int fmt) {
    char buf[4096];
    const char* path = buf;                     // a block cannot capture the array
    EmuWideToUtf8(base_path ? base_path : L"", buf, sizeof(buf));
    return (int)CallStatus("rec_arm", -1, ^(xpc_object_t m) {
        xpc_dictionary_set_string(m, "path", path);
        xpc_dictionary_set_int64(m, "fmt", fmt);
    });
}

static void ApiRecUnarm(void)          { CallVoid("rec_unarm", NULL); }
static int  ApiRecStart(void)          { return (int)CallStatus("rec_start", -1, NULL); }
static void ApiRecPause(int paused)    {
    CallVoid("rec_pause", ^(xpc_object_t m) { xpc_dictionary_set_bool(m, "paused", paused != 0); });
}
static void ApiRecStop(void)           { CallVoid("rec_stop", NULL); }

static int ApiRecStatus(EmusbkHubRecStatus* out) {
    unsigned size;
    xpc_object_t r;
    int ok;
    if (!out) return -1;
    size = out->struct_size ? out->struct_size : (unsigned)sizeof(*out);
    r = Call("rec_status", NULL);
    ok = TakeStruct(r, out, size);
    if (r) xpc_release(r);
    if (!ok) { memset(out, 0, size); out->struct_size = size; return -1; }
    return 0;
}

void HubClientInstall(EmuModel* m) {
    if (!m) return;
    m->hub_api.nudge         = ApiNudge;
    m->hub_api.start         = ApiStart;
    m->hub_api.stop          = ApiStop;
    m->hub_api.get_status    = ApiGetStatus;
    m->hub_api.set_load_prof = ApiSetLoadProf;
    m->hub_api.rec_arm       = ApiRecArm;
    m->hub_api.rec_unarm     = ApiRecUnarm;
    m->hub_api.rec_start     = ApiRecStart;
    m->hub_api.rec_pause     = ApiRecPause;
    m->hub_api.rec_stop      = ApiRecStop;
    m->hub_api.rec_status    = ApiRecStatus;
}

// =====================================================================
// What the Mac adds (the Linux proxy's ListBoxes / RestartBox / RestartAll)
// =====================================================================

int HubClientPresent(void) {
    xpc_object_t r = Call("version", NULL);
    if (!r) return 0;
    xpc_release(r);
    return 1;
}

int HubClientVersion(char* out, size_t cap) {
    xpc_object_t r = Call("version", NULL);
    const char* v;
    if (cap) out[0] = 0;
    if (!r) return 0;
    v = xpc_dictionary_get_string(r, "version");
    snprintf(out, cap, "%s", v ? v : "");
    xpc_release(r);
    return 1;
}

static void Str(xpc_object_t d, const char* k, char* out, size_t cap) {
    const char* v = xpc_dictionary_get_string(d, k);
    snprintf(out, cap, "%s", v ? v : "");
}

int HubClientListBoxes(HubdBoxInfo* out, int cap) {
    xpc_object_t r = Call("list_boxes", NULL);
    xpc_object_t arr;
    int n = 0;
    size_t i;
    if (!r) return -1;
    arr = xpc_dictionary_get_value(r, "boxes");
    if (arr && xpc_get_type(arr) == XPC_TYPE_ARRAY) {
        for (i = 0; i < xpc_array_get_count(arr) && n < cap; i++) {
            xpc_object_t d = xpc_array_get_value(arr, i);
            HubdBoxInfo* b = &out[n];
            if (xpc_get_type(d) != XPC_TYPE_DICTIONARY) continue;
            memset(b, 0, sizeof(*b));
            Str(d, "key", b->key, sizeof(b->key));
            Str(d, "name", b->name, sizeof(b->name));
            Str(d, "instance", b->instance, sizeof(b->instance));
            Str(d, "firmware", b->firmware, sizeof(b->firmware));
            b->rate_hz        = (int)xpc_dictionary_get_int64(d, "rate_hz");
            b->quantum        = (int)xpc_dictionary_get_int64(d, "quantum");
            b->out_channels   = (int)xpc_dictionary_get_int64(d, "out_channels");
            b->in_channels    = (int)xpc_dictionary_get_int64(d, "in_channels");
            b->urbs           = (int)xpc_dictionary_get_int64(d, "urbs");
            b->request_ms     = (int)xpc_dictionary_get_int64(d, "request_ms");
            b->prefer_1ms     = xpc_dictionary_get_bool(d, "prefer_1ms");
            b->out_yielded    = xpc_dictionary_get_bool(d, "out_yielded");
            b->in_yielded     = xpc_dictionary_get_bool(d, "in_yielded");
            b->idle           = xpc_dictionary_get_bool(d, "idle");
            b->settings_stale = xpc_dictionary_get_bool(d, "settings_stale");
            // An older daemon has no "dropouts": -1, shown as "-".
            b->dropouts = xpc_dictionary_get_value(d, "dropouts") ? (long)xpc_dictionary_get_int64(d, "dropouts") : -1;
            // An older daemon does not say: its engines running counts as a client.
            b->client = xpc_dictionary_get_value(d, "client") ? xpc_dictionary_get_bool(d, "client") : !b->idle;
            b->direct  = xpc_dictionary_get_bool(d, "direct");      // false from an older hubd
            b->program = xpc_dictionary_get_bool(d, "program");
            n++;
        }
    }
    xpc_release(r);
    return n;
}

int HubClientRestartBox(const char* hw_key) {
    return (int)CallStatus("restart_box", -1, ^(xpc_object_t m) { xpc_dictionary_set_string(m, "key", hw_key ? hw_key : ""); });
}

int HubClientRestartAll(void) {
    return (int)CallStatus("restart_all", 0, NULL);
}

void HubClientOnChanged(dispatch_queue_t q, void (*cb)(void* ctx), void* ctx) {
    xpc_connection_t c;
    pthread_mutex_lock(&g_m);
    g_cb = cb; g_cb_ctx = ctx; g_cb_q = q;
    pthread_mutex_unlock(&g_m);
    // The daemon pushes "changed" to connected peers only: connect now, and
    // say hello so the connection is live before the first change.
    c = Conn();
    if (c) {
        xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_string(m, "op", "hello");
        xpc_connection_send_message(c, m);
        xpc_release(m);
        xpc_release(c);
    }
}
