// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub.h
//
// The ROUTING HUB's interface — the centralized mixer / SRC /
// hardware-fanout engine that one process runs on behalf of the whole
// routing graph: the hub service (emusbk_hubd.exe) on Windows, emusbk-hubd
// on Linux and the Mac, linked into it (see below). See docs/hub-plan.md for the
// architecture and docs/hub-move-plan.md for how it left the ASIO DLL,
// whose exports it used to be.
//
// The supervisor reads HKCU\Software\emusbk\Routing\ (+ Mixer\) every
// 500 ms and reconciles the producers it should be running: the mixer
// bus (published as the MixerOut ring), the mixer→hardware pump, and
// one capture engine per device whose row feeds a live virtual.

#ifndef EMUSBK_HUB_H
#define EMUSBK_HUB_H

// The OS through the portability header: Win32 inline on Windows, the
// POSIX side on the Mac and Linux, where the hub lives inside the HAL
// plug-in and emusbk-hubd.
#include "../engine/emusbk_os.h"

// Array capacities below come from here — see the warning in that file
// before changing any of them: they size a cross-process struct.
#include "../engine/emusbk_limits.h"

#ifdef __cplusplus
extern "C" {
#endif

// Plain declarations. The hub is LINKED into the binary that runs it - the
// hub service on Windows, emusbk-hubd on Linux and the Mac - and exported
// by nothing.
// It used to be the ASIO DLL's exports (__declspec(dllexport) here); the
// suite's split by job took it out of the DLL (docs/hub-move-plan.md,
// step 3).
#ifndef EMUSBK_HUB_API
#  define EMUSBK_HUB_API
#endif

// Bus rate used when HKCU\Software\emusbk\Mixer\Rate is absent or holds
// an unsupported value. The mixer bus rate is ALWAYS explicit — there is
// deliberately no auto-detect mode (a bus that silently followed the
// destination made wrong-rate recordings easy to miss).
#define EMUSBK_HUB_DEFAULT_RATE   48000

// HKCU\Software\emusbk\Mixer\HoldDevice (REG_DWORD):
//   0 / absent (default) — the hub opens the routed hardware only while
//     something is actually feeding the mixer, and RELEASES it a few
//     seconds after the last member stops. Other apps can then use the
//     device directly without touching the routing matrix.
//   1 — keep the device open for as long as Mixer Out routes to it
//     (no first-note warm-up, but the device stays claimed).
// DEFAULT IS 0 (release when idle).
//
// Holding was the original default, on the argument that it makes a tick
// literal — ticked == owned, so conflicts surface at once instead of the
// device merely LOOKING free. That reasoning still holds, but it makes
// the hub a permanent squatter: with any "Mixer Out -> device" cell
// ticked it never lets go, so switching that device to a direct
// virtual route, or opening it in another app, fails until the tick is
// cleared. Sharing the hardware is the more common need; a first-note
// warm-up is the cheaper price. Tick the box to get the old behaviour.
#define EMUSBK_HUB_HOLD_DEVICE_DEFAULT  0

// Destination kind reported in EmusbkHubStatus.dest_kind.
#define EMUSBK_HUB_DEST_NONE      0   // MixerOut routes nowhere
#define EMUSBK_HUB_DEST_HARDWARE  1   // MixerOut -> hw_<hash> column
#define EMUSBK_HUB_DEST_VIRTUAL   2   // MixerOut -> vin_<name> column

// Mixer→hardware pump state reported in EmusbkHubStatus.pump_state.
#define EMUSBK_HUB_PUMP_IDLE         0  // no hardware destination configured
#define EMUSBK_HUB_PUMP_RUNNING      1  // streaming to the device
#define EMUSBK_HUB_PUMP_DEV_ABSENT   2  // routed device not connected
#define EMUSBK_HUB_PUMP_OPEN_FAILED  3  // engine open failed (device busy?) — retrying
// 4 retired — was NO_RATE, from the removed "Auto" bus-rate mode. The
// bus rate is always an explicit setting now, so it can never fail to
// resolve. Value left unused so the others keep their numbers.
#define EMUSBK_HUB_PUMP_DEV_LOST     5  // device vanished mid-stream — retrying
#define EMUSBK_HUB_PUMP_DEV_BUSY     7  // device is present but OWNED BY ANOTHER
                                        // APPLICATION (kernel returned
                                        // ERROR_SHARING_VIOLATION). Distinct from
                                        // OPEN_FAILED so the UI can say who is at
                                        // fault instead of guessing "(in use by a
                                        // DAW?)" — this is the silent-failure case
                                        // where the mix never reaches hardware.
#define EMUSBK_HUB_PUMP_DEV_RELEASED 6  // nothing is feeding the mixer, so the
                                        // device is left free for other apps
                                        // (see Mixer\HoldDevice above)
#define EMUSBK_HUB_PUMP_DEV_HELD     8  // RULE A (CLAUDE2.md): a host has the
                                        // box's own ASIO entry open, and the
                                        // hub yields it - routes kept, paused
                                        // until the host lets go. Not a fault.

// A VAUX's agent, EmusbkHubStatus.net_info[] (docs/vaux-plan.md).
#define EMUSBK_HUB_NET_IDLE        0   // made, not yet connecting
#define EMUSBK_HUB_NET_CONNECTING  1   // reaching the Player, or opening its streams
#define EMUSBK_HUB_NET_STREAMING   2   // the Player took the session's streams
#define EMUSBK_HUB_NET_FAILED      3   // the last session failed; retrying
#define EMUSBK_HUB_NET_REFUSED     4   // the Netplay refused this computer: not on
                                       // its allowed list (EMUNET_E_NOT_ALLOWED);
                                       // retrying, so allowing it there connects

// One row, fixed size: the status struct is append-only, and an element
// that grew would move every field after its array. The OUTPUT half (what
// the Vaux's column sends); the input half is EmusbkHubVauxIn, at the
// same index of net_in[].
typedef struct EmusbkHubVauxInfo {
    wchar_t      col[80];        // the agent's id: net_<name> (not a routing key since step 2)
    int          state;          // EMUSBK_HUB_NET_*
    int          rate;           // the session's rate, both directions
    unsigned int packets;        // sent this session (0 while nothing is routed in)
    unsigned int resnaps;        // the sender fell a ring behind
    int          remote_state;   // the Player's EMUNET_ST_*, as last reported; 0 = no output
    unsigned int remote_lost;    // the Player's counts, this session
    unsigned int remote_underruns;
    int          remote_ppm;     // the Player's servo
} EmusbkHubVauxInfo;

// A Vaux's input played STRAIGHT INTO A BOX (step 2b, 2026-12-05): the
// hub's destination for it, with the figures a mixer destination reports
// (dest_info). `on` = 0: no such route running.
typedef struct EmusbkHubVauxDirect {
    int          on;
    wchar_t      hw_key[32];
    wchar_t      box[40];          // the box's own name, as the hub labels its rows
    int          rate;
    int          backlog;          // smoothed: what the servo holds
    int          target;           // what it holds it to
    int          applied_ppm;      // the correction in force
    int          saturated;        // ...on its rail
    unsigned int underruns;        // this destination's own starves
    unsigned int urb_errors;       // the box's own iso failures
} EmusbkHubVauxDirect;

// A Vaux's output PACED (the redesign's step 3, 2026-12-05): the
// Player's device is the clock, the agent takes from its source on it and
// the source follows the agent - nothing in the path resamples, so the
// Player's own servo shows 0. `on` = 0: free-running (the source cannot
// follow, or an older Player), the Player's servo absorbing the drift.
typedef struct EmusbkHubVauxPaced {
    int          on;
    int          backlog;          // the Player's, as it last reported (frames)
    int          target;           // what the agent holds it to; 0 until latched
    int          ppm;              // the take rate's correction: the Player's crystal against this PC's
    int          saturated;        // ...on its rail
    unsigned int src_starves;      // the source short past the Player's cushion
} EmusbkHubVauxPaced;

// A LISTENING Vaux (item 8, 2026-12-06): another computer's hub connects to
// this one through the hub's port and picks it by name. `on` = 0: not a
// listening Vaux. Its agent's state (net_info) is IDLE while nobody is
// connected - listening - and STREAMING while a hub is.
typedef struct EmusbkHubVauxListen {
    int          on;
    int          connected;        // a hub holds its session
    unsigned int peer_ip;          // ...from this IPv4 address, host order
    int          src_rate;         // the column's source runs at this rate and the
                                   // session at another: nothing goes back. 0 = fine
} EmusbkHubVauxListen;
#define EMUSBK_HUB_LISTEN_OFF       0   // no Vaux listens
#define EMUSBK_HUB_LISTEN_ON        1   // the port is open
#define EMUSBK_HUB_LISTEN_PORT_BUSY 2   // the port is taken by another program; tried again

// A Vaux's INPUT half (the redesign's step 2, 2026-11-24): what the
// Player's input sends back, as the agent receives it.
typedef struct EmusbkHubVauxIn {
    int          on;             // 1 = the session carries the input
    int          state;          // the receiver's EMUNET_ST_* (buffering / playing)
    unsigned int packets;        // received this session
    unsigned int lost;           // never arrived
    unsigned int late;           // arrived after a later one: dropped
    unsigned int underruns;      // the receiver's cushion ran dry
    int          servo_ppm;      // the receiver's servo: the Player's clock against ours
    unsigned int remote_glitches;// the Player's input device's own losses
} EmusbkHubVauxIn;

// =====================================================================
// EmusbkHubStatus — snapshot of the hub's view of the routing graph.
//
// Filled by EmusbkHubGetStatus. The caller sets struct_size before the
// call so future fields can be appended without breaking older hosts
// (the hub copies min(struct_size, its own size)).
// =====================================================================
typedef struct EmusbkHubStatus {
    unsigned int struct_size;      // set by CALLER = sizeof(EmusbkHubStatus)

    int running;                   // 1 = hub supervisor active in this process
    int foreign_hub;               // 1 = another process already runs the hub
                                   //     (this process's Start returned busy)

    // Mixer bus configuration as read from the registry.
    int mixer_active;              // 1 = MixerOut has a destination configured
    int dest_kind;                 // EMUSBK_HUB_DEST_*
    wchar_t dest_name[80];         // hardware family name or virtual name
                                   // ("hw_xxxxxxxx (absent)" when the routed
                                   // device is not currently connected)

    int n_members;                 // virtuals checked in the MixerIn column
    int n_live_members;            // subset whose host ring currently exists

    int bus_rate_hz;               // bus rate in Hz: HKCU Mixer\Rate, or
                                   // EMUSBK_HUB_DEFAULT_RATE when that
                                   // value is missing / not one of the six
                                   // supported rates. Never auto-detected —
                                   // the user sets it on the Mixer page and
                                   // everything downstream follows it.

    // Hardware capture rows that feed at least one virtual input
    // (configured; see n_capture_active for how many are running).
    int n_capture_routes;

    // Producer health counters.
    unsigned int underruns;        // member starve transitions seen by the
                                   // pump's bus consumer (0 when no pump)

    // ---- Appended fields (struct_size-versioned; older callers get a
    // truncated copy and never see these). ----

    // Mixer→hardware pump (phase B).
    int pump_running;              // 1 = pump streaming to the device
    int pump_state;                // EMUSBK_HUB_PUMP_* detail

    // Virtual destination's published rate (0 = unknown / not routed).
    // The panel warns when this disagrees with the bus rate — the
    // consumer stays silent until its host follows the bus clock.
    int vin_rate;

    // 1 = MixerOut also feeds a virtual column. Independent of
    // dest_kind, which names the sink the PUMP drives: both sinks can
    // be routed at once (hardware engine + MixerOut ring).
    int vin_configured;

    // Routing key ("hw_<8hex>") of the hardware destination the pump is
    // bound to, or "" when none is configured. The panel matches this
    // against its matrix columns to show WHICH device the hub owns —
    // while the pump streams, no other app can open that device.
    wchar_t dest_hw_key[32];

    // Members actually STREAMING right now (subset of n_live_members):
    // what decides whether the hub needs the hardware at all.
    int n_streaming_members;

    // Capture engines the hub is running (phase D): one per device whose
    // capture row feeds a live virtual. Compare with n_capture_routes,
    // which counts what is merely configured.
    int n_capture_active;

    // Multi-destination (docs/multidest-plan.md). Both stay 0 in the
    // single-destination case, which does not use this path at all and
    // keeps its device-paced, bit-transparent behaviour.
    //
    // n_dests >= 2 means the bus has switched to the QPC pacer and every
    // device is an independent consumer of the MixerOut ring with its
    // own cushion and sample-rate converter — so NO destination is
    // bit-transparent any more. That is unavoidable without a shared
    // clock and the panel should say so rather than let the user wonder.
    int n_dests;                   // connected hardware destinations routed
    int n_dests_running;           // of those, consumers actually streaming

    // Drift servo health (multi-destination only; 0 otherwise).
    //
    // dest_max_drift_ppm is the largest correction currently applied to
    // any destination — the measured crystal spread between the devices
    // and the bus. A few tens of ppm is normal and healthy; it is a
    // reading, not a fault.
    //
    // dest_sync_locked is 1 only when EVERY consumer has a live feedback
    // measurement AND none has hit the converter's ±200 ppm limit. A 0
    // here with consumers running means audio is flowing but NOT being
    // drift-corrected, which is the state that sounds fine briefly and
    // then slips — so it must be surfaced, not inferred from silence.
    // RAW feedback reading, largest across destinations. Kept for
    // diagnosis only — it is a static, coarsely quantised constant that
    // the servo deliberately ignores (see the fbtest findings), so its
    // value does not describe anything the hub is doing. Do NOT present
    // it to users as a clock measurement.
    int dest_max_drift_ppm;
    int dest_sync_locked;

    // dest_sync_converged additionally requires the trim to be OFF its
    // rail. Locked-but-not-converged is the normal state for the first
    // minutes after a start, while the cushion fills from empty — the
    // rate is correct throughout, there is simply less buffer margin
    // than designed. It is reported separately because a servo stuck on
    // the rail forever looks identical to one that is merely filling,
    // and only the second one goes away on its own.
    //
    // dest_min_backlog is the shallowest MixerOut RING backlog across
    // the destinations, in frames, against dest_backlog_target. That
    // backlog is the elastic storage which absorbs drift — not the
    // converter's output queue, which is a per-callback working buffer
    // clamped under one period and therefore useless as a servo input.
    //
    // dest_fb_valid counts destinations whose feedback endpoint has
    // produced at least one USABLE measurement. Less than
    // n_dests_running means some device is being corrected by the trim
    // alone, with no feed-forward — worth knowing, because that state
    // still reports audio flowing.
    int dest_sync_converged;
    int dest_min_backlog;
    int dest_backlog_target;
    int dest_fb_valid;

    // Health counters summed across destinations, both live.
    //
    // dest_underruns counts times a consumer found the MixerOut backlog
    // too shallow to fill a period and fed silence instead. Non-zero
    // while playing means the servo is losing.
    //
    // dest_urb_errors is the engines' own iso failure count — a USB /
    // driver problem, NOT a sync problem. Separated deliberately: the
    // two have completely different causes and confusing them sends you
    // tuning a servo when the real fault is a cable or a hub.
    unsigned int dest_underruns;
    unsigned int dest_urb_errors;

    // All routed destinations, comma-separated, in the order the hub
    // drives them. dest_name above names only the ONE device the
    // single-destination logic picked, which is actively misleading once
    // several are routed — it reported "0404 USB" while three devices
    // were streaming.
    wchar_t dest_all_names[240];

    // The same set as routing keys ("hw_xxxxxxxx"), comma-separated, so
    // the panel's matrix can mark EVERY hub-owned column. dest_hw_key
    // names one, which left the other destinations looking unclaimed
    // while the hub was streaming to them.
    wchar_t dest_all_keys[192];

    // PER-DESTINATION detail. The aggregates above cannot distinguish
    // "one device is misbehaving" from "all three are" — dest_min_backlog
    // is a minimum, so a single outlier looks identical to a uniform
    // offset. Anything diagnosing a sync complaint needs the individual
    // rows.
    int n_dest_info;
    struct {
        wchar_t      name[40];
        int          backlog;      // smoothed ring backlog, frames
        int          target;       // what its servo aims at
        int          applied_ppm;  // correction actually in force
        int          saturated;    // trim on its rail
        unsigned int underruns;    // this consumer's own starve count
        unsigned int urb_errors;   // this device's own iso failure count
    } dest_info[EMUSBK_MAX_DESTINATIONS];

    // ---- APPEND NEW FIELDS BELOW THIS LINE, NEVER IN THE MIDDLE ----

    // What one bus period COSTS, against what it is allowed.
    //
    // pull_us_*   microseconds spent inside HubBusPull - the mixer sum,
    //             every mix's master stage, the requantise and the ring
    //             publish. Mean is smoothed; max is the high-water mark
    //             since the pump started, which is the number that
    //             matters: a mean well inside budget with an occasional
    //             spike over it still drops audio.
    // pull_budget_us
    //             how long a period actually lasts at the current rate
    //             and buffer - frames * 1e6 / rate. The pull must finish
    //             inside this, and the ratio is the real answer to
    //             "can the machine keep up".
    //
    // Both are zero until a pump has run.
    int pull_us_mean;
    int pull_us_max;
    int pull_budget_us;

    // Periods that did not finish inside their budget, since the pump
    // started. THIS is the number a latched peak was pretending to be:
    // one slow period is an event, a rising count is a fault. Warm-up
    // periods are excluded, so a nonzero value here always means a
    // period was late while audio was actually running.
    int pull_over;

    // The DESTINATION half, measured the same way: what it costs to
    // take one period out of the MixerOut ring, through that device's
    // variable-ratio converter and drift trim, into its stage.
    //
    // Only multi-destination has this stage at all. A SINGLE hardware
    // sink runs the bus on the device's own engine and packs the pull's
    // output straight to the wire, so these read zero - which is the
    // honest answer, not a missing measurement.
    //
    // Several destinations share these counters, so the mean is the
    // cost of ONE fill (averaged across whichever devices ran) and the
    // max is the worst single fill on any of them.
    int dest_us_mean;
    int dest_us_max;
    int dest_over;

    // 1 while the measurement is actually running. The panel gates the
    // whole section on it: with profiling off the counters are stale by
    // definition, and a number that stopped updating is worse than no
    // number, because nothing about it says it stopped.
    int load_prof_on;
    //
    // struct_size versioning tolerates a caller built against a SHORTER
    // struct: the hub copies min(struct_size, its own) and the caller
    // simply never sees the tail. It does NOT tolerate insertion, which
    // shifts every following field and makes an older consumer read
    // neighbouring values as if they were its own — silently, with
    // plausible-looking numbers rather than an error.
    //
    // Cost of learning this: dest_max_applied_ppm was first added in the
    // middle, and hubhost (15 minutes stale) then reported fb=512 for a
    // count that can only be 0..3 and lost the per-destination rows
    // entirely. A whole rate sweep of data was worthless before the
    // cause was spotted.

    // The correction actually IN FORCE, largest across destinations —
    // what the servo is really doing, as opposed to dest_max_drift_ppm
    // above, which is the raw feedback reading the servo ignores.
    int dest_max_applied_ppm;

    // PER-MEMBER detail (the sources feeding the mixer), so the status
    // pane can name them and show the rate each publishes rather than
    // reporting a bare count. A member at a rate other than the bus is
    // converted, but seeing WHICH one is at 44.1 while the bus runs 48
    // is what makes an unexpected conversion obvious.
    int n_mem_info;
    struct {
        wchar_t name[40];
        int     rate;      // rate it publishes, 0 = not running
        int     live;      // 0 = no ring, 1 = ring exists, 2 = streaming
    } mem_info[EMUSBK_MAX_MIXER_MEMBERS];

    // Virtual destinations fed by the MixerOut ring, comma-separated.
    // dest_name only carries one and only when no hardware is routed;
    // these are the virtuals an application can open to hear the mix.
    wchar_t vin_names[240];

    // ---- appended (see the APPEND-ONLY note above) ----
    //
    // PID of the ASIO host holding each member's / each virtual
    // destination's stream claim; 0 when nothing has it open. Raw PIDs,
    // not names: the panel already resolves them for the Devices tab,
    // and doing it here would duplicate that and put process
    // enumeration on the hub's 500 ms tick.
    int mem_owner_pid[EMUSBK_MAX_MIXER_MEMBERS];   // parallel to mem_info[]

    int n_vin_info;
    struct {
        wchar_t name[40];
        int     owner_pid;
        // Input channels the owning host created. >0 means it is really
        // pulling the mix (recording or monitoring); 0 means it merely
        // has the driver open and will never read a sample.
        int     host_inputs;
    } vin_info[EMUSBK_MAX_DESTINATIONS];

    // MESH: every configured route that BYPASSES the mixer — i.e. every
    // matrix cell outside the "Mixer in" column and the "Mixer out" row.
    // These never touch the bus, the servo or any of the counters above,
    // so nothing else in this struct describes them and they were
    // invisible in the status pane.
    //
    // Reported as CONFIGURED, since a direct route is resolved inside
    // the ASIO driver at open time rather than by the hub; src_pid says
    // whether anything currently has the source open.
    int n_mesh;
    struct {
        wchar_t src[40];       // virtual name, or "<device> in" for capture
        wchar_t dst[40];       // virtual or hardware family name
        int     src_pid;       // ASIO host holding src, 0 = nothing
        int     kind;          // 0 virtual->hw, 1 virtual->virtual, 2 capture
        // Rate the route runs at, 0 when nothing is running. Taken from
        // the SOURCE: a direct route obeys its source's rate (README,
        // "Sample rate & clocking"), unlike the mixer where members are
        // converted onto the bus.
        int     rate;
        // Same 0/1/2 scale as mem_info[].live, so a mesh route reports
        // its state in the same words a mixer member does. For a
        // capture row the source is the hub's own capture engine, so
        // this tracks whether that engine is running — which in turn
        // depends on something hosting the virtual at the far end.
        //
        // Appended at the END of the element. mesh[] is the last member
        // of this struct, so growing the element extends only the tail;
        // every offset before it is unchanged. Consumers still must be
        // rebuilt together, or a stale one reads this array at the old
        // stride and prints nonsense rows.
        int     live;      // 0 = no host, 1 = open/idle, 2 = streaming
    } mesh[EMUSBK_MAX_MESH_ROWS];

    // Members configured beyond EMUSBK_MAX_MIXER_MEMBERS, which the hub
    // cannot carry and silently skipped. Published so the Status pane can
    // SAY so: the scan simply stopped at the cap, and a dropped member
    // looked exactly like a routing mistake, with nothing anywhere in the
    // UI to tell the two apart.
    int n_members_dropped;

    // Mesh routes that did not fit in mesh[] above. Same reasoning as
    // n_members_dropped: a list that stops without saying so reads as
    // "these are all the routes", and the ones it omitted are still
    // carrying audio.
    int n_mesh_dropped;

    // INPUT drift servo (see HubMemberServo). Mixer members run on their
    // own clocks - a capture device's crystal, a DAW's cadence - while
    // the bus consumes at the bus rate. Each off-clock member is now
    // held at its cushion by a variable-ratio converter trimmed in ppm,
    // the mirror of what destinations have always had.
    //
    // A parallel array rather than a field inside mem_info[]: widening
    // that inner struct changes the ARRAY STRIDE, so every field after
    // it moves, and an un-rebuilt consumer reads shifted neighbours as
    // plausible numbers. Appending here cannot.
    //
    // mem_drift_ppm is the applied trim; 0 for a member on the bus clock
    // (one crystal, nothing to correct, exact copy path) and for one not
    // yet measured. member_max_drift_ppm is the largest magnitude across
    // members, for an at-a-glance figure.
    int mem_drift_ppm[EMUSBK_MAX_MIXER_MEMBERS];
    int member_max_drift_ppm;

    // The rest of the per-member engineering picture, so a SOURCE can be
    // read the same way a destination already can: is the loop holding
    // (backlog against target), is it correcting (ppm above), and has it
    // ever lost (starves) or seen the bus misbehave (urb_errors).
    //
    // All parallel to mem_info[], for the stride reason above.
    //
    // mem_is_hw distinguishes a hardware capture row from a virtual, and
    // it is the HUB's answer rather than the panel guessing from a label:
    // a hardware row is labelled "<family> in", but nothing stops a user
    // naming a virtual exactly that. urb_errors is meaningless for a
    // virtual member - there is no USB in that path - so the panel shows
    // a dash rather than a zero, which would claim a clean bus that was
    // never involved.
    int          mem_is_hw[EMUSBK_MAX_MIXER_MEMBERS];
    int          mem_backlog[EMUSBK_MAX_MIXER_MEMBERS];   // ring frames held
    int          mem_target[EMUSBK_MAX_MIXER_MEMBERS];    // its cushion
    unsigned int mem_starves[EMUSBK_MAX_MIXER_MEMBERS];
    unsigned int mem_urb_errors[EMUSBK_MAX_MIXER_MEMBERS];

    // 1 when this member is actually running through the trim converter.
    // 0 means NO correction is applied and none is possible - the member
    // shares the crystal that clocks the bus, so it takes the exact copy
    // path. The UI must show that as not-applicable, never as "+0 ppm":
    // a zero correction is a measurement, and there is no measurement
    // here. (It is also 0 before the loop has measured anything.)
    int mem_servoed[EMUSBK_MAX_MIXER_MEMBERS];

    // Consumer-side dropouts per virtual SINK, parallel to vin_info[].
    // -1 = not available: the hub does not consume that ring, so unless
    // the consuming host publishes a figure there is nothing to report.
    //
    // Parallel array rather than a field inside vin_info[], for the
    // stride reason above - widening that inner struct would move every
    // field after it.
    int vin_starves[EMUSBK_MAX_DESTINATIONS];

    // Iso failures on the PUMP's own engine, i.e. the device the bus is
    // clocked by. dest_urb_errors covers the servoed destinations, and a
    // single destination is not one of those - it is the reference - so
    // its USB errors had no field at all and the panel showed a dash.
    // A dash means "cannot apply here", and a cable fault on the output
    // device very much applies.
    unsigned int pump_urb_errors;

    // The rate each virtual SINK publishes, parallel to vin_info[].
    //
    // vin_rate above is a SINGLE number, and the panel printed it on
    // every virtual sink row. With two sinks at different rates both
    // rows showed the first one's, and the "SILENT: it runs at N Hz"
    // warning fired on the wrong one - or not at all. Exactly the
    // singular-vs-plural fault that dest_name had against
    // dest_all_names, which is why that one grew a set too.
    //
    // 0 = not running / unknown. vin_rate is kept for callers built
    // against the older struct.
    int vin_rates[EMUSBK_MAX_DESTINATIONS];

    // Per-destination STATE, parallel to dest_info[]: one of the
    // EMUSBK_HUB_PUMP_* values.
    //
    // pump_state is bus-wide, and with two or more destinations it says
    // only whether ANY consumer is running. So a device that was
    // unplugged, or that another application had taken, was
    // indistinguishable from one the hub had simply released - all three
    // drew as `routed, idle` and the panel's whole PROBLEM block was
    // gated off above two destinations because it had nothing per-device
    // to report. The fault belongs to the device, so it is reported per
    // device.
    int dest_state[EMUSBK_MAX_DESTINATIONS];

    // Audio threads of the module hosting the hub - the pump, destinations,
    // captures, pacer and aggregate capture - running NOW without real-time
    // scheduling: MMCSS "Pro Audio" refused them (on Linux, SCHED_FIFO and
    // rtkit; on the Mac, the time-constraint policy). A gauge, 0 when
    // healthy; EmusbkAudioThreadsNotRealtime, read live at compose time.
    // docs/windows-hubd-plan.md, step 7.
    int audio_threads_not_rt;

    // THE BUS RATE'S ORIGIN (2026-09-27, EmuBusRateFollow). bus_rate_hz is
    // what the bus runs at; when a mixer sink is on External clock that is
    // the sink's S/PDIF rate, not the Mixer page's setting.
    //   bus_rate_stored_hz       the Mixer page's rate (HKCU Mixer\Rate, or
    //                            the default) - never rewritten by following
    //   bus_rate_from_hw_key     the sink whose input sets the rate; "" when
    //                            it is the stored rate
    //   bus_rate_conflict_hw_key a SECOND slaved sink at another rate, which
    //                            cannot be obeyed too and is left unrouted;
    //                            "" when none
    int     bus_rate_stored_hz;
    wchar_t bus_rate_from_hw_key[32];
    wchar_t bus_rate_conflict_hw_key[32];

    // RETIRED, always 0: it marked an aggregate's clock-only member row,
    // and an aggregate is now ONE row (HubFoldAggRows, 2026-10-24). Kept
    // because the struct is append-only.
    int dest_silent[EMUSBK_MAX_DESTINATIONS];

    // THE BOXES THE HUB PLAYS AND ALSO WANTS A CAPTURE ON, comma-separated
    // hw keys out of dest_hw_key / dest_all_keys (2026-10-31). Duplex is
    // what moves a 0204's playback to the 1 ms alt at a fractional rate
    // (EmuPlaybackPrefer1ms), and its settings page shows that. The page
    // runs in the panel's process, where the hub's device list is empty and
    // "is a capture wanted" has no answer (HubCaptureWantedForHwKey), so the
    // hub answers it here.
    wchar_t duplex_keys[192];

    // THE VAUXES' AGENTS (docs/vaux-plan.md): one row per agent the
    // hub runs. An agent runs while a ticked cell touches its Vaux -
    // something routed into its column, or a listening consumer on its row
    // - and it has a Host; a ticked Vaux with no row has neither yet.
    int              n_net_info;
    EmusbkHubVauxInfo net_info[EMUSBK_MAX_VAUX];

    // ...and their input halves, net_in[i] beside net_info[i] (step 2,
    // 2026-11-24). Appended, so net_info keeps its place.
    EmusbkHubVauxIn   net_in[EMUSBK_MAX_VAUX];

    // ...and their input played straight into a box, net_direct[i] beside
    // net_info[i] (step 2b, 2026-12-05). Appended.
    EmusbkHubVauxDirect net_direct[EMUSBK_MAX_VAUX];

    // ...and how their output is clocked, net_paced[i] beside net_info[i]
    // (step 3, 2026-12-05). Appended.
    EmusbkHubVauxPaced  net_paced[EMUSBK_MAX_VAUX];

    // ...and a LISTENING Vaux's session, net_listen[i] beside net_info[i]
    // (item 8, 2026-12-06). Appended.
    EmusbkHubVauxListen net_listen[EMUSBK_MAX_VAUX];
    // The hub's port for its listening Vauxes (one for all, owner): the
    // port, and EMUSBK_HUB_LISTEN_*. 0 / OFF while no Vaux listens.
    int              listen_port;
    int              listen_state;
} EmusbkHubStatus;

// =====================================================================
// EmusbkHubStart — start the hub in the calling process.
//
// Creates the machine-wide hub singleton (named mutex) and spawns the
// supervisor thread. Idempotent within a process — a second call while
// running returns 0.
//
// Returns:
//   0  hub started (or was already running in this process).
//   1  another process already runs a hub — this process did NOT start
//      one. Status queries still work (foreign_hub = 1).
//   2  internal failure (thread/event creation).
// =====================================================================
EMUSBK_HUB_API int  __cdecl EmusbkHubStart(void);

// Stop the hub started by this process: signals the supervisor, joins
// it, tears down all producers, and releases the singleton. No-op when
// the hub isn't running here. Call before FreeLibrary.
EMUSBK_HUB_API void __cdecl EmusbkHubStop(void);

// Fill *out with the latest status snapshot. Works whether or not the
// hub is running (running = 0 then, config fields still populated on a
// best-effort basis from the last supervisor pass or zeroed).
// Returns 0 on success, 2 on bad arguments.
EMUSBK_HUB_API int  __cdecl EmusbkHubGetStatus(EmusbkHubStatus* out);

// Turn the load measurement on or off.
//
// This gates the MEASUREMENT, not the display: with it off neither the
// mixer nor the destination bracket reads a clock. Off at startup, so
// the instrument runs only while someone is looking at it.
//
// Switching ON clears the counters, because they stopped where they
// were left - a peak from a previous route would otherwise read as
// though it had just happened.
EMUSBK_HUB_API void __cdecl EmusbkHubSetLoadProf(int on);

// ONE attempt to win S/PDIF lock on a box at `rate_hz` - the settings
// page's Apply on External (CLAUDE1.md, "Who owns the rate"), reaching the
// box through the service rather than from the panel's process.
//
// Queued, not sent: the box thread sends it on its next pass (<= 250 ms)
// if the box is present, on External, and held by nothing, and drops it
// otherwise - or if it waited longer than a moment, so a request made while
// the box was being backed off cannot fire much later. Never touches the
// stored SampleRate. Nothing retries it: a rate that does not lock stays
// sent and the page shows "not locked".
//
// 0 = queued; -1 = bad arguments (no instance id, or not one of the six
// rates); -2 = not queued - the box thread is not running, or every slot
// holds a fresh request for another box.
EMUSBK_HUB_API int __cdecl EmusbkHubBoxRateOneShot(const wchar_t* instance_id, int rate_hz);

// A FIRMWARE UPDATE's hold on one box is its FWBUSY event
// (EmuBoxFwBusyHash), made by the flasher in the panel's process: while it
// exists the box thread sends that box nothing and reads nothing from it -
// not its S/PDIF poll, not a control, not a slave's rate - and when it goes
// the box is treated as freshly connected, every setting sent again (the
// flash rebooted it). The flasher waits one box-thread pass through the box
// status block's heartbeat (EmusbkBoxStatusHeartbeat). See BoxFwHeld.

// ---------------------------------------------------------------------
// Per-sink mix selection. Not exported, not part of the panel's contract:
// in emusbk_hub_shared.cpp, which the hub and the ASIO DLL both link, so
// the hub and the virtual endpoints share them
// so there is exactly ONE spelling of a mix's ring name and ONE reader
// of a sink's choice.
// ---------------------------------------------------------------------

// Which mix a sink is routed to, keyed by its ROUTING COLUMN KEY
// (`hw_<hash>` or `vin_<name>`) - the key the panel writes under.
// Absent means Mix0; out-of-range is clamped, since the value indexes an
// accumulator and the registry is user-writable.
int HubSinkMixFor(const wchar_t* col_key);

// The MixerOut ring name for a mix. Mix 0 is the bare "MixerOut" - the
// name every consumer opened before mixes existed - and Mix1..3 take a
// suffix, so a default install's ring name is unchanged.
void HubMixerOutRingName(int mix, wchar_t* out, size_t cch);

// A non-hub holder's claim on a device block - a virtual endpoint's
// direct route, in the DAW's process. Same block and same write rule as
// the hub's claim (set everything on acquire, clear only what is still
// yours on release), no hub_claim and no refcount. Defined in
// emusbk_hub_shared.cpp, the rules both sides of the process line link.
//
// Forward-declared by tag: this header deliberately includes only the
// limits, not the contract, and a tool that includes it without the
// contract (hubhost) must still compile.
struct EmuSharedState;
void HubDevHostClaim(struct EmuSharedState* d, int rate, int frames);
void HubDevHostRelease(struct EmuSharedState* d);
// The hub's own claim, refcounted, for a holder in the hub's process that is
// not the hub - the service's bridge agents (emusbk_hub_members.cpp).
// acquire = 1 takes a count, 0 gives one back.
EMUSBK_HUB_API void __cdecl EmusbkHubDeviceClaim(const wchar_t* instance_id, int rate,
                                                 int frames, int acquire);

// The hardware ASIO entry's other edges under the same rule: its buffers
// outlive its stream, so createBuffers/disposeBuffers and stop() each
// have one (start() claims with HubDevHostClaim). See the definitions.
void HubDevHostBuffers(struct EmuSharedState* d, int frames);
void HubDevHostStop(struct EmuSharedState* d);

// Identify: have the hub mix a short mono clip (a box saying its own
// name) into the stream it is ALREADY playing to the box `hw_key`.
// Post: 0 = posted (watch HubClipState), HUB_CLIP_NOT_HELD = the hub is
// not running here, -1 = one is still pending or playing, -2 = bad
// argument, -3 = no memory. The clip is copied. State: one of HUB_CLIP_*.
#define HUB_CLIP_IDLE      0
#define HUB_CLIP_PENDING   1   // waiting for the supervisor's next pass
#define HUB_CLIP_PLAYING   2   // armed in the box's stream
#define HUB_CLIP_NOT_HELD  3   // the hub plays nothing to that box
#define HUB_CLIP_DONE      4
#define HUB_CLIP_FAILED    5
int HubClipPost(const wchar_t* hw_key, const float* mono, long frames, int rate);
int HubClipState(void);
// A mono clip at `in_rate` as interleaved stereo int32 at `out_rate`;
// malloc'd, the caller frees. NULL on failure.
LONG* HubClipConvert(const float* in, long n_in, int in_rate, int out_rate, long* n_out);

// =====================================================================
// Master recorder — writes the mix to a WAV file.
//
// The signal is tapped at the bus sum, post master fader / mute / dim
// and PRE-clamp, so a float file keeps overs recoverable. Writing runs
// on a private thread; the audio path only ever memcpys into a ring.
//
// Lifecycle: Arm (choose a name) -> Start -> [Pause/resume] -> Stop,
// and Stop returns to ARMED so the next take numbers itself without
// browsing again. Unarm forgets the name entirely.
// =====================================================================
typedef enum {
    EMUSBK_HUB_REC_IDLE      = 0,   // no file chosen
    EMUSBK_HUB_REC_ARMED     = 1,   // name chosen, not writing
    EMUSBK_HUB_REC_RECORDING = 2,
    EMUSBK_HUB_REC_PAUSED    = 3    // file open, not writing
} EmusbkHubRecState;

// Mirrors EmusbkWavFormat; repeated here so panel code needs only this
// header. 24-bit is the portable default, float32 the clip-proof one.
#define EMUSBK_HUB_REC_PCM24    0
#define EMUSBK_HUB_REC_FLOAT32  1

// struct_size-versioned: APPEND ONLY, never insert. See the note on
// EmusbkHubStatus.
typedef struct {
    unsigned int       struct_size;
    int                state;        // EmusbkHubRecState
    int                format;       // EMUSBK_HUB_REC_*
    int                rate;         // rate the open file declares
    int                next_index;   // number the NEXT take will use
    unsigned long long frames;       // frames written to the open file
    unsigned long long bytes;
    unsigned long long dropped;      // frames lost to a disk stall (0 = fine)
    wchar_t            path[260];    // current or most recent file
} EmusbkHubRecStatus;

// Choose the base name, e.g. D:\takes\mix.wav -> mix0.wav, mix1.wav …
// A trailing ".wav" is stripped so the number lands before the
// extension. Existing takes are never overwritten: numbering skips to
// the first free one. Returns 0, or -1 on a bad path.
EMUSBK_HUB_API int  __cdecl EmusbkHubRecArm(const wchar_t* base_path,
                                            int format);

// Forget the name, close any open file, disable recording.
EMUSBK_HUB_API void __cdecl EmusbkHubRecUnarm(void);

// Begin the next numbered take. Returns 0, -1 not armed, -2 the bus is
// not running (nothing to record), -3 the file could not be created.
EMUSBK_HUB_API int  __cdecl EmusbkHubRecStart(void);

// Hold writing with the file open; call again with 0 to resume the same
// take. No-op when nothing is recording.
EMUSBK_HUB_API void __cdecl EmusbkHubRecPause(int paused);

// Finish the take: drain, finalise the header, close. Returns to ARMED.
EMUSBK_HUB_API void __cdecl EmusbkHubRecStop(void);

// Fill *out (set struct_size first). Returns 0, or -1 on bad arguments.
EMUSBK_HUB_API int  __cdecl EmusbkHubRecGetStatus(EmusbkHubRecStatus* out);

// ---- the capture tap (the Mac's hubd) ----------------------------------------
// A HOST that runs the hub in the same process as its own engines may ask to
// see every packet the hub's capture engines deliver: `tap` is called on the
// capture engine's thread, after the packet went into the hub's ring, with
// the box's identity hash (its hw_ key), the packet's wire bytes (packed
// 24-bit, `channels` interleaved) and its frame count. On the Mac this keeps
// a box's own Core Audio device fed - its input and its clock - while the
// hub holds the box's capture (macos/hubd/emusbk_hubd.c). Must return at
// once: it runs on the USB thread. NULL (the default, and on Windows and
// Linux) costs one pointer load per packet. Set it before the hub starts.
typedef void (__cdecl *EmusbkHubCaptureTap)(unsigned int box_hash, const unsigned char* wire,
                                             unsigned int frames, unsigned int channels);
EMUSBK_HUB_API void __cdecl EmusbkHubSetCaptureTap(EmusbkHubCaptureTap tap);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_HUB_H
