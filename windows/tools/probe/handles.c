// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// handles.c - what kernel objects a process holds, by type, and every name
// that looks like a device. For the hub-service plan's step 8: prove the
// panel holds no USB device or bridge driver handle while audio plays.
//
// NtQuerySystemInformation(SystemExtendedHandleInformation) lists every
// handle on the machine; each one of the target's is duplicated in, its TYPE
// asked (never hangs), and a File's NAME asked on a worker thread with a
// timeout - a pipe with no peer can block that query for ever. A timed-out
// worker is LEAKED, never terminated.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

typedef LONG NTSTATUS;
#define NT_OK(s) ((s) >= 0)

typedef struct {
    PVOID  Object;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR HandleValue;
    ULONG  GrantedAccess;
    USHORT CreatorBackTraceIndex;
    USHORT ObjectTypeIndex;
    ULONG  HandleAttributes;
    ULONG  Reserved;
} SYS_HANDLE_ENTRY;

typedef struct {
    ULONG_PTR NumberOfHandles;
    ULONG_PTR Reserved;
    SYS_HANDLE_ENTRY Handles[1];
} SYS_HANDLE_INFO_EX;

typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } UNI_STR;
typedef struct { UNI_STR Name; ULONG pad[22]; } OBJ_TYPE_INFO;   // name first

typedef NTSTATUS (NTAPI *PFN_NtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS (NTAPI *PFN_NtQueryObject)(HANDLE, ULONG, PVOID, ULONG, PULONG);

static PFN_NtQuerySystemInformation g_qsi;
static PFN_NtQueryObject            g_qo;

#define SystemExtendedHandleInformation 64
#define ObjectNameInformation            1
#define ObjectTypeInformation            2

// One query's own state. A worker that does not answer in time is left
// running, so it must share NOTHING with later queries: it once wrote its
// name into the next query's buffer and set that query's flag, reporting
// one handle under another's name. It also queries its OWN duplicate, so
// the caller closing its handle cannot hand the stuck query a reused one.
// Whichever side finishes last frees it.
typedef struct {
    HANDLE        h;
    wchar_t       buf[1024];
    volatile LONG ok;
    volatile LONG refs;
} NameJob;

static void NameJobRelease(NameJob* j) {
    if (InterlockedDecrement(&j->refs) == 0) { CloseHandle(j->h); free(j); }
}

static DWORD WINAPI NameProc(LPVOID p) {
    NameJob* j = (NameJob*)p;
    BYTE buf[2048];
    ULONG len = 0;
    memset(buf, 0, sizeof(buf));
    if (NT_OK(g_qo(j->h, ObjectNameInformation, buf, sizeof(buf), &len))) {
        const UNI_STR* u = (const UNI_STR*)buf;
        if (u->Buffer && u->Length) {
            size_t n = u->Length / sizeof(wchar_t);
            if (n > 1023) n = 1023;
            wmemcpy(j->buf, u->Buffer, n);
            j->buf[n] = L'\0';
            InterlockedExchange(&j->ok, 1);
        }
    }
    NameJobRelease(j);
    return 0;
}

// 1 = *out holds the name. A query that does not answer in `ms` is left
// running (the thread is leaked, never terminated) and reported as unknown.
static int NameOf(HANDLE h, wchar_t* out, size_t cch, DWORD ms) {
    NameJob* j = (NameJob*)calloc(1, sizeof(*j));
    if (!j) return 0;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &j->h,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) { free(j); return 0; }
    j->refs = 2;
    HANDLE t = CreateThread(NULL, 0, NameProc, j, 0, NULL);
    if (!t) { CloseHandle(j->h); free(j); return 0; }
    const DWORD w = WaitForSingleObject(t, ms);
    CloseHandle(t);                 // closing the handle does not stop the thread
    const int ok = (w == WAIT_OBJECT_0) && InterlockedCompareExchange(&j->ok, 0, 0);
    if (ok) wcsncpy_s(out, cch, j->buf, _TRUNCATE);
    NameJobRelease(j);
    return ok;
}

// A DEVICE OBJECT, i.e. anything that is not an ordinary file on a disk or
// a share. Keywords cannot do this job: a USB device interface opens as
// \Device\0000009f - no name to match - while the repo path itself contains
// "emu-usb", which is how the first version of this counted three disk files
// as devices. So: everything that is not HarddiskVolume / Mup is listed, and
// the reader judges.
static int Interesting(const wchar_t* name) {
    if (wcsncmp(name, L"\\Device\\HarddiskVolume", 22) == 0) return 0;
    if (wcsncmp(name, L"\\Device\\Mup", 11) == 0) return 0;
    return 1;
}

// THE RULE step 8 asserts, and what the EXIT CODE reports: audio. A box
// opens as an unnamed device object (`\Device\0000009f`), the bridge driver
// by name, and MMCSS hands out one handle per thread that joined it. Listing
// every non-disk handle is for the reader; `DeviceApi`, `CNG` and `KsecDD`
// are PnP enumeration and crypto, which the panel legitimately uses - so
// counting those as a violation made a clean panel exit 1 (measured against
// a real DAW, 2026-09-19).
static int AudioHandle(const wchar_t* name) {
    if (wcsstr(name, L"EmusbkBridge")) return 1;
    if (wcsstr(name, L"\\Device\\MMCSS")) return 1;
    if (wcsncmp(name, L"\\Device\\", 8) == 0) {
        const wchar_t* p = name + 8;            // \Device\0000009f - a device object
        int hex = 0;
        while (*p && iswxdigit(*p)) { p++; hex++; }
        if (hex >= 6 && *p == L'\0') return 1;
    }
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { wprintf(L"usage: handles <pid>\n"); return 2; }
    const DWORD pid = (DWORD)_wtoi(argv[1]);

    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    g_qsi = (PFN_NtQuerySystemInformation)(void*)GetProcAddress(nt, "NtQuerySystemInformation");
    g_qo  = (PFN_NtQueryObject)(void*)GetProcAddress(nt, "NtQueryObject");
    if (!g_qsi || !g_qo) { wprintf(L"ntdll entries missing\n"); return 3; }

    HANDLE proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
    if (!proc) { wprintf(L"OpenProcess(%lu) failed: %lu\n", pid, GetLastError()); return 4; }

    ULONG cap = 1u << 20;
    BYTE* buf = NULL;
    NTSTATUS st;
    for (;;) {
        free(buf);
        buf = (BYTE*)malloc(cap);
        if (!buf) { wprintf(L"out of memory\n"); return 5; }
        ULONG need = 0;
        st = g_qsi(SystemExtendedHandleInformation, buf, cap, &need);
        if (NT_OK(st)) break;
        if (cap > (1u << 28)) { wprintf(L"handle list too large\n"); return 6; }
        cap *= 2;
    }

    const SYS_HANDLE_INFO_EX* info = (const SYS_HANDLE_INFO_EX*)buf;
    int n_total = 0, n_device = 0, n_unknown = 0;
    wprintf(L"pid %lu\n", pid);
    for (ULONG_PTR i = 0; i < info->NumberOfHandles; i++) {
        const SYS_HANDLE_ENTRY* e = &info->Handles[i];
        if ((DWORD)e->UniqueProcessId != pid) continue;
        n_total++;

        HANDLE dup = NULL;
        if (!DuplicateHandle(proc, (HANDLE)e->HandleValue, GetCurrentProcess(),
                             &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) continue;

        BYTE tbuf[1024];
        ULONG tlen = 0;
        wchar_t type[128] = L"?";
        memset(tbuf, 0, sizeof(tbuf));
        if (NT_OK(g_qo(dup, ObjectTypeInformation, tbuf, sizeof(tbuf), &tlen))) {
            const OBJ_TYPE_INFO* ti = (const OBJ_TYPE_INFO*)tbuf;
            if (ti->Name.Buffer && ti->Name.Length) {
                size_t n = ti->Name.Length / sizeof(wchar_t);
                if (n > 127) n = 127;
                wmemcpy(type, ti->Name.Buffer, n);
                type[n] = L'\0';
            }
        }
        if (_wcsicmp(type, L"File") == 0) {
            wchar_t name[1024];
            if (NameOf(dup, name, 1024, 200)) {
                if (Interesting(name)) {
                    const int audio = AudioHandle(name);
                    if (audio) n_device++;
                    wprintf(L"  %ls  %ls\n", audio ? L"AUDIO      " : L"non-disk   ", name);
                }
            } else {
                n_unknown++;   // a pipe with no peer, typically
            }
        }
        CloseHandle(dup);
    }
    wprintf(L"handles %d, AUDIO handles (a box, the bridge driver or MMCSS) %d, "
            L"File handles whose name did not answer %d\n",
            n_total, n_device, n_unknown);
    CloseHandle(proc);
    // The leaked name workers (if any) make a clean return unsafe - and
    // ExitProcess does not flush the CRT, so this must.
    fflush(stdout);
    ExitProcess(n_device == 0 ? 0 : 1);
}
