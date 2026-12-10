// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_wavwriter.cpp — see emusbk_wavwriter.h for the contract.

#define WIN32_LEAN_AND_MEAN
#include "../engine/emusbk_os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emusbk_wavwriter.h"

// ---------------------------------------------------------------------
// Layout constants.
//
// The header is written once at open with placeholder sizes, then
// patched at close. Every offset below is fixed so the patch is a pair
// of seeks rather than a rewrite:
//
//   0   RIFF/RF64  size  WAVE
//   12  JUNK       28                 <- becomes ds64 past 4 GB
//   48  fmt        40                 <- WAVE_FORMAT_EXTENSIBLE
//   96  data       size
//   104 samples...
// ---------------------------------------------------------------------
#define OFF_RIFF_TAG     0
#define OFF_RIFF_SIZE    4
#define OFF_JUNK_TAG     12
#define OFF_JUNK_SIZE    16
#define OFF_DS64_PAYLOAD 20      // riffSize/dataSize/sampleCount/tableLen
#define OFF_FMT_TAG      48
#define OFF_DATA_TAG     96
#define OFF_DATA_SIZE    100
#define OFF_AUDIO        104

#define DS64_PAYLOAD_BYTES 28    // 8 + 8 + 8 + 4
#define RIFF_LIMIT         0xFFFFFFF0ULL   // margin under the 32-bit wall

// Ring: 4 seconds at 192 kHz stereo is 1536000 frames; round up to a
// power of two so the mask is free. Generous on purpose — the whole
// point is that a disk hiccup costs memory, not audio.
#define RING_FRAMES  (1u << 21)          // 2097152 frames
#define RING_MASK    (RING_FRAMES - 1u)

struct EmusbkWavWriter {
    FILE*   file;
    int     rate;
    int     channels;
    EmusbkWavFormat fmt;

    float*  ring;                  // RING_FRAMES * channels floats
    volatile LONG64 wpos;          // frames, producer (audio thread)
    volatile LONG64 rpos;          // frames, consumer (writer thread)

    EmuThread thread;
    EmuEvent  wake;
    volatile LONG stop;
    volatile LONG paused;

    volatile LONG64 frames_written;
    volatile LONG64 bytes_written;
    volatile LONG64 dropped_frames;

    unsigned char* conv;           // conversion scratch, writer thread only
};

// ---------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------
static void PutU32(unsigned char* p, unsigned int v) {
    p[0] = (unsigned char)(v);        p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);  p[3] = (unsigned char)(v >> 24);
}
static void PutU16(unsigned char* p, unsigned short v) {
    p[0] = (unsigned char)(v);        p[1] = (unsigned char)(v >> 8);
}
static void PutU64(unsigned char* p, unsigned long long v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i));
}

// KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT, first 2 bytes are the format
// tag and the rest is the fixed GUID tail shared by both.
static const unsigned char kGuidTail[14] = {
    0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
    0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
};

static int WriteInitialHeader(EmusbkWavWriter* w) {
    unsigned char h[OFF_AUDIO];
    memset(h, 0, sizeof(h));

    const int bits       = (w->fmt == EMUSBK_WAV_FLOAT32) ? 32 : 24;
    const int block_align = w->channels * (bits / 8);
    const unsigned short tag =
        (w->fmt == EMUSBK_WAV_FLOAT32) ? 0x0003 : 0x0001;  // FLOAT : PCM

    memcpy(h + OFF_RIFF_TAG, "RIFF", 4);
    PutU32(h + OFF_RIFF_SIZE, 0);                 // patched at close
    memcpy(h + 8, "WAVE", 4);

    // Reserved space that becomes ds64 if the file outgrows RIFF.
    memcpy(h + OFF_JUNK_TAG, "JUNK", 4);
    PutU32(h + OFF_JUNK_SIZE, DS64_PAYLOAD_BYTES);

    memcpy(h + OFF_FMT_TAG, "fmt ", 4);
    PutU32(h + OFF_FMT_TAG + 4, 40);              // EXTENSIBLE payload
    PutU16(h + OFF_FMT_TAG + 8,  0xFFFE);         // WAVE_FORMAT_EXTENSIBLE
    PutU16(h + OFF_FMT_TAG + 10, (unsigned short)w->channels);
    PutU32(h + OFF_FMT_TAG + 12, (unsigned int)w->rate);
    PutU32(h + OFF_FMT_TAG + 16, (unsigned int)(w->rate * block_align));
    PutU16(h + OFF_FMT_TAG + 20, (unsigned short)block_align);
    PutU16(h + OFF_FMT_TAG + 22, (unsigned short)bits);
    PutU16(h + OFF_FMT_TAG + 24, 22);             // cbSize
    PutU16(h + OFF_FMT_TAG + 26, (unsigned short)bits);   // valid bits
    // Channel mask: front left + front right. Saying so beats 0, which
    // some tools read as "unknown" and then guess at.
    PutU32(h + OFF_FMT_TAG + 28, 0x3);
    PutU16(h + OFF_FMT_TAG + 32, tag);
    memcpy(h + OFF_FMT_TAG + 34, kGuidTail, sizeof(kGuidTail));

    memcpy(h + OFF_DATA_TAG, "data", 4);
    PutU32(h + OFF_DATA_SIZE, 0);                 // patched at close

    if (fwrite(h, 1, sizeof(h), w->file) != sizeof(h)) {
        return -1;
    }
    return 0;
}

static void PatchAtOffset(FILE* f, LONGLONG off, const void* p, size_t n) {
    if (EmuFileSeek(f, off) != 0) return;
    fwrite(p, 1, n, f);
}

// Finalise sizes. Under the RIFF limit this is two u32 patches and the
// JUNK stays padding; over it, the same bytes become a valid RF64 file.
static void FinaliseHeader(EmusbkWavWriter* w) {
    const unsigned long long data_bytes = (unsigned long long)w->bytes_written;
    const unsigned long long riff_bytes = data_bytes + (OFF_AUDIO - 8);
    const int bits = (w->fmt == EMUSBK_WAV_FLOAT32) ? 32 : 24;
    const unsigned long long sample_count =
        data_bytes / (unsigned long long)(w->channels * (bits / 8));

    unsigned char buf[DS64_PAYLOAD_BYTES];

    if (riff_bytes <= RIFF_LIMIT) {
        unsigned char u[4];
        PutU32(u, (unsigned int)riff_bytes);
        PatchAtOffset(w->file, OFF_RIFF_SIZE, u, 4);
        PutU32(u, (unsigned int)data_bytes);
        PatchAtOffset(w->file, OFF_DATA_SIZE, u, 4);
        return;
    }

    // RF64: the fourCC changes, the 32-bit sizes become the -1 escape,
    // and the truth moves into ds64.
    PatchAtOffset(w->file, OFF_RIFF_TAG, "RF64", 4);
    unsigned char ff[4]; PutU32(ff, 0xFFFFFFFFu);
    PatchAtOffset(w->file, OFF_RIFF_SIZE, ff, 4);
    PatchAtOffset(w->file, OFF_DATA_SIZE, ff, 4);

    PatchAtOffset(w->file, OFF_JUNK_TAG, "ds64", 4);
    PutU64(buf +  0, riff_bytes);
    PutU64(buf +  8, data_bytes);
    PutU64(buf + 16, sample_count);
    PutU32(buf + 24, 0);                 // table length: no extra chunks
    PatchAtOffset(w->file, OFF_DS64_PAYLOAD, buf, DS64_PAYLOAD_BYTES);
}

// ---------------------------------------------------------------------
// Conversion + writer thread
// ---------------------------------------------------------------------
static size_t ConvertFrames(EmusbkWavWriter* w, const float* src,
                            size_t frames, unsigned char* dst) {
    const size_t n = frames * (size_t)w->channels;
    if (w->fmt == EMUSBK_WAV_FLOAT32) {
        // Straight through, overs intact - that is the point of float.
        memcpy(dst, src, n * sizeof(float));
        return n * sizeof(float);
    }
    // 24-bit: clamp, scale, round-to-nearest. 8388608 (not 8388607) is
    // the correct scale for the negative full-scale value; the positive
    // side is caught by the clamp below, which is why both are needed.
    for (size_t i = 0; i < n; i++) {
        double v = (double)src[i] * 8388608.0;
        if (v >  8388607.0) v =  8388607.0;
        if (v < -8388608.0) v = -8388608.0;
        int s = (int)(v >= 0.0 ? v + 0.5 : v - 0.5);
        dst[i * 3 + 0] = (unsigned char)(s);
        dst[i * 3 + 1] = (unsigned char)(s >> 8);
        dst[i * 3 + 2] = (unsigned char)(s >> 16);
    }
    return n * 3;
}

static EMU_THREAD_PROC(WriterProc) {
    EmusbkWavWriter* w = (EmusbkWavWriter*)arg;
    const size_t chunk_frames = 8192;

    for (;;) {
        EmuEventWait(&w->wake, 100);

        for (;;) {
            const LONG64 wp = InterlockedCompareExchange64(&w->wpos, 0, 0);
            const LONG64 rp = w->rpos;
            LONG64 avail = wp - rp;
            if (avail <= 0) break;

            // Paused: hold position, keep the file open, write nothing.
            // Draining first would defeat the point - resume must
            // continue exactly where the audio left off.
            if (InterlockedCompareExchange(&w->paused, 0, 0)) break;

            size_t take = (size_t)(avail > (LONG64)chunk_frames
                                   ? chunk_frames : avail);
            const size_t idx = (size_t)(rp & RING_MASK);
            if (idx + take > RING_FRAMES) take = RING_FRAMES - idx;

            const float* src = w->ring + idx * (size_t)w->channels;
            const size_t bytes = ConvertFrames(w, src, take, w->conv);

            if (fwrite(w->conv, 1, bytes, w->file) != bytes) {
                // Disk full / device gone. Stop consuming; Close() will
                // still finalise what did land so the file is playable.
                InterlockedExchange(&w->stop, 1);
                break;
            }
            w->rpos = rp + (LONG64)take;
            InterlockedExchangeAdd64(&w->frames_written, (LONG64)take);
            InterlockedExchangeAdd64(&w->bytes_written, (LONG64)bytes);
        }

        if (InterlockedCompareExchange(&w->stop, 0, 0)) {
            // Final drain, unless we stopped because writing failed.
            break;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------
extern "C" EmusbkWavWriter* WavWriterOpen(const wchar_t* path, int sample_rate,
                                          int channels, EmusbkWavFormat fmt) {
    if (!path || !*path || sample_rate <= 0 || channels <= 0) return NULL;

    EmusbkWavWriter* w = (EmusbkWavWriter*)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->rate = sample_rate;
    w->channels = channels;
    w->fmt = fmt;

    w->file = EmuFileOpenW(path, L"wb");
    if (!w->file) { free(w); return NULL; }

    if (WriteInitialHeader(w) != 0) {
        fclose(w->file); free(w); return NULL;
    }

    w->ring = (float*)malloc((size_t)RING_FRAMES * channels * sizeof(float));
    w->conv = (unsigned char*)malloc(8192 * (size_t)channels * 4);
    EmuEventCreate(&w->wake, 0);                    // auto-reset
    if (!w->ring || !w->conv || !EmuEventValid(&w->wake)) {
        if (w->ring) free(w->ring);
        if (w->conv) free(w->conv);
        EmuEventClose(&w->wake);
        fclose(w->file); free(w); return NULL;
    }

    if (!EmuThreadStart(&w->thread, WriterProc, w)) {
        free(w->ring); free(w->conv); EmuEventClose(&w->wake);
        fclose(w->file); free(w); return NULL;
    }
    return w;
}

extern "C" int WavWriterPush(EmusbkWavWriter* w, const float* in, long frames) {
    if (!w || !in || frames <= 0) return 0;

    const LONG64 wp = w->wpos;
    const LONG64 rp = InterlockedCompareExchange64(&w->rpos, 0, 0);
    const LONG64 free_frames = (LONG64)RING_FRAMES - (wp - rp);
    if (free_frames < frames) {
        InterlockedExchangeAdd64(&w->dropped_frames, frames);
        EmuEventSet(&w->wake);
        return -1;
    }

    long done = 0;
    while (done < frames) {
        const size_t idx = (size_t)((wp + done) & RING_MASK);
        size_t run = RING_FRAMES - idx;
        if (run > (size_t)(frames - done)) run = (size_t)(frames - done);
        memcpy(w->ring + idx * (size_t)w->channels,
               in + (size_t)done * (size_t)w->channels,
               run * (size_t)w->channels * sizeof(float));
        done += (long)run;
    }
    InterlockedExchange64(&w->wpos, wp + frames);
    EmuEventSet(&w->wake);
    return 0;
}

extern "C" void WavWriterSetPaused(EmusbkWavWriter* w, int paused) {
    if (!w) return;
    InterlockedExchange(&w->paused, paused ? 1 : 0);
    if (!paused) EmuEventSet(&w->wake);
}

extern "C" void WavWriterClose(EmusbkWavWriter* w) {
    if (!w) return;

    // Let the writer finish what the audio thread already handed over.
    // Unpause first or the drain would never run.
    InterlockedExchange(&w->paused, 0);
    EmuEventSet(&w->wake);
    for (int spin = 0; spin < 500; spin++) {
        if (InterlockedCompareExchange64(&w->rpos, 0, 0) >=
            InterlockedCompareExchange64(&w->wpos, 0, 0)) break;
        // A writer that STOPPED ITSELF - a short write, disk full or the
        // device gone - will never catch up, and waiting for it held the
        // caller (the panel's UI thread) for the full five seconds
        // (audit H10). Nothing more will land; go and finalise what did.
        if (InterlockedCompareExchange(&w->stop, 0, 0)) break;
        EmuSleepMs(10);
    }

    InterlockedExchange(&w->stop, 1);
    EmuEventSet(&w->wake);
    if (!EmuThreadJoin(&w->thread, 5000)) {
        // Never TerminateThread: it owns the file handle and the ring.
        // Leak instead - one recording's buffers beats an AV in the DAW.
        return;
    }
    EmuThreadClose(&w->thread);

    FinaliseHeader(w);
    fflush(w->file);
    fclose(w->file);
    EmuEventClose(&w->wake);
    free(w->ring);
    free(w->conv);
    free(w);
}

extern "C" void WavWriterStats(const EmusbkWavWriter* w,
                               unsigned long long* frames_written,
                               unsigned long long* bytes_written,
                               unsigned long long* dropped_frames) {
    if (!w) return;
    if (frames_written) *frames_written = (unsigned long long)w->frames_written;
    if (bytes_written)  *bytes_written  = (unsigned long long)w->bytes_written;
    if (dropped_frames) *dropped_frames = (unsigned long long)w->dropped_frames;
}
