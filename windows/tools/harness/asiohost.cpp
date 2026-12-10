// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// asiohost.cpp — a scriptable CLI ASIO host.
//
// This is our own DAW substitute. Everything a real host does to a driver —
// CoCreateInstance via HKLM\SOFTWARE\ASIO\<name>\CLSID, init, setSampleRate,
// createBuffers, start, the bufferSwitch callback contract — happens here,
// but under our control and with every frame attributable to our code. Real
// DAWs proved a poor test bed: they crash on their own bugs under
// Application Verifier and tell us nothing about emusbk.
//
// Run several instances at once to build a scenario (tone into one virtual,
// meter on another, hardware playing in a third). It is designed to be
// driven from PowerShell, so --json emits NDJSON and the exit code carries
// the verdict.
//
//   asiohost --list
//   asiohost --name Vasio1 --tone  --seconds 10 [--amp 0.5] [--freq 997]
//   asiohost --name Vasio2 --meter --seconds 10 --json
//   asiohost --name "ASIO 0404 (1) (emusbk)" --loopback --expect-corr 0.7
//
// EXIT CODES (this is the scripting contract):
//   0  ok, and every assertion passed
//   1  driver or API failure (open, createBuffers, start, ...)
//   2  usage error
//   3  ran fine but an assertion FAILED
//
// --tone     : write a sine into every output channel.
// --meter    : measure the inputs — peak dBFS, % nonzero, longest zero run.
// --loopback : both at once, then cross-correlate what came back against
//              what was sent to recover round-trip latency. Needs a real
//              path from out to in: a physical cable on hardware, or a
//              routing-matrix path for virtuals.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "../../asio/asio_sdk.h"
#include "../../asio/emusbk_asio.h"
#include "../../panel/emusbk_settings_page_resource.h"   // the settings page's control ids (the panel's)
#include "../../../engine/emusbk_limits.h"          // EMUSBK_MAX_DEVICES
#include "../../../engine/emusbk_engine.h"          // EngineEnumerateDevices
#include "../../../engine/emusbk_contract.h"        // the hash and the mapping name

#define EXIT_OK        0
#define EXIT_APIFAIL   1
#define EXIT_USAGE     2
#define EXIT_ASSERT    3

#define MAX_CH         16          // per direction
#define TWO_PI         6.28318530717958647692

// ---------------------------------------------------------------- state ----
static IASIO*         g_asio = nullptr;
static ASIOBufferInfo g_infos[MAX_CH * 2];   // inputs first, then outputs
static int            g_channels = 2;        // requested, per direction
static int            g_in_ch    = 2;        // actually opened inputs
// Which input channelNums to open, by opened-slot index. Default is the
// identity map (slot i -> channelNum i), i.e. a contiguous open starting at
// 0 — what every simple host does. --in-map lets us open a SPARSE subset,
// e.g. "--in-map 2,3" opens only S/PDIF L/R on a 4-channel device, which is
// exactly what a DAW does for a stereo input bus mapped to S/PDIF. Drivers
// that conflate "opened count" with "channel number" record silence here
// while looking perfect on a contiguous open.
static int            g_in_map[MAX_CH];
static int            g_in_map_n = 0;        // 0 = identity (no --in-map given)
// --no-input: open ZERO input channels. Needed to drive a hardware device
// WITHOUT claiming its capture interface — otherwise this tool takes
// iface 2 and the routing hub cannot capture the same device, which
// silently breaks any chain of the form
//   tone -> device out -> [cable] -> device in -> hub -> mixer -> ...
static int            g_no_input = 0;

// Opened slot -> driver channelNum.
static int InCh(int slot) {
    return (g_in_map_n > 0 && slot < g_in_map_n) ? g_in_map[slot] : slot;
}
static int            g_out_ch   = 2;        // actually opened outputs
// --out-map: like --in-map, for outputs. Opens ONLY the listed output
// channels, so a driver that files channels by request position rather
// than channelNum is caught: "--out-map 2" must reach the RIGHT channel.
static int            g_out_map[MAX_CH];
static int            g_out_map_n = 0;       // 0 = identity
static int OutCh(int slot) {
    return (g_out_map_n > 0 && slot < g_out_map_n) ? g_out_map[slot] : slot;
}
static long           g_buffer_frames = 0;
static bool           g_tone  = false;
// --ramp: a rising sawtooth instead of the sine. A sine is periodic, so a
// dropped or repeated run of frames is invisible whenever its length is
// a multiple of the period; a sawtooth turns every drop into a jump
// backwards and every repeat into a jump forwards, each of exact size.
// This is the signal that found the bridge tears.
static bool           g_ramp  = false;
static double         g_ramp_ph = 0.0;      // 0..1, one sawtooth cycle
// --tone-ch: 1-based channel list ("3,4") -> bitmask of OUTPUT channels the
// tone is written to; every other channel gets digital silence. Needed to
// tell physically separate destinations apart when one device exposes
// several — e.g. the 0204's channels 1-2 (line out) versus 3-4, which feed
// an independent headphone DAC. Default: all channels.
static unsigned       g_tone_mask = 0xFFFFFFFFu;
static bool           g_meter = false;
static bool           g_json  = false;
static double         g_amp  = 0.5;
static double         g_freq = 997.0;
static double         g_rate = 48000.0;
static double         g_phase = 0.0;
static uint32_t       g_lcg  = 22222u;   // --loopback noise source (see ProcessHalf)
static bool           g_use_timeinfo = false;
static int            g_force_buffer = 0;   // --buffer N: override preferred size
static int            g_jitter_ms = 0;      // --jitter N: random 0..N ms delay
                                            // inside the callback (simulates a
                                            // live synth rendering in-callback,
                                            // e.g. an ASIO host)

// meter stats (callback thread writes; main thread samples once a second)
static volatile LONG   g_switches      = 0;
// NON-COMPLIANT HOST MODE (--assume-rate).
//
// Normally this host does what a good one does: setSampleRate, then
// getSampleRate, and believe the answer. That makes it structurally
// incapable of reproducing what a BADLY behaved host does - ignore the
// rejection and carry on convinced it got the rate it asked for. A
// driver that returns ASE_NoClock and is ignored then streams at ITS
// rate while the host reads and writes at the assumed one: wrong speed,
// not silence, and nothing in the ASIO contract makes the host notice.
//
// With this flag the host ignores the return code AND keeps its own
// assumption, so that mismatch is reproduced rather than described.
static int             g_assume_rate   = 0;
static double          g_driver_rate   = 0.0;   // what the driver reported
static double          g_obs_rate_sum  = 0.0;   // measured frames/s, summed
static double          g_obs_rate_min  = 1e18;
static double          g_obs_rate_max  = 0.0;
static int             g_obs_rate_n    = 0;
static volatile LONG   g_peak_abs      = 0;   // max |sample| this second
// Per-channel peaks. The aggregate above cannot tell "the analog pair has
// signal" from "the S/PDIF pair has signal", which is exactly the question
// when a device carries two physically different input pairs.
static volatile LONG   g_peak_ch[MAX_CH] = { 0 };
// Zero crossings per input, for a frequency readout.
//
// A capture can arrive at FULL LEVEL and still be wrong: play a sine and
// read back a different pitch and the samples are being delivered at a
// rate other than the one everyone believes in - which correlates near
// zero against the reference while every level meter looks healthy.
// Counting sign changes is enough to catch that; it needs no FFT and no
// window, and a pure tone is the one signal it is exact for.
static volatile LONG   g_zx_ch[MAX_CH]   = { 0 };
static int             g_last_sign[MAX_CH] = { 0 };
static volatile LONG64 g_total_samples = 0;
static volatile LONG64 g_nonzero_samples = 0;
static volatile LONG   g_cur_zero_run  = 0;
static volatile LONG   g_max_zero_run  = 0;   // in samples, this second
static volatile LONG   g_first_dumped  = 0;
static int32_t         g_first_frame[8];

// run-wide aggregates, for the summary + assertions
static LONG            g_run_peak      = 0;
static LONG64          g_run_total     = 0;
static LONG64          g_run_nonzero   = 0;
static LONG            g_run_min_switches = 0x7fffffff;
static LONG            g_run_max_zero_run = 0;

// ---- loopback capture. Channel 0 only; that is enough to recover lag. ----
static bool     g_loopback = false;
// getLatencies() while streaming, in frames; -1 = not asked or refused.
static long     g_rep_in  = -1;
static long     g_rep_out = -1;
static bool     g_levels   = false;   // live in-place meter
// Band-limit the loopback noise, in Hz. 0 = full band.
//
// A correlation measurement assumes the path passes what was sent, and
// an analog input that rolls off early does not: measured on this rig, a
// Tracker Pre returned a 1 kHz sine at exactly the same level and pitch
// as a 0204 - so nothing about rate, routing or level was wrong - while
// scoring 0.09 against full-band noise where the 0204 scored 0.72. The
// excitation has to live where every device under test actually
// responds, or the number describes the preamp instead of the driver.
static double   g_noise_lp = 0.0;
static double   g_lp_state = 0.0;
// --lb-separate: ONE NOISE PER OUTPUT, each from its own seed, and each
// captured input correlated against the noise of the output with ITS
// channel number (in 1 <- out 1, in 3 <- out 3). With one shared noise a
// crossed cable - box A's output into box B's input - measures exactly
// like a straight one; with separate noises it scores no correlation,
// and the "crossed" line says so.
static bool     g_lb_separate = false;
static uint32_t g_lcg_ch[MAX_CH];
static double   g_lp_ch[MAX_CH];
static int32_t* g_lb_ref2 = nullptr;     // --lb-separate: input B's reference
// Seconds to run BEFORE the loopback starts capturing.
//
// The capture otherwise begins at the first callback, and a path with a
// drift servo in it is nowhere near steady state then: measured, the
// aggregate's trims swing +/-200 ppm for the first ~20 s before settling
// at +/-5. A ratio moving that fast shifts the delay by more than a
// sample within the 8192-frame correlation window, smearing the peak by
// a different amount every session - which is what made the same
// physical path score 0.38 one run and 0.91 the next. Waiting lets the
// measurement describe the steady state instead of the acquisition.
static double   g_lb_start  = 0.0;
// --lb-windows N: report the offset in N windows across the capture
// instead of once. See BestLagAt for why. 0 = off (one figure, as
// before).
static int      g_lb_windows = 0;
// --lb-capture SECONDS: how much audio to keep for correlation. The
// default 8 s is ample for one figure and far too short to watch a
// walk, which is the whole point of the sliding window - a minute costs
// about 35 MB at 48 kHz, which is nothing.
static double   g_lb_capture = 8.0;
// Second captured input, for the A-vs-B measurement.
//
// WHY IT EXISTS: to ask whether two members of an aggregate hear the
// same instant at the same sample. Correlating each capture against the
// GENERATED reference cannot answer that on its own - each answer
// carries the whole analog path, the output path and one session's
// cushions - but correlating the two captures against EACH OTHER makes
// all of that common-mode, because both cables carry the same waveform
// from the same output at the same instant. What is left is the offset
// between the two members, which is the one number aggregation has to
// get right and the one this rig could not otherwise measure.
static int32_t* g_lb_cap2    = NULL;
static long     g_lb_skip   = 0;    // frames still to skip
static int32_t* g_lb_ref = nullptr;      // what we generated
static int32_t* g_lb_cap = nullptr;      // what came back
static long     g_lb_cap_max = 0;
static volatile LONG g_lb_n = 0;         // frames stored in both

// assertions (NaN / -1 = not requested)
static double g_exp_peak_db = 1.0;       // >0 means unset (dBFS is <= 0)
static double g_exp_tol_db  = 3.0;
static double g_exp_nonzero = -1.0;
static double g_exp_corr    = -1.0;
static long   g_exp_min_sw  = -1;
static bool   g_exp_silence = false;

// ---- the two silent-bug regressions (2026-09-04 audit, process item 7) --
//
// A17: the block the panel opens for a device must be the block the DLL
// wrote for THIS instance. The panel enumerates devices and hashes the
// instance id with the contract's hash to name the mapping; a second hash
// that case-folded once made every device read Idle. --expect-map does
// what the panel does - enumerate, match the slot bound to this ASIO
// name, hash, open - and requires the block to say streaming with OUR
// pid as owner, which only the DLL's own write can put there.
static bool  g_expect_map    = false;
static int   g_map_ok        = -1;         // -1 = not checked
static char  g_map_name[96]  = "";
static long  g_map_owner     = 0;
static long  g_map_streaming = 0;

// A18: a 2-to-4 channel switch on a KEPT instance. A host that answers
// kAsioResetRequest without destroying the IASIO once lost channels 3-4:
// createBuffers sized the capture FIFO from a count start() set later.
// asiohost cannot hold an instance across a host-side reset by itself,
// so --switch-channels N does it: at --switch-at seconds the driver's own
// settings dialog is opened (controlPanel on a helper thread; since the
// 2026-11 suite split, step 5, the page opens in the control panel's process,
// which must be running or startable), its
// channel-mode combo set to N and Apply pressed by message - the exact
// path a user takes - and then this host does what a DAW does with the
// reset request that follows: stop, dispose, re-query the channels,
// createBuffers (now with --in-map / --out-map, which may name channels
// that only exist after the switch) and start, on the same instance.
// The run aggregates restart at the switch, so every --expect-* judges
// the post-switch audio; --expect-channels N asserts the count the
// driver reports afterwards on the mapped direction.
static int   g_switch_channels = 0;
static int   g_switch_at       = -1;       // -1 = half way through the run
static int   g_expect_channels = 0;
static long  g_nin_now = 0, g_nout_now = 0;   // as the driver last reported them

// ------------------------------------------------------------- helpers ----
static void JsonEscape(const char* in, char* out, size_t cch) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 2 < cch; i++) {
        char c = in[i];
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = c; }
        else if ((unsigned char)c < 0x20) { /* drop control chars */ }
        else out[o++] = c;
    }
    out[o] = '\0';
}

static double ToDbfs(LONG peak) {
    return peak > 0 ? 20.0 * log10((double)peak / 2147483648.0) : -999.0;
}

// One sample of the loopback noise from the generator `lcg` with its own
// low-pass state `lp` - the shared one (g_lcg, g_lp_state) or one output's
// (--lb-separate).
static double NoiseNext(uint32_t* lcg, double* lp) {
    *lcg = *lcg * 1664525u + 1013904223u;
    double s = ((double)(int32_t)*lcg / 2147483648.0) * g_amp;
    if (g_noise_lp > 0.0) {
        // One pole. Gentle on purpose: the point is to move the ENERGY
        // into the band the devices share, not to build a brick wall - and
        // a shallow slope keeps the sharp autocorrelation peak the lag
        // search needs.
        const double a = 1.0 - exp(-6.2831853 * g_noise_lp / g_rate);
        *lp += a * (s - *lp);
        // Re-normalise: a one-pole at 2 kHz throws away most of the
        // amplitude, and a quiet test signal measures the noise floor
        // instead of the path.
        s = *lp * 3.0;
        if (s >  1.0) s =  1.0;
        if (s < -1.0) s = -1.0;
    }
    return s;
}

// ------------------------------------------------------------- process ----
static void ProcessHalf(long idx) {
    InterlockedIncrement(&g_switches);
    const long frames = g_buffer_frames;

    if (g_tone) {
        // Simulated in-callback render time (live-synth model): the host
        // computes audio synchronously inside bufferSwitch, so the driver's
        // publish — which happens after the callback returns — inherits
        // this jitter.
        if (g_jitter_ms > 0) Sleep((DWORD)(rand() % (g_jitter_ms + 1)));
        const double step = TWO_PI * g_freq / g_rate;
        // Loopback sends NOISE, not the sine. A sine's autocorrelation is
        // periodic, so cross-correlation cannot tell a delay of L from
        // L + one period — at 997 Hz every candidate 48.1 frames apart
        // scores identically (measured: 0.992 at all of them). The reported
        // latency would be arbitrary. Deterministic white noise has a single
        // sharp autocorrelation peak, so the lag it finds is the real one.
        const bool noise = g_loopback;
        // Loopback keeps sent and received side by side. Both are sampled in
        // the SAME callback pass, so index i of each array is the same point
        // in the driver's timeline — that alignment is what makes the lag the
        // correlation finds a true round trip.
        long           lb   = g_loopback ? g_lb_n : 0;   // sole writer: this thread
        const int32_t* lbin = g_loopback ? (const int32_t*)g_infos[0].buffers[idx] : nullptr;
        // The SECOND opened input, when there is one. --in-map decides
        // which two channels those are.
        const int32_t* lbin2 = (g_loopback && g_lb_cap2 && g_in_ch > 1)
            ? (const int32_t*)g_infos[1].buffers[idx] : nullptr;

        // --lb-separate: the channel numbers whose noise is each input's
        // reference - the opened inputs' own numbers.
        const int ref_a_ch = InCh(0);
        const int ref_b_ch = g_in_ch > 1 ? InCh(1) : -1;

        for (long f = 0; f < frames; f++) {
            int32_t v  = 0;      // the reference for input A (and the only
                                 // signal, unless --lb-separate)
            int32_t vb = 0;      // --lb-separate: input B's reference
            if (noise && g_lb_separate) {
                for (int c = 0; c < g_out_ch; c++) {
                    const int32_t vc = (int32_t)(NoiseNext(&g_lcg_ch[c], &g_lp_ch[c]) *
                                                 2147483647.0);
                    int32_t* o = (int32_t*)g_infos[g_in_ch + c].buffers[idx];
                    if (o) o[f] = ((g_tone_mask >> c) & 1u) ? vc : 0;
                    if (OutCh(c) == ref_a_ch) v  = vc;
                    if (OutCh(c) == ref_b_ch) vb = vc;
                }
            } else {
                double s;
                if (noise) {
                    s = NoiseNext(&g_lcg, &g_lp_state);
                } else if (g_ramp) {
                    s = (g_ramp_ph * 2.0 - 1.0) * g_amp;
                    g_ramp_ph += g_freq / g_rate;
                    if (g_ramp_ph >= 1.0) g_ramp_ph -= 1.0;
                } else {
                    s = sin(g_phase) * g_amp;
                }
                v = (int32_t)(s * 2147483647.0);
                for (int c = 0; c < g_out_ch; c++) {
                    int32_t* o = (int32_t*)g_infos[g_in_ch + c].buffers[idx];
                    // Masked-out channels must be written with SILENCE, not
                    // skipped: ASIO buffers are recycled, so leaving one
                    // alone replays whatever the previous cycle left in it.
                    if (o) o[f] = ((g_tone_mask >> c) & 1u) ? v : 0;
                }
            }
            if (g_loopback && g_lb_skip > 0) {
                g_lb_skip--;
            } else if (g_loopback && lb < g_lb_cap_max) {
                g_lb_ref[lb] = v;
                if (g_lb_ref2) g_lb_ref2[lb] = vb;
                g_lb_cap[lb] = lbin ? lbin[f] : 0;
                if (g_lb_cap2) g_lb_cap2[lb] = lbin2 ? lbin2[f] : 0;
                lb++;
            }
            g_phase += step;
        }
        if (g_loopback) InterlockedExchange(&g_lb_n, lb);
        if (g_phase > TWO_PI) g_phase = fmod(g_phase, TWO_PI);
    }

    if (g_meter) {
        for (long f = 0; f < frames; f++) {
            int32_t s0 = 0, s1 = 0;
            for (int c = 0; c < g_in_ch; c++) {
                const int32_t* in = (const int32_t*)g_infos[c].buffers[idx];
                int32_t v = in ? in[f] : 0;
                if (c == 0) s0 = v;
                if (c == 1) s1 = v;
                LONG a = (v == INT32_MIN) ? INT32_MAX : (v < 0 ? -v : v);
                if (a > g_peak_abs) g_peak_abs = a;
                if (c < MAX_CH && a > g_peak_ch[c]) g_peak_ch[c] = a;
                if (c < MAX_CH) {
                    const int sg = (v > 0) - (v < 0);
                    if (sg != 0) {
                        if (g_last_sign[c] != 0 && sg != g_last_sign[c]) {
                            g_zx_ch[c]++;
                        }
                        g_last_sign[c] = sg;
                    }
                }
                g_total_samples++;
                if (v != 0) {
                    g_nonzero_samples++;
                    if (g_cur_zero_run > g_max_zero_run) g_max_zero_run = g_cur_zero_run;
                    g_cur_zero_run = 0;
                } else {
                    g_cur_zero_run++;
                }
            }
            if (!g_first_dumped && (s0 || s1)) {
                for (int k = 0; k < 4 && f + k < frames; k++) {
                    const int32_t* i0 = (const int32_t*)g_infos[0].buffers[idx];
                    const int32_t* i1 = g_in_ch > 1 ? (const int32_t*)g_infos[1].buffers[idx] : nullptr;
                    g_first_frame[k * 2]     = i0 ? i0[f + k] : 0;
                    g_first_frame[k * 2 + 1] = i1 ? i1[f + k] : 0;
                }
                g_first_dumped = 1;
            }
        }
    }
}

// ----------------------------------------------------------- callbacks ----
// Set once after createBuffers: does this driver want ASIOOutputReady()?
// Real hosts call it after filling the output buffers. Some drivers treat
// it as a latency optimisation and work without it; others emit SILENCE
// until it arrives. The native E-mu driver is the latter kind, which is why
// every tone this harness played through it measured as digital zero on the
// wire while our own driver was perfectly happy.
static bool g_output_ready = false;

static void CbBufferSwitch(long index, ASIOBool) {
    ProcessHalf(index);
    if (g_output_ready) g_asio->outputReady();
}
static void CbSampleRateDidChange(ASIOSampleRate) {}
// Reset requests the driver has asked for. Reported in the summary so a
// test can assert on them: "the endpoint was deleted, did the host get
// told?" and "did a mid-stream rate change notify?" are otherwise
// invisible - this callback used to return 0 and say nothing, so a
// driver could shout and the harness would swallow it.
static volatile LONG g_reset_requests = 0;

static long CbAsioMessage(long selector, long value, void*, double*) {
    if (selector == kAsioSelectorSupported) {
        if (value == kAsioSupportsTimeInfo)  return g_use_timeinfo ? 1 : 0;
        if (value == kAsioResetRequest)      return 1;
        return 0;
    }
    if (selector == kAsioSupportsTimeInfo) return g_use_timeinfo ? 1 : 0;
    if (selector == kAsioResetRequest) {
        const LONG n = InterlockedIncrement(&g_reset_requests);
        fprintf(stderr, "asioMessage: kAsioResetRequest #%ld\n", (long)n);
        fflush(stderr);
        return 1;                  // acknowledged (a real host would re-init)
    }
    return 0;
}
static ASIOTime* CbBufferSwitchTimeInfo(ASIOTime*, long index, ASIOBool) {
    ProcessHalf(index);
    if (g_output_ready) g_asio->outputReady();
    return nullptr;
}

// ---------------------------------------------------------------- main ----
static int Fail(const char* what, long code);   // defined below the helpers

// The slot bound to an ASIO name: HKLM\SOFTWARE\emusbk\Slots\<n> carries
// FriendlyName (the ASIO name) and InstanceId.
static bool SlotInstanceForName(const wchar_t* asio_name, wchar_t* out, size_t cch) {
    out[0] = L'\0';
    for (int slot = 0; slot < 16; slot++) {
        wchar_t key[80];
        swprintf(key, _countof(key), L"SOFTWARE\\emusbk\\Slots\\%d", slot);
        wchar_t fname[128];
        DWORD cb = sizeof(fname);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"FriendlyName", RRF_RT_REG_SZ,
                         NULL, fname, &cb) != ERROR_SUCCESS) continue;
        if (_wcsicmp(fname, asio_name) != 0) continue;
        cb = (DWORD)(cch * sizeof(wchar_t));
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"InstanceId", RRF_RT_REG_SZ,
                         NULL, out, &cb) == ERROR_SUCCESS && out[0]) return true;
        out[0] = L'\0';
    }
    return false;
}

// A17 (see g_expect_map). Called after start(). Hashes the ENUMERATED id,
// as the panel does, matched case-insensitively to the slot's - the case
// is the very thing the diverged hash got wrong.
static void CheckDeviceMapping(const wchar_t* asio_name) {
    g_map_ok = 0;
    wchar_t slot_inst[256];
    if (!SlotInstanceForName(asio_name, slot_inst, _countof(slot_inst))) {
        snprintf(g_map_name, sizeof(g_map_name), "(no slot binds this name)");
        return;
    }
    EmusbkDeviceInfo devs[EMUSBK_MAX_DEVICES];
    int n = EMUSBK_MAX_DEVICES;
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    const wchar_t* inst = NULL;
    for (int i = 0; i < n; i++) {
        if (_wcsicmp(devs[i].instance_id, slot_inst) == 0) { inst = devs[i].instance_id; break; }
    }
    if (!inst) {
        snprintf(g_map_name, sizeof(g_map_name), "(slot's device not enumerated)");
        return;
    }
    EmuDeviceStateMapNameA(EmuFnv1aHashW(inst), g_map_name, sizeof(g_map_name));
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, g_map_name);
    if (!h) return;
    const EmuSharedState* st = (const EmuSharedState*)
        MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(EmuSharedState));
    if (st) {
        g_map_owner     = st->owner_pid;
        g_map_streaming = st->streaming;
        g_map_ok = (g_map_streaming != 0 &&
                    (DWORD)g_map_owner == GetCurrentProcessId()) ? 1 : 0;
        UnmapViewOfFile((LPCVOID)st);
    }
    CloseHandle(h);
}

// A18 (see g_switch_channels): drive the driver's own settings dialog.
// Since the 2026-11 suite split (step 5) controlPanel() returns at once and the
// page opens in the CONTROL PANEL's process (started if need be), so the
// dialog is looked for there; the reset then comes from the driver's
// settings watch, as it would for a DAW.
static DWORD WINAPI PanelThread(LPVOID) {
    if (g_asio) g_asio->controlPanel();
    return 0;
}
static DWORD PanelPid() {
    HWND w = FindWindowW(L"#32770", L"Emusbk Control Panel");
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid;
}
struct FindWnd { DWORD pid; const wchar_t* caption; int ctl_id; HWND found; };
static BOOL CALLBACK FindPanelCb(HWND h, LPARAM lp) {
    FindWnd* c = (FindWnd*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!c->pid || pid != c->pid) return TRUE;  // the panel's process only
    if (!IsWindowVisible(h)) return TRUE;
    wchar_t cap[64] = L"";
    GetWindowTextW(h, cap, _countof(cap));
    if (wcscmp(cap, c->caption) == 0) { c->found = h; return FALSE; }
    return TRUE;
}
static BOOL CALLBACK FindCtlCb(HWND h, LPARAM lp) {
    FindWnd* c = (FindWnd*)lp;
    if (GetDlgCtrlID(h) == c->ctl_id) { c->found = h; return FALSE; }
    return TRUE;
}
static int DriveChannelSwitch(int want) {
    const LONG resets_before = g_reset_requests;
    HANDLE th = CreateThread(NULL, 0, PanelThread, NULL, 0, NULL);
    if (!th) return Fail("CreateThread(controlPanel)", (long)GetLastError());

    HWND dlg = NULL;
    for (int i = 0; i < 200 && !dlg; i++) {     // a panel started for it: allow 10 s
        Sleep(50);
        FindWnd c = { PanelPid(), L"Emusbk ASIO Settings", 0, NULL };
        EnumWindows(FindPanelCb, (LPARAM)&c);
        dlg = c.found;
    }
    int rc = 0;
    if (!dlg) {
        rc = Fail("settings dialog did not appear", 0);
    } else {
        FindWnd fc = { 0, NULL, IDC_CHMODE_COMBO, NULL };
        EnumChildWindows(dlg, FindCtlCb, (LPARAM)&fc);
        HWND combo = fc.found;
        int pick = -1;
        if (combo && IsWindowEnabled(combo)) {
            const int n = (int)SendMessageW(combo, CB_GETCOUNT, 0, 0);
            for (int i = 0; i < n; i++) {
                if ((int)SendMessageW(combo, CB_GETITEMDATA, i, 0) == want) pick = i;
            }
        }
        if (!combo || !IsWindowEnabled(combo)) {
            rc = Fail("channel-mode combo absent or disabled (no 4-channel mode on this model?)", 0);
        } else if (pick < 0) {
            rc = Fail("no channel-mode entry for the requested count", want);
        } else {
            SendMessageW(combo, CB_SETCURSEL, pick, 0);
            // The page's own notification, so the dialog marks itself
            // dirty and updates dependent controls exactly as for a click.
            SendMessageW(GetParent(combo), WM_COMMAND,
                         MAKEWPARAM(IDC_CHMODE_COMBO, CBN_SELCHANGE), (LPARAM)combo);
            SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDC_APPLY, BN_CLICKED), 0);
        }
        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(rc ? IDCANCEL : IDOK, BN_CLICKED), 0);
    }
    if (WaitForSingleObject(th, 10000) != WAIT_OBJECT_0) {
        fprintf(stderr, "settings dialog thread did not exit; leaking it\n");
    } else {
        CloseHandle(th);
    }
    if (rc) return rc;
    // The request arrives from the driver's worker thread a moment later.
    for (int i = 0; i < 40 && g_reset_requests == resets_before; i++) Sleep(50);
    if (g_reset_requests == resets_before) {
        fprintf(stderr, "note: no kAsioResetRequest after the switch (mode unchanged?)\n");
    }
    return 0;
}

// The host's half of the reset, on the same instance.
static int ReopenAfterSwitch(ASIOCallbacks* cbs, int at_second) {
    const long in_before = g_nin_now, out_before = g_nout_now;
    g_asio->stop();
    g_asio->disposeBuffers();

    long nin = 0, nout = 0;
    g_asio->getChannels(&nin, &nout);
    g_nin_now = nin; g_nout_now = nout;

    int in_ch  = g_no_input ? 0 : (int)(nin < 2 ? nin : 2);
    int out_ch = (int)(nout < 2 ? nout : 2);
    if (g_in_map_n  > 0) in_ch  = g_in_map_n;
    if (g_out_map_n > 0) out_ch = g_out_map_n;
    for (int c = 0; c < in_ch; c++) {
        if (InCh(c) >= nin)  return Fail("--in-map names an input the driver does not report after the switch", InCh(c) + 1);
    }
    for (int c = 0; c < out_ch; c++) {
        if (OutCh(c) >= nout) return Fail("--out-map names an output the driver does not report after the switch", OutCh(c) + 1);
    }
    g_in_ch = in_ch; g_out_ch = out_ch;
    memset(g_infos, 0, sizeof(g_infos));
    for (int c = 0; c < g_in_ch; c++) {
        g_infos[c].isInput = ASIOTrue;  g_infos[c].channelNum = InCh(c);
    }
    for (int c = 0; c < g_out_ch; c++) {
        g_infos[g_in_ch + c].isInput = ASIOFalse; g_infos[g_in_ch + c].channelNum = OutCh(c);
    }
    ASIOError ae = g_asio->createBuffers(g_infos, g_in_ch + g_out_ch, g_buffer_frames, cbs);
    if (ae != ASE_OK) return Fail("createBuffers after the switch", (long)ae);
    g_output_ready = (g_asio->outputReady() == ASE_OK);
    // The PER-SECOND counters restart too, here, while no callback runs.
    // The switch happens inside a tick, before that tick's Sleep(1000),
    // so without this the first tick after it counted the old stream's
    // callbacks plus the new stream's over a "second" that also held the
    // dialog and the reopen - 143 callbacks against 127 on the 0404, a
    // frame rate 3.5% high that failed the rate check (2026-10-17) - and
    // carried the pre-switch silence on the old channels into the
    // zero-run reading.
    InterlockedExchange(&g_switches, 0);
    InterlockedExchange(&g_peak_abs, 0);
    InterlockedExchange(&g_max_zero_run, 0);
    g_cur_zero_run = 0;
    g_total_samples = 0; g_nonzero_samples = 0;
    ae = g_asio->start();
    if (ae != ASE_OK) return Fail("start after the switch", (long)ae);

    // The aggregates restart: the summary judges what came after.
    g_run_peak = 0; g_run_total = 0; g_run_nonzero = 0;
    g_run_min_switches = 0x7fffffff; g_run_max_zero_run = 0;
    g_obs_rate_sum = 0.0; g_obs_rate_min = 1e18; g_obs_rate_max = 0.0; g_obs_rate_n = 0;

    if (g_json) {
        printf("{\"type\":\"switch\",\"at\":%d,\"in_before\":%ld,\"out_before\":%ld,"
               "\"in_after\":%ld,\"out_after\":%ld,\"opened_in\":%d,\"opened_out\":%d,"
               "\"reset_requests\":%ld}\n",
               at_second, in_before, out_before, nin, nout, g_in_ch, g_out_ch,
               (long)g_reset_requests);
    } else {
        printf("switch : at %d s, driver now %ld in / %ld out (was %ld / %ld); "
               "reopened %d in / %d out on the same instance, %ld reset request(s)\n",
               at_second, nin, nout, in_before, out_before, g_in_ch, g_out_ch,
               (long)g_reset_requests);
    }
    fflush(stdout);
    return 0;
}

static int Fail(const char* what, long code) {
    char err[256] = "";
    // The ASIO code alone is useless for diagnosis — ASE_NotPresent covers
    // everything from "unplugged" to "another app owns this interface".
    // Ask the driver why.
    if (g_asio) g_asio->getErrorMessage(err);
    if (g_json) {
        char e1[512], e2[256];
        JsonEscape(what, e1, sizeof(e1));
        JsonEscape(err,  e2, sizeof(e2));
        printf("{\"type\":\"error\",\"what\":\"%s\",\"code\":%ld,\"driver_says\":\"%s\"}\n",
               e1, code, e2);
        fflush(stdout);
    } else {
        fprintf(stderr, "FAIL: %s (code %ld)\n", what, code);
        if (err[0]) fprintf(stderr, "       driver says: %s\n", err);
    }
    return EXIT_APIFAIL;
}

// --list: every registered ASIO driver, as a DAW would see them.
static int ListDrivers(void) {
    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0,
                      KEY_ENUMERATE_SUB_KEYS, &h) != ERROR_SUCCESS) {
        if (g_json) printf("{\"type\":\"error\",\"what\":\"no HKLM\\\\SOFTWARE\\\\ASIO\"}\n");
        else fprintf(stderr, "no HKLM\\SOFTWARE\\ASIO key\n");
        return EXIT_APIFAIL;
    }
    if (!g_json) printf("registered ASIO drivers:\n");
    for (DWORD i = 0; ; i++) {
        wchar_t nm[256];
        DWORD cch = (DWORD)_countof(nm);
        LSTATUS ls = RegEnumKeyExW(h, i, nm, &cch, NULL, NULL, NULL, NULL);
        if (ls == ERROR_NO_MORE_ITEMS) break;
        if (ls != ERROR_SUCCESS) break;

        wchar_t sub[320];
        swprintf(sub, _countof(sub), L"SOFTWARE\\ASIO\\%s", nm);
        wchar_t clsid[64] = L"";
        DWORD cb = sizeof(clsid);
        RegGetValueW(HKEY_LOCAL_MACHINE, sub, L"CLSID", RRF_RT_REG_SZ, NULL, clsid, &cb);

        if (g_json) {
            wprintf(L"{\"type\":\"driver\",\"name\":\"%s\",\"clsid\":\"%s\"}\n", nm, clsid);
        } else {
            wprintf(L"  %-32s %s\n", nm, clsid);
        }
    }
    RegCloseKey(h);
    fflush(stdout);
    return EXIT_OK;
}


// --levels: a LIVE per-input meter that rewrites itself in place.
//
// Setting an analog gain means watching one number while a hand is on a
// knob, and a log line per second is the wrong shape for that: by the
// time a line has scrolled the knob has moved again, and with two
// devices patched there are two numbers to watch at once. This draws
// one line per opened input and redraws them where they are, ten times
// a second, so the display behaves like a meter instead of a log.
//
// Peaks are TAKEN AND CLEARED each refresh, so the reading tracks the
// knob rather than latching the loudest moment since the run began -
// which is what the summary figure does and why it is no use here.
static void LevelsDisplay(int seconds) {
    // VT processing is off by default on a Windows console; without it
    // the cursor-up sequence prints as garbage. If it cannot be turned
    // on, fall back to one line per refresh, which still works.
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    int vt = 0;
    if (GetConsoleMode(hout, &mode) &&
        SetConsoleMode(hout, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        vt = 1;
    }

    const int n = g_in_ch < MAX_CH ? g_in_ch : MAX_CH;
    const int ticks = seconds * 10;
    for (int t = 0; t < ticks; t++) {
        Sleep(100);
        if (vt && t > 0) printf("\x1b[%dA", n);   // back over our own lines
        for (int c = 0; c < n; c++) {
            const double db = ToDbfs(InterlockedExchange(&g_peak_ch[c], 0));
            // A 40 dB scale: -40 is where the noise floor stops
            // mattering and 0 is the wall. Twenty cells, so one cell is
            // 2 dB - finer than anyone can set a knob.
            int cells = (int)((db + 40.0) / 2.0 + 0.5);
            if (cells < 0)  cells = 0;
            if (cells > 20) cells = 20;
            char bar[24];
            for (int k = 0; k < 20; k++) bar[k] = (k < cells) ? '#' : '.';
            bar[20] = 0;
            const char* warn = (db > -3.0)  ? "  CLIP"
                             : (db > -10.0) ? "  hot"
                             : (db < -30.0) ? "  low"
                                            : "  ok";
            printf("  in%-2d %7.1f dBFS  [%s]%-7s\x1b[K\n",
                   InCh(c) + 1, db, bar, warn);
        }
        fflush(stdout);
    }
}

// Normalised cross-correlation of the captured stream against the generated
// one, over lags 0..max_lag. Returns the best correlation and writes the lag
// that produced it. This is what turns "audio came back" into a measured
// round-trip latency.
// `out_sub` (optional) receives the SUB-SAMPLE peak: the correlation a
// perfectly aligned copy would have scored, recovered by fitting a
// parabola through the peak and its neighbours.
//
// Why it matters here: this correlator searches INTEGER lags, so a path
// that delays by a fraction of a sample is penalised for the fraction
// alone - about 0.64 at half a sample with full-band noise, against
// 0.83 at zero. A resampler leaves exactly such a fractional delay, and
// its phase depends on where it started, so the same correct audio
// scores differently every session. Measured on this rig: a direct
// hardware loopback gave 0.781 three times to three digits, while the
// same jacks through an aggregate scattered 0.39 to 0.83. Reporting
// only the integer peak makes that look like an audio defect.
// The lag search, with the WINDOW START exposed.
//
// BestLag() picks one window a quarter into the capture and returns one
// number for the whole session. That is the right default and it cannot
// answer the question aggregation actually poses: a session that starts
// 100 frames misaligned and one that starts aligned and WALKS to 100
// frames produce the identical number. Sliding the window across a
// single capture separates them - flat means placement, a ramp means
// drift, a step means a discrete event with a timestamp to match
// against the hub log.
//
// `base_in` < 0 keeps the historical behaviour.
static double BestLagAt(const int32_t* ref, const int32_t* cap, long n,
                        long base_in, long max_lag, long win,
                        long* out_lag, double* out_sub) {
    *out_lag = -1;
    if (n < win + max_lag || win <= 0) return -1.0;
    const long base = base_in >= 0 ? base_in : n / 4;  // skip settling
    if (base < 0 || base + win + max_lag > n) return -1.0;

    // Pre-compute the reference window's energy once.
    double ref_e = 0.0;
    for (long i = 0; i < win; i++) {
        double r = (double)ref[base + i];
        ref_e += r * r;
    }
    if (ref_e <= 0.0) return -1.0;

    // Keep every score so the peak's neighbours are available for the
    // sub-sample fit. A lag search is at most a few thousand entries.
    double* scores = (double*)calloc((size_t)max_lag + 1, sizeof(double));
    double best = -1.0;
    for (long lag = 0; lag <= max_lag; lag++) {
        double dot = 0.0, cap_e = 0.0;
        for (long i = 0; i < win; i++) {
            double r = (double)ref[base + i];
            double c = (double)cap[base + i + lag];
            dot   += r * c;
            cap_e += c * c;
        }
        if (cap_e <= 0.0) continue;
        double corr = dot / sqrt(ref_e * cap_e);
        if (scores) scores[lag] = corr;
        if (corr > best) { best = corr; *out_lag = lag; }
    }

    if (out_sub) {
        *out_sub = best;
        // Parabolic fit through (lag-1, lag, lag+1). The vertex is the
        // value an exactly-aligned copy would have scored; the offset it
        // sits at is the fractional part of the delay.
        if (scores && *out_lag > 0 && *out_lag < max_lag) {
            const double ym = scores[*out_lag - 1];
            const double y0 = scores[*out_lag];
            const double yp = scores[*out_lag + 1];
            const double denom = (ym - 2.0 * y0 + yp);
            if (denom < 0.0) {                 // a real maximum
                const double d = 0.5 * (ym - yp) / denom;
                if (d > -1.0 && d < 1.0) {
                    *out_sub = y0 - 0.25 * (ym - yp) * d;
                    if (*out_sub > 1.0) *out_sub = 1.0;
                }
            }
        }
    }
    free(scores);
    return best;
}

static double BestLag(const int32_t* ref, const int32_t* cap, long n,
                      long max_lag, long win, long* out_lag,
                      double* out_sub) {
    return BestLagAt(ref, cap, n, -1, max_lag, win, out_lag, out_sub);
}

// --selftest-corr: prove BestLag actually recovers a known delay, with no
// hardware involved. A loopback latency figure is only worth reading if the
// estimator behind it has been checked, and a physical out->in cable is not
// always patched. Synthesises an attenuated, noisy, delayed copy and asserts
// the recovered lag is exact.
static int SelfTestCorr(void) {
    const long  n    = 96000;
    const long  lags[] = { 0, 137, 1024, 4801 };
    int bad = 0;

    int32_t* ref = (int32_t*)calloc((size_t)n, sizeof(int32_t));
    int32_t* cap = (int32_t*)calloc((size_t)n, sizeof(int32_t));
    if (!ref || !cap) { free(ref); free(cap); return EXIT_APIFAIL; }

    // Same generator --loopback transmits: noise, because a sine aliases.
    uint32_t lcg = 22222u;
    for (long i = 0; i < n; i++) {
        lcg = lcg * 1664525u + 1013904223u;
        ref[i] = (int32_t)(((double)(int32_t)lcg / 2147483648.0) * 0.5 * 2147483647.0);
    }

    for (size_t k = 0; k < _countof(lags); k++) {
        long want = lags[k];
        srand(1234);
        for (long i = 0; i < n; i++) {
            // Attenuated + noisy, as a real converter round trip would be.
            double src = (i - want) >= 0 ? (double)ref[i - want] : 0.0;
            double noise = ((double)rand() / RAND_MAX - 0.5) * 2.0 * 0.02 * 2147483647.0;
            cap[i] = (int32_t)(src * 0.25 + noise);
        }
        long got = -1;
        double corr = BestLag(ref, cap, n, 9600, 8192, &got, NULL);
        bool ok = (got == want) && corr > 0.5;
        if (!ok) bad++;
        if (g_json)
            printf("{\"type\":\"selftest\",\"expect_lag\":%ld,\"got_lag\":%ld,"
                   "\"corr\":%.3f,\"ok\":%s}\n", want, got, corr, ok ? "true" : "false");
        else
            printf("lag %5ld -> recovered %5ld  corr=%.3f  %s\n",
                   want, got, corr, ok ? "OK" : "MISMATCH");
    }
    free(ref);
    free(cap);
    if (!g_json) printf("%s\n", bad ? "SELFTEST FAILED" : "selftest passed");
    return bad ? EXIT_ASSERT : EXIT_OK;
}

typedef HRESULT (STDAPICALLTYPE *PFN_DllGetClassObject)(REFCLSID, REFIID, void**);

int wmain(int argc, wchar_t** argv) {
    const wchar_t* name = nullptr;
    const wchar_t* dll_path  = nullptr;  // --dll: bypass COM registration
    const wchar_t* clsid_arg = nullptr;  // --clsid: bypass the ASIO name lookup
    bool do_list = false;
    bool do_selftest = false;
    int seconds = 10;

    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"--name") && i + 1 < argc)          name = argv[++i];
        else if (!_wcsicmp(argv[i], L"--dll") && i + 1 < argc)      dll_path = argv[++i];
        else if (!_wcsicmp(argv[i], L"--clsid") && i + 1 < argc)    clsid_arg = argv[++i];
        else if (!_wcsicmp(argv[i], L"--list"))                     do_list = true;
        else if (!_wcsicmp(argv[i], L"--selftest-corr"))             do_selftest = true;
        else if (!_wcsicmp(argv[i], L"--json"))                     g_json = true;
        else if (!_wcsicmp(argv[i], L"--tone"))                     g_tone = true;
        else if (!_wcsicmp(argv[i], L"--ramp"))                     { g_tone = true; g_ramp = true; }
        else if (!_wcsicmp(argv[i], L"--tone-ch") && i + 1 < argc) {
            const wchar_t* spec = argv[++i];
            unsigned mask = 0;
            for (const wchar_t* q = spec; *q; ) {
                if (*q >= L'1' && *q <= L'9') {
                    int ch = _wtoi(q);                      // 1-based
                    if (ch >= 1 && ch <= 32) mask |= (1u << (ch - 1));
                    while (*q >= L'0' && *q <= L'9') q++;
                } else q++;
            }
            if (mask) g_tone_mask = mask;
        }
        else if (!_wcsicmp(argv[i], L"--meter"))                    g_meter = true;
        else if (!_wcsicmp(argv[i], L"--loopback"))                 g_loopback = true;
        else if (!_wcsicmp(argv[i], L"--levels"))                   g_levels = true;
        else if (!_wcsicmp(argv[i], L"--noise-lp") && i + 1 < argc)  g_noise_lp = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--lb-separate"))              g_lb_separate = true;
        else if (!_wcsicmp(argv[i], L"--lb-start") && i + 1 < argc)  g_lb_start = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--lb-windows") && i + 1 < argc) g_lb_windows = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--lb-capture") && i + 1 < argc) g_lb_capture = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--timeinfo"))                 g_use_timeinfo = true;
        else if (!_wcsicmp(argv[i], L"--rate") && i + 1 < argc)     g_rate = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--buffer") && i + 1 < argc)   g_force_buffer = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--channels") && i + 1 < argc) g_channels = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--no-input"))                 g_no_input = 1;
        else if (!_wcsicmp(argv[i], L"--in-map") && i + 1 < argc) {
            // Comma-separated 1-based input channels to open, e.g. "3,4".
            // Opens ONLY those, reproducing a DAW whose input bus is mapped
            // to a subset of the device's channels.
            const wchar_t* spec = argv[++i];
            g_in_map_n = 0;
            for (const wchar_t* q = spec; *q && g_in_map_n < MAX_CH; ) {
                if (*q >= L'1' && *q <= L'9') {
                    int ch = _wtoi(q);                      // 1-based
                    if (ch >= 1 && ch <= MAX_CH) g_in_map[g_in_map_n++] = ch - 1;
                    while (*q >= L'0' && *q <= L'9') q++;
                } else {
                    q++;
                }
            }
        }
        else if (!_wcsicmp(argv[i], L"--out-map") && i + 1 < argc) {
            const wchar_t* spec = argv[++i];
            g_out_map_n = 0;
            for (const wchar_t* q = spec; *q && g_out_map_n < MAX_CH; ) {
                if (*q >= L'1' && *q <= L'9') {
                    int ch = _wtoi(q);                      // 1-based
                    if (ch >= 1 && ch <= MAX_CH) g_out_map[g_out_map_n++] = ch - 1;
                    while (*q >= L'0' && *q <= L'9') q++;
                } else {
                    q++;
                }
            }
        }
        else if (!_wcsicmp(argv[i], L"--jitter") && i + 1 < argc)   g_jitter_ms = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--amp") && i + 1 < argc)      g_amp = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--freq") && i + 1 < argc)     g_freq = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--seconds") && i + 1 < argc)  seconds = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--expect-peak-db") && i + 1 < argc) g_exp_peak_db = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--tolerance") && i + 1 < argc)      g_exp_tol_db  = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--expect-nonzero") && i + 1 < argc) g_exp_nonzero = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--expect-corr") && i + 1 < argc)    g_exp_corr    = _wtof(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--min-switches") && i + 1 < argc)   g_exp_min_sw  = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--assume-rate"))                    g_assume_rate = 1;
        else if (!_wcsicmp(argv[i], L"--expect-silence"))                 g_exp_silence = true;
        else if (!_wcsicmp(argv[i], L"--expect-map"))                     g_expect_map  = true;
        else if (!_wcsicmp(argv[i], L"--switch-channels") && i + 1 < argc) g_switch_channels = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--switch-at") && i + 1 < argc)       g_switch_at       = _wtoi(argv[++i]);
        else if (!_wcsicmp(argv[i], L"--expect-channels") && i + 1 < argc) g_expect_channels = _wtoi(argv[++i]);
        else { fwprintf(stderr, L"unknown arg: %s\n", argv[i]); return EXIT_USAGE; }
    }

    if (do_list)     return ListDrivers();
    if (do_selftest) return SelfTestCorr();

    if (g_ramp && g_freq == 997.0) g_freq = 20.0;   // the ramp's own default
    if (g_loopback) { g_tone = true; g_meter = true; }
    // --levels needs a signal to show and inputs to show it on.
    if (g_levels)   { g_tone = true; g_meter = true; }

    if (!name || (!g_tone && !g_meter)) {
        fprintf(stderr,
            "usage: asiohost --name <AsioName> (--tone|--meter|--loopback)\n"
            "       asiohost --list\n"
            "       asiohost --selftest-corr    check the loopback estimator\n"
            "\n"
            "  --dll PATH        load that DLL directly (bypass registration)\n"
            "  --clsid {GUID}    use this CLSID instead of HKLM\\SOFTWARE\\ASIO\\<name>:\n"
            "                    a slot not yet through DllRegisterServer\n"
            "  --rate HZ         request a sample rate (default 48000)\n"
            "  --buffer N        force a buffer size in frames\n"
            "  --channels N      channels per direction (default 2, max %d)\n"
            "  --tone-ch 3,4     send the tone to these output channels only\n"
            "  --ramp            a sawtooth at --freq (default 20 Hz) instead of\n"
            "                    the sine: shows dropped and repeated frames,\n"
            "                    which a sine hides\n"
            "  --no-input        open outputs only, leaving the capture\n"
            "                    interface free for the hub or another app\n"
            "  --in-map 3,4      open ONLY these input channels (sparse open,\n"
            "                    as a DAW does when a bus uses a subset)\n"
            "  --out-map 2       open ONLY these output channels; the tone must\n"
            "                    come out of exactly those\n"
            "  --seconds N       run duration (default 10)\n"
            "  --lb-separate     --loopback: a different noise on every output;\n"
            "                    input N is correlated with output N's noise, and\n"
            "                    a crossed cable scores no correlation\n"
            "  --noise-lp HZ     --loopback: band-limit the test noise, so a device\n"
            "                    that rolls off early is still excited where\n"
            "                    it responds\n"
            "  --levels          live per-input meter, redrawn in place,\n"
            "                    for setting analog gains by hand\n"
            "  --lb-start S      --loopback: settle S s before capturing,\n"
            "  --lb-capture S    --loopback: keep S seconds for correlation\n"
            "  --lb-windows N    --loopback: report the offset in N windows\n"
            "                    across the capture - flat means a placement\n"
            "                    error, a ramp means drift. Needs a capture\n"
            "                    long enough to hold them (--lb-capture)\n"
            "                    so the figure describes steady state\n"
            "                    rather than a servo still acquiring\n"
            "  --amp F --freq F  tone shape\n"
            "  --jitter MS       sleep up to MS inside the callback\n"
            "  --timeinfo        use bufferSwitchTimeInfo\n"
            "  --json            NDJSON on stdout instead of prose\n"
            "\n"
            "  assertions (exit 3 if they fail):\n"
            "  --expect-peak-db X [--tolerance D]   peak must be X +/- D dBFS (D=3)\n"
            "  --expect-nonzero P                   at least P%% of samples nonzero\n"
            "  --expect-silence                     nothing above -90 dBFS\n"
            "  --expect-corr C                      --loopback correlation >= C\n"
            "  --expect-map                         the device block the panel would open\n"
            "                                       is ours: streaming, owner_pid = this pid (A17)\n"
            "  --expect-channels N                  after --switch-channels, the driver reports\n"
            "                                       N channels on the mapped direction (A18)\n"
            "  kept-instance channel switch (A18):\n"
            "  --switch-channels N [--switch-at S]  at S seconds (default: half way) open the\n"
            "                                       driver's own settings dialog, set the channel\n"
            "                                       mode to N, Apply, then stop/dispose/createBuffers\n"
            "                                       (with --in-map/--out-map)/start on the SAME\n"
            "                                       instance; the summary judges the audio after it\n"
            "  --min-switches N                     at least N callbacks/second\n"
            "\n"
            "  --assume-rate     behave as a NON-COMPLIANT host: ignore the\n"
            "                    return code from setSampleRate and the rate\n"
            "                    getSampleRate reports back, and keep running\n"
            "                    at the rate asked for with --rate. Reproduces\n"
            "                    a host that proceeds believing it got a rate\n"
            "                    the driver refused. The measured frames/s in\n"
            "                    the summary is what catches it; it is checked\n"
            "                    every run and fails at more than 3%% off.\n",
            MAX_CH);
        return EXIT_USAGE;
    }
    if (g_channels < 1 || g_channels > MAX_CH) {
        fprintf(stderr, "--channels must be 1..%d\n", MAX_CH);
        return EXIT_USAGE;
    }

    // CLSID from HKLM\SOFTWARE\ASIO\<name>\CLSID — the DAW lookup path.
    // Or given outright with --clsid: a slot that exists in
    // HKLM\SOFTWARE\emusbk\VirtualSlots but has not been through the
    // elevated DllRegisterServer has no ASIO entry yet, and a build-tree
    // test should not need one (virtual slot n is {B7E4D6xx-...} with
    // xx = 0x01 + n; see CLSID_EmuVirtualSlot in emusbk_asio_dll.cpp).
    wchar_t clsid_str[64] = L"";
    if (clsid_arg) {
        wcsncpy_s(clsid_str, _countof(clsid_str), clsid_arg, _TRUNCATE);
    } else {
        wchar_t key[320];
        swprintf(key, _countof(key), L"SOFTWARE\\ASIO\\%s", name);
        DWORD bytes = sizeof(clsid_str);
        LSTATUS ls = RegGetValueW(HKEY_LOCAL_MACHINE, key, L"CLSID",
                                  RRF_RT_REG_SZ, NULL, clsid_str, &bytes);
        if (ls != ERROR_SUCCESS) return Fail("read HKLM\\SOFTWARE\\ASIO\\<name>\\CLSID", ls);
    }

    CLSID clsid;
    if (FAILED(CLSIDFromString(clsid_str, &clsid))) return Fail("CLSIDFromString", 0);

    HRESULT hr = CoInitialize(NULL);
    if (FAILED(hr)) return Fail("CoInitialize", hr);

    if (dll_path) {
        // --dll: load the given DLL directly (build-tree testing without
        // re-deploying) and go through its class factory by hand.
        HMODULE mod = LoadLibraryW(dll_path);
        if (!mod) return Fail("LoadLibrary(--dll)", (long)GetLastError());
        PFN_DllGetClassObject gco =
            (PFN_DllGetClassObject)GetProcAddress(mod, "DllGetClassObject");
        if (!gco) return Fail("GetProcAddress(DllGetClassObject)", 0);
        IClassFactory* cf = nullptr;
        hr = gco(clsid, IID_IClassFactory, (void**)&cf);
        if (FAILED(hr) || !cf) return Fail("DllGetClassObject", hr);
        hr = cf->CreateInstance(NULL, clsid, (void**)&g_asio);   // IID == CLSID
        cf->Release();
        if (FAILED(hr) || !g_asio) return Fail("CreateInstance", hr);
        if (!g_json) wprintf(L"loaded : %s\n", dll_path);
    } else {
        // ASIO convention: IID == CLSID.
        hr = CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, clsid, (void**)&g_asio);
        if (FAILED(hr) || !g_asio) return Fail("CoCreateInstance", hr);
    }

    if (g_asio->init(NULL) != ASIOTrue) return Fail("init", 0);

    char drv[64] = ""; g_asio->getDriverName(drv);

    const double asked_rate = g_rate;
    ASIOError ae = g_asio->setSampleRate(g_rate);
    ASIOSampleRate cur = 0; g_asio->getSampleRate(&cur);
    g_driver_rate = (double)cur;
    if (!g_assume_rate) {
        g_rate = cur > 0 ? (double)cur : g_rate;    // compliant: believe it
    } else if (ae != 0 || (cur > 0 && (double)cur != asked_rate)) {
        // Ignore both the rejection and the correction, and keep
        // generating / interpreting at the rate we asked for.
        fprintf(stderr, "NONCOMPLIANT: setSampleRate(%.0f) rc=%ld, driver "
                        "reports %.0f - ignoring both, proceeding as %.0f\n",
                asked_rate, (long)ae, (double)cur, asked_rate);
    }

    long mn = 0, mx = 0, pref = 0, gran = 0;
    g_asio->getBufferSize(&mn, &mx, &pref, &gran);
    g_buffer_frames = g_force_buffer > 0 ? g_force_buffer : pref;

    long nin = 0, nout = 0;
    g_asio->getChannels(&nin, &nout);
    g_nin_now = nin; g_nout_now = nout;
    // Clamp each direction SEPARATELY. These devices are not symmetric: the
    // 0204 is 2 in / 4 out, and clamping both to min(in,out) silently
    // dropped it to 2 outputs, making channels 3-4 impossible to test.
    // OUTPUT-ONLY DRIVERS ARE LEGAL, and one of ours is: an aggregate
    // advertises 0 inputs until capture lands, deliberately, so a DAW is
    // never offered record-armed tracks that would capture silence.
    // Requiring an input here made the harness unable to test exactly
    // the endpoint whose output it was needed for.
    if (nout < 1) return Fail("driver reports no output channels", 0);
    if (nin < 1 && !g_no_input) {
        return Fail("driver reports no input channels (use --no-input)", 0);
    }
    g_in_ch  = (int)(nin  < g_channels ? nin  : g_channels);
    if (g_no_input) g_in_ch = 0;      // play only; leave capture to others
    g_out_ch = (int)(nout < g_channels ? nout : g_channels);
    if ((g_in_ch != g_channels || g_out_ch != g_channels) && !g_json) {
        fprintf(stderr, "note: driver has %ld in / %ld out; using %d in / %d out\n",
                nin, nout, g_in_ch, g_out_ch);
    }
    g_channels = g_in_ch > g_out_ch ? g_in_ch : g_out_ch;   // for reporting

    if (g_json) {
        char d1[128]; JsonEscape(drv, d1, sizeof(d1));
        printf("{\"type\":\"open\",\"driver\":\"%s\",\"rate\":%.0f,\"buffer\":%ld,"
               "\"channels\":%d,\"set_rate_rc\":%ld}\n",
               d1, g_rate, g_buffer_frames, g_channels, (long)ae);
    } else {
        printf("driver : %s\n", drv);
        printf("rate   : %.0f Hz (setSampleRate rc=%ld)\n", g_rate, (long)ae);
        printf("buffer : %ld frames (min %ld max %ld gran %ld)%s\n",
               g_buffer_frames, mn, mx, gran, g_force_buffer > 0 ? " [forced]" : "");
        printf("chans  : %d per direction\n", g_channels);
        // Ask the driver what it CALLS each channel. On a multi-bus device
        // this is the only reliable way to learn which ASIO index reaches
        // which physical output — assuming "3-4 must be the aux pair" is
        // how you end up chasing silence that was never routed anywhere.
        for (int c = 0; c < g_in_ch; c++) {
            ASIOChannelInfo ci;
            memset(&ci, 0, sizeof(ci));
            ci.channel = c; ci.isInput = ASIOTrue;
            if (g_asio->getChannelInfo(&ci) == ASE_OK)
                printf("  in  %d : %-24s type=%ld\n", c + 1, ci.name, (long)ci.type);
        }
        for (int c = 0; c < g_out_ch; c++) {
            ASIOChannelInfo ci;
            memset(&ci, 0, sizeof(ci));
            ci.channel = c; ci.isInput = ASIOFalse;
            if (g_asio->getChannelInfo(&ci) == ASE_OK)
                printf("  out %d : %-24s type=%ld\n", c + 1, ci.name, (long)ci.type);
        }
    }

    // Loopback capture buffers: the whole run, capped so a long --seconds
    // cannot exhaust memory. Correlation only needs a few seconds.
    if (g_loopback) {
        g_lb_skip = (long)(g_lb_start * g_rate);
        double cap_secs = g_lb_capture;
        if (cap_secs < 1.0)   cap_secs = 1.0;
        if (cap_secs > 300.0) cap_secs = 300.0;
        if ((double)seconds < cap_secs) cap_secs = (double)seconds;
        g_lb_cap_max = (long)(g_rate * cap_secs);
        g_lb_ref  = (int32_t*)calloc((size_t)g_lb_cap_max, sizeof(int32_t));
        g_lb_cap  = (int32_t*)calloc((size_t)g_lb_cap_max, sizeof(int32_t));
        g_lb_cap2 = (int32_t*)calloc((size_t)g_lb_cap_max, sizeof(int32_t));
        if (!g_lb_ref || !g_lb_cap) return Fail("loopback buffer alloc", 0);
        if (g_lb_separate) {
            g_lb_ref2 = (int32_t*)calloc((size_t)g_lb_cap_max, sizeof(int32_t));
            if (!g_lb_ref2) return Fail("loopback buffer alloc", 0);
            // Distinct, fixed seeds: repeatable runs, unrelated sequences.
            for (int c = 0; c < MAX_CH; c++) {
                g_lcg_ch[c] = 22222u + 0x9E3779B9u * (uint32_t)(c + 1);
                g_lp_ch[c]  = 0.0;
            }
        }
    }

    // An explicit --in-map overrides both the count and the channel numbers:
    // we open exactly the channels listed, in the order listed.
    // With a switch pending the maps apply to the REOPEN: they may name
    // channels that exist only after it. The first open is the plain one.
    if (g_in_map_n > 0 && g_switch_channels <= 0) {
        g_in_ch = g_in_map_n;
        if (!g_json) {
            printf("input map   : opening %d input channel(s):", g_in_ch);
            for (int c = 0; c < g_in_ch; c++) printf(" %d", g_in_map[c] + 1);
            printf("  (sparse open)\n");
        }
    }

    if (g_out_map_n > 0 && g_switch_channels <= 0) {
        g_out_ch = g_out_map_n;
        if (!g_json) {
            printf("output map  : opening %d output channel(s):", g_out_ch);
            for (int c = 0; c < g_out_ch; c++) printf(" %d", g_out_map[c] + 1);
            printf("  (sparse open)\n");
        }
    }

    memset(g_infos, 0, sizeof(g_infos));
    for (int c = 0; c < g_in_ch; c++) {
        g_infos[c].isInput    = ASIOTrue;            // inputs first
        g_infos[c].channelNum = InCh(c);
    }
    for (int c = 0; c < g_out_ch; c++) {             // then outputs
        g_infos[g_in_ch + c].isInput    = ASIOFalse;
        g_infos[g_in_ch + c].channelNum = OutCh(c);
    }

    ASIOCallbacks cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.bufferSwitch         = &CbBufferSwitch;
    cbs.sampleRateDidChange  = &CbSampleRateDidChange;
    cbs.asioMessage          = &CbAsioMessage;
    cbs.bufferSwitchTimeInfo = &CbBufferSwitchTimeInfo;

    ae = g_asio->createBuffers(g_infos, g_in_ch + g_out_ch, g_buffer_frames, &cbs);
    if (ae != ASE_OK) return Fail("createBuffers", (long)ae);

    // Probe support BEFORE start: outputReady() returning ASE_OK means the
    // driver wants to be told when the output buffers are filled.
    g_output_ready = (g_asio->outputReady() == ASE_OK);
    if (!g_json)
        printf("outrdy : %s\n", g_output_ready ? "yes" : "not supported");

    ae = g_asio->start();
    if (ae != ASE_OK) {
        // As a host does: a refused start still has its buffers disposed,
        // and that dispose writes the device block (2026-09-04 audit, H7) - leaving
        // it out skipped the very write a refusal test is for.
        const int rc = Fail("start", (long)ae);
        g_asio->disposeBuffers();
        return rc;
    }

    // What the driver CLAIMS, asked while streaming - the figure a DAW uses
    // to place a recording. Its engines are open now, so this is the running
    // value, not the idle estimate. The loopback measures the truth; the
    // difference is latency the driver is not reporting (see the summary).
    if (g_asio->getLatencies(&g_rep_in, &g_rep_out) != ASE_OK) {
        g_rep_in = g_rep_out = -1;
    }

    if (g_expect_map) {
        CheckDeviceMapping(name);
        if (g_json) {
            printf("{\"type\":\"map\",\"name\":\"%s\",\"owner_pid\":%ld,\"streaming\":%ld,"
                   "\"our_pid\":%lu,\"ok\":%d}\n",
                   g_map_name, g_map_owner, g_map_streaming,
                   (unsigned long)GetCurrentProcessId(), g_map_ok);
        } else {
            printf("map    : %s owner_pid=%ld streaming=%ld (we are %lu) -> %s\n",
                   g_map_name, g_map_owner, g_map_streaming,
                   (unsigned long)GetCurrentProcessId(), g_map_ok == 1 ? "ok" : "WRONG");
        }
    }
    if (g_switch_channels > 0 && g_switch_at < 0) g_switch_at = seconds / 2;

    if (!g_json) {
        printf("running %s for %d s...\n",
               g_loopback ? "LOOPBACK" : (g_tone ? "TONE" : "METER"), seconds);
    }

    if (g_levels) {
        printf("live levels - Ctrl+C to stop\n\n");
    }
    if (g_levels) LevelsDisplay(seconds);
    for (int s = 0; s < seconds && !g_levels; s++) {
        if (g_switch_channels > 0 && s == g_switch_at) {
            int rc = DriveChannelSwitch(g_switch_channels);
            if (rc == 0) rc = ReopenAfterSwitch(&cbs, s);
            if (rc) return rc;
        }
        Sleep(1000);
        LONG sw   = InterlockedExchange(&g_switches, 0);
        LONG peak = InterlockedExchange(&g_peak_abs, 0);
        // A zero run is only *recorded* when a nonzero sample ends it, so an
        // entirely silent second would otherwise report 0 — exactly backwards.
        // Fold the run still in progress into the reading.
        LONG mzr  = InterlockedExchange(&g_max_zero_run, 0);
        if (g_cur_zero_run > mzr) mzr = g_cur_zero_run;
        LONG64 tot = g_total_samples, nz = g_nonzero_samples;
        g_total_samples = 0; g_nonzero_samples = 0;

        if (peak > g_run_peak) g_run_peak = peak;
        if (mzr  > g_run_max_zero_run) g_run_max_zero_run = mzr;
        if (sw   < g_run_min_switches) g_run_min_switches = sw;
        g_run_total   += tot;
        g_run_nonzero += nz;

        double dbfs  = ToDbfs(peak);
        double nzpct = tot > 0 ? 100.0 * (double)nz / (double)tot : 0.0;

        // OBSERVED frame rate: one switch delivers one buffer, so
        // switches x buffer_frames per second is the rate the driver is
        // really running at, independent of anything it CLAIMS. This is
        // what catches host and driver disagreeing, and it is the only
        // cross-check available to a host that ignored the driver's
        // answer (--assume-rate).
        const double obs_rate = (double)sw * (double)g_buffer_frames;
        if (obs_rate > 0.0) {
            if (obs_rate > g_obs_rate_max) g_obs_rate_max = obs_rate;
            if (obs_rate < g_obs_rate_min) g_obs_rate_min = obs_rate;
            g_obs_rate_sum += obs_rate;
            g_obs_rate_n++;
        }

        if (g_json) {
            printf("{\"type\":\"tick\",\"t\":%d,\"switches\":%ld,\"peak_dbfs\":%.1f,"
                   "\"nonzero_pct\":%.1f,\"max_zero_run\":%ld,\"obs_rate\":%.0f}\n",
                   s + 1, (long)sw, dbfs, nzpct, (long)mzr, obs_rate);
        } else if (g_meter) {
            printf("[%2d] switches=%ld peak=%7.1f dBFS  nonzero=%5.1f%%  maxZeroRun=%ld\n",
                   s + 1, (long)sw, dbfs, nzpct, (long)mzr);
            if (g_first_dumped == 1) {
                printf("     first nonzero frames (L,R hex): ");
                for (int k = 0; k < 8; k += 2)
                    printf("%08X,%08X  ", (unsigned)g_first_frame[k],
                                          (unsigned)g_first_frame[k + 1]);
                printf("\n");
                g_first_dumped = 2;   // print once
            }
        } else {
            printf("[%2d] switches=%ld (feeding %.0f Hz @ %.2f amp)\n",
                   s + 1, (long)sw, g_freq, g_amp);
        }
        fflush(stdout);
    }

    g_asio->stop();
    g_asio->disposeBuffers();

    // ---- loopback analysis -------------------------------------------
    double corr = -1.0;
    double corr_sub = -1.0;      // peak with the fractional offset removed
    double lag_ms = -1.0;
    long   lag_frames = -1;
    if (g_loopback) {
        long n = g_lb_n;
        long win = 8192;
        if (win > n / 8) win = n / 8;
        long max_lag = (long)(g_rate / 5.0);         // search up to 200 ms
        if (max_lag > n / 4) max_lag = n / 4;
        corr = BestLag(g_lb_ref, g_lb_cap, n, max_lag, win, &lag_frames,
                       &corr_sub);
        if (lag_frames >= 0) lag_ms = 1000.0 * (double)lag_frames / g_rate;
    }

    // ---- assertions ---------------------------------------------------
    double run_db    = ToDbfs(g_run_peak);
    double run_nzpct = g_run_total > 0
                     ? 100.0 * (double)g_run_nonzero / (double)g_run_total : 0.0;
    int failures = 0;
    char fail_why[512] = "";

    #define ASSERT_FAIL(fmt, ...) do {                                        \
        failures++;                                                           \
        char one[192];                                                        \
        snprintf(one, sizeof(one), fmt, __VA_ARGS__);                         \
        if (fail_why[0]) strncat_s(fail_why, sizeof(fail_why), "; ", _TRUNCATE); \
        strncat_s(fail_why, sizeof(fail_why), one, _TRUNCATE);                \
    } while (0)

    if (g_exp_peak_db <= 0.0) {
        double d = run_db - g_exp_peak_db;
        if (d < 0) d = -d;
        if (d > g_exp_tol_db)
            ASSERT_FAIL("peak %.1f dBFS not within %.1f of %.1f",
                        run_db, g_exp_tol_db, g_exp_peak_db);
    }
    if (g_exp_nonzero >= 0.0 && run_nzpct < g_exp_nonzero)
        ASSERT_FAIL("nonzero %.1f%% < required %.1f%%", run_nzpct, g_exp_nonzero);
    if (g_exp_silence && run_db > -90.0)
        ASSERT_FAIL("expected silence but peak was %.1f dBFS", run_db);
    if (g_exp_min_sw >= 0 && g_run_min_switches < g_exp_min_sw)
        ASSERT_FAIL("slowest second had %ld callbacks < required %ld",
                    (long)g_run_min_switches, g_exp_min_sw);
    if (g_exp_corr >= 0.0 && corr < g_exp_corr)
        ASSERT_FAIL("loopback correlation %.3f < required %.3f", corr, g_exp_corr);
    if (g_expect_map && g_map_ok != 1)
        ASSERT_FAIL("device block %s: owner_pid %ld streaming %ld, want ours (%lu) and streaming",
                    g_map_name, g_map_owner, g_map_streaming,
                    (unsigned long)GetCurrentProcessId());
    if (g_expect_channels > 0) {
        const long have = g_in_map_n > 0 ? g_nin_now : g_nout_now;
        if (have != g_expect_channels)
            ASSERT_FAIL("driver reports %ld %s channels after the switch, expected %d",
                        have, g_in_map_n > 0 ? "input" : "output", g_expect_channels);
    }

    // Rate reality check. The MEASURED frame rate is switches x buffer
    // per second; compare it against what this host believes it is
    // running at. A compliant run should agree within a per-cent or so
    // (scheduling jitter moves whole callbacks between seconds). A
    // disagreement means the audio is moving at a different speed from
    // the one the host is generating and interpreting it at — the exact
    // failure a host that ignores setSampleRate's rejection produces,
    // and one that is otherwise completely silent: no error, no dropout,
    // just wrong-speed audio.
    const double obs_avg = g_obs_rate_n > 0
                               ? g_obs_rate_sum / (double)g_obs_rate_n : 0.0;
    if (obs_avg > 0.0 && g_rate > 0.0) {
        const double ratio = obs_avg / g_rate;
        if (ratio < 0.97 || ratio > 1.03) {
            ASSERT_FAIL("observed %.0f frames/s vs assumed %.0f (x%.3f) — "
                        "host and driver disagree about the rate",
                        obs_avg, g_rate, ratio);
        }
    }

    if (g_json) {
        char w1[600]; JsonEscape(fail_why, w1, sizeof(w1));
        printf("{\"type\":\"summary\",\"peak_dbfs\":%.1f,\"nonzero_pct\":%.1f,"
               "\"min_switches\":%ld,\"max_zero_run\":%ld,"
               "\"loopback_corr\":%.3f,\"loopback_lag_frames\":%ld,\"loopback_lag_ms\":%.2f,"
               "\"loopback_frames\":%ld,\"rep_in\":%ld,\"rep_out\":%ld,"
               "\"obs_rate\":%.0f,\"assumed_rate\":%.0f,"
               "\"driver_rate\":%.0f,\"assume_rate\":%d,"
               "\"map_ok\":%d,\"in_ch\":%ld,\"out_ch\":%ld,\"reset_requests\":%ld,"
               "\"assert_failures\":%d,\"why\":\"%s\"}\n",
               run_db, run_nzpct, (long)g_run_min_switches, (long)g_run_max_zero_run,
               corr, lag_frames, lag_ms, (long)g_lb_n, g_rep_in, g_rep_out,
               obs_avg, g_rate, g_driver_rate, g_assume_rate,
               g_map_ok, g_nin_now, g_nout_now, (long)g_reset_requests, failures, w1);
    } else {
        printf("---- summary ----\n");
        printf("peak        : %.1f dBFS\n", run_db);
        // Per-input-channel peaks: which physical pair actually carried
        // signal. Names come from the driver, so "S/PDIF L" is labelled as
        // such — the aggregate peak above cannot tell analog from digital.
        for (int c = 0; c < g_in_ch && c < MAX_CH; c++) {
            ASIOChannelInfo ci;
            memset(&ci, 0, sizeof(ci));
            ci.channel = InCh(c); ci.isInput = ASIOTrue;
            const char* nm = (g_asio->getChannelInfo(&ci) == ASE_OK) ? ci.name : "?";
            {
                // Two zero crossings per cycle, over the whole run.
                const double hz = (double)g_zx_ch[c] / (2.0 * (double)seconds);
                printf("  in %d %-16s: %.1f dBFS   %.0f Hz\n",
                       InCh(c) + 1, nm, ToDbfs(g_peak_ch[c]), hz);
            }
        }
        printf("nonzero     : %.1f %%\n", run_nzpct);
        printf("min switches: %ld / s\n", (long)g_run_min_switches);
        printf("max zero run: %ld samples\n", (long)g_run_max_zero_run);
        // Measured against believed. Printed always, not only when they
        // disagree: a rate check that appears only on failure cannot be
        // distinguished from one that never ran.
        printf("rate        : assumed %.0f, measured %.0f frames/s"
               " (min %.0f max %.0f)\n",
               g_rate, obs_avg,
               g_obs_rate_n ? g_obs_rate_min : 0.0, g_obs_rate_max);
        if (g_assume_rate) {
            printf("              NONCOMPLIANT mode: driver reported %.0f\n",
                   g_driver_rate);
        }
        if (g_loopback) {
            if (corr >= 0.0)
                printf("loopback    : corr=%.3f (sub-sample peak %.3f) "
                       "lag=%ld frames (%.2f ms) over %ld captured\n",
                       corr, corr_sub, lag_frames, lag_ms, (long)g_lb_n);
            // MEASURED AGAINST REPORTED. A DAW shifts a recording back by
            // input + output latency; the loopback lag is exactly what that
            // shift has to equal. The remainder is latency the driver does
            // not report - positive: recordings land LATE by that much.
            if (corr >= 0.0 && g_rep_in >= 0 && g_rep_out >= 0) {
                const long rep  = g_rep_in + g_rep_out;
                const long miss = lag_frames - rep;
                printf("reported    : in %ld + out %ld = %ld frames (%.2f ms)\n",
                       g_rep_in, g_rep_out, rep, 1000.0 * (double)rep / g_rate);
                printf("unreported  : %ld frames (%.3f ms)  = measured - reported\n",
                       miss, 1000.0 * (double)miss / g_rate);
            }
                // A VS B: how far apart two members heard one instant.
                //
                // Searched in BOTH directions, because either member may
                // be the earlier one and a one-sided search would report
                // zero for half the possible answers.
                if (g_lb_cap2 && g_in_ch > 1) {
                    // EACH CAPTURE AGAINST THE REFERENCE, then subtract.
                    //
                    // Correlating the two captures against EACH OTHER
                    // looks like the direct route and measures worse:
                    // the two members' preamps shape broadband noise
                    // differently, so their similarity to each other is
                    // poorer than either one's similarity to the signal
                    // that produced them. Measured on this rig, A-vs-B
                    // scored 0.14-0.25 while each channel scored
                    // 0.85-0.91 against the reference.
                    //
                    // Both lags are measured against the SAME reference
                    // in the SAME capture pass, so everything they have
                    // in common - the output path, the analog send, the
                    // session's cushions - cancels in the difference,
                    // which is the whole point. Each half is measured at
                    // a correlation worth quoting.
                    long lag2 = -1;
                    double sub2 = -1.0;
                    const long n2 = g_lb_n;
                    long win2 = 8192; if (win2 > n2 / 8) win2 = n2 / 8;
                    long mx2 = (long)(g_rate / 5.0);
                    if (mx2 > n2 / 4) mx2 = n2 / 4;
                    // Input B's own reference under --lb-separate.
                    const int32_t* ref_b = g_lb_ref2 ? g_lb_ref2 : g_lb_ref;
                    const double c2 = BestLag(ref_b, g_lb_cap2, n2,
                                              mx2, win2, &lag2, &sub2);
                    printf("input B     : corr=%.3f (sub-sample peak %.3f) "
                           "lag=%ld frames (%.2f ms)\n",
                           c2, sub2, lag2, 1000.0 * (double)lag2 / g_rate);
                    if (lag_frames >= 0 && lag2 >= 0) {
                        const long off = lag2 - lag_frames;
                        printf("members     : offset=%+ld frames (%+.3f ms)"
                               "   [A corr %.3f, B corr %.3f]\n",
                               off, 1000.0 * (double)off / g_rate,
                               corr, c2);
                    }
                    // CROSSED: each input against the OTHER output's
                    // noise. Near zero is the proof that A hears only A's
                    // output and B only B's; a high score here means a
                    // cable (or a route) delivers one output to the wrong
                    // input, and the lags above belong to that path.
                    if (g_lb_ref2) {
                        long xl1 = -1, xl2 = -1;
                        const double x1 = BestLag(g_lb_ref2, g_lb_cap, n2,
                                                  mx2, win2, &xl1, NULL);
                        const double x2 = BestLag(g_lb_ref, g_lb_cap2, n2,
                                                  mx2, win2, &xl2, NULL);
                        printf("crossed     : A vs B's noise corr=%.3f, "
                               "B vs A's noise corr=%.3f%s\n",
                               x1, x2,
                               (x1 > 0.3 || x2 > 0.3) ? "   <- CROSSED PATH"
                                                      : "   (separate paths)");
                    }

                    // ---- the offset OVER TIME ------------------------
                    //
                    // SAY WHEN IT IS OFF. A long capture exists to be
                    // sliced; keeping 90 s and then printing one number
                    // is almost always a forgotten flag, and it costs
                    // the whole run to find out. Measured the expensive
                    // way: six 110 s runs produced no track because
                    // --lb-windows was never passed.
                    if (g_lb_windows <= 1 && g_lb_capture > 20.0) {
                        printf("track       : not measured - pass "
                               "--lb-windows 16 to slice this capture\n");
                    }
                    if (g_lb_windows > 1) {
                        // Cheaper per window than the headline figure,
                        // deliberately: the lag is already known to
                        // within a period, so searching 0..200 ms again
                        // twenty times over is wasted work. A shorter
                        // window costs correlation quality, which is
                        // acceptable here - the question is whether the
                        // offset MOVES, not what it is to three digits.
                        long win_s = 4096; if (win_s > win2) win_s = win2;
                        long mx_s  = mx2;
                        {
                            long hi = (lag_frames > lag2 ? lag_frames : lag2);
                            if (hi > 0 && hi + 1024 < mx_s) mx_s = hi + 1024;
                        }
                        long span = n2 - win_s - mx_s;
                        if (span > 0) {
                            printf("track       : offset across the capture, "
                                   "%d windows of %ld frames\n",
                                   g_lb_windows, win_s);
                            printf("               t(s)   lagA   lagB   "
                                   "offset            corrA corrB\n");
                            for (int k = 0; k < g_lb_windows; k++) {
                                const long base = (long)
                                    ((double)span * (double)k /
                                     (double)(g_lb_windows - 1));
                                long la = -1, lb = -1;
                                double sa = -1.0, sb = -1.0;
                                const double ca = BestLagAt(g_lb_ref, g_lb_cap,
                                        n2, base, mx_s, win_s, &la, &sa);
                                const double cb = BestLagAt(ref_b, g_lb_cap2,
                                        n2, base, mx_s, win_s, &lb, &sb);
                                if (la < 0 || lb < 0) continue;
                                printf("              %5.1f  %5ld  %5ld  "
                                       "%+5ld fr (%+7.3f ms)  %.3f %.3f\n",
                                       g_lb_start + (double)base / g_rate,
                                       la, lb, lb - la,
                                       1000.0 * (double)(lb - la) / g_rate,
                                       ca, cb);
                                fflush(stdout);
                            }
                        }
                    }
                }
            else if (g_run_peak == 0)
                printf("loopback    : input was SILENT over %ld frames — nothing returned.\n"
                       "              Patch a cable out->in, or route a path in the panel.\n",
                       (long)g_lb_n);
            else
                printf("loopback    : too little data to correlate (%ld frames)\n",
                       (long)g_lb_n);
        }
        if (failures) printf("ASSERTIONS FAILED: %s\n", fail_why);
        else          printf("assertions  : all passed\n");
    }
    fflush(stdout);

    g_asio->Release();
    CoUninitialize();
    free(g_lb_ref);
    free(g_lb_ref2);
    free(g_lb_cap);
    return failures ? EXIT_ASSERT : EXIT_OK;
}
