// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio_client.c — a third-party ASIO driver as a Vaux's device here,
// through a helper process (docs/vaux-plan.md, item 9; the why and the
// shared memory: emusbk_asio_ipc.h). Its calls: emusbk_asio_client.h.
//
// One helper per DRIVER, shared by every stream on it (any stereo pair,
// owner 2026-12-08): the first open starts it at the stream's rate, the last
// close ends it. A second stream asking another rate is refused - the
// driver has one clock, and the source dictates it.
//
// One PUMP thread per helper, woken by the helper's tick after every
// bufferSwitch: it tops each output ring up from its receiver and hands each
// input ring's frames to its sink. It is also the watchdog: a helper that
// ends, reports a failure or stops ticking for HELPER_STALL_MS fails every
// stream on it (killed first if it hangs), and the sessions open again.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <avrt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emusbk_asio_client.h"
#include "emusbk_asio_ipc.h"

#define HELPER_EXE        L"emusbk_asiohelper.exe"
#define PROBE_TIMEOUT_MS  8000     // one driver's probe; one that hangs is left out
#define MAX_PROBE_CH      256

// ---- shared by both builds ---------------------------------------------------------

int NpAsioIsId(const char* id) {
    return id && strncmp(id, EMU_ASIO_ID_PREFIX, sizeof(EMU_ASIO_ID_PREFIX) - 1) == 0;
}

int NpAsioDriverOf(const wchar_t* id, wchar_t* out, size_t cch) {
    char a[EMU_ASIO_DRIVER_MAX + 32];
    const char* d;
    const char* bar;
    if (!id || !out || cch == 0) return 0;
    out[0] = L'\0';
    if (!WideCharToMultiByte(CP_UTF8, 0, id, -1, a, (int)sizeof(a), NULL, NULL)) return 0;
    if (!NpAsioIsId(a)) return 0;
    d   = a + sizeof(EMU_ASIO_ID_PREFIX) - 1;
    bar = strrchr(d, '|');
    if (!bar || bar == d) return 0;
    a[bar - a] = '\0';
    return MultiByteToWideChar(CP_UTF8, 0, d, -1, out, (int)cch) > 0;
}

// The helper beside this program: the service, the panel and the helper are
// deployed (and built) into one folder.
static int HelperPath(wchar_t* out, DWORD cch) {
    wchar_t* slash;
    const DWORD n = GetModuleFileNameW(NULL, out, cch);
    if (n == 0 || n >= cch) return 0;
    slash = wcsrchr(out, L'\\');
    if (!slash) return 0;
    slash[1] = L'\0';
    return wcscat_s(out, cch, HELPER_EXE) == 0;
}

// ---- the list (the panel's build too) ----------------------------------------------

// The suite's own driver: its server's file name. Its entries are E-MU boxes
// and Vasios, which have their own rows and columns.
static int IsOurDriver(const wchar_t* clsid) {
    wchar_t key[160], path[MAX_PATH];
    DWORD bytes = sizeof(path);
    const wchar_t* file;
    _snwprintf_s(key, _countof(key), _TRUNCATE, L"SOFTWARE\\Classes\\CLSID\\%s\\InprocServer32", clsid);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, NULL, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ |
                     RRF_NOEXPAND | RRF_SUBKEY_WOW6464KEY, NULL, path, &bytes) != ERROR_SUCCESS) {
        return 0;
    }
    file = wcsrchr(path, L'\\');
    file = file ? file + 1 : path;
    return _wcsicmp(file, L"emusbk_asio.dll") == 0;
}

// The helper's --probe answer for one driver into `out` (NUL-ended). The
// bytes read, or -1 (not started, or killed at the timeout).
static int RunProbe(const wchar_t* exe, const wchar_t* driver, char* out, int cap) {
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    HANDLE rd = NULL, wr = NULL;
    SIZE_T attr_size = 0;
    LPPROC_THREAD_ATTRIBUTE_LIST al = NULL;
    wchar_t cmd[600];
    size_t dl = wcslen(driver), tail = 0;
    int len = 0, ok = 0;
    ULONGLONG deadline;
    // One argument, quoted: a quote inside cannot be, and backslashes before
    // the closing quote are doubled (CommandLineToArgvW's rule).
    if (wcschr(driver, L'"')) return -1;
    while (tail < dl && driver[dl - 1 - tail] == L'\\') tail++;
    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\" --probe \"%s%.*s\"", exe, driver,
                 (int)tail, L"\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\");
    memset(&sa, 0, sizeof(sa));
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    // The pipe's write end, and nothing else of this process, goes to it.
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    al = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attr_size);
    if (!al || !InitializeProcThreadAttributeList(al, 1, 0, &attr_size)) {
        free(al);
        CloseHandle(rd);
        CloseHandle(wr);
        return -1;
    }
    UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(wr), NULL, NULL);
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb         = sizeof(si);
    si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError  = wr;
    si.lpAttributeList        = al;
    memset(&pi, 0, sizeof(pi));
    ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                        NULL, NULL, &si.StartupInfo, &pi);
    CloseHandle(wr);               // the child's copy is the only writer now
    DeleteProcThreadAttributeList(al);
    free(al);
    if (!ok) {
        CloseHandle(rd);
        return -1;
    }
    CloseHandle(pi.hThread);
    deadline = GetTickCount64() + PROBE_TIMEOUT_MS;
    for (;;) {
        DWORD avail = 0, got = 0;
        // Broken once the helper has ended and everything it wrote is read.
        if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL)) break;
        if (avail) {
            char trash[256];
            if (len < cap - 1) {
                const DWORD want = avail < (DWORD)(cap - 1 - len) ? avail : (DWORD)(cap - 1 - len);
                if (!ReadFile(rd, out + len, want, &got, NULL)) break;
                len += (int)got;
            } else if (!ReadFile(rd, trash, avail < sizeof(trash) ? avail : (DWORD)sizeof(trash),
                                 &got, NULL)) {
                break;
            }
            continue;
        }
        if (GetTickCount64() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            len = -1;
            break;
        }
        WaitForSingleObject(pi.hProcess, 20);   // its end, or the next look
    }
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    if (len >= 0) out[len] = '\0';
    return len;
}

static unsigned AsioTypeFmt(long t) {
    switch (t) {
    case 16: return EMUNET_FMT_S16;      // ASIOSTInt16LSB
    case 17: return EMUNET_FMT_S24;      // ASIOSTInt24LSB
    case 27: return EMUNET_FMT_S24_32;   // ASIOSTInt32LSB24
    case 18: return EMUNET_FMT_S32;      // ASIOSTInt32LSB
    case 19: return EMUNET_FMT_F32;      // ASIOSTFloat32LSB
    default: return 0;
    }
}

typedef struct {
    long n_in, n_out;
    unsigned n_rates;
    EmuNetU32 rates[EMUNET_MAX_RATES];
    long type[2][MAX_PROBE_CH];          // [0] outputs, [1] inputs
    char name[2][MAX_PROBE_CH][48];
} ProbeResult;

// The helper's lines (emusbk_asiohelper.cpp) into `r`. 1 = an OK answer.
static int ParseProbe(char* text, ProbeResult* r) {
    char* line = text;
    int ok = 0;
    memset(r, 0, sizeof(*r));
    while (line && *line) {
        char* next = strchr(line, '\n');
        char* f[5];
        int nf = 0;
        if (next) *next++ = '\0';
        f[nf++] = line;
        for (char* p = line; *p && nf < 5; p++) {
            if (*p == '\t') { *p = '\0'; f[nf++] = p + 1; }
        }
        if (nf >= 4 && strcmp(f[0], "OK") == 0) {
            char* rp = f[3];
            r->n_in  = strtol(f[1], NULL, 10);
            r->n_out = strtol(f[2], NULL, 10);
            if (r->n_in  < 0 || r->n_in  > MAX_PROBE_CH) r->n_in  = 0;
            if (r->n_out < 0 || r->n_out > MAX_PROBE_CH) r->n_out = 0;
            while (*rp && r->n_rates < EMUNET_MAX_RATES) {
                const unsigned long v = strtoul(rp, &rp, 10);
                if (v) r->rates[r->n_rates++] = (EmuNetU32)v;
                if (*rp == ',') rp++;
                else break;
            }
            ok = 1;
        } else if (nf >= 4 && (strcmp(f[0], "I") == 0 || strcmp(f[0], "O") == 0)) {
            const int d = f[0][0] == 'I';
            const long c = strtol(f[1], NULL, 10);
            if (c >= 0 && c < MAX_PROBE_CH) {
                r->type[d][c] = strtol(f[2], NULL, 10);
                strncpy_s(r->name[d][c], sizeof(r->name[d][c]), f[3], _TRUNCATE);
            }
        }
        line = next;
    }
    return ok;
}

// One driver's pairs into `eps`, outputs then inputs. How many were added.
static int AddPairs(const wchar_t* driver, const ProbeResult* r, EmuNetEndpoint* eps, int max) {
    char drv[EMU_ASIO_DRIVER_MAX];
    int n = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, driver, -1, drv, (int)sizeof(drv), NULL, NULL)) return 0;
    for (int d = 0; d < 2; d++) {
        const long chans = d ? r->n_in : r->n_out;
        for (long c = 0; c < chans && n < max; c += 2) {
            EmuNetEndpoint* e = &eps[n];
            const int mono = c + 1 >= chans;
            char ca[48], cb[48];
            memset(e, 0, sizeof(*e));
            if (_snprintf_s(e->id, sizeof(e->id), _TRUNCATE, "%s%s|%ld", EMU_ASIO_ID_PREFIX, drv,
                            c + 1) < 0) {
                continue;                        // too long to store: not offered
            }
            // A channel the driver did not name is called by its number.
            if (r->name[d][c][0]) strncpy_s(ca, sizeof(ca), r->name[d][c], _TRUNCATE);
            else _snprintf_s(ca, sizeof(ca), _TRUNCATE, "%ld", c + 1);
            if (mono) {
                _snprintf_s(e->name, sizeof(e->name), _TRUNCATE, "%s: %s", drv, ca);
            } else {
                if (r->name[d][c + 1][0]) strncpy_s(cb, sizeof(cb), r->name[d][c + 1], _TRUNCATE);
                else _snprintf_s(cb, sizeof(cb), _TRUNCATE, "%ld", c + 2);
                _snprintf_s(e->name, sizeof(e->name), _TRUNCATE, "%s: %s + %s", drv, ca, cb);
            }
            e->api       = EMUNET_API_ASIO;
            e->channels  = mono ? 1u : 2u;
            e->direction = d ? EMUNET_DIR_IN : EMUNET_DIR_OUT;
            e->mode      = EMUNET_MODE_DRIVER;
            e->formats   = AsioTypeFmt(r->type[d][c]);
            e->n_rates   = r->n_rates;
            memcpy(e->rates, r->rates, sizeof(e->rates));
            e->rate      = r->n_rates ? r->rates[0] : 0;
            n++;
        }
    }
    return n;
}

int NpAsioList(EmuNetEndpoint* eps, int max) {
    HKEY root;
    wchar_t exe[MAX_PATH], name[256];
    const int cap = 64 * 1024;
    char* text;
    ProbeResult* r;
    int n = 0;
    if (!eps || max <= 0 || !HelperPath(exe, MAX_PATH)) return 0;
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ | KEY_WOW64_64KEY,
                      &root) != ERROR_SUCCESS) {
        return 0;
    }
    text = (char*)malloc((size_t)cap);
    r    = (ProbeResult*)malloc(sizeof(ProbeResult));
    for (DWORD i = 0; text && r && n < max; i++) {
        DWORD cch = _countof(name), bytes;
        wchar_t clsid[64];
        if (RegEnumKeyExW(root, i, name, &cch, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        bytes = sizeof(clsid);
        if (RegGetValueW(root, name, L"CLSID", RRF_RT_REG_SZ, NULL, clsid, &bytes) != ERROR_SUCCESS) {
            continue;
        }
        if (IsOurDriver(clsid)) continue;
        if (RunProbe(exe, name, text, cap) <= 0) continue;
        if (!ParseProbe(text, r)) continue;
        n += AddPairs(name, r, eps + n, max - n);
    }
    free(text);
    free(r);
    RegCloseKey(root);
    return n;
}

#ifndef NP_LIST_ONLY

// ---- the streams (the service's build) ------------------------------------------------

#define HELPER_START_MS   15000    // loading and starting a driver
#define HELPER_STALL_MS    2000    // no bufferSwitch for this long: the helper hangs
#define HELPER_QUIT_MS     3000    // asked to end, before it is killed
#define PUMP_CHUNK         1024    // frames per receiver read

typedef struct AsioHelper AsioHelper;

struct NpAsioStream {
    AsioHelper*  h;
    int          slot;
    int          is_input;
    long         ch, last;           // its channels, 0-based (last == ch: one channel)
    EmuNetRecv*  recv;               // an output's
    double*      scratch;            // ...its frames out of the receiver
    unsigned     target;             // ...its ring held at this many frames
    NpCapSink    sink;               // an input's
    void*        user;
};

struct AsioHelper {
    AsioHelper*   next;
    char          driver[EMU_ASIO_DRIVER_MAX];
    LONG          rate;
    int           refs;              // streams; under g_lock
    HANDLE        proc, map, tick, cmd, pump, pump_stop;
    EmuAsioShm*   shm;
    SRWLOCK       lock;              // streams[]: the pump shared, open and close exclusive
    NpAsioStream* streams[EMU_ASIO_MAX_SLOTS];
    // A slot's close, as the helper's switch count then (audit 3 A1): the
    // helper may be inside Process on it, and its late cursor write would
    // land on a stream opened there at once. Process ticks `switches` at its
    // END, so once the count has moved that pass is over. Under g_lock.
    LONG          closed_at[EMU_ASIO_MAX_SLOTS];
    char          closed[EMU_ASIO_MAX_SLOTS];
    volatile LONG failed;
    double        qpf;
};

static SRWLOCK     g_lock = SRWLOCK_INIT;   // the helpers' list and their refs
static AsioHelper* g_helpers;
static HANDLE      g_job;                   // ends every helper with this process
static volatile LONG g_seq;

static void HelperFail(AsioHelper* h, const char* why) {
    if (InterlockedExchange(&h->failed, 1)) return;
    NpLog("ASIO driver %s: %s", h->driver, why);
}

static void PumpOut(AsioHelper* h, NpAsioStream* s, EmuAsioSlot* sl) {
    const ULONG r = (ULONG)sl->rpos;
    ULONG w = (ULONG)sl->wpos;
    ULONG fill = w - r, need;
    LARGE_INTEGER now;
    double backlog, elapsed;
    if (fill > EMU_ASIO_RING_FRAMES) fill = EMU_ASIO_RING_FRAMES;    // cannot be; never more
    if (fill >= s->target) return;
    need = s->target - fill;
    // What the driver holds and has not played: the ring, the half it was
    // just given, and what is left of the half it plays - measured from the
    // switch, so the servo sees inside a period (hub/emusbk_servo.h).
    QueryPerformanceCounter(&now);
    elapsed = (double)(now.QuadPart - h->shm->switch_qpc) / h->qpf * (double)h->rate;
    backlog = (double)fill + 2.0 * (double)h->shm->buffer_frames - elapsed;
    if (backlog < (double)fill) backlog = (double)fill;
    while (need > 0) {
        const unsigned chunk = need < PUMP_CHUNK ? need : PUMP_CHUNK;
        EmuNetRecvRead(s->recv, s->scratch, chunk, backlog, EmuNetNowNs());
        for (unsigned f = 0; f < chunk; f++) {
            LONG* fp = &sl->ring[((w + f) & EMU_ASIO_RING_MASK) * 2u];
            for (int c = 0; c < 2; c++) {
                // int32-magnitude doubles; the converter can ring a hair past
                // full scale.
                const double v = s->scratch[f * 2u + (unsigned)c];
                fp[c] = v >= 2147483647.0 ? 2147483647L
                      : v <= -2147483648.0 ? (LONG)(-2147483647L - 1) : (LONG)v;
            }
        }
        w += chunk;
        InterlockedExchange(&sl->wpos, (LONG)w);     // a full barrier after the samples
        backlog += (double)chunk;
        need -= chunk;
    }
}

static void PumpIn(NpAsioStream* s, EmuAsioSlot* sl) {
    ULONG r = (ULONG)sl->rpos;
    const ULONG w = (ULONG)sl->wpos;
    ULONG avail = w - r;
    if (avail > EMU_ASIO_RING_FRAMES) {
        // Lapped (cannot be: the helper drops what has no room): start over.
        InterlockedExchange(&sl->rpos, (LONG)w);
        return;
    }
    while (avail > 0) {
        const ULONG at = r & EMU_ASIO_RING_MASK;
        const ULONG run = avail < EMU_ASIO_RING_FRAMES - at ? avail : EMU_ASIO_RING_FRAMES - at;
        s->sink(s->user, (const EmuNetI32*)&sl->ring[at * 2u], (unsigned)run);
        r += run;
        avail -= run;
    }
    InterlockedExchange(&sl->rpos, (LONG)r);
}

static DWORD WINAPI Pump(LPVOID arg) {
    AsioHelper* h = (AsioHelper*)arg;
    HANDLE waits[3];
    LONG last = h->shm->switches;
    ULONGLONG last_ms = GetTickCount64();
    DWORD task = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    waits[0] = h->pump_stop;
    waits[1] = h->tick;
    waits[2] = h->proc;
    for (;;) {
        const DWORD w = WaitForMultipleObjects(3, waits, FALSE, 100);
        LONG sw;
        ULONGLONG now;
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_OBJECT_0 + 2) {
            HelperFail(h, h->shm->state == EMU_ASIO_ST_FAILED && h->shm->error[0]
                          ? h->shm->error : "the helper process ended");
            break;
        }
        if (h->shm->state == EMU_ASIO_ST_FAILED) {
            HelperFail(h, h->shm->error[0] ? h->shm->error : "the driver failed");
            break;
        }
        sw  = h->shm->switches;
        now = GetTickCount64();
        if (sw != last) {
            last    = sw;
            last_ms = now;
        } else if (now - last_ms > HELPER_STALL_MS) {
            // Hung inside the driver: ended here, so the driver is free for
            // the session's next open.
            HelperFail(h, "the driver stopped calling back; its helper was ended");
            TerminateProcess(h->proc, 1);
            break;
        }
        AcquireSRWLockShared(&h->lock);
        for (int k = 0; k < EMU_ASIO_MAX_SLOTS; k++) {
            NpAsioStream* s = h->streams[k];
            if (!s) continue;
            if (s->is_input) PumpIn(s, &h->shm->slot[k]);
            else             PumpOut(h, s, &h->shm->slot[k]);
        }
        ReleaseSRWLockShared(&h->lock);
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}

// End a helper no stream uses; under g_lock, unlinked by the caller.
static void HelperStop(AsioHelper* h) {
    if (h->pump) {
        SetEvent(h->pump_stop);
        if (WaitForSingleObject(h->pump, 5000) != WAIT_OBJECT_0) {
            // Cannot be (it waits on nothing but its events); if it is, it
            // still reads the mapping: leaked with it, never freed under it.
            NpLog("ASIO driver %s: pump thread did not stop; leaking it", h->driver);
            return;
        }
        CloseHandle(h->pump);
    }
    if (h->shm) InterlockedExchange(&h->shm->quit, 1);
    if (h->cmd) SetEvent(h->cmd);
    if (h->proc) {
        if (WaitForSingleObject(h->proc, HELPER_QUIT_MS) != WAIT_OBJECT_0) {
            NpLog("ASIO driver %s: helper did not end; killing it", h->driver);
            TerminateProcess(h->proc, 1);
            WaitForSingleObject(h->proc, 2000);
        }
        CloseHandle(h->proc);
    }
    if (h->shm) UnmapViewOfFile(h->shm);
    if (h->map) CloseHandle(h->map);
    if (h->tick) CloseHandle(h->tick);
    if (h->cmd) CloseHandle(h->cmd);
    if (h->pump_stop) CloseHandle(h->pump_stop);
    free(h);
}

// Start a helper on `driver` at `rate` and wait until it streams. Under g_lock.
static AsioHelper* HelperStart(const char* driver, LONG rate, char* err, int errcap) {
    wchar_t exe[MAX_PATH], name[96], ev[128], cmd[MAX_PATH + 160];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    LARGE_INTEGER qf;
    ULONGLONG deadline;
    AsioHelper* h = (AsioHelper*)calloc(1, sizeof(*h));
    if (!h) { EmuNetStrCopy(err, errcap, "out of memory"); return NULL; }
    InitializeSRWLock(&h->lock);
    strncpy_s(h->driver, sizeof(h->driver), driver, _TRUNCATE);
    h->rate = rate;
    QueryPerformanceFrequency(&qf);
    h->qpf = (double)qf.QuadPart;
    if (!HelperPath(exe, MAX_PATH) || GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        EmuNetStrCopy(err, errcap, "the ASIO helper (emusbk_asiohelper.exe) is not installed");
        free(h);
        return NULL;
    }
    _snwprintf_s(name, _countof(name), _TRUNCATE, L"Local\\emusbk_asio_%lu_%ld",
                 GetCurrentProcessId(), InterlockedIncrement(&g_seq));
    h->map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                (DWORD)sizeof(EmuAsioShm), name);
    if (h->map) h->shm = (EmuAsioShm*)MapViewOfFile(h->map, FILE_MAP_ALL_ACCESS, 0, 0,
                                                     sizeof(EmuAsioShm));
    _snwprintf_s(ev, _countof(ev), _TRUNCATE, L"%s%s", name, EMU_ASIO_TICK_SUFFIX);
    h->tick = CreateEventW(NULL, FALSE, FALSE, ev);
    _snwprintf_s(ev, _countof(ev), _TRUNCATE, L"%s%s", name, EMU_ASIO_CMD_SUFFIX);
    h->cmd       = CreateEventW(NULL, FALSE, FALSE, ev);
    h->pump_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!h->shm || !h->tick || !h->cmd || !h->pump_stop) {
        EmuNetStrCopy(err, errcap, "out of resources");
        HelperStop(h);
        return NULL;
    }
    // Fresh pages are zero: only the client's fields need writing.
    h->shm->magic      = EMU_ASIO_SHM_MAGIC;
    h->shm->version    = EMU_ASIO_SHM_VERSION;
    h->shm->size       = (ULONG)sizeof(EmuAsioShm);
    strncpy_s(h->shm->driver, sizeof(h->shm->driver), driver, _TRUNCATE);
    h->shm->rate       = rate;
    h->shm->parent_pid = GetCurrentProcessId();

    // Ended with this process whatever happens to it (the helper also
    // watches for that itself, should the job not take it).
    if (!g_job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        g_job = CreateJobObjectW(NULL, NULL);
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (g_job) SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\" --serve %s", exe, name);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        NULL, NULL, &si, &pi)) {
        _snprintf_s(err, errcap, _TRUNCATE, "the ASIO helper would not start (%lu)", GetLastError());
        HelperStop(h);
        return NULL;
    }
    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    h->proc = pi.hProcess;
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    deadline = GetTickCount64() + HELPER_START_MS;
    for (;;) {
        const LONG st = h->shm->state;
        if (st == EMU_ASIO_ST_RUNNING) break;
        if (st == EMU_ASIO_ST_FAILED || WaitForSingleObject(h->proc, 20) == WAIT_OBJECT_0) {
            MemoryBarrier();
            EmuNetStrCopy(err, errcap, h->shm->error[0] ? h->shm->error : "the ASIO helper ended");
            HelperStop(h);
            return NULL;
        }
        if (GetTickCount64() > deadline) {
            EmuNetStrCopy(err, errcap, "the driver did not start within 15 s");
            TerminateProcess(h->proc, 1);
            HelperStop(h);
            return NULL;
        }
    }
    MemoryBarrier();
    h->pump = CreateThread(NULL, 0, Pump, h, 0, NULL);
    if (!h->pump) {
        EmuNetStrCopy(err, errcap, "out of resources");
        HelperStop(h);
        return NULL;
    }
    NpLog("ASIO driver %s: running at %ld Hz, %ld frames a buffer, %ld in / %ld out",
          h->driver, rate, h->shm->buffer_frames, h->shm->n_in, h->shm->n_out);
    return h;
}

// "asio:<driver>|<n>" into the driver and the pair's first channel, 0-based.
static int ParseId(const char* id, char* driver, size_t cap, long* ch) {
    const char* d = id + sizeof(EMU_ASIO_ID_PREFIX) - 1;
    const char* bar = strrchr(d, '|');
    char* end = NULL;
    long n;
    if (!bar || bar == d || (size_t)(bar - d) >= cap) return 0;
    n = strtol(bar + 1, &end, 10);
    if (!end || *end || n < 1) return 0;
    memcpy(driver, d, (size_t)(bar - d));
    driver[bar - d] = '\0';
    *ch = n - 1;
    return 1;
}

static NpAsioStream* StreamOpen(const char* id, EmuNetU32 rate, int is_input, EmuNetRecv* recv,
                                NpCapSink sink, void* user, NpOpened* opened,
                                char* err, int errcap) {
    char driver[EMU_ASIO_DRIVER_MAX];
    long ch = 0, n_ch;
    AsioHelper* h;
    NpAsioStream* s = NULL;
    EmuAsioSlot* sl;
    int k, fresh = 0;
    if (!NpAsioIsId(id) || !ParseId(id, driver, sizeof(driver), &ch)) {
        EmuNetStrCopy(err, errcap, "not an ASIO channel pair");
        return NULL;
    }
    AcquireSRWLockExclusive(&g_lock);
    // A helper that failed stays listed until its streams close; never reused.
    for (h = g_helpers; h; h = h->next) {
        if (!h->failed && strcmp(h->driver, driver) == 0) break;
    }
    if (h && h->rate != (LONG)rate) {
        _snprintf_s(err, errcap, _TRUNCATE, "%s runs at %ld Hz for another Vaux", driver, h->rate);
        ReleaseSRWLockExclusive(&g_lock);
        return NULL;
    }
    if (!h) {
        // Under g_lock, up to its 15 s, on purpose (audit 3 A2, kept): a
        // second opener of the same driver must find this helper, not start
        // a second one. A driver that hangs on load delays the other ASIO
        // Vauxes' opens and closes that long; a hub agent held up so misses
        // its join and is leaked, and gets its name back once it ends
        // (hub/emusbk_hub_vaux.cpp, HubVauxReapLeaked).
        h = HelperStart(driver, (LONG)rate, err, errcap);
        if (!h) {
            ReleaseSRWLockExclusive(&g_lock);
            return NULL;
        }
        h->next   = g_helpers;
        g_helpers = h;
        fresh     = 1;
    }
    n_ch = is_input ? h->shm->n_in : h->shm->n_out;
    if (ch >= n_ch) {
        _snprintf_s(err, errcap, _TRUNCATE, "%s has no %s channel %ld", driver,
                    is_input ? "input" : "output", ch + 1);
        goto refused;
    }
    // Two streams never share a channel of one direction.
    for (k = 0; k < EMU_ASIO_MAX_SLOTS; k++) {
        const NpAsioStream* o = h->streams[k];
        const long last = ch + 1 < n_ch ? ch + 1 : ch;
        if (o && o->is_input == is_input && o->ch <= last && ch <= o->last) {
            _snprintf_s(err, errcap, _TRUNCATE, "%s %s %ld is another Vaux's", driver,
                        is_input ? "input" : "output", (o->ch > ch ? o->ch : ch) + 1);
            goto refused;
        }
    }
    for (k = 0; k < EMU_ASIO_MAX_SLOTS; k++) {
        if (h->streams[k] || h->shm->slot[k].used) continue;
        // Closed, and no switch has ended since: its last pass may still run.
        if (h->closed[k] && h->shm->switches == h->closed_at[k]) continue;
        break;
    }
    if (k == EMU_ASIO_MAX_SLOTS) {
        _snprintf_s(err, errcap, _TRUNCATE, "%s has no room for another pair", driver);
        goto refused;
    }
    s = (NpAsioStream*)calloc(1, sizeof(*s));
    if (s && !is_input) s->scratch = (double*)malloc(PUMP_CHUNK * 2u * sizeof(double));
    if (!s || (!is_input && !s->scratch)) {
        EmuNetStrCopy(err, errcap, "out of memory");
        if (s) free(s);
        s = NULL;
        goto refused;
    }
    s->h        = h;
    s->slot     = k;
    s->is_input = is_input;
    s->ch       = ch;
    s->last     = ch + 1 < n_ch ? ch + 1 : ch;
    s->recv     = recv;
    s->sink     = sink;
    s->user     = user;
    {
        // An output's ring is held one buffer ahead of the switch that takes
        // it, and at least 4 ms more: the pump may wake late.
        const unsigned buf = (unsigned)h->shm->buffer_frames;
        const unsigned extra = (unsigned)rate / 250u;
        s->target = buf + (buf > extra ? buf : extra);
        if (s->target > EMU_ASIO_RING_FRAMES / 2u) s->target = EMU_ASIO_RING_FRAMES / 2u;
    }
    sl = &h->shm->slot[k];
    sl->is_input = is_input;
    sl->ch       = ch;
    sl->mono     = s->last == ch;
    sl->wpos     = 0;
    sl->rpos     = 0;
    sl->xruns    = 0;
    AcquireSRWLockExclusive(&h->lock);
    h->streams[k] = s;
    ReleaseSRWLockExclusive(&h->lock);
    InterlockedExchange(&sl->used, 1);      // a full barrier: the slot's fields first
    h->refs++;
    if (opened) {
        opened->device_rate   = rate;
        opened->device_frames = (EmuNetU32)h->shm->buffer_frames;
        opened->mode          = EMUNET_MODE_DRIVER;
        opened->format        = (unsigned)(is_input ? h->shm->in_format : h->shm->out_format);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return s;

refused:
    if (fresh && h->refs == 0) {
        g_helpers = h->next;
        HelperStop(h);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return NULL;
}

NpAsioStream* NpAsioOpen(const char* id, EmuNetU32 rate, EmuNetRecv* recv,
                         NpOpened* opened, char* err, int errcap) {
    if (!recv) { EmuNetStrCopy(err, errcap, "no receiver"); return NULL; }
    return StreamOpen(id, rate, 0, recv, NULL, NULL, opened, err, errcap);
}

NpAsioStream* NpAsioCaptureOpen(const char* id, EmuNetU32 rate, NpCapSink sink, void* user,
                                NpOpened* opened, char* err, int errcap) {
    if (!sink) { EmuNetStrCopy(err, errcap, "no sink"); return NULL; }
    return StreamOpen(id, rate, 1, NULL, sink, user, opened, err, errcap);
}

int NpAsioFailed(NpAsioStream* s) {
    return s && s->h->failed;
}

int NpAsioResetAsked(NpAsioStream* s) {
    // The mapping stays until the helper's last stream closes, so it is
    // still there for the stream asking.
    return s && s->h->failed && s->h->shm->reset != 0;
}

unsigned long NpAsioGlitches(NpAsioStream* s) {
    return s ? (unsigned long)s->h->shm->slot[s->slot].xruns : 0;
}

int NpAsioClose(NpAsioStream* s) {
    AsioHelper* h;
    if (!s) return 1;
    h = s->h;
    AcquireSRWLockExclusive(&g_lock);
    InterlockedExchange(&h->shm->slot[s->slot].used, 0);
    // After `used` is cleared (a full barrier): a pass that ends from here
    // on ticks past this count, and the next one sees the slot free.
    h->closed_at[s->slot] = h->shm->switches;
    h->closed[s->slot]    = 1;
    // Out of the pump's hands before it is freed: the pump holds the lock
    // shared for one pass and never while it waits.
    AcquireSRWLockExclusive(&h->lock);
    h->streams[s->slot] = NULL;
    ReleaseSRWLockExclusive(&h->lock);
    if (--h->refs == 0) {
        AsioHelper** pp = &g_helpers;
        while (*pp && *pp != h) pp = &(*pp)->next;
        if (*pp) *pp = h->next;
        HelperStop(h);
    }
    ReleaseSRWLockExclusive(&g_lock);
    free(s->scratch);
    free(s);
    return 1;
}

#endif // NP_LIST_ONLY
