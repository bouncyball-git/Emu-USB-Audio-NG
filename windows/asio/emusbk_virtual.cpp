// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_virtual.cpp — VirtualEndpointDriver implementation.
//
// See emusbk_virtual.h for what this class is responsible for (and,
// just as importantly, what it no longer is: the mixer, the
// resamplers and the capture engines all live in the routing hub —
// asio/emusbk_hub.cpp).
//
// windows.h pulled in BEFORE the project headers so that registry +
// thread APIs (RegNotifyChangeKeyValueW, CreateThread, …) are visible
// to this TU even though the project headers don't transitively pull
// it in on every path.
#include <windows.h>

#include "emusbk_virtual.h"
#include "../../hub/emusbk_ring_io.h"
// For HubSinkMixFor / HubMixerOutRingName: the hub owns which mix a
// sink is routed to and what that mix's ring is called, and a virtual
// destination is one more consumer of both.
#include "../../hub/emusbk_hub.h"
// EmuAggregateResolveSink, the members readers and the slot readers: a
// virtual may route straight to an aggregate, resolves it through the
// same shared gate the hub uses, and runs its other members for the clock.
#include "emusbk_aggregate.h"
#include "../../engine/emusbk_sink_layout.h"   // which pair of a four-channel box a route plays
#include "../../engine/emusbk_box_hold.h"      // rule A: a host holds a box's own entry
#include "../../engine/emusbk_engine_settings.h" // the URB depth and poll every open obeys
#include "../../engine/emusbk_settings.h"        // the endpoint's own settings (its buffer)
#include "../../engine/emusbk_notice.h"        // EmuSinkPairSilentText: a silent 3/4 route
#include "emusbk_panel_request.h"              // controlPanel(): the panel's Router tab

// DLL unload accounting. Without this, COM can drop the module (via
// CoFreeUnusedLibraries) while a virtual endpoint and its supervisor,
// route-watch, silent-timer and worker threads are still running inside it.
extern LONG g_dll_object_count;

#include <new>
#include <stdio.h>
#include <string.h>

// RegNotifyChangeKeyValue is declared in <winreg.h> (auto-included via
// windows.h) and lives in advapi32.lib — link it explicitly so the new
// route-watch thread resolves cleanly.
#pragma comment(lib, "advapi32.lib")
// timeBeginPeriod/timeEndPeriod (silent-timer pacing resolution).
#pragma comment(lib, "winmm.lib")

// Slot-table linkage — defined in emusbk_asio_dll.cpp. Mirrors what
// emusbk_asio.cpp does for the hardware slot array; we need them at
// file scope so QueryInterface can iterate the virtual CLSIDs.
extern "C" const GUID CLSID_EmuVirtualSlot[];
extern const int      kEmuVirtualSlotCount;

// Defined in emusbk_asio_dll.cpp — reads HKLM VirtualSlots\<slot>\Name.
// Used here to enumerate peer virtuals when resolving our input's source.
int ReadVirtualSlotName(int slot, wchar_t* out, size_t out_chars);
int ReadVirtualSlotKind(int slot);   // EMU_SLOT_VIRTUAL / EMU_SLOT_BRIDGE

// PickAltForRate — copy of the same logic in emusbk_asio.cpp,
// trimmed to stereo OUT (iface 1) since virtuals are output-only and
// stereo-only in this phase. Multi-channel virtual outputs are a
// later expansion.
// Is the routing hub capturing on this device? Its claim in the device's
// shared block says so (HubDevClaimAdd). While this virtual holds the
// playback interface the hub can only hold the capture one, so a claim
// means duplex - the one case the contract's playback rule is for.
static int DeviceHubClaimed(unsigned int hash) {
    char map_name[80];
    int claimed = 0;
    EmuDeviceStateMapNameA(hash, map_name, sizeof(map_name));
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
    if (!h) return 0;
    const EmuSharedState* v = (const EmuSharedState*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(EmuSharedState));
    if (v) {
        // A PLAIN volatile read - an aligned LONG load is atomic on x86/x64.
        // Never an Interlocked* call: `lock cmpxchg` writes its destination
        // even when the compare fails, and this view is read-only. That
        // faulted (0xC0000005) in every host of a virtual whose direct route
        // opened, as soon as this block existed - and the route's own open
        // creates it (m_dev_map), so the watcher's next pass always did.
        claimed = v->hub_claim != 0;
        UnmapViewOfFile(v);
    }
    CloseHandle(h);
    return claimed;
}

// Map a device's shared block and claim it as in use by this host, for an
// engine this virtual opened on it. Through the one claim protocol the
// block has, not by writing the flags here (audit H7). Our own pid goes in
// as the owner, so the panel names the HOST application - the process a
// user would close to free the device. NULL (and no mapping) when the
// block could not be mapped; the route plays regardless.
static EmuSharedState* VirtDeviceClaim(unsigned int hash, int rate, int buffer,
                                       HANDLE* out_map) {
    *out_map = NULL;
    char map_name[80];
    EmuDeviceStateMapNameA(hash, map_name, sizeof(map_name));
    HANDLE m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                  sizeof(EmuSharedState), map_name);
    if (!m) return NULL;
    EmuSharedState* v = (EmuSharedState*)MapViewOfFile(
        m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(EmuSharedState));
    if (!v) {
        CloseHandle(m);
        return NULL;
    }
    HubDevHostClaim(v, rate, buffer);
    *out_map = m;
    return v;
}

// Drop that claim alongside the engine that earned it - only what is
// still ours, and not while the hub also holds the device (its record
// side): HubDevHostRelease applies that rule.
static void VirtDeviceRelease(EmuSharedState** view, HANDLE* map) {
    if (*view) {
        HubDevHostRelease(*view);
        UnmapViewOfFile(*view);
        *view = NULL;
    }
    if (*map) {
        CloseHandle(*map);
        *map = NULL;
    }
}

// Returns the channel count the alt carries - `channels` (2 or 4), or 2
// where the box has no four-channel alt at this rate (above 96 kHz).
static int VirtPickAltForRate(unsigned int pid, ASIOSampleRate rate, int duplex,
                              int user_1ms, int channels, unsigned char* iface,
                              unsigned char* alt, int* rate_id, int* play_1ms) {
    *iface = 1;
    // The box's poll setting - its aggregate's for a member - as every
    // open obeys it (engine/emusbk_engine_settings.h; until 2026-10-27
    // virtuals always took HS-3), and the contract's rule where the box
    // cannot take 0.5 ms while it also captures: the 0204 at a fractional
    // rate stops its capture stream under a 0.5 ms playback
    // (EmuPlaybackPrefer1ms, duplex = the hub captures on the box).
    *play_1ms = EmuPlaybackPrefer1ms(pid, (int)rate, user_1ms, duplex);
    return EmuPickAlt((int)rate, channels == 4 ? 4 : 2, *play_1ms, alt, rate_id);   // contract table
}

// Defaults — match what the hardware EmuAsioDriver advertises so DAWs
// don't need a different layout for virtual entries.
static const long           kDefaultBufferFrames = 256;
static const ASIOSampleRate kDefaultSampleRate   = 48000.0;
// The largest size a host may ASK for, offered or not. What is offered and
// the smallest accepted are in time (getBufferSize): 1 ms of the rate's
// frames up, the box rule (EmuBufferGranFrames).
static const long           kBufferMax           = 8192;
static const int            kVirtualOutputChannels = 2;   // stereo for now
static const int            kVirtualInputChannels  = 2;   // stereo, fed by the bridge consumer

// =====================================================================
// Construction / destruction
// =====================================================================

VirtualEndpointDriver::VirtualEndpointDriver(int slot_idx, const wchar_t* name)
    : m_refCount(1)
    , m_slot_idx(slot_idx)
    , m_initialized(false)
    , m_buffers_created(false)
    , m_streaming(false)
    , m_buffer_size(0)
    , m_sample_rate(kDefaultSampleRate)
    , m_num_outputs(0)
    , m_num_inputs(0)
    , m_buffer_infos(nullptr)
    , m_buffer_storage(nullptr)
    , m_n_routed(0)
    , m_engines_stop(nullptr)
    , m_global_stop(nullptr)
    , m_buffer_idx(0)
    , m_gone_reset_fired(0)
    , m_rate_reset_fired(0)
    , m_route_watch_thread(nullptr)
    , m_route_dirty_event(nullptr)
    , m_supervisor_thread(nullptr)
    , m_silent_thread(nullptr)
    , m_shared_mapping(NULL)
    , m_open_event(NULL)
    , m_shared(&m_shared_fallback)
    , m_src_mapping(NULL)
    , m_src_view(nullptr)
    , m_src_rpos(0)
    , m_src_retry(0)
{
    m_input_infos     = nullptr;
    m_use_time_info   = false;
    m_sample_position = 0;
    m_src_occupancy   = -1;
    m_src_starved  = 0;
    m_stats_mapping = NULL;
    m_stats         = NULL;
    m_pace_mapping  = NULL;
    m_pace          = NULL;
    m_pace_event    = NULL;
    m_ep_ms         = 0;
    m_ep_force      = 0;
    m_bufset_reset_fired = 0;
    m_sup_src_name[0] = L'\0';
    m_sup_src_have    = -1;    // sentinel: supervisor hasn't sampled yet
    {
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        m_instance_cookie = (LONG)(qpc.LowPart ^ (ULONG_PTR)this);
        if (m_instance_cookie == 0) m_instance_cookie = 1;
    }
    memset(&m_shared_fallback, 0, sizeof(m_shared_fallback));
    m_name_w[0] = L'\0';
    m_name_a[0] = '\0';
    m_lastError[0] = '\0';
    m_engine         = NULL;
    m_worker         = NULL;
    m_engine_pos     = 0;
    m_routed_path[0] = L'\0';
    m_routed_hash    = 0;
    m_routed_pid     = 0;
    m_play_1ms       = 0;
    m_routed_es.urbs    = EMU_URBS_DEFAULT;
    m_routed_es.poll_us = EMU_POLL_US_DEFAULT;
    m_open_urbs      = EMU_URBS_DEFAULT;
    m_routed_key[0]  = L'\0';
    m_pair_silent_said = 0;
    m_routed_req_ch  = 2;
    m_routed_out_ch  = 2;
    m_routed_pair    = 0;
    m_dev_map        = NULL;
    m_dev_view       = NULL;
    m_routed_agg[0]  = L'\0';
    m_routed_agg_members[0] = L'\0';
    m_n_clk          = 0;
    memset(m_clk, 0, sizeof(m_clk));
    m_threads_stuck = 0;
    memset(&m_callbacks,     0, sizeof(m_callbacks));

    if (name && name[0]) {
        wcsncpy_s(m_name_w, _countof(m_name_w), name, _TRUNCATE);
    } else {
        // Anonymous fallback — should not normally happen since the class
        // factory only constructs us for slots whose Name is non-empty.
        swprintf_s(m_name_w, _countof(m_name_w),
                   L"Virtual #%d (emusbk)", slot_idx);
    }
    // ASCII copy for IASIO::getDriverName (ASIO contract is char*).
    WideCharToMultiByte(CP_ACP, 0, m_name_w, -1,
                        m_name_a, (int)sizeof(m_name_a), NULL, NULL);
    m_name_a[sizeof(m_name_a) - 1] = '\0';

    // Hold the module alive for as long as this object exists (see the
    // extern above) — the hardware driver does the same in its ctor.
    InterlockedIncrement(&g_dll_object_count);

    // Attach the cross-process shared state AFTER the name is final —
    // the mapping name is derived from it.
    SetupSharedState();
}

VirtualEndpointDriver::~VirtualEndpointDriver() {
    // Order matters: stop the streaming worker BEFORE freeing the
    // ASIO buffers it's reading from. Otherwise PacketCb could touch
    // freed memory between SetEvent and join.
    stop();
    disposeBuffers();
    BridgeDisconnectSource();   // no-op if never connected / already dropped
    TeardownSharedState();
    InterlockedDecrement(&g_dll_object_count);
}

// =====================================================================
// Cross-process shared state (phase-2 substrate)
//
// One named mapping per virtual, keyed by the FNV-1a hash of the
// verbatim VirtualSlots Name — every process that opens the same
// virtual attaches to the same physical memory. Fresh mappings are
// zero-initialized by the OS; existing ones carry a live peer's values,
// so Setup NEVER writes the region (a second host attaching must not
// clobber the streaming host's published state).
// =====================================================================

// (EmuVirtualStateMapNameA / EmuVirtualStatsMapNameA /
// EmuVirtualOpenEventNameA are inline in engine/emusbk_contract.h.)

void VirtualEndpointDriver::VirtualStateMapName(const wchar_t* name,
                                                char* out, size_t cch) {
    EmuVirtualStateMapNameA(name, out, cch);
}

void VirtualEndpointDriver::SetupSharedState() {
    char map_name[80];
    VirtualStateMapName(m_name_w, map_name, sizeof(map_name));
    m_shared_mapping = CreateFileMappingA(
        INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
        0, sizeof(EmuVirtualSharedState), map_name);
    if (m_shared_mapping) {
        EmuVirtualSharedState* mapped = (EmuVirtualSharedState*)MapViewOfFile(
            m_shared_mapping, FILE_MAP_ALL_ACCESS, 0, 0,
            sizeof(EmuVirtualSharedState));
        if (mapped) m_shared = mapped;
    }
    // On any failure m_shared stays on m_shared_fallback — write sites
    // never need a null check, state just isn't visible cross-process.

    // Open-token + a PID to label the row with. The token is what makes
    // "a host has this endpoint open" observable; the section cannot,
    // because the hub holds a member's section mapped for the life of
    // the pump and so keeps it alive long after the app has gone.
    {
        char evt_name[80];
        EmuVirtualOpenEventNameA(m_name_w, evt_name, sizeof(evt_name));
        m_open_event = CreateEventA(NULL, TRUE, FALSE, evt_name);
    }
    // First instance in wins the label; a second one (a DAW's settings
    // panel alongside its engine) leaves the existing PID alone.
    InterlockedCompareExchange(&m_shared->open_pid,
                               (LONG)GetCurrentProcessId(), 0);
}

bool VirtualEndpointDriver::OwnsShared() const {
    return m_shared->owner_pid == (LONG)GetCurrentProcessId()
        && m_shared->owner_cookie == m_instance_cookie;
}

bool VirtualEndpointDriver::MayWriteShared() const {
    return m_shared->owner_pid == 0 || OwnsShared();
}

void VirtualEndpointDriver::TeardownSharedState() {
    // Drop the label only if it is ours, so a surviving second instance
    // keeps naming the row. Then release the open-token: on a clean exit
    // this closes it, and on a crash the OS closes it for us — either
    // way the endpoint stops probing as open.
    if (m_shared) {
        InterlockedCompareExchange(&m_shared->open_pid, 0,
                                   (LONG)GetCurrentProcessId());
    }
    if (m_open_event) {
        CloseHandle(m_open_event);
        m_open_event = NULL;
    }
    if (m_shared && m_shared != &m_shared_fallback) {
        UnmapViewOfFile(m_shared);
        m_shared = &m_shared_fallback;
    }
    if (m_shared_mapping) {
        CloseHandle(m_shared_mapping);
        m_shared_mapping = NULL;
    }
    if (m_stats) { UnmapViewOfFile(m_stats); m_stats = NULL; }
    if (m_stats_mapping) {
        CloseHandle(m_stats_mapping);
        m_stats_mapping = NULL;
    }
}

// Create (or attach to) this endpoint's consumer-stats block.
//
// Called when the instance starts CONSUMING, not when it is merely
// constructed: an endpoint nobody reads has no dropouts to report, and
// creating the section anyway would make the pane show 0 where the
// honest answer is "nothing is reading this".
//
// Failure is not an error - the counter simply stays unavailable and the
// pane keeps showing a dash, exactly as it did before this existed.
void VirtualEndpointDriver::EnsureStatsBlock() {
    if (m_stats || !m_name_w[0]) return;
    char map_name[80];
    EmuVirtualStatsMapNameA(m_name_w, map_name, sizeof(map_name));
    m_stats_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL,
                                         PAGE_READWRITE, 0,
                                         sizeof(EmuVirtualStats), map_name);
    if (!m_stats_mapping) return;
    m_stats = (EmuVirtualStats*)MapViewOfFile(m_stats_mapping,
                                              FILE_MAP_ALL_ACCESS, 0, 0,
                                              sizeof(EmuVirtualStats));
    if (!m_stats) {
        CloseHandle(m_stats_mapping);
        m_stats_mapping = NULL;
        return;
    }
    InterlockedExchange(&m_stats->struct_size, (LONG)sizeof(EmuVirtualStats));
}

// =====================================================================
// IUnknown
// =====================================================================

HRESULT STDMETHODCALLTYPE
VirtualEndpointDriver::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown)) {
        *ppv = static_cast<IASIO*>(this);
        AddRef();
        return S_OK;
    }
    // Steinberg ASIO convention: IID == CLSID per implementation. A
    // virtual driver must accept QueryInterface for whichever virtual-
    // slot CLSID the host requested it under. Mirrors what
    // EmuAsioDriver does for the hardware-slot CLSID set.
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        if (IsEqualIID(riid, CLSID_EmuVirtualSlot[i])) {
            *ppv = static_cast<IASIO*>(this);
            AddRef();
            return S_OK;
        }
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE VirtualEndpointDriver::AddRef() {
    return (ULONG)InterlockedIncrement(&m_refCount);
}

ULONG STDMETHODCALLTYPE VirtualEndpointDriver::Release() {
    LONG c = InterlockedDecrement(&m_refCount);
    if (c == 0) {
        // Stop BEFORE deciding to delete. A host that releases without
        // calling stop() first would otherwise reach stop() from inside
        // the destructor, where m_threads_stuck is discovered too late to
        // prevent the delete.
        if (m_streaming) stop();
        // See m_threads_stuck: a thread that outlived its join still holds
        // `this`. Running the destructor would free the ASIO buffers, the
        // shared mapping and the object itself out from under it.
        if (m_threads_stuck) return 0;
        delete this;
    }
    return (ULONG)c;
}

// =====================================================================
// IASIO — info / state methods
// =====================================================================

ASIOBool VirtualEndpointDriver::init(void* /*sysHandle*/) {
    m_initialized   = true;
    m_lastError[0]  = '\0';
    return ASIOTrue;
}

void VirtualEndpointDriver::getDriverName(char* name) {
    // ASIO gives 32 bytes; virtual names are allowed up to 64 characters.
    // strcpy_s does NOT truncate — it invokes the CRT invalid-parameter
    // handler, which terminates the host. snprintf truncates.
    if (name) snprintf(name, 32, "%s", m_name_a);
}

long VirtualEndpointDriver::getDriverVersion() {
    return 1;
}

void VirtualEndpointDriver::getErrorMessage(char* string) {
    // Same hazard as getDriverName: the stream-claim message plus a long
    // virtual name exceeds ASIO's 124-byte buffer.
    if (string) snprintf(string, 124, "%s", m_lastError);
}

ASIOError VirtualEndpointDriver::getChannels(long* numIn, long* numOut) {
    if (!numIn || !numOut) return ASE_InvalidParameter;
    *numIn  = kVirtualInputChannels;
    *numOut = kVirtualOutputChannels;
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::getLatencies(long* inLat, long* outLat) {
    // The buffer itself is the latency a host can count on here; a
    // routed hardware engine adds its own pipeline on top, which the
    // host cannot compensate for anyway (the engines come and go with
    // routing changes).
    if (!inLat || !outLat) return ASE_InvalidParameter;
    long b = m_buffer_size > 0 ? m_buffer_size : kDefaultBufferFrames;
    *inLat  = b;
    *outLat = b;
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::getBufferSize(long* minS, long* maxS,
                                                long* prefS, long* gran) {
    if (!minS || !maxS || !prefS || !gran) return ASE_InvalidParameter;

    // IN TIME, as a box's entry offers (owner, 2026-11-02): from 1 ms of
    // the rate's frames (EmuVirtualBufferMinFrames), any size, up to 32 ms
    // or the preferred size when that is larger. The PREFERRED size is the
    // endpoint's own setting - its settings page, whole milliseconds -
    // which is what a host with no buffer setting of its own uses. Unset,
    // it is what this endpoint always offered: ~5.3 ms (256 at 48 kHz),
    // scaled with the rate so the PERIOD stays put (EmuVirtualBufferFrames).
    //
    // The floor was 64 frames at every rate, which is 0.33 ms at 192 kHz -
    // below what a box's 1 ms transfers can pace, and below what this
    // driver's timer could while it rounded its waits to whole ms.
    unsigned long ms = 0;
    int force = 0;
    ReadEndpointSettings(&ms, &force);
    const int  rate = (int)m_sample_rate;
    long pref = EmuVirtualBufferFrames(rate, ms);
    if (pref > kBufferMax) pref = kBufferMax;
    if (force) {
        // A box page's Force: the host is offered the one size.
        *minS = *maxS = pref;
    } else {
        *minS = EmuVirtualBufferMinFrames(rate);
        *maxS = EmuBufferOfferMax(rate, pref);
    }
    *prefS = pref;
    *gran  = 1;
    return ASE_OK;
}

// This endpoint's settings (EMUSBK_REG_ENDPOINTS_FMT_W): its buffer in
// whole milliseconds (0 = the default) and Force. Absent = both 0.
void VirtualEndpointDriver::ReadEndpointSettings(unsigned long* ms, int* force) const {
    wchar_t key[200];
    DWORD v = 0;
    *ms = 0;
    *force = 0;
    swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, m_name_w);
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_BUFFER_MS_W, &v) &&
        v >= EMU_VBUF_MS_MIN && v <= EMU_VBUF_MS_MAX) {
        *ms = v;
    }
    v = 0;
    if (EmuSettingsGetDword(EMU_SETTINGS_USER, key, EMUSBK_EP_FORCE_BUFFER_W, &v) && v) {
        *force = 1;
    }
}

ASIOError VirtualEndpointDriver::canSampleRate(ASIOSampleRate r) {
    long ri = (long)r;
    if (EmuRateId((int)ri) < 0) return ASE_NoClock;
    // Clocking rule (README, "Sample rate & clocking"): a direct route
    // obeys the SOURCE's rate. When a source virtual feeds our input and
    // has a live published rate, that rate is the only one we can run at
    // — exactly how a hardware driver reports an external clock lock.
    // NO mixer-membership clamp. A member used to be refused every rate
    // but the bus, because the cross-rate conversion had no drift
    // correction: a member on a foreign clock walked - MEASURED at
    // ~33 ppm on 2026-08-20 - until the queue filled and frames were
    // dropped, or emptied and it starved.
    //
    // The mixer now runs a TRIM converter in series after the rate
    // converter (HubMixSrc::rs_trim), servoed in ppm exactly as a
    // destination is, so the walk is corrected instead of forbidden.
    // Bridging two rates is the mixer's whole purpose; refusing the
    // rate was a stand-in for the fix, and the fix now exists.
    long src_rate = ReadSourceRate();
    if (src_rate != 0 && src_rate != ri) {
        EMU_DBG_PRINTF("[emusbk_virtual] %ls canSampleRate(%ld) REFUSED"
                       " : source is streaming at %ld\n",
                       m_name_w, ri, src_rate);
        return ASE_NoClock;
    }
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::getSampleRate(ASIOSampleRate* r) {
    if (!r) return ASE_InvalidParameter;
    // While idle, snap to the source's live rate so hosts that "get then
    // run" start on the right clock without a reset round-trip. Publish
    // the snap too, so a chain (A → B → C) propagates: B adopting A's
    // rate is what C reads as ITS source rate.
    if (!m_streaming) {
        // Only a DIRECT source snaps us now. Snapping an idle member to
        // the bus would re-impose the clamp canSampleRate no longer
        // applies, and the two must never disagree.
        long src_rate = ReadSourceRate();
        if (src_rate != 0 && (long)m_sample_rate != src_rate) {
            EMU_DBG_PRINTF("[emusbk_virtual] %ls getSampleRate: idle"
                           " snap %ld -> %ld\n", m_name_w,
                           (long)m_sample_rate, src_rate);
            m_sample_rate = (ASIOSampleRate)src_rate;
            if (MayWriteShared()) {
                InterlockedExchange(&m_shared->sample_rate, src_rate);
            }
        }
    }
    *r = m_sample_rate;
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::setSampleRate(ASIOSampleRate r) {
    if (canSampleRate(r) != ASE_OK) {
        EMU_DBG_PRINTF("[emusbk_virtual] %ls setSampleRate(%ld) -> "
                       "ASE_NoClock\n", m_name_w, (long)r);
        return ASE_NoClock;
    }
    EMU_DBG_PRINTF("[emusbk_virtual] %ls setSampleRate(%ld) OK\n",
                   m_name_w, (long)r);
    m_sample_rate = r;
    // Publish so a routed destination virtual (in another process) can
    // read our live rate — the clocking rule's source-rate lookup.
    // Gated: a sibling/settings instance must not clobber the live
    // streamer's published state.
    if (MayWriteShared()) {
        InterlockedExchange(&m_shared->sample_rate, (LONG)r);
    }
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::getClockSources(ASIOClockSource* clocks, long* num) {
    if (!clocks || !num || *num < 1) return ASE_InvalidParameter;
    memset(&clocks[0], 0, sizeof(clocks[0]));
    clocks[0].index           = 0;
    clocks[0].associatedChannel = -1;
    clocks[0].associatedGroup   = -1;
    clocks[0].isCurrentSource   = ASIOTrue;
    strcpy_s(clocks[0].name, sizeof(clocks[0].name), "Internal");
    *num = 1;
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::setClockSource(long /*ref*/) {
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::getSamplePosition(ASIOSamples* sPos,
                                                    ASIOTimeStamp* tStamp) {
    if (!sPos || !tStamp) return ASE_InvalidParameter;
    // Running frame counter (advanced per fired buffer half) + QPC-derived
    // nanosecond timestamp — hosts use the pair for jitter compensation
    // and sample-accurate alignment. Mirrors the hardware driver.
    LONG64 spos = m_sample_position;
    sPos->hi = (unsigned long)(((ULONG64)spos >> 32) & 0xFFFFFFFFu);
    sPos->lo = (unsigned long)( (ULONG64)spos        & 0xFFFFFFFFu);
    LARGE_INTEGER pc, freq;
    QueryPerformanceCounter(&pc);
    QueryPerformanceFrequency(&freq);
    ULONG64 ns = (ULONG64)((double)pc.QuadPart * 1e9 / (double)freq.QuadPart);
    tStamp->hi = (unsigned long)((ns >> 32) & 0xFFFFFFFFu);
    tStamp->lo = (unsigned long)( ns        & 0xFFFFFFFFu);
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::getChannelInfo(ASIOChannelInfo* info) {
    if (!info) return ASE_InvalidParameter;
    const long maxCh = info->isInput ? kVirtualInputChannels : kVirtualOutputChannels;
    if (info->channel < 0 || info->channel >= maxCh) {
        return ASE_InvalidParameter;
    }
    info->channelGroup = 0;
    info->isActive     = m_buffers_created ? ASIOTrue : ASIOFalse;
    info->type         = ASIOSTInt32LSB;     // int32 PCM
    snprintf(info->name, sizeof(info->name),
             "%s %s %ld", m_name_a, info->isInput ? "in" : "out", info->channel + 1);
    return ASE_OK;
}

// =====================================================================
// IASIO — streaming lifecycle
// =====================================================================

ASIOError VirtualEndpointDriver::createBuffers(ASIOBufferInfo* infos,
                                                long numChannels,
                                                long bufferSize,
                                                ASIOCallbacks* callbacks) {
    if (!infos || !callbacks || numChannels <= 0) return ASE_InvalidParameter;
    // What getBufferSize offers: from 1 ms (any size above it, up to the
    // largest a host may ask for), or the one size while Forced.
    {
        unsigned long ms = 0;
        int force = 0;
        ReadEndpointSettings(&ms, &force);
        const long pref = EmuVirtualBufferFrames((int)m_sample_rate, ms);
        if (bufferSize < EmuVirtualBufferMinFrames((int)m_sample_rate) || bufferSize > kBufferMax ||
            (force && bufferSize != pref)) {
            return ASE_InvalidMode;
        }
        // What the host was offered when it built these buffers: a change
        // from the panel asks it to rebuild (SupervisorProc).
        m_ep_ms    = ms;
        m_ep_force = force;
        InterlockedExchange(&m_bufset_reset_fired, 0);
    }
    // A previous session's threads never exited and still own the old
    // buffers (audit 2 A4): nothing new is built over them, as start()
    // already refuses.
    if (m_threads_stuck) return ASE_NotPresent;

    disposeBuffers();   // idempotent re-create

    // Count requested inputs + outputs. Outputs carry host audio (routed to
    // the destination hardware in a later phase); inputs are backed with
    // zero-filled buffers (silent capture) until phase-2 wires capture
    // fan-out from the routed hardware engine.
    // THE SPARSE OPEN. A host opens whichever channels its buses use, in
    // whatever order it lists them: an input bus on "in 2" alone opens
    // channelNum 1 and nothing else. Every table here is therefore
    // indexed by channelNum, never by position in the request, and the
    // packers walk the FULL channel count with silence in the gaps -
    // the rule the hardware driver learned from a DAW's dead S/PDIF
    // meter (audit H6). Until 2026-09-08 this driver filed the channels
    // in request order, so "out 2" alone played on the left. A channel
    // we do not advertise, or one opened twice, is refused rather than
    // allowed to alias another.
    int n_out = 0, n_in = 0;
    bool seen_out[kVirtualOutputChannels] = {};
    bool seen_in[kVirtualInputChannels]   = {};
    for (long i = 0; i < numChannels; i++) {
        const long ch = infos[i].channelNum;
        if (infos[i].isInput == ASIOFalse) {
            if (ch < 0 || ch >= kVirtualOutputChannels || seen_out[ch]) {
                strcpy_s(m_lastError, "createBuffers: bad or repeated output channelNum");
                return ASE_InvalidParameter;
            }
            seen_out[ch] = true;
            n_out++;
        } else {
            if (ch < 0 || ch >= kVirtualInputChannels || seen_in[ch]) {
                strcpy_s(m_lastError, "createBuffers: bad or repeated input channelNum");
                return ASE_InvalidParameter;
            }
            seen_in[ch] = true;
            n_in++;
        }
    }

    // One contiguous block backing both halves of EVERY requested channel:
    //   [ch0_half0][ch0_half1][ch1_half0][ch1_half1]...
    // Each half = bufferSize frames * 4 bytes (Int32LSB). memset 0 means the
    // input channels read as silence out of the box.
    const size_t bytes_per_half = (size_t)bufferSize * 4u;
    const size_t total_bytes    = bytes_per_half * 2u * (size_t)numChannels;
    BYTE* storage = (BYTE*)malloc(total_bytes);
    if (!storage) { strcpy_s(m_lastError, "createBuffers: oom"); return ASE_NoMemory; }
    memset(storage, 0, total_bytes);

    // Internal per-direction tables, each indexed by channelNum over the
    // FULL advertised count: PacketCb packs the OUTPUT table into the iso
    // frame / bridge ring; BridgeFillInputs writes the source virtual's
    // audio into the INPUT table's halves. calloc, so a channel the host
    // did not open has NULL buffers, which every reader treats as silence.
    m_buffer_infos = (ASIOBufferInfo*)calloc((size_t)kVirtualOutputChannels, sizeof(ASIOBufferInfo));
    m_input_infos  = (ASIOBufferInfo*)calloc((size_t)kVirtualInputChannels,  sizeof(ASIOBufferInfo));
    if (!m_buffer_infos || !m_input_infos) {
        free(storage);
        if (m_buffer_infos) { free(m_buffer_infos); m_buffer_infos = nullptr; }
        if (m_input_infos)  { free(m_input_infos);  m_input_infos  = nullptr; }
        strcpy_s(m_lastError, "createBuffers: oom (info table)");
        return ASE_NoMemory;
    }

    // Hand the host a storage slot per channel in its declared order.
    // Outputs: host writes samples there (consumed by engines + bridge).
    // Inputs: zero-filled until the bridge overwrites them per period.
    for (long i = 0; i < numChannels; i++) {
        BYTE* base = storage + (size_t)i * 2u * bytes_per_half;
        infos[i].buffers[0] = base;
        infos[i].buffers[1] = base + bytes_per_half;
        if (infos[i].isInput == ASIOFalse) {
            m_buffer_infos[infos[i].channelNum] = infos[i];   // by channelNum
        } else {
            m_input_infos[infos[i].channelNum]  = infos[i];   // by channelNum
        }
    }

    m_buffer_storage  = storage;
    m_num_outputs     = n_out;
    m_num_inputs      = n_in;
    m_buffer_size     = bufferSize;
    m_callbacks       = *callbacks;

    // Query the host's preferred callback path — same negotiation as the
    // hardware driver. DAWs answer 1 and then
    // REQUIRE bufferSwitchTimeInfo (sample position + system timestamp);
    // firing only legacy bufferSwitch makes them report "ASIO driver is
    // not running", even for playback.
    m_use_time_info = false;
    if (m_callbacks.asioMessage && m_callbacks.bufferSwitchTimeInfo) {
        long supported = m_callbacks.asioMessage(kAsioSelectorSupported,
                                                  kAsioSupportsTimeInfo, NULL, NULL);
        if (supported == 1) {
            long acked = m_callbacks.asioMessage(kAsioSupportsTimeInfo, 0, NULL, NULL);
            if (acked == 1) m_use_time_info = true;
        }
    }

    m_buffers_created = true;
    if (MayWriteShared()) {
        InterlockedExchange(&m_shared->buffer_frames, (LONG)bufferSize);
        // Publish whether this host actually takes INPUT from us. A
        // host that created no input buffers has the endpoint open for
        // playback only and will never read what we publish.
        InterlockedExchange(&m_shared->host_inputs, (LONG)n_in);
    }
    // A host that asked for input channels is a CONSUMER, so from here
    // its dropouts are worth counting and publishing.
    if (n_in > 0) {
        EnsureStatsBlock();
    }
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::disposeBuffers() {
    // Threads read these buffers. Join them BEFORE freeing — and never by
    // clearing m_streaming, which would make stop() a no-op and leave the
    // destructor freeing memory the supervisor is still touching.
    if (m_streaming) stop();
    // A THREAD THAT NEVER EXITED keeps the buffers (audit 2 A4): stop() or
    // CloseRoutedEngines leaves it running when a join times out
    // (m_threads_stuck), and PacketCb and the silent timer still read
    // m_buffer_infos and the storage behind it. Release() already declines
    // to delete the object for this; this was the path that freed them
    // anyway. Leaked with the instance; createBuffers and start() refuse.
    if (m_threads_stuck) return ASE_OK;
    if (m_buffer_storage) { free(m_buffer_storage); m_buffer_storage = nullptr; }
    if (m_buffer_infos)   { free(m_buffer_infos);   m_buffer_infos   = nullptr; }
    if (m_input_infos)    { free(m_input_infos);    m_input_infos    = nullptr; }
    m_num_outputs     = 0;
    m_num_inputs      = 0;
    m_buffer_size     = 0;
    m_buffers_created = false;
    // Gated: this is exactly how a host's SECOND instance (settings
    // panel probe) used to zero the live streamer's published buffer.
    if (MayWriteShared()) {
        InterlockedExchange(&m_shared->buffer_frames, 0);
        InterlockedExchange(&m_shared->host_inputs, 0);
    }
    return ASE_OK;
}

// =====================================================================
// Resolve the ONE hardware destination this virtual is routed to: a
// ticked `HKCU\Software\emusbk\Routing\<our-name>\hw_<8hex>` cell, or an
// `agg_<name>` cell resolved to one of the aggregate's members. Returns
// m_n_routed (0 or 1) and fills m_routed_*.
// =====================================================================
int VirtualEndpointDriver::ResolveRoutedHardware() {
    m_n_routed = 0;
    m_routed_path[0] = L'\0';
    m_routed_key[0]  = L'\0';
    m_routed_agg[0]  = L'\0';
    m_routed_req_ch  = 2;
    m_routed_es.urbs    = EMU_URBS_DEFAULT;
    m_routed_es.poll_us = EMU_POLL_US_DEFAULT;

    // A virtual MAY drive hardware directly again.
    //
    // The rule that banned it aimed at a real hazard — two owners
    // demanding two rates of one crystal — but it was broader than the
    // hazard. A device reached ONLY by this route has exactly one owner:
    // the source sets the rate, the device is clocked to it, and nothing
    // in the path resamples. That is the lowest-latency, bit-transparent
    // way to reach hardware, and forbidding it pushed plain patchbay work
    // through the mixing machine.
    //
    // The conflict is prevented where it is VISIBLE instead: a device's
    // playback column takes one source, so ticking `<virtual> → <device>`
    // evicts `Mixer Out → <device>`, and a virtual row may hold only one
    // device column.
    wchar_t key[200];
    swprintf(key, _countof(key),
             EMUSBK_REG_ROUTING_W L"\\%s", m_name_w);

    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_QUERY_VALUE, &h)
        != ERROR_SUCCESS) return 0;

    // Registry FIRST, devices second. This runs on the route watcher's
    // 500 ms poll in every DAW process that has a virtual open, and it
    // used to walk SetupDi on every call before looking at the routing
    // at all - for the common virtual, the one with no hardware route,
    // that was a device enumeration twice a second for nothing (audit
    // Phase 1). Only a ticked hw_ or agg_ cell earns the walk - the
    // aggregate resolves to a member, and the member is matched against
    // this same list (the agg_ half was missing, so a virtual routed to
    // an aggregate found no device at all and played nothing).
    int any_hw = 0;
    for (DWORD idx = 0; ; idx++) {
        // Wide enough for "agg_<name>" (an aggregate name runs to 80). A
        // value whose name or data does not fit comes back ERROR_MORE_DATA;
        // it is not a ticked cell, so it is stepped over - breaking on it
        // ended the walk before the cells after it were seen.
        wchar_t vn[100];
        DWORD   cch = _countof(vn), type = 0, val = 0, bytes = sizeof(val);
        const LSTATUS es = RegEnumValueW(h, idx, vn, &cch, NULL, &type,
                                         (BYTE*)&val, &bytes);
        if (es == ERROR_MORE_DATA) continue;
        if (es != ERROR_SUCCESS) break;
        if (type == REG_DWORD && val == 1 &&
            (wcsncmp(vn, L"hw_", 3) == 0 || wcsncmp(vn, L"agg_", 4) == 0)) {
            any_hw = 1;
            break;
        }
    }

    EmusbkDeviceInfo devs[16];
    int n = 0;
    if (any_hw) {
        n = (int)(sizeof(devs) / sizeof(devs[0]));
        if (EngineEnumerateDevices(devs, &n) != 0 || n == 0) {
            RegCloseKey(h);
            return 0;
        }
    }

    for (int i = 0; i < n && m_n_routed < 1; i++) {
        unsigned int hash = EmuFnv1aHashW(devs[i].instance_id);
        wchar_t val_name[40];
        swprintf(val_name, _countof(val_name), EMUSBK_HW_KEY_FMT_W, hash);
        DWORD val = 0, type = 0, bytes = sizeof(val);
        if (RegQueryValueExW(h, val_name, NULL, &type, (BYTE*)&val, &bytes)
            // `val == 1`, not truthiness: the panel stores 2 for a cell
            // that is ticked but SUSPENDED by a device rate clash (see
            // MatrixSyncSuspended in the model). Accepting any non-zero
            // would keep running the one route the user was told is off.
            == ERROR_SUCCESS && type == REG_DWORD && val == 1) {
            // RULE A (CLAUDE2.md): a host has this box's own entry open,
            // and a virtual's route is one of the hub's - it does not
            // resolve while the host holds it. The route watcher then
            // gives the box back ("a route that has stopped resolving")
            // and re-opens it once the host lets go.
            if (EmuBoxHeldByHostHash(hash)) continue;
            wcsncpy_s(m_routed_path, _countof(m_routed_path),
                      devs[i].interface_path, _TRUNCATE);
            // Same hash the hw_ key uses, so this device's shared-state
            // block can be named without re-enumerating.
            m_routed_hash = hash;
            m_routed_pid  = devs[i].pid;
            // The layout the router's cell asks for: four channels when the
            // box is set to four, and the pair under this column's key.
            wcsncpy_s(m_routed_key, _countof(m_routed_key), val_name, _TRUNCATE);
            m_routed_req_ch = EmuDeviceOutChannelsStored(devs[i].instance_id);
            // Its own URB depth and poll, as on its own entry.
            EmuEngineSettingsFor(NULL, devs[i].instance_id, &m_routed_es);
            m_n_routed++;
        }
    }

    // AN AGGREGATE is a destination too. It resolves to the member that
    // plays - the pair the matrix cell chose (EmuAggregateResolveSink, the
    // same answer the hub's `Mixer Out -> aggregate` gets) - and the route
    // then runs the aggregate as one device: OpenRoutedEngines starts every
    // other connected member silent at the same rate, so the clock master
    // streams whichever pair plays (m_routed_agg).
    //
    // The resolver is shared rather than copied because the interesting
    // half is the GATE - it returns nothing while a host holds the
    // endpoint, and two copies of that question would answer differently
    // the day one of them is fixed.
    for (int i = 0; i < kEmuVirtualSlotCount &&
                    m_n_routed < 1; i++) {
        if (ReadVirtualSlotKind(i) != EMU_SLOT_AGGREGATE) continue;
        wchar_t agg[80];
        if (!ReadVirtualSlotName(i, agg, _countof(agg))) continue;

        wchar_t val_name[100];
        swprintf(val_name, _countof(val_name), L"agg_%s", agg);
        DWORD val = 0, type = 0, bytes = sizeof(val);
        if (RegQueryValueExW(h, val_name, NULL, &type, (BYTE*)&val, &bytes)
                != ERROR_SUCCESS || type != REG_DWORD || val != 1) {
            continue;
        }

        wchar_t master[32];
        // SINK, not master: a virtual driving an aggregate lands on the
        // pair its matrix cell chose. The capture direction below keeps
        // the master, which is the member that is never resampled.
        if (!EmuAggregateResolveSink(agg, master, _countof(master))) {
            // Held by a host, or no members yet. NOT an error and not
            // worth retrying differently: the supervisor re-resolves
            // every 500 ms, so the device comes back the moment the
            // host lets go.
            continue;
        }
        for (int d = 0; d < n; d++) {
            const unsigned int hash = EmuFnv1aHashW(devs[d].instance_id);
            wchar_t hk[40];
            swprintf(hk, _countof(hk), EMUSBK_HW_KEY_FMT_W, hash);
            if (_wcsicmp(hk, master) != 0) continue;
            wcsncpy_s(m_routed_path, _countof(m_routed_path),
                      devs[d].interface_path, _TRUNCATE);
            m_routed_hash = hash;
            m_routed_pid  = devs[d].pid;
            wcsncpy_s(m_routed_agg, _countof(m_routed_agg), agg, _TRUNCATE);
            // The AGGREGATE's URB depth and poll, for this member and its
            // clock members alike: the aggregate is one device.
            EmuEngineSettingsFor(agg, NULL, &m_routed_es);
            m_n_routed++;
            break;
        }
    }

    RegCloseKey(h);
    return m_n_routed;
}

// =====================================================================
// Source resolution — who feeds OUR input column?
//
// The panel persists a route "row R → column vin_<name>" as
//   HKCU\Software\emusbk\Routing\<R>\vin_<name> = REG_DWORD 1
// so our source is the one row R (single-source radio ⇒ at most one)
// whose key carries vin_<our-name> = 1. Candidate rows are the MixerOut
// row FIRST (phase C: the hub publishes the summed bus into the
// "MixerOut" ring, so the mixer is an ordinary source to us) and then
// every ACTIVE virtual slot except ourselves.
// =====================================================================

int VirtualEndpointDriver::ResolveSourceVirtualName(wchar_t* out_name,
                                                     size_t cch) {
    if (!out_name || cch == 0) return 0;
    out_name[0] = L'\0';

    wchar_t val_name[100];
    _snwprintf_s(val_name, _countof(val_name), _TRUNCATE, L"vin_%s", m_name_w);

    // MixerOut row → the hub's bus ring feeds us.
    {
        HKEY h = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          EMUSBK_REG_ROUTING_W L"\\MixerOut", 0,
                          KEY_QUERY_VALUE, &h) == ERROR_SUCCESS) {
            DWORD val = 0, type = 0, bytes = sizeof(val);
            LSTATUS ls = RegQueryValueExW(h, val_name, NULL, &type,
                                          (BYTE*)&val, &bytes);
            RegCloseKey(h);
            if (ls == ERROR_SUCCESS && type == REG_DWORD && val == 1) {
                // WHICH mix, not just "the mixer". Each Mixer Out cell
                // carries its own selection and the hub publishes one
                // ring per mix, so the name we resolve to is the name
                // of the mix this endpoint was routed to.
                //
                // Returning the mix IN THE NAME is what makes a live
                // change work with no extra plumbing: the supervisor
                // already reconnects when the resolved name changes, so
                // re-pointing a cell at another mix reconnects us to
                // the right ring by exactly the path a re-route does.
                HubMixerOutRingName(HubSinkMixFor(val_name), out_name, cch);
                return 1;
            }
        }
    }

    // Every OTHER row, whatever kind: a peer virtual (row key = its
    // name) or a hardware capture row (row key = "hw_<8hex>"). Since
    // phase D the hub publishes capture into a ring named by that row
    // key too, so both resolve to "open the ring called <row>" and this
    // driver needs no notion of devices at all.
    HKEY root = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, EMUSBK_REG_ROUTING_W, 0,
                      KEY_ENUMERATE_SUB_KEYS, &root) != ERROR_SUCCESS) {
        return 0;
    }
    for (DWORD i = 0; ; i++) {
        wchar_t src[80];
        DWORD cch_src = (DWORD)_countof(src);
        LSTATUS ls = RegEnumKeyExW(root, i, src, &cch_src,
                                   NULL, NULL, NULL, NULL);
        if (ls == ERROR_NO_MORE_ITEMS) break;
        if (ls != ERROR_SUCCESS) break;
        if (_wcsicmp(src, m_name_w) == 0) continue;      // self-loop forbidden
        if (_wcsicmp(src, L"MixerOut") == 0) continue;   // handled above

        wchar_t key[200];
        _snwprintf_s(key, _countof(key), _TRUNCATE,
                   EMUSBK_REG_ROUTING_W L"\\%s", src);
        HKEY h = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_QUERY_VALUE, &h)
            != ERROR_SUCCESS) continue;
        DWORD val = 0, type = 0, bytes = sizeof(val);
        LSTATUS ls2 = RegQueryValueExW(h, val_name, NULL, &type,
                                       (BYTE*)&val, &bytes);
        RegCloseKey(h);
        if (ls2 == ERROR_SUCCESS && type == REG_DWORD && val == 1) {
            // AN AGGREGATE ROW is a capture like any other, but the ring
            // is not named after the row: the hub publishes a device's
            // capture under `hw_<hash>`, and an aggregate resolves to its
            // CLOCK MASTER - the one member that is never resampled, and
            // the pair a stereo endpoint can carry. Same translation the
            // destination side does, through the same function, so the
            // two directions of one route cannot disagree about which
            // member they mean.
            if (wcsncmp(src, L"agg_", 4) == 0) {
                wchar_t master[40];
                if (!EmuAggregateResolveSource(src + 4, master,
                                               _countof(master))) {
                    // A host holds the endpoint: every member belongs to
                    // the aggregate's own capture pipeline, so there is
                    // nothing here for us. Silence, not a stale ring.
                    RegCloseKey(root);
                    return 0;
                }
                wcsncpy_s(out_name, cch, master, _TRUNCATE);
                RegCloseKey(root);
                return 1;
            }
            wcsncpy_s(out_name, cch, src, _TRUNCATE);
            RegCloseKey(root);
            return 1;
        }
    }
    RegCloseKey(root);
    return 0;
}

// The MIXER BUS rate, when this endpoint is a mixer member.
//
// A member is resampled onto the bus, and until now it could run at any
// rate while the mixer converted. That conversion is the one audio path
// with no drift correction: the converter's ratio is fixed at
// construction, so a member whose clock differs from the bus walks - it
// was MEASURED walking at ~33 ppm, which either fills the converter
// queue until frames are dropped or empties it until the member starves.
// Both are audible, neither self-corrects.
//
// So a member now follows the bus instead, exactly as a hardware capture
// already does: the hub opens those at the bus rate by construction, and
// this makes virtuals consistent with them. `canSampleRate` accepts only
// this rate, so a host asking for another is refused and re-queries -
// the same mechanism a routed destination already uses for its source.
//
// Returns 0 when we are NOT a member, or when the bus rate is unreadable
// - in both cases there is nothing to enforce and the caller falls
// through to its other rules.
// Does `name` reach the mixer — directly, or down a chain of virtuals?
//
// `Vasio1 → Vasio2 → Mixer In` puts Vasio1 on the mixer's clock just as
// surely as being a member itself: whatever Vasio1 produces ends up on
// the bus, and no hop in between resamples. So the bus rate propagates
// UPSTREAM, or a chain quietly carries two rates and the bridge starves.
//
// This is what makes DAW1 → DAW2 → device work: both DAWs are held to
// the bus rate, the whole path is one clock domain, and the alternative
// (forbidding a fed virtual from being a member) banned the topology
// outright even when the rates already agreed.
//
// Depth-limited rather than cycle-detected: the matrix cannot express a
// loop, so a deep walk means hand-edited state — and stopping is the
// right answer for that too.
// Is this DEVICE's capture row ticked into the mixer? The capture row
// and the playback column share one `hw_<hash>` key, so a value name read
// under a virtual's row doubles as the row key to look under.
static int HwCaptureFeedsMixer(const wchar_t* hw_key) {
    wchar_t key[220];
    swprintf(key, _countof(key), EMUSBK_REG_ROUTING_W L"\\%s", hw_key);
    DWORD v = 0, cb = sizeof(v);
    return (RegGetValueW(HKEY_CURRENT_USER, key, L"MixerIn",
                         RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS
            && v == 1);
}

static int VirtualFeedsMixer(const wchar_t* name, int depth) {
    if (depth > 8 || !name || !name[0]) return 0;

    wchar_t key[220];
    swprintf(key, _countof(key), EMUSBK_REG_ROUTING_W L"\\%s", name);
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"MixerIn",
                     RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS &&
        v == 1) {
        return 1;                          // a member itself
    }

    // Otherwise: does it feed a virtual that transitively is one?
    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_QUERY_VALUE, &h)
        != ERROR_SUCCESS) return 0;
    int found = 0;
    for (DWORD i = 0; !found; i++) {
        wchar_t vname[100];
        DWORD cch = (DWORD)_countof(vname);
        DWORD type = 0, data = 0, dcb = sizeof(data);
        LSTATUS ls = RegEnumValueW(h, i, vname, &cch, NULL, &type,
                                   (BYTE*)&data, &dcb);
        if (ls == ERROR_NO_MORE_ITEMS) break;
        if (ls != ERROR_SUCCESS && ls != ERROR_MORE_DATA) break;
        if (type != REG_DWORD || data != 1) continue;
        if (wcsncmp(vname, L"vin_", 4) == 0) {
            if (VirtualFeedsMixer(vname + 4, depth + 1)) found = 1;
            continue;
        }
        // Driving a DEVICE whose capture is a mixer member. ONE crystal
        // serves both of that box's interfaces, and the hub opens its
        // capture at the bus rate - so a virtual playing into it must
        // run at the bus rate too. Otherwise two processes SET_CUR one
        // crystal and whichever opened last wins; both opens succeed
        // (separate kernel claims per interface), so the loser would
        // just stream at the wrong rate, silently.
        if (wcsncmp(vname, L"hw_", 3) == 0 && HwCaptureFeedsMixer(vname)) {
            found = 1;
        }
    }
    RegCloseKey(h);
    return found;
}

// Live rate of our source virtual, via its shared-state mapping. Opens
// the mapping read-only per call (canSampleRate-frequency, not per-
// packet) — OpenFileMapping fails cleanly when the source host isn't
// running, which doubles as our "is there anything to enforce?" test.
long VirtualEndpointDriver::ReadSourceRate() {
    wchar_t src[80];
    if (!ResolveSourceVirtualName(src, _countof(src))) return 0;

    char map_name[80];
    VirtualStateMapName(src, map_name, sizeof(map_name));
    HANDLE m = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
    if (!m) return 0;                      // source host not running

    long rate = 0;
    const EmuVirtualSharedState* st = (const EmuVirtualSharedState*)
        MapViewOfFile(m, FILE_MAP_READ, 0, 0,
                      sizeof(EmuVirtualSharedState));
    if (st) {
        // Plain volatile reads — aligned LONG loads are atomic on x86/x64,
        // and Interlocked* ops would fault on a read-only view.
        //
        // Gated on the source actually STREAMING: an endpoint that is
        // merely open-but-idle imposes nothing (it isn't producing a
        // clock). This also makes an opted-in duplex pair (mutual route)
        // converge first-started-wins instead of reset ping-pong: while a
        // destination re-inits after our reset request, it isn't
        // streaming, so it cannot counter-enforce on us.
        rate = st->streaming ? EmuReadRate(st->sample_rate) : 0;
        UnmapViewOfFile((const void*)st);
    }
    CloseHandle(m);
    return rate;
}

// =====================================================================
// Buffer-switch dispatch — one place that fires the host callback.
//
// Mirrors the hardware driver's proven DAW recipe: when the host
// negotiated kAsioSupportsTimeInfo, fire bufferSwitchTimeInfo carrying
// a QPC-derived system timestamp + the running sample position; else
// fall back to legacy bufferSwitch. directProcess = ASIOTrue asks the
// host to process synchronously inside the callback — which the bridge
// RELIES on (BridgePublishHalf reads the output half right after this
// returns).
// =====================================================================
void VirtualEndpointDriver::FireBufferSwitch(long idx) {
    if (m_use_time_info && m_callbacks.bufferSwitchTimeInfo) {
        ASIOTime t;
        memset(&t, 0, sizeof(t));
        LARGE_INTEGER pc, freq;
        QueryPerformanceCounter(&pc);
        QueryPerformanceFrequency(&freq);
        ULONG64 ns = (ULONG64)((double)pc.QuadPart * 1e9 / (double)freq.QuadPart);
        t.timeInfo.systemTime.lo     = (unsigned long)(ns & 0xFFFFFFFFu);
        t.timeInfo.systemTime.hi     = (unsigned long)((ns >> 32) & 0xFFFFFFFFu);
        LONG64 spos = m_sample_position;
        t.timeInfo.samplePosition.lo = (unsigned long)((ULONG64)spos & 0xFFFFFFFFu);
        t.timeInfo.samplePosition.hi = (unsigned long)(((ULONG64)spos >> 32) & 0xFFFFFFFFu);
        t.timeInfo.sampleRate        = m_sample_rate;
        t.timeInfo.speed             = 1.0;
        t.timeInfo.flags             = kSystemTimeValid | kSamplePositionValid
                                     | kSampleRateValid | kSpeedValid;
        m_callbacks.bufferSwitchTimeInfo(&t, idx, ASIOTrue);
    } else if (m_callbacks.bufferSwitch) {
        m_callbacks.bufferSwitch(idx, ASIOTrue);
    }
    m_sample_position += m_buffer_size;
}

// =====================================================================
// Audio bridge (phase-2 item 2) — samples across the process boundary.
//
// Producer: we publish every host-refilled output half into OUR shared
// ring. Consumer: we trail OUR SOURCE's ring with a private cursor and
// copy into our input halves. See emusbk_virtual.h for the ring rules
// (broadcast, private cursors, lap-resnap).
//
// Threading: both Publish and Fill run only on the cadence thread — the
// primary engine worker OR the silent timer, never both (supervisor
// guarantees mutual exclusion). Connect is called lazily from Fill on
// the same thread; Disconnect only runs after workers are joined
// (supervisor dirty path, stop(), dtor), so there is no concurrent use
// of m_src_view.
// =====================================================================

void VirtualEndpointDriver::BridgePublishHalf(long idx) {
    const long frames = m_buffer_size;
    int n_out = m_num_outputs;
    if (frames <= 0 || n_out <= 0 || !m_buffer_infos) return;
    if (!OwnsShared()) return;   // only the claim holder may publish
    // The table is by channelNum over the full count; an unopened channel
    // has NULL buffers and publishes as silence. n_out only gated above.
    const LONG* planes[EMU_VRING_CHANNELS];
    for (int ch = 0; ch < EMU_VRING_CHANNELS; ch++) {
        planes[ch] = (ch < kVirtualOutputChannels)
            ? (const LONG*)m_buffer_infos[ch].buffers[idx] : NULL;
    }
    EmuRingWritePlanarI32(m_shared, planes, (unsigned long)frames);
}

void VirtualEndpointDriver::BridgeConnectSource() {
    BridgeDisconnectSource();

    // Since phase C the mixer needs no special casing here: when the
    // MixerOut row holds our column, ResolveSourceVirtualName returns
    // the literal name "MixerOut" and the generic path below attaches
    // to the hub-published bus ring like any peer virtual's.
    wchar_t src[80];
    if (!ResolveSourceVirtualName(src, _countof(src))) return;

    char map_name[80];
    VirtualStateMapName(src, map_name, sizeof(map_name));
    HANDLE m = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
    if (!m) return;                        // source host not running yet
    EmuVirtualSharedState* v = (EmuVirtualSharedState*)MapViewOfFile(
        m, FILE_MAP_READ, 0, 0, sizeof(EmuVirtualSharedState));
    if (!v) { CloseHandle(m); return; }

    m_src_mapping = m;
    m_src_view    = v;
    // Start one cushion BEHIND the live edge, not at it. Starting at the
    // edge (occupancy 0) made every scheduling jitter an audible
    // underrun — the consumer chronically drained the ring to empty.
    // The cushion trades ~one producer period of latency for jitter
    // immunity. On a fresh (zeroed) mapping the cushioned region reads
    // as silence — harmless warm-up.
    m_src_rpos    = (unsigned long)v->ring_wpos - BridgeCushionFrames();

    // The source's PACE block, when the source is another virtual - the
    // hub's rings (the bus, a box's capture) have their own clocks and
    // follow nobody. Mapped now, claimed only while we run on a clock
    // (PacePublish). Failure only means the source keeps its own timer.
    if (_wcsicmp(src, L"MixerOut") != 0 && _wcsnicmp(src, L"hw_", 3) != 0 &&
        _wcsnicmp(src, L"agg_", 4) != 0) {
        char pace_name[80];
        EmuVirtualPaceMapNameA(src, pace_name, sizeof(pace_name));
        HANDLE pm = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                       0, sizeof(EmuVirtualPace), pace_name);
        if (pm) {
            EmuVirtualPace* p = (EmuVirtualPace*)MapViewOfFile(
                pm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(EmuVirtualPace));
            if (p) {
                InterlockedExchange(&p->struct_size, (LONG)sizeof(EmuVirtualPace));
                m_pace_mapping = pm;
                m_pace         = p;
                // The lockstep signal (auto-reset). Without it the producer
                // simply follows on its timer.
                char evt_name[80];
                EmuVirtualPaceEventNameA(src, evt_name, sizeof(evt_name));
                m_pace_event = CreateEventA(NULL, FALSE, FALSE, evt_name);
            } else {
                CloseHandle(pm);
            }
        }
    }
}

// Claim our source's pace block while we run on a clock, and publish how
// far we have read after every take. A claim held by a live consumer is
// left alone (the first one on a clock paces the producer); one whose beat
// has stopped is taken over. Off the clock we let go, so a clocked
// consumer can claim it.
void VirtualEndpointDriver::PacePublish(int clocked) {
    EmuVirtualPace* p = m_pace;
    if (!p) return;
    const LONG me  = (LONG)GetCurrentProcessId();
    const LONG now = (LONG)GetTickCount64();      // low 32 bits: compared mod 2^32
    const int mine = p->consumer_pid == me && p->consumer_cookie == m_instance_cookie;
    if (!clocked) {
        if (mine) PaceRelease();
        return;
    }
    if (!mine) {
        const LONG holder = p->consumer_pid;
        const int free_or_stale = holder == 0 ||
                                  (LONG)(now - p->beat_ms) > (LONG)EMU_VPACE_STALE_MS;
        if (!free_or_stale) return;
        if (InterlockedCompareExchange(&p->consumer_pid, me, holder) != holder) return;
        InterlockedExchange(&p->consumer_cookie, m_instance_cookie);
        // A consumer that died inside its write left the seqlock odd: even
        // it out, or every write of ours would read as stable mid-way.
        if (p->seq & 1) InterlockedIncrement(&p->seq);
    }
    // The cursor and its time as a pair, inside the seqlock: the producer
    // keeps a pair only when `seq` was even and did not move.
    {
        LARGE_INTEGER q, f;
        QueryPerformanceCounter(&q);
        QueryPerformanceFrequency(&f);
        const LONG t_us = (LONG)(ULONGLONG)((double)q.QuadPart * 1e6 / (double)f.QuadPart);
        InterlockedIncrement(&p->seq);                    // odd: writing
        InterlockedExchange(&p->rpos, (LONG)m_src_rpos);
        InterlockedExchange(&p->rtime_us, t_us);
        InterlockedIncrement(&p->seq);                    // even: done
    }
    {
        // THE LEVEL A FOLLOWING PRODUCER HOLDS: two of ITS blocks - the one
        // it just published and one more, because its host may render for
        // up to a whole period before publishing, the allowance real ASIO
        // hardware gives a host - plus EMU_VPACE_SLACK_MS for what is not
        // the host: the OS waking it late, and the box's takes landing in
        // USB-completion batches. Never above the cushion, which the gate
        // still resumes at after a starve.
        //
        // Measured 2026-11-02 at 48 kHz on a 0202 (asiohost, --jitter = the
        // host's render time): two blocks alone starved a 128-frame producer
        // under a 512-frame consumer 8 times a minute with 1 ms of render
        // jitter; 8 ms held at the edge, 10.7 ms with 2.7 ms to spare. Equal
        // blocks are unchanged - two blocks already IS the cushion, and it
        // held 256/256 at 75% render load. Where the consumer's block is the
        // larger, the cushion (two of the LARGER) held several producer
        // blocks too many: 1024 -> 544 frames there.
        LONG tgt = (LONG)BridgeCushionFrames();
        if (m_src_view) {
            const int pb = EmuReadBufferFrames(m_src_view->buffer_frames);
            const LONG slack = (LONG)((m_sample_rate > 0 ? m_sample_rate : 48000.0) *
                                      EMU_VPACE_SLACK_MS / 1000.0);
            if (pb > 0 && 2L * pb + slack < tgt) tgt = 2L * pb + slack;
        }
        InterlockedExchange(&p->target, tgt);
    }
    InterlockedExchange(&p->cblock, (LONG)m_buffer_size);
    // What we need ahead of the cursor before the next take: our block, or
    // the whole cushion while the gate is refilling after a starve - it
    // resumes only there, so a lockstepped producer filling to one block
    // would leave it waiting for good.
    //
    // Never under EMU_VPACE_LOCK_MIN_MS of audio, though: with a block that
    // short, one block of margin is less than the wake-up and USB timing
    // jitter, which is time, not blocks (measured 2026-11-06: 1 ms blocks,
    // 2.5 dropouts a minute; 2 ms blocks, none in two minutes).
    {
        const LONG floor_frames = (LONG)((m_sample_rate > 0 ? m_sample_rate : 48000.0) *
                                         EMU_VPACE_LOCK_MIN_MS / 1000.0);
        LONG need = (LONG)m_buffer_size;
        if (need < floor_frames) need = floor_frames;
        if (m_src_starved) need = (LONG)BridgeCushionFrames();
        InterlockedExchange(&p->need, need);
    }
    InterlockedExchange(&p->clocked, 1);
    InterlockedExchange(&p->beat_ms, now);
    // THE TAKE, signalled - last, once everything above is in place: a
    // producer in lockstep renders now.
    if (m_pace_event) SetEvent(m_pace_event);
}

void VirtualEndpointDriver::PaceRelease() {
    EmuVirtualPace* p = m_pace;
    if (!p) return;
    const LONG me = (LONG)GetCurrentProcessId();
    if (p->consumer_pid == me && p->consumer_cookie == m_instance_cookie) {
        InterlockedExchange(&p->clocked, 0);
        InterlockedExchange(&p->consumer_cookie, 0);
        InterlockedExchange(&p->consumer_pid, 0);
    }
}

// Member-aware jitter cushion, in OUR frames: two times the larger of
// our period and the PRODUCER's burst size (its published buffer_frames,
// converted to our rate when the producer runs at a different one).
// Sizing by the producer matters: a 512-frame-burst member against a
// bare 2×256 consumer cushion locks into deterministic skip/take limit
// cycles (measured ~50% audio loss). Clamped so cushion + its watermark
// headroom always fits the ring.
unsigned long VirtualEndpointDriver::CushionForView(
        const EmuVirtualSharedState* v, long v_rate) const {
    unsigned long frames = (unsigned long)(m_buffer_size > 0 ? m_buffer_size : 0);
    unsigned long base = frames;
    // The source's block is another process's claim: a burst outside
    // the driver's buffer limits, or a rate not in the table, reads as
    // unset and the cushion falls back to our own buffer.
    const int v_frames = v ? EmuReadBufferFrames(v->buffer_frames) : 0;
    v_rate = EmuReadRate((LONG)v_rate);
    if (v_frames > 0) {
        double burst = (double)v_frames;
        if (v_rate > 0 && (long)m_sample_rate > 0 &&
            v_rate != (long)m_sample_rate) {
            burst = burst * (double)m_sample_rate / (double)v_rate;
        }
        unsigned long b = (unsigned long)(burst + 0.5);
        if (b > base) base = b;
    }
    // Two bursts of headroom + long-term centering by the pace servo.
    unsigned long cushion = 2ul * base;
    unsigned long maxc = (EMU_VRING_FRAMES / 3 > frames)
                             ? (EMU_VRING_FRAMES / 3 - frames) : 0;
    if (cushion > maxc) cushion = maxc;
    return cushion;
}

unsigned long VirtualEndpointDriver::BridgeCushionFrames() const {
    return CushionForView(m_src_view, m_src_view ? m_src_view->sample_rate : 0);
}

void VirtualEndpointDriver::BridgeDisconnectSource() {
    // Let our source go back to its own timer before we stop reading it.
    PaceRelease();
    if (m_pace_event) {
        CloseHandle(m_pace_event);
        m_pace_event = NULL;
    }
    if (m_pace) {
        UnmapViewOfFile(m_pace);
        m_pace = NULL;
    }
    if (m_pace_mapping) {
        CloseHandle(m_pace_mapping);
        m_pace_mapping = NULL;
    }
    if (m_src_view) {
        UnmapViewOfFile((const void*)m_src_view);
        m_src_view = nullptr;
    }
    if (m_src_mapping) {
        CloseHandle(m_src_mapping);
        m_src_mapping = NULL;
    }
    m_src_rpos    = 0;
    m_src_retry   = 0;
    m_src_starved = 0;
    InterlockedExchange(&m_src_occupancy, -1);
}

void VirtualEndpointDriver::BridgeFillInputs(long idx, int clocked) {
    const long frames = m_buffer_size;
    const int  n_in   = m_num_inputs;
    if (frames <= 0 || n_in <= 0 || !m_input_infos) return;

    // Lazy (re)connect, rate-limited to ~1 attempt per 512 periods
    // (about 2.7 s at any rate, since the period scales with it) so a
    // source that starts later gets picked up without a watcher, while
    // the registry walk this costs stays rare on the cadence thread. It
    // was every 64 periods, a registry scan three times a second on the
    // audio path for every sourceless virtual (audit Phase 1).
    if (!m_src_view && ((m_src_retry++ & 511) == 0)) {
        BridgeConnectSource();
    }

    EmuVirtualSharedState* sv = m_src_view;

    // RATE-MISMATCH GUARD: if the source streams at a different rate
    // than we run at, deliver SILENCE, never its raw samples — copying
    // 48 k frames at a 44.1 k cadence records pitched audio the user
    // may not notice until too late (observed with a DAW, which keeps
    // its project rate even after our canSampleRate refusal + reset
    // request). The enforcement machinery (canSampleRate / snap /
    // kAsioResetRequest) still pushes the host toward the source rate;
    // this guard just makes the mismatched interim obviously wrong
    // (silent) instead of subtly wrong.
    // A rate not in the table reads as 0 here and so as a MISMATCH:
    // silence, the same answer a real mismatch gets.
    if (sv && sv->streaming && sv->sample_rate != 0 &&
        EmuReadRate(sv->sample_rate) != (int)m_sample_rate) {
        sv = nullptr;   // treat as "no source" for this fill: silence
    }

    long have = 0;
    unsigned long avail = 0;
    unsigned long occ_adjust = 0;
    if (sv) {
        const unsigned long w = (unsigned long)sv->ring_wpos;
        unsigned long cushion = BridgeCushionFrames();
        occ_adjust = (cushion > 2ul * (unsigned long)frames)
                         ? cushion - 2ul * (unsigned long)frames : 0;

        // High watermark: only occupancy beyond TWICE the cushion is a
        // true runaway (lap / restart / long stall) worth discarding.
        // The cushion is member-burst-aware, so legitimate post-burst
        // peaks never trip this (they used to, throwing audio away in a
        // repeating limit cycle with big-buffer producers).
        unsigned long dropped;
        avail = EmuRingBacklog(w, &m_src_rpos, cushion, &dropped);

        // Underrun with HYSTERESIS, resuming only at the FULL cushion;
        // the starve count is the 0 -> 1 edge only.
        const int gate = EmuRingGate(&m_src_starved, avail,
                                     (unsigned long)frames, cushion);
        if (gate < 0 && m_stats) InterlockedIncrement(&m_stats->consumer_starves);
        if (gate > 0) have = frames;
    }

    // By channelNum over the full count; an unopened channel is NULL.
    for (int ch = 0; ch < kVirtualInputChannels; ch++) {
        LONG* dst = (LONG*)m_input_infos[ch].buffers[idx];
        if (!dst) continue;
        EmuRingTakeChannelI32(sv, m_src_rpos, ch, dst, frames, have);
    }
    m_src_rpos += (unsigned long)have;
    // Post-consume occupancy for the pace controller, RE-CENTERED so the
    // servo's 2-period target keeps deeper member-aware cushions full
    // (-1 = no source, don't adapt).
    LONG occ = -1;
    if (sv) {
        unsigned long left = avail - (unsigned long)have;
        occ = (left > occ_adjust) ? (LONG)(left - occ_adjust) : 0;
    }
    InterlockedExchange(&m_src_occupancy, occ);
    // Our source may follow our clock - not while its rate is not ours
    // (sv was dropped above: silence), when there is nothing to follow.
    PacePublish(sv ? clocked : 0);
}

// =====================================================================
// Engine packet callback. Runs on the worker thread of the one routed
// engine, whose USB completions are this endpoint's clock: it consumes
// the current output half (m_engine_pos), and when the half is spent it
// fires bufferSwitch and flips m_buffer_idx.
//
// Returning non-zero from this callback breaks the engine out of its
// EngineRun loop — used as the stop signal.
// =====================================================================
int VirtualEndpointDriver::PacketCb(void* user, unsigned char* buf,
                                     unsigned long bytes,
                                     unsigned int frames) {
    VirtualEndpointDriver* self = (VirtualEndpointDriver*)user;

    if (self->m_engines_stop &&
        WaitForSingleObject(self->m_engines_stop, 0) == WAIT_OBJECT_0) {
        return 1;
    }

    const long buf_size = self->m_buffer_size;
    const long n_outs   = self->m_num_outputs;      // OPENED: gates the fill
    const long n_frame  = kVirtualOutputChannels;   // PACKED: the endpoint's stereo
    if (n_outs <= 0 || !self->m_buffer_infos || buf_size <= 0) {
        memset(buf, 0, bytes);
        return 0;
    }

    unsigned int rem = frames;
    unsigned char* dst = buf;
    const unsigned int sample_bytes = 3;
    // The frame is the DEVICE's, not the host's: a host that opened one
    // channel of a stereo endpoint still needs two per frame, the other
    // silent, or the device reads its mono stream as interleaved stereo -
    // and a four-channel stream needs four, the unchosen pair silent, or
    // every frame boundary is misaligned. `pair_off` is where the stereo
    // starts in the frame; -1 is a 3/4 route on a stream that opened
    // stereo, which plays silence rather than land on 1/2
    // (engine/emusbk_sink_layout.h). The bufferSwitch below still runs:
    // this callback is the host's clock either way.
    const int dev_ch   = (self->m_routed_out_ch == 4) ? 4 : 2;
    const int pair_off = EmuSinkPairByteOffset(
        dev_ch, (int)InterlockedCompareExchange(&self->m_routed_pair, 0, 0));
    const unsigned int frame_bytes  = (unsigned int)dev_ch * sample_bytes;

    // `frames` is what the engine asks us to fill; `bytes` is what the
    // packet can actually hold. They agree in normal operation, but the
    // packet is the hard limit — never write past it.
    if (frame_bytes == 0 || bytes == 0) { if (bytes) memset(buf, 0, bytes); return 0; }
    if ((unsigned long)rem > bytes / frame_bytes) {
        unsigned int fit = (unsigned int)(bytes / frame_bytes);
        memset(buf + (size_t)fit * frame_bytes, 0,
               bytes - (size_t)fit * frame_bytes);
        rem = fit;
    }

    long entry_idx = InterlockedCompareExchange(&self->m_buffer_idx, 0, 0);

    while (rem > 0) {
        long my_pos = self->m_engine_pos;
        long avail  = buf_size - my_pos;

        if (avail <= 0) {
            // This half is spent: tell the host to refill and flip the
            // half-index. Bridge order matters: the host READS input half
            // sw_idx and WRITES output half sw_idx inside bufferSwitch -
            // so fill inputs BEFORE the call, publish outputs AFTER it
            // returns.
            long sw_idx = self->m_buffer_idx;
            self->BridgeFillInputs(sw_idx, 1);     // the box's clock
            self->FireBufferSwitch(sw_idx);
            self->BridgePublishHalf(sw_idx);
            InterlockedExchange(&self->m_buffer_idx, 1 - sw_idx);
            self->m_engine_pos = 0;
            avail     = buf_size;
            entry_idx = InterlockedCompareExchange(&self->m_buffer_idx, 0, 0);
        }

        unsigned int take = (rem < (unsigned int)avail) ? rem : (unsigned int)avail;
        long iidx = entry_idx;

        // Pack ASIOSTInt32LSB → 24-bit packed LE per sample, onto the
        // chosen pair. The rest of the frame is zeroed first: the engine
        // reuses its buffer, so "not written" would be the last period.
        if (dev_ch != 2 || pair_off < 0) {
            memset(dst, 0, (size_t)take * frame_bytes);
        }
        if (pair_off >= 0) {
            for (unsigned int f = 0; f < take; f++) {
                for (long ch = 0; ch < n_frame; ch++) {
                    ASIOBufferInfo* bi = &self->m_buffer_infos[ch];
                    int32_t* src_ch = bi ? (int32_t*)bi->buffers[iidx] : NULL;
                    int32_t v = src_ch ? src_ch[self->m_engine_pos + f] : 0;
                    EmuPack24LE(dst + f * frame_bytes + (unsigned)pair_off + ch * sample_bytes,
                                (int)v);
                }
            }
        }

        self->m_engine_pos += (long)take;
        rem -= take;
        dst += (size_t)take * frame_bytes;
    }
    return 0;
}

// Engine worker - runs EngineRun for the one routed engine.
DWORD WINAPI VirtualEndpointDriver::WorkerProc(LPVOID arg) {
    VirtualEndpointDriver* self = (VirtualEndpointDriver*)arg;
    if (self && self->m_engine) {
        EngineRun(self->m_engine, EMUSBK_ENGINE_RUN_FOREVER);
    }
    return 0;
}

// Open the routed engine and its worker. Returns 1 when it is running,
// 0 when nothing is routed or the destination could not be opened.
int VirtualEndpointDriver::OpenRoutedEngines() {
    if (!ResolveRoutedHardware()) return 0;

    EmusbkEngineCfg cfg_template;
    memset(&cfg_template, 0, sizeof(cfg_template));
    int rate_id = 1;
    // Virtual endpoints are stereo (EMU_VRING_CHANNELS), and this path
    // packs their outputs straight to the device - onto the pair the
    // router's cell chose, in a four-channel stream when the box is set to
    // four channels (engine/emusbk_sink_layout.h). Stating the count lets
    // the engine reject an alt row that means something else on this
    // device - alt numbering is per-device, the table is not.
    cfg_template.expect_channels =
        VirtPickAltForRate(m_routed_pid, m_sample_rate, DeviceHubClaimed(m_routed_hash),
                           m_routed_es.poll_us == EMU_POLL_US_1,
                           m_routed_req_ch, &cfg_template.iface, &cfg_template.alt,
                           &rate_id, &m_play_1ms);
    cfg_template.rate_id        = rate_id;
    cfg_template.pkt_offset_adj = -1;
    // The box's URB depth - its aggregate's for a member - not a forced 8
    // (engine/emusbk_engine_settings.h).
    m_open_urbs = m_routed_es.urbs;
    cfg_template.urbs_in_flight = m_open_urbs;

    m_engine_pos = 0;
    m_engine = EngineOpenByPath(&cfg_template, m_routed_path,
                                &VirtualEndpointDriver::PacketCb, this);
    if (!m_engine) {
        // Routed destination unavailable. Name the common cause rather
        // than silently dropping it - a busy destination is almost always
        // the hub holding it, or another DAW.
        if (EngineLastOpenError() == ERROR_SHARING_VIOLATION) {
            strcpy_s(m_lastError,
                     "A routed hardware destination is busy (owned by the "
                     "emusbk Mixer or another application).");
        }
        return 0;
    }
    // What was OPENED lays out the frames, not what was asked for: above
    // 96 kHz a four-channel request comes back stereo. Set before the
    // worker starts, so the packet callback never sees it change.
    {
        EmusbkEngineInfo ei;
        memset(&ei, 0, sizeof(ei));
        EngineGetInfo(m_engine, &ei);
        m_routed_out_ch = (ei.channels == 4) ? 4 : 2;
    }
    InterlockedExchange(&m_routed_pair, EmuSinkPairFor(m_routed_req_ch, m_routed_key));
    PairSilentSay();
    EMU_DBG_PRINTF("[emusbk_virtual] %ls -> %ls: %d-channel stream, pair %s\n",
                   m_name_w, m_routed_key[0] ? m_routed_key : L"(aggregate)",
                   m_routed_out_ch,
                   InterlockedCompareExchange(&m_routed_pair, 0, 0) ? "3/4" : "1/2");
    DWORD tid = 0;
    m_worker = CreateThread(NULL, 0, &VirtualEndpointDriver::WorkerProc,
                            this, 0, &tid);
    if (!m_worker) {
        EngineClose(m_engine);
        m_engine = NULL;
        return 0;
    }

    // Say that we hold this device's iso pipe. The hardware driver and
    // the hub both publish this block; the direct virtual path did not,
    // so the panel showed the device Idle with a blank "In use by" while
    // it was streaming - and another app's failed open had nothing on
    // screen explaining why.
    m_dev_view = VirtDeviceClaim(m_routed_hash, (int)m_sample_rate,
                                 (int)m_buffer_size, &m_dev_map);

    // An aggregate plays as one device: its other members run too.
    OpenClockMembers();
    return 1;
}

// THE AGGREGATE'S OTHER MEMBERS, silent, for its clock: the same rate and
// a stereo alt, so the clock master streams at this rate whichever pair
// the cell chose, and a slave following it over S/PDIF stays locked. The
// same thing the hub does for `Mixer Out -> aggregate` and the bridge for
// its direct route. Every member but the one that plays gets a slot; one
// that is not connected, or will not open, waits on its retry timer
// (ServiceClockMembers) - the route plays meanwhile, only the sync it
// would carry is missing. Always called after an open, so the membership
// snapshot the supervisor compares against is this open's, aggregate or
// not.
void VirtualEndpointDriver::OpenClockMembers() {
    // A thread that outlived its join may still be reading a slot (ClockCb
    // reads its `stop`): this instance is leaked by then, and its slots
    // are never handed out again.
    if (m_threads_stuck) return;
    m_n_clk = 0;
    m_routed_agg_members[0] = L'\0';
    if (!m_routed_agg[0]) return;
    EmuAggregateReadMembersCsv(m_routed_agg, m_routed_agg_members,
                               _countof(m_routed_agg_members));
    wchar_t keys[EMU_AGG_MAX_PAIRS][32];
    const int nk = EmuAggregateReadMembers(m_routed_agg, keys, EMU_AGG_MAX_PAIRS);
    wchar_t playing[40];
    swprintf(playing, _countof(playing), EMUSBK_HW_KEY_FMT_W, m_routed_hash);
    for (int k = 0; k < nk && m_n_clk < EMUSBK_MAX_DESTINATIONS; k++) {
        if (_wcsicmp(keys[k], playing) == 0) continue;     // the member that plays
        ClockMember* c = &m_clk[m_n_clk++];
        memset(c, 0, sizeof(*c));
        wcsncpy_s(c->key, _countof(c->key), keys[k], _TRUNCATE);
        EmuClockRetryReset(&c->retry);
    }
    if (m_n_clk == 0) return;
    EmusbkDeviceInfo devs[16];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    for (int i = 0; i < m_n_clk; i++) TryOpenClockMember(&m_clk[i], devs, n);
}

// Open one clock-only member, or schedule its next try.
void VirtualEndpointDriver::TryOpenClockMember(ClockMember* c,
                                               const EmusbkDeviceInfo* devs, int n) {
    const unsigned long long now = EmuTickMs();
    for (int d = 0; d < n; d++) {
        const unsigned int hash = EmuFnv1aHashW(devs[d].instance_id);
        wchar_t hk[40];
        swprintf(hk, _countof(hk), EMUSBK_HW_KEY_FMT_W, hash);
        if (_wcsicmp(hk, c->key) != 0) continue;

        EmusbkEngineCfg ccfg;
        memset(&ccfg, 0, sizeof(ccfg));
        int rid = 1, c1ms = 0;
        // The aggregate's settings, as the member that plays opened with
        // (m_routed_es is the aggregate's on this route).
        ccfg.expect_channels =
            VirtPickAltForRate(devs[d].pid, m_sample_rate, DeviceHubClaimed(hash),
                               m_routed_es.poll_us == EMU_POLL_US_1, 2,
                               &ccfg.iface, &ccfg.alt, &rid, &c1ms);
        ccfg.rate_id        = rid;
        ccfg.pkt_offset_adj = -1;
        ccfg.urbs_in_flight = m_routed_es.urbs;
        InterlockedExchange(&c->stop, 0);
        EmusbkEngine* ce = EngineOpenByPath(&ccfg, devs[d].interface_path,
                                            &VirtualEndpointDriver::ClockCb, c);
        if (ce) {
            // Before the thread exists, so it never sees a half-made slot.
            c->eng = ce;
            DWORD ctid = 0;
            c->thread = CreateThread(NULL, 0, &VirtualEndpointDriver::ClockThreadProc,
                                     c, 0, &ctid);
            if (!c->thread) {
                EngineClose(ce);
                c->eng = NULL;
            }
        }
        if (c->eng) {
            c->hash   = hash;
            c->pid    = devs[d].pid;
            c->one_ms = c1ms;
            c->view   = VirtDeviceClaim(hash, (int)m_sample_rate, (int)m_buffer_size,
                                        &c->map);
            EmuClockRetryOpened(&c->retry, now);
            EMU_DBG_PRINTF("[emusbk_virtual] %ls: %ls member %ls running silent "
                           "for the clock\n", m_name_w, m_routed_agg, c->key);
        } else {
            if (EngineLastOpenError() == ERROR_SHARING_VIOLATION) {
                EmuClockRetryBusy(&c->retry, now);     // held by another owner: not a fault
            } else {
                EmuClockRetryFailed(&c->retry, now);
            }
            EMU_DBG_PRINTF("[emusbk_virtual] %ls: %ls member %ls did not open "
                           "(err=%lu) - no clock from it; again in %u ms\n",
                           m_name_w, m_routed_agg, c->key,
                           (unsigned long)EngineLastOpenError(),
                           (unsigned)(c->retry.retry_at - now));
        }
        return;
    }
    EmuClockRetryFailed(&c->retry, now);
    EMU_DBG_PRINTF("[emusbk_virtual] %ls: %ls member %ls is not connected; "
                   "looking again in %u ms\n", m_name_w, m_routed_agg, c->key,
                   c->retry.wait_ms);
}

// Stop one clock-only member and give its device back. Its own stop flag,
// so the member that plays is not touched. Bounded join, result checked:
// a thread that does not exit keeps its engine (and its slot, which
// ClockCb reads) leaked, and the instance with it (m_threads_stuck).
void VirtualEndpointDriver::CloseClockMember(ClockMember* c) {
    InterlockedExchange(&c->stop, 1);
    if (c->thread) {
        const DWORD wr = WaitForSingleObject(c->thread, 5000);
        if (wr == WAIT_TIMEOUT || wr == WAIT_FAILED) {
            c->eng = NULL;                // engine deliberately leaked
            InterlockedExchange(&m_threads_stuck, 1);
            EMU_DBG("[emusbk_virtual] a clock member's worker did not exit; "
                    "leaking its engine\n");
        } else {
            CloseHandle(c->thread);
        }
        c->thread = NULL;
    }
    if (c->eng) {
        EngineClose(c->eng);
        c->eng = NULL;
    }
    VirtDeviceRelease(&c->view, &c->map);
}

// Once a supervisor tick, while the route plays. A clock-only member whose
// engine ended (unplugged, pipeline dead) is closed alone and waits on its
// retry timer (engine/emusbk_clock_retry.h); one the hub has started or
// stopped capturing on is re-opened at once with the playback alt form the
// contract now wants (the 0204 at a fractional rate), the duplex rule the
// member that plays follows; one that is due is tried again.
void VirtualEndpointDriver::ServiceClockMembers() {
    if (m_threads_stuck || m_n_clk == 0) return;
    const unsigned long long now = EmuTickMs();
    int want_open = 0;
    for (int i = 0; i < m_n_clk; i++) {
        ClockMember* c = &m_clk[i];
        if (c->eng) {
            const int lost  = EngineDeviceLost(c->eng) ||
                              (c->thread && WaitForSingleObject(c->thread, 0) == WAIT_OBJECT_0);
            // With the aggregate's poll, as it opened (TryOpenClockMember):
            // a constant 0 here would call every member on a 1 ms setting
            // moved, and re-open it every tick.
            const int moved = !lost &&
                              EmuPlaybackPrefer1ms(c->pid, (int)m_sample_rate,
                                                   m_routed_es.poll_us == EMU_POLL_US_1,
                                                   DeviceHubClaimed(c->hash)) != c->one_ms;
            if (lost || moved) {
                EMU_DBG_PRINTF("[emusbk_virtual] %ls: %ls member %ls %s\n",
                               m_name_w, m_routed_agg, c->key,
                               lost ? "ended; closing it alone"
                                    : "duplex changed; re-opening it");
                CloseClockMember(c);
                if (m_threads_stuck) return;
                if (lost) EmuClockRetryFailed(&c->retry, now);
                else      c->retry.retry_at = now;     // not a fault: due at once
            }
        }
        if (!c->eng && EmuClockRetryDue(&c->retry, now)) want_open = 1;
    }
    if (!want_open) return;
    EmusbkDeviceInfo devs[16];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    for (int i = 0; i < m_n_clk; i++) {
        ClockMember* c = &m_clk[i];
        if (!c->eng && EmuClockRetryDue(&c->retry, now)) TryOpenClockMember(c, devs, n);
    }
}

// A route whose 3/4 its stream does not carry plays silence (PacketCb,
// EmuSinkPairByteOffset; owner, 2026-10-24) - and says why in a tray notice
// naming the host's program (EmuSinkPairSilentText, EmuHostNoticeW), ONCE,
// as it enters that state: at the open, or when the watcher moves its pair
// to 3/4. Never on the audio thread.
void VirtualEndpointDriver::PairSilentSay() {
    const int silent = EmuSinkPairByteOffset(
        m_routed_out_ch, (int)InterlockedCompareExchange(&m_routed_pair, 0, 0)) < 0;
    if (silent && !m_pair_silent_said && m_routed_key[0]) {
        wchar_t text[200];
        EmuSinkPairSilentText((int)m_sample_rate, text, _countof(text));
        EmuHostNoticeW(EMU_HOST_NOTICE_LIMITED, m_routed_key, text);
    }
    m_pair_silent_said = silent;
}

// A clock-only member's packets: silence, until its own stop - set by
// CloseClockMember, alone or for the whole route.
int VirtualEndpointDriver::ClockCb(void* user, unsigned char* buf,
                                    unsigned long bytes, unsigned int frames) {
    ClockMember* c = (ClockMember*)user;
    (void)frames;
    if (InterlockedCompareExchange(&c->stop, 0, 0)) return 1;
    memset(buf, 0, bytes);
    return 0;
}

DWORD WINAPI VirtualEndpointDriver::ClockThreadProc(LPVOID arg) {
    ClockMember* c = (ClockMember*)arg;
    if (c && c->eng) EngineRun(c->eng, EMUSBK_ENGINE_RUN_FOREVER);
    return 0;
}

// Stop and dispose all routed engines + their workers (and the silent
// timer if it's running). Safe to call when nothing is active (no-op).
void VirtualEndpointDriver::CloseRoutedEngines() {
    // Signal to engine workers + silent timer that this open/close
    // cycle is ending. m_engines_stop is SCOPED to a single cycle —
    // it is reset at the end of this function so the next OpenRouted-
    // Engines starts with a clean unsignaled state. Crucially we do
    // NOT touch m_global_stop, which would terminate the route-watch
    // and supervisor threads (they observe global_stop only).
    if (m_engines_stop) SetEvent(m_engines_stop);
    // Join all workers (5 s timeout each — should be near-instant
    // since PacketCb returns 1 on first stop-event poll).
    // Never TerminateThread a worker: it is inside EngineRun with
    // overlapped I/O in flight, so killing it strands the CRT heap/stdio
    // locks (the host's next malloc deadlocks) and leaves the kernel
    // writing into buffers EngineClose is about to free. On timeout, leak
    // the thread AND its engine instead.
    if (m_worker) {
        DWORD wr = WaitForSingleObject(m_worker, 5000);
        if (wr == WAIT_TIMEOUT || wr == WAIT_FAILED) {
            m_worker = NULL;              // handle deliberately leaked
            m_engine = NULL;              // engine deliberately leaked
            // PacketCb dereferences `this` on every URB, so the object
            // must outlive the process too, not just the engine.
            InterlockedExchange(&m_threads_stuck, 1);
            EMU_DBG("[emusbk_virtual] the worker did not exit; leaking its engine\n");
        } else {
            CloseHandle(m_worker);
            m_worker = NULL;
        }
    }
    // The aggregate's clock-only members, on the same terms (each on its
    // own stop flag; see CloseClockMember).
    for (int i = 0; i < m_n_clk; i++) CloseClockMember(&m_clk[i]);
    m_n_clk = 0;
    m_routed_agg_members[0] = L'\0';
    if (m_silent_thread) {
        if (WaitForSingleObject(m_silent_thread, 5000) == WAIT_OBJECT_0) {
            CloseHandle(m_silent_thread);
        } else {
            // It is inside FireBufferSwitch -> the host's callback, and it
            // dereferences `this` every tick. Handle deliberately leaked.
            InterlockedExchange(&m_threads_stuck, 1);
        }
        m_silent_thread = NULL;
    }
    if (m_engine) {
        EngineClose(m_engine);
        m_engine = NULL;
    }
    // Drop the "in use" claim alongside the engine that earned it.
    VirtDeviceRelease(&m_dev_view, &m_dev_map);
    if (m_engines_stop) ResetEvent(m_engines_stop);
    m_n_routed = 0;
    m_pair_silent_said = 0;      // a reopen says it again (PairSilentSay)
}

// Silent-ticking thread — used when m_n_routed == 0 (virtual exists in
// a DAW but isn't routed to any hardware). Without this, the host's
// bufferSwitch callback chain stalls and hosts (DAWs, ASIO hosts) decide
// "the driver hung" and stop playback. With it, the DAW happily writes
// audio into our buffers; we just don't consume it. User flips a
// matrix checkbox → route-watch fires dirty → supervisor tears us
// down and opens real engines.
// Wait `us` microseconds on the high-resolution timer, or for `stop`.
// 1 = stop was signalled. Under a microsecond: no wait, only a look at
// stop. Without the timer (it failed to open): whole milliseconds, at least
// one - the wait this loop had before, as a fallback.
static int VirtWaitStopUs(HANDLE stop, EmuPreciseTimer* pt, double us) {
    if (us < 1.0) return stop && WaitForSingleObject(stop, 0) == WAIT_OBJECT_0;
    if (pt && pt->h && stop) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(us * 10.0);        // relative, 100 ns units
        if (SetWaitableTimer(pt->h, &due, 0, NULL, NULL, FALSE)) {
            HANDLE hs[2] = { stop, pt->h };          // stop first: it wins a tie
            return WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0;
        }
    }
    DWORD ms = (DWORD)(us / 1000.0 + 0.5);
    if (ms < 1) ms = 1;
    if (!stop) { Sleep(ms); return 0; }
    return WaitForSingleObject(stop, ms) == WAIT_OBJECT_0;
}

DWORD WINAPI VirtualEndpointDriver::SilentTimerProc(LPVOID arg) {
    VirtualEndpointDriver* self = (VirtualEndpointDriver*)arg;
    if (!self) return 0;

    // Exact period in ms = buffer_size / sample_rate × 1000. Waiting a
    // ROUNDED whole-ms period every tick ran the clock wrong by up to
    // ~7% (256 @ 48 kHz = 5.333 ms rounded to 5 ms) — enough to drain
    // any bridge cushion in a dozen periods. The ticks are scheduled on an
    // exact deadline grid instead, and each wait is to the next deadline,
    // in microseconds (VirtWaitStopUs), so the LONG-RUN rate is exact and
    // only per-tick jitter remains — which the bridge cushion absorbs.
    // The floor is a guard against a nonsense buffer, not a limit: the
    // smallest a Vasio accepts is EMU_VBUF_MS_MIN.
    double period_exact = (double)self->m_buffer_size * 1000.0 /
                          (self->m_sample_rate > 0 ? self->m_sample_rate : 48000.0);
    if (period_exact < 0.5) period_exact = 0.5;

    // ABSOLUTE-DEADLINE pacing. Waiting a full period AFTER the host
    // callback returns adds the host's render time to every period — a
    // live synth (an ASIO host) that spends 2-4 ms of a 5-11 ms period
    // rendering then produces 10-40% slow at ANY buffer size, starving
    // every routed destination (the measured click storms). Scheduling
    // against QPC deadlines makes the long-run tick rate exact as long
    // as the host renders inside the period budget.
    LARGE_INTEGER qpf, qpc;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qpc);
    double ms_per_tick = 1000.0 / (double)qpf.QuadPart;
    double next_ms = (double)qpc.QuadPart * ms_per_tick;

    // 1 ms scheduler resolution while this pacing thread lives — without
    // it, short waits quantize to the default ~15.6 ms system tick.
    timeBeginPeriod(1);
    // This thread IS the audio clock for a sourceless/pure-virtual
    // endpoint — schedule it like one. Normal priority showed multi-ms
    // preemption stalls that punched through the bridge cushion.
    // Pro Audio, not merely TIME_CRITICAL. This thread IS the clock,
    // so it wants the real-time band (base ~24) rather than the top
    // of the normal one (15), where it is only equal to every other
    // time-critical thread on the machine. Same call the URB submit
    // loop and the bridge pumps use.
    HANDLE mmcss = EmusbkAudioThreadJoin();
    // THE WAIT, NOT THE SCHEDULE. This thread runs inside the HOST's
    // process, and Windows 11 stops honouring the 1 ms tick requested
    // above once that process's window is covered or minimized - which
    // for a DAW playing only through ASIO is inaudible as far as Windows
    // knows. Measured 2026-09-16: the moment the host's window was
    // hidden, this timer fired once per 15.6 ms tick and the endpoint ran
    // at 0.37x, the host's own callbacks with it. The precise timer is not
    // throttled; the resolution request stays for the fallback path.
    EmuPreciseTimer pt;
    EmuPreciseTimerOpen(&pt);

    // FOLLOW THE CONSUMER (EmuVirtualPace, engine/emusbk_contract.h). A
    // virtual on a clock that reads our ring claims our pace block and
    // publishes how far it has read; while it does, this timer holds the
    // ring at its cushion instead of running on the PC's clock, so the
    // whole chain (Vasio1 -> Vasio2 -> box) runs on the box's crystal.
    // The block is the consumer's to create: opened read-only here, lazily,
    // about once a second until it exists.
    //
    // Measured on a 0202 (2026-11-02): free-running, a Vasio1 -> Vasio2 ->
    // box chain drifted ~9 ppm (the ring walking 0.45 frames a second
    // towards a glitch); following, its level held flat for minutes, in a
    // three-Vasio chain too.
    HANDLE                pace_map = NULL;
    const EmuVirtualPace* pace     = NULL;
    DWORD                 pace_try = 0;
    int                   following = 0;
    double                f_est     = 0.0;   // the ring ahead of the consumer, now, smoothed
    HANDLE                pace_evt  = NULL;  // the consumer's take signal (lockstep)
    DWORD                 evt_try   = 0;

    while (true) {
        if (!pace && self->m_name_w[0] &&
            (DWORD)GetTickCount64() - pace_try >= 1000) {
            pace_try = (DWORD)GetTickCount64();
            char pn[80];
            EmuVirtualPaceMapNameA(self->m_name_w, pn, sizeof(pn));
            pace_map = OpenFileMappingA(FILE_MAP_READ, FALSE, pn);
            if (pace_map) {
                pace = (const EmuVirtualPace*)MapViewOfFile(
                    pace_map, FILE_MAP_READ, 0, 0, sizeof(EmuVirtualPace));
                if (!pace) { CloseHandle(pace_map); pace_map = NULL; }
            }
        }
        // Is a consumer on a clock following us now? Only our OWN published
        // ring can be followed - a second instance that does not hold the
        // stream claim publishes nothing. Plain reads: the view is
        // read-only (an Interlocked op on it would fault).
        LONG f_target = 0;
        int  follow_now = 0;
        if (pace && self->m_shared != &self->m_shared_fallback && self->OwnsShared()) {
            const LONG beat = pace->beat_ms;
            f_target = pace->target;
            if (pace->consumer_pid != 0 && pace->clocked && f_target > 0 &&
                (LONG)((LONG)GetTickCount64() - beat) <= (LONG)EMU_VPACE_STALE_MS) {
                // The consumer's cursor and the time it got there, as a
                // pair (the seqlock); a torn pair keeps the last estimate.
                const LONG s1 = pace->seq;
                const LONG rp = pace->rpos;
                const LONG rt = pace->rtime_us;
                const LONG s2 = pace->seq;
                const LONG w  = self->m_shared->ring_wpos;
                // SIGNED: a consumer that resnapped, or a ring rebuilt, is
                // far off in either direction - not something to steer by.
                const LONG raw = (LONG)((unsigned long)w - (unsigned long)rp);
                follow_now = raw > -(LONG)(EMU_VRING_FRAMES / 2) &&
                             raw <  (LONG)(EMU_VRING_FRAMES / 2);
                if (follow_now && !(s1 & 1) && s1 == s2) {
                    // WHERE THE CONSUMER IS NOW, not where its last block
                    // left it: the cursor moves in whole blocks, and steering
                    // by that alone left the phase free inside one. Elapsed
                    // time at our rate - the same rate, the source rule
                    // holds it - up to one of its blocks: a take that is
                    // late reads as "due", never as a runaway.
                    LARGE_INTEGER q;
                    QueryPerformanceCounter(&q);
                    const LONG now_us = (LONG)(ULONGLONG)((double)q.QuadPart * 1e6 /
                                                          (double)qpf.QuadPart);
                    double el = (double)(LONG)(now_us - rt) *
                                (self->m_sample_rate > 0 ? self->m_sample_rate : 48000.0) / 1e6;
                    const LONG cb = pace->cblock;
                    const double el_max = (double)(cb > 0 ? cb : f_target);
                    if (el < 0.0) el = 0.0;
                    if (el > el_max) el = el_max;
                    const double occ_now = (double)raw - el;
                    // Smoothed: a box's takes land in USB-completion
                    // batches, a millisecond or two of jitter that is noise
                    // to this loop, not clock. ~20 ticks.
                    f_est = following ? f_est + 0.05 * (occ_now - f_est) : occ_now;
                } else if (follow_now && !following) {
                    f_est = (double)raw;          // no pair yet: start from the cursor
                }
            }
        }
        if (follow_now != following) {
            EMU_DBG_PRINTF("[emusbk_virtual] %ls %s its consumer's clock\n",
                           self->m_name_w, follow_now ? "follows" : "no longer follows");
            following = follow_now;
        }

        // LOCKSTEP (owner, 2026-11-02). Following a consumer whose block is
        // at least ours, render on its TAKE instead of on our timer: the
        // block it needs next is made in the period the take just freed, so
        // the ring holds one consumer block - the floor, the one buffer real
        // ASIO hardware costs - instead of the timer's two producer blocks
        // plus slack (10.4 -> ~5.3 ms at 256 / 48 kHz). The rule this sets
        // is the hardware's: our host must render within one period.
        //
        // A producer whose block is LARGER than the consumer's keeps the
        // timer: a take would ask it for a fraction of a block. A take that
        // does not come (the consumer late, stopped, or refilling) times out
        // into one tick of the timer below, so the host never stalls.
        if (pace && !pace_evt && (DWORD)GetTickCount64() - evt_try >= 1000) {
            evt_try = (DWORD)GetTickCount64();
            char en[80];
            EmuVirtualPaceEventNameA(self->m_name_w, en, sizeof(en));
            pace_evt = OpenEventA(SYNCHRONIZE, FALSE, en);
        }
        const LONG cblk = pace ? pace->cblock : 0;
        if (following && pace_evt && self->m_buffer_size > 0 &&
            cblk >= (LONG)self->m_buffer_size) {
            const double rate = self->m_sample_rate > 0 ? self->m_sample_rate : 48000.0;
            // Two of the consumer's periods, at least 5 ms: one late take is
            // jitter, two is a consumer that has stopped taking.
            DWORD tmo = (DWORD)(2000.0 * (double)cblk / rate + 0.5);
            if (tmo < 5) tmo = 5;
            HANDLE ws[2] = { self->m_engines_stop, pace_evt };
            const DWORD wr = WaitForMultipleObjects(2, ws, FALSE, tmo);
            if (wr == WAIT_OBJECT_0) break;
            if (wr == WAIT_OBJECT_0 + 1) {
                // Fill to what it needs before its next take (its block, or
                // its cushion while refilling). Bounded: a long refill is
                // finished on the next signals rather than in one burst.
                for (int n = 0; n < 16; n++) {
                    const LONG s1 = pace->seq;
                    const LONG rp = pace->rpos;
                    const LONG nd = pace->need;
                    const LONG s2 = pace->seq;
                    if ((s1 & 1) || s1 != s2) continue;      // mid-write: read again
                    const LONG ahead = (LONG)((unsigned long)self->m_shared->ring_wpos -
                                              (unsigned long)rp);
                    if (ahead >= nd || ahead < -(LONG)(EMU_VRING_FRAMES / 2)) break;
                    long sw_idx = self->m_buffer_idx;
                    self->BridgeFillInputs(sw_idx, 1);
                    self->FireBufferSwitch(sw_idx);
                    self->BridgePublishHalf(sw_idx);
                    InterlockedExchange(&self->m_buffer_idx, 1 - sw_idx);
                }
                // The timer's grid restarts here, should the takes stop.
                QueryPerformanceCounter(&qpc);
                next_ms = (double)qpc.QuadPart * ms_per_tick;
                continue;
            }
            // Timed out: one tick on the timer below.
        }

        // Pace controller (consumer role only): our wall-clock tick rate
        // and the source's never match exactly (wait overhead, different
        // clocks), so a fixed cushion just drains or overfills in a slow
        // sawtooth of skip/resnap events. Nudge the period by up to ±2%
        // proportional to the ring-occupancy error so our long-run
        // consumption rate LOCKS to the producer's — a minimal software
        // PLL. Producers / sourceless endpoints (-1) run unadjusted.
        //
        // FOLLOWING, the same controller in the producer's role takes its
        // place - one controller per timer: the error is OUR ring ahead of
        // the consumer's cursor against its cushion, and overfull means the
        // consumer's clock is slower than ours, so the tick slows.
        double period = period_exact;
        LONG occ = following ? -1 : self->m_src_occupancy;
        if (following) {
            double err = (f_est - (double)f_target) / (double)f_target;
            if (err > 1.0)  err = 1.0;
            if (err < -1.0) err = -1.0;
            period *= 1.0 + 0.02 * err;       // overfull → tick slower
        }
        if (occ >= 0) {
            double cushion = (double)self->BridgeCushionFrames();
            if (cushion > 0) {
                double err = ((double)occ - cushion) / cushion;   // + = overfull
                if (err > 1.0)  err = 1.0;
                if (err < -1.0) err = -1.0;
                period *= 1.0 - 0.02 * err;   // overfull → tick faster
            }
        }
        next_ms += period;
        QueryPerformanceCounter(&qpc);
        double now_ms = (double)qpc.QuadPart * ms_per_tick;
        double delta  = next_ms - now_ms;
        if (delta < 0.0) {
            // We're behind (host rendered longer than a period, or a
            // scheduler stall). Ordinary lateness is CAUGHT UP: fire now
            // and leave next_ms on the ideal grid, so the long-run rate
            // stays exact. Re-anchoring to `now` on every late wake
            // handed each miss to the media clock, and the endpoint ran
            // slow by the sum of them. Only a real stall re-anchors,
            // because catching up on 100 ms would burst that many
            // callbacks at the host at once.
            if (-delta > EMUSBK_PACER_REBASE_MS) next_ms = now_ms;
            delta = 0.0;
        }
        // THE WAIT IN MICROSECONDS (2026-11-06). It was rounded to whole
        // milliseconds and never less than one - late or not - so every tick
        // cost the host's render PLUS at least a millisecond: a 1 ms period
        // ran at 0.77x real time (measured), and only 2 ms and up averaged
        // out. The timer takes 100 ns units, and a tick that is already late
        // fires at once: the catch-up above is bounded (a stall past
        // EMUSBK_PACER_REBASE_MS re-anchors), so this cannot spin. The
        // handle is re-read every round, as before.
        if (VirtWaitStopUs(self->m_engines_stop, &pt, delta * 1000.0)) break;
        // Time-slice elapsed — fire bufferSwitch on the current idx
        // (DAW refills it), then flip for next cycle. Same double-
        // buffer cadence the engine path drives. This is also the
        // bridge cadence for a purely-virtual endpoint: pull our
        // source's audio into the input half before the host reads it,
        // publish the host's fresh output half after the call returns.
        long sw_idx = self->m_buffer_idx;
        // Following a clock, we are on it too: a source of ours may follow
        // us in turn (a chain).
        self->BridgeFillInputs(sw_idx, following);
        self->FireBufferSwitch(sw_idx);
        self->BridgePublishHalf(sw_idx);
        InterlockedExchange(&self->m_buffer_idx, 1 - sw_idx);
    }
    if (pace_evt) CloseHandle(pace_evt);
    if (pace) UnmapViewOfFile((LPCVOID)pace);
    if (pace_map) CloseHandle(pace_map);
    EmuPreciseTimerClose(&pt);
    EmusbkAudioThreadLeave(mmcss);
    timeEndPeriod(1);
    return 0;
}

// =====================================================================
// Live-routing watcher.
//
// Calls RegNotifyChangeKeyValue on HKCU\Software\emusbk\Routing\
// <our-name>\ with REG_NOTIFY_CHANGE_LAST_SET. When ANY value under
// that key changes, signals m_route_dirty_event so the supervisor
// thread can tear down + re-open engines per the new routing.
// =====================================================================
DWORD WINAPI VirtualEndpointDriver::RouteWatchProc(LPVOID arg) {
    VirtualEndpointDriver* self = (VirtualEndpointDriver*)arg;

    wchar_t key[200];
    swprintf(key, _countof(key),
             EMUSBK_REG_ROUTING_W L"\\%s", self->m_name_w);

    while (true) {
        if (self->m_global_stop &&
            WaitForSingleObject(self->m_global_stop, 0) == WAIT_OBJECT_0) {
            break;
        }

        HKEY h = NULL;
        // KEY_NOTIFY required for RegNotifyChangeKeyValue.
        // Auto-create the key if absent so the watch installs even
        // on a fresh virtual that hasn't had any cells clicked yet.
        LONG rc = RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL,
                                  REG_OPTION_NON_VOLATILE, KEY_NOTIFY,
                                  NULL, &h, NULL);
        if (rc != ERROR_SUCCESS) {
            // Wait briefly and retry — never busy-loop on error. Without
            // a stop event (the check above allows it) plain Sleep.
            if (!self->m_global_stop) { Sleep(1000); continue; }
            if (WaitForSingleObject(self->m_global_stop, 1000) == WAIT_OBJECT_0)
                break;
            continue;
        }

        HANDLE notify_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!notify_evt) { RegCloseKey(h); break; }

        rc = RegNotifyChangeKeyValue(h, FALSE,
                                      REG_NOTIFY_CHANGE_LAST_SET,
                                      notify_evt, TRUE);
        if (rc != ERROR_SUCCESS) {
            CloseHandle(notify_evt);
            RegCloseKey(h);
            if (!self->m_global_stop) { Sleep(1000); continue; }
            if (WaitForSingleObject(self->m_global_stop, 1000) == WAIT_OBJECT_0)
                break;
            continue;
        }

        HANDLE waits[2] = { self->m_global_stop, notify_evt };
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        CloseHandle(notify_evt);
        RegCloseKey(h);

        if (wr == WAIT_OBJECT_0) break;     // stop signal
        // Otherwise: routing changed. Signal supervisor to re-route.
        SetEvent(self->m_route_dirty_event);
    }
    return 0;
}

// =====================================================================
// Audio supervisor — owns engine lifecycle.
//
// On entry: opens engines per current routing.
// Loop: wait for stop OR dirty.
//   stop:  close engines, exit.
//   dirty: close engines, reopen per new routing, loop.
// =====================================================================
DWORD WINAPI VirtualEndpointDriver::SupervisorProc(LPVOID arg) {
    VirtualEndpointDriver* self = (VirtualEndpointDriver*)arg;

    // Open the routed OUT engines, or the silent timer when there are
    // none. (Capture is not opened here: the hub owns one engine per
    // device and we consume its ring like any other source.) —
    // it never counts as a cadence source, so a capture-only virtual
    // still runs the timer.
    if (self->OpenRoutedEngines() == 0) {
        DWORD tid = 0;
        self->m_silent_thread = CreateThread(NULL, 0,
            &VirtualEndpointDriver::SilentTimerProc, self, 0, &tid);
    }

    HANDLE waits[2] = { self->m_global_stop, self->m_route_dirty_event };
    int retry_backoff = 0;   // ticks to wait before re-attempting a busy open
    int logged_no_route = 0; // "nothing to open" already reported
    while (true) {
        // 500 ms timeout doubles as the clocking poll: shared-memory rate
        // changes on our SOURCE virtual don't fire any event, so we check
        // them on a slow tick.
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 500);
        if (wr == WAIT_OBJECT_0) break;        // global stop — driver shutting down
        if (wr == WAIT_TIMEOUT) {
            // Clocking rule: destination follows source. If our source's
            // live rate differs from what we're running at, ask the host
            // to re-init (once per mismatch episode — the latch) — its
            // re-init lands in canSampleRate, which only accepts the
            // source's rate. One notification path (reset request, same
            // as the hardware driver's rate-change handling) rather than
            // sampleRateDidChange + reset, to avoid double re-inits.
            // Has this endpoint been deleted (or renamed) out from under
            // its host?
            //
            // Nothing else notices. The routing cleanup and the ASIO
            // re-registration happen in the panel, but a host that
            // already HAS the driver open keeps running: buffer switches
            // keep firing, meters keep moving, and it is publishing into
            // a ring nothing reads. Measured 2026-08-16 — a tone host
            // carried on for minutes after its endpoint was deleted,
            // never told. A hardware device does the right thing here
            // (EngineDeviceLost -> kAsioResetRequest); a virtual did not.
            //
            // Compare the NAME, not just presence: a slot reused for a
            // different endpoint means we are gone just as surely as an
            // empty one.
            {
                wchar_t mine[80] = L"";
                const int have = ReadVirtualSlotName(self->m_slot_idx, mine,
                                                     _countof(mine));
                if (!have || _wcsicmp(mine, self->m_name_w) != 0) {
                    if (!InterlockedExchange(&self->m_gone_reset_fired, 1) &&
                        self->m_callbacks.asioMessage) {
                        self->m_callbacks.asioMessage(kAsioResetRequest, 0,
                                                      NULL, NULL);
                    }
                } else {
                    InterlockedExchange(&self->m_gone_reset_fired, 0);
                }
            }

            // ITS BUFFER SETTING CHANGED in the panel since the host built
            // its buffers: ask the host to rebuild them - it re-reads the
            // preferred size, which is how a host with no buffer setting of
            // its own takes one at all. Once per change (the latch is cleared when the host
            // rebuilds, createBuffers).
            {
                unsigned long ms = 0;
                int force = 0;
                self->ReadEndpointSettings(&ms, &force);
                if ((ms != self->m_ep_ms || force != self->m_ep_force) &&
                    !InterlockedExchange(&self->m_bufset_reset_fired, 1) &&
                    self->m_callbacks.asioMessage) {
                    EMU_DBG_PRINTF("[emusbk_virtual] %ls buffer setting changed "
                                   "(%lu ms, force %d): RESET REQUEST\n",
                                   self->m_name_w, ms, force);
                    self->m_callbacks.asioMessage(kAsioResetRequest, 0, NULL, NULL);
                }
            }

            // A DIRECT source only, matching canSampleRate. Firing a
            // reset because the bus rate moved would drag a member off
            // a rate it is now allowed to keep - the mixer converts it.
            long src_rate = self->ReadSourceRate();
            if (src_rate != 0 && src_rate != (long)self->m_sample_rate) {
                if (!InterlockedExchange(&self->m_rate_reset_fired, 1) &&
                    self->m_callbacks.asioMessage) {
                    EMU_DBG_PRINTF("[emusbk_virtual] %ls RESET REQUEST:"
                                   " running %ld, source now %ld\n",
                                   self->m_name_w,
                                   (long)self->m_sample_rate, src_rate);
                    self->m_callbacks.asioMessage(kAsioResetRequest, 0,
                                                  NULL, NULL);
                }
            } else {
                InterlockedExchange(&self->m_rate_reset_fired, 0);
            }
            // Input-source liveness: OUR source assignment lives under
            // OTHER rows' keys (Routing\<R>\vin_<us>, including the
            // MixerOut row since phase C), which our RouteWatch key
            // can't see. Re-resolve and fire the dirty cycle when the
            // assignment changes; the first poll only records (the
            // m_sup_src_have == -1 sentinel), so startup doesn't tear
            // down a freshly opened cycle for nothing. Membership
            // changes inside the mixer are the HUB's business now — the
            // bus ring stays our source regardless.
            {
                wchar_t src[80] = L"";
                int have = self->ResolveSourceVirtualName(src, _countof(src));
                if (self->m_sup_src_have >= 0 &&
                    (have != self->m_sup_src_have ||
                     (have && _wcsicmp(src, self->m_sup_src_name) != 0))) {
                    SetEvent(self->m_route_dirty_event);
                }
                self->m_sup_src_have = have;
                wcsncpy_s(self->m_sup_src_name,
                          _countof(self->m_sup_src_name), src, _TRUNCATE);
            }

            // A ROUTED DEVICE THAT VANISHED leaves its engine object
            // sitting in m_engine, so the retry below - gated on
            // open_n == 0 - could never fire and the endpoint froze
            // for good. When a virtual drives hardware directly, that
            // device's URB completions ARE its clock, so losing it
            // stops bufferSwitch altogether: measured on a 0204
            // (2026-08-20), the ring's write cursor stopped dead and
            // never resumed, through a replug, while the shared state
            // still claimed streaming=1.
            //
            // EngineDeviceLost has existed the whole time; nothing
            // here called it. Closing the dead engines hands the case
            // to the retry, which already knows how to re-open.
            {
                const int lost = (self->m_engine &&
                                  EngineDeviceLost(self->m_engine)) ? 1 : 0;
                if (lost) {
                    EMU_DBG_PRINTF("[emusbk_virtual] %ls routed device "
                                   "lost; closing engines\n",
                                   self->m_name_w);
                    self->CloseRoutedEngines();
                    // The host must keep getting callbacks while the
                    // device is away, or it sits frozen rather than
                    // running silent - and a frozen DAW looks like
                    // OUR crash, not a missing cable.
                    DWORD tid = 0;
                    self->m_silent_thread = CreateThread(NULL, 0,
                        &VirtualEndpointDriver::SilentTimerProc,
                        self, 0, &tid);
                    retry_backoff = 0;   // try to re-open at once
                }
            }

            // A ROUTE THAT HAS STOPPED RESOLVING must give the device
            // back, and the case that matters is an aggregate whose
            // endpoint a host has just claimed.
            //
            // The kernel claim is per interface: if this virtual keeps
            // driving the clock master, the aggregate's own destination
            // is refused it, and the DAW that just opened the aggregate
            // gets silence on that pair with nothing to explain it. The
            // hub does this on a supervisor thread where teardown is
            // cheap; here it rides the same 500 ms poll the lost-device
            // check above uses, and hands over to the retry below - which
            // re-opens by itself once the host lets go.
            {
                if (self->m_engine) {
                    // Snapshot BEFORE re-resolving: ResolveRoutedHardware
                    // overwrites m_routed_path, which is what the open
                    // engine was opened from.
                    wchar_t had[260];
                    wcsncpy_s(had, _countof(had), self->m_routed_path, _TRUNCATE);
                    // ResolveRoutedHardware re-reads the box's channel mode
                    // too; the engine was opened for the one before.
                    const int had_req_ch = self->m_routed_req_ch;
                    const int n_now = self->ResolveRoutedHardware();
                    const int gone = (n_now == 0) ||
                                     (_wcsicmp(had, self->m_routed_path) != 0);
                    // THE PAIR switches live: same stream, other bytes.
                    if (!gone) {
                        InterlockedExchange(&self->m_routed_pair,
                            EmuSinkPairFor(self->m_routed_req_ch, self->m_routed_key));
                        self->PairSilentSay();
                    }
                    // THE CHANNEL MODE does not: a two- and a four-channel
                    // stream are different alts, so it takes the hand-over
                    // below, the same one a duplex change takes.
                    const int layout_moved = !gone && self->m_routed_req_ch != had_req_ch;
                    // DUPLEX APPEARED OR WENT: the hub started or
                    // stopped capturing on the box this route plays,
                    // and the contract's rule wants the other playback
                    // alt form (the 0204 at a fractional rate). Same
                    // hand-over as a moved route: close, and the retry
                    // below re-opens with the form the box needs now.
                    // THE ENGINE SETTINGS (the box's page, or its
                    // aggregate's) moving the poll or the URB depth: the
                    // same hand-over, as the box's own Apply restarts it.
                    const int form_now = EmuPlaybackPrefer1ms(self->m_routed_pid,
                                                              (int)self->m_sample_rate,
                                                              self->m_routed_es.poll_us == EMU_POLL_US_1,
                                                              DeviceHubClaimed(self->m_routed_hash));
                    const int urbs_moved = !gone && self->m_routed_es.urbs != self->m_open_urbs;
                    if (!gone && (form_now != self->m_play_1ms || layout_moved || urbs_moved)) {
                        EMU_DBG_PRINTF("[emusbk_virtual] %ls routed box: %s; "
                                       "re-opening (%d channels, %s playback alt, %d URBs)\n",
                                       self->m_name_w,
                                       layout_moved ? "channel mode changed"
                                       : urbs_moved ? "URB depth changed"
                                                    : "alt form changed",
                                       self->m_routed_req_ch, form_now ? "1 ms" : "0.5 ms",
                                       self->m_routed_es.urbs);
                        self->CloseRoutedEngines();
                        // Callbacks keep flowing meanwhile, as on every
                        // other close here: a frozen host looks like our
                        // crash rather than a half-second re-open.
                        DWORD tid3 = 0;
                        self->m_silent_thread = CreateThread(NULL, 0,
                            &VirtualEndpointDriver::SilentTimerProc,
                            self, 0, &tid3);
                        retry_backoff = 0;
                    }
                    if (gone) {
                        EMU_DBG_PRINTF("[emusbk_virtual] %ls route no longer "
                                       "resolves; releasing device(s)\n",
                                       self->m_name_w);
                        self->CloseRoutedEngines();
                        // The host keeps getting callbacks meanwhile, or
                        // it freezes and looks like our crash rather than
                        // a route that moved.
                        DWORD tid2 = 0;
                        self->m_silent_thread = CreateThread(NULL, 0,
                            &VirtualEndpointDriver::SilentTimerProc,
                            self, 0, &tid2);
                        retry_backoff = 0;
                    }
                    // AN AGGREGATE PLAYS AS ONE DEVICE (OpenClockMembers).
                    // Its membership changed, or the route stopped or
                    // started going through one: the same hand-over again,
                    // and the retry below re-opens the members that are
                    // there. A clock-only member that ended or wants the
                    // other alt form is handled ALONE, the member that
                    // plays left running (ServiceClockMembers).
                    if (!gone && self->m_engine) {
                        wchar_t members_now[512];
                        members_now[0] = L'\0';
                        if (self->m_routed_agg[0]) {
                            EmuAggregateReadMembersCsv(self->m_routed_agg, members_now,
                                                       _countof(members_now));
                        }
                        const int agg_moved =
                            _wcsicmp(members_now, self->m_routed_agg_members) != 0;
                        if (agg_moved) {
                            EMU_DBG_PRINTF("[emusbk_virtual] %ls aggregate route: "
                                           "members changed; re-opening\n",
                                           self->m_name_w);
                            self->CloseRoutedEngines();
                            DWORD tid4 = 0;
                            self->m_silent_thread = CreateThread(NULL, 0,
                                &VirtualEndpointDriver::SilentTimerProc,
                                self, 0, &tid4);
                            retry_backoff = 0;
                        } else {
                            self->ServiceClockMembers();
                        }
                    }
                }
            }

            // Retry an open that lost the race for the device.
            //
            // Ticking "Vasio -> device" evicts Mixer Out from that column
            // in the SAME click, but the two live in different processes:
            // this virtual sees its own routing row change immediately and
            // opens 50 ms later, while the hub only notices on its next
            // 500 ms supervisor tick and then tears down a pump with a
            // worker join. The device is therefore still claimed when we
            // try — structurally, not occasionally.
            //
            // The dirty path opens exactly ONCE, so that lost race used to
            // be permanent: silence until the routing changed again. It is
            // also why the reverse direction always worked — the hub
            // retries its own open every tick, so whoever it raced against
            // eventually let go. This gives the virtual the same
            // self-healing property, and covers a destination busy for any
            // other reason too (another DAW exiting, a replug).
            // NO FORCED SECOND OPEN after a device comes back. The first
            // open after an arrival could succeed, run and be SILENT -
            // and this side hit it harder than the hub did (measured
            // 2026-08-20, this retry opened the 0204 230 ms BEFORE the
            // hub had even enumerated it). It is gone because
            // the ENGINE now detects and repairs it
// (emusbk_engine.c, THE SILENT OPEN): an OUT URB that completes with
// status 0 and moves ZERO BYTES means the iso chain is scheduled into
// USB frames that have already passed, which is what this silence
// actually is. Eight of those in a row triggers RESET_PIPE to re-base
// the chain, and if that does not take, an alt cycle - the same
// transition a reopen performs on the device, minus the reopen.
//
// The blind restart cost ~53 ms of silence every time it ran (measured
// 2026-08-23), needed or not. The repair costs ~8 ms and only runs when
// the fault is present.

            if (retry_backoff > 0) {
                retry_backoff--;
            } else {
                const int open_n = self->m_engine ? 1 : 0;
                const int n_routed = self->ResolveRoutedHardware();
                // ONCE per dry spell, not every tick. A virtual with no
                // hardware route at all - which is most of them, most of
                // the time - would otherwise print this twice a second
                // forever and bury everything else in the capture.
                if (open_n == 0 && n_routed <= 0) {
                    if (!logged_no_route) {
                        logged_no_route = 1;
                        EMU_DBG_PRINTF("[emusbk_virtual] %ls retry: no "
                                       "routed device resolves yet\n",
                                       self->m_name_w);
                    }
                } else {
                    logged_no_route = 0;
                }
                if (open_n == 0 && n_routed > 0) {
                    EMU_DBG_PRINTF("[emusbk_virtual] %ls retry: "
                                   "re-opening %d routed device(s)\n",
                                   self->m_name_w, n_routed);
                    // Same order as the dirty path: the silent ticker has
                    // to stop BEFORE engines start, or the host gets two
                    // cadence sources firing bufferSwitch at once.
                    self->CloseRoutedEngines();
                    const int n_open = self->OpenRoutedEngines();
                    EMU_DBG_PRINTF("[emusbk_virtual] %ls retry: opened "
                                   "%d\n", self->m_name_w, n_open);
                    if (n_open == 0) {
                        // Still busy. Back off ~2 s, the same pacing the
                        // hub uses, rather than stopping and restarting
                        // the silent ticker every 500 ms.
                        retry_backoff = 3;
                        DWORD tid = 0;
                        self->m_silent_thread = CreateThread(NULL, 0,
                            &VirtualEndpointDriver::SilentTimerProc,
                            self, 0, &tid);
                    }
                }
            }
            continue;
        }
        // Routing changed — tear down and reopen. Workers are joined by
        // CloseRoutedEngines, so dropping the cached bridge source here
        // is race-free; the next BridgeFillInputs reconnects to whatever
        // the matrix now says our source is.
        ResetEvent(self->m_route_dirty_event);
        self->CloseRoutedEngines();
        self->BridgeDisconnectSource();
        // Brief pause so the kernel pipe-claim drops cleanly before
        // the next SET_INTERFACE re-acquires it.
        Sleep(50);
        if (self->OpenRoutedEngines() == 0) {
            // No routes after the change — fall back to silent ticker
            // so the host doesn't see callbacks stall.
            DWORD tid = 0;
            self->m_silent_thread = CreateThread(NULL, 0,
                &VirtualEndpointDriver::SilentTimerProc, self, 0, &tid);
        }
    }
    self->CloseRoutedEngines();
    return 0;
}

// =====================================================================
// IASIO start / stop.
// =====================================================================

ASIOError VirtualEndpointDriver::start() {
    if (!m_initialized)     return ASE_NotPresent;
    if (!m_buffers_created) return ASE_NotPresent;
    if (m_streaming)        return ASE_OK;
    if (m_threads_stuck) {
        // A previous session left threads running (see m_threads_stuck);
        // they still own the cadence and the stream claim.
        strcpy_s(m_lastError, "previous session's threads never exited");
        return ASE_NotPresent;
    }

    // ---- Single-streamer claim (mirrors the hardware kernel pipe-claim).
    // Exactly one driver INSTANCE may stream a given virtual: some ASIO
    // hosts instantiate the driver a second time for their settings
    // panel, and without this claim both instances published into the
    // same ring, corrupting the stream (measured as a click storm the
    // whole-period consumer turned into 256-frame holes).
    {
        LONG mypid = (LONG)GetCurrentProcessId();
        LONG prev  = InterlockedCompareExchange(&m_shared->owner_pid, mypid, 0);
        bool owned = false;
        if (prev == 0) {
            owned = true;
        } else if (prev == mypid) {
            // Same process: it's ours only if the cookie matches —
            // otherwise a SIBLING instance in this process streams.
            owned = (m_shared->owner_cookie == m_instance_cookie);
        } else {
            // Foreign pid: take over only if that process is gone
            // (crashed host / kill — don't let a stale claim brick the
            // virtual forever).
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                   FALSE, (DWORD)prev);
            DWORD ec = 0;
            bool alive = (h && GetExitCodeProcess(h, &ec) && ec == STILL_ACTIVE);
            if (h) CloseHandle(h);
            if (!alive &&
                InterlockedCompareExchange(&m_shared->owner_pid,
                                           mypid, prev) == prev) {
                owned = true;
            }
        }
        if (!owned) {
            // The program by name: a pid means nothing to a person.
            char prog[96];
            EmuPidProgramName((DWORD)m_shared->owner_pid, prog, sizeof(prog));
            snprintf(m_lastError, sizeof(m_lastError),
                     "%s is already in use by %s.", m_name_a, prog);
            // Built by the class factory alone, so always a host's open.
            EmuHostNotice(EMU_HOST_NOTICE_REFUSED, m_name_w, m_lastError);
            return ASE_NotPresent;
        }
        InterlockedExchange(&m_shared->owner_cookie, m_instance_cookie);
    }

    InterlockedExchange(&m_buffer_idx, 0);
    InterlockedExchange(&m_rate_reset_fired, 0);   // fresh mismatch latch per session
    m_engine_pos = 0;

    // Two stop events with different scopes — see field comments.
    m_engines_stop      = CreateEventW(NULL, TRUE, FALSE, NULL);
    m_global_stop       = CreateEventW(NULL, TRUE, FALSE, NULL);
    m_route_dirty_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!m_engines_stop || !m_global_stop || !m_route_dirty_event) {
        if (m_engines_stop)      { CloseHandle(m_engines_stop);      m_engines_stop = NULL; }
        if (m_global_stop)       { CloseHandle(m_global_stop);       m_global_stop = NULL; }
        if (m_route_dirty_event) { CloseHandle(m_route_dirty_event); m_route_dirty_event = NULL; }
        strcpy_s(m_lastError, "CreateEvent failed");
        InterlockedExchange(&m_shared->owner_cookie, 0);   // release the claim
        InterlockedExchange(&m_shared->owner_pid, 0);
        return ASE_NotPresent;
    }

    // Pre-fill both halves so engines have data on the first iso URB.
    // Bridge participates from the very first period: inputs pulled
    // before each host call, fresh outputs published after. Sample
    // position restarts at zero each session (FireBufferSwitch advances
    // it per fired half).
    m_sample_position = 0;
    if (m_callbacks.bufferSwitch || m_callbacks.bufferSwitchTimeInfo) {
        // Not on any clock yet: the pre-fill paces nobody.
        InterlockedExchange(&m_buffer_idx, 0);
        BridgeFillInputs(0, 0);
        FireBufferSwitch(0);
        BridgePublishHalf(0);
        InterlockedExchange(&m_buffer_idx, 1);
        BridgeFillInputs(1, 0);
        FireBufferSwitch(1);
        BridgePublishHalf(1);
        InterlockedExchange(&m_buffer_idx, 0);
    }

    DWORD tid = 0;
    m_supervisor_thread = CreateThread(NULL, 0,
        &VirtualEndpointDriver::SupervisorProc, this, 0, &tid);
    if (!m_supervisor_thread) {
        CloseHandle(m_engines_stop);      m_engines_stop = NULL;
        CloseHandle(m_global_stop);       m_global_stop = NULL;
        CloseHandle(m_route_dirty_event); m_route_dirty_event = NULL;
        strcpy_s(m_lastError, "Supervisor thread spawn failed");
        InterlockedExchange(&m_shared->owner_cookie, 0);   // release the claim
        InterlockedExchange(&m_shared->owner_pid, 0);
        return ASE_NotPresent;
    }
    m_route_watch_thread = CreateThread(NULL, 0,
        &VirtualEndpointDriver::RouteWatchProc, this, 0, &tid);
    // Watch-thread failure is non-fatal — audio still works without
    // live routing updates. Just log to lastError.
    if (!m_route_watch_thread) {
        strcpy_s(m_lastError, "Route-watch thread spawn failed (non-fatal)");
    }

    m_streaming = true;
    // Publish live state: rate too, in case the host never called
    // setSampleRate and we're streaming at the constructor default.
    // (We hold the stream claim here — owner_pid/cookie set above.)
    EmuRingPublishOwner(m_shared, (LONG)m_sample_rate, (LONG)m_buffer_size);
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::stop() {
    if (!m_streaming) return ASE_OK;

    // Global stop signal — kills route-watch and supervisor. The
    // supervisor in turn calls CloseRoutedEngines which sets
    // m_engines_stop to bail any active engine workers / silent timer.
    if (m_global_stop) SetEvent(m_global_stop);

    // These joins are bounded, so their RESULT matters. The supervisor
    // waits on m_global_stop + m_route_dirty_event and the workers/silent
    // timer wait on m_engines_stop; closing any of those while a thread is
    // still waiting hands it a dangling handle that Windows is free to
    // recycle under it. And every one of those threads dereferences `this`.
    if (m_route_watch_thread) {
        if (WaitForSingleObject(m_route_watch_thread, 5000) == WAIT_OBJECT_0) {
            CloseHandle(m_route_watch_thread);
        } else {
            InterlockedExchange(&m_threads_stuck, 1);
        }
        m_route_watch_thread = NULL;
    }
    if (m_supervisor_thread) {
        if (WaitForSingleObject(m_supervisor_thread, 10000) == WAIT_OBJECT_0) {
            CloseHandle(m_supervisor_thread);
        } else {
            InterlockedExchange(&m_threads_stuck, 1);
        }
        m_supervisor_thread = NULL;
    }

    if (m_threads_stuck) {
        // Leave every event open and the bridge source mapped — a live
        // thread is still using them. Drop the stream claim so the leaked
        // cadence stops publishing audio into the ring (OwnsShared() gates
        // BridgePublishHalf), then get out without freeing anything.
        m_streaming = false;
        if (OwnsShared()) {
            InterlockedExchange(&m_shared->owner_cookie, 0);
            EmuRingReleaseOwner(m_shared);
        }
        return ASE_OK;
    }

    if (m_engines_stop)      { CloseHandle(m_engines_stop);      m_engines_stop = NULL; }
    if (m_global_stop)       { CloseHandle(m_global_stop);       m_global_stop = NULL; }
    if (m_route_dirty_event) { CloseHandle(m_route_dirty_event); m_route_dirty_event = NULL; }
    m_streaming = false;
    // All cadence threads are joined above — safe to drop the cached
    // bridge source; a future start() reconnects lazily.
    BridgeDisconnectSource();
    // Release the stream claim + live flags ONLY if we hold them — a
    // sibling instance's stop() must never clobber the active streamer.
    // sample_rate stays as LAST KNOWN either way (routed destinations
    // still want the source's rate between sessions).
    if (OwnsShared()) {
        InterlockedExchange(&m_shared->owner_cookie, 0);
        EmuRingReleaseOwner(m_shared);
    }
    return ASE_OK;
}

// =====================================================================
// IASIO — non-streaming
// =====================================================================

ASIOError VirtualEndpointDriver::controlPanel() {
    // ITS OWN SETTINGS PAGE (owner, 2026-11-02) - the panel's, as a box's
    // button opens its page (EmuAskPanelToOpen) - and back at once. It
    // used to show the panel's Router tab: a virtual had no settings, and
    // that left the host's settings button pointing at the wrong thing.
    // OK even if the panel could not be reached: hosts that gate a
    // "Control Panel" button on this call must not show an error for a
    // working driver, and this endpoint was never anything but OK here.
    (void)EmuAskPanelToOpen(EMUSBK_PANEL_OPEN_ENDPOINT, m_name_w);
    return ASE_OK;
}

ASIOError VirtualEndpointDriver::future(long /*selector*/, void* /*opt*/) {
    return ASE_NotPresent;
}

ASIOError VirtualEndpointDriver::outputReady() {
    return ASE_OK;
}
