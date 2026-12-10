// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netrecv.h — the Netplay's receiver core: the cushion
// between the network and the device, and the servo that holds it.
//
// The sender plays on the hub's bus clock; the device here has its own
// crystal. The two drift apart, always. This core absorbs it the way the
// hub's destinations do: a variable-ratio resampler (hub/
// emusbk_resampler.h) trimmed by the hub's PI law (hub/emusbk_servo.h)
// on the total backlog - the frames received and not yet played,
// wherever they sit. No new control law.
//
//   network thread  EmuNetRecvWrite   packets in (one writer)
//   device thread   EmuNetRecvRead    frames out at the device's pace
//
// The ring between them is single-producer single-consumer: each side
// moves only its own cursor. Stereo only, as the mixer bus is.
#ifndef EMUSBK_NETRECV_H
#define EMUSBK_NETRECV_H

#include "emusbk_net_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EmuNetRecv EmuNetRecv;

typedef struct {
    unsigned  state;            // EMUNET_ST_BUFFERING / _PLAYING
    EmuNetU32 underruns;        // the cushion ran dry: silence, re-buffer
    EmuNetU32 overruns;         // packets dropped: the ring was full
    EmuNetU32 skips;            // backlog far over the cushion: cut back
    EmuNetU32 backlog_frames;   // the smoothed total the servo holds
    EmuNetU32 target_frames;    // what it holds it to (0 until latched)
    EmuNetI32 servo_ppm;
    int       saturated;        // the trim sits on its rail
} EmuNetRecvStats;

// `rate`: the stream's rate. `fpp`: frames per packet. `cushion_frames`:
// the network cushion, the jitter the Player rides out. NULL on failure.
EmuNetRecv* EmuNetRecvOpen(EmuNetU32 rate, unsigned fpp, unsigned cushion_frames);
void        EmuNetRecvClose(EmuNetRecv* r);

// PACED: the frames are played as they came - no servo, no converter,
// bit-exact - because the clocks are matched elsewhere: the sender follows
// this device (the Player's output, EMUNET_OPEN_PACED), or the reader
// follows the sender (the hub's input, EmuNetRecvLevel). The backlog is
// still measured and published. Set right after open, before the first read.
void        EmuNetRecvSetPaced(EmuNetRecv* r, int on);

// Network side. `fill_frames` of silence go first (lost packets, from
// EmuRtpSeqCheck), then `frames` stereo frames, int32 left-justified.
void EmuNetRecvWrite(EmuNetRecv* r, const EmuNetI32* stereo, unsigned frames,
                     EmuNetU32 fill_frames, unsigned long long now_ns);

// Device side: `frames` stereo frames into `out` (int32-magnitude
// doubles, the resampler's own scale; silence while buffering).
// `device_backlog` is what the device holds that it has not played yet,
// in frames, measured continuously (not in whole device periods: the
// servo cannot see inside a step, hub/emusbk_servo.h).
void EmuNetRecvRead(EmuNetRecv* r, double* out, unsigned frames,
                    double device_backlog, unsigned long long now_ns);

// Device side, PACED: the smoothed backlog and the target it latched, unrounded
// (a whole-frame reading would blind a servo on them), for a caller that
// follows the sender's clock itself. 1 = playing with a target; 0 = buffering
// or still warming up, hold what you have.
int  EmuNetRecvLevel(EmuNetRecv* r, double* backlog, double* target);

// Any thread. A snapshot; fields may be a read apart.
void EmuNetRecvGetStats(EmuNetRecv* r, EmuNetRecvStats* s);

#ifdef __cplusplus
}
#endif
#endif /* EMUSBK_NETRECV_H */
