// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_fwupdate.c - see emusbk_fwupdate.h.

#include "emusbk_fwupdate.h"

#include <string.h>

// ---------------------------------------------------------------------
// The images we have seen flash correctly.
// ---------------------------------------------------------------------

// EMU_USB_AUDIO_2007-11-19_v8.04.pkg (UFU, 2007-11-26): flashed onto a 0404
// at 8.04 and a 0404 at 4.03 under USBPcap, both came back reporting 8.04
// built 2007-11-19 (2026-10-29).
static const EmuFwImage kImages[] = {
    {
        { 0xF1, 0x12, 0x04, 0xFF, 0x05, 0xE7, 0xCF, 0xEA, 0xB4, 0xD8, 0xC5, 0xE8, 0xB6, 0x85, 0x0E, 0x91,
          0x27, 0x61, 0xC2, 0xD7, 0xCF, 0xB1, 0x6C, 0x46, 0x62, 0x8D, 0x44, 0xE0, 0x77, 0x32, 0xF6, 0xAE },
        228336u, 8, 4, 2007, 11, 19, "EMU_USB_AUDIO_2007-11-19_v8.04.pkg"
    },
};

int EmuFwPidSupported(unsigned pid) {
    return pid == 0x3F02u || pid == 0x3F04u || pid == 0x3F0Au;
}

const EmuFwImage* EmuFwFindImage(const unsigned char* data, size_t len) {
    if (!data || len == 0) return NULL;
    unsigned char h[32];
    int hashed = 0;
    for (size_t i = 0; i < sizeof(kImages) / sizeof(kImages[0]); i++) {
        if ((size_t)kImages[i].size != len) continue;
        if (!hashed) { EmuFwSha256(data, len, h); hashed = 1; }
        if (memcmp(h, kImages[i].sha256, 32) == 0) return &kImages[i];
    }
    return NULL;
}

const EmuFwImage* EmuFwLatestImage(void) {
    const EmuFwImage* best = &kImages[0];
    for (size_t i = 1; i < sizeof(kImages) / sizeof(kImages[0]); i++) {
        const EmuFwImage* k = &kImages[i];
        if (k->year * 10000 + k->month * 100 + k->day >
            best->year * 10000 + best->month * 100 + best->day) best = k;
    }
    return best;
}

// ---------------------------------------------------------------------
// SHA-256 (FIPS 180-4)
// ---------------------------------------------------------------------

static const unsigned int kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

#define ROTR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void Sha256Block(unsigned int st[8], const unsigned char* p) {
    unsigned int w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((unsigned int)p[i * 4] << 24) | ((unsigned int)p[i * 4 + 1] << 16) |
               ((unsigned int)p[i * 4 + 2] << 8) | (unsigned int)p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        const unsigned int s0 = ROTR32(w[i - 15], 7) ^ ROTR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const unsigned int s1 = ROTR32(w[i - 2], 17) ^ ROTR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    unsigned int a = st[0], b = st[1], c = st[2], d = st[3];
    unsigned int e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        const unsigned int S1 = ROTR32(e, 6) ^ ROTR32(e, 11) ^ ROTR32(e, 25);
        const unsigned int ch = (e & f) ^ (~e & g);
        const unsigned int t1 = h + S1 + ch + kSha256K[i] + w[i];
        const unsigned int S0 = ROTR32(a, 2) ^ ROTR32(a, 13) ^ ROTR32(a, 22);
        const unsigned int mj = (a & b) ^ (a & c) ^ (b & c);
        const unsigned int t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

void EmuFwSha256(const void* data, size_t len, unsigned char out[32]) {
    unsigned int st[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    const unsigned char* p = (const unsigned char*)data;
    size_t left = len;
    while (left >= 64) {
        Sha256Block(st, p);
        p += 64;
        left -= 64;
    }
    // The tail, the 0x80 marker, zeros, and the length in BITS, big-endian.
    unsigned char tail[128];
    memset(tail, 0, sizeof(tail));
    if (left) memcpy(tail, p, left);
    tail[left] = 0x80;
    const size_t tail_len = (left < 56) ? 64 : 128;
    const unsigned long long bits = (unsigned long long)len * 8ull;
    for (int i = 0; i < 8; i++) {
        tail[tail_len - 1 - i] = (unsigned char)(bits >> (8 * i));
    }
    Sha256Block(st, tail);
    if (tail_len == 128) Sha256Block(st, tail + 64);
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (unsigned char)(st[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(st[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(st[i] >> 8);
        out[i * 4 + 3] = (unsigned char)st[i];
    }
}

// ---------------------------------------------------------------------
// The flash
// ---------------------------------------------------------------------

// Timeouts, from the captures: Start answered in ~0.1 ms, the FIRST part
// took ~0.92-0.95 s (the box erasing), later parts ~1.1 ms, a status
// ~0.15 ms, Finish 155-160 ms before the box rebooted. Generous on purpose:
// a timeout that fires while the box is still working turns a good flash
// into a half-written box.
#define FW_TMO_START_MS        2000u
#define FW_TMO_FIRST_PART_MS  10000u
#define FW_TMO_PART_MS         3000u
#define FW_TMO_STATUS_MS       3000u
#define FW_TMO_FINISH_MS       3000u

static unsigned FwU32(const unsigned char* b) {
    return (unsigned)b[0] | ((unsigned)b[1] << 8) | ((unsigned)b[2] << 16) | ((unsigned)b[3] << 24);
}

static int FwIn(EmuTransport* t, unsigned char req, unsigned short wv, unsigned short wi,
                unsigned char* buf, unsigned short len, unsigned tmo, unsigned* got) {
    EmuSetupPacket s;
    s.bmRequestType = (UCHAR)EMU_FW_RT_IN;
    s.bRequest      = (UCHAR)req;
    s.wValue        = (USHORT)wv;
    s.wIndex        = (USHORT)wi;
    s.wLength       = (USHORT)len;
    *got = 0;
    return EmuTransportControl(t, &s, buf, tmo, got);
}

int EmuFwFlash(EmuTransport* t, const unsigned char* img, unsigned len,
               EmuFwProgressFn progress, void* user, EmuFwOutcome* out) {
    EmuFwOutcome o;
    memset(&o, 0, sizeof(o));
    if (out) *out = o;
    if (!t || !img || len == 0 || len > EMU_FW_IMAGE_MAX) return EMU_FW_BAD_ARG;

    unsigned char r[8];
    unsigned got = 0;

    // START: the size goes in the setup packet itself - high half in
    // wValue, low half in wIndex - and the box answers its status and the
    // part size it wants. Nothing is written yet; a failure here leaves the
    // box exactly as it was.
    memset(r, 0xFF, sizeof(r));
    if (FwIn(t, EMU_FW_REQ_START, (unsigned short)(len >> 16), (unsigned short)(len & 0xFFFFu),
             r, 8, FW_TMO_START_MS, &got) != EMU_TR_OK || got < 8) {
        o.os_error = EmuTransportLastOsError(t);
        if (out) *out = o;
        return EMU_FW_START_FAILED;
    }
    if (FwU32(r) != 0) {
        o.box_status = FwU32(r);
        if (out) *out = o;
        return EMU_FW_START_FAILED;
    }
    unsigned part = FwU32(r + 4);
    if (part == 0) part = EMU_FW_PART_DEFAULT;      // the updater's default
    o.part_size = part;
    if (part > EMU_FW_PART_MAX) {
        // The box is in its update state but has not been sent a byte. Ask
        // it to finish, so it is not left waiting for an image.
        (void)FwIn(t, EMU_FW_REQ_FINISH, 0, 0, r, 4, FW_TMO_FINISH_MS, &got);
        if (out) *out = o;
        return EMU_FW_PART_SIZE;
    }
    o.parts_total = (len + part - 1) / part;
    if (out) *out = o;

    // THE IMAGE, in order, each part acknowledged by a status of 0 before
    // the next. A copy per part: the transport takes a non-const buffer.
    unsigned char buf[EMU_FW_PART_MAX];
    for (unsigned i = 0; i < o.parts_total; i++) {
        const unsigned off = i * part;
        const unsigned n   = (len - off < part) ? (len - off) : part;
        memcpy(buf, img + off, n);

        EmuSetupPacket s;
        s.bmRequestType = (UCHAR)EMU_FW_RT_OUT;
        s.bRequest      = (UCHAR)EMU_FW_REQ_PART;
        s.wValue        = 0;
        s.wIndex        = 0;
        s.wLength       = (USHORT)n;
        // A part counts as written when its transfer succeeded AND the
        // status that follows is 0 - exactly the updater's test. The bytes
        // the transport reports for a host-to-device transfer are not part
        // of it: nothing in this project has relied on that count.
        o.wrote_any = 1;
        if (EmuTransportControl(t, &s, buf, i == 0 ? FW_TMO_FIRST_PART_MS : FW_TMO_PART_MS,
                                &got) != EMU_TR_OK) {
            o.os_error = EmuTransportLastOsError(t);
            if (out) *out = o;
            return EMU_FW_PART_FAILED;
        }
        memset(r, 0xFF, sizeof(r));
        if (FwIn(t, EMU_FW_REQ_STATUS, 0, 0, r, 4, FW_TMO_STATUS_MS, &got) != EMU_TR_OK ||
            got < 4) {
            o.os_error = EmuTransportLastOsError(t);
            if (out) *out = o;
            return EMU_FW_PART_FAILED;
        }
        if (FwU32(r) != 0) {
            o.box_status = FwU32(r);
            if (out) *out = o;
            return EMU_FW_PART_FAILED;
        }
        o.parts_done = i + 1;
        if (out) *out = o;
        if (progress) progress(user, o.parts_done, o.parts_total);
    }

    // FINISH: the box reboots. One box answered 0 first, the other left the
    // bus before answering - so a failed transfer here is the expected
    // outcome too, and the caller judges success by the box coming back.
    memset(r, 0xFF, sizeof(r));
    o.finish_reply = (FwIn(t, EMU_FW_REQ_FINISH, 0, 0, r, 4, FW_TMO_FINISH_MS, &got) ==
                      EMU_TR_OK && got >= 4 && FwU32(r) == 0) ? 1 : 0;
    if (out) *out = o;
    return EMU_FW_OK;
}
