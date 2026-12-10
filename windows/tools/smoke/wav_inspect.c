// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// wav_inspect.c — quick analyzer for the recorded WAV: prints min/max/mean
// per channel under several stride/byte-order interpretations so we can
// figure out the actual format on the wire.

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static int32_t s24_le(const unsigned char* p) {
    int32_t v = (int32_t)p[0] | ((int32_t)p[1] << 8) | ((int32_t)p[2] << 16);
    if (v & 0x800000) v |= 0xFF000000;
    return v;
}
static int32_t s24_be(const unsigned char* p) {
    int32_t v = (int32_t)p[2] | ((int32_t)p[1] << 8) | ((int32_t)p[0] << 16);
    if (v & 0x800000) v |= 0xFF000000;
    return v;
}
static int16_t s16_le(const unsigned char* p) {
    return (int16_t)((unsigned)p[0] | ((unsigned)p[1] << 8));
}

static void stats(const char* label, int32_t* vals, size_t n) {
    int32_t mn = vals[0], mx = vals[0];
    long long sum = 0, abs_sum = 0;
    for (size_t i = 0; i < n; i++) {
        if (vals[i] < mn) mn = vals[i];
        if (vals[i] > mx) mx = vals[i];
        sum     += vals[i];
        abs_sum += (vals[i] < 0) ? -vals[i] : vals[i];
    }
    printf("  %s: n=%zu min=%d max=%d mean=%.0f mean|abs|=%.0f\n",
           label, n, mn, mx, (double)sum / n, (double)abs_sum / n);
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s file.wav\n", argv[0]); return 1; }
    FILE* fp = fopen(argv[1], "rb");
    if (!fp) { perror("fopen"); return 1; }

    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 44) {
        fprintf(stderr, "not a WAV (size %ld <= 44-byte header)\n", sz);
        fclose(fp);
        return 1;
    }

    unsigned char* buf = (unsigned char*)malloc((size_t)sz);
    if (!buf) { fprintf(stderr, "out of memory\n"); fclose(fp); return 1; }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        fprintf(stderr, "short read: %zu of %ld bytes\n", got, sz);
        free(buf);
        return 1;
    }

    // Skip 44-byte RIFF/WAVE/fmt/data header.
    unsigned char* d  = buf + 44;
    long           dz = sz - 44;
    printf("file=%s size=%ld audio_bytes=%ld\n", argv[1], sz, dz);

    // Sample a range from 1MB into the audio (well past startup zeros).
    long start = 1024 * 1024;
    long n     = 4096;       // # frames to inspect
    if (start + n * 12 > dz) { fprintf(stderr, "file too short\n"); return 1; }

    // Interpretation A: 6-byte stride, 2 channels of 24-bit LE.
    {
        printf("\n[A] stride=6, 2ch 24-bit LE (current code's assumption)\n");
        int32_t* c1 = (int32_t*)malloc(n * sizeof(int32_t));
        int32_t* c2 = (int32_t*)malloc(n * sizeof(int32_t));
        if (!c1 || !c2) { free(c1); free(c2); free(buf); return 1; }
        for (long i = 0; i < n; i++) {
            c1[i] = s24_le(d + start + i * 6 + 0);
            c2[i] = s24_le(d + start + i * 6 + 3);
        }
        stats("ch1", c1, n);
        stats("ch2", c2, n);
        free(c1); free(c2);
    }
    // Interpretation B: 6-byte stride, 2 channels of 24-bit BE.
    {
        printf("\n[B] stride=6, 2ch 24-bit BE\n");
        int32_t* c1 = (int32_t*)malloc(n * sizeof(int32_t));
        int32_t* c2 = (int32_t*)malloc(n * sizeof(int32_t));
        if (!c1 || !c2) { free(c1); free(c2); free(buf); return 1; }
        for (long i = 0; i < n; i++) {
            c1[i] = s24_be(d + start + i * 6 + 0);
            c2[i] = s24_be(d + start + i * 6 + 3);
        }
        stats("ch1", c1, n);
        stats("ch2", c2, n);
        free(c1); free(c2);
    }
    // Interpretation C: 8-byte stride, 2 channels of 32-bit LE (24-bit MSB-justified).
    {
        printf("\n[C] stride=8, 2ch 32-bit LE container, top-24-bit data\n");
        int32_t* c1 = (int32_t*)malloc(n * sizeof(int32_t));
        int32_t* c2 = (int32_t*)malloc(n * sizeof(int32_t));
        if (!c1 || !c2) { free(c1); free(c2); free(buf); return 1; }
        for (long i = 0; i < n; i++) {
            int32_t v1 = (int32_t)d[start + i*8 + 0] | ((int32_t)d[start + i*8 + 1] << 8) |
                         ((int32_t)d[start + i*8 + 2] << 16) | ((int32_t)d[start + i*8 + 3] << 24);
            int32_t v2 = (int32_t)d[start + i*8 + 4] | ((int32_t)d[start + i*8 + 5] << 8) |
                         ((int32_t)d[start + i*8 + 6] << 16) | ((int32_t)d[start + i*8 + 7] << 24);
            c1[i] = v1 >> 8;
            c2[i] = v2 >> 8;
        }
        stats("ch1", c1, n);
        stats("ch2", c2, n);
        free(c1); free(c2);
    }
    // Interpretation D: 4-byte stride, 2 channels of 16-bit LE.
    {
        printf("\n[D] stride=4, 2ch 16-bit LE\n");
        int32_t* c1 = (int32_t*)malloc(n * sizeof(int32_t));
        int32_t* c2 = (int32_t*)malloc(n * sizeof(int32_t));
        if (!c1 || !c2) { free(c1); free(c2); free(buf); return 1; }
        for (long i = 0; i < n; i++) {
            c1[i] = s16_le(d + start + i*4 + 0);
            c2[i] = s16_le(d + start + i*4 + 2);
        }
        stats("ch1", c1, n);
        stats("ch2", c2, n);
        free(c1); free(c2);
    }

    // Interpretation E: 6-byte stride, 3 channels of 16-bit LE.
    {
        printf("\n[E] stride=6, 3ch 16-bit LE\n");
        int32_t* c1 = (int32_t*)malloc(n * sizeof(int32_t));
        int32_t* c2 = (int32_t*)malloc(n * sizeof(int32_t));
        int32_t* c3 = (int32_t*)malloc(n * sizeof(int32_t));
        if (!c3) { free(c1); free(c2); free(buf); return 1; }
        for (long i = 0; i < n; i++) {
            c1[i] = s16_le(d + start + i*6 + 0);
            c2[i] = s16_le(d + start + i*6 + 2);
            c3[i] = s16_le(d + start + i*6 + 4);
        }
        stats("ch1", c1, n);
        stats("ch2", c2, n);
        stats("ch3", c3, n);
        free(c1); free(c2); free(c3);
    }
    // Look at consecutive 6-byte frames and see if any byte position is
    // suspiciously constant (would suggest header bytes / wrong stride).
    {
        printf("\nByte-position constancy check (stride=6, 4096 frames at offset 1MB):\n");
        for (int b = 0; b < 6; b++) {
            int hist[256] = {0};
            for (long i = 0; i < n; i++) hist[d[start + i*6 + b]]++;
            int mx = 0, mxi = 0;
            for (int v = 0; v < 256; v++) if (hist[v] > mx) { mx = hist[v]; mxi = v; }
            printf("  byte[%d]: most-common=0x%02x (%d/%ld = %.1f%%)\n",
                   b, mxi, mx, n, 100.0 * mx / n);
        }
    }

    // Find where audio actually starts (first non-zero byte after header).
    long first = 0;
    for (long i = 0; i < dz; i++) if (d[i] != 0) { first = i; break; }
    printf("\nFirst non-zero audio byte at offset %ld in audio data (=byte %ld in file)\n",
           first, first + 44);

    // Dump 32 bytes starting at first non-zero — see startup transient.
    printf("First non-zero region (32 bytes):");
    for (long i = first; i < first + 32 && i < dz; i++) printf(" %02x", d[i]);
    printf("\n");

    // Sample windows at 1s, 5s, 10s, 20s.
    long step = 48000 * 6;   // 1 sec at 48k stride 6
    for (int sec = 1; sec <= 25; sec += 5) {
        long pos = sec * step;
        if (pos + n*6 > dz) break;
        // Compute mean|abs| under interpretation A (24-bit LE 2ch).
        long long sa1 = 0, sa2 = 0;
        for (long i = 0; i < n; i++) {
            int32_t v1 = s24_le(d + pos + i*6 + 0);
            int32_t v2 = s24_le(d + pos + i*6 + 3);
            sa1 += v1 < 0 ? -v1 : v1;
            sa2 += v2 < 0 ? -v2 : v2;
        }
        printf("  t=%2ds : ch1 |abs|=%-9lld  ch2 |abs|=%lld\n",
               sec, sa1/n, sa2/n);
    }

    // Sequential ch2 samples — see if it's smooth audio or jagged garbage.
    // Dump 64 consecutive samples from t=6s.
    {
        printf("\n64 consecutive ch2 (R) 24-bit LE samples starting at t=6s:\n  ");
        long pos = 6 * step;
        int  cnt = (pos + 64 * 6 <= dz) ? 64 : 0;
        for (int i = 0; i < cnt; i++) {
            int32_t v = s24_le(d + pos + i*6 + 3);
            printf("%6d ", v);
            if ((i+1) % 8 == 0) printf("\n  ");
        }
        printf("\n");
    }
    // Same for ch1 — should be near-DC if user's "L silent" is right.
    {
        printf("\n64 consecutive ch1 (L) 24-bit LE samples starting at t=6s:\n  ");
        long pos = 6 * step;
        int  cnt = (pos + 64 * 6 <= dz) ? 64 : 0;
        for (int i = 0; i < cnt; i++) {
            int32_t v = s24_le(d + pos + i*6 + 0);
            printf("%6d ", v);
            if ((i+1) % 8 == 0) printf("\n  ");
        }
        printf("\n");
    }

    free(buf);
    return 0;
}
