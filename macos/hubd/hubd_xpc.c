// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubd_xpc.c - emusbk-hubd's Mach service; see hubd_xpc.h.
//
// Everything runs on the main queue - the listener, every peer's messages,
// the notifications - so the host's list and region callbacks see the box
// table exactly as the rest of the daemon does, with no lock.
//
// WHO MAY CONNECT: the user hubd runs as (the control app, the test tools)
// and _coreaudiod (Core Audio's driver helper, which hosts the plug-in).
// Anyone else is cancelled at once. A region is the box's audio both ways;
// it is not handed to arbitrary processes. The control operations are the
// user's alone: the plug-in maps, wakes and asks for a rate, and nothing
// more.

#include "hubd_xpc.h"
#include "desc_dump.h"
#include "fw_flash.h"
#include "../../engine/emusbk_fwupdate.h"
#include <stdlib.h>
#include "../shared/emusbk_hal_region.h"
#include "../../engine/emusbk_os.h"
#include "../../hub/emusbk_hub.h"

void EmusbkHubNudge(void);      // the hub's members unit; not in its header (as emusbk_hubd.c)

#include <dispatch/dispatch.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xpc/xpc.h>

#define MAX_PEERS 16

static HubdXpcHost      g_host;
static xpc_connection_t g_listener;
static xpc_connection_t g_peers[MAX_PEERS];
static int              g_logged_invalid;

static uid_t CoreAudioUid(void) {
    const struct passwd* p = getpwnam("_coreaudiod");
    return p ? p->pw_uid : (uid_t)202;          // 202 on every macOS release so far
}

static void PeerForget(xpc_connection_t c) {
    int i;
    for (i = 0; i < MAX_PEERS; i++) {
        if (g_peers[i] == c) { xpc_release(g_peers[i]); g_peers[i] = NULL; }
    }
}

static void Reply(xpc_object_t msg, xpc_object_t reply) {
    xpc_connection_t c = xpc_dictionary_get_remote_connection(msg);
    if (c && reply) xpc_connection_send_message(c, reply);
    if (reply) xpc_release(reply);
}

static void OnHello(xpc_object_t msg) {
    HubdXpcBox boxes[EMU_HAL_MAX_DEVICES];
    const int n = g_host.list ? g_host.list(boxes, (int)EMU_HAL_MAX_DEVICES) : 0;
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    xpc_object_t arr = xpc_array_create(NULL, 0);
    int i;
    if (!reply) { xpc_release(arr); return; }
    for (i = 0; i < n; i++) {
        xpc_object_t b = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_uint64(b, "hash", boxes[i].hash);
        xpc_dictionary_set_uint64(b, "created", boxes[i].created);
        xpc_dictionary_set_string(b, "name", boxes[i].name);
        xpc_dictionary_set_string(b, "uid", boxes[i].uid);
        if (boxes[i].label[0]) xpc_dictionary_set_string(b, "label", boxes[i].label);
        xpc_array_append_value(arr, b);
        xpc_release(b);
    }
    xpc_dictionary_set_uint64(reply, "abi", HUBD_XPC_ABI);
    xpc_dictionary_set_uint64(reply, "pid", (uint64_t)getpid());
    xpc_dictionary_set_value(reply, "boxes", arr);
    xpc_release(arr);
    Reply(msg, reply);
}

static void OnMap(xpc_object_t msg) {
    const uint32_t hash = (uint32_t)xpc_dictionary_get_uint64(msg, "hash");
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    int fd = -1;
    uint64_t size = 0, created = 0;
    if (!reply) return;
    if (g_host.region && g_host.region(hash, &fd, &size, &created) && fd >= 0) {
        xpc_object_t xfd = xpc_fd_create(fd);       // dups it; ours stays open
        if (xfd) {
            xpc_dictionary_set_value(reply, "fd", xfd);
            xpc_release(xfd);
            xpc_dictionary_set_uint64(reply, "size", size);
            xpc_dictionary_set_uint64(reply, "created", created);
        } else {
            xpc_dictionary_set_string(reply, "error", "fd");
        }
    } else {
        xpc_dictionary_set_string(reply, "error", "no such box");
    }
    Reply(msg, reply);
}

static void OnSetRate(xpc_object_t msg) {
    const uint32_t hash = (uint32_t)xpc_dictionary_get_uint64(msg, "hash");
    const int rate = (int)xpc_dictionary_get_int64(msg, "rate");
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    const int st = g_host.set_rate ? g_host.set_rate(hash, rate) : 1;
    fprintf(stderr, "hubd: xpc: set_rate hw_%08x %d Hz -> %d\n", hash, rate, st);
    if (!reply) return;
    xpc_dictionary_set_int64(reply, "status", st);
    Reply(msg, reply);
}

// "start": wake the box, and answer once its timeline has settled - the
// reply is held, not the queue: a 20 ms timer looks again.
#define START_TIMEOUT_MS 3000

static void StartPoll(xpc_object_t reply, uint32_t hash, unsigned waited_ms) {
    const int ok = g_host.settled ? g_host.settled(hash) : 0;
    if (ok || waited_ms >= START_TIMEOUT_MS) {
        xpc_connection_t c = xpc_dictionary_get_remote_connection(reply);
        xpc_dictionary_set_int64(reply, "status", ok ? 0 : 3);
        fprintf(stderr, "hubd: xpc: start hw_%08x -> %s after %u ms\n", hash, ok ? "settled" : "TIMED OUT", waited_ms);
        if (c) xpc_connection_send_message(c, reply);
        xpc_release(reply);
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        StartPoll(reply, hash, waited_ms + 20);
    });
}

static void OnStart(xpc_object_t msg) {
    const uint32_t hash = (uint32_t)xpc_dictionary_get_uint64(msg, "hash");
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    const int st = g_host.wake ? g_host.wake(hash) : 2;
    if (!reply) return;
    if (st == 1) { StartPoll(reply, hash, 0); return; }     // holds the reply
    xpc_dictionary_set_int64(reply, "status", st);
    Reply(msg, reply);
}

// ---- the control app's operations (the user's only) -------------------------

static void ReplyStatus(xpc_object_t msg, int64_t st) {
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (!reply) return;
    xpc_dictionary_set_int64(reply, "status", st);
    Reply(msg, reply);
}

static void ReplyEmpty(xpc_object_t msg) {
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (reply) Reply(msg, reply);
}

static void ReplyError(xpc_object_t msg, const char* why) {
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (!reply) return;
    xpc_dictionary_set_string(reply, "error", why);
    Reply(msg, reply);
}

static void OnListBoxes(xpc_object_t msg) {
    HubdBoxInfo boxes[EMU_HAL_MAX_DEVICES];
    const int n = g_host.list_boxes ? g_host.list_boxes(boxes, (int)EMU_HAL_MAX_DEVICES) : 0;
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    xpc_object_t arr;
    int i;
    if (!reply) return;
    arr = xpc_array_create(NULL, 0);
    for (i = 0; i < n; i++) {
        const HubdBoxInfo* b = &boxes[i];
        xpc_object_t d = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_string(d, "key", b->key);
        xpc_dictionary_set_string(d, "name", b->name);
        xpc_dictionary_set_string(d, "instance", b->instance);
        xpc_dictionary_set_string(d, "firmware", b->firmware);
        xpc_dictionary_set_int64(d, "rate_hz", b->rate_hz);
        xpc_dictionary_set_int64(d, "quantum", b->quantum);
        xpc_dictionary_set_int64(d, "out_channels", b->out_channels);
        xpc_dictionary_set_int64(d, "in_channels", b->in_channels);
        xpc_dictionary_set_int64(d, "urbs", b->urbs);
        xpc_dictionary_set_int64(d, "request_ms", b->request_ms);
        xpc_dictionary_set_bool(d, "prefer_1ms", b->prefer_1ms != 0);
        xpc_dictionary_set_bool(d, "out_yielded", b->out_yielded != 0);
        xpc_dictionary_set_bool(d, "in_yielded", b->in_yielded != 0);
        xpc_dictionary_set_bool(d, "idle", b->idle != 0);
        xpc_dictionary_set_bool(d, "settings_stale", b->settings_stale != 0);
        xpc_dictionary_set_int64(d, "dropouts", b->dropouts);
        xpc_dictionary_set_bool(d, "client", b->client != 0);
        xpc_dictionary_set_bool(d, "direct", b->direct != 0);
        xpc_dictionary_set_bool(d, "program", b->program != 0);
        xpc_array_append_value(arr, d);
        xpc_release(d);
    }
    xpc_dictionary_set_value(reply, "boxes", arr);
    xpc_release(arr);
    Reply(msg, reply);
}

static void OnHubStatus(xpc_object_t msg) {
    EmusbkHubStatus st;
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (!reply) return;
    memset(&st, 0, sizeof(st));
    st.struct_size = sizeof(st);
    if (EmusbkHubGetStatus(&st) == 0) xpc_dictionary_set_data(reply, "status", &st, sizeof(st));
    else                              xpc_dictionary_set_string(reply, "error", "no status");
    Reply(msg, reply);
}

static void OnRecStatus(xpc_object_t msg) {
    EmusbkHubRecStatus st;
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (!reply) return;
    memset(&st, 0, sizeof(st));
    st.struct_size = sizeof(st);
    EmusbkHubRecGetStatus(&st);
    xpc_dictionary_set_data(reply, "status", &st, sizeof(st));
    Reply(msg, reply);
}

// 1 if it was one of the control app's operations (answered here).
static int OnControl(xpc_object_t msg, const char* op) {
    if (strcmp(op, "version") == 0) {
        xpc_object_t reply = xpc_dictionary_create_reply(msg);
        if (reply) { xpc_dictionary_set_string(reply, "version", g_host.version ? g_host.version : "?"); Reply(msg, reply); }
    } else if (strcmp(op, "hub_status") == 0) { OnHubStatus(msg);
    } else if (strcmp(op, "rec_status") == 0) { OnRecStatus(msg);
    } else if (strcmp(op, "list_boxes") == 0) { OnListBoxes(msg);
    } else if (strcmp(op, "nudge") == 0)      { EmusbkHubNudge(); ReplyEmpty(msg);
    } else if (strcmp(op, "load_prof") == 0)  { EmusbkHubSetLoadProf(xpc_dictionary_get_bool(msg, "on") ? 1 : 0); ReplyEmpty(msg);
    } else if (strcmp(op, "rec_arm") == 0) {
        const char* path = xpc_dictionary_get_string(msg, "path");
        wchar_t wpath[1024];
        EmuUtf8ToWide(path ? path : "", wpath, sizeof(wpath) / sizeof(wpath[0]));
        ReplyStatus(msg, EmusbkHubRecArm(wpath, (int)xpc_dictionary_get_int64(msg, "fmt")));
    } else if (strcmp(op, "rec_unarm") == 0)  { EmusbkHubRecUnarm(); ReplyEmpty(msg);
    } else if (strcmp(op, "rec_start") == 0)  { ReplyStatus(msg, EmusbkHubRecStart());
    } else if (strcmp(op, "rec_pause") == 0)  { EmusbkHubRecPause(xpc_dictionary_get_bool(msg, "paused") ? 1 : 0); ReplyEmpty(msg);
    } else if (strcmp(op, "rec_stop") == 0)   { EmusbkHubRecStop(); ReplyEmpty(msg);
    } else if (strcmp(op, "restart_box") == 0) {
        const char* key = xpc_dictionary_get_string(msg, "key");
        ReplyStatus(msg, g_host.restart_box && key ? g_host.restart_box(key) : -1);
    } else if (strcmp(op, "restart_all") == 0) {
        ReplyStatus(msg, g_host.restart_all ? g_host.restart_all() : 0);
    } else if (strcmp(op, "fw_start") == 0) {
        const char* key = xpc_dictionary_get_string(msg, "key");
        size_t len = 0;
        const void* img = xpc_dictionary_get_data(msg, "image", &len);
        ReplyStatus(msg, !key || !img || !len || len > EMU_FW_IMAGE_MAX || !g_host.fw_start
                         ? HUBD_FW_START_BAD : g_host.fw_start(key, (const unsigned char*)img, (unsigned)len));
    } else if (strcmp(op, "fw_status") == 0) {
        HubdFwStatus s;
        xpc_object_t reply = xpc_dictionary_create_reply(msg);
        HubdFwStatusGet(&s);
        if (reply) {
            xpc_dictionary_set_int64(reply, "phase", s.phase);
            xpc_dictionary_set_uint64(reply, "hash", s.hash);
            xpc_dictionary_set_int64(reply, "done", s.parts_done);
            xpc_dictionary_set_int64(reply, "total", s.parts_total);
            xpc_dictionary_set_bool(reply, "intact", s.box_intact != 0);
            xpc_dictionary_set_int64(reply, "version_after", s.version_after);
            xpc_dictionary_set_string(reply, "message", s.message);
            Reply(msg, reply);
        }
    } else if (strcmp(op, "dump_desc") == 0) {
        // The box's path here (the box list is the main queue's); the
        // reading off it - a probe is live bus traffic and takes a moment.
        const char* key = xpc_dictionary_get_string(msg, "key");
        const int probe = xpc_dictionary_get_bool(msg, "probe") ? 1 : 0;
        wchar_t* path = (wchar_t*)calloc(512, sizeof(wchar_t));     // the block's copies, freed by it
        char* family = (char*)calloc(64, 1);
        if (!path || !family || !key || !g_host.box_path || !g_host.box_path(key, path, 512, family, 64)) {
            xpc_object_t reply = xpc_dictionary_create_reply(msg);
            free(path); free(family);
            if (reply) { xpc_dictionary_set_string(reply, "error", "no such box"); Reply(msg, reply); }
        } else {
            xpc_retain(msg);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                char* text = HubdDescDump(path, family, probe);
                free(path); free(family);
                xpc_object_t reply = xpc_dictionary_create_reply(msg);
                if (reply) {
                    if (text) xpc_dictionary_set_string(reply, "text", text);
                    else      xpc_dictionary_set_string(reply, "error", "the box did not answer");
                    Reply(msg, reply);
                }
                free(text);
                xpc_release(msg);
            });
        }
    } else {
        return 0;
    }
    return 1;
}

static void OnPeer(xpc_connection_t peer) {
    const uid_t uid = xpc_connection_get_euid(peer);
    const pid_t pid = xpc_connection_get_pid(peer);
    int i, slot = -1;
    if (uid != getuid() && uid != CoreAudioUid()) {
        fprintf(stderr, "hubd: xpc: refused pid %d (uid %u)\n", (int)pid, (unsigned)uid);
        xpc_connection_cancel(peer);
        return;
    }
    for (i = 0; i < MAX_PEERS; i++) if (!g_peers[i]) { slot = i; break; }
    if (slot < 0) {
        fprintf(stderr, "hubd: xpc: too many clients; refused pid %d\n", (int)pid);
        xpc_connection_cancel(peer);
        return;
    }
    g_peers[slot] = (xpc_connection_t)xpc_retain(peer);
    fprintf(stderr, "hubd: xpc: client pid %d (uid %u)\n", (int)pid, (unsigned)uid);
    xpc_connection_set_target_queue(peer, dispatch_get_main_queue());
    {
    const int is_user = uid == getuid();
    xpc_connection_set_event_handler(peer, ^(xpc_object_t ev) {
        if (xpc_get_type(ev) == XPC_TYPE_DICTIONARY) {
            const char* op = xpc_dictionary_get_string(ev, "op");
            if (!op) return;
            if (strcmp(op, "hello") == 0) OnHello(ev);
            else if (strcmp(op, "map") == 0) OnMap(ev);
            else if (strcmp(op, "set_rate") == 0) OnSetRate(ev);
            else if (strcmp(op, "start") == 0) OnStart(ev);
            else if (!is_user) ReplyError(ev, "not allowed");
            else if (!OnControl(ev, op)) ReplyError(ev, "unknown op");
            return;
        }
        if (ev == XPC_ERROR_CONNECTION_INVALID || ev == XPC_ERROR_CONNECTION_INTERRUPTED) {
            fprintf(stderr, "hubd: xpc: client pid %d gone\n", (int)pid);
            PeerForget(peer);
        }
    });
    }
    xpc_connection_resume(peer);
}

int HubdXpcStart(const HubdXpcHost* host) {
    g_host = *host;
    g_listener = xpc_connection_create_mach_service(HUBD_XPC_SERVICE, dispatch_get_main_queue(),
                                                    XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!g_listener) return 0;
    xpc_connection_set_event_handler(g_listener, ^(xpc_object_t ev) {
        if (xpc_get_type(ev) == XPC_TYPE_CONNECTION) { OnPeer((xpc_connection_t)ev); return; }
        if (ev == XPC_ERROR_CONNECTION_INVALID && !g_logged_invalid) {
            // Not registered by launchd: run from a terminal. The directory
            // segment still serves clients that can open it by name.
            g_logged_invalid = 1;
            fprintf(stderr, "hubd: xpc: %s is not registered (not started by launchd) - "
                            "no Mach service; the directory segment only\n", HUBD_XPC_SERVICE);
        }
    });
    xpc_connection_resume(g_listener);
    return 1;
}

void HubdXpcNotifyChanged(void) {
    int i;
    for (i = 0; i < MAX_PEERS; i++) {
        if (!g_peers[i]) continue;
        {
            xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
            xpc_dictionary_set_string(m, "event", "changed");
            xpc_connection_send_message(g_peers[i], m);
            xpc_release(m);
        }
    }
}
