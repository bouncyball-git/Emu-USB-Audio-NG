// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_transport_win.c - the Windows backend of engine/emusbk_transport.h:
// emusbk_usb.sys through its IOCTLs, OVERLAPPED completion.
//
// This is the code that lived in emusbk_engine.c until 2026-09-12, moved
// here so the engine can be built against a second transport (IOKit on
// the Mac). Nothing about the URB recipe changed: one IOCTL per iso
// request, one manual-reset event per slot, WaitForMultipleObjects across
// the slots, GetOverlappedResult to reap. Cancellation is CancelIoEx on
// the handle followed by a blocking reap of every slot that was in
// flight, so a buffer is never freed under a DMA (see the engine's
// close path for why a fixed sleep was never good enough).
//
// The enumeration half is the PnP walk: the device-interface list for
// our GUID, and the serial-bearing PARENT devnode as the stable identity
// (memory: FIXED - device identity now keyed off the serial-bearing
// parent devnode).

#include "../../engine/emusbk_transport.h"
#include "../../engine/emusbk_identity.h"

#include <winioctl.h>
#include <initguid.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/transport/emusbk_ioctl.h"

#pragma comment(lib, "cfgmgr32.lib")

DEFINE_GUID(EmusbkDeviceGuid,
    0x73CDF6FF, 0xCDDD, 0x43C3,
    0xA5, 0x0D, 0x27, 0xE2, 0x38, 0x2B, 0x83, 0x53);

// The portable request IS the kernel contract. Checked, not assumed.
C_ASSERT(sizeof(EmuIsoPacket)  == sizeof(EMUSBK_ISO_PACKET));
C_ASSERT(sizeof(EmuIsoRequest) == sizeof(EMUSBK_ISO_REQUEST));
C_ASSERT(offsetof(EmuIsoRequest, Packets) == offsetof(EMUSBK_ISO_REQUEST, Packets));
C_ASSERT(offsetof(EmuIsoRequest, StartFrame) == offsetof(EMUSBK_ISO_REQUEST, StartFrame));
C_ASSERT(offsetof(EmuIsoRequest, ErrorCount) == offsetof(EMUSBK_ISO_REQUEST, ErrorCount));
C_ASSERT(sizeof(EmuSetupPacket) == sizeof(EMUSBK_SETUP_PACKET));

struct EmuTransport {
    HANDLE h;
    DWORD  last_err;
};

struct EmuIsoSlot {
    OVERLAPPED ovl;          // hEvent: manual-reset, one per slot
    EmuTransport* t;
};

// =====================================================================
// Open / close
// =====================================================================

// Open a CreateFile-able handle to a SPECIFIC emusbk device interface
// path.
static HANDLE OpenByPath(const WCHAR* device_path) {
    if (!device_path || !device_path[0]) return INVALID_HANDLE_VALUE;
    return CreateFileW(device_path, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
}

// The first emusbk device interface that CM enumerates. Legacy
// single-device path; the ASIO driver and the hub open by explicit path.
static HANDLE OpenFirst(void) {
    ULONG bufLen = 0;
    if (CM_Get_Device_Interface_List_SizeW(&bufLen, (LPGUID)&EmusbkDeviceGuid, NULL,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || bufLen <= 1) {
        fprintf(stderr, "engine: no emusbk interface registered\n");
        return INVALID_HANDLE_VALUE;
    }
    WCHAR* list = (WCHAR*)calloc(bufLen, sizeof(WCHAR));
    if (!list) return INVALID_HANDLE_VALUE;
    if (CM_Get_Device_Interface_ListW((LPGUID)&EmusbkDeviceGuid, NULL, list, bufLen,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        free(list);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = OpenByPath(list);   // first entry of the multi-string
    free(list);
    return h;
}

EmuTransport* EmuTransportOpen(const wchar_t* device_path, int* os_err) {
    HANDLE h = device_path ? OpenByPath(device_path) : OpenFirst();
    if (os_err) *os_err = 0;
    if (h == INVALID_HANDLE_VALUE) {
        if (os_err) *os_err = (int)GetLastError();
        return NULL;
    }
    EmuTransport* t = (EmuTransport*)calloc(1, sizeof(*t));
    if (!t) { CloseHandle(h); return NULL; }
    t->h = h;
    return t;
}

void EmuTransportClose(EmuTransport* t) {
    if (!t) return;
    if (t->h && t->h != INVALID_HANDLE_VALUE) CloseHandle(t->h);
    free(t);
}

unsigned EmuTransportLastOsError(const EmuTransport* t) {
    return t ? (unsigned)t->last_err : 0;
}

// Classify a Win32 code the way the engine acts on it.
static int Classify(DWORD e) {
    if (e == ERROR_SHARING_VIOLATION) return EMU_TR_BUSY;
    // ERROR_DEVICE_NOT_CONNECTED (1167), ERROR_NO_SUCH_DEVICE (433) and
    // ERROR_DEVICE_REMOVED (1617) unambiguously mean "the USB stack lost
    // the device". ERROR_GEN_FAILURE (31) is deliberately NOT here: it is
    // generic and routinely transient (the first capture URB after a rate
    // change on the Tracker Pre fails with it and recovers on the next).
    if (e == ERROR_DEVICE_NOT_CONNECTED || e == ERROR_NO_SUCH_DEVICE ||
        e == ERROR_DEVICE_REMOVED) return EMU_TR_GONE;
    return EMU_TR_FAIL;
}

// =====================================================================
// Control path
// =====================================================================

int EmuTransportSetAlt(EmuTransport* t, UCHAR iface, UCHAR alt) {
    EMUSBK_SET_ALT_INTERFACE_IN sin = { iface, alt, {0,0} };
    DWORD got = 0;
    if (DeviceIoControl(t->h, EMUSBK_IOCTL_SET_ALT_INTERFACE,
                        &sin, sizeof(sin), NULL, 0, &got, NULL)) {
        return EMU_TR_OK;
    }
    t->last_err = GetLastError();
    return Classify(t->last_err);
}

int EmuTransportControl(EmuTransport* t, const EmuSetupPacket* setup,
                        void* data, unsigned timeout_ms, unsigned* got) {
    // HOST -> DEVICE: header + payload in the input buffer.
    // DEVICE -> HOST: header in, payload out.
    BYTE  in[sizeof(EMUSBK_CONTROL_TRANSFER_IN_HEADER) + 64];
    EMUSBK_CONTROL_TRANSFER_IN_HEADER* hdr = (EMUSBK_CONTROL_TRANSFER_IN_HEADER*)in;
    const int to_host = (setup->bmRequestType & 0x80) != 0;
    DWORD moved = 0;
    BOOL ok;
    if (got) *got = 0;
    if (!to_host && setup->wLength > 64) { t->last_err = ERROR_INVALID_PARAMETER; return EMU_TR_FAIL; }
    memset(in, 0, sizeof(in));
    memcpy(&hdr->Setup, setup, sizeof(hdr->Setup));
    hdr->TimeoutMs = timeout_ms;
    if (to_host) {
        ok = DeviceIoControl(t->h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                             hdr, sizeof(*hdr), data, setup->wLength, &moved, NULL);
    } else {
        if (setup->wLength) memcpy(in + sizeof(*hdr), data, setup->wLength);
        ok = DeviceIoControl(t->h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                             in, (DWORD)(sizeof(*hdr) + setup->wLength),
                             NULL, 0, &moved, NULL);
    }
    if (!ok) { t->last_err = GetLastError(); return Classify(t->last_err); }
    if (got) *got = (unsigned)moved;
    return EMU_TR_OK;
}

int EmuTransportResetPipe(EmuTransport* t, UCHAR pipe_id) {
    EMUSBK_PIPE_IN pin;
    DWORD ret = 0;
    pin.PipeId = pipe_id;
    pin.Reserved[0] = pin.Reserved[1] = pin.Reserved[2] = 0;
    if (DeviceIoControl(t->h, EMUSBK_IOCTL_RESET_PIPE,
                        &pin, sizeof(pin), NULL, 0, &ret, NULL)) return EMU_TR_OK;
    t->last_err = GetLastError();
    return Classify(t->last_err);
}

int EmuTransportResetDevice(EmuTransport* t) {
    DWORD got = 0;
    if (DeviceIoControl(t->h, EMUSBK_IOCTL_RESET_DEVICE,
                        NULL, 0, NULL, 0, &got, NULL)) return EMU_TR_OK;
    t->last_err = GetLastError();
    return Classify(t->last_err);
}

// =====================================================================
// Isochronous path
// =====================================================================

EmuIsoSlot* EmuIsoSlotCreate(EmuTransport* t) {
    EmuIsoSlot* s = (EmuIsoSlot*)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->t = t;
    s->ovl.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s->ovl.hEvent) { free(s); return NULL; }
    return s;
}

void EmuIsoSlotDestroy(EmuIsoSlot* s) {
    if (!s) return;
    if (s->ovl.hEvent) CloseHandle(s->ovl.hEvent);
    free(s);
}

int EmuIsoSubmit(EmuTransport* t, EmuIsoSlot* s, EmuIsoRequest* req,
                 ULONG req_size, void* buf, ULONG bytes) {
    const DWORD ioctl = (req->PipeId & 0x80) ? EMUSBK_IOCTL_ISO_SUBMIT_IN
                                             : EMUSBK_IOCTL_ISO_SUBMIT_OUT;
    EMUSBK_ISO_SUBMIT_IN sin;
    sin.Request     = req;
    sin.RequestSize = req_size;
    sin.Reserved    = 0;
    ResetEvent(s->ovl.hEvent);
    if (DeviceIoControl(t->h, ioctl, &sin, sizeof(sin), buf, bytes, NULL, &s->ovl)) {
        return EMU_TR_OK;                 // completed synchronously; the event is set
    }
    {
        const DWORD e = GetLastError();
        if (e == ERROR_IO_PENDING) return EMU_TR_OK;
        t->last_err = e;
        return Classify(e);
    }
}

int EmuIsoWaitAny(EmuIsoSlot* const* slots, unsigned n, unsigned timeout_ms) {
    HANDLE hs[MAXIMUM_WAIT_OBJECTS];
    unsigned i;
    DWORD rc;
    if (n > MAXIMUM_WAIT_OBJECTS) n = MAXIMUM_WAIT_OBJECTS;
    for (i = 0; i < n; i++) hs[i] = slots[i]->ovl.hEvent;
    rc = WaitForMultipleObjects(n, hs, FALSE, timeout_ms);
    if (rc >= WAIT_OBJECT_0 && rc < WAIT_OBJECT_0 + n) return (int)(rc - WAIT_OBJECT_0);
    return -1;
}

int EmuIsoResult(EmuTransport* t, EmuIsoSlot* s, int wait, ULONG* got) {
    DWORD moved = 0;
    BOOL ok = GetOverlappedResult(t->h, &s->ovl, &moved, wait ? TRUE : FALSE);
    if (got) *got = moved;
    if (ok) return EMU_TR_OK;
    t->last_err = GetLastError();
    return Classify(t->last_err);
}

void EmuIsoCancelAll(EmuTransport* t) {
    CancelIoEx(t->h, NULL);
}

// =====================================================================
// Enumeration - moved verbatim from emusbk_engine.c (2026-09-12)
// =====================================================================
unsigned EmuTransportFirstPid(void) {
    ULONG bufLen = 0;
    if (CM_Get_Device_Interface_List_SizeW(&bufLen, (LPGUID)&EmusbkDeviceGuid, NULL,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || bufLen <= 1) {
        return 0;
    }
    WCHAR* list = (WCHAR*)calloc(bufLen, sizeof(WCHAR));
    if (!list) return 0;
    unsigned int pid = 0;
    if (CM_Get_Device_Interface_ListW((LPGUID)&EmusbkDeviceGuid, NULL, list, bufLen,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS) {
        for (const wchar_t* q = list; *q; q++) {
            if ((q[0] == L'P' || q[0] == L'p') &&
                (q[1] == L'I' || q[1] == L'i') &&
                (q[2] == L'D' || q[2] == L'd') &&
                 q[3] == L'_') {
                swscanf_s(q + 4, L"%4x", &pid);
                break;
            }
        }
    }
    free(list);
    return pid;
}

// Internal: parse a single device-interface path like
//   \\?\USB#VID_041E&PID_3F19#5&12345&0&3#{guid}
// into PID and an "instance ID" (the VID_xxxx&PID_yyyy#stuff portion that
// uniquely identifies the physical device across reboots, modulo USB
// port moves). The interface_path itself is preserved verbatim — it's
// what gets passed to CreateFile.
// Derive a STABLE identity for a device from its interface path.
//
// The MI_00 composite child's instance id — the segment the interface path
// carries — is ENUMERATION-ORDERED. Windows renumbers it on every reboot,
// replug and driver reinstall:
//
//     boot A:  USB\VID_041E&PID_3F19&MI_00\6&9DCB64&27&0000
//     boot B:  USB\VID_041E&PID_3F19&MI_00\6&9DCB64&29&0000
//
// Keying anything off it silently orphans that state on every reboot — which
// is exactly what happened to the hw_<hash> routing keys and the per-device
// settings under HKCU\Software\emusbk\Devices (23 orphaned keys for 2 boxes,
// and the ids even got RECYCLED across different physical devices).
//
// The PARENT devnode is keyed by the device's iSerialNumber and is stable:
//
//     USB\VID_041E&PID_3F19\E-MU-6F-3F19-07DB0510-0C12C-8740AT2A
//
// All four E-mu models expose a serial, so this resolves for every supported
// device. Falls back to the volatile child id if the parent can't be reached,
// which keeps a device usable (just not persistent) rather than nameless.
static void StableInstanceIdFromPath(const wchar_t* path,
                                     wchar_t* out, size_t out_chars) {
    if (!out || out_chars == 0) return;
    out[0] = L'\0';
    if (!path) return;

    // Interface path -> device instance id:
    //   \\?\USB#VID_041E&PID_3F19&MI_00#6&9dcb64&29&0000#{guid}
    //     -> USB\VID_041E&PID_3F19&MI_00\6&9dcb64&29&0000
    const wchar_t* p = path;
    if (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\') p += 4;

    wchar_t devinst_id[256];
    size_t  n = 0;
    int     hashes = 0;
    while (*p && n + 1 < (sizeof(devinst_id) / sizeof(devinst_id[0]))) {
        if (*p == L'#') {
            if (++hashes >= 3) break;      // third '#' starts the interface GUID
            devinst_id[n++] = L'\\';
        } else {
            devinst_id[n++] = *p;
        }
        p++;
    }
    devinst_id[n] = L'\0';
    if (n == 0) return;

    DEVINST child = 0, parent = 0;
    if (CM_Locate_DevNodeW(&child, devinst_id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return;
    if (CM_Get_Parent(&parent, child, 0) != CR_SUCCESS) return;

    wchar_t parent_id[256];
    if (CM_Get_Device_IDW(parent, parent_id,
                          (ULONG)(sizeof(parent_id) / sizeof(parent_id[0])), 0) != CR_SUCCESS) {
        return;
    }
    wcsncpy_s(out, out_chars, parent_id, _TRUNCATE);
}

static void ParseInterfacePath(const wchar_t* path,
                               unsigned int* out_pid,
                               wchar_t* out_instance, size_t out_instance_chars,
                               char* out_family, size_t out_family_size) {
    if (out_pid)      *out_pid = 0;
    if (out_instance && out_instance_chars > 0) out_instance[0] = L'\0';
    if (out_family && out_family_size > 0)      out_family[0]   = '\0';
    if (!path) return;

    // Find PID_xxxx (case-insensitive) and parse the hex.
    unsigned int pid = 0;
    for (const wchar_t* q = path; *q; q++) {
        if ((q[0] == L'P' || q[0] == L'p') &&
            (q[1] == L'I' || q[1] == L'i') &&
            (q[2] == L'D' || q[2] == L'd') &&
             q[3] == L'_') {
            swscanf_s(q + 4, L"%4x", &pid);
            break;
        }
    }
    if (out_pid) *out_pid = pid;

    // Family name from PID.
    if (out_family && out_family_size > 0) {
        const char* fam = EmuFamilyNameForPid(pid);
        strcpy_s(out_family, out_family_size, fam ? fam : "USB Audio");
    }

    // Device identity — see StableInstanceIdFromPath. Prefer the
    // serial-bearing PARENT devnode; fall back to the volatile MI_00 segment
    // only if the parent cannot be resolved.
    if (out_instance && out_instance_chars > 0) {
        StableInstanceIdFromPath(path, out_instance, out_instance_chars);
        if (out_instance[0] == L'\0') {
            // Fallback: the old behaviour. Format is
            // \\?\USB#VID_xxxx&PID_yyyy&MI_00#<instance>#{guid} — take the
            // substring after the second `#` up to the third.
            const wchar_t* p = path;
            if (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\') p += 4;
            while (*p && *p != L'#') p++;
            if (*p == L'#') p++;
            while (*p && *p != L'#') p++;
            if (*p == L'#') p++;
            size_t i = 0;
            while (*p && *p != L'#' && i + 1 < out_instance_chars) {
                out_instance[i++] = *p++;
            }
            out_instance[i] = L'\0';
        }
    }
}

int EmuTransportEnumerate(EmusbkDeviceInfo* out, int* out_count) {
    if (!out || !out_count) return -1;
    int cap = *out_count;
    *out_count = 0;
    if (cap < 1) return 0;

    ULONG bufLen = 0;
    if (CM_Get_Device_Interface_List_SizeW(&bufLen, (LPGUID)&EmusbkDeviceGuid, NULL,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || bufLen <= 1) {
        return 0;   // no devices is not an error
    }
    WCHAR* list = (WCHAR*)calloc(bufLen, sizeof(WCHAR));
    if (!list) return -1;
    if (CM_Get_Device_Interface_ListW((LPGUID)&EmusbkDeviceGuid, NULL, list, bufLen,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        free(list);
        return -1;
    }

    // Multi-string: each device path is null-terminated; the whole list
    // ends with a double-null. Walk it.
    int n = 0;
    const wchar_t* p = list;
    while (*p && n < cap) {
        size_t plen = wcslen(p);
        // interface_path
        wcsncpy_s(out[n].interface_path,
                  sizeof(out[n].interface_path) / sizeof(wchar_t),
                  p, _TRUNCATE);
        // Parse PID, instance ID, family.
        ParseInterfacePath(p,
                           &out[n].pid,
                           out[n].instance_id,
                           sizeof(out[n].instance_id) / sizeof(wchar_t),
                           out[n].family_name,
                           sizeof(out[n].family_name));
        n++;
        p += plen + 1;   // advance past the null terminator
    }
    free(list);

    // Decide what each box is keyed on - engine/emusbk_identity.h, shared
    // with the Linux transport so the rule cannot drift.
    //
    // A SECOND PASS, because rule 2 ("the only box of its model") is not a
    // property of one device and cannot be answered inside the loop above.
    // ParseInterfacePath has already put the OS's own id - the parent
    // devnode - in instance_id; for a box whose serial still reads, that id
    // already IS the serial form, and the composer returns it unchanged, so
    // nothing such a box owns is orphaned by this.
    for (int i = 0; i < n; i++) {
        wchar_t fallback[sizeof(out[0].instance_id) / sizeof(wchar_t)];
        wchar_t serial[sizeof(out[0].instance_id) / sizeof(wchar_t)];
        int j, unique = 1;

        wcsncpy_s(fallback, sizeof(fallback) / sizeof(wchar_t),
                  out[i].instance_id, _TRUNCATE);

        // Windows builds the last segment from hub and port when it could
        // not read a usable serial; otherwise that segment is the serial.
        serial[0] = L'\0';
        if (!EmuIdentityWinSegmentIsGenerated(fallback)) {
            const wchar_t* seg = fallback;
            for (const wchar_t* q = fallback; *q; q++) {
                if (*q == L'\\') seg = q + 1;
            }
            wcsncpy_s(serial, sizeof(serial) / sizeof(wchar_t), seg, _TRUNCATE);
        }

        for (j = 0; j < n; j++) {
            if (j != i && out[j].pid == out[i].pid) { unique = 0; break; }
        }

        EmuIdentityCompose(out[i].pid, serial, fallback, unique,
                           out[i].instance_id,
                           sizeof(out[i].instance_id) / sizeof(wchar_t));
    }

    *out_count = n;
    return 0;
}
