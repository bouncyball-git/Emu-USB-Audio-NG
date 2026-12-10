// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_aggregate.cpp — AggregateEndpointDriver implementation.
//
// See emusbk_aggregate.h for what this class is and is not. In one
// line: it is a PRODUCER of one stereo ring per member pair, and the
// routing hub plays each ring to its device with the multi-destination
// consumer that already exists.
//
// windows.h before the project headers, same reason as the virtual TU.
#include <windows.h>

#include "emusbk_aggregate.h"
#include "../../hub/emusbk_ring_io.h"
#include "../../engine/emusbk_engine_settings.h"   // the aggregate's URB depth and poll
#include "../../engine/emusbk_engine.h"    // EmusbkAudioThreadJoin/Leave
#include "../../hub/emusbk_box_status_block.h"   // a member's External rate (rule 7)
#include "../../engine/emusbk_devname.h"   // its ASIO entry's name
#include "emusbk_panel_request.h"           // controlPanel(): its page opens in the panel

#include <new>
#include <stddef.h>
#include <wchar.h>
#include <stdio.h>
#include <string.h>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winmm.lib")

extern LONG g_dll_object_count;

extern "C" const GUID CLSID_EmuVirtualSlot[];
extern const int      kEmuVirtualSlotCount;

// Same defaults the virtual and hardware entries advertise, so a host
// needs no special case for this kind of endpoint.
static const long           kAggDefaultBufferFrames = 256;
static const ASIOSampleRate kAggDefaultSampleRate   = 48000.0;
// The largest host buffer. The smallest and the step are a box's - one URB,
// 1 ms (EmuBufferGranFrames) - because the aggregate is a box to its host
// and its page offers what a box's offers (owner, 2026-10-27: a 48-frame
// setting fell under the old flat 64 and the host was handed 256).
static const long           kAggBufferMax           = 8192;
// How long the pacer waits for the clock master's next transfer before it
// falls back on its timer (EmuAggClock). Transfers come every millisecond;
// twenty without one is a master that has stopped, not a late wake.
static const DWORD          kAggClockTimeoutMs      = 20;

// =====================================================================
// Shared naming + membership — used by BOTH sides of the ring.
// =====================================================================

// The resolvers themselves are the shared library's
// (windows/shared/emusbk_aggregate_cfg.cpp), linked by the hub service and
// its bridge agents directly; they are no longer exported (2026-10-31).

// (Is a host HOLDING an aggregate's endpoint - EmuAggregateHeldByHost - is
// the shared library's too. The control panel's Router calls it there; the
// DLL's export of it went with suite split 5b-3.)

// The readers behind it - members, master, pairs, ring names, sync
// state, owner - are the shared library's
// (windows/shared/emusbk_aggregate_cfg.cpp): the hub reads them too.

// (An aggregate's latency as its page shows it - EmuAggregateLatency - is
// the shared library's since suite split 5b-1, one rule with the Devices
// row's: hub/emusbk_aggregate_cfg.h.)

// =====================================================================
// Construction / destruction
// =====================================================================

AggregateEndpointDriver::AggregateEndpointDriver(int slot_idx,
                                                 const wchar_t* name)
    : m_refCount(1)
    , m_slot_idx(slot_idx)
    , m_initialized(false)
    , m_buffers_created(false)
    , m_streaming(false)
    , m_buffer_size(0)
    , m_sample_rate(kAggDefaultSampleRate)
    , m_n_pairs(0)
    , m_num_outputs(0)
    , m_num_inputs(0)
    , m_buffer_infos(nullptr)
    , m_input_infos(nullptr)
    , m_buffer_storage(nullptr)
    , m_use_time_info(false)
    , m_sample_position(0)
    , m_buffer_idx(0)
    , m_threads_stuck(0)
    , m_stop_evt(NULL)
    , m_pace_thread(NULL)
    , m_clk_map(NULL)
    , m_clk(nullptr)
    , m_clk_evt(NULL)
    , m_watch_thread(NULL)
    , m_reset_fired(0)
    , m_seen_buf_reg(0)
    , m_seen_rate_reg(0)
    , m_ext_raw_hz(0)
    , m_ext_since_ms(0)
    , m_ext_reset_fired(0)
    // The clock master is unset until the first membership read; -1 is
    // "software", which the read compares against before it assigns
    // (audit H11: it used to compare an uninitialised int).
    , m_master_pair(-1)
    , m_depth_ema(0.0)
{
    m_name_w[0]    = L'\0';
    m_name_a[0]    = '\0';
    m_lastError[0] = '\0';
    memset(&m_callbacks, 0, sizeof(m_callbacks));
    memset(m_member_keys, 0, sizeof(m_member_keys));
    memset(m_pair_map,    0, sizeof(m_pair_map));
    memset(m_pair_view,   0, sizeof(m_pair_view));
    memset(m_open_event,  0, sizeof(m_open_event));
    memset(m_pair_fallback, 0, sizeof(m_pair_fallback));
    memset(m_stats_map, 0, sizeof(m_stats_map));
    memset(m_stats,     0, sizeof(m_stats));
    memset(m_cap_map,  0, sizeof(m_cap_map));
    memset(m_cap_view, 0, sizeof(m_cap_view));
    memset(m_cap_rpos, 0, sizeof(m_cap_rpos));
    memset(m_cap_dry,  0, sizeof(m_cap_dry));
    memset(m_cap_placed, 0, sizeof(m_cap_placed));
    memset(m_cap_conn_w, 0, sizeof(m_cap_conn_w));
    m_cap_wait_since = 0;
    m_cap_count_wait = 0;
    m_cap_session_ms = 0;
    m_cap_direct     = 0;
    m_cap_off        = 0;
    m_cap_align_since = 0;
    memset(m_cap_align_off, 0, sizeof(m_cap_align_off));
    memset(m_cap_k, 0, sizeof(m_cap_k));
    memset(m_cap_k_ok, 0, sizeof(m_cap_k_ok));
    m_fire_hw    = 0;
    m_fire_count = 0;
    m_trk_since  = 0;
    m_trk_n      = 0;
    m_cap_trim_pending = 0;
    memset(m_cap_trim_sum, 0, sizeof(m_cap_trim_sum));
    memset(m_cap_trim_n,   0, sizeof(m_cap_trim_n));
    memset(m_lat_pid, 0, sizeof(m_lat_pid));
    for (int p = 0; p < EMU_AGG_MAX_PAIRS; p++) m_lat_cal[p] = EMU_LATENCY_CAL_NONE;
    m_lat_rate       = 0;
    m_lat_alts       = 0;
    m_pace_on_age    = -1;
    m_cap_retry   = 0;
    m_cap_starved = 0;
    m_realign_seen  = 0;
    m_realign_known = 0;
    {
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        m_instance_cookie = (LONG)(qpc.LowPart ^ (ULONG_PTR)this);
        if (m_instance_cookie == 0) m_instance_cookie = 1;
    }

    if (name && name[0]) {
        wcsncpy_s(m_name_w, _countof(m_name_w), name, _TRUNCATE);
    } else {
        swprintf_s(m_name_w, _countof(m_name_w),
                   L"Aggregate #%d (emusbk)", slot_idx);
    }
    WideCharToMultiByte(CP_ACP, 0, m_name_w, -1,
                        m_name_a, (int)sizeof(m_name_a), NULL, NULL);
    m_name_a[sizeof(m_name_a) - 1] = '\0';

    m_n_pairs = EmuAggregateReadMembers(m_name_w, m_member_keys,
                                        EMU_AGG_MAX_PAIRS);
    // An aggregate with no readable membership still opens, as ONE pair.
    //
    // The alternative - refusing to construct - turns a missing HKCU
    // record into "the driver failed to load", which is the least
    // informative message a DAW can show. A silent stereo endpoint is
    // recoverable: the panel shows the aggregate has no members and the
    // user fixes it there.
    if (m_n_pairs <= 0) m_n_pairs = 1;

    // WHICH PAIR IS THE MASTER. Resolved here because the member list is
    // in hand; the hub resolves the same thing by the same rule
    // (EmuAggregateClockMaster), so they cannot disagree: a master in
    // hardware mode at the session's rate (whatever is locked this instant;
    // a member without the clock is muted), -1 (the software clock)
    // otherwise.
    m_depth_ema = 0.0;
    ResolveMaster();

    InterlockedIncrement(&g_dll_object_count);
    SetupSharedState();
}

AggregateEndpointDriver::~AggregateEndpointDriver() {
    stop();
    disposeBuffers();
    CaptureDisconnect();
    StatsClose();
    if (!m_threads_stuck) ClockClose();   // the pacer reads it
    TeardownSharedState();
    InterlockedDecrement(&g_dll_object_count);
}

// =====================================================================
// Cross-process state — one block per pair.
// =====================================================================

void AggregateEndpointDriver::SetupSharedState() {
    for (int i = 0; i < m_n_pairs; i++) {
        wchar_t ring[80];
        EmuAggregateRingNameW(m_name_w, i, ring, _countof(ring));

        char map_name[80];
        EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));
        m_pair_map[i] = CreateFileMappingA(
            INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
            0, sizeof(EmuVirtualSharedState), map_name);
        if (m_pair_map[i]) {
            m_pair_view[i] = (EmuVirtualSharedState*)MapViewOfFile(
                m_pair_map[i], FILE_MAP_ALL_ACCESS, 0, 0,
                sizeof(EmuVirtualSharedState));
        }
        // Never NULL: the fallback keeps every write site free of null
        // checks, exactly as the virtual's does. State simply is not
        // visible cross-process when the mapping could not be made.
        if (!m_pair_view[i]) m_pair_view[i] = &m_pair_fallback[i];

        char evt_name[80];
        EmuVirtualOpenEventNameA(ring, evt_name, sizeof(evt_name));
        m_open_event[i] = CreateEventA(NULL, TRUE, FALSE, evt_name);

        InterlockedCompareExchange(&m_pair_view[i]->open_pid,
                                   (LONG)GetCurrentProcessId(), 0);
    }
}

void AggregateEndpointDriver::TeardownSharedState() {
    for (int i = 0; i < EMU_AGG_MAX_PAIRS; i++) {
        if (m_pair_view[i]) {
            InterlockedCompareExchange(&m_pair_view[i]->open_pid, 0,
                                       (LONG)GetCurrentProcessId());
        }
        if (m_open_event[i]) { CloseHandle(m_open_event[i]); m_open_event[i] = NULL; }
        if (m_pair_view[i] && m_pair_view[i] != &m_pair_fallback[i]) {
            UnmapViewOfFile(m_pair_view[i]);
        }
        m_pair_view[i] = NULL;
        if (m_pair_map[i]) { CloseHandle(m_pair_map[i]); m_pair_map[i] = NULL; }
    }
}

// The claim lives on pair 0 and covers the whole endpoint — see the
// field comment in the header.
bool AggregateEndpointDriver::OwnsShared() const {
    const EmuVirtualSharedState* s = m_pair_view[0];
    return s && s->owner_pid == (LONG)GetCurrentProcessId()
             && s->owner_cookie == m_instance_cookie;
}

bool AggregateEndpointDriver::MayWriteShared() const {
    const EmuVirtualSharedState* s = m_pair_view[0];
    return !s || s->owner_pid == 0 || OwnsShared();
}

void AggregateEndpointDriver::PublishAll(size_t field_offset, LONG value) {
    for (int i = 0; i < m_n_pairs; i++) {
        if (!m_pair_view[i]) continue;
        volatile LONG* f = (volatile LONG*)((char*)m_pair_view[i] + field_offset);
        InterlockedExchange((LONG*)f, value);
    }
}

// =====================================================================
// IUnknown
// =====================================================================

HRESULT STDMETHODCALLTYPE
AggregateEndpointDriver::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown)) {
        *ppv = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    // A host QIs for the driver's own CLSID as its interface id, the
    // same convention the hardware and virtual entries follow.
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        if (IsEqualIID(riid, CLSID_EmuVirtualSlot[i])) {
            *ppv = static_cast<IASIO*>(this);
            AddRef();
            return S_OK;
        }
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE AggregateEndpointDriver::AddRef() {
    return (ULONG)InterlockedIncrement(&m_refCount);
}

ULONG STDMETHODCALLTYPE AggregateEndpointDriver::Release() {
    LONG c = InterlockedDecrement(&m_refCount);
    if (c == 0) {
        // Stop BEFORE deciding to delete (audit 2 A5), as the hardware
        // driver and the virtual do: a host that releases without calling
        // stop() first reached it only inside the destructor, where a
        // thread that does not exit is discovered too late - the
        // destructor then tore the capture and the shared state down
        // under it.
        if (m_streaming) stop();
        // Threads that never exited still dereference `this` — leak the
        // object rather than free it under them. Same rule the virtual
        // endpoint follows, and for the same reason.
        if (m_threads_stuck) return 0;
        delete this;
    }
    return (ULONG)c;
}

// =====================================================================
// IASIO — identity and capabilities
// =====================================================================

ASIOBool AggregateEndpointDriver::init(void* /*sysHandle*/) {
    m_initialized = true;
    return ASIOTrue;
}

void AggregateEndpointDriver::getDriverName(char* name) {
    // ASIO gives 32 bytes; m_name_a is 80. strcpy_s does NOT truncate -
    // it invokes the CRT invalid-parameter handler, which terminates the
    // host, so any aggregate named 32+ characters killed the DAW at
    // driver load. snprintf truncates. Same fix the virtual carries.
    //
    // The name its ASIO entry carries, "ASIO Aggr1 (emusbk)"
    // (EmuAggregateAsioNameW, as DllRegisterServer writes it) - not
    // m_name_a, which stays the aggregate's own name and keys its rings.
    if (!name) return;
    wchar_t w[128];
    EmuAggregateAsioNameW(m_name_w, w, _countof(w));
    char a[128];
    if (!WideCharToMultiByte(CP_ACP, 0, w, -1, a, (int)sizeof(a), NULL, NULL)) {
        snprintf(name, 32, "%s", m_name_a);
        return;
    }
    snprintf(name, 32, "%s", a);
}

long AggregateEndpointDriver::getDriverVersion() { return 2; }

void AggregateEndpointDriver::getErrorMessage(char* string) {
    // Same hazard: m_lastError is 256, ASIO's buffer is 124.
    if (string) snprintf(string, 124, "%s", m_lastError);
}

ASIOError AggregateEndpointDriver::getChannels(long* numIn, long* numOut) {
    if (!numIn || !numOut) return ASE_InvalidParameter;
    // Symmetric: two channels per member, both directions. The input
    // side reads each member's capture ring, which the hub opens for a
    // member the moment this endpoint starts.
    *numIn  = (long)(m_n_pairs * 2);
    *numOut = (long)(m_n_pairs * 2);
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::getLatencies(long* inLat, long* outLat) {
    if (!inLat || !outLat) return ASE_InvalidParameter;
    const long b = m_buffer_size > 0 ? m_buffer_size : kAggDefaultBufferFrames;
    const long rate = (long)(m_sample_rate > 0 ? m_sample_rate : 48000.0);

    // THE CONTRACT'S RULE (EmuAggLatencyFrames), which the panel's
    // aggregate row computes too - two copies had already drifted apart.
    //
    // HARDWARE-SYNCED it is the master's own figure (owner, 2026-10-22): the
    // cushions are sized for exactly that (HubDestTimedRpos, CapTarget), and
    // the loopback measured the round trip on the bare 0404's to within a
    // millisecond at buffers 256 / 384 / 1024. On the SOFTWARE clock it is
    // the measured rule for the slowest member - a host is told one figure,
    // and less than any member's truth lands that member's recordings late.
    // A host asks once, often before the hub has published anything, so
    // neither can wait for a measurement, and neither needs one.
    //
    // Each member's model and calibration are read once per rate and alt
    // form (EmuDeviceLatencyInfo enumerates devices); the user's output buffer
    // target, which sets the software output cushion, every time.
    //
    // No longer the "worst member's live depth" on the software clock: that
    // added the buffer and the pipeline to quantities that already held
    // them, ~23 ms over the measured round trip at 384, and a host that
    // asked before the hub published got the idle guess anyway.
    //
    // The URB depth and poll are the AGGREGATE's (engine/emusbk_engine_settings.h):
    // the hub opens every member with them. Read every time, like the output
    // target - a page edit must reach the next ask - and the calibration is
    // per alt form, so the cache is keyed by both.
    EmuEngineSettings es;
    EmuEngineSettingsFor(m_name_w, NULL, &es);
    const int alts_1ms = EmuStreamsOn1msAlts(es.poll_us == EMU_POLL_US_1, (int)rate, 2);
    if (m_lat_rate != (int)rate || m_lat_alts != alts_1ms) {
        for (int p = 0; p < m_n_pairs; p++) {
            (void)EmuDeviceLatencyInfo(m_member_keys[p], (int)rate, alts_1ms,
                                       &m_lat_pid[p], &m_lat_cal[p]);
        }
        m_lat_rate = (int)rate;
        m_lat_alts = alts_1ms;
    }
    long out_override = 0;
    {
        DWORD v = 0, sz = sizeof(v);
        if (RegGetValueW(HKEY_CURRENT_USER, EMUSBK_REG_MIXER_W, L"OutCushionFrames",
                         RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS) {
            out_override = EmuCushionOverride((unsigned long)v);
        }
    }
    // WHAT THE SESSION WILL RUN AS, not the clock role this instant
    // (2026-10-31). Right after a rate change the slaves are still locked at
    // the old rate: the clock role (MasterPair, EmuAggregateClockMaster at
    // this rate) says software until they re-lock, and the hub places the
    // session hardware-synced once they have (HubAggPlaceCursors). A host
    // asks once, now - told the software figure, it compensated 18 ms wrong
    // (measured). Locked at ANY rate, with sync possible at THIS one, is a
    // session that will be synced: the rule the aggregate's page uses
    // (EmuAggregateLatency, the shared library's). Possible at this rate still keeps a host
    // that sets 192 kHz from the synced figure a 48 kHz lock implied.
    // HARDWARE MODE at this rate is the master's clock whatever is locked
    // this instant (owner, 2026-11-19; EmuAggregateClockMaster): its latency
    // is the master's.
    EmusbkAggSyncView sv;
    memset(&sv, 0, sizeof(sv));
    EmuAggregateSyncState(m_name_w, &sv);
    const int synced = EmusbkAggSyncPossibleAt((int)rate) && sv.hw_mode &&
                       sv.master >= 0 && sv.master < m_n_pairs;
    const int mp = synced ? sv.master : -1;
    if (synced) {
        EmuAggLatencyFrames(1, (int)rate, b, EMUSBK_PID_0404,
                            m_lat_cal[mp], out_override, es.urbs, alts_1ms,
                            inLat, outLat);
        return ASE_OK;
    }
    // The slowest member. One not connected (pid 0) has no path to time;
    // with none connected, the 0404's figures stand in.
    long best_in = -1, best_out = -1;
    for (int p = 0; p < m_n_pairs; p++) {
        if (!m_lat_pid[p]) continue;
        long in_f = 0, out_f = 0;
        EmuAggLatencyFrames(0, (int)rate, b, m_lat_pid[p], m_lat_cal[p],
                            out_override, es.urbs, alts_1ms, &in_f, &out_f);
        if (best_in < 0 || in_f + out_f > best_in + best_out) {
            best_in  = in_f;
            best_out = out_f;
        }
    }
    if (best_in < 0) {
        EmuAggLatencyFrames(0, (int)rate, b, EMUSBK_PID_0404, EMU_LATENCY_CAL_NONE,
                            out_override, es.urbs, alts_1ms, &best_in, &best_out);
    }
    *inLat  = best_in;
    *outLat = best_out;
    return ASE_OK;
}

// The largest buffer OFFERED at `rate_hz` with the page's size `pref` in it:
// a box's rule (32 ms, or the page's size when larger - EmuBufferOfferMax),
// never above the aggregate's own cap. Offered only - createBuffers still
// accepts up to kAggBufferMax.
static long AggOfferMax(int rate_hz, long pref) {
    const long m = EmuBufferOfferMax(rate_hz, pref);
    return m < kAggBufferMax ? m : kAggBufferMax;
}

// The buffer the aggregate's page asks for at `rate_hz`, as a host is to be
// offered it (EmuBufferPrefFrames - the rule a box's entry offers by), and
// whether the page's Force is on. Both from the aggregate's own store.
static long AggPagePrefFrames(const wchar_t* agg_name, int rate_hz, int* force) {
    // Preferred scales with the rate so the callback PERIOD stays
    // roughly constant — the same measurement that drove the virtual's
    // choice: a flat 256 frames is 1.33 ms at 192 kHz and no ordinary
    // host keeps that up.
    long pref = kAggDefaultBufferFrames;
    if (rate_hz > 96000)      pref = kAggDefaultBufferFrames * 4;
    else if (rate_hz > 48000) pref = kAggDefaultBufferFrames * 2;

    // THE SETTINGS PAGE WINS. Without this the page was decoration: it
    // showed a 384-frame buffer while every host was handed 256, and the
    // two latency readouts in the panel disagreed by 8 ms with nothing
    // to say which was true.
    //
    // AS A DURATION: the page saves frames at ITS rate (SampleRate beside
    // it), and a host runs whatever rate it asks for - an ASIO host plays a 44.1
    // file at 44.1. 48 frames saved at 48 kHz is 1 ms, which is 44 at
    // 44.1 kHz; snapped as frames it became 88 (2 ms, 2026-10-27). A box's
    // entry carries its buffer across a rate the same way (setSampleRate).
    wchar_t key[220];
    EmuAggregateSettingsKeyW(agg_name, key, _countof(key));
    DWORD v = 0, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"PreferredBufferFrames",
                     RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS &&
        v >= 1 && v <= (DWORD)kAggBufferMax) {
        pref = (long)v;
        DWORD saved_hz = 0;
        cb = sizeof(saved_hz);
        if (RegGetValueW(HKEY_CURRENT_USER, key, L"SampleRate",
                         RRF_RT_REG_DWORD, NULL, &saved_hz, &cb) != ERROR_SUCCESS ||
            EmuRateId((int)saved_hz) < 0) {
            saved_hz = (DWORD)kAggDefaultSampleRate;   // the page's own default
        }
        pref = EmuBufferRescaleFrames(pref, (int)saved_hz, rate_hz, kAggBufferMax);
    }
    if (force) {
        v  = 0;
        cb = sizeof(v);
        *force = RegGetValueW(HKEY_CURRENT_USER, key, L"ForceBufferSize",
                              RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS && v != 0;
    }
    return EmuBufferPrefFrames(rate_hz, pref, kAggBufferMax);
}

// The page's stored buffer and rate, raw (0 when absent): what the watcher
// compares an edit against (m_seen_buf_reg / m_seen_rate_reg).
static void AggReadPageRateBuffer(const wchar_t* agg_name, DWORD* buf, DWORD* rate) {
    wchar_t key[220];
    EmuAggregateSettingsKeyW(agg_name, key, _countof(key));
    DWORD v = 0, cb = sizeof(v);
    *buf = *rate = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"PreferredBufferFrames",
                     RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS) *buf = v;
    v = 0;
    cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"SampleRate",
                     RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS) *rate = v;
}

// AS A BOX'S ENTRY DOES (EmuAsioDriver::getBufferSize): sizes from one URB
// (1 ms) up, in whole URBs; with the page's Force on, the page's size only.
ASIOError AggregateEndpointDriver::getBufferSize(long* minS, long* maxS,
                                                 long* prefS, long* gran) {
    if (!minS || !maxS || !prefS || !gran) return ASE_InvalidParameter;
    int force = 0;
    const long pref = AggPagePrefFrames(m_name_w, (int)m_sample_rate, &force);
    if (force) {
        *minS = *maxS = *prefS = pref;
        *gran = 1;                          // min == max: the one valid size
        return ASE_OK;
    }
    *minS  = EmuBufferGranFrames((int)m_sample_rate);
    *maxS  = AggOfferMax((int)m_sample_rate, pref);
    *gran  = EmuBufferGranFrames((int)m_sample_rate);
    *prefS = pref;
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::canSampleRate(ASIOSampleRate r) {
    const long ri = (long)r;
    if (EmuRateId((int)ri) < 0) return ASE_NoClock;
    // No source-rate clamp: an aggregate has no source. It is the top of
    // its own clock domain and every member is set to the rate chosen
    // here — one rate for all, pushed down through the hub.
    //
    // EXCEPT a member on External clock (owner's rule 7): its S/PDIF source
    // owns its rate, so that is the only rate the aggregate can run at, and
    // every other member follows it.
    const int ext = EmuAggregateExternalRate(m_name_w, NULL, 0);
    if (ext > 0 && ri != ext) return ASE_NoClock;
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::getSampleRate(ASIOSampleRate* r) {
    if (!r) return ASE_InvalidParameter;
    // Not streaming, a dictated rate is simply adopted, so the host's
    // re-open after CheckExternalRate's reset request comes back at it.
    // While streaming the running rate stands: it is what is paced and
    // published, and the reset request is what moves it.
    if (!m_streaming) {
        const int ext = EmuAggregateExternalRate(m_name_w, NULL, 0);
        if (ext > 0 && (double)ext != m_sample_rate) {
            m_sample_rate = (ASIOSampleRate)ext;
            if (MayWriteShared()) {
                PublishAll(offsetof(EmuVirtualSharedState, sample_rate), (LONG)ext);
            }
        }
    }
    *r = m_sample_rate;
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::setSampleRate(ASIOSampleRate r) {
    if (canSampleRate(r) != ASE_OK) return ASE_NoClock;
    m_sample_rate = r;
    if (MayWriteShared()) {
        PublishAll(offsetof(EmuVirtualSharedState, sample_rate), (LONG)r);
    }
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::getClockSources(ASIOClockSource* clocks,
                                                   long* num) {
    if (!clocks || !num || *num < 1) return ASE_InvalidParameter;
    memset(&clocks[0], 0, sizeof(clocks[0]));
    clocks[0].index             = 0;
    clocks[0].associatedChannel = -1;
    clocks[0].associatedGroup   = -1;
    clocks[0].isCurrentSource   = ASIOTrue;
    strcpy_s(clocks[0].name, sizeof(clocks[0].name), "Internal");
    *num = 1;
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::setClockSource(long /*ref*/) {
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::getSamplePosition(ASIOSamples* sPos,
                                                     ASIOTimeStamp* tStamp) {
    if (!sPos || !tStamp) return ASE_InvalidParameter;
    const LONG64 spos = m_sample_position;
    sPos->hi = (unsigned long)(((ULONG64)spos >> 32) & 0xFFFFFFFFu);
    sPos->lo = (unsigned long)( (ULONG64)spos        & 0xFFFFFFFFu);
    LARGE_INTEGER pc, freq;
    QueryPerformanceCounter(&pc);
    QueryPerformanceFrequency(&freq);
    const ULONG64 ns = (ULONG64)((double)pc.QuadPart * 1e9 / (double)freq.QuadPart);
    tStamp->hi = (unsigned long)((ns >> 32) & 0xFFFFFFFFu);
    tStamp->lo = (unsigned long)( ns        & 0xFFFFFFFFu);
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::getChannelInfo(ASIOChannelInfo* info) {
    if (!info) return ASE_InvalidParameter;
    const long maxCh = (long)(m_n_pairs * 2);
    if (info->channel < 0 || info->channel >= maxCh) return ASE_InvalidParameter;
    info->channelGroup = 0;
    info->isActive     = m_buffers_created ? ASIOTrue : ASIOFalse;
    info->type         = ASIOSTInt32LSB;
    // Named by PAIR, because the pair is what a member is: "1/2" is the
    // first member's box, "3/4" the second's. A flat 1..8 would leave
    // the user to work out which interface a track is going to, which
    // is the whole question an aggregate raises.
    snprintf(info->name, sizeof(info->name), "%s %s %ld/%ld %s",
             m_name_a, info->isInput ? "in" : "out",
             (long)((info->channel / 2) * 2 + 1),
             (long)((info->channel / 2) * 2 + 2),
             (info->channel & 1) ? "R" : "L");
    return ASE_OK;
}

// =====================================================================
// IASIO — buffers
// =====================================================================

ASIOError AggregateEndpointDriver::createBuffers(ASIOBufferInfo* infos,
                                                 long numChannels,
                                                 long bufferSize,
                                                 ASIOCallbacks* callbacks) {
    if (!infos || !callbacks || numChannels <= 0) return ASE_InvalidParameter;
    // A box's range (one URB up), and with Force on the page's size only -
    // as EmuAsioDriver::createBuffers, which also accepts a size that is not
    // whole URBs for hosts with a fixed power-of-two list.
    if (bufferSize < EmuBufferGranFrames((int)m_sample_rate) ||
        bufferSize > kAggBufferMax) {
        snprintf(m_lastError, sizeof(m_lastError),
                 "createBuffers: bufferSize=%ld out of range (%ld..%ld) at rate %ld",
                 bufferSize, EmuBufferGranFrames((int)m_sample_rate), kAggBufferMax,
                 (long)m_sample_rate);
        return ASE_InvalidMode;
    }
    {
        int force = 0;
        const long pref = AggPagePrefFrames(m_name_w, (int)m_sample_rate, &force);
        if (force && bufferSize != pref) {
            snprintf(m_lastError, sizeof(m_lastError),
                     "createBuffers: bufferSize=%ld rejected (Force is on; "
                     "use the page's value %ld)", bufferSize, pref);
            return ASE_InvalidMode;
        }
    }
    // A previous session's threads never exited and still own the old
    // buffers (audit 2 A5): nothing new is built over them.
    if (m_threads_stuck) {
        strcpy_s(m_lastError, "previous session's threads never exited");
        return ASE_NotPresent;
    }

    disposeBuffers();

    int n_out = 0, n_in = 0;
    for (long i = 0; i < numChannels; i++) {
        if (infos[i].isInput == ASIOFalse) n_out++;
        else                               n_in++;
    }
    if (n_out > m_n_pairs * 2 || n_in > m_n_pairs * 2) {
        strcpy_s(m_lastError, "createBuffers: too many channels requested");
        return ASE_InvalidParameter;
    }

    const size_t bytes_per_half = (size_t)bufferSize * 4u;
    const size_t total_bytes    = bytes_per_half * 2u * (size_t)numChannels;
    BYTE* storage = (BYTE*)malloc(total_bytes);
    if (!storage) { strcpy_s(m_lastError, "createBuffers: oom"); return ASE_NoMemory; }
    memset(storage, 0, total_bytes);

    // SIZED BY THE ADVERTISED CHANNEL COUNT, not by how many the host
    // opened. The invariant in CLAUDE.md, and here it has teeth: the
    // table is indexed by channelNum below, so a host that opens only
    // channels 6 and 7 would write past a 2-entry array.
    const size_t n_slots = (size_t)(m_n_pairs * 2);
    m_buffer_infos = (ASIOBufferInfo*)calloc(n_slots, sizeof(ASIOBufferInfo));
    m_input_infos  = (ASIOBufferInfo*)calloc(n_slots, sizeof(ASIOBufferInfo));
    if (!m_buffer_infos || !m_input_infos) {
        free(storage);
        if (m_buffer_infos) { free(m_buffer_infos); m_buffer_infos = nullptr; }
        if (m_input_infos)  { free(m_input_infos);  m_input_infos  = nullptr; }
        strcpy_s(m_lastError, "createBuffers: oom (info table)");
        return ASE_NoMemory;
    }

    // OUTPUTS ARE INDEXED BY channelNum, NOT by the order the host
    // listed them.
    //
    // A host may open a SPARSE subset — the invariant in CLAUDE.md, paid
    // for by a DAW's dead S/PDIF meter — and here the index decides
    // which RING a channel is published into. Packing them in request
    // order would send member 3's audio to member 1 whenever a host
    // opened only the second pair.
    for (long i = 0; i < numChannels; i++) {
        BYTE* base = storage + (size_t)i * 2u * bytes_per_half;
        infos[i].buffers[0] = base;
        infos[i].buffers[1] = base + bytes_per_half;
        if (infos[i].channelNum < 0 ||
            infos[i].channelNum >= m_n_pairs * 2) continue;
        if (infos[i].isInput == ASIOFalse) {
            m_buffer_infos[infos[i].channelNum] = infos[i];
        } else {
            m_input_infos[infos[i].channelNum] = infos[i];
        }
    }

    m_buffer_storage = storage;
    m_num_outputs    = n_out;
    m_num_inputs     = n_in;
    m_buffer_size    = bufferSize;
    m_callbacks      = *callbacks;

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
        PublishAll(offsetof(EmuVirtualSharedState, buffer_frames),
                   (LONG)bufferSize);
        PublishAll(offsetof(EmuVirtualSharedState, host_inputs), (LONG)n_in);
    }
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::disposeBuffers() {
    if (m_streaming) stop();
    // A THREAD THAT NEVER EXITED keeps the buffers (audit 2 A5): stop()
    // leaves the pacing thread running when its join times out
    // (m_threads_stuck), and it still reads the ASIO buffers freed below.
    // Release() already declines to delete the object for this. Leaked
    // with the instance; createBuffers and start() refuse.
    if (m_threads_stuck) return ASE_OK;
    if (m_buffer_storage) { free(m_buffer_storage); m_buffer_storage = nullptr; }
    if (m_buffer_infos)   { free(m_buffer_infos);   m_buffer_infos   = nullptr; }
    if (m_input_infos)    { free(m_input_infos);    m_input_infos    = nullptr; }
    m_num_outputs     = 0;
    m_num_inputs      = 0;
    m_buffer_size     = 0;
    m_buffers_created = false;
    if (MayWriteShared()) {
        PublishAll(offsetof(EmuVirtualSharedState, buffer_frames), 0);
    }
    return ASE_OK;
}

// =====================================================================
// Cadence + publishing
// =====================================================================

void AggregateEndpointDriver::FireBufferSwitch(long idx) {
    if (m_use_time_info && m_callbacks.bufferSwitchTimeInfo) {
        ASIOTime t;
        memset(&t, 0, sizeof(t));
        LARGE_INTEGER pc, freq;
        QueryPerformanceCounter(&pc);
        QueryPerformanceFrequency(&freq);
        const ULONG64 ns = (ULONG64)((double)pc.QuadPart * 1e9 / (double)freq.QuadPart);
        t.timeInfo.systemTime.lo     = (unsigned long)(ns & 0xFFFFFFFFu);
        t.timeInfo.systemTime.hi     = (unsigned long)((ns >> 32) & 0xFFFFFFFFu);
        const LONG64 spos = m_sample_position;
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

// Publish one refilled half into EVERY pair's ring.
//
// All pairs advance by the same frame count in the same call, so their
// ring cursors stay in step by construction: the pairs leave here aligned.
// What happens after - each member's placement behind this ring, and its
// converter on the software clock - is the hub's (HubAggPlaceCursors).
// THE PERIODS A STALL SKIPPED, as silence (2026-11-19). Paced by the master's
// count, the pacer fires one period after a stall and drops the rest; the
// rings then went on from where they were, a stall's worth short of the
// count, and the hub had to place each output again off a timed estimate -
// measured, the round trip 3-9 frames off after every stall. Advanced by
// what was skipped, each ring stays locked to the count, and the hub's
// output, which keeps time through the starve, finds the host's audio
// exactly where it was. Only the last ring's worth is written: a longer gap
// is silence the hub has already played past.
void AggregateEndpointDriver::PublishSkip(unsigned long n, LONGLONG ideal_qpc) {
    if (!n || !OwnsShared()) return;
    const unsigned long m = n < (unsigned long)EMU_VRING_FRAMES ? n
                                                                : (unsigned long)EMU_VRING_FRAMES;
    // COMMITTED A HOST PERIOD AT A TIME (2026-11-20). A commit's size is what
    // a reader takes for the producer's period (EmuRingReadHead), and the hub
    // sizes a time-locked output's lead from it (HubDestLeadFor): one commit
    // of the whole skip read as a host buffer of 3456 frames, the lead went
    // 816 -> 6960, the cursor was moved back by it, the lap guard then
    // re-placed every output at its cushion - measured, the round trip 5-8
    // frames off after a 50-64 ms stall, and +33 after a 150 ms one. So the
    // skip is committed in steps of the host period, each stamped at its own
    // ideal instant, the last at `ideal_qpc`. The frames are all written
    // first; only the head moves in steps.
    const unsigned long per = m_buffer_size > 0 ? (unsigned long)m_buffer_size : 0ul;
    const int stepped = per > 0 && n % per == 0;
    LARGE_INTEGER qf;
    QueryPerformanceFrequency(&qf);
    const double qpc_per_frame = (double)qf.QuadPart /
                                 (m_sample_rate > 0 ? (double)m_sample_rate : 48000.0);
    for (int p = 0; p < m_n_pairs; p++) {
        EmuVirtualSharedState* sh = m_pair_view[p];
        if (!sh) continue;
        const unsigned long w = (unsigned long)sh->ring_wpos;
        for (unsigned long f = n - m; f < n; f++) {
            const unsigned long slot = (w + f) & (EMU_VRING_FRAMES - 1);
            LONG* dst = &sh->ring[slot * EMU_VRING_CHANNELS];
            for (int ch = 0; ch < EMU_VRING_CHANNELS; ch++) dst[ch] = 0;
        }
        if (!stepped) {
            EmuRingCommitAt(sh, w, n, ideal_qpc);
            continue;
        }
        for (unsigned long done = 0; done < n; done += per) {
            const unsigned long left = n - (done + per);          // frames after this step
            EmuRingCommitAt(sh, w + done, per,
                            ideal_qpc - (LONGLONG)((double)left * qpc_per_frame));
        }
    }
}

void AggregateEndpointDriver::PublishHalf(long idx, LONGLONG ideal_qpc) {
    const long frames = m_buffer_size;
    if (frames <= 0 || !m_buffer_infos) return;
    if (!OwnsShared()) return;

    for (int p = 0; p < m_n_pairs; p++) {
        EmuVirtualSharedState* sh = m_pair_view[p];
        if (!sh) continue;
        const LONG* planes[EMU_VRING_CHANNELS] = {
            (const LONG*)m_buffer_infos[p * 2 + 0].buffers[idx],
            (const LONG*)m_buffer_infos[p * 2 + 1].buffers[idx],
        };
        // The IDEAL instant, as a paced producer stamps (emusbk_contract.h) -
        // the timer's deadline, or when the master had played the period's
        // last frame: the commit happens after the host has rendered, and
        // how long that took would otherwise move the hub's placement.
        EmuRingWritePlanarI32At(sh, planes, (unsigned long)frames, ideal_qpc);
    }
}

// Which pair is the clock master, or -1 for the software clock.
//
// Re-readable on purpose: the setting can change while a host holds the
// endpoint, and changing it must NOT disturb the stream. Nothing about
// the channel layout depends on it - only which pair the cadence
// follows - so it needs no reset request, unlike a membership change.
void AggregateEndpointDriver::ResolveMaster() {
    wchar_t master[64];
    // A master in HARDWARE MODE at this rate (owner, 2026-10-20 /
    // 2026-11-19; EmuAggregateClockMaster) - also while a slave is muted,
    // and while the master itself is gone (the cadence is then our timer,
    // the hub not counting its clock, and the aggregate silent). Otherwise
    // the software clock: the cadence is our own timer and every member is
    // servoed to it. The hub's sweep asks the same function, so the two
    // sides never disagree on who is unity.
    int pair = -1;
    if (EmuAggregateClockMaster(m_name_w, (int)m_sample_rate, master, _countof(master))) {
        for (int p = 0; p < m_n_pairs; p++) {
            if (_wcsicmp(m_member_keys[p], master) == 0) { pair = p; break; }
        }
        // A master this instance was not built with (membership changed
        // under an open host) cannot be followed: the software clock until
        // the host re-opens, never a guess at another member.
    }

    if (pair != m_master_pair) {
        m_master_pair = pair;
        // A property OF THE OLD MASTER. Carrying it across would steer
        // the new one at the old one's depth.
        m_depth_ema   = 0.0;
        EMU_DBG_PRINTF("[emusbk_agg] %ls clock: %s\n", m_name_w,
                       pair < 0 ? "software" : "member");
    }
}

// An externally clocked member DICTATES the rate (owner's rule 7): a host
// running at any other one would have the hub re-rate that member off its
// source. So once the dictated rate has held for ¾ s - the bus's settling
// rule, so a source being switched does not reset the host at every step -
// ask the host to re-open; it lands in getSampleRate / canSampleRate, which
// then answer with that rate. One request per mismatch, re-armed when it
// clears. Watcher thread only.
void AggregateEndpointDriver::CheckExternalRate() {
    const int hz = EmuAggregateExternalRate(m_name_w, NULL, 0);
    const ULONGLONG now = GetTickCount64();
    if (hz != m_ext_raw_hz) {
        m_ext_raw_hz   = hz;
        m_ext_since_ms = now;
        return;
    }
    if (now - m_ext_since_ms < 750) return;
    if (hz > 0 && (double)hz != m_sample_rate) {
        if (InterlockedCompareExchange(&m_ext_reset_fired, 1, 0) == 0) {
            EMU_DBG_PRINTF("[emusbk_agg] %ls: a member on External clock runs at %d Hz,"
                           " the host at %ld; asking it to re-open\n",
                           m_name_w, hz, (long)m_sample_rate);
            if (m_callbacks.asioMessage) {
                m_callbacks.asioMessage(kAsioResetRequest, 0, NULL, NULL);
            }
        }
    } else {
        InterlockedExchange(&m_ext_reset_fired, 0);
    }
}

void AggregateEndpointDriver::StatsOpen() {
    for (int p = 0; p < m_n_pairs; p++) {
        if (m_stats[p]) continue;
        wchar_t ring[80];
        EmuAggregateRingNameW(m_name_w, p, ring, _countof(ring));
        char map_name[80];
        EmuAggPairStatsMapNameA(ring, map_name, sizeof(map_name));
        m_stats_map[p] = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL,
                                            PAGE_READWRITE, 0,
                                            sizeof(EmuAggPairStats), map_name);
        if (!m_stats_map[p]) continue;
        m_stats[p] = (EmuAggPairStats*)MapViewOfFile(
            m_stats_map[p], FILE_MAP_ALL_ACCESS, 0, 0,
            sizeof(EmuAggPairStats));
        if (!m_stats[p]) { CloseHandle(m_stats_map[p]); m_stats_map[p] = NULL;
                           continue; }
        InterlockedExchange(&m_stats[p]->struct_size,
                            (LONG)sizeof(EmuAggPairStats));
    }
}

// See m_clk. `live` cleared: a new session paces on its timer until the hub,
// on its next pass, says the master's clock is counted (HubAggClockService).
void AggregateEndpointDriver::ClockOpen() {
    if (m_clk) return;
    char map[80], evt[80];
    EmuAggClockNamesA(m_name_w, map, sizeof(map), evt, sizeof(evt));
    m_clk_map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                   0, sizeof(EmuAggClock), map);
    if (!m_clk_map) return;
    m_clk = (EmuAggClock*)MapViewOfFile(m_clk_map, FILE_MAP_ALL_ACCESS, 0, 0,
                                        sizeof(EmuAggClock));
    if (!m_clk) { CloseHandle(m_clk_map); m_clk_map = NULL; return; }
    InterlockedExchange(&m_clk->live, 0);
    InterlockedExchange(&m_clk->struct_size, (LONG)sizeof(EmuAggClock));
    m_clk_evt = CreateEventA(NULL, FALSE, FALSE, evt);   // auto-reset: one wake per count
}

void AggregateEndpointDriver::ClockClose() {
    if (m_clk) {
        UnmapViewOfFile(m_clk);
        m_clk = nullptr;
    }
    if (m_clk_map) { CloseHandle(m_clk_map); m_clk_map = NULL; }
    if (m_clk_evt) { CloseHandle(m_clk_evt); m_clk_evt = NULL; }
}

void AggregateEndpointDriver::StatsClose() {
    for (int p = 0; p < EMU_AGG_MAX_PAIRS; p++) {
        if (m_stats[p]) {
            // Ours are stale the moment we stop, and a stale number is
            // the kind that gets chased as a fault.
            InterlockedExchange(&m_stats[p]->in_age, 0);
            InterlockedExchange(&m_stats[p]->in_live, 0);
            UnmapViewOfFile(m_stats[p]);
            m_stats[p] = NULL;
        }
        if (m_stats_map[p]) { CloseHandle(m_stats_map[p]);
                              m_stats_map[p] = NULL; }
    }
}

// =====================================================================
// Capture — the input half.
//
// Each member's capture ring is published by the hub under that
// member's hw_ key, exactly as it is for a mixer member, so this is a
// plain consumer: trail the ring behind a cushion, silence-pad an
// underrun, resnap if lapped. The rules are the virtual endpoint's,
// which were paid for in debugging; only the fan-out is new.
// =====================================================================

// How long a pair may hold the others up before it is written off.
//
// The all-or-nothing rule keeps the tracks aligned, and taken literally it
// also lets ONE stalled producer silence every input for ever - which the
// sweep duly produced: one pair pinned at the live edge, the other two
// frozen and backing up past 1500 frames. A pair that has supplied nothing
// for this many consecutive periods is treated as gone, exactly like one
// that was never mapped, and is re-placed (CapturePlace) when it produces
// again.
//
// MEASURED, and then measured again: every dry period counted here is
// silence on EVERY input, because the all-or-nothing rule holds the
// healthy members back while a dead one is still counted. 64 periods
// (340 ms) cost one starve on all pairs when a member was switched off. 16
// (85 ms) still cost one. Eight is 42 ms - and a member's device delivers
// over USB every millisecond, so even four consecutive dry periods is a
// genuine fault rather than jitter. The floor is not "how long can a
// healthy pair be late" but "how long may every other pair be silenced for
// its sake".
static const unsigned int kAggCapDryLimit = 8;

// How long after a placement the members' input ages are held on the
// master's (FillInputs). Well inside the hub drift guard's 10 s before it
// takes its base; a slave re-locking at a session's start settled within 1 s.
static const ULONGLONG kAggAlignMs = 5000;

// The software clock's input trim after a placement (FillInputs): ages are
// averaged over kAggTrimAvgMs once kAggTrimSkipMs has passed - the same
// window the hub's output TRIM uses (HUB_AGG_PLACE_SKIP_MS / _AVG_MS).
static const ULONGLONG kAggTrimSkipMs = 300;
static const ULONGLONG kAggTrimAvgMs  = 1000;

void AggregateEndpointDriver::CaptureConnect() {
    for (int p = 0; p < m_n_pairs; p++) {
        if (m_cap_view[p]) continue;
        // The ALIGNED ring, not the member's raw capture. See
        // EmuAggregateInRingNameW: the raw rings free-run against our
        // timer and walk apart, which is a constant offset between
        // recorded tracks that nothing here could correct.
        //
        // Except under hardware sync (m_cap_direct): the boxes share one
        // clock, so the raw rings do NOT walk apart, and the aligned ring
        // is only a later copy of them.
        wchar_t ring[100];
        if (m_cap_direct) {
            wcsncpy_s(ring, _countof(ring), m_member_keys[p], _TRUNCATE);
        } else {
            EmuAggregateInRingNameW(m_name_w, p, ring, _countof(ring));
        }
        char map_name[80];
        EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));
        m_cap_map[p] = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
        if (!m_cap_map[p]) continue;        // hub has not opened it yet
        m_cap_view[p] = (EmuVirtualSharedState*)MapViewOfFile(
            m_cap_map[p], FILE_MAP_READ, 0, 0, sizeof(EmuVirtualSharedState));
        if (!m_cap_view[p]) {
            CloseHandle(m_cap_map[p]);
            m_cap_map[p] = NULL;
            continue;
        }
        // NOT READ YET: CapturePlace places it.
        //
        // Never behind this head. Snapping back by a cushion is right for a
        // ring that has been running and catastrophic for one just created,
        // because those frames were never written - and the hub creates the
        // aligned ring and the endpoint maps it within milliseconds, so the
        // fresh case is the COMMON one (the six-rate sweep hit it on the
        // first pair at every rate). So the frames from here on are the
        // only ones known to exist, and the placement waits for enough of
        // them.
        //
        // NOT placed here, on its own, either: that started each pair at
        // whatever instant its ring happened to be mapped, and the pair
        // mapped first had already been consuming when the next one came -
        // measured, members 384 and 1006 frames apart for the whole session
        // under hardware sync, where nothing servoes the difference away.
        m_cap_rpos[p]   = (unsigned long)m_cap_view[p]->ring_wpos;
        m_cap_conn_w[p] = m_cap_rpos[p];
        m_cap_placed[p] = 0;
        m_cap_dry[p]    = 0;
        if (!m_cap_wait_since) m_cap_wait_since = GetTickCount64();
    }
}

// The input age the cursors are placed at and held to.
//
// SOFTWARE CLOCK: three buffers, and at least EMU_AGG_SOFT_IN_MIN_MS (6 ms).
// Every member is resampled to a PC timer and a servo trims it; three
// buffers is the room that was measured to need, and the time floor covers
// a 1 ms buffer, where three of them starved (2026-10-27).
//
// HARDWARE-SYNCED: THE MASTER'S OWN LATENCY (owner, 2026-10-22). Nothing
// drifts, so the age only has to cover what the bare driver's own capture
// covers: one host buffer, plus its FIFO margin (EmuCaptureMarginFrames, the
// same 2 ms), plus half a USB transfer - which together with the bypass's
// output lead (two buffers plus a transfer, a transfer more at a one-transfer
// buffer - EmuAggOutputLead - HubDestTimedRpos) puts the round
// trip on the bare driver's figure for the same box, rate and buffer. The
// half transfer is MEASURED, not derived: the hub-path constant came out at
// 478 frames at 48 kHz against the bare model's parts (2026-10-22 fit over
// buffers 256 / 384 / 1024), and a loopback is what confirms it.
//
// The rule itself is the contract's (EmuAggInputAge): the aggregate's
// reported latency is built from it, in the panel as well as here.
unsigned long AggregateEndpointDriver::CapTarget() const {
    const unsigned long b = m_buffer_size > 0 ? (unsigned long)m_buffer_size : 0ul;
    return EmuAggInputAge(m_master_pair >= 0 && EmusbkAggSyncPossibleAt((int)m_sample_rate),
                          (int)m_sample_rate, b);
}

// Place every pair that is ready, at one instant.
//
// THE FIRST PLACEMENT puts every pair at the TARGET AGE (CapTarget, above)
// together, from one pass over the heads and one clock reading. It waits
// for every member's ring (or 1.5 s, for a member that never comes: a box
// switched off must not hold the others' inputs silent), and for each ring
// to hold that much audio written since it was mapped. It used to start
// every pair at the live edge and resume at two buffers, so a session began
// a buffer short of the age it then had to walk to: under hardware sync that
// walk was the endpoint pacer's 200 ppm, about 40 s for one 384-frame
// buffer, and the round trip measured anywhere from 37 to 57 ms depending
// on when.
//
// A PAIR JOINING LATER (a member powered back on, one written off as dry)
// is placed at the age the placed pairs hold at that instant, measured the
// same way, so it rejoins aligned with them rather than at whatever its
// ring held.
//
// Both use the commit stamp: the head moves in hub-pump chunks, so the
// frames produced since the last commit are added before the age is
// measured or set (EmuRingPhaseFrames).
void AggregateEndpointDriver::CapturePlace() {
    const long frames = m_buffer_size;
    if (frames <= 0) return;
    const unsigned long target = CapTarget();

    int n_placed = 0, n_ready = 0;
    unsigned long w[EMU_AGG_MAX_PAIRS];
    LONGLONG      wq[EMU_AGG_MAX_PAIRS];
    unsigned long wper[EMU_AGG_MAX_PAIRS];
    int           ok[EMU_AGG_MAX_PAIRS];
    // THE TIGHT LOOP: every head and its stamp, nothing else between.
    for (int p = 0; p < m_n_pairs; p++) {
        EmuVirtualSharedState* v = m_cap_view[p];
        // A MUTED pair (PairMuted) is not placed: it joins once it clears.
        ok[p] = (v && v->streaming && !PairMuted(p) &&
                 (v->sample_rate == 0 ||
                  EmuReadRate(v->sample_rate) == (int)m_sample_rate));
        w[p] = ok[p] ? EmuRingReadHead(v, &wq[p], &wper[p]) : 0;
        if (!ok[p]) { wq[p] = 0; wper[p] = 0; }
    }
    LARGE_INTEGER now_q, qpf;
    QueryPerformanceCounter(&now_q);
    QueryPerformanceFrequency(&qpf);

    unsigned long e[EMU_AGG_MAX_PAIRS];
    for (int p = 0; p < m_n_pairs; p++) {
        e[p] = ok[p] ? EmuRingPhaseFrames(now_q.QuadPart, qpf.QuadPart, wq[p],
                                          wper[p], (int)m_sample_rate)
                     : 0;
        if (!m_cap_view[p]) continue;
        if (m_cap_placed[p]) { n_placed++; continue; }
        // A ring the hub re-created may count from a lower head than the
        // bookmark; frames are known to exist from the head it has now.
        if (ok[p] && (long)(w[p] - m_cap_conn_w[p]) < 0) m_cap_conn_w[p] = w[p];
        // Ready: `target` frames written since this ring was mapped.
        if (ok[p] && w[p] + e[p] - m_cap_conn_w[p] >= target) n_ready++;
    }
    if (n_ready == 0) return;

    // NOT BEFORE THE MASTER'S COUNT PACES US, under hardware sync (2026-11-19).
    // The first placement made while the pacer was still on its own timer -
    // the first session after the service starts opens its outputs more
    // slowly, so the inputs got there first - was a placement against the
    // timer's period grid, and the lock then carried it into the count's:
    // measured, such first sessions a whole transfer late for the session
    // (1201-1208 frames against 1155-1160), the later ones never. Bounded:
    // a count that never comes (the master gone) does not keep the inputs
    // out for good - 1.5 s from when THIS placement began waiting
    // (2026-11-20): bounded from the session's start, a re-placement later in
    // the session (the hub's second start after a rate change, the master's
    // output closed a moment) did not wait at all, and came out a transfer
    // late (measured: 1090 frames against 1043 at 44.1 kHz).
    if (n_placed == 0 && m_cap_direct && MasterPair() >= 0 && !m_fire_hw) {
        const ULONGLONG nowc = GetTickCount64();
        if (!m_cap_count_wait) m_cap_count_wait = nowc;
        if (nowc - m_cap_count_wait < 1500) return;
    }
    m_cap_count_wait = 0;

    unsigned long age = target;
    if (n_placed > 0) {
        // Join the placed pairs at THEIR age: the first one that is live.
        int ref = -1;
        for (int p = 0; p < m_n_pairs; p++) {
            if (m_cap_placed[p] && ok[p] && m_cap_dry[p] < kAggCapDryLimit) {
                ref = p;
                break;
            }
        }
        if (ref < 0) return;            // none live to align to: wait
        age = w[ref] + e[ref] - m_cap_rpos[ref];
        if (age > 2ul * target) return; // lapped or stalled: it resnaps first
    }
    // The age must fit in the ring, or the frames behind the cursor are
    // already overwritten. Only an absurd buffer size reaches this.
    if (age >= (unsigned long)(EMU_VRING_FRAMES / 2)) return;
    if (n_placed == 0) {
        // The first placement: everyone, or whoever came within 1.5 s. A
        // muted pair is not waited for: it joins when the hub lets it.
        int n_muted = 0;
        for (int p = 0; p < m_n_pairs; p++) n_muted += PairMuted(p) ? 1 : 0;
        const bool all_here = (n_ready >= m_n_pairs - n_muted);
        const bool waited   = m_cap_wait_since &&
                              GetTickCount64() - m_cap_wait_since >= 1500;
        if (!all_here && !waited) return;
    }

    for (int p = 0; p < m_n_pairs; p++) {
        if (!m_cap_view[p] || m_cap_placed[p] || !ok[p]) continue;
        if (w[p] + e[p] - m_cap_conn_w[p] < age) continue;   // not enough yet
        m_cap_rpos[p]   = w[p] + e[p] - age;
        m_cap_dry[p]    = 0;
        m_cap_placed[p] = 1;
        m_cap_k_ok[p]   = 0;   // FillInputs locks it to the count from here
        // The members are held on the master for a while from here - or,
        // on the software clock, trimmed onto the target by their averages.
        m_cap_align_since = GetTickCount64();
        memset(m_cap_align_off, 0, sizeof(m_cap_align_off));
        m_cap_trim_pending = 1;
        memset(m_cap_trim_sum, 0, sizeof(m_cap_trim_sum));
        memset(m_cap_trim_n,   0, sizeof(m_cap_trim_n));
        EMU_DBG_PRINTF("[emusbk_agg] %ls pair %d placed: age %lu (phase %lu)%s\n",
                       m_name_w, p, age, e[p], n_placed ? ", joining" : "");
    }
    // The first placement starts reading at once: every pair holds the full
    // target, above the resume threshold.
    if (n_placed == 0) m_cap_starved = 0;
    // A session's first placement: the start trim is due (FillInputs, THE
    // LOCKED START TRIM). A late member's placement joins the others' age
    // and does not restart it.
    if (n_placed == 0) {
        m_trk_since = GetTickCount64();
        m_trk_n     = 0;
    }
}

void AggregateEndpointDriver::CaptureDisconnect() {
    for (int p = 0; p < EMU_AGG_MAX_PAIRS; p++) {
        if (m_cap_view[p]) { UnmapViewOfFile((const void*)m_cap_view[p]);
                             m_cap_view[p] = NULL; }
        if (m_cap_map[p])  { CloseHandle(m_cap_map[p]); m_cap_map[p] = NULL; }
        m_cap_rpos[p]   = 0;
        m_cap_placed[p] = 0;
        m_cap_conn_w[p] = 0;
    }
    m_cap_retry      = 0;
    m_cap_starved    = 0;
    m_cap_wait_since = 0;
    m_cap_count_wait = 0;
    m_cap_session_ms = 0;
    m_cap_off        = 0;
    m_cap_align_since = 0;
    m_cap_trim_pending = 0;
    memset(m_cap_k_ok, 0, sizeof(m_cap_k_ok));
    m_trk_since = 0;
    m_realign_known = 0;     // the next session's first read is a baseline
}

// Fill every input half for `idx`.
//
// ONE DECISION FOR ALL PAIRS. Every connected pair advances by the same
// count or none of them does — because a period taken from member A and
// skipped on member B leaves their tracks permanently one period apart,
// and a fixed offset between recorded tracks is the "mysteriously late
// overdub" that is the worst kind of bug to chase. A pair that is not
// connected at all is excluded rather than blocking: it has no cursor to
// keep in step, and one member switched off must not silence the rest.
void AggregateEndpointDriver::FillInputs(long idx) {
    const long frames = m_buffer_size;
    if (frames <= 0 || m_num_inputs <= 0 || !m_input_infos) return;

    // WHICH RINGS (m_cap_direct): the boxes' own while hardware-synced, the
    // aligned ones otherwise. A change re-maps every pair and places them
    // afresh, as at the start of a session; m_master_pair is the watcher's
    // reading of the same rule the hub pins by.
    {
        // At this rate (EmusbkAggSyncPossibleAt): above the boxes' S/PDIF
        // ceiling a master left over from the rate they idled at is stale.
        const int want_direct = (m_master_pair >= 0 &&
                                 EmusbkAggSyncPossibleAt((int)m_sample_rate)) ? 1 : 0;
        if (want_direct != m_cap_direct) {
            for (int p = 0; p < EMU_AGG_MAX_PAIRS; p++) {
                if (m_cap_view[p]) { UnmapViewOfFile((const void*)m_cap_view[p]);
                                     m_cap_view[p] = NULL; }
                if (m_cap_map[p])  { CloseHandle(m_cap_map[p]); m_cap_map[p] = NULL; }
                m_cap_rpos[p]   = 0;
                m_cap_placed[p] = 0;
                m_cap_conn_w[p] = 0;
                m_cap_dry[p]    = 0;
            }
            m_cap_direct     = want_direct;
            m_cap_wait_since = 0;
            m_cap_count_wait = 0;
            m_cap_session_ms = 0;
            m_cap_off        = 0;
            m_cap_align_since = 0;
            m_cap_trim_pending = 0;
            memset(m_cap_k_ok, 0, sizeof(m_cap_k_ok));
            m_trk_since = 0;
            EMU_DBG_PRINTF("[emusbk_agg] %ls inputs from the %s rings\n", m_name_w,
                           want_direct ? "boxes' own" : "aligned");
        }
    }

    // Lazy connect. EVERY PERIOD for the first 3 s of a session while a
    // member's ring is still missing - the first placement waits for the
    // whole set, and at large buffers one try every 64 periods came seconds
    // late - then rate-limited exactly as the virtual's is: a member whose
    // capture the hub opens later is picked up without a watcher, and the
    // steady state costs one branch.
    {
        int missing = 0;
        for (int p = 0; p < m_n_pairs; p++) {
            if (!m_cap_view[p]) { missing = 1; break; }
        }
        if (missing) {
            const ULONGLONG now = GetTickCount64();
            if (!m_cap_session_ms) m_cap_session_ms = now;
            const bool eager = (now - m_cap_session_ms < 3000);
            if (eager || (m_cap_retry & 63) == 0) CaptureConnect();
            m_cap_retry++;
        }
    }

    // HARDWARE SYNC RETURNED (the hub's HubAggRealign bumped out_realign):
    // re-place every input cursor together, as at the start of a session.
    // Once synced nothing is servoed, so an offset an interruption left
    // between the boxes would otherwise stay for good. The frames from the
    // current heads on are what the placement waits for: the hub has just
    // re-snapped its copies, so what lies behind them is from before.
    if (m_stats[0]) {
        const LONG g = m_stats[0]->out_realign;
        if (!m_realign_known) {
            m_realign_seen  = g;               // a baseline, not a request
            m_realign_known = 1;
        } else if (g != m_realign_seen) {
            m_realign_seen = g;
            for (int p = 0; p < m_n_pairs; p++) {
                m_cap_placed[p] = 0;
                m_cap_dry[p]    = 0;
                if (!m_cap_view[p]) continue;
                m_cap_rpos[p]   = (unsigned long)m_cap_view[p]->ring_wpos;
                m_cap_conn_w[p] = m_cap_rpos[p];
            }
            m_cap_wait_since = GetTickCount64();
        }
    }

    // Place whatever is waiting to be (cheap when nothing is).
    for (int p = 0; p < m_n_pairs; p++) {
        if (m_cap_view[p] && !m_cap_placed[p]) { CapturePlace(); break; }
    }

    const unsigned long cushion = CapTarget();
    int      n_live = 0;
    unsigned long min_avail = 0xFFFFFFFFul;
    unsigned long pair_avail[EMU_AGG_MAX_PAIRS];
    int           pair_live [EMU_AGG_MAX_PAIRS];
    int           pair_skip [EMU_AGG_MAX_PAIRS];   // locked, silent for this period
    memset(pair_skip, 0, sizeof(pair_skip));

    // TIME-LOCKED UNDER HARDWARE SYNC (2026-11-19). Paced by the master's
    // count, every box's capture and that count run on one crystal, so each
    // placed pair's read position is the count plus a constant, recorded
    // where it is placed or deliberately moved. A starve - the PC stalling,
    // every input short at once - then costs the audio it lacks and nothing
    // else: the position goes on with the count. It used to stand still
    // while starved and be snapped back afterwards off the input age, which
    // reads a transfer or more off right after a stall: measured, snaps of
    // +260 / +158 left the round trip 40 frames short for good, +305 left
    // it 77 long. The target hold below is only the safety net here.
    const int locked = m_cap_direct && m_fire_hw;
    for (int p = 0; p < m_n_pairs; p++) {
        if (!locked || !m_cap_view[p] || !m_cap_placed[p]) {
            m_cap_k_ok[p] = 0;
            continue;
        }
        if (m_cap_k_ok[p]) {
            m_cap_rpos[p] = m_fire_count + m_cap_k[p];
        } else {
            m_cap_k[p]    = m_cap_rpos[p] - m_fire_count;
            m_cap_k_ok[p] = 1;
        }
    }

    for (int p = 0; p < m_n_pairs; p++) {
        pair_live[p]  = 0;
        pair_avail[p] = 0;
        EmuVirtualSharedState* v = m_cap_view[p];
        if (!v || !m_cap_placed[p]) continue;   // not read until placed
        // MUTED BY THE HUB (owner, 2026-11-19): its box lost the master's
        // clock. Out of the all-or-nothing read at once - it must not hold
        // the others up, nor record audio from a box on its own crystal -
        // and un-placed, so it rejoins at the others' age (CapturePlace).
        if (PairMuted(p)) {
            m_cap_placed[p] = 0;
            m_cap_dry[p]    = 0;
            m_cap_conn_w[p] = (unsigned long)v->ring_wpos;
            continue;
        }
        // A ring at another rate is SILENCE, never raw samples: copying
        // 48 k frames at a 44.1 k cadence records pitched audio that
        // may not be noticed until far too late. A ring that stopped
        // (its member switched off) is un-placed, so that when it comes
        // back it rejoins at the others' age rather than resuming from a
        // cursor that means nothing in its new stream.
        if (!v->streaming || (v->sample_rate != 0 &&
                              EmuReadRate(v->sample_rate) != (int)m_sample_rate)) {
            m_cap_placed[p] = 0;
            m_cap_dry[p]    = 0;
            m_cap_conn_w[p] = (unsigned long)v->ring_wpos;
            continue;
        }
        // Runaway: lapped, restarted, or a long stall. Resnap this pair
        // to the cushion. It costs alignment with the others for one
        // period, which is the honest price of having lost the data.
        unsigned long dropped = 0;
        unsigned long avail;
        if (locked && m_cap_k_ok[p]) {
            // LOCKED: A CATCH-UP'S OWN LAG IS NOT A LAP (2026-11-20). After a
            // stall shorter than the pacer's skip (8 periods) the missed
            // periods are fired back to back, each at its own count, and
            // their inputs are older frames still in the ring - reading them
            // keeps the timeline. The plain guard (twice the target) snapped
            // the first of them to the head instead, off the lock, and the
            // lock followed: measured, two boxes' inputs 42 frames from the
            // other two after a 32 ms stall, and after 45 ms the catch-up ran
            // the cursor past the head and the inputs starved until the
            // safety net. So the lap is the target plus nine periods (eight
            // missed, one firing), never past half the ring; a cursor AHEAD
            // of the head (signed) is short, not lapped - the gate's starve.
            const long sb = (long)((unsigned long)v->ring_wpos - m_cap_rpos[p]);
            unsigned long lap = cushion + 9ul * (unsigned long)frames;
            if (lap > (unsigned long)EMU_VRING_FRAMES / 2) lap = (unsigned long)EMU_VRING_FRAMES / 2;
            if (sb < 0) {
                avail = 0;
            } else if ((unsigned long)sb > lap) {
                dropped        = (unsigned long)sb - cushion;
                m_cap_rpos[p]  = (unsigned long)v->ring_wpos - cushion;
                avail          = cushion;
            } else {
                avail = (unsigned long)sb;
            }
        } else {
            avail = EmuRingBacklog((unsigned long)v->ring_wpos, &m_cap_rpos[p], cushion,
                                   &dropped);
        }
        // A resnap is a deliberate move: the lock follows it.
        if (dropped && m_cap_k_ok[p]) m_cap_k[p] = m_cap_rpos[p] - m_fire_count;
        if (avail < (unsigned long)frames) {
            if (m_cap_dry[p] < 0xFFFFFFFFu) m_cap_dry[p]++;
        } else {
            m_cap_dry[p] = 0;
        }
        // Locked, the dry count writes nobody off: a stall dries every pair
        // at once, and writing them all off would place them again off the
        // age - the move the lock replaces. One failing box is caught as
        // short and behind (below); one that stopped, as not streaming.
        if (!locked && m_cap_dry[p] >= kAggCapDryLimit) {
            // WRITTEN OFF (kAggCapDryLimit). It rejoins through
            // CapturePlace once it has produced as much as the others
            // hold - at their age, so aligned with them. Readmitting it the
            // moment it held a single period dragged min_avail below the
            // cushion and silenced EVERY pair again while it filled
            // (measured: powering a member back on cost a second global
            // starve, exactly like losing it).
            m_cap_placed[p] = 0;
            m_cap_conn_w[p] = (unsigned long)v->ring_wpos;
            continue;
        }
        if (avail < min_avail) min_avail = avail;
        pair_avail[p] = avail;
        pair_live[p]  = 1;
        n_live++;
    }

    // ONE BOX SHORT WHILE THE OTHERS ARE NOT IS WRITTEN OFF AT ONCE, under
    // hardware sync (2026-11-19). Every box there delivers its capture every
    // millisecond on the master's crystal, so a pair a whole period short
    // while another holds a period is not jitter but a box failing - and the
    // all-or-nothing rule held every input silent for it. Measured, a box
    // switched off trickles for ~0.7 s while it powers down: each trickle
    // reset its dry count (kAggCapDryLimit), and the others' inputs starved
    // 37 times over, in gaps up to 32 ms. Written off, it rejoins through
    // CapturePlace at the others' age once it has produced as much as they
    // hold - or when the hub's mute (PairMuted) clears. On the software
    // clock the aligned rings arrive in hub-pump chunks, so a short pair
    // there may be a chunk late; that keeps the dry count.
    //
    // SHORT AND BEHIND: at least two transfers behind the fullest pair as
    // well. Measured, every pair was 3-21 frames short at once (the inputs
    // all near the edge together, the boxes a transfer's phase apart) and
    // three were written off, the master among them, for the one that
    // happened to hold a period - a gap and a shift for nothing. A failing
    // box falls a whole period behind the others; that is the case this is
    // for. All of them short together is the gate's starve, as before.
    if (m_cap_direct && n_live > 1 && min_avail < (unsigned long)frames) {
        const unsigned long behind = 2ul * (m_sample_rate >= 1000.0
                                            ? (unsigned long)(m_sample_rate / 1000.0) : 1ul);
        unsigned long max_avail = 0;
        for (int p = 0; p < m_n_pairs; p++) {
            if (pair_live[p] && pair_avail[p] > max_avail) max_avail = pair_avail[p];
        }
        if (max_avail >= (unsigned long)frames) {
            min_avail = 0xFFFFFFFFul;
            for (int p = 0; p < m_n_pairs; p++) {
                if (!pair_live[p]) continue;
                if (pair_avail[p] < (unsigned long)frames &&
                    max_avail - pair_avail[p] >= behind) {
                    pair_live[p] = 0;
                    n_live--;
                    if (locked && m_cap_k_ok[p]) {
                        // LOCKED: SILENT FOR THIS PERIOD, NOT WRITTEN OFF
                        // (2026-11-19). Its read position goes on with the
                        // count, so when its audio is there it plays on the
                        // same lock - written off, it was placed again at the
                        // others' age off the estimate: measured, the master's
                        // own input, short once, came back 28 frames off for
                        // the rest of the session. A box that has really gone
                        // is caught as not streaming, or muted by the hub.
                        pair_skip[p] = 1;
                        continue;
                    }
                    EmuVirtualSharedState* v = m_cap_view[p];
                    m_cap_placed[p] = 0;
                    m_cap_dry[p]    = 0;
                    m_cap_conn_w[p] = (unsigned long)v->ring_wpos;
                    EMU_DBG_PRINTF("[emusbk_agg] %ls pair %d short (%lu < %ld) while the "
                                   "others are not - written off\n", m_name_w, p,
                                   pair_avail[p], frames);
                    continue;
                }
                if (pair_avail[p] < min_avail) min_avail = pair_avail[p];
            }
        }
    }

    long have = 0;
    if (n_live > 0) {
        // THE RESUME THRESHOLD MUST SIT BELOW THE SERVO'S TARGET.
        //
        // It was the cushion itself - and the hub's trim holds the age
        // AT the cushion, so recovery was a coin flip on which side of
        // its own target the ring happened to be. Losing that toss once
        // leaves the endpoint silent for the whole session: every input
        // read bit-exact zero while `in_age` sat at a healthy 700-800
        // and every counter agreed. The rings had audio in them the
        // whole time - measured with ringpeak on both the raw capture
        // and the aligned ring - and the endpoint was discarding it.
        //
        // Two periods is comfortably above the starve threshold and
        // comfortably below the software clock's target (three buffers,
        // at least 6 ms), so the operating point is never near either edge.
        // Under hardware sync the target is below two periods (CapTarget),
        // and resuming above it would leave every input that much later
        // for good after a starve - nothing servoes a synced age back.
        unsigned long resume = 2ul * (unsigned long)frames;
        if (resume > cushion) resume = cushion;
        // LOCKED, ONE PERIOD (2026-11-19): the read position goes on with
        // the count through a starve, so the ring never piles up behind it
        // to a resume threshold - its steady fill is the target less the
        // commit phase, just under the cushion, and waiting for the cushion
        // could wait for ever. The threshold above guards a consumer whose
        // cursor stands still; this one does not.
        if (locked) resume = (unsigned long)frames;
        // The starve count is the 0 -> 1 edge only; the hysteresis stays
        // silent until the ring rebuilds to `resume`.
        const int gate = EmuRingGate(&m_cap_starved, min_avail,
                                     (unsigned long)frames, resume);
        if (gate < 0 && m_stats[0]) InterlockedIncrement(&m_stats[0]->in_starves);
        if (gate > 0) have = frames;
    }

    // PUBLISH THE AGE, before consuming: how far each cursor trails
    // its ring's head is the alignment observable, and the spread
    // between pairs is the offset between recorded tracks. Measured
    // every period and reported by the panel. Acted on here only in the
    // two bounded ways below - the hold back onto the target under
    // hardware sync, and the software clock's one trim after a placement
    // - because any correction is a cursor jump, a hole in the audio.
    // Only a PLACED pair has an age: before that its cursor is a
    // bookmark, and the pacer and the hub's servo must not steer on it.
    //
    // The age IN TIME, measured as CapturePlace sets it: the head plus
    // what the hub's pump has produced since its last commit. The raw
    // head-minus-cursor sits that phase short and jumps with every
    // commit, so the pacer and the hub's servo, holding it at the target,
    // pulled a pair placed at the target half a pump chunk away from it.
    LARGE_INTEGER age_q, age_f;
    QueryPerformanceCounter(&age_q);
    QueryPerformanceFrequency(&age_f);
    unsigned long age_head[EMU_AGG_MAX_PAIRS];
    unsigned long age_ph  [EMU_AGG_MAX_PAIRS];
    unsigned long age_per [EMU_AGG_MAX_PAIRS];
    int           age_ok  [EMU_AGG_MAX_PAIRS];
    for (int p = 0; p < m_n_pairs; p++) {
        EmuVirtualSharedState* v = m_cap_view[p];
        age_ok[p] = (v && v->streaming && m_cap_placed[p]) ? 1 : 0;
        age_head[p] = age_ph[p] = age_per[p] = 0;
        if (!age_ok[p]) continue;
        LONGLONG hq = 0;
        age_head[p] = EmuRingReadHead(v, &hq, &age_per[p]);
        age_ph[p]   = EmuRingPhaseFrames(age_q.QuadPart, age_f.QuadPart, hq,
                                         age_per[p], (int)m_sample_rate);
    }

    // HELD AT THE TARGET under hardware sync (m_cap_direct) - the input
    // twin of the hub's output lead hold (HubDestFillDirect). Nothing
    // servoes a synced age: a starve held every pair for a period and left
    // the inputs a buffer late (measured 504 -> ~830), which only the
    // pacer's 200 ppm could walk back, over half a minute. Off target by
    // more than three transfers for eight periods running, with the boxes
    // still delivering, every placed pair goes back onto the target
    // together - each by its own head, so they stay aligned.
    // THE MASTER'S AGE decides, not the first pair's: the pacer holds the
    // master's, so only an event moves it. A member on the wrong clock
    // walks against it, and the hub's drift guard has to see that walk -
    // watching that member here would correct it out of sight.
    if (m_cap_direct) {
        const int mp  = MasterPair();
        const int ref = (mp >= 0 && mp < m_n_pairs && age_ok[mp]) ? mp : -1;
        if (ref >= 0) {
            const long age = (long)(age_head[ref] + age_ph[ref] - m_cap_rpos[ref]);
            const long dev = age - (long)cushion;
            const long urb = m_sample_rate >= 1000.0 ? (long)(m_sample_rate / 1000.0) : 1L;
            // THREE TRANSFERS, deliberately not tighter. A hold a quarter
            // transfer wide for 5 s after each snap was tried (2026-11-19)
            // and made it worse: this age reads a transfer off for stretches
            // with the round trip unchanged (measured by loopback), so the
            // tight hold kept "correcting" what was not wrong - seven snaps
            // of ~26 frames in 0.8 s, each re-arming it, the round trip
            // stepping 1156 -> 1127 -> 1174 -> 1195. A snap after a starve can
            // still settle off target (measured +77 frames, for good); that
            // needs an observable that does not jump, not a tighter hold.
            const long tol = 3L * urb;
            const int  live = age_per[ref] > 0 && age_ph[ref] < 2ul * age_per[ref];
            if (locked && m_cap_k_ok[ref]) {
                // LOCKED: the timing is the count's, and the age is not
                // steered on. The SAFETY NET only - frames really lost or
                // gained (a box's capture overflowing in a long stall) leave
                // an age no lock can mend: under one period it would starve
                // for good. Then the old snap, once, and the lock re-recorded.
                // HALF A SECOND, not eight periods (2026-11-19): a box dying on
                // a chain disturbed this reading for a moment - measured "age
                // 168, -336" where the loopback moved 19 frames - and the snap
                // then moved every input off its lock for the session. Frames
                // really lost do not come back, so waiting costs nothing.
                const long safety_periods =
                    (long)(0.5 * m_sample_rate / (double)(frames > 0 ? frames : 1)) > 8
                        ? (long)(0.5 * m_sample_rate / (double)(frames > 0 ? frames : 1)) : 8;
                // A reading that is not live (the box's newest commit a moment
                // late) neither counts nor clears: it cleared, and with commits
                // every half millisecond one late one inside half a second is
                // the rule - the net never fired (measured: 240 frames lost on
                // every box at once, the age at 313 under a 384 period, the
                // inputs starved for the 100 s left of the session).
                const int out_of = age < (long)frames || age > 3L * (long)cushion;
                const int gross  = live && out_of;
                if (gross && ++m_cap_off >= safety_periods) {
                    for (int p = 0; p < m_n_pairs; p++) {
                        if (!age_ok[p]) continue;
                        m_cap_rpos[p] = age_head[p] + age_ph[p] - cushion;
                        if (m_cap_k_ok[p]) m_cap_k[p] = m_cap_rpos[p] - m_fire_count;
                    }
                    m_cap_off     = 0;
                    m_cap_starved = 0;
                    EMU_DBG_PRINTF("[emusbk_agg] %ls inputs re-locked: age %ld, %+ld frames\n",
                                   m_name_w, age, dev);
                } else if (live && !out_of) {
                    m_cap_off = 0;
                }
            } else if (live && m_cap_starved && dev > 0) {
                // BACK FROM A STARVE: onto the target at once, as soon as
                // the target has audio behind it - not after the gate's
                // resume threshold, which left the age wherever the hold
                // happened to end.
                for (int p = 0; p < m_n_pairs; p++) {
                    if (age_ok[p]) m_cap_rpos[p] = age_head[p] + age_ph[p] - cushion;
                }
                m_cap_off     = 0;
                m_cap_starved = 0;
            } else if (live && (dev > tol || dev < -tol)) {
                if (++m_cap_off >= 8) {
                    for (int p = 0; p < m_n_pairs; p++) {
                        if (age_ok[p]) m_cap_rpos[p] = age_head[p] + age_ph[p] - cushion;
                    }
                    m_cap_off     = 0;
                    m_cap_starved = 0;   // on target there is audio to read
                    EMU_DBG_PRINTF("[emusbk_agg] %ls inputs back on target: %+ld frames\n",
                                   m_name_w, dev);
                }
            } else {
                m_cap_off = 0;
            }

            // THE LOCKED START TRIM (2026-11-19). The placement reads every
            // ring's head at one instant, and when that instant falls on a
            // transfer boundary - the master's newest transfer in, a slave's
            // not yet - the age taken is a part transfer off and the lock
            // keeps it for the session: measured, starts 23, 8 and -9 frames
            // off the usual round trip, the master's age in its first seconds
            // reading the same 23, 8 and -9 (8 starts, all within 2 frames of
            // the loopback). So that age is sampled from 0.3 s to 1.3 s after
            // the first placement and every input moves ONCE by its MEDIAN -
            // all together, so the members' alignment is untouched.
            // Tried once before and withdrawn: it trimmed a start whose
            // inputs had been placed on the pacer's own timer grid (fixed
            // above, CapturePlace waits for the count), where the age read 97
            // with the loopback at 57. Hence the bounds: a median past 1.5
            // transfers is not a boundary's transfer and is left alone, as is
            // one under 3 (the reading's own noise). In TRANSFERS, not frames
            // (2026-11-20): bounded at 40 frames, a start a whole transfer late
            // at 44.1 kHz read +48 - the loopback +50 - and was left (and at
            // 96 kHz 40 was under half a transfer). NOT A TRACKER: past
            // the start this age drifts and steps where the loopback does
            // not (measured, +41 with the round trip unchanged after a
            // member rejoined), so it is read once and never again.
            if (locked && m_cap_k_ok[ref] && m_trk_since) {
                const ULONGLONG el = GetTickCount64() - m_trk_since;
                if (m_cap_starved || m_cap_off) {
                    m_trk_since = 0;          // not a quiet start: no trim
                } else if (el >= 300 && el < 1300) {
                    if (live && m_trk_n < (int)(sizeof(m_trk_buf) / sizeof(m_trk_buf[0]))) {
                        m_trk_buf[m_trk_n++] = dev;
                    }
                } else if (el >= 1300) {
                    long adj = 0;
                    if (m_trk_n >= 8) {
                        // Insertion sort: at most 160 readings, once a session.
                        for (int i = 1; i < m_trk_n; i++) {
                            const long x = m_trk_buf[i];
                            int j = i - 1;
                            while (j >= 0 && m_trk_buf[j] > x) {
                                m_trk_buf[j + 1] = m_trk_buf[j];
                                j--;
                            }
                            m_trk_buf[j + 1] = x;
                        }
                        adj = m_trk_buf[m_trk_n / 2];
                    }
                    const long tband = (long)(1.5 * m_sample_rate / 1000.0);   // 1.5 transfers
                    const int  trim  = (adj >= 3 && adj <= tband) || (adj <= -3 && adj >= -tband);
                    if (trim) {
                        for (int p = 0; p < m_n_pairs; p++) {
                            if (!age_ok[p]) continue;
                            m_cap_rpos[p] += (unsigned long)adj;
                            if (m_cap_k_ok[p]) m_cap_k[p] = m_cap_rpos[p] - m_fire_count;
                        }
                    }
                    EMU_DBG_PRINTF("[emusbk_agg] %ls start trim: master's age %+ld (median of "
                                   "%d)%s\n", m_name_w, adj, m_trk_n,
                                   trim ? ", inputs moved" : ", left");
                    m_trk_since = 0;
                }
            }

            // THE MEMBERS ON THE MASTER, FOR kAggAlignMs AFTER A PLACEMENT
            // (2026-10-22). A session started just after a rate change meets
            // a slave still re-locking to the master's new rate: within its
            // first second the slave's ring stepped by 50-90 frames against
            // the master's and stayed there - two tracks recorded that far
            // apart for the whole session (measured, 4 starts in 6, 48 kHz
            // after 44.1). The step is far inside the target hold's three
            // transfers, but the DIFFERENCE between two pairs' ages, read
            // at one instant, is steady within +-2 frames where each age
            // jitters +-30 - so each member is held on the master's age by
            // that difference, to a quarter transfer.
            // Only for that window: past it a member that walks is on the
            // wrong clock, and the hub's drift guard - its base is taken
            // 10 s after a placement (HUB_SYNC_GUARD_ARM_MS) - has to see
            // the walk, not have it corrected out of sight.
            if (live && m_cap_align_since &&
                GetTickCount64() - m_cap_align_since < kAggAlignMs) {
                // A QUARTER of a transfer, at least 8 frames. An eighth was
                // tried (2026-11-20, for a 96 kHz chain start that came out 24
                // off) and was worse: at 96 kHz the difference is not steady
                // to that, and the hold moved members the wrong way - three
                // 96 kHz starts at -40 / -40 / +37.
                const long atol = urb / 4 > 8 ? urb / 4 : 8;
                const long age_ref = (long)(age_head[ref] + age_ph[ref] - m_cap_rpos[ref]);
                for (int p = 0; p < m_n_pairs; p++) {
                    if (p == ref || !age_ok[p]) continue;
                    if (!(age_per[p] > 0 && age_ph[p] < 2ul * age_per[p])) continue;
                    const long d = (long)(age_head[p] + age_ph[p] - m_cap_rpos[p]) - age_ref;
                    if (d <= atol && d >= -atol) {
                        m_cap_align_off[p] = 0;
                    } else if (++m_cap_align_off[p] >= 8) {
                        m_cap_rpos[p]     += (unsigned long)d;
                        m_cap_align_off[p] = 0;
                        // A deliberate move: the lock follows it.
                        if (m_cap_k_ok[p]) m_cap_k[p] = m_cap_rpos[p] - m_fire_count;
                        EMU_DBG_PRINTF("[emusbk_agg] %ls pair %d back on the master: "
                                       "%+ld frames\n", m_name_w, p, d);
                    }
                }
            }
        }
    } else if (m_cap_trim_pending && m_cap_align_since) {
        // THE SOFTWARE CLOCK'S INPUTS START ON TARGET (2026-10-22) - the
        // input twin of the hub's averaged output TRIM (HubDestFill). All
        // pairs are placed at the target together, but each box's capture
        // is still settling its first transfers: at 192 kHz one box's ring
        // came out a transfer (192 frames) short of the other's within
        // 0.2 s of the placement, the converter stage's chunking moved them
        // as much again, and the members' ages sat 250-650 frames apart -
        // which the loopback's member offset followed (1-3 ms) - until the
        // hub's input servo, timid by design, walked them together over
        // 20 s or more. So each pair's age is averaged over
        // kAggTrimAvgMs after a kAggTrimSkipMs settle, and its cursor moves
        // ONCE by mean - target: the pairs together, and on the latency the
        // host was told.
        const ULONGLONG el = GetTickCount64() - m_cap_align_since;
        if (el >= kAggTrimSkipMs) {
            for (int p = 0; p < m_n_pairs; p++) {
                if (!age_ok[p] || !(age_per[p] > 0 && age_ph[p] < 2ul * age_per[p])) continue;
                m_cap_trim_sum[p] += (double)(long)(age_head[p] + age_ph[p] - m_cap_rpos[p]);
                m_cap_trim_n[p]++;
            }
        }
        if (el >= kAggTrimSkipMs + kAggTrimAvgMs) {
            // Any real offset is moved: a quarter transfer (48 frames at
            // 192 kHz) left one pair 35 frames from the other for the
            // session, and the mean of ~100 readings is good to ~10.
            const long ttol = 2;
            for (int p = 0; p < m_n_pairs; p++) {
                if (!age_ok[p] || m_cap_trim_n[p] <= 0) continue;
                const double mean = m_cap_trim_sum[p] / (double)m_cap_trim_n[p];
                const long   adj  = (long)(mean - (double)cushion +
                                           (mean >= (double)cushion ? 0.5 : -0.5));
                if (adj > ttol || adj < -ttol) {
                    m_cap_rpos[p] += (unsigned long)adj;
                    EMU_DBG_PRINTF("[emusbk_agg] %ls pair %d input TRIM: age %.0f -> "
                                   "target %lu, cursor %+ld (n=%ld)\n", m_name_w, p, mean,
                                   cushion, adj, m_cap_trim_n[p]);
                }
            }
            m_cap_trim_pending = 0;
        }
    }

#ifdef EMU_DEBUG
    // ONCE A SECOND, the inputs as the endpoint holds them: each placed
    // pair's age against the target, and the hold's state. A step in the
    // round trip with nothing else logged is read off this (2026-11-19).
    {
        static ULONGLONG s_dbg_ms = 0;
        const ULONGLONG nowd = GetTickCount64();
        if (nowd - s_dbg_ms >= 1000) {
            s_dbg_ms = nowd;
            char line[256];
            int  n = snprintf(line, sizeof(line), "target %lu starved %d off %d |",
                              cushion, m_cap_starved, m_cap_off);
            for (int p = 0; p < m_n_pairs && n > 0 && n < (int)sizeof(line); p++) {
                if (age_ok[p]) {
                    n += snprintf(line + n, sizeof(line) - (size_t)n, " p%d %ld", p,
                                  (long)(age_head[p] + age_ph[p] - m_cap_rpos[p]));
                } else {
                    n += snprintf(line + n, sizeof(line) - (size_t)n, " p%d -", p);
                }
            }
            EMU_DBG_PRINTF("[emusbk_agg] %ls in ages: %s\n", m_name_w, line);
        }
    }
#endif

    for (int p = 0; p < m_n_pairs && m_stats[p]; p++) {
        if (age_ok[p]) {
            InterlockedExchange(&m_stats[p]->in_age,
                (LONG)(age_head[p] + age_ph[p] - m_cap_rpos[p]));
            InterlockedExchange(&m_stats[p]->in_live, 1);
        } else {
            InterlockedExchange(&m_stats[p]->in_age, 0);
            InterlockedExchange(&m_stats[p]->in_live, 0);
        }
    }

    for (int p = 0; p < m_n_pairs; p++) {
        EmuVirtualSharedState* v = m_cap_view[p];
        const int usable = (v && v->streaming && m_cap_placed[p] && !pair_skip[p] &&
                            (locked || m_cap_dry[p] < kAggCapDryLimit) &&
                            (v->sample_rate == 0 ||
                             EmuReadRate(v->sample_rate) == (int)m_sample_rate));
        for (int ch = 0; ch < 2; ch++) {
            const int idx_ch = p * 2 + ch;
            if (idx_ch >= m_n_pairs * 2) break;
            LONG* dst = (LONG*)m_input_infos[idx_ch].buffers[idx];
            if (!dst) continue;
            EmuRingTakeChannelI32(v, m_cap_rpos[p], ch, dst, frames,
                                  usable ? have : 0);
        }
        if (usable) m_cap_rpos[p] += (unsigned long)have;
    }
}


// How far the endpoint's period may be nudged to follow the master.
//
// ±2% is what a virtual endpoint's consumer servo uses, and copying it
// here was a mistake worth spelling out: that servo is absorbing a
// PRODUCER's burst jitter, while this one is tracking a crystal. A
// crystal offset is tens of ppm, so 2% - twenty thousand ppm - gives
// the loop four thousand times more authority than the error it
// corrects, and a proportional-only loop with that much authority
// wanders instead of settling.
//
// 200 ppm is the right order: comfortably above any crystal offset
// (measured here: ±5 ppm steady, worst case the servo's own ±500 rail)
// and small enough that a mis-signed loop drifts slowly enough to be
// caught rather than emptying a cushion in seconds.
#ifndef AGG_PACE_AUTHORITY
#define AGG_PACE_AUTHORITY  200.0e-6
#endif

// Set EMU_AGG_NO_FOLLOW to run the endpoint as a FREE software clock -
// the mixer's model, where nothing is bit-transparent but the cadence
// is perfectly steady. Kept as a switch because which of the two is
// better is a measurement, not an opinion, and the measurement needs
// both halves available in one build.
static int AggFollowEnabled() {
    static int cached = -1;
    if (cached < 0) {
        cached = GetEnvironmentVariableW(L"EMU_AGG_NO_FOLLOW", NULL, 0)
                 ? 0 : 1;
    }
    return cached;
}

// Multiplier for the next period, from the master pair's input age (or,
// with no inputs open, its output depth). THE TIMER'S ONLY: hardware-
// synced, the pacer is clocked by the master's transfers (EmuAggClock) and
// this steers only until the hub counts them, or after it stops; on the
// software clock there is no master and this returns 1.
//
// SIGN: the hub's destination consumes from that ring at the DEVICE's
// rate. If we publish faster than the device drains, the depth grows —
// so a depth above target means slow down, i.e. a LONGER period. Get
// this backwards and the ring empties in seconds; it is the one line
// here worth re-deriving rather than trusting.
double AggregateEndpointDriver::PaceScale() {
    if (!AggFollowEnabled()) return 1.0;
    const int mp = MasterPair();
    if (mp < 0 || mp >= m_n_pairs) return 1.0;
    const EmuAggPairStats* s = m_stats[mp];
    if (!s || !s->out_live || !s->out_master) return 1.0;

    // THE OBSERVABLE IS THE MASTER'S INPUT AGE, not its output depth.
    //
    // Output depth looked like the natural choice and is nearly blind
    // here: for the master the converter queue is zero - it is copied,
    // not converted - so the depth is `avail` alone, which is QUANTISED
    // TO A WHOLE PERIOD. At the 26 ppm this rig actually runs at, that
    // figure moves one step every three minutes, so the loop reported a
    // contented "512, +0 ppm" while the master's capture walked 140
    // frames in 110 seconds. Measured, straight-line, unmistakable.
    //
    // The input age is the same rate difference integrated, in frames,
    // with no quantisation - and it only exists as a clean signal
    // because the master's capture is a straight copy. It is also the
    // quantity we actually want held: the age IS the alignment.
    const long depth = s->in_live ? s->in_age : (s->out_avail + s->out_queue);
    if (depth <= 0) return 1.0;
    const int on_age = s->in_live ? 1 : 0;
    // A NEW OBSERVABLE STARTS A NEW AVERAGE. The inputs go live only once
    // placed, so a session steers on output depth first and input age
    // after; carried across, the depth's average was read against the
    // age's target and nudged the cadence for seconds.
    if (on_age != m_pace_on_age) {
        m_pace_on_age = on_age;
        m_depth_ema   = 0.0;
    }

    // SMOOTH THE MEASUREMENT, then steer on the average.
    //
    // This runs once per period on a depth that the hub updates twice a
    // second, so the raw value is a staircase held for ~100 periods at a
    // time; steering on it directly makes the cadence step whenever the
    // hub happens to publish. zita-ajbridge - the reference for exactly
    // this problem - averages its loop error over a quarter second and
    // holds its ratio within 1 ppm as a result.
    //
    // 0.002 per period is a ~2.7 s time constant at 256/48k: far slower
    // than the publish interval, far faster than a crystal offset
    // changes, which is never.
    m_depth_ema = (m_depth_ema <= 0.0)
                      ? (double)depth
                      : m_depth_ema + 0.002 * ((double)depth - m_depth_ema);

    // THE TARGET IS THE HUB'S CUSHION for this pair, not the first
    // depth we happened to observe.
    //
    // Capturing the observed depth locked the loop to whatever the ring
    // held on the first read - measured at 256 frames, one bare period
    // with no margin - so it held the master exactly at the edge and
    // the ring underran repeatedly while the loop reported itself on
    // target. The cushion is derived from the rate and the period, and
    // the master is never given an alignment bias, so this value does
    // not move with anything this loop does: it cannot chase itself.
    // The age is held at the cushion the endpoint snapped to; the
    // output depth, when that is what we are reduced to, at the hub's
    // published cushion.
    const long target = on_age
        ? (long)CapTarget()
        : s->out_target;
    if (target <= 0) return 1.0;

    double err = (m_depth_ema - (double)target) / (double)target;
    // SIGN. Age grows when the device produces faster than we consume,
    // so an age above target means speed UP - a SHORTER period. Depth
    // grows when we produce faster than the device consumes, which
    // wants the opposite. Getting this backwards empties a ring in
    // seconds, so it is written out rather than folded into a constant.
    if (on_age) err = -err;
    if (err >  1.0) err =  1.0;
    if (err < -1.0) err = -1.0;
    return 1.0 + AGG_PACE_AUTHORITY * err;   // deeper -> longer period
}

// The endpoint's cadence, three ways:
//   - HARDWARE-SYNCED, counted: one period per period of frames the clock
//     master has played (EmuAggClock) - the master's crystal, as a box's
//     own entry is clocked by its own transfers;
//   - HARDWARE-SYNCED, not counted yet (or no longer): the deadline timer
//     below, steered on the master's depth (PaceScale);
//   - SOFTWARE CLOCK: the deadline timer alone - the aggregate is its own
//     clock, and the members are servoed to IT in the hub.
// The timer is the virtual's silent timer in spirit, minus its occupancy
// servo: that one exists because a virtual CONSUMES from a source ring and
// must lock to the producer's rate.
//
// SCHEDULE ON THE IDEAL TIME, never on when the callback returned. The
// bridge paid for this rule three times: anchoring to `now` leaks the
// host's render time into every period and the stream runs slow, which
// is heard as distortion once the device's buffer is overrun.
DWORD WINAPI AggregateEndpointDriver::PaceProc(LPVOID arg) {
    AggregateEndpointDriver* self = (AggregateEndpointDriver*)arg;
    if (!self) return 0;

    double period_ms = (double)self->m_buffer_size * 1000.0 /
                       (self->m_sample_rate > 0 ? (double)self->m_sample_rate
                                                : 48000.0);
    // A GUARD, under every legal period: the smallest buffer is one URB,
    // and at a fractional rate that is just UNDER 1 ms (44 frames at
    // 44.1 kHz = 0.9977 ms). This was a 1.0 ms floor, which ran such a
    // session 0.23% slow against boxes playing the true rate - pinned
    // under hardware sync, so a member starved every ~0.9 s (measured
    // 2026-10-27). The old 64-frame buffer floor had kept it unreached.
    if (period_ms < 0.5) period_ms = 0.5;

    LARGE_INTEGER qpf, qpc;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qpc);
    const double ms_per_tick = 1000.0 / (double)qpf.QuadPart;
    double next_ms = (double)qpc.QuadPart * ms_per_tick;

    timeBeginPeriod(1);
    HANDLE mmcss = EmusbkAudioThreadJoin();
    // Through the precise timer, for the reason the virtual endpoint's
    // silent timer gives: this runs inside the host's process, and a
    // hidden host window makes Windows 11 ignore the 1 ms tick requested
    // above (measured on that timer 2026-09-16: 0.37x). The resolution
    // request stays for the fallback path.
    EmuPreciseTimer pt;
    EmuPreciseTimerOpen(&pt);

    // THE MASTER'S HARDWARE CLOCK (EmuAggClock), while the hub counts it.
    // `hw_base` is the count the last period was fired at; a period is
    // fired each time the master has played one more period's frames.
    int  hw      = 0;
    LONG hw_base = 0;
    const long   per_frames    = self->m_buffer_size > 0 ? self->m_buffer_size : 1;
    const double qpc_per_frame = (double)qpf.QuadPart /
                                 (self->m_sample_rate > 0 ? (double)self->m_sample_rate
                                                          : 48000.0);

    while (true) {
        // CLOCKED BY THE MASTER'S TRANSFERS (owner, 2026-10-27), as a box's
        // own entry is by its own: hardware-synced, the hub counts every
        // frame the clock master plays (HubAggClockService) and signals
        // each count. One period per period of frames played - no timer,
        // no steering, nothing to drift.
        EmuAggClock* k = self->m_clk;
        const int hw_ok = k && self->m_clk_evt &&
                          InterlockedCompareExchange(&k->live, 0, 0) &&
                          InterlockedCompareExchange(&k->rate, 0, 0) ==
                              (LONG)self->m_sample_rate;
        if (hw_ok) {
            if (!hw) {
                hw      = 1;
                hw_base = InterlockedCompareExchange(&k->frames, 0, 0);
                EMU_DBG_PRINTF("[emusbk_agg] %ls: paced by the clock master's "
                               "transfers\n", self->m_name_w);
            }
            HANDLE hs[2] = { self->m_stop_evt, self->m_clk_evt };
            const DWORD wr = WaitForMultipleObjects(2, hs, FALSE, kAggClockTimeoutMs);
            if (wr == WAIT_OBJECT_0) break;
            if (wr != WAIT_OBJECT_0 + 1) {
                // THE COUNTING STOPPED - the master unplugged, its stream
                // gone - with `live` still set: back on the timer, from
                // now, so the host never waits on a clock that is not there.
                hw = 0;
                QueryPerformanceCounter(&qpc);
                next_ms = (double)qpc.QuadPart * ms_per_tick;
                EMU_DBG_PRINTF("[emusbk_agg] %ls: no transfers for %lu ms; "
                               "on the timer\n", self->m_name_w,
                               (unsigned long)kAggClockTimeoutMs);
                continue;
            }
            const LONG     f  = InterlockedCompareExchange(&k->frames, 0, 0);
            const LONGLONG kq = InterlockedCompareExchange64(&k->qpc, 0, 0);
            LONG due = (LONG)((ULONG)f - (ULONG)hw_base);   // the count wraps
            if (due < 0) {                      // a count started anew
                hw_base = f;
                continue;
            }
            if (due > 8 * per_frames) {
                // A STALL on this side (the host's process held off): the
                // periods it missed are gone - one is fired, not a burst
                // the host could not keep up with either. The rings are
                // advanced by what was skipped (PublishSkip), so they stay
                // locked to the count - and the inputs, locked to it too
                // (FillInputs), skip the same frames.
                //
                // WHOLE PERIODS, ON THE GRID (2026-11-19): the count it fires
                // at stays a whole number of periods from where the session
                // began, and the part of a period already played stays due.
                // Restarting the grid at "now" dropped that part - up to a
                // transfer - and the inputs, locked to this count, moved by
                // it: measured, 37 frames short after one 60 ms stall.
                const long n_per   = due / per_frames;            // >= 8
                const unsigned long skipped =
                    (unsigned long)(n_per - 1) * (unsigned long)per_frames;
                const long rem = due - n_per * per_frames;        // stays due
                self->PublishSkip(skipped,
                                  kq - (LONGLONG)((double)(per_frames + rem) * qpc_per_frame));
                EMU_DBG_PRINTF("[emusbk_agg] %ls: stalled - %lu frames skipped, published "
                               "as silence\n", self->m_name_w, skipped);
                hw_base = (LONG)((ULONG)hw_base + (ULONG)skipped);
                due     = per_frames + rem;
            }
            while (due >= per_frames) {
                hw_base = (LONG)((ULONG)hw_base + (ULONG)per_frames);
                due    -= per_frames;
                const long sw_idx = self->m_buffer_idx;
                // The count this period fires at: the inputs' read
                // positions are locked to it (FillInputs, TIME-LOCKED).
                self->m_fire_hw    = 1;
                self->m_fire_count = (unsigned long)(ULONG)hw_base;
                self->FillInputs(sw_idx);
                self->FireBufferSwitch(sw_idx);
                // This period's deadline: when the master had played its
                // last frame - the count's time, less what it played past.
                self->PublishHalf(sw_idx, kq - (LONGLONG)((double)due * qpc_per_frame));
                InterlockedExchange(&self->m_buffer_idx, 1 - sw_idx);
            }
            continue;
        }
        if (hw) {
            // The hub stopped counting (sync lost, the master changed): the
            // timer, from now.
            hw = 0;
            QueryPerformanceCounter(&qpc);
            next_ms = (double)qpc.QuadPart * ms_per_tick;
        }

        // FOLLOW THE MASTER. With a clock master the endpoint is no
        // longer its own clock: its period is stretched or squeezed by
        // up to 2% to hold that member's ring depth, so that member
        // needs no resampling at all and every other one is servoed to
        // it in the hub.
        next_ms += period_ms * self->PaceScale();
        QueryPerformanceCounter(&qpc);
        const double now_ms = (double)qpc.QuadPart * ms_per_tick;
        double delta = next_ms - now_ms;
        if (delta < 0.0) {
            // Behind. Ordinary lateness is CAUGHT UP: fire now and leave
            // next_ms on the ideal grid, so the long-run rate stays
            // exact (see the virtual endpoint's pacer for why). Only a
            // real stall re-anchors.
            if (-delta > EMUSBK_PACER_REBASE_MS) next_ms = now_ms;
            delta = 0.0;
        }
        // DUE NOW is a zero wait - a check of the stop event alone. This
        // was clamped to 1 ms, so a pacer already late still slept a full
        // millisecond and could never catch up: at a 1 ms period (48
        // frames at 48 kHz, a box's smallest buffer) every period cost
        // 1 ms plus the callback, and the stream ran at 0.79x (measured
        // 2026-10-27). The old 64-frame floor had hidden it.
        const DWORD wait_ms = (delta >= 0.5) ? (DWORD)(delta + 0.5) : 0;
        // The handle is re-read every round, as the plain wait did.
        EmuEvent stop_ev;
        stop_ev.h = self->m_stop_evt;
        if (EmuEventWaitPrecise(&stop_ev, &pt, wait_ms)) break;

        const long sw_idx = self->m_buffer_idx;
        // On the timer there is no count to lock the inputs to: the target
        // hold keeps them (FillInputs).
        self->m_fire_hw = 0;
        self->FillInputs(sw_idx);
        self->FireBufferSwitch(sw_idx);
        // This period's deadline - the grid, not when the host returned.
        self->PublishHalf(sw_idx, (LONGLONG)(next_ms / ms_per_tick));
        InterlockedExchange(&self->m_buffer_idx, 1 - sw_idx);
    }

    EmuPreciseTimerClose(&pt);
    EmusbkAudioThreadLeave(mmcss);
    timeEndPeriod(1);
    return 0;
}


// Watch this aggregate's membership while a host has it open.
//
// It does NOT re-shape anything: the channel count belongs to the open
// session and stays put. All it does is notice that the record no
// longer matches what the host was handed, and ask the host to re-open
// - the same answer a rate change gets, and the only one ASIO allows.
//
// ONE request per session. A host that ignores the first will ignore
// the hundredth, and an edit that is saved as several registry writes
// would otherwise fire once per write.
DWORD WINAPI AggregateEndpointDriver::MemberWatchProc(LPVOID arg) {
    AggregateEndpointDriver* self = (AggregateEndpointDriver*)arg;
    if (!self) return 0;

    wchar_t key[256];
    swprintf(key, _countof(key), EMUSBK_REG_AGGREGATES_W L"\\%s",
             self->m_name_w);

    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_NOTIFY | KEY_READ, &h)
            != ERROR_SUCCESS) {
        return 0;   // no record to watch; the endpoint still runs
    }
    HANDLE evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!evt) { RegCloseKey(h); return 0; }

    while (true) {
        ResetEvent(evt);
        if (RegNotifyChangeKeyValue(h, TRUE,
                                    REG_NOTIFY_CHANGE_LAST_SET |
                                    REG_NOTIFY_CHANGE_NAME,
                                    evt, TRUE) != ERROR_SUCCESS) {
            break;
        }
        HANDLE waits[2] = { self->m_stop_evt, evt };
        DWORD wr;
        // A 500 ms poll between registry changes: an externally clocked
        // member is a HARDWARE state and fires no registry event, and it
        // both takes the clock master (ResolveMaster) and dictates the
        // rate (owner's rule 7, 2026-09-27).
        while ((wr = WaitForMultipleObjects(2, waits, FALSE, 500)) == WAIT_TIMEOUT) {
            self->ResolveMaster();
            self->CheckExternalRate();
        }
        if (wr == WAIT_OBJECT_0) break;          // stop()
        if (wr != WAIT_OBJECT_0 + 1) break;      // failed wait; do not spin

        // The clock choice lives under the same key and applies LIVE -
        // no reset, because nothing a host can see changes.
        self->ResolveMaster();

        wchar_t keys[EMU_AGG_MAX_PAIRS][32];
        const int n = EmuAggregateReadMembers(self->m_name_w, keys,
                                              EMU_AGG_MAX_PAIRS);
        // A SETTINGS change counts too, not just a membership one.
        //
        // Rate and buffer now come from the aggregate's settings page,
        // and a host that is already open was handed the OLD ones. A
        // silent registry write would move nothing until the next
        // session - the same trap a bus-rate change has: the value has
        // to travel by the one route ASIO gives us, which is asking the
        // host to re-open.
        //
        // An EDIT, against the values stored when the session started
        // (m_seen_*) - not against what the host runs. A host may pick
        // its own buffer, and plays a file at the file's rate; compared
        // with those, any write under this key (the URB depth, the clock)
        // asked the host to re-open for nothing.
        int settings_moved = 0;
        {
            DWORD buf = 0, rate = 0;
            AggReadPageRateBuffer(self->m_name_w, &buf, &rate);
            if (buf != self->m_seen_buf_reg || rate != self->m_seen_rate_reg) {
                settings_moved = 1;
                self->m_seen_buf_reg  = buf;
                self->m_seen_rate_reg = rate;
            }
        }

        // Only a COUNT change matters to the host: that is what decides
        // the channels it was given. Which device sits behind a pair is
        // the hub's business and it re-points a destination on its own.
        if (((n > 0 && n != self->m_n_pairs) || settings_moved) &&
            InterlockedCompareExchange(&self->m_reset_fired, 1, 0) == 0) {
            EMU_DBG_PRINTF("[emusbk_agg] %ls membership %d -> %d while open;"
                           " asking the host to re-open\n",
                           self->m_name_w, self->m_n_pairs, n);
            if (self->m_callbacks.asioMessage) {
                self->m_callbacks.asioMessage(kAsioResetRequest, 0, NULL, NULL);
            }
        }
    }
    CloseHandle(evt);
    RegCloseKey(h);
    return 0;
}

// =====================================================================
// IASIO — streaming lifecycle
// =====================================================================

ASIOError AggregateEndpointDriver::start() {
    if (!m_initialized)     return ASE_NotPresent;
    if (!m_buffers_created) return ASE_NotPresent;
    if (m_streaming)        return ASE_OK;
    if (m_threads_stuck) {
        strcpy_s(m_lastError, "previous session's threads never exited");
        return ASE_NotPresent;
    }

    // Single-streamer claim on pair 0, the same shape the virtual uses:
    // a host that instantiates the driver twice (engine + settings
    // panel) must not have both instances publishing into one ring.
    {
        EmuVirtualSharedState* s = m_pair_view[0];
        const LONG mypid = (LONG)GetCurrentProcessId();
        const LONG prev  = InterlockedCompareExchange(&s->owner_pid, mypid, 0);
        bool owned = false;
        if (prev == 0) {
            owned = true;
        } else if (prev == mypid) {
            owned = (s->owner_cookie == m_instance_cookie);
        } else {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                   FALSE, (DWORD)prev);
            DWORD ec = 0;
            const bool alive = (h && GetExitCodeProcess(h, &ec) && ec == STILL_ACTIVE);
            if (h) CloseHandle(h);
            if (!alive &&
                InterlockedCompareExchange(&s->owner_pid, mypid, prev) == prev) {
                owned = true;
            }
        }
        if (!owned) {
            // The program by name: a pid means nothing to a person.
            char prog[96];
            EmuPidProgramName((DWORD)s->owner_pid, prog, sizeof(prog));
            snprintf(m_lastError, sizeof(m_lastError),
                     "%s is already in use by %s.", m_name_a, prog);
            // Built by the class factory alone, so always a host's open.
            EmuHostNotice(EMU_HOST_NOTICE_REFUSED, m_name_w, m_lastError);
            return ASE_NotPresent;
        }
        InterlockedExchange(&s->owner_cookie, m_instance_cookie);
    }

    m_stop_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!m_stop_evt) {
        strcpy_s(m_lastError, "CreateEvent failed");
        InterlockedExchange(&m_pair_view[0]->owner_cookie, 0);
        InterlockedExchange(&m_pair_view[0]->owner_pid, 0);
        return ASE_NotPresent;
    }

    // Publish BEFORE the first period, so the hub's next supervisor tick
    // finds a rate and a buffer to size its cushion from rather than a
    // block that says streaming with zeros in it.
    m_sample_position = 0;
    PublishAll(offsetof(EmuVirtualSharedState, sample_rate), (LONG)m_sample_rate);
    PublishAll(offsetof(EmuVirtualSharedState, buffer_frames), (LONG)m_buffer_size);
    PublishAll(offsetof(EmuVirtualSharedState, streaming), 1);

    // Prime both halves so a consumer that attaches immediately finds
    // audio rather than a cushion's worth of silence.
    if (m_callbacks.bufferSwitch || m_callbacks.bufferSwitchTimeInfo) {
        InterlockedExchange(&m_buffer_idx, 0);
        FillInputs(0);
        FireBufferSwitch(0);
        PublishHalf(0, 0);
        InterlockedExchange(&m_buffer_idx, 1);
        FillInputs(1);
        FireBufferSwitch(1);
        PublishHalf(1, 0);
        InterlockedExchange(&m_buffer_idx, 0);
    }

    // The master's clock, before the pacer that reads it exists.
    ClockOpen();
    DWORD tid = 0;
    m_pace_thread = CreateThread(NULL, 0,
        &AggregateEndpointDriver::PaceProc, this, 0, &tid);
    if (!m_pace_thread) {
        CloseHandle(m_stop_evt);
        m_stop_evt = NULL;
        PublishAll(offsetof(EmuVirtualSharedState, streaming), 0);
        InterlockedExchange(&m_pair_view[0]->owner_cookie, 0);
        InterlockedExchange(&m_pair_view[0]->owner_pid, 0);
        strcpy_s(m_lastError, "Pacing thread spawn failed");
        return ASE_NotPresent;
    }

    // Non-fatal if it fails to spawn: audio still runs, the endpoint
    // just will not notice a membership edit made mid-session.
    StatsOpen();
    InterlockedExchange(&m_reset_fired, 0);
    // What an edit is measured against, before the watcher can look.
    AggReadPageRateBuffer(m_name_w, &m_seen_buf_reg, &m_seen_rate_reg);
    m_watch_thread = CreateThread(NULL, 0,
        &AggregateEndpointDriver::MemberWatchProc, this, 0, &tid);

    m_streaming = true;
    EMU_DBG_PRINTF("[emusbk_agg] %ls start: %d pairs @ %ld Hz, %ld frames\n",
                   m_name_w, m_n_pairs, (long)m_sample_rate, m_buffer_size);
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::stop() {
    if (!m_streaming) return ASE_OK;
    if (m_stop_evt) SetEvent(m_stop_evt);

    // A BOUNDED join whose RESULT matters: the pacing thread reads the
    // ASIO buffers and dereferences `this`, so a timeout means leak,
    // never free-and-hope and never TerminateThread.
    // The watcher waits on m_stop_evt too, so it must be joined before
    // that handle is closed - a closed handle can be recycled under a
    // thread still waiting on it, and this one dereferences `this`.
    if (m_watch_thread) {
        if (WaitForSingleObject(m_watch_thread, 5000) == WAIT_OBJECT_0) {
            CloseHandle(m_watch_thread);
        } else {
            InterlockedExchange(&m_threads_stuck, 1);
            EMU_DBG("[emusbk_agg] member watch did not exit; leaking\n");
        }
        m_watch_thread = NULL;
    }
    if (m_pace_thread) {
        if (WaitForSingleObject(m_pace_thread, 5000) == WAIT_OBJECT_0) {
            CloseHandle(m_pace_thread);
        } else {
            InterlockedExchange(&m_threads_stuck, 1);
            EMU_DBG("[emusbk_agg] pacing thread did not exit; leaking\n");
        }
        m_pace_thread = NULL;
    }
    if (!m_threads_stuck && m_stop_evt) {
        CloseHandle(m_stop_evt);
        m_stop_evt = NULL;
    }
    // After the pacer, its only reader.
    if (!m_threads_stuck) ClockClose();

    m_streaming = false;
    // Only once the pacing thread is joined: it is the only reader.
    if (!m_threads_stuck) CaptureDisconnect();
    PublishAll(offsetof(EmuVirtualSharedState, streaming), 0);
    // Release the claim so the next host — or the next instance in this
    // one — can take it.
    if (m_pair_view[0] && OwnsShared()) {
        InterlockedExchange(&m_pair_view[0]->owner_cookie, 0);
        InterlockedExchange(&m_pair_view[0]->owner_pid, 0);
    }
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::controlPanel() {
    // THE SAME PAGE the panel's Devices tab opens, so a host's settings
    // button reaches the aggregate's settings as it reaches a box's (owner,
    // 2026-10-27). Since the suite split's step 5 it opens IN THE PANEL -
    // asked, or started, and this returns at once (EmuAskPanelToOpen), as a
    // box's entry does. What the page changes reaches a running stream as
    // from the panel: the URB depth and poll through the hub, which re-opens
    // the members; the rate and buffer through MemberWatchProc, which asks
    // the host to re-open.
    if (!EmuAskPanelToOpen(EMUSBK_PANEL_OPEN_AGG, m_name_w)) {
        strcpy_s(m_lastError, "the control panel (emusbk_panel.exe) could not be started");
        return ASE_NotPresent;
    }
    return ASE_OK;
}

ASIOError AggregateEndpointDriver::future(long /*selector*/, void* /*opt*/) {
    return ASE_NotPresent;
}

ASIOError AggregateEndpointDriver::outputReady() {
    return ASE_NotPresent;
}
