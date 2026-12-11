// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hal_source.c - the HAL plug-in's boxes: hubd's Mach service, else hubd's
// directory segment. See hal_source.h.

#include "hal_source.h"
#include "../../engine/emusbk_os.h"

#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xpc/xpc.h>

#define SERVICE        "com.emusbk.hubd"     // = HUBD_XPC_SERVICE
#define XPC_ABI        1u                    // = HUBD_XPC_ABI
#define MAX_BOXES      ((int)EMU_HAL_MAX_DEVICES)
#define CALL_TIMEOUT_S 2

static os_log_t Log(void) {
    static os_log_t l;
    if (!l) l = os_log_create("com.emusbk.hal", "source");
    return l;
}

static dispatch_queue_t g_q;
static void           (*g_changed)(void);
static int              g_mode;              // 0 auto, 1 xpc only, 2 directory only
static const char*      g_kind = "none";

// ---- xpc ---------------------------------------------------------------------

// g_conn is WRITTEN on g_q only (Connect, and the invalid-connection handler
// that releases it), under g_conn_m. A caller on another thread - StartIO's
// HalSourceWake, SetPropertyData's HalSourceSetRate, Initialize's first
// hello - takes its own reference under the same lock (ConnRetain), so the
// handler cannot release the connection under its send (audit 3 H2). Not a
// dispatch_sync onto g_q: SetPropertyData holds g_lock, which Poll on g_q
// takes.
static pthread_mutex_t  g_conn_m = PTHREAD_MUTEX_INITIALIZER;
static xpc_connection_t g_conn;
static int              g_xpc_ok;            // hubd answered a hello
static HalSourceBox     g_xpc_boxes[MAX_BOXES];
static int              g_xpc_n;
static int              g_hello_pending;

static void Hello(void);

// A reference to the connection for a caller off g_q, or NULL (none, or
// `need_ok` and hubd has not answered a hello). xpc_release it after the send.
static xpc_connection_t ConnRetain(int need_ok) {
    xpc_connection_t c = NULL;
    pthread_mutex_lock(&g_conn_m);
    if (g_conn && (!need_ok || g_xpc_ok)) c = (xpc_connection_t)xpc_retain(g_conn);
    pthread_mutex_unlock(&g_conn_m);
    return c;
}

static void OnHelloReply(xpc_object_t reply) {
    g_hello_pending = 0;
    if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        // No service (hubd not registered, or gone and not relaunched).
        if (g_xpc_ok) os_log(Log(), "hubd's service went away");
        g_xpc_ok = 0;
        g_xpc_n  = 0;
        if (g_changed) g_changed();
        return;
    }
    if (xpc_dictionary_get_uint64(reply, "abi") != XPC_ABI) {
        os_log_error(Log(), "hubd speaks abi %llu, this plug-in %u - not used",
                     (unsigned long long)xpc_dictionary_get_uint64(reply, "abi"), XPC_ABI);
        g_xpc_ok = 0;
        return;
    }
    {
        xpc_object_t arr = xpc_dictionary_get_value(reply, "boxes");
        size_t i, n = arr ? xpc_array_get_count(arr) : 0;
        g_xpc_n = 0;
        for (i = 0; i < n && g_xpc_n < MAX_BOXES; i++) {
            xpc_object_t b = xpc_array_get_value(arr, i);
            const char* label = xpc_dictionary_get_string(b, "label");   // additive: an older hubd sends none
            g_xpc_boxes[g_xpc_n].hash    = (uint32_t)xpc_dictionary_get_uint64(b, "hash");
            g_xpc_boxes[g_xpc_n].created = xpc_dictionary_get_uint64(b, "created");
            snprintf(g_xpc_boxes[g_xpc_n].label, sizeof(g_xpc_boxes[0].label), "%s", label ? label : "");
            if (g_xpc_boxes[g_xpc_n].hash) g_xpc_n++;
        }
    }
    if (!g_xpc_ok)
        os_log(Log(), "hubd's service: pid %llu, %d box(es)",
               (unsigned long long)xpc_dictionary_get_uint64(reply, "pid"), g_xpc_n);
    g_xpc_ok = 1;
    if (g_changed) g_changed();
}

static void Connect(void) {
    xpc_connection_t c;
    if (g_conn) return;
    c = xpc_connection_create_mach_service(SERVICE, g_q, 0);
    if (!c) return;
    pthread_mutex_lock(&g_conn_m);
    g_conn = c;
    pthread_mutex_unlock(&g_conn_m);
    xpc_connection_set_event_handler(c, ^(xpc_object_t ev) {
        if (xpc_get_type(ev) == XPC_TYPE_DICTIONARY) {
            const char* e = xpc_dictionary_get_string(ev, "event");
            if (e && strcmp(e, "changed") == 0) Hello();
            return;
        }
        if (ev == XPC_ERROR_CONNECTION_INTERRUPTED) {
            // hubd exited; launchd starts it again on the next message.
            g_xpc_ok = 0;
            Hello();
        } else if (ev == XPC_ERROR_CONNECTION_INVALID) {
            xpc_connection_t old;
            g_xpc_ok = 0;
            g_xpc_n  = 0;
            pthread_mutex_lock(&g_conn_m);
            old = g_conn;
            g_conn = NULL;
            pthread_mutex_unlock(&g_conn_m);
            // A caller's own reference (ConnRetain) keeps it alive past this.
            if (old) xpc_release(old);
            if (g_changed) g_changed();
        }
    });
    xpc_connection_resume(c);
}

static void Hello(void) {
    xpc_object_t m;
    if (g_hello_pending) return;
    Connect();
    if (!g_conn) return;
    m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", "hello");
    g_hello_pending = 1;
    xpc_connection_send_message_with_reply(g_conn, m, g_q, ^(xpc_object_t reply) { OnHelloReply(reply); });
    xpc_release(m);
}

// The region as a descriptor, mapped here. Called on g_q, so the reply is
// waited for on another queue (a reply handler on g_q could never run).
static EmuHalRegion* XpcMap(uint32_t hash, uint64_t created) {
    __block int fd = -1;
    __block uint64_t size = 0, got_created = 0;
    dispatch_semaphore_t done;
    xpc_object_t m;
    void* p;
    if (!g_conn || !g_xpc_ok) return NULL;      // on g_q: g_conn is not written under us
    done = dispatch_semaphore_create(0);
    if (!done) return NULL;
    // The reply block holds its own reference to `done` (audit 3 H3): the
    // waiter releases its one whether the wait succeeded or timed out.
    dispatch_retain(done);
    m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", "map");
    xpc_dictionary_set_uint64(m, "hash", hash);
    xpc_connection_send_message_with_reply(g_conn, m, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                                           ^(xpc_object_t reply) {
        if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
            xpc_object_t xfd = xpc_dictionary_get_value(reply, "fd");
            if (xfd) fd = xpc_fd_dup(xfd);
            size        = xpc_dictionary_get_uint64(reply, "size");
            got_created = xpc_dictionary_get_uint64(reply, "created");
        }
        dispatch_semaphore_signal(done);
        dispatch_release(done);
    });
    xpc_release(m);
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, CALL_TIMEOUT_S * NSEC_PER_SEC)) != 0) {
        dispatch_release(done);
        os_log_error(Log(), "box hw_%08x: map timed out", hash);
        // The reply may still come and set fd: it is leaked then (rare).
        return NULL;
    }
    dispatch_release(done);
    if (fd < 0 || size < sizeof(EmuHalRegion)) {
        if (fd >= 0) close(fd);
        os_log_error(Log(), "box hw_%08x: hubd handed no region", hash);
        return NULL;
    }
    p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);                                  // the mapping keeps the object
    if (p == MAP_FAILED) {
        os_log_error(Log(), "box hw_%08x: mmap of the handed region failed", hash);
        return NULL;
    }
    if (!EmuHalRegionValid((EmuHalRegion*)p, (size_t)size) || ((EmuHalRegion*)p)->created != created ||
        got_created != created) {
        munmap(p, (size_t)size);                // never used: safe to unmap
        return NULL;
    }
    return (EmuHalRegion*)p;
}

// ---- the directory (by name) -------------------------------------------------

static EmuShm           g_dir_map;
static EmuHalDirectory* g_dir;

static void DirOpen(void) {
    if (g_dir) {
        if (EmuHalDirectoryValid(g_dir) && atomic_load(&g_dir->heartbeat)) return;
        // hubd went away (its last act zeroes the heartbeat): open afresh,
        // a new hubd makes a new segment.
        EmuShmClose(&g_dir_map);
        g_dir = NULL;
    }
    if (!EmuShmOpen(&g_dir_map, EMU_HAL_DIR_NAME, 0)) return;
    g_dir = (EmuHalDirectory*)EmuShmMap(&g_dir_map, sizeof(EmuHalDirectory), 0);
    if (!EmuHalDirectoryValid(g_dir)) { EmuShmClose(&g_dir_map); g_dir = NULL; }
}

static int DirList(HalSourceBox* out, int cap) {
    int n = 0;
    unsigned k;
    DirOpen();
    if (!g_dir) return 0;
    for (k = 0; k < EMU_HAL_DIR_MAX && n < cap; k++) {
        const uint32_t h = atomic_load(&g_dir->box[k].hw_hash);
        if (!h || !atomic_load(&g_dir->box[k].present)) continue;
        out[n].hash = h;
        out[n].created = atomic_load(&g_dir->box[k].created);
        out[n].label[0] = 0;
        n++;
    }
    return n;
}

static EmuHalRegion* DirMap(uint32_t hash, uint64_t created) {
    char name[80];
    EmuShm m;
    EmuHalRegion* r;
    EmuHalRegionNameA(hash, name, sizeof(name));
    if (!EmuShmOpen(&m, name, 1)) return NULL;
    r = (EmuHalRegion*)EmuShmMap(&m, sizeof(EmuHalRegion), 1);
    if (!EmuHalRegionValid(r, sizeof(EmuHalRegion)) || r->created != created) {
        EmuShmClose(&m);
        return NULL;
    }
    return r;                                   // kept mapped (and its descriptor) for good
}

// ---- the interface -------------------------------------------------------------

// The first hello waits for its answer (up to FIRST_HELLO_MS), so the boxes
// are in the device list Core Audio reads right after Initialize; a later
// change reaches it as a notification. Called before anything else runs on
// q, and the reply is processed on q all the same.
#define FIRST_HELLO_MS 1000

static void FirstHello(void* ctx) {
    (void)ctx;
    Connect();
}

void HalSourceStart(dispatch_queue_t q, void (*changed)(void)) {
    const char* m = getenv("EMUSBK_HAL_SOURCE");
    g_q = q;
    g_changed = changed;
    g_mode = (m && strcmp(m, "xpc") == 0) ? 1 : (m && strcmp(m, "directory") == 0) ? 2 : 0;
    if (g_mode == 2) return;
    dispatch_sync_f(q, NULL, FirstHello);
    {
        // Off g_q: the connection's own reference - with no service
        // registered, the invalid-connection handler may already be
        // releasing it on g_q (audit 3 H2).
        xpc_connection_t c = ConnRetain(0);
        __block xpc_object_t got = NULL;
        dispatch_semaphore_t done;
        xpc_object_t msg;
        if (!c) return;
        done = dispatch_semaphore_create(0);
        if (!done) { xpc_release(c); return; }
        dispatch_retain(done);                  // the reply block's reference (audit 3 H3)
        msg = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_string(msg, "op", "hello");
        xpc_connection_send_message_with_reply(c, msg, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                                               ^(xpc_object_t reply) {
            got = xpc_retain(reply);
            dispatch_semaphore_signal(done);
            dispatch_release(done);
        });
        xpc_release(msg);
        xpc_release(c);
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, FIRST_HELLO_MS * NSEC_PER_MSEC)) == 0) {
            dispatch_sync(q, ^{ OnHelloReply(got); });
            xpc_release(got);
        } else {
            // hubd is not answering (yet): the list comes when it does.
            dispatch_async(q, ^{ Hello(); });
        }
        dispatch_release(done);
    }
}

int HalSourceList(HalSourceBox* out, int cap) {
    int i, n = 0;
    if (g_mode != 2) {
        if (!g_xpc_ok && !g_hello_pending) Hello();     // retry: hubd may have been started
        if (g_xpc_ok) {
            for (i = 0; i < g_xpc_n && n < cap; i++) out[n++] = g_xpc_boxes[i];
            g_kind = "xpc";
            return n;
        }
    }
    if (g_mode != 1) {
        n = DirList(out, cap);
        g_kind = g_dir ? "directory" : "none";
        return n;
    }
    g_kind = "none";
    return 0;
}

EmuHalRegion* HalSourceMap(uint32_t hash, uint64_t created) {
    if (g_mode != 2 && g_xpc_ok) return XpcMap(hash, created);
    if (g_mode != 1) return DirMap(hash, created);
    return NULL;
}

int HalSourceWake(uint32_t hash) {
    __block int64_t st = -1;
    dispatch_semaphore_t done;
    xpc_object_t m;
    long waited;
    // StartIO's thread, not g_q: its own reference (audit 3 H2).
    xpc_connection_t c = ConnRetain(1);
    if (!c) return -1;
    done = dispatch_semaphore_create(0);
    if (!done) { xpc_release(c); return -1; }
    dispatch_retain(done);                      // the reply block's reference (audit 3 H3)
    m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", "start");
    xpc_dictionary_set_uint64(m, "hash", hash);
    xpc_connection_send_message_with_reply(c, m, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                                           ^(xpc_object_t reply) {
        if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) st = xpc_dictionary_get_int64(reply, "status");
        dispatch_semaphore_signal(done);
        dispatch_release(done);
    });
    xpc_release(m);
    xpc_release(c);
    // hubd answers within its own 3 s; this bound only guards a hubd that hangs.
    waited = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC));
    dispatch_release(done);
    if (waited != 0) return -2;
    return (int)st;
}

int HalSourceSetRate(uint32_t hash, int rate) {
    xpc_object_t m;
    // SetPropertyData's thread, under g_lock: its own reference (audit 3 H2).
    xpc_connection_t c = ConnRetain(1);
    if (!c) return 0;
    m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", "set_rate");
    xpc_dictionary_set_uint64(m, "hash", hash);
    xpc_dictionary_set_int64(m, "rate", rate);
    xpc_connection_send_message_with_reply(c, m, g_q, ^(xpc_object_t reply) {
        const int64_t st = xpc_get_type(reply) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_int64(reply, "status") : -1;
        os_log(Log(), "box hw_%08x: %d Hz asked of hubd -> %lld", hash, rate, (long long)st);
    });
    xpc_release(m);
    xpc_release(c);
    return 1;
}

const char* HalSourceKind(void) { return g_kind; }
