// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hal_box.c - one box's side of the HAL region; see hal_box.h and
// macos/shared/emusbk_hal_region.h.
//
// THE CLOCK comes from the capture stream. Each capture request's packets
// reach the callback after the transport reaped it, and the transport keeps
// that request's hardware completion time (EmuIokitLastStamp: the
// frTimeStamp of its last frame). When the count of reaped requests moves,
// every frame of the previous request has been delivered, so the timeline
// position at that moment IS the end of that request, and its stamp is
// when its last frame reached the host: one anchor (position, stamp). One
// request late, by construction, which costs nothing - a reader extrapolates.
//
// THE PLAYBACK PLACEMENT. The engine fills a packet when it resubmits a
// request, `UrbsInFlight` requests ahead of the one on the wire, so the frame
// being filled plays about that far after "now". The timeline's "now" is
// the latest anchor extrapolated on the host clock; the fill position is
// "now" plus the pipeline lead, fixed once as an offset from the frames
// filled. The OUT stream is paced by the box's feedback endpoint - the
// same crystal the capture stream counts - so the offset holds for the
// engine's life; a new timeline (capture restarted) or a new engine places
// again. Until placed, the packets are silence (counted, out_unplaced).
// The lead is an estimate to within a packet; the round trip a loopback
// cable measures is what calibrates it (docs/macos-plan.md, step 2).

#include "hal_box.h"
#include "../transport/emusbk_transport_iokit.h"

#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define IN_PIPE 0x82u

// Anchors needed before playback is placed, and how long a new playback
// engine runs first (its first requests go out at the chain's start lead,
// not the steady pipeline lead).
#define PLACE_MIN_ANCHORS 20u
#define PLACE_SETTLE_MS   50u

// The settle check (EmuHalRegion.in_settled): consecutive windows of this
// length whose frames are within SETTLE_TOL of nominal x hardware time. A
// phase ramp runs ~40 frames per 200 ms over nominal, steady state about one.
#define SETTLE_WINDOW_MS  200u
#define SETTLE_TOL_FRAMES 3.0
#define SETTLE_WINDOWS    2

static mach_timebase_info_data_t g_tb;

static uint64_t TicksToNs(uint64_t t) {
    if (g_tb.denom == 0) mach_timebase_info(&g_tb);
    return t * g_tb.numer / g_tb.denom;
}

int HalBoxOpen(HalBox* h, uint32_t kind, uint32_t hw_hash, const char* name, const wchar_t* uid,
               const wchar_t* path) {
    char nm[80], uid_a[128];
    memset(h, 0, sizeof(*h));
    EmuHalRegionNameA(hw_hash, nm, sizeof(nm));
    if (!EmuShmCreate(&h->map, nm, sizeof(EmuHalRegion), NULL)) return 0;
    h->r = (EmuHalRegion*)EmuShmMap(&h->map, sizeof(EmuHalRegion), 1);
    if (!h->r) { EmuShmClose(&h->map); return 0; }
    EmuWideToUtf8(uid, uid_a, sizeof(uid_a));
    EmuHalRegionInit(h->r, kind, hw_hash, (uint32_t)EmuProcessId(), name, uid_a);
    wcsncpy(h->path, path, sizeof(h->path) / sizeof(h->path[0]) - 1);
    HalBoxHeartbeat(h);
    return 1;
}

void HalBoxClose(HalBox* h) {
    if (!h->r) return;
    atomic_store(&h->r->in_live, 0);
    atomic_store(&h->r->out_live, 0);
    atomic_store(&h->r->rate_hz, 0);
    atomic_store(&h->r->heartbeat, 0);      // gone, at once - not after the stale timeout
    EmuShmClose(&h->map);                   // unlinks it; a reader's mapping stays valid
    h->r = NULL;
}

void HalBoxHeartbeat(HalBox* h) {
    if (h->r) atomic_store_explicit(&h->r->heartbeat, mach_absolute_time(), memory_order_relaxed);
}

// =====================================================================
// Capture
// =====================================================================

void HalBoxInStart(HalBox* h, int rate_hz, int channels) {
    unsigned long long ts = 0, seq = 0;
    if (!h->r) return;
    h->rate_hz     = rate_hz;
    h->in_channels = channels;
    h->in_pos      = EmuHalTimelineReset(h->r);
    // A request reaped before now is not this engine's: start counting from
    // the transport's present count, so the first anchor is a fresh one.
    EmuIokitLastStamp(h->path, IN_PIPE, &ts, &seq);
    h->in_stamp_seq = seq;
    h->in_stamp     = 0;
    h->in_win_host  = 0;
    h->in_win_good  = 0;
    atomic_store(&h->r->in_settled, 0);
    atomic_store(&h->r->rate_hz, (uint32_t)rate_hz);
    atomic_store(&h->r->in_channels, (uint32_t)channels);
    atomic_store(&h->r->in_live, 1);
}

void HalBoxInStop(HalBox* h) {
    if (!h->r) return;
    atomic_store(&h->r->in_live, 0);
}

void HalBoxInPacket(HalBox* h, const unsigned char* wire, unsigned int frames) {
    unsigned long long ts = 0, seq = 0;
    const int ch = h->in_channels > 0 ? h->in_channels : 2;
    unsigned int i, n;
    if (!h->r) return;

    // A new request's packets: the previous one is complete, so the position
    // now is its end, and its stamp is when its last frame arrived.
    if (EmuIokitLastStamp(h->path, IN_PIPE, &ts, &seq) && seq != h->in_stamp_seq) {
        if (h->in_stamp) {
            EmuHalClockPublish(h->r, h->in_pos, h->in_stamp);
            // Settled yet? Frames against nominal over each window.
            if (!atomic_load_explicit(&h->r->in_settled, memory_order_relaxed)) {
                if (!h->in_win_host) {
                    h->in_win_frames = h->in_pos; h->in_win_host = h->in_stamp;
                } else if (TicksToNs(h->in_stamp - h->in_win_host) >= SETTLE_WINDOW_MS * 1000000ull) {
                    const double dt = (double)TicksToNs(h->in_stamp - h->in_win_host) / 1e9;
                    const double ex = (double)(h->in_pos - h->in_win_frames) - (double)h->rate_hz * dt;
                    h->in_win_good = (ex <= SETTLE_TOL_FRAMES && ex >= -SETTLE_TOL_FRAMES) ? h->in_win_good + 1 : 0;
                    if (h->in_win_good >= SETTLE_WINDOWS)
                        atomic_store_explicit(&h->r->in_settled, 1, memory_order_relaxed);
                    h->in_win_frames = h->in_pos; h->in_win_host = h->in_stamp;
                }
            }
        }
        if (h->in_stamp_seq && seq > h->in_stamp_seq + 1)
            atomic_fetch_add_explicit(&h->r->in_gaps, seq - h->in_stamp_seq - 1, memory_order_relaxed);
        h->in_stamp     = ts;
        h->in_stamp_seq = seq;
    }

    // 24-bit little-endian wire frames to Float32, in chunks the scratch holds.
    for (i = 0; i < frames; i += n) {
        n = frames - i;
        if (n > HAL_BOX_MAX_PACKET_FRAMES) n = HAL_BOX_MAX_PACKET_FRAMES;
        {
            const unsigned char* p = wire + (size_t)i * (size_t)ch * 3;
            unsigned int k;
            for (k = 0; k < n * (unsigned)ch; k++, p += 3) {
                const int v = (int)p[0] | ((int)p[1] << 8) | ((int)(signed char)p[2] << 16);
                h->in_scratch[k] = (float)v * (1.0f / 8388608.0f);
            }
        }
        EmuHalRingWrite(&h->r->capture, h->in_pos, h->in_scratch, n, (uint32_t)ch);
        h->in_pos += n;
    }
    atomic_fetch_add_explicit(&h->r->in_frames, frames, memory_order_relaxed);
}

// =====================================================================
// Playback
// =====================================================================

void HalBoxOutStart(HalBox* h, int rate_hz, int channels, uint32_t lead_frames) {
    if (!h->r) return;
    h->rate_hz         = rate_hz;
    h->out_channels    = channels;
    h->out_lead        = lead_frames;
    h->out_filled      = 0;
    h->out_placed      = 0;
    h->out_start_ticks = mach_absolute_time();
    atomic_store(&h->r->out_channels, (uint32_t)channels);
    atomic_store(&h->r->out_lead_frames, lead_frames);
    atomic_store(&h->r->out_live, 1);
}

void HalBoxOutStop(HalBox* h) {
    if (!h->r) return;
    atomic_store(&h->r->out_live, 0);
    h->out_placed = 0;
}

// Where does the frame being filled now belong on the timeline? 1 = placed.
static int Place(HalBox* h) {
    uint64_t f = 0, host = 0, count = 0, now, dt_ns;
    if (!atomic_load_explicit(&h->r->in_live, memory_order_relaxed)) return 0;
    // Not on a timeline that is still ramping: an offset taken there drifts
    // by the ramp's extra frames against the feedback-paced output (measured:
    // thousands of late frames after a restart).
    if (!atomic_load_explicit(&h->r->in_settled, memory_order_relaxed)) return 0;
    if (TicksToNs(mach_absolute_time() - h->out_start_ticks) < PLACE_SETTLE_MS * 1000000ull) return 0;
    if (!EmuHalClockRead(h->r, &f, &host, &count) || count < PLACE_MIN_ANCHORS) return 0;
    now   = mach_absolute_time();
    dt_ns = now > host ? TicksToNs(now - host) : 0;
    {
        const uint64_t s_now = f + (uint64_t)((double)dt_ns * (double)h->rate_hz / 1e9 + 0.5);
        h->out_offset     = (int64_t)(s_now + h->out_lead) - (int64_t)h->out_filled;
        h->out_generation = atomic_load_explicit(&h->r->generation, memory_order_relaxed);
        h->out_placed     = 1;
    }
    return 1;
}

void HalBoxRedirect(HalBox* h, EmuHalRegion* src, int64_t delta) {
    int i;
    if (src) {
        atomic_store(&h->out_src_delta, delta);           // before the pointer: a reader that sees it sees this
        atomic_store(&h->out_src, src);
        return;
    }
    atomic_store(&h->out_src, NULL);
    // A packet that loaded the old pointer still reads through it: wait it
    // out (one packet is microseconds; 100 ms is far past any).
    for (i = 0; i < 200 && atomic_load(&h->out_src_busy); i++) usleep(500);
}

static void OutPacketFill(HalBox* h, unsigned char* wire, unsigned int frames) {
    const int ch = h->out_channels > 0 ? h->out_channels : 2;
    EmuHalRegion* const src = atomic_load(&h->out_src);
    EmuHalRegion* const rd  = src ? src : h->r;           // whose play ring and counters
    const int64_t delta     = src ? atomic_load(&h->out_src_delta) : 0;
    unsigned int i, n;
    if (h->out_placed && atomic_load_explicit(&h->r->generation, memory_order_relaxed) != h->out_generation)
        h->out_placed = 0;                                 // a new timeline: place again
    if (!h->out_placed && !Place(h)) {
        h->out_filled += frames;
        atomic_fetch_add_explicit(&rd->out_unplaced, frames, memory_order_relaxed);
        return;
    }
    for (i = 0; i < frames; i += n) {
        const uint64_t pos = (uint64_t)((int64_t)h->out_filled + h->out_offset + delta);
        uint32_t ok;
        n = frames - i;
        if (n > HAL_BOX_MAX_PACKET_FRAMES) n = HAL_BOX_MAX_PACKET_FRAMES;
        ok = EmuHalRingRead(&rd->play, pos, h->out_scratch, n, (uint32_t)ch);
        if (ok) {
            unsigned char* p = wire + (size_t)i * (size_t)ch * 3;
            unsigned int k;
            for (k = 0; k < n * (unsigned)ch; k++, p += 3) {
                float x = h->out_scratch[k];
                int v;
                if (x > 1.0f) x = 1.0f; else if (x < -1.0f) x = -1.0f;
                v = (int)lrintf(x * 8388607.0f);
                p[0] = (unsigned char)(v & 0xFF);
                p[1] = (unsigned char)((v >> 8) & 0xFF);
                p[2] = (unsigned char)((v >> 16) & 0xFF);
            }
        }
        // A virtual's ring (a direct route) counts a gap only where its client
        // has written PAST these frames: before its first write, or with no
        // client at all, the route plays silence and nothing is missing.
        if (ok < n && (!src || atomic_load_explicit(&rd->play.frontier, memory_order_relaxed) >= pos + n))
            atomic_fetch_add_explicit(&rd->out_missing, n - ok, memory_order_relaxed);
        atomic_fetch_add_explicit(&rd->out_frames, n, memory_order_relaxed);
        h->out_filled += n;
        atomic_store_explicit(&rd->out_fill_pos, pos + n, memory_order_relaxed);
    }
}

void HalBoxOutPacket(HalBox* h, unsigned char* wire, unsigned long bytes, unsigned int frames) {
    memset(wire, 0, bytes);
    if (!h->r) return;
    atomic_store(&h->out_src_busy, 1);                    // seq_cst: HalBoxRedirect's wait sees it
    OutPacketFill(h, wire, frames);
    atomic_store(&h->out_src_busy, 0);
}

// =====================================================================
// The directory
// =====================================================================

static EmuShm           g_dir_map;
static EmuHalDirectory* g_dir;

int HalDirOpen(void) {
    if (g_dir) return 1;
    if (!EmuShmCreate(&g_dir_map, EMU_HAL_DIR_NAME, sizeof(EmuHalDirectory), NULL)) return 0;
    g_dir = (EmuHalDirectory*)EmuShmMap(&g_dir_map, sizeof(EmuHalDirectory), 1);
    if (!g_dir) { EmuShmClose(&g_dir_map); return 0; }
    memset(g_dir, 0, sizeof(*g_dir));
    g_dir->magic = EMU_HAL_MAGIC;
    g_dir->abi   = EMU_HAL_ABI;
    g_dir->pid   = (uint32_t)EmuProcessId();
    HalDirHeartbeat();
    return 1;
}

void HalDirSet(const HalBox* h, uint32_t hw_hash, int present) {
    unsigned i, slot = EMU_HAL_DIR_MAX;
    if (!g_dir || !hw_hash) return;
    for (i = 0; i < EMU_HAL_DIR_MAX; i++) {
        const uint32_t e = atomic_load(&g_dir->box[i].hw_hash);
        if (e == hw_hash) { slot = i; break; }
        if (e == 0 && slot == EMU_HAL_DIR_MAX) slot = i;
    }
    if (slot == EMU_HAL_DIR_MAX) return;                 // full: the XPC list still has it
    atomic_store(&g_dir->box[slot].created, present && h && h->r ? h->r->created : 0);
    atomic_store(&g_dir->box[slot].present, present && h && h->r ? 1u : 0u);
    // A device gone frees its entry: virtuals come and go by name (a rename
    // is a new hash), and kept entries would fill the 16 for ever.
    atomic_store(&g_dir->box[slot].hw_hash, present ? hw_hash : 0u);
    atomic_fetch_add(&g_dir->seq, 1);
}

void HalDirHeartbeat(void) {
    if (g_dir) atomic_store_explicit(&g_dir->heartbeat, mach_absolute_time(), memory_order_relaxed);
}

void HalDirClose(void) {
    if (!g_dir) return;
    atomic_store(&g_dir->heartbeat, 0);
    atomic_fetch_add(&g_dir->seq, 1);
    EmuShmClose(&g_dir_map);
    g_dir = NULL;
}
