// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_aggregate.h — AggregateEndpointDriver class declaration.
//
// One ASIO endpoint presenting the channels of SEVERAL E-mu boxes at
// once, so a DAW can address each interface's pair separately instead of
// receiving the mixer's sum. See docs/aggregate-plan.md.
//
// The idea that makes it cheap: an 8-channel aggregate is FOUR STEREO
// RINGS, not one 8-channel ring. EMU_VRING_CHANNELS stays 2, the shared
// mapping keeps its layout, and every consumer that already reads a
// virtual's ring reads these unchanged — so the hub's multi-destination
// consumer is reused verbatim: one HubDest per member, each pointed at one
// pair's ring (servoed on the software clock; pinned, no converter, when
// hardware-synced). Nothing here opens a device or runs a converter; the
// only clock work here is the pacer's (PaceProc): the master's transfers
// when synced, a timer otherwise.
//
// This class is therefore a PRODUCER and nothing else. It publishes
// channel pair `i` of the host's output into the ring named
// `<aggregate>#<i>`, and the hub plays that ring to member `i`.
//
// DUPLEX as of phase 3. Each member's capture is published by the hub
// as a ring named by its `hw_` key — the same ring a mixer member reads
// — so the input side is a consumer of N of those, one per pair, and
// needs no engines or devices here either.
//
// ALIGNMENT: the pairs move TOGETHER - one call publishes every output
// pair, and one decision per period advances every input cursor - and they
// START together: the hub places every member's output in one pass
// (HubAggPlaceCursors), and CapturePlace places every input at one age,
// held on the master's under hardware sync and trimmed once on the
// software clock (FillInputs).

#pragma once

#include "asio_sdk.h"
#include "emusbk_asio.h"       // IASIO declaration
#include "emusbk_virtual.h"    // EmuVirtualSharedState + the ring rules
#include "../../engine/emusbk_limits.h"

#include "../../hub/emusbk_aggregate_cfg.h"   // names, readers, EmuAggPairStats

class AggregateEndpointDriver : public IASIO {
public:
    AggregateEndpointDriver(int slot_idx, const wchar_t* name);
    virtual ~AggregateEndpointDriver();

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
    wchar_t m_name_w[80];
    char    m_name_a[80];
    bool    m_initialized;
    bool    m_buffers_created;
    bool    m_streaming;
    long    m_buffer_size;
    ASIOSampleRate m_sample_rate;
    char    m_lastError[256];

    // Members, resolved at construction. The COUNT is what decides the
    // channel count, so it is fixed for the life of the instance: ASIO
    // cannot change a channel count on an open driver, and a host that
    // opened 8 channels must not have 6 underneath it. A membership edit
    // therefore takes effect at the host's next open, exactly as a
    // rename does.
    int     m_n_pairs;
    wchar_t m_member_keys[EMU_AGG_MAX_PAIRS][32];

    int             m_num_outputs;
    int             m_num_inputs;
    // BOTH tables are indexed by channelNum, never by request order —
    // the index picks which member the audio belongs to.
    ASIOBufferInfo* m_buffer_infos;    // OUTPUT channels
    ASIOBufferInfo* m_input_infos;     // INPUT channels
    void*           m_buffer_storage;

    ASIOCallbacks   m_callbacks;
    bool            m_use_time_info;
    LONG64          m_sample_position;
    volatile LONG   m_buffer_idx;
    volatile LONG   m_threads_stuck;

    // One shared block per PAIR. Pair 0 additionally carries the stream
    // claim for the whole endpoint: the pairs are published by one
    // thread in one instance, so one claim covers them all, and putting
    // it anywhere else would invite two instances each owning "their"
    // half of one aggregate.
    HANDLE                 m_pair_map[EMU_AGG_MAX_PAIRS];
    EmuVirtualSharedState* m_pair_view[EMU_AGG_MAX_PAIRS];
    HANDLE                 m_open_event[EMU_AGG_MAX_PAIRS];
    EmuVirtualSharedState  m_pair_fallback[EMU_AGG_MAX_PAIRS];
    LONG                   m_instance_cookie;

    // Which pair is the clock master, or -1 for the software clock. A master
    // exists only while the aggregate is hardware-SYNCED (owner, 2026-10-20):
    // then every member is pinned at unity in the hub, and THIS endpoint's
    // cadence is the master's own transfers (EmuAggClock) - or, until the hub
    // counts them, its timer steered on the master's depth (PaceScale).
    int    m_master_pair;
    // ONE READ of m_master_pair (audit 2 A6). The member watch writes it
    // while the pace thread and the host's calls read it as "check the
    // bounds, then index m_stats / m_lat_cal / age_ok with it"; read twice,
    // a write of -1 between the two indexes [-1]. Every check-then-index
    // site takes this into a local.
    int    MasterPair() const { return *(volatile const int*)&m_master_pair; }
    // The frames a stall skipped, published as silence so every ring stays
    // locked to the master's count (PaceProc, hardware-synced).
    void   PublishSkip(unsigned long n, LONGLONG ideal_qpc);
    // MUTED BY THE HUB (EmuAggPairStats.out_muted, owner 2026-11-19): hardware
    // mode and this pair's box does not have the master's clock. Its inputs
    // are left out of the all-or-nothing read and re-placed at the others'
    // age once it clears. A plain volatile read of a block the hub writes.
    bool   PairMuted(int p) const {
        return p >= 0 && p < EMU_AGG_MAX_PAIRS && m_stats[p] &&
               *(volatile const LONG*)&m_stats[p]->out_muted != 0;
    }
    double m_depth_ema;       // smoothed master depth — see PaceScale

    HANDLE m_stop_evt;      // stops the pacing thread AND the watcher
    HANDLE m_pace_thread;

    // THE CLOCK MASTER'S HARDWARE CLOCK (EmuAggClock): created here at
    // start, counted by the hub in the master's own USB callback. While
    // its `live` is set the pacer fires one period per period of frames
    // the master has played, instead of on its timer. Opened before the
    // pacer starts, closed after it is joined (its only reader).
    HANDLE       m_clk_map;
    EmuAggClock* m_clk;
    HANDLE       m_clk_evt;
    void ClockOpen();
    void ClockClose();

    // Membership watch. The channel count is fixed at construction -
    // ASIO cannot change one on an open driver - so an edit made while
    // a host holds the endpoint can only be honoured by asking that
    // host to re-open. Without this the DAW keeps the old channel count
    // with nothing on screen explaining why the member it just added is
    // not there.
    HANDLE        m_watch_thread;
    volatile LONG m_reset_fired;   // one request per session, not one per edit
    // The page's rate and buffer as stored when this session started: an
    // EDIT of either asks the host to re-open. Compared against these, not
    // against what the host runs - a host free to pick its own buffer is
    // not a settings change, and any other edit under the key (the URB
    // depth, the clock) would have reset it.
    DWORD         m_seen_buf_reg;
    DWORD         m_seen_rate_reg;

    // An externally clocked member's rate (CheckExternalRate, watcher only).
    int           m_ext_raw_hz;      // last reading, 0 = none dictated
    ULONGLONG     m_ext_since_ms;    // when it last changed
    volatile LONG m_ext_reset_fired; // one request per mismatch
    void CheckExternalRate();

    // Capture consumer, one per pair: the hub publishes each member's
    // input as a ring named by its hw_ key, and we trail it.
    HANDLE                 m_cap_map[EMU_AGG_MAX_PAIRS];
    EmuVirtualSharedState* m_cap_view[EMU_AGG_MAX_PAIRS];
    unsigned long          m_cap_rpos[EMU_AGG_MAX_PAIRS];
    unsigned int           m_cap_retry;
    int                    m_cap_starved;   // ONE flag for all pairs
    // Consecutive periods each pair has failed to supply. A pair whose
    // producer has stopped must not hold the others silent for ever —
    // see the exclusion rule in FillInputs.
    unsigned int           m_cap_dry[EMU_AGG_MAX_PAIRS];
    // PLACEMENT (2026-10-22). A pair is read only once its cursor has been
    // placed: every pair together at the target age, or a pair joining
    // later at the age the placed ones hold - so the members' tracks start
    // aligned and every start has the same input latency. `conn_w` is the
    // head when the ring was mapped (or the realign / write-off that reset
    // it): frames from there on are known to exist, frames before it are
    // not, so a cursor is never placed behind it.
    int                    m_cap_placed[EMU_AGG_MAX_PAIRS];
    unsigned long          m_cap_conn_w[EMU_AGG_MAX_PAIRS];
    ULONGLONG              m_cap_wait_since;   // first ring mapped, 0 = none
    ULONGLONG              m_cap_count_wait;   // a first placement waiting for the count, 0 = none
    ULONGLONG              m_cap_session_ms;   // first connect try, 0 = none
    // READING THE BOXES' OWN CAPTURE RINGS (hardware sync, 2026-10-22).
    // While synced the aligned ring is a straight copy of the box's, made
    // by the hub's pump up to a millisecond later - time a synced aggregate
    // cannot spend and still have its master's latency. So it reads the
    // box's ring itself; the aligned (servoed) ones on the software clock.
    // Switching re-maps and re-places every pair.
    int                    m_cap_direct;
    int                    m_cap_off;     // consecutive periods off target (FillInputs)
    // THE MEMBERS HELD ON THE MASTER AFTER A PLACEMENT (hardware sync): for
    // kAggAlignMs from `align_since` (the last placement, 0 = none) each
    // pair's age is held on the master pair's (FillInputs); `align_off`
    // counts its consecutive periods off it.
    ULONGLONG              m_cap_align_since;
    int                    m_cap_align_off[EMU_AGG_MAX_PAIRS];
    // TIME-LOCKED INPUTS (hardware sync, paced by the master's count;
    // 2026-11-19): each placed pair's read position is the fire count plus
    // `cap_k`, set where the position is placed or deliberately moved
    // (FillInputs, CapturePlace). A starve then costs the audio it lacks and
    // never moves the timing - no snap off an age that jumps.
    unsigned long          m_cap_k[EMU_AGG_MAX_PAIRS];
    int                    m_cap_k_ok[EMU_AGG_MAX_PAIRS];
    // Set by the pacer before each FillInputs: paced by the master's
    // count, and that count (hw_base) for this period.
    int                    m_fire_hw;
    unsigned long          m_fire_count;
    // THE LOCKED START TRIM (hardware sync; FillInputs): the master's input
    // age sampled for a second after a session's first placement, its MEDIAN
    // moving every input once. `trk_since` = that placement, 0 = none due.
    ULONGLONG              m_trk_since;
    long                   m_trk_buf[160];
    int                    m_trk_n;
    // ...and on the SOFTWARE clock, each pair's age averaged from
    // `align_since` and the cursor trimmed onto the target once by its mean
    // (FillInputs); `trim_pending` until then.
    int                    m_cap_trim_pending;
    double                 m_cap_trim_sum[EMU_AGG_MAX_PAIRS];
    long                   m_cap_trim_n[EMU_AGG_MAX_PAIRS];

    // Each member's model and own latency calibration, cached for
    // getLatencies (EmuDeviceLatencyInfo enumerates devices): valid while
    // the rate and the alt form they were read for are unchanged. pid 0 =
    // not connected.
    unsigned int           m_lat_pid[EMU_AGG_MAX_PAIRS];
    long                   m_lat_cal[EMU_AGG_MAX_PAIRS];
    int                    m_lat_rate;       // 0 = not read
    int                    m_lat_alts;       // the alt form m_lat_cal was read for
    int                    m_pace_on_age;      // PaceScale's observable, -1 = none yet
    // The hub's out_realign last acted on (pair 0's stats block), and
    // whether one has been seen: the first value read is the baseline, not
    // a request. A change = hardware sync returned; every input cursor is
    // snapped together (HubAggRealign, FillInputs).
    LONG                   m_realign_seen;
    int                    m_realign_known;

    void FillInputs(long idx);
    void CapturePlace();        // place the pairs that are ready (FillInputs)
    unsigned long CapTarget() const;   // the input age placed at and held to
    void CaptureConnect();      // map any member ring not yet mapped
    void CaptureDisconnect();   // unmap all of them

    // Per-pair measurement blocks. Created HERE at start (StatsOpen); the
    // hub only opens them (HubAggPublishStats), so a block it cannot open
    // means no host holds the aggregate. Absent simply means "not available".
    HANDLE           m_stats_map[EMU_AGG_MAX_PAIRS];
    EmuAggPairStats* m_stats[EMU_AGG_MAX_PAIRS];
    void StatsOpen();
    void StatsClose();

    void SetupSharedState();
    void TeardownSharedState();
    bool OwnsShared() const;
    bool MayWriteShared() const;

    // Publish one refilled half: pair `i` takes output channels 2i and
    // 2i+1. Producer side of the ring contract in emusbk_virtual.h.
    // `ideal_qpc` stamps the commit with the period's IDEAL instant (the
    // timer's deadline, or the instant the master had played the period's
    // last frame), so the hub's placement never sees the host's render
    // time; 0 = now (the two priming halves in start()).
    void PublishHalf(long idx, LONGLONG ideal_qpc);
    void ResolveMaster();        // re-read the clock setting, live
    double PaceScale();          // timer only: period multiplier that follows the master
    void FireBufferSwitch(long idx);
    // Write a value into every pair's block, so a consumer that opens
    // any one of them sees the same rate, buffer and streaming state.
    void PublishAll(size_t field_offset, LONG value);

    static DWORD WINAPI PaceProc(LPVOID arg);
    static DWORD WINAPI MemberWatchProc(LPVOID arg);
};
