// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_os_linux.c - what is Linux about engine/emusbk_os.h: the clock
// and the thread scheduling policies. Everything else POSIX is in
// engine/emusbk_os_posix.c, shared with the Mac.
//
//   clock      clock_gettime(CLOCK_MONOTONIC) in nanoseconds, so the
//              shared code's QPC arithmetic sees a fixed 1 GHz frequency.
//   realtime   SCHED_FIFO for the calling thread. First directly
//              (pthread_setschedparam), which works where the user has an
//              rtprio limit (the realtime-privileges package, or
//              limits.d); otherwise through RTKit over the system bus,
//              the same road PipeWire's own module-rt takes, which needs
//              a finite RLIMIT_RTTIME first and grants at most the
//              daemon's MaxRealtimePriority. A thread that got neither
//              keeps running at normal priority; the token says which.
//
//   Priorities: the USB engine thread asks for 80 (PipeWire's data loop
//   runs at 88 by default, and the engine must never be above the
//   graph that drains it); "time critical" is 20.

#if defined(__linux__)

#include "../../engine/emusbk_os.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef EMU_HAVE_SDBUS
#include <systemd/sd-bus.h>
#endif

#define EMU_RT_PRIO_REALTIME 80
#define EMU_RT_PRIO_CRITICAL 20

// ---- clock ------------------------------------------------------------
unsigned long long EmuOsNowNs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

// ---- thread policies --------------------------------------------------
static int SetFifo(int prio) {
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;
}

#ifdef EMU_HAVE_SDBUS
// RTKit: org.freedesktop.RealtimeKit1 on the system bus. It refuses a
// caller whose RLIMIT_RTTIME is unlimited, and clamps the priority to
// its MaxRealtimePriority (20 on most distributions). Returns 1 when the
// thread is SCHED_FIFO afterwards.
static int RtKitMakeRealtime(int wanted) {
    sd_bus* bus = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = NULL;
    int prio = wanted, max = 0, r, ok = 0;
    struct rlimit rl;
    const pid_t tid = (pid_t)syscall(SYS_gettid);

    if (sd_bus_open_system(&bus) < 0) return 0;
    r = sd_bus_get_property_trivial(bus, "org.freedesktop.RealtimeKit1",
                                    "/org/freedesktop/RealtimeKit1",
                                    "org.freedesktop.RealtimeKit1",
                                    "MaxRealtimePriority", &err, 'i', &max);
    sd_bus_error_free(&err);
    if (r >= 0 && max > 0 && prio > max) prio = max;

    // A finite RTTIME budget, as rtkit demands: 200 ms of CPU per period
    // before SIGXCPU, the figure PipeWire uses.
    rl.rlim_cur = rl.rlim_max = 200000;
    setrlimit(RLIMIT_RTTIME, &rl);

    r = sd_bus_call_method(bus, "org.freedesktop.RealtimeKit1",
                           "/org/freedesktop/RealtimeKit1",
                           "org.freedesktop.RealtimeKit1",
                           "MakeThreadRealtime", &err, &reply, "tu",
                           (uint64_t)tid, (uint32_t)prio);
    ok = r >= 0;
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    sd_bus_unref(bus);
    return ok;
}
#else
static int RtKitMakeRealtime(int wanted) { (void)wanted; return 0; }
#endif

void EmuThreadSetTimeCritical(void) {
    if (SetFifo(EMU_RT_PRIO_CRITICAL)) return;
    if (RtKitMakeRealtime(EMU_RT_PRIO_CRITICAL)) return;
    // No realtime right at all: the best a plain thread can do.
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
}

void* EmuThreadRealtime(void) {
    if (SetFifo(EMU_RT_PRIO_REALTIME)) return (void*)1;
    if (RtKitMakeRealtime(EMU_RT_PRIO_REALTIME)) return (void*)2;
    EmuThreadSetTimeCritical();
    return NULL;
}

void EmuThreadRealtimeRevert(void* token) {
    struct sched_param sp;
    if (!token) return;
    memset(&sp, 0, sizeof(sp));
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
}

#endif /* __linux__ */
