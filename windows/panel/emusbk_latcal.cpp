// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_latcal.cpp — a unit's own latency calibration. The design, the
// phases and the status block are in emusbk_latcal.h.
//
// Runs in the PANEL's process, on a worker thread of its own (since the
// suite's split by job, docs/hub-move-plan.md step 4 - the hub service ran it
// before, through the DLL's driver class), and opens the box's own ASIO entry
// through COM exactly as a DAW does: the figure getLatencies() reports
// describes that path - the driver's own streams and capture FIFO - so that
// is the path that must be measured. The hub's mixer path is a different
// one. As a host, the entry makes the hub yield the box (rule A) while a run
// holds it, and refuses an aggregate's member as it refuses any host.
//
// What a host cannot ask through IASIO - the poll form to run, the residual
// in the reported figure, whether a stop() left the driver's workers running
// - it asks through the driver's private future() selectors (emusbk_iasio.h).
//
// The measurement is the one windows/tools/harness/asiohost.cpp --loopback
// makes (and which set the model tables): white noise out of output 1, input
// 1 recorded in the same buffer switch, the lag found by normalised
// cross-correlation. A sine cannot be used - its correlation repeats every
// period, so the lag would be ambiguous.
//
// It never writes the store. The panel shows the rows and saves those that
// passed.

#include <windows.h>
#include <objbase.h>                        // CoCreateInstance: the box's own entry

#include "../asio/emusbk_iasio.h"           // IASIO, the private future() selectors
#include "emusbk_latcal.h"
#include "../../engine/emusbk_contract.h"   // EMUSBK_RATES, EmuForcesHs3, the slot keys
#include "../../engine/emusbk_limits.h"     // EMUSBK_MAX_DEVICES: the slots walked
#include "../../engine/emusbk_settings.h"
#include "../../engine/emusbk_box_hold.h"   // rule A: a host holds the box's own entry

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "ole32.lib")

namespace {

// ---------------------------------------------------------------------
// The status block (this process writes, the panel reads).
// ---------------------------------------------------------------------
SRWLOCK             g_lock    = SRWLOCK_INIT;   // start / cancel / the thread handle
HANDLE              g_section = NULL;
EmusbkLatCalStatus* g_st      = NULL;
HANDLE              g_thread  = NULL;
volatile LONG       g_cancel  = 0;
volatile LONG       g_proceed = 0;
wchar_t             g_inst[128];

int EnsureSection() {
    if (g_st) return 1;
    g_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                   (DWORD)sizeof(EmusbkLatCalStatus),
                                   EMUSBK_LATCAL_SECTION_NAME);
    if (!g_section) return 0;
    g_st = (EmusbkLatCalStatus*)MapViewOfFile(g_section, FILE_MAP_ALL_ACCESS, 0, 0,
                                              sizeof(EmusbkLatCalStatus));
    if (!g_st) { CloseHandle(g_section); g_section = NULL; return 0; }
    return 1;
}

// Every write of the block is bracketed: odd seq = a write in progress.
// Only one thread writes at a time (Start before the worker exists, then
// the worker alone).
void Begin() { InterlockedIncrement(&g_st->seq); }
void End()   { InterlockedIncrement(&g_st->seq); }

void SetMessage(const wchar_t* m) {
    wcsncpy_s(g_st->message, _countof(g_st->message), m, _TRUNCATE);
}

void Publish(LONG phase, const wchar_t* msg) {
    Begin();
    g_st->phase = phase;
    if (msg) SetMessage(msg);
    End();
}

// ---------------------------------------------------------------------
// The stream the driver calls back into. ASIO callbacks carry no user
// pointer, and one calibration runs at a time, so this is a global.
// ---------------------------------------------------------------------
const double kAmp = 0.15;           // -16.5 dBFS peak: the level asiohost used

struct Stream {
    ASIOBufferInfo bi[2];           // [0] input 1, [1] output 1
    long           buf;
    // Recording, when `record`: generated and received side by side, index
    // i of each the same point in the driver's timeline.
    int32_t*       ref;
    int32_t*       cap;
    long           cap_max;
    volatile LONG  n;
    long           skip;            // frames still to let pass (settling)
    int            record;
    volatile LONG  peak_in;         // largest |input| since last taken
    volatile LONG  switches;
    volatile LONG  reset;           // the driver asked for a reset
    uint32_t       lcg;
};
Stream g_s;

void BufferSwitch(long idx, ASIOBool) {
    if (idx < 0 || idx > 1) return;
    int32_t*       out = (int32_t*)g_s.bi[1].buffers[idx];
    const int32_t* in  = (const int32_t*)g_s.bi[0].buffers[idx];
    long n = g_s.n;                 // sole writer: this thread
    LONG pk = 0;
    for (long f = 0; f < g_s.buf; f++) {
        g_s.lcg = g_s.lcg * 1664525u + 1013904223u;
        const double s = ((double)(int32_t)g_s.lcg / 2147483648.0) * kAmp;
        const int32_t v = (int32_t)(s * 2147483647.0);
        if (out) out[f] = v;
        const int32_t c = in ? in[f] : 0;
        const LONG a = (c == INT32_MIN) ? INT32_MAX : (c < 0 ? -c : c);
        if (a > pk) pk = a;
        if (g_s.record) {
            if (g_s.skip > 0) {
                g_s.skip--;
            } else if (n < g_s.cap_max) {
                g_s.ref[n] = v;
                g_s.cap[n] = c;
                n++;
            }
        }
    }
    InterlockedExchange(&g_s.n, n);
    if (pk > g_s.peak_in) InterlockedExchange(&g_s.peak_in, pk);
    InterlockedIncrement(&g_s.switches);
}

void SampleRateDidChange(ASIOSampleRate) {}

long AsioMessage(long selector, long value, void*, double*) {
    switch (selector) {
    case kAsioSelectorSupported:
        return (value == kAsioResetRequest || value == kAsioEngineVersion) ? 1 : 0;
    case kAsioEngineVersion:
        return 2;
    case kAsioResetRequest:
        InterlockedExchange(&g_s.reset, 1);
        return 1;
    default:
        return 0;
    }
}

ASIOTime* BufferSwitchTimeInfo(ASIOTime* t, long idx, ASIOBool direct) {
    BufferSwitch(idx, direct);      // never offered (kAsioSupportsTimeInfo = 0)
    return t;
}

LONG Db10(LONG peak) {
    if (peak <= 0) return -1200;
    return (LONG)floor(200.0 * log10((double)peak / 2147483648.0) + 0.5);
}

// The lag search - asiohost's BestLagAt with its default window: skip the
// first quarter (settling), 8192 frames (or an eighth of the capture), lags
// up to 200 ms.
double BestLag(const int32_t* ref, const int32_t* cap, long n, long rate, long* out_lag) {
    *out_lag = -1;
    long win = 8192;
    if (win > n / 8) win = n / 8;
    long max_lag = rate / 5;
    if (max_lag > n / 4) max_lag = n / 4;
    const long base = n / 4;
    if (win <= 0 || base + win + max_lag > n) return -1.0;
    double ref_e = 0.0;
    for (long i = 0; i < win; i++) {
        const double r = (double)ref[base + i];
        ref_e += r * r;
    }
    if (ref_e <= 0.0) return -1.0;
    double best = -1.0;
    for (long lag = 0; lag <= max_lag; lag++) {
        double dot = 0.0, cap_e = 0.0;
        for (long i = 0; i < win; i++) {
            const double r = (double)ref[base + i];
            const double c = (double)cap[base + i + lag];
            dot   += r * c;
            cap_e += c * c;
        }
        if (cap_e <= 0.0) continue;
        const double corr = dot / sqrt(ref_e * cap_e);
        if (corr > best) { best = corr; *out_lag = lag; }
    }
    return best;
}

// ---------------------------------------------------------------------
// The box's own ASIO entry, opened as a DAW opens it.
// ---------------------------------------------------------------------

// The entry's CLSID, found the way a host finds it: the slot that records
// this box (HKLM Slots\<i>\InstanceId), the ASIO name the slot carries
// (FriendlyName), and HKLM\SOFTWARE\ASIO\<name>\CLSID. 0 = the box has no
// registered entry.
int BoxEntryClsid(const wchar_t* inst, CLSID* out) {
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        wchar_t key[64], id[128], name[128];
        _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_REG_SLOTS_W L"\\%d", i);
        if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"InstanceId", id, _countof(id))) continue;
        if (_wcsicmp(id, inst) != 0) continue;
        if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"FriendlyName", name, _countof(name))) return 0;
        wchar_t asio_key[200], clsid[64];
        _snwprintf_s(asio_key, _countof(asio_key), _TRUNCATE, L"SOFTWARE\\ASIO\\%ls", name);
        DWORD cb = sizeof(clsid);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, asio_key, L"CLSID", RRF_RT_REG_SZ, NULL,
                         clsid, &cb) != ERROR_SUCCESS) return 0;
        return SUCCEEDED(CLSIDFromString(clsid, out)) ? 1 : 0;
    }
    return 0;
}

// Created and initialised as a host does (Steinberg's convention: the CLSID
// is also the interface id). NULL with `why` filled when it cannot be had.
// The caller's thread is a COM apartment (the worker's, STA): the entries
// are registered "Apartment".
IASIO* OpenEntry(char* why, size_t why_cch) {
    CLSID clsid;
    if (!BoxEntryClsid(g_inst, &clsid)) {
        snprintf(why, why_cch, "%s", "This box has no ASIO entry - refresh the ASIO "
                                     "registrations and try again.");
        return NULL;
    }
    IASIO* a = NULL;
    if (FAILED(CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, clsid, (void**)&a)) || !a) {
        snprintf(why, why_cch, "%s", "The box's ASIO entry could not be created.");
        return NULL;
    }
    if (a->init(NULL) != ASIOTrue) {
        char m[124] = "";
        a->getErrorMessage(m);
        snprintf(why, why_cch, "%s", m[0] ? m : "The box's ASIO entry did not open.");
        a->Release();
        return NULL;
    }
    return a;
}

// ---------------------------------------------------------------------
// One start of the stream.
// ---------------------------------------------------------------------
enum RunErr {
    RUN_OK = 0,
    RUN_UNSUPPORTED = -1,   // the box cannot run this rate / form
    RUN_OPEN = -2,          // createBuffers / start refused: busy or gone
    RUN_CANCELLED = -3,
    RUN_TIMEOUT = -4,       // it started but the audio never flowed
    RUN_NOMEM = -5,
};

struct RunResult {
    long   lag;             // round trip, frames
    double corr;
    long   reported;        // getLatencies in + out while it ran
    long   residual_used;   // the residual inside that figure
    LONG   peak_db10;       // input 1 while recording
    char   why[128];        // the driver's own reason, on RUN_OPEN
};

// A RUN WHOSE DRIVER WORKER NEVER EXITED (audit 2 A5). That worker keeps
// calling BufferSwitch, which writes through g_s - so from then on no run
// may touch g_s (a new run's arrays would be written by it, and freed under
// it), and none starts until the panel restarts.
static volatile LONG g_run_stuck;

void FreeCapture() {
    free(g_s.ref); g_s.ref = NULL;
    free(g_s.cap); g_s.cap = NULL;
    g_s.cap_max = 0;
}

// rate 0 = the box's stored rate; poll_us 0 = its stored form. `record`:
// capture for `seconds` after half a second of settling, and correlate. Not
// recording: stream until PROCEED or cancel, publishing the input level.
int RunOnce(long rate, int poll_us, int record, double seconds, RunResult* r) {
    memset(r, 0, sizeof(*r));
    r->lag = -1;
    if (InterlockedCompareExchange(&g_run_stuck, 0, 0)) {
        snprintf(r->why, sizeof(r->why), "%s",
                 "An earlier run's audio thread never stopped. Exit the control "
                 "panel, start it again and try again.");
        return RUN_OPEN;
    }
    // RULE A (CLAUDE2.md): a host has the box's own entry open, so the box
    // is the host's - refused here as a busy box would be, with the reason.
    if (EmuBoxHeldByHostHash(EmuFnv1aHashW(g_inst))) {
        snprintf(r->why, sizeof(r->why), "%s",
                 "Another program has this box's own ASIO entry open.");
        return RUN_OPEN;
    }
    IASIO* d = OpenEntry(r->why, sizeof(r->why));
    if (!d) return RUN_OPEN;
    int err = RUN_OK;
    bool buffers = false, started = false;
    long run_rate = 0;
    do {
        if (rate > 0 && d->setSampleRate((ASIOSampleRate)rate) != ASE_OK) {
            err = RUN_UNSUPPORTED;
            break;
        }
        if (poll_us > 0) {
            long p = poll_us;
            if (d->future(EMUSBK_ASIO_FUTURE_CAL_POLL, &p) != ASE_SUCCESS) {
                snprintf(r->why, sizeof(r->why), "%s",
                         "The installed ASIO driver is older than the control panel - reinstall.");
                err = RUN_OPEN;
                break;
            }
        }
        ASIOSampleRate sr = 0;
        d->getSampleRate(&sr);
        run_rate = (long)sr;
        long mn = 0, mx = 0, pref = 0, gran = 0;
        d->getBufferSize(&mn, &mx, &pref, &gran);

        memset(&g_s.bi, 0, sizeof(g_s.bi));
        g_s.bi[0].isInput = ASIOTrue;  g_s.bi[0].channelNum = 0;
        g_s.bi[1].isInput = ASIOFalse; g_s.bi[1].channelNum = 0;
        g_s.buf      = pref;
        g_s.record   = record;
        g_s.n        = 0;
        g_s.peak_in  = 0;
        g_s.switches = 0;
        g_s.reset    = 0;
        g_s.lcg      = 22222u;
        if (record) {
            g_s.cap_max = (long)((double)run_rate * seconds);
            g_s.skip    = run_rate / 2;
            g_s.ref = (int32_t*)calloc((size_t)g_s.cap_max, sizeof(int32_t));
            g_s.cap = (int32_t*)calloc((size_t)g_s.cap_max, sizeof(int32_t));
            if (!g_s.ref || !g_s.cap) { err = RUN_NOMEM; break; }
        }
        static ASIOCallbacks cb = { BufferSwitch, SampleRateDidChange, AsioMessage,
                                    BufferSwitchTimeInfo };
        if (d->createBuffers(g_s.bi, 2, pref, &cb) != ASE_OK) {
            d->getErrorMessage(r->why);
            err = RUN_OPEN;
            break;
        }
        buffers = true;
        if (d->start() != ASE_OK) {
            d->getErrorMessage(r->why);
            err = RUN_OPEN;
            break;
        }
        started = true;
        long in_l = 0, out_l = 0;
        d->getLatencies(&in_l, &out_l);
        r->reported      = in_l + out_l;
        long used = 0;
        if (d->future(EMUSBK_ASIO_FUTURE_CAL_RESIDUAL, &used) != ASE_SUCCESS) {
            snprintf(r->why, sizeof(r->why), "%s",
                     "The installed ASIO driver is older than the control panel - reinstall.");
            err = RUN_OPEN;
            break;
        }
        r->residual_used = used;

        if (record) {
            // Until the capture is full; a stream whose audio never flows
            // (switches stay at 0) gives up after a few seconds.
            const ULONGLONG t0 = GetTickCount64();
            const ULONGLONG limit = (ULONGLONG)(seconds * 1000.0) + 4000u;
            while (g_s.n < g_s.cap_max) {
                if (g_cancel) { err = RUN_CANCELLED; break; }
                if (g_s.reset || GetTickCount64() - t0 > limit) { err = RUN_TIMEOUT; break; }
                Sleep(20);
            }
            r->peak_db10 = Db10(g_s.peak_in);
        } else {
            // The LEVEL phase: publish the input peak five times a second.
            const ULONGLONG t0 = GetTickCount64();
            while (!g_cancel && !g_proceed && !g_s.reset &&
                   GetTickCount64() - t0 < 10u * 60u * 1000u) {
                Sleep(200);
                const LONG pk = InterlockedExchange(&g_s.peak_in, 0);
                Begin();
                g_st->level_db10 = Db10(pk);
                g_st->out_db10   = (LONG)floor(200.0 * log10(kAmp) + 0.5);
                End();
            }
            if (g_cancel) err = RUN_CANCELLED;
        }
    } while (0);

    if (started) d->stop();
    // A worker that never exited still writes g_s.ref / g_s.cap through
    // BufferSwitch (audit 2 A5): they are leaked with the driver, the run
    // reports the box as having stopped streaming, and no later run starts
    // (g_run_stuck). Read before Release(), which may delete `d`. A driver
    // that cannot answer is taken at its word: not stuck (it is this suite's
    // own, installed with this panel).
    long stuck_v = 0;
    const bool stuck = d->future(EMUSBK_ASIO_FUTURE_THREADS_STUCK, &stuck_v) == ASE_SUCCESS &&
                       stuck_v != 0;
    if (buffers) d->disposeBuffers();
    d->Release();

    if (stuck) {
        InterlockedExchange(&g_run_stuck, 1);
        return RUN_TIMEOUT;
    }
    if (err == RUN_OK && record && run_rate > 0) {
        r->corr = BestLag(g_s.ref, g_s.cap, g_s.n, run_rate, &r->lag);
    }
    FreeCapture();
    return err;
}

// ---------------------------------------------------------------------
// The worker.
// ---------------------------------------------------------------------
void MedianOf3(const long* v, long* med, long* spread) {
    long a = v[0], b = v[1], c = v[2], t;
    if (a > b) { t = a; a = b; b = t; }
    if (b > c) { t = b; b = c; c = t; }
    if (a > b) { t = a; a = b; b = t; }
    *med = b;
    *spread = c - a;
}

// A measured start counts when the capture was loud enough, did not clip,
// and the correlation found a peak.
int RunUsable(const RunResult* r) {
    return r->lag >= 0 && r->corr >= 0.10 &&
           r->peak_db10 > -450 && r->peak_db10 < -5;
}

void FailAll(const wchar_t* why, const char* driver_why) {
    wchar_t m[160];
    if (driver_why && driver_why[0]) {
        _snwprintf_s(m, _countof(m), _TRUNCATE, L"%ls (%hs)", why, driver_why);
    } else {
        wcsncpy_s(m, _countof(m), why, _TRUNCATE);
    }
    Publish(EMUSBK_LATCAL_FAILED, m);
}

DWORD WorkerRuns();

// The worker's thread is a single-threaded COM apartment: the entries are
// registered "Apartment", and created from it they run in it, unmarshalled -
// IASIO has no proxy, so from any other apartment they could not be created.
DWORD WINAPI Worker(LPVOID) {
    const HRESULT hc = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(hc)) {
        FailAll(L"Could not prepare the measurement (COM)", NULL);
        return 0;
    }
    const DWORD rc = WorkerRuns();
    CoUninitialize();
    return rc;
}

DWORD WorkerRuns() {
    RunResult r;

    // 1. LEVEL, at the box's stored rate and form.
    const int lv = RunOnce(0, 0, 0, 0.0, &r);
    if (lv == RUN_CANCELLED || g_cancel) {
        Publish(EMUSBK_LATCAL_CANCELLED, L"Cancelled.");
        return 0;
    }
    if (lv == RUN_OPEN) {
        FailAll(L"The box is in use - close the program using it and try again", r.why);
        return 0;
    }
    if (lv != RUN_OK) {
        FailAll(L"The box stopped streaming during the level check", NULL);
        return 0;
    }
    if (!g_proceed) {
        FailAll(L"The level check ended without Continue (timed out, or the box "
                L"asked for a reset)", NULL);
        return 0;
    }

    // 2. The rows: every rate the box runs, each poll form that rate has.
    // One throw-away instance answers which rates and how many channels.
    EmusbkLatCalRow rows[EMUSBK_LATCAL_MAX_ROWS];
    int n_rows = 0;
    {
        char why[128] = "";
        IASIO* d = OpenEntry(why, sizeof(why));
        if (!d) { FailAll(L"The box could not be opened", why); return 0; }
        long ins = 0, outs = 0;
        d->getChannels(&ins, &outs);
        for (int i = 0; i < EMUSBK_RATE_COUNT && n_rows < EMUSBK_LATCAL_MAX_ROWS; i++) {
            const int hz = EMUSBK_RATES[i];
            if (d->canSampleRate((ASIOSampleRate)hz) != ASE_OK) continue;
            for (int p = 0; p < 2 && n_rows < EMUSBK_LATCAL_MAX_ROWS; p++) {
                if (p == 1 && EmuForcesHs3(hz, (int)outs)) continue;   // no 1 ms form
                memset(&rows[n_rows], 0, sizeof(rows[n_rows]));
                rows[n_rows].rate_hz  = hz;
                rows[n_rows].alts_1ms = p;
                n_rows++;
            }
        }
        d->Release();
    }
    Begin();
    g_st->phase   = EMUSBK_LATCAL_MEASURING;
    g_st->n_rows  = n_rows;
    g_st->cur_row = -1;
    memcpy(g_st->rows, rows, sizeof(rows[0]) * (size_t)n_rows);
    SetMessage(L"Measuring...");
    End();

    int ok_rows = 0;
    for (int k = 0; k < n_rows; k++) {
        EmusbkLatCalRow* row = &rows[k];
        const int poll = row->alts_1ms ? 1000 : 500;
        row->state = EMUSBK_LATCAL_ROW_RUNNING;
        Begin(); g_st->cur_row = k; g_st->rows[k] = *row; End();

        // The first start after the rate change only settles the box.
        int e = RunOnce(row->rate_hz, poll, 1, 1.0, &r);
        if (e == RUN_CANCELLED || g_cancel) break;
        if (e == RUN_OPEN) {
            FailAll(L"The box became busy during the measurement", r.why);
            return 0;
        }

        // Three that count; up to three more if some were unusable, and
        // one more set if the three disagree.
        long res[3] = {0, 0, 0}, lag[3] = {0, 0, 0};
        long corr_m[3] = {0, 0, 0};
        long used = 0, spread = 0, med = 0;
        int got = 0;
        for (int attempt = 0; attempt < 2 && !g_cancel; attempt++) {
            got = 0;
            for (int t = 0; t < 6 && got < 3 && !g_cancel; t++) {
                e = RunOnce(row->rate_hz, poll, 1, 2.5, &r);
                if (e == RUN_OPEN) {
                    FailAll(L"The box became busy during the measurement", r.why);
                    return 0;
                }
                if (e != RUN_OK || !RunUsable(&r)) continue;
                lag[got]    = r.lag;
                res[got]    = r.residual_used + (r.lag - r.reported);
                corr_m[got] = (long)(r.corr * 1000.0 + 0.5);
                used        = r.residual_used;
                got++;
            }
            if (got < 3) break;
            MedianOf3(res, &med, &spread);
            if (spread <= 8) break;               // agree to 8 frames: done
        }
        if (g_cancel) break;

        if (got == 3 && spread <= 8) {
            long cm = 0, cs = 0;
            MedianOf3(corr_m, &cm, &cs);
            row->state         = EMUSBK_LATCAL_ROW_OK;
            row->residual      = med;
            row->residual_used = used;
            row->corr_milli    = cm;
            row->spread        = spread;
            ok_rows++;
        } else {
            row->state  = EMUSBK_LATCAL_ROW_FAILED;
            row->spread = (got == 3) ? spread : -1;
        }
        for (int i = 0; i < 3; i++) row->lags[i] = lag[i];
        Begin(); g_st->rows[k] = *row; End();
    }

    if (g_cancel) {
        Publish(EMUSBK_LATCAL_CANCELLED, L"Cancelled.");
        return 0;
    }
    wchar_t m[160];
    _snwprintf_s(m, _countof(m), _TRUNCATE, L"%d of %d measurements passed.",
                 ok_rows, n_rows);
    Publish(ok_rows > 0 ? EMUSBK_LATCAL_DONE : EMUSBK_LATCAL_FAILED, m);
    return 0;
}

int ThreadRunning() {
    return g_thread && WaitForSingleObject(g_thread, 0) == WAIT_TIMEOUT;
}

} // namespace

// ---------------------------------------------------------------------
// Entry points, for the panel's dialog (emusbk_panel_latcal.c) and its exit.
// ---------------------------------------------------------------------

// Start measuring the box with this instance id. 0 = started, -1 = one is
// already running, -2 = bad argument, -3 = could not start.
extern "C" int __cdecl EmusbkLatCalStart(const wchar_t* instance_id) {
    if (!instance_id || !instance_id[0]) return -2;
    AcquireSRWLockExclusive(&g_lock);
    int rc = 0;
    if (ThreadRunning()) {
        rc = -1;
    } else if (!EnsureSection()) {
        rc = -3;
    } else {
        if (g_thread) { CloseHandle(g_thread); g_thread = NULL; }
        wcsncpy_s(g_inst, _countof(g_inst), instance_id, _TRUNCATE);
        InterlockedExchange(&g_cancel, 0);
        InterlockedExchange(&g_proceed, 0);
        Begin();
        const LONG seq = g_st->seq;
        memset(g_st, 0, sizeof(*g_st));
        g_st->seq         = seq;                   // still odd: mid-write
        g_st->struct_size = (LONG)sizeof(*g_st);
        g_st->phase       = EMUSBK_LATCAL_LEVEL;
        g_st->level_db10  = -1200;
        g_st->cur_row     = -1;
        wcsncpy_s(g_st->instance_id, _countof(g_st->instance_id), g_inst, _TRUNCATE);
        SetMessage(L"Starting...");
        End();
        g_thread = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
        if (!g_thread) {
            Publish(EMUSBK_LATCAL_FAILED, L"Could not start the measurement.");
            rc = -3;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

// Leave the LEVEL phase and measure. 0 = done, -1 = not in the level phase.
extern "C" int __cdecl EmusbkLatCalProceed(void) {
    if (!g_st || g_st->phase != EMUSBK_LATCAL_LEVEL) return -1;
    InterlockedExchange(&g_proceed, 1);
    return 0;
}

extern "C" int __cdecl EmusbkLatCalCancel(void) {
    InterlockedExchange(&g_cancel, 1);
    return 0;
}

// For the panel's exit: cancel and wait up to `ms` for the worker.
// 0 = it has ended (or never ran), 1 = it did not end in time - the handle
// is kept, never terminated (a bounded join that leaks rather than kills).
extern "C" int __cdecl EmusbkLatCalShutdown(unsigned int ms) {
    InterlockedExchange(&g_cancel, 1);
    AcquireSRWLockExclusive(&g_lock);
    int rc = 0;
    if (g_thread) {
        if (WaitForSingleObject(g_thread, ms) == WAIT_OBJECT_0) {
            CloseHandle(g_thread);
            g_thread = NULL;
        } else {
            rc = 1;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}
