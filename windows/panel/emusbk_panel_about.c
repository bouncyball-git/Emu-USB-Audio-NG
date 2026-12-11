// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_about.c — the About page.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

#include <setupapi.h>
#include <tlhelp32.h>

// DEVPKEY_Device_DriverDate (devpkey.h; DEVPROP_TYPE_FILETIME), pinned
// here rather than taken through initguid.h, which would define every key
// in that header in this unit.
static const DEVPROPKEY kDevKeyDriverDate = {
    { 0xa8b865dd, 0x2e3d, 0x4094, { 0xad, 0x97, 0xe5, 0x93, 0xa7, 0x0c, 0x75, 0xd6 } }, 2
};
// GUID_DEVCLASS_MEDIA (devguid.h), pinned for the same reason.
static const GUID kClassMedia = {
    0x4d36e96c, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 }
};

// FileVersion of a file on disk, or empty.
// Last path component, or the whole string if there is no separator.
static const wchar_t* BaseNameOf(const wchar_t* path) {
    const wchar_t* bs = path ? wcsrchr(path, L'\\') : NULL;
    return bs ? bs + 1 : (path ? path : L"");
}

// THE DATE COLUMN is the day each binary's VERSION NUMBER was set - not
// when the file was built or copied (owner, 2026-10-24). It moves with the
// version and with nothing else, so two machines with the same version show
// the same date, and a reinstall does not make an old build look new. The
// user-mode binaries carry it as "VersionDate" in their version resource
// (EMUSBK_*_VERSION_DATE, engine/emusbk_version.h); the drivers' date is
// their INF DriverVer date, read back from an installed device
// (DriverDateOf) or, when no device of the driver exists at all (every box
// unplugged and its old records removed - install.ps1 clears them), from
// the driver package in the DriverStore (DriverStoreDateOf): the same
// DriverVer. ISO yyyy-mm-dd, never the locale short date: this column
// is read out and compared, and "08/09" is two days depending on the reader.

// File size, written the way EXPLORER writes it: StrFormatByteSizeW is
// the shell's own formatter, so a figure here matches the file's
// Properties dialog instead of being a second opinion about a megabyte.
static void FileStat(const wchar_t* path, wchar_t* size, size_t size_cch) {
    size[0] = L'\0';
    if (!path || !path[0]) return;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return;
    const LONGLONG n = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    StrFormatByteSizeW(n, size, (UINT)size_cch);
}

// A driver's DriverVer date, from a device node bound to its service -
// present or not, since Windows keeps a disconnected box's driver record -
// as yyyy-mm-dd, or empty when no node of this driver exists. The date is
// midnight UTC on the day, so it is converted as UTC: local time would
// show the day before west of Greenwich.
static void DriverDateOf(const wchar_t* service, const GUID* cls,
                         const wchar_t* enumerator, wchar_t* out, size_t cch) {
    out[0] = L'\0';
    HDEVINFO set = SetupDiGetClassDevsW(cls, enumerator, NULL,
                                        cls ? 0 : DIGCF_ALLCLASSES);
    if (set == INVALID_HANDLE_VALUE) return;
    SP_DEVINFO_DATA dd;
    dd.cbSize = sizeof(dd);
    for (DWORD i = 0; !out[0] && SetupDiEnumDeviceInfo(set, i, &dd); i++) {
        wchar_t svc[64] = L"";
        if (!SetupDiGetDeviceRegistryPropertyW(set, &dd, SPDRP_SERVICE, NULL,
                                               (BYTE*)svc, sizeof(svc) - sizeof(wchar_t), NULL) ||
            _wcsicmp(svc, service) != 0) {
            continue;
        }
        DEVPROPTYPE type = 0;
        FILETIME    ft;
        SYSTEMTIME  t;
        if (SetupDiGetDevicePropertyW(set, &dd, &kDevKeyDriverDate, &type,
                                      (BYTE*)&ft, sizeof(ft), NULL, 0) &&
            type == DEVPROP_TYPE_FILETIME && FileTimeToSystemTime(&ft, &t)) {
            swprintf(out, cch, L"%04u-%02u-%02u", t.wYear, t.wMonth, t.wDay);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
}

// The DriverVer date of the driver PACKAGE staged in the DriverStore whose
// DriverVer version is `ver` - the installed binary's, so an older package
// still staged beside it is not read - as yyyy-mm-dd, or empty when none
// matches. For when DriverDateOf has no device node to ask: DriverVer is
// what a node's DriverDate is copied from, so the two agree.
static void DriverStoreDateOf(const wchar_t* inf_name, const wchar_t* ver,
                              wchar_t* out, size_t cch) {
    wchar_t sys[MAX_PATH], pattern[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;
    size_t vlen;
    out[0] = L'\0';
    if (!ver || !ver[0]) return;
    vlen = wcscspn(ver, L" ");                  // "1.0.0.24 (debug)": the number only
    if (!GetSystemDirectoryW(sys, MAX_PATH)) return;
    if (swprintf(pattern, MAX_PATH, L"%ls\\DriverStore\\FileRepository\\%ls_*", sys, inf_name) < 0) return;
    f = FindFirstFileW(pattern, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        HINF       inf;
        INFCONTEXT ctx;
        wchar_t    date[32], dver[64];
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (swprintf(path, MAX_PATH, L"%ls\\DriverStore\\FileRepository\\%ls\\%ls",
                     sys, fd.cFileName, inf_name) < 0) continue;
        inf = SetupOpenInfFileW(path, NULL, INF_STYLE_WIN4, NULL);
        if (inf == INVALID_HANDLE_VALUE) continue;
        // DriverVer = mm/dd/yyyy,a.b.c.d
        if (SetupFindFirstLineW(inf, L"Version", L"DriverVer", &ctx) &&
            SetupGetStringFieldW(&ctx, 1, date, _countof(date), NULL) &&
            SetupGetStringFieldW(&ctx, 2, dver, _countof(dver), NULL) &&
            wcslen(dver) == vlen && _wcsnicmp(dver, ver, vlen) == 0) {
            unsigned m = 0, d = 0, y = 0;
            if (swscanf_s(date, L"%u/%u/%u", &m, &d, &y) == 3 &&
                m >= 1 && m <= 12 && d >= 1 && d <= 31 && y >= 1980 && y <= 9999)
                swprintf(out, cch, L"%04u-%02u-%02u", y, m, d);
        }
        SetupCloseInfFile(inf);
    } while (!out[0] && FindNextFileW(f, &fd));
    FindClose(f);
}

// FileVersion of a file on disk, and its VersionDate (see THE DATE COLUMN)
// when `date` is given - both from the one version block. Empty when the
// file or the field is not there.
static void FileVersionOf(const wchar_t* path, wchar_t* out, size_t cch,
                          wchar_t* date, size_t date_cch) {
    out[0] = L'\0';
    if (date) date[0] = L'\0';
    if (!path || !path[0]) return;
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path, &dummy);
    if (!sz) return;
    void* buf = malloc(sz);
    if (!buf) return;
    if (GetFileVersionInfoW(path, 0, sz, buf)) {
        VS_FIXEDFILEINFO* fi = NULL;
        UINT len = 0;
        if (VerQueryValueW(buf, L"\\", (void**)&fi, &len) && fi && len) {
            // Every emusbk binary's .rc sets VS_FF_DEBUG on a debug build
            // (the kernel projects through _DEBUG, the user-mode ones
            // through Invoke-EmuRc -Debug), so the About page can say
            // which flavour is actually installed, not only which number.
            const int dbg = (fi->dwFileFlags & fi->dwFileFlagsMask & VS_FF_DEBUG) != 0;
            swprintf(out, cch, L"%u.%u.%u.%u%s",
                     HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                     HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS),
                     dbg ? L" (debug)" : L"");
        }
        // The string table is named by the file's own translation, so the
        // lookup follows whatever language/codepage its .rc declares.
        struct { WORD lang, cp; }* tr = NULL;
        if (date && VerQueryValueW(buf, L"\\VarFileInfo\\Translation", (void**)&tr, &len) &&
            tr && len >= sizeof(*tr)) {
            wchar_t q[64];
            const wchar_t* s = NULL;
            swprintf(q, _countof(q), L"\\StringFileInfo\\%04x%04x\\VersionDate",
                     tr->lang, tr->cp);
            if (VerQueryValueW(buf, q, (void**)&s, &len) && s && len) {
                wcsncpy_s(date, date_cch, s, _TRUNCATE);
            }
        }
    }
    free(buf);
}

// Version of a kernel service's binary, or empty when not installed.
//
// Read from the SERVICE, not from a guessed path: a driver staged into
// the DriverStore does not live where its source tree does, and the
// installed one is the only one that matters here.
// `bin_path` receives the FULL PATH of the binary installed under this
// service - what is actually there, rather than what we assume is. The
// bridge lives in the DriverStore under a hashed directory and the
// transport in System32, so the two are not interchangeable guesses.
// The caller takes the name from it, and the file size too, which is why
// it is the whole path and not just the last component.
static void ServiceVersion(const wchar_t* svc, wchar_t* out, size_t cch,
                           wchar_t* bin_path, size_t path_cch) {
    out[0] = L'\0';
    if (bin_path) bin_path[0] = L'\0';
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return;
    SC_HANDLE h = OpenServiceW(scm, svc, SERVICE_QUERY_CONFIG);
    if (h) {
        DWORD need = 0;
        // Fails by design (ERROR_INSUFFICIENT_BUFFER): `need` is the answer.
        (void)QueryServiceConfigW(h, NULL, 0, &need);
        if (need) {
            QUERY_SERVICE_CONFIGW* cfg = (QUERY_SERVICE_CONFIGW*)malloc(need);
            if (cfg && QueryServiceConfigW(h, cfg, need, &need)) {
                const wchar_t* bin = cfg->lpBinaryPathName;
                // The SCM stores a driver path as "\??\C:\..." or
                // "\SystemRoot\System32\...", and the version API takes
                // neither. Normalise both.
                //
                // Note one literal backslash is TWO characters in C source,
                // so the four-character string \??\ is written L"\\??\\".
                // Getting that wrong is SILENT: the compare simply never
                // matches, the raw NT path goes through untouched, and every
                // driver reports "not installed" while being perfectly
                // installed. That is exactly what happened here.
                wchar_t full[MAX_PATH * 2];
                if (bin && wcsncmp(bin, L"\\??\\", 4) == 0) {
                    wcsncpy_s(full, _countof(full), bin + 4, _TRUNCATE);
                } else if (bin && wcsncmp(bin, L"\\SystemRoot\\", 12) == 0) {
                    wchar_t win[MAX_PATH];
                    if (!GetWindowsDirectoryW(win, _countof(win))) win[0] = L'\0';
                    swprintf(full, _countof(full), L"%s\\%s", win, bin + 12);
                } else if (bin) {
                    wcsncpy_s(full, _countof(full), bin, _TRUNCATE);
                } else {
                    full[0] = L'\0';
                }
                FileVersionOf(full, out, cch, NULL, 0);   // a driver's date: DriverDateOf
                if (bin_path && full[0]) {
                    wcsncpy_s(bin_path, path_cch, full, _TRUNCATE);
                }
            }
            free(cfg);
        }
        CloseServiceHandle(h);
    }
    CloseServiceHandle(scm);
}

// The ASIO helper, deployed beside this exe like the hub service: the copy
// the service starts (emusbk_asio_client.c looks beside its own exe).
static void AsioHelperPath(wchar_t* out, size_t cch) {
    GetModuleFileNameW(NULL, out, (DWORD)cch);
    wchar_t* bs = wcsrchr(out, L'\\');
    if (bs) bs[1] = 0; else out[0] = 0;
    wcsncat_s(out, cch, L"emusbk_asiohelper.exe", _TRUNCATE);
}

// Where the Netplay (emusbk_netplayd.exe) is on this machine, or "" when it
// is not found. It ships apart from the suite, so "installed" means one of
// three things, in this order: a RUNNING copy - its own image path, so the
// row names the file that is actually playing - else a copy beside this
// exe, else the one ITS OWN SETUP installed (owner, 2026-12-09: shown while
// stopped too), from its uninstall key's InstallLocation. A running copy
// this panel may not query (another user's, an elevated one from a
// non-elevated panel) is skipped.
static void NetplayPath(wchar_t* out, size_t cch) {
    out[0] = L'\0';
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe;
        pe.dwSize = sizeof(pe);
        for (BOOL ok = Process32FirstW(snap, &pe); ok && !out[0];
             ok = Process32NextW(snap, &pe)) {
            if (_wcsicmp(pe.szExeFile, L"emusbk_netplayd.exe") != 0) continue;
            HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                    pe.th32ProcessID);
            if (!ph) continue;
            DWORD len = (DWORD)cch;
            if (!QueryFullProcessImageNameW(ph, 0, out, &len)) out[0] = L'\0';
            CloseHandle(ph);
        }
        CloseHandle(snap);
    }
    if (out[0]) return;

    wchar_t here[MAX_PATH];
    const DWORD n = GetModuleFileNameW(NULL, here, _countof(here));
    if (!n || n >= _countof(here)) return;
    wchar_t* bs = wcsrchr(here, L'\\');
    if (!bs) return;
    bs[1] = L'\0';
    wcsncat_s(here, _countof(here), L"emusbk_netplayd.exe", _TRUNCATE);
    if (GetFileAttributesW(here) != INVALID_FILE_ATTRIBUTES) {
        wcsncpy_s(out, cch, here, _TRUNCATE);
        return;
    }

    // Its own setup (netplay.iss, per machine; RETIRED 2026-12-09 - the
    // suite's setup installs it beside the panel, found above, and removes
    // this one when the Netplay is chosen there; one may remain beside a
    // suite installed without it): Inno's uninstall key under its AppId,
    // InstallLocation with a trailing backslash. The file must still be
    // there - a folder emptied by hand shows no row.
    wchar_t key[160], dir[MAX_PATH];
    DWORD cb = sizeof(dir);
    swprintf(key, _countof(key),
             L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{%s}_is1",
             EMUSBK_WIDEN(EMUSBK_NETPLAYD_APPID));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"InstallLocation", RRF_RT_REG_SZ, NULL, dir,
                     &cb) != ERROR_SUCCESS || !dir[0]) {
        return;
    }
    const size_t dl = wcslen(dir);
    _snwprintf_s(here, _countof(here), _TRUNCATE, L"%s%semusbk_netplayd.exe", dir,
                 dir[dl - 1] == L'\\' ? L"" : L"\\");
    if (GetFileAttributesW(here) != INVALID_FILE_ATTRIBUTES) {
        wcsncpy_s(out, cch, here, _TRUNCATE);
    }
}

// Everything on the page that describes THIS MACHINE rather than this
// build. Called on every show, not once at creation: an install, a
// registration or a service update can change the files while the panel
// runs. (It started for the DLL row, read from the panel's own lazily
// loaded module until suite split 5b-3; it is read from the file now.)
// The version, or the bare status when there is none - the point of the
// helper is that the five rows answer "missing" the same way, each with
// the wording that fits what is missing.
static void SetVersionCell(HWND dlg, int id, const wchar_t* ver,
                           const wchar_t* absent) {
    SetDlgItemTextW(dlg, id, (ver && ver[0]) ? ver : absent);
}

// The page's two derived fonts, created in WM_INITDIALOG and freed in
// WM_DESTROY. File-static because this page is a SINGLETON - the panel
// creates it once at startup and it lives until exit - which is also why
// two statics beat threading a struct through DWLP_USER for the sake of
// a second handle.
static HFONT g_about_bold;
static HFONT g_about_link;

// One string for the text and the click, so the link cannot come to
// point somewhere other than where it says it goes.
static const wchar_t kEmuGithubUrl[] =
    L"https://github.com/bouncyball-git/Emu-USB-Audio-NG";

// The link's control exactly as wide as its text, in its own font: the
// hand cursor (WM_SETCURSOR) shows over the whole control, so it must end
// where the link ends - and a fixed width in the .rc cut the public
// repository's longer address short ("...Emu-USB-"). Measured, it fits
// any address at any DPI.
static void AboutFitLink(HWND hDlg) {
    HWND  h = GetDlgItem(hDlg, IDC_ABOUT_GITHUB);
    HDC   dc;
    HFONT f, old = NULL;
    SIZE  sz;
    RECT  rc;
    if (!h || !(dc = GetDC(h))) return;
    f = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
    if (f) old = (HFONT)SelectObject(dc, f);
    if (GetTextExtentPoint32W(dc, kEmuGithubUrl, (int)wcslen(kEmuGithubUrl), &sz) &&
        GetWindowRect(h, &rc)) {
        SetWindowPos(h, NULL, 0, 0, sz.cx + 2, rc.bottom - rc.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (old) SelectObject(dc, old);
    ReleaseDC(h, dc);
}

static void AboutFill(HWND hDlg) {
        wchar_t path[MAX_PATH], bin[MAX_PATH];
        wchar_t ver[32], size[32], date[24];

        // THE SUITE - first line of the table. Its version is what SETUP
        // installed: the DisplayVersion under the package's uninstall key
        // (EMUSBK_SUITE_APPID). Never a compiled-in number - this panel is
        // rebuilt only when its own code changes, so one would go stale on
        // the next release. A development install (install.ps1) has no
        // such key, and says so rather than claim a version.
        //
        // ...and one made OVER a package left that key naming the package
        // beside newer files (owner, 2026-10-23: "v1.0.0.2" over 1.0.2.86).
        // install.ps1 records the tree's suite number in DevSuiteVersion,
        // which the package's install and uninstall clear
        // (Set-/Clear-EmuDevSuiteVersion), so while it is there it is the
        // truth about these files.
        {
            wchar_t key[160], sv[40];
            DWORD cb = sizeof(sv);
            swprintf(key, _countof(key),
                     L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
                     L"{%s}_is1", EMUSBK_WIDEN(EMUSBK_SUITE_APPID));
            wchar_t title[96];
            DWORD cb_dev = sizeof(sv);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\emusbk", L"DevSuiteVersion",
                             RRF_RT_REG_SZ, NULL, sv, &cb_dev) == ERROR_SUCCESS && sv[0]) {
                swprintf(title, _countof(title),
                         L"Emusbk Suite v%s (development install)", sv);
            } else if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DisplayVersion",
                                    RRF_RT_REG_SZ, NULL, sv, &cb) == ERROR_SUCCESS && sv[0]) {
                swprintf(title, _countof(title), L"Emusbk Suite v%s", sv);
            } else {
                wcscpy_s(title, _countof(title),
                         L"Emusbk Suite (development install, not from setup)");
            }
            SetDlgItemTextW(hDlg, IDC_ABOUT_TITLE, title);
        }

        // The panel is the one row that needs no lookup: the running exe
        // IS this machine's copy, so the compiled-in constant cannot be
        // stale the way the other four can.
        if (!GetModuleFileNameW(NULL, path, _countof(path))) path[0] = 0;
        FileStat(path, size, _countof(size));
        SetDlgItemTextW(hDlg, IDC_ABOUT_F_PANEL, BaseNameOf(path));
        SetDlgItemTextW(hDlg, IDC_ABOUT_D_PANEL, EMUSBK_PANEL_VERSION_DATEW);
        // Its own flavour is a compile-time fact; the other rows read
        // VS_FF_DEBUG from the file (FileVersionOf).
#ifdef EMU_DEBUG
        SetVersionCell(hDlg, IDC_ABOUT_V_PANEL,
                       EMUSBK_PANEL_VERSION_STRW L" (debug)", L"");
#else
        SetVersionCell(hDlg, IDC_ABOUT_V_PANEL,
                       EMUSBK_PANEL_VERSION_STRW, L"");
#endif
        SetDlgItemTextW(hDlg, IDC_ABOUT_S_PANEL, size);

        // The hub's own process, read from the file beside this exe - the
        // one install.ps1 deploys and the one that would be started. Its
        // number says whether THAT binary is current, the same question
        // the helper row answers for its file.
        HubdPath(path, _countof(path));
        FileVersionOf(path, ver, _countof(ver), date, _countof(date));
        FileStat(path, size, _countof(size));
        SetDlgItemTextW(hDlg, IDC_ABOUT_F_HUBD, BaseNameOf(path));
        SetDlgItemTextW(hDlg, IDC_ABOUT_D_HUBD, date);
        SetVersionCell(hDlg, IDC_ABOUT_V_HUBD, ver, L"not deployed");
        SetDlgItemTextW(hDlg, IDC_ABOUT_S_HUBD, size);

        // The helper is read from the file the panel would actually RUN -
        // beside this exe - so a stale copy left there shows up as a
        // different number rather than as odd behaviour later.
        BridgeDevHelperPath(path, _countof(path));
        FileVersionOf(path, ver, _countof(ver), date, _countof(date));
        FileStat(path, size, _countof(size));
        SetDlgItemTextW(hDlg, IDC_ABOUT_F_HELPER, BaseNameOf(path));
        SetDlgItemTextW(hDlg, IDC_ABOUT_D_HELPER, date);
        SetVersionCell(hDlg, IDC_ABOUT_V_HELPER, ver, L"not deployed");
        SetDlgItemTextW(hDlg, IDC_ABOUT_S_HELPER, size);

        // The DLL is read from the FILE EVERY DAW LOADS - the registered
        // one, else the copy deployed beside this exe (ResolveAsioDllPath).
        // It used to be the module the panel itself had loaded; the panel
        // loads no DLL since suite split 5b-3, and that row then said "not
        // loaded" on a machine where every DAW loaded it fine.
        path[0] = 0; ver[0] = 0; size[0] = 0; date[0] = 0;
        if (ResolveAsioDllPath(path, _countof(path))) {
            FileVersionOf(path, ver, _countof(ver), date, _countof(date));
            FileStat(path, size, _countof(size));
        }
        SetDlgItemTextW(hDlg, IDC_ABOUT_F_ASIO,
                        path[0] ? BaseNameOf(path) : L"emusbk_asio.dll");
        SetDlgItemTextW(hDlg, IDC_ABOUT_D_ASIO, date);
        SetVersionCell(hDlg, IDC_ABOUT_V_ASIO, ver,
                       path[0] ? L"not readable" : L"not registered");
        SetDlgItemTextW(hDlg, IDC_ABOUT_S_ASIO, size);

        ServiceVersion(L"emusbk_bridge", ver, _countof(ver),
                       bin, _countof(bin));
        FileStat(bin, size, _countof(size));
        // The bridge's nodes are root-enumerated MEDIA devices (bridgedev).
        DriverDateOf(L"emusbk_bridge", &kClassMedia, L"ROOT",
                     date, _countof(date));
        if (!date[0]) DriverStoreDateOf(L"emusbk_bridge.inf", ver, date, _countof(date));
        SetDlgItemTextW(hDlg, IDC_ABOUT_D_BRIDGE, date);
        SetDlgItemTextW(hDlg, IDC_ABOUT_F_BRIDGE,
                        bin[0] ? BaseNameOf(bin) : L"emusbk_bridge.sys");
        SetVersionCell(hDlg, IDC_ABOUT_V_BRIDGE, ver, L"not installed");
        SetDlgItemTextW(hDlg, IDC_ABOUT_S_BRIDGE, size);

        ServiceVersion(L"emusbk_usb", ver, _countof(ver), bin, _countof(bin));
        FileStat(bin, size, _countof(size));
        // A box's function node, under the USB enumerator, in whatever
        // class it is bound in.
        DriverDateOf(L"emusbk_usb", NULL, L"USB", date, _countof(date));
        // No box connected and no record of one: the staged package's date.
        if (!date[0]) DriverStoreDateOf(L"emusbk_usb.inf", ver, date, _countof(date));
        SetDlgItemTextW(hDlg, IDC_ABOUT_D_SYS, date);
        SetDlgItemTextW(hDlg, IDC_ABOUT_F_SYS,
                        bin[0] ? BaseNameOf(bin) : L"emusbk_usb.sys");
        SetVersionCell(hDlg, IDC_ABOUT_V_SYS, ver, L"not installed");
        SetDlgItemTextW(hDlg, IDC_ABOUT_S_SYS, size);

        // The Netplay: shown only where one is found (NetplayPath), and
        // re-read on every show, so starting or stopping it while the
        // panel runs shows or hides the row the next time the tab opens.
        {
            static const int kNetplayRow[] = {
                IDC_ABOUT_L_NETPLAY, IDC_ABOUT_F_NETPLAY, IDC_ABOUT_S_NETPLAY,
                IDC_ABOUT_D_NETPLAY, IDC_ABOUT_V_NETPLAY,
            };
            NetplayPath(path, _countof(path));
            FileVersionOf(path, ver, _countof(ver), date, _countof(date));
            FileStat(path, size, _countof(size));
            SetDlgItemTextW(hDlg, IDC_ABOUT_F_NETPLAY, BaseNameOf(path));
            SetDlgItemTextW(hDlg, IDC_ABOUT_D_NETPLAY, date);
            SetVersionCell(hDlg, IDC_ABOUT_V_NETPLAY, ver, L"not readable");
            SetDlgItemTextW(hDlg, IDC_ABOUT_S_NETPLAY, size);
            for (int i = 0; i < (int)_countof(kNetplayRow); i++) {
                HWND h = GetDlgItem(hDlg, kNetplayRow[i]);
                if (h) ShowWindow(h, path[0] ? SW_SHOW : SW_HIDE);
            }

            // THE ASIO HELPER, the last row (owner, 2026-12-09): the file
            // beside this exe, the one the hub service starts for a Vaux on
            // another make's ASIO driver. Under the Netplay's row, or in its
            // place when that row is hidden - so no gap is left.
            static const int kHelperRow[] = {
                IDC_ABOUT_L_ASIOHELPER, IDC_ABOUT_F_ASIOHELPER, IDC_ABOUT_S_ASIOHELPER,
                IDC_ABOUT_D_ASIOHELPER, IDC_ABOUT_V_ASIOHELPER,
            };
            const int netplay_shown = path[0] != L'\0';
            AsioHelperPath(path, _countof(path));
            FileVersionOf(path, ver, _countof(ver), date, _countof(date));
            FileStat(path, size, _countof(size));
            SetDlgItemTextW(hDlg, IDC_ABOUT_F_ASIOHELPER, BaseNameOf(path));
            SetDlgItemTextW(hDlg, IDC_ABOUT_D_ASIOHELPER, date);
            SetVersionCell(hDlg, IDC_ABOUT_V_ASIOHELPER, ver, L"not deployed");
            SetDlgItemTextW(hDlg, IDC_ABOUT_S_ASIOHELPER, size);
            RECT pitch = { 0, 0, 0, 11 };            // the rows' pitch, in dialog units
            MapDialogRect(hDlg, &pitch);
            for (int i = 0; i < (int)_countof(kHelperRow); i++) {
                HWND np = GetDlgItem(hDlg, kNetplayRow[i]);
                HWND h  = GetDlgItem(hDlg, kHelperRow[i]);
                RECT r;
                if (!np || !h || !GetWindowRect(np, &r)) continue;
                MapWindowPoints(NULL, hDlg, (POINT*)&r, 2);
                SetWindowPos(h, NULL, r.left, r.top + (netplay_shown ? pitch.bottom : 0), 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }

        // The project line is set HERE rather than in the .rc,
        // because © in a resource script compiled with
        // code_page(65001) has to be valid UTF-8 and a byte escape
        // is not - it rendered as a replacement glyph. In C source
        // with /utf-8 it is simply the character it looks like.
        SetDlgItemTextW(hDlg, IDC_ABOUT_PROJECT,
            L"Emu USB Audio NG (GPLv3), © 2026 Bouncyball.");
        SetDlgItemTextW(hDlg, IDC_ABOUT_GITHUB, kEmuGithubUrl);

        // Third-party code and the licence each arrives under.
        //
        // The ASIO line is deliberately not a licence entry. No
        // Steinberg code is here - asio_sdk.h re-declares the public
        // ABI - and saying so is the point, since bundling that SDK
        // would be GPL-incompatible.
        // The header is a literal in the .rc; only the entries are set
        // here, one control each - see the layout comment there.
        SetDlgItemTextW(hDlg, IDC_ABOUT_L1,
            L"libusbK - the USB transport driver is derived from it. "
            L"Dual GPLv3 / BSD; used here under GPLv3.");
        SetDlgItemTextW(hDlg, IDC_ABOUT_L2,
            L"Microsoft ACX AudioCodec sample - the bridge driver started "
            L"from it. MIT (Windows-driver-samples).");
        SetDlgItemTextW(hDlg, IDC_ABOUT_L3,
            L"r8brain-free-src (c) Aleksey Vaneev - sample-rate conversion "
            L"in the mixer. MIT.");
        SetDlgItemTextW(hDlg, IDC_ABOUT_L4,
            L"ASIO is a trademark of Steinberg Media Technologies. "
            L"No Steinberg SDK is included or linked.");
}

INT_PTR CALLBACK PageAboutProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG: {
        // Two derived fonts.
        //
        // BOLD for everything that names something - the two heading
        // labels, the suite title, the row labels and the third-party
        // heading. Weight is what separates a name from a value here;
        // the row labels additionally stay green.
        //
        // UNDERLINED for the link. Blue alone is a weak signal - it reads
        // as "some text someone coloured" - and underline is what
        // actually says "this is a link" to a Windows user.
        //
        // Both are derived from the DIALOG's own font rather than built
        // from a name and size, so they inherit whatever the page is
        // running at, DPI scaling included. Both are freed in WM_DESTROY:
        // a leaked GDI handle surfaces much later as a UI that stops
        // drawing, which is a miserable thing to trace back to here.
        HFONT base = (HFONT)SendMessageW(hDlg, WM_GETFONT, 0, 0);
        LOGFONTW lf;
        if (base && GetObjectW(base, sizeof(lf), &lf)) {
            LOGFONTW bold = lf;
            bold.lfWeight = FW_BOLD;
            g_about_bold = CreateFontIndirectW(&bold);

            LOGFONTW link = lf;
            link.lfUnderline = TRUE;
            g_about_link = CreateFontIndirectW(&link);
        }

        static const int kBold[] = {
            IDC_ABOUT_H_PROJ,   IDC_ABOUT_H_GITHUB,
            IDC_ABOUT_TITLE,    IDC_ABOUT_LICENSES,
        };
        if (g_about_bold) {
            for (int i = 0; i < (int)_countof(kBold); i++) {
                HWND h = GetDlgItem(hDlg, kBold[i]);
                if (h) SendMessageW(h, WM_SETFONT, (WPARAM)g_about_bold, TRUE);
            }
        }
        if (g_about_link) {
            HWND h = GetDlgItem(hDlg, IDC_ABOUT_GITHUB);
            if (h) SendMessageW(h, WM_SETFONT, (WPARAM)g_about_link, TRUE);
        }
        AboutFitLink(hDlg);                 // after its font: measured in it

        AboutFill(hDlg);
        return TRUE;
    }

    case WM_DESTROY:
        if (g_about_bold) { DeleteObject(g_about_bold); g_about_bold = NULL; }
        if (g_about_link) { DeleteObject(g_about_link); g_about_link = NULL; }
        return FALSE;

    case WM_SETCURSOR:
        // A hand over the link, so it looks clickable before it is
        // clicked. Only over the link itself - the trimmed control width
        // is what keeps this off the empty space beside it.
        if ((HWND)wp == GetDlgItem(hDlg, IDC_ABOUT_GITHUB)) {
            SetCursor(LoadCursorW(NULL, IDC_HAND));
            SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, TRUE);
            return TRUE;
        }
        return FALSE;
    case WM_SHOWWINDOW:
        // Selecting the tab shows the page, so this is the refresh: a
        // driver installed or a DLL loaded since the panel started shows
        // up the next time the tab is opened.
        if (wp) AboutFill(hDlg);
        return FALSE;

    case WM_SIZE: {
        // Bottom-right, in pixels, every time the page is resized.
        // MapDialogRect converts the sizes from dialog units so this
        // stays right on a hi-DPI display instead of shrinking to a
        // 96-DPI button in the corner of a scaled page.
        HWND btn = GetDlgItem(hDlg, IDC_ABOUT_HELP);
        if (btn) {
            RECT sz  = { 0, 0, 50, 14 };   // button, in dialog units
            RECT pad = { 0, 0,  7,  7 };   // margin, likewise
            MapDialogRect(hDlg, &sz);
            MapDialogRect(hDlg, &pad);
            SetWindowPos(btn, NULL,
                         LOWORD(lp) - pad.right  - sz.right,
                         HIWORD(lp) - pad.bottom - sz.bottom,
                         sz.right, sz.bottom, SWP_NOZORDER);
        }
        return FALSE;
    }

    case WM_CTLCOLORSTATIC: {
        // Two roles, two colours.
        //
        // GREEN for the things that NAME something - the section titles
        // and the label of every labelled value. It is the same green the
        // Status pane uses for exactly the same job (STC_LABEL), not a
        // second green invented here: a reader who has learnt what green
        // means on one pane should not have to relearn it on another.
        //
        // GREY for the four column headings, which name a column rather
        // than a value and would otherwise read as a sixth row of data.
        //
        // NULL_BRUSH with a transparent background in both cases, never a
        // solid one: this page runs with EnableThemeDialogTexture, so the
        // theme paints behind the control and any brush returned here
        // would stamp a flat rectangle over it.
        const int id = GetDlgCtrlID((HWND)lp);

        COLORREF fg = 0;
        switch (id) {
        // The row labels and the column headings are the same kind of
        // thing - both name a cell rather than being one - so they take
        // the same grey. That leaves exactly one weight and one colour
        // for everything that is DATA, which is the point.
        case IDC_ABOUT_L_PANEL:  case IDC_ABOUT_L_HUBD:
        case IDC_ABOUT_L_HELPER:
        case IDC_ABOUT_L_ASIO:   case IDC_ABOUT_L_BRIDGE:
        case IDC_ABOUT_L_SYS:    case IDC_ABOUT_L_NETPLAY:
        case IDC_ABOUT_L_ASIOHELPER:
        case IDC_ABOUT_H_FILE:  case IDC_ABOUT_H_SIZE:
        case IDC_ABOUT_H_DATE:   case IDC_ABOUT_H_VER:
            fg = GetSysColor(COLOR_GRAYTEXT);
            break;
        case IDC_ABOUT_GITHUB:
            // BLUE for the one thing on the page that is not text but a
            // control - the link. Same blue the Status pane titles use,
            // for the same reason the green is shared.
            fg = STC_TITLE;
            break;
        default:
            return FALSE;
        }

        SetTextColor((HDC)wp, fg);
        SetBkMode((HDC)wp, TRANSPARENT);
        return (INT_PTR)GetStockObject(NULL_BRUSH);
    }

    case WM_COMMAND:
        if (LOWORD(wp) == IDC_ABOUT_GITHUB && HIWORD(wp) == STN_CLICKED) {
            ShellExecuteW(hDlg, L"open", kEmuGithubUrl,
                          NULL, NULL, SW_SHOWNORMAL);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_ABOUT_HELP) {
            // The manual from the top. This is the page's general
            // "where is the documentation" affordance; F1 is the
            // context-sensitive one.
            OpenHelp(hDlg, NULL);
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}
