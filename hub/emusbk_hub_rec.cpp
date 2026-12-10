// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_rec.cpp — the master recorder: the audio-side tap and the control API.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include "emusbk_hub_internal.h"

// Master recorder — file capture of the mix.
//
// Tapped in HubBusPull and nowhere else. The per-destination packers
// further down look tempting but are wrong: they run once PER DEVICE, so
// in multi-destination mode the same mix would be written two or three
// times over. The bus sum happens exactly once per period no matter how
// many devices consume it.
//
// Handing the file between threads is the delicate part. The UI thread
// closes it, and closing drains a ring and JOINS a thread — hundreds of
// milliseconds, worst case seconds. A lock shared with the audio path
// would therefore stall the mix on a disk flush, which is exactly the
// failure this feature must not introduce. Instead:
//
//   audio  : if (!g_rec_active) skip;  busy=1; push; busy=0
//   control: active=0;  wait for busy==0;  then close
//
// The audio thread never blocks and never touches a freed writer,
// because the control side only frees after observing the audio side
// out of its window.
// =====================================================================
static EmusbkWavWriter* g_rec_writer;      // owned by the control side
volatile LONG    g_rec_active;      // audio may push
static volatile LONG    g_rec_busy;        // audio is inside a push
static volatile LONG    g_rec_state;       // EmusbkHubRecState
static volatile LONG    g_rec_format;      // EmusbkWavFormat
static volatile LONG    g_rec_rate;        // rate the open file runs at
static int              g_rec_next_index;  // number the NEXT file gets
static wchar_t          g_rec_base[MAX_PATH];   // chosen name, sans index
static wchar_t          g_rec_path[MAX_PATH];   // current/last actual file
static EmuLock          g_rec_lock;        // serialises control calls only
// Initialised exactly once, on first use, whoever gets there first: the
// old "if (!ok) Initialize" was a race between two control threads, and
// a call arriving before any Arm silently did nothing (audit H9).
static EmuOnce          g_rec_lock_once = EMU_ONCE_INIT;

static void HubRecLockInit(void) { EmuLockInit(&g_rec_lock); }
static void HubRecLock(void) {
    EmuOnceRun(&g_rec_lock_once, HubRecLockInit);
    EmuLockEnter(&g_rec_lock);
}
// 1 = entered, 0 = a control call holds it. Never waits: for the
// supervisor's status publish, which must not stall behind a file close.
static int HubRecTryLock(void) {
    EmuOnceRun(&g_rec_lock_once, HubRecLockInit);
    return EmuLockTryEnter(&g_rec_lock);
}
static void HubRecUnlock(void) { EmuLockLeave(&g_rec_lock); }

// Control-side helpers defined with the control API below; the rate
// roll above needs them too.
static void HubRecComposePath(int index, wchar_t* out, size_t cch);
static int  HubRecNextFreeIndex(int from);
static void HubRecCloseLocked(void);

// Scratch for the tap. One period of stereo floats; sized for the
// largest period any rate uses so the audio path never allocates.
float g_rec_scratch[HUB_BUS_PERIOD_MAX * 2];

// Audio path. `n` frames of interleaved stereo, already normalised so
// 1.0 is full scale.
void HubRecPush(const float* interleaved, long n, int rate) {
    if (!InterlockedCompareExchange(&g_rec_active, 0, 0)) return;
    // THE FILE DECLARES ONE RATE. A bus that came back up at another
    // rate - a member changed the project rate, a device forced it -
    // used to keep pushing into the same file, whose header still said
    // the old one: the take played back pitched from that point, with
    // nothing to say so (audit H8). Frames at any other rate are dropped
    // here; HubRecOnBusRate stops the take on the control side, and the
    // gap is the few periods between the two.
    if (rate != InterlockedCompareExchange(&g_rec_rate, 0, 0)) return;
    InterlockedExchange(&g_rec_busy, 1);
    // Re-check inside the window: the control side may have cleared
    // `active` between our test and the flag being set. The writer is read
    // ONCE: a close that gave up waiting detaches it (HubRecCloseLocked),
    // and the test and the call must see the same pointer.
    if (InterlockedCompareExchange(&g_rec_active, 0, 0)) {
        EmusbkWavWriter* const w = *(EmusbkWavWriter* volatile*)&g_rec_writer;
        if (w) WavWriterPush(w, interleaved, n);
    }
    InterlockedExchange(&g_rec_busy, 0);
}

// A BUS RATE CHANGE STOPS THE TAKE (owner's rule, 2026-09-27). It used to
// roll to the next file at the new rate; now it does exactly what Stop does:
// the file is closed intact at the rate it declares, and the recorder goes
// back to ARMED, so the next Record starts the next numbered take at the new
// rate. The bus can now change rate on its own - it follows an externally
// clocked sink (EmuBusRateFollow) - and a recording should not carry on across
// that silently in a file the user did not start.
void HubRecOnBusRate(int rate) {
    if (rate <= 0) return;
    HubRecLock();
    if (g_rec_writer && rate != g_rec_rate) {
        HubRecCloseLocked();
        if (g_rec_base[0]) InterlockedExchange(&g_rec_state, EMUSBK_HUB_REC_ARMED);
        EMU_DBG_PRINTF("[emusbk_hub] recording stopped: bus rate %ld -> %d Hz\n",
                       (long)g_rec_rate, rate);
    }
    HubRecUnlock();
}

// Control side. Stop the audio path touching the writer, wait for it to
// leave, then the caller may close. Bounded: if the audio thread is
// wedged we would rather leak the writer than free it under a live push.
static int HubRecQuiesce(void) {
    InterlockedExchange(&g_rec_active, 0);
    for (int spin = 0; spin < 2000; spin++) {
        if (!InterlockedCompareExchange(&g_rec_busy, 0, 0)) return 1;
        EmuSleepMs(1);
    }
    EMU_DBG("[emusbk_hub] recorder: audio path did not leave its push "
            "window; leaking the writer rather than freeing it live\n");
    return 0;
}

// =====================================================================
// Master recorder — control API (see the tap near HubBusPull).
//
// Everything here runs on the caller's thread (the panel UI), never on
// the audio path. The one rule that matters: nothing frees the writer
// without HubRecQuiesce() first.
// =====================================================================

// Build "<base><n>.wav" from the chosen name. The user picks e.g.
// D:\takes\mix.wav and gets mix0.wav, mix1.wav, ... — the extension is
// stripped once at arm time so the number lands before it rather than
// after ("mix.wav1" would not open anywhere).
static void HubRecComposePath(int index, wchar_t* out, size_t cch) {
    _snwprintf_s(out, cch, _TRUNCATE, L"%ls%d.wav", g_rec_base, index);
}

// Advance past any take that already exists. The user asked for a
// simple increment, and this still increments — it just refuses to
// clobber an earlier recording, which is not a decision worth making
// silently on their behalf.
static int HubRecNextFreeIndex(int from) {
    wchar_t probe[MAX_PATH];
    for (int i = from; i < from + 10000; i++) {
        HubRecComposePath(i, probe, _countof(probe));
        if (!EmuFileExistsW(probe)) return i;
    }
    return from;
}

static void HubRecCloseLocked(void) {
    if (!g_rec_writer) return;
    // The quiesce's ANSWER decides (audit 2 H1). It was ignored, so a push
    // still inside its window after 2 s had the writer freed under it. On
    // 0 the writer is detached - the next take gets a new one - and
    // leaked, never closed: the take's file is left as it stands.
    const int quiet = HubRecQuiesce();
    EmusbkWavWriter* w = g_rec_writer;
    g_rec_writer = NULL;
    if (quiet) WavWriterClose(w);
}

extern "C" EMUSBK_HUB_API int __cdecl EmusbkHubRecArm(
        const wchar_t* base_path, int format) {
    if (!base_path || !*base_path) return -1;
    HubRecLock();

    HubRecCloseLocked();                 // re-arming replaces any old file

    wcsncpy_s(g_rec_base, _countof(g_rec_base), base_path, _TRUNCATE);
    // Strip a trailing .wav so the index goes before the extension.
    size_t n = wcslen(g_rec_base);
    if (n > 4 && _wcsicmp(g_rec_base + n - 4, L".wav") == 0) {
        g_rec_base[n - 4] = L'\0';
    }
    g_rec_format     = (format == EMUSBK_WAV_FLOAT32) ? EMUSBK_WAV_FLOAT32
                                                      : EMUSBK_WAV_PCM24;
    g_rec_next_index = HubRecNextFreeIndex(0);
    g_rec_path[0]    = L'\0';
    InterlockedExchange(&g_rec_state, EMUSBK_HUB_REC_ARMED);

    HubRecUnlock();
    return 0;
}

extern "C" EMUSBK_HUB_API void __cdecl EmusbkHubRecUnarm(void) {
    HubRecLock();
    HubRecCloseLocked();
    g_rec_base[0] = L'\0';
    g_rec_path[0] = L'\0';
    g_rec_next_index = 0;
    InterlockedExchange(&g_rec_state, EMUSBK_HUB_REC_IDLE);
    HubRecUnlock();
}

extern "C" EMUSBK_HUB_API int __cdecl EmusbkHubRecStart(void) {
    HubRecLock();
    if (!g_rec_base[0]) {                       // not armed
        HubRecUnlock();
        return -1;
    }
    HubRecCloseLocked();                        // previous take, if any

    // The bus rate is what the file must declare; recording is only
    // meaningful while the bus is actually running.
    int rate = 0;
    EmuRwLockEnterShared(&g_hub_lock);
    rate = g_hub_snapshot.bus_rate_hz;
    EmuRwLockLeaveShared(&g_hub_lock);
    if (rate <= 0) {
        HubRecUnlock();
        return -2;                              // hub not streaming
    }

    const int idx = HubRecNextFreeIndex(g_rec_next_index);
    HubRecComposePath(idx, g_rec_path, _countof(g_rec_path));

    EmusbkWavWriter* w = WavWriterOpen(g_rec_path, rate, 2,
                                       (EmusbkWavFormat)g_rec_format);
    if (!w) {
        g_rec_path[0] = L'\0';
        HubRecUnlock();
        return -3;                              // could not create file
    }
    g_rec_writer     = w;
    g_rec_rate       = rate;
    g_rec_next_index = idx + 1;
    InterlockedExchange(&g_rec_state, EMUSBK_HUB_REC_RECORDING);
    // Publish LAST: the audio path may start pushing the instant this
    // is set, so the writer must already be fully constructed.
    InterlockedExchange(&g_rec_active, 1);

    HubRecUnlock();
    return 0;
}

extern "C" EMUSBK_HUB_API void __cdecl EmusbkHubRecPause(int paused) {
    HubRecLock();
    if (g_rec_writer) {
        // Stop the audio path FIRST, so nothing new enters the ring, and
        // only then tell the writer to hold. The file stays open and the
        // ring keeps its contents, so resuming continues the same take
        // exactly where it left off.
        if (paused) {
            HubRecQuiesce();
            WavWriterSetPaused(g_rec_writer, 1);
            InterlockedExchange(&g_rec_state, EMUSBK_HUB_REC_PAUSED);
        } else {
            WavWriterSetPaused(g_rec_writer, 0);
            InterlockedExchange(&g_rec_state, EMUSBK_HUB_REC_RECORDING);
            InterlockedExchange(&g_rec_active, 1);
        }
    }
    HubRecUnlock();
}

extern "C" EMUSBK_HUB_API void __cdecl EmusbkHubRecStop(void) {
    HubRecLock();
    HubRecCloseLocked();
    // Stop returns to ARMED, not IDLE: the path is still chosen, so the
    // next Record starts the next numbered take without re-browsing.
    if (g_rec_base[0]) InterlockedExchange(&g_rec_state, EMUSBK_HUB_REC_ARMED);
    HubRecUnlock();
}

// The status EmusbkHubRecGetStatus returns, at full size; the status
// block (emusbk_hub_status_block.h) takes it from here too.
//
// `wait` = 0 never blocks and returns 0 when a control call holds the
// lock. Those calls keep it across a file close — hundreds of
// milliseconds, worst case seconds — and the supervisor, which publishes
// through this every pass, must not stall behind that. On 0, *out is
// incomplete and must not be used.
int HubComposeRecStatus(EmusbkHubRecStatus* out, int wait) {
    memset(out, 0, sizeof(*out));
    out->struct_size = sizeof(*out);
    out->state       = g_rec_state;
    out->format      = g_rec_format;
    out->rate        = g_rec_rate;
    out->next_index  = g_rec_next_index;
    // Under the lock: Stop and Arm free the writer on their own thread,
    // and a status poll racing them read a pointer on its way out.
    if (wait) {
        HubRecLock();
    } else if (!HubRecTryLock()) {
        return 0;
    }
    if (g_rec_writer) {
        WavWriterStats(g_rec_writer, &out->frames, &out->bytes, &out->dropped);
    }
    wcsncpy_s(out->path, _countof(out->path), g_rec_path, _TRUNCATE);
    HubRecUnlock();
    return 1;
}

extern "C" EMUSBK_HUB_API int __cdecl EmusbkHubRecGetStatus(
        EmusbkHubRecStatus* out) {
    if (!out) return -1;
    const unsigned int caller_size = out->struct_size;
    if (caller_size < sizeof(unsigned int)) return -1;

    EmusbkHubRecStatus s;
    HubComposeRecStatus(&s, 1);

    unsigned int copy = caller_size < sizeof(s) ? caller_size
                                                : (unsigned int)sizeof(s);
    memcpy(out, &s, copy);
    out->struct_size = caller_size;
    return 0;
}
