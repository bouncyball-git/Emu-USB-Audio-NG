// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_engine.c
//
// Implementation of the emusbk streaming engine. See emusbk_engine.h for the
// public API and ALSA source references.

#include "emusbk_engine.h"       // brings emusbk_transport.h and emusbk_os.h
#include "emusbk_contract.h"     // EmuBoxStreamEventNameA

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>   // EngTrace
#include <string.h>
#include <limits.h>

// =====================================================================
// Constants
// =====================================================================

// Default and absolute maximum for the URB submission pipeline depth.
// Default is what we ship; max sizes the static slot arrays.
#define DEFAULT_URBS_IN_FLIGHT  8
#define MAX_URBS_IN_FLIGHT      32

#define BIT_DEPTH_BYTES       3      // 24-bit packed = 3 bytes/sample

// Feedback EP (iface 1 only). EP 0x81, bInterval=4 (1 ms), wMaxPacketSize=4.
// 2 packets per URB = 1 ms of feedback (bInterval=4), pairing with the
// HS-3 data path. The hard rule is ≥ 1 USB frame per URB, not ≥ 2 packets.
#define FB_PIPE_ID            0x81
#define FB_PACKETS_PER_URB    2
#define FB_BYTES_PER_PACKET   4
#define FB_URB_BYTES          (FB_PACKETS_PER_URB * FB_BYTES_PER_PACKET)
#define NUM_FB_URBS           4

// Sentinel for "freqshift hasn't been auto-detected yet". INT_MIN from
// <limits.h> is portable; the previous (int)0x80000000 cast tripped /W4
// truncation warnings (implementation-defined per C99 §6.3.1.3).
#define INT_MIN_VAL  INT_MIN

// =====================================================================
// Alt setting matrix for the 0204 (full descriptor inventory)
// =====================================================================

typedef struct {
    UCHAR  iface;
    UCHAR  alt;
    UCHAR  bNrChannels;
    UCHAR  bIntervalIs1ms;
    USHORT pktMaxBytes;
    USHORT pktNomBytes;
    USHORT pktBigBytes;
    UINT   rateHz;
    UCHAR  rate_id_emu;
    UCHAR  pipeId;          // 0x01 (iface 1 OUT) or 0x82 (iface 2 IN)
} ALT_CFG;

static const ALT_CFG g_alts[] = {
    // ---------- iface 1 stereo (24-bit), bytes/frame = 6 ----------
    { 1, 1, 2, 1,  270,  264,  270,  44100, 0, 0x01 },
    { 1, 3, 2, 1,  294,  288,  294,  48000, 1, 0x01 },
    { 1, 5, 2, 1,  534,  528,  534,  88200, 2, 0x01 },
    { 1, 7, 2, 1,  582,  576,  582,  96000, 3, 0x01 },
    { 1, 2, 2, 0,  142,  132,  138,  44100, 0, 0x01 },
    { 1, 4, 2, 0,  154,  144,  154,  48000, 1, 0x01 },
    { 1, 6, 2, 0,  274,  264,  270,  88200, 2, 0x01 },
    { 1, 8, 2, 0,  298,  288,  298,  96000, 3, 0x01 },
    { 1, 9, 2, 0,  538,  528,  534, 176400, 4, 0x01 },
    { 1,10, 2, 0,  586,  576,  586, 192000, 5, 0x01 },
    // ---------- iface 1 4-channel (24-bit), bytes/frame = 12 ----------
    { 1,11, 4, 1,  540,  528,  540,  44100, 0, 0x01 },
    { 1,12, 4, 0,  280,  264,  276,  44100, 0, 0x01 },
    { 1,13, 4, 1,  588,  576,  588,  48000, 1, 0x01 },
    { 1,14, 4, 0,  304,  288,  300,  48000, 1, 0x01 },
    { 1,15, 4, 0,  544,  528,  540,  88200, 2, 0x01 },
    { 1,16, 4, 0,  592,  576,  588,  96000, 3, 0x01 },
    // ---------- iface 2 stereo recording (24-bit), bytes/frame = 6 ----------
    { 2, 1, 2, 1,  270,  264,  270,  44100, 0, 0x82 },
    { 2, 3, 2, 1,  294,  288,  294,  48000, 1, 0x82 },
    { 2, 5, 2, 1,  534,  528,  534,  88200, 2, 0x82 },
    { 2, 7, 2, 1,  582,  576,  582,  96000, 3, 0x82 },
    { 2, 2, 2, 0,  142,  132,  138,  44100, 0, 0x82 },
    { 2, 4, 2, 0,  154,  144,  154,  48000, 1, 0x82 },
    { 2, 6, 2, 0,  274,  264,  270,  88200, 2, 0x82 },
    { 2, 8, 2, 0,  298,  288,  298,  96000, 3, 0x82 },
    { 2, 9, 2, 0,  538,  528,  534, 176400, 4, 0x82 },
    { 2,10, 2, 0,  586,  576,  586, 192000, 5, 0x82 },
    // ---------- iface 2 4-channel recording (0404 only) ----------
    // 0404 capture ch 3-4 are the S/PDIF input. These alts exist in the
    // descriptor and the ASIO driver ASKS for them — 0x3F04 has
    // supports_4ch_in, so PickAltForRate returns iface 2 alt 11..16 —
    // but the table stopped at alt 10, so FindAlt returned NULL and the
    // capture engine refused to open. 4-in mode on the 0404 could not
    // record at all; S/PDIF input was unreachable.
    //
    // Values mirror the iface 1 4-channel rows above: same channel
    // count, rates and bInterval, and the descriptor's wMaxPacketSize
    // for iface 2 matches iface 1 alt-for-alt (544/280/592/304/544/592),
    // so the packet maths is identical and only the pipe differs.
    //
    // Only the 0404 reaches these: the 0204's iface 2 has no 4-channel
    // alts, and the other devices have supports_4ch_in false.
    { 2,11, 4, 1,  540,  528,  540,  44100, 0, 0x82 },
    { 2,12, 4, 0,  280,  264,  276,  44100, 0, 0x82 },
    { 2,13, 4, 1,  588,  576,  588,  48000, 1, 0x82 },
    { 2,14, 4, 0,  304,  288,  300,  48000, 1, 0x82 },
    { 2,15, 4, 0,  544,  528,  540,  88200, 2, 0x82 },
    { 2,16, 4, 0,  592,  576,  588,  96000, 3, 0x82 },
};
static const int NUM_ALT_CFGS = (int)(sizeof(g_alts)/sizeof(g_alts[0]));

static inline UINT BytesPerFrame(const ALT_CFG* cfg) {
    return cfg->bNrChannels * BIT_DEPTH_BYTES;
}
static inline BOOL CfgIsIn(const ALT_CFG* cfg) {
    return (cfg->pipeId & 0x80) != 0;
}

static const ALT_CFG* FindAlt(UCHAR iface, UCHAR alt) {
    for (int i = 0; i < NUM_ALT_CFGS; i++) {
        if (g_alts[i].iface == iface && g_alts[i].alt == alt) return &g_alts[i];
    }
    return NULL;
}

// =====================================================================
// EpState — port of struct snd_usb_endpoint fields used by next_packet_size
// (synced and non-synced variants) and snd_usb_handle_sync_urb.
// =====================================================================

typedef struct {
    // next_packet_size (non-synced) fields
    UINT  pps;
    UINT  sample_rem;
    UINT  sample_accum;
    UINT  packsize[2];
    UINT  maxframesize;
    // synced_next_packet_size + feedback fields
    int   datainterval;
    UINT  freqn;
    UINT  freqm;
    UINT  freqmax;
    int   freqshift;
    UINT  phase;
    int   has_sync;
    // diagnostics
    UINT  fb_seen;
    UINT  fb_invalid;
    UINT  fb_last_raw;
    UINT  fb_enc64000;   // 1 once a nominal-over-64000 word was seen (CA0189)
} EpState;

static UINT GetUsbHighSpeedRate(UINT rate) {
    return ((rate << 10) + 62) / 125;
}

static void EpStateInit(EpState* ep, const ALT_CFG* cfg) {
    memset(ep, 0, sizeof(*ep));
    ep->datainterval = cfg->bIntervalIs1ms ? 3 : 2;
    ep->pps          = 8000u >> ep->datainterval;
    ep->sample_rem   = cfg->rateHz % ep->pps;
    ep->sample_accum = 0;
    ep->packsize[0]  = cfg->rateHz / ep->pps;
    ep->packsize[1]  = (cfg->rateHz + ep->pps - 1) / ep->pps;
    ep->maxframesize = cfg->pktMaxBytes / BytesPerFrame(cfg);
    if (ep->packsize[0] > ep->maxframesize) ep->packsize[0] = ep->maxframesize;
    if (ep->packsize[1] > ep->maxframesize) ep->packsize[1] = ep->maxframesize;
    ep->freqn        = GetUsbHighSpeedRate(cfg->rateHz);
    ep->freqm        = ep->freqn;
    ep->freqmax      = ep->freqn + (ep->freqn >> 1);
    ep->freqshift    = INT_MIN_VAL;
    ep->phase        = 0;
    ep->has_sync     = 1;
}

// endpoint.c:163-180 synced_next_packet_size (HS).
static UINT EpStateSyncedNext(EpState* ep) {
    UINT phase = (ep->phase & 0xffff) + (ep->freqm << ep->datainterval);
    UINT ret   = phase >> 16;
    if (ret > ep->maxframesize) ret = ep->maxframesize;
    ep->phase = phase;
    return ret;
}

// endpoint.c:186-207 next_packet_size (non-feedback fallback).
static UINT EpStateUnsyncedNext(EpState* ep) {
    UINT sample_accum = ep->sample_accum + ep->sample_rem;
    UINT ret;
    if (sample_accum >= ep->pps) {
        sample_accum -= ep->pps;
        ret = ep->packsize[1];
    } else {
        ret = ep->packsize[0];
    }
    ep->sample_accum = sample_accum;
    return ret;
}

// endpoint.c:216-234 dispatch.
static UINT EpStateNextPacketFrames(EpState* ep) {
    if (ep->has_sync) return EpStateSyncedNext(ep);
    else              return EpStateUnsyncedNext(ep);
}

// endpoint.c:1749-1898 snd_usb_handle_sync_urb (HS path).
static void EpStateHandleFb(EpState* ep, const UCHAR* buf, UINT len) {
    if (len < 3) return;
    // Read byte 3 only when present — the original combined expression
    // dereferenced buf[3] unconditionally, which is undefined behavior at
    // len == 3 even though the result was masked off. Never hit on the
    // 0204 (HS feedback is always 4-byte Q16.16), but full-speed devices
    // would trip it.
    UINT f = (UINT)buf[0] | ((UINT)buf[1] << 8) | ((UINT)buf[2] << 16);
    if (len >= 4) f |= ((UINT)buf[3] << 24);
    if (len == 3) f &= 0x00ffffff;
    else          f &= 0x0fffffff;
    ep->fb_last_raw = f;
    if (f == 0) return;
    ep->fb_seen++;

    // NOMINAL IN EITHER ENCODING IS NOMINAL - a cosmetic normalisation,
    // and the account of why it is only that.
    //
    // The word is a BASE value plus a DITHER, and the loop below tracks
    // the average. Measured 2026-09-11 (fbtest and the hub's bus-rate
    // meter, both boxes, 44.1 and 48 kHz): the base is the nominal
    // frames per service interval - 48 kHz reads 24.0000 exactly on
    // both boxes - and the CA0189 (Tracker Pre; the 0404 shares the
    // chip) encodes its fraction over 64000 rather than 65536: 22.05
    // arrives as 0x00160C80 (3200 = 0.05*64000) where the 0204 sends
    // 0x00160CCC (3276 = 0.05*65536), which read as Q16.16 is 53.1 ppm
    // low. On top of that base the device sends a word 0x1000 higher or
    // lower - a sixteenth of a frame per interval - for one 16 ms
    // feedback period every few seconds, in whichever direction its
    // buffer needs: fed the raw -53 ppm base, the Tracker Pre answered
    // with +0x1000 words (804 of 78001 packets) and the OUT stream
    // averaged 22.04947 frames/packet; fed the base as nominal, it
    // answered with -0x1000 words (512 of 78001) and averaged 22.04958.
    // Two ppm apart: the loop lands on the device's true rate (-20 ppm
    // against SOF at 44.1 kHz on this unit) either way. So this
    // normalisation does not change what the device is fed. It makes
    // the steady `freqm` read as nominal and the dither words read as
    // +-0x1000 about it, which is what fbtest and the engine trace
    // should show; the loop's behaviour is the device's, not ours.
    // Credit for the encoding: bbatarelo/emu-apple-silicon.
    //
    // Not a blanket rescale: that would push the correctly encoded 0204
    // 53 ppm the other way. The dither words pass through as sent (a
    // sixteenth of a frame in the device's units reads as 0.0625 in
    // ours, 2 percent off - the average does not care).
    // EMUSBK_FB_RAW=1 leaves the word as the device sent it - the
    // pre-fix behaviour - so the two can be A/B'd from one build with
    // the hub's bus-rate meter. A diagnostic switch; unset in normal use.
    static int raw_checked = 0, raw_on = 0;
    if (!raw_checked) {
        char e[8] = {0};
        unsigned n = EmuGetEnv("EMUSBK_FB_RAW", e, sizeof e);
        raw_on = (n > 0 && e[0] == '1');
        raw_checked = 1;
    }
    if (len >= 4 && !raw_on) {
        // freqn is itself rounded (0.05 * 65536 = 3276.8 -> 3276), so
        // the recomputed 64000 fraction lands a count or two off the
        // device's (3199 against its 3200): compare the fraction with
        // a little slack, the integer part exactly.
        const UINT nom    = ep->freqn << ep->datainterval;         // Q16.16 nominal
        const UINT frac64 = ((nom & 0xffffu) * 64000u + 32768u) / 65536u;
        const int  dfrac  = (int)(f & 0xffffu) - (int)frac64;
        if ((f >> 16) == (nom >> 16) && dfrac >= -2 && dfrac <= 2 && f != nom) {
            ep->fb_enc64000 = 1;
            f = nom;
        }
    }

    if (ep->freqshift == INT_MIN_VAL) {
        int shift = 0;
        while (f < ep->freqn - ep->freqn / 4) { f <<= 1; shift++; }
        while (f > ep->freqn + ep->freqn / 2) { f >>= 1; shift--; }
        ep->freqshift = shift;
    } else if (ep->freqshift >= 0) {
        f <<= ep->freqshift;
    } else {
        f >>= -ep->freqshift;
    }

    if (f >= ep->freqn - ep->freqn / 8 && f <= ep->freqmax) {
        ep->freqm = f;
    } else {
        ep->freqshift = INT_MIN_VAL;
        ep->fb_invalid++;
    }
}

// =====================================================================
// URB slot types
// =====================================================================

typedef struct {
    EmuIsoRequest*      req;
    UCHAR*              audio;
    EmuIsoSlot*         io;        // the transport's completion state
    BOOL                inFlight;
    UINT                completes;
    unsigned long long  seq;       // submission order (EngOldestDone)
} URB_SLOT;

typedef struct {
    EmuIsoRequest*      req;
    UCHAR*              buf;
    EmuIsoSlot*         io;
    BOOL                inFlight;
    UINT                completes;
} FB_SLOT;

// =====================================================================
// Engine struct (private)
// =====================================================================

// URBs that must move audio before a stalled chain counts as recovered
// and its self-heal budget is handed back.
//
// This must be LONGER than the gap between episodes of a RECURRING
// stall, or the budget resets between them and the escalation at
// attempt 3 - the alt cycle, which is the remedy for a stall the pipe
// reset cannot clear - is never reached.
//
// Measured 2026-08-24: at 2000 URBs (~2 s) a burst of stalls 7-10 s
// apart each logged 'attempt 1', so the cheap remedy ran forever and
// the real one never ran at all. The first version of this constant
// cured the permanent give-up and created a permanent under-reaction.
// 30 s spans that burst while still handing the budget back to a
// stream that stalls once an hour.
//
// A genuinely dead pipe still cannot farm resets: it moves no audio,
// so it never accumulates a good run of any length.
#define EMUSBK_CHAIN_HEAL_GOOD 30000
// macOS: the least time between two steps of the iso chain's cure on a
// capture (pipe reset, alt cycle) - see "ON A MAC'S CAPTURE, PACED".
#define EMUSBK_MAC_CHAIN_STEP_MS 250ull

struct EmusbkEngine {
    EmuTransport*       tr;
    const ALT_CFG*      cfg;
    EmusbkEngineCfg     user_cfg;
    EmusbkPacketCb      cb;
    void*               cb_user;

    int                 packets_per_urb;
    int                 uniform_urb;
    int                 pkt_offset_adj;   // bytes to skip at start of each IN packet
    // Debug builds: the IN packet trace (an empty, errored or odd-sized packet
    // once the run is clean), and the frames the last audio packet carried.
    int                 dbg_in_left;
    UINT                dbg_in_last;
    unsigned long long  dbg_in_pkts;
    int                 urbs_in_flight;   // resolved pipeline depth (range [2..MAX])
    volatile int        stop_requested;   // set when OUT or IN callback returns nonzero
    volatile LONG       in_run;           // 1 while EngineRun owns this engine
    volatile int        device_lost;      // set when device unplug / hub-power-cycle detected
    int                 consec_errors;    // consecutive URB failures (saturation counter)
    int                 had_clean;        // a data URB has completed cleanly in this run
                                          // (EngCountDataError: before it, an error is a
                                          // start transient, not a dropout)
    int                 trace_left;       // URBs still to trace (EMUSBK_ENGINE_TRACE)
    int                 zero_run;         // consecutive OUT URBs that moved 0 bytes
    int                 chain_resets;     // times the iso chain was re-based
    unsigned long long  chain_step_ms;    // macOS: when the last cure step ran (EmuTickMs)
    int                 good_run;         // consecutive URBs that moved audio
    unsigned long long  submit_seq;       // URB_SLOT.seq (EngOldestDone)
    int                 dbg_stall_every_ms, dbg_stall_ms;   // debug builds: EngDebugHooks
    unsigned long long  dbg_stall_next;
    LONGLONG            dbg_last_done;    // debug builds: QPC of the last data completion
    int                 dbg_gap_said;
    // Fault injection for the re-arm path (EMUSBK_ENGINE_FAULT_SUBMIT=N):
    // every Nth submit is refused before it reaches the driver. Off (0)
    // unless the variable is set, and costs one compare per submit then.
    int                 fault_every;
    unsigned int        fault_n;
    unsigned int        rearmed;          // slots RearmSlots put back (log-limited)

    EpState             ep_out;
    URB_SLOT            slots[MAX_URBS_IN_FLIGHT];
    FB_SLOT             fbs[NUM_FB_URBS];
    EmuIsoSlot*         waitS[MAX_URBS_IN_FLIGHT + NUM_FB_URBS];
    int                 num_fb_active;

    unsigned int        path_hash;        // the box, for the stream event; 0 = no path given
    int                 rate_ok;          // the box is at user_cfg.rate_id: sent, or held by its other direction
    EmuEvent            stream_evt;       // EMUSBK_BOX_STREAM_EVT_FMT_A, while EngineRun runs

    ULONG               urbBytesMax;
    ULONG               reqSize;
    ULONG               fbReqSize;

    EmusbkEngineStats   stats;
};

// =====================================================================
// Helpers — device IO
// =====================================================================

// Why the LAST EngineOpen* call on THIS thread failed, as a Win32 code
// (0 = no error recorded). Thread-local so two hosts opening devices on
// different threads can't read each other's failure.
//
// Exists because the interesting failure — ERROR_SHARING_VIOLATION, i.e.
// another client already owns this interface — is indistinguishable from a
// dead device once EngineOpen* has collapsed everything to NULL.
// Bounded OUT-stream trace, off unless EMUSBK_ENGINE_TRACE is set to a
// URB count.
//
// It exists for one question that nothing else in this project can
// answer: the FIRST engine opened on a device after it appears runs,
// completes URBs and reports every counter healthy - and is SILENT,
// while a second engine opened on the same device plays. Three separate
// code paths carry a "stop it and open again" workaround for that
// (the hub's destinations, a virtual's direct route, the bridge agent)
// and none of them knows why.
//
// stderr is useless here: the panel is a GUI process with no console.
// Capture with etc/tools/dbgcap.
static void EngTrace(const char* fmt, ...);

// Count a data URB that errored - as a DROPOUT once the run has had its first
// clean completion, and as a START TRANSIENT before it.
//
// Measured 2026-09-26 on the 0404 in a DAW: every stream restarted at a NEW
// rate (an Apply in the settings dialog) failed its very first capture URB -
// IN URB[0], err 31 (ERROR_GEN_FAILURE) with UrbStatus 0 and ErrorCount 0,
// the transfer itself flagging nothing - and restarts at the same rate did
// not. The Tracker Pre did the same (the note at the completion site). It is
// the box settling onto a new rate before the stream has produced a sample,
// and counting it put a "dropout" on every deliberate restart.
//
// ONLY THE REPORTING COUNT. The consecutive-error net counts these like any
// other failure, so a device that never comes up is still declared lost
// within 32 URBs; nothing in the audio path changes. And the window closes
// on the first clean URB: from then on every error is a dropout, as before.
static void EngCountDataError(EmusbkEngine* eng) {
    if (eng->had_clean) eng->stats.data_urbs_errored++;
    else                eng->stats.data_urbs_start_errored++;
}

static void EngTrace(const char* fmt, ...) {
    char m[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    EmuDebugOut(m);
}

static EMU_THREAD_LOCAL int g_last_open_error;

static void EngineSetLastOpenError(int err) { g_last_open_error = err; }

int EngineLastOpenError(void) { return g_last_open_error; }

// endpoint.c:912-945 endpoint_set_interface — retry-with-backoff.
//
// SHARING_VIOLATION (Win32 32) is the kernel's single-claim signal: the
// claim is per INTERFACE, so this says "someone else owns THIS
// interface" — a second client may legitimately hold the other one (the
// routing hub captures on iface 2 while a DAW plays on iface 1). Don't
// retry; bubble it up so callers can distinguish "in use" from
// transient USB stalls.
static int SetAlt(EmuTransport* t, UCHAR iface, UCHAR alt) {
    int retries = 0;
    const int max_retries = 5;
    for (;;) {
        const int r = EmuTransportSetAlt(t, iface, alt);
        if (r == EMU_TR_OK) return 0;
        const unsigned e = EmuTransportLastOsError(t);
        if (r == EMU_TR_BUSY) {
            fprintf(stderr, "engine: SetAlt(iface=%u, alt=%u) BUSY — another client owns this device's streaming pipe\n",
                    iface, alt);
            return (int)e;
        }
        if (++retries > max_retries) {
            fprintf(stderr, "engine: SetAlt(iface=%u, alt=%u) gave up after %d retries err=%u\n",
                    iface, alt, max_retries, e);
            return (int)e;
        }
        DWORD delay_ms = 5u << (retries - 1);
        EmuSleepMs(delay_ms);
    }
}

// The rate id the box reports (EU 12, selector 0x03). EMU_TR_OK or a transport error.
static int GetRateID(EmuTransport* t, UCHAR* rate_id) {
    EmuSetupPacket gs;
    gs.bmRequestType = 0xA1;        // IN | CLASS | INTERFACE
    gs.bRequest      = 0x81;        // UAC_GET_CUR
    gs.wValue        = 0x0300;
    gs.wIndex        = 0x0C00;
    gs.wLength       = 1;
    return EmuTransportControl(t, &gs, rate_id, 1000, NULL);
}

// DO NOT SEND THE RATE TO A BOX THAT IS STREAMING AT IT (2026-12-20).
//
// The box has one clock, and every open used to send the rate, the second
// direction's too. On the 0204 that does harm although the rate is the same:
// recording that joined a running playback silenced it until the recording
// ended, at 176.4 kHz in 10 of 12 starts and at 192 in 6 of 8, none of 36
// without the command; playback that joined a recording cut the recording
// for a moment even at 96 kHz, 8 of 8. No USB error shows it.
// docs/findings.md, section 7.
//
// 1 = leave it out. BOTH must hold: the other direction streams at this rate
// now (its engine's stream event, from any process), and the box itself
// reports the rate. Anything else sends it, as always - a box just switched
// on must be told its rate once (the 0202 and the Tracker Pre are noise
// without it), and then nothing streams it yet.
//
// Not asked by the iso chain's cure in EngineRun, whose alt cycle and
// rate-set are the measured remedy for a stalled stream.
static int RateHeldByOther(EmuTransport* t, unsigned int path_hash, int iface, UCHAR rate_id) {
    char  name[64];
    UCHAR now = 0xFF;
    if (!path_hash) return 0;
    EmuBoxStreamEventNameA(path_hash, iface == 1 ? 2 : 1, rate_id, name, sizeof(name));
    if (!EmuEventExists(name)) return 0;
    if (GetRateID(t, &now) != EMU_TR_OK || now != rate_id) return 0;
    fprintf(stderr, "engine: rate_id=%u not sent again - the box streams at it\n", rate_id);
    return 1;
}

// quirks.c:1731-1767 set_format_emu_quirk — UAC1 SET_CUR to EU 12, selector 0x03.
static int SetRateID(EmuTransport* t, UCHAR rate_id) {
    EmuSetupPacket su;
    UCHAR payload = rate_id;
    su.bmRequestType = 0x21;        // OUT | CLASS | INTERFACE
    su.bRequest      = 0x01;        // UAC_SET_CUR
    su.wValue        = 0x0300;      // CLOCK_RATE_SELECTOR=3, channel 0
    su.wIndex        = 0x0C00;      // entity 12, iface 0
    su.wLength       = 1;
    if (EmuTransportControl(t, &su, &payload, 1000, NULL) != EMU_TR_OK) {
        fprintf(stderr, "engine: SET_CUR rate_id=%u failed: %u\n", rate_id,
                EmuTransportLastOsError(t));
        return 1;
    }

    // GET_CUR readback — verify the device accepted the new rate.
    UCHAR readback = 0xFF;
    if (GetRateID(t, &readback) != EMU_TR_OK) {
        fprintf(stderr, "engine: GET_CUR rate readback failed: %u (continuing)\n",
                EmuTransportLastOsError(t));
    } else {
        fprintf(stderr, "engine: SET_CUR rate_id=%u -> GET_CUR=%u %s\n",
                rate_id, readback, (readback == rate_id) ? "MATCH" : "MISMATCH");
    }
    return 0;
}

int EngineSetExtensionUnit(const wchar_t* device_path,
                           unsigned char entity, unsigned char selector,
                           const void* data, unsigned int len) {
    EmuSetupPacket su;
    UCHAR payload[8];
    if (!data || len == 0 || len > 8) return 1;
    if (!device_path || !device_path[0]) return 1;   // explicit path only, as before

    EmuTransport* t = EmuTransportOpen(device_path, NULL);
    if (!t) return 1;

    su.bmRequestType = 0x21;                          // OUT | CLASS | INTERFACE
    su.bRequest      = 0x01;                          // UAC_SET_CUR
    su.wValue        = (USHORT)((selector << 8) | 0); // channel 0 = master
    su.wIndex        = (USHORT)((entity   << 8) | 0); // interface 0
    su.wLength       = (USHORT)len;
    memcpy(payload, data, len);

    const int ok  = (EmuTransportControl(t, &su, payload, 1000, NULL) == EMU_TR_OK);
    const unsigned err = ok ? 0 : EmuTransportLastOsError(t);
    EmuTransportClose(t);
    if (!ok) {
        // A STALL lands here too. Most often that means the wrong wLength,
        // not a missing control — see the header note.
        fprintf(stderr, "engine: SET_CUR(EU %u, sel 0x%02X, %u B) failed: %u\n",
                entity, selector, len, err);
        return 1;
    }
    return 0;
}

int EngineGetExtensionUnit(const wchar_t* device_path,
                           unsigned char entity, unsigned char selector,
                           void* out, unsigned int len) {
    EmuSetupPacket gs;
    if (!out || len == 0 || len > 0xFFFF) return 1;
    if (!device_path || !device_path[0]) return 1;   // explicit path only, as before

    EmuTransport* t = EmuTransportOpen(device_path, NULL);
    if (!t) return 1;

    gs.bmRequestType = 0xA1;                           // IN | CLASS | INTERFACE
    gs.bRequest      = 0x81;                           // UAC_GET_CUR
    gs.wValue        = (USHORT)((selector << 8) | 0);
    gs.wIndex        = (USHORT)((entity   << 8) | 0);
    gs.wLength       = (USHORT)len;

    unsigned got = 0;
    const int ok = (EmuTransportControl(t, &gs, out, 1000, &got) == EMU_TR_OK);
    EmuTransportClose(t);
    return (ok && got >= len) ? 0 : 1;
}

int EngineResetDevice(const wchar_t* device_path) {
    int oe = 0;
    EmuTransport* t = (device_path && device_path[0])
                          ? EmuTransportOpen(device_path, &oe) : NULL;   // explicit path only, as before
    if (!t) {
        fprintf(stderr, "engine: reset — cannot open %ls (err %d)\n",
                device_path ? device_path : L"(first device)", oe);
        return 1;
    }
    const int ok  = (EmuTransportResetDevice(t) == EMU_TR_OK);
    const unsigned err = ok ? 0 : EmuTransportLastOsError(t);
    EmuTransportClose(t);
    if (!ok) {
        fprintf(stderr, "engine: RESET_DEVICE failed: %u\n", err);
        return 1;
    }
    return 0;
}

// =====================================================================
// URB fill / submit
// =====================================================================

static ULONG FillURB(EmusbkEngine* eng, URB_SLOT* slot) {
    memset(slot->req, 0, EMU_ISO_REQUEST_SIZE(eng->packets_per_urb));
    slot->req->PipeId          = eng->cfg->pipeId;
    slot->req->NumberOfPackets = (USHORT)eng->packets_per_urb;
    slot->req->Flags           = EMU_ISO_FLAG_NONE;

    const UINT bpf = BytesPerFrame(eng->cfg);

    if (CfgIsIn(eng->cfg)) {
        // Recording: pre-allocate max-size slots; device fills.
        ULONG offset = 0;
        for (int i = 0; i < eng->packets_per_urb; i++) {
            slot->req->Packets[i].Offset = offset;
            offset += eng->cfg->pktMaxBytes;
        }
        return offset;
    }

    UINT urb_frames = 0;
    if (eng->uniform_urb) urb_frames = EpStateNextPacketFrames(&eng->ep_out);

    ULONG offset = 0;
    for (int i = 0; i < eng->packets_per_urb; i++) {
        UINT  frames = eng->uniform_urb ? urb_frames : EpStateNextPacketFrames(&eng->ep_out);
        ULONG bytes  = frames * bpf;
        slot->req->Packets[i].Offset = offset;
        if (eng->cb) {
            // Caller fills `bytes` of audio into slot->audio + offset.
            // Returning non-zero requests engine shutdown after current URB.
            // Also zero the slot first so a non-filling callback (e.g. ASIO
            // host stalled mid-seek) plays silence rather than stale audio.
            memset(slot->audio + offset, 0, bytes);
            if (eng->cb(eng->cb_user, slot->audio + offset, bytes, frames) != 0) {
                eng->stop_requested = 1;
            }
        } else {
            memset(slot->audio + offset, 0, bytes);
        }

        if (eng->trace_left > 0) {
            EngTrace("[emusbk_engine]   fill pkt%d frames=%u bytes=%lu "
                     "freqm=%u phase=%u\n",
                     i, frames, (unsigned long)bytes,
                     eng->ep_out.freqm, eng->ep_out.phase);
        }
        offset += bytes;
    }
    return offset;
}

static int SubmitURB(EmusbkEngine* eng, URB_SLOT* slot, ULONG bytesToSend) {
    int r;
    int injected = 0;
    slot->inFlight = TRUE;
    slot->seq      = ++eng->submit_seq;
    if (eng->fault_every > 0 && (++eng->fault_n % (unsigned)eng->fault_every) == 0) {
        r = EMU_TR_FAIL;                      // injected: never reaches the driver
        injected = 1;
    } else {
        r = EmuIsoSubmit(eng->tr, slot->io, slot->req,
                         (ULONG)EMU_ISO_REQUEST_SIZE(eng->packets_per_urb),
                         slot->audio, bytesToSend);
    }
    if (r != EMU_TR_OK) {
        // A refused submit is an errored URB that never flew. Count it
        // where the completion errors are counted, and feed the same
        // consecutive-error net, so a device that refuses everything is
        // declared lost the way one that fails everything is. The slot
        // stays out of the wait set (its event is reset) until RearmSlots
        // puts it back.
        EngCountDataError(eng);
        eng->consec_errors++;
        if (eng->stats.data_urbs_errored < 10) {
            fprintf(stderr, "engine: SubmitURB failed: %s%u\n",
                    injected ? "injected " : "",
                    injected ? 0u : EmuTransportLastOsError(eng->tr));
        }
        slot->inFlight = FALSE;
        return 1;
    }
    return 0;
}

#ifdef _WIN32
// =====================================================================
// URBS IN SUBMISSION ORDER (2026-11-20)
//
// WaitForMultipleObjects hands back the LOWEST finished index, and after a
// late wake - two URBs done at once, the slots wrapped - that is not the
// oldest: 1 ms of capture was delivered out of order (measured, frame
// 5162320's packets before 5162319's in an ordinary session). EngOldestDone
// takes the oldest in flight when it is done or nearly so.
//
// NOT DONE HERE, tried and withdrawn the same day: filling the USB frames a
// stalled or re-based chain left uncovered with silence (IN) and a skip
// (OUT), by StartFrame. The frame numbers do not say how much audio was
// lost: after missed polls a 0404 keeps part of it in its own buffer and
// sends it late - measured with induced 12 ms engine stalls, each box's
// input came out 45-165 frames LONGER than the frames it was filled for,
// and the round trip walked +15 ms in a minute (unfilled, the safety net
// keeps pulling it back). In the natural 5 ms burst the same box dropped
// all 240 frames. A fill needs to know which, and nothing on the wire says.
//
// Windows only: the usbfs transport is unchanged until it is checked there.
// =====================================================================

#ifdef EMU_DEBUG
#pragma comment(lib, "advapi32.lib")
// DEBUG BUILDS ONLY - a test hook, read once per run from
// HKCU\Software\emusbk\Debug (the hub service is started through Explorer,
// so an environment variable would not reach it): EngineStall (REG_SZ
// "every_ms,stall_ms") - this engine's thread sleeps stall_ms about every
// every_ms, each engine at its own times, which is how a real "iso chain
// behind" starts (a thread off the CPU longer than its URB queue).
static void EngDebugHooks(int* every_ms, int* stall_ms) {
    wchar_t s[64];
    DWORD   cb = sizeof(s);
    *every_ms = *stall_ms = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\emusbk\\Debug", L"EngineStall",
                     RRF_RT_REG_SZ, NULL, s, &cb) == ERROR_SUCCESS) {
        if (swscanf_s(s, L"%d,%d", every_ms, stall_ms) != 2 || *every_ms < 100 ||
            *stall_ms <= 0 || *stall_ms > 1000) {
            *every_ms = *stall_ms = 0;
        }
    }
}
#endif

// The URB to take next, `u` being one that is finished: the OLDEST in
// flight. When that is not `u` it is waited for, briefly - the stack
// completes a chain in order, so an older one is done or a few microseconds
// from it (checked without waiting, the older one read "not done" and came
// after). Past the wait `u` is taken, as before.
static int EngOldestDone(EmusbkEngine* eng, int u) {
    int oldest = -1;
    for (int i = 0; i < eng->urbs_in_flight; i++) {
        const URB_SLOT* s = &eng->slots[i];
        if (!s->inFlight) continue;
        if (oldest < 0 || s->seq < eng->slots[oldest].seq) oldest = i;
    }
    if (oldest < 0 || oldest == u) return u;
    EmuIsoSlot* one = eng->slots[oldest].io;
    return EmuIsoWaitAny(&one, 1, 2) == 0 ? oldest : u;
}
#endif

static void FillFb(FB_SLOT* fb) {
    memset(fb->req, 0, EMU_ISO_REQUEST_SIZE(FB_PACKETS_PER_URB));
    fb->req->PipeId          = FB_PIPE_ID;
    fb->req->NumberOfPackets = FB_PACKETS_PER_URB;
    fb->req->Flags           = EMU_ISO_FLAG_NONE;
    for (int i = 0; i < FB_PACKETS_PER_URB; i++) {
        fb->req->Packets[i].Offset = (ULONG)i * FB_BYTES_PER_PACKET;
    }
}

static int SubmitFb(EmusbkEngine* eng, FB_SLOT* fb) {
    fb->inFlight = TRUE;
    if (EmuIsoSubmit(eng->tr, fb->io, fb->req,
                     (ULONG)EMU_ISO_REQUEST_SIZE(FB_PACKETS_PER_URB),
                     fb->buf, FB_URB_BYTES) != EMU_TR_OK) {
        eng->stats.fb_urbs_errored++;
        if (eng->stats.fb_urbs_errored < 10) {
            fprintf(stderr, "engine: SubmitFb failed: %u\n", EmuTransportLastOsError(eng->tr));
        }
        fb->inFlight = FALSE;
        return 1;
    }
    return 0;
}

// Put every slot that is not in flight back into flight.
//
// THE SHRINKING PIPELINE. A submit that fails leaves its slot with the
// event reset, so WaitForMultipleObjects never returns it again, and
// nothing else ever touched it: the pipeline ran one URB shallower for
// each failure and NOTHING reported it - the completion counters only
// see URBs that flew, and the feedback URBs kept the wait loop turning
// so not even the 1 s timeout fired. Measured 2026-09-08 on a 0204 with
// every 50th submit refused: 8 refusals in the first 400 ms, then
// 39 URBs/s instead of 997 for the rest of the run, with the stats
// reporting zero errors (audit item E2).
//
// Called at the top of every wait, which is within a millisecond of any
// failure while the pipeline is alive. Returns how many data slots are
// in flight afterwards: zero means the pipeline is dead, and the caller
// stops rather than waiting on an empty set until the run time expires.
static int RearmSlots(EmusbkEngine* eng) {
    int live = 0;
    for (int u = 0; u < eng->urbs_in_flight; u++) {
        URB_SLOT* slot = &eng->slots[u];
        if (!slot->inFlight) {
            ULONG bytes = FillURB(eng, slot);
            if (SubmitURB(eng, slot, bytes) == 0) {
                eng->rearmed++;
                if (eng->rearmed <= 10) {
                    fprintf(stderr, "engine: re-armed URB[%d]\n", u);
                }
            }
        }
        if (slot->inFlight) live++;
    }
    for (int u = 0; u < eng->num_fb_active; u++) {
        FB_SLOT* fb = &eng->fbs[u];
        if (!fb->inFlight) {
            FillFb(fb);
            SubmitFb(eng, fb);
        }
    }
    return live;
}

// =====================================================================
// Public API
// =====================================================================

// Internal: EngineOpen + EngineOpenByPath share everything except how the
// device handle is acquired. `device_path` may be NULL — in that case we
// fall back to "first emusbk-bound device CM enumerates."
static EmusbkEngine* EngineOpenInternal(const EmusbkEngineCfg* cfg,
                                        const wchar_t* device_path,
                                        EmusbkPacketCb cb, void* user) {

    EngineSetLastOpenError(0);   // fresh attempt; see EngineLastOpenError
    if (!cfg) { fprintf(stderr, "engine: NULL cfg\n"); return NULL; }
    const ALT_CFG* a = FindAlt(cfg->iface, cfg->alt);
    if (!a) {
        fprintf(stderr, "engine: no alt cfg for iface=%u alt=%u\n", cfg->iface, cfg->alt);
        return NULL;
    }
    // The table has no device dimension, but alt numbering does: alt 11
    // is 4-channel/44.1k on the 0404 and 2-channel/48k on the Tracker
    // Pre. Taking the row on trust would hand back packet sizes for a
    // different format — audio that streams and is wrong, which is far
    // harder to diagnose than a refusal. Reject when the row disagrees
    // with what the caller says it asked for.
    if (cfg->rate_id >= 0 && a->rate_id_emu != (UCHAR)cfg->rate_id) {
        fprintf(stderr,
                "engine: alt %u/%u is rate_id %u, caller expected %d "
                "(alt numbering differs per device)\n",
                cfg->iface, cfg->alt, a->rate_id_emu, cfg->rate_id);
        return NULL;
    }
    if (cfg->expect_channels > 0 &&
        a->bNrChannels != (UCHAR)cfg->expect_channels) {
        fprintf(stderr,
                "engine: alt %u/%u is %u-channel, caller expected %d "
                "(alt numbering differs per device)\n",
                cfg->iface, cfg->alt, a->bNrChannels, cfg->expect_channels);
        return NULL;
    }

    EmusbkEngine* eng = (EmusbkEngine*)calloc(1, sizeof(*eng));
    if (!eng) return NULL;
    eng->cfg          = a;
    eng->user_cfg     = *cfg;
    eng->cb           = cb;
    eng->cb_user      = user;
    eng->uniform_urb  = cfg->uniform_urb;

    // Default packets-per-URB matches the "1 ms per URB" rule and Windows USBD's
    // "URB ≥ 1 USB frame" minimum (1 packet at HS-4, 2 packets at HS-3).
    if (cfg->packets_per_urb > 0) {
        eng->packets_per_urb = cfg->packets_per_urb;
    } else {
        eng->packets_per_urb = a->bIntervalIs1ms ? 1 : 2;
    }
    if (eng->packets_per_urb < 1 || eng->packets_per_urb > 32) {
        fprintf(stderr, "engine: packets_per_urb out of range (1..32)\n");
        free(eng);
        return NULL;
    }
    if (!a->bIntervalIs1ms && eng->packets_per_urb < 2) {
        fprintf(stderr, "engine: packets_per_urb=1 not allowed at HS-3 alt %u (URB must span ≥1 USB frame)\n", a->alt);
        free(eng);
        return NULL;
    }

    // Auto-default pkt_offset_adj: 4 for HS-3 IN, 0 otherwise. See header for
    // the rationale (ALSA quirks.c:1766 + observed +4 unaccounted bytes in
    // every HS-3 alt's pktMaxBytes).
    if (cfg->pkt_offset_adj >= 0) {
        eng->pkt_offset_adj = cfg->pkt_offset_adj;
    } else {
        eng->pkt_offset_adj = (CfgIsIn(a) && !a->bIntervalIs1ms) ? 4 : 0;
    }

    // Pipeline depth (URBs in flight). Default 8 if unspecified, clamped to
    // [2..MAX_URBS_IN_FLIGHT].
    eng->urbs_in_flight = (cfg->urbs_in_flight > 0)
                        ? cfg->urbs_in_flight : DEFAULT_URBS_IN_FLIGHT;
    if (eng->urbs_in_flight < 2)                  eng->urbs_in_flight = 2;
    if (eng->urbs_in_flight > MAX_URBS_IN_FLIGHT) eng->urbs_in_flight = MAX_URBS_IN_FLIGHT;

    eng->tr = EmuTransportOpen(device_path, NULL);
    if (!eng->tr) {
        free(eng);
        return NULL;
    }

    // ALSA init order: deselect → engage target alt → SET_CUR rate-id.
    SetAlt(eng->tr, a->iface, 0);
    {
        int alt_err = SetAlt(eng->tr, a->iface, a->alt);
        if (alt_err != 0) {
            // Record WHY. SetAlt already distinguishes "another client owns
            // this interface" (ERROR_SHARING_VIOLATION) from transient USB
            // failures, but returning a bare NULL threw that away and left
            // every caller reporting a generic "open failed" — which is what
            // made "the mixer is holding this device" look like a driver bug.
            EngineSetLastOpenError(alt_err);
            EmuTransportClose(eng->tr);
            free(eng);
            return NULL;
        }
    }
    int rate_err = 0;
    eng->path_hash = (device_path && device_path[0]) ? EmuFnv1aHashW(device_path) : 0;
    if (cfg->rate_id >= 0) {
        if (!RateHeldByOther(eng->tr, eng->path_hash, a->iface, (UCHAR)cfg->rate_id)) {
            rate_err = SetRateID(eng->tr, (UCHAR)cfg->rate_id);
        }
        eng->rate_ok = (rate_err == 0);
    }

    {
        char  t[16] = {0};
        unsigned n = EmuGetEnv("EMUSBK_ENGINE_TRACE", t, sizeof(t));
        eng->trace_left = n ? atoi(t) : 0;
        n = EmuGetEnv("EMUSBK_ENGINE_FAULT_SUBMIT", t, sizeof(t));
        eng->fault_every = n ? atoi(t) : 0;
        if (eng->fault_every > 0) {
            fprintf(stderr, "engine: FAULT INJECTION - refusing every %d%s submit\n",
                    eng->fault_every, eng->fault_every == 2 ? "nd" :
                    eng->fault_every == 3 ? "rd" : "th");
        }
        if (eng->trace_left > 0) {
            EngTrace("[emusbk_engine] OPEN iface=%u alt=%u rate_id=%d "
                     "(SetRateID err=%d) ch=%u pkts/urb=%d urbs=%d "
                     "freqn=%u freqm=%u has_sync=%d maxframesize=%u\n",
                     a->iface, a->alt, cfg->rate_id, rate_err,
                     a->bNrChannels, eng->packets_per_urb,
                     eng->urbs_in_flight, eng->ep_out.freqn,
                     eng->ep_out.freqm, eng->ep_out.has_sync,
                     eng->ep_out.maxframesize);
        }
    }

    // Init EpState for synced/unsynced packet sizing.
    EpStateInit(&eng->ep_out, a);
    if (cfg->no_sync) eng->ep_out.has_sync = 0;

    // Worst-case URB size.
    //   recording: packets * pktMaxBytes (device decides actual length)
    //   playback:  packets * MAXFRAMESIZE * bytes_per_frame
    //
    // It must be maxframesize, not packsize[1]. Those are equal at fractional
    // rates but NOT at integer ones (48 k stereo: packsize[1] = 48 frames,
    // maxframesize = 49), and EpStateSyncedNext clamps to maxframesize — so a
    // feedback value above nominal legitimately produces a packet one frame
    // larger than packsize[1] and FillURB would write past the slot.
    eng->urbBytesMax = CfgIsIn(a)
        ? (ULONG)eng->packets_per_urb * a->pktMaxBytes
        : (ULONG)eng->packets_per_urb * eng->ep_out.maxframesize * BytesPerFrame(a);
    eng->reqSize   = (ULONG)EMU_ISO_REQUEST_SIZE(eng->packets_per_urb);
    eng->fbReqSize = (ULONG)EMU_ISO_REQUEST_SIZE(FB_PACKETS_PER_URB);

    for (int u = 0; u < eng->urbs_in_flight; u++) {
        eng->slots[u].req   = (EmuIsoRequest*)calloc(1, eng->reqSize);
        eng->slots[u].audio = (UCHAR*)calloc(1, eng->urbBytesMax);
        eng->slots[u].io    = EmuIsoSlotCreate(eng->tr);
        eng->waitS[u] = eng->slots[u].io;
        // Bail out here rather than let FillURB memset a NULL slot, or let
        // the wait spin on a NULL slot for the whole run.
        if (!eng->slots[u].req || !eng->slots[u].audio || !eng->slots[u].io) {
            fprintf(stderr, "engine: URB slot %d allocation failed\n", u);
            EngineClose(eng);
            return NULL;
        }
    }

    eng->num_fb_active = CfgIsIn(a) ? 0 : NUM_FB_URBS;
    if (!CfgIsIn(a)) {
        for (int u = 0; u < NUM_FB_URBS; u++) {
            eng->fbs[u].req   = (EmuIsoRequest*)calloc(1, eng->fbReqSize);
            eng->fbs[u].buf   = (UCHAR*)calloc(1, FB_URB_BYTES);
            eng->fbs[u].io    = EmuIsoSlotCreate(eng->tr);
            eng->waitS[eng->urbs_in_flight + u] = eng->fbs[u].io;
            // Same bail-out as the data slots above, for the same two
            // reasons: FillFb would memset a NULL request, and the run
            // loop would wait on a NULL slot (audit E1).
            if (!eng->fbs[u].req || !eng->fbs[u].buf || !eng->fbs[u].io) {
                fprintf(stderr, "engine: feedback slot %d allocation failed\n", u);
                EngineClose(eng);
                return NULL;
            }
        }
    }

    return eng;
}

EmusbkEngine* EngineOpen(const EmusbkEngineCfg* cfg, EmusbkPacketCb cb, void* user) {
    return EngineOpenInternal(cfg, /*device_path=*/NULL, cb, user);
}

EmusbkEngine* EngineOpenByPath(const EmusbkEngineCfg* cfg,
                               const wchar_t* device_path,
                               EmusbkPacketCb cb, void* user) {
    if (!device_path || !device_path[0]) {
        fprintf(stderr, "engine: EngineOpenByPath called with empty path\n");
        return NULL;
    }
    return EngineOpenInternal(cfg, device_path, cb, user);
}

void EngineRequestStop(EmusbkEngine* eng) {
    if (!eng) return;
    // The flag alone is enough: the run loop's WaitForMultipleObjects
    // has a 1 s timeout, so it re-tests this even when no URB ever
    // completes. Deliberately NOT CancelIoEx here - that belongs to
    // EngineClose, which owns the drain and knows the buffers are about
    // to be freed. Cancelling from another thread while the loop is
    // still reading completions would race that drain for no gain.
    eng->stop_requested = 1;
}

void EngineClose(EmusbkEngine* eng) {
    if (!eng) return;

    // Callers are expected to stop their worker and join it before closing.
    // This is the backstop for the ones that don't: EngineRun's loop reads
    // the slot buffers and the device handle we are about to free, so ask
    // it to leave and give it a bounded window to do so.
    eng->stop_requested = 1;
    for (int spin = 0; eng->in_run && spin < 3000; spin++) EmuSleepMs(1);
    if (eng->in_run) {
        // Freeing now would pull the buffers out from under a live URB
        // loop. Leak the engine instead — one allocation beats an AV.
        fprintf(stderr, "engine: EngineClose while EngineRun is active - leaking\n");
        return;
    }

    if (eng->tr) {
        // Cancel any in-flight URBs and wait deterministically for each to
        // actually complete before freeing the buffers they reference.
        // Using a fixed Sleep is brittle: the kernel may need longer under
        // load and we'd free memory the device is still DMA-ing into.
        // A blocking reap waits until the driver signals the completion —
        // guaranteed safe.
        EmuIsoCancelAll(eng->tr);
        for (int u = 0; u < eng->urbs_in_flight; u++) {
            if (eng->slots[u].inFlight) {
                EmuIsoResult(eng->tr, eng->slots[u].io, 1, NULL);
                eng->slots[u].inFlight = FALSE;
            }
        }
        for (int u = 0; u < eng->num_fb_active; u++) {
            if (eng->fbs[u].inFlight) {
                EmuIsoResult(eng->tr, eng->fbs[u].io, 1, NULL);
                eng->fbs[u].inFlight = FALSE;
            }
        }
        // Park the interface. NOT the cause of the teardown click.
        //
        // Closing a stream makes these converters pop, and it is not in
        // the audio - the samples are silence well before it, and the
        // pop follows the teardown rather than the last sample (measured
        // 2026-09-08: deferring the teardown moved the pop with it).
        // Parking here was the obvious suspect, since dropping to the
        // zero-bandwidth alt is what mutes the codec. It is not: closing
        // with the interface LEFT on its streaming alt clicked exactly
        // the same, on the mixer path and the direct route alike.
        //
        // WHAT IT IS, ON THE 0204 AND THE 0404: the device clicks when
        // its iso stream STOPS, and that is all. Measured 2026-09-08
        // across every path - an ASIO host straight to the hardware ASIO
        // entry clicks the moment it is stopped; through a virtual
        // endpoint, or through the mixer, it clicks about half a second
        // later, which is just how long the supervisor takes to notice
        // and close the engine. With nothing playing there is no engine,
        // nothing stops, and nothing clicks.
        //
        // THE TRACKER PRE IS NOT THE SAME DEVICE HERE, and it is what
        // proves the above is a property of the hardware and not of this
        // code. It clicks IMMEDIATELY on BOTH routes - direct, and
        // through the mixer - although the mixer route runs the same
        // supervisor and closes the engine just as late. The delay is
        // ours; where it does not appear, the click is not waiting on
        // our close. The Tracker Pre mutes on the DATA, not on the
        // stream: a stopped player is padded with exact zeros, the hw
        // callback hands out silence once the ring starves, and the wire
        // carries digital zero for the rest of the tick with the stream
        // still running. That is a converter auto-muting on zero-detect.
        //
        // Which splits what can be done about it:
        //   - 0204 / 0404: the mute follows the close, so nothing in the
        //     audio can reach it - there are no packets after the close
        //     to put anything in. Only not closing avoids it.
        //   - Tracker Pre: the mute fires WHILE packets are still
        //     flowing, so an idle dither would reach it. Not closing
        //     would not.
        //
        // Ruled out along the way, each by direct test: parking the alt
        // (closing with the interface left on its streaming alt clicked
        // the same), and anything in the audio data on the 0204, for the
        // reason just given.
        //
        // THE ONE-LINE PROOF, if this is ever doubted again: the click
        // does not change level with the device's gain. Everything we
        // send passes through that gain and scales with it, so a click
        // that ignores it is downstream of the converter's own output
        // stage - it is the analogue side being muted, not a sample.
        //
        // The only thing that avoids it is never stopping: the panel's
        // "Reserve device when idle". That is avoidance, not a fix, and
        // it is deliberately optional.
        SetAlt(eng->tr, eng->cfg->iface, 0);
    }
    for (int u = 0; u < eng->urbs_in_flight; u++) {
        free(eng->slots[u].req);
        free(eng->slots[u].audio);
        EmuIsoSlotDestroy(eng->slots[u].io);
    }
    if (eng->num_fb_active > 0) {
        for (int u = 0; u < NUM_FB_URBS; u++) {
            free(eng->fbs[u].req);
            free(eng->fbs[u].buf);
            EmuIsoSlotDestroy(eng->fbs[u].io);
        }
    }
    if (eng->tr) EmuTransportClose(eng->tr);    // after the slots: they belong to it
    free(eng);
}

// MMCSS registration for the URB submit loop.
//
// THREAD_PRIORITY_TIME_CRITICAL in a normal-priority process is base
// priority 15: the top of the NORMAL range, but still below every
// real-time thread and merely EQUAL to any other TIME_CRITICAL thread
// competing with us. MMCSS "Pro Audio" puts the thread in the real-time
// range instead, above all normal-class threads, and the service
// guarantees multimedia work a share of the CPU and handles priority
// inversion. It is what the Windows audio stack itself uses.
//
// Loaded DYNAMICALLY rather than linked. This file is compiled into ten
// different targets (the DLL, the panel, the harness and six probes),
// and adding avrt.lib to ten build scripts is a change that breaks one
// of them quietly. GetProcAddress costs one call per stream and cannot
// break a build that does not know about it.
//
// Failure is not an error: the priority raise still applies, which is
// what stopped the stalls on 2026-08-24. This is the stronger guarantee
// on top, not the fix itself.
//
// The priority raise is part of the SAME call, deliberately. Split
// into two, a caller takes one and forgets the other - which is
// exactly how the bridge agent's render and capture pumps ended up
// with neither (2026-08-24: 133 starved periods during a Lightroom
// launch, heard as clicks, while the engine thread beside them was
// already time-critical).
//
// The mechanics live in emusbk_os.h (EmuThreadRealtime); this is the
// engine's name for them, kept because every consumer calls it.
//
// THE REFUSALS ARE COUNTED, because "failure is not an error" also made it
// invisible: MMCSS disabled or its task table full, and every audio thread
// ran on TIME_CRITICAL alone with nothing anywhere to say so. A GAUGE, not a
// total - audio threads running NOW without real-time scheduling - held here
// so no caller can forget it: +1 when the join is refused, -1 when that
// thread leaves (a NULL task is exactly a refused join). One per MODULE that
// compiles this file: the hub service has two, its DLL's (the hub's threads)
// and its own (the bridge agents'), and publishes both
// (docs/windows-hubd-plan.md, step 7).
static volatile LONG g_audio_threads_not_rt = 0;

HANDLE EmusbkAudioThreadJoin(void) {
    const HANDLE h = (HANDLE)EmuThreadRealtime();
    if (!h) InterlockedIncrement(&g_audio_threads_not_rt);
    return h;
}

void EmusbkAudioThreadLeave(HANDLE h) {
    if (h) EmuThreadRealtimeRevert((void*)h);
    else   InterlockedDecrement(&g_audio_threads_not_rt);
}

int EmusbkAudioThreadsNotRealtime(void) {
    const LONG n = InterlockedCompareExchange(&g_audio_threads_not_rt, 0, 0);
    return n > 0 ? (int)n : 0;
}

int EngineRun(EmusbkEngine* eng, double seconds) {
    // THE URB SUBMIT LOOP IS AN AUDIO THREAD. Raise it here, not in the
    // callers, because the callers kept forgetting: the ASIO workers set
    // TIME_CRITICAL before calling in, but HubPumpWorker, HubDestWorker,
    // HubCaptureWorker and the bridge's BridgeHwThreadProc all ran this
    // at NORMAL priority. Every hub and bridge path to hardware was
    // therefore submitting 0.5 ms iso URBs against ordinary UI work.
    //
    // The symptom was 'iso chain behind (8 URBs moved 0 bytes)': the
    // sequential StartFrame chain slips past the current USB frame while
    // the thread is off the CPU, and every URB in flight then completes
    // instantly carrying nothing. Found 2026-08-24 by the user observing
    // that MOVING THE MOUSE INTO A PLAYER'S WINDOW produced a stall -
    // a load that small cannot disturb a properly prioritised thread,
    // and that observation is what turned a packet-size hypothesis into
    // a scheduling diagnosis.
    //
    // Priority only, deliberately: timeBeginPeriod would pull winmm
    // into every consumer of this engine, and the loop waits on
    // OVERLAPPED events rather than Sleep, so timer granularity is
    // not what is hurting it.
    EmuThreadSetTimeCritical();
    if (!eng) return -1;
    if (InterlockedCompareExchange(&eng->in_run, 1, 0) != 0) {
        fprintf(stderr, "engine: EngineRun is already active on this engine\n");
        return -1;
    }
    // Joined after the early returns above, so neither of them has a task
    // to revert. Released at the single exit at the end of the function.
    HANDLE mmcss = EmusbkAudioThreadJoin();
    EngTrace(mmcss ? "[emusbk_engine] MMCSS Pro Audio: joined\n"
                   : "[emusbk_engine] MMCSS Pro Audio: unavailable, "
                     "TIME_CRITICAL only\n");
    eng->stop_requested = 0;   // reset on entry so EngineRun is re-callable
    // Also reset the consecutive-error saturation counter — a previous run
    // that ended via clean stop shouldn't poison a fresh run with stale
    // error state and trip device_lost prematurely.
    eng->consec_errors = 0;
    eng->had_clean     = 0;      // each run has its own start transient
    // The debug stall hook (EngDebugHooks), read afresh with every run.
    eng->dbg_stall_every_ms = eng->dbg_stall_ms = 0;
    eng->dbg_last_done = 0;
    eng->dbg_gap_said  = 0;
#if defined(_WIN32) && defined(EMU_DEBUG)
    EngDebugHooks(&eng->dbg_stall_every_ms, &eng->dbg_stall_ms);
    if (eng->dbg_stall_every_ms > 0) {
        // Each engine at its own times: offset by where it lives.
        eng->dbg_stall_next = GetTickCount64() + (ULONGLONG)eng->dbg_stall_every_ms +
                              (ULONGLONG)(((ULONG_PTR)eng >> 6) %
                                          (ULONG_PTR)eng->dbg_stall_every_ms);
        EngTrace("[emusbk_engine] DEBUG HOOK: %s thread stalls %d ms about every %d ms\n",
                 CfgIsIn(eng->cfg) ? "IN" : "OUT", eng->dbg_stall_ms, eng->dbg_stall_every_ms);
    }
#endif

    // A previous run exits with URBs still queued in the driver. Re-arming
    // those same slots would stack two operations on one completion, so
    // retire them first — this is what makes the re-callable contract above
    // actually hold.
    if (eng->tr) {
        int any = 0;
        for (int u = 0; u < eng->urbs_in_flight; u++) any |= eng->slots[u].inFlight;
        for (int u = 0; u < eng->num_fb_active; u++)  any |= eng->fbs[u].inFlight;
        if (any) {
            EmuIsoCancelAll(eng->tr);
            for (int u = 0; u < eng->urbs_in_flight; u++) {
                if (eng->slots[u].inFlight) {
                    EmuIsoResult(eng->tr, eng->slots[u].io, 1, NULL);
                    eng->slots[u].inFlight = FALSE;
                }
            }
            for (int u = 0; u < eng->num_fb_active; u++) {
                if (eng->fbs[u].inFlight) {
                    EmuIsoResult(eng->tr, eng->fbs[u].io, 1, NULL);
                    eng->fbs[u].inFlight = FALSE;
                }
            }
        }
    }

    // Say that this direction streams, before its first URB (RateHeldByOther).
    // Refused = the other direction sends the rate again, as it used to.
    if (eng->path_hash && eng->rate_ok) {
        char name[64];
        EmuBoxStreamEventNameA(eng->path_hash, eng->cfg->iface, eng->user_cfg.rate_id,
                               name, sizeof(name));
        EmuEventCreateNamed(&eng->stream_evt, 1, name);
    }

    // Pre-fill and submit all data URBs.
    for (int u = 0; u < eng->urbs_in_flight; u++) {
        ULONG bytes = FillURB(eng, &eng->slots[u]);
        if (SubmitURB(eng, &eng->slots[u], bytes) != 0) {
            fprintf(stderr, "engine: initial submit URB[%d] failed\n", u);
        }
    }
    // Submit feedback URBs (playback only).
    for (int u = 0; u < eng->num_fb_active; u++) {
        FillFb(&eng->fbs[u]);
        if (SubmitFb(eng, &eng->fbs[u]) != 0) {
            fprintf(stderr, "engine: initial submit FB[%d] failed\n", u);
        }
    }

    LARGE_INTEGER t0, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    LARGE_INTEGER tNow = t0;
    LONGLONG tEndTicks = t0.QuadPart + (LONGLONG)(seconds * (double)freq.QuadPart);

    const int total_wait = eng->urbs_in_flight + eng->num_fb_active;

    while (!eng->stop_requested && tNow.QuadPart < tEndTicks) {
#if defined(_WIN32) && defined(EMU_DEBUG)
        if (eng->dbg_stall_every_ms > 0 && GetTickCount64() >= eng->dbg_stall_next) {
            Sleep((DWORD)eng->dbg_stall_ms);             // the test hook (EngDebugHooks)
            eng->dbg_stall_next = GetTickCount64() + (ULONGLONG)eng->dbg_stall_every_ms / 2 +
                                  (ULONGLONG)(eng->submit_seq * 7919u %
                                              (unsigned long long)eng->dbg_stall_every_ms);
        }
#endif
        if (RearmSlots(eng) == 0) {
            fprintf(stderr, "engine: no data URB in flight after re-arm "
                            "(consec=%d) - pipeline dead\n", eng->consec_errors);
            eng->device_lost    = 1;
            eng->stop_requested = 1;
            break;
        }
        const int rc = EmuIsoWaitAny(eng->waitS, (unsigned)total_wait, 1000);
        if (rc >= 0 && rc < eng->urbs_in_flight) {
            int u = rc;
#ifdef _WIN32
            u = EngOldestDone(eng, u);       // URBS IN SUBMISSION ORDER
#endif
#if defined(_WIN32) && defined(EMU_DEBUG)
            // WHO STALLED (debug builds, 2026-11-20): a box switched off once
            // stalled the OTHER boxes' streams into "iso chain behind". This
            // thread held off (a lock, the driver) shows as a long wait
            // between completions before the zero run; the controller
            // skipping frames shows as completions on time, empty.
            {
                LARGE_INTEGER qn, qf;
                QueryPerformanceCounter(&qn);
                QueryPerformanceFrequency(&qf);
                if (eng->dbg_last_done && eng->had_clean && eng->dbg_gap_said < 40) {
                    const double ms = (double)(qn.QuadPart - eng->dbg_last_done) * 1000.0 /
                                      (double)qf.QuadPart;
                    if (ms > 4.0) {
                        eng->dbg_gap_said++;
                        EngTrace("[emusbk_engine] %s %02X: %.1f ms since the last completion "
                                 "(URB[%d] StartFrame %lu)\n",
                                 CfgIsIn(eng->cfg) ? "IN" : "OUT", eng->cfg->pipeId, ms, u,
                                 (unsigned long)eng->slots[u].req->StartFrame);
                    }
                }
                eng->dbg_last_done = qn.QuadPart;
            }
#endif
            URB_SLOT* slot = &eng->slots[u];

            ULONG got = 0;
            const int rr = EmuIsoResult(eng->tr, slot->io, 0, &got);
            const int ok = (rr == EMU_TR_OK);
            slot->inFlight = FALSE;
            slot->completes++;

            if (!ok) {
                const unsigned le = EmuTransportLastOsError(eng->tr);
                EngCountDataError(eng);
                eng->consec_errors++;
                if (eng->stats.data_urbs_errored < 10) {
                    fprintf(stderr, "engine: URB[%d] err: %u UrbStatus=%08X ErrCount=%u\n",
                            u, le, slot->req->UrbStatus, slot->req->ErrorCount);
                }
                // The same to the debugger channel: a host without a
                // console (the panel) counts these and shows nothing
                // else, and a capture that logs only the silent class
                // misses the class the start transient is in. Two hundred
                // rather than ten: the first nine of a session's errors
                // were all the 2026-09-14 capture showed, and the episode
                // under study was the tenth onwards.
                if (eng->stats.data_urbs_errored < 200) {
                    EngTrace("[emusbk_engine] %s URB[%d] err=%u UrbStatus=%08X ErrCount=%u "
                             "pkt0=%08X/%u StartFrame=%lu consec=%d\n",
                             CfgIsIn(eng->cfg) ? "IN" : "OUT", u, le,
                             slot->req->UrbStatus, slot->req->ErrorCount,
                             slot->req->Packets[0].Status, slot->req->Packets[0].Length,
                             (unsigned long)slot->req->StartFrame, eng->consec_errors);
                }
                // Detect device-disappeared conditions. The transport classes
                // ERROR_DEVICE_NOT_CONNECTED (1167), ERROR_NO_SUCH_DEVICE (433)
                // and ERROR_DEVICE_REMOVED (1617) as EMU_TR_GONE: they
                // unambiguously mean "the USB stack lost the device" —
                // unplug, hub power cycle. Surface those immediately.
                //
                // ERROR_GEN_FAILURE (31) is deliberately NOT in that class, though
                // it used to be. It is a GENERIC failure and is routinely
                // transient: measured on the Tracker Pre, the first capture URB
                // after a sample-rate change fails with err 31 while reporting
                // UrbStatus=0 and ErrorCount=0 — the transfer itself flags nothing
                // wrong, which is not what a vanished device looks like. Treating
                // it as fatal killed the whole capture session on a hiccup it
                // would have recovered from on the next URB, and because start()
                // had already succeeded the host was never told: the DAW recorded
                // digital silence with no error anywhere.
                //
                // It now falls through to the consecutive-error net below, so a
                // device that really has gone still trips it within 32 URBs
                // (~32 ms) — far too fast to matter — while a one-off recovers.
                if (rr == EMU_TR_GONE || eng->consec_errors >= 32) {
                    eng->device_lost = 1;
                    eng->stop_requested = 1;
                    fprintf(stderr, "engine: device lost (err=%u, consec=%d)\n",
                            le, eng->consec_errors);
                }
            } else if (slot->req->UrbStatus != 0 || slot->req->ErrorCount != 0) {
                // The SILENT class: the transfer succeeded as a request but
                // the URB or a packet carries an error status. Counted (the
                // panel's "USB err"), never printed - which is how 34 of
                // them in a session had no trace to explain them
                // (2026-09-14, the 0204's capture row). The first ten now
                // say what they were.
                EngCountDataError(eng);
                if (eng->stats.data_urbs_errored <= 10) {
                    EngTrace("[emusbk_engine] %s URB[%d] status: UrbStatus=%08X ErrCount=%u "
                             "got=%lu pkt0=%08X/%u pkt1=%08X/%u StartFrame=%lu\n",
                             CfgIsIn(eng->cfg) ? "IN" : "OUT", u,
                             slot->req->UrbStatus, slot->req->ErrorCount, (unsigned long)got,
                             slot->req->Packets[0].Status, slot->req->Packets[0].Length,
                             eng->packets_per_urb > 1 ? slot->req->Packets[1].Status : 0u,
                             eng->packets_per_urb > 1 ? slot->req->Packets[1].Length : 0u,
                             (unsigned long)slot->req->StartFrame);
                }
            } else {
                eng->consec_errors = 0;   // reset on a clean URB
                eng->had_clean     = 1;   // the start transient's window closes
            }
            if (eng->trace_left > 0 && !CfgIsIn(eng->cfg)) {
                eng->trace_left--;
                EngTrace("[emusbk_engine]   OUT done ok=%d got=%lu "
                         "UrbStatus=%08X ErrCount=%u StartFrame=%lu "
                         "pkt0.Status=%08X pkt0.Length=%u\n",
                         (int)ok, (unsigned long)got,
                         slot->req->UrbStatus, slot->req->ErrorCount,
                         (unsigned long)slot->req->StartFrame,
                         slot->req->Packets[0].Status,
                         slot->req->Packets[0].Length);
            }
            //
            // THE SILENT OPEN.
            //
            // An OUT URB can complete with UrbStatus 0, ErrorCount 0 and
            // ZERO BYTES TRANSFERRED. Every counter this engine keeps then
            // says healthy - URBs complete, the ring drains, the servo
            // locks - and nothing reaches the DAC, because the iso chain
            // is scheduled for USB frames that have already passed. The
            // chain never catches up on its own: measured silent for two
            // minutes on a 0204, and instantly fine on a fresh engine.
            //
            // That is what three separate code paths worked around by
            // opening the device, running it a couple of seconds, tearing
            // it down and opening it again (the hub's destinations, a
            // virtual's direct route, the bridge agent). None of them
            // could see the cause; this can.
            //
            // The cure is the one thing that re-bases the chain:
            // EMUSBK_IOCTL_RESET_PIPE sets IsFreshPipeReset, so the next
            // submission takes a new StartFrame from the CURRENT frame
            // number plus IsoStartLatency (drv_xfer_iso.c). Bounded, so a
            // genuinely dead pipe cannot turn this into a reset loop.
            //
            // BOTH DIRECTIONS. The IN chain falls behind the same way, and
            // this cure was OUT-only until 2026-09-13: measured on a 0204
            // capturing while it played, one errored IN URB, then every
            // URB completing clean with zero-length packets for the rest
            // of the run - 37.6 s of audio in 60, no message, no counter
            // moving. That is the hub's capture row "working for a while,
            // then dying", and a DAW's inputs going to digital silence
            // mid-take. What an IN URB moved is the packets' own lengths,
            // which is what the IN path below reads; `got` describes the
            // OUT side.
            ULONG moved = got;
            if (CfgIsIn(eng->cfg) && ok) {
                moved = 0;
                for (int p = 0; p < eng->packets_per_urb; p++) {
                    moved += slot->req->Packets[p].Length;
                }
            }
            if (ok && slot->req->UrbStatus == 0 && slot->req->ErrorCount == 0) {
                if (moved == 0) {
                    eng->zero_run++;
                } else {
#if defined(__APPLE__)
                    if (CfgIsIn(eng->cfg) && eng->zero_run >= 8)
                        EngTrace("[emusbk_engine] IN %02X: data back after %d empty URBs\n",
                                 eng->cfg->pipeId, eng->zero_run);
#endif
                    eng->zero_run = 0;
                    // Give the self-heal budget back once the chain has
                    // been healthy for a while.
                    //
                    // chain_resets was a LIFETIME cap: it counted up and
                    // nothing ever cleared it. Two attempts per stall
                    // episode meant a stream that stalled three times had
                    // no recovery left, and every stall after that was
                    // unrecoverable silence - URBs still completing, every
                    // counter still healthy, no audio. Found 2026-08-24 on
                    // a player -> bridge -> 0204 route that stopped and
                    // restarted every minute or so.
                    //
                    // Requiring a LONG good run keeps the property the cap
                    // existed for: a genuinely dead pipe moves no audio, so
                    // it never accumulates one and still cannot loop.
                    if (eng->chain_resets > 0 &&
                        ++eng->good_run >= EMUSBK_CHAIN_HEAL_GOOD) {
                        eng->good_run     = 0;
                        eng->chain_resets = 0;
                        EngTrace("[emusbk_engine] iso chain healthy again "
                                 "- self-heal budget restored\n");
                    }
                }
#if defined(__APPLE__)
                // ON A MAC'S CAPTURE, PACED (2026-12-01). A slave re-locking
                // after its master's rate change sends clean, EMPTY packets
                // (0.2-1.8 s at the end of a chain), and the cure below is
                // what Windows A/B'd for exactly that: without it the
                // outages were as frequent and LONGER (1.6 s vs 0.36 s,
                // CLAUDE1.md "keeps a session's rate"). At Windows' pace it
                // HUNG a 0404 on the Mac: two pipe resets and four alt
                // cycles, each with a rate SET, inside 300 ms - every one
                // switching the interface under transfers still in flight -
                // and the box answered no control request until it was
                // power-cycled. So here the steps are the same and as many,
                // but EMUSBK_MAC_CHAIN_STEP_MS apart, and the alt cycle
                // cancels this engine's own transfers first.
                int mac_wait = 0;
                if (CfgIsIn(eng->cfg) && eng->zero_run >= 8 && eng->chain_resets < 6) {
                    const unsigned long long nowm = EmuTickMs();
                    if (eng->chain_step_ms && nowm - eng->chain_step_ms < EMUSBK_MAC_CHAIN_STEP_MS)
                        mac_wait = 1;
                    else
                        eng->chain_step_ms = nowm;
                }
                if (mac_wait) {
                    // the next step when the pace allows
                } else
#endif
                if (eng->zero_run >= 8 && eng->chain_resets < 6) {
                    eng->zero_run = 0;
                    eng->chain_resets++;
                    if (eng->chain_resets <= 2) {
                        // Cheap remedy first: re-base the frame chain.
                        EngTrace("[emusbk_engine] iso chain behind (8 URBs moved "
                                 "0 bytes) - RESET_PIPE %02X, attempt %d\n",
                                 eng->cfg->pipeId, eng->chain_resets);
                        if (EmuTransportResetPipe(eng->tr, eng->cfg->pipeId) != EMU_TR_OK) {
                            EngTrace("[emusbk_engine] RESET_PIPE failed err=%u\n",
                                     EmuTransportLastOsError(eng->tr));
                        }
                    } else {
                        // Escalation: put the DEVICE through the same
                        // transition a reopen would. This is what the three
                        // "open it, wait, tear it down, open it again"
                        // workarounds were really doing - the handle was
                        // never the point, the alt cycle and rate-set were.
                        // Doing it here costs no silence: the URBs keep
                        // flowing, where a reopen cost ~50 ms every time it
                        // ran, needed or not.
                        //
                        // Same order as the open path, which is ALSA's:
                        // deselect, engage, then set the rate. Reversing the
                        // last two leaves the clock unstable.
                        EngTrace("[emusbk_engine] iso chain still behind after "
                                 "%d resets - cycling alt %u/%u\n",
                                 eng->chain_resets - 1, eng->cfg->iface,
                                 eng->cfg->alt);
#if defined(__APPLE__)
                        EmuIsoCancelAll(eng->tr);   // never switch the alt under live transfers
#endif
                        SetAlt(eng->tr, eng->cfg->iface, 0);
                        SetAlt(eng->tr, eng->cfg->iface, eng->cfg->alt);
                        if (eng->user_cfg.rate_id >= 0) {
                            SetRateID(eng->tr, (UCHAR)eng->user_cfg.rate_id);
                        }
                    }
                }
            }
            eng->stats.data_urbs_completed++;

            // For IN URBs, accumulate received-byte sum from per-packet lengths;
            // also call user callback to consume the audio.
            if (CfgIsIn(eng->cfg) && ok) {
                ULONG recv = 0;
                for (int p = 0; p < eng->packets_per_urb; p++) {
                    USHORT pktLen = slot->req->Packets[p].Length;
                    USHORT pktSt  = slot->req->Packets[p].Status;
                    ULONG  pktOff = slot->req->Packets[p].Offset;
                    recv += pktLen;
                    // Offset/Length come back from the driver+USBD. Anything
                    // that would reach past this slot's audio allocation is
                    // dropped rather than handed to the callback.
                    if ((ULONGLONG)pktOff + pktLen > (ULONGLONG)eng->urbBytesMax) {
                        fprintf(stderr, "engine: IN packet out of range "
                                        "(off=%lu len=%u cap=%lu) - dropped\n",
                                (unsigned long)pktOff, pktLen,
                                (unsigned long)eng->urbBytesMax);
                        continue;
                    }
                    // Diagnostic: dump first 16 pre-skip bytes of every packet
                    // for the first 4 completions of every URB slot. Covers up
                    // to 8 slots × 4 completions × 2 packets/URB = 64 sample
                    // packets across the first ~32 ms — enough to catch the
                    // floor/ceil alternation at every fractional rate
                    // (44.1k = 1-in-20, 88.2k = 1-in-10, 176.4k = 1-in-5).
                    //
                    // Gated on EMUSBK_ENGINE_TRACE like every other engine
                    // trace: this is the completion thread, and 64 stderr
                    // writes of 16 hex bytes at every capture start are
                    // a diagnostic, not a cost every user pays.
                    if (eng->trace_left > 0 &&
                        slot->completes <= 4 && pktSt == 0 && pktLen >= 16) {
                        fprintf(stderr, "engine: IN slot=%d cmp=%u pkt=%d len=%u (skip=%d):",
                                u, slot->completes, p, pktLen, eng->pkt_offset_adj);
                        for (int b = 0; b < 16 && b < pktLen; b++) {
                            fprintf(stderr, " %02X", slot->audio[pktOff + b]);
                        }
                        fprintf(stderr, "\n");
                    }
#ifdef EMU_DEBUG
                    // THE IN PACKET TRACE (2026-11-19): the loopback's 6-frame
                    // steps under the time lock are samples lost or gained in
                    // a box's path, with no error counted. A packet that came
                    // back empty or errored once the run is clean, or whose
                    // frame count jumped by more than one, is printed with its
                    // place in the stream - up to 60 a stream.
                    eng->dbg_in_pkts++;
                    if (eng->had_clean && eng->dbg_in_left < 60) {
                        const UINT bpf0 = BytesPerFrame(eng->cfg);
                        const UINT fr0  = (pktLen > (USHORT)eng->pkt_offset_adj && bpf0)
                                              ? (UINT)(pktLen - eng->pkt_offset_adj) / bpf0 : 0;
                        const int odd = pktSt != 0 || pktLen == 0 ||
                                        (eng->dbg_in_last &&
                                         (fr0 > eng->dbg_in_last + 1 || fr0 + 1 < eng->dbg_in_last));
                        if (odd) {
                            eng->dbg_in_left++;
                            EngTrace("[emusbk_engine] IN pkt %llu (URB[%d] p%d, StartFrame %lu): "
                                     "status %08X len %u -> %u frames (last %u)\n",
                                     eng->dbg_in_pkts, u, p,
                                     (unsigned long)slot->req->StartFrame, pktSt, pktLen, fr0,
                                     eng->dbg_in_last);
                        }
                        if (fr0) eng->dbg_in_last = fr0;
                    }
#endif
                    if (pktSt != 0 || pktLen == 0 || !eng->cb) continue;
                    // Skip per-packet header bytes (the HS-3 IN 4-byte
                    // length prefix) before exposing audio to the user
                    // callback.
                    USHORT skip = (pktLen > eng->pkt_offset_adj) ? (USHORT)eng->pkt_offset_adj : pktLen;
                    // THE PREFIX IS CHECKED, NOT ASSUMED. It holds the
                    // packet's own length, prefix included, so a packet
                    // whose first word is anything else is not framed
                    // where we think it is. The macOS driver for these
                    // boxes (bbatarelo/emu-apple-silicon, FINDINGS.md)
                    // found that a 0.5 ms stream leaves a stale partial
                    // packet in the device's IN FIFO, so the NEXT stream
                    // arrives shifted two bytes - the word two bytes in,
                    // every sample two thirds of a frame early, a tone
                    // returning 37 dB down with the peak pinned. Correct
                    // byte counts, zero errors, wrong audio: the kind of
                    // failure a counter has to exist for.
                    //
                    // OBSERVED 2026-10-31, the other way round: after a
                    // capture on a 1 ms alt (no prefix), the next capture on
                    // a 0.5 ms alt large enough to carry it (176.4 / 192 kHz)
                    // gets the old stream's last packets first - 264 bytes,
                    // one 44.1 kHz 1 ms packet, no prefix: bad = 2, every
                    // time, on the 0202, the 0404 and the Tracker Pre (all
                    // CA0189), 4.03 and 8.04 firmware alike; not the 0204,
                    // which starts with zero-filled packets. They used to
                    // pass through as ~0.5 ms of the PREVIOUS recording,
                    // shifted 4 bytes, at the very start of the new one.
                    //
                    // So a packet whose prefix is neither its length nor
                    // found a few bytes in is DROPPED (owner, 2026-10-31):
                    // its bytes are not audio of this stream, or not where
                    // we can find them, and silence beats either. Never
                    // seen on a live stream - the counter read 0 on every
                    // one before the stale case - so nothing real is lost;
                    // the drop costs the new capture half a millisecond
                    // of its start. Counted: bad - resynced = dropped.
                    //
                    // When the word is found a few bytes in, audio is
                    // taken from after it, which keeps every sample
                    // frame-aligned. The partial frame at the packet's
                    // tail is dropped rather than stitched to the next
                    // packet's head - a third of a frame per packet,
                    // audible, but honest, and counted. Stitching is a
                    // carry buffer's worth of code on the hot path for
                    // a condition that has not happened here; if the
                    // counter ever moves, that is the next step.
                    if (skip == 4 && pktLen >= 4) {
                        const UCHAR* hb = slot->audio + pktOff;
                        const UINT word = (UINT)hb[0] | ((UINT)hb[1] << 8) |
                                          ((UINT)hb[2] << 16) | ((UINT)hb[3] << 24);
                        // An all-zero word is the documented startup form:
                        // the first few packets of an IN stream arrive at
                        // full length, header and audio all zero, before
                        // the device starts writing (CLAUDE1.md, iso
                        // packet format). Counted, not flagged.
                        if (word == 0) {
                            eng->stats.in_hdr_zero++;
                        } else if (word != (UINT)pktLen) {
                            USHORT k;
                            int found = 0;
                            eng->stats.in_hdr_bad++;
                            for (k = 1; k < 8 && (UINT)k + 4 <= pktLen; k++) {
                                const UCHAR* hk = hb + k;
                                const UINT wk = (UINT)hk[0] | ((UINT)hk[1] << 8) |
                                                ((UINT)hk[2] << 16) | ((UINT)hk[3] << 24);
                                if (wk == (UINT)pktLen) { found = 1; break; }
                            }
                            if (found) {
                                skip = (USHORT)(k + 4);
                                eng->stats.in_hdr_resync++;
                            }
                            if (eng->stats.in_hdr_bad == 1) {
                                fprintf(stderr, "engine: IN length prefix 0x%08X != packet "
                                                "length %u - %s\n", word, pktLen,
                                        found ? "prefix found further in, realigned"
                                              : "prefix not found, packet dropped");
                            }
                            if (!found) continue;      // not this stream's audio
                        }
                    }
                    USHORT audioLen = pktLen - skip;
                    UINT   bpf      = BytesPerFrame(eng->cfg);
                    UINT   frames   = audioLen / bpf;
                    if (frames == 0) continue;
                    if (eng->cb(eng->cb_user, slot->audio + pktOff + skip,
                                frames * bpf, frames) != 0) {
                        eng->stop_requested = 1;
                    }
                }
                eng->stats.data_bytes_total += recv;
            } else {
                eng->stats.data_bytes_total += got;
            }

            ULONG bytes = FillURB(eng, slot);
            SubmitURB(eng, slot, bytes);
        } else if (rc >= eng->urbs_in_flight && rc < total_wait) {
            int u = rc - eng->urbs_in_flight;
            FB_SLOT* fb = &eng->fbs[u];

            const int ok = (EmuIsoResult(eng->tr, fb->io, 0, NULL) == EMU_TR_OK);
            fb->inFlight = FALSE;
            fb->completes++;
            eng->stats.fb_urbs_completed++;

            if (!ok || fb->req->UrbStatus != 0) {
                eng->stats.fb_urbs_errored++;
            } else {
                for (int p = 0; p < FB_PACKETS_PER_URB; p++) {
                    USHORT pktLen = fb->req->Packets[p].Length;
                    USHORT pktSt  = fb->req->Packets[p].Status;
                    ULONG  pktOff = fb->req->Packets[p].Offset;
                    // Same bound as the audio path above: Length is written
                    // back by USBD, so never read past this slot's buffer.
                    if ((ULONGLONG)pktOff + pktLen > (ULONGLONG)FB_URB_BYTES) {
                        continue;
                    }
                    if (pktSt == 0 && pktLen >= 3) {
                        EpStateHandleFb(&eng->ep_out, fb->buf + pktOff, pktLen);
                    }
                }
            }
            FillFb(fb);
            SubmitFb(eng, fb);
        } else if (rc < 0) {
            fprintf(stderr, "engine: iso wait 1s timeout\n");
        }
        QueryPerformanceCounter(&tNow);
    }

    eng->stats.elapsed_s = (double)(tNow.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
    eng->stats.fb_packets_seen    = eng->ep_out.fb_seen;
    eng->stats.fb_packets_invalid = eng->ep_out.fb_invalid;
    eng->stats.fb_last_raw        = eng->ep_out.fb_last_raw;
    eng->stats.fb_enc64000        = eng->ep_out.fb_enc64000;
    eng->stats.freqn              = eng->ep_out.freqn;
    eng->stats.freqm              = eng->ep_out.freqm;
    eng->stats.freqshift          = eng->ep_out.freqshift;

    // Release the run claim LAST — EngineClose spins on this before it
    // frees anything the loop above was touching.
    EmuEventClose(&eng->stream_evt);       // before in_run: EngineClose may free eng after it
    InterlockedExchange(&eng->in_run, 0);
    EmusbkAudioThreadLeave(mmcss);
    return (int)eng->stats.data_urbs_errored;
}

void EngineGetInfo(const EmusbkEngine* eng, EmusbkEngineInfo* out) {
    if (!eng || !out) return;
    out->iface           = eng->cfg->iface;
    out->alt             = eng->cfg->alt;
    out->channels        = eng->cfg->bNrChannels;
    out->bytes_per_frame = (UCHAR)BytesPerFrame(eng->cfg);
    out->rate_hz         = eng->cfg->rateHz;
    out->is_in           = CfgIsIn(eng->cfg);
    out->packets_per_urb = eng->packets_per_urb;
    out->pps             = eng->ep_out.pps;
    out->sample_rem      = eng->ep_out.sample_rem;
    out->packsize_lo     = eng->ep_out.packsize[0];
    out->packsize_hi     = eng->ep_out.packsize[1];
    out->max_urb_bytes   = eng->urbBytesMax;
    out->urbs_in_flight  = eng->urbs_in_flight;
    // Each URB carries 1 ms regardless of HS-3/HS-4 (HS-4: 1 packet × 1 ms,
    // HS-3: 2 packets × 0.5 ms). Pipeline depth in frames = URBs × rate / 1000.
    out->pipeline_frames = eng->urbs_in_flight * eng->cfg->rateHz / 1000;
}

void EngineGetStats(const EmusbkEngine* eng, EmusbkEngineStats* out) {
    if (!eng || !out) return;
    *out = eng->stats;
}

void EngineGetFeedbackDiag(const EmusbkEngine* eng, unsigned int* freqn,
                           unsigned int* freqm, unsigned int* seen,
                           unsigned int* invalid, unsigned int* last_raw,
                           unsigned int* enc64000) {
    if (freqn)    *freqn    = eng ? eng->ep_out.freqn       : 0;
    if (freqm)    *freqm    = eng ? eng->ep_out.freqm       : 0;
    if (seen)     *seen     = eng ? eng->ep_out.fb_seen     : 0;
    if (invalid)  *invalid  = eng ? eng->ep_out.fb_invalid  : 0;
    if (last_raw) *last_raw = eng ? eng->ep_out.fb_last_raw : 0;
    if (enc64000) *enc64000 = eng ? eng->ep_out.fb_enc64000 : 0;
}

int EngineDeviceLost(const EmusbkEngine* eng) {
    return eng ? eng->device_lost : 0;
}

unsigned int EngineDetectDevicePid(void) {
    return EmuTransportFirstPid();
}

void EngineDetectDeviceFamily(char* out, size_t out_size) {
    if (!out || out_size < 32) return;
    const unsigned pid = EmuTransportFirstPid();
    const char* name = pid ? EmuFamilyNameForPid(pid) : NULL;
    snprintf(out, out_size, "%s",
             name ? name : (pid ? "USB Audio (unknown PID)" : "USB Audio (no device)"));
}

int EngineEnumerateDevices(EmusbkDeviceInfo* out, int* out_count) {
    return EmuTransportEnumerate(out, out_count);
}
