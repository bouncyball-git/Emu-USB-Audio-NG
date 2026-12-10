// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_os_mac.c - what is Mach about engine/emusbk_os.h: the clock and
// the thread scheduling policies. Everything else POSIX is in
// engine/emusbk_os_posix.c, shared with Linux.
//
// WRITTEN BLIND on Windows (2026-09-11); first compile on the Mac.
//
//   clock      mach_absolute_time, reported in NANOSECONDS so the shared
//              code's QPC arithmetic sees a fixed 1 GHz "frequency".
//   realtime   thread_policy_set with the time-constraint policy, the
//              same mechanism Core Audio's own IO threads use.

#if !defined(_WIN32) && defined(__APPLE__)

#include "../../engine/emusbk_os.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <stdint.h>

// ---- clock ------------------------------------------------------------
static mach_timebase_info_data_t g_tb;
static void TimebaseInit(void) {
    if (g_tb.denom == 0) mach_timebase_info(&g_tb);
}
unsigned long long EmuOsNowNs(void) {
    TimebaseInit();
    return mach_absolute_time() * g_tb.numer / g_tb.denom;
}

// ---- thread policies --------------------------------------------------
void EmuThreadSetTimeCritical(void) {
    // Precedence above every timesharing thread, short of real time.
    thread_precedence_policy_data_t pol;
    pol.importance = 63;
    thread_policy_set(pthread_mach_thread_np(pthread_self()),
                      THREAD_PRECEDENCE_POLICY, (thread_policy_t)&pol,
                      THREAD_PRECEDENCE_POLICY_COUNT);
}
void* EmuThreadRealtime(void) {
    // Time-constraint (real-time) policy: a 1 ms period, ~0.3 ms of it
    // computation, done within the period. The numbers are in mach
    // ticks; convert from nanoseconds.
    thread_time_constraint_policy_data_t pol;
    uint64_t ns_per_tick_num, ns_per_tick_den;
    TimebaseInit();
    ns_per_tick_num = g_tb.denom;    // ticks = ns * denom / numer
    ns_per_tick_den = g_tb.numer;
    pol.period      = (uint32_t)(1000000ull * ns_per_tick_num / ns_per_tick_den);
    pol.computation = (uint32_t)( 300000ull * ns_per_tick_num / ns_per_tick_den);
    pol.constraint  = (uint32_t)(1000000ull * ns_per_tick_num / ns_per_tick_den);
    pol.preemptible = 1;
    EmuThreadSetTimeCritical();
    if (thread_policy_set(pthread_mach_thread_np(pthread_self()),
                          THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&pol,
                          THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS) {
        return NULL;
    }
    return (void*)1;
}
void EmuThreadRealtimeRevert(void* token) {
    thread_standard_policy_data_t pol;
    if (!token) return;
    thread_policy_set(pthread_mach_thread_np(pthread_self()),
                      THREAD_STANDARD_POLICY, (thread_policy_t)&pol,
                      THREAD_STANDARD_POLICY_COUNT);
}


#endif /* __APPLE__ */
