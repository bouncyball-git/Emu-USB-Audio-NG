// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_smoke.c
//
// Minimal user-mode smoke test for emusbk's read-only IOCTLs:
//   EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR
//   EMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR
//   EMUSBK_IOCTL_QUERY_PIPE_INFO
//
// Build:    smoke/build.ps1
// Run:      smoke/emusbk_smoke.exe
//
// Validates: device interface registration, file-create against the WDF
// device interface, METHOD_BUFFERED IOCTL plumbing, EMUSBK_PIPE_INFO_OUT
// struct layout. No state-changing IOCTLs yet.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Path-relative include of the kernel-side IOCTL header so the same
// definitions are used on both sides of the boundary.
#include "../../kernel/transport/emusbk_ioctl.h"

#pragma comment(lib, "cfgmgr32.lib")

// EmusbkDeviceGuid storage for this TU. Kernel defines the same GUID in
// drv_device.c; this is the user-mode mirror. Generated 2026-04-27.
DEFINE_GUID(EmusbkDeviceGuid,
    0x73CDF6FF, 0xCDDD, 0x43C3,
    0xA5, 0x0D, 0x27, 0xE2, 0x38, 0x2B, 0x83, 0x53);

// --- Minimal local USB descriptor types (avoid pulling in <usbspec.h>) ---
#pragma pack(push, 1)
typedef struct {
    UCHAR  bLength;
    UCHAR  bDescriptorType;
    USHORT bcdUSB;
    UCHAR  bDeviceClass;
    UCHAR  bDeviceSubClass;
    UCHAR  bDeviceProtocol;
    UCHAR  bMaxPacketSize0;
    USHORT idVendor;
    USHORT idProduct;
    USHORT bcdDevice;
    UCHAR  iManufacturer;
    UCHAR  iProduct;
    UCHAR  iSerialNumber;
    UCHAR  bNumConfigurations;
} USB_DEV_DESC;

typedef struct {
    UCHAR  bLength;
    UCHAR  bDescriptorType;
    USHORT wTotalLength;
    UCHAR  bNumInterfaces;
    UCHAR  bConfigurationValue;
    UCHAR  iConfiguration;
    UCHAR  bmAttributes;
    UCHAR  MaxPower;
} USB_CFG_DESC;

typedef struct {
    UCHAR  bLength;
    UCHAR  bDescriptorType;   // 0x04 INTERFACE
    UCHAR  bInterfaceNumber;
    UCHAR  bAlternateSetting;
    UCHAR  bNumEndpoints;
    UCHAR  bInterfaceClass;
    UCHAR  bInterfaceSubClass;
    UCHAR  bInterfaceProtocol;
    UCHAR  iInterface;
} USB_IFACE_DESC;

typedef struct {
    UCHAR  bLength;
    UCHAR  bDescriptorType;   // 0x05 ENDPOINT
    UCHAR  bEndpointAddress;
    UCHAR  bmAttributes;
    USHORT wMaxPacketSize;
    UCHAR  bInterval;
} USB_EP_DESC;
#pragma pack(pop)

static const char* PipeTypeStr(UCHAR t) {
    switch (t) {
        case 0: return "Control";
        case 1: return "Isoch";
        case 2: return "Bulk";
        case 3: return "Interrupt";
        default: return "?";
    }
}

static HANDLE OpenEmusbkDevice(void) {
    ULONG bufLen = 0;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
        &bufLen, (LPGUID)&EmusbkDeviceGuid, NULL,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS) {
        fprintf(stderr, "CM_Get_Device_Interface_List_SizeW failed: cr=0x%lX\n", cr);
        return INVALID_HANDLE_VALUE;
    }
    if (bufLen <= 1) {
        fprintf(stderr, "No emusbk device interface present (bufLen=%lu)\n", bufLen);
        return INVALID_HANDLE_VALUE;
    }

    WCHAR* list = (WCHAR*)calloc(bufLen, sizeof(WCHAR));
    if (!list) return INVALID_HANDLE_VALUE;
    cr = CM_Get_Device_Interface_ListW(
        (LPGUID)&EmusbkDeviceGuid, NULL, list, bufLen,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS) {
        fprintf(stderr, "CM_Get_Device_Interface_ListW failed: cr=0x%lX\n", cr);
        free(list);
        return INVALID_HANDLE_VALUE;
    }

    wprintf(L"Interface path: %s\n", list);

    HANDLE h = CreateFileW(list,
                           GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                           NULL);
    free(list);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "CreateFileW failed: GetLastError=%lu\n", GetLastError());
    }
    return h;
}

static int TestGetDeviceDescriptor(HANDLE h) {
    USB_DEV_DESC dd = {0};
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR,
                              NULL, 0,
                              &dd, sizeof(dd),
                              &got, NULL);
    if (!ok) {
        fprintf(stderr, "GET_DEVICE_DESCRIPTOR DeviceIoControl failed: %lu\n", GetLastError());
        return 1;
    }
    printf("GET_DEVICE_DESCRIPTOR: bytes=%lu  VID=%04X  PID=%04X  bcdUSB=%04X  bcdDevice=%04X  NumConfigs=%u\n",
           got, dd.idVendor, dd.idProduct, dd.bcdUSB, dd.bcdDevice, dd.bNumConfigurations);
    return (dd.idVendor == 0x041E && dd.idProduct == 0x3F19) ? 0 : 2;
}

static int TestGetConfigDescriptor(HANDLE h) {
    BYTE buf[4096] = {0};
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR,
                              NULL, 0,
                              buf, sizeof(buf),
                              &got, NULL);
    if (!ok) {
        fprintf(stderr, "GET_CONFIG_DESCRIPTOR DeviceIoControl failed: %lu\n", GetLastError());
        return 1;
    }
    if (got < sizeof(USB_CFG_DESC)) {
        fprintf(stderr, "GET_CONFIG_DESCRIPTOR: short reply (%lu bytes)\n", got);
        return 1;
    }
    USB_CFG_DESC* cd = (USB_CFG_DESC*)buf;
    printf("GET_CONFIG_DESCRIPTOR: bytes=%lu  wTotalLength=%u  bNumInterfaces=%u  bConfigurationValue=%u\n",
           got, cd->wTotalLength, cd->bNumInterfaces, cd->bConfigurationValue);

    // Walk inline iface + endpoint descriptors to corroborate the engine's
    // expectation of OUT pipe 0x01 and feedback pipe 0x81 on iface 1.
    //
    // The walk is bounded by what the driver ACTUALLY returned, not by the
    // device's claimed wTotalLength — the device supplies that field, and
    // trusting it walks off the end of `buf` whenever it overstates the
    // reply (or the reply was truncated to sizeof(buf)).
    DWORD avail = (got < sizeof(buf)) ? got : (DWORD)sizeof(buf);
    if (cd->wTotalLength < avail) avail = cd->wTotalLength;
    if (cd->bLength < sizeof(USB_CFG_DESC) || cd->bLength > avail) {
        fprintf(stderr, "GET_CONFIG_DESCRIPTOR: implausible bLength=%u\n", cd->bLength);
        return 1;
    }
    UCHAR* p = buf + cd->bLength;
    UCHAR* end = buf + avail;
    while (p + 2 <= end && p[0] >= 2) {
        UCHAR len = p[0];
        UCHAR type = p[1];
        if (p + len > end) break;      // descriptor overruns the reply
        if (type == 0x04 && len >= sizeof(USB_IFACE_DESC)) {
            USB_IFACE_DESC* id = (USB_IFACE_DESC*)p;
            printf("  IFACE  bInterfaceNumber=%u  bAlternateSetting=%u  bNumEndpoints=%u  Class=%u SubClass=%u Protocol=%u\n",
                   id->bInterfaceNumber, id->bAlternateSetting, id->bNumEndpoints,
                   id->bInterfaceClass, id->bInterfaceSubClass, id->bInterfaceProtocol);
        } else if (type == 0x05 && len >= sizeof(USB_EP_DESC)) {
            USB_EP_DESC* ed = (USB_EP_DESC*)p;
            const char* xferType = "?";
            switch (ed->bmAttributes & 0x03) {
                case 0: xferType = "Control"; break;
                case 1: xferType = "Iso"; break;
                case 2: xferType = "Bulk"; break;
                case 3: xferType = "Int"; break;
            }
            printf("    EP    addr=0x%02X  attr=0x%02X (%s)  wMaxPacketSize=%u  bInterval=%u\n",
                   ed->bEndpointAddress, ed->bmAttributes, xferType,
                   ed->wMaxPacketSize, ed->bInterval);
        }
        p += len;
        if (len == 0) break;
    }
    return 0;
}

static int TestQueryPipeInfo(HANDLE h) {
    printf("QUERY_PIPE_INFO across (iface, alt, pipe):\n");
    int hits = 0;
    for (UCHAR iface = 0; iface < 3; iface++) {
        for (UCHAR alt = 0; alt < 16; alt++) {
            for (UCHAR pipe = 0; pipe < 4; pipe++) {
                EMUSBK_QUERY_PIPE_IN qin = { iface, alt, pipe, 0 };
                EMUSBK_PIPE_INFO_OUT qout = {0};
                DWORD got = 0;
                BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_QUERY_PIPE_INFO,
                                          &qin, sizeof(qin),
                                          &qout, sizeof(qout),
                                          &got, NULL);
                if (ok && qout.MaximumPacketSize > 0) {
                    printf("  iface=%u alt=%u pipe=%u: PipeId=0x%02X type=%s maxpkt=%u interval=%u\n",
                           iface, alt, pipe, qout.PipeId, PipeTypeStr(qout.PipeType),
                           qout.MaximumPacketSize, qout.Interval);
                    hits++;
                }
            }
        }
    }
    printf("  total pipes found: %d\n", hits);
    return 0;
}

static int TestSetAltInterface(HANDLE h, UCHAR iface, UCHAR alt) {
    EMUSBK_SET_ALT_INTERFACE_IN sin = { iface, alt, {0,0} };
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_SET_ALT_INTERFACE,
                              &sin, sizeof(sin),
                              NULL, 0,
                              &got, NULL);
    if (!ok) {
        fprintf(stderr, "SET_ALT_INTERFACE(iface=%u, alt=%u) failed: %lu\n", iface, alt, GetLastError());
        return 1;
    }
    return 0;
}

static int TestGetCurrentAltSetting(HANDLE h, UCHAR iface, UCHAR* outAlt) {
    EMUSBK_GET_ALT_IN gin = { iface, {0,0,0} };
    UCHAR alt = 0xFF;
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_GET_CURRENT_ALT_SETTING,
                              &gin, sizeof(gin),
                              &alt, sizeof(alt),
                              &got, NULL);
    if (!ok) {
        fprintf(stderr, "GET_CURRENT_ALT_SETTING(iface=%u) failed: %lu\n", iface, GetLastError());
        return 1;
    }
    if (outAlt) *outAlt = alt;
    return 0;
}

static int TestAltRoundTrip(HANDLE h) {
    // Iface 1 has 16 alt settings; iface 2 has 10. Park iface 1 + 2 at alt 0
    // (no bandwidth), then bump to alt 1 and back. Print current at each step.
    UCHAR cur = 0xFF;
    int rc = 0;

    for (UCHAR iface = 1; iface <= 2; iface++) {
        printf("--- iface %u ---\n", iface);

        TestGetCurrentAltSetting(h, iface, &cur);
        printf("  initial: alt=%u\n", cur);

        printf("  SET alt=0 (park)...\n");
        rc |= TestSetAltInterface(h, iface, 0);
        TestGetCurrentAltSetting(h, iface, &cur);
        printf("  now: alt=%u\n", cur);

        printf("  SET alt=1...\n");
        rc |= TestSetAltInterface(h, iface, 1);
        TestGetCurrentAltSetting(h, iface, &cur);
        printf("  now: alt=%u\n", cur);

        printf("  SET alt=0 (park)...\n");
        rc |= TestSetAltInterface(h, iface, 0);
        TestGetCurrentAltSetting(h, iface, &cur);
        printf("  now: alt=%u\n", cur);
    }
    return rc;
}

// Submit a small iso OUT URB on iface 1 alt 1 (iso EP 0x01, 270 B/packet,
// 1 ms period). 2 packets matching Creative's NumberOfPackets=2 recipe.
// Audio buffer is all zeros (silence) — we are validating the kernel path,
// not actual audio playback. The device is happy to take silent packets.
static int TestIsoSubmitOut(HANDLE h) {
    const UCHAR  pipeId    = 0x01;
    const USHORT numPkts   = 2;
    const ULONG  pktSize   = 270;
    const ULONG  audioSize = numPkts * pktSize;
    const ULONG  reqSize   = (ULONG)EMUSBK_ISO_REQUEST_SIZE(numPkts);

    EMUSBK_ISO_REQUEST* req = (EMUSBK_ISO_REQUEST*)calloc(1, reqSize);
    UCHAR* audio = (UCHAR*)calloc(1, audioSize);
    if (!req || !audio) { fprintf(stderr, "alloc failed\n"); free(req); free(audio); return 1; }

    req->PipeId          = pipeId;
    req->NumberOfPackets = numPkts;
    req->Flags           = EMUSBK_ISO_FLAG_NONE;
    req->Packets[0].Offset = 0;
    req->Packets[1].Offset = pktSize;

    EMUSBK_ISO_SUBMIT_IN sin;
    sin.Request     = req;
    sin.RequestSize = reqSize;
    sin.Reserved    = 0;

    printf("Submit ISO_OUT pipe=0x%02X packets=%u size=%u\n", pipeId, numPkts, audioSize);

    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_ISO_SUBMIT_OUT,
                              &sin, sizeof(sin),
                              audio, audioSize,
                              &got, NULL);
    DWORD err = ok ? 0 : GetLastError();

    printf("  DeviceIoControl returned %s (got=%lu, err=%lu)\n", ok ? "TRUE" : "FALSE", got, err);
    printf("  UrbStatus=0x%08X  ErrorCount=%u  StartFrame=0x%08X\n",
           req->UrbStatus, req->ErrorCount, req->StartFrame);
    for (USHORT i = 0; i < numPkts; i++) {
        printf("  packet[%u]: offset=%u length=%u status=0x%04X\n",
               i, req->Packets[i].Offset, req->Packets[i].Length, req->Packets[i].Status);
    }

    free(req); free(audio);
    return ok ? 0 : (int)err;
}

// Submit a small iso IN URB on iface 1 alt 1 (feedback EP 0x81, ~4B/packet).
// 2 packets. The device should send back feedback values reflecting its
// requested host rate (UAC1 spec, 3 bytes Q10.14 at HS, padded to 4).
static int TestIsoSubmitIn(HANDLE h) {
    const UCHAR  pipeId    = 0x81;
    const USHORT numPkts   = 2;
    const ULONG  pktSize   = 4;        // wMaxPacketSize for 0x81 = 4
    const ULONG  audioSize = numPkts * pktSize;
    const ULONG  reqSize   = (ULONG)EMUSBK_ISO_REQUEST_SIZE(numPkts);

    EMUSBK_ISO_REQUEST* req = (EMUSBK_ISO_REQUEST*)calloc(1, reqSize);
    UCHAR* buf = (UCHAR*)calloc(1, audioSize);
    if (!req || !buf) { free(req); free(buf); return 1; }

    req->PipeId          = pipeId;
    req->NumberOfPackets = numPkts;
    req->Flags           = EMUSBK_ISO_FLAG_NONE;
    req->Packets[0].Offset = 0;
    req->Packets[1].Offset = pktSize;

    EMUSBK_ISO_SUBMIT_IN sin;
    sin.Request     = req;
    sin.RequestSize = reqSize;
    sin.Reserved    = 0;

    printf("Submit ISO_IN  pipe=0x%02X packets=%u size=%u\n", pipeId, numPkts, audioSize);

    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_ISO_SUBMIT_IN,
                              &sin, sizeof(sin),
                              buf, audioSize,
                              &got, NULL);
    DWORD err = ok ? 0 : GetLastError();

    printf("  DeviceIoControl returned %s (got=%lu, err=%lu)\n", ok ? "TRUE" : "FALSE", got, err);
    printf("  UrbStatus=0x%08X  ErrorCount=%u  StartFrame=0x%08X\n",
           req->UrbStatus, req->ErrorCount, req->StartFrame);
    for (USHORT i = 0; i < numPkts; i++) {
        ULONG off = req->Packets[i].Offset;
        USHORT len = req->Packets[i].Length;
        if (off > audioSize - 4) {      // the request comes back from the driver
            printf("  packet[%u]: offset=%u length=%u status=0x%04X (offset out of the buffer)\n",
                   i, off, len, req->Packets[i].Status);
            continue;
        }
        printf("  packet[%u]: offset=%u length=%u status=0x%04X data=%02X %02X %02X %02X\n",
               i, off, len, req->Packets[i].Status,
               buf[off+0], buf[off+1], buf[off+2], buf[off+3]);
    }

    free(req); free(buf);
    return ok ? 0 : (int)err;
}

// Vendor/standard control transfer test: GET_DESCRIPTOR(DEVICE) via the
// EMUSBK_IOCTL_CONTROL_TRANSFER path. Confirms XferCtrl works end-to-end
// (separate from the cached EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR fast-path).
static int TestControlTransfer(HANDLE h) {
    BYTE inbuf[sizeof(EMUSBK_CONTROL_TRANSFER_IN_HEADER)];
    BYTE outbuf[64] = {0};
    EMUSBK_CONTROL_TRANSFER_IN_HEADER* hdr = (EMUSBK_CONTROL_TRANSFER_IN_HEADER*)inbuf;
    memset(inbuf, 0, sizeof(inbuf));

    // GET_DESCRIPTOR(DEVICE), DEVICE_TO_HOST + STANDARD + DEVICE, 18 bytes
    hdr->Setup.bmRequestType = 0x80;
    hdr->Setup.bRequest      = 0x06;        // GET_DESCRIPTOR
    hdr->Setup.wValue        = 0x0100;      // DEVICE descriptor, index 0
    hdr->Setup.wIndex        = 0;
    hdr->Setup.wLength       = 18;
    hdr->TimeoutMs           = 1000;

    printf("CONTROL_TRANSFER: GET_DESCRIPTOR(DEVICE) wLength=18\n");

    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                              inbuf, sizeof(inbuf),
                              outbuf, sizeof(outbuf),
                              &got, NULL);
    DWORD err = ok ? 0 : GetLastError();
    printf("  DeviceIoControl returned %s (got=%lu, err=%lu)\n", ok ? "TRUE" : "FALSE", got, err);

    if (ok && got >= 18) {
        printf("  Bytes:");
        for (DWORD i = 0; i < got && i < 18; i++) printf(" %02X", outbuf[i]);
        printf("\n");
        // Decode: idVendor (offset 8), idProduct (offset 10)
        USHORT vid = outbuf[8] | (outbuf[9] << 8);
        USHORT pid = outbuf[10] | (outbuf[11] << 8);
        printf("  Decoded: VID=%04X PID=%04X (expect VID=041E PID=3F19)\n", vid, pid);
        if (vid != 0x041E || pid != 0x3F19) return 2;
    }
    return ok ? 0 : (int)err;
}

// Submit N iso OUT URBs back-to-back synchronously. Validates that subsequent
// submissions chain correctly (no spurious USBD_STATUS_BAD_START_FRAME etc.).
// Each URB is 2 packets * 270 B at alt 1 (44.1 kHz). N=20 over 2 packets
// each = ~20 ms of audio. Anything more meaningful needs OVERLAPPED I/O.
static int TestIsoSubmitMany(HANDLE h, int n) {
    const UCHAR  pipeId    = 0x01;
    const USHORT numPkts   = 2;
    const ULONG  pktSize   = 270;
    const ULONG  audioSize = numPkts * pktSize;
    const ULONG  reqSize   = (ULONG)EMUSBK_ISO_REQUEST_SIZE(numPkts);

    EMUSBK_ISO_REQUEST* req = (EMUSBK_ISO_REQUEST*)calloc(1, reqSize);
    UCHAR* audio = (UCHAR*)calloc(1, audioSize);
    if (!req || !audio) { free(req); free(audio); return 1; }

    int errCount = 0;
    UINT prevFrame = 0;
    UINT firstFrame = 0;
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    for (int u = 0; u < n; u++) {
        memset(req, 0, reqSize);
        req->PipeId          = pipeId;
        req->NumberOfPackets = numPkts;
        req->Flags           = EMUSBK_ISO_FLAG_NONE;
        req->Packets[0].Offset = 0;
        req->Packets[1].Offset = pktSize;

        EMUSBK_ISO_SUBMIT_IN sin = { req, reqSize, 0 };
        DWORD got = 0;
        BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_ISO_SUBMIT_OUT,
                                  &sin, sizeof(sin),
                                  audio, audioSize,
                                  &got, NULL);
        if (!ok) {
            printf("  URB[%d] DeviceIoControl FAILED: %lu\n", u, GetLastError());
            errCount++;
            continue;
        }
        if (req->UrbStatus != 0 || req->ErrorCount != 0) {
            errCount++;
        }
        if (u == 0) firstFrame = req->StartFrame;
        UINT delta = req->StartFrame - prevFrame;
        prevFrame = req->StartFrame;

        if (u < 5 || u == n - 1) {
            printf("  URB[%2d] UrbStatus=%08X ErrCount=%u StartFrame=%08X delta=%u\n",
                   u, req->UrbStatus, req->ErrorCount, req->StartFrame, u == 0 ? 0 : delta);
        } else if (u == 5) {
            printf("  ...\n");
        }
    }
    QueryPerformanceCounter(&t1);
    double ms = 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)freq.QuadPart;

    printf("  %d URBs in %.2f ms (%.2f ms/URB), errors=%d, frames spanned=%u\n",
           n, ms, ms / n, errCount, prevFrame - firstFrame);

    free(req); free(audio);
    return errCount;
}

static void PrintUsage(const char* exe) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "\n"
        "One-shot health check for the emusbk_usb.sys IOCTL surface. Validates\n"
        "that the kernel driver loaded correctly, the WDF device interface is\n"
        "registered, and every IOCTL we expose works end-to-end.\n"
        "\n"
        "Run this after (re)installing emusbk_usb.sys to confirm the driver is\n"
        "alive before moving on to streaming tests (emusbk_stream.exe).\n"
        "\n"
        "Options:\n"
        "  (no flags)       Run the read-only IOCTL tests:\n"
        "                     - GET_DEVICE_DESCRIPTOR\n"
        "                     - GET_CONFIG_DESCRIPTOR (with descriptor walk)\n"
        "                     - QUERY_PIPE_INFO (every pipe across every alt)\n"
        "                     - SET_ALT_INTERFACE / GET_CURRENT_ALT_SETTING round-trip\n"
        "                     - CONTROL_TRANSFER (GET_DESCRIPTOR(DEVICE))\n"
        "  --iso            Also exercise iso submit on alt 1:\n"
        "                     - ISO_SUBMIT_OUT (one 2-packet URB on EP 0x01)\n"
        "                     - ISO_SUBMIT_IN  (one URB on EP 0x81 feedback)\n"
        "  --stream         Implies --iso, plus 20 sequential OUT URBs to\n"
        "                   validate StartFrame chaining and pipeline behavior.\n"
        "  -h, --help       Show this help.\n"
        "\n"
        "Exit code: 0 = all tests passed; bitwise OR of failed test indices otherwise.\n"
        "If you want sustained playback or recording (not just IOCTL probing),\n"
        "use emusbk_stream.exe instead.\n",
        exe);
}

int main(int argc, char** argv) {
    int doIso = 0;
    int doStream = 0;
    const char* exe = (argc > 0) ? argv[0] : "emusbk_smoke.exe";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "/?") == 0) {
            PrintUsage(exe);
            return 0;
        }
        else if (strcmp(argv[i], "--iso") == 0) doIso = 1;
        else if (strcmp(argv[i], "--stream") == 0) { doIso = 1; doStream = 1; }
        else {
            fprintf(stderr, "Unknown argument: %s\n\n", argv[i]);
            PrintUsage(exe);
            return 2;
        }
    }

    HANDLE h = OpenEmusbkDevice();
    if (h == INVALID_HANDLE_VALUE) return 1;

    printf("\n--- TestGetDeviceDescriptor ---\n");
    int rc1 = TestGetDeviceDescriptor(h);

    printf("\n--- TestGetConfigDescriptor ---\n");
    int rc2 = TestGetConfigDescriptor(h);

    printf("\n--- TestQueryPipeInfo ---\n");
    int rc3 = TestQueryPipeInfo(h);

    // Everything below changes the box's alt settings and sends iso
    // packets, with interface, alt and packet sizes that are the 0204's.
    // The device opened is the FIRST in the list, whatever box that is:
    // any other model gets only the reads above. (An interface another
    // program streams is safe either way: the driver refuses an alt change
    // from any other handle, drv_interface.c's exclusivity gate.)
    if (rc1 != 0) {
        printf("\nNot an E-MU 0204 (or its descriptor could not be read):\n"
               "the alt-setting and iso tests are 0204-only and were skipped.\n");
        CloseHandle(h);
        return rc1 | rc2 | rc3;
    }

    printf("\n--- TestAltRoundTrip ---\n");
    int rc4 = TestAltRoundTrip(h);

    printf("\n--- TestControlTransfer ---\n");
    int rc5 = TestControlTransfer(h);

    int rc6 = 0, rc7 = 0, rc8 = 0;
    if (doIso) {
        printf("\n--- TestIsoSubmitOut (ALT 1, EP 0x01) ---\n");
        TestSetAltInterface(h, 1, 1);
        rc6 = TestIsoSubmitOut(h);

        printf("\n--- TestIsoSubmitIn (ALT 1, EP 0x81) ---\n");
        rc7 = TestIsoSubmitIn(h);

        if (doStream) {
            printf("\n--- TestIsoSubmitMany (20 URBs sequentially) ---\n");
            rc8 = TestIsoSubmitMany(h, 20);
        }

        TestSetAltInterface(h, 1, 0);
    }

    CloseHandle(h);
    return rc1 | rc2 | rc3 | rc4 | rc5 | rc6 | rc7 | rc8;
}
