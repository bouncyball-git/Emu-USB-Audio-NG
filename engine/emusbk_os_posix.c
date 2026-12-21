// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_os_posix.c - the POSIX side of engine/emusbk_os.h, shared by
// the Mac and Linux builds. What differs between them - the monotonic
// clock and the thread scheduling policies - is in macos/os/emusbk_os_mac.c
// and linux/os/emusbk_os_linux.c; this file calls EmuOsNowNs() for the
// clock and leaves the three EmuThread*Realtime/TimeCritical functions
// to them.
//
// Written blind as the Mac file on 2026-09-11; first compiled and
// exercised (macos/tools/os_test.c) on Linux on 2026-09-12. The design:
//
//   threads    pthreads plus a done-flag so a bounded join exists (pthread
//              has no timed join).
//   events     one global mutex + condition for ALL events. Set broadcasts,
//              waiters re-check their own flag. That is what makes
//              EmuEventWaitAny trivial, and the hub has under ten events.
//              Manual-reset stays set; auto-reset is consumed by one waiter.
//              NAMED events are process-local here (a table); on Windows
//              they are the cross-process liveness protocol. The POSIX hubs
//              are in-process, so liveness will have its own answer there.
//   locks      recursive mutexes (CRITICAL_SECTION is recursive).
//   shm        POSIX shm_open. Names are limited to 31 characters on macOS
//              so the Windows name is hashed to "/emuXXXXXXXX" on both. A
//              POSIX segment outlives its last handle, where a Windows
//              section dies with it and "existence means liveness"; so the
//              CREATOR unlinks the name when it closes (the mappings other
//              handles hold stay valid until they unmap). A creator that
//              crashes leaves a stale name behind - found by os_test on
//              its second Linux run, 2026-09-12 - which a host clears by
//              creating over it (existed = 1) exactly as before.
//   singleton  flock on a file under /tmp; released when the process dies.

#ifndef _WIN32

#include "emusbk_os.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

// ---- time -------------------------------------------------------------
void EmuSleepMs(unsigned ms) {
    struct timespec ts;
    ts.tv_sec  = ms / 1000u;
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}
unsigned long long EmuTickMs(void) { return EmuOsNowNs() / 1000000ull; }

// ---- clock ------------------------------------------------------------
// The platform's nanoseconds, so the shared code's QPC arithmetic sees a
// fixed 1 GHz frequency.
int QueryPerformanceCounter(LARGE_INTEGER* out) {
    out->QuadPart = (LONGLONG)EmuOsNowNs();
    return 1;
}
int QueryPerformanceFrequency(LARGE_INTEGER* out) {
    out->QuadPart = 1000000000LL;
    return 1;
}
void EmuTimerResolutionBegin(void) {}     // POSIX timers are already fine-grained
void EmuTimerResolutionEnd(void) {}
// POSIX timed waits are not coarsened for a hidden window - the reason
// this exists on Windows - so the precise wait IS the ordinary one.
int  EmuPreciseTimerOpen(EmuPreciseTimer* t) { if (t) t->unused = 0; return 1; }
void EmuPreciseTimerClose(EmuPreciseTimer* t) { (void)t; }
int  EmuEventWaitPrecise(EmuEvent* e, EmuPreciseTimer* t, unsigned ms) {
    (void)t;
    return EmuEventWait(e, ms);
}

// ---- process ----------------------------------------------------------
unsigned EmuProcessId(void) { return (unsigned)getpid(); }
int EmuProcessAlive(unsigned pid) {
    if (pid == 0) return 0;                     // kill(0) means our own group
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}
unsigned EmuGetEnv(const char* name, char* buf, unsigned cap) {
    const char* v = getenv(name);
    size_t n;
    if (!v || !buf || !cap) return 0;
    n = strlen(v);
    if (n >= cap) n = cap - 1;
    memcpy(buf, v, n);
    buf[n] = 0;
    return (unsigned)n;
}
// stderr: the journal for a service, the terminal for a tool.
void EmuDebugOut(const char* s) {
    fputs(s, stderr);
    if (s && s[0] && s[strlen(s) - 1] != '\n') fputc('\n', stderr);
}

// ---- threads ----------------------------------------------------------
typedef struct ThreadImpl {
    pthread_t       t;
    EmuThreadFn     fn;
    void*           arg;
    pthread_mutex_t m;
    pthread_cond_t  c;
    int             done;
} ThreadImpl;

static void* ThreadTrampoline(void* p) {
    ThreadImpl* ti = (ThreadImpl*)p;
    void* r = ti->fn(ti->arg);
    pthread_mutex_lock(&ti->m);
    ti->done = 1;
    pthread_cond_broadcast(&ti->c);
    pthread_mutex_unlock(&ti->m);
    return r;
}

int EmuThreadStart(EmuThread* t, EmuThreadFn fn, void* arg) {
    ThreadImpl* ti = (ThreadImpl*)calloc(1, sizeof(*ti));
    t->impl = NULL;
    if (!ti) return 0;
    ti->fn = fn; ti->arg = arg;
    pthread_mutex_init(&ti->m, NULL);
    pthread_cond_init(&ti->c, NULL);
    if (pthread_create(&ti->t, NULL, ThreadTrampoline, ti) != 0) {
        pthread_cond_destroy(&ti->c);
        pthread_mutex_destroy(&ti->m);
        free(ti);
        return 0;
    }
    t->impl = ti;
    return 1;
}
int EmuThreadValid(const EmuThread* t) { return t->impl != NULL; }

static void AbsTimeAfterMs(struct timespec* ts, unsigned ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec  += ms / 1000u;
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

int EmuThreadJoin(EmuThread* t, unsigned ms) {
    ThreadImpl* ti = (ThreadImpl*)t->impl;
    struct timespec until;
    int done;
    if (!ti) return 0;
    AbsTimeAfterMs(&until, ms);
    pthread_mutex_lock(&ti->m);
    while (!ti->done) {
        if (pthread_cond_timedwait(&ti->c, &ti->m, &until) == ETIMEDOUT) break;
    }
    done = ti->done;
    pthread_mutex_unlock(&ti->m);
    if (!done) return 0;                 // still running: the caller leaks it
    pthread_join(ti->t, NULL);
    return 1;
}
void EmuThreadClose(EmuThread* t) {
    ThreadImpl* ti = (ThreadImpl*)t->impl;
    if (!ti) return;
    // Only ever called after a successful join (the Windows contract:
    // CloseHandle after WaitForSingleObject returned). Free the record.
    pthread_cond_destroy(&ti->c);
    pthread_mutex_destroy(&ti->m);
    free(ti);
    t->impl = NULL;
}

// ---- events -----------------------------------------------------------
typedef struct EventImpl {
    int  signaled;
    int  manual;
    int  refs;               // named events are shared by name
    char name[64];
} EventImpl;

static pthread_mutex_t g_ev_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ev_c = PTHREAD_COND_INITIALIZER;
#define EV_NAMED_MAX 64
static EventImpl* g_ev_named[EV_NAMED_MAX];

static EventImpl* EventNew(int manual, const char* name) {
    EventImpl* e = (EventImpl*)calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->manual = manual;
    e->refs   = 1;
    if (name) strncpy(e->name, name, sizeof(e->name) - 1);
    return e;
}

int EmuEventCreate(EmuEvent* ev, int manual_reset) {
    ev->impl = EventNew(manual_reset, NULL);
    return ev->impl != NULL;
}
int EmuEventCreateNamed(EmuEvent* ev, int manual_reset, const char* name) {
    int i, slot = -1;
    ev->impl = NULL;
    pthread_mutex_lock(&g_ev_m);
    for (i = 0; i < EV_NAMED_MAX; i++) {
        if (g_ev_named[i] && strcmp(g_ev_named[i]->name, name) == 0) {
            g_ev_named[i]->refs++;
            ev->impl = g_ev_named[i];
            pthread_mutex_unlock(&g_ev_m);
            return 1;
        }
        if (!g_ev_named[i] && slot < 0) slot = i;
    }
    if (slot >= 0) {
        g_ev_named[slot] = EventNew(manual_reset, name);
        ev->impl = g_ev_named[slot];
    }
    pthread_mutex_unlock(&g_ev_m);
    return ev->impl != NULL;
}
int EmuEventExists(const char* name) {
    int i, found = 0;
    pthread_mutex_lock(&g_ev_m);
    for (i = 0; i < EV_NAMED_MAX; i++) {
        if (g_ev_named[i] && strcmp(g_ev_named[i]->name, name) == 0) { found = 1; break; }
    }
    pthread_mutex_unlock(&g_ev_m);
    return found;
}
int  EmuEventValid(const EmuEvent* ev) { return ev->impl != NULL; }
void EmuEventSet(EmuEvent* ev) {
    EventImpl* e = (EventImpl*)ev->impl;
    if (!e) return;
    pthread_mutex_lock(&g_ev_m);
    e->signaled = 1;
    pthread_cond_broadcast(&g_ev_c);
    pthread_mutex_unlock(&g_ev_m);
}
void EmuEventReset(EmuEvent* ev) {
    EventImpl* e = (EventImpl*)ev->impl;
    if (!e) return;
    pthread_mutex_lock(&g_ev_m);
    e->signaled = 0;
    pthread_mutex_unlock(&g_ev_m);
}
// Locked helper: consume one event if signalled.
static int EventTake(EventImpl* e) {
    if (!e->signaled) return 0;
    if (!e->manual) e->signaled = 0;
    return 1;
}
int EmuEventWaitAny(EmuEvent* const* evs, unsigned n, unsigned ms) {
    struct timespec until;
    int result = -1;
    unsigned i;
    AbsTimeAfterMs(&until, ms);
    pthread_mutex_lock(&g_ev_m);
    for (;;) {
        for (i = 0; i < n; i++) {
            EventImpl* e = (EventImpl*)evs[i]->impl;
            if (e && EventTake(e)) { result = (int)i; break; }
        }
        if (result >= 0) break;
        if (ms == 0) break;
        if (pthread_cond_timedwait(&g_ev_c, &g_ev_m, &until) == ETIMEDOUT) {
            // One last look: a Set may have raced the timeout.
            for (i = 0; i < n; i++) {
                EventImpl* e = (EventImpl*)evs[i]->impl;
                if (e && EventTake(e)) { result = (int)i; break; }
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_ev_m);
    return result;
}
int EmuEventWait(EmuEvent* ev, unsigned ms) {
    EmuEvent* one[1] = { ev };
    if (!ev->impl) return 0;
    return EmuEventWaitAny(one, 1, ms) == 0;
}
int EmuEventIsSet(EmuEvent* ev) { return EmuEventWait(ev, 0); }
void EmuEventClose(EmuEvent* ev) {
    EventImpl* e = (EventImpl*)ev->impl;
    int i;
    if (!e) return;
    pthread_mutex_lock(&g_ev_m);
    if (--e->refs == 0) {
        for (i = 0; i < EV_NAMED_MAX; i++) {
            if (g_ev_named[i] == e) g_ev_named[i] = NULL;
        }
        free(e);
    }
    pthread_mutex_unlock(&g_ev_m);
    ev->impl = NULL;
}

// ---- locks ------------------------------------------------------------
void EmuLockInit(EmuLock* l) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&l->m, &a);
    pthread_mutexattr_destroy(&a);
}
void EmuLockEnter(EmuLock* l)  { pthread_mutex_lock(&l->m); }
int  EmuLockTryEnter(EmuLock* l) { return pthread_mutex_trylock(&l->m) == 0; }
void EmuLockLeave(EmuLock* l)  { pthread_mutex_unlock(&l->m); }
void EmuLockDelete(EmuLock* l) { pthread_mutex_destroy(&l->m); }

void EmuOnceRun(EmuOnce* once, EmuOnceFn fn) { pthread_once(&once->o, fn); }

void EmuRwLockEnterShared(EmuRwLock* l)    { pthread_rwlock_rdlock(&l->l); }
void EmuRwLockLeaveShared(EmuRwLock* l)    { pthread_rwlock_unlock(&l->l); }
void EmuRwLockEnterExclusive(EmuRwLock* l) { pthread_rwlock_wrlock(&l->l); }
void EmuRwLockLeaveExclusive(EmuRwLock* l) { pthread_rwlock_unlock(&l->l); }

// ---- named shared memory ------------------------------------------------
// macOS limits shm names to 31 characters (PSHMNAMLEN); the Windows names
// ("Local\emusbk_vstate_v3_<hash>") are longer, so hash them. FNV-1a,
// the same family the contract uses for device keys.
static void ShmNameFor(const char* name, char* out, size_t cap) {
    uint32_t h = 2166136261u;
    const unsigned char* p = (const unsigned char*)name;
    while (*p) { h ^= *p++; h *= 16777619u; }
    snprintf(out, cap, "/emu%08x", h);
}

// EmuShm.fdp holds fd + 1 so that a zero-initialised (calloc'd) struct
// reads as INVALID, matching a NULL HANDLE on Windows.
static int ShmOpenImpl(EmuShm* s, const char* name, size_t bytes, int create, int writable, int* existed) {
    char nm[32];
    int fd;
    int flags = writable || create ? O_RDWR : O_RDONLY;
    s->view = NULL; s->bytes = 0; s->fdp = 0; s->owner = 0;
    ShmNameFor(name, nm, sizeof(nm));
    strncpy(s->name, nm, sizeof(s->name) - 1);
    if (existed) *existed = 0;
    if (create) {
        fd = shm_open(nm, flags | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            if (ftruncate(fd, (off_t)bytes) != 0) { close(fd); shm_unlink(nm); return 0; }
            s->fdp = fd + 1;
            s->owner = 1;
            return 1;
        }
        if (errno != EEXIST) return 0;
        if (existed) *existed = 1;
    }
    fd = shm_open(nm, flags, 0600);
    if (fd < 0) return 0;
    s->fdp = fd + 1;
    return 1;
}
int EmuShmCreate(EmuShm* s, const char* name, size_t bytes, int* existed) {
    return ShmOpenImpl(s, name, bytes, 1, 1, existed);
}
int EmuShmCreateW(EmuShm* s, const wchar_t* name, size_t bytes, int* existed) {
    char narrow[128];
    size_t i;
    for (i = 0; i + 1 < sizeof(narrow) && name[i]; i++) narrow[i] = (char)name[i];
    narrow[i] = 0;
    return EmuShmCreate(s, narrow, bytes, existed);
}
int EmuShmOpen(EmuShm* s, const char* name, int writable) {
    return ShmOpenImpl(s, name, 0, 0, writable, NULL);
}
int EmuShmValid(const EmuShm* s) { return s->fdp > 0; }
void* EmuShmMap(EmuShm* s, size_t bytes, int writable) {
    void* v;
    if (s->fdp <= 0) return NULL;
    if (bytes == 0) {
        struct stat st;
        if (fstat(s->fdp - 1, &st) != 0) return NULL;
        bytes = (size_t)st.st_size;
    }
    v = mmap(NULL, bytes, PROT_READ | (writable ? PROT_WRITE : 0), MAP_SHARED, s->fdp - 1, 0);
    if (v == MAP_FAILED) return NULL;
    s->view = v; s->bytes = bytes;
    return v;
}
void EmuShmUnmap(EmuShm* s) {
    if (s->view) { munmap(s->view, s->bytes); s->view = NULL; s->bytes = 0; }
}
void EmuShmClose(EmuShm* s) {
    EmuShmUnmap(s);
    if (s->fdp > 0) { close(s->fdp - 1); s->fdp = 0; }
    if (s->owner) { shm_unlink(s->name); s->owner = 0; }
}
int EmuShmSame(const EmuShm* a, const EmuShm* b) {
    return a->fdp > 0 && a->fdp == b->fdp;
}

// ---- machine-wide singleton ---------------------------------------------
int EmuSingletonAcquire(EmuSingleton* s, const wchar_t* name) {
    char path[160] = "/tmp/";
    size_t i, n = strlen(path);
    for (i = 0; n + 1 < sizeof(path) - 5 && name[i]; i++) {
        char c = (char)name[i];
        path[n++] = (c == '\\' || c == '/') ? '_' : c;
    }
    path[n] = 0;
    strncat(path, ".lock", sizeof(path) - n - 1);
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    s->fdp = 0;
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return (errno == EWOULDBLOCK) ? 0 : -1;
    }
    s->fdp = fd + 1;
    return 1;
}
void EmuSingletonRelease(EmuSingleton* s) {
    if (s->fdp > 0) { flock(s->fdp - 1, LOCK_UN); close(s->fdp - 1); s->fdp = 0; }
}


// ---- strings and files ------------------------------------------------
// Natural-order compare: digit runs compare numerically, the rest
// case-insensitively (ASCII). Mirrors StrCmpLogicalW for the names this
// project uses (Vasio2 < Vasio10).
int EmuStrCmpNatural(const wchar_t* a, const wchar_t* b) {
    while (*a && *b) {
        if (*a >= L'0' && *a <= L'9' && *b >= L'0' && *b <= L'9') {
            unsigned long long na = 0, nb = 0;
            while (*a >= L'0' && *a <= L'9') na = na * 10 + (unsigned)(*a++ - L'0');
            while (*b >= L'0' && *b <= L'9') nb = nb * 10 + (unsigned)(*b++ - L'0');
            if (na != nb) return na < nb ? -1 : 1;
            continue;
        }
        {
            wchar_t ca = (*a >= L'A' && *a <= L'Z') ? *a + 32 : *a;
            wchar_t cb = (*b >= L'A' && *b <= L'Z') ? *b + 32 : *b;
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        a++; b++;
    }
    return (*a == *b) ? 0 : (*a ? 1 : -1);
}
FILE* EmuFileOpenW(const wchar_t* path, const wchar_t* mode) {
    char p[1024], m[16];
    size_t i;
    if (wcstombs(p, path, sizeof(p) - 1) == (size_t)-1) return NULL;
    p[sizeof(p) - 1] = 0;
    for (i = 0; i + 1 < sizeof(m) && mode[i]; i++) m[i] = (char)mode[i];
    m[i] = 0;
    return fopen(p, m);
}
int EmuFileSeek(FILE* f, LONGLONG offset) { return fseeko(f, (off_t)offset, SEEK_SET); }
int EmuFileExistsW(const wchar_t* path) {
    char p[1024];
    EmuWideToUtf8(path, p, sizeof(p));
    return access(p, F_OK) == 0;
}

// ---- UTF-8 (preset files) ---------------------------------------------
// wchar_t is UTF-32 on this side, so one wchar_t is one code point.
// Both stop at the first sequence that does not fit and terminate.
int EmuWideToUtf8(const wchar_t* s, char* out, size_t cb) {
    size_t o = 0;
    if (!out || !cb) return 0;
    for (size_t i = 0; s && s[i]; i++) {
        const unsigned c = (unsigned)s[i];
        if (c < 0x80) {
            if (o + 1 >= cb) break;
            out[o++] = (char)c;
        } else if (c < 0x800) {
            if (o + 2 >= cb) break;
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            if (o + 3 >= cb) break;
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            if (o + 4 >= cb) break;
            out[o++] = (char)(0xF0 | (c >> 18));
            out[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
    return (int)o;
}

int EmuUtf8ToWide(const char* s, wchar_t* out, size_t cch) {
    size_t o = 0, i = 0;
    if (!out || !cch) return 0;
    while (s && s[i] && o + 1 < cch) {
        const unsigned char b = (unsigned char)s[i];
        unsigned c; size_t n;
        if      (b < 0x80) { c = b;        n = 1; }
        else if (b < 0xE0) { c = b & 0x1F; n = 2; }
        else if (b < 0xF0) { c = b & 0x0F; n = 3; }
        else               { c = b & 0x07; n = 4; }
        for (size_t k = 1; k < n; k++) {
            const unsigned char t = (unsigned char)s[i + k];
            if ((t & 0xC0) != 0x80) { c = L'?'; n = k; break; }   // malformed: one '?'
            c = (c << 6) | (t & 0x3F);
        }
        out[o++] = (wchar_t)c;
        i += n;
    }
    out[o] = 0;
    return (int)o;
}

#endif /* !_WIN32 */
