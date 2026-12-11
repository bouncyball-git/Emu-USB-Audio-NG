// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hubd_ipc.h — how the panel reaches emusbk_hubd.exe, the hub's
// own process (docs/windows-hubd-plan.md, step 4).
//
// Shared by emusbk_hubd.c (the server) and emusbk_panel_hubclient.c (the
// client), so the names and the message layout exist exactly once.
//
//   status      OUT through the status block (hub/emusbk_hub_status_block.h)
//   commands    IN over a named pipe, one request and one reply
//   nudge       IN through a named event - a routing edit must never wait
//               on a pipe, and a nudge carries no data
//   lifecycle   an instance mutex (is it running?) and a stop event
//
// All names are Local\ and the pipe name carries the session id: two users
// logged on at once each have their own service, and a pipe name, unlike a
// Local\ object, is machine-wide.

#ifndef EMUSBK_HUBD_IPC_H
#define EMUSBK_HUBD_IPC_H

#include <windows.h>
#include <stdio.h>       // _snwprintf_s
#include <string.h>      // memset (EmusbkHubdTransact)

#ifdef __cplusplus
extern "C" {
#endif

// Held (owned) by the service for its whole life.
#define EMUSBK_HUBD_INSTANCE_NAME  L"Local\\emusbk_hubd_v1"
// Manual-reset. Set it and the service stops the hub and exits. The setup
// sets it by this name too (Stop-EmuHubd, windows/EmuSetup.psm1): rename both.
#define EMUSBK_HUBD_STOP_NAME      L"Local\\emusbk_hubd_stop_v1"
// Auto-reset. Set it and the hub's supervisor runs a pass now, not in
// up to 500 ms - what EmusbkHubNudge does in-process.
#define EMUSBK_HUBD_WAKE_NAME      L"Local\\emusbk_hubd_wake_v1"
// \\.\pipe\emusbk_hub_v1_<session id>
#define EMUSBK_HUBD_PIPE_FMT       L"\\\\.\\pipe\\emusbk_hub_v1_%lu"

// The service drops a client that connects but does not send its request
// (or collect its reply) after this long, so a stuck client cannot hold the
// pipe's only instance.
#define EMUSBK_HUBD_PIPE_IO_MS     2000
// A request waits this long for the pipe to be free. It MUST exceed
// EMUSBK_HUBD_PIPE_IO_MS: equal, a call made behind a stuck client times
// out at the same moment the service lets that client go (measured: it
// failed with ERROR_PIPE_BUSY at 2016 ms).
#define EMUSBK_HUBD_PIPE_WAIT_MS   5000
// How long the panel waits for the REPLY. A RecStop drains and closes a
// file, which can take seconds, so this is generous - but bounded, so a
// wedged service cannot freeze the panel the way a wedged in-process call
// could.
#define EMUSBK_HUBD_PIPE_REPLY_MS  15000

#define EMUSBK_HUBD_PIPE_MAGIC     0x31504845UL        // "EHP1"

// One per EmuHubApi entry that CHANGES something. Reads go through the
// status block. Numbers are part of the protocol: never renumber.
#define EMUSBK_HUBD_OP_SET_LOAD_PROF  1   // arg: 0/1. Idempotent - see the server.
#define EMUSBK_HUBD_OP_REC_ARM        2   // arg: format, path: base name
#define EMUSBK_HUBD_OP_REC_UNARM      3
#define EMUSBK_HUBD_OP_REC_START      4
#define EMUSBK_HUBD_OP_REC_PAUSE      5   // arg: 0/1
#define EMUSBK_HUBD_OP_REC_STOP       6
// arg: the rate in Hz, path: the box's instance id. ONE attempt to win
// S/PDIF lock at that rate - the page's Apply on External (CLAUDE1.md, "Who
// owns the rate"). Never touches the stored SampleRate. Queued for the box
// thread, which sends it on its next pass if the box is idle and on
// External; the result is "queued", not "locked" - the page watches lock
// on the status block.
#define EMUSBK_HUBD_OP_BOX_RATE_ONESHOT 7
// RETIRED (2026-11-01): the panel measures itself now (emusbk_latcal.cpp);
// the numbers stay taken and the service answers UNSUPPORTED. Was: the
// latency calibration. START: path = the
// box's instance id; 0 started, -1 one already running. PROCEED leaves the
// level check and measures. CANCEL stops it. Progress and results are read
// from the calibration's own status block, never through the pipe.
#define EMUSBK_HUBD_OP_LATCAL_START   8
#define EMUSBK_HUBD_OP_LATCAL_PROCEED 9
#define EMUSBK_HUBD_OP_LATCAL_CANCEL  10
// path = the box's instance id. The box says its own name ("0404, 2") out
// of its outputs 1/2 (emusbk_identify.cpp). Returns once the voice is
// playing, with one of EMUSBK_IDENTIFY_*; the playing finishes on
// Identify's own thread.
#define EMUSBK_HUBD_OP_IDENTIFY       11
// RETIRED (2026-10-31): the firmware update runs in the panel now
// (emusbk_fwflash.cpp). The number stays taken; the service answers
// EMUSBK_HUBD_RESULT_UNSUPPORTED.
#define EMUSBK_HUBD_OP_FWUPDATE_START 12
#define EMUSBK_HUBD_OP_MAX            12

// EMUSBK_HUBD_OP_IDENTIFY's result.
#define EMUSBK_IDENTIFY_IN_STREAM    0    // mixed into what the hub plays to it
#define EMUSBK_IDENTIFY_OPENED       1    // the box was idle: opened, spoken, closed
#define EMUSBK_IDENTIFY_ALREADY    (-1)   // one is still speaking
#define EMUSBK_IDENTIFY_BAD        (-2)   // no instance id
#define EMUSBK_IDENTIFY_NO_VOICE   (-3)   // Windows' speech synthesis failed
#define EMUSBK_IDENTIFY_IN_USE     (-4)   // another program holds the box
#define EMUSBK_IDENTIFY_FAILED     (-5)   // anything else (gone, no memory)

// Results that are not the hub's own. The recorder's are small negatives
// (-1..-3, emusbk_hub.h); these stay clear of them.
#define EMUSBK_HUBD_RESULT_NO_SERVICE   (-100)   // no service answered
#define EMUSBK_HUBD_RESULT_UNSUPPORTED  (-101)   // its DLL lacks the export
#define EMUSBK_HUBD_RESULT_BAD_REQUEST  (-102)

// Fixed size both ways; the server rejects anything else.
typedef struct EmusbkHubdRequest {
    DWORD   magic;          // EMUSBK_HUBD_PIPE_MAGIC
    DWORD   size;           // sizeof(EmusbkHubdRequest)
    DWORD   op;             // EMUSBK_HUBD_OP_*
    LONG    arg;
    WCHAR   path[MAX_PATH]; // REC_ARM only; the server terminates it
} EmusbkHubdRequest;

typedef struct EmusbkHubdReply {
    DWORD   magic;
    DWORD   size;           // sizeof(EmusbkHubdReply)
    DWORD   op;             // echoes the request
    LONG    result;         // the export's return value, 0 for a void one
} EmusbkHubdReply;

// The pipe name for THIS session.
static __inline void EmusbkHubdPipeName(wchar_t* out, size_t cch) {
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) session = 0;
    _snwprintf_s(out, cch, _TRUNCATE, EMUSBK_HUBD_PIPE_FMT, session);
}

// One request, one reply, bounded both ways: EMUSBK_HUBD_PIPE_WAIT_MS for
// the pipe to be free, EMUSBK_HUBD_PIPE_REPLY_MS for the answer. 1 = *rp
// holds a well-formed reply to *rq. ONE copy for every client - the panel
// and the ASIO settings page both call this.
static __inline int EmusbkHubdTransact(const EmusbkHubdRequest* rq, EmusbkHubdReply* rp) {
    wchar_t name[64];
    EmusbkHubdPipeName(name, sizeof(name) / sizeof(name[0]));

    const ULONGLONG t0 = GetTickCount64();
    HANDLE h = INVALID_HANDLE_VALUE;
    for (;;) {
        h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_PIPE_BUSY) return 0;
        const ULONGLONG spent = GetTickCount64() - t0;
        if (spent >= EMUSBK_HUBD_PIPE_WAIT_MS) return 0;
        if (!WaitNamedPipeW(name, (DWORD)(EMUSBK_HUBD_PIPE_WAIT_MS - spent))) return 0;
    }

    int ok = 0;
    DWORD mode = PIPE_READMODE_MESSAGE;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ov.hEvent && SetNamedPipeHandleState(h, &mode, NULL, NULL)) {
        EmusbkHubdRequest copy = *rq;             // the API takes a non-const buffer
        DWORD ignored = 0;                        // the count comes from GetOverlappedResult
        BOOL r = TransactNamedPipe(h, &copy, sizeof(copy), rp, sizeof(*rp), &ignored, &ov);
        if (r || GetLastError() == ERROR_IO_PENDING) {
            if (!r && WaitForSingleObject(ov.hEvent, EMUSBK_HUBD_PIPE_REPLY_MS) != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
            }
            DWORD n = 0;
            ok = GetOverlappedResult(h, &ov, &n, TRUE) && n == sizeof(*rp);
        }
    }
    if (ov.hEvent) CloseHandle(ov.hEvent);
    CloseHandle(h);
    return ok && rp->magic == EMUSBK_HUBD_PIPE_MAGIC && rp->size == sizeof(*rp) &&
           rp->op == rq->op;
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_HUBD_IPC_H
