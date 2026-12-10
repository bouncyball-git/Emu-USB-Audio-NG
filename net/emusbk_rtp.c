// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_rtp.c — see emusbk_rtp.h.
#include "emusbk_rtp.h"

int EmuRtpFramesPerPacket(unsigned rate, unsigned channels,
                          unsigned bytes_per_sample, unsigned audio_max) {
    unsigned want = rate * EMUNET_PACKET_MS / 1000u;
    unsigned frame = channels * bytes_per_sample;
    unsigned fit;
    if (frame == 0) return 1;
    fit = audio_max / frame;
    if (want > fit) want = fit;
    return want < 1 ? 1 : (int)want;
}

static void PutU16(EmuNetU8* p, EmuNetU16 v) {
    p[0] = (EmuNetU8)(v >> 8);
    p[1] = (EmuNetU8)v;
}

static void PutU32(EmuNetU8* p, EmuNetU32 v) {
    p[0] = (EmuNetU8)(v >> 24);
    p[1] = (EmuNetU8)(v >> 16);
    p[2] = (EmuNetU8)(v >> 8);
    p[3] = (EmuNetU8)v;
}

static EmuNetU32 GetU32(const EmuNetU8* p) {
    return ((EmuNetU32)p[0] << 24) | ((EmuNetU32)p[1] << 16) |
           ((EmuNetU32)p[2] << 8)  |  (EmuNetU32)p[3];
}

int EmuRtpWriteHeader(EmuNetU8* out, int pt, int marker, EmuNetU16 seq,
                      EmuNetU32 ts, EmuNetU32 ssrc) {
    out[0] = 0x80;                                   // V=2, P=0, X=0, CC=0
    out[1] = (EmuNetU8)((marker ? 0x80 : 0) | (pt & 0x7F));
    PutU16(out + 2, seq);
    PutU32(out + 4, ts);
    PutU32(out + 8, ssrc);
    return EMUNET_RTP_HDR_BYTES;
}

int EmuRtpParse(const EmuNetU8* buf, int len, EmuRtpPacket* pkt) {
    int off, cc, end;
    if (!buf || !pkt || len < EMUNET_RTP_HDR_BYTES) return -1;
    if ((buf[0] >> 6) != 2) return -1;
    cc  = buf[0] & 0x0F;
    off = EMUNET_RTP_HDR_BYTES + cc * 4;
    end = len;
    if (off > end) return -1;
    if (buf[0] & 0x10) {                             // header extension
        int words;
        if (off + 4 > end) return -1;
        words = (buf[off + 2] << 8) | buf[off + 3];
        off += 4 + words * 4;
        if (off > end) return -1;
    }
    if (buf[0] & 0x20) {                             // padding
        int pad = buf[len - 1];
        if (pad == 0 || pad > end - off) return -1;
        end -= pad;
    }
    pkt->marker        = (buf[1] >> 7) & 1;
    pkt->pt            = buf[1] & 0x7F;
    pkt->seq           = (EmuNetU16)((buf[2] << 8) | buf[3]);
    pkt->ts            = GetU32(buf + 4);
    pkt->ssrc          = GetU32(buf + 8);
    pkt->payload       = buf + off;
    pkt->payload_bytes = end - off;
    return 0;
}

void EmuRtpPack(const EmuNetI32* src, int samples, int bytes_per_sample,
                EmuNetU8* out) {
    int i;
    if (bytes_per_sample == 3) {
        for (i = 0; i < samples; i++) {
            EmuNetU32 v = (EmuNetU32)src[i];
            out[0] = (EmuNetU8)(v >> 24);
            out[1] = (EmuNetU8)(v >> 16);
            out[2] = (EmuNetU8)(v >> 8);
            out += 3;
        }
    } else {
        for (i = 0; i < samples; i++) {
            // Round to nearest: add half an L16 step, saturating at the top.
            EmuNetI32 s = src[i];
            EmuNetI32 r = s > 0x7FFF7FFF ? 0x7FFFFFFF : s + 0x8000;
            EmuNetU32 v = (EmuNetU32)r;
            out[0] = (EmuNetU8)(v >> 24);
            out[1] = (EmuNetU8)(v >> 16);
            out += 2;
        }
    }
}

void EmuRtpUnpack(const EmuNetU8* in, int samples, int bytes_per_sample,
                  EmuNetI32* dst) {
    int i;
    if (bytes_per_sample == 3) {
        for (i = 0; i < samples; i++) {
            dst[i] = (EmuNetI32)(((EmuNetU32)in[0] << 24) | ((EmuNetU32)in[1] << 16) |
                                 ((EmuNetU32)in[2] << 8));
            in += 3;
        }
    } else {
        for (i = 0; i < samples; i++) {
            dst[i] = (EmuNetI32)(((EmuNetU32)in[0] << 24) | ((EmuNetU32)in[1] << 16));
            in += 2;
        }
    }
}

void EmuRtpSeqReset(EmuRtpSeq* s) {
    s->started  = 0;
    s->next_seq = 0;
    s->next_ts  = 0;
    s->received = 0;
    s->lost     = 0;
    s->late     = 0;
    s->restarts = 0;
}

int EmuRtpSeqCheck(EmuRtpSeq* s, EmuNetU16 seq, EmuNetU32 ts,
                   int frames, EmuNetU32* fill_frames) {
    EmuNetU16 ahead;
    *fill_frames = 0;
    if (!s->started) {
        s->started = 1;
    } else {
        // Distance from the packet we expected, modulo 2^16: below half
        // the range it is ahead (packets lost), above it behind (late).
        ahead = (EmuNetU16)(seq - s->next_seq);
        if (ahead >= 0x8000u) {
            s->late++;
            return -1;
        }
        if (ahead > 0) {
            if (ahead <= EMUNET_GAP_FILL_MAX_PACKETS) {
                // The timestamps say exactly how much is missing, whatever
                // the packets' lengths were.
                // A timestamp that disagrees with the count by more than
                // twice (a sender that re-based its clock) is not trusted
                // with the length of a silence.
                EmuNetU32 gap = ts - s->next_ts;
                s->lost += ahead;
                if (gap <= (EmuNetU32)ahead * (EmuNetU32)frames * 2u) *fill_frames = gap;
                else                                                   s->restarts++;
            } else {
                s->restarts++;
            }
        }
    }
    s->received++;
    s->next_seq = (EmuNetU16)(seq + 1);
    s->next_ts  = ts + (EmuNetU32)frames;
    return 0;
}
