// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_os.h - the one place the shared code touches the operating system.
//
// Everything the engine, the hub and the ring contract need from the OS
// goes through here: base types, atomics, the monotonic clock, threads,
// events, locks, named shared memory, sleep, the millisecond tick,
// real-time thread priority, and the process id. The USB transport is
// NOT here - that is emusbk_transport.h.
//
// Two kinds of thing live in this header, and the split is deliberate
// (docs/macos-plan.md):
//
//   1. SHIMMED: base types (LONG, LONGLONG, DWORD, ...), the Interlocked*
//      atomics, and QueryPerformanceCounter/Frequency. These map one to
//      one onto POSIX/mach, so the shared code keeps the Windows names
//      and the Mac side provides them. Nothing to convert.
//
//   2. WRAPPED: threads, events, locks, shared memory, sleep, tick,
//      priority. Windows HANDLEs are polymorphic and its waits have no
//      POSIX twin, so these get a small API of their own. On Windows the
//      implementation is inline below - the same calls, one function
//      deep, so behaviour is unchanged. On macOS it is
//      macos/os/emusbk_os_mac.c.
//
// Rules: no other shared file includes <windows.h>; no #ifdef _WIN32 in
// logic. If the shared code needs something new from the OS, it is
// added here, on both sides.

#ifndef EMUSBK_OS_H
#define EMUSBK_OS_H

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
// ---------------------------------------------------------------------
// Windows: the real thing, inline.
// ---------------------------------------------------------------------
#include <windows.h>
#include <mmsystem.h>     // timeBeginPeriod; link winmm (the hub already does)
#include <shlwapi.h>      // StrCmpLogicalW (EmuStrCmpNatural); link shlwapi
#include <stdio.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EMU_INLINE static __inline

// ---- threads --------------------------------------------------------
// Worker signature: EMU_THREAD_PROC(Name) { ...; return 0; }
typedef struct EmuThread { HANDLE h; } EmuThread;
#define EMU_THREAD_PROC(name) DWORD WINAPI name(LPVOID arg)
typedef DWORD (WINAPI *EmuThreadFn)(LPVOID);

EMU_INLINE int  EmuThreadStart(EmuThread* t, EmuThreadFn fn, void* arg) {
    t->h = CreateThread(NULL, 0, fn, arg, 0, NULL);
    return t->h != NULL;
}
EMU_INLINE int  EmuThreadValid(const EmuThread* t) { return t->h != NULL; }
// 1 = joined, 0 = still running after ms (the caller must then leak,
// never terminate: the thread may still be using what it was given).
EMU_INLINE int  EmuThreadJoin(EmuThread* t, unsigned ms) {
    return WaitForSingleObject(t->h, ms) == WAIT_OBJECT_0;
}
EMU_INLINE void EmuThreadClose(EmuThread* t) {
    if (t->h) { CloseHandle(t->h); t->h = NULL; }
}
// Raise the calling thread to real-time audio priority: TIME_CRITICAL
// plus the MMCSS "Pro Audio" class when avrt.dll is present (loaded
// dynamically so nothing links it; the engine did this already).
// Returns an opaque token for EmuThreadRealtimeRevert (NULL = no MMCSS,
// priority still raised).
typedef HANDLE (WINAPI *EmuPfnAvSet)(LPCWSTR, LPDWORD);
typedef BOOL   (WINAPI *EmuPfnAvRevert)(HANDLE);
// The priority raise alone (what EngineRun does before it knows whether
// it will run at all).
EMU_INLINE void EmuThreadSetTimeCritical(void) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
}
EMU_INLINE void* EmuThreadRealtime(void) {
    HMODULE av;
    EmuPfnAvSet set;
    DWORD idx = 0;
    HANDLE h;
    // The priority raise is part of the SAME call, deliberately: split in
    // two, a caller takes one and forgets the other (the bridge agent's
    // pumps did, 2026-08-24).
    EmuThreadSetTimeCritical();
    av = LoadLibraryW(L"avrt.dll");
    if (!av) return NULL;
    set = (EmuPfnAvSet)(void*)GetProcAddress(av, "AvSetMmThreadCharacteristicsW");
    if (!set) { FreeLibrary(av); return NULL; }
    h = set(L"Pro Audio", &idx);
    if (h == NULL || h == INVALID_HANDLE_VALUE) { FreeLibrary(av); return NULL; }
    // avrt.dll stays loaded for the lifetime of the task: the revert
    // needs it, and dropping the reference here could unload it.
    return (void*)h;
}
EMU_INLINE void EmuThreadRealtimeRevert(void* token) {
    HMODULE av;
    EmuPfnAvRevert rev;
    if (!token) return;
    av = GetModuleHandleW(L"avrt.dll");
    if (!av) return;
    rev = (EmuPfnAvRevert)(void*)GetProcAddress(av, "AvRevertMmThreadCharacteristics");
    if (rev) rev((HANDLE)token);
}

// ---- events ---------------------------------------------------------
// manual_reset=1: stays set until EmuEventReset. 0: one waiter consumes.
typedef struct EmuEvent { HANDLE h; } EmuEvent;

EMU_INLINE int  EmuEventCreate(EmuEvent* e, int manual_reset) {
    e->h = CreateEventW(NULL, manual_reset ? TRUE : FALSE, FALSE, NULL);
    return e->h != NULL;
}
// A NAMED event is visible to other processes on Windows (the virtual
// endpoint liveness protocol). On macOS everything is one process, so
// names are process-local there.
EMU_INLINE int  EmuEventCreateNamed(EmuEvent* e, int manual_reset, const char* name) {
    e->h = CreateEventA(NULL, manual_reset ? TRUE : FALSE, FALSE, name);
    return e->h != NULL;
}
EMU_INLINE int  EmuEventExists(const char* name) {
    HANDLE h = OpenEventA(SYNCHRONIZE, FALSE, name);
    if (!h) return 0;
    CloseHandle(h);
    return 1;
}
EMU_INLINE int  EmuEventValid(const EmuEvent* e) { return e->h != NULL; }
EMU_INLINE void EmuEventSet(EmuEvent* e)         { if (e->h) SetEvent(e->h); }
EMU_INLINE void EmuEventReset(EmuEvent* e)       { if (e->h) ResetEvent(e->h); }
// 1 = signalled, 0 = timed out.
EMU_INLINE int  EmuEventWait(EmuEvent* e, unsigned ms) {
    return WaitForSingleObject(e->h, ms) == WAIT_OBJECT_0;
}
EMU_INLINE int  EmuEventIsSet(EmuEvent* e) { return EmuEventWait(e, 0); }
// Index of the first signalled event, or -1 on timeout / error.
EMU_INLINE int  EmuEventWaitAny(EmuEvent* const* evs, unsigned n, unsigned ms) {
    HANDLE hs[8];
    unsigned i;
    if (n > 8) n = 8;
    for (i = 0; i < n; i++) hs[i] = evs[i]->h;
    {
        DWORD rc = WaitForMultipleObjects(n, hs, FALSE, ms);
        if (rc >= WAIT_OBJECT_0 && rc < WAIT_OBJECT_0 + n) return (int)(rc - WAIT_OBJECT_0);
    }
    return -1;
}
EMU_INLINE void EmuEventClose(EmuEvent* e) {
    if (e->h) { CloseHandle(e->h); e->h = NULL; }
}

// ---- locks ----------------------------------------------------------
typedef struct EmuLock { CRITICAL_SECTION cs; } EmuLock;
EMU_INLINE void EmuLockInit(EmuLock* l)   { InitializeCriticalSection(&l->cs); }
EMU_INLINE void EmuLockEnter(EmuLock* l)  { EnterCriticalSection(&l->cs); }
// 1 = entered (Leave it as usual), 0 = another thread holds it. Never waits.
EMU_INLINE int  EmuLockTryEnter(EmuLock* l) { return TryEnterCriticalSection(&l->cs) != 0; }
EMU_INLINE void EmuLockLeave(EmuLock* l)  { LeaveCriticalSection(&l->cs); }
EMU_INLINE void EmuLockDelete(EmuLock* l) { DeleteCriticalSection(&l->cs); }

// Run-once initialisation with a static initializer (INIT_ONCE /
// pthread_once): for locks that must exist before any caller can race.
typedef struct EmuOnce { INIT_ONCE o; } EmuOnce;
#define EMU_ONCE_INIT { INIT_ONCE_STATIC_INIT }
typedef void (*EmuOnceFn)(void);
EMU_INLINE BOOL CALLBACK EmuOnceTrampoline_(PINIT_ONCE o, PVOID fn, PVOID* ctx) {
    (void)o; (void)ctx;
    ((EmuOnceFn)fn)();
    return TRUE;
}
EMU_INLINE void EmuOnceRun(EmuOnce* once, EmuOnceFn fn) {
    InitOnceExecuteOnce(&once->o, EmuOnceTrampoline_, (PVOID)fn, NULL);
}

// A reader/writer lock with a STATIC initializer (no init ordering
// problem: valid from load). Windows SRWLOCK, POSIX rwlock.
typedef struct EmuRwLock { SRWLOCK l; } EmuRwLock;
#define EMU_RWLOCK_INIT { SRWLOCK_INIT }
EMU_INLINE void EmuRwLockEnterShared(EmuRwLock* l)    { AcquireSRWLockShared(&l->l); }
EMU_INLINE void EmuRwLockLeaveShared(EmuRwLock* l)    { ReleaseSRWLockShared(&l->l); }
EMU_INLINE void EmuRwLockEnterExclusive(EmuRwLock* l) { AcquireSRWLockExclusive(&l->l); }
EMU_INLINE void EmuRwLockLeaveExclusive(EmuRwLock* l) { ReleaseSRWLockExclusive(&l->l); }

// ---- named shared memory --------------------------------------------
// One object = one mapping handle plus (at most) one view. Close unmaps.
typedef struct EmuShm {
    HANDLE h;
    void*  view;
    size_t bytes;
} EmuShm;

// Create (or open, if it exists) a pagefile-backed mapping of `bytes`.
// *existed = 1 when another process had already created it.
EMU_INLINE int EmuShmCreate(EmuShm* s, const char* name, size_t bytes, int* existed) {
    s->view = NULL; s->bytes = 0;
    s->h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                              0, (DWORD)bytes, name);
    if (existed) *existed = (s->h && GetLastError() == ERROR_ALREADY_EXISTS);
    return s->h != NULL;
}
// Same, wide name (the strip block's name is a wide literal shared
// with the panel).
EMU_INLINE int EmuShmCreateW(EmuShm* s, const wchar_t* name, size_t bytes, int* existed) {
    s->view = NULL; s->bytes = 0;
    s->h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                              0, (DWORD)bytes, name);
    if (existed) *existed = (s->h && GetLastError() == ERROR_ALREADY_EXISTS);
    return s->h != NULL;
}
EMU_INLINE int EmuShmOpen(EmuShm* s, const char* name, int writable) {
    s->view = NULL; s->bytes = 0;
    s->h = OpenFileMappingA(writable ? FILE_MAP_ALL_ACCESS : FILE_MAP_READ, FALSE, name);
    return s->h != NULL;
}
EMU_INLINE int EmuShmValid(const EmuShm* s) { return s->h != NULL; }
// Map the first `bytes` of the object (0 = the whole object).
EMU_INLINE void* EmuShmMap(EmuShm* s, size_t bytes, int writable) {
    if (!s->h) return NULL;
    s->view = MapViewOfFile(s->h, writable ? FILE_MAP_ALL_ACCESS : FILE_MAP_READ,
                            0, 0, bytes);
    s->bytes = s->view ? bytes : 0;
    return s->view;
}
EMU_INLINE void EmuShmUnmap(EmuShm* s) {
    if (s->view) { UnmapViewOfFile(s->view); s->view = NULL; s->bytes = 0; }
}
EMU_INLINE void EmuShmClose(EmuShm* s) {
    EmuShmUnmap(s);
    if (s->h) { CloseHandle(s->h); s->h = NULL; }
}
// Two objects opened from the same handle (a value copy) - identity,
// for lists that carry EmuShm by value.
EMU_INLINE int EmuShmSame(const EmuShm* a, const EmuShm* b) { return a->h == b->h; }

// ---- machine-wide singleton -----------------------------------------
// Existence of the named object is the claim; it dies with the holder.
typedef struct EmuSingleton { HANDLE h; } EmuSingleton;
// 1 = acquired, 0 = another process holds it, -1 = error.
EMU_INLINE int EmuSingletonAcquire(EmuSingleton* s, const wchar_t* name) {
    s->h = CreateMutexW(NULL, TRUE, name);
    if (!s->h) return -1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(s->h); s->h = NULL; return 0; }
    return 1;
}
EMU_INLINE void EmuSingletonRelease(EmuSingleton* s) {
    if (s->h) { CloseHandle(s->h); s->h = NULL; }
}

// ---- time -----------------------------------------------------------
EMU_INLINE void               EmuSleepMs(unsigned ms) { Sleep(ms); }
EMU_INLINE unsigned long long EmuTickMs(void)         { return GetTickCount64(); }
// Ask for 1 ms scheduler granularity while a real-time loop runs.
// Paired; the engine deliberately does NOT use it (see EngineRun).
EMU_INLINE void EmuTimerResolutionBegin(void) { timeBeginPeriod(1); }
EMU_INLINE void EmuTimerResolutionEnd(void)   { timeEndPeriod(1); }

// A TIMED WAIT WINDOWS CANNOT COARSEN.
//
// EmuEventWait's timeout wakes on the scheduler's tick, and the 1 ms tick
// EmuTimerResolutionBegin asks for is not guaranteed: since Windows 11 the
// request is ignored for a process whose window is covered, minimized or
// otherwise not visible (timeBeginPeriod, Remarks). Measured 2026-09-15 on
// the hub pacer inside the panel: the moment a maximized window covered
// the panel, its 5.8 ms waits became one wake per 15.9 ms tick and the
// MixerOut ring ran at 0.365x real time - both sinks starving together,
// with the CPU idle. A high-resolution waitable timer is not subject to
// that: in the same process, in the same seconds, one held 1.6 ms.
//
// Open one per thread that paces itself, and wait through it instead of
// on a timeout. The contract is EmuEventWait's - 1 = the event, 0 = the
// time elapsed - and anything unusable (no high-resolution timer before
// Windows 10 1803, a closed timer, an invalid event, a zero wait) falls
// back to exactly EmuEventWait, so it can never be worse than today.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
typedef struct EmuPreciseTimer { HANDLE h; } EmuPreciseTimer;
EMU_INLINE int EmuPreciseTimerOpen(EmuPreciseTimer* t) {
    t->h = CreateWaitableTimerExW(NULL, NULL,
                                  CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                  TIMER_ALL_ACCESS);
    return t->h != NULL;
}
EMU_INLINE void EmuPreciseTimerClose(EmuPreciseTimer* t) {
    if (t->h) { CloseHandle(t->h); t->h = NULL; }
}
EMU_INLINE int EmuEventWaitPrecise(EmuEvent* e, EmuPreciseTimer* t, unsigned ms) {
    LARGE_INTEGER due;
    HANDLE hs[2];
    if (ms == 0 || !t || !t->h || !e->h) return EmuEventWait(e, ms);
    // Relative, in 100 ns units. SetWaitableTimer also clears a previous
    // expiry, so a timer that fired last round cannot end this wait early.
    due.QuadPart = -((LONGLONG)ms * 10000);
    if (!SetWaitableTimer(t->h, &due, 0, NULL, NULL, FALSE)) {
        return EmuEventWait(e, ms);
    }
    hs[0] = e->h;       // first: a stop wins over an expiry that coincides
    hs[1] = t->h;
    return WaitForMultipleObjects(2, hs, FALSE, INFINITE) == WAIT_OBJECT_0;
}

// ---- process --------------------------------------------------------
EMU_INLINE unsigned EmuProcessId(void) { return (unsigned)GetCurrentProcessId(); }
// Does a process with this id run? One we may not ask about does.
EMU_INLINE int EmuProcessAlive(unsigned pid) {
    DWORD  code = 0;
    int    alive;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() != ERROR_INVALID_PARAMETER;   // = no such process
    alive = !GetExitCodeProcess(h, &code) || code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}
// Length of the variable's value copied into buf (0 = unset or too long).
EMU_INLINE unsigned EmuGetEnv(const char* name, char* buf, unsigned cap) {
    DWORD n = GetEnvironmentVariableA(name, buf, cap);
    return (n > 0 && n < cap) ? (unsigned)n : 0u;
}
// The debugger / dbgcap channel (OutputDebugString).
EMU_INLINE void EmuDebugOut(const char* s) { OutputDebugStringA(s); }
#define EMU_THREAD_LOCAL __declspec(thread)

// ---- strings and files ---------------------------------------------
// Natural-order compare: embedded digit runs compare numerically, so
// Vasio2 precedes Vasio10. The SAME comparer the panel's lists use.
EMU_INLINE int EmuStrCmpNatural(const wchar_t* a, const wchar_t* b) {
    return StrCmpLogicalW(a, b);
}
// ASCII to wide (device family names). Always terminates.
EMU_INLINE void EmuAsciiToWide(const char* s, wchar_t* out, size_t cch) {
    size_t i = 0;
    if (!cch) return;
    while (s && s[i] && i + 1 < cch) { out[i] = (wchar_t)(unsigned char)s[i]; i++; }
    out[i] = L'\0';
}
// Wide to ASCII (a stored name back into a family name); anything
// outside ASCII becomes '?'. Always terminates.
EMU_INLINE void EmuWideToAscii(const wchar_t* s, char* out, size_t cch) {
    size_t i = 0;
    if (!cch) return;
    while (s && s[i] && i + 1 < cch) { out[i] = (s[i] < 0x80) ? (char)s[i] : '?'; i++; }
    out[i] = '\0';
}
// UTF-8 both ways (preset files). Bytes / characters written, not
// counting the terminator; 0 on failure with out[0] = 0.
EMU_INLINE int EmuWideToUtf8(const wchar_t* s, char* out, size_t cb) {
    if (!out || !cb) return 0;
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, out, (int)cb, NULL, NULL);
    if (n <= 0) { out[0] = 0; return 0; }
    return n - 1;
}
EMU_INLINE int EmuUtf8ToWide(const char* s, wchar_t* out, size_t cch) {
    if (!out || !cch) return 0;
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)cch);
    if (n <= 0) { out[0] = 0; return 0; }
    return n - 1;
}
// A file by wide path, C stdio semantics ("wb", "rb", ...).
EMU_INLINE FILE* EmuFileOpenW(const wchar_t* path, const wchar_t* mode) {
    FILE* f = NULL;
    return (_wfopen_s(&f, path, mode) == 0) ? f : NULL;
}
EMU_INLINE int EmuFileSeek(FILE* f, LONGLONG offset) { return _fseeki64(f, offset, SEEK_SET); }
// Does a file (or directory) exist at this path.
EMU_INLINE int EmuFileExistsW(const wchar_t* path) {
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

#ifdef __cplusplus
}
#endif

// ---- debug narration (both platforms) ---------------------------------
// Compiled to nothing unless EMU_DEBUG is defined, so a prod build pays
// nothing for the arguments either. EMU_DBG for a literal, EMU_DBG_PRINTF
// for a format; both land on the debugger channel (dbgcap on Windows).
#ifdef EMU_DEBUG
  #define EMU_DBG(s)              EmuDebugOut(s)
  #define EMU_DBG_PRINTF(fmt, ...) do { \
      char _dbg[320]; \
      snprintf(_dbg, sizeof(_dbg), fmt, ##__VA_ARGS__); \
      EmuDebugOut(_dbg); \
  } while (0)
#else
  #define EMU_DBG(s)               ((void)0)
  #define EMU_DBG_PRINTF(fmt, ...) ((void)0)
#endif

#else  /* !_WIN32 */
// ---------------------------------------------------------------------
// macOS (and any POSIX): shims for the Windows names the shared code
// keeps, declarations for the wrapped API. Implemented in
// macos/os/emusbk_os_mac.c. Written on Windows, first compiled on the
// Mac - expect fixes there.
// ---------------------------------------------------------------------
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <errno.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EMU_INLINE static inline

// ---- base types (shim) ----------------------------------------------
typedef int32_t            LONG;
typedef uint32_t           ULONG;
typedef int64_t            LONGLONG;
typedef uint64_t           ULONGLONG;
typedef int64_t            LONG64;
typedef uint32_t           DWORD;
typedef uint32_t           UINT;
typedef uint16_t           USHORT;
typedef uint16_t           WORD;
typedef uint8_t            UCHAR;
typedef uint8_t            BYTE;
typedef int                BOOL;
typedef int                INT;
typedef int32_t            INT32;
typedef void*              HANDLE;   // opaque token in the shared API (EmusbkAudioThreadJoin)
typedef void*              PVOID;
// Windows' own layout: the anonymous LowPart/HighPart AND the named .u.
typedef union LARGE_INTEGER {
    struct { DWORD LowPart; LONG HighPart; };
    struct { DWORD LowPart; LONG HighPart; } u;
    LONGLONG QuadPart;
} LARGE_INTEGER;
#ifndef TRUE
#define TRUE  1
#define FALSE 0
#endif
#define __inline inline
#define WINAPI
#define __cdecl

// ---- atomics (shim) -------------------------------------------------
EMU_INLINE LONG InterlockedExchange(volatile LONG* p, LONG v)      { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
EMU_INLINE LONG InterlockedCompareExchange(volatile LONG* p, LONG v, LONG cmp) {
    LONG expected = cmp;
    __atomic_compare_exchange_n(p, &expected, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
EMU_INLINE LONG InterlockedIncrement(volatile LONG* p)             { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
EMU_INLINE LONG InterlockedDecrement(volatile LONG* p)             { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
EMU_INLINE LONG InterlockedExchangeAdd(volatile LONG* p, LONG v)   { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
EMU_INLINE LONG InterlockedAdd(volatile LONG* p, LONG v)           { return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST); }
EMU_INLINE LONGLONG InterlockedExchange64(volatile LONGLONG* p, LONGLONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
EMU_INLINE LONGLONG InterlockedCompareExchange64(volatile LONGLONG* p, LONGLONG v, LONGLONG cmp) {
    LONGLONG expected = cmp;
    __atomic_compare_exchange_n(p, &expected, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
EMU_INLINE LONGLONG InterlockedExchangeAdd64(volatile LONGLONG* p, LONGLONG v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }

// ---- secure-CRT shims (shim) -----------------------------------------
// The shared code uses the MSVC *_s string functions with _TRUNCATE,
// which truncate rather than abort (feedback: the *_s functions ABORT on
// overflow unless _TRUNCATE is passed - the code passes it everywhere).
// These provide the same truncating behaviour on the Mac.
#define _TRUNCATE ((size_t)-1)
#define _countof(a) (sizeof(a) / sizeof((a)[0]))
EMU_INLINE int wcsncpy_s(wchar_t* d, size_t cch, const wchar_t* s, size_t n) {
    size_t i = 0;
    (void)n;
    if (!cch) return 1;
    while (s && s[i] && i + 1 < cch) { d[i] = s[i]; i++; }
    d[i] = 0;
    return 0;
}
EMU_INLINE int wcsncat_s(wchar_t* d, size_t cch, const wchar_t* s, size_t n) {
    size_t len = wcslen(d);
    (void)n;
    if (len + 1 >= cch) return 1;
    return wcsncpy_s(d + len, cch - len, s, _TRUNCATE);
}
EMU_INLINE int _snwprintf_s(wchar_t* d, size_t cch, size_t n, const wchar_t* fmt, ...) {
    va_list ap; int r;
    (void)n;
    va_start(ap, fmt); r = vswprintf(d, cch, fmt, ap); va_end(ap);
    if (r < 0 && cch) d[cch - 1] = 0;
    return r;
}
#define swprintf_s(d, cch, ...) swprintf((d), (cch), __VA_ARGS__)
EMU_INLINE int _wcsicmp(const wchar_t* a, const wchar_t* b) {
    while (*a && *b) {
        wchar_t ca = (*a >= L'A' && *a <= L'Z') ? *a + 32 : *a;
        wchar_t cb = (*b >= L'A' && *b <= L'Z') ? *b + 32 : *b;
        if (ca != cb) return (int)ca - (int)cb;
        a++; b++;
    }
    return (int)*a - (int)*b;
}
EMU_INLINE int _wcsnicmp(const wchar_t* a, const wchar_t* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        wchar_t ca = (a[i] >= L'A' && a[i] <= L'Z') ? a[i] + 32 : a[i];
        wchar_t cb = (b[i] >= L'A' && b[i] <= L'Z') ? b[i] + 32 : b[i];
        if (ca != cb) return (int)ca - (int)cb;
        if (!ca) return 0;
    }
    return 0;
}
EMU_INLINE int _stricmp(const char* a, const char* b) {
    while (*a && *b) {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
EMU_INLINE int _wtoi(const wchar_t* s) { return (int)wcstol(s, NULL, 10); }
// wcstok_s: the save pointer is the third argument on both sides.
EMU_INLINE wchar_t* wcstok_s(wchar_t* s, const wchar_t* delim, wchar_t** ctx) {
    return wcstok(s, delim, ctx);
}
// swscanf_s: the model only scans %d, which takes no size argument.
#define swscanf_s swscanf
#define wcscpy_s(d, cch, s) wcsncpy_s((d), (cch), (s), _TRUNCATE)
// fopen_s: 0 on success, errno otherwise; *f NULL on failure, as on Windows.
EMU_INLINE int fopen_s(FILE** f, const char* path, const char* mode) {
    *f = fopen(path, mode);
    return *f ? 0 : errno;
}
#define MemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
// Calling-convention words the shared prototypes carry; meaningless here.
#define __cdecl
#define WINAPI
typedef wchar_t WCHAR;
typedef const wchar_t* LPCWSTR;

// ---- clock (shim) ---------------------------------------------------
// The platform's monotonic clock in nanoseconds (mach_absolute_time on
// the Mac, CLOCK_MONOTONIC on Linux); the shared POSIX file reports it
// through QPC with a fixed 1 GHz frequency. Same contract as QPC:
// monotonic, one frequency for the process lifetime.
unsigned long long EmuOsNowNs(void);
int QueryPerformanceCounter(LARGE_INTEGER* out);
int QueryPerformanceFrequency(LARGE_INTEGER* out);

// ---- threads --------------------------------------------------------
typedef struct EmuThread { void* impl; } EmuThread;
#define EMU_THREAD_PROC(name) void* name(void* arg)
typedef void* (*EmuThreadFn)(void*);
int   EmuThreadStart(EmuThread* t, EmuThreadFn fn, void* arg);
int   EmuThreadValid(const EmuThread* t);
int   EmuThreadJoin(EmuThread* t, unsigned ms);
void  EmuThreadClose(EmuThread* t);
void  EmuThreadSetTimeCritical(void);
void* EmuThreadRealtime(void);
void  EmuThreadRealtimeRevert(void* token);

// ---- events ---------------------------------------------------------
typedef struct EmuEvent { void* impl; } EmuEvent;
int   EmuEventCreate(EmuEvent* e, int manual_reset);
int   EmuEventCreateNamed(EmuEvent* e, int manual_reset, const char* name);
int   EmuEventExists(const char* name);
int   EmuEventValid(const EmuEvent* e);
void  EmuEventSet(EmuEvent* e);
void  EmuEventReset(EmuEvent* e);
int   EmuEventWait(EmuEvent* e, unsigned ms);
int   EmuEventIsSet(EmuEvent* e);
int   EmuEventWaitAny(EmuEvent* const* evs, unsigned n, unsigned ms);
void  EmuEventClose(EmuEvent* e);

// ---- locks ----------------------------------------------------------
typedef struct EmuLock { pthread_mutex_t m; } EmuLock;
void  EmuLockInit(EmuLock* l);
void  EmuLockEnter(EmuLock* l);
int   EmuLockTryEnter(EmuLock* l);
void  EmuLockLeave(EmuLock* l);
void  EmuLockDelete(EmuLock* l);

typedef struct EmuOnce { pthread_once_t o; } EmuOnce;
#define EMU_ONCE_INIT { PTHREAD_ONCE_INIT }
typedef void (*EmuOnceFn)(void);
void  EmuOnceRun(EmuOnce* once, EmuOnceFn fn);

typedef struct EmuRwLock { pthread_rwlock_t l; } EmuRwLock;
#define EMU_RWLOCK_INIT { PTHREAD_RWLOCK_INITIALIZER }
void  EmuRwLockEnterShared(EmuRwLock* l);
void  EmuRwLockLeaveShared(EmuRwLock* l);
void  EmuRwLockEnterExclusive(EmuRwLock* l);
void  EmuRwLockLeaveExclusive(EmuRwLock* l);

// ---- named shared memory --------------------------------------------
typedef struct EmuShm {
    int    fdp;      // fd + 1: a zero-initialised struct is INVALID, like a NULL HANDLE
    void*  view;
    size_t bytes;
    int    owner;    // this handle created the segment: its close unlinks the name
    char   name[64];
} EmuShm;
int   EmuShmCreate(EmuShm* s, const char* name, size_t bytes, int* existed);
int   EmuShmCreateW(EmuShm* s, const wchar_t* name, size_t bytes, int* existed);
int   EmuShmOpen(EmuShm* s, const char* name, int writable);
int   EmuShmValid(const EmuShm* s);
void* EmuShmMap(EmuShm* s, size_t bytes, int writable);
void  EmuShmUnmap(EmuShm* s);
void  EmuShmClose(EmuShm* s);
int   EmuShmSame(const EmuShm* a, const EmuShm* b);

// ---- machine-wide singleton -----------------------------------------
typedef struct EmuSingleton { int fdp; } EmuSingleton;   // fd + 1, see EmuShm
int   EmuSingletonAcquire(EmuSingleton* s, const wchar_t* name);
void  EmuSingletonRelease(EmuSingleton* s);

// ---- time -----------------------------------------------------------
void               EmuSleepMs(unsigned ms);
unsigned long long EmuTickMs(void);
void               EmuTimerResolutionBegin(void);
void               EmuTimerResolutionEnd(void);
// A timed wait Windows cannot coarsen - see the Windows side. POSIX timed
// waits are not throttled for a hidden window, so here it is exactly
// EmuEventWait and the timer holds nothing.
typedef struct EmuPreciseTimer { int unused; } EmuPreciseTimer;
int                EmuPreciseTimerOpen(EmuPreciseTimer* t);
void               EmuPreciseTimerClose(EmuPreciseTimer* t);
int                EmuEventWaitPrecise(EmuEvent* e, EmuPreciseTimer* t, unsigned ms);

// ---- process --------------------------------------------------------
unsigned EmuProcessId(void);
int      EmuProcessAlive(unsigned pid);   // see the Windows side
unsigned EmuGetEnv(const char* name, char* buf, unsigned cap);
void     EmuDebugOut(const char* s);
#define EMU_THREAD_LOCAL __thread

// ---- strings and files ---------------------------------------------
int   EmuStrCmpNatural(const wchar_t* a, const wchar_t* b);
EMU_INLINE void EmuAsciiToWide(const char* s, wchar_t* out, size_t cch) {
    size_t i = 0;
    if (!cch) return;
    while (s && s[i] && i + 1 < cch) { out[i] = (wchar_t)(unsigned char)s[i]; i++; }
    out[i] = L'\0';
}
// Wide to ASCII (a stored name back into a family name); anything
// outside ASCII becomes '?'. Always terminates.
EMU_INLINE void EmuWideToAscii(const wchar_t* s, char* out, size_t cch) {
    size_t i = 0;
    if (!cch) return;
    while (s && s[i] && i + 1 < cch) { out[i] = (s[i] < 0x80) ? (char)s[i] : '?'; i++; }
    out[i] = '\0';
}
// UTF-8 both ways (preset files); wchar_t is UTF-32 here. Bytes /
// characters written, not counting the terminator; 0 on failure.
int   EmuWideToUtf8(const wchar_t* s, char* out, size_t cb);
int   EmuUtf8ToWide(const char* s, wchar_t* out, size_t cch);
FILE* EmuFileOpenW(const wchar_t* path, const wchar_t* mode);
int   EmuFileSeek(FILE* f, LONGLONG offset);
int   EmuFileExistsW(const wchar_t* path);
#ifndef MAX_PATH
#define MAX_PATH 260              // the shared buffers' size; a longer path is truncated
#endif
// The one Win32 error the shared code names: "someone else holds the
// device". The POSIX transports report EBUSY for it (usbfs: a claim
// refused; IOKit: its exclusive-open failure mapped to the same).
#define ERROR_SHARING_VIOLATION EBUSY

#ifdef __cplusplus
}
#endif

// ---- debug narration (both platforms) ---------------------------------
#ifdef EMU_DEBUG
  #define EMU_DBG(s)              EmuDebugOut(s)
  #define EMU_DBG_PRINTF(fmt, ...) do { \
      char _dbg[320]; \
      snprintf(_dbg, sizeof(_dbg), fmt, ##__VA_ARGS__); \
      EmuDebugOut(_dbg); \
  } while (0)
#else
  #define EMU_DBG(s)               ((void)0)
  #define EMU_DBG_PRINTF(fmt, ...) ((void)0)
#endif

#endif /* _WIN32 */
#endif /* EMUSBK_OS_H */
