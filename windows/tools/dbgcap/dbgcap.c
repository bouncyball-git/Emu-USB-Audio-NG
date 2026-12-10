// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// dbgcap.exe - capture OutputDebugString traffic to a file.
//
// Why this exists
// ---------------
// emusbk_asio.dll is built with EMU_DEBUG, so it already narrates every
// decision a host makes it take: canSampleRate / setSampleRate with the
// requested value, createBuffers with the size and channel count, alt
// selection, kAsioResetRequest, the engine's URB errors. All of it goes to
// OutputDebugStringA, and until now nothing was listening — so every
// question of the form "what did the DAW actually ask for?" ended in
// reconstruction from end state. That is how a rate-change investigation
// turns into guesswork about which button did what.
//
// Windows exposes exactly one system-wide OutputDebugString channel, via a
// 4 KB shared section plus two events. A single reader drains it. This is
// that reader: no drivers, no symbols, no elevation beyond what the
// section's ACL requires.
//
// Usage:
//   dbgcap.exe [-o out.log] [-f SUBSTR] [-q] [-s SECONDS]
//     -o  file to append to (default dbgcap.log)
//     -f  only keep lines containing SUBSTR (case-insensitive); repeatable
//     -q  quiet: file only, nothing echoed to the console
//     -s  stop after SECONDS (default: run until Ctrl-C)
//
// Only ONE process on the machine can hold the debug channel. If DebugView
// or a debugger is running, this exits saying so rather than silently
// capturing nothing — a capture tool that quietly records an empty file is
// worse than no capture tool.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// Layout of DBWIN_BUFFER: the writing process's PID, then the string.
typedef struct {
    DWORD pid;
    char  data[4096 - sizeof(DWORD)];
} DbWinBuffer;

#define MAX_FILTERS 8

static volatile BOOL g_stop = FALSE;

static BOOL WINAPI CtrlHandler(DWORD type) {
    (void)type;
    g_stop = TRUE;          // let the loop exit and flush the file
    return TRUE;
}

// Case-insensitive substring search — the filters are for human use, and
// nobody wants to remember whether the driver logs "setSampleRate" or
// "SetSampleRate".
static int ContainsNoCase(const char* hay, const char* needle) {
    size_t nl = strlen(needle);
    if (nl == 0) return 1;
    for (const char* p = hay; *p; p++) {
        if (_strnicmp(p, needle, nl) == 0) return 1;
    }
    return 0;
}

int main(int argc, char** argv) {
    const char* out_path = "dbgcap.log";
    const char* filters[MAX_FILTERS];
    int  n_filters = 0;
    int  quiet     = 0;
    int  seconds   = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc)      out_path = argv[++i];
        else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            if (n_filters < MAX_FILTERS) filters[n_filters++] = argv[++i];
        }
        else if (strcmp(argv[i], "-q") == 0)                 quiet = 1;
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) seconds = atoi(argv[++i]);
        else {
            printf("usage: dbgcap [-o out.log] [-f SUBSTR] [-q] [-s SECONDS]\n");
            return 2;
        }
    }

    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    // The two events and the section are the documented, fixed names of the
    // OutputDebugString channel. DATA_READY is signalled by the writer;
    // BUFFER_READY must be signalled back by us or every writer blocks for
    // 10 s. Getting that wrong would hang whatever we were trying to watch,
    // which is why the ack is unconditional below.
    HANDLE buffer_ready = CreateEventA(NULL, FALSE, FALSE, "DBWIN_BUFFER_READY");
    HANDLE data_ready   = CreateEventA(NULL, FALSE, FALSE, "DBWIN_DATA_READY");
    if (!buffer_ready || !data_ready) {
        fprintf(stderr, "dbgcap: cannot create the debug events (err %lu)\n", GetLastError());
        return 1;
    }
    // ERROR_ALREADY_EXISTS on DATA_READY means someone else owns the
    // channel. Say so; do not pretend to capture.
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        fprintf(stderr,
                "dbgcap: another debug listener is already running (DebugView, or a\n"
                "        debugger attached to something). Windows allows only one.\n"
                "        Close it and retry.\n");
        return 1;
    }

    HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                    0, sizeof(DbWinBuffer), "DBWIN_BUFFER");
    if (!map) {
        fprintf(stderr, "dbgcap: cannot create DBWIN_BUFFER (err %lu)\n", GetLastError());
        return 1;
    }
    DbWinBuffer* buf = (DbWinBuffer*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (!buf) {
        fprintf(stderr, "dbgcap: cannot map DBWIN_BUFFER (err %lu)\n", GetLastError());
        return 1;
    }

    FILE* f = fopen(out_path, "ab");
    if (!f) {
        fprintf(stderr, "dbgcap: cannot open %s for append\n", out_path);
        return 1;
    }

    SYSTEMTIME st0;
    GetLocalTime(&st0);
    fprintf(f, "\n==== dbgcap start %04d-%02d-%02d %02d:%02d:%02d ====\n",
            st0.wYear, st0.wMonth, st0.wDay, st0.wHour, st0.wMinute, st0.wSecond);
    fflush(f);
    if (!quiet) {
        printf("dbgcap: capturing to %s", out_path);
        if (n_filters) {
            printf(" (filters:");
            for (int i = 0; i < n_filters; i++) printf(" \"%s\"", filters[i]);
            printf(")");
        }
        if (seconds) printf(", %d s", seconds);
        printf(". Ctrl-C to stop.\n");
    }

    const DWORD t_end = seconds ? (GetTickCount() + (DWORD)seconds * 1000u) : 0;
    long kept = 0, seen = 0;

    SetEvent(buffer_ready);        // tell writers the buffer is free

    while (!g_stop) {
        DWORD w = WaitForSingleObject(data_ready, 200);
        if (w == WAIT_TIMEOUT) {
            if (t_end && (long)(GetTickCount() - t_end) >= 0) break;
            continue;
        }
        if (w != WAIT_OBJECT_0) break;

        // Copy out BEFORE acking: once BUFFER_READY is signalled the next
        // writer may overwrite this content.
        DWORD pid = buf->pid;
        char  line[sizeof(buf->data) + 1];
        memcpy(line, buf->data, sizeof(buf->data));
        line[sizeof(buf->data)] = '\0';
        SetEvent(buffer_ready);

        seen++;

        // Trim the trailing newline the writer usually includes, so the
        // timestamp prefix stays aligned.
        size_t len = strlen(line);
        while (len && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;

        if (n_filters) {
            int hit = 0;
            for (int i = 0; i < n_filters && !hit; i++) hit = ContainsNoCase(line, filters[i]);
            if (!hit) continue;
        }

        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(f, "%02d:%02d:%02d.%03d [%5lu] %s\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, pid, line);
        fflush(f);          // a crash mid-capture must not lose the evidence
        if (!quiet) {
            printf("%02d:%02d:%02d.%03d [%5lu] %s\n",
                   st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, pid, line);
            fflush(stdout);
        }
        kept++;

        if (t_end && (long)(GetTickCount() - t_end) >= 0) break;
    }

    fprintf(f, "==== dbgcap stop: %ld line(s) kept of %ld seen ====\n", kept, seen);
    fclose(f);
    if (!quiet) printf("dbgcap: %ld line(s) kept of %ld seen -> %s\n", kept, seen, out_path);
    return 0;
}
