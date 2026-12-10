// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netrecv.c — see emusbk_netrecv.h.
#include "emusbk_netrecv.h"
#include "emusbk_netsys.h"

#include "../hub/emusbk_resampler.h"
#include "../hub/emusbk_servo.h"

#include <stdlib.h>
#include <string.h>

// The resampler takes LONG; the ring holds EmuNetI32. Same width on
// every target, or this does not compile.
typedef char EmuNetLongIs32[(sizeof(LONG) == sizeof(EmuNetI32)) ? 1 : -1];

// After a (re)start the servo watches before it acts, then latches what
// the system holds as its target. A target computed from parts (the
// cushion, the device's buffer, the converter's filter delay) would
// miss one of them and the servo would spend a minute walking the
// latency to its own arithmetic: the hub's start-placement lesson.
#define WARMUP_NS    1000000000ull
// The backlog's smoother. The servo's own time constant is 16 s; this
// only takes the packet and device-period ripple off its input.
#define EMA_TAU_S    1.0
// Input frames handed to the converter per push, at most.
#define PUSH_CHUNK   256

struct EmuNetRecv {
    EmuNetI32*          ring;           // cap * 2, interleaved L R
    EmuNetU32           cap;            // frames, a power of two
    EmuNetU32           mask;
    volatile EmuNetU32  wpos;           // network side's cursor
    volatile EmuNetU32  rpos;           // device side's cursor
    volatile EmuNetU32  arrival_us;     // when wpos last moved, us mod 2^32

    EmuNetU32           rate;
    unsigned            fpp;
    unsigned            cushion;
    // PACED (EmuNetRecvSetPaced): the clocks are matched elsewhere - the
    // sender follows this device, or the reader follows the sender - so the
    // frames go out as they came, no servo, no converter. The backlog is
    // still measured: it is what the one that follows steers by.
    int                 paced;

    // Network side only.
    volatile EmuNetU32  overruns;

    // Device side only.
    EmusbkResampler*    rs;
    int                 playing;
    int                 latched;
    unsigned long long  play_start_ns;
    unsigned long long  last_read_ns;
    double              ema;
    double              integ;
    double              target;
    double              ratio;          // what the converter runs at
    int                 saturated;
    EmuNetI32           scratch[PUSH_CHUNK * 2];
    volatile EmuNetU32  underruns;
    volatile EmuNetU32  skips;

    // Published by the device side for EmuNetRecvGetStats.
    volatile EmuNetU32  st_state;
    volatile EmuNetU32  st_backlog;
    volatile EmuNetU32  st_target;
    volatile EmuNetI32  st_ppm;
    volatile int        st_saturated;
};

EmuNetRecv* EmuNetRecvOpen(EmuNetU32 rate, unsigned fpp, unsigned cushion_frames) {
    EmuNetRecv* r;
    EmuNetU32 cap = 65536;
    if (rate < 8000 || rate > 768000 || fpp == 0 || cushion_frames == 0) return NULL;
    // A second of audio, and room for the cushion several times over.
    while (cap < rate || cap < cushion_frames * 4u + fpp * 8u) cap <<= 1;
    r = (EmuNetRecv*)calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->ring = (EmuNetI32*)calloc((size_t)cap * 2u, sizeof(EmuNetI32));
    r->rs   = ResamplerOpenEx(EMUSBK_SRC_R8BRAIN_VAR, (double)rate, (double)rate);
    if (!r->ring || !r->rs) {
        EmuNetRecvClose(r);
        return NULL;
    }
    r->cap     = cap;
    r->mask    = cap - 1;
    r->rate    = rate;
    r->fpp     = fpp;
    r->cushion = cushion_frames;
    r->ratio   = 1.0;
    r->st_state = EMUNET_ST_BUFFERING;
    return r;
}

void EmuNetRecvSetPaced(EmuNetRecv* r, int on) {
    if (r) r->paced = on ? 1 : 0;
}

void EmuNetRecvClose(EmuNetRecv* r) {
    if (!r) return;
    if (r->rs) ResamplerClose(r->rs);
    free(r->ring);
    free(r);
}

void EmuNetRecvWrite(EmuNetRecv* r, const EmuNetI32* stereo, unsigned frames,
                     EmuNetU32 fill_frames, unsigned long long now_ns) {
    EmuNetU32 w  = r->wpos;                         // our own cursor
    EmuNetU32 rd = EmuNetLoadAcquire(&r->rpos);
    EmuNetU32 room = r->cap - (w - rd);
    EmuNetU32 i;
    if ((unsigned long long)fill_frames + frames > room) {
        // The device side has stopped reading (a stalled or closing
        // device). Drop the packet rather than overwrite what it has not
        // played; it cuts the backlog back itself when it resumes.
        r->overruns++;
        return;
    }
    for (i = 0; i < fill_frames; i++, w++) {
        r->ring[(w & r->mask) * 2]     = 0;
        r->ring[(w & r->mask) * 2 + 1] = 0;
    }
    for (i = 0; i < frames; i++, w++) {
        r->ring[(w & r->mask) * 2]     = stereo[i * 2];
        r->ring[(w & r->mask) * 2 + 1] = stereo[i * 2 + 1];
    }
    r->arrival_us = (EmuNetU32)(now_ns / 1000ull);
    EmuNetStoreRelease(&r->wpos, w);
}

static void Publish(EmuNetRecv* r) {
    r->st_state     = r->playing ? EMUNET_ST_PLAYING : EMUNET_ST_BUFFERING;
    r->st_backlog   = r->ema > 0.0 ? (EmuNetU32)(r->ema + 0.5) : 0u;
    r->st_target    = r->latched ? (EmuNetU32)(r->target + 0.5) : 0u;
    r->st_ppm       = EmusbkServoPpm(r->ratio);
    r->st_saturated = r->saturated;
}

void EmuNetRecvRead(EmuNetRecv* r, double* out, unsigned frames,
                    double device_backlog, unsigned long long now_ns) {
    EmuNetU32 w  = EmuNetLoadAcquire(&r->wpos);
    EmuNetU32 rd = r->rpos;
    EmuNetU32 avail = w - rd;
    int got;

    if (!r->playing) {
        memset(out, 0, (size_t)frames * 2u * sizeof(double));
        if (avail >= r->cushion) {
            // The cushion is full: play from the next read. What the
            // converter held is audio from before the gap.
            // Reset also puts its ratio back to nominal.
            ResamplerReset(r->rs);
            r->playing       = 1;
            r->latched       = 0;
            r->play_start_ns = now_ns;
            r->ema           = 0.0;
            r->integ         = 0.0;
            r->ratio         = 1.0;
            r->saturated     = 0;
        }
        r->last_read_ns = now_ns;
        Publish(r);
        return;
    }

    // Far more than the cushion: the device side stalled while packets
    // kept coming. The servo would take minutes to walk that off at its
    // rail, all of it as latency; cut back to the cushion instead.
    if (avail > r->cushion * 2u + r->fpp * 4u) {
        rd = w - r->cushion;
        EmuNetStoreRelease(&r->rpos, rd);
        avail = r->cushion;
        r->skips++;
        r->latched = 0;
        r->play_start_ns = now_ns;
        r->ema = 0.0;
    }

    // ---- paced: as they came ----------------------------------------------
    // The sender, or the reader's own schedule, keeps the backlog where it
    // was latched (each steers by the backlog this measures), so nothing
    // here corrects anything: the
    // frames are copied, int32 into the doubles the device side takes -
    // exact, every int32 is a double - and the measure is the servo's,
    // less the converter it does not use.
    if (r->paced) {
        EmuNetU32 i, take;
        double dt = r->last_read_ns ? (double)(now_ns - r->last_read_ns) / 1e9 : 0.0;
        EmuNetU32 since_us = (EmuNetU32)(now_ns / 1000ull) - r->arrival_us;
        double phase_ms = since_us < 0x80000000u ? (double)since_us / 1000.0 : 0.0;
        double period_ms = (double)r->fpp * 1000.0 / (double)r->rate;
        double total = EmusbkServoBacklogCont((double)avail, phase_ms, period_ms,
                                              (double)r->fpp) + device_backlog;
        double alpha;
        if (dt > 0.1) dt = 0.1;
        alpha = dt / EMA_TAU_S;
        if (alpha > 1.0) alpha = 1.0;
        if (r->ema <= 0.0) r->ema = total;
        else               EmusbkEmaStep(&r->ema, total, alpha);
        if (!r->latched && now_ns - r->play_start_ns >= WARMUP_NS) {
            r->target  = r->ema;
            r->latched = 1;
        }
        r->ratio = 1.0;
        r->last_read_ns = now_ns;

        take = avail < frames ? avail : (EmuNetU32)frames;
        for (i = 0; i < take; i++, rd++) {
            out[i * 2]     = (double)r->ring[(rd & r->mask) * 2];
            out[i * 2 + 1] = (double)r->ring[(rd & r->mask) * 2 + 1];
        }
        EmuNetStoreRelease(&r->rpos, rd);
        if (take < (EmuNetU32)frames) {
            memset(out + (size_t)take * 2u, 0, (size_t)(frames - take) * 2u * sizeof(double));
            r->underruns++;
            r->playing = 0;
        }
        Publish(r);
        return;
    }

    // ---- servo -----------------------------------------------------------
    {
        double dt = r->last_read_ns ? (double)(now_ns - r->last_read_ns) / 1e9 : 0.0;
        EmuNetU32 since_us = (EmuNetU32)(now_ns / 1000ull) - r->arrival_us;
        double phase_ms = since_us < 0x80000000u ? (double)since_us / 1000.0 : 0.0;
        double period_ms = (double)r->fpp * 1000.0 / (double)r->rate;
        double ring_cont = EmusbkServoBacklogCont((double)avail, phase_ms, period_ms,
                                                  (double)r->fpp);
        double total = ring_cont + (double)ResamplerQueuedFrames(r->rs) + device_backlog;
        double alpha;
        if (dt > 0.1) dt = 0.1;                       // a stalled reader, not a step
        alpha = dt / EMA_TAU_S;
        if (alpha > 1.0) alpha = 1.0;
        if (r->ema <= 0.0) r->ema = total;
        else               EmusbkEmaStep(&r->ema, total, alpha);

        if (!r->latched) {
            if (now_ns - r->play_start_ns >= WARMUP_NS) {
                r->target  = r->ema;
                r->integ   = 0.0;
                r->latched = 1;
            }
        } else if (dt > 0.0) {
            r->ratio = EmusbkServoRatio(1.0, r->ema, r->target, dt, (double)r->rate,
                                        &r->integ, &r->saturated);
            ResamplerSetRatio(r->rs, r->ratio);
        }
    }
    r->last_read_ns = now_ns;

    // ---- frames out ------------------------------------------------------
    for (;;) {
        int q = ResamplerQueuedFrames(r->rs);
        EmuNetU32 k, i;
        if (q >= (int)frames) break;
        avail = w - rd;
        if (avail == 0) break;
        // Enough input for what is still missing, plus one for the
        // fractional step; the ratio is within 0.1 % of unity.
        k = (EmuNetU32)frames - (EmuNetU32)q + 1u;
        if (k > avail)      k = avail;
        if (k > PUSH_CHUNK) k = PUSH_CHUNK;
        for (i = 0; i < k; i++, rd++) {
            r->scratch[i * 2]     = r->ring[(rd & r->mask) * 2];
            r->scratch[i * 2 + 1] = r->ring[(rd & r->mask) * 2 + 1];
        }
        ResamplerPushInt32Stereo(r->rs, (const LONG*)r->scratch, (int)k);
    }
    EmuNetStoreRelease(&r->rpos, rd);

    got = ResamplerPopStereo(r->rs, out, (int)frames);
    if (got < (int)frames) {
        // The cushion ran dry: the network fell behind the device. Play
        // silence and fill the cushion again before resuming.
        memset(out + (size_t)got * 2u, 0, (size_t)(frames - (unsigned)got) * 2u * sizeof(double));
        r->underruns++;
        r->playing = 0;
    }
    Publish(r);
}

int EmuNetRecvLevel(EmuNetRecv* r, double* backlog, double* target) {
    *backlog = r->ema;
    *target  = r->target;
    return r->playing && r->latched;
}

void EmuNetRecvGetStats(EmuNetRecv* r, EmuNetRecvStats* s) {
    s->state          = r->st_state;
    s->underruns      = r->underruns;
    s->overruns       = r->overruns;
    s->skips          = r->skips;
    s->backlog_frames = r->st_backlog;
    s->target_frames  = r->st_target;
    s->servo_ppm      = r->st_ppm;
    s->saturated      = r->st_saturated;
}
