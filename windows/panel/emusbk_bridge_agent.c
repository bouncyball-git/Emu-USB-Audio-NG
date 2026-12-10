// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_bridge_agent.c — the bridge agent: the user-mode half of
// emusbk_bridge.sys. Hosted by the hub service, emusbk_hubd.exe.
//
// See emusbk_bridge_agent.h for what a bridge is, and
// kernel/bridge/emubridge_ioctl.h for the contract with the driver.
//
// Moved out of the panel on 2026-09-17 (docs/windows-hubd-plan.md, step 5)
// as it was, split from the session probes the panel keeps
// (emusbk_panel_bridge.c). What changed in the move: the device claim
// (below, from the panel's emusbk_panel_shared.c) and the readouts, which
// the panel now reads from the bridge status block this file publishes.
//
// One agent per bridge, two threads:
//
//   RENDER   driver -> ring.  Windows applications play into the
//            endpoint; the driver completes one READ_RENDER per period
//            with that period's int32 stereo audio; the agent publishes
//            it into the bridge's ring. The hub reads that ring as an
//            ordinary mixer member or mesh source, with no idea it is
//            not a DAW.
//
//   CAPTURE  ring -> driver.  Windows applications record from the
//            endpoint; the agent trails whatever source the matrix has
//            routed INTO the bridge (MixerOut, a virtual, a hardware
//            capture row) and hands one period at a time to the driver
//            through WRITE_CAPTURE.
//
// Both directions are paced by the DRIVER's clock: the pended requests
// are the buffer, and a completion is the tick. The agent never sleeps
// on a timer of its own while a stream is running.
//
// The WASAPI loopback stand-in that preceded this is gone, as the
// design said it must be: it tapped the DEFAULT device, inherited its
// clock, and could not carry the capture direction at all.

#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <stdarg.h>   // BridgeHwLog

#include "emusbk_bridge_agent.h"
#include "emusbk_bridge_status.h"
#include "../../engine/emusbk_limits.h"
#include "../../engine/emusbk_engine.h"   // direct Bridge -> hardware route
#include "../../engine/emusbk_ratemeter.h" // device-rate feed-forward
#include "../../engine/emusbk_contract.h" // ring layout, names, hash
#include "../../engine/emusbk_sink_layout.h" // which pair of a four-channel box a route plays
#include "../../engine/emusbk_engine_settings.h" // the URB depth and poll every open obeys
#include "../../engine/emusbk_box_hold.h"   // rule A: a host holds a box's own entry
#include "../../engine/emusbk_clock_retry.h" // a failed clock-only member's retry
#include "../../engine/emusbk_notice.h"      // EmuSinkPairSilentNotice: a silent 3/4 route
#include "../../model/emusbk_model.h"       // AggregateMembersGet: a routed aggregate's boxes
#include "../../hub/emusbk_hub.h"           // EmusbkHubDeviceClaim: the hub's claim count
#include "../../hub/emusbk_aggregate_cfg.h" // an aggregate cell's member
#include "../kernel/bridge/emubridge_ioctl.h"

// The ring a bridge publishes into IS a virtual endpoint's ring: same
// layout (EmuVirtualSharedState, engine/emusbk_contract.h), same name
// format, same hash. It used to be mirrored here because the header
// that held it was C++; the contract header is C.
#define BR_VRING_FRAMES   EMU_VRING_FRAMES
#define BR_VRING_CHANNELS EMU_VRING_CHANNELS
typedef EmuVirtualSharedState BridgeRing;

static unsigned int BridgeHashW(const wchar_t* s) {
    return EmuFnv1aHashW(s);
}

// =====================================================================
// DEVICE CLAIM published for a direct Bridge -> hardware route.
//
// Moved here from the panel with the agents (it was emusbk_panel_shared.c's
// PanelDeviceClaimPublish / Release); the logic is unchanged.
//
// A bridge that drives a device directly opens it from this process, so
// nothing else was announcing it: the Devices tab read all zeros while
// audio was flowing, showing the saved rate rather than the real one and
// no holder at all. Worse, a DAW opening that device got a bare sharing
// error instead of a sentence naming what has it.
//
// The claim goes through the hub's refcount (EmusbkHubDeviceClaim), linked
// into this service with the hub itself, so a bridge route and a hub capture
// on one device share one count. It used to be bound by name from the
// loaded DLL (GetModuleHandle); since the hub runs from the service's own
// copy (docs/hub-move-plan.md, step 2), the DLL's would be a second table.
//
// hub_claim is set, and that is correct rather than convenient: this
// process holds the device, it is not shareable in any useful way, and a
// DAW must be refused outright rather than given the playback-only
// fallback. The Devices tab then labels the row from the MATRIX, which
// names the bridge - "Bridge1 out" - so the user is told which tick to
// clear.
//
// The mapping is created READ-WRITE: this process owns a device block here
// rather than reporting one.
// =====================================================================
#define BR_CLAIM_SLOTS 8

typedef struct {
    unsigned int    hash;      // 0 = free
    HANDLE          map;
    EmuSharedState* view;
} BridgeDevClaim;

static BridgeDevClaim g_dev_claims[BR_CLAIM_SLOTS];

static void BridgeDeviceClaimPublish(const wchar_t* instance_id, int rate, int frames) {
    if (!instance_id || !instance_id[0]) return;
    const unsigned int hash = BridgeHashW(instance_id);

    BridgeDevClaim* c = NULL;
    for (int i = 0; i < BR_CLAIM_SLOTS; i++) {
        if (g_dev_claims[i].hash == hash) { c = &g_dev_claims[i]; break; }
    }
    if (!c) {
        for (int i = 0; i < BR_CLAIM_SLOTS; i++) {
            if (!g_dev_claims[i].hash) { c = &g_dev_claims[i]; break; }
        }
        if (!c) return;
        char map_name[80];
        snprintf(map_name, sizeof(map_name),
                 EMUSBK_DEVICE_STATE_MAP_FMT_A, hash);
        wchar_t map_w[80] = {0};
        if (!MultiByteToWideChar(CP_ACP, 0, map_name, -1, map_w, 80)) return;
        // FULL sizeof: creating it smaller than the DLL expects would make
        // the DLL's own MapViewOfFile fail, and the block read as absent.
        c->map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                    0, sizeof(EmuSharedState), map_w);
        if (!c->map) return;
        c->view = (EmuSharedState*)MapViewOfFile(c->map, FILE_MAP_ALL_ACCESS,
                                                 0, 0, sizeof(EmuSharedState));
        if (!c->view) { CloseHandle(c->map); c->map = NULL; return; }
        c->hash = hash;
    }
    EmuSharedState* d = c->view;
    if (!d) return;

    // Through the hub's refcount. Writing the flags here instead put TWO
    // claim systems on one block: this one held the device for a Bridge ->
    // hardware route, the hub's count knew nothing about it, and releasing
    // a capture on the same device took the count to zero and cleared
    // streaming out from under a route that was still playing.
    EmusbkHubDeviceClaim(instance_id, rate, frames, 1);
}

static void BridgeDeviceClaimRelease(const wchar_t* instance_id) {
    if (!instance_id || !instance_id[0]) return;
    const unsigned int hash = BridgeHashW(instance_id);
    for (int i = 0; i < BR_CLAIM_SLOTS; i++) {
        BridgeDevClaim* c = &g_dev_claims[i];
        if (c->hash != hash) continue;
        if (c->view) {
            // Cleared, not left to rot: this block outlives us only if
            // something else holds a view, and a stale "streaming" would
            // make the Devices tab claim a device is in use forever.
            //
            // Through the refcount, so this only clears when the LAST
            // holder lets go - the hub may still have a capture or a
            // destination on the same device.
            EmusbkHubDeviceClaim(instance_id, 0, 0, 0);
            UnmapViewOfFile(c->view);
        }
        if (c->map) CloseHandle(c->map);
        c->hash = 0;
        c->map  = NULL;
        c->view = NULL;
        return;
    }
}

// Requests kept in flight per direction.
//
// This is a DURATION, not a count: what matters is how long this process
// can be descheduled before the driver's clock reaches a period with
// nothing pended and drops it - a hole in the audio, heard as a click.
//
// It was 4, chosen when the driver completed one request per PACKET.
// Slicing the packet (StreamEngine.cpp) made a period ~6.7 ms instead of
// ~53 ms, which quietly cut the tolerance from 213 ms to 27 ms without
// anyone choosing that - and 27 ms is well within reach of a tray
// process that walks SetupDi every couple of seconds.
//
// 32 restores the original coverage at the new period. The buffers are
// sized from the period the driver reports for the stream (see
// BridgeBufsEnsure), so the count costs 32 x one period per direction -
// about 120 KB at Windows' 10 ms / 48 kHz - not 32 x the worst case.
//
// RENDER keeps all 32 in flight: an empty request costs nothing. CAPTURE
// does not - its requests carry audio, so each one in flight is a period
// of latency, and it keeps only the measured BridgeCapDepth of them.
#define BR_PENDED 32

// HOW LONG A BOX THAT HAS REAPPEARED IS LEFT BEFORE THE ROUTE OPENS IT.
// A replugged 0204 (bus-powered, so a full power-up) enumerates before it has
// finished starting: the route used to open it within a tick of its return -
// 0.2 s before the hub even saw it arrive - and the box took the stream at
// its own clock but played NOTHING, for good, until a stop/play reopened it
// (measured 2026-10-29, headphones silent through three replugs). Two
// seconds were not enough either: the stream then started with a buzz
// before the music, while a rate switch of the same spacing on a box that
// was already running was clean - a freshly powered box's clock is still
// settling. Four seconds of the box being back, then the ordinary open.
#define BR_HW_SETTLE_MS 4000

// Largest period the driver can hand us: 100 ms at 192 kHz. Windows
// shared mode uses 10 ms. This is now a sanity bound on what the driver
// reports, not an allocation size: every agent used to allocate
// BR_PENDED of these per direction, 9.8 MB per bridge (audit Phase 1).
#define BR_MAX_PERIOD_BYTES (192000 * EMUBRIDGE_FRAME_BYTES / 10)

// Make the pended buffers at least `need` bytes each. Called at stream
// start, before anything is pended, so nothing is in flight against
// them; a period that grows (a rate change) reallocates, one that
// shrinks keeps what it has. Returns 0 on allocation failure with the
// old buffers intact.
static int BridgeBufsEnsure(BYTE** buf, DWORD* cap, DWORD need) {
    if (need <= *cap) return 1;
    BYTE* fresh[BR_PENDED];
    for (int i = 0; i < BR_PENDED; i++) {
        fresh[i] = (BYTE*)malloc(need);
        if (!fresh[i]) {
            for (int k = 0; k < i; k++) free(fresh[k]);
            return 0;
        }
    }
    for (int i = 0; i < BR_PENDED; i++) { free(buf[i]); buf[i] = fresh[i]; }
    *cap = need;
    return 1;
}

// CUSHIONS ARE DURATIONS. Frames are what the code needs; milliseconds
// are what the value MEANS.
//
// A flat frame count silently shrinks as the rate rises - 512 frames is
// 10.7 ms at 44.1/48k but 2.7 ms at 192k, so a cushion tuned by ear at
// 48k would be a quarter of itself on the same machine at 192k, and the
// failure mode is a click. This project has the rule written down
// already; these constants were breaking it.
// Neither direction has fixed durations any more. Render primes to two of
// the producer's chunks (BridgeHwPrimeFrames) and holds a floor measured on
// the stream (BridgeClkFloor); capture does the same from its SOURCE's
// published burst and its own measured dip (BridgeCapFloor). Capture was
// the last to go (2026-10-14): its 5.3 ms target floor sat below the
// sawtooth of a source that writes 10 ms at a time (another bridge), so a
// 3 ms recorder settled on it and starved - a hole, recorded.
#define BR_CLK_TARGET_MAX_MS  85.0   // past this something is wrong, not deep

// Frames for a duration at a rate, never below 1 - a zero cushion is a
// cushion that is not there.
static LONG BridgeMsFrames(double ms, int rate)
{
    LONG n = (LONG)(ms * (rate > 0 ? rate : 48000) / 1000.0 + 0.5);
    return n < 1 ? 1 : n;
}

// One of a routed aggregate's clock-only members (BridgeAgent.hw_clk): the
// engine that streams it silent, on a stop flag of its own so it can be
// closed without touching the member that plays.
typedef struct BridgeClockMember {
    wchar_t       key[32];       // its hw_ key
    wchar_t       inst[160];     // its instance id while running, for the device claim
    EmusbkEngine* eng;           // NULL = not running (waiting on `retry`)
    HANDLE        thread;
    volatile LONG stop;
    EmuClockRetry retry;
} BridgeClockMember;

typedef struct BridgeAgentTag {
    wchar_t   name[80];
    HANDLE    map;
    BridgeRing* ring;
    // "Endpoint is open" token. The hub decides liveness from THIS,
    // not from the section existing: it keeps a member's section
    // mapped for the life of the pump, so the section outlives the
    // process that made it. The OS closes it when we do, or when we
    // die, which is what makes it trustworthy where a flag in shared
    // memory is not.
    HANDLE    open_evt;

    // The driver side. One control-device handle per agent, so a
    // CancelIoEx on it reaches only this agent's requests.
    HANDLE    ctl;
    unsigned  instance;        // slot in the driver's instance table
    wchar_t   inst_id[EMUBRIDGE_INSTANCE_ID_CCH];   // its PnP instance id
    // The driver's jack state as the render thread last saw it: -1 not
    // seen since the bind, else 0/1. The tick re-plugs a 0 on a node it
    // has confirmed is still this agent's (BridgeAgentCheckBinding).
    volatile LONG jack_seen;
    HANDLE    render_thread;
    HANDLE    capture_thread;
    volatile LONG stop;
    volatile LONG rate;        // render rate while Windows is playing, for the Status pane
    volatile LONG cap_rate;    // capture rate while Windows is recording

    // THE SETTINGS PAGE'S BUFFERS (owner, 2026-12-05; EMUSBK_EP_PLAY_MS_W /
    // _REC_MS_W): whole ms, 0 = Auto. Written by the tick (BridgeBuffersSync)
    // and at start. Playback is read through hw_play_ovr, the value a route
    // OPENED with; recording live, by the capture thread's floor
    // (BridgeCapFloor).
    volatile LONG play_ovr_ms;
    volatile LONG rec_ovr_ms;
    volatile LONG cap_resnap;  // 1 = the capture cursor moves to the new depth on its next fill
    volatile LONG cap_src_rate; // the mic's source's rate as the last fill saw it, 0 = none

    // DIRECT Bridge -> hardware route, when the matrix has one.
    //
    // A virtual gets this from VirtualEndpointDriver inside its DAW.
    // A bridge has no such process, so the agent opens the device
    // itself - which is why this lives here and not in the hub: the
    // hub only ever drives hardware from Mixer Out.
    wchar_t   hw_key[32];      // routed device, empty = none

    wchar_t   hw_inst[160];    // its instance id, for the device claim
    int       hw_rate;         // rate the engine was OPENED at (one alt per engine)
    // WHERE ON THE BOX (engine/emusbk_sink_layout.h). A four-channel E-mu is
    // two stereo destinations - the 0204's line outs and headphones, the
    // 0404's analog and S/PDIF - and the router's cell picks one.
    int       hw_via_agg;      // resolved through an aggregate: its member, stereo, no pair
    int       hw_req_ch;       // channels asked for: the box's own OutputChannels
    int       hw_out_ch;       // channels the engine OPENED (2 above 96 kHz); set before its thread
    volatile LONG hw_pair;     // 0 = 1/2, 1 = 3/4; switched live by the tick, read per packet
    int       hw_pair_silent;  // the pair is not in what opened (silence), and was said
    // The URB depth and poll the route OPENED with - the box's own, or its
    // aggregate's (engine/emusbk_engine_settings.h). A change on the page
    // retires the route and the next tick re-opens it, as the box's own
    // Apply restarts its stream. The clock members open with the same.
    EmuEngineSettings hw_es;
    // The playback buffer the route OPENED with (play_ovr_ms then), set
    // before its thread exists: what it primes to and its servo holds. A
    // change on the page retires the route like hw_es does.
    LONG      hw_play_ovr;
    EmusbkEngine* hw_eng;
    HANDLE    hw_thread;
    // A ROUTED AGGREGATE'S OTHER MEMBERS, run SILENT for the clock (owner,
    // 2026-10-24: an aggregate is one device). hw_eng plays the member the
    // cell chose; these keep every other member streaming at the same
    // rate, so the clock master always runs and its S/PDIF carries this
    // rate to the boxes synced to it - with only the chosen box open, a
    // route on 3/4 left the master idle at its stored rate and the sync
    // broke. Opened after hw_eng and stopped with it; one that FAILS is
    // closed alone and retried on a slow timer, hw_eng left playing
    // (engine/emusbk_clock_retry.h, BridgeHwClockService). The clock servo
    // still follows hw_eng alone, which shares their crystal when they are
    // hardware-synced.
    wchar_t   hw_agg[80];      // the aggregate hw_key came through, empty = a plain box
    wchar_t   hw_agg_members[512];   // its Members when opened: a change retires the route
    int       hw_n_clk;        // slots in use: every member but the one that plays
    BridgeClockMember hw_clk[EMUSBK_MAX_DESTINATIONS];
    int       hw_clk_stuck;    // a clock thread outlived its join: its slot is never reused
    // The playing member's thread outlived its join (audit 2 BA2). Its
    // callback still reads hw_stop, the hw_* state and the ring, so no new
    // route may reuse them, and BridgeAgentStop must not unmap the ring:
    // the agent opens no hardware route again and is retired whole on stop.
    int       hw_stuck;
    volatile LONG hw_stop;
    volatile LONG hw_rpos;     // frames consumed from the ring
    volatile LONG hw_prime;    // 1 = take the cushion on the FIRST packet, not at open
    volatile LONG hw_occ_sum;  // ring backlog ACCUMULATED since the last servo tick
    volatile LONG hw_occ_n;    // samples in that sum
    volatile LONG hw_drain;    // frames the DEVICE asked for since the last servo tick
    // LOW-WATER MARK of the ring backlog, since the last servo tick.
    //
    // The mean says where the cushion sits; only the minimum says how
    // close it came to EMPTY, and empty is the click. Sizing a cushion
    // from the mean is sizing it for the weather rather than the storm.
    //
    // Drift does not belong in this measurement: the servo cancels
    // drift, so what actually consumes a cushion is a scheduling
    // excursion - one of ~4000 frames (80 ms) was observed on this
    // machine 2026-08-23, which is several times the 15 ms the drain
    // aims for. That number is why the cushion is not being shrunk on
    // a guess: this reading is the evidence it would take.
    volatile LONG hw_low;      // min avail seen; LONG_MAX-ish when unset
    // HIGH-WATER MARK, the mirror of hw_low: how far the sawtooth's peaks
    // stand above its mean (clk_peak). A refill stops on the instantaneous
    // backlog, which is a peak; the depth it aims at is a mean - so it has
    // to aim a peak's height above it, or it lands low (measured 633 against
    // an 882 target, 2026-09-17). -1 when unset.
    volatile LONG hw_high;
    // RUNNING DRY, AND THE REFILL (2026-09-17).
    //
    // A producer that slips a period - a player's exclusive stream does, each
    // time Windows plugs in or removes an endpoint (measured) - takes a
    // whole chunk out of the cushion at once. Before this, the callback
    // played silence while dry and then carried on a chunk short, and the
    // clock loop took minutes to put the chunk back, running dry again on
    // the way. Now the packet thread sends silence WITHOUT consuming until
    // the backlog is back at the depth the servo holds: one gap, and the
    // phase is where it was, so the loop never sees the step.
    volatile LONG hw_refill;   // backlog to refill to; 0 = no depth measured yet
    volatile LONG hw_dry;      // 1 = a packet since the last servo tick ran dry or refilled
    volatile LONG hw_dry_packets; // packets that ran dry since the last servo tick
    LONG          hw_hold;     // packet thread only: 1 = refilling, send silence
    // Deepest dip below the mean in a clean window (one that neither ran
    // dry nor refilled), frames: what THIS machine's scheduling does to the
    // backlog. One of the two measurements the floor is made of.
    double        clk_dip_max;
    // Height of the backlog's peaks above its mean, averaged over clean
    // windows (see hw_high); clk_peak_seen once it holds a reading.
    double        clk_peak;
    int           clk_peak_seen;
    // A slip that did NOT run dry left the backlog a chunk low: commanding
    // +BR_CLK_DRAIN_PPM until the mean is back (the drain's mirror).
    int           clk_catching;
    LARGE_INTEGER clk_qpc;     // when that count was last taken
    EmusbkRateMeter clk_meter; // the device's measured rate, as ppm off nominal
    EmusbkRateStamp hw_stamp;  // {frames, QPC} paired on the packet thread -
                               // the meter's feed (see EmusbkRateStampAdd)
    LONGLONG        clk_last_frames, clk_last_qpc;   // the servo's last pair
    double          clk_ff_ema;    // the meter's reading, averaged (see the feed-forward)
    int             clk_ff_seeded;
    // CAPTURE-direction clock servo. Mirrors the render one above:
    // Windows reads at the driver's clock while the SOURCE ring is
    // written by someone else's - the hub's bus, or a device crystal.
    // Two clocks, a cushion between them, and until now nothing
    // holding it: the cursor walked until it starved or lapped, which
    // is a click every few minutes. Same actuator as render, with
    // is_capture = 1.
    volatile LONG cap_occ_sum; // source backlog accumulated per tick
    volatile LONG cap_occ_n;
    // The capture mirrors of hw_low / hw_dry / clk_dip_max: the window's
    // lowest backlog, whether a fill in it starved or was rebuilding, and
    // the deepest dip below the mean seen in a clean window. The dip is
    // written by the tick and read by the capture thread (BridgeCapFloor),
    // hence a LONG of frames and not a double.
    volatile LONG cap_occ_low;
    volatile LONG cap_dry;
    volatile LONG cap_dip_max;
    volatile LONG cap_floor;   // BridgeCapFloor as the last fill computed it, for the tick
    // Most periods the capture thread has been seen BEHIND the driver - later
    // requests already complete when it got to one (BridgeCapDepth). Capture
    // thread only; kept across streams, reset with the slot.
    int           cap_late_worst;
    double        cap_clk_i;      // integrator
    // Dropped periods, mirrored from EmuBridgeState so the Status
    // pane can show them without opening the control device itself.
    // Each direction is cached by ITS OWN thread, which is what makes
    // a plain volatile enough: one writer per value.
    volatile LONG r_periods;
    volatile LONG r_starved;
    volatile LONG c_periods;
    volatile LONG c_starved;
    // Counter values when the CURRENT stream started.
    //
    // The driver zeroes its counters when the device NODE is created
    // (Bridge.cpp, instance allocation), not per stream - so the raw
    // totals are cumulative for the life of the node. Displayed raw,
    // the first hole ever lights the pane permanently and a clean
    // session looks identical to a broken one, which is the opposite
    // of what a dropout readout is for. Subtracting a per-stream
    // baseline is what makes the number answer 'is it happening NOW'.
    volatile LONG r_base_periods;
    volatile LONG r_base_starved;
    volatile LONG c_base_periods;
    volatile LONG c_base_starved;
    int           r_was_running;
    int           c_was_running;
    LONG          cap_clk_rate;  // rate cap_clk_target was measured at
    double        cap_clk_target; // backlog held, 0 = not measured yet
    int           cap_clk_settle; // ticks discarded before measuring
    int           cap_clk_ppm;    // trim last sent
    double        clk_i;       // servo integrator, ppm
    double        clk_target;  // backlog the servo holds, 0 = not measured yet
    int           clk_settle;  // servo ticks to let the startup burst pass
    int           clk_draining;// commanding a drain to the wanted cushion
    int           clk_drain_tick;// ticks since it started, for progress
    int           clk_ppm;     // trim last sent to the driver
    LONG          clk_low_worst;// smallest MARGIN above target seen
    int           clk_low_seen; // whether clk_low_worst holds a reading
    int           clk_low_tick; // paces the periodic low-water line
    int       hw_log_route;    // last logged route presence / rate, so the
    int       hw_log_rate;     // narration fires on change, not per tick
    int       hw_stop_ticks;   // consecutive TICKS the open route saw its
                               // stream stopped (BridgeHwSync)
    // The routed box was NOT CONNECTED at the last try, and when it was
    // first seen back (0 = not yet). A box that reappears is opened only
    // once it has been back BR_HW_SETTLE_MS (BridgeHwStart).
    int       hw_was_absent;
    ULONGLONG hw_back_since;
    LONG      hw_fresh_from;   // ring_wpos when the route opened: the prime
                               // takes only audio written after it
    // A stop whose bounded join timed out. A thread is still inside this
    // agent holding its pointers, so the slot keeps everything it has
    // and leaves the table for the life of the process: BridgeAgentsSync
    // treats it as neither live nor free (audit B1). It used to clear
    // the ring pointer, which both tripped the live thread and offered
    // the slot for reuse under it.
    int       stuck;
} BridgeAgent;

static BridgeAgent g_agents[EMUSBK_MAX_BRIDGES];

// Set by a render thread when its stream starts; see BridgeAgentsWake.
static HANDLE g_hw_wake;

// Where the direct route primes, and resnaps to: two of the producer's
// chunks - the period the driver reports, published in the ring as
// buffer_frames - which is what the floor is built from too. It was a fixed
// 10.7 ms (BR_HW_CUSHION_MS, "512 frames at 48 kHz"), a duration that meant
// something only for the stream it was tuned on. 0 while the period is not
// known yet: then nothing is primed, and the route waits.
//
// THE PAGE'S PLAYBACK BUFFER, when the route opened with one (hw_play_ovr):
// that depth instead, in frames at the route's rate. Chosen, not measured,
// and free - the ring is its only limit: half of it, less a chunk, so the
// producer never laps the cursor. Below what the stream needs it runs dry,
// and that is the user's choice to make.
static LONG BridgePlayOvrFrames(const BridgeAgent* a, LONG chunk) {
    LONG f = BridgeMsFrames((double)a->hw_play_ovr, a->hw_rate);
    const LONG ring_max = (LONG)(EMU_VRING_FRAMES / 2) - chunk;
    if (f > ring_max) f = ring_max;
    return f < 1 ? 1 : f;
}

static LONG BridgeHwPrimeFrames(const BridgeAgent* a) {
    const LONG chunk = a->ring ? a->ring->buffer_frames : 0;
    if (chunk <= 0) return 0;
    if (a->hw_play_ovr > 0) return BridgePlayOvrFrames(a, chunk);
    return 2 * chunk;
}

// The backlog a refill stops at, for a MEAN depth: that depth plus the
// height of the sawtooth's peaks above its mean (clk_peak), because the
// refill ends on the instantaneous backlog, which is a peak.
static LONG BridgeRefillTo(const BridgeAgent* a, double depth) {
    return (LONG)(depth + a->clk_peak + 0.5);
}

// ---------------------------------------------------------------------
// Driver plumbing.
// ---------------------------------------------------------------------

// Block until the instance's state moves past `*seq`, or `timeout_ms`.
// Returns 1 with `st` filled and `*seq` advanced, 0 on timeout/failure.
// The timeout is what lets a thread notice `stop` while nothing is
// happening on the endpoint.
static int BridgeWaitState(BridgeAgent* a, unsigned* seq,
                           EmuBridgeState* st, DWORD timeout_ms) {
    EmuBridgeWait w;
    w.struct_size = sizeof(w);
    w.instance    = a->instance;
    w.seq_seen    = *seq;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return 0;
    DWORD got = 0;
    int ok = 0;
    if (DeviceIoControl(a->ctl, IOCTL_EMUBRIDGE_WAIT_STATE, &w, sizeof(w),
                        st, sizeof(*st), &got, &ov)) {
        ok = 1;
    } else if (GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout_ms) == WAIT_OBJECT_0 &&
            GetOverlappedResult(a->ctl, &ov, &got, FALSE)) {
            ok = 1;
        } else {
            CancelIoEx(a->ctl, &ov);
            GetOverlappedResult(a->ctl, &ov, &got, TRUE);
        }
    } else {
        // REFUSED OUTRIGHT: this agent's node is gone - removed, or in the
        // middle of a restart - so nothing can stream until it is back,
        // and the tick re-checks the binding (BridgeAgentCheckBinding).
        // Without a pause both threads retried at once, forever, each
        // spinning a core at Pro Audio priority until then.
        Sleep(20);
    }
    CloseHandle(ov.hEvent);
    if (ok) *seq = st->seq;
    return ok;
}

// Pend one audio request. `buf` is the direct buffer in BOTH
// directions: METHOD_OUT_DIRECT for READ_RENDER (driver writes it) and
// METHOD_IN_DIRECT for WRITE_CAPTURE (driver reads it).
static int BridgePend(BridgeAgent* a, DWORD code, BYTE* buf, DWORD bytes,
                      OVERLAPPED* ov) {
    EmuBridgeSelect sel;
    sel.struct_size = sizeof(sel);
    sel.instance    = a->instance;
    ResetEvent(ov->hEvent);
    DWORD got = 0;
    if (DeviceIoControl(a->ctl, code, &sel, sizeof(sel), buf, bytes, &got, ov)) {
        return 1;                          // completed synchronously; event is set
    }
    return GetLastError() == ERROR_IO_PENDING;
}

// Publish liveness in the ring's own terms, from BOTH directions.
//
// The hub gates hardware capture on the consumer being LIVE (its ring's
// `streaming`, HubMixerHasSink -> VirtualRingLiveness == 2). For a DAW
// start() covers playing and recording alike; here the two are separate
// threads, and marking the ring live only while Windows PLAYED meant a
// Windows app merely RECORDING the mix never counted as a sink - the hub
// never captured the device, and the recorder got silence with every
// other number healthy. Found 2026-08-22, first capture test.
//
// `host_inputs` is what tells the hub "an app is pulling the mix" apart
// from "an app has the endpoint open"; set it while Windows records.
static void BridgeLive(BridgeAgent* a) {
    const LONG r = InterlockedCompareExchange(&a->rate, 0, 0);
    const LONG c = InterlockedCompareExchange(&a->cap_rate, 0, 0);
    const LONG on = (r || c) ? 1 : 0;
    if (r || c) {
        // A rendering app sets the rate; a recorder alone reports the
        // capture rate so the hub sees a valid rate either way.
        InterlockedExchange(&a->ring->sample_rate, r ? r : c);
    }
    InterlockedExchange(&a->ring->host_inputs, c ? 2 : 0);
    InterlockedExchange(&a->ring->owner_pid, on ? (LONG)GetCurrentProcessId() : 0);
    InterlockedExchange(&a->ring->streaming, on);
}

// Jack presence: plugged in while this agent is bound to the node. With
// no agent the driver reports unplugged, Sound Settings shows "Not
// plugged in", and applications stop choosing a bridge that goes nowhere.
static void BridgeSetJack(BridgeAgent* a, int connected) {
    if (!a->ctl) return;
    EmuBridgeJack j;
    j.struct_size = sizeof(j);
    j.instance    = a->instance;
    j.connected   = connected ? 1u : 0u;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return;
    DWORD got = 0;
    if (!DeviceIoControl(a->ctl, IOCTL_EMUBRIDGE_SET_JACK, &j, sizeof(j), NULL, 0, &got, &ov) &&
        GetLastError() == ERROR_IO_PENDING) {
        GetOverlappedResult(a->ctl, &ov, &got, TRUE);
    }
    CloseHandle(ov.hEvent);
}

// ---------------------------------------------------------------------
// RENDER: driver -> ring.
// ---------------------------------------------------------------------

// One period from the driver into the ring. Same format both sides
// (interleaved int32 stereo), so this is a copy with the ring's index
// mask, not a conversion.
static void BridgePublish(BridgeAgent* a, const LONG* src, unsigned frames) {
    BridgeRing* ring = a->ring;
    const LONG wpos = ring->ring_wpos;

    for (unsigned i = 0; i < frames; i++) {
        const unsigned idx =
            ((unsigned)(wpos + (LONG)i) & (BR_VRING_FRAMES - 1)) * BR_VRING_CHANNELS;
        ring->ring[idx]     = src[i * 2];
        ring->ring[idx + 1] = src[i * 2 + 1];
    }
    // Cursor published LAST, with a release barrier: a consumer that sees
    // the new cursor must also see the frames it points at.
    MemoryBarrier();
    InterlockedExchange(&ring->ring_wpos, wpos + (LONG)frames);
}

static DWORD WINAPI BridgeRenderThreadProc(LPVOID param) {
    // This pump keeps BR_PENDED requests outstanding against the
    // driver's stream clock. Miss a period and the driver finds an
    // empty queue, counts a starve, and the listener hears a hole.
    HANDLE mmcss = EmusbkAudioThreadJoin();
    BridgeAgent* a = (BridgeAgent*)param;
    unsigned seq = 0;
    EmuBridgeState st;
    memset(&st, 0, sizeof(st));

    OVERLAPPED ov[BR_PENDED];
    HANDLE     ev[BR_PENDED];
    BYTE*      buf[BR_PENDED];
    DWORD      buf_cap = 0;              // bytes each buf[i] holds
    memset(ov, 0, sizeof(ov));
    memset(ev, 0, sizeof(ev));      // every slot defined before any is closed (C6001)
    memset(buf, 0, sizeof(buf));
    for (int i = 0; i < BR_PENDED; i++) {
        ev[i] = CreateEventW(NULL, TRUE, FALSE, NULL);
        ov[i].hEvent = ev[i];
        buf[i] = NULL;                     // sized from the period, per stream
        if (!ev[i]) {
            for (int k = 0; k <= i; k++) { if (ev[k]) CloseHandle(ev[k]); }
            EmusbkAudioThreadLeave(mmcss);   // every exit leaves (emusbk_engine.h)
            return 1;
        }
    }

    while (!InterlockedCompareExchange(&a->stop, 0, 0)) {
        // Wait for a render stream. The timeout is the stop-check
        // cadence, not a poll: the driver completes this the instant
        // the state moves.
        if (!BridgeWaitState(a, &seq, &st, 250)) continue;
        InterlockedExchange(&a->jack_seen, st.jack_connected ? 1 : 0);
        InterlockedExchange(&a->r_periods, (LONG)st.render_periods);
        InterlockedExchange(&a->r_starved, (LONG)st.render_starved);
        // Re-baseline on the edge INTO running, so the pane reports
        // this stream rather than the node's whole history.
        if (st.render_running && !a->r_was_running) {
            InterlockedExchange(&a->r_base_periods, (LONG)st.render_periods);
            InterlockedExchange(&a->r_base_starved, (LONG)st.render_starved);
        }
        a->r_was_running = st.render_running ? 1 : 0;
        if (!st.render_running) {
            InterlockedExchange(&a->rate, 0);
            // A STOPPED STREAM IS NOT A CLEAN WINDOW. The direct route now
            // rides out a short stop (BridgeHwSync), and a stop that began
            // late in a servo window drains the ring without running it
            // dry until the next one - so that window looked clean and
            // its drop was taken as this machine's scheduling dip. At
            // 192 kHz two such pauses raised the floor from 20 to 38 ms
            // (2026-10-14). The window describes the stop, as one that ran
            // dry describes the slip: no dip, no peak, no loop.
            InterlockedExchange(&a->hw_dry, 1);
            BridgeLive(a);
            continue;
        }

        // Announce the stream in the ring's own terms, so the hub sees a
        // bridge exactly as it sees a DAW: rate, burst size, live.
        // The period is the driver's to state; refuse one it could not
        // mean (zero, or past the largest a stream can have) rather
        // than pend against it.
        const DWORD period = st.render_period_bytes;
        if (period == 0 || period > BR_MAX_PERIOD_BYTES ||
            !BridgeBufsEnsure(buf, &buf_cap, period)) {
            InterlockedExchange(&a->rate, 0);
            BridgeLive(a);
            continue;
        }
        InterlockedExchange(&a->ring->buffer_frames,
                            (LONG)(period / EMUBRIDGE_FRAME_BYTES));
        // A stream that STARTED (or changed rate) wakes the route check
        // now rather than at the next tick (BridgeAgentsWake).
        if (InterlockedExchange(&a->rate, (LONG)st.render_rate) != (LONG)st.render_rate &&
            g_hw_wake) {
            SetEvent(g_hw_wake);
        }
        BridgeLive(a);

        // CONSUME IN SUBMISSION ORDER, never in completion order.
        //
        // The driver hands back one period per request, oldest first
        // (WdfIoQueueRetrieveNextRequest is FIFO), so these slots carry
        // CONSECUTIVE audio and must be published in the order they were
        // pended. Waiting on all of them and taking whatever came back
        // does not do that: WaitForMultipleObjects reports the LOWEST
        // SIGNALLED INDEX, not the earliest completion. While the agent
        // keeps up exactly one is signalled and the two agree - but the
        // instant it falls behind and several are ready at once, the
        // oldest has rotated to some higher index and a newer period is
        // published ahead of it. The audio is then spliced out of order,
        // and because publishing re-pends that slot the rotation stays
        // scrambled: it never recovers until the stream restarts.
        //
        // Measured 2026-09-08 with a 20 Hz sawtooth captured off the
        // ring: 72 splices/s, jumping a median +161 samples (half a
        // 320-frame period), against 4.9/s and no jumps once the agent
        // was restarted. That is the player crackle, and it is why it
        // survived play/stop cycling - `stream_over` re-pends all 32,
        // which is exactly when several complete together.
        //
        // So wait on ONE slot: the oldest outstanding. It is the next
        // the driver will complete, and blocking on it cannot reorder
        // anything.
        int next = 0;
        for (int i = 0; i < BR_PENDED; i++) {
            if (!BridgePend(a, IOCTL_EMUBRIDGE_READ_RENDER, buf[i],
                            period, &ov[i])) {
                goto stream_over;
            }
        }
        for (;;) {
            if (InterlockedCompareExchange(&a->stop, 0, 0)) goto stream_over;
            const int i = next;
            if (WaitForSingleObject(ev[i], 250) != WAIT_OBJECT_0) continue;
            DWORD got = 0;
            if (!GetOverlappedResult(a->ctl, &ov[i], &got, FALSE)) goto stream_over;
            // Zero bytes is the driver saying "stream stopped" - the
            // other pended requests complete the same way. Go back to
            // waiting for state.
            if (got == 0) goto stream_over;
            BridgePublish(a, (const LONG*)buf[i], got / EMUBRIDGE_FRAME_BYTES);
            next = (next + 1) % BR_PENDED;
            if (!BridgePend(a, IOCTL_EMUBRIDGE_READ_RENDER, buf[i],
                            period, &ov[i])) {
                goto stream_over;
            }
        }
    stream_over:
        // Reap every request before the buffers can be reused or freed.
        for (int i = 0; i < BR_PENDED; i++) {
            DWORD got = 0;
            CancelIoEx(a->ctl, &ov[i]);
            GetOverlappedResult(a->ctl, &ov[i], &got, TRUE);
        }
        InterlockedExchange(&a->rate, 0);
        BridgeLive(a);
    }

    for (int i = 0; i < BR_PENDED; i++) { CloseHandle(ev[i]); free(buf[i]); }
    EmusbkAudioThreadLeave(mmcss);
    return 0;
}

// ---------------------------------------------------------------------
// CAPTURE: routed source ring -> driver.
// ---------------------------------------------------------------------

// Who feeds OUR input column? The same rule VirtualEndpointDriver
// applies: the one row whose key carries vin_<our-name> = 1. MixerOut
// first (the hub publishes the bus into a ring of that name), then every
// other row - a peer virtual, or a hardware capture row, both of which
// publish into a ring named by the row key.
// An aggregate row or column is resolved to a member by the aggregate
// config readers the hub and the virtuals use (EmuAggregateResolveSource /
// Sink, hub/emusbk_aggregate_cfg.h) - linked into this service, called
// directly. They used to be injected from the loaded DLL.
static int BridgeResolveSource(const wchar_t* name, wchar_t* out, size_t cch) {
    out[0] = 0;
    wchar_t val_name[100];
    swprintf(val_name, _countof(val_name), L"vin_%s", name);

    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, EMUSBK_REG_ROUTING_W L"\\MixerOut",
                      0, KEY_QUERY_VALUE, &h) == ERROR_SUCCESS) {
        DWORD val = 0, type = 0, cb = sizeof(val);
        LSTATUS ls = RegQueryValueExW(h, val_name, NULL, &type, (BYTE*)&val, &cb);
        RegCloseKey(h);
        if (ls == ERROR_SUCCESS && type == REG_DWORD && val == 1) {
            wcsncpy_s(out, cch, L"MixerOut", _TRUNCATE);
            return 1;
        }
    }
    HKEY root = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, EMUSBK_REG_ROUTING_W, 0,
                      KEY_ENUMERATE_SUB_KEYS, &root) != ERROR_SUCCESS) return 0;
    int found = 0;
    for (DWORD i = 0; !found; i++) {
        wchar_t src[80];
        DWORD cch_src = (DWORD)_countof(src);
        LSTATUS ls = RegEnumKeyExW(root, i, src, &cch_src, NULL, NULL, NULL, NULL);
        if (ls != ERROR_SUCCESS) break;
        if (_wcsicmp(src, name) == 0) continue;         // self-loop forbidden
        if (_wcsicmp(src, L"MixerOut") == 0) continue;  // handled above
        wchar_t key[200];
        swprintf(key, _countof(key), EMUSBK_REG_ROUTING_W L"\\%s", src);
        if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_QUERY_VALUE, &h)
            != ERROR_SUCCESS) continue;
        DWORD val = 0, type = 0, cb = sizeof(val);
        LSTATUS ls2 = RegQueryValueExW(h, val_name, NULL, &type, (BYTE*)&val, &cb);
        RegCloseKey(h);
        if (ls2 == ERROR_SUCCESS && type == REG_DWORD && val == 1) {
            // AN AGGREGATE ROW names an endpoint, not a ring. Its
            // capture is published by the hub under its CLOCK MASTER's
            // hw_ key - the one member that is never resampled, and the
            // pair a stereo endpoint can carry. Resolved through the
            // shared readers, the same ones the render direction uses
            // a few hundred lines below, so a bridge wired both ways to
            // one aggregate cannot disagree with itself about which
            // member it means.
            if (wcsncmp(src, L"agg_", 4) == 0) {
                wchar_t master[40];
                if (!EmuAggregateResolveSource(src + 4, master, _countof(master))) {
                    // A host holds the endpoint: its members are its
                    // own, so we have no source this tick rather than a
                    // stale one.
                    continue;
                }
                wcsncpy_s(out, cch, master, _TRUNCATE);
                found = 1;
                continue;
            }
            wcsncpy_s(out, cch, src, _TRUNCATE);
            found = 1;
        }
    }
    RegCloseKey(root);
    return found;
}

// The source ring we trail, with a private cursor.
typedef struct {
    wchar_t     name[80];
    HANDLE      map;
    const BridgeRing* view;
    LONG        rpos;
    int         starved;
    struct BridgeAgentTag* owner;   // for the clock servo's backlog
} BridgeSrc;

static void BridgeSrcClose(BridgeSrc* s) {
    if (s->view) UnmapViewOfFile((const void*)s->view);
    if (s->map)  CloseHandle(s->map);
    memset(s, 0, sizeof(*s));
}

// THE CAPTURE FLOOR: the least backlog the capture loop is told to hold,
// as the clock servo counts it (what is left in the source ring after a
// fill). The mirror of BridgeClkFloor, measured the same way:
//
//   two bursts - the larger of OUR period and the SOURCE's burst (its
//   published buffer_frames; a direct route never resamples, so it is in
//   our frames already). The project's cushion rule (CushionForView,
//   HubCushionForView). The source writes a burst at a time, so the
//   backlog is a sawtooth that deep before any jitter at all;
//
//   and the deepest dip below the mean measured on this stream in a clean
//   window, plus one burst - so the trough of the worst dip seen still has
//   a burst in hand, which is what a source that slips one needs.
//
// It replaced two fixed durations (10.7 ms to open, 5.3 ms to hold), which
// did not know the source: a bridge writes 10 ms at a time, and a 3 ms
// recorder held at 5.3 ms starved on the sawtooth's trough (2026-10-14).
// Never above the ceiling, nor past what the ring can hold.
static LONG BridgeCapFloor(const BridgeAgent* a, const BridgeRing* v,
                           unsigned period_frames, LONG rate) {
    LONG base = (LONG)period_frames;
    const int burst = v ? EmuReadBufferFrames(v->buffer_frames) : 0;
    if (burst > base) base = burst;
    LONG f;
    const LONG ovr = a ? a->rec_ovr_ms : 0;
    if (ovr > 0) {
        // THE PAGE'S RECORDING BUFFER (rec_ovr_ms): chosen, not measured,
        // and free - the ring below is its only limit, not the ceiling.
        f = BridgeMsFrames((double)ovr, (int)rate);
    } else {
        f = 2 * base;
        const LONG dip = a ? a->cap_dip_max : 0;
        if (dip + base > f) f = dip + base;
        const LONG hi = BridgeMsFrames(BR_CLK_TARGET_MAX_MS, rate);
        if (f > hi) f = hi;
    }
    // THE RING'S LIMIT is that the source never laps the cursor. The most
    // the cursor holds is the floor, plus the fill about to be taken, plus a
    // burst landing - kept within HALF the ring, which leaves the other half
    // for the open's priming (BridgeSrcOpen, at most a third) and for drift.
    // It was a third minus two periods, copied from the hub's cushion rule,
    // whose third is headroom for skip/take watermarks this path does not
    // have - and at 192 kHz with 10 ms periods it cut the floor to 1621
    // frames, under the two bursts (3840) it asks for.
    const LONG ring_max = (LONG)(EMU_VRING_FRAMES / 2) - (LONG)period_frames - base;
    if (f > ring_max) f = ring_max;
    return f < 1 ? 1 : f;
}

// Where the cursor opens, and what a starved source is rebuilt to: the
// floor, plus the period the next fill takes - the floor is counted AFTER
// a fill. Starting AT the live edge made every scheduling jitter an
// underrun for the virtuals; the same applies here.
static LONG BridgeSrcCushion(const BridgeSrc* s, unsigned period_frames, LONG rate) {
    return BridgeCapFloor(s->owner, s->view, period_frames, rate) + (LONG)period_frames;
}

// `ahead`: periods the caller fills at once on top of the usual one - the
// capture queue being primed (BridgeCapDepth). The cursor opens that much
// further back, so priming takes audio the source has already written
// instead of running it dry: before this every capture stream began with
// the whole queue's worth of silence. Never further back than a third of
// the ring, which is history the source has not yet overwritten.
static int BridgeSrcOpen(BridgeSrc* s, struct BridgeAgentTag* owner, const wchar_t* name,
                         unsigned period_frames, LONG rate, unsigned ahead) {
    BridgeSrcClose(s);
    s->owner = owner;
    // An open puts the cursor at the CURRENT recording buffer, so a resnap
    // the page asked for before it is done - and taken on the first fill it
    // would throw away the history the queue is primed from (`ahead`).
    // Cleared BEFORE the cushion is read below: a change stored after this
    // sets it again, and the next fill takes it.
    if (owner) InterlockedExchange(&owner->cap_resnap, 0);
    char map_name[80];
    snprintf(map_name, sizeof(map_name),
             EMUSBK_VIRTUAL_STATE_MAP_FMT_A, BridgeHashW(name));
    s->map = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
    if (!s->map) return 0;                  // source not running yet
    s->view = (const BridgeRing*)MapViewOfFile(s->map, FILE_MAP_READ, 0, 0,
                                               sizeof(BridgeRing));
    if (!s->view) { CloseHandle(s->map); s->map = NULL; return 0; }
    wcsncpy_s(s->name, _countof(s->name), name, _TRUNCATE);
    LONG back = (LONG)ahead * (LONG)period_frames;
    // Half a source burst more. The write edge we open against is a PEAK
    // of the sawtooth; where the backlog's mean then sits depends on how
    // long ago the source last wrote - anywhere within half a burst of the
    // floor, and below it the clock servo has to drag it up (measured: 799
    // against a 960 floor). Half a burst lands it at or above the floor.
    back += EmuReadBufferFrames(s->view->buffer_frames) / 2;
    if (back > (LONG)(EMU_VRING_FRAMES / 3)) back = (LONG)(EMU_VRING_FRAMES / 3);
    s->rpos = s->view->ring_wpos - BridgeSrcCushion(s, period_frames, rate) - back;
    s->starved = 0;
    return 1;
}

// Fill one period for the driver from the source ring. Silence when
// there is no source, when the source's rate is not ours (a direct
// route never resamples - the bridge does not follow, the mixer is the
// conversion node), on underrun, and while rebuilding the cushion after
// one. The cursor does not advance over silence, so audio is never
// stretched or dropped to cover a gap; it waits.
static void BridgeSrcFill(BridgeSrc* s, LONG* out, unsigned frames, LONG rate) {
    const BridgeRing* v = s->view;
    int have = 0;
    // The source's rate, for the settings page: one at another rate is
    // silence here, and the page says why. One writer, this thread.
    if (s->owner) s->owner->cap_src_rate = v ? v->sample_rate : 0;
    if (v && v->sample_rate == rate) {
        const LONG w = v->ring_wpos;
        LONG avail = w - s->rpos;
        const LONG cushion = BridgeSrcCushion(s, frames, rate);
        // Lapped / restarted / stalled for ages: resnap behind the edge.
        // Or the page's recording buffer changed (cap_resnap): the cursor
        // goes to the new depth at once - one gap, where the servo, which
        // has no drain on this side, would walk it for minutes.
        const LONG resnap = s->owner ? InterlockedExchange(&s->owner->cap_resnap, 0) : 0;
        if (resnap || avail < 0 || avail > 2 * cushion + (LONG)BR_VRING_FRAMES / 2) {
            s->rpos = w - cushion;
            avail = cushion;
            if (s->owner) InterlockedExchange(&s->owner->cap_dry, 1);
        }
        // Feed the capture clock servo. Post-fill occupancy, and only
        // while running normally: a starving source is being primed,
        // not tracking, and those samples say nothing about rate.
        if (s->owner) InterlockedExchange(&s->owner->cap_floor, cushion - (LONG)frames);
        if (s->owner && !s->starved && avail >= (LONG)frames) {
            const LONG occ = avail - (LONG)frames;
            InterlockedExchangeAdd(&s->owner->cap_occ_sum, occ);
            InterlockedIncrement(&s->owner->cap_occ_n);
            // One writer (this thread), one resetter (the tick), as hw_low.
            if (occ < s->owner->cap_occ_low)
                InterlockedExchange(&s->owner->cap_occ_low, occ);
        }
        if (avail < (LONG)frames) {
            s->starved = 1;
        } else if (s->starved && avail < cushion) {
            // rebuilding - stay silent until the cushion is back
        } else {
            s->starved = 0;
            have = 1;
        }
        // A window with a starve or a rebuild in it measures the source's
        // slip, not this machine: kept out of the dip (BridgeCapFloor).
        if (!have && s->owner) InterlockedExchange(&s->owner->cap_dry, 1);
    }
    if (have) {
        for (unsigned i = 0; i < frames; i++) {
            const unsigned idx =
                ((unsigned)(s->rpos + (LONG)i) & (BR_VRING_FRAMES - 1)) * BR_VRING_CHANNELS;
            out[i * 2]     = v->ring[idx];
            out[i * 2 + 1] = v->ring[idx + 1];
        }
        s->rpos += (LONG)frames;
    } else {
        memset(out, 0, (size_t)frames * EMUBRIDGE_FRAME_BYTES);
    }
}

static void BridgeHwLog(const wchar_t* fmt, ...);

// HOW MANY CAPTURE REQUESTS TO KEEP IN FLIGHT.
//
// A WRITE_CAPTURE carries its audio when it is pended, and the driver
// consumes one per period (emubridge_ioctl.h: "the pended requests ARE
// the buffer"). So every request in flight is a period of audio waiting
// to be delivered: the queue's depth is capture LATENCY, one for one, and
// its only purpose is to cover this thread being late - a request it has
// not re-pended in time is a period of silence.
//
// It was BR_PENDED (32) for both directions. That is free on render, where
// a pended request is an empty buffer, but here it was 96 ms of latency at
// a 3 ms period and 320 ms at 10 ms - and the same again of silence at the
// start of every stream. Measured 2026-10-14: in three minutes, with the
// panel opened and closed, this thread was never one period behind (worst
// wake gap 3.56 ms at 3 ms).
//
// So it is measured, as the floors are: the most periods this thread has
// been seen behind, plus two - the request being consumed and one period
// of margin. Assumed one behind until shown otherwise. Grows when a worse
// lateness is seen; never shrinks.
static int BridgeCapDepth(const BridgeAgent* a) {
    const int late = a->cap_late_worst > 1 ? a->cap_late_worst : 1;
    const int d = late + 2;
    return d > BR_PENDED ? BR_PENDED : d;
}

static DWORD WINAPI BridgeCaptureThreadProc(LPVOID param) {
    HANDLE mmcss = EmusbkAudioThreadJoin();
    BridgeAgent* a = (BridgeAgent*)param;
    unsigned seq = 0;
    EmuBridgeState st;
    memset(&st, 0, sizeof(st));
    BridgeSrc src;
    memset(&src, 0, sizeof(src));

    OVERLAPPED ov[BR_PENDED];
    HANDLE     ev[BR_PENDED];
    BYTE*      buf[BR_PENDED];
    DWORD      buf_cap = 0;              // bytes each buf[i] holds
    memset(ov, 0, sizeof(ov));
    memset(ev, 0, sizeof(ev));      // every slot defined before any is closed (C6001)
    memset(buf, 0, sizeof(buf));
    for (int i = 0; i < BR_PENDED; i++) {
        ev[i] = CreateEventW(NULL, TRUE, FALSE, NULL);
        ov[i].hEvent = ev[i];
        buf[i] = NULL;                     // sized from the period, per stream
        if (!ev[i]) {
            for (int k = 0; k <= i; k++) { if (ev[k]) CloseHandle(ev[k]); }
            EmusbkAudioThreadLeave(mmcss);   // every exit leaves (emusbk_engine.h)
            return 1;
        }
    }

    while (!InterlockedCompareExchange(&a->stop, 0, 0)) {
        if (!BridgeWaitState(a, &seq, &st, 250)) continue;
        InterlockedExchange(&a->c_periods, (LONG)st.capture_periods);
        InterlockedExchange(&a->c_starved, (LONG)st.capture_starved);
        if (st.capture_running && !a->c_was_running) {
            InterlockedExchange(&a->c_base_periods, (LONG)st.capture_periods);
            InterlockedExchange(&a->c_base_starved, (LONG)st.capture_starved);
        }
        a->c_was_running = st.capture_running ? 1 : 0;
        if (!st.capture_running || st.capture_period_bytes == 0 ||
            st.capture_period_bytes > BR_MAX_PERIOD_BYTES) {
            InterlockedExchange(&a->cap_rate, 0);
            BridgeLive(a);
            continue;
        }
        const DWORD    period = st.capture_period_bytes;
        const unsigned frames = period / EMUBRIDGE_FRAME_BYTES;
        if (!BridgeBufsEnsure(buf, &buf_cap, period)) {
            InterlockedExchange(&a->cap_rate, 0);
            BridgeLive(a);
            continue;
        }
        InterlockedExchange(&a->cap_rate, (LONG)st.capture_rate);
        BridgeLive(a);

        wchar_t want[80] = L"";
        // The queue: slot indices in SUBMISSION order, which is the order
        // the driver completes them in (one FIFO queue per direction).
        int fifo[BR_PENDED];
        int head = 0, count = 0;
        int in_flight[BR_PENDED];
        memset(fifo, 0, sizeof(fifo));
        memset(in_flight, 0, sizeof(in_flight));
        const int depth0 = BridgeCapDepth(a);

        BridgeResolveSource(a->name, want, _countof(want));
        // Opened far enough back to prime the whole queue from audio the
        // source has already written (BridgeSrcOpen's `ahead`).
        if (want[0]) BridgeSrcOpen(&src, a, want, frames, (LONG)st.capture_rate,
                                   (unsigned)(depth0 - 1));
        src.owner = a;
        DWORD last_resolve = GetTickCount();
        BridgeHwLog(L"[emusbk_bridge] %s: capture queue %d period(s) (%.1f ms)\n",
                    a->name, depth0, depth0 * frames * 1000.0 / st.capture_rate);

        // Submission order matters on this side too, for the mirror of
        // the reason above: each fill takes the NEXT frames from the
        // source ring, so filling slots in completion order hands the
        // driver - and the recording application - the same scrambled
        // splice the render path produced.
        for (int k = 0; k < depth0; k++) {
            BridgeSrcFill(&src, (LONG*)buf[k], frames, (LONG)st.capture_rate);
            if (!BridgePend(a, IOCTL_EMUBRIDGE_WRITE_CAPTURE, buf[k], period, &ov[k])) {
                goto stream_over;
            }
            in_flight[k] = 1;
            fifo[(head + count) % BR_PENDED] = k;
            count++;
        }
        for (;;) {
            if (InterlockedCompareExchange(&a->stop, 0, 0)) goto stream_over;
            const int i = fifo[head];
            if (WaitForSingleObject(ev[i], 250) != WAIT_OBJECT_0) continue;
            DWORD got = 0;
            in_flight[i] = 0;
            head = (head + 1) % BR_PENDED;
            count--;
            if (!GetOverlappedResult(a->ctl, &ov[i], &got, FALSE)) goto stream_over;
            if (got == 0) goto stream_over;        // stream stopped

            // HOW LATE ARE WE: the requests behind this one the driver has
            // already completed are periods this thread is behind it.
            {
                int late = 0;
                for (int k = 0; k < count; k++) {
                    if (!HasOverlappedIoCompleted(&ov[fifo[(head + k) % BR_PENDED]])) break;
                    late++;
                }
                if (late > a->cap_late_worst) {
                    a->cap_late_worst = late;
                    BridgeHwLog(L"[emusbk_bridge] %s: capture thread %d period(s) "
                                L"behind - queue now %d\n",
                                a->name, late, BridgeCapDepth(a));
                }
            }

            // Routing can change under us; follow it on the same 500 ms
            // cadence the virtuals use. A source that was not running
            // when we looked is retried here too.
            if (GetTickCount() - last_resolve >= 500) {
                last_resolve = GetTickCount();
                BridgeResolveSource(a->name, want, _countof(want));
                if (!want[0]) {
                    BridgeSrcClose(&src);
                } else if (!src.view || _wcsicmp(src.name, want) != 0) {
                    // The queue is primed already: no history to take.
                    BridgeSrcOpen(&src, a, want, frames, (LONG)st.capture_rate, 0);
                    src.owner = a;
                }
            }
            BridgeSrcFill(&src, (LONG*)buf[i], frames, (LONG)st.capture_rate);
            if (!BridgePend(a, IOCTL_EMUBRIDGE_WRITE_CAPTURE, buf[i], period, &ov[i])) {
                goto stream_over;
            }
            in_flight[i] = 1;
            fifo[(head + count) % BR_PENDED] = i;
            count++;

            // Deeper when a worse lateness was seen: one more request,
            // filled from the source's backlog (a period of it moves into
            // the queue, no gap in the audio; the clock servo restores the
            // backlog). The fill comes from a free slot.
            if (count < BridgeCapDepth(a)) {
                int j = -1;
                for (int k = 0; k < BR_PENDED; k++) {
                    if (!in_flight[k]) { j = k; break; }
                }
                if (j >= 0) {
                    BridgeSrcFill(&src, (LONG*)buf[j], frames, (LONG)st.capture_rate);
                    if (!BridgePend(a, IOCTL_EMUBRIDGE_WRITE_CAPTURE, buf[j], period, &ov[j])) {
                        goto stream_over;
                    }
                    in_flight[j] = 1;
                    fifo[(head + count) % BR_PENDED] = j;
                    count++;
                }
            }
        }
    stream_over:
        // Reap every request still in flight before its buffer is reused.
        for (int k = 0; k < BR_PENDED; k++) {
            if (!in_flight[k]) continue;
            DWORD got = 0;
            CancelIoEx(a->ctl, &ov[k]);
            GetOverlappedResult(a->ctl, &ov[k], &got, TRUE);
        }
        BridgeSrcClose(&src);
        InterlockedExchange(&a->cap_rate, 0);
        BridgeLive(a);
    }

    BridgeSrcClose(&src);
    for (int i = 0; i < BR_PENDED; i++) { CloseHandle(ev[i]); free(buf[i]); }
    EmusbkAudioThreadLeave(mmcss);
    return 0;
}

// ---------------------------------------------------------------------
// DIRECT Bridge -> hardware.
//
// The mirror of what VirtualEndpointDriver does for a virtual, except the
// pull side is a ring cursor rather than an ASIO host: the device asks
// for a packet, we hand it whatever the capture has published since last
// time, and silence when it has nothing.
//
// The DEVICE is the clock here, exactly as on any other direct route -
// its URB completions pace us, while Windows paces the producer. Those
// are two crystals, so the cursor drifts; a fixed cushion absorbs the
// jitter and an underrun emits silence rather than repeating stale
// audio. No drift servo: that lives in the mixer, and routing through
// the mixer is the answer when this is not good enough.
// ---------------------------------------------------------------------


// Narrate the direct Bridge -> hardware path.
//
// This path has needed three separate workarounds (the forced second
// open, the held-route value 2, the rate retirement) and had NO logging,
// so every question about it - did it open, why did it not, when did it
// restart - could only be answered by guessing. Capture with
// etc/tools/dbgcap. Rate-limited by the caller: these fire on state
// CHANGES, not on every tick (BRIDGE_AGENT_TICK_MS).
static void BridgeHwLog(const wchar_t* fmt, ...)
{
    wchar_t m[256];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(m, _countof(m), _TRUNCATE, fmt, ap);
    va_end(ap);
    OutputDebugStringW(m);
}

// EMUSBK_BRIDGE_HS4=1 selects the 1 ms (HS-4) alts where they exist.
//
// The bridge has always used HS-3 (0.5 ms) at every rate, which leaves
// half the scheduling margin before the StartFrame chain falls behind
// the current USB frame - and a chain that falls behind completes URBs
// with zero bytes, which is silence. ALSA prefers HS-4 at exactly the
// four rates that offer it and only falls back to HS-3 when forced.
//
// Behind a switch because it is a HYPOTHESIS about the stop/start
// reported on a player -> bridge -> 0204 route, not a measurement.
// 176.4k and 192k have no HS-4 variants at all (the per-microframe
// data exceeds 1024 B), so they are unaffected either way.
static int BridgeWantHs4(void) {
    static int cached = -1;
    if (cached < 0) {
        char buf[8] = {0};
        DWORD n = GetEnvironmentVariableA("EMUSBK_BRIDGE_HS4", buf, sizeof buf);
        cached = (n > 0 && buf[0] == '1') ? 1 : 0;
    }
    return cached;
}

// Returns the channel count the alt carries: `channels` (2 or 4), or 2 where
// the box has no four-channel alt at this rate (above 96 kHz).
// `user_1ms`: the box's poll setting - its aggregate's for a member
// (engine/emusbk_engine_settings.h); until 2026-10-27 only the switch above
// could pick the 1 ms alts.
static int BridgePickAlt(int rate_hz, int channels, int user_1ms,
                         unsigned char* alt, int* rate_id) {
    // The contract's table; 176.4k / 192k have no 1 ms variant and come
    // back HS-3 whatever the switch says.
    return EmuPickAlt(rate_hz, channels == 4 ? 4 : 2, user_1ms || BridgeWantHs4(),
                      alt, rate_id);
}

// Fill one outgoing packet from the ring. The wire carries 24-bit packed,
// the ring is int32, so this is a rounded requantise - the same step the
// mixer does on its way to hardware.
static int BridgeHwPacketCb(void* user, unsigned char* buf,
                            unsigned long bytes, unsigned int frames) {
    BridgeAgent* a = (BridgeAgent*)user;
    if (InterlockedCompareExchange(&a->hw_stop, 0, 0)) return 1;
    // No ring, no audio: silence rather than a read through NULL below
    // (the ring is mapped before this thread starts; this is the guard
    // the analyser asked for, C6011).
    if (!a->ring) { memset(buf, 0, bytes); return 0; }

    const LONG wpos = a->ring->ring_wpos;
    LONG rpos  = a->hw_rpos;
    LONG avail;

    //
    // Take the cushion HERE, on the first packet, not when the engine was
    // opened.
    //
    // A fresh iso chain cannot put a packet on the wire for one
    // IsoStartLatency - 32 USB frames, so ~32 ms - while the producer
    // starts filling the ring immediately. Priming at open therefore
    // handed the servo a backlog of cushion + 32 ms (measured: ~1970
    // frames against a 512 target), and a clock trim can only remove
    // that at parts per million: 30 ms of phase takes minutes to walk
    // off, with a large excursion on the way. Priming on first use costs
    // nothing and starts the loop at its target.
    //
    // Two of the producer's chunks (BridgeHwPrimeFrames). Until the producer
    // has published its period there is nothing to size the cushion from:
    // play silence, consume nothing, and prime on a later packet.
    //
    // And only from audio written SINCE THE ROUTE OPENED (hw_fresh_from).
    // The ring keeps the last stream's tail, and a route reopened the
    // instant a stream restarts (BridgeAgentsWake) gets here before the
    // producer's first new period: priming then replayed the newest two
    // chunks of the audio BEFORE the pause - measured 2026-10-14 off a
    // loopback, a player resuming after a pause played a 30-50 ms piece of
    // its pre-pause tail (correlation 0.975 with it), then its own 120 ms
    // of resume silence. Until two fresh chunks are in, it is silence.
    if (InterlockedCompareExchange(&a->hw_prime, 0, 0) == 1) {
        const LONG prime = BridgeHwPrimeFrames(a);
        if (prime <= 0 || wpos - a->hw_fresh_from < prime) {
            memset(buf, 0, bytes);
            // The device still asked for these frames: the rate meter's
            // count is its demand, not what we gave it (see below).
            InterlockedExchangeAdd(&a->hw_drain, (LONG)frames);
            EmusbkRateStampAdd(&a->hw_stamp, (LONG)frames);
            return 0;
        }
        InterlockedExchange(&a->hw_prime, 0);
        rpos = wpos - prime;
    }
    avail = wpos - rpos;

    // Lapped, or first fill: resnap one cushion behind the producer.
    // Chasing from wherever we were would either run dry at once or play
    // audio that is already minutes old.
    if (avail < 0 || avail > (LONG)BR_VRING_FRAMES) {
        avail = BridgeHwPrimeFrames(a);
        rpos  = wpos - avail;
    }

    // REFILLING after running dry (see hw_refill): silence, nothing
    // consumed, until the backlog is back at the depth the servo holds.
    // The depth is read on every packet, so a servo that raises it while a
    // refill is under way extends that refill rather than starting another.
    LONG hold = a->hw_hold;
    if (hold) {
        const LONG to = InterlockedCompareExchange(&a->hw_refill, 0, 0);
        if (to <= 0 || avail >= to) hold = 0;
    }
    int ran_dry = 0;

    // THE FRAME IS THE STREAM'S: six bytes stereo, twelve when the box
    // opened four channels - writing six into a four-channel stream would
    // misalign every frame boundary. The stereo lands at `pair_off`, the
    // pair the router's cell chose; the other pair is zeroed, because the
    // engine reuses its buffer and "not written" would be the last period.
    // -1: 3/4 chosen but the stream opened stereo (above 96 kHz) - silence,
    // never 1/2 under a 3/4 label. The ring is consumed the same either way,
    // so the cushion and the clock loop see no difference.
    const int      out_ch      = (a->hw_out_ch == 4) ? 4 : 2;
    const unsigned frame_bytes = (unsigned)out_ch * 3u;
    const int      pair_off    = EmuSinkPairByteOffset(
        out_ch, (int)InterlockedCompareExchange(&a->hw_pair, 0, 0));
    if ((unsigned long)frames * frame_bytes > bytes) {
        // The packet is the hard limit (the engine sizes `frames` from it, so
        // this is a guard, as in the virtual's callback).
        frames = (unsigned int)(bytes / frame_bytes);
        memset(buf + (size_t)frames * frame_bytes, 0,
               bytes - (size_t)frames * frame_bytes);
    }
    if (out_ch != 2 || pair_off < 0) memset(buf, 0, (size_t)frames * frame_bytes);

    unsigned char* p = buf;
    for (unsigned int i = 0; i < frames; i++) {
        LONG l = 0, r = 0;
        if (!hold && avail > 0) {
            const unsigned idx =
                ((unsigned)rpos & (BR_VRING_FRAMES - 1)) * BR_VRING_CHANNELS;
            l = a->ring->ring[idx];
            r = a->ring->ring[idx + 1];
            rpos++;
            avail--;
        } else if (!hold && !ran_dry) {
            // Ran dry inside this packet. The rest of it is silence either
            // way; holding until the backlog is back at depth makes that ONE
            // gap instead of a cushion left a chunk short. Before the servo
            // has measured a depth there is nothing to hold to, and it stays
            // the plain underrun it always was.
            ran_dry = 1;
            if (InterlockedCompareExchange(&a->hw_refill, 0, 0) > 0) hold = 1;
        }
        if (pair_off >= 0) {
            // Round, with a guard so it cannot wrap past the 24-bit maximum.
            const LONG lv = (l >= 0x7FFFFF80) ? 0x7FFFFF80 : l + 0x80;
            const LONG rv = (r >= 0x7FFFFF80) ? 0x7FFFFF80 : r + 0x80;
            unsigned char* o = p + (unsigned)pair_off;
            *o++ = (unsigned char)((lv >> 8)  & 0xFF);
            *o++ = (unsigned char)((lv >> 16) & 0xFF);
            *o++ = (unsigned char)((lv >> 24) & 0xFF);
            *o++ = (unsigned char)((rv >> 8)  & 0xFF);
            *o++ = (unsigned char)((rv >> 16) & 0xFF);
            *o   = (unsigned char)((rv >> 24) & 0xFF);
        }
        p += frame_bytes;
    }
    a->hw_rpos = rpos;
    a->hw_hold = hold;
    // Tell the servo this window was not a clean one (see BridgeClockServo).
    if (ran_dry) InterlockedIncrement(&a->hw_dry_packets);
    if (ran_dry || hold) InterlockedExchange(&a->hw_dry, 1);
    //
    // Feed the clock servo. ACCUMULATE, never sample.
    //
    // The producer publishes in 320-frame slices while this callback
    // consumes ~24 frames at a time, so the backlog is a sawtooth of a
    // whole slice peak to peak. A single reading is a random phase of
    // that ripple - which is how the first version of this servo ended
    // up chasing +-300 frames of ripple as though it were drift, and
    // saturating. The mean over a tick has the ripple averaged out and
    // is what the 512-frame target actually refers to.
    //
    // The servo itself runs on the agent tick: this callback is on the
    // URB thread and has no business issuing IOCTLs.
    //
    InterlockedExchangeAdd(&a->hw_occ_sum, avail);
    InterlockedIncrement(&a->hw_occ_n);
    //
    // And count the DEVICE's demand, which is the feed-forward term.
    //
    // `frames` is what the device asked for this packet, paced by its own
    // clock - so summed against QPC it IS the device's rate in the host's
    // time base, which is exactly the number the trim wants to be.
    //
    // Deliberately `frames` and not the frames actually taken: on an
    // underrun the loop above hands out silence and the cursor stops
    // advancing, so a consumed-frames count would under-read the device's
    // rate precisely when the servo most needs the truth.
    //
    InterlockedExchangeAdd(&a->hw_drain, (LONG)frames);
    // ...and clocked HERE, where they are counted - not on the servo
    // tick, which was up to a packet later and gave the meter +-15 ppm
    // of noise per reading (see EmusbkRateStamp).
    EmusbkRateStampAdd(&a->hw_stamp, (LONG)frames);

    // One writer (this callback) and one resetter (the servo tick), so a
    // plain compare-and-store is enough: the worst a race can cost is
    // one lost sample out of thousands per window.
    if (avail < a->hw_low) InterlockedExchange(&a->hw_low, avail);
    if (avail > a->hw_high) InterlockedExchange(&a->hw_high, avail);
    return 0;
}

//
// DEVICE-CLOCK FEEDBACK.
//
// Windows paces the producer (the bridge driver's stream timer runs off
// QPC at the nominal rate); the E-mu crystal paces the consumer (its URB
// completions call BridgeHwPacketCb). Two free-running clocks tens of
// ppm apart, with a fixed 512-frame cushion between them and nothing
// centring it: the cursor walks until it underruns or laps - a click
// every few minutes, which is what was left after the machine gun and
// the settle dropout were fixed.
//
// The fix is to stop pretending the producer's clock is right. The ring
// backlog IS the phase error between the two, so a slow PI loop on it,
// actuating the DRIVER's clock, locks Windows to the E-mu crystal. No
// resampler enters the path, so the route stays bit-transparent - which
// is the only reason to use a direct route instead of the mixer.
//
// Deliberately slow. Crystal drift is a constant, not a signal: the
// integrator does the work and the proportional term only damps. At one
// update per agent tick a lock takes tens of seconds, and that is fine -
// the cushion holds ~10 ms and the drift is ~10 us/s.
//
// Gentle: with the ripple averaged out the error is real drift, and
// drift is a constant. The integrator does the work; P only damps.
#define BR_CLK_KP   0.010   // ppm per frame of mean backlog error
#define BR_CLK_KI   0.0015  // ppm per frame per update
#define BR_CLK_MAX  300.0   // must not exceed EMUBRIDGE_CLOCK_PPM_MAX
#define BR_CLK_MIN_SAMPLES 8  // too few to average = skip this tick
#define BR_CLK_SETTLE      2  // ticks discarded before the target is taken
// The CAPTURE direction has a floor of its own (BridgeCapFloor), not the
// render one: clamping it UP to the render floor made the loop spend
// authority dragging the backlog somewhere it does not naturally sit
// (trim wound to -36 ppm and still climbing). Its cursor opens, and a
// starve rebuilds, to that same floor, so the backlog settles on it.

// WHERE WE WOULD LIKE THE CUSHION TO SIT, and how fast we may go there.
//
// The measured target is honest but it is not CHOSEN: the agent keeps
// BR_PENDED requests in flight, they complete together when the stream
// starts, and the backlog lands wherever that burst leaves it. Measured
// across sessions: 33, 35, 39 and 43 ms - and it grew when BR_PENDED
// went from 4 to 32. That is latency nobody picked, varying run to run.
//
// It cannot be resnapped away: moving the read cursor is a
// discontinuity, i.e. a click, and this path exists in order not to
// have those. But the TRIM can move it for free. At BR_CLK_MAX the
// backlog shifts ~14 frames/s, so 40 ms -> 15 ms takes about a minute
// and is inaudible: a pitch error of 0.03%, held briefly.
//
// So: measure where it settles, then WALK the target down, slowly enough
// that nothing hears it happen - to the FLOOR below, which is measured on
// the running stream. It was a fixed 15 ms (BR_CLK_TARGET_WANT_MS), meant
// as ~7 producer slices when a slice was ~2 ms; a 10 ms slice made it one
// and a half, and a slipped period emptied it.

// THE FLOOR: the least backlog the direct route is ever told to hold.
//
// Measured, not chosen. It was BR_CLK_TARGET_MIN_MS, 13.3 ms - which was
// "two producer slices" (640 frames) of the 320-frame period the bridge had
// at 48 kHz, frozen into milliseconds when the cushions became durations
// (2026-08-24). But the period belongs to the STREAM: a player in exclusive
// mode commits 441 frames (10 ms) at 44.1 kHz, where two slices are 20 ms.
// Measured 2026-09-17: a drain disturbed by a slipped period adopted 212
// frames (4.8 ms), less than one slice, and the route ran dry every few
// seconds.
//
// So it comes from what this stream and this machine show:
//
//   two of the producer's chunks - the render thread commits a whole
//   period at a time, so the backlog is a sawtooth a chunk deep before any
//   jitter at all (the chunk is the period the driver reports, published
//   in the ring as buffer_frames);
//
//   and the deepest dip below the mean measured on this route in a clean
//   window, plus one chunk - so the trough of the worst dip seen still has
//   a whole period in hand, which is what a producer that slips one needs.
//
// Frames; 0 while the chunk is not known. Never above the ceiling.
//
// Unless the page set a PLAYBACK BUFFER (hw_play_ovr): then the floor is
// that depth, chosen and not measured, and may sit above the ceiling - the
// route primed to it, the drain and the catch-up hold it there.
static double BridgeClkFloor(const BridgeAgent* a, int rate) {
    const LONG chunk = a->ring ? a->ring->buffer_frames : 0;
    if (chunk <= 0) return 0.0;
    if (a->hw_play_ovr > 0) return (double)BridgePlayOvrFrames(a, chunk);
    double f = 2.0 * (double)chunk;
    if (a->clk_dip_max + (double)chunk > f) f = a->clk_dip_max + (double)chunk;
    const double hi = (double)BridgeMsFrames(BR_CLK_TARGET_MAX_MS, rate);
    return f > hi ? hi : f;
}

// DRAIN RATE, in ppm, while retargeting.
//
// The first attempt at this walked the TARGET down and let the PI
// follow. It does not work, and the trace says why: the walk moved
// 2.7 frames/s while the loop's response to a 50-frame error is
// 0.024 frames/s. The gap opened, the guard stopped the walk, and it
// parked 44 frames from where it started. To be trackable the walk
// would have to take about fourteen hours.
//
// The loop's timidity is the point - it is what makes the correction
// inaudible - so the answer is not to fight it but to stop asking it to
// do this job. Retargeting is a COMMANDED drain: hold a fixed trim
// until the backlog reaches the wanted depth, then hand back to the PI
// with the new target. 200 ppm moves ~9.6 frames/s, so 40 ms -> 15 ms
// takes under two minutes, and 0.02% of pitch error while it runs is
// well below anything audible.
#define BR_CLK_DRAIN_PPM       200.0

static void BridgeClockSendDir(BridgeAgent* a, int ppm, int is_capture) {
    EmuBridgeClock c;
    OVERLAPPED ov;
    DWORD got = 0;

    if (!a->ctl) return;
    memset(&c, 0, sizeof(c));
    c.struct_size = sizeof(c);
    c.instance    = a->instance;
    c.is_capture  = (unsigned long)is_capture;
    c.ppm         = ppm;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return;
    if (!DeviceIoControl(a->ctl, IOCTL_EMUBRIDGE_SET_CLOCK, &c, sizeof(c),
                         NULL, 0, &got, &ov) &&
        GetLastError() == ERROR_IO_PENDING) {
        GetOverlappedResult(a->ctl, &ov, &got, TRUE);
    }
    CloseHandle(ov.hEvent);
}

// The render direction, which is what every existing caller means.
static void BridgeClockSend(BridgeAgent* a, int ppm) {
    BridgeClockSendDir(a, ppm, 0);
}

static void BridgeClockServo(BridgeAgent* a) {
    // EMUSBK_BRIDGE_NO_CLOCK=1 leaves the driver's clock alone entirely,
    // so the servo's own cost can be measured against its benefit. A
    // diagnostic switch; unset in normal use.
    {
        static int checked = 0, off = 0;
        if (!checked) {
            char  e[8] = {0};
            DWORD n = GetEnvironmentVariableA("EMUSBK_BRIDGE_NO_CLOCK", e, sizeof e);
            off = (n > 0 && e[0] == '1');
            checked = 1;
        }
        if (off) return;
    }
    // No engine, no device clock to follow: hand the driver back its own
    // nominal rate and forget the loop state, or the integrator would
    // resume from wherever the last device left it.
    if (!a->hw_thread || !a->hw_eng) {
        if (a->clk_ppm != 0) {
            BridgeClockSend(a, 0);
            BridgeHwLog(L"[emusbk_bridge] %s: clock trim released\n", a->name);
        }
        a->clk_ppm    = 0;
        a->clk_i      = 0.0;
        a->clk_target = 0.0;
        a->clk_draining = 0;
        a->clk_catching = 0;
        a->clk_dip_max  = 0.0;      // the next route measures its own
        a->clk_peak      = 0.0;
        a->clk_peak_seen = 0;
        InterlockedExchange(&a->hw_refill, 0);
        EmusbkRateMeterReset(&a->clk_meter);
        a->clk_qpc.QuadPart = 0;
        a->clk_last_qpc     = 0;    // the next engine's first pair only records
        a->clk_last_frames  = 0;
        a->clk_ff_seeded    = 0;    // and its average starts from its first reading
        return;
    }

    {
        // Take and clear the accumulator in one go. A packet callback
        // landing between these two adds one sample to the NEXT window,
        // which is harmless; losing the window entirely would not be.
        const LONG sum = InterlockedExchange(&a->hw_occ_sum, 0);
        const LONG n   = InterlockedExchange(&a->hw_occ_n, 0);
        double occ, err, ppm;
        int    send;

        if (n < BR_CLK_MIN_SAMPLES) {
            return;                 // stream just started, or stalled
        }
        occ = (double)sum / (double)n;

        // Did any packet in this window run dry, or spend it refilling?
        // Then the window describes the refill, not the two clocks: its
        // mean is dragged down and its low is empty. It still re-arms the
        // low-water mark and feeds the rate meter below, and then goes no
        // further - not into the dip measurement, not into a decision to
        // end a drain, not into the loop.
        const LONG dry = InterlockedExchange(&a->hw_dry, 0);

        // Take and re-arm the low-water mark.
        //
        // Two readings, because they answer different questions and the
        // first version only gave one of them:
        //
        //   the all-time WORST says how close this stream ever came to
        //   empty - the number that decides whether a cushion is big
        //   enough;
        //   the periodic WINDOW low says where the floor normally sits -
        //   the number that says how much could safely be given back.
        //
        // Reporting only new worsts hid the second entirely: a single
        // 130-frame dip during startup suppressed every later line, and
        // startup is not representative of anything.
        //
        // Hence the worst is only tracked once the target exists, i.e.
        // after the priming transient has passed.
        {
            const LONG low = InterlockedExchange(&a->hw_low, 0x7FFFFFFF);
            const int rate = a->hw_rate > 0 ? a->hw_rate : 48000;
            // Not while DRAINING: the backlog is being lowered on
            // purpose then, so every tick would register a new worst and
            // the log would fill with the descent. An excursion is a dip
            // we did not ask for.
            if (low != 0x7FFFFFFF && a->clk_target > 0.0 && !a->clk_draining) {
                // The worst is a MARGIN, not an absolute backlog.
                //
                // An absolute low stops meaning anything once the
                // target moves: after a drain, 700 frames against a
                // 720 target is the same health as 1538 against 1790,
                // but a raw comparison calls it a new record every
                // tick. The margin is what the cushion actually has
                // left, whatever depth it is holding.
                const LONG margin = low - (LONG)(a->clk_target + 0.5);
                if (!a->clk_low_seen || margin < a->clk_low_worst) {
                    a->clk_low_seen = 1;
                    a->clk_low_worst = margin;
                    BridgeHwLog(L"[emusbk_bridge] %s: margin %d frames "
                                L"(%.1f ms) above target - new worst\n",
                                a->name, (int)margin, margin * 1000.0 / rate);
                } else if ((a->clk_low_tick++ % 20) == 0) {
                    // ~15 s: often enough to show the steady floor,
                    // rarely enough not to bury a capture.
                    // The MARGIN is the useful figure: how far the floor
                    // sits above the target being held. That is what a
                    // cushion could give back, or needs more of.
                    BridgeHwLog(L"[emusbk_bridge] %s: backlog low-water %d "
                                L"(%.1f ms), target %d, margin %d, worst %d\n",
                                a->name, (int)low, low * 1000.0 / rate,
                                (int)(a->clk_target + 0.5),
                                (int)(low - a->clk_target),
                                (int)a->clk_low_worst);
                }
            }
            // The DIP: how far below its own mean this window's backlog
            // went - the sawtooth plus whatever this machine's scheduling
            // added. Both numbers are taken at the same point (after each
            // packet has consumed), so their difference is honest. Only
            // clean windows, and only once the startup burst has passed: a
            // window that ran dry measures the slip, not the machine, and
            // counting it would raise the floor a chunk for every slip.
            if (low != 0x7FFFFFFF && !dry && a->clk_settle <= 0) {
                const double dip = occ - (double)low;
                if (dip > a->clk_dip_max) a->clk_dip_max = dip;
            }
            // The PEAK: how far above its mean this window's backlog stood -
            // what a refill has to add to a mean depth (BridgeRefillTo). An
            // average, not a worst: it sets where the mean lands, and a
            // single burst must not push every later refill up a chunk. Same
            // gates as the dip, for the same reasons.
            const LONG high = InterlockedExchange(&a->hw_high, -1);
            if (high >= 0 && !dry && a->clk_settle <= 0) {
                const double pk = (double)high - occ;
                if (pk >= 0.0) {
                    if (!a->clk_peak_seen) { a->clk_peak = pk; a->clk_peak_seen = 1; }
                    else                   { a->clk_peak += (pk - a->clk_peak) / 8.0; }
                }
            }
        }

        //
        // FEED-FORWARD: measure the device's rate instead of deducing it.
        //
        // The backlog is the INTEGRAL of the rate difference, so a loop
        // that sees only the backlog has to integrate a second time to
        // recover the rate - which is why acquisition took minutes and
        // overshot on the way. The rate is directly observable: frames
        // the device demanded, over QPC elapsed.
        //
        // This measurement is independent of the trim we are applying -
        // the device drains at its own clock whatever we do to Windows -
        // so it is a true feed-forward term, and the PI below is left
        // with only the residual phase error to hold.
        //
        // The accumulate-long-and-forget-slowly reasoning, and the gates
        // that keep a warm-up reading out of the loop, live in
        // engine/emusbk_ratemeter.h - shared, because every cushion in
        // this project has the same measurement available and none of the
        // others takes it yet.
        //
        {
            // The count and its clock come as a pair from the packet
            // thread. Reading QPC here instead paired a count taken at
            // the last packet with a time up to a packet later, and the
            // trim carried that as +-15 ppm of noise, seventy clock
            // writes a minute (measured 2026-09-10, "device -7..-36").
            (void)InterlockedExchange(&a->hw_drain, 0);   // kept for the drain log
            EmusbkRateMeterFeedStamp(&a->clk_meter, &a->hw_stamp,
                                     &a->clk_last_frames, &a->clk_last_qpc,
                                     (double)a->hw_rate);
        }

        // A window that ran dry or refilled stops here (see `dry` above).
        // The one thing done with it: if the depth being held is below the
        // floor - a target taken before this machine's dips were known -
        // the refill under way is told to go to the floor instead. The gap
        // is being paid for already; raising the depth any other time
        // would cost one of its own, or minutes of the slow loop.
        if (dry) {
            const LONG dry_packets = InterlockedExchange(&a->hw_dry_packets, 0);
            const double floor_fr = BridgeClkFloor(a, a->hw_rate);
            if (a->clk_target > 0.0 && !a->clk_draining && floor_fr > a->clk_target) {
                a->clk_target = floor_fr;
                InterlockedExchange(&a->hw_refill, BridgeRefillTo(a, floor_fr));
            }
            if (dry_packets > 0) {
                BridgeHwLog(L"[emusbk_bridge] %s: ran dry (%ld packet(s)), "
                            L"refilling to %ld frames; floor %d (chunk %ld, "
                            L"deepest dip %d)\n",
                            a->name, (long)dry_packets,
                            (long)InterlockedCompareExchange(&a->hw_refill, 0, 0),
                            (int)(floor_fr + 0.5),
                            (long)(a->ring ? a->ring->buffer_frames : 0),
                            (int)(a->clk_dip_max + 0.5));
            }
            return;
        }

        //
        // The target is MEASURED, not assumed.
        //
        // The agent keeps BR_PENDED requests in flight, so when the
        // stream starts they complete together and about four slices
        // land in the ring at once - the backlog settles a good deal
        // above the cushion the cursor was primed to, and stays there.
        // That is a startup burst, not drift, and a clock trim can only
        // remove it at parts per million: minutes of walking, with a
        // large excursion on the way, to reach a number that was never
        // better than the one it started from.
        //
        // What actually causes the clicks is the backlog MOVING - to
        // empty, or past a lap. Holding it wherever it naturally settles
        // stops that just as well, needs no correction beyond the real
        // clock difference, and costs no resnap discontinuity.
        //
        if (a->clk_target <= 0.0) {
            if (a->clk_settle > 0) {
                a->clk_settle--;
                return;               // let the burst pass before measuring
            }
            a->clk_target = occ;
            {
                const double lo = BridgeClkFloor(a, a->hw_rate);
                double hi = BridgeMsFrames(BR_CLK_TARGET_MAX_MS, a->hw_rate);
                // Only the page's playback buffer puts the floor above the
                // ceiling (the measured one is capped at it): it is chosen.
                if (hi < lo) hi = lo;
                if (a->clk_target < lo) a->clk_target = lo;
                if (a->clk_target > hi) a->clk_target = hi;
            }
            // From now on a dry-out has a depth to refill to.
            InterlockedExchange(&a->hw_refill, BridgeRefillTo(a, a->clk_target));
            // Divide by the ACTUAL rate, not a hardcoded 48. This said
            // "/ 48.0" and so reported milliseconds as though every
            // stream were 48 kHz: in the rate sweep the target appeared
            // to climb from 36 ms to 152 ms across 44.1k -> 192k, which
            // looked like latency exploding with rate. It was not - the
            // real figure is 35-41 ms at every rate. A wrong unit in a
            // log is worse than no log; it invents a bug to chase.
            BridgeHwLog(L"[emusbk_bridge] %s: clock target %d frames (%.1f ms)\n",
                        a->name, (int)(a->clk_target + 0.5),
                        a->clk_target * 1000.0 /
                            (a->hw_rate > 0 ? a->hw_rate : 48000));
            return;
        }
        //
        // RETARGET BY DRAINING, not by moving the goalposts.
        //
        // The cushion the burst leaves is honest but arbitrary - measured
        // at 33, 35, 39 and 43 ms across sessions, and it grew when
        // BR_PENDED did. Here we drive it to a chosen depth by commanding
        // the trim outright, and only then hand back to the PI.
        //
        // Not a cursor resnap, which would be a discontinuity: this is
        // the same ppm trim the servo uses, just driven deliberately.
        //
        {
            const int rate = a->hw_rate > 0 ? a->hw_rate : 48000;
            // Down to the floor, measured on this stream (BridgeClkFloor) -
            // re-read every tick, so a deeper dip seen on the way ends the
            // drain higher.
            const double want  = BridgeClkFloor(a, rate);
            const LONG   chunk = a->ring ? a->ring->buffer_frames : 0;

            // Worth a drain only for more than a chunk above the floor: the
            // backlog moves a chunk at a time anyway. (This was a flat 64
            // frames, which is a different duration at every rate.)
            if (want > 0.0 && !a->clk_draining &&
                a->clk_target > want + (double)chunk) {
                a->clk_draining = 1;
                a->clk_drain_tick = 0;
                BridgeHwLog(L"[emusbk_bridge] %s: draining cushion "
                            L"%d -> %d frames (%.0f ppm; floor from chunk %ld, "
                            L"deepest dip %d)\n",
                            a->name, (int)(a->clk_target + 0.5),
                            (int)(want + 0.5), BR_CLK_DRAIN_PPM,
                            (long)chunk, (int)(a->clk_dip_max + 0.5));
            }

            if (a->clk_draining) {
                // Done when the backlog has actually arrived - the BACKLOG,
                // not the target, because the backlog is what the latency
                // is. The depth then held is the floor itself: in a clean
                // drain the backlog arrives within a few frames of it, and
                // a backlog that fell further than that must not become the
                // target - that is how 212 frames were adopted, less than
                // one chunk. (A window that ran dry never gets here.)
                if (occ <= want) {
                    a->clk_target  = want;
                    a->clk_draining = 0;
                    a->clk_i        = 0.0;   // the PI starts clean
                    BridgeHwLog(L"[emusbk_bridge] %s: drained, holding "
                                L"%d frames (%.1f ms), backlog %d\n",
                                a->name, (int)(want + 0.5), want * 1000.0 / rate,
                                (int)(occ + 0.5));
                } else {
                    // While draining, a dry-out refills to where the drain
                    // has got to, not back up to where it started.
                    InterlockedExchange(&a->hw_refill, BridgeRefillTo(a, occ));
                    // Command the trim directly. Negative slows the
                    // producer, so the backlog falls.
                    // A drain runs for a couple of MINUTES and the PI
                    // does not report while it does. Say where it has
                    // got to: every 10 ticks is ~7.5 s, enough to see
                    // progress without burying a capture.
                    if ((a->clk_drain_tick++ % 10) == 0) {
                        BridgeHwLog(L"[emusbk_bridge] %s: draining, %d frames to go\n",
                                    a->name, (int)(occ - want + 0.5));
                    }
                    const int drain_ppm = -(int)BR_CLK_DRAIN_PPM;
                    if (drain_ppm != a->clk_ppm) {
                        a->clk_ppm = drain_ppm;
                        BridgeClockSend(a, drain_ppm);
                    }
                    return;               // the PI does not run while draining
                }
            }
        }

        //
        // CATCH UP AFTER A SLIP THAT DID NOT RUN DRY - the drain's mirror.
        //
        // A producer that is a period late (a player's exclusive stream, each
        // time Windows adds or removes an endpoint) drops the backlog by a
        // chunk at once. If that does not empty it, nothing gaps - but the
        // cushion is then a chunk short, the slow PI takes minutes to put it
        // back, and a second slip in that time runs dry (measured
        // 2026-09-17: two slips 15 s apart, one click). So a clean window
        // whose mean sits more than half a chunk under the target commands
        // +BR_CLK_DRAIN_PPM - inaudible, the rate the drain uses - until the
        // mean is back, then hands back to the PI. The PI's integrator is
        // left alone: a slip is a step in phase, not an error in rate.
        {
            const LONG chunk = a->ring ? a->ring->buffer_frames : 0;
            if (!a->clk_catching && chunk > 0 &&
                occ < a->clk_target - (double)chunk / 2.0) {
                a->clk_catching = 1;
                BridgeHwLog(L"[emusbk_bridge] %s: backlog %d under target %d "
                            L"(a slip, chunk %ld) - catching up at %+.0f ppm\n",
                            a->name, (int)(occ + 0.5), (int)(a->clk_target + 0.5),
                            (long)chunk, BR_CLK_DRAIN_PPM);
            }
            if (a->clk_catching) {
                if (occ >= a->clk_target) {
                    a->clk_catching = 0;
                    BridgeHwLog(L"[emusbk_bridge] %s: caught up, backlog %d, "
                                L"target %d\n", a->name, (int)(occ + 0.5),
                                (int)(a->clk_target + 0.5));
                } else {
                    InterlockedExchange(&a->hw_refill, BridgeRefillTo(a, a->clk_target));
                    const int up = (int)BR_CLK_DRAIN_PPM;
                    if (up != a->clk_ppm) {
                        a->clk_ppm = up;
                        BridgeClockSend(a, up);
                    }
                    return;               // the PI does not run while catching up
                }
            }
        }

        err = occ - a->clk_target;
        // Holding: a dry-out refills to the depth held.
        InterlockedExchange(&a->hw_refill, BridgeRefillTo(a, a->clk_target));

        // A backlog ABOVE target means the producer is ahead of the
        // device, so the driver's clock must slow down: the sign is
        // negative.
        a->clk_i -= BR_CLK_KI * err;
        if (a->clk_i >  BR_CLK_MAX) a->clk_i =  BR_CLK_MAX;
        if (a->clk_i < -BR_CLK_MAX) a->clk_i = -BR_CLK_MAX;

        // Measured rate + phase correction. The integrator no longer
        // carries the whole answer, only what the measurement misses.
        // Feed-forward carries the RATE; the PI carries only the phase
        // it misses. While the meter is still warming up it contributes
        // nothing at all - which is not the same as contributing zero,
        // and the meter is careful about the difference.
        {
            // The meter's reading, AVERAGED before it is applied. The
            // device's rate is a crystal: constant over minutes, drifting
            // over hours. The meter still carries a few ppm of residual
            // (USB completion jitter over its window - sd 3.7 measured
            // with the paired sampling), and handing that straight to
            // the driver's clock was a write nearly every tick. A ~20 s
            // average (alpha 1/30 at 0.75 s ticks) leaves well under a
            // ppm; the hysteresis below then rarely has anything to do.
            // Seeded on the first valid reading rather than climbing
            // from zero, so acquisition does not start 27 ppm away.
            double ff = 0.0;
            if (EmusbkRateMeterPpm(&a->clk_meter, &ff)) {
                if (!a->clk_ff_seeded) { a->clk_ff_ema = ff; a->clk_ff_seeded = 1; }
                else                   { a->clk_ff_ema += (ff - a->clk_ff_ema) / 30.0; }
                ff = a->clk_ff_ema;
            }
            ppm = ff + a->clk_i - BR_CLK_KP * err;
        }
        if (ppm >  BR_CLK_MAX) ppm =  BR_CLK_MAX;
        if (ppm < -BR_CLK_MAX) ppm = -BR_CLK_MAX;

        send = (int)(ppm >= 0 ? ppm + 0.5 : ppm - 0.5);
        double ffdbg = 0.0;
        (void)EmusbkRateMeterPpm(&a->clk_meter, &ffdbg);
        // HYSTERESIS OF 2 PPM. The meter's residual (USB completion
        // jitter over its window) is a few ppm, and a 1 ppm rounding
        // step turned that into a clock write on almost every tick -
        // about seventy a minute, measured with the count paired to its
        // clock and without. A ppm or two of error costs 0.05 frames a
        // second, which the PI holds; the writes are what is avoided.
        // A change of 2 or more, or a return to exactly zero, is sent.
        {
            const int delta = send - a->clk_ppm;
            const int moved = (delta >= 2 || delta <= -2) ||
                              (send == 0 && a->clk_ppm != 0);
            if (!moved) send = a->clk_ppm;
        }
        if (send != a->clk_ppm) {
            a->clk_ppm = send;
            BridgeClockSend(a, send);
            // Chatty while it acquires (about one line a second),
            // then silent - a locked servo stops changing. That
            // shape is exactly what you want to see in a capture:
            // if it never goes quiet, it is not locking.
            BridgeHwLog(L"[emusbk_bridge] %s: clock trim %+d ppm (device %+d ppm, loop %+d, backlog %d/%d)\n",
                        a->name, send, (int)ffdbg,
                        (int)(a->clk_i - BR_CLK_KP * err),
                        (int)(occ + 0.5), (int)(a->clk_target + 0.5));
        }
    }
}

// The CAPTURE direction's clock servo.
//
// Same shape as BridgeClockServo, same actuator, opposite arrow: the
// driver's clock paces what Windows READS, and the source ring is
// filled by a clock we do not own. Holding the backlog where it
// naturally settles is what stops the cursor walking into a starve or
// a lap.
//
// Feed-forward is deliberately NOT used here. On the render side it
// pays because the measurement is the device's own demand count; here
// the observable is a producer cursor, which is the noisy kind - and
// both hub sites measured it as making the loop slightly WORSE
// (2026-08-23). The PI on backlog is the part that demonstrably
// fixed the render clicks, so that is the part taken.
static void BridgeCaptureClockServo(BridgeAgent* a) {
    const LONG cap = InterlockedCompareExchange(&a->cap_rate, 0, 0);
    if (cap <= 0) {
        if (a->cap_clk_ppm != 0) {
            BridgeClockSendDir(a, 0, 1);
            BridgeHwLog(L"[emusbk_bridge] %s: capture clock released\n",
                        a->name);
        }
        a->cap_clk_ppm    = 0;
        a->cap_clk_i      = 0.0;
        a->cap_clk_target = 0.0;
        a->cap_clk_rate   = 0;
        a->cap_clk_settle = BR_CLK_SETTLE;
        InterlockedExchange(&a->cap_occ_sum, 0);
        InterlockedExchange(&a->cap_occ_n, 0);
        InterlockedExchange(&a->cap_occ_low, 0x7FFFFFFF);
        InterlockedExchange(&a->cap_dry, 0);
        InterlockedExchange(&a->cap_dip_max, 0);
        return;
    }

    // Re-arm when the rate moves. The target is a FRAME count measured
    // at one rate, so carrying it across a rate change silently turns
    // it into a different DURATION: 254 frames is 5.3 ms at 48k and
    // 1.3 ms at 192k.
    //
    // The render side never needed this because a rate change tears
    // down and reopens the hardware engine, and that path resets the
    // target. Nothing tears down on the capture side - Windows just
    // reopens the endpoint - so the only reset was `cap_rate <= 0`,
    // which back-to-back sessions never hit.
    //
    // Measured 2026-08-24: without this, a six-rate sweep held the 48k
    // target through every rate and the loop railed at +300 ppm with a
    // backlog of 6 frames. Every counter looked busy; nothing said the
    // target was for the wrong rate.
    if (a->cap_clk_rate != cap) {
        a->cap_clk_rate   = cap;
        a->cap_clk_target = 0.0;
        a->cap_clk_i      = 0.0;
        a->cap_clk_settle = BR_CLK_SETTLE;
        InterlockedExchange(&a->cap_occ_sum, 0);
        InterlockedExchange(&a->cap_occ_n, 0);
        // The dip is frames at the old rate, against the old source.
        InterlockedExchange(&a->cap_occ_low, 0x7FFFFFFF);
        InterlockedExchange(&a->cap_dry, 0);
        InterlockedExchange(&a->cap_dip_max, 0);
        return;
    }

    const LONG sum = InterlockedExchange(&a->cap_occ_sum, 0);
    const LONG n   = InterlockedExchange(&a->cap_occ_n, 0);
    const LONG low = InterlockedExchange(&a->cap_occ_low, 0x7FFFFFFF);
    const LONG dry = InterlockedExchange(&a->cap_dry, 0);
    const LONG floor_fr = InterlockedCompareExchange(&a->cap_floor, 0, 0);

    // A window with a starve or a rebuild in it stops here, as on the
    // render side: it measures the source's slip, not the machine. The one
    // thing done with it - if the depth held is below the floor (a target
    // taken before this stream's dips were known), the target goes to the
    // floor. The rebuild under way already put the backlog there, and the
    // gap is paid for; raising it any other time would cost minutes of the
    // slow loop.
    if (dry) {
        if (a->cap_clk_target > 0.0) {
            if ((double)floor_fr > a->cap_clk_target) a->cap_clk_target = floor_fr;
            BridgeHwLog(L"[emusbk_bridge] %s: capture source ran dry, rebuilt; "
                        L"target %d, floor %ld (deepest dip %ld)\n",
                        a->name, (int)(a->cap_clk_target + 0.5), (long)floor_fr,
                        (long)InterlockedCompareExchange(&a->cap_dip_max, 0, 0));
        }
        return;
    }
    if (n < BR_CLK_MIN_SAMPLES) return;

    const double occ = (double)sum / (double)n;

    // The DIP: how far below its own mean this window's backlog went - the
    // source's sawtooth plus whatever scheduling added. Only clean windows,
    // and only once the startup burst has passed.
    if (low != 0x7FFFFFFF && a->cap_clk_settle <= 0) {
        const LONG dip = (LONG)(occ - (double)low + 0.5);
        if (dip > a->cap_dip_max) InterlockedExchange(&a->cap_dip_max, dip);
    }

    // Measured, not assumed - for the same reason as the render side:
    // the pended requests complete together at stream start, so the
    // backlog settles wherever that burst leaves it, and a ppm trim
    // could only walk that off over minutes.
    if (a->cap_clk_target <= 0.0) {
        if (a->cap_clk_settle > 0) { a->cap_clk_settle--; return; }
        a->cap_clk_target = occ;
        {
            // The floor is measured on this stream (BridgeCapFloor); it is
            // already capped at the ceiling.
            const double lo = (double)floor_fr;
            double hi = BridgeMsFrames(BR_CLK_TARGET_MAX_MS, cap);
            // THE PAGE'S RECORDING BUFFER is the floor then: chosen, so it
            // may sit above the ceiling, and HELD - the cursor was put
            // there (BridgeSrcOpen, or the resnap), and settling wherever
            // the start left it would be a depth nobody chose.
            if (hi < lo) hi = lo;
            if (InterlockedCompareExchange(&a->rec_ovr_ms, 0, 0) > 0) a->cap_clk_target = lo;
            if (a->cap_clk_target < lo) a->cap_clk_target = lo;
            if (a->cap_clk_target > hi) a->cap_clk_target = hi;
        }
        // In ms as well as frames, like the render side. That line
        // carried a hardcoded rate for a while and reported every
        // stream as though it were 48k, which invented a bug to
        // chase; this one carried no duration at all, which hides
        // the opposite question - whether the floor is a DURATION
        // or just a number that happens to look right at one rate.
        BridgeHwLog(L"[emusbk_bridge] %s: capture clock target %d frames "
                    L"(%.1f ms), settled at %d, floor %ld (deepest dip %ld)\n",
                    a->name, (int)(a->cap_clk_target + 0.5),
                    a->cap_clk_target * 1000.0 / cap, (int)(occ + 0.5),
                    (long)floor_fr,
                    (long)InterlockedCompareExchange(&a->cap_dip_max, 0, 0));
        return;
    }

    const double err = occ - a->cap_clk_target;

    // A backlog ABOVE target means the source is ahead of us, so the
    // driver's clock must speed UP to consume faster: the sign is the
    // opposite of the render side, where the same trim moves the
    // PRODUCER. Getting this backwards does not fail to build; it
    // diverges, and reads as random dropouts.
    a->cap_clk_i += BR_CLK_KI * err;
    if (a->cap_clk_i >  BR_CLK_MAX) a->cap_clk_i =  BR_CLK_MAX;
    if (a->cap_clk_i < -BR_CLK_MAX) a->cap_clk_i = -BR_CLK_MAX;

    double ppm = a->cap_clk_i + BR_CLK_KP * err;
    if (ppm >  BR_CLK_MAX) ppm =  BR_CLK_MAX;
    if (ppm < -BR_CLK_MAX) ppm = -BR_CLK_MAX;

    const int send = (int)(ppm >= 0 ? ppm + 0.5 : ppm - 0.5);
    if (send != a->cap_clk_ppm) {
        a->cap_clk_ppm = send;
        BridgeClockSendDir(a, send, 1);
        BridgeHwLog(L"[emusbk_bridge] %s: capture clock trim %+d ppm "
                    L"(backlog %d, target %d)\n",
                    a->name, send, (int)(occ + 0.5),
                    (int)(a->cap_clk_target + 0.5));
    }
}

static DWORD WINAPI BridgeHwThreadProc(LPVOID param) {
    BridgeAgent* a = (BridgeAgent*)param;
    if (a->hw_eng) EngineRun(a->hw_eng, EMUSBK_ENGINE_RUN_FOREVER);
    return 0;
}

// A clock-only member's packets (hw_clk): silence, until its own stop -
// set by BridgeHwClockClose, alone or for the whole route.
static int BridgeHwClockCb(void* user, unsigned char* buf,
                           unsigned long bytes, unsigned int frames) {
    BridgeClockMember* c = (BridgeClockMember*)user;
    (void)frames;
    if (InterlockedCompareExchange(&c->stop, 0, 0)) return 1;
    memset(buf, 0, bytes);
    return 0;
}

static DWORD WINAPI BridgeHwClockThreadProc(LPVOID param) {
    BridgeClockMember* c = (BridgeClockMember*)param;
    if (c && c->eng) EngineRun(c->eng, EMUSBK_ENGINE_RUN_FOREVER);
    return 0;
}

// Open one clock-only member at the route's rate, or schedule its next try
// (engine/emusbk_clock_retry.h). The same rate and the same stereo alt as
// the member that plays, so the master streams at this rate whichever
// pair the cell chose.
static void BridgeHwClockTry(BridgeAgent* a, BridgeClockMember* c,
                             const EmusbkDeviceInfo* devs, int n, int rate) {
    const unsigned long long now = GetTickCount64();
    for (int i = 0; i < n; i++) {
        wchar_t key[32];
        swprintf(key, _countof(key), EMUSBK_HW_KEY_FMT_W, BridgeHashW(devs[i].instance_id));
        if (_wcsicmp(key, c->key) != 0) continue;
        EmusbkEngineCfg ccfg;
        memset(&ccfg, 0, sizeof(ccfg));
        ccfg.iface = 1;
        // The aggregate's URB depth and poll, as the member that plays
        // opened with (hw_es).
        ccfg.expect_channels = BridgePickAlt(rate, 2, a->hw_es.poll_us == EMU_POLL_US_1,
                                             &ccfg.alt, &ccfg.rate_id);
        ccfg.pkt_offset_adj  = -1;
        ccfg.urbs_in_flight  = a->hw_es.urbs;
        InterlockedExchange(&c->stop, 0);
        c->eng = EngineOpenByPath(&ccfg, devs[i].interface_path, BridgeHwClockCb, c);
        if (c->eng) {
            // eng is set before the thread exists, so it never sees a
            // half-made slot.
            DWORD ctid = 0;
            c->thread = CreateThread(NULL, 0, BridgeHwClockThreadProc, c, 0, &ctid);
            if (!c->thread) {
                EngineClose(c->eng);
                c->eng = NULL;
            }
        }
        if (c->eng) {
            wcsncpy_s(c->inst, _countof(c->inst), devs[i].instance_id, _TRUNCATE);
            BridgeDeviceClaimPublish(c->inst, rate, 0);
            EmuClockRetryOpened(&c->retry, now);
            BridgeHwLog(L"[emusbk_bridge] %s: %s member %s running silent for the clock\n",
                        a->name, a->hw_agg, c->key);
        } else {
            if (EngineLastOpenError() == ERROR_SHARING_VIOLATION) {
                EmuClockRetryBusy(&c->retry, now);     // held by another owner: not a fault
            } else {
                EmuClockRetryFailed(&c->retry, now);
            }
            BridgeHwLog(L"[emusbk_bridge] %s: %s member %s did not open (err=%lu) - "
                        L"no clock from it; again in %u ms\n", a->name, a->hw_agg, c->key,
                        EngineLastOpenError(), (unsigned)(c->retry.retry_at - now));
        }
        return;
    }
    EmuClockRetryFailed(&c->retry, now);
    BridgeHwLog(L"[emusbk_bridge] %s: %s member %s is not connected; looking again "
                L"in %u ms\n", a->name, a->hw_agg, c->key, c->retry.wait_ms);
}

// Stop one clock-only member and give its device back, on its own stop
// flag so the member that plays is not touched. Bounded join, result
// checked: a thread that does not exit keeps its engine and its slot
// (BridgeHwClockCb reads it) leaked, and the agent opens no clock member
// again (hw_clk_stuck).
static void BridgeHwClockClose(BridgeAgent* a, BridgeClockMember* c) {
    InterlockedExchange(&c->stop, 1);
    int joined = 1;
    if (c->thread) {
        if (WaitForSingleObject(c->thread, 3000) == WAIT_OBJECT_0) {
            CloseHandle(c->thread);
            if (c->eng) EngineClose(c->eng);
        } else {
            joined = 0;
            a->hw_clk_stuck = 1;
            BridgeHwLog(L"[emusbk_bridge] %s: clock member %s did not stop; leaking it\n",
                        a->name, c->key);
        }
        c->thread = NULL;
    } else if (c->eng) {
        EngineClose(c->eng);
    }
    c->eng = NULL;
    // The claim goes only with the engine that earned it (audit 2 BA2).
    if (c->inst[0]) {
        if (joined) BridgeDeviceClaimRelease(c->inst);
        c->inst[0] = 0;
    }
}

// Once a tick, while the route plays: a clock-only member whose engine
// ended (unplugged, pipeline dead) is closed ALONE and waits on its retry
// timer, the member that plays left running; one that is due is tried
// again. It used to retire the whole route, so a faulty box that died as
// soon as it opened cost the playing pair a reopen every tick.
static void BridgeHwClockService(BridgeAgent* a) {
    if (a->hw_clk_stuck || a->hw_n_clk == 0) return;
    const unsigned long long now = GetTickCount64();
    int want_open = 0;
    for (int i = 0; i < a->hw_n_clk; i++) {
        BridgeClockMember* c = &a->hw_clk[i];
        if (c->eng && (EngineDeviceLost(c->eng) ||
                       (c->thread && WaitForSingleObject(c->thread, 0) == WAIT_OBJECT_0))) {
            BridgeHwLog(L"[emusbk_bridge] %s: %s member %s ended; closing it alone\n",
                        a->name, a->hw_agg, c->key);
            BridgeHwClockClose(a, c);
            if (a->hw_clk_stuck) return;
            EmuClockRetryFailed(&c->retry, now);
        }
        if (!c->eng && EmuClockRetryDue(&c->retry, now)) want_open = 1;
    }
    if (!want_open) return;
    EmusbkDeviceInfo devs[EMUSBK_MAX_DEVICES];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    for (int i = 0; i < a->hw_n_clk; i++) {
        BridgeClockMember* c = &a->hw_clk[i];
        if (!c->eng && EmuClockRetryDue(&c->retry, now)) {
            BridgeHwClockTry(a, c, devs, n, a->hw_rate);
        }
    }
}

// Which device, if any, this bridge is routed straight to:
// HKCU\Software\emusbk\Routing\<bridge>\hw_<8hex> = 1, the same cell a
// virtual uses - or agg_<name>, which resolves to one.

// *via_agg = 1 when the key came from an aggregate cell: that store's pair
// means a MEMBER, already chosen by the resolver, and the member plays stereo.
// `agg` then names the aggregate, whose other members run silent for the
// clock (hw_clk); empty otherwise.
static int BridgeRoutedHw(const wchar_t* name, wchar_t* out, size_t cch, int* via_agg,
                          wchar_t* agg, size_t agg_cch) {
    out[0] = 0;
    *via_agg = 0;
    agg[0] = 0;
    wchar_t key[220];
    swprintf(key, _countof(key), EMUSBK_REG_ROUTING_W L"\\%s", name);
    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_QUERY_VALUE, &h)
        != ERROR_SUCCESS) return 0;
    int found = 0;
    for (DWORD i = 0; !found; i++) {
        wchar_t vname[80];
        DWORD cchv = (DWORD)_countof(vname);
        DWORD type = 0, data = 0, cb = sizeof(data);
        LSTATUS ls = RegEnumValueW(h, i, vname, &cchv, NULL, &type,
                                   (BYTE*)&data, &cb);
        if (ls == ERROR_NO_MORE_ITEMS) break;
        if (ls != ERROR_SUCCESS && ls != ERROR_MORE_DATA) break;
        // == 1, not truthy: 2 is a route the panel has HELD because the
        // device's two directions want different rates, and a held route
        // must not carry audio.
        if (type != REG_DWORD || data != 1) continue;
        // AN AGGREGATE resolves to one of its member devices - the
        // clock master - and is translated here so everything below
        // sees the hw_ key it always saw. That includes the "device is
        // not connected" path and the stop/start logic, which is the
        // point of translating rather than branching.
        //
        // A resolve that FAILS is not an error: it means a host has the
        // aggregate open, and then the agent must stay off its members.
        // Reporting no route is exactly right - the caller stops the
        // engine, which is the release this needs - and the agent tick
        // re-runs this, so the device comes back when the host lets go.
        if (wcsncmp(vname, L"agg_", 4) == 0) {
            wchar_t master[40];
            if (!EmuAggregateResolveSink(vname + 4, master, _countof(master))) {
                continue;
            }
            wcsncpy_s(out, cch, master, _TRUNCATE);
            wcsncpy_s(agg, agg_cch, vname + 4, _TRUNCATE);
            *via_agg = 1;
            found = 1;
            continue;
        }
        if (wcsncmp(vname, L"hw_", 3) != 0) continue;
        // RULE A (CLAUDE2.md): a host has this box's own entry open - the
        // agent stays off it exactly as off a held aggregate above. No
        // route, so the caller stops the engine; the next tick finds the
        // route again once the host lets go.
        if (EmuBoxHeldByHost(vname)) continue;
        wcsncpy_s(out, cch, vname, _TRUNCATE);
        found = 1;
    }
    RegCloseKey(h);
    return found;
}

static void BridgeHwStart(BridgeAgent* a, const wchar_t* want, int rate, int via_agg,
                          const wchar_t* agg);

// A route whose 3/4 its stream does not carry plays silence
// (BridgeHwPacketCb, EmuSinkPairByteOffset; owner, 2026-10-24) - and says
// why in a tray notice naming the bridge (EmuSinkPairSilentNotice), ONCE, as
// it enters that state: at the open, or when the tick moves its pair to 3/4.
static void BridgeHwPairSilentSay(BridgeAgent* a, const wchar_t* hw_key, int rate) {
    const int silent = EmuSinkPairByteOffset(
        a->hw_out_ch, (int)InterlockedCompareExchange(&a->hw_pair, 0, 0)) < 0;
    if (silent && !a->hw_pair_silent) EmuSinkPairSilentNotice(hw_key, a->name, rate);
    a->hw_pair_silent = silent;
}

static void BridgeHwStop(BridgeAgent* a) {
    if (!a->hw_thread) { a->hw_key[0] = 0; return; }
    InterlockedExchange(&a->hw_stop, 1);
    // Bounded join, result CHECKED: on timeout the engine is leaked
    // rather than closed under a thread still inside its callback.
    const int joined = WaitForSingleObject(a->hw_thread, 3000) == WAIT_OBJECT_0;
    if (joined) {
        CloseHandle(a->hw_thread);
        if (a->hw_eng) EngineClose(a->hw_eng);
    } else {
        a->hw_stuck = 1;
        BridgeHwLog(L"[emusbk_bridge] %s: hw route %s did not stop; leaking it - no "
                    L"hardware route until the service restarts\n", a->name, a->hw_key);
    }
    a->hw_thread = NULL;
    a->hw_eng    = NULL;
    a->hw_key[0] = 0;
    a->hw_rate   = 0;
    a->hw_pair_silent = 0;           // a reopen says it again (BridgeHwPairSilentSay)
    // The claim goes only with the engine that earned it (audit 2 BA2): a
    // leaked engine still holds the box's pipe, and releasing the claim
    // showed the box free to the panel and to DAWs, whose open then failed
    // with nothing to explain it.
    if (a->hw_inst[0]) {
        if (joined) BridgeDeviceClaimRelease(a->hw_inst);
        a->hw_inst[0] = 0;
    }
    // The aggregate's clock-only members, each on its own stop flag. The
    // same bounded join, the same leak on a timeout (BridgeHwClockClose).
    for (int i = 0; i < a->hw_n_clk; i++) BridgeHwClockClose(a, &a->hw_clk[i]);
    a->hw_n_clk = 0;
    a->hw_agg[0] = 0;
    a->hw_agg_members[0] = 0;
}

// Keep a routed device open when nothing is playing? The hub's own
// setting, read here so the direct route obeys the same policy.
static int BridgeHoldDevice(void) {
    DWORD v = 0, cb = (DWORD)sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, EMUSBK_REG_MIXER_W,
                     L"HoldDevice", RRF_RT_REG_DWORD, NULL, &v, &cb)
            != ERROR_SUCCESS) {
        return 0;
    }
    return v ? 1 : 0;
}

// THE SETTINGS PAGE'S BUFFERS (EMUSBK_EP_PLAY_MS_W / _REC_MS_W) for one
// bridge, whole ms; 0 = Auto, and so is anything unreadable or past the
// rule. Read on every tick, as the hold-device setting is, so a change on
// the page lands within one.
static LONG BridgeBufferMsRead(const wchar_t* name, const wchar_t* value) {
    wchar_t key[200];
    DWORD v = 0, cb = (DWORD)sizeof(v);
    if (!name || !name[0]) return 0;
    swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, name);
    if (RegGetValueW(HKEY_CURRENT_USER, key, value, RRF_RT_REG_DWORD, NULL, &v, &cb)
            != ERROR_SUCCESS || v > EMU_BRIDGE_BUF_MS_MAX) {
        return 0;
    }
    return (LONG)v;
}

// Follow the page. PLAYBACK: the route compares it with the value it
// opened with and reopens at the new depth (BridgeHwSync) - one short gap,
// where the servo's inaudible rate would take minutes to walk there.
// RECORDING: the capture cursor moves to the new depth on its next fill
// (cap_resnap) and the servo takes its target afresh there; its integrator
// is kept, because the two clocks have not changed.
static void BridgeBuffersSync(BridgeAgent* a) {
    const LONG play = BridgeBufferMsRead(a->name, EMUSBK_EP_PLAY_MS_W);
    const LONG rec  = BridgeBufferMsRead(a->name, EMUSBK_EP_REC_MS_W);
    if (play != InterlockedCompareExchange(&a->play_ovr_ms, 0, 0)) {
        BridgeHwLog(L"[emusbk_bridge] %s: playback buffer %ld ms (0 = Auto)\n",
                    a->name, (long)play);
        InterlockedExchange(&a->play_ovr_ms, play);
    }
    if (rec != InterlockedCompareExchange(&a->rec_ovr_ms, 0, 0)) {
        BridgeHwLog(L"[emusbk_bridge] %s: recording buffer %ld ms (0 = Auto)\n",
                    a->name, (long)rec);
        InterlockedExchange(&a->rec_ovr_ms, rec);
        a->cap_clk_target = 0.0;
        a->cap_clk_settle = BR_CLK_SETTLE;
        InterlockedExchange(&a->cap_resnap, 1);
    }
}

// `early`: a pass the render thread asked for the moment its stream started
// (BridgeAgentsWake), between ticks. It opens a route without waiting for
// the next tick and acts on every reason to retire except a STOP, which
// is counted in ticks only - an early pass two milliseconds after a tick
// is not a second look.
static void BridgeHwSync(BridgeAgent* a, int early) {
    // A playback thread that never stopped still runs on this agent's
    // hw_* state (hw_stuck): nothing may start over it.
    if (a->hw_stuck) return;
    wchar_t want[32], agg[80];
    int via_agg = 0;
    const int have_route = BridgeRoutedHw(a->name, want, _countof(want), &via_agg,
                                          agg, _countof(agg));
    const int rate = (int)InterlockedCompareExchange(&a->rate, 0, 0);

    // One line per CHANGE of the two inputs this decision is made from,
    // so a route that never opens says which of them was missing.
    if (have_route != a->hw_log_route || rate != a->hw_log_rate) {
        BridgeHwLog(L"[emusbk_bridge] %s: hw route=%s rate=%d\n",
                    a->name, have_route ? want : L"(none)", rate);
        a->hw_log_route = have_route;
        a->hw_log_rate  = rate;
    }

    // A ROUTE WHOSE ENGINE HAS DIED is retired here, and reopened below in
    // the same pass when the route still wants it (audit 2026-10-24, BA1).
    //
    // The engine ends on its own when the device goes (an unplug or a
    // replug) or the pipeline dies (a burst of URB errors), and both set
    // EngineDeviceLost; nothing else ends it, since the packet callback
    // stops it only on hw_stop, which BridgeHwStop sets. Nothing here
    // looked, so hw_thread stayed set over a dead engine: every check
    // below saw the same route, rate and layout and kept it, and the
    // bridge played nothing until Windows stopped the stream or the
    // route changed. The thread test covers any exit the flag would not;
    // the flag sees the loss while the thread is still unwinding. The
    // virtual endpoint has had this check since 2026-08-20
    // (emusbk_virtual.cpp, "routed device lost").
    //
    // BridgeHwStop's join returns at once on an exited thread, closes the
    // engine and releases the claim. If the device is not back yet, the
    // reopen below logs "not connected" and the next tick tries again.
    if (a->hw_thread &&
        (EngineDeviceLost(a->hw_eng) ||
         WaitForSingleObject(a->hw_thread, 0) == WAIT_OBJECT_0)) {
        BridgeHwLog(L"[emusbk_bridge] %s: hw route %s engine ended (%s); "
                    L"reopening\n", a->name, a->hw_key,
                    EngineDeviceLost(a->hw_eng) ? L"device lost" : L"thread exited");
        BridgeHwStop(a);
    }
    // A change of a routed aggregate's Members: the boxes running are no
    // longer the aggregate, so the route is retired whole and reopened
    // below. A clock-only member that ENDED is not that - it is closed
    // alone and retried on its timer, the member that plays left running
    // (BridgeHwClockService, further down, once the route is kept).
    if (a->hw_thread && a->hw_agg[0]) {
        wchar_t members[512];
        AggregateMembersGet(a->hw_agg, members, _countof(members));
        if (_wcsicmp(members, a->hw_agg_members) != 0) {
            BridgeHwLog(L"[emusbk_bridge] %s: aggregate %s members changed; reopening\n",
                        a->name, a->hw_agg);
            BridgeHwStop(a);
        }
    }

    if (a->hw_thread) {
        // Retire on: route gone, route moved, playback stopped, or the
        // rate changed under us.
        //
        // The engine is opened for ONE rate: BridgePickAlt turns the rate
        // into an alt and a rate-id, and those are fixed for the life of
        // the engine. Windows switching its mix format therefore means a
        // different alt, and the only way to get there is to retire and
        // reopen.
        //
        // This used to test only `rate <= 0` while claiming to catch a
        // rate change. It got away with it because a format switch stops
        // the render stream first, so the rate passes through 0 on the
        // way - but that is Windows' behaviour, not our invariant, and
        // anything that changed the rate without dropping the stream
        // would have left the engine streaming into the wrong alt with
        // nothing to say so.
        // HOLD DEVICE (opt-in, default off): a stopped player does not
        // close the engine.
        //
        // This does NOT silence the stop click - measured 2026-09-08,
        // the click is the converter's own, it fires at the same level
        // whatever the device gain, and an ASIO host straight into the
        // hardware ASIO driver clicks identically with none of this code
        // in the path. Holding the device only spares the open/close on
        // a player that starts and stops repeatedly, which is why it is
        // a setting and not the default. Every other reason below is a
        // real reconfiguration and still retires at once.
        if (have_route && _wcsicmp(a->hw_key, want) == 0 &&
            rate <= 0 && rate != a->hw_rate && BridgeHoldDevice()) {
            return;
        }

        // A STOP IS RETIRED ONLY ONCE IT HAS LASTED A TICK. The driver
        // reports a paused stream and a released one alike (running = 0),
        // and this check runs once a tick, so a pause of a tenth of a
        // second used to retire the route whenever a tick happened to land
        // inside it - about one pause in seven (2026-10-14) - and cost a
        // reopen and a fresh settle from the start-up cushion, where the
        // pauses the tick missed cost only a dry-out and one refill.
        // Seeing the stop on two ticks in a row takes the chance out of
        // it: a stop shorter than a tick is always ridden out, a real
        // stop is still released, one tick later than it was.
        if (have_route && _wcsicmp(a->hw_key, want) == 0 && rate <= 0) {
            if (early) return;
            if (++a->hw_stop_ticks < 2) return;
        } else {
            a->hw_stop_ticks = 0;
        }

        if (!have_route || _wcsicmp(a->hw_key, want) != 0 ||
            rate <= 0 || rate != a->hw_rate) {
            BridgeHwLog(L"[emusbk_bridge] %s: retiring hw route (route=%d "
                        L"key=%s rate=%d, opened at %d)\n",
                        a->name, have_route, want, rate, a->hw_rate);
            BridgeHwStop(a);
            return;
        }
        // THE LAYOUT (engine/emusbk_sink_layout.h). The box's channel mode
        // is another alt, so a change retires the route and the next tick
        // reopens it; the PAIR is the same stream with the stereo written
        // elsewhere, so it switches live.
        {
            const int req_ch = via_agg ? 2 : EmuDeviceOutChannelsStored(a->hw_inst);
            if (req_ch != a->hw_req_ch || via_agg != a->hw_via_agg) {
                BridgeHwLog(L"[emusbk_bridge] %s: retiring hw route (%s: %d channels, "
                            L"opened for %d)\n", a->name, want, req_ch, a->hw_req_ch);
                BridgeHwStop(a);
                return;
            }
            // THE ENGINE SETTINGS: the page (the box's, or its aggregate's)
            // moved the poll or the URB depth. Another alt or another
            // pipeline, so the same retire-and-reopen.
            {
                EmuEngineSettings es;
                EmuEngineSettingsFor(via_agg ? a->hw_agg : NULL, a->hw_inst, &es);
                if (es.urbs != a->hw_es.urbs || es.poll_us != a->hw_es.poll_us) {
                    BridgeHwLog(L"[emusbk_bridge] %s: retiring hw route (%s: %d URBs / "
                                L"%d us poll, opened with %d / %d)\n", a->name, want,
                                es.urbs, es.poll_us, a->hw_es.urbs, a->hw_es.poll_us);
                    BridgeHwStop(a);
                    return;
                }
            }
            // THE PAGE'S PLAYBACK BUFFER: the depth the route primed to and
            // holds. A new one reopens it there (BridgeBuffersSync).
            {
                const LONG ovr = InterlockedCompareExchange(&a->play_ovr_ms, 0, 0);
                if (ovr != a->hw_play_ovr) {
                    BridgeHwLog(L"[emusbk_bridge] %s: retiring hw route (playback "
                                L"buffer %ld ms, opened with %ld)\n", a->name,
                                (long)ovr, (long)a->hw_play_ovr);
                    BridgeHwStop(a);
                    return;
                }
            }
            InterlockedExchange(&a->hw_pair, EmuSinkPairFor(req_ch, want));
            BridgeHwPairSilentSay(a, want, a->hw_rate);
        }
        // NO FORCED SECOND OPEN. This used to open the device, run it
        // ~2 s, tear it down and open it again, because the first open
        // of a device could run and be SILENT. The ENGINE now detects
        // and repairs that itself - see "THE SILENT OPEN" in
        // engine/emusbk_engine.c. The blind restart cost ~53 ms of
        // silence every time it ran, needed or not; the repair costs
        // ~8 ms and only runs when the fault is present.
        //
        // The route is kept: look after its clock-only members.
        BridgeHwClockService(a);
        return;
    }
    if (!have_route || rate <= 0) return;
    BridgeHwStart(a, want, rate, via_agg, agg);
}

// Open the device for this route and start pumping the ring into it.
// Split out of BridgeHwSync so the forced second open can stop and
// restart WITHIN ONE TICK - waiting for the next tick made the gap a
// full BRIDGE_AGENT_TICK_MS of silence, which is what was audible.
static void BridgeHwStart(BridgeAgent* a, const wchar_t* want, int rate, int via_agg,
                          const wchar_t* agg) {
    // Resolve the hw_ key to a connected device, using the same hash the
    // panel and the hub use.
    EmusbkDeviceInfo devs[EMUSBK_MAX_DEVICES];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0 || n <= 0) return;
    const wchar_t* path = NULL;
    const wchar_t* inst = NULL;
    for (int i = 0; i < n; i++) {
        wchar_t key[32];
        swprintf(key, _countof(key), EMUSBK_HW_KEY_FMT_W,
                 BridgeHashW(devs[i].instance_id));
        if (_wcsicmp(key, want) == 0) {
            path = devs[i].interface_path;
            inst = devs[i].instance_id;
            break;
        }
    }
    if (!path) {
        BridgeHwLog(L"[emusbk_bridge] %s: routed device %s is not connected"
                    L"\n", a->name, want);
        a->hw_was_absent = 1;
        a->hw_back_since = 0;
        return;
    }
    // BACK FROM ABSENT: let it settle first (BR_HW_SETTLE_MS) - a box opened
    // the moment it enumerates can take the stream and stay silent.
    if (a->hw_was_absent) {
        const ULONGLONG now = GetTickCount64();
        if (!a->hw_back_since) {
            a->hw_back_since = now;
            BridgeHwLog(L"[emusbk_bridge] %s: routed device %s is back; opening it in "
                        L"%u ms\n", a->name, want, (unsigned)BR_HW_SETTLE_MS);
            return;
        }
        if (now - a->hw_back_since < BR_HW_SETTLE_MS) return;
        a->hw_was_absent = 0;
        a->hw_back_since = 0;
    }

    EmusbkEngineCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.iface = 1;                        // playback
    // Four channels when the box is set to four, so the router's 1/2 | 3/4
    // cell can be honoured (engine/emusbk_sink_layout.h); an aggregate's
    // member plays stereo, as it always did.
    const int req_ch = via_agg ? 2 : EmuDeviceOutChannelsStored(inst);
    // The box's URB depth and poll - the aggregate's when the route came
    // through one - not a forced 8 and 0.5 ms.
    EmuEngineSettings es;
    EmuEngineSettingsFor(via_agg ? agg : NULL, inst, &es);
    cfg.expect_channels = BridgePickAlt(rate, req_ch, es.poll_us == EMU_POLL_US_1,
                                        &cfg.alt, &cfg.rate_id);
    cfg.pkt_offset_adj  = -1;
    cfg.urbs_in_flight  = es.urbs;

    a->hw_rpos = 0;
    a->hw_stop_ticks = 0;
    // Before the engine starts, so its first packet sees it (the thread's
    // creation orders the write).
    a->hw_fresh_from = a->ring->ring_wpos;
    InterlockedExchange(&a->hw_prime, 1);
    InterlockedExchange(&a->hw_occ_sum, 0);
    InterlockedExchange(&a->hw_occ_n, 0);
    a->clk_i      = 0.0;
    a->clk_ppm    = 0;
    a->clk_target = 0.0;
    a->clk_settle = BR_CLK_SETTLE;
    a->clk_draining = 0;
    a->clk_catching = 0;
    EmusbkRateMeterReset(&a->clk_meter);
    a->clk_qpc.QuadPart = 0;
    InterlockedExchange(&a->hw_drain, 0);
    InterlockedExchange(&a->hw_low, 0x7FFFFFFF);
    InterlockedExchange(&a->hw_high, -1);
    a->clk_peak      = 0.0;        // this route's own peaks, like its dips
    a->clk_peak_seen = 0;
    // No depth to refill to until this route's servo has measured one,
    // and none of the last route's dips.
    a->hw_hold = 0;
    InterlockedExchange(&a->hw_refill, 0);
    InterlockedExchange(&a->hw_dry, 0);
    InterlockedExchange(&a->hw_dry_packets, 0);
    a->clk_dip_max = 0.0;
    a->clk_low_worst = 0;
    a->clk_low_seen  = 0;
    a->clk_low_tick  = 0;
    InterlockedExchange(&a->hw_stop, 0);
    a->hw_eng = EngineOpenByPath(&cfg, path, BridgeHwPacketCb, a);
    if (!a->hw_eng) {
        // Busy is the common case (the hub or a DAW holds it), but the
        // error tells them apart and nothing used to report either.
        BridgeHwLog(L"[emusbk_bridge] %s: EngineOpenByPath(%s) FAILED, "
                    L"err=%lu alt=%u rate=%d\n",
                    a->name, want, EngineLastOpenError(),
                    (unsigned)cfg.alt, rate);
        return;
    }
    // The layout, from what was OPENED (a four-channel request comes back
    // stereo above 96 kHz), and before the packet thread exists, so the
    // callback never sees hw_out_ch change under it.
    {
        EmusbkEngineInfo ei;
        memset(&ei, 0, sizeof(ei));
        EngineGetInfo(a->hw_eng, &ei);
        a->hw_out_ch = (ei.channels == 4) ? 4 : 2;
    }
    a->hw_req_ch  = req_ch;
    a->hw_via_agg = via_agg;
    a->hw_es      = es;
    a->hw_play_ovr = InterlockedCompareExchange(&a->play_ovr_ms, 0, 0);
    InterlockedExchange(&a->hw_pair, EmuSinkPairFor(req_ch, want));
    BridgeHwPairSilentSay(a, want, rate);
    BridgeHwLog(L"[emusbk_bridge] %s: opened %s at %d Hz (alt %u, %d URBs), %d-channel "
                L"stream, pair %s\n", a->name, want, rate, (unsigned)cfg.alt, es.urbs,
                a->hw_out_ch,
                InterlockedCompareExchange(&a->hw_pair, 0, 0) ? L"3/4" : L"1/2");
    wcsncpy_s(a->hw_key, _countof(a->hw_key), want, _TRUNCATE);
    a->hw_rate = rate;
    // Arm the settle ONLY for the first open of this route. Arming it
    // again on the re-open would make the two chase each other: play
    // two seconds, stop, re-open, play two seconds, forever - which
    // is exactly what it did before this flag existed.
    DWORD tid = 0;
    a->hw_thread = CreateThread(NULL, 0, BridgeHwThreadProc, a, 0, &tid);
    if (!a->hw_thread) {
        EngineClose(a->hw_eng);
        a->hw_eng    = NULL;
        a->hw_key[0] = 0;
        return;
    }
    // The engine opened, so we hold this device's playback pipe.
    // Announce it, or the Devices tab reads zeros while audio flows
    // and a DAW opening the device gets a bare sharing error.
    wcsncpy_s(a->hw_inst, _countof(a->hw_inst), inst, _TRUNCATE);
    // The cushion the route will prime to - 0 while the producer's period
    // is not known yet, which the claim leaves unwritten.
    BridgeDeviceClaimPublish(a->hw_inst, rate, (int)BridgeHwPrimeFrames(a));

    // THE AGGREGATE'S OTHER MEMBERS, silent, for its clock (hw_clk). Every
    // member but the one that plays gets a slot; one that is not connected,
    // or will not open, waits on its retry timer (BridgeHwClockService) -
    // the route plays meanwhile, only the sync it would carry is missing.
    a->hw_n_clk = 0;
    a->hw_agg[0] = 0;
    a->hw_agg_members[0] = 0;
    if (via_agg && agg && agg[0]) {
        wcsncpy_s(a->hw_agg, _countof(a->hw_agg), agg, _TRUNCATE);
        AggregateMembersGet(agg, a->hw_agg_members, _countof(a->hw_agg_members));
        // A clock thread that outlived its join may still read its slot:
        // the agent hands none out again.
        const wchar_t* p = a->hw_clk_stuck ? L"" : a->hw_agg_members;
        while (*p && a->hw_n_clk < EMUSBK_MAX_DESTINATIONS) {
            const wchar_t* e = wcschr(p, L',');
            const size_t len = e ? (size_t)(e - p) : wcslen(p);
            wchar_t mkey[32];
            if (len > 0 && len < _countof(mkey)) {
                wmemcpy(mkey, p, len);
                mkey[len] = L'\0';
                if (_wcsicmp(mkey, want) != 0) {
                    BridgeClockMember* c = &a->hw_clk[a->hw_n_clk++];
                    memset(c, 0, sizeof(*c));
                    wcsncpy_s(c->key, _countof(c->key), mkey, _TRUNCATE);
                    EmuClockRetryReset(&c->retry);
                    BridgeHwClockTry(a, c, devs, n, rate);
                }
            }
            p = e ? e + 1 : p + len;
        }
    }
}

// ---------------------------------------------------------------------
// Lifetime.
// ---------------------------------------------------------------------

// Bind this agent to a driver instance: the node whose name property is
// this bridge's name (set by emusbk_bridgedev.exe at create). A node
// without a name - a dev install's devcon node - is taken by ordinal as
// a fallback, so the gates still run without the helper.
static int BridgeBindInstance(BridgeAgent* a, int ordinal) {
    InterlockedExchange(&a->jack_seen, -1);
    a->ctl = CreateFileW(EMUBRIDGE_CONTROL_PATH, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (a->ctl == INVALID_HANDLE_VALUE) { a->ctl = NULL; return 0; }

    EmuBridgeEnum e;
    memset(&e, 0, sizeof(e));
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    DWORD got = 0;
    int ok = DeviceIoControl(a->ctl, IOCTL_EMUBRIDGE_ENUM, NULL, 0, &e, sizeof(e),
                             &got, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        ok = GetOverlappedResult(a->ctl, &ov, &got, TRUE);
    }
    if (ov.hEvent) CloseHandle(ov.hEvent);
    if (!ok) {
        wchar_t m[160];
        swprintf(m, _countof(m), L"[emusbk_bridge] %s: ENUM failed (%lu)\n", a->name, GetLastError());
        OutputDebugStringW(m);
        CloseHandle(a->ctl); a->ctl = NULL; return 0;
    }
    {
        wchar_t m[200];
        swprintf(m, _countof(m), L"[emusbk_bridge] %s: driver reports %lu instance(s)\n", a->name, e.count);
        OutputDebugStringW(m);
        for (unsigned i = 0; i < EMUBRIDGE_MAX_INSTANCES; i++) {
            if (!e.inst[i].present) continue;
            swprintf(m, _countof(m), L"[emusbk_bridge]   [%u] name='%s' id=%s\n", i,
                     (const wchar_t*)e.inst[i].name, (const wchar_t*)e.inst[i].instance_id);
            OutputDebugStringW(m);
        }
    }

    // By name first.
    for (unsigned i = 0; i < EMUBRIDGE_MAX_INSTANCES; i++) {
        if (!e.inst[i].present) continue;
        if (_wcsicmp((const wchar_t*)e.inst[i].name, a->name) != 0) continue;
        a->instance = i;
        wcsncpy_s(a->inst_id, _countof(a->inst_id),
                  (const wchar_t*)e.inst[i].instance_id, _TRUNCATE);
        {
            wchar_t m[160];
            swprintf(m, _countof(m), L"[emusbk_bridge] %s: bound by name to instance %u\n", a->name, i);
            OutputDebugStringW(m);
        }
        BridgeSetJack(a, 1);
        return 1;
    }
    // Then the k-th UNNAMED node.
    int seen = 0;
    for (unsigned i = 0; i < EMUBRIDGE_MAX_INSTANCES; i++) {
        if (!e.inst[i].present || e.inst[i].name[0]) continue;
        if (seen++ == ordinal) {
            a->instance = i;
            wcsncpy_s(a->inst_id, _countof(a->inst_id),
                      (const wchar_t*)e.inst[i].instance_id, _TRUNCATE);
            BridgeSetJack(a, 1);
            return 1;
        }
    }
    {
        wchar_t m[160];
        swprintf(m, _countof(m), L"[emusbk_bridge] %s: no matching instance (ordinal %d)\n", a->name, ordinal);
        OutputDebugStringW(m);
    }
    CloseHandle(a->ctl);
    a->ctl = NULL;
    return 0;
}

// IS THIS AGENT STILL BOUND TO ITS NODE?
//
// A node that is restarted - a rename, pnputil /restart-device, a disable
// and enable in Device Manager - comes back as a NEW registration in the
// driver: in whichever slot of its table is free first, which need not be
// the old one, and always with its jack unplugged. The threads carry on
// against the slot NUMBER, so a restarted bridge stayed "Not plugged in"
// until the hub restarted, and could have ended up reading the node that
// took its old slot (2026-10-15).
//
// Returns 0 when the agent must be rebound: the driver cannot be asked, or
// the node at its slot is not its node any more (by name, as the bind
// matched it; by instance id for an unnamed node). Otherwise re-plugs a
// jack the render thread saw unplugged, and returns 1.
static int BridgeAgentCheckBinding(BridgeAgent* a) {
    EmuBridgeEnum e;
    memset(&e, 0, sizeof(e));
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return 1;              // cannot ask now; the next tick will
    DWORD got = 0;
    int ok = DeviceIoControl(a->ctl, IOCTL_EMUBRIDGE_ENUM, NULL, 0, &e, sizeof(e),
                             &got, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        ok = GetOverlappedResult(a->ctl, &ov, &got, TRUE);
    }
    CloseHandle(ov.hEvent);
    if (!ok || a->instance >= EMUBRIDGE_MAX_INSTANCES) return 0;

    const EmuBridgeInfo* n = &e.inst[a->instance];
    if (!n->present) return 0;
    if (n->name[0]) {
        if (_wcsicmp((const wchar_t*)n->name, a->name) != 0) return 0;
    } else {
        if (_wcsicmp((const wchar_t*)n->instance_id, a->inst_id) != 0) return 0;
    }
    if (InterlockedCompareExchange(&a->jack_seen, 0, 0) == 0) {
        BridgeSetJack(a, 1);
    }
    return 1;
}

static void BridgeStartThreads(BridgeAgent* a) {
    DWORD tid = 0;
    a->render_thread  = CreateThread(NULL, 0, BridgeRenderThreadProc,  a, 0, &tid);
    a->capture_thread = CreateThread(NULL, 0, BridgeCaptureThreadProc, a, 0, &tid);
}

static int BridgeAgentStart(BridgeAgent* a, const wchar_t* name, int ordinal) {
    wcsncpy_s(a->name, _countof(a->name), name, _TRUNCATE);
    a->cap_late_worst = 0;          // measured per bridge, not inherited with the slot
    // This bridge's page buffers, before any thread runs; the tick follows
    // them from here (BridgeBuffersSync).
    a->play_ovr_ms  = BridgeBufferMsRead(name, EMUSBK_EP_PLAY_MS_W);
    a->rec_ovr_ms   = BridgeBufferMsRead(name, EMUSBK_EP_REC_MS_W);
    a->cap_resnap   = 0;
    a->cap_src_rate = 0;

    char map_name[80];
    snprintf(map_name, sizeof(map_name),
             EMUSBK_VIRTUAL_STATE_MAP_FMT_A, BridgeHashW(name));
    wchar_t map_w[80] = {0};
    if (!MultiByteToWideChar(CP_ACP, 0, map_name, -1, map_w, 80)) return 0;

    // CreateFileMapping, not Open: the agent is the PRODUCER, so it owns
    // this block. If a driver instance somehow made it first this
    // attaches to that one instead, which is the same rule the virtuals
    // follow.
    a->map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                0, sizeof(BridgeRing), map_w);
    if (!a->map) return 0;
    a->ring = (BridgeRing*)MapViewOfFile(a->map, FILE_MAP_ALL_ACCESS,
                                         0, 0, sizeof(BridgeRing));
    if (!a->ring) {
        CloseHandle(a->map);
        a->map = NULL;
        return 0;
    }
    InterlockedExchange(&a->ring->open_pid, (LONG)GetCurrentProcessId());

    // Same name the driver uses: Local\\emusbk_virtual_open_v1_<hash>.
    char evt_name[80];
    snprintf(evt_name, sizeof(evt_name),
             EMUSBK_VIRTUAL_OPEN_EVT_FMT_A, BridgeHashW(name));
    a->open_evt = CreateEventA(NULL, TRUE, FALSE, evt_name);

    InterlockedExchange(&a->stop, 0);
    // No driver instance is not an error worth failing the agent for:
    // the ring exists, the matrix row works, and the Status pane says
    // so. The next sync retries the bind.
    if (BridgeBindInstance(a, ordinal)) BridgeStartThreads(a);
    return 1;
}

static void BridgeAgentStop(BridgeAgent* a) {
    if (a->stuck) return;                  // retired; never touch it again
    // Hardware route first: it reads the ring, so it must be gone
    // before the ring is unmapped.
    BridgeHwStop(a);
    InterlockedExchange(&a->stop, 1);
    BridgeSetJack(a, 0);
    if (a->ctl) CancelIoEx(a->ctl, NULL);
    int joined = 1;
    // BOUNDED joins, results CHECKED: on timeout the thread is left
    // running and its resources leaked rather than freed under it.
    if (a->render_thread) {
        if (WaitForSingleObject(a->render_thread, 3000) == WAIT_OBJECT_0) {
            CloseHandle(a->render_thread);
        } else {
            joined = 0;
        }
        a->render_thread = NULL;
    }
    if (a->capture_thread) {
        if (WaitForSingleObject(a->capture_thread, 3000) == WAIT_OBJECT_0) {
            CloseHandle(a->capture_thread);
        } else {
            joined = 0;
        }
        a->capture_thread = NULL;
    }
    // A hardware route's thread that never stopped reads the ring too
    // (audit 2 BA2): the same leak as a render or capture thread.
    if (a->hw_stuck) joined = 0;
    if (!joined) {
        // Leak, and leave every field as it is: the thread still inside
        // uses them. Clearing the ring pointer here dereferenced NULL on
        // that thread and handed the slot to the next sync (audit B1).
        a->stuck = 1;
        return;
    }
    if (a->ctl)      CloseHandle(a->ctl);
    if (a->ring)     UnmapViewOfFile(a->ring);
    if (a->map)      CloseHandle(a->map);
    if (a->open_evt) CloseHandle(a->open_evt);
    a->ctl      = NULL;
    a->ring     = NULL;
    a->map      = NULL;
    a->open_evt = NULL;
    a->name[0]  = L'\0';
    a->inst_id[0] = L'\0';
    InterlockedExchange(&a->rate, 0);
    InterlockedExchange(&a->cap_rate, 0);
}

void BridgeAgentsSync(const wchar_t* const* names, int n) {
    // A bound agent whose node restarted is retired here and started again
    // below, binding by name exactly like a fresh start. Its slot number
    // is spoiled FIRST: the stop unplugs the jack at that slot, which may
    // be another bridge's node by now.
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        BridgeAgent* a = &g_agents[i];
        if (!a->ring || !a->ctl || a->stuck) continue;
        if (BridgeAgentCheckBinding(a)) continue;
        {
            wchar_t m[160];
            swprintf(m, _countof(m), L"[emusbk_bridge] %s: node gone from instance %u - rebinding\n",
                     a->name, a->instance);
            OutputDebugStringW(m);
        }
        a->instance = EMUBRIDGE_MAX_INSTANCES;   // every IOCTL on it now fails
        BridgeAgentStop(a);
    }
    // Retire agents whose slot is gone or renamed. Matching is by NAME,
    // which is the identity everywhere else in this system - a renamed
    // bridge is a different ring, so it must be a different agent.
    //
    // A STUCK slot (see BridgeAgent::stuck) is skipped by every loop
    // here except the duplicate check: its threads are still running
    // against that ring, so a second agent on the same name would fight
    // them, and the slot itself must never be handed out again.
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        if (!g_agents[i].ring || g_agents[i].stuck) continue;
        int still = 0;
        for (int k = 0; k < n; k++) {
            if (names[k] && _wcsicmp(g_agents[i].name, names[k]) == 0) {
                still = 1; break;
            }
        }
        if (!still) BridgeAgentStop(&g_agents[i]);
    }
    // Start the ones that are missing.
    for (int k = 0; k < n && k < EMUSBK_MAX_BRIDGES; k++) {
        if (!names[k] || !names[k][0]) continue;
        int have = 0;
        for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
            if (g_agents[i].ring &&
                _wcsicmp(g_agents[i].name, names[k]) == 0) { have = 1; break; }
        }
        if (have) continue;
        for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
            if (!g_agents[i].ring && !g_agents[i].stuck) {
                BridgeAgentStart(&g_agents[i], names[k], k);
                break;
            }
        }
    }
    // An agent that found no driver instance when it started keeps
    // trying: the driver may have been installed after the service started.
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        BridgeAgent* a = &g_agents[i];
        if (!a->ring || a->ctl || a->stuck) continue;
        int ordinal = 0;
        for (int k = 0; k < n; k++) {
            if (names[k] && _wcsicmp(a->name, names[k]) == 0) { ordinal = k; break; }
        }
        if (BridgeBindInstance(a, ordinal)) BridgeStartThreads(a);
    }
    // Direct Bridge -> hardware routes follow the matrix on the same
    // tick, so ticking or clearing that cell starts or stops the
    // device with no restart - the behaviour every other route has.
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        if (!g_agents[i].ring || g_agents[i].stuck) continue;
        BridgeBuffersSync(&g_agents[i]);       // before the route checks its own
        BridgeHwSync(&g_agents[i], 0);
        BridgeClockServo(&g_agents[i]);
        BridgeCaptureClockServo(&g_agents[i]);
    }
}

// THE RESTART DOES NOT WAIT FOR A TICK. A direct route opens on a pass of
// BridgeHwSync, and those came only on the tick, so every resume after a
// real stop lost up to a whole BRIDGE_AGENT_TICK_MS of its start - 0.74 s
// measured 2026-10-14, almost all of it the wait. The render thread sees a
// stream start the instant the driver reports it and sets this event; the
// thread that owns the agent table answers with BridgeAgentsWake.
//
// Created by that thread before its first BridgeAgentsSync, so before any
// render thread exists to set it; NULL (never set) in a process that does
// not ask for it.
HANDLE BridgeAgentsWakeEvent(void) {
    if (!g_hw_wake) g_hw_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    return g_hw_wake;
}

// The early pass: the route checks alone. NOT the clock servos - they are
// tuned to updates one tick apart, and an extra update between two would
// be a step of the wrong size.
void BridgeAgentsWake(void) {
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        if (!g_agents[i].ring || g_agents[i].stuck) continue;
        BridgeHwSync(&g_agents[i], 1);
    }
}

void BridgeAgentsStopAll(void) {
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) BridgeAgentStop(&g_agents[i]);
}

// What the clock servo is doing for this bridge's DIRECT hardware route,
// or 0 when there is no such route.
//
// Worth surfacing because it is the one number that says the two clocks
// are actually locked. Everything else about this path can look healthy
// while the correction quietly walks to its rail - which is what two
// failed versions of this servo did, and neither was visible from the UI
// at all.
//
//   hw_key    the routed device, for the caller to name
//   ppm       the trim being applied to the endpoint's clock
//   dev_ppm   the device's measured rate offset (the feed-forward term)
//   cushion   the ring backlog the servo is holding, in frames
static int BridgeAgentClock(const wchar_t* name, wchar_t* hw_key, size_t kcch,
                     int* ppm, int* dev_ppm, int* cushion) {
    if (!name || !name[0]) return 0;
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        BridgeAgent* a = &g_agents[i];
        if (!a->ring || _wcsicmp(a->name, name) != 0) continue;
        if (!a->hw_thread || !a->hw_key[0]) return 0;   // no direct route
        if (hw_key && kcch) wcsncpy_s(hw_key, kcch, a->hw_key, _TRUNCATE);
        if (ppm)     *ppm     = a->clk_ppm;
        if (dev_ppm) {
            double ff = 0.0;
            (void)EmusbkRateMeterPpm(&a->clk_meter, &ff);
            *dev_ppm = (int)(ff >= 0 ? ff + 0.5 : ff - 0.5);
        }
        if (cushion) *cushion = (int)(a->clk_target + 0.5);
        return 1;
    }
    return 0;
}

// Dropped periods for one bridge, both directions.
//
// A STARVED period is a hole in the audio - a click. The driver has
// counted them since the counters were appended to EmuBridgeState, but
// nothing displayed them, so the only symptom was still a click the
// user could hear and no tool could show.
//
// Reports the RATE the endpoint is running at too, because a cushion
// in frames means nothing without it.
static int BridgeAgentDropouts(const wchar_t* name, int* r_starved, int* r_periods,
                        int* c_starved, int* c_periods, int* rate) {
    if (!name || !name[0]) return 0;
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        BridgeAgent* a = &g_agents[i];
        if (!a->ring || _wcsicmp(a->name, name) != 0) continue;
        // Deltas against this stream's baseline. Clamped at 0 because a
        // node re-create resets the driver's side without the agent
        // noticing, which would otherwise read as a huge negative.
        #define BR_DELTA(cur, base) do {                                   \
            const LONG _c = InterlockedCompareExchange(&a->cur, 0, 0);     \
            const LONG _b = InterlockedCompareExchange(&a->base, 0, 0);    \
            _d = (_c >= _b) ? (_c - _b) : _c;                              \
        } while (0)
        LONG _d;
        if (r_starved) { BR_DELTA(r_starved, r_base_starved); *r_starved = (int)_d; }
        if (r_periods) { BR_DELTA(r_periods, r_base_periods); *r_periods = (int)_d; }
        if (c_starved) { BR_DELTA(c_starved, c_base_starved); *c_starved = (int)_d; }
        if (c_periods) { BR_DELTA(c_periods, c_base_periods); *c_periods = (int)_d; }
        #undef BR_DELTA
        if (rate) {
            const LONG r = InterlockedCompareExchange(&a->rate, 0, 0);
            const LONG c = InterlockedCompareExchange(&a->cap_rate, 0, 0);
            *rate = (int)(r ? r : c);
        }
        return 1;
    }
    return 0;
}

static int BridgeAgentSource(const wchar_t* name, wchar_t* out, size_t cch) {
    if (!out || cch == 0) return 0;
    out[0] = 0;
    if (!name || !name[0]) return 0;
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        BridgeAgent* a = &g_agents[i];
        if (!a->ring || _wcsicmp(a->name, name) != 0) continue;
        if (!a->ctl) return 0;              // no driver instance bound
        const LONG r = InterlockedCompareExchange(&a->rate, 0, 0);
        const LONG c = InterlockedCompareExchange(&a->cap_rate, 0, 0);
        // The devnode ("driver 0 (ROOT\\EMUSBK_BRIDGE\\0000)") used to
        // lead this line. It identifies which driver instance answered,
        // which matters when debugging a binding and never otherwise -
        // and it crowded out what the line is actually for.
        // "streaming" or "idle", and nothing else on this word. The
        // MODE moved to the session rows, where it belongs: it is a
        // property of each session's relationship to the endpoint, not
        // of what we are doing with the ring.
        wcsncpy_s(out, cch, (r || c) ? L"streaming" : L"idle", _TRUNCATE);
        return 1;
    }
    return 0;
}

// =====================================================================
// The readouts, published for the panel (emusbk_bridge_status.h).
//
// Each row is filled by the three readout functions above, so what the
// panel reads is exactly what they answered in its own process before the
// move. Written on the agent tick, the same thread that starts and stops
// agents, so a row never describes an agent half-way through either.
// =====================================================================
static HANDLE                   g_status_map;
static EmusbkBridgeStatusBlock* g_status_blk;
static LONG                     g_status_heartbeat;

// Mark the block mid-write from whatever `seq` holds - never from zero, so
// the sequence keeps rising across service restarts (a reader holding the
// section could otherwise see an old even value again and keep a torn
// copy). Returns the odd value to commit with.
static LONG BridgeStatusBegin(EmusbkBridgeStatusBlock* b) {
    const LONG odd = (LONG)((ULONG)b->seq | 1u);
    InterlockedExchange(&b->seq, odd);
    return odd;
}
static void BridgeStatusCommit(EmusbkBridgeStatusBlock* b, LONG odd) {
    InterlockedExchange(&b->seq, (LONG)((ULONG)odd + 1u));
}

void BridgeAgentsPublish(void) {
    if (!g_status_blk) {
        HANDLE m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                      0, sizeof(EmusbkBridgeStatusBlock),
                                      EMUSBK_BRIDGE_STATUS_MAP_NAME);
        if (!m) return;
        EmusbkBridgeStatusBlock* nb = (EmusbkBridgeStatusBlock*)
            MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(EmusbkBridgeStatusBlock));
        if (!nb) {
            CloseHandle(m);
            return;
        }
        // Clear what an earlier service left - everything but `seq`.
        const LONG odd = BridgeStatusBegin(nb);
        memset((char*)nb + sizeof(nb->seq), 0, sizeof(*nb) - sizeof(nb->seq));
        BridgeStatusCommit(nb, odd);
        g_status_map       = m;
        g_status_blk       = nb;
        g_status_heartbeat = 0;
    }

    static EmusbkBridgeStatusRow rows[EMUSBK_MAX_BRIDGES];   // this thread only
    memset(rows, 0, sizeof(rows));
    for (int i = 0; i < EMUSBK_MAX_BRIDGES; i++) {
        BridgeAgent* a = &g_agents[i];
        if (!a->ring || !a->name[0]) continue;
        EmusbkBridgeStatusRow* r = &rows[i];
        wcsncpy_s(r->name, _countof(r->name), a->name, _TRUNCATE);

        wchar_t word[32];
        r->bound        = BridgeAgentSource(a->name, word, _countof(word)) ? 1 : 0;
        r->render_rate  = InterlockedCompareExchange(&a->rate, 0, 0);
        r->capture_rate = InterlockedCompareExchange(&a->cap_rate, 0, 0);

        int rs = 0, rp = 0, cs = 0, cp = 0, rate = 0;
        if (BridgeAgentDropouts(a->name, &rs, &rp, &cs, &cp, &rate)) {
            r->r_starved = rs;
            r->r_periods = rp;
            r->c_starved = cs;
            r->c_periods = cp;
        }

        int ppm = 0, dev_ppm = 0, cushion = 0;
        if (BridgeAgentClock(a->name, r->clock_hw_key, _countof(r->clock_hw_key),
                             &ppm, &dev_ppm, &cushion)) {
            r->has_clock     = 1;
            r->clock_ppm     = ppm;
            r->clock_dev_ppm = dev_ppm;
            r->clock_cushion = cushion;
        } else {
            r->clock_hw_key[0] = L'\0';
        }

        // The settings page's (v2): what is applied, and what runs.
        r->play_ovr_ms   = InterlockedCompareExchange(&a->play_ovr_ms, 0, 0);
        r->rec_ovr_ms    = InterlockedCompareExchange(&a->rec_ovr_ms, 0, 0);
        r->render_period = (r->render_rate > 0 && a->ring) ? a->ring->buffer_frames : 0;
        if (r->capture_rate > 0) {
            r->cap_target   = (LONG)(a->cap_clk_target + 0.5);   // this thread's
            r->cap_src_rate = a->cap_src_rate;
        }
    }

    EmusbkBridgeStatusBlock* b = g_status_blk;
    g_status_heartbeat = (LONG)((ULONG)g_status_heartbeat + 1u);
    const LONG odd = BridgeStatusBegin(b);
    b->magic           = EMUSBK_BRIDGE_STATUS_MAGIC;
    b->publisher_pid   = (LONG)GetCurrentProcessId();
    b->heartbeat       = g_status_heartbeat;
    b->n_rows          = (LONG)EMUSBK_MAX_BRIDGES;
    b->row_size        = (LONG)sizeof(EmusbkBridgeStatusRow);
    // THIS module's engine copy: the agents' threads (step 7).
    b->audio_threads_not_rt = (LONG)EmusbkAudioThreadsNotRealtime();
    b->publish_tick_ms = GetTickCount64();
    memcpy(b->row, rows, sizeof(rows));
    BridgeStatusCommit(b, odd);
}

void BridgeAgentsPublishClose(void) {
    EmusbkBridgeStatusBlock* b = g_status_blk;
    if (!b) return;
    // Withdraw before unmapping: a reader still holding the section must
    // not go on seeing agents that have stopped.
    const LONG odd = BridgeStatusBegin(b);
    b->magic = 0;
    BridgeStatusCommit(b, odd);
    g_status_blk = NULL;
    UnmapViewOfFile(b);
    CloseHandle(g_status_map);
    g_status_map = NULL;
}
