// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_util.c — DPI, list sorting, liveness words, help, elevation, the node helper.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"


UINT GetWindowDpi(HWND hwnd) {
    static PFN_GetDpiForWindow pfn = NULL;
    static int resolved = 0;
    if (!resolved) {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        if (u) pfn = (PFN_GetDpiForWindow)GetProcAddress(u, "GetDpiForWindow");
        resolved = 1;
    }
    if (pfn) return pfn(hwnd);
    HDC dc = GetDC(NULL);
    UINT dpi = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(NULL, dc);
    return dpi ? dpi : 96;
}

// =====================================================================
// Column sorting.
//
// LVN_COLUMNCLICK toggles sort direction on the same column or starts
// fresh ascending on a different one. We use ListView_SortItemsEx —
// the comparator gets the LIVE row indices (not lParam), so we read
// the column's current text via ListView_GetItemText. Row identity
// is preserved across sorts via each item's lParam (= original device
// index in PanelState::devs), which DevListRefreshDynamic uses to
// look up the right row when periodic state updates land.
//
// Numeric-aware: the Rate column ("192000 Hz" / "44100 Hz") needs
// numeric compare so 44.1k sorts below 192k. Other columns are
// textual; CompareStringW with NORM_IGNORECASE gives natural order.
// =====================================================================

#define DEVLIST_COL_DEVICE      0
#define DEVLIST_COL_INUSE       1
#define DEVLIST_COL_STATUS      2
#define DEVLIST_COL_RATE        3
#define DEVLIST_COL_BUFFER      4
#define DEVLIST_COL_URB         5
#define DEVLIST_COL_OUT_LATENCY 6


int CALLBACK DevListCompare(LPARAM row1, LPARAM row2, LPARAM lp) {
    DevListSortCtx* ctx = (DevListSortCtx*)lp;
    // Empty, not raw stack: LVM_GETITEMTEXT is documented to terminate the
    // buffer, but it is under no obligation to write anything for a row
    // index the control no longer has, and both then feed swscanf_s.
    wchar_t a[80] = L"", b[80] = L"";
    ListView_GetItemText(ctx->hwnd_devlist, (int)row1, ctx->sort_column,
                         a, (int)_countof(a));
    ListView_GetItemText(ctx->hwnd_devlist, (int)row2, ctx->sort_column,
                         b, (int)_countof(b));

    int cmp;
    if (ctx->sort_column == DEVLIST_COL_RATE        ||
        ctx->sort_column == DEVLIST_COL_BUFFER      ||
        ctx->sort_column == DEVLIST_COL_URB         ||
        ctx->sort_column == DEVLIST_COL_OUT_LATENCY ||
        ctx->sort_column == DEVLIST_COL_IN_LATENCY) {
        // Numeric: parse as double so "5.3 ms" sorts after "2.0 ms"
        // (string sort would put "10" before "2"). Empty / "-" sorts
        // first ascending.
        double va = 0.0, vb = 0.0;
        int has_a = swscanf_s(a, L"%lf", &va) == 1;
        int has_b = swscanf_s(b, L"%lf", &vb) == 1;
        if (!has_a && !has_b) cmp = 0;
        else if (!has_a)      cmp = -1;
        else if (!has_b)      cmp =  1;
        else                  cmp = (va < vb) ? -1 : (va > vb) ? 1 : 0;
    } else {
        // Text: locale-aware case-insensitive compare. CompareStringW returns
        // 1/2/3; subtract 2 to get the conventional <0/0/>0.
        cmp = CompareStringW(LOCALE_USER_DEFAULT, NORM_IGNORECASE,
                             a, -1, b, -1) - 2;
    }
    return ctx->sort_ascending ? cmp : -cmp;
}

// Apply the visual ▲/▼ indicator on the header of `col`, clearing it
// from every other column. Win32 standard: HDF_SORTUP / HDF_SORTDOWN.
void DevListUpdateSortArrow(HWND lv, int col, int ascending) {
    HWND hdr = ListView_GetHeader(lv);
    if (!hdr) return;
    int n = Header_GetItemCount(hdr);
    for (int i = 0; i < n; i++) {
        HDITEMW it = {0};
        it.mask = HDI_FORMAT;
        Header_GetItem(hdr, i, &it);
        it.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (i == col) {
            it.fmt |= ascending ? HDF_SORTUP : HDF_SORTDOWN;
        }
        Header_SetItem(hdr, i, &it);
    }
}

// (DevListApplySort body lives below the PanelState definition — it
// needs to read st->sort_column / st->sort_ascending.)

// Apply the column widths for the device list, scaled by the listview's
// current DPI. Called from WM_INITDIALOG, WM_DPICHANGED and after every
// fill of the list (DevListPopulate), for the Device column's fit.
//
// Each column is widened to at least cover its header text, so titles
// never get truncated regardless of DPI / font size / locale. The
// minimum is computed from the header's own text via
// ListView_GetStringWidth + padding (cell margins + sort-arrow room).
void DevListSetColumnWidths(HWND hwnd_devlist) {
    UINT dpi = GetWindowDpi(hwnd_devlist);
    //            Device  In use by  Status  Channels  Rate  Buffer  URB  Out  In
    // Status is 90, not 65: the longest value is "Disconnected", which
    // is wider than the "Streaming" / "Not registered" the old width was
    // sized for and was being ellipsised away.
    // "In use by" is 150, not 100: it now carries "<virtual>/<app>"
    // (e.g. "Vasio1/DAW") rather than a bare process name, and the
    // old width ellipsised the half that says which tick to clear.
    // Status 96 since "Not answering" (2026-12-01), a little wider still.
    static const int kCol96[] = { 88, 138, 96, 62, 70, 50, 60, 60, 60 };
    // Index of "In use by" in the row above. Named rather than spelled 1
    // twice, because the two uses are forty lines apart.
    enum { COL_IN_USE_BY = 1 };
    // 22 dlu (≈ left + right header padding ~14 px each at 96 dpi, plus
    // ~10 px reserved for the sort-arrow indicator). Scaled to current
    // DPI so the bump stays correct on hi-dpi displays.
    int header_pad = MulDiv(22, (int)dpi, 96);

    HWND header = ListView_GetHeader(hwnd_devlist);
    int n_cols  = (int)(sizeof(kCol96) / sizeof(kCol96[0]));
    for (int i = 0; i < n_cols; i++) {
        int w = MulDiv(kCol96[i], (int)dpi, 96);
        // Probe the actual header text and ensure the column is at
        // least wide enough to show it without ellipsis.
        wchar_t hdr_text[64] = L"";
        if (header) {
            HDITEMW hdi = {0};
            hdi.mask       = HDI_TEXT;
            hdi.pszText    = hdr_text;
            hdi.cchTextMax = (int)_countof(hdr_text);
            SendMessageW(header, HDM_GETITEMW, (WPARAM)i, (LPARAM)&hdi);
        }
        int min_w = hdr_text[0]
            ? ListView_GetStringWidth(hwnd_devlist, hdr_text) + header_pad : 0;
        // THE DEVICE COLUMN FITS ITS LONGEST ENTRY (owner, 2026-10-30), not
        // a constant: a renamed box, a member's indent and an output delay
        // "(+12.5ms)" all lengthen it. Never narrower than its header; it
        // shrinks again when the long name goes. Called after every fill.
        if (i == 0) {
            const int cell_pad = MulDiv(16, (int)dpi, 96);   // the cell's own margins
            int longest = 0;
            const int n_items = ListView_GetItemCount(hwnd_devlist);
            for (int r = 0; r < n_items; r++) {
                wchar_t t[160] = L"";
                ListView_GetItemText(hwnd_devlist, r, 0, t, (int)_countof(t));
                const int tw = ListView_GetStringWidth(hwnd_devlist, t) + cell_pad;
                if (tw > longest) longest = tw;
            }
            w = longest > min_w ? longest : min_w;
            if (n_items == 0) w = MulDiv(kCol96[0], (int)dpi, 96);
        } else if (w < min_w) {
            w = min_w;
        }
        ListView_SetColumnWidth(hwnd_devlist, i, w);
    }

    // "In use by" then takes whatever width is left over.
    //
    // It is the one column whose content has no natural length: the
    // others hold a rate, a buffer, a latency - all short and all
    // predictable - while this one composes a list ("Mixer SRC + Bridge1
    // SRC,DST") that grows with how much is actually routed. A fixed
    // width for it is a guess that is wrong in one direction or the
    // other at every window size, and it was ellipsising away exactly
    // the half that says which tick to clear.
    //
    // Taking the REMAINDER rather than a bigger constant also means the
    // next time the panel is resized this column is simply correct,
    // instead of leaving a band of empty grey to the right of the last
    // column.
    {
        RECT lc;
        GetClientRect(hwnd_devlist, &lc);
        int others = 0;
        for (int i = 0; i < n_cols; i++) {
            if (i != COL_IN_USE_BY) {
                others += ListView_GetColumnWidth(hwnd_devlist, i);
            }
        }
        // One pixel short of the client, so the last column's right edge
        // does not sit under the border and trigger a horizontal
        // scrollbar for a single pixel.
        int slack = (lc.right - lc.left) - others - 1;
        int nominal = ListView_GetColumnWidth(hwnd_devlist, COL_IN_USE_BY);
        if (slack > nominal) {
            ListView_SetColumnWidth(hwnd_devlist, COL_IN_USE_BY, slack);
        }
    }
}

// Resolve a PID to its executable basename (e.g. "DAW.exe" → "DAW").
// Out-buffer remains untouched on failure. Uses PROCESS_QUERY_LIMITED_INFORMATION
// (Vista+) so it works for processes launched by other users / elevation
// levels without privilege.
// One word for the 0/1/2 liveness the hub publishes, shared by the
// mixer-source rows and the mesh rows so the two cannot drift into
// describing the same state differently.
//
// "no host" rather than "not running": nothing is broken, the endpoint
// simply has no application behind it. "idle" means an app HAS it open
// and just is not pushing samples.
const wchar_t* LivenessWord(int live) {
    return EmuStatusLivenessWord(live);          // the shared unit's
}

int PidToExeBasename(DWORD pid, wchar_t* out, size_t cch) {
    if (pid == 0 || cch == 0) return 0;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return 0;
    wchar_t path[MAX_PATH] = {0};
    DWORD sz = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameW(hProc, 0, path, &sz);
    CloseHandle(hProc);
    if (!ok) return 0;
    // Strip directory.
    const wchar_t* base = path;
    for (const wchar_t* p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    // Strip ".exe" suffix for cleaner display.
    size_t blen = wcslen(base);
    if (blen >= 4) {
        const wchar_t* tail = base + blen - 4;
        if (_wcsicmp(tail, L".exe") == 0) blen -= 4;
    }
    if (blen >= cch) blen = cch - 1;
    wmemcpy(out, base, blen);
    out[blen] = L'\0';
    return 1;
}

// =====================================================================
// Run a cmd-line under "runas" (UAC elevation). Used to execute the
// HKLM registry writes + regsvr32 re-register that Add/Delete-virtual
// requires. Blocks until the elevated child exits (or 30 s timeout).
// Returns 1 on completion (regardless of cmd-line exit code), 0 on
// ShellExecute failure (e.g. user clicked No on UAC prompt).
//
// We use cmd.exe rather than direct ShellExecute on regsvr32 because
// the operation is "registry tweak THEN regsvr32", and shell-chained
// `&&` keeps it atomic from the user's UAC-prompt perspective.
// =====================================================================
// Path of emusbk_bridgedev.exe: beside this exe. It creates, removes
// and renames the DEVICE NODES behind bridges (kernel/bridge/README.md)
// and must run elevated, so its calls are spliced into the same runas
// batch as the registry writes - one UAC prompt, all or nothing.
// The user manual: help.html, deployed beside this exe, opened in the
// default browser.
//
// WHY A BROWSER AND NOT .chm, which is what Windows help traditionally
// means. The .chm compiler (HTML Help Workshop) was retired and is a
// 32-bit tool from around 2000, so the build would depend on something
// unsupported; and a .chm that arrives from the internet carries the
// Mark-of-the-Web, which renders every topic as "Navigation to the
// webpage was canceled" until the user finds the Unblock checkbox. A
// plain HTML file has neither problem.
//
// `anchor` selects the topic - the caller passes the id matching
// whichever tab is open, so F1 lands somewhere useful instead of at the
// top every time. Passing NULL opens the manual at the beginning.
void OpenHelp(HWND parent, const wchar_t* anchor) {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, _countof(path));
    wchar_t* bs = wcsrchr(path, L'\\');
    if (bs) bs[1] = 0; else path[0] = 0;
    wcsncat_s(path, _countof(path), L"help.html", _TRUNCATE);

    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(parent,
                    L"help.html was not found next to the control panel.\n\n"
                    L"Re-run install.ps1 to deploy it.",
                    L"Emusbk Control Panel", MB_OK | MB_ICONWARNING);
        return;
    }

    // A file:/// URL rather than the bare path, because the path alone
    // cannot carry a #fragment - the shell would take the whole string,
    // hash and all, as a filename. Forward slashes, and spaces percent-
    // encoded, since the default install directory has one in its name
    // ("E-mu USB Audio") and a raw space truncates the URL.
    wchar_t url[MAX_PATH * 4];
    size_t o = 0;
    {
        // A failed format returns -1, which as a size_t is 2^64 - 1 and
        // would send every write after it off the end (analyser C6386).
        const int n = swprintf(url, _countof(url), L"file:///");
        if (n > 0) o = (size_t)n;
    }
    for (const wchar_t* p = path; *p && o + 4 < _countof(url); p++) {
        if (*p == L'\\')      url[o++] = L'/';
        else if (*p == L' ') { url[o++] = L'%'; url[o++] = L'2'; url[o++] = L'0'; }
        else                 url[o++] = *p;
    }
    url[o] = 0;
    if (anchor && anchor[0]) {
        swprintf(url + o, _countof(url) - o, L"#%s", anchor);
    }

    ShellExecuteW(parent, L"open", url, NULL, NULL, SW_SHOWNORMAL);
}

// Which topic belongs to which tab. The ids are literal anchors in
// help.html; renaming one there degrades F1 to "top of the manual"
// rather than failing loudly, so the two lists move together.
const wchar_t* HelpAnchorForTab(int tab) {
    switch (tab) {
    case 0:  return L"devices";
    case 1:  return L"router";
    case 2:  return L"mixer";
    case 3:  return L"status";
    case 4:  return L"about";
    default: return NULL;
    }
}

void BridgeDevHelperPath(wchar_t* out, size_t cch) {
    GetModuleFileNameW(NULL, out, (DWORD)cch);
    wchar_t* bs = wcsrchr(out, L'\\');
    if (bs) bs[1] = 0; else out[0] = 0;
    wcsncat_s(out, cch, L"emusbk_bridgedev.exe", _TRUNCATE);
}

// The hub's own process, deployed beside this exe like the node helper.
void HubdPath(wchar_t* out, size_t cch) {
    GetModuleFileNameW(NULL, out, (DWORD)cch);
    wchar_t* bs = wcsrchr(out, L'\\');
    if (bs) bs[1] = 0; else out[0] = 0;
    wcsncat_s(out, cch, L"emusbk_hubd.exe", _TRUNCATE);
}

// Run `cmd.exe <cmd_line>` elevated and wait for it. 1 only when it ran,
// FINISHED and exited 0 (audit 2 EP2); 0 when the prompt was refused, the
// launch failed, the command reported an error, or it was still running
// after 30 s. It used to return 1 for anything that launched: a failed
// `reg add` read as success, and a rename moved the routing onto a name the
// slot never took.
//
// A 0 does not say NOTHING changed: the commands chain `reg` and
// `regsvr32`, and `cmd /c` reports one exit code for the chain. So a caller
// that moves or purges anything decides by what the slot table now holds
// (VirtualSlotHolds / VirtualSlotIsEmpty), and this only says that
// something went wrong - once, here, rather than at every caller.
int RunElevatedCmd(HWND parent, const wchar_t* cmd_line) {
    SHELLEXECUTEINFOW si = { sizeof(si) };
    si.lpVerb       = L"runas";
    si.lpFile       = L"cmd.exe";
    si.lpParameters = cmd_line;
    si.nShow        = SW_HIDE;
    si.fMask        = SEE_MASK_NOCLOSEPROCESS;
    si.hwnd         = parent;
    if (!ShellExecuteExW(&si)) {
        DWORD err = GetLastError();
        if (err != ERROR_CANCELLED) {
            wchar_t msg[256];
            swprintf(msg, _countof(msg),
                     L"Could not launch elevated cmd (GetLastError=%lu).", err);
            MessageBoxW(parent, msg,
                        L"Emusbk Control Panel", MB_OK | MB_ICONERROR);
        }
        return 0;
    }
    DWORD code = 1;
    int finished = 0;
    if (si.hProcess) {
        finished = WaitForSingleObject(si.hProcess, 30000) == WAIT_OBJECT_0 &&
                   GetExitCodeProcess(si.hProcess, &code);
        CloseHandle(si.hProcess);
    }
    if (finished && code == 0) return 1;
    wchar_t msg[300];
    if (finished) {
        swprintf(msg, _countof(msg),
                 L"The change did not complete: the elevated command reported "
                 L"an error (exit code %lu).\n\nThe panel shows what actually "
                 L"changed.", code);
    } else {
        swprintf(msg, _countof(msg),
                 L"The elevated command did not finish within 30 seconds.\n\n"
                 L"The panel shows what had changed by then.");
    }
    MessageBoxW(parent, msg, L"Emusbk Control Panel", MB_OK | MB_ICONWARNING);
    return 0;
}

// =====================================================================
// RegWatch - a registry tree watched for change (audit Phase 2).
//
// The panel keeps several snapshots of registry trees that change a few
// times a day but used to be re-read on every 750 ms tick and every
// mouse move: the ASIO slot table, the per-device idle values, the
// inputs to the routing matrix's geometry. A snapshot is now kept until
// Windows says the tree changed: RegNotifyChangeKeyValue on the tree's
// root, subtree-wide, delivered through an event the reader polls with a
// zero wait.
//
// The notification is ONE-SHOT: it fires once, then must be armed again.
// It is re-armed BEFORE the caller reloads, so a write landing during
// the reload is reported on the next check rather than lost; the only
// cost of that order is an occasional second reload.
//
// Insurance: a snapshot also expires on its own after
// REG_SNAPSHOT_MAX_AGE_MS, which bounds the staleness to a few seconds
// should a notification ever fail to fire (the root key deleted and
// recreated under us, say). A tree that does not exist cannot be
// watched; it is then reported stale on every check, exactly the old
// behaviour, which is the cheap case anyway - one failing open.
//
// The key and event handles live for the life of the process.
#define REG_SNAPSHOT_MAX_AGE_MS 5000

#ifndef REG_NOTIFY_THREAD_AGNOSTIC
#define REG_NOTIFY_THREAD_AGNOSTIC 0x10000000L
#endif

// Arm (or re-arm) the one-shot notification. On failure the key is
// closed and every check reports stale until it opens again.
static int RegWatchArm(RegWatch* w) {
    if (!w->evt) w->evt = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->evt) return 0;
    if (!w->key &&
        RegOpenKeyExW(w->root, w->path, 0, KEY_NOTIFY, &w->key)
            != ERROR_SUCCESS) {
        w->key = NULL;
        return 0;
    }
    if (RegNotifyChangeKeyValue(w->key, TRUE,
                                REG_NOTIFY_CHANGE_NAME |
                                REG_NOTIFY_CHANGE_LAST_SET |
                                REG_NOTIFY_THREAD_AGNOSTIC,
                                w->evt, TRUE) != ERROR_SUCCESS) {
        RegCloseKey(w->key);       // deleted under us: reopen next check
        w->key = NULL;
        return 0;
    }
    return 1;
}

// Must the snapshot behind this watch be reloaded now? When it says yes
// the watch is already re-armed and stamped, so the caller simply
// reloads. Set loaded_at to 0 to force the next check to say yes.
int RegWatchStale(RegWatch* w) {
    int stale = (!w->loaded_at ||
                 GetTickCount64() - w->loaded_at > REG_SNAPSHOT_MAX_AGE_MS);
    if (!w->key) {
        stale = 1;
        RegWatchArm(w);
    } else if (WaitForSingleObject(w->evt, 0) == WAIT_OBJECT_0) {
        stale = 1;
        RegWatchArm(w);
    }
    if (stale) w->loaded_at = GetTickCount64();
    return stale;
}
