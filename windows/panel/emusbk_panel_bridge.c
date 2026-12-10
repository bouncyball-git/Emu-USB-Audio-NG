// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_bridge.c — what the panel knows about the system-audio
// bridges: which Windows applications use each bridge endpoint, and what
// the bridge agents report.
//
// The agents themselves run in the hub service (emusbk_bridge_agent.c,
// hosted by emusbk_hubd.exe) since 2026-09-17 - docs/windows-hubd-plan.md,
// step 5: no audio runs in the panel. Two things stay here:
//
//   - the Windows audio SESSION PROBES (which app, which mode). They ask
//     Windows about the endpoints, touch no agent state and no audio, and
//     need an STA thread - the panel's UI thread;
//   - the agents' READOUTS the Status pane shows, read from the bridge
//     status block the service publishes (emusbk_bridge_status.h), under
//     the names the pane has always called.

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <mmreg.h>                 // WAVEFORMATEXTENSIBLE: the configured format's valid bits
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>

#include "emusbk_panel_bridge.h"
#include "emusbk_bridge_status.h"
#include "emusbk_default_endpoint.h"   // DefaultEndpointIsBridge: a bridge's endpoint, one rule
#include "../../engine/emusbk_limits.h"
#include "../../engine/emusbk_contract.h"   // EmuFnv1aHashW (session identity)

// Diagnostics for the probes, to OutputDebugString (etc/tools/dbgcap).
static void BridgeProbeLog(const wchar_t* fmt, ...)
{
    wchar_t m[256];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(m, _countof(m), _TRUNCATE, fmt, ap);
    va_end(ap);
    OutputDebugStringW(m);
}

// =====================================================================
// The agents' readouts, as the hub service publishes them.
//
// Each answers exactly what the function of the same name answered when
// the agents ran in this process: the service fills every row by calling
// those functions (emusbk_bridge_agent.c, BridgeAgentsPublish). With no
// service, or a stale block, there are no agents - the same answer the
// panel gave before any agent had started.
// =====================================================================

// The published row for `name`, copied into *out. 1 = an agent serves it.
static int BridgeStatusRowFor(const wchar_t* name, EmusbkBridgeStatusRow* out) {
    static EmusbkBridgeStatusBlock blk;     // UI thread only
    if (!name || !name[0] || !EmusbkBridgeStatusRead(&blk)) return 0;
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        if (!blk.row[i].name[0] || _wcsicmp(blk.row[i].name, name) != 0) continue;
        *out = blk.row[i];
        return 1;
    }
    return 0;
}

int BridgeAgentSource(const wchar_t* name, wchar_t* out, size_t cch) {
    if (!out || cch == 0) return 0;
    out[0] = 0;
    EmusbkBridgeStatusRow r;
    if (!BridgeStatusRowFor(name, &r)) return 0;
    if (!r.bound) return 0;                  // no driver instance bound
    // "streaming" or "idle", and nothing else on this word - see the
    // agent's own function for why.
    wcsncpy_s(out, cch, (r.render_rate || r.capture_rate) ? L"streaming" : L"idle",
              _TRUNCATE);
    return 1;
}

int BridgeAgentDropouts(const wchar_t* name, int* r_starved, int* r_periods,
                        int* c_starved, int* c_periods, int* rate) {
    EmusbkBridgeStatusRow r;
    if (!BridgeStatusRowFor(name, &r)) return 0;
    if (r_starved) *r_starved = (int)r.r_starved;
    if (r_periods) *r_periods = (int)r.r_periods;
    if (c_starved) *c_starved = (int)r.c_starved;
    if (c_periods) *c_periods = (int)r.c_periods;
    if (rate)      *rate      = (int)(r.render_rate ? r.render_rate : r.capture_rate);
    return 1;
}

int BridgeServiceThreadsNotRealtime(void) {
    static EmusbkBridgeStatusBlock blk;     // UI thread only
    if (!EmusbkBridgeStatusRead(&blk)) return 0;
    return blk.audio_threads_not_rt > 0 ? (int)blk.audio_threads_not_rt : 0;
}

int BridgeAgentClock(const wchar_t* name, wchar_t* hw_key, size_t kcch,
                     int* ppm, int* dev_ppm, int* cushion) {
    EmusbkBridgeStatusRow r;
    if (!BridgeStatusRowFor(name, &r)) return 0;
    if (!r.has_clock) return 0;              // no direct route
    if (hw_key && kcch) wcsncpy_s(hw_key, kcch, r.clock_hw_key, _TRUNCATE);
    if (ppm)     *ppm     = (int)r.clock_ppm;
    if (dev_ppm) *dev_ppm = (int)r.clock_dev_ppm;
    if (cushion) *cushion = (int)r.clock_cushion;
    return 1;
}

// The whole published row, for the bridge's settings page. 1 = an agent
// serves it.
int BridgeAgentStatusRow(const wchar_t* name, struct EmusbkBridgeStatusRow* out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    return BridgeStatusRowFor(name, out);
}

// The rate Windows is PLAYING into a bridge at, 0 when it is not (or there
// is no service): the reference the exclusive-mode probe below compares
// the endpoint's configured rate with.
static unsigned long BridgeRenderRate(const wchar_t* name) {
    EmusbkBridgeStatusRow r;
    if (!BridgeStatusRowFor(name, &r) || r.render_rate <= 0) return 0;
    return (unsigned long)r.render_rate;
}

// =====================================================================
// Which application is holding a bridge endpoint EXCLUSIVELY.
//
// Naming an app only makes sense in exclusive mode: in shared mode the
// engine mixes any number of them and there is no single answer. So the
// question is really two questions, and neither is answerable the
// obvious way.
//
// WHICH MODE. Not readable from the session list: an exclusive client
// DOES appear as a session (measured), so "one active session" looks
// identical either way. What does answer it is asking the engine for a
// SHARED-mode client - while an exclusive client holds the endpoint that
// is refused with AUDCLNT_E_DEVICE_IN_USE. The probe never calls Start()
// and releases at once, so it takes nothing and makes no sound.
//
// WHICH APP. The session list, once the mode is known: the one ACTIVE
// session's process id.
//
// NOT the driver. Capturing the pin creator was tried and reverted - it
// is audiodg.exe in BOTH modes, because "exclusive" excludes other
// STREAMS from the endpoint, not the audio engine from creating the pin.
// See kernel/bridge/PLAN.md.
//
// CACHED for BR_OWNER_TTL_MS. This runs from the panel's 250 ms refresh,
// and creating and destroying a shared-mode client four times a second
// on every bridge would be absurd for a label.
// =====================================================================
// Defined locally rather than via INITGUID, which would emit every
// DEFINE_GUID in these headers into this translation unit and alter
// guiddef.h's behaviour for everything included after it. ioprobe.c
// takes the same approach.
static const CLSID br_CLSID_MMDeviceEnumerator  = { 0xBCDE0395, 0xE52F, 0x467C, {0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E} };
static const IID   br_IID_IMMDeviceEnumerator   = { 0xA95664D2, 0x9614, 0x4F35, {0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6} };
static const IID   br_IID_IAudioClient          = { 0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2} };
static const IID   br_IID_IAudioSessionManager2 = { 0x77AA99A0, 0x1BD6, 0x484F, {0x8B,0xC7,0x2C,0x65,0x4C,0x9A,0x9B,0x6F} };
static const PROPERTYKEY br_PKEY_AudioEngine_DeviceFormat = {
    { 0xF19F064D, 0x82C, 0x4E27, {0xBC,0x73,0x68,0x82,0xA1,0xBB,0x8E,0x4C} }, 0
};
static const IID   br_IID_IAudioSessionControl2 = { 0xBFB7FF88, 0x7239, 0x4FC9, {0x8F,0xA2,0x07,0xC9,0x50,0xBE,0x9C,0x6D} };

#define BR_OWNER_TTL_MS 2000

typedef struct {
    wchar_t name[64];        // bridge name this entry describes
    wchar_t owner[64];       // the single ACTIVE app, or empty
    int     exclusive;       // 1 = an app holds the endpoint exclusively
    int     n_active;        // ACTIVE sessions on it
    BridgeSession sess[BR_MAX_SESSIONS];
    int     n_sess;
    DWORD   stamp;           // GetTickCount when probed
    int     valid;
} BridgeOwnerCache;

static BridgeOwnerCache g_owner_cache[EMUSBK_MAX_BRIDGES];

// The bridge's endpoint of one direction (eRender: its speaker, eCapture:
// its mic), by DefaultEndpointIsBridge - the one rule the hub service uses
// too (audit 2 BP1). This matched the bridge name as a SUBSTRING of
// "Speakers (Emusbk Audio Bridge1)", so "Bridge1" also took "...Bridge10)"
// and whichever endpoint came first won.
static IMMDevice* BridgeFindEndpointFlow(const wchar_t* bridge_name, EDataFlow flow)
{
    IMMDeviceEnumerator* en  = NULL;
    IMMDeviceCollection* col = NULL;
    IMMDevice*           hit = NULL;
    UINT n = 0;

    {
        const HRESULT hr = CoCreateInstance(&br_CLSID_MMDeviceEnumerator, NULL,
                                            CLSCTX_ALL, &br_IID_IMMDeviceEnumerator,
                                            (void**)&en);
        if (FAILED(hr)) {
            // Once, not per tick: this is the one failure that makes the
            // whole session probe silently dead (CO_E_NOTINITIALIZED
            // when nothing initialised COM on this thread - audit P5).
            static LONG logged = 0;
            if (InterlockedExchange(&logged, 1) == 0) {
                BridgeProbeLog(L"[emusbk_bridge] session probe: CoCreateInstance "
                            L"failed hr=0x%08lX\n", (unsigned long)hr);
            }
            return NULL;
        }
    }
    if (SUCCEEDED(en->lpVtbl->EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &col)) &&
        SUCCEEDED(col->lpVtbl->GetCount(col, &n))) {
        for (UINT i = 0; i < n && !hit; i++) {
            IMMDevice*      dev = NULL;
            IPropertyStore* ps  = NULL;
            if (FAILED(col->lpVtbl->Item(col, i, &dev))) continue;
            if (SUCCEEDED(dev->lpVtbl->OpenPropertyStore(dev, STGM_READ, &ps))) {
                if (DefaultEndpointIsBridge(ps, bridge_name)) {
                    hit = dev;
                    dev = NULL;                 // handed to the caller
                }
                ps->lpVtbl->Release(ps);
            }
            if (dev) dev->lpVtbl->Release(dev);
        }
    }
    if (col) col->lpVtbl->Release(col);
    if (en)  en->lpVtbl->Release(en);
    return hit;
}

// Its speaker: what every probe below means unless it says otherwise.
static IMMDevice* BridgeFindEndpoint(const wchar_t* bridge_name)
{
    return BridgeFindEndpointFlow(bridge_name, eRender);
}

// The rate this endpoint is CONFIGURED for in Sound settings.
//
// A property read: no client, no session, none of the churn the
// shared-open probe causes. Measured stable at 48000 while an exclusive
// client ran at 44100, so it genuinely reports the configuration rather
// than what happens to be playing - which is what makes it usable as a
// reference.
static unsigned long BridgeConfiguredRate(IMMDevice* dev)
{
    IPropertyStore* ps = NULL;
    PROPVARIANT     pv;
    unsigned long   hz = 0;

    if (FAILED(dev->lpVtbl->OpenPropertyStore(dev, STGM_READ, &ps))) return 0;
    PropVariantInit(&pv);
    if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &br_PKEY_AudioEngine_DeviceFormat, &pv))
        && pv.vt == VT_BLOB && pv.blob.pBlobData) {
        hz = ((const WAVEFORMATEX*)pv.blob.pBlobData)->nSamplesPerSec;
    }
    PropVariantClear(&pv);
    ps->lpVtbl->Release(ps);
    return hz;
}

static int BridgeEndpointExclusive(IMMDevice* dev)
{
    IAudioClient* ac  = NULL;
    WAVEFORMATEX* mix = NULL;
    HRESULT hr;
    int excl = 0;

    if (FAILED(dev->lpVtbl->Activate(dev, &br_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac)))
        return 0;
    if (SUCCEEDED(ac->lpVtbl->GetMixFormat(ac, &mix))) {
        hr = ac->lpVtbl->Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0, mix, NULL);
        if (hr == AUDCLNT_E_DEVICE_IN_USE) excl = 1;
        CoTaskMemFree(mix);
    }
    ac->lpVtbl->Release(ac);
    return excl;
}

// The single ACTIVE session's exe name, without ".exe". Empty unless
// there is exactly ONE - with several there is no single answer, which
// is the same rule the rest of this column follows.
static void BridgeActiveOwner(IMMDevice* dev, wchar_t* out, size_t cch,
                              int* n_active_out,
                              BridgeSession* list, int* n_list, int max_list)
{
    if (n_list) *n_list = 0;
    IAudioSessionManager2*   sm = NULL;
    IAudioSessionEnumerator* se = NULL;
    int count = 0, n_active = 0;
    DWORD pid = 0;

    out[0] = L'\0';
    if (FAILED(dev->lpVtbl->Activate(dev, &br_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void**)&sm)))
        return;
    if (SUCCEEDED(sm->lpVtbl->GetSessionEnumerator(sm, &se)) &&
        SUCCEEDED(se->lpVtbl->GetCount(se, &count))) {
        for (int i = 0; i < count; i++) {
            IAudioSessionControl*  sc  = NULL;
            IAudioSessionControl2* sc2 = NULL;
            AudioSessionState st = AudioSessionStateInactive;
            DWORD p = 0;
            if (FAILED(se->lpVtbl->GetSession(se, i, &sc))) continue;
            sc->lpVtbl->GetState(sc, &st);
            IAudioSessionControl2* sc2v = NULL;
            if (SUCCEEDED(sc->lpVtbl->QueryInterface(sc, &br_IID_IAudioSessionControl2, (void**)&sc2))) {
                sc2->lpVtbl->GetProcessId(sc2, &p);
                sc2v = sc2;              // released after the list is built
            }
            // OUR OWN session is skipped, and so is Windows' system-sounds
            // one. The list answers "who else is using this endpoint";
            // neither of those is an answer to it. Ours exists only because
            // the exclusive probe below has to open a client to ask its
            // question - an instrument appearing in its own measurement.
            {
                int mine = (p == GetCurrentProcessId());
                int sysx = 0;
                if (sc2v) sysx = (sc2v->lpVtbl->IsSystemSoundsSession(sc2v) == S_OK);
                if (mine || sysx) goto next_session;
            }

            if (st == AudioSessionStateActive && p) { n_active++; pid = p; }

            if (list && n_list && *n_list < max_list) {
                BridgeSession* e = &list[(*n_list)++];
                e->active = (st == AudioSessionStateActive);
                e->pid    = (unsigned long)p;
                e->system = 0;
                e->sid    = 0;
                e->name[0] = L'\0';
                // The session's own identity, so two sessions of one
                // process are two rows to everything that remembers them.
                if (sc2v) {
                    LPWSTR inst = NULL;
                    if (SUCCEEDED(sc2v->lpVtbl->GetSessionInstanceIdentifier(sc2v, &inst))
                        && inst) {
                        e->sid = EmuFnv1aHashW(inst);
                    }
                    CoTaskMemFree(inst);
                }
                // A session with NO process is Windows' own System
                // Sounds session - every endpoint has one, and it
                // belongs to the audio engine rather than to any app.
                // Saying so beats printing a dash and leaving the reader
                // to wonder what a session with no owner is.
                if (sc2v) {
                    e->system =
                        (sc2v->lpVtbl->IsSystemSoundsSession(sc2v) == S_OK);
                }
                if (p) {
                    HANDLE ph2 = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                             FALSE, p);
                    if (ph2) {
                        wchar_t pth[MAX_PATH];
                        DWORD ln = MAX_PATH;
                        if (QueryFullProcessImageNameW(ph2, 0, pth, &ln)) {
                            const wchar_t* bs = wcsrchr(pth, L'\\');
                            wcsncpy_s(e->name, _countof(e->name),
                                      bs ? bs + 1 : pth, _TRUNCATE);
                        }
                        CloseHandle(ph2);
                    }
                }
            }
        next_session:
            if (sc2v) sc2v->lpVtbl->Release(sc2v);
            sc->lpVtbl->Release(sc);
        }
    }
    if (se) se->lpVtbl->Release(se);
    if (sm) sm->lpVtbl->Release(sm);

    if (n_active_out) *n_active_out = n_active;
    // Named only when there is EXACTLY ONE. With several there is no
    // single answer - the same rule the mixer follows for its members.
    if (n_active != 1 || !pid) return;

    HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!ph) return;
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(ph, 0, path, &len)) {
        const wchar_t* base = wcsrchr(path, L'\\');
        wcsncpy_s(out, cch, base ? base + 1 : path, _TRUNCATE);
        size_t l = wcslen(out);
        if (l > 4 && _wcsicmp(out + l - 4, L".exe") == 0) out[l - 4] = L'\0';
    }
    CloseHandle(ph);
}

// Mode + activity for the Status pane. Same cached probe as
// BridgeExclusiveOwner; that one stays because the Devices column only
// wants the exclusive holder.
int BridgeSessionList(const wchar_t* bridge_name, BridgeSession* out,
                      int max_out)
{
    if (!bridge_name || !bridge_name[0] || !out || max_out <= 0) return 0;
    wchar_t scratch[64];
    BridgeExclusiveOwner(bridge_name, scratch, _countof(scratch));
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        if (!g_owner_cache[i].valid) continue;
        if (_wcsicmp(g_owner_cache[i].name, bridge_name) != 0) continue;
        int n = g_owner_cache[i].n_sess;
        if (n > max_out) n = max_out;
        for (int k = 0; k < n; k++) out[k] = g_owner_cache[i].sess[k];
        return n;
    }
    return 0;
}

int BridgeSessionInfo(const wchar_t* bridge_name, int* exclusive,
                      int* n_active, wchar_t* owner, size_t cch)
{
    if (exclusive) *exclusive = 0;
    if (n_active)  *n_active  = 0;
    if (owner && cch) owner[0] = L'\0';
    if (!bridge_name || !bridge_name[0]) return 0;

    wchar_t scratch[64];
    BridgeExclusiveOwner(bridge_name, scratch, _countof(scratch));  // refreshes the cache

    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        if (!g_owner_cache[i].valid) continue;
        if (_wcsicmp(g_owner_cache[i].name, bridge_name) != 0) continue;
        if (exclusive) *exclusive = g_owner_cache[i].exclusive;
        if (n_active)  *n_active  = g_owner_cache[i].n_active;
        if (owner && cch) wcsncpy_s(owner, cch, g_owner_cache[i].owner, _TRUNCATE);
        return 1;
    }
    return 0;
}

int BridgeExclusiveOwner(const wchar_t* bridge_name, wchar_t* out, size_t cch)
{
    if (!out || cch == 0) return 0;
    out[0] = L'\0';
    if (!bridge_name || !bridge_name[0]) return 0;

    const DWORD now = GetTickCount();
    BridgeOwnerCache* slot = NULL;
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        if (g_owner_cache[i].valid && _wcsicmp(g_owner_cache[i].name, bridge_name) == 0) {
            slot = &g_owner_cache[i];
            break;
        }
    }
    if (slot && (now - slot->stamp) < BR_OWNER_TTL_MS) {
        if (!slot->owner[0]) return 0;
        wcsncpy_s(out, cch, slot->owner, _TRUNCATE);
        return 1;
    }
    if (!slot) {
        for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
            if (!g_owner_cache[i].valid) { slot = &g_owner_cache[i]; break; }
        }
        if (!slot) slot = &g_owner_cache[0];
        slot->valid = 1;
        wcsncpy_s(slot->name, _countof(slot->name), bridge_name, _TRUNCATE);
    }

    slot->owner[0] = L'\0';
    slot->exclusive = 0;
    slot->n_active  = 0;
    slot->n_sess    = 0;
    slot->stamp     = now;

    IMMDevice* dev = BridgeFindEndpoint(bridge_name);
    if (dev) {
        // Three steps, cheapest first.
        //
        //   1. The driver's running rate differs from the configured one
        //      -> EXCLUSIVE. Free, and the common case: bit-perfect
        //      playback at the source rate is usually WHY exclusive gets
        //      turned on, so the mismatch is exactly what it looks like.
        //
        //   2. Rates match AND something is playing -> ask properly. The
        //      match proves nothing on its own (measured: exclusive at
        //      the configured rate is invisible to step 1), so this is
        //      the only answer left - at the cost of one session.
        //
        //   3. Nothing playing -> do not ask at all. The mode of an idle
        //      endpoint is a question nobody has, and asking creates the
        //      session for no reason.
        // The render rate the AGENT sees, as the service publishes it - the
        // agent is no longer in this process to ask.
        const unsigned long running = BridgeRenderRate(bridge_name);
        if (running > 0) {
            const unsigned long cfg = BridgeConfiguredRate(dev);
            if (cfg > 0 && cfg != running) slot->exclusive = 1;      /* 1 */
            else slot->exclusive = BridgeEndpointExclusive(dev);     /* 2 */
        }                                                            /* 3 */
        // The session walk runs either way: the ACTIVE count is worth
        // reporting in shared mode too, where it says how many apps are
        // feeding the endpoint.
        BridgeActiveOwner(dev, slot->owner, _countof(slot->owner),
                          &slot->n_active,
                          slot->sess, &slot->n_sess, BR_MAX_SESSIONS);
        if (!slot->exclusive) slot->owner[0] = L'\0';   // no single owner
        dev->lpVtbl->Release(dev);
    }
    if (!slot->owner[0]) return 0;
    wcsncpy_s(out, cch, slot->owner, _TRUNCATE);
    return 1;
}

// =====================================================================
// One direction of a bridge as its settings page shows it
// (emusbk_panel_bridgeset.c): Windows' configured format, the rate running
// now, and who uses the endpoint.
//
// The SPEAKER's mode and sessions come from the cached probe above - the
// Status pane's - so the page adds no second shared-mode client.
//
// The MIC gets no audio client at all: one on a capture endpoint is
// microphone access to Windows, and no question here is worth that. Its
// sessions come from the session manager, and its mode from the one free
// test - recording at a rate other than Windows' own is exclusive, since
// shared mode always runs the device at its configured format. At the same
// rate the mode is not known, and the page does not guess.
// =====================================================================
static void BridgeConfiguredFormat(IMMDevice* dev, BridgeEndpointInfo* out)
{
    IPropertyStore* ps = NULL;
    PROPVARIANT     pv;

    if (FAILED(dev->lpVtbl->OpenPropertyStore(dev, STGM_READ, &ps))) return;
    PropVariantInit(&pv);
    if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &br_PKEY_AudioEngine_DeviceFormat, &pv))
        && pv.vt == VT_BLOB && pv.blob.pBlobData
        && pv.blob.cbSize >= sizeof(WAVEFORMATEX)) {
        const WAVEFORMATEX* wf = (const WAVEFORMATEX*)pv.blob.pBlobData;
        out->cfg_rate = wf->nSamplesPerSec;
        out->cfg_ch   = wf->nChannels;
        out->cfg_bits = wf->wBitsPerSample;
        // The container is 32 bits for 24-bit audio: the valid bits say.
        if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22 &&
            pv.blob.cbSize >= sizeof(WAVEFORMATEXTENSIBLE)) {
            const WAVEFORMATEXTENSIBLE* wx = (const WAVEFORMATEXTENSIBLE*)wf;
            if (wx->Samples.wValidBitsPerSample) out->cfg_bits = wx->Samples.wValidBitsPerSample;
        }
    }
    PropVariantClear(&pv);
    ps->lpVtbl->Release(ps);
}

int BridgeEndpointProbe(const wchar_t* bridge_name, int capture, BridgeEndpointInfo* out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!bridge_name || !bridge_name[0]) return 0;
    IMMDevice* dev = BridgeFindEndpointFlow(bridge_name, capture ? eCapture : eRender);
    if (!dev) return 0;
    out->present = 1;
    BridgeConfiguredFormat(dev, out);
    {
        EmusbkBridgeStatusRow r;
        if (BridgeStatusRowFor(bridge_name, &r)) {
            const LONG run = capture ? r.capture_rate : r.render_rate;
            out->run_rate = run > 0 ? (unsigned long)run : 0;
        }
    }
    if (!capture) {
        dev->lpVtbl->Release(dev);
        BridgeSessionInfo(bridge_name, &out->exclusive, NULL, NULL, 0);
        out->n_sess     = BridgeSessionList(bridge_name, out->sess, BR_MAX_SESSIONS);
        out->mode_known = out->run_rate > 0;     // the probe asks only while it plays
        return 1;
    }
    {
        wchar_t scratch[64];
        BridgeActiveOwner(dev, scratch, _countof(scratch), NULL,
                          out->sess, &out->n_sess, BR_MAX_SESSIONS);
    }
    if (out->run_rate > 0 && out->cfg_rate > 0 && out->run_rate != out->cfg_rate) {
        out->exclusive  = 1;
        out->mode_known = 1;
    }
    dev->lpVtbl->Release(dev);
    return 1;
}
