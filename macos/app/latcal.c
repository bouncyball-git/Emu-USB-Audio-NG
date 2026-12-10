// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// latcal.c - "Calibrate latency" on the Mac (latcal.h has the design).
//
// The box is opened as any Core Audio program opens it - an IOProc on its
// device - so the figure measured is the one a program sees. Noise goes out
// of output 1 and input 1 is recorded, both indexed by Core Audio's sample
// time: ref[i] is what was written at output sample time t0 + i, cap[i] what
// came back stamped input sample time t0 + i. The lag between them (normalised
// cross-correlation, the Windows window: skip the first quarter, 8192 frames,
// lags up to 200 ms) is the round trip on Core Audio's own timeline - what its
// output and input latencies should add up to.
//
// Between rows the box's rate is changed through Core Audio (the nominal
// rate; hubd stores it and restarts the box) and its poll setting in its
// settings key (UsbPollModeUs; hubd is asked to restart it). Both are put
// back as they were when the run ends, however it ends.

#include "latcal.h"
#include "panel_core.h"
#include "panel_internal.h"
#include "hubclient.h"
#include "../../engine/emusbk_os.h"
#include "../../engine/emusbk_settings.h"
#include "../../engine/emusbk_contract.h"
#include "../../model/emusbk_model.h"

#include <CoreAudio/CoreAudio.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define AMP 0.15                       // -16.5 dBFS peak: the Windows measurement's level

// ---- the status (worker writes, the dialog reads) ---------------------------
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static PanelLatCal     g_st;
static atomic_int      g_running, g_cancel, g_proceed;

// What the worker needs, copied on the main thread at Start.
static struct {
    char    uid[160];                  // the Core Audio device UID (the instance id)
    char    hw_key[16];                // hw_xxxxxxxx, for a restart
    wchar_t key[240];                  // the unit's settings key
    wchar_t inst[160];
} g_box;

static void SetPhase(int phase, const char* msg) {
    pthread_mutex_lock(&g_lock);
    g_st.phase = phase;
    if (msg) snprintf(g_st.message, sizeof(g_st.message), "%s", msg);
    pthread_mutex_unlock(&g_lock);
}

void PanelLatCalGet(PanelLatCal* out) {
    pthread_mutex_lock(&g_lock);
    *out = g_st;
    pthread_mutex_unlock(&g_lock);
}

// ---- Core Audio -----------------------------------------------------------------
static AudioObjectPropertyAddress Addr(AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = { s, sc, kAudioObjectPropertyElementMain };
    return a;
}

static AudioObjectID Device(const char* uid) {
    AudioObjectPropertyAddress a = Addr(kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    CFStringRef s = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
    AudioObjectID dev = 0;
    UInt32 size = sizeof(dev);
    if (!s) return 0;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(s), &s, &size, &dev) != noErr) dev = 0;
    CFRelease(s);
    return dev;
}

static UInt32 U32(AudioObjectID d, AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = Addr(s, sc);
    UInt32 v = 0, size = sizeof(v);
    return AudioObjectGetPropertyData(d, &a, 0, NULL, &size, &v) == noErr ? v : 0;
}

static double Rate(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 r = 0;
    UInt32 size = sizeof(r);
    return AudioObjectGetPropertyData(d, &a, 0, NULL, &size, &r) == noErr ? r : 0;
}

static int SetRate(AudioObjectID d, double hz) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 r = hz;
    return AudioObjectSetPropertyData(d, &a, 0, NULL, sizeof(r), &r) == noErr;
}

static int OutChannels(AudioObjectID d) {
    AudioObjectPropertyAddress a = Addr(kAudioDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeOutput);
    UInt32 size = 0, n = 0, i;
    AudioBufferList* l;
    if (AudioObjectGetPropertyDataSize(d, &a, 0, NULL, &size) != noErr || !size) return 2;
    l = (AudioBufferList*)malloc(size);
    if (l && AudioObjectGetPropertyData(d, &a, 0, NULL, &size, l) == noErr)
        for (i = 0; i < l->mNumberBuffers; i++) n += l->mBuffers[i].mNumberChannels;
    free(l);
    return n ? (int)n : 2;
}

// ---- the stream -----------------------------------------------------------------
static struct {
    float*      ref;
    float*      cap;
    long        n;                     // frames to record (0 = not recording)
    double      t0;                    // the sample time ref[0] / cap[0] stand for (0 = not yet)
    double      arm_at;                // output sample time to start recording at
    atomic_int  armed, done;
    atomic_uint peak_bits;             // |input 1| since last taken, float bits
    atomic_long in_cycles;
    uint32_t    lcg;
} g_s;

static OSStatus Proc(AudioObjectID dev, const AudioTimeStamp* now, const AudioBufferList* in,
                     const AudioTimeStamp* in_t, AudioBufferList* out, const AudioTimeStamp* out_t, void* ctx) {
    UInt32 b, f;
    (void)dev; (void)now; (void)ctx;
    if (in && in->mNumberBuffers && in->mBuffers[0].mData) {
        const AudioBuffer* ab = &in->mBuffers[0];
        const UInt32 ch = ab->mNumberChannels ? ab->mNumberChannels : 1;
        const UInt32 frames = ab->mDataByteSize / (UInt32)(sizeof(float) * ch);
        const float* p = (const float*)ab->mData;
        float pk = 0;
        union { float f; unsigned u; } k;
        for (f = 0; f < frames; f++) {
            const float c = p[f * ch];
            if (fabsf(c) > pk) pk = fabsf(c);
            if (g_s.t0 > 0) {
                const long i = (long)(in_t->mSampleTime + f - g_s.t0);
                if (i >= 0 && i < g_s.n) {
                    g_s.cap[i] = c;
                    if (i == g_s.n - 1) atomic_store(&g_s.done, 1);
                }
            }
        }
        k.u = atomic_load(&g_s.peak_bits);
        if (pk > k.f) { k.f = pk; atomic_store(&g_s.peak_bits, k.u); }
        atomic_fetch_add(&g_s.in_cycles, 1);
    }
    if (out) {
        for (b = 0; b < out->mNumberBuffers; b++) {
            AudioBuffer* ab = &out->mBuffers[b];
            const UInt32 ch = ab->mNumberChannels ? ab->mNumberChannels : 1;
            const UInt32 frames = ab->mDataByteSize / (UInt32)(sizeof(float) * ch);
            float* p = (float*)ab->mData;
            if (!p) continue;
            memset(p, 0, ab->mDataByteSize);
            if (b != 0) continue;                                   // output 1 is the first channel
            if (atomic_load(&g_s.armed) && g_s.t0 == 0 && out_t->mSampleTime >= g_s.arm_at)
                g_s.t0 = out_t->mSampleTime;
            for (f = 0; f < frames; f++) {
                float v;
                g_s.lcg = g_s.lcg * 1664525u + 1013904223u;
                v = (float)(((double)(int32_t)g_s.lcg / 2147483648.0) * AMP);
                p[f * ch] = v;
                if (g_s.t0 > 0) {
                    const long i = (long)(out_t->mSampleTime + f - g_s.t0);
                    if (i >= 0 && i < g_s.n) g_s.ref[i] = v;
                }
            }
        }
    }
    return noErr;
}

static int Db10(float peak) {
    if (peak <= 0) return -1200;
    return (int)floor(200.0 * log10(peak) + 0.5);
}

static float TakePeak(void) {
    union { float f; unsigned u; } k;
    k.u = atomic_exchange(&g_s.peak_bits, 0);
    return k.f;
}

// The Windows lag search (asiohost's BestLagAt): skip the first quarter
// (settling), 8192 frames or an eighth of the capture, lags up to 200 ms.
static double BestLag(const float* ref, const float* cap, long n, long rate, long* out_lag) {
    long win = 8192, max_lag = rate / 5, lag, i;
    const long base = n / 4;
    double ref_e = 0, best = -1;
    *out_lag = -1;
    if (win > n / 8) win = n / 8;
    if (max_lag > n / 4) max_lag = n / 4;
    if (win <= 0 || base + win + max_lag > n) return -1;
    for (i = 0; i < win; i++) ref_e += (double)ref[base + i] * ref[base + i];
    if (ref_e <= 0) return -1;
    for (lag = 0; lag <= max_lag; lag++) {
        double dot = 0, cap_e = 0;
        for (i = 0; i < win; i++) {
            const double r = ref[base + i], c = cap[base + i + lag];
            dot += r * c;
            cap_e += c * c;
        }
        if (cap_e > 0) {
            const double corr = dot / sqrt(ref_e * cap_e);
            if (corr > best) { best = corr; *out_lag = lag; }
        }
    }
    return best;
}

enum { RUN_OK = 0, RUN_OPEN = -2, RUN_CANCELLED = -3, RUN_TIMEOUT = -4, RUN_NOMEM = -5 };

typedef struct {
    long   lag;
    double corr;
    long   reported;                   // Core Audio's output + input latency while it ran
    int    peak_db10;
} RunResult;

// Put the box at this rate and poll setting (rate 0 / poll 0: as it is).
static int Configure(AudioObjectID dev, int rate, int poll_us) {
    int i;
    if (poll_us) {
        DWORD cur = 0;
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, g_box.key, L"UsbPollModeUs", &cur) || (int)cur != poll_us) {
            EmuSettingsSetDword(EMU_SETTINGS_USER, g_box.key, L"UsbPollModeUs", (DWORD)poll_us);
            HubClientRestartBox(g_box.hw_key);
        }
    }
    if (rate && fabs(Rate(dev) - rate) > 0.5) {
        if (!SetRate(dev, rate)) return 0;
        for (i = 0; i < 100 && fabs(Rate(dev) - rate) > 0.5; i++) usleep(50000);
        if (fabs(Rate(dev) - rate) > 0.5) return 0;
    }
    return 1;
}

// One start. `record`: half a second to settle, then `seconds` recorded and
// correlated. Not recording: stream until Continue or cancel, publishing
// Input 1's level.
static int RunOnce(AudioObjectID dev, int rate, int poll_us, int record, double seconds, RunResult* r) {
    AudioDeviceIOProcID pid = NULL;
    int err = RUN_OK, i;
    memset(r, 0, sizeof(*r));
    r->lag = -1;
    r->peak_db10 = -1200;
    if (!Configure(dev, rate, poll_us)) return RUN_OPEN;
    memset(&g_s, 0, sizeof(g_s));
    g_s.lcg = 0x2545F491u;
    if (record) {
        g_s.n = (long)(seconds * Rate(dev));
        g_s.ref = (float*)calloc((size_t)g_s.n, sizeof(float));
        g_s.cap = (float*)calloc((size_t)g_s.n, sizeof(float));
        if (!g_s.ref || !g_s.cap) { free(g_s.ref); free(g_s.cap); return RUN_NOMEM; }
    }
    if (AudioDeviceCreateIOProcID(dev, Proc, NULL, &pid) != noErr || AudioDeviceStart(dev, pid) != noErr) {
        if (pid) AudioDeviceDestroyIOProcID(dev, pid);
        free(g_s.ref); free(g_s.cap);
        return RUN_OPEN;
    }
    // The audio flowing: input cycles within 8 s (a woken or restarted box).
    for (i = 0; i < 160 && atomic_load(&g_s.in_cycles) < 4 && !atomic_load(&g_cancel); i++) usleep(50000);
    if (atomic_load(&g_cancel)) err = RUN_CANCELLED;
    else if (atomic_load(&g_s.in_cycles) < 4) err = RUN_TIMEOUT;
    if (err == RUN_OK && record) {
        float pk = 0;
        AudioTimeStamp ts;
        // Half a second on from now, in output sample time.
        if (AudioDeviceGetCurrentTime(dev, &ts) != noErr) ts.mSampleTime = 0;
        g_s.arm_at = ts.mSampleTime + 0.5 * Rate(dev);
        (void)TakePeak();
        atomic_store(&g_s.armed, 1);
        for (i = 0; !atomic_load(&g_s.done) && !atomic_load(&g_cancel) && i < (int)((seconds + 3.0) * 50); i++) {
            const float p = TakePeak();
            if (g_s.t0 > 0 && p > pk) pk = p;
            usleep(20000);
        }
        pk = fmaxf(pk, TakePeak());
        r->peak_db10 = Db10(pk);
        if (atomic_load(&g_cancel)) err = RUN_CANCELLED;
        else if (!atomic_load(&g_s.done)) err = RUN_TIMEOUT;
        r->reported = (long)(U32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput) +
                             U32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput));
    } else if (err == RUN_OK) {
        // The level phase: Input 1's peak every 0.2 s, until Continue.
        while (!atomic_load(&g_proceed) && !atomic_load(&g_cancel)) {
            usleep(200000);
            pthread_mutex_lock(&g_lock);
            g_st.level_db10 = Db10(TakePeak());
            pthread_mutex_unlock(&g_lock);
        }
        if (atomic_load(&g_cancel)) err = RUN_CANCELLED;
    }
    AudioDeviceStop(dev, pid);
    AudioDeviceDestroyIOProcID(dev, pid);
    if (err == RUN_OK && record) r->corr = BestLag(g_s.ref, g_s.cap, g_s.n, (long)Rate(dev), &r->lag);
    free(g_s.ref); free(g_s.cap);
    g_s.ref = g_s.cap = NULL;
    return err;
}

static void MedianOf3(const long* v, long* med, long* spread) {
    long a = v[0], b = v[1], c = v[2], t;
    if (a > b) { t = a; a = b; b = t; }
    if (b > c) { t = b; b = c; c = t; }
    if (a > b) { t = a; a = b; b = t; }
    *med = b;
    *spread = c - a;
}

// A measured start counts when the capture was loud enough, did not clip,
// and the correlation found a peak.
static int RunUsable(const RunResult* r) {
    return r->lag >= 0 && r->corr >= 0.10 && r->peak_db10 > -450 && r->peak_db10 < -5;
}

static void* Worker(void* arg) {
    AudioObjectID dev = Device(g_box.uid);
    double rate0 = 0;
    DWORD poll0 = 500;
    int have_poll0, k, n_rows = 0, ok_rows = 0, outs;
    PanelLatCalRow rows[PANEL_LATCAL_MAX_ROWS];
    RunResult r;
    (void)arg;
    if (!dev) { SetPhase(PANEL_LATCAL_FAILED, "The box could not be opened (Core Audio does not list it)."); goto out; }
    rate0 = Rate(dev);
    have_poll0 = EmuSettingsGetDword(EMU_SETTINGS_USER, g_box.key, L"UsbPollModeUs", &poll0);

    // 1. The level: noise out of Line Out 1 until Continue.
    if (RunOnce(dev, 0, 0, 0, 0, &r) != RUN_OK) {
        if (atomic_load(&g_cancel)) SetPhase(PANEL_LATCAL_CANCELLED, "Cancelled.");
        else SetPhase(PANEL_LATCAL_FAILED, "The box could not be opened (is another program using it?).");
        goto restore;
    }

    // 2. The rows: every rate the box runs, each poll form that rate has.
    outs = OutChannels(dev);
    for (k = 0; k < EMUSBK_RATE_COUNT && n_rows < PANEL_LATCAL_MAX_ROWS; k++) {
        int p;
        for (p = 0; p < 2 && n_rows < PANEL_LATCAL_MAX_ROWS; p++) {
            if (p == 1 && EmuForcesHs3(EMUSBK_RATES[k], outs)) continue;   // no 1 ms form
            memset(&rows[n_rows], 0, sizeof(rows[n_rows]));
            rows[n_rows].rate_hz = EMUSBK_RATES[k];
            rows[n_rows].alts_1ms = p;
            n_rows++;
        }
    }
    pthread_mutex_lock(&g_lock);
    g_st.phase = PANEL_LATCAL_MEASURING;
    g_st.n_rows = n_rows;
    g_st.cur_row = -1;
    memcpy(g_st.rows, rows, sizeof(rows[0]) * (size_t)n_rows);
    snprintf(g_st.message, sizeof(g_st.message), "Measuring...");
    pthread_mutex_unlock(&g_lock);

    for (k = 0; k < n_rows && !atomic_load(&g_cancel); k++) {
        PanelLatCalRow* row = &rows[k];
        const int poll = row->alts_1ms ? 1000 : 500;
        long res[3] = { 0, 0, 0 }, lag[3] = { 0, 0, 0 }, corr_m[3] = { 0, 0, 0 };
        long used = 0, spread = 0, med = 0;
        int got = 0, attempt, t, e;
        row->state = PANEL_LATCAL_ROW_RUNNING;
        pthread_mutex_lock(&g_lock); g_st.cur_row = k; g_st.rows[k] = *row; pthread_mutex_unlock(&g_lock);

        // The first start after the rate change only settles the box.
        e = RunOnce(dev, row->rate_hz, poll, 1, 1.0, &r);
        if (e == RUN_CANCELLED || atomic_load(&g_cancel)) break;
        if (e == RUN_OPEN) { SetPhase(PANEL_LATCAL_FAILED, "The box became busy during the measurement."); goto restore; }

        // Three that count; up to three more if some were unusable, and one
        // more set if the three disagree.
        for (attempt = 0; attempt < 2 && !atomic_load(&g_cancel); attempt++) {
            got = 0;
            for (t = 0; t < 6 && got < 3 && !atomic_load(&g_cancel); t++) {
                e = RunOnce(dev, row->rate_hz, poll, 1, 2.5, &r);
                if (e == RUN_OPEN) { SetPhase(PANEL_LATCAL_FAILED, "The box became busy during the measurement."); goto restore; }
                if (e != RUN_OK || !RunUsable(&r)) continue;
                lag[got] = r.lag;
                res[got] = r.lag;                        // the Mac stores the round trip itself
                corr_m[got] = (long)(r.corr * 1000.0 + 0.5);
                used = r.reported;
                got++;
            }
            if (got < 3) break;
            MedianOf3(res, &med, &spread);
            if (spread <= 8) break;                       // agree to 8 frames: done
        }
        if (atomic_load(&g_cancel)) break;
        if (got == 3 && spread <= 8) {
            long cm = 0, cs = 0;
            MedianOf3(corr_m, &cm, &cs);
            row->state = PANEL_LATCAL_ROW_OK;
            row->residual = med;
            row->residual_used = used;
            row->corr_milli = cm;
            row->spread = spread;
            ok_rows++;
        } else {
            row->state = PANEL_LATCAL_ROW_FAILED;
            row->spread = got == 3 ? spread : -1;
        }
        memcpy(row->lags, lag, sizeof(lag));
        pthread_mutex_lock(&g_lock); g_st.rows[k] = *row; pthread_mutex_unlock(&g_lock);
    }
    if (atomic_load(&g_cancel)) {
        SetPhase(PANEL_LATCAL_CANCELLED, "Cancelled.");
    } else {
        char m[96];
        snprintf(m, sizeof(m), "%d of %d measurements passed.", ok_rows, n_rows);
        SetPhase(ok_rows > 0 ? PANEL_LATCAL_DONE : PANEL_LATCAL_FAILED, m);
    }

restore:
    // The box as it was: its poll setting, then its rate.
    if (have_poll0) {
        DWORD cur = 0;
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, g_box.key, L"UsbPollModeUs", &cur) || cur != poll0) {
            EmuSettingsSetDword(EMU_SETTINGS_USER, g_box.key, L"UsbPollModeUs", poll0);
            HubClientRestartBox(g_box.hw_key);
        }
    }
    if (rate0 > 0 && fabs(Rate(dev) - rate0) > 0.5) SetRate(dev, rate0);
out:
    atomic_store(&g_running, 0);
    return NULL;
}

int PanelLatCalStart(int i) {
    EmuModel* m = PanelModel();
    PanelDev d;
    pthread_t th;
    if (atomic_load(&g_running)) return -1;
    if (!PanelDevGet(i, &d) || !d.present) return -2;
    if (d.out_with_hub || d.in_with_hub) return -4;
    snprintf(g_box.uid, sizeof(g_box.uid), "%s", d.uid);
    snprintf(g_box.hw_key, sizeof(g_box.hw_key), "%s", d.key);
    wcsncpy(g_box.inst, m->devs[i].instance_id, 159);
    g_box.inst[159] = 0;
    PanelDeviceKey(m->devs[i].instance_id, g_box.key, sizeof(g_box.key) / sizeof(g_box.key[0]));
    pthread_mutex_lock(&g_lock);
    memset(&g_st, 0, sizeof(g_st));
    g_st.phase = PANEL_LATCAL_LEVEL;
    g_st.level_db10 = -1200;
    g_st.cur_row = -1;
    snprintf(g_st.message, sizeof(g_st.message), "Starting...");
    pthread_mutex_unlock(&g_lock);
    atomic_store(&g_cancel, 0);
    atomic_store(&g_proceed, 0);
    atomic_store(&g_running, 1);
    if (pthread_create(&th, NULL, Worker, NULL) != 0) {
        atomic_store(&g_running, 0);
        SetPhase(PANEL_LATCAL_FAILED, "Could not start the measurement.");
        return -3;
    }
    pthread_detach(th);
    return 0;
}

int PanelLatCalProceed(void) {
    PanelLatCal s;
    PanelLatCalGet(&s);
    if (s.phase != PANEL_LATCAL_LEVEL) return -1;
    atomic_store(&g_proceed, 1);
    return 0;
}

void PanelLatCalCancel(void) { atomic_store(&g_cancel, 1); }

int PanelLatCalSave(int i) {
    EmuModel* m = PanelModel();
    PanelLatCal s;
    int k, n = 0;
    if (i < 0 || i >= m->n_devs) return 0;
    PanelLatCalGet(&s);
    for (k = 0; k < s.n_rows && k < PANEL_LATCAL_MAX_ROWS; k++) {
        const PanelLatCalRow* r = &s.rows[k];
        if (r->state != PANEL_LATCAL_ROW_OK) continue;
        if (LatencyCalSave(m->devs[i].instance_id, r->rate_hz, r->alts_1ms, r->residual)) n++;
    }
    if (m->hub_api.nudge) m->hub_api.nudge();
    return n;
}

void PanelLatCalReset(int i) {
    EmuModel* m = PanelModel();
    if (i < 0 || i >= m->n_devs) return;
    LatencyCalClearAll(m->devs[i].instance_id);
    if (m->hub_api.nudge) m->hub_api.nudge();
}

int PanelLatCalAny(int i) {
    EmuModel* m = PanelModel();
    if (i < 0 || i >= m->n_devs) return 0;
    return LatencyCalAny(m->devs[i].instance_id);
}
