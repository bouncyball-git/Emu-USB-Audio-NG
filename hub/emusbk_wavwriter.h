// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_wavwriter.h — master-bus file recorder.
//
// Split out from the hub on purpose: file I/O must never happen on the
// audio path. The audio thread only ever does a bounded memcpy into a
// lock-free ring (WavWriterPush); a private writer thread drains it,
// converts to the output format and writes. If the disk stalls, the ring
// overflows and we count it — the mix never blocks.
//
// Two formats, chosen when the file is opened:
//
//   EMUSBK_WAV_PCM24    24-bit PCM, packed 3 bytes/sample. Matches the
//                       hardware wire and opens anywhere.
//   EMUSBK_WAV_FLOAT32  32-bit IEEE float. The master sum routinely
//                       exceeds 0 dBFS before the clamp (three -3 dBFS
//                       sources coherently sum to +6.5 dBFS); float
//                       stores that intact, so an over is recoverable by
//                       pulling gain down afterwards. Written from the
//                       PRE-clamp value for exactly that reason.
//
// Both are written as WAVE_FORMAT_EXTENSIBLE rather than a bare format
// tag. "32-bit WAV" means float to most software, so an ambiguous
// 32-bit integer file gets played as noise; EXTENSIBLE carries an
// explicit SubFormat GUID and removes the guess. It costs 24 bytes.
//
// Size: plain RIFF caps at 4 GB, which at 192 kHz is well under an hour
// and short enough to lose a take. The header therefore reserves a JUNK
// chunk up front; if the recording crosses the limit, Close() rewrites
// the header as RF64 (EBU Tech 3306) with the reserved JUNK becoming the
// ds64 chunk carrying 64-bit sizes. Short files stay ordinary WAVs that
// anything can open; long files upgrade transparently.

#ifndef EMUSBK_WAVWRITER_H
#define EMUSBK_WAVWRITER_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EMUSBK_WAV_PCM24   = 0,
    EMUSBK_WAV_FLOAT32 = 1
} EmusbkWavFormat;

typedef struct EmusbkWavWriter EmusbkWavWriter;

// Create the file and start the writer thread. Returns NULL on failure
// (path not writable, out of memory). `channels` is 2 today.
EmusbkWavWriter* WavWriterOpen(const wchar_t* path, int sample_rate,
                               int channels, EmusbkWavFormat fmt);

// AUDIO THREAD ONLY. Copies `frames * channels` floats, normalised so
// 1.0 == digital full scale, and returns immediately. Values outside
// +/-1.0 are fine and are preserved for FLOAT32 (clamped for PCM24).
// Returns 0 if it fit, non-zero if the ring was full and the data was
// dropped — see WavWriterStats().
int  WavWriterPush(EmusbkWavWriter* w, const float* interleaved, long frames);

// Pause holds the file open and stops consuming; the ring is drained
// first so nothing already captured is lost. Resume continues the same
// file. Safe from any thread.
void WavWriterSetPaused(EmusbkWavWriter* w, int paused);

// Drain, finalise the header (RF64 upgrade if needed), close, free.
void WavWriterClose(EmusbkWavWriter* w);

// UI polling. Any argument may be NULL. `dropped_frames` is non-zero
// only if the disk could not keep up, which is worth showing.
void WavWriterStats(const EmusbkWavWriter* w,
                    unsigned long long* frames_written,
                    unsigned long long* bytes_written,
                    unsigned long long* dropped_frames);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_WAVWRITER_H
