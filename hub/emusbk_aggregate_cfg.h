// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_aggregate_cfg.h - the aggregate endpoint's CONFIGURATION contract:
// ring names, the readers of an aggregate's definition (members, master,
// what a sink or source resolves to), and the per-pair stats block.
//
// Split out of emusbk_aggregate.h on 2026-09-12 so the hub - shared code -
// can include it without the ASIO endpoint class behind it. The bodies
// are in windows/shared/emusbk_aggregate_cfg.cpp on Windows (the shared
// static library the DLL and the hub both link, since 2026-10-31); on the
// Mac and Linux in macos/os/emusbk_aggregate_cfg_posix.c, the same bodies
// over the settings store (it was a stub reporting no aggregates until the
// owner chose emusbk's own over Apple's, 2026-11-30).

#pragma once

#include "../engine/emusbk_os.h"
#include "../engine/emusbk_limits.h"
#include "../engine/emusbk_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

// Members an aggregate may hold. The same ceiling the panel enforces
// when one is created, and the same one multi-destination has: each
// member costs an engine, a converter and a servo every period.
#define EMU_AGG_MAX_PAIRS  EMUSBK_MAX_DESTINATIONS

// EMU_AGG_CUSHION_BUFFERS, the input cushion on the software clock, is in
// engine/emusbk_contract.h with the aggregate's latency rule
// (EmuAggLatencyFrames), which the panel computes too.

// Ring name for one member pair: "<aggregate name>#<pair>".
//
// A SHARED helper, because the hub composes exactly the same string to
// find the ring it must play — two spellings of one name is how a
// producer and a consumer end up talking past each other in silence.
// The name is hashed into the mapping name, so any characters a slot
// Name may contain are already safe here.
void EmuAggregateRingNameW(const wchar_t* agg_name, int pair,
                           wchar_t* out, size_t cch);

// Ring name for one member pair's ALIGNED CAPTURE: "<name>#<pair>.in".
//
// The endpoint does NOT read the member's raw capture ring. Each device
// free-runs on its own crystal while the endpoint consumes at its own
// timer, and nothing in that path corrects the difference — measured on
// three devices, the members walked 141 frames (2.9 ms) apart in three
// minutes and one starved. So the hub interposes a variable-ratio
// converter per pair, servoed on the age the endpoint publishes, and
// publishes the result here. Same shape as a mixer member's trim, and
// the same reason: the mixer is where conversion belongs.
void EmuAggregateInRingNameW(const wchar_t* agg_name, int pair,
                             wchar_t* out, size_t cch);

// `Master` value meaning "no member is the clock - run the endpoint on
// its own software clock": every member servoed to a free-running timer,
// nothing bit-transparent.
//
// The other value is a member's hw_ key: HARDWARE SYNC (owner, 2026-10-20),
// only for an aggregate of 0404s alone, the boxes sharing one clock over
// S/PDIF - the master's, or an outside source on the master's input. Then
// nothing is servoed at all, and a box without the master's clock is muted
// rather than anything falling back to the software clock (owner,
// 2026-11-19); above the boxes' S/PDIF ceiling it is the software clock. The
// rule is EmusbkAggSyncRead / EmusbkAggMemberHasClock
// (emusbk_box_status_block.h); CLAUDE1.md, "Hardware sync for 0404
// aggregates".
#define EMU_AGG_MASTER_SOFTWARE  L"software"

// The Master record as stored, from
// HKCU\\Software\\emusbk\\Aggregates\\<name>\\Master: a member's hw_ key,
// EMU_AGG_MASTER_SOFTWARE, or empty (no record). What it MEANS now is
// EmuAggregateClockMaster's question.
void EmuAggregateReadMaster(const wchar_t* agg_name, wchar_t* out, size_t cch);

// THE RATE A CLOCK SOURCE DICTATES (owner's rule 7, 2026-09-27), or 0.
// Hardware sync: only the MASTER's outside source - the other members are on
// External to follow the master and dictate nothing. Otherwise the first
// member, in member order, on External and locked to its S/PDIF input
// (EmusbkBoxExternalHz). Writes the dictating hw_ key to out_hw (may be
// NULL). Instantaneous - a caller acting on a change owns settling.
int EmuAggregateExternalRate(const wchar_t* agg_name, wchar_t* out_hw, size_t cch);

// THE CLOCK: 1 and the master's hw_ key in HARDWARE MODE at this rate -
// every converter pinned at unity, the endpoint's cadence following the
// master (its own timer only while the master's clock is not counted, i.e.
// the master is gone and the aggregate silent); else 0 and
// EMU_AGG_MASTER_SOFTWARE - every member servoed to the endpoint's own
// timer, no master. NOT "every slave locked": a slave without the master's
// clock is muted (EmusbkAggMemberHasClock), never a reason to leave it
// (owner, 2026-11-19). For the CLOCK ROLE only (the endpoint's cadence, the
// hub's unity/servo split); which member a route lands on is a channel
// question (EmuAggregateResolveSink/Source). `rate_hz` is the session's
// rate (0 = not known): above what the boxes' S/PDIF can carry it is the
// software clock (EmusbkAggSyncPossibleAt).
int EmuAggregateClockMaster(const wchar_t* agg_name, int rate_hz, wchar_t* out, size_t cch);

// The Members record as stored ("hw_a,hw_b"); 0 when there is none.
int EmuAggregateReadMembersCsv(const wchar_t* agg_name, wchar_t* out, size_t cch);

// The whole hardware-sync picture of one aggregate (EmusbkAggSyncRead over
// its records); returns its `synced`.
struct EmusbkAggSyncView;
int EmuAggregateSyncState(const wchar_t* agg_name, struct EmusbkAggSyncView* v);
// Is this box's CLOCK the aggregate's to set - a member of an aggregate
// that qualifies for hardware sync? 1 and the aggregate's name. Its own
// settings page then shows the clock and does not offer it.
int EmuAggregateClockManaged(const wchar_t* hw_key, wchar_t* out_agg, size_t cch);

#ifdef _WIN32

// A MEMBER'S MODEL AND CALIBRATION, by its hw_ key, for the latency below:
// 1 = connected (*pid set; *cal its own calibration for this rate and poll
// form, or EMU_LATENCY_CAL_NONE). Each caller says how it finds them.
typedef int (*EmuAggMemberLookup)(const wchar_t* hw_key, int rate_hz, int alts_1ms,
                                  unsigned int* pid, long* cal, void* ctx);
// AN AGGREGATE'S LATENCY as its settings page and its Devices row show it -
// the figure its endpoint's getLatencies reports (EmuAggLatencyFrames).
// Hardware-synced at this rate: the master's own figure, with its own
// calibration. On the software clock: the slowest connected member's.
// None connected: a 0404's. With the user's output buffer target
// (Mixer\OutCushionFrames), which sets the software clock's cushion.
// One rule (suite split 5b-1): the page and the row each had a copy.
void EmuAggregateLatency(const wchar_t* agg_name, int rate_hz, long buffer_frames,
                         int urbs, int alts_1ms, EmuAggMemberLookup lookup, void* ctx,
                         long* in_frames, long* out_frames);
// The lookup that ENUMERATES the boxes (one device scan per call): for a
// caller with no list of its own - the aggregate's endpoint and its page.
int EmuDeviceLatencyInfo(const wchar_t* hw_key, int rate_hz, int alts_1ms,
                         unsigned int* pid, long* cal);
#endif

// Is a host HOLDING this aggregate's endpoint?
//
// HELD, not STREAMING. A host that has the driver open but is idle will
// start without warning, and by then anything else must already be off
// its members: the kernel claim is per interface, so the aggregate's own
// destinations would simply be refused a device somebody else still had.
//
// The claim lives on pair 0 and so does the probe. Opened and closed,
// never held - holding it would make the caller report itself.
int EmuAggregateHeldByHost(const wchar_t* agg_name);

// Resolve an aggregate to the hw_ key a route into it should actually
// drive, or 0 when it must not be driven at all.
//
// It resolves to the CLOCK MASTER, which is the member that is never
// resampled, and returns 0 while a host holds the endpoint - then every
// member belongs to the aggregate's own pipeline.
//
// SHARED, not duplicated. Both the hub (Mixer Out -> aggregate) and a
// virtual's direct route ask this same question, and two copies of "is
// a host holding this endpoint" would answer differently the day one of
// them is fixed.
// The member a CAPTURE route reads: the pair chosen on the matrix row.
int EmuAggregateResolveSource(const wchar_t* agg_name,
                              wchar_t* out_hw, size_t cch);

// The member a SINK route feeds: the pair chosen on the matrix cell, by pair
// alone (a pair past the end falls back to 1/2). See the definition for why
// the two directions resolve differently.
int EmuAggregateResolveSink(const wchar_t* agg_name,
                            wchar_t* out_hw, size_t cch);

// MIRRORING (owner, 2026-10-30): the pairs a route from the MIXER into this
// aggregate plays on - bit p = pair p, the sink pair above always among them
// (EMUSBK_REG_SINKPAIRS_W). Direct routes (a virtual's, a bridge's) play the
// sink pair alone: they pack the program's audio into one box's packets with
// no converter, and a copy to another box would drift on the software clock.
unsigned EmuAggregateSinkPairMask(const wchar_t* agg_name);

// Members of an aggregate, in CHANNEL ORDER, from
// HKCU\Software\emusbk\Aggregates\<name>\Members.
//
// The order is the channel order and is never sorted — see the
// invariant in CLAUDE.md. Returns the count (0 when the record is
// missing, which is how a half-created aggregate reads).
int EmuAggregateReadMembers(const wchar_t* agg_name,
                            wchar_t keys[][32], int max_keys);

// Which aggregate the box with this hw_ key belongs to: 1 and its name in
// out_name (may be NULL), or 0. An aggregate SLOT plus its Members record;
// a record whose slot is gone owns nothing. A member's own ASIO entry does
// not open while this says so (EmuAsioDriver::init).
int EmuAggregateOwnerOf(const wchar_t* hw_key, wchar_t* out_name, size_t cch);


// =====================================================================
// Per-pair measurement, in a mapping of its own.
//
// A SEPARATE block, not new fields in EmuVirtualSharedState: that struct
// has no reserved words left, so growing it changes the section size —
// and a process holding an older DLL would then create the section at
// the old size while a newer reader maps the new one, MapViewOfFile
// fails, and the RING reads as absent. Not theoretical: a DAW keeps the
// DLL loaded across a redeploy. A separate block degrades correctly
// instead — an older build never creates it and the reader reports
// "not available", exactly as before it existed. Same reasoning, and
// the same shape, as EmuVirtualStats.
//
// TWO WRITERS, disjoint fields. The endpoint owns the `in_` side (it is
// the only reader of the capture rings); the hub owns the `out_` side
// (it is the only thing that plays them). Neither reads the other's
// fields to make a decision — they are published for the panel, and for
// getLatencies, which needs numbers that only the other side can know.
// =====================================================================
struct EmuAggPairStats {
    volatile LONG struct_size;     // sizeof(EmuAggPairStats)

    // ---- written by the ENDPOINT (input side) ----
    //
    // How far this pair's read cursor trails the head of its capture
    // ring, in frames. This is the ALIGNMENT observable: two members
    // whose inputs are the same age have the same value, because each
    // device's own USB pipeline is identical by construction (same alt,
    // same URB depth, same rate). A SPREAD between pairs is a constant
    // offset between recorded tracks.
    volatile LONG in_age;
    volatile LONG in_starves;      // periods the pairs went silent together
    volatile LONG in_live;         // 1 = this pair's capture ring is mapped

    // ---- written by the HUB (output side) ----
    volatile LONG out_avail;       // frames queued in this pair's out ring
    volatile LONG out_queue;       // converter output depth
    volatile LONG out_underruns;
    volatile LONG out_ppm;         // trim the drift servo is applying
    volatile LONG out_live;        // 1 = a destination is playing this pair
    // APPENDED. Never insert above this line: the panel keeps its own
    // mirror of this struct and a field added in the middle makes every
    // value past it read the wrong offset, silently.
    volatile LONG out_target;      // depth the hub is holding this pair at
    volatile LONG out_master;      // 1 = this pair is the CLOCK MASTER, so
                                   // its converter is pinned at unity and
                                   // the ENDPOINT follows it instead
    // APPENDED 2026-10-20. A generation the hub bumps when hardware sync
    // RETURNS mid-session (HubAggRealign): nothing is servoed once synced,
    // so whatever offset the interruption left would stay for good. The
    // endpoint, on seeing it change, snaps every input cursor together
    // exactly as at the start of a session.
    volatile LONG out_realign;
    // APPENDED 2026-11-19. 1 = the hub has MUTED this pair: hardware mode,
    // and its box does not have the master's clock (EmusbkAggMemberHasClock)
    // or the drift guard caught it on another one. Its output is held
    // silent; the endpoint drops its inputs from the all-or-nothing read and
    // re-places them at the others' age once this clears.
    volatile LONG out_muted;
};

void EmuAggPairStatsMapNameA(const wchar_t* ring_name, char* out, size_t cch);

// =====================================================================
// THE CLOCK MASTER'S HARDWARE CLOCK, for the endpoint (owner, 2026-10-27).
//
// A hardware-synced aggregate runs on its clock master's crystal, but the
// endpoint opens no USB - the hub does, in another process - so it paced
// itself with a timer steered towards the master's depth. A timer is not
// the crystal: a period rounded to 1 ms ran a 44.1 kHz session 0.23% slow
// and starved every member, and its whole-millisecond wakes jitter a 1 ms
// period by half of it. Now the hub counts what the master has PLAYED -
// in the master's own USB callback - and signals each count; the endpoint
// fires one host period per period of frames played, as a box's own entry
// fires on its own transfers. The timer stays for the software clock and
// as the fallback when the counting stops.
//
// The ENDPOINT creates the block and the event when it starts (as it does
// the pair stats); the hub opens them and writes. `live` is the hub's: 1
// while it counts (the member is the pinned clock master), 0 when it stops.
// A struct_size-versioned block: append only.
typedef struct EmuAggClock {
    volatile LONG     struct_size;  // sizeof(EmuAggClock)
    volatile LONG     live;         // 1 = the hub counts the master's frames
    volatile LONG     rate;         // the rate the master plays at
    volatile LONG     frames;       // frames it has played; wraps
    volatile LONGLONG qpc;          // QPC of the latest count
} EmuAggClock;

// The block's and the event's names, by the aggregate's name.
static __inline void EmuAggClockNamesA(const wchar_t* agg_name,
                                       char* map_out, size_t map_cch,
                                       char* evt_out, size_t evt_cch) {
    const unsigned int h = EmuFnv1aHashW(agg_name ? agg_name : L"");
    snprintf(map_out, map_cch, "Local\\emusbk_agg_clock_v1_%08x", h);
    snprintf(evt_out, evt_cch, "Local\\emusbk_agg_tick_v1_%08x", h);
}


#ifdef __cplusplus
}
#endif
