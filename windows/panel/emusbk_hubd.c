// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hubd.c — emusbk_hubd.exe, the routing hub's own process.
//
// docs/windows-hubd-plan.md, steps 3 to 5. The owner's rule (2026-09-16):
// all audio processing leaves the UI, and the panel is only a control and
// monitoring tool - it never hosts the hub, not even as a fallback. This
// process hosts the hub - linked in, since the suite's split by job
// (docs/hub-move-plan.md, step 2); it was the registered DLL's exports -
// and the bridge agents (emusbk_bridge_agent.c), and does nothing else: no window,
// no UI, no settings of its own. One exception, once per user: the
// first-run setup (HubdBridgeProc) routes a new user's bridge to their box
// and makes it Windows' default device. It is the Windows counterpart of
// linux/hubd.
//
//   emusbk_hubd.exe          host the hub until told to stop
//   emusbk_hubd.exe --stop   stop the running one; returns once it has gone
//
// WHO STARTS IT MATTERS. Windows attributes a process to the app that
// launched it: a child of a throttled window is throttled with it, detached
// or not (plan, step 1, measured). So it is started by the shell - its logon
// Run entry, or the panel asking the desktop shell to run it (step 4,
// measured) - never as anyone's direct child.
//
// WHO HOSTS THE HUB is decided by the hub's own claim (Local\emusbk_hub_v1,
// hub/emusbk_hub.cpp). The panel no longer takes it; if something else holds
// it (a test harness), this process waits and retries once a second.
//
// HOW THE PANEL REACHES IT: emusbk_hubd_ipc.h. Status goes out through the
// status block the hub publishes itself, and the bridge agents' through
// theirs (emusbk_bridge_status.h); commands come in over a named pipe; a
// nudge through a named event; stop through another.
//
// Diagnostics go to OutputDebugString (DebugView, dbgcap): there is nowhere
// else for a windowless process to say anything.
//
// Exit codes: 0 stopped cleanly (or --stop: nothing left running),
//             1 cannot run (no event),
//             2 another emusbk_hubd.exe is already running,
//             3 --stop: the running one did not exit in time.

#include <windows.h>
#include <sddl.h>        // ConvertSidToStringSidW, ConvertStringSecurityDescriptor...
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>      // _countof
#include <string.h>
#include <wchar.h>

#include "../../hub/emusbk_hub.h"
#include "../../model/emusbk_model.h"   // VirtualsEnumerate: the bridge order
#include "../../engine/emusbk_contract.h" // EMUSBK_REG_ROOT_W, in the model's FIRSTRUN_KEY
#include "../../engine/emusbk_settings.h"

#include "emusbk_bridge_agent.h"
#include "emusbk_default_endpoint.h"
#include "emusbk_hubd_ipc.h"
#include "emusbk_process_qos.h"

// The hub's EmusbkHubStop joins its supervisor for up to 10 s, and the
// supervisor tears the pump and the captures down first.
#define HUBD_STOP_WAIT_MS 20000
// A client that connected but does not send, or does not collect its reply,
// is dropped after this - it must not hold the only pipe instance.
#define HUBD_PIPE_IO_MS   EMUSBK_HUBD_PIPE_IO_MS
// How long the service waits for a command in progress before stopping the
// hub regardless. A RecStop mid-close is the slow case.
#define HUBD_IPC_JOIN_MS  5000
// How long it waits for the bridge agents to stop, counted from the same
// moment (both threads see the stop event at once). An agent joins each of
// its threads for up to 3 s and leaks rather than frees under one that did
// not end (emusbk_bridge_agent.c); a normal stop takes milliseconds.
#define HUBD_BRIDGE_JOIN_MS 10000
// The first-run setup (FirstRunRoutingApply) is asked this often until it
// is settled - waiting for a box to be connected, typically - and Windows
// is pointed at the bridge for up to HUBD_FIRSTRUN_DEFAULT_MS after, while
// its endpoints come up.
#define HUBD_FIRSTRUN_POLL_MS    3000
#define HUBD_FIRSTRUN_DEFAULT_MS 30000

// Linked in (hub/emusbk_hub*.cpp, emusbk_identify.cpp), declared by no header
// this C unit includes.
void __cdecl EmusbkHubNudge(void);
int  __cdecl EmusbkIdentify(const wchar_t* instance_id);
int  __cdecl EmusbkIdentifyShutdown(unsigned int ms);

// What a command calls: the hub's and Identify's, linked in. The service
// loads no DLL at all since the suite's split by job: the firmware update
// (step 3) and the latency calibration (step 4) are the panel's.
typedef int  (__cdecl* HubdIntFn)(void);
typedef void (__cdecl* HubdVoidFn)(void);
typedef void (__cdecl* HubdIntArgFn)(int);
typedef int  (__cdecl* HubdStatusFn)(EmusbkHubStatus* out);
typedef int  (__cdecl* HubdArmFn)(const wchar_t* base_path, int fmt);
typedef int  (__cdecl* HubdOneShotFn)(const wchar_t* instance_id, int rate_hz);
typedef int  (__cdecl* HubdIdentifyFn)(const wchar_t* instance_id);
typedef int  (__cdecl* HubdShutdownFn)(unsigned int ms);
typedef struct HubdExports {
    HubdIntFn     start;
    HubdVoidFn    stop;
    HubdStatusFn  get_status;
    HubdVoidFn    nudge;
    HubdIntArgFn  set_load_prof;
    HubdArmFn     rec_arm;
    HubdVoidFn    rec_unarm;
    HubdIntFn     rec_start;
    HubdIntArgFn  rec_pause;
    HubdVoidFn    rec_stop;
    HubdOneShotFn box_rate_oneshot;
    // Identify: a box says its name (emusbk_identify.cpp).
    HubdIdentifyFn  identify;
    HubdShutdownFn  identify_shutdown;
} HubdExports;

static HubdExports g_x;
static HANDLE      g_stop_evt;   // EMUSBK_HUBD_STOP_NAME
// EMUSBK_HUBD_WAKE_NAME - or, if that could not be created, an unnamed event
// nothing ever sets, so the command thread's wait array is always the same
// shape (WaitForMultipleObjects refuses an array with a handle in it twice).
static HANDLE      g_wake_evt;

static void Say(const wchar_t* fmt, ...) {
    wchar_t line[512];
    const int n = swprintf(line, _countof(line), L"[emusbk_hubd %lu] ",
                           GetCurrentProcessId());
    if (n < 0) return;
    va_list ap;
    va_start(ap, fmt);
    vswprintf(line + n, _countof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    line[_countof(line) - 1] = L'\0';
    OutputDebugStringW(line);
}

// --stop. Signals the running instance and waits until it has gone.
static int StopRunning(void) {
    HANDLE inst = OpenMutexW(SYNCHRONIZE, FALSE, EMUSBK_HUBD_INSTANCE_NAME);
    if (!inst) return 0;                          // nothing running
    // The instance creates its stop event just after its mutex, so a
    // --stop landing in between finds no event yet: keep trying while
    // waiting, in short slices.
    int signalled = 0;
    DWORD waited = 0, w = WAIT_TIMEOUT;
    while (waited < HUBD_STOP_WAIT_MS) {
        if (!signalled) {
            HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, EMUSBK_HUBD_STOP_NAME);
            if (ev) {
                SetEvent(ev);
                CloseHandle(ev);
                signalled = 1;
            }
        }
        // Owned by the instance for its whole life: abandoned when it
        // ends. WAIT_OBJECT_0 means it was already gone and this handle
        // alone kept the name alive.
        w = WaitForSingleObject(inst, 100);
        if (w != WAIT_TIMEOUT) break;
        waited += 100;
    }
    if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) ReleaseMutex(inst);
    CloseHandle(inst);
    return (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) ? 0 : 3;
}

// =====================================================================
// Commands - the named pipe.
// =====================================================================

// The pipe's security: this user and SYSTEM, nobody else, nothing
// inherited. LocalFree the result.
static PSECURITY_DESCRIPTOR HubdPipeSecurity(void) {
    PSECURITY_DESCRIPTOR sd = NULL;
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return NULL;
    BYTE  buf[512];
    DWORD len = 0;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &len)) {
        LPWSTR sid = NULL;
        if (ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &sid)) {
            wchar_t sddl[256];
            _snwprintf_s(sddl, _countof(sddl), _TRUNCATE,
                         L"D:P(A;;GA;;;%ls)(A;;GA;;;SY)", sid);
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl, SDDL_REVISION_1, &sd, NULL)) {
                sd = NULL;
            }
            LocalFree(sid);
        }
    }
    CloseHandle(tok);
    return sd;
}

// Wait for an overlapped pipe operation, bounded, and abandoned on stop.
// 1 = it completed (*n = bytes), 0 = it failed, timed out or was cancelled.
static int HubdIoWait(HANDLE pipe, OVERLAPPED* ov, DWORD ms, DWORD* n) {
    HANDLE hs[2] = { ov->hEvent, g_stop_evt };
    const DWORD w = WaitForMultipleObjects(2, hs, FALSE, ms);
    if (w == WAIT_OBJECT_0) return GetOverlappedResult(pipe, ov, n, FALSE) ? 1 : 0;
    CancelIoEx(pipe, ov);
    GetOverlappedResult(pipe, ov, n, TRUE);       // let the cancelled I/O finish
    return 0;
}

static LONG HubdDispatch(const EmusbkHubdRequest* rq) {
    switch (rq->op) {
    case EMUSBK_HUBD_OP_SET_LOAD_PROF: {
        if (!g_x.set_load_prof) return EMUSBK_HUBD_RESULT_UNSUPPORTED;
        const int on = (rq->arg != 0);
        // "Make it so", not "switch it": EmusbkHubSetLoadProf(1) clears the
        // counters on EVERY call, and a client cannot see the hub's state
        // until the next publish, so a re-sent wish would wipe the very
        // peak it is waiting to read.
        if (g_x.get_status) {
            static EmusbkHubStatus s;             // ~13 KB; this thread only
            memset(&s, 0, sizeof(s));
            s.struct_size = sizeof(s);
            if (g_x.get_status(&s) == 0 && s.load_prof_on == on) return 0;
        }
        g_x.set_load_prof(on);
        return 0;
    }
    case EMUSBK_HUBD_OP_REC_ARM:
        return g_x.rec_arm ? (LONG)g_x.rec_arm(rq->path, (int)rq->arg)
                           : EMUSBK_HUBD_RESULT_UNSUPPORTED;
    case EMUSBK_HUBD_OP_REC_UNARM:
        if (!g_x.rec_unarm) return EMUSBK_HUBD_RESULT_UNSUPPORTED;
        g_x.rec_unarm();
        return 0;
    case EMUSBK_HUBD_OP_REC_START:
        return g_x.rec_start ? (LONG)g_x.rec_start() : EMUSBK_HUBD_RESULT_UNSUPPORTED;
    case EMUSBK_HUBD_OP_REC_PAUSE:
        if (!g_x.rec_pause) return EMUSBK_HUBD_RESULT_UNSUPPORTED;
        g_x.rec_pause(rq->arg != 0);
        return 0;
    case EMUSBK_HUBD_OP_REC_STOP:
        if (!g_x.rec_stop) return EMUSBK_HUBD_RESULT_UNSUPPORTED;
        g_x.rec_stop();
        return 0;
    case EMUSBK_HUBD_OP_BOX_RATE_ONESHOT:
        // path = the box's instance id (terminated by the caller of this).
        return g_x.box_rate_oneshot ? (LONG)g_x.box_rate_oneshot(rq->path, (int)rq->arg)
                                    : EMUSBK_HUBD_RESULT_UNSUPPORTED;
    case EMUSBK_HUBD_OP_LATCAL_START:
    case EMUSBK_HUBD_OP_LATCAL_PROCEED:
    case EMUSBK_HUBD_OP_LATCAL_CANCEL:
        // RETIRED: the panel measures itself since the suite's split by job
        // (emusbk_latcal.cpp). An older panel asking is told so.
        return EMUSBK_HUBD_RESULT_UNSUPPORTED;
    case EMUSBK_HUBD_OP_FWUPDATE_START:
        // RETIRED: the panel flashes itself since the suite's split by job
        // (emusbk_fwflash.cpp). An older panel asking is told so.
        return EMUSBK_HUBD_RESULT_UNSUPPORTED;
    case EMUSBK_HUBD_OP_IDENTIFY:
        // path = the box's instance id. Returns once the voice plays (or
        // is refused), within a second; the rest plays on Identify's own thread.
        return g_x.identify ? (LONG)g_x.identify(rq->path)
                            : EMUSBK_HUBD_RESULT_UNSUPPORTED;
    default:
        return EMUSBK_HUBD_RESULT_BAD_REQUEST;
    }
}

// One connected client: read one request, answer it, let it collect the
// answer. The caller disconnects.
static void HubdServeOne(HANDLE pipe, HANDLE io_evt) {
    EmusbkHubdRequest rq;
    EmusbkHubdReply   rp;
    OVERLAPPED ov;
    DWORD n = 0;

    // Byte counts always from GetOverlappedResult: on an overlapped handle
    // the direct out-parameter is unreliable, so it is passed as NULL.
    memset(&rq, 0, sizeof(rq));
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = io_evt;
    ResetEvent(io_evt);
    int ok = ReadFile(pipe, &rq, sizeof(rq), NULL, &ov) ? 1 : 0;
    if (ok) {
        ok = GetOverlappedResult(pipe, &ov, &n, FALSE) ? 1 : 0;
    } else if (GetLastError() == ERROR_IO_PENDING) {
        ok = HubdIoWait(pipe, &ov, HUBD_PIPE_IO_MS, &n);
    }
    // A message longer than a request fails the read (ERROR_MORE_DATA);
    // nothing readable at all gets no answer.
    if (!ok) return;

    memset(&rp, 0, sizeof(rp));
    rp.magic = EMUSBK_HUBD_PIPE_MAGIC;
    rp.size  = sizeof(rp);
    rp.op    = rq.op;
    if (n != sizeof(rq) || rq.magic != EMUSBK_HUBD_PIPE_MAGIC ||
        rq.size != sizeof(rq) || rq.op < 1 || rq.op > EMUSBK_HUBD_OP_MAX) {
        rp.result = EMUSBK_HUBD_RESULT_BAD_REQUEST;
    } else {
        rq.path[MAX_PATH - 1] = L'\0';           // the client's string, terminated
        rp.result = HubdDispatch(&rq);
    }

    memset(&ov, 0, sizeof(ov));
    ov.hEvent = io_evt;
    ResetEvent(io_evt);
    ok = WriteFile(pipe, &rp, sizeof(rp), NULL, &ov) ? 1 : 0;
    if (ok) {
        ok = GetOverlappedResult(pipe, &ov, &n, FALSE) ? 1 : 0;
    } else if (GetLastError() == ERROR_IO_PENDING) {
        ok = HubdIoWait(pipe, &ov, HUBD_PIPE_IO_MS, &n);
    }
    if (!ok || n != sizeof(rp)) return;

    // Disconnecting discards anything the client has not read yet, so wait
    // for it to close its end - which it does the moment it has the reply -
    // before the caller disconnects. The read fails when it does.
    BYTE b;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = io_evt;
    ResetEvent(io_evt);
    if (!ReadFile(pipe, &b, 1, NULL, &ov) && GetLastError() == ERROR_IO_PENDING) {
        HubdIoWait(pipe, &ov, HUBD_PIPE_IO_MS, &n);
    }
}

// Without a pipe: only the wake event is served, until stop.
static void HubdWakeLoop(void) {
    HANDLE hs[2] = { g_stop_evt, g_wake_evt };
    for (;;) {
        const DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
        if (w == WAIT_OBJECT_0 + 1) {
            if (g_x.nudge) g_x.nudge();
            continue;
        }
        if (w != WAIT_OBJECT_0) {
            Say(L"wake wait failed (error %lu)\n", GetLastError());
            WaitForSingleObject(g_stop_evt, INFINITE);
        }
        return;
    }
}

// The pipe and the wake event, until stop. `pipe` and `io_evt` are valid
// handles - the caller only comes here with both.
static void HubdServeLoop(HANDLE pipe, HANDLE io_evt) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    int pending = 0, said_error = 0;
    for (;;) {
        if (!pending) {
            memset(&ov, 0, sizeof(ov));
            ov.hEvent = io_evt;
            ResetEvent(io_evt);
            if (ConnectNamedPipe(pipe, &ov)) {
                HubdServeOne(pipe, io_evt);
                DisconnectNamedPipe(pipe);
                continue;
            }
            const DWORD e = GetLastError();
            if (e == ERROR_PIPE_CONNECTED) {      // connected before we asked
                HubdServeOne(pipe, io_evt);
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (e == ERROR_NO_DATA) {             // came and went already
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (e == ERROR_IO_PENDING) {
                pending = 1;
            } else if (!said_error) {
                Say(L"pipe connect failed (error %lu); retrying\n", e);
                said_error = 1;
            }
        }

        HANDLE hs[3] = { g_stop_evt, g_wake_evt, io_evt };
        // Without a connect in flight (it failed) this is also the retry
        // pause, so it is never a spin.
        const DWORD w = WaitForMultipleObjects(pending ? 3u : 2u, hs, FALSE,
                                               pending ? INFINITE : 1000);
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_OBJECT_0 + 1) {
            if (g_x.nudge) g_x.nudge();
            continue;
        }
        if (w == WAIT_OBJECT_0 + 2) {
            pending = 0;
            DWORD d = 0;
            if (GetOverlappedResult(pipe, &ov, &d, FALSE)) HubdServeOne(pipe, io_evt);
            DisconnectNamedPipe(pipe);
            continue;
        }
        if (w == WAIT_TIMEOUT) continue;
        Say(L"command wait failed (error %lu); commands stop\n", GetLastError());
        WaitForSingleObject(g_stop_evt, INFINITE);
        break;
    }

    if (pending) {
        DWORD d = 0;
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, &d, TRUE);
    }
}

// The command thread: serves the pipe, and turns the wake event into a
// nudge. Ends when the stop event is set.
static DWORD WINAPI HubdIpcProc(LPVOID arg) {
    (void)arg;
    wchar_t name[64];
    EmusbkHubdPipeName(name, _countof(name));

    PSECURITY_DESCRIPTOR sd = HubdPipeSecurity();
    HANDLE io_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE pipe   = INVALID_HANDLE_VALUE;
    // Without a user-only descriptor there is no pipe at all: the default
    // one would admit more than this user.
    if (sd && io_evt) {
        SECURITY_ATTRIBUTES sa;
        sa.nLength              = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle       = FALSE;
        // FIRST_PIPE_INSTANCE: if the name is already taken, it is not ours
        // to serve.
        pipe = CreateNamedPipeW(name,
                                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                                FILE_FLAG_FIRST_PIPE_INSTANCE,
                                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE |
                                PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                1, sizeof(EmusbkHubdReply),
                                sizeof(EmusbkHubdRequest), 0, &sa);
    }
    if (io_evt && pipe && pipe != INVALID_HANDLE_VALUE) {
        Say(L"commands on %ls\n", name);
        HubdServeLoop(pipe, io_evt);
        CloseHandle(pipe);
    } else {
        Say(L"no command pipe %ls (error %lu): recorder and load commands "
            L"will not reach the hub\n", name, GetLastError());
        HubdWakeLoop();
    }
    if (io_evt) CloseHandle(io_evt);
    if (sd) LocalFree(sd);
    return 0;
}

// =====================================================================
// Bridge agents - docs/windows-hubd-plan.md, step 5.
// =====================================================================

// The agent thread: every BRIDGE_AGENT_TICK_MS it reconciles the agents
// with the bridge slots (which runs their clock servos too) and publishes
// their readouts. Ends when the stop event is set, stopping every agent on
// the way out - a bridge lives exactly as long as the service.
//
// What the first-run setup did, for the control panel to show once
// (FIRSTRUN_NOTICE_VALUE): this process has no window to say it in.
static void HubdFirstRunNotice(const wchar_t* bridge, const wchar_t* box, int set) {
    wchar_t text[256];
    if (set == (EMU_DEFAULT_RENDER | EMU_DEFAULT_CAPTURE)) {
        swprintf(text, _countof(text),
                 L"Windows sound now plays through the %ls and records from it "
                 L"(%ls -> Mixer -> %ls). Change it on the Router tab.",
                 box, bridge, box);
    } else {
        swprintf(text, _countof(text),
                 L"%ls now plays through the Mixer to the %ls and records from it. "
                 L"Choose \"Emusbk Audio %ls\" in Windows Sound settings to use it.",
                 bridge, box, bridge);
    }
    EmuSettingsSetString(EMU_SETTINGS_USER, FIRSTRUN_KEY, FIRSTRUN_NOTICE_VALUE, text);
}

// The one thread that starts, stops and reads the agents, as the panel's
// UI thread was: nothing in emusbk_bridge_agent.c locks its agent table.
//
// And the FIRST-RUN SETUP: a user with no configuration, a bridge, and a box
// connected for the first time gets the bridge routed through the Mixer to
// that box (FirstRunRoutingApply, the model's rule) and Windows pointed at
// the bridge (DefaultEndpointsSetBridge) - once, never again. Here because
// this is the thread that already keeps the endpoint list, and the service
// runs at every logon, panel or not.
static DWORD WINAPI HubdBridgeProc(LPVOID arg) {
    (void)arg;
    // The bridge ORDER is decided in one place, the model's endpoint list
    // (VirtualsEnumerate: bridges first, natural A-Z), and an unnamed
    // driver node is bound by its bridge's position in that order. So the
    // names come through it, exactly as the panel passed them, rather than
    // from a second copy of the rule. On the heap: the model carries a whole
    // hub status snapshot and every routing cell, too much for a stack.
    EmuModel* m = (EmuModel*)calloc(1, sizeof(*m));
    if (!m) {
        Say(L"out of memory: no bridge agents\n");
        return 0;
    }
    Say(L"bridge agents on a %d ms tick\n", BRIDGE_AGENT_TICK_MS);
    // Before the first sync: no render thread exists yet to set it.
    const HANDLE wake = BridgeAgentsWakeEvent();

    int       first_run_done = 0;
    ULONGLONG first_run_next = 0;
    ULONGLONG first_run_default_until = 0;   // 0 = not pointing Windows at it
    int       first_run_set = 0;             // EMU_DEFAULT_* done so far
    wchar_t   first_run_bridge[80] = L"";
    wchar_t   first_run_box[64] = L"";

    ULONGLONG next = GetTickCount64();
    for (;;) {
        VirtualsEnumerate(m);
        const wchar_t* names[EMU_MODEL_MAX_SLOTS];
        int n = 0;
        for (int i = 0; i < m->n_virtuals; i++) {
            if (m->virtuals[i].kind == EMU_SLOT_BRIDGE) names[n++] = m->virtuals[i].name;
        }
        BridgeAgentsSync(names, n);
        BridgeAgentsPublish();

        if (!first_run_done && GetTickCount64() >= first_run_next) {
            int dev = -1;
            const int r = FirstRunRoutingApply(m, first_run_bridge, _countof(first_run_bridge), &dev);
            first_run_next = GetTickCount64() + HUBD_FIRSTRUN_POLL_MS;
            if (r != EMU_FIRSTRUN_WAIT) first_run_done = 1;
            if (r == EMU_FIRSTRUN_APPLIED) {
                swprintf(first_run_box, _countof(first_run_box), L"%ls",
                         (dev >= 0 && dev < m->n_devs) ? m->dev_name[dev] : L"E-mu box");
                Say(L"first run: %ls -> Mixer -> %ls, and %ls -> %ls\n",
                    first_run_bridge, first_run_box, first_run_box, first_run_bridge);
                if (g_x.nudge) g_x.nudge();
                first_run_default_until = GetTickCount64() + HUBD_FIRSTRUN_DEFAULT_MS;
            }
        }
        // Its endpoints are active once its agent has plugged the jack - at
        // once on a running service, a tick or two after on a fresh one.
        if (first_run_default_until) {
            const int all = EMU_DEFAULT_RENDER | EMU_DEFAULT_CAPTURE;
            first_run_set |= DefaultEndpointsSetBridge(first_run_bridge, all & ~first_run_set);
            if (first_run_set == all || GetTickCount64() >= first_run_default_until) {
                Say(L"first run: Windows default playback %ls, recording %ls\n",
                    (first_run_set & EMU_DEFAULT_RENDER)  ? first_run_bridge : L"unchanged",
                    (first_run_set & EMU_DEFAULT_CAPTURE) ? first_run_bridge : L"unchanged");
                HubdFirstRunNotice(first_run_bridge, first_run_box, first_run_set);
                first_run_default_until = 0;
            }
        }

        // On the ideal time, not on when this pass ended: the clock servos
        // are tuned to updates BRIDGE_AGENT_TICK_MS apart, and a pass that
        // opened a device can take a while. A pass that overran skips the
        // ticks it missed rather than running them back to back, as the
        // panel's timer did.
        next += BRIDGE_AGENT_TICK_MS;
        ULONGLONG now = GetTickCount64();
        while (next <= now) next += BRIDGE_AGENT_TICK_MS;
        // A stream that starts is answered at once (BridgeAgentsWake), and
        // the wait then goes on to the SAME tick: the early pass is extra,
        // it never moves the tick the clock servos are tuned to.
        DWORD w;
        for (;;) {
            const HANDLE hs[2] = { g_stop_evt, wake };
            w = WaitForMultipleObjects(wake ? 2 : 1, hs, FALSE, (DWORD)(next - now));
            if (w != WAIT_OBJECT_0 + 1) break;
            BridgeAgentsWake();
            now = GetTickCount64();
            if (next <= now) { w = WAIT_TIMEOUT; break; }
        }
        if (w == WAIT_TIMEOUT) continue;
        if (w == WAIT_FAILED) {
            // A wait that cannot wait would turn this loop into a spin, and
            // the audio cannot run without it: the service stops, as its
            // own loop does in the same case.
            Say(L"bridge wait failed (error %lu); stopping\n", GetLastError());
            SetEvent(g_stop_evt);
        }
        break;
    }

    BridgeAgentsStopAll();
    BridgeAgentsPublishClose();
    free(m);
    Say(L"bridge agents stopped\n");
    return 0;
}

// =====================================================================
// Hosting.
// =====================================================================

// Host the hub - linked into this process - until the stop event is set.
// 0 = stopped cleanly.
static int HostHub(void) {
    // THE HUB AND IDENTIFY ARE THIS PROCESS'S OWN (docs/hub-move-plan.md,
    // step 2): linked in, called directly. They were the DLL's exports,
    // bound by name - and Identify's voice in the hub's stream is a call
    // into the hub's own state, so it must run beside the copy of the hub
    // that is running.
    g_x.start            = EmusbkHubStart;
    g_x.stop             = EmusbkHubStop;
    g_x.get_status       = EmusbkHubGetStatus;
    g_x.nudge            = EmusbkHubNudge;
    g_x.set_load_prof    = EmusbkHubSetLoadProf;
    g_x.rec_arm          = EmusbkHubRecArm;
    g_x.rec_unarm        = EmusbkHubRecUnarm;
    g_x.rec_start        = EmusbkHubRecStart;
    g_x.rec_pause        = EmusbkHubRecPause;
    g_x.rec_stop         = EmusbkHubRecStop;
    g_x.box_rate_oneshot = EmusbkHubBoxRateOneShot;
    g_x.identify          = EmusbkIdentify;
    g_x.identify_shutdown = EmusbkIdentifyShutdown;
    Say(L"started\n");

    // Commands are served whether or not the hub is hosted here yet: an
    // answer from the hub ("not armed", "bus not running") is more useful
    // to the panel than no answer.
    HANDLE ipc = CreateThread(NULL, 0, HubdIpcProc, NULL, 0, NULL);
    if (!ipc) Say(L"cannot start the command thread (error %lu)\n", GetLastError());

    // Also whether or not the hub is hosted here: a bridge carries audio
    // into its ring for whichever process hosts the hub. The device claims
    // they publish go through this process's hub - the one its streams
    // claim through - so the two share one count per device, and an
    // aggregate cell resolves to a member by the shared readers the hub
    // and the virtuals use.
    HANDLE bridges = CreateThread(NULL, 0, HubdBridgeProc, NULL, 0, NULL);
    if (!bridges) Say(L"cannot start the bridge thread (error %lu): no bridge "
                      L"carries audio\n", GetLastError());

    int hosting = 0, last = -1;
    for (;;) {
        if (!hosting) {
            const int r = g_x.start();
            if (r == 0) {
                hosting = 1;
                Say(L"hosting the hub\n");
            } else if (r != last) {
                // Said once per change, not once a second.
                if (r == 1) {
                    Say(L"another process hosts the hub; waiting to take it over\n");
                } else {
                    Say(L"the hub failed to start (%d); retrying every second\n", r);
                }
            }
            last = r;
        }
        const DWORD w = WaitForSingleObject(g_stop_evt, hosting ? INFINITE : 1000);
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_FAILED) {
            // A wait that cannot wait would turn this loop into a spin.
            Say(L"wait failed (error %lu); stopping\n", GetLastError());
            SetEvent(g_stop_evt);                 // and so does the command thread
            break;
        }
    }

    // The command thread sees the same event. A command still running - a
    // RecStop closing its file - is given a moment; past that the hub is
    // stopped regardless, and the thread ends with the process.
    const ULONGLONG stop_at = GetTickCount64();
    if (ipc) {
        if (WaitForSingleObject(ipc, HUBD_IPC_JOIN_MS) != WAIT_OBJECT_0) {
            Say(L"a command is still running; stopping the hub anyway\n");
        }
        CloseHandle(ipc);
    }
    // So does the bridge thread, which stops every agent - before the hub,
    // as the panel did, so their rings are released before anything else
    // unwinds. An agent that will not stop is left to end with the process.
    if (bridges) {
        const ULONGLONG spent = GetTickCount64() - stop_at;
        const DWORD left = (spent < HUBD_BRIDGE_JOIN_MS)
                         ? (DWORD)(HUBD_BRIDGE_JOIN_MS - spent) : 0;
        if (WaitForSingleObject(bridges, left) != WAIT_OBJECT_0) {
            Say(L"the bridge agents are still stopping; stopping the hub anyway\n");
        }
        CloseHandle(bridges);
    }
    // A recording in progress is FINISHED before the hub goes, the same
    // call a Stop press makes. The WAV writer writes its sizes as zero at
    // open and patches them in at close (hub/emusbk_wavwriter.cpp), and
    // EmusbkHubStop does not close a take - so without this, stopping the
    // service would leave a file claiming to hold no audio.
    if (hosting && g_x.rec_stop) g_x.rec_stop();
    // An Identify that opened an idle box holds it the same way, for a
    // couple of seconds at most.
    if (g_x.identify_shutdown && g_x.identify_shutdown(5000) != 0) {
        Say(L"an Identify is still playing; stopping the hub anyway\n");
    }
    // Joins the supervisor, which tears down the pump and the captures and
    // releases the devices and the claim.
    if (hosting) g_x.stop();
    Say(L"stopped\n");
    return 0;
}

_Use_decl_annotations_
int APIENTRY wWinMain(HINSTANCE hInst, HINSTANCE hPrev,
                      LPWSTR cmdLine, int show) {
    (void)hInst; (void)hPrev; (void)show;

    if (cmdLine && wcsstr(cmdLine, L"--stop")) return StopRunning();

    // THE INSTALLER'S "remove the bridge, and its settings" (emusbk.iss):
    // every bridge endpoint's routing and mixer strip go from THIS user's
    // settings, by the model's own purge (BridgesPurgeRouting) - the one
    // the panel's Delete uses. Run as the user, since routing is per-user,
    // and before the elevated step deletes the slots that name them. No
    // hub, no instance mutex: a one-shot that returns.
    if (cmdLine && wcsstr(cmdLine, L"--purge-bridge-routing")) {
        const int n = BridgesPurgeRouting();
        Say(L"purged the routing of %d bridge endpoint(s)\n", n);
        return 0;
    }

    // FIRST, before any thread or timer exists: the throttling opt-out
    // only holds when it is set before the process asks for a timer
    // (emusbk_process_qos.c, measured).
    EmuOptOutOfPowerThrottling();
    // Above the normal band for the supervisor, which decides when the bus
    // starts and stops. Not HIGH, and never REALTIME: the audio threads are
    // already in the real-time band through MMCSS "Pro Audio", and a
    // REALTIME process can starve input and disk (plan, Pro Audio).
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

    // One instance. A handle held only for a moment - a --stop waiting on
    // the previous instance, a panel checking whether the service runs -
    // also makes the name exist, so retry briefly before believing another
    // instance runs.
    HANDLE inst = NULL;
    for (int i = 0; i < 40; i++) {
        inst = CreateMutexW(NULL, TRUE, EMUSBK_HUBD_INSTANCE_NAME);
        if (!inst) {
            Say(L"cannot create %ls (error %lu)\n", EMUSBK_HUBD_INSTANCE_NAME, GetLastError());
            return 1;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
        CloseHandle(inst);                        // did not get ownership
        inst = NULL;
        Sleep(50);
    }
    if (!inst) {
        Say(L"another emusbk_hubd.exe is running\n");
        return 2;
    }

    g_stop_evt = CreateEventW(NULL, TRUE, FALSE, EMUSBK_HUBD_STOP_NAME);
    if (!g_stop_evt) {
        Say(L"cannot create %ls (error %lu)\n", EMUSBK_HUBD_STOP_NAME, GetLastError());
        ReleaseMutex(inst);
        CloseHandle(inst);
        return 1;
    }
    // Only a --stop aimed at the previous instance can still hold it, and
    // that stop is not for us.
    if (GetLastError() == ERROR_ALREADY_EXISTS) ResetEvent(g_stop_evt);

    // Auto-reset: one set, one supervisor pass. A panel holding a handle
    // from before keeps working, since it is the same named object.
    g_wake_evt = CreateEventW(NULL, FALSE, FALSE, EMUSBK_HUBD_WAKE_NAME);
    if (!g_wake_evt) {
        Say(L"cannot create %ls (error %lu): routing edits apply on the next "
            L"supervisor pass\n", EMUSBK_HUBD_WAKE_NAME, GetLastError());
        g_wake_evt = CreateEventW(NULL, FALSE, FALSE, NULL);   // never set
        if (!g_wake_evt) {
            Say(L"cannot create an event (error %lu)\n", GetLastError());
            CloseHandle(g_stop_evt);
            ReleaseMutex(inst);
            CloseHandle(inst);
            return 1;
        }
    }

    // The Netpoints become Vaux (2026-12-05): their settings and routes move
    // before the hub reads them, whether or not the panel runs. Once.
    {
        const int moved = VauxMigrate();
        if (moved) Say(L"moved %d Netpoint(s) to Vaux\n", moved);
    }

    const int rc = HostHub();

    CloseHandle(g_wake_evt);
    CloseHandle(g_stop_evt);
    ReleaseMutex(inst);
    CloseHandle(inst);
    return rc;
}
