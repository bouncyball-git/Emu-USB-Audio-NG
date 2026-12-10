// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_rtp.h — RTP packets for the Vaux (docs/vaux-plan.md):
// the header, PCM packing, the frames-per-packet rule, and the
// receiver's sequence tracker. Plain C, no platform code.
#ifndef EMUSBK_RTP_H
#define EMUSBK_RTP_H

#include "emusbk_net_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int              pt;
    int              marker;
    EmuNetU16        seq;
    EmuNetU32        ts;            // sample frames
    EmuNetU32        ssrc;
    const EmuNetU8*  payload;
    int              payload_bytes;
} EmuRtpPacket;

// Frames per packet: EMUNET_PACKET_MS of audio, capped so the samples
// fit `audio_max` bytes (EMUNET_AUDIO_MAX_STD or _JUMBO). At least 1.
// 44.1 kHz gives 44 frames, so packets are a little under a millisecond.
int  EmuRtpFramesPerPacket(unsigned rate, unsigned channels,
                           unsigned bytes_per_sample, unsigned audio_max);

// Writes the 12-byte header; returns EMUNET_RTP_HDR_BYTES.
int  EmuRtpWriteHeader(EmuNetU8* out, int pt, int marker, EmuNetU16 seq,
                       EmuNetU32 ts, EmuNetU32 ssrc);

// 0 = a version-2 packet, with `pkt` filled (CSRCs, an extension and
// padding are stepped over), -1 = not RTP.
int  EmuRtpParse(const EmuNetU8* buf, int len, EmuRtpPacket* pkt);

// Samples are int32, LEFT-justified (full scale = the int32 range), the
// hub's own format. Pack keeps the top 24 or 16 bits big-endian; L16
// rounds to nearest and saturates. Unpack is the inverse.
void EmuRtpPack(const EmuNetI32* src, int samples, int bytes_per_sample,
                EmuNetU8* out);
void EmuRtpUnpack(const EmuNetU8* in, int samples, int bytes_per_sample,
                  EmuNetI32* dst);

// The receiver's view of the sequence. A gap of up to this many packets
// is played as silence of the lost length, so the timeline stays whole;
// a longer gap is a new start (the sender stalled or restarted), and is
// not filled - the cushion re-buffers instead.
#define EMUNET_GAP_FILL_MAX_PACKETS 64

typedef struct {
    int       started;
    EmuNetU16 next_seq;
    EmuNetU32 next_ts;
    EmuNetU32 received;
    EmuNetU32 lost;         // packets that never arrived
    EmuNetU32 late;         // arrived after a later one: dropped
    EmuNetU32 restarts;     // gaps too long to fill
} EmuRtpSeq;

void EmuRtpSeqReset(EmuRtpSeq* s);

// Feed one packet's seq / ts and its frame count. Returns -1 to DROP it
// (late or a duplicate), else 0 to play it - with `*fill_frames` set to
// the silence to play BEFORE it (lost packets), 0 normally.
int  EmuRtpSeqCheck(EmuRtpSeq* s, EmuNetU16 seq, EmuNetU32 ts,
                    int frames, EmuNetU32* fill_frames);

#ifdef __cplusplus
}
#endif
#endif /* EMUSBK_RTP_H */
