// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_wasapi.c — the Player's Windows-audio backend, both
// directions, both modes (docs/vaux-plan.md, the redesign's step 1).
//
// SHARED (as stage 1 built it): event-driven, float, the stream opened at
// the SENDER's rate with AUTOCONVERTPCM, so Windows converts to the
// device's mix rate and channel count - other programs keep sounding,
// nothing is bit-exact.
//
// EXCLUSIVE (owner, 2026-11-24: both offered, the user picks): the device
// alone, event-driven, at the stream's rate exactly and in the device
// format that holds the wire's 24 or 16 bits without loss, so Windows
// converts nothing; a rate it does not take is refused (converting is the
// redesign's step 5). An input is then bit-exact to the wire; an output
// still passes the receiver's drift servo until the sender follows the
// device's clock (step 3). Each device is listed once per
// mode, the exclusive id being the shared one behind NP_EXCL_PREFIX.
//
// The output's backlog is handed to the servo from IAudioClock - the
// position Windows reports with its QPC stamp, extrapolated to now - not
// from GetCurrentPadding, which moves in whole engine periods and would
// blind the servo (hub/emusbk_servo.h).
//
// THREE BUILDS of this one file: the Netplay's; the hub library's, for a
// Vaux whose far side is a device of the hub's own computer (item 7); and
// the panel's, NP_LIST_ONLY (windows/panel/emusbk_panel_devlist.c), which is
// NpWasapiList alone - the Vaux dialog lists this computer's devices with
// the very ids the hub opens, without the streams and the receiver they
// play from.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emusbk_netplayd.h"

// The SDK declares these but does not define them for C; the panel and
// the harness define their own for the same reason. Same values.
static const CLSID np_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, {0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E} };
static const IID   np_IID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, {0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6} };
static const IID   np_IID_IAudioClient         = { 0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2} };
static const IID   np_IID_IAudioRenderClient   = { 0xF294ACFC, 0x3146, 0x4483, {0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2} };
static const IID   np_IID_IAudioCaptureClient  = { 0xC8ADBD64, 0xE71E, 0x48A0, {0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17} };
static const IID   np_IID_IAudioClock          = { 0xCD63314F, 0x3FBA, 0x4A1B, {0x81,0x2C,0xEF,0x96,0x35,0x87,0x28,0xE7} };
static const GUID  np_SUBTYPE_IEEE_FLOAT       = { 0x00000003, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };
static const GUID  np_SUBTYPE_PCM              = { 0x00000001, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };

// The shared-mode device buffer asked for. Event-driven shared mode
// refills it once per engine period (10 ms), so it holds one to two.
#define NP_BUFFER_HNS   200000      // 20 ms

// An exclusive id = this + the device's own id. Windows' ids never hold
// '|', so the two cannot be confused.
#define NP_EXCL_PREFIX   "x|"

// The rates an exclusive entry is probed at, in the order LIST gives them.
static const DWORD kRates[] = { 32000, 44100, 48000, 88200, 96000, 176400, 192000, 384000 };
static const unsigned kFmts[] = { EMUNET_FMT_S16, EMUNET_FMT_S24, EMUNET_FMT_S24_32,
                                  EMUNET_FMT_S32, EMUNET_FMT_F32 };

// ---- strings, ids --------------------------------------------------------

static void ToUtf8(const WCHAR* w, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = '\0';
    if (w && !WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL)) out[0] = '\0';
}

#ifndef NP_LIST_ONLY
static WCHAR* FromUtf8(const char* s) {
    int n;
    WCHAR* w;
    if (!s || !*s) return NULL;
    n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    w = (WCHAR*)malloc((size_t)n * sizeof(WCHAR));
    if (w && !MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n)) { free(w); w = NULL; }
    return w;
}

// Splits an id into the device's own (malloc'd, NULL = the default) and
// whether it asks for exclusive mode.
static WCHAR* ParseId(const char* id, int* exclusive) {
    size_t n = strlen(NP_EXCL_PREFIX);
    *exclusive = 0;
    if (id && strncmp(id, NP_EXCL_PREFIX, n) == 0) {
        *exclusive = 1;
        id += n;
    }
    return FromUtf8(id);
}
#endif /* !NP_LIST_ONLY */

static IMMDeviceEnumerator* Enumerator(void) {
    IMMDeviceEnumerator* en = NULL;
    if (FAILED(CoCreateInstance(&np_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                &np_IID_IMMDeviceEnumerator, (void**)&en)))
        return NULL;
    return en;
}

// ---- formats ---------------------------------------------------------------

static unsigned FmtBytes(unsigned fmt) {
    switch (fmt) {
    case EMUNET_FMT_S16: return 2;
    case EMUNET_FMT_S24: return 3;
    default:             return 4;
    }
}

static DWORD ChannelMask(unsigned ch, const WAVEFORMATEX* mix) {
    if (mix && mix->nChannels == ch && mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        return ((const WAVEFORMATEXTENSIBLE*)mix)->dwChannelMask;
    if (ch == 1) return SPEAKER_FRONT_CENTER;
    if (ch == 2) return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    return 0;
}

static void MakeFormat(WAVEFORMATEXTENSIBLE* f, unsigned ch, DWORD rate, unsigned fmt,
                       DWORD mask) {
    const unsigned bytes = FmtBytes(fmt);
    memset(f, 0, sizeof(*f));
    f->Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    f->Format.nChannels       = (WORD)ch;
    f->Format.nSamplesPerSec  = rate;
    f->Format.wBitsPerSample  = (WORD)(bytes * 8u);
    f->Format.nBlockAlign     = (WORD)(ch * bytes);
    f->Format.nAvgBytesPerSec = rate * f->Format.nBlockAlign;
    f->Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f->Samples.wValidBitsPerSample = (WORD)(fmt == EMUNET_FMT_S16 ? 16 :
                                            (fmt == EMUNET_FMT_S24 || fmt == EMUNET_FMT_S24_32) ? 24 : 32);
    f->dwChannelMask = mask;
    f->SubFormat = fmt == EMUNET_FMT_F32 ? np_SUBTYPE_IEEE_FLOAT : np_SUBTYPE_PCM;
}

static int ExclusiveTakes(IAudioClient* ac, unsigned ch, DWORD rate, unsigned fmt,
                          const WAVEFORMATEX* mix) {
    WAVEFORMATEXTENSIBLE f;
    MakeFormat(&f, ch, rate, fmt, ChannelMask(ch, mix));
    return IAudioClient_IsFormatSupported(ac, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                          (WAVEFORMATEX*)&f, NULL) == S_OK;
}

// What exclusive mode takes, for LIST: stereo if the device does, else its
// own channel count. 0 = nothing (the entry is not offered).
static unsigned ExclusiveCaps(IAudioClient* ac, const WAVEFORMATEX* mix, EmuNetEndpoint* e) {
    unsigned tries[2], t, r, k;
    tries[0] = 2;
    tries[1] = mix ? mix->nChannels : 2;
    for (t = 0; t < 2; t++) {
        const unsigned ch = tries[t];
        if (t == 1 && ch == tries[0]) break;
        e->n_rates = 0;
        e->formats = 0;
        for (r = 0; r < sizeof(kRates) / sizeof(kRates[0]); r++) {
            int any = 0;
            for (k = 0; k < sizeof(kFmts) / sizeof(kFmts[0]); k++) {
                if (ExclusiveTakes(ac, ch, kRates[r], kFmts[k], mix)) {
                    e->formats |= kFmts[k];
                    any = 1;
                }
            }
            if (any && e->n_rates < EMUNET_MAX_RATES) e->rates[e->n_rates++] = kRates[r];
        }
        if (e->n_rates) return ch;
    }
    return 0;
}

#ifndef NP_LIST_ONLY
// The device format an exclusive stream opens with: the first the device
// takes in an order that keeps the wire's bits - 24-bit first for L24,
// 16-bit first for L16.
static int PickFormat(IAudioClient* ac, unsigned ch, DWORD rate, unsigned bytes,
                      const WAVEFORMATEX* mix, unsigned* fmt) {
    static const unsigned for24[] = { EMUNET_FMT_S24, EMUNET_FMT_S24_32, EMUNET_FMT_S32,
                                      EMUNET_FMT_F32, EMUNET_FMT_S16 };
    static const unsigned for16[] = { EMUNET_FMT_S16, EMUNET_FMT_S24, EMUNET_FMT_S24_32,
                                      EMUNET_FMT_S32, EMUNET_FMT_F32 };
    const unsigned* order = bytes == 2 ? for16 : for24;
    unsigned i;
    for (i = 0; i < 5; i++) {
        if (ExclusiveTakes(ac, ch, rate, order[i], mix)) { *fmt = order[i]; return 1; }
    }
    return 0;
}

// Exclusive, event-driven, one device period - realigned once if the
// device wants its buffer a whole number of its own blocks.
static HRESULT InitExclusive(IMMDevice* dev, IAudioClient** pac, const WAVEFORMATEXTENSIBLE* f) {
    REFERENCE_TIME per = 0, minp = 0;
    HRESULT hr = IAudioClient_GetDevicePeriod(*pac, &per, &minp);
    if (FAILED(hr) || per <= 0) per = 100000;                     // 10 ms
    hr = IAudioClient_Initialize(*pac, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK, per, per,
                                 (const WAVEFORMATEX*)f, NULL);
    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 frames = 0;
        if (FAILED(IAudioClient_GetBufferSize(*pac, &frames)) || frames == 0) return hr;
        per = (REFERENCE_TIME)(10000000.0 * (double)frames / (double)f->Format.nSamplesPerSec + 0.5);
        IAudioClient_Release(*pac);
        *pac = NULL;
        hr = IMMDevice_Activate(dev, &np_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)pac);
        if (SUCCEEDED(hr)) {
            hr = IAudioClient_Initialize(*pac, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                         AUDCLNT_STREAMFLAGS_EVENTCALLBACK, per, per,
                                         (const WAVEFORMATEX*)f, NULL);
        }
    }
    return hr;
}

// ---- samples ---------------------------------------------------------------

static LONG Sat32(double v) {
    if (v >= 2147483647.0)  return 2147483647;
    if (v <= -2147483648.0) return -2147483647 - 1;
    return (LONG)(v >= 0.0 ? v + 0.5 : v - 0.5);
}

// One int32 full-scale sample into the device's format. Integer formats
// shift with rounding, so a value that came from L24 / L16 lands exactly.
static void PutSample(BYTE* p, unsigned fmt, LONG s) {
    switch (fmt) {
    case EMUNET_FMT_S16: {
        LONGLONG v = ((LONGLONG)s + 0x8000) >> 16;
        if (v > 32767) v = 32767;
        *(short*)p = (short)v;
        break;
    }
    case EMUNET_FMT_S24: {
        LONGLONG v = ((LONGLONG)s + 0x80) >> 8;
        if (v > 8388607) v = 8388607;
        p[0] = (BYTE)v; p[1] = (BYTE)(v >> 8); p[2] = (BYTE)(v >> 16);
        break;
    }
    case EMUNET_FMT_S24_32: {
        LONGLONG v = ((LONGLONG)s + 0x80) >> 8;
        if (v > 8388607) v = 8388607;
        *(LONG*)p = (LONG)(v * 256);          // 24 valid bits, left-justified
        break;
    }
    case EMUNET_FMT_S32:
        *(LONG*)p = s;
        break;
    default:
        *(float*)p = (float)((double)s * (1.0 / 2147483648.0));
        break;
    }
}

static LONG GetSample(const BYTE* p, unsigned fmt) {
    switch (fmt) {
    case EMUNET_FMT_S16:    return (LONG)(*(const short*)p) * 65536;
    case EMUNET_FMT_S24:    return (LONG)(((ULONG)p[0] << 8) | ((ULONG)p[1] << 16) | ((ULONG)p[2] << 24));
    case EMUNET_FMT_S24_32: return *(const LONG*)p & (LONG)0xFFFFFF00;
    case EMUNET_FMT_S32:    return *(const LONG*)p;
    default:                return Sat32((double)*(const float*)p * 2147483648.0);
    }
}
#endif /* !NP_LIST_ONLY */

// ---- the list --------------------------------------------------------------

// The device's friendly name.
static void DeviceName(IMMDevice* d, char* out, int cap) {
    IPropertyStore* ps = NULL;
    PROPVARIANT pv;
    out[0] = '\0';
    if (FAILED(IMMDevice_OpenPropertyStore(d, STGM_READ, &ps))) return;
    PropVariantInit(&pv);
    if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &pv)) &&
        pv.vt == VT_LPWSTR)
        ToUtf8(pv.pwszVal, out, cap);
    PropVariantClear(&pv);
    IPropertyStore_Release(ps);
}

// Every active endpoint of one direction, twice: shared, then exclusive
// (when the device takes anything exclusively).
static int ListFlow(IMMDeviceEnumerator* en, EDataFlow flow, EmuNetEndpoint* eps, int max) {
    IMMDeviceCollection* col = NULL;
    IMMDevice* def = NULL;
    LPWSTR def_id = NULL;
    UINT n = 0, i;
    int count = 0;
    const unsigned dir = flow == eRender ? EMUNET_DIR_OUT : EMUNET_DIR_IN;

    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, eConsole, &def)))
        IMMDevice_GetId(def, &def_id);
    if (FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &col)) ||
        FAILED(IMMDeviceCollection_GetCount(col, &n)))
        goto done;
    for (i = 0; i < n && count < max; i++) {
        IMMDevice* d = NULL;
        IAudioClient* ac = NULL;
        WAVEFORMATEX* mix = NULL;
        LPWSTR id = NULL;
        EmuNetEndpoint* e = &eps[count];
        if (FAILED(IMMDeviceCollection_Item(col, i, &d))) continue;
        memset(e, 0, sizeof(*e));
        e->api       = EMUNET_API_WASAPI;
        e->direction = dir;
        e->mode      = EMUNET_MODE_SHARED;
        e->flags     = EMUNET_EPF_ANY_RATE;
        // Windows converts whatever it is given in shared mode.
        e->formats   = EMUNET_FMT_S16 | EMUNET_FMT_S24 | EMUNET_FMT_S24_32 |
                       EMUNET_FMT_S32 | EMUNET_FMT_F32;
        if (SUCCEEDED(IMMDevice_GetId(d, &id))) {
            ToUtf8(id, e->id, (int)sizeof(e->id));
            if (def_id && wcscmp(id, def_id) == 0) e->flags |= EMUNET_EPF_DEFAULT;
            CoTaskMemFree(id);
        }
        DeviceName(d, e->name, (int)sizeof(e->name));
        if (SUCCEEDED(IMMDevice_Activate(d, &np_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac))) {
            if (SUCCEEDED(IAudioClient_GetMixFormat(ac, &mix)) && mix) {
                e->rate     = mix->nSamplesPerSec;
                e->channels = mix->nChannels;
            }
        }
        if (e->id[0]) {
            count++;
            // The same device, exclusive: what it takes as it is.
            if (ac && count < max) {
                EmuNetEndpoint* x = &eps[count];
                unsigned ch;
                *x = *e;
                x->mode   = EMUNET_MODE_EXCLUSIVE;
                x->flags &= ~(unsigned)(EMUNET_EPF_ANY_RATE | EMUNET_EPF_DEFAULT);
                _snprintf_s(x->id, sizeof(x->id), _TRUNCATE, "%s%s", NP_EXCL_PREFIX, e->id);
                ch = ExclusiveCaps(ac, mix, x);
                if (ch) {
                    x->channels = ch;
                    count++;
                }
            }
        }
        if (mix) CoTaskMemFree(mix);
        if (ac) IAudioClient_Release(ac);
        IMMDevice_Release(d);
    }
done:
    if (def_id) CoTaskMemFree(def_id);
    if (def) IMMDevice_Release(def);
    if (col) IMMDeviceCollection_Release(col);
    return count;
}

int NpWasapiList(EmuNetEndpoint* eps, int max) {
    IMMDeviceEnumerator* en;
    int count = 0;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    en = Enumerator();
    if (en) {
        count  = ListFlow(en, eRender, eps, max);
        count += ListFlow(en, eCapture, eps + count, max - count);
        IMMDeviceEnumerator_Release(en);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return count;
}

#ifndef NP_LIST_ONLY
// ---- opening a device (both directions) ----------------------------------

// The device a stream opens, its client initialised in the mode the id
// asks for. On failure `err` says why.
typedef struct {
    IMMDeviceEnumerator* en;
    IMMDevice*           dev;
    IAudioClient*        ac;
    WAVEFORMATEX*        mix;
    unsigned             ch;            // the device stream's channels
    unsigned             fmt;           // EMUNET_FMT_*
    int                  exclusive;
} NpDev;

static void DevRelease(NpDev* d) {
    if (d->mix) CoTaskMemFree(d->mix);
    if (d->ac) IAudioClient_Release(d->ac);
    if (d->dev) IMMDevice_Release(d->dev);
    if (d->en) IMMDeviceEnumerator_Release(d->en);
    memset(d, 0, sizeof(*d));
}

static HRESULT DevOpen(NpDev* d, const WCHAR* id, int exclusive, EDataFlow flow,
                       DWORD rate, unsigned bytes, char* err, size_t errcap) {
    HRESULT hr;
    WAVEFORMATEXTENSIBLE f;
    memset(d, 0, sizeof(*d));
    d->exclusive = exclusive;
    d->en = Enumerator();
    if (!d->en) { _snprintf_s(err, errcap, _TRUNCATE, "no audio devices"); return E_FAIL; }
    hr = id ? IMMDeviceEnumerator_GetDevice(d->en, id, &d->dev)
            : IMMDeviceEnumerator_GetDefaultAudioEndpoint(d->en, flow, eConsole, &d->dev);
    if (FAILED(hr)) { _snprintf_s(err, errcap, _TRUNCATE, "endpoint not found"); return hr; }
    hr = IMMDevice_Activate(d->dev, &np_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&d->ac);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetMixFormat(d->ac, &d->mix);
    if (FAILED(hr)) {
        _snprintf_s(err, errcap, _TRUNCATE, "endpoint cannot be opened (0x%08lX)", (unsigned long)hr);
        return hr;
    }
    if (!exclusive) {
        // Float at the sender's rate. An output keeps the device's own
        // channel count (stereo in the first two, the rest silent), so
        // nothing has to guess a channel map; an input asks for stereo and
        // Windows matrixes the device's channels into it.
        d->ch  = flow == eRender ? d->mix->nChannels : 2u;
        d->fmt = EMUNET_FMT_F32;
        MakeFormat(&f, d->ch, rate, d->fmt, ChannelMask(d->ch, d->mix));
        hr = IAudioClient_Initialize(d->ac, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                     AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     NP_BUFFER_HNS, 0, (WAVEFORMATEX*)&f, NULL);
        if (FAILED(hr)) _snprintf_s(err, errcap, _TRUNCATE, "format refused (0x%08lX)", (unsigned long)hr);
        return hr;
    }
    // Exclusive: stereo if the device takes it, else its own width.
    d->ch = 2;
    if (!PickFormat(d->ac, d->ch, rate, bytes, d->mix, &d->fmt)) {
        d->ch = d->mix->nChannels;
        if (d->ch == 2 || !PickFormat(d->ac, d->ch, rate, bytes, d->mix, &d->fmt)) {
            _snprintf_s(err, errcap, _TRUNCATE,
                        "the device does not take %lu Hz in exclusive mode", (unsigned long)rate);
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
    }
    MakeFormat(&f, d->ch, rate, d->fmt, ChannelMask(d->ch, d->mix));
    hr = InitExclusive(d->dev, &d->ac, &f);
    if (hr == AUDCLNT_E_DEVICE_IN_USE) {
        _snprintf_s(err, errcap, _TRUNCATE, "another program has the device in exclusive mode");
    } else if (FAILED(hr)) {
        _snprintf_s(err, errcap, _TRUNCATE, "exclusive open refused (0x%08lX)", (unsigned long)hr);
    }
    return hr;
}

// ---- output ------------------------------------------------------------------

struct NpOut {
    EmuNetRecv*         recv;
    EmuNetU32           rate;
    unsigned            bytes;          // on the wire
    WCHAR*              id;             // NULL = default endpoint
    int                 exclusive;
    HANDLE              thread;
    HANDLE              ready;          // set when the open has succeeded or failed
    HANDLE              wake;           // the client's buffer event
    volatile LONG       stop;
    volatile LONG       failed;
    HRESULT             open_hr;
    char                open_err[EMUNET_NAME_MAX];
    UINT32              buf_frames;
    unsigned            dev_channels;
    unsigned            dev_fmt;
    EmuNetU32           dev_rate;
};

// Device frames played so far, in STREAM frames, extrapolated from the
// clock's last report to now. -1 if the clock cannot say.
static double PlayedFrames(IAudioClock* clk, UINT64 freq, double rate) {
    UINT64 pos = 0, qpc = 0;
    LARGE_INTEGER now;
    double played;
    if (freq == 0 || FAILED(IAudioClock_GetPosition(clk, &pos, &qpc))) return -1.0;
    QueryPerformanceCounter(&now);
    played = (double)pos / (double)freq * rate;
    // qpc is in 100 ns units; convert our counter to the same.
    {
        static LARGE_INTEGER qf;
        double now_hns;
        if (qf.QuadPart == 0) QueryPerformanceFrequency(&qf);
        now_hns = (double)now.QuadPart * 1e7 / (double)qf.QuadPart;
        if (now_hns > (double)qpc) played += (now_hns - (double)qpc) / 1e7 * rate;
    }
    return played;
}

static void Fill(NpOut* o, IAudioRenderClient* rc, UINT32 frames, double backlog,
                 double* scratch) {
    BYTE* p = NULL;
    UINT32 f;
    unsigned c;
    const unsigned sb = FmtBytes(o->dev_fmt);
    if (frames == 0 || FAILED(IAudioRenderClient_GetBuffer(rc, frames, &p))) return;
    EmuNetRecvRead(o->recv, scratch, frames, backlog, EmuNetNowNs());
    for (f = 0; f < frames; f++) {
        BYTE* dst = p + (size_t)f * o->dev_channels * sb;
        // int32-magnitude doubles; the converter can ring a hair past full
        // scale, which Sat32 clamps.
        PutSample(dst, o->dev_fmt, Sat32(scratch[f * 2]));
        if (o->dev_channels > 1) PutSample(dst + sb, o->dev_fmt, Sat32(scratch[f * 2 + 1]));
        for (c = 2; c < o->dev_channels; c++) PutSample(dst + c * sb, o->dev_fmt, 0);
    }
    IAudioRenderClient_ReleaseBuffer(rc, frames, 0);
}

static DWORD WINAPI RenderThread(LPVOID arg) {
    NpOut* o = (NpOut*)arg;
    NpDev d;
    IAudioRenderClient* rc = NULL;
    IAudioClock* clk = NULL;
    UINT64 freq = 0;
    double written = 0.0;
    double* scratch = NULL;
    HANDLE mmcss = NULL;
    DWORD task = 0;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = DevOpen(&d, o->id, o->exclusive, eRender, o->rate, o->bytes,
                         o->open_err, sizeof(o->open_err));
    if (FAILED(hr)) goto opened;
    o->dev_channels = d.ch;
    o->dev_fmt      = d.fmt;
    o->dev_rate     = o->exclusive ? o->rate : d.mix->nSamplesPerSec;
    o->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!o->wake) { hr = E_FAIL; goto opened; }
    hr = IAudioClient_SetEventHandle(d.ac, o->wake);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(d.ac, &o->buf_frames);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(d.ac, &np_IID_IAudioRenderClient, (void**)&rc);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(d.ac, &np_IID_IAudioClock, (void**)&clk);
    if (SUCCEEDED(hr)) hr = IAudioClock_GetFrequency(clk, &freq);
    if (SUCCEEDED(hr)) {
        scratch = (double*)malloc((size_t)o->buf_frames * 2u * sizeof(double));
        if (!scratch) hr = E_OUTOFMEMORY;
    }
    if (FAILED(hr)) { _snprintf_s(o->open_err, sizeof(o->open_err), _TRUNCATE, "endpoint setup failed (0x%08lX)", (unsigned long)hr); goto opened; }

    // The first buffer goes in before Start (silence: the cushion is
    // still filling), so the device has something the moment it runs.
    Fill(o, rc, o->buf_frames, 0.0, scratch);
    written = (double)o->buf_frames;
    hr = IAudioClient_Start(d.ac);
    if (FAILED(hr)) { _snprintf_s(o->open_err, sizeof(o->open_err), _TRUNCATE, "endpoint will not start (0x%08lX)", (unsigned long)hr); goto opened; }

opened:
    o->open_hr = hr;
    SetEvent(o->ready);
    if (FAILED(hr)) goto out;

    mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);

    while (!o->stop) {
        UINT32 pad = 0, room;
        double played, backlog;
        DWORD w = WaitForSingleObject(o->wake, 200);
        if (o->stop) break;
        if (w != WAIT_OBJECT_0) continue;
        hr = IAudioClient_GetCurrentPadding(d.ac, &pad);
        if (FAILED(hr)) {
            // AUDCLNT_E_DEVICE_INVALIDATED and the like: the endpoint is
            // gone. The session sees it through NpWasapiFailed.
            InterlockedExchange(&o->failed, 1);
            NpLog("output device failed (0x%08lX)", (unsigned long)hr);
            break;
        }
        // Exclusive event mode is ping-pong: each event asks for one whole
        // buffer, and the padding does not drop to show it (measured: it
        // stays full, so `room` from it was always 0 and nothing played).
        // Shared mode takes what the padding leaves.
        if (o->exclusive) room = o->buf_frames;
        else room = o->buf_frames > pad ? o->buf_frames - pad : 0;
        if (room == 0) continue;
        played  = PlayedFrames(clk, freq, (double)o->rate);
        backlog = played >= 0.0 ? written - played : (double)pad;
        if (backlog < 0.0) backlog = 0.0;
        Fill(o, rc, room, backlog, scratch);
        written += (double)room;
    }
    IAudioClient_Stop(d.ac);

out:
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    free(scratch);
    if (clk) IAudioClock_Release(clk);
    if (rc) IAudioRenderClient_Release(rc);
    DevRelease(&d);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

NpOut* NpWasapiOpen(const char* id, EmuNetU32 rate, unsigned bytes, EmuNetRecv* recv,
                    NpOpened* opened, char* err, int errcap) {
    NpOut* o = (NpOut*)calloc(1, sizeof(*o));
    if (!o) { EmuNetStrCopy(err, errcap, "out of memory"); return NULL; }
    o->recv  = recv;
    o->rate  = rate;
    o->bytes = bytes;
    o->id    = ParseId(id, &o->exclusive);
    o->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!o->ready) { EmuNetStrCopy(err, errcap, "out of resources"); NpWasapiClose(o); return NULL; }
    // The device lives on its own thread from open to close: COM
    // objects stay on the thread that made them, and the render loop is
    // that thread.
    o->thread = CreateThread(NULL, 0, RenderThread, o, 0, NULL);
    if (!o->thread) { EmuNetStrCopy(err, errcap, "out of resources"); NpWasapiClose(o); return NULL; }
    WaitForSingleObject(o->ready, INFINITE);
    if (FAILED(o->open_hr)) {
        EmuNetStrCopy(err, errcap, o->open_err[0] ? o->open_err : "endpoint failed to open");
        NpWasapiClose(o);
        return NULL;
    }
    if (opened) {
        opened->device_rate   = o->dev_rate;
        opened->device_frames = o->buf_frames;
        opened->mode          = o->exclusive ? EMUNET_MODE_EXCLUSIVE : EMUNET_MODE_SHARED;
        opened->format        = o->dev_fmt;
    }
    return o;
}

int NpWasapiFailed(NpOut* o) {
    return o && o->failed;
}

int NpWasapiClose(NpOut* o) {
    if (!o) return 1;
    InterlockedExchange(&o->stop, 1);
    if (o->wake) SetEvent(o->wake);
    if (o->thread) {
        // The loop wakes at least every 200 ms; a render thread that does
        // not stop is stuck inside the audio stack, and is left (the
        // object with it) rather than torn down under its feet.
        if (WaitForSingleObject(o->thread, 5000) != WAIT_OBJECT_0) {
            NpLog("render thread did not stop; leaking it");
            return 0;
        }
        CloseHandle(o->thread);
    }
    if (o->wake) CloseHandle(o->wake);
    if (o->ready) CloseHandle(o->ready);
    free(o->id);
    free(o);
    return 1;
}

// ---- input ---------------------------------------------------------------------

struct NpIn {
    NpCapSink           sink;
    void*               user;
    EmuNetU32           rate;
    unsigned            bytes;
    WCHAR*              id;
    int                 exclusive;
    HANDLE              thread;
    HANDLE              ready;
    HANDLE              wake;
    volatile LONG       stop;
    volatile LONG       failed;
    volatile LONG       glitches;
    HRESULT             open_hr;
    char                open_err[EMUNET_NAME_MAX];
    UINT32              buf_frames;
    unsigned            dev_channels;
    unsigned            dev_fmt;
};

// The stereo block handed to the sink, at most this many frames at a time.
#define NP_CAP_BLOCK  1024

static DWORD WINAPI CaptureThread(LPVOID arg) {
    NpIn* c = (NpIn*)arg;
    NpDev d;
    IAudioCaptureClient* cc = NULL;
    EmuNetI32* stereo = NULL;
    HANDLE mmcss = NULL;
    DWORD task = 0;
    int first = 1;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = DevOpen(&d, c->id, c->exclusive, eCapture, c->rate, c->bytes,
                         c->open_err, sizeof(c->open_err));
    if (FAILED(hr)) goto opened;
    c->dev_channels = d.ch;
    c->dev_fmt      = d.fmt;
    c->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!c->wake) { hr = E_FAIL; goto opened; }
    hr = IAudioClient_SetEventHandle(d.ac, c->wake);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(d.ac, &c->buf_frames);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(d.ac, &np_IID_IAudioCaptureClient, (void**)&cc);
    if (SUCCEEDED(hr)) {
        stereo = (EmuNetI32*)malloc((size_t)NP_CAP_BLOCK * 2u * sizeof(EmuNetI32));
        if (!stereo) hr = E_OUTOFMEMORY;
    }
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(d.ac);
    if (FAILED(hr)) { _snprintf_s(c->open_err, sizeof(c->open_err), _TRUNCATE, "input setup failed (0x%08lX)", (unsigned long)hr); goto opened; }

opened:
    c->open_hr = hr;
    SetEvent(c->ready);
    if (FAILED(hr)) goto out;

    mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);

    while (!c->stop) {
        UINT32 next = 0;
        DWORD w = WaitForSingleObject(c->wake, 200);
        if (c->stop) break;
        if (w != WAIT_OBJECT_0) continue;
        for (;;) {
            BYTE* p = NULL;
            UINT32 frames = 0, f;
            DWORD flags = 0;
            const unsigned sb = FmtBytes(c->dev_fmt);
            const unsigned fb = sb * c->dev_channels;
            hr = IAudioCaptureClient_GetNextPacketSize(cc, &next);
            if (FAILED(hr)) break;
            if (next == 0) break;
            hr = IAudioCaptureClient_GetBuffer(cc, &p, &frames, &flags, NULL, NULL);
            if (FAILED(hr)) break;
            // Windows flags the first block after Start as a discontinuity
            // every time; only a later one is audio the device lost.
            if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && !first) InterlockedIncrement(&c->glitches);
            first = 0;
            for (f = 0; f < frames;) {
                UINT32 k = frames - f > NP_CAP_BLOCK ? NP_CAP_BLOCK : frames - f, j;
                for (j = 0; j < k; j++) {
                    const BYTE* src = p + (size_t)(f + j) * fb;
                    LONG l = 0, r = 0;
                    if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                        l = GetSample(src, c->dev_fmt);
                        r = c->dev_channels > 1 ? GetSample(src + sb, c->dev_fmt) : l;
                    }
                    stereo[j * 2]     = (EmuNetI32)l;
                    stereo[j * 2 + 1] = (EmuNetI32)r;
                }
                c->sink(c->user, stereo, k);
                f += k;
            }
            IAudioCaptureClient_ReleaseBuffer(cc, frames);
        }
        if (FAILED(hr)) {
            InterlockedExchange(&c->failed, 1);
            NpLog("input device failed (0x%08lX)", (unsigned long)hr);
            break;
        }
    }
    IAudioClient_Stop(d.ac);

out:
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    free(stereo);
    if (cc) IAudioCaptureClient_Release(cc);
    DevRelease(&d);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

NpIn* NpWasapiCaptureOpen(const char* id, EmuNetU32 rate, unsigned bytes,
                          NpCapSink sink, void* user, NpOpened* opened,
                          char* err, int errcap) {
    NpIn* c = (NpIn*)calloc(1, sizeof(*c));
    if (!c) { EmuNetStrCopy(err, errcap, "out of memory"); return NULL; }
    c->sink  = sink;
    c->user  = user;
    c->rate  = rate;
    c->bytes = bytes;
    c->id    = ParseId(id, &c->exclusive);
    c->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!c->ready) { EmuNetStrCopy(err, errcap, "out of resources"); NpWasapiCaptureClose(c); return NULL; }
    c->thread = CreateThread(NULL, 0, CaptureThread, c, 0, NULL);
    if (!c->thread) { EmuNetStrCopy(err, errcap, "out of resources"); NpWasapiCaptureClose(c); return NULL; }
    WaitForSingleObject(c->ready, INFINITE);
    if (FAILED(c->open_hr)) {
        EmuNetStrCopy(err, errcap, c->open_err[0] ? c->open_err : "input failed to open");
        NpWasapiCaptureClose(c);
        return NULL;
    }
    if (opened) {
        opened->device_rate   = rate;       // shared: Windows converts to it
        opened->device_frames = c->buf_frames;
        opened->mode          = c->exclusive ? EMUNET_MODE_EXCLUSIVE : EMUNET_MODE_SHARED;
        opened->format        = c->dev_fmt;
    }
    return c;
}

int NpWasapiCaptureFailed(NpIn* c) {
    return c && c->failed;
}

unsigned long NpWasapiCaptureGlitches(NpIn* c) {
    return c ? (unsigned long)c->glitches : 0ul;
}

int NpWasapiCaptureClose(NpIn* c) {
    if (!c) return 1;
    InterlockedExchange(&c->stop, 1);
    if (c->wake) SetEvent(c->wake);
    if (c->thread) {
        if (WaitForSingleObject(c->thread, 5000) != WAIT_OBJECT_0) {
            NpLog("capture thread did not stop; leaking it");
            return 0;
        }
        CloseHandle(c->thread);
    }
    if (c->wake) CloseHandle(c->wake);
    if (c->ready) CloseHandle(c->ready);
    free(c->id);
    free(c);
    return 1;
}
#endif /* !NP_LIST_ONLY */
