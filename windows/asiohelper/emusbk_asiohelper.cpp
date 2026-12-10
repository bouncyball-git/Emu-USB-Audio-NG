// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asiohelper.cpp — the process that hosts ONE third-party ASIO driver
// for the audio service (docs/vaux-plan.md, item 9). See emusbk_asio_ipc.h
// for why it is a process of its own and how it talks to the service.
//
//   emusbk_asiohelper.exe --serve <mapping>
//       The service's: open the driver named in the mapping at its rate, with
//       every channel, and move each bufferSwitch through the mapping's slots
//       until told to stop, the service ends, or the driver fails.
//
//   emusbk_asiohelper.exe --probe "<driver>"
//       The Vaux dialog's (emusbk_asio_client.c, NpAsioList): what the driver
//       offers, as lines on stdout, UTF-8, tab-separated:
//           OK <n_in> <n_out> <rates a comma apart> <1 = from the cache>
//           I  <channel> <ASIOSampleType> <name>
//           O  <channel> <ASIOSampleType> <name>
//       or  ERR <why>.
//       A driver the service is playing through right now is not loaded a
//       second time: the answer is the one it stored when it opened it.
//
// The helper writes nothing to the driver but what a host writes: the rate
// it was asked for, the buffers, start and stop. It never opens a control
// panel and never changes a clock source.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../asio/emusbk_iasio.h"
#include "../../net/emusbk_net_proto.h"
#include "emusbk_asio_ipc.h"

// The rates a probe asks about, in the order it lists them.
static const double kRates[] = { 44100, 48000, 88200, 96000, 176400, 192000 };

// Where a probe's answer is kept, per driver (value = the driver's name).
#define CACHE_KEY L"Software\\emusbk\\AsioDrivers"

// The most channels opened each way. Far more than any interface has.
#define MAX_CH 256

// ---- strings -------------------------------------------------------------------

static void Utf8FromWide(const wchar_t* w, char* out, int cap) {
    if (cap <= 0) return;
    out[0] = '\0';
    if (w && !WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL)) out[0] = '\0';
}

static void WideFromUtf8(const char* s, wchar_t* out, int cap) {
    if (cap <= 0) return;
    out[0] = L'\0';
    if (s && !MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap)) out[0] = L'\0';
}

// A driver's own strings are in the system's ANSI code page.
static void Utf8FromAnsi(const char* a, char* out, int cap) {
    wchar_t w[128];
    w[0] = L'\0';
    if (a) MultiByteToWideChar(CP_ACP, 0, a, -1, w, (int)(sizeof(w) / sizeof(w[0])));
    w[127] = L'\0';
    Utf8FromWide(w, out, cap);
}

// Tabs and line ends would break a probe line.
static void Flatten(char* s) {
    for (; *s; s++) if (*s == '\t' || *s == '\r' || *s == '\n') *s = ' ';
}

// ---- the log ---------------------------------------------------------------------
//
// %LOCALAPPDATA%\emusbk\asiohelper.log: why a helper ended is otherwise seen
// only in the service's debug output. One line per event, the helper's pid
// first (two helpers may write at once); past 512 KB the old one is kept
// once, as asiohelper.old.log.

static void Log(const char* fmt, ...) {
    wchar_t dir[MAX_PATH], path[MAX_PATH], old[MAX_PATH];
    char line[512];
    SYSTEMTIME t;
    HANDLE f;
    DWORD n, wrote = 0;
    va_list ap;
    int len;
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wcscat_s(dir, MAX_PATH, L"\\emusbk");
    CreateDirectoryW(dir, NULL);
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\asiohelper.log", dir);
    _snwprintf_s(old, MAX_PATH, _TRUNCATE, L"%s\\asiohelper.old.log", dir);
    {
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa) &&
            (fa.nFileSizeHigh || fa.nFileSizeLow > 512u * 1024u)) {
            MoveFileExW(path, old, MOVEFILE_REPLACE_EXISTING);
        }
    }
    GetLocalTime(&t);
    len = _snprintf_s(line, sizeof(line), _TRUNCATE, "%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] ",
                      t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                      t.wMilliseconds, GetCurrentProcessId());
    if (len < 0) return;
    va_start(ap, fmt);
    _vsnprintf_s(line + len, sizeof(line) - (size_t)len - 2, _TRUNCATE, fmt, ap);
    va_end(ap);
    strcat_s(line, sizeof(line), "\r\n");
    f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    WriteFile(f, line, (DWORD)strlen(line), &wrote, NULL);
    CloseHandle(f);
}

// ---- the driver ------------------------------------------------------------------

// HKLM\SOFTWARE\ASIO\<name>\CLSID, the 64-bit view.
static int DriverClsid(const wchar_t* name, CLSID* clsid) {
    wchar_t key[300], str[64];
    DWORD bytes = sizeof(str);
    _snwprintf_s(key, _countof(key), _TRUNCATE, L"SOFTWARE\\ASIO\\%s", name);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"CLSID", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
                     NULL, str, &bytes) != ERROR_SUCCESS) {
        return 0;
    }
    return SUCCEEDED(CLSIDFromString(str, clsid));
}

// The driver's init() is given NO window (NULL), as the suite's test host
// gives none. Given one, the RME driver subclasses it with a thunk it writes
// into the heap - memory Windows will not execute (DEP), and an invalid call
// target under control-flow guard - so the first message to it ended the
// helper before any bufferSwitch (measured, 2026-12-08).
static IASIO* DriverLoad(const wchar_t* name, HWND hwnd, char* err, int errcap) {
    CLSID clsid;
    IASIO* a = NULL;
    if (!DriverClsid(name, &clsid)) {
        _snprintf_s(err, errcap, _TRUNCATE, "the driver is not registered");
        return NULL;
    }
    // ASIO convention: the interface's IID is the driver's CLSID.
    if (FAILED(CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, clsid, (void**)&a)) || !a) {
        _snprintf_s(err, errcap, _TRUNCATE, "the driver would not load");
        return NULL;
    }
    if (a->init(hwnd) != ASIOTrue) {
        char m[128] = "", u[200];
        a->getErrorMessage(m);
        m[127] = '\0';
        Utf8FromAnsi(m, u, (int)sizeof(u));
        Flatten(u);
        _snprintf_s(err, errcap, _TRUNCATE, "the driver would not start%s%s",
                    u[0] ? ": " : "", u);
        a->Release();
        return NULL;
    }
    return a;
}

// The probe's text for a loaded driver (see the top of the file). 1 = done.
static int ProbeText(IASIO* a, char* out, size_t cap) {
    long n_in = 0, n_out = 0;
    size_t len = 0;
    char rates[128] = "";
    if (a->getChannels(&n_in, &n_out) != ASE_OK) return 0;
    // A side the driver answers negative for is a side it has none of (in
    // Start, -1 inputs beside real outputs had read g_types[-1]).
    if (n_in < 0) n_in = 0;
    if (n_out < 0) n_out = 0;
    if (n_in > MAX_CH) n_in = MAX_CH;
    if (n_out > MAX_CH) n_out = MAX_CH;
    for (size_t i = 0; i < sizeof(kRates) / sizeof(kRates[0]); i++) {
        if (a->canSampleRate(kRates[i]) == ASE_OK) {
            const size_t l = strlen(rates);
            _snprintf_s(rates + l, sizeof(rates) - l, _TRUNCATE, "%s%.0f", l ? "," : "", kRates[i]);
        }
    }
    len += (size_t)_snprintf_s(out, cap, _TRUNCATE, "OK\t%ld\t%ld\t%s\t0\n", n_in, n_out, rates);
    for (int dir = 1; dir >= 0; dir--) {
        const long n = dir ? n_in : n_out;
        for (long c = 0; c < n && len + 1 < cap; c++) {
            ASIOChannelInfo ci;
            char name[160];
            memset(&ci, 0, sizeof(ci));
            ci.channel = c;
            ci.isInput = dir ? ASIOTrue : ASIOFalse;
            if (a->getChannelInfo(&ci) != ASE_OK) { ci.type = -1; ci.name[0] = '\0'; }
            ci.name[31] = '\0';
            Utf8FromAnsi(ci.name, name, (int)sizeof(name));
            Flatten(name);
            const int w = _snprintf_s(out + len, cap - len, _TRUNCATE, "%s\t%ld\t%ld\t%s\n",
                                      dir ? "I" : "O", c, (long)ci.type, name);
            if (w < 0) break;
            len += (size_t)w;
        }
    }
    return 1;
}

static void CacheStore(const wchar_t* driver, const char* text) {
    HKEY k;
    wchar_t* w;
    const int n = (int)strlen(text) + 1;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, CACHE_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k,
                        NULL) != ERROR_SUCCESS) {
        return;
    }
    w = (wchar_t*)calloc((size_t)n, sizeof(wchar_t));
    if (w) {
        WideFromUtf8(text, w, n);
        RegSetValueExW(k, driver, 0, REG_SZ, (const BYTE*)w,
                       (DWORD)((wcslen(w) + 1) * sizeof(wchar_t)));
        free(w);
    }
    RegCloseKey(k);
}

// The stored answer with its "from the cache" mark set. 1 = there was one.
static int CacheLoad(const wchar_t* driver, char* out, size_t cap) {
    DWORD bytes = 0;
    wchar_t* w;
    char* p;
    if (RegGetValueW(HKEY_CURRENT_USER, CACHE_KEY, driver, RRF_RT_REG_SZ, NULL, NULL,
                     &bytes) != ERROR_SUCCESS || bytes < sizeof(wchar_t)) {
        return 0;
    }
    w = (wchar_t*)malloc(bytes);
    if (!w) return 0;
    if (RegGetValueW(HKEY_CURRENT_USER, CACHE_KEY, driver, RRF_RT_REG_SZ, NULL, w,
                     &bytes) != ERROR_SUCCESS) {
        free(w);
        return 0;
    }
    Utf8FromWide(w, out, (int)cap);
    free(w);
    if (strncmp(out, "OK\t", 3) != 0) return 0;
    // The first line's last field is the mark.
    p = strchr(out, '\n');
    if (p && p > out && p[-1] == '0') p[-1] = '1';
    return 1;
}

// Held while a helper serves the driver, so a probe does not load it again
// under a running stream. Named after a hash: a driver's name may hold
// characters a kernel object's may not.
static void ServingName(const wchar_t* driver, wchar_t* out, size_t cch) {
    unsigned int h = 2166136261u;
    for (const wchar_t* p = driver; *p; p++) { h ^= (unsigned int)*p; h *= 16777619u; }
    _snwprintf_s(out, cch, _TRUNCATE, L"Local\\emusbk_asio_serving_%08x", h);
}

static void Print(const char* s) {
    DWORD wrote = 0;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) WriteFile(h, s, (DWORD)strlen(s), &wrote, NULL);
}

static int Probe(const wchar_t* driver) {
    const size_t cap = 64 * 1024;
    char* text = (char*)calloc(cap, 1);
    char err[EMU_ASIO_ERR_MAX];
    wchar_t serving[64];
    HANDLE m;
    if (!text) return 1;
    Log("probe %ls", driver);
    ServingName(driver, serving, _countof(serving));
    m = OpenMutexW(SYNCHRONIZE, FALSE, serving);
    if (m) {
        CloseHandle(m);
        if (CacheLoad(driver, text, cap)) { Print(text); free(text); return 0; }
        Print("ERR\tin use by the audio service\n");
        free(text);
        return 1;
    }
    if (FAILED(CoInitialize(NULL))) {
        Print("ERR\tCOM did not start in the helper\n");
        free(text);
        return 1;
    }
    IASIO* a = DriverLoad(driver, NULL, err, (int)sizeof(err));
    int ok = 0;
    if (a) {
        ok = ProbeText(a, text, cap);
        a->Release();
    }
    // A driver that does not start now lists NOTHING - not what it offered
    // last time (owner, 2026-12-09: an unplugged interface is gone, its
    // pairs must not be offered). Its device off and "in use by another
    // program" look the same here, and neither can be opened now. A Vaux
    // already on one of its pairs keeps it: the dialog marks the pair "(not
    // offered now)", and the service opens it again when it is back. The
    // stored answer is used only while THIS suite's service holds the
    // driver (above).
    if (ok) {
        CacheStore(driver, text);
        Print(text);
    } else {
        char line[EMU_ASIO_ERR_MAX + 8];
        _snprintf_s(line, sizeof(line), _TRUNCATE, "ERR\t%s\n", a ? "no channels" : err);
        Print(line);
    }
    CoUninitialize();
    free(text);
    return ok ? 0 : 1;
}

// ---- serving -----------------------------------------------------------------------

static EmuAsioShm*      g_shm;
static HANDLE           g_tick;
static IASIO*           g_asio;
static long             g_frames;
static long             g_n_in, g_n_out;          // opened: inputs first in g_bufs
static ASIOBufferInfo*  g_bufs;
static ASIOSampleType*  g_types;
static int              g_output_ready;
static int              g_made;                   // createBuffers succeeded: dispose them
static LONG             g_live[EMU_ASIO_MAX_SLOTS];   // the switch thread's: a slot has played
static unsigned char*   g_owned;                  // the switch thread's: outputs written this pass
static const char* volatile g_fail;               // set from a callback; the main thread ends
// g_fail's text when the driver asked to be reset: compared BY ADDRESS, so
// the main thread tells a reset from a failure (EmuAsioShm.reset) only when
// the reset came first.
static const char kResetWhy[] = "the driver asked to be reset (its settings changed)";
static LONGLONG         g_rate_ll;

static int TypeBytes(ASIOSampleType t) {
    switch (t) {
    case ASIOSTInt16LSB:   return 2;
    case ASIOSTInt24LSB:   return 3;
    case ASIOSTInt32LSB:
    case ASIOSTInt32LSB16:
    case ASIOSTInt32LSB18:
    case ASIOSTInt32LSB20:
    case ASIOSTInt32LSB24:
    case ASIOSTFloat32LSB: return 4;
    case ASIOSTFloat64LSB: return 8;
    default:               return 0;    // big-endian: not on Windows
    }
}

static unsigned TypeFmt(ASIOSampleType t) {
    switch (t) {
    case ASIOSTInt16LSB:   return EMUNET_FMT_S16;
    case ASIOSTInt24LSB:   return EMUNET_FMT_S24;
    case ASIOSTInt32LSB24: return EMUNET_FMT_S24_32;
    case ASIOSTInt32LSB:   return EMUNET_FMT_S32;
    case ASIOSTFloat32LSB: return EMUNET_FMT_F32;
    default:               return 0;
    }
}

static LONG Sat(double v) {
    if (v >= 2147483647.0) return 2147483647L;
    if (v <= -2147483648.0) return (LONG)(-2147483647L - 1);
    return (LONG)v;
}

// One sample of the driver's, as a left-justified int32.
static LONG GetS(const BYTE* p, ASIOSampleType t) {
    switch (t) {
    case ASIOSTInt16LSB:   return (LONG)((unsigned long)*(const unsigned short*)p << 16);
    case ASIOSTInt24LSB:   return (LONG)(((unsigned long)p[0] << 8) | ((unsigned long)p[1] << 16) |
                                         ((unsigned long)p[2] << 24));
    case ASIOSTInt32LSB:   return *(const LONG*)p;
    case ASIOSTInt32LSB16: return (LONG)((unsigned long)*(const LONG*)p << 16);
    case ASIOSTInt32LSB18: return (LONG)((unsigned long)*(const LONG*)p << 14);
    case ASIOSTInt32LSB20: return (LONG)((unsigned long)*(const LONG*)p << 12);
    case ASIOSTInt32LSB24: return (LONG)((unsigned long)*(const LONG*)p << 8);
    case ASIOSTFloat32LSB: return Sat((double)*(const float*)p * 2147483648.0);
    case ASIOSTFloat64LSB: return Sat(*(const double*)p * 2147483648.0);
    default:               return 0;
    }
}

static void PutS(BYTE* p, ASIOSampleType t, LONG v) {
    switch (t) {
    case ASIOSTInt16LSB:   *(short*)p = (short)(v >> 16); break;
    case ASIOSTInt24LSB:   p[0] = (BYTE)(v >> 8); p[1] = (BYTE)(v >> 16); p[2] = (BYTE)(v >> 24); break;
    case ASIOSTInt32LSB:   *(LONG*)p = v; break;
    case ASIOSTInt32LSB16: *(LONG*)p = v >> 16; break;
    case ASIOSTInt32LSB18: *(LONG*)p = v >> 14; break;
    case ASIOSTInt32LSB20: *(LONG*)p = v >> 12; break;
    case ASIOSTInt32LSB24: *(LONG*)p = v >> 8; break;
    case ASIOSTFloat32LSB: *(float*)p = (float)((double)v / 2147483648.0); break;
    case ASIOSTFloat64LSB: *(double*)p = (double)v / 2147483648.0; break;
    default: break;
    }
}

static void Fail(const char* why) {
    InterlockedCompareExchangePointer((void* volatile*)&g_fail, (void*)why, NULL);
}

// One bufferSwitch: every open slot one buffer, the outputs nobody owns
// silent, then the tick.
static void Process(long idx) {
    const long fr = g_frames;
    EmuAsioShm* s = g_shm;
    LARGE_INTEGER now;
    memset(g_owned, 0, (size_t)g_n_out);
    for (int k = 0; k < EMU_ASIO_MAX_SLOTS; k++) {
        EmuAsioSlot* sl = &s->slot[k];
        if (!sl->used) { g_live[k] = 0; continue; }
        const long a = sl->ch;
        const long b = sl->mono ? sl->ch : sl->ch + 1;
        if (!sl->is_input) {
            if (a < 0 || b >= g_n_out) continue;
            BYTE* pa = (BYTE*)g_bufs[g_n_in + a].buffers[idx];
            BYTE* pb = (BYTE*)g_bufs[g_n_in + b].buffers[idx];
            const ASIOSampleType ta = g_types[g_n_in + a], tb = g_types[g_n_in + b];
            const int sa = TypeBytes(ta), sb = TypeBytes(tb);
            const ULONG r = (ULONG)sl->rpos;
            const ULONG avail = (ULONG)sl->wpos - r;
            g_owned[a] = g_owned[b] = 1;
            if (avail >= (ULONG)fr && avail <= EMU_ASIO_RING_FRAMES) {
                for (long f = 0; f < fr; f++) {
                    const LONG* fp = &sl->ring[((r + (ULONG)f) & EMU_ASIO_RING_MASK) * 2u];
                    PutS(pa + (size_t)f * sa, ta, fp[0]);
                    if (!sl->mono) PutS(pb + (size_t)f * sb, tb, fp[1]);
                }
                InterlockedExchange(&sl->rpos, (LONG)(r + (ULONG)fr));
                g_live[k] = 1;
            } else {
                // Short: silence, nothing taken, so the stream never tears.
                // The start is no underrun - the client fills on this tick.
                memset(pa, 0, (size_t)fr * sa);
                if (!sl->mono) memset(pb, 0, (size_t)fr * sb);
                if (g_live[k]) InterlockedIncrement(&sl->xruns);
            }
        } else {
            if (a < 0 || b >= g_n_in) continue;
            const BYTE* pa = (const BYTE*)g_bufs[a].buffers[idx];
            const BYTE* pb = (const BYTE*)g_bufs[b].buffers[idx];
            const ASIOSampleType ta = g_types[a], tb = g_types[b];
            const int sa = TypeBytes(ta), sb = TypeBytes(tb);
            const ULONG w = (ULONG)sl->wpos;
            const ULONG used = w - (ULONG)sl->rpos;
            if (used <= EMU_ASIO_RING_FRAMES && EMU_ASIO_RING_FRAMES - used >= (ULONG)fr) {
                for (long f = 0; f < fr; f++) {
                    LONG* fp = &sl->ring[((w + (ULONG)f) & EMU_ASIO_RING_MASK) * 2u];
                    fp[0] = GetS(pa + (size_t)f * sa, ta);
                    fp[1] = sl->mono ? fp[0] : GetS(pb + (size_t)f * sb, tb);
                }
                InterlockedExchange(&sl->wpos, (LONG)(w + (ULONG)fr));
            } else {
                InterlockedIncrement(&sl->xruns);      // the client is not reading
            }
        }
    }
    for (long c = 0; c < g_n_out; c++) {
        if (!g_owned[c]) {
            memset(g_bufs[g_n_in + c].buffers[idx], 0, (size_t)fr * TypeBytes(g_types[g_n_in + c]));
        }
    }
    QueryPerformanceCounter(&now);
    InterlockedExchange64(&s->switch_qpc, now.QuadPart);
    InterlockedIncrement(&s->switches);
    SetEvent(g_tick);
    if (g_output_ready) g_asio->outputReady();
}

// The first switch is logged: a driver that never calls back is otherwise
// seen only as the service's watchdog ending the helper.
static volatile LONG g_first;
static void First(const char* how) {
    if (InterlockedExchange(&g_first, 1) == 0) Log("first switch (%s)", how);
}

static void CbBufferSwitch(long idx, ASIOBool) { First("bufferSwitch"); Process(idx); }

static ASIOTime* CbBufferSwitchTimeInfo(ASIOTime* t, long idx, ASIOBool) {
    First("bufferSwitchTimeInfo");
    Process(idx);
    return t;
}

static void CbSampleRateDidChange(ASIOSampleRate r) {
    // The source dictates the rate (owner, 2026-12-08): the driver moving
    // off it ends the session, which opens again at the source's rate.
    Log("sampleRateDidChange(%.0f)", (double)r);
    if ((LONGLONG)r != g_rate_ll) Fail("the driver changed its sample rate");
}

static long CbAsioMessage(long selector, long value, void*, double*) {
    if (selector == kAsioResetRequest || selector == kAsioBufferSizeChange ||
        selector == kAsioResyncRequest || selector == kAsioLatenciesChanged ||
        selector == kAsioOverload) {
        Log("asioMessage(%ld, %ld)", selector, value);
    }
    switch (selector) {
    case kAsioSelectorSupported:
        return value == kAsioResetRequest || value == kAsioEngineVersion ||
               value == kAsioResyncRequest || value == kAsioLatenciesChanged ||
               value == kAsioSupportsTimeInfo || value == kAsioBufferSizeChange;
    case kAsioEngineVersion:    return 2;
    // Its settings changed (buffer size, clock): the driver wants to be
    // opened again. The session ends and opens again with the new ones.
    case kAsioResetRequest:     Fail(kResetWhy); return 1;
    case kAsioBufferSizeChange: return 0;   // not taken: it asks for a reset instead
    case kAsioResyncRequest:    return 1;
    case kAsioLatenciesChanged: return 1;
    case kAsioSupportsTimeInfo: return 1;
    default:                    return 0;
    }
}

static void SetState(LONG st, const char* why) {
    if (why) {
        _snprintf_s(g_shm->error, sizeof(g_shm->error), _TRUNCATE, "%s", why);
        Flatten(g_shm->error);
    }
    MemoryBarrier();
    InterlockedExchange(&g_shm->state, st);
}

// Open the driver at the asked rate with every channel and start it. 0 =
// failed, `err` says why.
static int Start(const wchar_t* driver, HWND hwnd, char* err, int errcap) {
    long mn = 0, mx = 0, pref = 0, gran = 0, n_in = 0, n_out = 0, li = 0, lo = 0;
    ASIOSampleRate cur = 0;
    ASIOCallbacks cbs;
    const double rate = (double)g_shm->rate;
    g_asio = DriverLoad(driver, hwnd, err, errcap);
    if (!g_asio) return 0;
    {
        // What a probe answers while this helper holds the driver.
        char* text = (char*)calloc(64 * 1024, 1);
        if (text && ProbeText(g_asio, text, 64 * 1024)) CacheStore(driver, text);
        free(text);
    }
    if (g_asio->canSampleRate(rate) != ASE_OK) {
        _snprintf_s(err, errcap, _TRUNCATE, "the driver does not run at %ld Hz", g_shm->rate);
        return 0;
    }
    if (g_asio->setSampleRate(rate) != ASE_OK || g_asio->getSampleRate(&cur) != ASE_OK ||
        (LONGLONG)cur != (LONGLONG)rate) {
        _snprintf_s(err, errcap, _TRUNCATE,
                    "the driver would not run at %ld Hz (it runs at %.0f Hz; its clock may be "
                    "external)", g_shm->rate, (double)cur);
        return 0;
    }
    g_rate_ll = (LONGLONG)rate;
    if (g_asio->getBufferSize(&mn, &mx, &pref, &gran) != ASE_OK || pref <= 0 ||
        pref > (long)(EMU_ASIO_RING_FRAMES / 4u)) {
        _snprintf_s(err, errcap, _TRUNCATE, "the driver's buffer size is not usable (%ld)", pref);
        return 0;
    }
    if (g_asio->getChannels(&n_in, &n_out) != ASE_OK || (n_in <= 0 && n_out <= 0)) {
        _snprintf_s(err, errcap, _TRUNCATE, "the driver has no channels");
        return 0;
    }
    // A side the driver answers negative for is a side it has none of (in
    // Start, -1 inputs beside real outputs had read g_types[-1]).
    if (n_in < 0) n_in = 0;
    if (n_out < 0) n_out = 0;
    if (n_in > MAX_CH) n_in = MAX_CH;
    if (n_out > MAX_CH) n_out = MAX_CH;
    g_n_in  = n_in;
    g_n_out = n_out;
    g_frames = pref;
    // ONE count for the allocations and every loop over them, and local
    // copies of the two table pointers (the driver's calls below cannot
    // move a local), so each index is plainly inside the n_ch entries
    // allocated - both sides are clamped to 0..MAX_CH above. The globals
    // hold the same pointers.
    const size_t n_ch = (size_t)n_in + (size_t)n_out;
    ASIOBufferInfo* const bufs  = (ASIOBufferInfo*)calloc(n_ch, sizeof(ASIOBufferInfo));
    ASIOSampleType* const types = (ASIOSampleType*)calloc(n_ch, sizeof(ASIOSampleType));
    g_bufs  = bufs;
    g_types = types;
    g_owned = (unsigned char*)calloc((size_t)(n_out > 0 ? n_out : 1), 1);
    if (!bufs || !types || !g_owned) {
        _snprintf_s(err, errcap, _TRUNCATE, "out of memory");
        return 0;
    }
    ASIOSampleType first_in = 0, first_out = 0;   // each side's format, for the client
    for (size_t i = 0; i < n_ch; i++) {
        const long c = (long)i;            // n_ch <= 2 * MAX_CH
        ASIOChannelInfo ci;
        memset(&ci, 0, sizeof(ci));
        ci.channel = c < n_in ? c : c - n_in;
        ci.isInput = c < n_in ? ASIOTrue : ASIOFalse;
        if (g_asio->getChannelInfo(&ci) != ASE_OK || !TypeBytes(ci.type)) {
            _snprintf_s(err, errcap, _TRUNCATE, "the driver's sample format %ld is not supported",
                        (long)ci.type);
            return 0;
        }
        types[i] = ci.type;
        bufs[i].isInput    = ci.isInput;
        bufs[i].channelNum = ci.channel;
        if (c == 0 && n_in > 0) first_in  = ci.type;
        if (c == n_in)          first_out = ci.type;
    }
    memset(&cbs, 0, sizeof(cbs));
    cbs.bufferSwitch         = &CbBufferSwitch;
    cbs.sampleRateDidChange  = &CbSampleRateDidChange;
    cbs.asioMessage          = &CbAsioMessage;
    cbs.bufferSwitchTimeInfo = &CbBufferSwitchTimeInfo;
    if (g_asio->createBuffers(bufs, n_in + n_out, pref, &cbs) != ASE_OK) {
        _snprintf_s(err, errcap, _TRUNCATE, "the driver would not make its buffers "
                    "(another program may be using it)");
        return 0;
    }
    g_made = 1;
    for (size_t i = 0; i < n_ch; i++) {
        if (i < (size_t)n_in) continue;                    // the outputs: after the inputs
        for (int h = 0; h < 2; h++) {
            memset(bufs[i].buffers[h], 0, (size_t)pref * TypeBytes(types[i]));
        }
    }
    g_output_ready = g_asio->outputReady() == ASE_OK;
    g_asio->getLatencies(&li, &lo);
    g_shm->buffer_frames = pref;
    g_shm->n_in          = n_in;
    g_shm->n_out         = n_out;
    g_shm->in_latency    = li;
    g_shm->out_latency   = lo;
    g_shm->in_format     = n_in  ? (LONG)TypeFmt(first_in)  : 0;
    g_shm->out_format    = n_out ? (LONG)TypeFmt(first_out) : 0;
    if (g_asio->start() != ASE_OK) {
        _snprintf_s(err, errcap, _TRUNCATE, "the driver would not start streaming");
        return 0;
    }
    return 1;
}

static int Serve(const wchar_t* map_name) {
    wchar_t ev[300], driver[EMU_ASIO_DRIVER_MAX], serving[64];
    char err[EMU_ASIO_ERR_MAX] = "";
    HANDLE map, cmd, parent, mutex;
    int started = 0;

    map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, map_name);
    if (!map) return 2;
    g_shm = (EmuAsioShm*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(EmuAsioShm));
    if (!g_shm) return 2;
    if (g_shm->magic != EMU_ASIO_SHM_MAGIC || g_shm->version != EMU_ASIO_SHM_VERSION ||
        g_shm->size != sizeof(EmuAsioShm)) {
        return 2;      // not ours to write either
    }
    _snwprintf_s(ev, _countof(ev), _TRUNCATE, L"%s%s", map_name, EMU_ASIO_TICK_SUFFIX);
    g_tick = OpenEventW(EVENT_MODIFY_STATE, FALSE, ev);
    _snwprintf_s(ev, _countof(ev), _TRUNCATE, L"%s%s", map_name, EMU_ASIO_CMD_SUFFIX);
    cmd = OpenEventW(SYNCHRONIZE, FALSE, ev);
    parent = OpenProcess(SYNCHRONIZE, FALSE, g_shm->parent_pid);
    if (!g_tick || !cmd || !parent) {
        SetState(EMU_ASIO_ST_FAILED, "the helper could not reach the program that started it");
        return 2;
    }
    g_shm->driver[EMU_ASIO_DRIVER_MAX - 1] = '\0';
    WideFromUtf8(g_shm->driver, driver, EMU_ASIO_DRIVER_MAX);
    ServingName(driver, serving, _countof(serving));
    // ONE HELPER PER DRIVER ON THIS DESKTOP, whichever program started it
    // (the audio service or the Netplay). A client never starts two for one
    // driver, but the service and the Netplay each have their own - and a
    // multi-client driver (RME's, measured 2026-12-08) let the second in and
    // took ITS rate: the first stream, told nothing, ran 48 kHz believing
    // 44.1. So the serving mutex is owned, and a second helper waits a moment
    // (one that is ending lets go; an abandoned mutex is ours) and otherwise
    // refuses. A probe still only asks whether it exists.
    mutex = CreateMutexW(NULL, TRUE, serving);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        const DWORD w = WaitForSingleObject(mutex, 2000);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
            Log("refused: another program's helper serves %s", g_shm->driver);
            SetState(EMU_ASIO_ST_FAILED, "the driver is in use by another emusbk program "
                                         "(the audio service or the Netplay)");
            CloseHandle(mutex);
            return 0;
        }
    }

    // Single-threaded apartment and a message loop on this thread, for
    // whatever the driver posts to itself; no window of ours (DriverLoad).
    const HRESULT co = CoInitialize(NULL);
    Log("serve %s at %ld Hz for process %lu", g_shm->driver, g_shm->rate, g_shm->parent_pid);
    if (FAILED(co)) {
        _snprintf_s(err, sizeof(err), _TRUNCATE, "COM did not start in the helper (0x%08lX)",
                    (unsigned long)co);
        Log("refused: %s", err);
        SetState(EMU_ASIO_ST_FAILED, err);
    } else if (!Start(driver, NULL, err, (int)sizeof(err))) {
        Log("refused: %s", err);
        SetState(EMU_ASIO_ST_FAILED, err);
    } else {
        const char* why = "asked to end";
        started = 1;
        Log("running: %ld frames a buffer, %ld in / %ld out, formats %ld / %ld, latency %ld / %ld, "
            "outputReady %s", g_frames, g_n_in, g_n_out, g_shm->in_format, g_shm->out_format,
            g_shm->in_latency, g_shm->out_latency, g_output_ready ? "yes" : "no");
        SetState(EMU_ASIO_ST_RUNNING, NULL);
        HANDLE waits[2] = { cmd, parent };
        for (;;) {
            const DWORD w = MsgWaitForMultipleObjects(2, waits, FALSE, 100, QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (w == WAIT_OBJECT_0 + 1) { why = "the audio service ended"; break; }
            if (g_shm->quit) break;
            if (g_fail) {
                why = g_fail;
                // Before the state: the client reads `reset` once it sees FAILED.
                if (g_fail == kResetWhy) InterlockedExchange(&g_shm->reset, 1);
                SetState(EMU_ASIO_ST_FAILED, g_fail);
                break;
            }
        }
        Log("ending (%s) after %ld switches", why, g_shm->switches);
        for (int k = 0; k < EMU_ASIO_MAX_SLOTS; k++) {
            const EmuAsioSlot* sl = &g_shm->slot[k];
            if (sl->used || sl->xruns) {
                Log("  slot %d: %s ch %ld%s, %ld xruns", k, sl->is_input ? "in" : "out", sl->ch + 1,
                    sl->used ? "" : " (closed)", sl->xruns);
            }
        }
    }
    if (g_asio) {
        if (started) g_asio->stop();
        if (g_made) g_asio->disposeBuffers();
        g_asio->Release();
        g_asio = NULL;
    }
    if (SUCCEEDED(co)) CoUninitialize();
    if (mutex) {
        ReleaseMutex(mutex);               // owned since the start (above)
        CloseHandle(mutex);
    }
    return 0;
}

// A crash - in the driver, most likely - ends only this process; the log
// says where, so a driver that brings its helper down can be named.
static LONG WINAPI Crashed(EXCEPTION_POINTERS* e) {
    HMODULE mod = NULL;
    wchar_t file[MAX_PATH] = L"?";
    void* at = e && e->ExceptionRecord ? e->ExceptionRecord->ExceptionAddress : NULL;
    if (at && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 (LPCWSTR)at, &mod)) {
        GetModuleFileNameW(mod, file, MAX_PATH);
    }
    Log("crashed: exception 0x%08lX at %p in %ls",
        e && e->ExceptionRecord ? (unsigned long)e->ExceptionRecord->ExceptionCode : 0ul, at, file);
    return EXCEPTION_EXECUTE_HANDLER;
}

int WINAPI wWinMain(_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int) {
    int argc = 0;
    SetUnhandledExceptionFilter(Crashed);
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int rc = 2;
    if (argv && argc == 3 && wcscmp(argv[1], L"--serve") == 0) {
        rc = Serve(argv[2]);
    } else if (argv && argc == 3 && wcscmp(argv[1], L"--probe") == 0) {
        rc = Probe(argv[2]);
    }
    if (argv) LocalFree(argv);
    return rc;
}
