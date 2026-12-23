// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_fwupdate.c - "Update firmware..." on a device's menu.
//
// The dialog of a firmware update (the design is in emusbk_fwupdate_ipc.h,
// the protocol in engine/emusbk_fwupdate.h). It reads the .pkg the user
// picks, says whether it is an image we know, hands it to the flasher
// (emusbk_fwflash.cpp, in this process since the suite's split by job)
// through the job section, and shows the flasher's status block until the
// box is back.
//
// Only an image EmuFwFindImage knows - by SHA-256 - can be sent: a damaged or
// foreign file is refused here, and again by the flasher.

#include "emusbk_panel_internal.h"
#include "emusbk_panel_resource.h"
#include "emusbk_fwupdate_ipc.h"
#include "../../engine/emusbk_fwupdate.h"
#include "../../engine/emusbk_boxctl.h"     // EmuBoxReadFirmware: what the box runs now

#include <commctrl.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FW_TIMER_ID  1
#define FW_TIMER_MS  100

// A file this dialog accepts (up to EMU_FW_IMAGE_MAX) is copied whole into
// the job's image[EMUSBK_FWJOB_IMAGE_MAX]: the first may never outgrow the
// second (audit 3 F1). A compile error if it does - C without /std:c11, so
// the negative-array form rather than _Static_assert.
typedef char EmuFwJobHoldsAnyImage[(EMU_FW_IMAGE_MAX <= EMUSBK_FWJOB_IMAGE_MAX) ? 1 : -1];

typedef struct FwCtx {
    PanelState*        st;
    wchar_t            inst[128];
    wchar_t            label[64];
    wchar_t            path[512];          // the box's interface path
    unsigned           pid;
    unsigned char*     image;              // the file the user picked
    unsigned           image_len;
    const EmuFwImage*  known;              // what it is, or NULL
    EmuFirmwareInfo    now;                // what the box runs, read at open
    unsigned           hash;               // EmuFnv1aHashW(inst)
    int                busy;               // something has the box open (EmusbkFwBoxInUse)
    int                started;            // our START was accepted; the block is ours
    int                finished;           // DONE or FAILED seen
    HANDLE             map;
    const volatile EmusbkFwStatus* view;
    EmusbkFwStatus     snap;
} FwCtx;

static void FwSetText(HWND h, int id, const wchar_t* t) {
    wchar_t cur[400];
    GetDlgItemTextW(h, id, cur, (int)_countof(cur));
    if (wcscmp(cur, t) != 0) SetDlgItemTextW(h, id, t);
}

// A consistent copy of the block: the writer holds `seq` odd while it writes.
// The view is READ-ONLY, so plain loads only.
static int FwSnapshot(FwCtx* c) {
    if (!c->view) {
        if (!c->map) c->map = OpenFileMappingW(FILE_MAP_READ, FALSE, EMUSBK_FWUPDATE_SECTION_NAME);
        if (!c->map) return 0;
        c->view = (const volatile EmusbkFwStatus*)MapViewOfFile(
            c->map, FILE_MAP_READ, 0, 0, sizeof(EmusbkFwStatus));
        if (!c->view) return 0;
    }
    for (int i = 0; i < 20; i++) {
        const LONG a = c->view->seq;
        if (a & 1) { Sleep(0); continue; }
        MemoryBarrier();
        memcpy(&c->snap, (const void*)c->view, sizeof(c->snap));
        MemoryBarrier();
        if (c->view->seq == a && c->snap.struct_size == (LONG)sizeof(c->snap)) return 1;
    }
    return 0;
}

static int FwRunning(const FwCtx* c) {
    return c->started && !c->finished;
}

// The box is awaited back after the writing: closing stops nothing then (the
// flasher waits on its own thread, and the panel's Exit is still refused
// until it is over), so Close is allowed - only the writing keeps it shut.
static int FwCanClose(const FwCtx* c) {
    return !FwRunning(c) || c->snap.phase == EMUSBK_FW_RESTARTING;
}

static void FwButtons(HWND h, const FwCtx* c) {
    const int run = FwRunning(c);
    EnableWindow(GetDlgItem(h, IDC_FW_GO),     !run && !c->started && c->known != NULL &&
                                               !c->busy);
    EnableWindow(GetDlgItem(h, IDC_FW_BROWSE), !run && !c->started);
    // No way out while it writes: closing would not stop the flash (it runs
    // on the flasher's own thread), only hide it - and a half-written box is
    // the one outcome the user must see. Waiting for the box back is not
    // writing (FwCanClose).
    EnableWindow(GetDlgItem(h, IDCANCEL), FwCanClose(c));
}

static void FwShowCurrent(HWND h, const FwCtx* c) {
    wchar_t t[160];
    if (c->now.valid) {
        swprintf(t, _countof(t), L"This box runs firmware %d.%02d (built %02d.%02d.%04d).",
                 c->now.major, c->now.minor, c->now.day, c->now.month, c->now.year);
    } else {
        swprintf(t, _countof(t), L"This box's firmware version could not be read.");
    }
    FwSetText(h, IDC_FW_CURRENT, t);
}

// The line under the progress bar before an update: why it cannot start, or
// what pressing Update will do.
static void FwReadyMsg(HWND h, const FwCtx* c) {
    if (c->busy) {
        FwSetText(h, IDC_FW_MSG, L"This box is in use - close the program using it and "
                                 L"stop audio routed to it.");
    } else if (!c->known) {
        FwSetText(h, IDC_FW_MSG, L"");
    } else if (c->now.valid && c->now.major == c->known->major &&
               c->now.minor == c->known->minor) {
        FwSetText(h, IDC_FW_MSG, L"The box already runs this version: updating writes "
                                 L"the same firmware again.");
    } else {
        FwSetText(h, IDC_FW_MSG, L"Press Update to write it.");
    }
}

// 32 bytes as 64 upper-case hex digits.
static void FwHex(const unsigned char d[32], wchar_t out[65]) {
    for (int i = 0; i < 32; i++)
        swprintf(out + 2 * i, 3, L"%02X", d[i]);
}

// Read the file the user picked and say what it is.
static void FwLoad(HWND h, FwCtx* c, const wchar_t* file) {
    free(c->image);
    c->image     = NULL;
    c->image_len = 0;
    c->known     = NULL;
    SetDlgItemTextW(h, IDC_FW_FILE, file);
    FwReadyMsg(h, c);                      // no file yet: nothing to promise

    HANDLE f = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER sz;
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &sz)) {
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        FwSetText(h, IDC_FW_IMAGE, L"The file could not be read.");
        FwButtons(h, c);
        return;
    }
    if (sz.QuadPart <= 0 || sz.QuadPart > (LONGLONG)EMU_FW_IMAGE_MAX) {
        CloseHandle(f);
        FwSetText(h, IDC_FW_IMAGE, sz.QuadPart <= 0
                  ? L"The file is empty - it will not be sent."
                  : L"The file is too large to be a firmware image - it will not be sent.");
        FwButtons(h, c);
        return;
    }
    unsigned char* buf = (unsigned char*)malloc((size_t)sz.QuadPart);
    DWORD got = 0;
    const BOOL ok = buf && ReadFile(f, buf, (DWORD)sz.QuadPart, &got, NULL) &&
                    got == (DWORD)sz.QuadPart;
    CloseHandle(f);
    if (!ok) {
        free(buf);
        FwSetText(h, IDC_FW_IMAGE, L"The file could not be read.");
        FwButtons(h, c);
        return;
    }
    c->image     = buf;
    c->image_len = (unsigned)got;
    c->known     = EmuFwFindImage(buf, got);

    // The file's own SHA-256, shown under the verdict, so it can be compared
    // by eye with the one in the text above.
    unsigned char d[32];
    wchar_t sha[65];
    EmuFwSha256(buf, got, d);
    FwHex(d, sha);
    wchar_t t[200];
    if (!c->known) {
        swprintf(t, _countof(t),
                 L"SHA-256 does NOT match a known firmware - it will not be sent.\n%ls", sha);
    } else {
        swprintf(t, _countof(t), L"SHA-256 OK: E-MU USB Audio firmware %d.%02d (built %02d.%02d.%04d).\n%ls",
                 c->known->major, c->known->minor, c->known->day, c->known->month,
                 c->known->year, sha);
    }
    FwReadyMsg(h, c);
    FwSetText(h, IDC_FW_IMAGE, t);
    FwButtons(h, c);
}

static void FwBrowse(HWND h, FwCtx* c) {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = h;
    // Any file name: what a file IS is decided by its SHA-256 alone
    // (EmuFwFindImage), never by its name or extension.
    ofn.lpstrFilter = L"All files (*.*)\0*.*\0";
    ofn.lpstrFile   = file;
    ofn.nMaxFile    = (DWORD)_countof(file);
    ofn.lpstrTitle  = L"Choose the firmware file";
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&ofn)) FwLoad(h, c, file);
}

static void FwGo(HWND h, FwCtx* c) {
    if (!c->known || !c->image) return;
    wchar_t q[600];
    swprintf(q, _countof(q),
        L"Write firmware %d.%02d to %ls?\n\n"
        L"- Close any program using this box, and stop audio routed to it.\n"
        L"- Do not disconnect or switch off the box until the update is done - "
        L"about ten seconds. Its firmware would be left incomplete.\n"
        L"- The box restarts at the end, and its settings are sent to it again.",
        c->known->major, c->known->minor, c->label[0] ? c->label : L"this box");
    if (MessageBoxW(h, q, L"Update firmware", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
        return;
    }

    // THE JOB: the flasher copies the image out before it returns, so the
    // section lives only for the call.
    HANDLE jm = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                   (DWORD)sizeof(EmusbkFwJob), EMUSBK_FWJOB_SECTION_NAME);
    EmusbkFwJob* job = jm ? (EmusbkFwJob*)MapViewOfFile(jm, FILE_MAP_ALL_ACCESS, 0, 0,
                                                       sizeof(EmusbkFwJob)) : NULL;
    if (!job) {
        if (jm) CloseHandle(jm);
        FwSetText(h, IDC_FW_MSG, L"Could not prepare the firmware for writing.");
        return;
    }
    job->struct_size = (LONG)sizeof(EmusbkFwJob);
    job->image_len   = (LONG)c->image_len;
    wcsncpy_s(job->instance_id, _countof(job->instance_id), c->inst, _TRUNCATE);
    memcpy(job->image, c->image, c->image_len);

    const LONG r = (LONG)EmusbkFwUpdateStart(c->inst, (int)c->image_len);
    UnmapViewOfFile(job);
    CloseHandle(jm);

    const wchar_t* why = NULL;
    switch (r) {
    case EMUSBK_FW_START_OK:
        c->started  = 1;
        c->finished = 0;
        memset(&c->snap, 0, sizeof(c->snap));
        SendDlgItemMessageW(h, IDC_FW_PROGRESS, PBM_SETRANGE32, 0, 1);
        SendDlgItemMessageW(h, IDC_FW_PROGRESS, PBM_SETPOS, 0, 0);
        FwSetText(h, IDC_FW_MSG, L"Preparing the box\x2026");
        break;
    case EMUSBK_FW_START_RUNNING:   why = L"An update is already running."; break;
    case EMUSBK_FW_START_NO_JOB:    why = L"The firmware was not handed over. Try again."; break;
    case EMUSBK_FW_START_UNKNOWN:   why = L"This firmware image is not one we know."; break;
    case EMUSBK_FW_START_MODEL:     why = L"This firmware is not for this model."; break;
    case EMUSBK_FW_START_NOT_FOUND: why = L"The box is not connected."; break;
    case EMUSBK_FW_START_IN_USE:    why = L"This box is in use - close the program using it and "
                                          L"stop audio routed to it, then try again."; break;
    case EMUSBK_FW_START_MEMBER:    why = L"This box is a member of an aggregate - take it out "
                                          L"of the aggregate first."; break;
    default: {
        static wchar_t m[96];
        swprintf(m, _countof(m), L"Could not start the update (%ld).", r);
        why = m;
        break;
    }
    }
    if (why) FwSetText(h, IDC_FW_MSG, why);
    FwButtons(h, c);
}

static void FwTick(HWND h, FwCtx* c) {
    // Before an update: a DAW or a route can take the box while this dialog
    // is open, and give it back. Update follows (EmusbkFwBoxInUse).
    if (!c->started) {
        const int busy = EmusbkFwBoxInUse(c->hash);
        if (busy != c->busy) {
            c->busy = busy;
            FwReadyMsg(h, c);
            FwButtons(h, c);
        }
        return;
    }
    if (!FwRunning(c)) return;
    if (!FwSnapshot(c)) return;
    // The block belongs to whichever box was updated last; only ours counts.
    if (_wcsicmp(c->snap.instance_id, c->inst) != 0) return;

    if (c->snap.parts_total > 0) {
        SendDlgItemMessageW(h, IDC_FW_PROGRESS, PBM_SETRANGE32, 0, c->snap.parts_total);
        SendDlgItemMessageW(h, IDC_FW_PROGRESS, PBM_SETPOS, c->snap.parts_done, 0);
    }
    wchar_t m[300];
    if (c->snap.phase == EMUSBK_FW_WRITING && c->snap.parts_total > 0) {
        swprintf(m, _countof(m), L"%ls (%ld%%)", c->snap.message,
                 (long)((100LL * c->snap.parts_done) / c->snap.parts_total));
        FwSetText(h, IDC_FW_MSG, m);
    } else {
        FwSetText(h, IDC_FW_MSG, c->snap.message);
    }
    FwButtons(h, c);                          // Close comes back once the writing is over (FwCanClose)
    if (c->snap.phase == EMUSBK_FW_DONE || c->snap.phase == EMUSBK_FW_FAILED) {
        c->finished = 1;
        if (c->snap.phase == EMUSBK_FW_DONE && c->snap.version_after >= 0) {
            c->now.valid = 1;
            c->now.major = (int)((c->snap.version_after >> 8) & 0xFF);
            c->now.minor = (int)(c->snap.version_after & 0xFF);
            if (c->known) {
                c->now.day   = c->known->day;
                c->now.month = c->known->month;
                c->now.year  = c->known->year;
            }
            FwShowCurrent(h, c);
        }
        if (c->snap.phase == EMUSBK_FW_FAILED && !c->snap.box_intact) {
            MessageBeep(MB_ICONERROR);
        }
        // A failure can be retried from here - after a half-written one
        // that is the advice. The message stays; Update and Browse come
        // back, and the in-use check resumes (FwTick's first branch).
        if (c->snap.phase == EMUSBK_FW_FAILED) {
            c->started  = 0;
            c->finished = 0;
            c->busy     = 0;
        }
        FwButtons(h, c);
    }
}

static INT_PTR CALLBACK FwProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    FwCtx* c = (FwCtx*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        c = (FwCtx*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)c);
        // The version and SHA-256 come from the table of known images, so
        // the text names exactly what EmuFwFindImage accepts.
        const EmuFwImage* latest = EmuFwLatestImage();
        wchar_t sha[65];
        FwHex(latest->sha256, sha);
        wchar_t info[500];
        swprintf(info, _countof(info),
            L"Write E-MU firmware to %ls. Choose the firmware file to flash.\n\n"
            L"The latest firmware in the wild is v%d.%02d, SHA-256:\n%ls",
            c->label[0] ? c->label : L"this box", latest->major, latest->minor, sha);
        SetDlgItemTextW(h, IDC_FW_INFO, info);
        (void)EmuBoxReadFirmware(c->path, &c->now);
        FwShowCurrent(h, c);
        FwSetText(h, IDC_FW_IMAGE, L"No file chosen.");
        c->busy = EmusbkFwBoxInUse(c->hash);
        FwReadyMsg(h, c);
        FwButtons(h, c);
        SetTimer(h, FW_TIMER_ID, FW_TIMER_MS, NULL);
        return TRUE;
    }
    case WM_TIMER:
        if (c && wp == FW_TIMER_ID) FwTick(h, c);
        return TRUE;
    case WM_COMMAND:
        if (!c) return FALSE;
        switch (LOWORD(wp)) {
        case IDC_FW_BROWSE: FwBrowse(h, c); return TRUE;
        case IDC_FW_GO:     FwGo(h, c);     return TRUE;
        case IDCANCEL:
            if (!FwCanClose(c)) return TRUE; // Esc and the title bar's X too
            KillTimer(h, FW_TIMER_ID);
            EndDialog(h, 0);
            return TRUE;
        default:
            return FALSE;
        }
    default:
        return FALSE;
    }
}

void FwUpdateDialog(HWND owner, PanelState* st, int dev_index) {
    if (!st || dev_index < 0 || dev_index >= st->m.n_devs) return;
    FwCtx* c = (FwCtx*)calloc(1, sizeof(FwCtx));
    if (!c) return;
    c->st  = st;
    c->pid = st->m.devs[dev_index].pid;
    wcsncpy_s(c->inst,  _countof(c->inst),  st->m.devs[dev_index].instance_id, _TRUNCATE);
    c->hash = EmuFnv1aHashW(c->inst);
    wcsncpy_s(c->path,  _countof(c->path),  st->m.devs[dev_index].interface_path, _TRUNCATE);
    wcsncpy_s(c->label, _countof(c->label), st->m.dev_label[dev_index], _TRUNCATE);
    DialogBoxParamW((HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE),
                    MAKEINTRESOURCEW(IDD_DLG_FWUPDATE), owner, FwProc, (LPARAM)c);
    if (c->view) UnmapViewOfFile((LPCVOID)c->view);
    if (c->map) CloseHandle(c->map);
    free(c->image);
    free(c);
}
