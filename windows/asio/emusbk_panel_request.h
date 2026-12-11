// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_request.h
//
// "OPEN THIS BOX'S PAGE" - how an ASIO host's settings button reaches the
// control panel (docs/hub-move-plan.md, step 5).
//
// A DAW's IASIO::controlPanel() does not run a dialog in the DAW any more:
// the driver asks the panel (emusbk_panel.exe, one instance per user
// session) to open the page and returns at once. If no panel runs, the
// driver starts one from its own folder with the request on the command
// line; a panel started that way comes up in the tray and opens only the
// page. A second panel started while one runs passes its request to the
// first and exits.
//
// The request travels as WM_COPYDATA to the panel's main window: one
// fixed-size struct, checked for its magic, size and kind and with a
// terminated id before the panel acts on it. The panel only queues it in
// the handler and opens the page from its own message loop - never inside
// the sender's SendMessage, which would keep the DAW's thread waiting for
// as long as the page stays open.
//
// Shared by the DLL (the sender) and the panel (the receiver, and the
// forwarder of a second instance's request), so the window it looks for,
// the switches and the layout have one copy.

#ifndef EMUSBK_PANEL_REQUEST_H
#define EMUSBK_PANEL_REQUEST_H

#include <windows.h>
#include <string.h>
#include <wchar.h>

// The panel's main window: a dialog (#32770) with this caption.
#define EMUSBK_PANEL_WNDCLASS_W   L"#32770"
#define EMUSBK_PANEL_CAPTION_W    L"Emusbk Control Panel"
// Beside the DLL in the install folder.
#define EMUSBK_PANEL_EXE_W        L"emusbk_panel.exe"

// Command-line forms: emusbk_panel.exe --open-box "<instance id>"
//                     emusbk_panel.exe --open-aggregate "<name>"
//                     emusbk_panel.exe --open-router "<endpoint name>"
//                     emusbk_panel.exe --open-endpoint "<endpoint name>"
// and, from a driver, --asked-by <pid> (requester_pid below).
#define EMUSBK_PANEL_ARG_OPEN_BOX_W      L"--open-box"
#define EMUSBK_PANEL_ARG_OPEN_AGG_W      L"--open-aggregate"
#define EMUSBK_PANEL_ARG_OPEN_ROUTER_W   L"--open-router"
#define EMUSBK_PANEL_ARG_OPEN_ENDPOINT_W L"--open-endpoint"
#define EMUSBK_PANEL_ARG_ASKED_BY_W      L"--asked-by"

#define EMUSBK_PANEL_OPEN_MAGIC   0x4F504D45ul      // 'EMPO', COPYDATASTRUCT.dwData
#define EMUSBK_PANEL_OPEN_BOX     1ul               // id = the box's USB instance id
#define EMUSBK_PANEL_OPEN_AGG     2ul               // id = the aggregate's name
// The panel on its Router tab. What a virtual endpoint's button sent until
// it had a page of its own (ASIO 1.0.2.132); still honoured, for a DAW
// holding an older driver. id = the endpoint's name.
#define EMUSBK_PANEL_OPEN_ROUTER  3ul
// A virtual endpoint's own settings page (owner, 2026-11-02). id = its name.
#define EMUSBK_PANEL_OPEN_ENDPOINT 4ul

static __inline int EmusbkPanelRequestKindValid(unsigned long kind) {
    return kind == EMUSBK_PANEL_OPEN_BOX || kind == EMUSBK_PANEL_OPEN_AGG ||
           kind == EMUSBK_PANEL_OPEN_ROUTER || kind == EMUSBK_PANEL_OPEN_ENDPOINT;
}

// The command-line switch for a request kind.
static __inline const wchar_t* EmusbkPanelRequestSwitch(unsigned long kind) {
    return kind == EMUSBK_PANEL_OPEN_AGG      ? EMUSBK_PANEL_ARG_OPEN_AGG_W
         : kind == EMUSBK_PANEL_OPEN_ROUTER   ? EMUSBK_PANEL_ARG_OPEN_ROUTER_W
         : kind == EMUSBK_PANEL_OPEN_ENDPOINT ? EMUSBK_PANEL_ARG_OPEN_ENDPOINT_W
                                              : EMUSBK_PANEL_ARG_OPEN_BOX_W;
}

typedef struct EmusbkPanelOpenRequest {
    unsigned long size;            // sizeof(EmusbkPanelOpenRequest)
    unsigned long kind;            // EMUSBK_PANEL_OPEN_BOX / _AGG / _ROUTER / _ENDPOINT
    unsigned long requester_pid;   // the asking process (a DAW), 0 if none
    unsigned long reserved;
    wchar_t       id[128];         // terminated
} EmusbkPanelOpenRequest;

// The running panel's main window, or NULL.
static __inline HWND EmusbkPanelFindWindow(void) {
    return FindWindowW(EMUSBK_PANEL_WNDCLASS_W, EMUSBK_PANEL_CAPTION_W);
}

// A request filled in and checked: 1 = usable. An id that does not fit, or
// that holds a quote (it travels quoted on a command line), is refused.
static __inline int EmusbkPanelRequestMake(EmusbkPanelOpenRequest* rq,
                                           unsigned long kind, const wchar_t* id,
                                           unsigned long requester_pid) {
    if (!rq) return 0;
    memset(rq, 0, sizeof(*rq));
    if (!EmusbkPanelRequestKindValid(kind)) return 0;
    if (!id || !id[0] || wcslen(id) >= sizeof(rq->id) / sizeof(rq->id[0])) return 0;
    if (wcschr(id, L'"')) return 0;
    rq->size          = (unsigned long)sizeof(*rq);
    rq->kind          = kind;
    rq->requester_pid = requester_pid;
    wcsncpy_s(rq->id, sizeof(rq->id) / sizeof(rq->id[0]), id, _TRUNCATE);
    return 1;
}

// Hand a request to the panel window `w`. 1 = the panel took it. The
// panel's process is allowed to take the foreground first, so the page it
// opens comes to the front rather than flashing in the taskbar. Bounded:
// a hung panel costs the caller at most `timeout_ms`.
static __inline int EmusbkPanelRequestSend(HWND w, const EmusbkPanelOpenRequest* rq,
                                           UINT timeout_ms) {
    if (!w || !rq) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid) AllowSetForegroundWindow(pid);
    COPYDATASTRUCT cds;
    cds.dwData = EMUSBK_PANEL_OPEN_MAGIC;
    cds.cbData = (DWORD)sizeof(*rq);
    cds.lpData = (PVOID)rq;
    DWORD_PTR res = 0;
    if (!SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cds,
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, timeout_ms, &res)) {
        return 0;
    }
    return res == TRUE;
}

// The receiver's check of what arrived: 1 = a well-formed request, copied
// to *out with its id terminated.
static __inline int EmusbkPanelRequestRead(const COPYDATASTRUCT* cds,
                                           EmusbkPanelOpenRequest* out) {
    if (!cds || !out || cds->dwData != EMUSBK_PANEL_OPEN_MAGIC) return 0;
    if (cds->cbData != sizeof(*out) || !cds->lpData) return 0;
    memcpy(out, cds->lpData, sizeof(*out));
    out->id[sizeof(out->id) / sizeof(out->id[0]) - 1] = L'\0';
    if (out->size != sizeof(*out)) return 0;
    if (!EmusbkPanelRequestKindValid(out->kind)) return 0;
    return out->id[0] != L'\0';
}

#endif /* EMUSBK_PANEL_REQUEST_H */
