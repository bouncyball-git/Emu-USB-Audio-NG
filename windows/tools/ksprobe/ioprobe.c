// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// ioprobe.c - exercise the emusbk_bridge.sys control device end to end.
//
//   ioprobe enum
//       List bridge instances via IOCTL_EMUBRIDGE_ENUM.
//
//   ioprobe render [name-substring] [instance]
//       Play a 1 kHz tone INTO the bridge's render endpoint through
//       WASAPI (shared mode) while keeping READ_RENDER requests pended on
//       the control device. PASS when the IOCTL completions carry
//       non-zero int32 audio at the period cadence.
//
//   ioprobe capture [name-substring] [instance]
//       Open the bridge's capture endpoint through WASAPI and count
//       non-zero samples, while feeding a 1 kHz tone through pended
//       WRITE_CAPTURE requests. PASS when WASAPI delivers the tone.
//
//   render and capture share the bridge's one request queue with the
//   hub service: each period completes ONE pended request, whoever's.
//   With the hub running, render takes periods from it (gaps in what it
//   plays) and capture mixes a 1 kHz tone into what the endpoint
//   records. Stop the hub service first, or use play / ring, which leave
//   the requests to the hub.
//
// Exit 0 on PASS, 1 otherwise.

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../../kernel/bridge/emubridge_ioctl.h"
#include "../../../engine/emusbk_contract.h"   /* ring layout, names, hash */

#define PI 3.14159265358979323846
#define RAMP_PERIOD 48000       /* 1 s at 48k: jumps up to +-0.5 s are unambiguous */
static int g_ramp = 0;          /* set from IOPROBE_SIGNAL=ramp */
static double g_amp = 0.5;      /* IOPROBE_AMP, fraction of full scale */
#define PENDED 4
#define MAX_PERIOD_BYTES (192000 * EMUBRIDGE_FRAME_BYTES / 10)   /* 100 ms at 192k */

static const CLSID my_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, {0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E} };
static const IID   my_IID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, {0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6} };
static const IID   my_IID_IAudioClient         = { 0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2} };
static const IID   my_IID_IAudioRenderClient   = { 0xF294ACFC, 0x3146, 0x4483, {0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2} };
static const IID   my_IID_IAudioCaptureClient  = { 0xC8ADBD64, 0xE71E, 0x48A0, {0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17} };
static const GUID  my_KSDATAFORMAT_SUBTYPE_PCM = { 0x00000001, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };

static int fail(const char* what, DWORD code) { printf("FAIL %s (0x%08lx)\n", what, (unsigned long)code); return 1; }

static HANDLE open_control(void)
{
    HANDLE h = CreateFileW(EMUBRIDGE_CONTROL_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) { printf("FAIL CreateFile(\\\\.\\EmusbkBridge) err=%lu\n", GetLastError()); return NULL; }
    return h;
}

static int do_enum(HANDLE h)
{
    EmuBridgeEnum e; DWORD got = 0; OVERLAPPED ov = {0}; unsigned i;
    ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!DeviceIoControl(h, IOCTL_EMUBRIDGE_ENUM, NULL, 0, &e, sizeof e, &got, &ov)) {
        if (GetLastError() != ERROR_IO_PENDING) return fail("IOCTL_EMUBRIDGE_ENUM", GetLastError());
        if (!GetOverlappedResult(h, &ov, &got, TRUE)) return fail("ENUM result", GetLastError());
    }
    printf("instances present: %lu\n", e.count);
    for (i = 0; i < EMUBRIDGE_MAX_INSTANCES; ++i)
        if (e.inst[i].present) {
            unsigned k;
            printf("  [%u] %ls  name bytes:", i, (wchar_t*)e.inst[i].instance_id);
            for (k = 0; k < 12; ++k) printf(" %04x", e.inst[i].name[k]);
            printf("\n");
        }
    return e.count ? 0 : 1;
}

static int wait_state(HANDLE h, unsigned instance, unsigned seq_seen, EmuBridgeState* st, DWORD timeout_ms)
{
    EmuBridgeWait w = { sizeof w, instance, seq_seen }; DWORD got = 0; OVERLAPPED ov = {0}; int ok = 0;
    ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (DeviceIoControl(h, IOCTL_EMUBRIDGE_WAIT_STATE, &w, sizeof w, st, sizeof *st, &got, &ov)) ok = 1;
    else if (GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout_ms) == WAIT_OBJECT_0 && GetOverlappedResult(h, &ov, &got, FALSE)) ok = 1;
        else { CancelIoEx(h, &ov); GetOverlappedResult(h, &ov, &got, TRUE); }   /* ov and st are ours until it ends */
    }
    CloseHandle(ov.hEvent);
    return ok;
}

/* ---- WASAPI helpers ---- */

static IMMDevice* find_endpoint(EDataFlow flow, const char* want, char* name, size_t cch)
{
    IMMDeviceEnumerator* en = NULL; IMMDeviceCollection* col = NULL; IMMDevice* dev = NULL; UINT n = 0, i;
    if (FAILED(CoCreateInstance(&my_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &my_IID_IMMDeviceEnumerator, (void**)&en))) return NULL;
    if (FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &col))) return NULL;
    IMMDeviceCollection_GetCount(col, &n);
    for (i = 0; i < n && !dev; ++i) {
        IMMDevice* d = NULL; IPropertyStore* ps = NULL; PROPVARIANT pv; PropVariantInit(&pv);
        if (FAILED(IMMDeviceCollection_Item(col, i, &d))) continue;
        if (SUCCEEDED(IMMDevice_OpenPropertyStore(d, STGM_READ, &ps))) {
            if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                WideCharToMultiByte(CP_ACP, 0, pv.pwszVal, -1, name, (int)cch, NULL, NULL);
                if (strstr(name, want)) dev = d;
            }
            PropVariantClear(&pv); IPropertyStore_Release(ps);
        }
        if (!dev) IMMDevice_Release(d);
    }
    return dev;
}

/* ---------------------------------------------------------------------
   Audio session enumeration, to answer ONE question: does an
   EXCLUSIVE-mode stream produce a session?

   If it does not, then "audio flowing with no sessions" identifies
   exclusive mode, and "sessions present" identifies shared mode AND
   names every app feeding the endpoint. The Status pane would rest on
   that inference, so it is tested before anything is built on it - the
   driver-side attempt at the same question looked right and was wrong
   (the bridge driver's plan).
   --------------------------------------------------------------------- */
static const IID my_IID_IAudioSessionManager2 = { 0x77AA99A0, 0x1BD6, 0x484F, {0x8B,0xC7,0x2C,0x65,0x4C,0x9A,0x9B,0x6F} };
static const IID my_IID_IAudioSessionControl2 = { 0xBFB7FF88, 0x7239, 0x4FC9, {0x8F,0xA2,0x07,0xC9,0x50,0xBE,0x9C,0x6D} };

static const char* pid_name(unsigned long pid)
{
    static char buf[96];
    HANDLE ph; char path[MAX_PATH]; DWORD n = MAX_PATH;
    if (!pid) return "-";
    ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    /* snprintf: a program's file name can be longer than buf. */
    if (!ph) { snprintf(buf, sizeof buf, "pid %lu (gone)", pid); return buf; }
    if (QueryFullProcessImageNameA(ph, 0, path, &n)) {
        const char* base = strrchr(path, '\\');
        snprintf(buf, sizeof buf, "%s (%lu)", base ? base + 1 : path, pid);
    } else snprintf(buf, sizeof buf, "pid %lu", pid);
    CloseHandle(ph);
    return buf;
}

static const char* sess_state(int st)
{
    if (st == AudioSessionStateActive)   return "ACTIVE";
    if (st == AudioSessionStateInactive) return "inactive";
    if (st == AudioSessionStateExpired)  return "expired";
    return "?";
}

static int do_sessions(const char* want)
{
    char name[256] = "";
    IMMDevice* dev = find_endpoint(eRender, want, name, sizeof name);
    IAudioSessionManager2*   sm = NULL;
    IAudioSessionEnumerator* se = NULL;
    int count = 0, i;

    if (!dev) { printf("no render endpoint matching '%s'\n", want ? want : "(any)"); return 1; }
    printf("endpoint: %s\n", name);

    if (FAILED(IMMDevice_Activate(dev, &my_IID_IAudioSessionManager2,
                                  CLSCTX_ALL, NULL, (void**)&sm))) {
        printf("  IAudioSessionManager2 not available\n");
        return 1;
    }
    if (FAILED(IAudioSessionManager2_GetSessionEnumerator(sm, &se))) {
        printf("  GetSessionEnumerator failed\n");
        return 1;
    }
    IAudioSessionEnumerator_GetCount(se, &count);
    printf("  sessions: %d\n", count);

    for (i = 0; i < count; i++) {
        IAudioSessionControl*  sc  = NULL;
        IAudioSessionControl2* sc2 = NULL;
        DWORD pid = 0;
        AudioSessionState st = AudioSessionStateInactive;

        if (FAILED(IAudioSessionEnumerator_GetSession(se, i, &sc))) continue;
        IAudioSessionControl_GetState(sc, &st);
        if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &my_IID_IAudioSessionControl2, (void**)&sc2))) {
            IAudioSessionControl2_GetProcessId(sc2, &pid);
            IAudioSessionControl2_Release(sc2);
        }
        printf("    [%d] %-8s %s\n", i, sess_state((int)st), pid_name(pid));
        IAudioSessionControl_Release(sc);
    }
    return 0;
}

/* Is this endpoint held in EXCLUSIVE mode, and by whom?

   The session list alone cannot answer the first half: an exclusive
   client DOES appear as a session (measured), so "one active session"
   looks identical whether it is one app sharing or one app holding
   exclusively.

   What does answer it is asking the engine for a SHARED-mode client.
   While an exclusive client holds the endpoint, that is refused with
   AUDCLNT_E_DEVICE_IN_USE. The probe never calls Start() and releases
   immediately, so it takes nothing and makes no sound - and in the
   exclusive case it never gets as far as owning anything at all. */
static int endpoint_is_exclusive(IMMDevice* dev, int* known)
{
    IAudioClient* ac = NULL;
    WAVEFORMATEX* mix = NULL;
    HRESULT hr;
    int exclusive = 0;

    *known = 0;
    if (!dev) return 0;
    if (FAILED(IMMDevice_Activate(dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac)))
        return 0;
    if (FAILED(IAudioClient_GetMixFormat(ac, &mix))) { IAudioClient_Release(ac); return 0; }

    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0, mix, NULL);
    if (hr == AUDCLNT_E_DEVICE_IN_USE) { exclusive = 1; *known = 1; }
    else if (SUCCEEDED(hr))            { exclusive = 0; *known = 1; }
    /* any other failure: cannot tell, leave known = 0 */

    CoTaskMemFree(mix);
    IAudioClient_Release(ac);
    return exclusive;
}

static int do_mode(const char* want)
{
    char name[256] = "";
    IMMDevice* dev = find_endpoint(eRender, want, name, sizeof name);
    IAudioSessionManager2*   sm = NULL;
    IAudioSessionEnumerator* se = NULL;
    int count = 0, i, known = 0, excl, n_active = 0;
    DWORD active_pid = 0;

    if (!dev) { printf("no render endpoint matching '%s'\n", want ? want : "(any)"); return 1; }
    printf("endpoint: %s\n", name);

    excl = endpoint_is_exclusive(dev, &known);
    printf("  mode   : %s\n", !known ? "unknown" : (excl ? "EXCLUSIVE" : "shared"));

    if (SUCCEEDED(IMMDevice_Activate(dev, &my_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void**)&sm)) &&
        SUCCEEDED(IAudioSessionManager2_GetSessionEnumerator(sm, &se))) {
        IAudioSessionEnumerator_GetCount(se, &count);
        for (i = 0; i < count; i++) {
            IAudioSessionControl*  sc  = NULL;
            IAudioSessionControl2* sc2 = NULL;
            DWORD pid = 0;
            AudioSessionState st = AudioSessionStateInactive;
            if (FAILED(IAudioSessionEnumerator_GetSession(se, i, &sc))) continue;
            IAudioSessionControl_GetState(sc, &st);
            if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &my_IID_IAudioSessionControl2, (void**)&sc2))) {
                IAudioSessionControl2_GetProcessId(sc2, &pid);
                IAudioSessionControl2_Release(sc2);
            }
            if (st == AudioSessionStateActive && pid) { n_active++; active_pid = pid; }
            IAudioSessionControl_Release(sc);
        }
    }
    printf("  active : %d\n", n_active);
    if (n_active == 1) printf("  owner  : %s\n", pid_name(active_pid));
    return 0;
}

/* Dump EVERYTHING IAudioSessionControl2 exposes, so shared and exclusive
   can be diffed rather than guessed at. If any field differs between the
   two modes, the session list can answer the question on its own and no
   client-creating probe is needed. */
static int do_sessdump(const char* want)
{
    char name[256] = "";
    IMMDevice* dev = find_endpoint(eRender, want, name, sizeof name);
    IAudioSessionManager2*   sm = NULL;
    IAudioSessionEnumerator* se = NULL;
    int count = 0, i, known = 0, excl;

    if (!dev) { printf("no render endpoint matching '%s'\n", want ? want : "(any)"); return 1; }
    printf("endpoint: %s\n", name);
    excl = endpoint_is_exclusive(dev, &known);
    printf("probe says: %s\n\n", !known ? "unknown" : (excl ? "EXCLUSIVE" : "shared"));

    if (FAILED(IMMDevice_Activate(dev, &my_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void**)&sm)) ||
        FAILED(IAudioSessionManager2_GetSessionEnumerator(sm, &se))) {
        printf("  no session enumerator\n");
        return 1;
    }
    IAudioSessionEnumerator_GetCount(se, &count);

    for (i = 0; i < count; i++) {
        IAudioSessionControl*  sc  = NULL;
        IAudioSessionControl2* sc2 = NULL;
        AudioSessionState st = AudioSessionStateInactive;
        DWORD pid = 0;
        LPWSTR sid = NULL, iid = NULL, disp = NULL, icon = NULL;
        GUID grp; int issys = 0;

        if (FAILED(IAudioSessionEnumerator_GetSession(se, i, &sc))) continue;
        IAudioSessionControl_GetState(sc, &st);
        IAudioSessionControl_GetDisplayName(sc, &disp);
        IAudioSessionControl_GetIconPath(sc, &icon);
        memset(&grp, 0, sizeof grp);
        IAudioSessionControl_GetGroupingParam(sc, &grp);

        if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &my_IID_IAudioSessionControl2, (void**)&sc2))) {
            IAudioSessionControl2_GetProcessId(sc2, &pid);
            issys = (IAudioSessionControl2_IsSystemSoundsSession(sc2) == S_OK);
            IAudioSessionControl2_GetSessionIdentifier(sc2, &sid);
            IAudioSessionControl2_GetSessionInstanceIdentifier(sc2, &iid);
        }

        printf("  [%d] state=%-8s pid=%-6lu sys=%d\n", i,
               sess_state((int)st), (unsigned long)pid, issys);
        printf("      name=%s\n", pid_name(pid));
        printf("      display=%ls  icon=%ls\n",
               disp ? disp : L"(none)", icon ? icon : L"(none)");
        printf("      group={%08lX-%04X-%04X}\n",
               (unsigned long)grp.Data1, grp.Data2, grp.Data3);
        if (sid) printf("      sid =%ls\n", sid);
        if (iid) printf("      iid =%ls\n", iid);

        if (disp) CoTaskMemFree(disp);
        if (icon) CoTaskMemFree(icon);
        if (sid)  CoTaskMemFree(sid);
        if (iid)  CoTaskMemFree(iid);
        if (sc2)  IAudioSessionControl2_Release(sc2);
        IAudioSessionControl_Release(sc);
    }
    return 0;
}

/* The FREE exclusive test, under examination.

   Windows keeps the endpoint's shared-mode format in the property store
   (PKEY_AudioEngine_DeviceFormat). Reading it costs a property read - no
   client, no session, none of the churn the working probe causes.

   The premise: in SHARED mode audiodg opens the pin at that configured
   format, always. In EXCLUSIVE mode it opens at whatever the application
   asked for. So a mismatch against the rate the DRIVER reports would
   prove exclusive.

   One-way by construction: a mismatch proves exclusive, a match proves
   nothing, because an exclusive client may happen to want the configured
   rate. Worth having anyway if it holds - bit-perfect playback at the
   source rate is usually WHY exclusive is turned on, so the mismatch is
   the common case. */
static const PROPERTYKEY my_PKEY_AudioEngine_DeviceFormat = {
    { 0xF19F064D, 0x82C, 0x4E27, {0xBC,0x73,0x68,0x82,0xA1,0xBB,0x8E,0x4C} }, 0
};

static int do_fmt(const char* want)
{
    char name[256] = "";
    IMMDevice*      dev = find_endpoint(eRender, want, name, sizeof name);
    IPropertyStore* ps  = NULL;
    PROPVARIANT     pv;
    IAudioClient*   ac  = NULL;
    WAVEFORMATEX*   mix = NULL;
    unsigned long   cfg_hz = 0, mix_hz = 0;
    int             known = 0, excl;

    if (!dev) { printf("no render endpoint matching '%s'\n", want ? want : "(any)"); return 1; }
    printf("endpoint: %s\n", name);

    /* The configured shared-mode format - the free read. */
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps))) {
        PropVariantInit(&pv);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &my_PKEY_AudioEngine_DeviceFormat, &pv))
            && pv.vt == VT_BLOB && pv.blob.pBlobData) {
            const WAVEFORMATEX* w = (const WAVEFORMATEX*)pv.blob.pBlobData;
            cfg_hz = w->nSamplesPerSec;
        }
        PropVariantClear(&pv);
        IPropertyStore_Release(ps);
    }

    /* GetMixFormat for comparison - also free, no Initialize. */
    if (SUCCEEDED(IMMDevice_Activate(dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac))) {
        if (SUCCEEDED(IAudioClient_GetMixFormat(ac, &mix)) && mix) {
            mix_hz = mix->nSamplesPerSec;
            CoTaskMemFree(mix);
        }
        IAudioClient_Release(ac);
    }

    excl = endpoint_is_exclusive(dev, &known);

    printf("  PKEY DeviceFormat : %lu Hz\n", cfg_hz);
    printf("  GetMixFormat      : %lu Hz\n", mix_hz);
    printf("  probe says        : %s\n",
           !known ? "unknown" : (excl ? "EXCLUSIVE" : "shared"));
    return 0;
}





typedef struct { IMMDevice* dev; volatile LONG stop; volatile LONG ok; unsigned long long nonzero; unsigned long long frames; } wasapi_ctx;

/* Render thread: shared-mode float tone into the endpoint for the duration. */
static DWORD WINAPI render_thread(LPVOID p)
{
    wasapi_ctx* c = (wasapi_ctx*)p; IAudioClient* ac = NULL; IAudioRenderClient* rc = NULL; WAVEFORMATEX* wf = NULL;
    UINT32 bufFrames = 0; double phase = 0; HRESULT hr;
    unsigned long long ramp_i = 0;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    hr = IMMDevice_Activate(c->dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac); if (FAILED(hr)) return 1;
    hr = IAudioClient_GetMixFormat(ac, &wf); if (FAILED(hr)) return 1;
    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, wf, NULL); if (FAILED(hr)) return 1;
    hr = IAudioClient_GetBufferSize(ac, &bufFrames); if (FAILED(hr)) return 1;
    hr = IAudioClient_GetService(ac, &my_IID_IAudioRenderClient, (void**)&rc); if (FAILED(hr)) return 1;
    IAudioClient_Start(ac); InterlockedExchange(&c->ok, 1);
    while (!c->stop) {
        UINT32 pad = 0, avail; BYTE* data; UINT32 k;
        IAudioClient_GetCurrentPadding(ac, &pad); avail = bufFrames - pad;
        if (avail == 0) { Sleep(2); continue; }
        if (FAILED(IAudioRenderClient_GetBuffer(rc, avail, &data))) break;
        for (k = 0; k < avail; ++k) {
            /* IOPROBE_SIGNAL=ramp -> sawtooth, period RAMP_PERIOD frames.
               Every frame carries its own position, so a dropped or
               duplicated run is unambiguous in BOTH direction and size.
               A sine cannot do that: it repeats every 48 frames at 48k, so
               "+11 dropped" and "-37 repeated" are the same measurement. */
            float v; unsigned ch;
            if (g_ramp) {
                v = (float)(g_amp * (-1.0 + 2.0 * (double)(ramp_i % RAMP_PERIOD) / (double)RAMP_PERIOD));
                ramp_i++;
            } else {
                v = (float)(g_amp * sin(phase));
                phase += 2 * PI * 1000.0 / wf->nSamplesPerSec; if (phase > 2 * PI) phase -= 2 * PI;
            }
            for (ch = 0; ch < wf->nChannels; ++ch) ((float*)data)[k * wf->nChannels + ch] = v;
        }
        IAudioRenderClient_ReleaseBuffer(rc, avail, 0);
        Sleep(3);
    }
    IAudioClient_Stop(ac);
    return 0;
}

/* Capture thread: shared-mode reader counting non-zero samples. */
static DWORD WINAPI capture_thread(LPVOID p)
{
    wasapi_ctx* c = (wasapi_ctx*)p; IAudioClient* ac = NULL; IAudioCaptureClient* cc = NULL; WAVEFORMATEX* wf = NULL; HRESULT hr;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    hr = IMMDevice_Activate(c->dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac); if (FAILED(hr)) return 1;
    hr = IAudioClient_GetMixFormat(ac, &wf); if (FAILED(hr)) return 1;
    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, wf, NULL); if (FAILED(hr)) return 1;
    hr = IAudioClient_GetService(ac, &my_IID_IAudioCaptureClient, (void**)&cc); if (FAILED(hr)) return 1;
    IAudioClient_Start(ac); InterlockedExchange(&c->ok, 1);
    while (!c->stop) {
        UINT32 avail = 0; BYTE* data; UINT32 cnt; DWORD flags;
        if (FAILED(IAudioCaptureClient_GetNextPacketSize(cc, &avail))) break;
        if (!avail) { Sleep(3); continue; }
        if (FAILED(IAudioCaptureClient_GetBuffer(cc, &data, &cnt, &flags, NULL, NULL))) break;
        if (data && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
            UINT32 k; for (k = 0; k < cnt * wf->nChannels; ++k) if (((float*)data)[k] != 0.0f) c->nonzero++;
        }
        c->frames += cnt;
        IAudioCaptureClient_ReleaseBuffer(cc, cnt);
    }
    IAudioClient_Stop(ac);
    return 0;
}

/* ---- modes ---- */

static int do_render(HANDLE h, const char* want, unsigned instance)
{
    /* static: the WASAPI thread holds &c, and a failure below returns
       while it runs (or it outlives the 3 s stop) - never a dead frame. */
    char name[256]; static wasapi_ctx c; HANDLE th; EmuBridgeState st = {0};
    EmuBridgeSelect sel = { sizeof sel, instance };
    static OVERLAPPED ov[PENDED];   /* static: the kernel completes into it after a failure returns */
    BYTE* buf[PENDED]; HANDLE ev[PENDED]; int i;
    unsigned long long packets = 0, bytes = 0, nonzero = 0; long maxabs = 0; DWORD t0;

    c.dev = find_endpoint(eRender, want, name, sizeof name);
    if (!c.dev) { printf("FAIL no render endpoint matching \"%s\"\n", want); return 1; }
    printf("endpoint: %s\n", name);

    for (i = 0; i < PENDED; ++i) {
        ev[i] = CreateEvent(NULL, TRUE, FALSE, NULL); ov[i].hEvent = ev[i]; buf[i] = (BYTE*)malloc(MAX_PERIOD_BYTES);
        if (!ev[i] || !buf[i]) return fail("out of memory", GetLastError());
    }

    th = CreateThread(NULL, 0, render_thread, &c, 0, NULL);
    while (!c.ok && WaitForSingleObject(th, 0) != WAIT_OBJECT_0) Sleep(10);
    if (!c.ok) { printf("FAIL WASAPI render thread did not start\n"); return 1; }

    if (!wait_state(h, instance, 0, &st, 3000)) return fail("WAIT_STATE", GetLastError());
    printf("state: seq=%lu render_running=%lu rate=%lu period_bytes=%lu\n", st.seq, st.render_running, st.render_rate, st.render_period_bytes);
    if (!st.render_running) { printf("FAIL render stream not running after WASAPI start\n"); return 1; }

    for (i = 0; i < PENDED; ++i) {
        DWORD got;
        if (!DeviceIoControl(h, IOCTL_EMUBRIDGE_READ_RENDER, &sel, sizeof sel, buf[i], MAX_PERIOD_BYTES, &got, &ov[i]) && GetLastError() != ERROR_IO_PENDING)
            return fail("READ_RENDER pend", GetLastError());
    }
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 3000) {
        DWORD w = WaitForMultipleObjects(PENDED, ev, FALSE, 500);
        if (w >= WAIT_OBJECT_0 && w < WAIT_OBJECT_0 + PENDED) {
            DWORD got = 0; unsigned k; const LONG* s;
            i = (int)(w - WAIT_OBJECT_0);
            if (!GetOverlappedResult(h, &ov[i], &got, FALSE)) return fail("READ_RENDER result", GetLastError());
            packets++; bytes += got; s = (const LONG*)buf[i];
            for (k = 0; k < got / 4; ++k) { long a = s[k] < 0 ? -s[k] : s[k]; if (s[k]) nonzero++; if (a > maxabs) maxabs = a; }
            ResetEvent(ev[i]);
            if (!DeviceIoControl(h, IOCTL_EMUBRIDGE_READ_RENDER, &sel, sizeof sel, buf[i], MAX_PERIOD_BYTES, &got, &ov[i]) && GetLastError() != ERROR_IO_PENDING)
                return fail("READ_RENDER re-pend", GetLastError());
        }
    }
    InterlockedExchange(&c.stop, 1); WaitForSingleObject(th, 3000);
    for (i = 0; i < PENDED; ++i) { DWORD g; CancelIoEx(h, &ov[i]); GetOverlappedResult(h, &ov[i], &g, TRUE); }

    printf("packets=%llu bytes=%llu (%.1f ms of audio) nonzero-samples=%llu max|s|=%ld (%.1f dBFS)\n",
           packets, bytes, st.render_rate ? bytes * 1000.0 / (st.render_rate * EMUBRIDGE_FRAME_BYTES) : 0.0,
           nonzero, maxabs, maxabs ? 20 * log10((double)maxabs / 2147483647.0) : -999.0);
    if (packets == 0)      { printf("FAIL: no READ_RENDER completed\n"); return 1; }
    if (nonzero == 0)      { printf("FAIL: audio reached the driver but every sample was zero\n"); return 1; }
    printf("PASS: tone crossed WASAPI -> driver -> IOCTL\n");
    return 0;
}

static int do_capture(HANDLE h, const char* want, unsigned instance)
{
    /* static: the WASAPI thread holds &c, and a failure below returns
       while it runs (or it outlives the 3 s stop) - never a dead frame. */
    char name[256]; static wasapi_ctx c; HANDLE th; EmuBridgeState st = {0};
    EmuBridgeSelect sel = { sizeof sel, instance };
    static OVERLAPPED ov[PENDED];   /* static: the kernel completes into it after a failure returns */
    BYTE* buf[PENDED]; HANDLE ev[PENDED]; int i;
    unsigned long long writes = 0; double phase = 0; DWORD t0, period;

    c.dev = find_endpoint(eCapture, want, name, sizeof name);
    if (!c.dev) { printf("FAIL no capture endpoint matching \"%s\"\n", want); return 1; }
    printf("endpoint: %s\n", name);

    th = CreateThread(NULL, 0, capture_thread, &c, 0, NULL);
    while (!c.ok && WaitForSingleObject(th, 0) != WAIT_OBJECT_0) Sleep(10);
    if (!c.ok) { printf("FAIL WASAPI capture thread did not start\n"); return 1; }

    if (!wait_state(h, instance, 0, &st, 3000)) return fail("WAIT_STATE", GetLastError());
    printf("state: seq=%lu capture_running=%lu rate=%lu period_bytes=%lu\n", st.seq, st.capture_running, st.capture_rate, st.capture_period_bytes);
    if (!st.capture_running || !st.capture_period_bytes) { printf("FAIL capture stream not running\n"); return 1; }
    period = st.capture_period_bytes;

    for (i = 0; i < PENDED; ++i) {
        ev[i] = CreateEvent(NULL, TRUE, FALSE, NULL); ov[i].hEvent = ev[i]; buf[i] = (BYTE*)malloc(period);
        if (!ev[i] || !buf[i]) return fail("out of memory", GetLastError());
    }

    /* fill + pend */
    #define FILL(b) do { unsigned k; LONG* s = (LONG*)(b); for (k = 0; k < period / EMUBRIDGE_FRAME_BYTES; ++k) { \
        LONG v = (LONG)(0.5 * 2147483647.0 * sin(phase)); phase += 2 * PI * 1000.0 / st.capture_rate; if (phase > 2 * PI) phase -= 2 * PI; \
        s[k * 2] = v; s[k * 2 + 1] = v; } } while (0)
    for (i = 0; i < PENDED; ++i) {
        DWORD got; FILL(buf[i]);
        if (!DeviceIoControl(h, IOCTL_EMUBRIDGE_WRITE_CAPTURE, &sel, sizeof sel, buf[i], period, &got, &ov[i]) && GetLastError() != ERROR_IO_PENDING)
            return fail("WRITE_CAPTURE pend", GetLastError());
    }
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 3000) {
        DWORD w = WaitForMultipleObjects(PENDED, ev, FALSE, 500);
        if (w >= WAIT_OBJECT_0 && w < WAIT_OBJECT_0 + PENDED) {
            DWORD got = 0;
            i = (int)(w - WAIT_OBJECT_0);
            if (!GetOverlappedResult(h, &ov[i], &got, FALSE)) return fail("WRITE_CAPTURE result", GetLastError());
            writes++; ResetEvent(ev[i]); FILL(buf[i]);
            if (!DeviceIoControl(h, IOCTL_EMUBRIDGE_WRITE_CAPTURE, &sel, sizeof sel, buf[i], period, &got, &ov[i]) && GetLastError() != ERROR_IO_PENDING)
                return fail("WRITE_CAPTURE re-pend", GetLastError());
        }
    }
    InterlockedExchange(&c.stop, 1); WaitForSingleObject(th, 3000);
    for (i = 0; i < PENDED; ++i) { DWORD g; CancelIoEx(h, &ov[i]); GetOverlappedResult(h, &ov[i], &g, TRUE); }

    printf("writes consumed=%llu  WASAPI frames=%llu nonzero-samples=%llu\n", writes, c.frames, c.nonzero);
    if (writes == 0)     { printf("FAIL: no WRITE_CAPTURE was consumed\n"); return 1; }
    if (c.nonzero == 0)  { printf("FAIL: WASAPI captured only silence\n"); return 1; }
    printf("PASS: tone crossed IOCTL -> driver -> WASAPI\n");
    return 0;
}

/* ---- agent-side checks: no IOCTLs, so the panel's agent gets the packets ---- */

/* play: WASAPI tone into the render endpoint for N seconds. */
static int do_play(const char* want, int seconds)
{
    char name[256]; static wasapi_ctx c; HANDLE th;   /* static: see do_render */
    c.dev = find_endpoint(eRender, want, name, sizeof name);
    if (!c.dev) { printf("FAIL no render endpoint matching \"%s\"\n", want); return 1; }
    printf("playing 1 kHz -6 dBFS into %s for %d s\n", name, seconds);
    th = CreateThread(NULL, 0, render_thread, &c, 0, NULL);
    while (!c.ok && WaitForSingleObject(th, 0) != WAIT_OBJECT_0) Sleep(10);
    if (!c.ok) { printf("FAIL WASAPI render did not start\n"); return 1; }
    Sleep(seconds * 1000);
    InterlockedExchange(&c.stop, 1); WaitForSingleObject(th, 3000);
    printf("done\n");
    return 0;
}

/* The ring layout and the hash are the contract's (engine/emusbk_contract.h). */
#define VRING_FRAMES EMU_VRING_FRAMES
typedef EmuVirtualSharedState VRing;
#define fnv1a_w EmuFnv1aHashW

/* ring: watch a bridge's ring for N seconds; PASS when the cursor moves and audio is non-zero. */
static int do_ring(const char* bridge_name, int seconds)
{
    wchar_t wname[80]; char map[80]; HANDLE m; VRing* v; LONG w0, w1; int t; unsigned long long nonzero = 0; long maxabs = 0;
    if (!MultiByteToWideChar(CP_ACP, 0, bridge_name, -1, wname, 80)) { printf("FAIL bridge name too long\n"); return 1; }
    sprintf(map, EMUSBK_VIRTUAL_STATE_MAP_FMT_A, fnv1a_w(wname));
    m = OpenFileMappingA(FILE_MAP_READ, FALSE, map);
    if (!m) { printf("FAIL ring %s not found (is the panel running with a '%s' slot?)\n", map, bridge_name); return 1; }
    v = (VRing*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(VRing));
    if (!v) { printf("FAIL MapViewOfFile\n"); return 1; }
    printf("ring %s: rate=%ld streaming=%ld owner_pid=%ld open_pid=%ld buffer_frames=%ld\n", map, v->sample_rate, v->streaming, v->owner_pid, v->open_pid, v->buffer_frames);
    w0 = v->ring_wpos;
    for (t = 0; t < seconds * 10; ++t) {
        LONG w = v->ring_wpos; LONG k;
        /* scan the last 480 frames behind the cursor */
        for (k = 1; k <= 480; ++k) { unsigned idx = ((unsigned)(w - k) & (VRING_FRAMES - 1)) * 2; LONG a = v->ring[idx]; long aa = a < 0 ? -a : a; if (a) nonzero++; if (aa > maxabs) maxabs = aa; }
        Sleep(100);
    }
    w1 = v->ring_wpos;
    printf("cursor advanced %ld frames in %d s (%.1f%% of nominal at %ld Hz); nonzero samples seen=%llu max|s|=%ld\n",
           (long)(w1 - w0), seconds, v->sample_rate ? 100.0 * (w1 - w0) / ((double)v->sample_rate * seconds) : 0.0, v->sample_rate, nonzero, maxabs);
    if (w1 == w0) { printf("FAIL: ring cursor did not move - agent is not publishing\n"); return 1; }
    if (!nonzero) { printf("FAIL: ring carries only silence\n"); return 1; }
    printf("PASS: driver -> agent -> ring carries audio\n");
    return 0;
}

/* ringrec: dump everything the agent publishes into a raw int32 stereo file.
   This is the PRODUCER side of the bridge sampled with no audio engine in
   the path: driver -> agent -> ring. Compared against the ramp the endpoint
   was fed, it says exactly which frames the ring gained or lost. */
static int do_ringrec(const char* bridge_name, int seconds, const char* path)
{
    wchar_t wname[80]; char map[80]; HANDLE m; VRing* v; FILE* f;
    LONG rd; DWORD t0; unsigned long long total = 0; unsigned lapped = 0;
    if (!MultiByteToWideChar(CP_ACP, 0, bridge_name, -1, wname, 80)) { printf("FAIL bridge name too long\n"); return 1; }
    sprintf(map, EMUSBK_VIRTUAL_STATE_MAP_FMT_A, fnv1a_w(wname));
    m = OpenFileMappingA(FILE_MAP_READ, FALSE, map);
    if (!m) { printf("FAIL ring %s not found\n", map); return 1; }
    v = (VRing*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(VRing));
    if (!v) { printf("FAIL MapViewOfFile\n"); return 1; }
    f = fopen(path, "wb");
    if (!f) { printf("FAIL fopen %s\n", path); return 1; }
    printf("ring %s: rate=%ld streaming=%ld -> %s\n", map, v->sample_rate, v->streaming, path);
    rd = v->ring_wpos;
    t0 = GetTickCount();
    while (GetTickCount() - t0 < (DWORD)seconds * 1000) {
        LONG w = v->ring_wpos;
        LONG n = w - rd;
        if (n <= 0) { Sleep(1); continue; }
        /* Lapped: the producer wrapped past our cursor while we slept. That
           is a READER failure, not a producer glitch, so it is counted
           separately and can never be mistaken for a tear in the audio. */
        if (n > VRING_FRAMES) { lapped++; rd = w - VRING_FRAMES; n = VRING_FRAMES; }
        while (n > 0) {
            unsigned idx = (unsigned)rd & (VRING_FRAMES - 1);
            LONG chunk = (LONG)(VRING_FRAMES - idx);
            if (chunk > n) chunk = n;
            fwrite((const void*)&v->ring[idx * 2], 8, (size_t)chunk, f);
            total += (unsigned long long)chunk;
            rd += chunk; n -= chunk;
        }
        Sleep(1);
    }
    fclose(f);
    printf("recorded %llu frames in %d s (%.1f fps, nominal %ld); reader-lapped=%u\n",
           total, seconds, (double)total / seconds, v->sample_rate, lapped);
    return (total && !lapped) ? 0 : 1;
}

/* watch: sample a bridge ring, its consumer stats block and (optionally) a
   hardware device block, logging every change with a millisecond stamp.
   This is for events that happen ONCE - a dropout seconds into playback -
   where end-state inspection tells you nothing about when or why. */
static int do_watch(const char* bridge_name, int seconds, const char* hwhash)
{
    wchar_t wname[80]; char map[80]; HANDLE m, ms = NULL, md = NULL;
    VRing* v; volatile LONG* stats = NULL; volatile LONG* dev = NULL;
    DWORD t0; LONG last_starve = -999, last_stream = -999, last_bf = -999;
    LONG last_drop = -999, last_owner = -999;
    LONG last_devstream = -999, last_devrate = -999;
    DWORD down_at = 0;
    LONG w_prev; DWORD t_prev; int ticks = 0;
    LONG gap_max = 0; DWORD gap_at = 0;

    if (!MultiByteToWideChar(CP_ACP, 0, bridge_name, -1, wname, 80)) { printf("FAIL bridge name too long\n"); return 1; }
    sprintf(map, EMUSBK_VIRTUAL_STATE_MAP_FMT_A, fnv1a_w(wname));
    m = OpenFileMappingA(FILE_MAP_READ, FALSE, map);
    if (!m) { printf("FAIL ring %s not found\n", map); return 1; }
    v = (VRing*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(VRing));
    if (!v) { printf("FAIL MapViewOfFile\n"); return 1; }

    sprintf(map, "Local\\emusbk_virtual_stats_%08x", fnv1a_w(wname));
    ms = OpenFileMappingA(FILE_MAP_READ, FALSE, map);
    if (ms) stats = (volatile LONG*)MapViewOfFile(ms, FILE_MAP_READ, 0, 0, 8);
    printf("stats block %s: %s\n", map, stats ? "present" : "ABSENT (no consumer instance)");

    if (hwhash) {
        snprintf(map, sizeof map, "Local\\emusbk_asio_state_v2_%s", hwhash);   /* hwhash is argv */
        md = OpenFileMappingA(FILE_MAP_READ, FALSE, map);
        if (md) dev = (volatile LONG*)MapViewOfFile(md, FILE_MAP_READ, 0, 0, 0);
        printf("device block %s: %s\n", map, dev ? "present" : "ABSENT (nobody holds it)");
    }

    t0 = GetTickCount(); t_prev = t0; w_prev = v->ring_wpos;
    while (GetTickCount() - t0 < (DWORD)seconds * 1000) {
        DWORD now = GetTickCount();
        /* The device block is CREATED when someone claims the device and
           destroyed when the last holder lets go, so opening it once at
           start would miss exactly the event we are here to see. Retry
           while it is absent. */
        if (hwhash && !dev) {
            char dm[80];
            snprintf(dm, sizeof dm, "Local%c%cemusbk_asio_state_v2_%s", 92, 92, hwhash);
            md = OpenFileMappingA(FILE_MAP_READ, FALSE, dm);
            if (md) {
                dev = (volatile LONG*)MapViewOfFile(md, FILE_MAP_READ, 0, 0, 0);
                if (dev) printf("%7.3f s  device block appeared\n", (now - t0) / 1000.0);
                else { CloseHandle(md); md = NULL; }   /* retried next tick */
            }
        }
        LONG w = v->ring_wpos;
        LONG st = v->streaming, bf = v->buffer_frames, ow = v->owner_pid;
        LONG sv = stats ? stats[1] : -1;
        LONG dr = dev ? dev[5] : -1;
        /* dev[0] = streaming, dev[3] = sample_rate: a device engine
           being torn down and re-opened shows up here as 1 -> 0 -> 1,
           which is what distinguishes a deliberate re-open from a
           starved consumer. */
        LONG ds = dev ? dev[0] : -1;
        LONG dh = dev ? dev[3] : -1;

        /* Producer stall: how long since the write cursor last moved. */
        if (w != w_prev) {
            LONG gap = (LONG)(now - t_prev);
            if (gap > gap_max) { gap_max = gap; gap_at = now - t0; }
            w_prev = w; t_prev = now;
        }
        if (sv != last_starve || st != last_stream || bf != last_bf ||
            dr != last_drop || ow != last_owner || ds != last_devstream ||
            dh != last_devrate) {
            printf("%7.3f s  ring: streaming=%ld burst=%ld owner=%ld starves=%ld"
                   "   device: streaming=%ld rate=%ld dropouts=%ld\n",
                   (now - t0) / 1000.0, st, bf, ow, sv, ds, dh, dr);
            last_starve = sv; last_stream = st; last_bf = bf;
            last_drop = dr; last_owner = ow;
            last_devstream = ds; last_devrate = dh;
        }
        /* Time the device engine being down: streaming 1 -> 0 -> 1. */
        if (dev) {
            if (ds == 0 && last_devstream == 1) down_at = now;
            if (ds == 1 && last_devstream == 0 && down_at)
                printf("%7.3f s  device engine was DOWN for %lu ms\n",
                       (now - t0) / 1000.0, (unsigned long)(now - down_at));
        }
        ticks++;
        Sleep(1);
    }
    printf("watched %d s, %d samples. Longest producer stall: %ld ms at t=%.3f s\n",
           seconds, ticks, gap_max, gap_at / 1000.0);
    return 0;
}

/* playx: play into the endpoint in EXCLUSIVE mode at a CHOSEN rate.
   Shared mode follows whatever mix format Windows has configured, so a
   rate sweep would otherwise mean changing the Sound Settings default
   six times by hand. Exclusive mode asks the driver directly, and the
   bridge advertises all six rates. */
static int do_playx(const char* want, int seconds, int rate)
{
    char name[256];
    IMMDevice* dev = NULL;
    IAudioClient* ac = NULL;
    IAudioRenderClient* rc = NULL;
    WAVEFORMATEXTENSIBLE wf;
    HRESULT hr;
    UINT32 bufFrames = 0;
    REFERENCE_TIME def_per = 0, min_per = 0;
    DWORD t0;
    unsigned long long ramp_i = 0;
    double phase = 0;

    dev = find_endpoint(eRender, want, name, sizeof name);
    if (!dev) { printf("FAIL no render endpoint matching \"%s\"\n", want); return 1; }

    hr = IMMDevice_Activate(dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac);
    if (FAILED(hr)) { printf("FAIL Activate 0x%08lx\n", (unsigned long)hr); return 1; }

    /* Stereo, 32-bit container, 32 valid bits - what the bridge declares
       (kernel/bridge/BridgeFormats.h). Anything else is refused, which is
       the point: exclusive mode does not negotiate. */
    memset(&wf, 0, sizeof wf);
    wf.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels       = 2;
    wf.Format.nSamplesPerSec  = (DWORD)rate;
    wf.Format.wBitsPerSample  = 32;
    wf.Format.nBlockAlign     = (WORD)(wf.Format.nChannels * wf.Format.wBitsPerSample / 8);
    wf.Format.nAvgBytesPerSec = wf.Format.nSamplesPerSec * wf.Format.nBlockAlign;
    wf.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask          = 3;          /* FL | FR */
    wf.SubFormat              = my_KSDATAFORMAT_SUBTYPE_PCM;

    hr = IAudioClient_IsFormatSupported(ac, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                        (WAVEFORMATEX*)&wf, NULL);
    if (FAILED(hr)) {
        printf("FAIL %d Hz not supported in exclusive mode (0x%08lx)\n",
               rate, (unsigned long)hr);
        return 1;
    }

    IAudioClient_GetDevicePeriod(ac, &def_per, &min_per);
    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_EXCLUSIVE, 0,
                                 def_per, def_per, (WAVEFORMATEX*)&wf, NULL);
    if (FAILED(hr)) {
        printf("FAIL Initialize %d Hz exclusive 0x%08lx\n", rate, (unsigned long)hr);
        return 1;
    }
    if (FAILED(IAudioClient_GetBufferSize(ac, &bufFrames))) return 1;
    if (FAILED(IAudioClient_GetService(ac, &my_IID_IAudioRenderClient, (void**)&rc))) return 1;

    printf("exclusive %d Hz, buffer %u frames, period %.1f ms - %d s\n",
           rate, bufFrames, def_per / 10000.0, seconds);
    IAudioClient_Start(ac);

    t0 = GetTickCount();
    while (GetTickCount() - t0 < (DWORD)seconds * 1000) {
        UINT32 pad = 0, avail; BYTE* data; UINT32 k;
        IAudioClient_GetCurrentPadding(ac, &pad);
        avail = bufFrames - pad;
        if (avail == 0) { Sleep(1); continue; }
        if (FAILED(IAudioRenderClient_GetBuffer(rc, avail, &data))) break;
        for (k = 0; k < avail; ++k) {
            double v;
            unsigned ch;
            if (g_ramp) {
                v = g_amp * (-1.0 + 2.0 * (double)(ramp_i % RAMP_PERIOD) / (double)RAMP_PERIOD);
                ramp_i++;
            } else {
                v = g_amp * sin(phase);
                phase += 2 * PI * 1000.0 / rate;
                if (phase > 2 * PI) phase -= 2 * PI;
            }
            for (ch = 0; ch < 2; ++ch)
                ((LONG*)data)[k * 2 + ch] = (LONG)(v * 2147483647.0);
        }
        IAudioRenderClient_ReleaseBuffer(rc, avail, 0);
        Sleep(2);
    }
    IAudioClient_Stop(ac);
    printf("done\n");
    return 0;
}

/* capx: RECORD from the endpoint in EXCLUSIVE mode, at the bus rate.

   The capture path is silent unless the source ring's rate equals the
   recording client's (BridgeSrcFill: a direct route never resamples),
   and the source is the mixer bus. So a rate sweep has to move the BUS,
   which only the panel may do - the registry is not the API.

   Hence "auto": poll the bus rate, and re-open the client whenever it
   changes. The operator changes the Mixer rate at their own pace in the
   UI and this follows, so one run covers all six rates with no
   coordination and nothing scripted writing state the panel owns.
   Reading that key is fine; it is writing it that loses. */
static int bus_rate(void)
{
    HKEY k; DWORD v = 0, cb = sizeof v, type = 0;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\emusbk\\Mixer",
                      0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
    if (RegQueryValueExA(k, "Rate", NULL, &type, (BYTE*)&v, &cb) != ERROR_SUCCESS
        || type != REG_DWORD) v = 0;
    RegCloseKey(k);
    return (int)v;
}

/* One exclusive-mode recording session at `rate`, until the bus rate
   moves off it or `deadline` passes. Returns the rate it saw next. */
static int capx_session(IMMDevice* dev, int rate, DWORD deadline, int follow)
{
    IAudioClient* ac = NULL;
    IAudioCaptureClient* cc = NULL;
    WAVEFORMATEXTENSIBLE wf;
    HRESULT hr;
    REFERENCE_TIME def_per = 0, min_per = 0;
    UINT32 bufFrames = 0;
    unsigned long long total = 0;
    DWORD t0;
    HANDLE ev = NULL;
    int sess_rate = rate;

    hr = IMMDevice_Activate(dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac);
    if (FAILED(hr)) { printf("FAIL Activate 0x%08lx\n", (unsigned long)hr); return -1; }

    memset(&wf, 0, sizeof wf);
    wf.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels       = 2;
    wf.Format.nSamplesPerSec  = (DWORD)rate;
    wf.Format.wBitsPerSample  = 32;
    wf.Format.nBlockAlign     = (WORD)(wf.Format.nChannels * wf.Format.wBitsPerSample / 8);
    wf.Format.nAvgBytesPerSec = wf.Format.nSamplesPerSec * wf.Format.nBlockAlign;
    wf.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask          = 3;
    wf.SubFormat              = my_KSDATAFORMAT_SUBTYPE_PCM;

    hr = IAudioClient_IsFormatSupported(ac, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                        (WAVEFORMATEX*)&wf, NULL);
    if (FAILED(hr)) {
        printf("FAIL %d Hz not supported for capture in exclusive mode (0x%08lx)\n",
               rate, (unsigned long)hr);
        IAudioClient_Release(ac);
        return -1;
    }

    IAudioClient_GetDevicePeriod(ac, &def_per, &min_per);

    /* EVENT-DRIVEN, which is what exclusive mode expects - and, less
       obviously, the only way to drain it accurately from a plain loop.
       The polling version slept 2 ms between checks and collected ONE
       period per wakeup, because the default Windows timer granularity
       is 15.6 ms: Sleep(2) is Sleep(16). Measured delivery then tracked
       the BUFFER SIZE rather than the sample rate - ~31k fr/s at both
       44.1k and 48k, ~65k at both 88.2k and 96k - which reads exactly
       like the endpoint under-producing, and is not. */
    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                 def_per, def_per, (WAVEFORMATEX*)&wf, NULL);
    if (FAILED(hr)) {
        printf("FAIL Initialize capture %d Hz exclusive 0x%08lx\n",
               rate, (unsigned long)hr);
        IAudioClient_Release(ac);
        return -1;
    }
    ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ev || FAILED(IAudioClient_SetEventHandle(ac, ev))) {
        printf("FAIL SetEventHandle\n");
        if (ev) CloseHandle(ev);
        IAudioClient_Release(ac);
        return -1;
    }
    IAudioClient_GetBufferSize(ac, &bufFrames);
    if (FAILED(IAudioClient_GetService(ac, &my_IID_IAudioCaptureClient, (void**)&cc))) {
        IAudioClient_Release(ac);
        return -1;
    }

    sess_rate = rate;
    printf("capture exclusive %d Hz, buffer %u frames, period %.1f ms\n",
           rate, bufFrames, def_per / 10000.0);
    fflush(stdout);
    IAudioClient_Start(ac);

    t0 = GetTickCount();
    for (;;) {
        UINT32 cnt; BYTE* data; DWORD flags;
        if (GetTickCount() > deadline) { rate = 0; break; }
        if (follow) {
            const int now = bus_rate();
            if (now > 0 && now != rate) { rate = now; break; }
        }
        /* The 200 ms cap is a liveness bound, not pacing: a period is
           10 ms, so waiting that long means the stream has stopped. */
        if (WaitForSingleObject(ev, 200) != WAIT_OBJECT_0) continue;
        /* Drain everything the wakeup made available, not one packet. */
        for (;;) {
            UINT32 avail = 0;
            if (FAILED(IAudioCaptureClient_GetNextPacketSize(cc, &avail)) || !avail) break;
            if (FAILED(IAudioCaptureClient_GetBuffer(cc, &data, &cnt, &flags, NULL, NULL))) break;
            total += cnt;
            IAudioCaptureClient_ReleaseBuffer(cc, cnt);
        }
    }

    IAudioClient_Stop(ac);
    {
        const double secs = (GetTickCount() - t0) / 1000.0;
        const double got  = total / (secs + 1e-9);
        /* Against nominal, always. A raw frames-per-second figure looks
           plausible at any value; the ratio is what says the recorder
           kept up, and a recorder that does not keep up makes the
           ENDPOINT look broken. */
        printf("  %llu frames in %.1f s (%.0f fr/s, %.1f%% of nominal)\n",
               total, secs, got, 100.0 * got / (double)sess_rate);
    }
    fflush(stdout);
    CloseHandle(ev);
    IAudioCaptureClient_Release(cc);
    IAudioClient_Release(ac);
    return rate;
}

static int do_capx(const char* want, int seconds, int rate)
{
    char name[256];
    IMMDevice* dev = find_endpoint(eCapture, want, name, sizeof name);
    const DWORD deadline = GetTickCount() + (DWORD)seconds * 1000;
    const int follow = (rate <= 0);

    if (!dev) { printf("FAIL no capture endpoint matching \"%s\"\n", want); return 1; }
    printf("capture endpoint: %s\n", name);

    if (follow) {
        rate = bus_rate();
        if (rate <= 0) { printf("FAIL cannot read the bus rate\n"); return 1; }
        printf("following the bus rate - change it in the Mixer tab\n");
    }
    fflush(stdout);

    while (rate > 0 && GetTickCount() < deadline)
        rate = capx_session(dev, rate, deadline, follow);

    printf("capx done\n");
    return 0;
}

int main(int argc, char** argv)
{
    const char* mode = argc > 1 ? argv[1] : "enum";
    const char* want = argc > 2 ? argv[2] : "Emusbk";
    unsigned inst = argc > 3 ? (unsigned)atoi(argv[3]) : 0;
    HANDLE h;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    { const char* sg = getenv("IOPROBE_SIGNAL"); g_ramp = (sg && !strcmp(sg, "ramp")); }
    { const char* sa = getenv("IOPROBE_AMP"); if (sa) { double a = atof(sa); if (a > 0 && a <= 1.0) g_amp = a; } }
    if (!strcmp(mode, "dev")) {
        /* Mirror of EmuSharedState's leading fields (asio/emusbk_asio.h): hardware device block. */
        char map[80]; HANDLE m; volatile LONG* d;
        snprintf(map, sizeof map, "Local\\emusbk_asio_state_v2_%s", argc > 2 ? argv[2] : "nodev");
        m = OpenFileMappingA(FILE_MAP_READ, FALSE, map);
        if (!m) { printf("no device block %s (nobody holds the device)\n", map); return 1; }
        d = (volatile LONG*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
        if (!d) { printf("FAIL MapViewOfFile\n"); return 1; }
        printf("%s:\n  streaming=%ld buffers_created=%ld buffer_frames=%ld sample_rate=%ld\n  device_lost=%ld dropout_count=%ld host_overrode=%ld\n",
               map, d[0], d[1], d[2], d[3], d[4], d[5], d[6]);
        { int k; printf("  raw[7..16]:"); for (k = 7; k < 17; ++k) printf(" %ld", d[k]); printf("\n"); }
        return 0;
    }
    if (!strcmp(mode, "play")) return do_play(want, argc > 3 ? atoi(argv[3]) : 4);
    if (!strcmp(mode, "playx")) return do_playx(want, argc > 3 ? atoi(argv[3]) : 30,
                                                argc > 4 ? atoi(argv[4]) : 48000);
    if (!strcmp(mode, "capx")) return do_capx(want, argc > 3 ? atoi(argv[3]) : 30,
                                              argc > 4 ? atoi(argv[4]) : 0);
    if (!strcmp(mode, "ring")) return do_ring(argc > 2 ? argv[2] : "Bridge1", argc > 3 ? atoi(argv[3]) : 3);
    if (!strcmp(mode, "watch")) return do_watch(argc > 2 ? argv[2] : "Bridge1", argc > 3 ? atoi(argv[3]) : 60, argc > 4 ? argv[4] : NULL);
    if (!strcmp(mode, "ringrec")) return do_ringrec(argc > 2 ? argv[2] : "Bridge1", argc > 3 ? atoi(argv[3]) : 4, argc > 4 ? argv[4] : "ring.raw");
    h = open_control(); if (!h) return 1;
    if (!strcmp(mode, "state")) {
        EmuBridgeState st = {0};
        if (!wait_state(h, inst, 0xFFFFFFFFu, &st, 1000)) return fail("WAIT_STATE", GetLastError());
        printf("instance %u seq=%lu\n  render : running=%lu rate=%lu period_bytes=%lu\n  capture: running=%lu rate=%lu period_bytes=%lu\n  jack_connected=%lu\n",
               inst, st.seq, st.render_running, st.render_rate, st.render_period_bytes,
               st.capture_running, st.capture_rate, st.capture_period_bytes, st.jack_connected);
        printf("  render : periods=%lu starved=%lu\n  capture: periods=%lu starved=%lu\n",
               st.render_periods, st.render_starved,
               st.capture_periods, st.capture_starved);
        return 0;
    }
    if (!strcmp(mode, "fmt")) {
        return do_fmt(argc > 2 ? argv[2] : NULL);
    }
    if (!strcmp(mode, "sessdump")) {
        return do_sessdump(argc > 2 ? argv[2] : NULL);
    }
    if (!strcmp(mode, "mode")) {
        return do_mode(argc > 2 ? argv[2] : NULL);
    }
    if (!strcmp(mode, "sessions")) {
        return do_sessions(argc > 2 ? argv[2] : NULL);
    }
    if (!strcmp(mode, "jack")) {
        EmuBridgeJack j = { sizeof j, inst, (unsigned long)(argc > 3 ? atoi(argv[3]) : 1) }; DWORD got = 0; OVERLAPPED ov = {0};
        j.instance = argc > 2 ? (unsigned)atoi(argv[2]) : 0;
        ov.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!DeviceIoControl(h, IOCTL_EMUBRIDGE_SET_JACK, &j, sizeof j, NULL, 0, &got, &ov) && GetLastError() != ERROR_IO_PENDING) return fail("SET_JACK", GetLastError());
        GetOverlappedResult(h, &ov, &got, TRUE);
        printf("instance %lu jack -> %s\n", j.instance, j.connected ? "connected" : "unplugged");
        return 0;
    }
    if (!strcmp(mode, "enum"))    return do_enum(h);
    if (!strcmp(mode, "render"))  return do_render(h, want, inst);
    if (!strcmp(mode, "capture")) return do_capture(h, want, inst);
    printf("usage: ioprobe enum | render [name] [inst] | capture [name] [inst] | play [name] [secs] | ring [bridge] [secs] | ringrec [bridge] [secs] [file]\n");
    return 1;
}
