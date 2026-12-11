// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// os_test.c - day-one check of engine/emusbk_os.h on a new platform.
//
// Exercises every wrapped facility once, with the contract the hub
// relies on: a zero struct is invalid, close is null-safe, a manual
// event stays set, an auto event is consumed, WaitAny reports the
// index, a bounded join reports a still-running thread, shared memory
// round-trips between two handles to the same name, the singleton
// refuses a second claim, the clock is monotonic and its frequency
// sane, and the settings store round-trips every operation the shared
// code uses (under Software\emusbk\OsTest, removed afterwards). Exit
// code 0 = all pass. Runs on Windows too (compile it against
// the same header) so a failure on the Mac is the platform, not the test.

#include "../../engine/emusbk_os.h"
#include "../../engine/emusbk_settings.h"
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(cond, what) do { if (cond) { printf("  ok    %s\n", what); } \
                               else { printf("  FAIL  %s\n", what); g_fail++; } } while (0)

static EmuEvent g_go, g_done;
static volatile LONG g_counter;

static EMU_THREAD_PROC(Worker) {
    (void)arg;
    if (EmuEventWait(&g_go, 5000)) InterlockedIncrement(&g_counter);
    EmuEventSet(&g_done);
    return 0;
}
static EMU_THREAD_PROC(Sleeper) {
    (void)arg;
    EmuSleepMs(400);
    return 0;
}
static EmuLock g_try_lock;
static volatile LONG g_try_got;
static EMU_THREAD_PROC(TryLocker) {
    (void)arg;
    if (EmuLockTryEnter(&g_try_lock)) {
        InterlockedIncrement(&g_try_got);
        EmuLockLeave(&g_try_lock);
    }
    return 0;
}

int main(void) {
    printf("emusbk_os self-test\n");

    // ---- clock
    {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        EmuSleepMs(20);
        QueryPerformanceCounter(&b);
        double ms = (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart;
        CHECK(f.QuadPart >= 1000000, "clock frequency >= 1 MHz");
        CHECK(ms >= 15.0 && ms <= 200.0, "20 ms sleep measured between 15 and 200 ms");
        unsigned long long t0 = EmuTickMs();
        EmuSleepMs(5);
        CHECK(EmuTickMs() >= t0 + 4, "tick advances");
    }

    // ---- events
    {
        EmuEvent zero; memset(&zero, 0, sizeof(zero));
        CHECK(!EmuEventValid(&zero), "zero event is invalid");
        EmuEventClose(&zero);                     // must be a no-op
        EmuEvent m, a;
        CHECK(EmuEventCreate(&m, 1), "manual event created");
        CHECK(EmuEventCreate(&a, 0), "auto event created");
        CHECK(!EmuEventIsSet(&m), "manual event starts clear");
        EmuEventSet(&m);
        CHECK(EmuEventIsSet(&m) && EmuEventIsSet(&m), "manual event stays set");
        EmuEventReset(&m);
        CHECK(!EmuEventIsSet(&m), "manual event reset");
        EmuEventSet(&a);
        CHECK(EmuEventIsSet(&a) && !EmuEventIsSet(&a), "auto event consumed by one wait");
        CHECK(!EmuEventWait(&a, 30), "wait on clear event times out");
        EmuEvent* both[2] = { &m, &a };
        EmuEventSet(&a);
        CHECK(EmuEventWaitAny(both, 2, 100) == 1, "WaitAny reports index 1");
        CHECK(EmuEventWaitAny(both, 2, 30) == -1, "WaitAny times out with -1");
        EmuEventClose(&m); EmuEventClose(&a);
        CHECK(!EmuEventValid(&m), "closed event is invalid");
        // precise timed wait: EmuEventWait's contract, through a timer the
        // OS cannot coarsen (the hub pacer's wait - see emusbk_os.h)
        {
            EmuEvent pe;
            EmuPreciseTimer pt;
            LARGE_INTEGER pf, p0, p1;
            CHECK(EmuEventCreate(&pe, 0), "event for the precise wait created");
            CHECK(EmuPreciseTimerOpen(&pt), "precise timer opened");
            QueryPerformanceFrequency(&pf);
            QueryPerformanceCounter(&p0);
            CHECK(!EmuEventWaitPrecise(&pe, &pt, 20), "precise wait on a clear event times out");
            QueryPerformanceCounter(&p1);
            double pms = (double)(p1.QuadPart - p0.QuadPart) * 1000.0 / (double)pf.QuadPart;
            CHECK(pms >= 15.0 && pms <= 200.0, "20 ms precise wait measured between 15 and 200 ms");
            EmuEventSet(&pe);
            CHECK(EmuEventWaitPrecise(&pe, &pt, 5000), "precise wait returns 1 when signalled");
            CHECK(!EmuEventIsSet(&pe), "precise wait consumed the auto event");
            EmuPreciseTimerClose(&pt);
            EmuPreciseTimerClose(&pt);             // must be a no-op
            CHECK(!EmuEventWaitPrecise(&pe, &pt, 10), "closed precise timer falls back and times out");
            EmuEventClose(&pe);
        }
        // named
        EmuEvent n1, n2;
        CHECK(!EmuEventExists("emusbk_os_test_evt"), "named event absent before create");
        CHECK(EmuEventCreateNamed(&n1, 1, "emusbk_os_test_evt"), "named event created");
        CHECK(EmuEventExists("emusbk_os_test_evt"), "named event exists while held");
        CHECK(EmuEventCreateNamed(&n2, 1, "emusbk_os_test_evt"), "named event opened again");
        EmuEventSet(&n1);
        CHECK(EmuEventIsSet(&n2), "named event shared by name");
        EmuEventClose(&n1); EmuEventClose(&n2);
        CHECK(!EmuEventExists("emusbk_os_test_evt"), "named event gone after last close");
    }

    // ---- threads
    {
        EmuThread zero; memset(&zero, 0, sizeof(zero));
        CHECK(!EmuThreadValid(&zero), "zero thread is invalid");
        EmuThreadClose(&zero);
        EmuEventCreate(&g_go, 1); EmuEventCreate(&g_done, 1);
        EmuThread t;
        CHECK(EmuThreadStart(&t, Worker, NULL), "thread started");
        CHECK(!EmuThreadJoin(&t, 50), "bounded join reports still running");
        EmuEventSet(&g_go);
        CHECK(EmuEventWait(&g_done, 5000), "worker signalled done");
        CHECK(EmuThreadJoin(&t, 5000), "join after exit succeeds");
        CHECK(g_counter == 1, "worker ran once");
        EmuThreadClose(&t);
        CHECK(!EmuThreadValid(&t), "closed thread is invalid");
        EmuThread s;
        EmuThreadStart(&s, Sleeper, NULL);
        CHECK(!EmuThreadJoin(&s, 100), "join times out on a sleeping thread");
        CHECK(EmuThreadJoin(&s, 2000), "join succeeds once it wakes");
        EmuThreadClose(&s);
        EmuEventClose(&g_go); EmuEventClose(&g_done);
        void* tok = EmuThreadRealtime();
        printf("  info  realtime token %s\n", tok ? "granted" : "not granted (priority still raised)");
        EmuThreadRealtimeRevert(tok);
        EmuTimerResolutionBegin(); EmuTimerResolutionEnd();
    }

    // ---- locks
    {
        EmuLock l; EmuLockInit(&l);
        EmuLockEnter(&l); EmuLockEnter(&l);        // recursive, like CRITICAL_SECTION
        EmuLockLeave(&l); EmuLockLeave(&l);
        EmuLockDelete(&l);
        CHECK(1, "lock is recursive");
        // try-enter: never waits, fails only while ANOTHER thread holds it
        EmuThread tl;
        EmuLockInit(&g_try_lock);
        CHECK(EmuLockTryEnter(&g_try_lock), "try-enter takes a free lock");
        CHECK(EmuThreadStart(&tl, TryLocker, NULL) && EmuThreadJoin(&tl, 5000), "try-enter thread ran");
        EmuThreadClose(&tl);
        CHECK(g_try_got == 0, "try-enter from another thread fails while held");
        EmuLockLeave(&g_try_lock);
        CHECK(EmuThreadStart(&tl, TryLocker, NULL) && EmuThreadJoin(&tl, 5000), "try-enter thread ran again");
        EmuThreadClose(&tl);
        CHECK(g_try_got == 1, "try-enter from another thread succeeds once released");
        EmuLockDelete(&g_try_lock);
        static EmuRwLock rw = EMU_RWLOCK_INIT;
        EmuRwLockEnterShared(&rw); EmuRwLockLeaveShared(&rw);
        EmuRwLockEnterExclusive(&rw); EmuRwLockLeaveExclusive(&rw);
        CHECK(1, "rwlock static init works");
    }

    // ---- shared memory
    {
        EmuShm zero; memset(&zero, 0, sizeof(zero));
        CHECK(!EmuShmValid(&zero), "zero shm is invalid");
        EmuShmClose(&zero);
        EmuShm a, b;
        int existed = -1;
        CHECK(!EmuShmOpen(&b, "emusbk_os_test_shm", 0), "open of absent segment fails");
        CHECK(EmuShmCreate(&a, "emusbk_os_test_shm", 4096, &existed), "segment created");
        CHECK(existed == 0, "first create reports not-existed");
        LONG* pa = (LONG*)EmuShmMap(&a, 4096, 1);
        CHECK(pa != NULL, "creator maps writable");
        if (pa) pa[3] = 0x5EED;
        CHECK(EmuShmOpen(&b, "emusbk_os_test_shm", 0), "second handle opens by name");
        const LONG* pb = (const LONG*)EmuShmMap(&b, 16, 0);
        CHECK(pb && pb[3] == 0x5EED, "second handle reads the creator's write");
        CHECK(!EmuShmSame(&a, &b), "two opens are different handles");
        EmuShm c = a;
        CHECK(EmuShmSame(&a, &c), "a value copy is the same handle");
        EmuShmUnmap(&b);
        CHECK(b.view == NULL, "unmap clears the view");
        EmuShmClose(&b); EmuShmClose(&a);
        CHECK(!EmuShmValid(&a), "closed shm is invalid");
    }

    // ---- singleton
    {
        EmuSingleton s1, s2;
        CHECK(EmuSingletonAcquire(&s1, L"Local\\emusbk_os_test_single") == 1, "singleton acquired");
        CHECK(EmuSingletonAcquire(&s2, L"Local\\emusbk_os_test_single") == 0, "second claim refused");
        EmuSingletonRelease(&s1);
        CHECK(EmuSingletonAcquire(&s2, L"Local\\emusbk_os_test_single") == 1, "acquired again after release");
        EmuSingletonRelease(&s2);
    }

    // ---- atomics (shimmed on the Mac)
    {
        volatile LONG v = 5;
        CHECK(InterlockedExchange(&v, 7) == 5 && v == 7, "InterlockedExchange");
        CHECK(InterlockedCompareExchange(&v, 9, 7) == 7 && v == 9, "InterlockedCompareExchange hit");
        CHECK(InterlockedCompareExchange(&v, 1, 7) == 9 && v == 9, "InterlockedCompareExchange miss");
        CHECK(InterlockedIncrement(&v) == 10 && InterlockedDecrement(&v) == 9, "Increment / Decrement");
        CHECK(InterlockedExchangeAdd(&v, 3) == 9 && v == 12, "ExchangeAdd");
    }

    // ---- the settings store (the registry here, the preferences domain
    //      on the Mac), under a key of its own that is removed at the end
    {
        const wchar_t* k  = L"Software\\emusbk\\OsTest\\Row";
        const wchar_t* k2 = L"Software\\emusbk\\OsTest\\Copy";
        DWORD d = 0;
        wchar_t s[64];
        EmuSettingsKey ek;
        EmuSettingsWatch w;
        memset(&w, 0, sizeof(w));
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest");
        CHECK(!EmuSettingsOpen(EMU_SETTINGS_USER, k, &ek), "absent key does not open");
        CHECK(EmuSettingsSetDword(EMU_SETTINGS_USER, k, L"hw_1234", 1), "SetDword");
        // The watch is armed on an EXISTING key: on Windows one that does
        // not exist yet cannot be armed, and every check until it appears
        // reports a change.
        CHECK(EmuSettingsWatchChanged(&w, EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest") == 1, "a fresh watch reports a change");
        CHECK(EmuSettingsWatchChanged(&w, EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest") == 0, "then quiet");
        CHECK(EmuSettingsSetString(EMU_SETTINGS_USER, k, L"Name", L"Vasio\u00e9"), "SetString");
        CHECK(EmuSettingsGetDword(EMU_SETTINGS_USER, k, L"hw_1234", &d) && d == 1, "GetDword round trip");
        CHECK(EmuSettingsGetString(EMU_SETTINGS_USER, k, L"Name", s, 64) && wcscmp(s, L"Vasio\u00e9") == 0, "GetString round trip (non-ASCII)");
        CHECK(!EmuSettingsGetDword(EMU_SETTINGS_USER, k, L"Name", &d), "a string is not a DWORD");
        CHECK(EmuSettingsWatchChanged(&w, EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest") == 1, "the watch saw the write");
        CHECK(EmuSettingsOpen(EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest", &ek), "parent key opens");
        {
            wchar_t sub[64];
            CHECK(EmuSettingsEnumSubkey(&ek, 0, sub, 64) && wcscmp(sub, L"Row") == 0, "EnumSubkey finds Row");
            CHECK(!EmuSettingsEnumSubkey(&ek, 1, sub, 64), "and nothing else");
            EmuSettingsClose(&ek);
        }
        CHECK(EmuSettingsOpen(EMU_SETTINGS_USER, k, &ek), "row key opens");
        {
            wchar_t vn[64]; int is_dword = 0; DWORD v = 0; int n = 0, dwords = 0;
            while (EmuSettingsEnumValue(&ek, (unsigned)n, vn, 64, &is_dword, &v)) { n++; dwords += is_dword; }
            CHECK(n == 2 && dwords == 1, "EnumValue sees two values, one DWORD");
            EmuSettingsClose(&ek);
        }
        CHECK(EmuSettingsCopyKey(EMU_SETTINGS_USER, k, k2), "CopyKey");
        CHECK(EmuSettingsGetDword(EMU_SETTINGS_USER, k2, L"hw_1234", &d) && d == 1, "the copy reads back");
        CHECK(EmuSettingsDeleteValue(EMU_SETTINGS_USER, k, L"hw_1234"), "DeleteValue");
        CHECK(!EmuSettingsGetDword(EMU_SETTINGS_USER, k, L"hw_1234", &d), "and it is gone");
        CHECK(EmuSettingsDeleteValue(EMU_SETTINGS_USER, k, L"hw_1234"), "deleting it again is fine");
        {
            // A string with line breaks, tabs, quotes and a final backslash
            // (the panel's RecentNotices is lines of tab-separated fields),
            // and one of ~10 KB.
            static wchar_t big[10000], back[10000];
            const wchar_t* odd = L"one\ttwo\nthree \"q\"\r\nend\\";
            int i;
            CHECK(EmuSettingsSetString(EMU_SETTINGS_USER, k, L"Odd", odd) &&
                  EmuSettingsGetString(EMU_SETTINGS_USER, k, L"Odd", back, 10000) && wcscmp(back, odd) == 0,
                  "a string with \\n \\t \\r quotes and a final backslash round-trips");
            CHECK(EmuSettingsGetString(EMU_SETTINGS_USER, k, L"Name", s, 64) && wcscmp(s, L"Vasio\u00e9") == 0,
                  "and the values after it in the file still read");
            for (i = 0; i < 9999; i++) big[i] = (wchar_t)(L'a' + i % 26);
            big[9999] = 0;
            CHECK(EmuSettingsSetString(EMU_SETTINGS_USER, k, L"Big", big) &&
                  EmuSettingsGetString(EMU_SETTINGS_USER, k, L"Big", back, 10000) && wcscmp(back, big) == 0,
                  "a 10 KB string round-trips");
        }
        {
            // Audit 3 S1: a key copied onto itself copies nothing and says
            // so (0) - the callers delete the source after a copy that
            // succeeded, and here that is the key itself.
            CHECK(!EmuSettingsCopyKey(EMU_SETTINGS_USER, k, k) &&
                  EmuSettingsGetString(EMU_SETTINGS_USER, k, L"Name", s, 64) && wcscmp(s, L"Vasioé") == 0,
                  "CopyKey onto itself returns 0 and the key is intact");
        }
        {
            // Audit 3 S2: more than 64 subkeys, each listed once (a fixed
            // 64-name table let duplicates through past 64).
            wchar_t sub[64], key[96];
            int i, n = 0, ok = 1;
            for (i = 0; i < 70 && ok; i++) {
                swprintf(key, 96, L"Software\\emusbk\\OsTest\\Many\\S%02d", i);
                ok = EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"V", (DWORD)i) &&
                     EmuSettingsSetDword(EMU_SETTINGS_USER, key, L"W", (DWORD)i);
            }
            CHECK(ok, "70 subkeys written, two values each");
            if (EmuSettingsOpen(EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest\\Many", &ek)) {
                char seen[70] = {0};
                int dup = 0;
                while (EmuSettingsEnumSubkey(&ek, (unsigned)n, sub, 64)) {
                    const int j = (sub[0] == L'S') ? (int)wcstol(sub + 1, NULL, 10) : -1;
                    if (j < 0 || j >= 70 || seen[j]) dup = 1; else seen[j] = 1;
                    n++;
                }
                EmuSettingsClose(&ek);
                CHECK(n == 70 && !dup, "EnumSubkey lists all 70, none twice");
            } else {
                CHECK(0, "the 70 subkeys' parent opens");
            }
        }
        {
            // Audit 3 S3: a line longer than the parser's buffer. The writer
            // can make one - a value under the 16 KB cap whose escapes double
            // it (each " is written \") - and its tail must not be read as a
            // line of its own: here the tail would be `\"\"... = 1"`, a value
            // named `\"\"...`. Skipped whole, the values after it still read.
            static wchar_t q[9100];
            const wchar_t* lk = L"Software\\emusbk\\OsTest\\Long";
            wchar_t vn[64]; int is_dword = 0; DWORD v = 0; int i, n = 0, bogus = 0;
            for (i = 0; i < 9000; i++) q[i] = L'"';
            wcscpy(q + 9000, L" = 1");
            CHECK(EmuSettingsSetDword(EMU_SETTINGS_USER, lk, L"Before", 1) &&
                  EmuSettingsSetString(EMU_SETTINGS_USER, lk, L"Long", q) &&
                  EmuSettingsSetDword(EMU_SETTINGS_USER, lk, L"After", 2), "an 18 KB line written");
            if (EmuSettingsOpen(EMU_SETTINGS_USER, lk, &ek)) {
                while (EmuSettingsEnumValue(&ek, (unsigned)n, vn, 64, &is_dword, &v)) {
                    if (wcscmp(vn, L"Before") != 0 && wcscmp(vn, L"After") != 0) bogus = 1;
                    n++;
                }
                EmuSettingsClose(&ek);
            }
            CHECK(!bogus, "no value made of the overlong line's tail");
            CHECK(EmuSettingsGetDword(EMU_SETTINGS_USER, lk, L"Before", &d) && d == 1 &&
                  EmuSettingsGetDword(EMU_SETTINGS_USER, lk, L"After", &d) && d == 2,
                  "the values around it still read");
        }
        CHECK(EmuSettingsClearKey(EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest"), "ClearKey");
        CHECK(!EmuSettingsGetString(EMU_SETTINGS_USER, k, L"Name", s, 64), "nothing under it now");
        {
            // A value at the root (Software\emusbk itself: HostNotice,
            // RecentNotices) survives another key's write.
            CHECK(EmuSettingsSetString(EMU_SETTINGS_USER, L"Software\\emusbk", L"OsTestRoot", L"kept") &&
                  EmuSettingsSetDword(EMU_SETTINGS_USER, k, L"After", 7) &&
                  EmuSettingsGetString(EMU_SETTINGS_USER, L"Software\\emusbk", L"OsTestRoot", s, 64) &&
                  wcscmp(s, L"kept") == 0, "a root value survives a later write");
            EmuSettingsDeleteValue(EMU_SETTINGS_USER, L"Software\\emusbk", L"OsTestRoot");
        }
        CHECK(EmuSettingsDeleteKey(EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest"), "DeleteKey");
        CHECK(!EmuSettingsOpen(EMU_SETTINGS_USER, L"Software\\emusbk\\OsTest", &ek), "and it does not open");
        EmuSettingsWatchClose(&w);
    }

    printf("pid %u: %s\n", EmuProcessId(), g_fail ? "FAILED" : "all passed");
    return g_fail ? 1 : 0;
}
