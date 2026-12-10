// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_bridgedev.c - creates and removes the device nodes behind
// bridges. ELEVATED helper, run by the panel through its existing
// "runas" batch on Add / Delete / Rename of a bridge endpoint.
//
//   emusbk_bridgedev create <name>          one root-enumerated node,
//                                           HWID ROOT\emusbk_bridge,
//                                           named <name>, driver installed
//                                           from the staged package
//   emusbk_bridgedev remove <name>
//   emusbk_bridgedev rename <old> <new>     re-labels and restarts the node
//                                           so the driver re-reads the name
//   emusbk_bridgedev remove-all             every bridge node (dev installs)
//   emusbk_bridgedev list
//
// Exit code 0 on success, so it chains with && in the panel's batch.
//
// WHY ROOT NODES AND NOT SwDeviceCreate. The README planned software
// devices whose lifetime is the panel's. SwDeviceCreate needs elevation
// and the creating process must stay alive, but the panel is not
// elevated and the elevated helper exits immediately - so the node
// would have to be persistent anyway. Persistent root nodes give the
// same result with plain SetupDi, and "the panel is not running" is
// expressed through JACK PRESENCE (Not plugged in) instead of removing
// and recreating nodes on every panel exit, which would churn Sound
// Settings and every per-app device choice.
//
// The name lives in a device property (DEVPKEY_EmusbkBridge_Name, from
// EMUBRIDGE_DEVPKEY_NAME_GUID / _PID in emubridge_ioctl.h); the
// driver reads it at AddDevice, reports it through ENUM, and the agent
// binds its slot by it. DEVPKEY_Device_FriendlyName is set to
// "Emusbk Audio <name>", which is what Sound Settings shows.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <devguid.h>
#include <devpkey.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/bridge/emubridge_ioctl.h"

#pragma comment(lib, "setupapi.lib")

DEFINE_DEVPROPKEY(DEVPKEY_EmusbkBridge_Name,
    0x7f3a1c52, 0x9b2e, 0x4d61, 0xa4, 0x0c, 0x5e, 0x2b, 0x8f, 0x13, 0x6a, 0xd7, EMUBRIDGE_DEVPKEY_NAME_PID);

static int fail(const wchar_t* what) {
    fwprintf(stderr, L"emusbk_bridgedev: %s failed (error %lu)\n", what, GetLastError());
    return 1;
}

// Read the bridge name property of a node; empty string when absent.
static void NodeName(HDEVINFO set, SP_DEVINFO_DATA* dd, wchar_t* out, DWORD cch) {
    DEVPROPTYPE type = 0; DWORD cb = 0;
    out[0] = 0;
    if (SetupDiGetDevicePropertyW(set, dd, &DEVPKEY_EmusbkBridge_Name, &type,
                                  (PBYTE)out, cch * sizeof(wchar_t), &cb, 0) &&
        type == DEVPROP_TYPE_STRING) {
        out[cch - 1] = 0;
    } else {
        out[0] = 0;
    }
}

static int SetNames(HDEVINFO set, SP_DEVINFO_DATA* dd, const wchar_t* name) {
    // What Sound Settings shows: "Speakers (Emusbk Audio Bridge1)".
    // Presentation only - the matrix, the ring and the routing keys use
    // the bare name, which is what the device property carries.
    wchar_t friendly[EMUBRIDGE_NAME_CCH + 16];
    swprintf(friendly, _countof(friendly), L"Emusbk Audio %s", name);
    // SetupDiSetDevicePropertyW takes a non-const buffer; it does not write it.
    if (!SetupDiSetDevicePropertyW(set, dd, &DEVPKEY_EmusbkBridge_Name, DEVPROP_TYPE_STRING,
                                   (PBYTE)name, (DWORD)((wcslen(name) + 1) * sizeof(wchar_t)), 0))
        return fail(L"SetupDiSetDeviceProperty(name)");
    if (!SetupDiSetDevicePropertyW(set, dd, &DEVPKEY_Device_FriendlyName, DEVPROP_TYPE_STRING,
                                   (PBYTE)friendly, (DWORD)((wcslen(friendly) + 1) * sizeof(wchar_t)), 0))
        return fail(L"SetupDiSetDeviceProperty(FriendlyName)");
    // Location. A root-enumerated node sits on no bus, so Device Manager
    // shows "Unknown" unless the device says where it lives.
    {
        static const wchar_t loc[] = L"E-mu USB Audio routing hub (virtual)";
        if (!SetupDiSetDevicePropertyW(set, dd, &DEVPKEY_Device_LocationInfo, DEVPROP_TYPE_STRING,
                                       (PBYTE)loc, sizeof loc, 0))
            return fail(L"SetupDiSetDeviceProperty(LocationInfo)");
    }
    return 0;
}

// All bridge nodes, present or not: root-enumerated, our hardware ID.
static HDEVINFO OpenBridgeNodes(void) {
    return SetupDiGetClassDevsW(&GUID_DEVCLASS_MEDIA, L"ROOT", NULL, 0);
}

static int IsBridgeNode(HDEVINFO set, SP_DEVINFO_DATA* dd) {
    // Zeroed, and the last two slots kept back: a multi-sz that came back
    // truncated still ends in the double NUL the walk below relies on.
    wchar_t ids[1024] = L""; DWORD cb = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, dd, SPDRP_HARDWAREID, NULL, (PBYTE)ids,
                                           (DWORD)(sizeof ids - 2 * sizeof(wchar_t)), &cb)) return 0;
    ids[_countof(ids) - 2] = ids[_countof(ids) - 1] = L'\0';
    for (const wchar_t* p = ids; *p; p += wcslen(p) + 1)
        if (_wcsicmp(p, EMUBRIDGE_HARDWARE_ID) == 0) return 1;
    return 0;
}

static int Remove(HDEVINFO set, SP_DEVINFO_DATA* dd) {
    SP_REMOVEDEVICE_PARAMS rp;
    memset(&rp, 0, sizeof rp);
    rp.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
    rp.ClassInstallHeader.InstallFunction = DIF_REMOVE;
    rp.Scope = DI_REMOVEDEVICE_GLOBAL;
    if (!SetupDiSetClassInstallParamsW(set, dd, &rp.ClassInstallHeader, sizeof rp)) return fail(L"SetClassInstallParams(DIF_REMOVE)");
    if (!SetupDiCallClassInstaller(DIF_REMOVE, set, dd)) return fail(L"DIF_REMOVE");
    return 0;
}

static int Restart(HDEVINFO set, SP_DEVINFO_DATA* dd) {
    SP_PROPCHANGE_PARAMS pc;
    memset(&pc, 0, sizeof pc);
    pc.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
    pc.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
    pc.StateChange = DICS_PROPCHANGE;
    pc.Scope = DICS_FLAG_GLOBAL;
    if (!SetupDiSetClassInstallParamsW(set, dd, &pc.ClassInstallHeader, sizeof pc)) return fail(L"SetClassInstallParams(PROPCHANGE)");
    if (!SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, dd)) return fail(L"DIF_PROPERTYCHANGE");
    return 0;
}

// DID THE RESTART ACTUALLY HAPPEN, or did Windows defer it to a reboot?
//
// `DIF_PROPERTYCHANGE` SUCCEEDS either way: when the node cannot be
// restarted now - another operation on it is already pending a reboot -
// Windows accepts the request, sets the reboot flag and does nothing.
// The rename then looks done while the DRIVER still holds the old name
// (it reads the property at start), the agent binds by name and finds no
// match, and that bridge carries no audio until the machine reboots, with
// nothing anywhere saying why. Measured 2026-09-18 after bridge-churn:
// the node read `Bridge2`, the driver reported `Bridge2-churn`.
static int RestartDeferred(HDEVINFO set, SP_DEVINFO_DATA* dd) {
    SP_DEVINSTALL_PARAMS_W p;
    ULONG status = 0, problem = 0;
    memset(&p, 0, sizeof p);
    p.cbSize = sizeof p;
    if (SetupDiGetDeviceInstallParamsW(set, dd, &p) &&
        (p.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART))) {
        return 1;
    }
    if (CM_Get_DevNode_Status(&status, &problem, dd->DevInst, 0) == CR_SUCCESS &&
        (status & DN_NEED_RESTART)) {
        return 1;
    }
    return 0;
}

// WHAT THE INSTALL HAD TO CHOOSE FROM - printed only when one FAILS. A
// create that fails otherwise gives a bare error code and no clue whether
// the package is staged, whether anything matched `ROOT\emusbk_bridge`, or
// which INF won. (The answer on 2026-09-18 was "the right INF, and the
// install still failed" - which is what moved the hunt to the SCM.)
static void PrintCandidates(HDEVINFO set, SP_DEVINFO_DATA* dd) {
    SP_DRVINFO_DATA_W di;
    DWORD i = 0;
    int n = 0;
    memset(&di, 0, sizeof di);
    di.cbSize = sizeof di;
    while (SetupDiEnumDriverInfoW(set, dd, SPDIT_COMPATDRIVER, i++, &di)) {
        SP_DRVINFO_DETAIL_DATA_W det;
        DWORD need = 0;
        memset(&det, 0, sizeof det);
        det.cbSize = sizeof det;
        SetupDiGetDriverInfoDetailW(set, dd, &di, &det, sizeof det, &need);
        fwprintf(stderr, L"  candidate: %s  [%s]\n", di.Description, det.InfFileName);
        n++;
        memset(&di, 0, sizeof di);
        di.cbSize = sizeof di;
    }
    if (!n) fwprintf(stderr, L"  no compatible driver for ROOT\\emusbk_bridge is staged\n");
}

// `no_install`: register the node and STOP, leaving the driver to Windows'
// own PnP (a `pnputil /scan-devices`, or the next boot). The normal path
// installs here and now, which is what the panel wants - Add should leave a
// working endpoint - but when `DIF_INSTALLDEVICE` refuses, a registered node
// plus a scan is the way to see whether the refusal is ours or the system's.
static int CreateEx(const wchar_t* name, int no_install) {
    static const wchar_t hwid[] = L"ROOT\\emusbk_bridge\0";   // REG_MULTI_SZ
    HDEVINFO set = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_MEDIA, NULL);
    if (set == INVALID_HANDLE_VALUE) return fail(L"SetupDiCreateDeviceInfoList");
    SP_DEVINFO_DATA dd; memset(&dd, 0, sizeof dd); dd.cbSize = sizeof dd;
    // Instance ID ROOT\EMUSBK_BRIDGE\000N - readable in Device Manager,
    // unlike the ROOT\MEDIA\000N that devcon's class-name trick yields.
    if (!SetupDiCreateDeviceInfoW(set, L"emusbk_bridge", &GUID_DEVCLASS_MEDIA, NULL, NULL, DICD_GENERATE_ID, &dd))
        return fail(L"SetupDiCreateDeviceInfo");
    if (!SetupDiSetDeviceRegistryPropertyW(set, &dd, SPDRP_HARDWAREID, (const BYTE*)hwid, sizeof hwid))
        return fail(L"SetDeviceRegistryProperty(HARDWAREID)");
    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dd)) return fail(L"DIF_REGISTERDEVICE");
    if (SetNames(set, &dd, name)) { Remove(set, &dd); return 1; }

    if (no_install) {
        wchar_t rid[MAX_DEVICE_ID_LEN] = L"";
        SetupDiGetDeviceInstanceIdW(set, &dd, rid, _countof(rid), NULL);
        wprintf(L"registered %s as %s (no driver installed; run "
                L"`pnputil /scan-devices`)\n", name, rid);
        SetupDiDestroyDeviceInfoList(set);
        return 0;
    }

    // Install from the STAGED package: no INF path needed, so a dev
    // rebuild that re-stages the package is picked up by the next create.
    if (!SetupDiBuildDriverInfoList(set, &dd, SPDIT_COMPATDRIVER)) return fail(L"BuildDriverInfoList");
    // KEEP THE ERROR ACROSS THE CLEANUP. `Remove` is SetupAPI too and it
    // sets the last error itself - to 0 when it succeeds - so calling it
    // first threw away the only thing that says WHY the install failed.
    // That is how a failing create reported "error 0" and nothing else
    // (2026-09-18, after a bridge driver re-install).
    if (!SetupDiCallClassInstaller(DIF_SELECTBESTCOMPATDRV, set, &dd)) {
        const DWORD e = GetLastError();
        PrintCandidates(set, &dd);
        Remove(set, &dd);
        SetLastError(e);
        return fail(L"DIF_SELECTBESTCOMPATDRV (is the driver package staged?)");
    }
    // DIF_INSTALLDEVICE's default handler does the whole install: files,
    // co-installers, interfaces, start. The finer-grained DIF_* steps are
    // for class installers that want to intervene; DIF_ALLOW_INSTALL in
    // particular "fails" with ERROR_DI_DO_DEFAULT when there is nothing
    // to object to, which rolled the node back on the first run.
    if (!SetupDiCallClassInstaller(DIF_INSTALLDEVICE, set, &dd)) {
        const DWORD e = GetLastError();          // before Remove clears it
        PrintCandidates(set, &dd);
        // Error 2 here is almost always the SCM holding this service with no
        // registry key behind it (see kernel/bridge/uninstall.ps1): the
        // install's AddService can open it and cannot read it. `sc delete
        // emusbk_bridge` clears it without a reboot.
        if (e == ERROR_FILE_NOT_FOUND) {
            fwprintf(stderr, L"  hint: `sc query emusbk_bridge` - if it answers "
                             L"2 rather than 1060, run `sc delete emusbk_bridge`\n");
        }
        Remove(set, &dd);
        SetLastError(e);
        return fail(L"DIF_INSTALLDEVICE");
    }

    wchar_t inst[MAX_DEVICE_ID_LEN] = L"";
    SetupDiGetDeviceInstanceIdW(set, &dd, inst, _countof(inst), NULL);
    wprintf(L"created %s as %s\n", name, inst);
    SetupDiDestroyDeviceInfoList(set);
    return 0;
}

// Visit every bridge node; `name` NULL matches all. Returns count visited.
typedef int (*NodeFn)(HDEVINFO, SP_DEVINFO_DATA*, const wchar_t* node_name, const wchar_t* arg);
static int ForEach(const wchar_t* name, NodeFn fn, const wchar_t* arg, int* rc) {
    HDEVINFO set = OpenBridgeNodes();
    if (set == INVALID_HANDLE_VALUE) { *rc = fail(L"SetupDiGetClassDevs"); return 0; }
    int n = 0;
    for (DWORD i = 0; ; i++) {
        SP_DEVINFO_DATA dd; memset(&dd, 0, sizeof dd); dd.cbSize = sizeof dd;
        if (!SetupDiEnumDeviceInfo(set, i, &dd)) break;
        if (!IsBridgeNode(set, &dd)) continue;
        wchar_t nn[EMUBRIDGE_NAME_CCH]; NodeName(set, &dd, nn, _countof(nn));
        if (name && _wcsicmp(nn, name) != 0) continue;
        n++;
        int r = fn(set, &dd, nn, arg);
        if (r) *rc = r;
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

static int FnRemove(HDEVINFO set, SP_DEVINFO_DATA* dd, const wchar_t* nn, const wchar_t* arg) {
    (void)arg;
    wchar_t inst[MAX_DEVICE_ID_LEN] = L""; SetupDiGetDeviceInstanceIdW(set, dd, inst, _countof(inst), NULL);
    int r = Remove(set, dd);
    if (!r) wprintf(L"removed %s (%s)\n", nn[0] ? nn : L"<unnamed>", inst);
    return r;
}
static int FnRename(HDEVINFO set, SP_DEVINFO_DATA* dd, const wchar_t* nn, const wchar_t* arg) {
    (void)nn;
    int r = SetNames(set, dd, arg);
    if (!r) r = Restart(set, dd);
    if (r) return r;
    // A deferred restart is a FAILED rename as far as anything using the
    // bridge is concerned - see RestartDeferred.
    if (RestartDeferred(set, dd)) {
        fwprintf(stderr,
                 L"renamed the node to %s, but it could NOT restart: an "
                 L"operation on it is pending a reboot.\n"
                 L"The driver still reports the old name, so this bridge "
                 L"carries no audio until the machine is rebooted.\n", arg);
        return 1;
    }
    wprintf(L"renamed to %s\n", arg);
    return 0;
}
static int FnList(HDEVINFO set, SP_DEVINFO_DATA* dd, const wchar_t* nn, const wchar_t* arg) {
    (void)arg;
    wchar_t inst[MAX_DEVICE_ID_LEN] = L""; SetupDiGetDeviceInstanceIdW(set, dd, inst, _countof(inst), NULL);
    ULONG status = 0, problem = 0; CM_Get_DevNode_Status(&status, &problem, dd->DevInst, 0);
    wprintf(L"  %-20s %-28s %s\n", nn[0] ? nn : L"<unnamed>", inst, (status & DN_STARTED) ? L"started" : L"not started");
    return 0;
}

static int Create(const wchar_t* name) { return CreateEx(name, 0); }

int wmain(int argc, wchar_t** argv) {
    int rc = 0;
    if (argc >= 3 && !_wcsicmp(argv[1], L"create")) {
        const int no_install = (argc >= 4 && !_wcsicmp(argv[3], L"--no-install"));
        return CreateEx(argv[2], no_install);
    }
    if (argc >= 3 && !_wcsicmp(argv[1], L"remove")) {
        if (!ForEach(argv[2], FnRemove, NULL, &rc)) wprintf(L"no node named %s\n", argv[2]);
        return rc;
    }
    if (argc >= 4 && !_wcsicmp(argv[1], L"rename")) {
        if (!ForEach(argv[2], FnRename, argv[3], &rc)) { wprintf(L"no node named %s\n", argv[2]); return 1; }
        return rc;
    }
    if (argc >= 2 && !_wcsicmp(argv[1], L"remove-all")) { ForEach(NULL, FnRemove, NULL, &rc); return rc; }
    if (argc >= 2 && !_wcsicmp(argv[1], L"list"))       { if (!ForEach(NULL, FnList, NULL, &rc)) wprintf(L"  (no bridge nodes)\n"); return rc; }
    fwprintf(stderr, L"usage: emusbk_bridgedev create <name> | remove <name> | rename <old> <new> | remove-all | list\n");
    return 2;
}
