// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hal_box.h - one box's side of the HAL region (macos/shared/
// emusbk_hal_region.h), for emusbk_hubd.c.
//
// The daemon's own engines are the box's Core Audio device: its capture
// callback writes every frame into the region at its timeline position and
// publishes the clock; its playback callback fills each USB packet from the
// region at the position that packet will play at. This unit is that
// arithmetic; emusbk_hubd.c owns the engines and calls in from their
// threads (In* from the capture thread, Out* from the playback thread,
// the rest from the main queue).

#ifndef EMUSBK_HUBD_HAL_BOX_H
#define EMUSBK_HUBD_HAL_BOX_H

#include "../../engine/emusbk_os.h"
#include "../shared/emusbk_hal_region.h"

#ifdef __cplusplus
extern "C" {
#endif

// The most frames one packet callback carries (192 kHz at 0.5 ms is 96;
// 1 ms at 96 kHz is 96 too); the scratch buffers are sized for far more.
#define HAL_BOX_MAX_PACKET_FRAMES 1024

typedef struct HalBox {
    EmuShm        map;
    EmuHalRegion* r;                 // NULL: no region (creation failed)
    wchar_t       path[256];         // the box's interface path, for the stamp lookup
    int           rate_hz;

    // ---- capture (the capture thread)
    int                in_channels;
    uint64_t           in_pos;        // the next timeline position
    unsigned long long in_stamp_seq;  // the transport's request count last seen
    uint64_t           in_stamp;      // the stamp of the request being delivered
    uint64_t           in_win_frames;   // the settle check's window start (position, host)
    uint64_t           in_win_host;
    int                in_win_good;     // consecutive windows at the nominal rate
    float              in_scratch[HAL_BOX_MAX_PACKET_FRAMES * EMU_HAL_MAX_CH];

    // ---- playback (the playback thread)
    int                out_channels;
    uint32_t           out_lead;      // frames ahead of "now" a filled frame plays
    uint64_t           out_filled;    // frames filled since this engine started
    int64_t            out_offset;    // timeline position = out_filled + out_offset
    int                out_placed;    // the offset is known
    uint64_t           out_generation;  // the timeline the offset was taken on
    uint64_t           out_start_ticks; // when this engine started (mach)
    float              out_scratch[HAL_BOX_MAX_PACKET_FRAMES * EMU_HAL_MAX_CH];

    // ---- the direct route (vdev.c): while set, the packets are filled from
    //      ANOTHER region's play ring - a virtual's, whose timeline is this
    //      box's plus out_src_delta - and that region's fill position and
    //      counters move instead of this one's. The box's own Core Audio
    //      device has yielded its playback to the virtual.
    _Atomic(EmuHalRegion*) out_src;
    _Atomic int64_t        out_src_delta;
    _Atomic int            out_src_busy;   // a packet is reading out_src
} HalBox;

// Main queue. Create the box's region (or reuse one this process made);
// 1 on success. Close leaves the segment to readers that mapped it.
// `kind`: EMU_HAL_KIND_BOX, or EMU_HAL_KIND_VIRTUAL for a virtual endpoint
// (vdev.c; `path` empty - it has no box).
int  HalBoxOpen(HalBox* h, uint32_t kind, uint32_t hw_hash, const char* name, const wchar_t* uid,
                const wchar_t* path);
void HalBoxClose(HalBox* h);
void HalBoxHeartbeat(HalBox* h);

// Before the capture engine's thread starts / after it has been joined.
// Start begins a new timeline (EmuHalTimelineReset).
void HalBoxInStart(HalBox* h, int rate_hz, int channels);
void HalBoxInStop(HalBox* h);
// The capture thread: one packet of 24-bit wire frames.
void HalBoxInPacket(HalBox* h, const unsigned char* wire, unsigned int frames);

// Before the playback engine's thread starts / after it has been joined.
// `lead_frames`: how far ahead of the timeline's "now" the frame being
// filled will play (the box's USB pipeline).
void HalBoxOutStart(HalBox* h, int rate_hz, int channels, uint32_t lead_frames);
void HalBoxOutStop(HalBox* h);
// The playback thread: fill one packet (`bytes` of 24-bit wire frames).
void HalBoxOutPacket(HalBox* h, unsigned char* wire, unsigned long bytes, unsigned int frames);
// Main queue. Fill the packets from `src`'s play ring at this box's position
// + `delta` (a direct route), or from this box's own again (src NULL - which
// returns only once no packet still reads the old one, so the caller may
// then let it go).
void HalBoxRedirect(HalBox* h, EmuHalRegion* src, int64_t delta);

// ---- the directory (EmuHalDirectory): which boxes have a region ------------
// Main queue only. Open once at start; Set when a box's region appears or
// goes (present 0); Heartbeat from the tick.
int  HalDirOpen(void);
void HalDirSet(const HalBox* h, uint32_t hw_hash, int present);
void HalDirHeartbeat(void);
void HalDirClose(void);

#ifdef __cplusplus
}
#endif
#endif
