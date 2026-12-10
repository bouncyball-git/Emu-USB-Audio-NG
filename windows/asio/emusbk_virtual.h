// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_virtual.h — VirtualEndpointDriver class declaration.
//
// A virtual ASIO endpoint exposed by emusbk_asio.dll. Instances are
// constructed by the COM class factory when a DAW opens a CLSID from
// the CLSID_EmuVirtualSlot[] table whose corresponding slot has an
// active Name in HKLM\SOFTWARE\emusbk\VirtualSlots\<i>\Name.
//
// What an instance does, in one paragraph: it presents a stereo ASIO
// endpoint to its host, PUBLISHES every completed output half into its
// own shared ring, and FILLS its input halves from whatever single
// source the routing matrix points at — a peer virtual, the hub's
// mixer bus, or a hardware capture ring. Cadence comes from a routed
// hardware engine when there is one, otherwise from a deadline-paced
// timer. Everything else — mixing, sample-rate conversion, capture
// engines, mixer-to-hardware output — belongs to the routing hub in
// the tray panel (asio/emusbk_hub.cpp, docs/hub-plan.md), so this
// class stays a transport endpoint no matter how complex the graph
// gets.
//
// The consumer side is the delicate part: a cushion behind the live
// edge, underrun hysteresis, a high watermark, and an occupancy servo
// on the paced path. Those rules were paid for in debugging — change
// them only with measurements in hand.

#pragma once

#include "asio_sdk.h"
#include "emusbk_asio.h"     // IASIO declaration
#include "../../engine/emusbk_engine.h"
#include "../../engine/emusbk_limits.h"    // EMUSBK_MAX_DESTINATIONS: an aggregate's members
#include "../../engine/emusbk_clock_retry.h"   // a failed clock-only member's retry
#include "../../engine/emusbk_engine_settings.h" // EmuEngineSettings: the routed box's URB depth and poll

// Cross-process live state for ONE virtual endpoint, published in a named
// file-mapping "Local\emusbk_virtual_state_v3_<hash8>" where <hash8> is the
// FNV-1a hash of the virtual's verbatim HKLM VirtualSlots Name. Every process
// that opens the same virtual (its own host, a host of a routed peer, the
// panel) attaches to the same physical memory.
//
// This is the substrate for phase-2 routing: a DESTINATION virtual in one
// process reads its SOURCE virtual's live sample rate from here to enforce
// the "any direct route obeys the source's sample rate" rule (see README,
// Sample rate & clocking), and later the audio bridge rides the same region.
//
// Mirrors the hardware EmuSharedState pattern (emusbk_asio.h): control fields
// are LONG, written with Interlocked* ops. sample_rate keeps the LAST KNOWN
// rate after stop() — 0 means "never set by any host yet".
//
// The AUDIO RING is the phase-2 bridge transport: the owning endpoint
// (producer) publishes every completed output buffer-half into `ring` as
// interleaved int32 frames and then advances `ring_wpos` (total frames
// produced, monotonically, mod 2^32). It is a BROADCAST ring: consumers
// (destination virtuals routed from this one) each keep their own private
// read cursor and trail `ring_wpos`; nothing in the shared block tracks
// readers, so any number of destinations can tap one source. A consumer
// detects producer restarts / laps by `wpos - cursor > EMU_VRING_FRAMES`
// (unsigned arithmetic) and resnaps to the live edge.
//
// The layout (EmuVirtualSharedState, EMU_VRING_*), the mapping-name
// formats and the hash live in engine/emusbk_contract.h, shared with
// the panel's bridge agent and the ring tools instead of mirrored.

// EMUSBK_PACER_REBASE_MS (every software pacer's stall threshold) lives
// in hub/emusbk_servo.h with the rest of the pacing maths.
#include "../../hub/emusbk_servo.h"

// The per-virtual naming helpers (EmuVirtualStateMapNameA,
// EmuVirtualStatsMapNameA, EmuVirtualOpenEventNameA) and the
// EmuVirtualStats block are in engine/emusbk_contract.h since
// 2026-09-12: they are the cross-process contract, and the hub - shared
// code - uses them.

class VirtualEndpointDriver : public IASIO {
public:
    // slot_idx: index into CLSID_EmuVirtualSlot[]. Diagnostics and the
    //   anonymous-name fallback only — shared regions are keyed by a
    //   hash of the NAME, not by slot.
    // name:    user-given Name from HKLM\SOFTWARE\emusbk\VirtualSlots
    //          \<slot_idx>\Name. Owned by caller, copied here. Null /
    //          empty -> falls back to "Virtual #N (emusbk)".
    VirtualEndpointDriver(int slot_idx, const wchar_t* name);
    virtual ~VirtualEndpointDriver();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG   STDMETHODCALLTYPE AddRef() override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // IASIO
    ASIOBool   init(void* sysHandle) override;
    void       getDriverName(char* name) override;
    long       getDriverVersion() override;
    void       getErrorMessage(char* string) override;
    ASIOError  start() override;
    ASIOError  stop() override;
    ASIOError  getChannels(long* numInputChannels, long* numOutputChannels) override;
    ASIOError  getLatencies(long* inputLatency, long* outputLatency) override;
    ASIOError  getBufferSize(long* minSize, long* maxSize,
                              long* preferredSize, long* granularity) override;
    ASIOError  canSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError  getSampleRate(ASIOSampleRate* sampleRate) override;
    ASIOError  setSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError  getClockSources(ASIOClockSource* clocks, long* numSources) override;
    ASIOError  setClockSource(long reference) override;
    ASIOError  getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override;
    ASIOError  getChannelInfo(ASIOChannelInfo* info) override;
    ASIOError  createBuffers(ASIOBufferInfo* bufferInfos, long numChannels,
                              long bufferSize, ASIOCallbacks* callbacks) override;
    ASIOError  disposeBuffers() override;
    ASIOError  controlPanel() override;
    ASIOError  future(long selector, void* opt) override;
    ASIOError  outputReady() override;

private:
    LONG    m_refCount;
    int     m_slot_idx;
    wchar_t m_name_w[80];          // Unicode name (for diagnostics)
    char    m_name_a[80];          // ASCII for getDriverName (ASIO API is ASCII)
    bool    m_initialized;
    bool    m_buffers_created;
    bool    m_streaming;
    long    m_buffer_size;          // frames per buffer half (createBuffers arg)
    ASIOSampleRate m_sample_rate;
    char    m_lastError[256];

    // Allocated in createBuffers (one buffer pair per output channel),
    // released in disposeBuffers / destructor. The host writes int32
    // samples into these halves; PacketCb reads from the half pointed
    // at by m_buffer_idx, packs to 24-bit, and feeds the iso URB.
    int             m_num_outputs;
    int             m_num_inputs;       // capture channels (fed by the bridge)
    // Both tables are indexed by channelNum over the FULL advertised
    // count, never by position in the host's request; a channel the host
    // did not open has NULL buffers and reads as silence (audit H6).
    ASIOBufferInfo* m_buffer_infos;     // OUTPUT channels by channelNum (PacketCb reads these)
    ASIOBufferInfo* m_input_infos;      // INPUT channels by channelNum (bridge fills these)
    void*           m_buffer_storage;   // single allocation backing all halves

    // Host callbacks captured at createBuffers time.
    ASIOCallbacks   m_callbacks;

    // DAWs require bufferSwitchTimeInfo
    // — firing only legacy bufferSwitch makes them report "ASIO driver is
    // not running". Negotiated in createBuffers via
    // asioMessage(kAsioSupportsTimeInfo), same as the hardware driver.
    // All cadence sites fire through FireBufferSwitch, which dispatches
    // to the right callback and advances the running sample position.
    bool            m_use_time_info;
    LONG64          m_sample_position;   // frames delivered since start()
    void FireBufferSwitch(long idx);

    // The ONE hardware destination a virtual may drive directly. A
    // virtual row holds at most one device column - the matrix evicts
    // to keep it so - and the route resolves to one interface path: a
    // device's own, or an aggregate's sink. Its engine's packet
    // callback is the endpoint's clock: it drives bufferSwitch and
    // flips m_buffer_idx.
    //
    // This used to be an eight-slot fan-out (one engine and worker per
    // ticked column, a "primary" clocking the rest) for a case the
    // matrix has forbidden since a virtual took one column; it was
    // collapsed 2026-09-05 (audit, Phase 3). Multi-destination output
    // is the hub's job, through Mixer Out.
    int             m_n_routed;         // 0 or 1
    EmusbkEngine*   m_engine;
    HANDLE          m_worker;
    long            m_engine_pos;       // frames consumed from the current half
    wchar_t         m_routed_path[256];
    // The routed device's shared state, so a device driven by THIS
    // virtual reports itself as in use. The hub publishes the same block
    // around its own engines; without it a device held by a virtual read
    // as Idle with a blank "In use by", and a failed open elsewhere had
    // no explanation on screen.
    unsigned int    m_routed_hash;      // FNV-1a of instance id
    unsigned int    m_routed_pid;       // its USB product id (the alt picker's per-model rules)
    int             m_play_1ms;         // the alt form the routed engine opened with
    // The routed box's engine settings - its aggregate's for a member
    // (engine/emusbk_engine_settings.h) - as ResolveRoutedHardware last
    // read them, and the URB depth the open engines were given. The route
    // watcher re-opens when they differ, as the box's own Apply would.
    EmuEngineSettings m_routed_es;
    int             m_open_urbs;
    // WHERE ON THE BOX (engine/emusbk_sink_layout.h). A four-channel E-mu
    // is two stereo destinations, and the router's cell picks one.
    //   m_routed_key     the column key the pair is stored under (hw_<hash>);
    //                    empty for an aggregate, whose store means a member
    //   m_routed_req_ch  the channel count resolved from the box's settings -
    //                    what an open asks for, and what the watcher compares
    //   m_routed_out_ch  what the engine actually opened (2 above 96 kHz)
    //   m_routed_pair    0 = 1/2, 1 = 3/4; switched live by the watcher, read
    //                    by the packet callback
    wchar_t         m_routed_key[40];
    // The route's pair is not in what opened (a 3/4 on a stereo stream:
    // silence) and the user was told (PairSilentSay) - once per entry.
    int             m_pair_silent_said;
    void            PairSilentSay();
    int             m_routed_req_ch;
    int             m_routed_out_ch;
    volatile LONG   m_routed_pair;
    HANDLE          m_dev_map;
    EmuSharedState* m_dev_view;

    // AN AGGREGATE IS ONE DEVICE: a route into it runs every member at the
    // session's rate, so the clock master streams whichever pair the cell
    // chose and the slaves stay locked to it. The member that plays is
    // m_engine above; each OTHER member gets a slot in m_clk, whose engine
    // streams silence (ClockCb) with its own device claim.
    //   m_routed_agg          the aggregate the route went through, empty
    //                         for a plain box; set by ResolveRoutedHardware
    //   m_routed_agg_members  its Members record when the engines opened -
    //                         a change re-opens the route whole
    // A clock member that fails is closed ALONE and retried on a slow
    // timer (engine/emusbk_clock_retry.h); the member that plays is left
    // running. A member that is not connected waits on the same timer.
    struct ClockMember {
        wchar_t         key[32];      // its hw_ key
        EmusbkEngine*   eng;          // NULL = not running (waiting on `retry`)
        HANDLE          thread;
        volatile LONG   stop;         // this member's own: ClockCb ends on it
        HANDLE          map;
        EmuSharedState* view;         // its device claim
        unsigned int    hash;         // for the duplex re-check
        unsigned int    pid;
        int             one_ms;       // the alt form it opened with
        EmuClockRetry   retry;
    };
    wchar_t         m_routed_agg[80];
    wchar_t         m_routed_agg_members[512];
    int             m_n_clk;          // slots in use: every member but the one that plays
    ClockMember     m_clk[EMUSBK_MAX_DESTINATIONS];

    HANDLE          m_engines_stop;     // Signals engine workers + silent timer
                                         // to bail. Set/reset by CloseRoutedEngines
                                         // on every routing change. SCOPED to a
                                         // single open/close cycle.
    HANDLE          m_global_stop;      // Signals route-watch + supervisor to
                                         // exit permanently. Set only by stop()
                                         // at full driver shutdown. NEVER reset
                                         // mid-session.
    volatile LONG   m_buffer_idx;       // 0 or 1; half currently being consumed (shared)
    // Latch: the host has already been told this endpoint no longer
    // exists. One notification, not one every supervisor tick — a host
    // that ignores the first will ignore the hundredth.
    volatile LONG   m_gone_reset_fired;
    volatile LONG   m_rate_reset_fired; // latch: kAsioResetRequest already sent for the
                                         // current source-rate mismatch (don't spam the
                                         // host every supervisor poll tick)

    // Set when ANY of this object's threads failed to join inside its
    // timeout. Those threads keep dereferencing `this`, keep waiting on
    // m_global_stop / m_engines_stop / m_route_dirty_event, and keep
    // reading m_src_view and the ASIO buffers. So once it is set:
    //   - stop() must NOT close those events (a closed handle can be
    //     recycled under a thread still waiting on it),
    //   - Release() must NOT delete the object,
    //   - start() must refuse.
    // The object and its threads are deliberately leaked for the life of
    // the process. That costs one instance; the alternative is a
    // use-after-free in a live audio callback.
    volatile LONG   m_threads_stuck;

    // Live-routing watch — fires when HKCU\Software\emusbk\Routing\
    // <our-name>\* changes. Supervisor thread tears down current
    // engines, re-resolves routing, and reopens.
    HANDLE          m_route_watch_thread;
    HANDLE          m_route_dirty_event;
    HANDLE          m_supervisor_thread;
    HANDLE          m_silent_thread;     // Fires bufferSwitch at the buffer
                                          // rate when no routing is active,
                                          // so the host believes audio is
                                          // flowing even with no destinations.
                                          // Mutually exclusive with engine
                                          // workers: supervisor starts engines
                                          // OR silent thread, never both.

    // Engine packet callback. User pointer = this.
    static int PacketCb(void* user, unsigned char* buf,
                        unsigned long bytes, unsigned int frames);

    // Engine worker — runs EngineRun for m_engine.
    static DWORD WINAPI WorkerProc(LPVOID arg);

    // An aggregate's clock-only members (m_clk): silence until the
    // member's own stop, and the thread that runs each one (user/arg =
    // the ClockMember).
    static int ClockCb(void* user, unsigned char* buf,
                       unsigned long bytes, unsigned int frames);
    static DWORD WINAPI ClockThreadProc(LPVOID arg);
    void OpenClockMembers();
    void ServiceClockMembers();
    void TryOpenClockMember(ClockMember* c, const EmusbkDeviceInfo* devs, int n);
    void CloseClockMember(ClockMember* c);

    // Registry-change watcher. Posts m_route_dirty_event whenever
    // HKCU\…\Routing\<our-name>\<anything> changes value or arrives.
    static DWORD WINAPI RouteWatchProc(LPVOID arg);

    // Audio-lifecycle supervisor. Owns the lifecycle of all engines:
    // opens them per current routing, waits for stop OR dirty event,
    // tears down + reopens on dirty.
    static DWORD WINAPI SupervisorProc(LPVOID arg);

    // Fires bufferSwitch at buffer_size/sample_rate intervals so a host
    // gets satisfied callbacks even when no hardware destination is
    // routed. Output goes nowhere (DAW writes the buffer, we just don't
    // consume it). Spawned only when m_n_routed == 0.
    static DWORD WINAPI SilentTimerProc(LPVOID arg);

    // ---- Cross-process shared state (phase 2 substrate) ----
    //
    // OUR mapping — created/attached in the constructor, written through
    // on setSampleRate / createBuffers / disposeBuffers / start / stop.
    // m_shared always points at valid memory: the mapping view when
    // available, else m_shared_fallback (process-local, so write sites
    // never need a null check). Torn down in the destructor.
    HANDLE                m_shared_mapping;
    // "Endpoint is open" token, held for exactly this instance's life.
    // Its whole value is that we do NOT keep it alive on anyone else's
    // behalf, so a probe of it reflects real hosts only.
    HANDLE                m_open_event;
    EmuVirtualSharedState m_shared_fallback;
    EmuVirtualSharedState* m_shared;

    // Compose "Local\emusbk_virtual_state_v3_<hash8>" for a virtual's
    // verbatim VirtualSlots Name. Static so a destination instance can
    // build its SOURCE's mapping name too (task: source-rate lookup).
    static void VirtualStateMapName(const wchar_t* name,
                                    char* out, size_t cch);

    void SetupSharedState();      // ctor: create/attach our mapping
    void TeardownSharedState();   // dtor: unmap + close

    // Stream-claim helpers (owner_pid + owner_cookie in shared state).
    LONG m_instance_cookie;       // random nonzero, fixed per instance
    bool OwnsShared() const;      // we hold the stream claim
    bool MayWriteShared() const;  // unclaimed, or claimed by us

    // ---- Audio bridge (phase-2 item 2) ----
    //
    // Producer side: after the host refills a buffer half (bufferSwitch
    // returned), BridgePublishHalf interleaves that half's OUTPUT
    // channels into our shared ring and advances ring_wpos. Runs on
    // whichever thread drives the cadence (primary engine worker or the
    // silent timer) — exactly one at a time by supervisor design.
    //
    // Consumer side: just BEFORE firing bufferSwitch(idx),
    // BridgeFillInputs copies the next buffer_frames from our SOURCE
    // virtual's ring into our INPUT halves for idx (silence-padding on
    // underrun, resnapping to the live edge if lapped). The source
    // connection is cached (m_src_*) and re-established lazily; the
    // supervisor drops it on routing changes so a new source is picked
    // up on the next fill.
    void BridgePublishHalf(long idx);
    // `clocked`: this fill runs on a device's clock (PacketCb), or on the
    // timer while it follows a clocked consumer - so our SOURCE may follow
    // us (PacePublish).
    void BridgeFillInputs(long idx, int clocked);
    void BridgeConnectSource();      // resolve + map our source's shared state
    void BridgeDisconnectSource();   // unmap + reset cursor/retry state
    unsigned long BridgeCushionFrames() const;   // jitter cushion (frames)
    // Member-aware cushion: scales with the PRODUCER's burst size (its
    // published buffer_frames, converted to our rate when rates differ).
    unsigned long CushionForView(const EmuVirtualSharedState* v,
                                 long v_rate) const;
    int  m_src_starved;                          // single-source hysteresis
    // Consumer-side dropout counter, published for the status pane. See
    // EmuVirtualStats: a separate mapping, created lazily by whichever
    // instance is actually CONSUMING, and simply absent when an older
    // driver holds the endpoint.
    void EnsureStatsBlock();
    HANDLE            m_stats_mapping;
    EmuVirtualStats*  m_stats;

    HANDLE                 m_src_mapping;   // source virtual's mapping (read-only)
    EmuVirtualSharedState* m_src_view;      // mapped view of the source's state
    unsigned long          m_src_rpos;      // OUR read cursor into the source ring
    unsigned int           m_src_retry;     // rate-limits reconnect attempts
    volatile LONG          m_src_occupancy; // ring frames available after the last
                                            // fill; -1 = no source connected. Read
                                            // by the silent timer's pace controller.

    // ---- Follow the consumer (EmuVirtualPace, engine/emusbk_contract.h) ----
    //
    // CONSUMER side: our SOURCE's pace block, mapped in BridgeConnectSource
    // when the source is another virtual. While we run on a clock we claim
    // it and publish our read cursor after every take (PacePublish), so the
    // source's timer can run at our clock instead of the PC's. Released in
    // BridgeDisconnectSource (cadence threads joined).
    //
    // The PRODUCER side needs no member: the silent timer opens OUR block
    // read-only and follows whoever claimed it (SilentTimerProc).
    HANDLE                 m_pace_mapping;
    EmuVirtualPace*        m_pace;
    HANDLE                 m_pace_event;    // signalled at every take (lockstep)

    // ---- This endpoint's settings (EMUSBK_REG_ENDPOINTS_FMT_W) ----
    // Its buffer in whole ms (0 = the default) and Force, read fresh by
    // getBufferSize / createBuffers. m_ep_* are what the host was offered
    // when it built its buffers: the supervisor's poll asks it to rebuild
    // (kAsioResetRequest, once - m_bufset_reset_fired) when the panel
    // changes them.
    void ReadEndpointSettings(unsigned long* ms, int* force) const;
    unsigned long          m_ep_ms;
    int                    m_ep_force;
    volatile LONG          m_bufset_reset_fired;
    void PacePublish(int clocked);
    void PaceRelease();

    // There is deliberately NO mixer or capture machinery here. The hub
    // publishes its mixer bus and each device's capture as ordinary
    // rings ("MixerOut", "hw_<8hex>"), so those sources arrive through
    // the same consumer path as a peer virtual and this class needs no
    // notion of members, resamplers or devices.

    // Supervisor bookkeeping: last RESOLVED input-source name, so the
    // 500 ms poll can fire the dirty cycle when our source assignment
    // changes under OTHER rows' registry keys (Routing\<R>\vin_<us> /
    // Routing\MixerOut\vin_<us>), which our RouteWatch key can't see.
    // m_sup_src_have == -1 means "not sampled yet" (first poll records
    // without firing).
    wchar_t        m_sup_src_name[80];
    int            m_sup_src_have;


    // Helper: read HKCU routing for our virtual and fill m_routed_path
    // with its one interface path. Returns 1, or 0 when nothing is
    // routed (silent stream).
    int ResolveRoutedHardware();

    // Who feeds OUR input column? Checks the MixerOut row first
    // (returns the literal name "MixerOut" — the hub publishes the bus
    // into that ring, phase C), then scans every active virtual slot R
    // (R != us) for HKCU\…\Routing\<R>\vin_<our-name> = 1. The panel's
    // single-source radio guarantees at most one holder. Returns 1 and
    // fills out_name, or 0 when nothing is routed into our input.
    int ResolveSourceVirtualName(wchar_t* out_name, size_t cch);

    // Live sample rate of the virtual feeding our input, read from its
    // cross-process shared state. Returns 0 when there is nothing to
    // enforce: no source routed, source host not running (its mapping
    // doesn't exist), or the source is not currently STREAMING — only a
    // live source imposes its clock (first-started-wins in duplex pairs).
    long ReadSourceRate();
    // Bus rate when this endpoint is a mixer member, else 0. Takes
    // precedence over ReadSourceRate: a member is resampled onto the bus
    // by a converter whose ratio is fixed, so any other rate walks.

    // Helpers used by SupervisorProc — open/close all routed engines.
    int OpenRoutedEngines();
    void CloseRoutedEngines();
};
