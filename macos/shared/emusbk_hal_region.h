// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hal_region.h - the shared region between emusbk-hubd and the HAL
// plug-in: one per Core Audio device, its audio, its clock, its liveness.
//
// docs/macos-plan.md, order of work step 2. The plug-in (step 3) publishes
// each E-mu box - and later each virtual endpoint - as a Core Audio device;
// hubd owns the USB engines. Everything that crosses for audio crosses here,
// and the IO thread on the plug-in's side touches nothing else: no message,
// no lock, no wait, every index masked, so nothing hubd writes can send it
// outside the region. Control (start, stop, which devices exist) is the XPC
// channel's (step 3); this file is only memory.
//
// THE TIMELINE. A device has one sample timeline, counted in frames of its
// capture stream: each frame the box delivers is the next position. Both
// rings are addressed by it, and so is Core Audio's sample time:
//
//   capture   hubd's IN packet callback writes each frame at its timeline
//             position. The plug-in reads the range its IO cycle names.
//   playback  the plug-in writes the range its IO cycle names. hubd's OUT
//             packet callback reads the frames it is filling into the next
//             USB request, at the timeline position that request will play
//             at (the box's pipeline ahead of the timeline's "now").
//
// POSITIONS NEVER GO BACK for the life of the region. When the timeline
// restarts (the capture engine reopened, a rate change: `generation` bumps)
// the new one begins a whole ring past every position used before
// (EmuHalTimelineReset), because a ring slot keeps its old tag: restarted
// at 0, an old frame's tag could equal a new position and a reader would
// take a stale frame for a current one. A reader re-anchors on a new
// generation from `clk_first_frames`.
//
// So the phase between the two sides is the timeline's, never arrival
// order: an underrun is one silent stretch, not a permanent slip (the
// reference driver's measured lesson, its FINDINGS "A FIFO between Core
// Audio and USB has no fixed phase").
//
// EVERY FRAME CARRIES A TAG: the timeline position it holds, plus one (0 =
// never written). A reader asking for frame N gets it only when the slot's
// tag says N; anything else - not written yet, written a lap ago, being
// rewritten under the read - is silence and is counted. That is what makes
// an indexed store safe here: the reference rejected an untagged one
// because after a stall its pump read the NEXT lap's samples (its
// SPLIT-DRIVER-PLAN, correction 2). It also means no reader ever writes -
// there is no erase head - so any number of readers may read a ring.
//
// THE CLOCK. hubd publishes (frames, host time) anchors under a seqlock:
// `frames` is the timeline position at the end of a capture request, `host`
// that request's last frame's frTimeStamp in mach ticks - the time the USB
// stack recorded, NOT when a callback ran (a callback stamp biases late:
// the reference measured 1880 ppm of drift from it, 1.4 ppm from
// frTimeStamp). The plug-in derives GetZeroTimeStamp from these.
//
// LIFETIME. hubd creates and owns the region; a reader keeps whatever it
// mapped for as long as it likes (unlinking a segment never invalidates a
// mapping). A reader learns hubd went away from `heartbeat` going stale
// (EMU_HAL_HEARTBEAT_STALE_MS), and a new timeline from `generation`.
//
// Position-independent: no pointers, only offsets and indices, so the same
// bytes work however they were mapped (POSIX shm by name today, a memory
// object handed over XPC when the sandboxed plug-in needs one).
//
// A LAYOUT CHANGE BUMPS EMU_HAL_ABI, WHICH RENAMES THE SEGMENT
// (EMU_HAL_REGION_NAME_FMT): a stale segment of an older size is never
// reopened (the audit's PX2: POSIX shm does not resize on reopen).

#ifndef EMUSBK_HAL_REGION_H
#define EMUSBK_HAL_REGION_H

#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EMU_HAL_ABI          3u          // 2: out_request_frames (2026-11-29); 3: 8 channels, aggregates (2026-11-30)
#define EMU_HAL_MAGIC        UINT64_C(0x314E474552534D45)   // "EMSREGN1"
// The region of the box hw_<hash>, in EmuShm's naming (engine/emusbk_os.h).
// v3 with ABI 3: a region's size changed, so an old reader must not map a new one.
#define EMU_HAL_REGION_NAME_FMT "Local\\emusbk_hal_v3_%08x"

// 65536 frames per ring: 1.36 s at 48 kHz, 0.34 s at 192 kHz - far beyond
// any IO buffer (Core Audio grants at most 4096) plus any safety offset.
#define EMU_HAL_RING_FRAMES  65536u
#define EMU_HAL_RING_MASK    (EMU_HAL_RING_FRAMES - 1u)
// The 0404/0204 four-channel modes, and an emusbk aggregate: two channels
// per member, up to four members (EMU_AGG_MAX_PAIRS).
#define EMU_HAL_MAX_CH       8u

// A reader takes hubd as gone when the heartbeat is older than this.
#define EMU_HAL_HEARTBEAT_STALE_MS 2000u

enum {
    EMU_HAL_KIND_BOX     = 1,
    // A virtual endpoint (step 2b, macos/hubd/vdev.h): the same region, its
    // timeline ticked by hubd on the host clock at the bus rate instead of
    // counted from a capture stream - anchors every millisecond on an exact
    // line, both rings live and settled from the first tick.
    EMU_HAL_KIND_VIRTUAL = 2,
    // An emusbk AGGREGATE (macos/hubd/adev.h): several boxes as one device,
    // 2 in / 2 out per member in channel order, its timeline ticked by hubd -
    // on the host clock (the software clock) or counted from the clock
    // master's playback (hardware sync). To the plug-in a virtual in all but
    // its model and channel count.
    EMU_HAL_KIND_AGGREGATE = 3,
};

// Devices one hubd publishes, boxes and virtuals together: what the XPC
// list, the plug-in's device table and its source's cache are sized for
// (16 boxes + the 32 virtual slots).
#define EMU_HAL_MAX_DEVICES 48u

// One direction's frames. Single writer.
typedef struct EmuHalRing {
    _Atomic uint64_t frontier;     // writer: one past the highest frame written, ever
    _Atomic uint64_t written;      // writer: frames written, ever
    _Atomic uint64_t refused;      // writer: frames refused (a lap behind the frontier)
    uint64_t         reserved[5];
    _Atomic uint64_t tag[EMU_HAL_RING_FRAMES];             // frame + 1; 0 = empty
    float            data[EMU_HAL_RING_FRAMES * EMU_HAL_MAX_CH]; // interleaved, EMU_HAL_MAX_CH stride
} EmuHalRing;

typedef struct EmuHalRegion {
    // ---- fixed at creation (hubd) -----------------------------------------
    uint64_t magic;
    uint32_t abi;
    uint32_t kind;                 // EMU_HAL_KIND_*
    uint64_t region_bytes;         // sizeof(EmuHalRegion) at creation
    uint32_t ring_frames;          // EMU_HAL_RING_FRAMES
    uint32_t max_channels;         // EMU_HAL_MAX_CH
    uint32_t hw_hash;              // the box's hw_ hash (EmuFnv1aHashW of its instance id)
    uint32_t pid;                  // hubd's pid
    uint64_t created;              // mach time this segment was made: a replugged box is a new one
    char     name[64];             // UTF-8: "0404 USB"
    char     uid[128];             // UTF-8: the instance id - the Core Audio device UID

    // ---- hubd-written: the stream ----------------------------------------
    _Alignas(64) _Atomic uint64_t generation;   // bumped when the timeline restarts (0 = none yet)
    _Atomic uint32_t rate_hz;       // the timeline's rate; 0 = not streaming
    _Atomic uint32_t in_channels;   // capture channels (0 = no capture)
    _Atomic uint32_t out_channels;  // playback channels (0 = no playback)
    _Atomic uint32_t in_live;       // 1 = the capture ring is being written
    _Atomic uint32_t out_live;      // 1 = the playback ring is being read
    _Atomic uint32_t out_lead_frames;  // how far ahead of "now" hubd fills (its USB pipeline)
    // 1 once this timeline runs at its nominal rate. A capture stream's
    // start is not linear in time: an irregular first ~200 ms (the engine's
    // start transient), and on about one start in four the box's phase
    // ramp - an extra frame every tenth service interval for up to 1.6 s,
    // ~4000 ppm fast (measured on the 0404; the reference's FINDINGS "The
    // startup phase-alignment ramp"). Until settled, nothing should be placed
    // or seeded on the timeline's rate: hubd does not place playback, the
    // plug-in does not seed its clock.
    _Atomic uint32_t in_settled;
    // Frames per playback request (UsbRequestMs x rate/1000): hubd fills a
    // whole request at once, so its fill position runs up to one request past
    // the lead - the output safety offset covers lead + one request + 1 ms.
    _Atomic uint32_t out_request_frames;
    _Atomic uint64_t out_fill_pos;  // the next timeline frame hubd will read from `play`
    _Atomic uint64_t heartbeat;     // mach time of hubd's last tick for this device
    // The unit's own calibration ("Calibrate latency", macos/app/latcal.h):
    // its measured round trip at this rate and poll setting, frames - what
    // the plug-in's output + input latency should add to. 0 = none: the
    // model's figure. In what was padding before the clock's 64-byte block,
    // so no field moved and the ABI holds: an older hubd leaves it 0 (the
    // segment is zeroed when made), an older plug-in never reads it.
    _Atomic uint32_t cal_round_trip;
    // AN AGGREGATE'S latency (macos/hubd/adev.c, shared/emusbk_latency.h):
    // cal_round_trip is its whole round trip and this its OUTPUT part, the
    // input the rest - hubd's figure from the hub's buffering and the
    // master's (or slowest member's) own. 0 on a box or a virtual. The last
    // four bytes of the padding (the assert below holds the clock's block).
    _Atomic uint32_t agg_out_frames;

    // ---- hubd-written: the clock (seqlock: odd while writing) ----------------
    _Alignas(64) _Atomic uint32_t clk_seq;
    uint32_t         clk_reserved;
    _Atomic uint64_t clk_frames;    // timeline frames at...
    _Atomic uint64_t clk_host;      // ...this mach time (frTimeStamp)
    _Atomic uint64_t clk_count;     // anchors published in this generation
    _Atomic uint64_t clk_first_frames;  // the generation's first anchor, for a reader's seed
    _Atomic uint64_t clk_first_host;

    // ---- hubd-written: counters (diagnostics only) ---------------------------
    _Alignas(64) _Atomic uint64_t in_frames;    // frames put in `capture`
    _Atomic uint64_t in_gaps;       // capture requests that moved nothing (frames lost to the timeline)
    _Atomic uint64_t out_frames;    // frames hubd filled from `play`
    _Atomic uint64_t out_missing;   // ...of which `play` did not have (silence sent)
    _Atomic uint64_t out_unplaced;  // frames filled before the timeline was known (silence)

    // ---- reader-written (the plug-in, or a test client) ----------------------
    _Alignas(64) _Atomic uint32_t client_pid;      // 0 = none
    _Atomic uint32_t client_buffer_frames;
    _Atomic uint64_t client_heartbeat;  // mach time of the client's last IO cycle
    _Atomic uint64_t client_in_read;     // frames read from `capture`
    _Atomic uint64_t client_in_missing;  // ...that were not there (silence)
    _Atomic uint64_t client_out_written; // frames written to `play`
    _Atomic uint64_t client_out_late;    // ...for positions hubd had already filled

    // ---- the rings -----------------------------------------------------------
    _Alignas(64) EmuHalRing capture;   // hubd writes, the client reads
    _Alignas(64) EmuHalRing play;      // the client writes, hubd reads
} EmuHalRegion;
// cal_round_trip sits in padding: the clock's block still starts where ABI 2 put it.
_Static_assert(__builtin_offsetof(EmuHalRegion, clk_seq) == __builtin_offsetof(EmuHalRegion, generation) + 64,
               "cal_round_trip must sit in padding");

// ---- the region ---------------------------------------------------------------

static inline void EmuHalRegionNameA(uint32_t hw_hash, char* out, size_t cap) {
    snprintf(out, cap, EMU_HAL_REGION_NAME_FMT, hw_hash);
}

// hubd, on a fresh mapping (zero-filled by the OS) or a reused one.
static inline void EmuHalRegionInit(EmuHalRegion* r, uint32_t kind, uint32_t hw_hash,
                                    uint32_t pid, const char* name, const char* uid) {
    memset(r, 0, sizeof(*r));
    r->magic        = EMU_HAL_MAGIC;
    r->abi          = EMU_HAL_ABI;
    r->kind         = kind;
    r->region_bytes = sizeof(*r);
    r->ring_frames  = EMU_HAL_RING_FRAMES;
    r->max_channels = EMU_HAL_MAX_CH;
    r->hw_hash      = hw_hash;
    r->pid          = pid;
    r->created      = mach_absolute_time();
    snprintf(r->name, sizeof(r->name), "%s", name ? name : "");
    snprintf(r->uid,  sizeof(r->uid),  "%s", uid ? uid : "");
}

// A reader's check before it trusts a mapping.
static inline int EmuHalRegionValid(const EmuHalRegion* r, size_t mapped_bytes) {
    return r && mapped_bytes >= sizeof(*r) && r->magic == EMU_HAL_MAGIC &&
           r->abi == EMU_HAL_ABI && r->region_bytes == sizeof(*r) &&
           r->ring_frames == EMU_HAL_RING_FRAMES && r->max_channels == EMU_HAL_MAX_CH;
}

// ---- the rings ------------------------------------------------------------------
// Writer: `frames` frames of `channels` interleaved floats from `src` (NULL =
// silence) at timeline position `pos`. A position a whole ring behind the
// frontier is refused (it would overwrite frames a reader may still want as
// current) and counted. The tags of the range are cleared, the data written,
// then the tags set - with a release fence between each step - so a reader
// that saw a valid tag before AND after its copy got whole frames.
static inline void EmuHalRingWrite(EmuHalRing* g, uint64_t pos, const float* src,
                                   uint32_t frames, uint32_t channels) {
    const uint64_t front = atomic_load_explicit(&g->frontier, memory_order_relaxed);
    uint32_t i, c;
    if (channels > EMU_HAL_MAX_CH) channels = EMU_HAL_MAX_CH;
    if (frames > EMU_HAL_RING_FRAMES) frames = EMU_HAL_RING_FRAMES;
    if (front > EMU_HAL_RING_FRAMES && pos + frames <= front - EMU_HAL_RING_FRAMES) {
        atomic_fetch_add_explicit(&g->refused, frames, memory_order_relaxed);
        return;
    }
    for (i = 0; i < frames; i++)
        atomic_store_explicit(&g->tag[(pos + i) & EMU_HAL_RING_MASK], 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (i = 0; i < frames; i++) {
        float* d = &g->data[((pos + i) & EMU_HAL_RING_MASK) * EMU_HAL_MAX_CH];
        for (c = 0; c < EMU_HAL_MAX_CH; c++)
            d[c] = (src && c < channels) ? src[(size_t)i * channels + c] : 0.0f;
    }
    atomic_thread_fence(memory_order_release);
    for (i = 0; i < frames; i++)
        atomic_store_explicit(&g->tag[(pos + i) & EMU_HAL_RING_MASK], pos + i + 1, memory_order_relaxed);
    if (pos + frames > front) atomic_store_explicit(&g->frontier, pos + frames, memory_order_release);
    atomic_fetch_add_explicit(&g->written, frames, memory_order_relaxed);
}

// Reader: frames [pos, pos + frames) into `dst` (`channels` interleaved).
// A frame whose tag is not its position - before or after the copy - is
// written as silence. Returns the frames that WERE there.
static inline uint32_t EmuHalRingRead(const EmuHalRing* g, uint64_t pos, float* dst,
                                      uint32_t frames, uint32_t channels) {
    uint32_t i, c, ok = 0;
    if (channels > EMU_HAL_MAX_CH) channels = EMU_HAL_MAX_CH;
    if (frames > EMU_HAL_RING_FRAMES) frames = EMU_HAL_RING_FRAMES;
    for (i = 0; i < frames; i++) {
        const uint64_t want = pos + i + 1;
        const size_t   s    = (size_t)((pos + i) & EMU_HAL_RING_MASK);
        const float*   d    = &g->data[s * EMU_HAL_MAX_CH];
        float*         o    = &dst[(size_t)i * channels];
        if (atomic_load_explicit(&g->tag[s], memory_order_acquire) != want) {
            for (c = 0; c < channels; c++) o[c] = 0.0f;
            continue;
        }
        for (c = 0; c < channels; c++) o[c] = d[c];
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&g->tag[s], memory_order_relaxed) != want) {
            for (c = 0; c < channels; c++) o[c] = 0.0f;    // rewritten under us
            continue;
        }
        ok++;
    }
    return ok;
}

// ---- the directory: which boxes have a region ---------------------------------
// hubd publishes one, so a reader can find the regions without being told.
// `seq` moves on every change; an entry's `created` is its region's, so a
// reader that mapped an older segment of the same name knows to map again.
// (When the plug-in is handed its regions over XPC this is the inventory's
// fallback and a diagnostic; the layout costs nothing to keep.)
#define EMU_HAL_DIR_NAME   "Local\\emusbk_hal_dir_v3"
#define EMU_HAL_DIR_MAX    16u

typedef struct EmuHalDirectory {
    uint64_t         magic;          // EMU_HAL_MAGIC
    uint32_t         abi;            // EMU_HAL_ABI
    uint32_t         pid;            // hubd's
    _Atomic uint64_t seq;            // bumped after every change
    _Atomic uint64_t heartbeat;      // mach time of hubd's last tick
    struct {
        _Atomic uint32_t hw_hash;    // 0 = free entry
        _Atomic uint32_t present;
        _Atomic uint64_t created;    // the region's `created`
    } box[EMU_HAL_DIR_MAX];
} EmuHalDirectory;

static inline int EmuHalDirectoryValid(const EmuHalDirectory* d) {
    return d && d->magic == EMU_HAL_MAGIC && d->abi == EMU_HAL_ABI;
}

// ---- the clock ------------------------------------------------------------------

// hubd: a new timeline. Returns its first position: a whole ring past every
// position either ring or the fill cursor has used, so no old tag can match
// a new frame. The generation is bumped and the anchors cleared under the
// clock's seqlock, so a reader never pairs a new generation with an old
// anchor.
static inline uint64_t EmuHalTimelineReset(EmuHalRegion* r) {
    uint64_t base = atomic_load_explicit(&r->capture.frontier, memory_order_relaxed);
    const uint64_t pf = atomic_load_explicit(&r->play.frontier, memory_order_relaxed);
    const uint64_t of = atomic_load_explicit(&r->out_fill_pos, memory_order_relaxed);
    const uint32_t s  = atomic_load_explicit(&r->clk_seq, memory_order_relaxed);
    if (pf > base) base = pf;
    if (of > base) base = of;
    base += EMU_HAL_RING_FRAMES;
    atomic_store_explicit(&r->clk_seq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&r->clk_count, 0, memory_order_relaxed);
    atomic_store_explicit(&r->clk_frames, base, memory_order_relaxed);
    atomic_store_explicit(&r->clk_host, 0, memory_order_relaxed);
    atomic_store_explicit(&r->clk_first_frames, base, memory_order_relaxed);
    atomic_store_explicit(&r->clk_first_host, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&r->generation, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&r->clk_seq, s + 2, memory_order_release);
    return base;
}

static inline void EmuHalClockPublish(EmuHalRegion* r, uint64_t frames, uint64_t host) {
    const uint32_t s = atomic_load_explicit(&r->clk_seq, memory_order_relaxed);
    atomic_store_explicit(&r->clk_seq, s + 1, memory_order_relaxed);      // odd: writing
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&r->clk_frames, frames, memory_order_relaxed);
    atomic_store_explicit(&r->clk_host, host, memory_order_relaxed);
    if (atomic_load_explicit(&r->clk_count, memory_order_relaxed) == 0) {
        atomic_store_explicit(&r->clk_first_frames, frames, memory_order_relaxed);
        atomic_store_explicit(&r->clk_first_host, host, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&r->clk_count, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&r->clk_seq, s + 2, memory_order_release);      // even: stable
}

// Reader: the latest anchor. Bounded: a writer that died mid-publication
// leaves the sequence odd, and the reader gives up rather than spin.
// Returns 1 with a consistent pair, 0 if none could be read.
static inline int EmuHalClockRead(const EmuHalRegion* r, uint64_t* frames, uint64_t* host,
                                  uint64_t* count) {
    int tries;
    for (tries = 0; tries < 8; tries++) {
        const uint32_t s1 = atomic_load_explicit(&r->clk_seq, memory_order_acquire);
        uint64_t f, h, n;
        if (s1 & 1u) continue;
        f = atomic_load_explicit(&r->clk_frames, memory_order_relaxed);
        h = atomic_load_explicit(&r->clk_host, memory_order_relaxed);
        n = atomic_load_explicit(&r->clk_count, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&r->clk_seq, memory_order_relaxed) != s1) continue;
        if (n == 0) return 0;
        *frames = f; *host = h;
        if (count) *count = n;
        return 1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif // EMUSBK_HAL_REGION_H
