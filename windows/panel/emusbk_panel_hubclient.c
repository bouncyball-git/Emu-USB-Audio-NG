// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_hubclient.c — the panel as a CLIENT of the hub service.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.
//
// The owner's decision (2026-09-16): the panel never hosts the hub - not as
// a fallback, not for a moment. It is a control, monitoring and about tool;
// all audio runs in emusbk_hubd.exe. So every hub entry point the pages call
// (st->m.hub_api, EmuHubApi) is filled from here, and none of it touches the
// hub's code:
//
//   status        read from the status block the hub publishes
//   commands      the service's named pipe, bounded both ways
//   nudge         the service's wake event - never blocks
//   start / stop  NULL: hosting is not the panel's to do
//
// Plus the service's own lifecycle, for the Status tab: its state, and
// Start / Restart / Stop. Start asks the DESKTOP SHELL to run it, which is
// what a Start-menu or logon launch does - measured 2026-09-16: a throttled
// window's own child was throttled 71 of 71 s, the same window starting it
// through the shell 0 of 72 s. All names and the protocol:
// emusbk_hubd_ipc.h.

#include "emusbk_panel_internal.h"
#include "../../hub/emusbk_hub_status_block.h"
#include "emusbk_hubd_ipc.h"

#include <exdisp.h>      // IShellWindows
#include <shldisp.h>     // IShellDispatch2, IShellFolderViewDual
#include <tlhelp32.h>

// Give up on a Start that has not produced a running service by then.
#define HUBSVC_START_TIMEOUT_MS  15000
// Kill a service that was asked to stop and is still there after this -
// past the hub's own stop (supervisor join, up to 10 s) and the command
// thread's grace period.
#define HUBSVC_STOP_KILL_MS      25000

// =====================================================================
// Reading the service.
// =====================================================================

static int HubServicePresent(void) {
    // A handle held for an instant. The service retries its own claim for
    // two seconds when it finds the name taken, so this cannot make it
    // think a second instance runs.
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, EMUSBK_HUBD_INSTANCE_NAME);
    if (!m) return 0;
    CloseHandle(m);
    return 1;
}

// The block, if a running service published it recently. *status and *rec
// (either may be NULL) are filled only on 1; on 0 they are left as they
// were, struct_size included.
static int HubServiceFresh(EmusbkHubStatus* status, EmusbkHubRecStatus* rec,
                           EmusbkHubStatusBlockInfo* info_out) {
    static EmusbkHubStatus    s;       // UI thread only; ~13 KB
    static EmusbkHubRecStatus r;
    EmusbkHubStatusBlockInfo  info;
    memset(&s, 0, sizeof(s));
    s.struct_size = sizeof(s);
    memset(&r, 0, sizeof(r));
    r.struct_size = sizeof(r);
    if (!EmusbkHubStatusBlockRead(&s, &r, &info)) return 0;
    if (!s.running || info.age_ms > EMUSBK_HUB_STATUS_STALE_MS) return 0;
    if (rec && !info.rec_ok) return 0;
    if (status) {
        const unsigned int caller = status->struct_size;
        const unsigned int n = caller < sizeof(s) ? caller : (unsigned int)sizeof(s);
        memcpy(status, &s, n);
        status->struct_size = caller;
    }
    if (rec) {
        const unsigned int caller = rec->struct_size;
        const unsigned int n = caller < sizeof(r) ? caller : (unsigned int)sizeof(r);
        memcpy(rec, &r, n);
        rec->struct_size = caller;
    }
    if (info_out) *info_out = info;
    return 1;
}

// One request, one reply, bounded both ways (emusbk_hubd_ipc.h). The panel
// calls this on its UI thread, exactly where it used to call the hub.
static int HubPipeTransact(const EmusbkHubdRequest* rq, EmusbkHubdReply* rp) {
    return EmusbkHubdTransact(rq, rp);
}

static void ClientNudge(void);

static LONG HubCall(DWORD op, LONG arg, const wchar_t* path) {
    // Only a service that is publishing is asked. One that is not answering
    // its status would most likely not answer the pipe either, and the UI
    // thread would sit out the full wait to find that out.
    if (!HubServiceFresh(NULL, NULL, NULL)) return EMUSBK_HUBD_RESULT_NO_SERVICE;
    EmusbkHubdRequest rq;
    EmusbkHubdReply   rp;
    memset(&rq, 0, sizeof(rq));
    memset(&rp, 0, sizeof(rp));
    rq.magic = EMUSBK_HUBD_PIPE_MAGIC;
    rq.size  = sizeof(rq);
    rq.op    = op;
    rq.arg   = arg;
    if (path) wcsncpy_s(rq.path, _countof(rq.path), path, _TRUNCATE);
    if (!HubPipeTransact(&rq, &rp)) return EMUSBK_HUBD_RESULT_NO_SERVICE;
    // The page reads the result back from the status block, which the hub
    // publishes once per supervisor pass - up to half a second after the
    // command. Wake it, so a pressed button shows its new state at once.
    ClientNudge();
    return rp.result;
}

// =====================================================================
// The hub's entry points, as the service's client.
// =====================================================================

static void ClientNudge(void) {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, EMUSBK_HUBD_WAKE_NAME);
    if (!e) return;                               // no service: nothing to wake
    SetEvent(e);
    CloseHandle(e);
}

// 0 = *out holds the running service's status, as the in-process export
// answered; 1 = no running service.
static int ClientGetStatus(EmusbkHubStatus* out) {
    if (!out || out->struct_size < sizeof(unsigned int)) return 2;
    return HubServiceFresh(out, NULL, NULL) ? 0 : 1;
}

// Have the box say its name (EMUSBK_HUBD_OP_IDENTIFY): one of
// EMUSBK_IDENTIFY_*, or an EMUSBK_HUBD_RESULT_* when no service answered.
LONG HubClientIdentify(const wchar_t* instance_id) {
    if (!instance_id || !instance_id[0]) return EMUSBK_IDENTIFY_BAD;
    return HubCall(EMUSBK_HUBD_OP_IDENTIFY, 0, instance_id);
}

static void ClientSetLoadProf(int on) {
    (void)HubCall(EMUSBK_HUBD_OP_SET_LOAD_PROF, on ? 1 : 0, NULL);
}

static int ClientRecArm(const wchar_t* base_path, int fmt) {
    // Longer than the request can carry would arm a TRUNCATED name.
    if (!base_path || !base_path[0] || wcslen(base_path) >= MAX_PATH) return -1;
    return (int)HubCall(EMUSBK_HUBD_OP_REC_ARM, fmt, base_path);
}
static void ClientRecUnarm(void)       { (void)HubCall(EMUSBK_HUBD_OP_REC_UNARM, 0, NULL); }
static int  ClientRecStart(void)       { return (int)HubCall(EMUSBK_HUBD_OP_REC_START, 0, NULL); }
static void ClientRecPause(int paused) { (void)HubCall(EMUSBK_HUBD_OP_REC_PAUSE, paused ? 1 : 0, NULL); }
static void ClientRecStop(void)        { (void)HubCall(EMUSBK_HUBD_OP_REC_STOP, 0, NULL); }

// 0 = *out holds the service's recorder status; -1 = no running service.
static int ClientRecStatus(EmusbkHubRecStatus* out) {
    if (!out || out->struct_size < sizeof(unsigned int)) return -1;
    return HubServiceFresh(NULL, out, NULL) ? 0 : -1;
}

void HubClientBind(EmuHubApi* api) {
    if (!api) return;
    memset(api, 0, sizeof(*api));
    api->nudge         = ClientNudge;
    api->start         = NULL;        // the panel never hosts the hub
    api->stop          = NULL;
    api->get_status    = ClientGetStatus;
    api->set_load_prof = ClientSetLoadProf;
    api->rec_arm       = ClientRecArm;
    api->rec_unarm     = ClientRecUnarm;
    api->rec_start     = ClientRecStart;
    api->rec_pause     = ClientRecPause;
    api->rec_stop      = ClientRecStop;
    api->rec_status    = ClientRecStatus;
}

// =====================================================================
// The service's lifecycle.
// =====================================================================

typedef enum {
    HUBSVC_ACT_NONE = 0,
    HUBSVC_ACT_START,
    HUBSVC_ACT_STOP,
    HUBSVC_ACT_RESTART        // a STOP that becomes a START once it has gone
} HubSvcAction;

static HubSvcAction g_act;
static ULONGLONG    g_act_ms;         // when the current action (phase) began
static int          g_act_killed;     // the stop escalated to a kill
static ULONGLONG    g_present_since;  // first tick the instance was seen, 0 = absent
static int          g_start_failed;   // the last Start never produced a service: HUBSVC_FAIL_*

// The desktop shell runs `path` (with `args`, or none) as its own child -
// the way the Start menu or a logon Run entry would - so Windows does not
// attribute it to the panel's window, and it runs at the shell's level, not
// an elevated panel's (Raymond Chen, "How can I launch an unelevated process
// from my elevated process"). On a thread that is an STA: the UI thread, or
// wWinMain's start before the window exists (PanelRelaunchAtUserLevel).
HRESULT PanelShellLaunch(const wchar_t* path, const wchar_t* args, int show_cmd) {
    IShellWindows*        sw  = NULL;
    IDispatch*            dsp = NULL;
    IShellBrowser*        sb  = NULL;
    IShellView*           sv  = NULL;
    IDispatch*            bg  = NULL;
    IShellFolderViewDual* fvd = NULL;
    IDispatch*            app = NULL;
    IShellDispatch2*      sd  = NULL;
    VARIANT loc, empty;
    long hwnd = 0;
    VariantInit(&loc);
    VariantInit(&empty);

    HRESULT hr = CoCreateInstance(&CLSID_ShellWindows, NULL, CLSCTX_LOCAL_SERVER,
                                  &IID_IShellWindows, (void**)&sw);
    if (SUCCEEDED(hr)) {
        V_VT(&loc) = VT_I4;
        V_I4(&loc) = CSIDL_DESKTOP;
        hr = sw->lpVtbl->FindWindowSW(sw, &loc, &empty, SWC_DESKTOP, &hwnd,
                                      SWFO_NEEDDISPATCH, &dsp);
        if (hr == S_FALSE || (SUCCEEDED(hr) && !dsp)) hr = E_FAIL;   // no desktop
    }
    if (SUCCEEDED(hr)) hr = IUnknown_QueryService((IUnknown*)dsp, &SID_STopLevelBrowser,
                                                  &IID_IShellBrowser, (void**)&sb);
    if (SUCCEEDED(hr)) hr = sb->lpVtbl->QueryActiveShellView(sb, &sv);
    if (SUCCEEDED(hr)) hr = sv->lpVtbl->GetItemObject(sv, SVGIO_BACKGROUND,
                                                      &IID_IDispatch, (void**)&bg);
    if (SUCCEEDED(hr)) hr = bg->lpVtbl->QueryInterface(bg, &IID_IShellFolderViewDual,
                                                       (void**)&fvd);
    if (SUCCEEDED(hr)) hr = fvd->lpVtbl->get_Application(fvd, &app);
    if (SUCCEEDED(hr)) hr = app->lpVtbl->QueryInterface(app, &IID_IShellDispatch2,
                                                        (void**)&sd);
    if (SUCCEEDED(hr)) {
        BSTR file = SysAllocString(path);
        VARIANT vargs, dir, op, show;
        VariantInit(&vargs);
        VariantInit(&dir);
        VariantInit(&op);
        VariantInit(&show);
        if (args && args[0]) {
            V_VT(&vargs)   = VT_BSTR;
            V_BSTR(&vargs) = SysAllocString(args);
        }
        V_VT(&show) = VT_I4;
        V_I4(&show) = show_cmd;
        hr = (!file || (args && args[0] && !V_BSTR(&vargs)))
           ? E_OUTOFMEMORY
           : sd->lpVtbl->ShellExecute(sd, file, vargs, dir, op, show);
        VariantClear(&vargs);
        SysFreeString(file);
    }
    if (sd)  sd->lpVtbl->Release(sd);
    if (app) app->lpVtbl->Release(app);
    if (fvd) fvd->lpVtbl->Release(fvd);
    if (bg)  bg->lpVtbl->Release(bg);
    if (sv)  sv->lpVtbl->Release(sv);
    if (sb)  sb->lpVtbl->Release(sb);
    if (dsp) dsp->lpVtbl->Release(dsp);
    if (sw)  sw->lpVtbl->Release(sw);
    return hr;
}

// Start the service beside this exe. 1 = asked for (the tick reports
// whether it came up), 0 = not even that.
static int HubServiceLaunch(void) {
    wchar_t path[MAX_PATH];
    HubdPath(path, _countof(path));
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return 0;
    if (SUCCEEDED(PanelShellLaunch(path, NULL, SW_HIDE))) return 1;   // it has no window
    // No shell to ask (Explorer not running, or replaced): explorer.exe
    // itself, which measured the same - its launches were not attributed
    // to the window that asked either.
    wchar_t cmd[MAX_PATH + 32];
    swprintf(cmd, _countof(cmd), L"explorer.exe \"%s\"", path);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

static void HubServiceSignalStop(void) {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, EMUSBK_HUBD_STOP_NAME);
    if (!e) return;
    SetEvent(e);
    CloseHandle(e);
}

// The last resort, for a service that was asked to stop and did not: every
// emusbk_hubd.exe in THIS session (another user's is theirs).
static void HubServiceKill(void) {
    DWORD my_session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &my_session);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"emusbk_hubd.exe") != 0) continue;
        DWORD session = 0;
        if (!ProcessIdToSessionId(pe.th32ProcessID, &session) || session != my_session) continue;
        HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
        if (h) {
            TerminateProcess(h, 1);
            CloseHandle(h);
        }
    }
    CloseHandle(snap);
}

void HubServiceStart(void) {
    if (g_act != HUBSVC_ACT_NONE || HubServicePresent()) return;
    g_start_failed = 0;
    if (!HubServiceLaunch()) {
        g_start_failed = HUBSVC_FAIL_LAUNCH;
        return;
    }
    g_act    = HUBSVC_ACT_START;
    g_act_ms = GetTickCount64();
}

void HubServiceStop(void) {
    if (g_act == HUBSVC_ACT_STOP || !HubServicePresent()) return;
    HubServiceSignalStop();
    g_act        = HUBSVC_ACT_STOP;
    g_act_ms     = GetTickCount64();
    g_act_killed = 0;
}

void HubServiceRestart(void) {
    if (g_act != HUBSVC_ACT_NONE) return;
    g_start_failed = 0;
    if (!HubServicePresent()) {                   // nothing to stop: just start
        HubServiceStart();
        return;
    }
    HubServiceSignalStop();
    g_act        = HUBSVC_ACT_RESTART;
    g_act_ms     = GetTickCount64();
    g_act_killed = 0;
}

void HubServiceTick(HubServiceView* v, EmusbkHubStatus* status) {
    memset(v, 0, sizeof(*v));
    const ULONGLONG now = GetTickCount64();
    const int present = HubServicePresent();
    if (present) {
        if (!g_present_since) g_present_since = now;
    } else {
        g_present_since = 0;
    }

    EmusbkHubStatusBlockInfo info;
    memset(&info, 0, sizeof(info));
    const int fresh = present && HubServiceFresh(status, NULL, &info);

    // Carry the action along first: what the service is doing decides how
    // its state reads.
    if (g_act == HUBSVC_ACT_STOP || g_act == HUBSVC_ACT_RESTART) {
        if (!present) {
            if (g_act == HUBSVC_ACT_RESTART) {
                g_act = HUBSVC_ACT_NONE;
                HubServiceStart();                // STOPPED -> START, same tick
            } else {
                g_act = HUBSVC_ACT_NONE;
            }
        } else if (!g_act_killed && now - g_act_ms > HUBSVC_STOP_KILL_MS) {
            HubServiceKill();
            g_act_killed = 1;
        }
    } else if (g_act == HUBSVC_ACT_START) {
        if (fresh) {
            g_act = HUBSVC_ACT_NONE;
        } else if (now - g_act_ms > HUBSVC_START_TIMEOUT_MS) {
            g_act = HUBSVC_ACT_NONE;
            if (!present) g_start_failed = HUBSVC_FAIL_EXITED;
        }
    }

    if (g_act == HUBSVC_ACT_STOP || g_act == HUBSVC_ACT_RESTART) {
        v->state = present ? HUBSVC_STOPPING : HUBSVC_STOPPED;
    } else if (fresh) {
        v->state = HUBSVC_RUNNING;
    } else if (g_act == HUBSVC_ACT_START) {
        v->state = HUBSVC_STARTING;
    } else if (!present) {
        v->state = HUBSVC_STOPPED;
    } else if (now - g_present_since <= EMUSBK_HUB_STATUS_STALE_MS) {
        // Running, but nothing published yet: the first supervisor pass.
        v->state = HUBSVC_STARTING;
    } else {
        v->state = HUBSVC_NOT_RESPONDING;
    }

    v->restarting   = (g_act == HUBSVC_ACT_RESTART);
    v->start_failed = (v->state == HUBSVC_STOPPED) ? g_start_failed : 0;
    v->killed       = g_act_killed;
    if (fresh) {
        v->pid = info.publisher_pid;
    } else if (present) {
        // Not fresh: the block may still name the process, and age it.
        static EmusbkHubStatus scratch;
        EmusbkHubStatusBlockInfo stale;
        memset(&scratch, 0, sizeof(scratch));
        scratch.struct_size = sizeof(scratch);
        if (EmusbkHubStatusBlockRead(&scratch, NULL, &stale)) {
            v->pid    = stale.publisher_pid;
            v->age_ms = stale.age_ms;
        }
    }
}
