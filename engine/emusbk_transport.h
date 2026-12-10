// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_transport.h - the USB transport the engine streams through.
//
// The engine (emusbk_engine.c) knows the E-mu protocol: alt matrix, the
// rate-set control transfers, feedback decoding, packet sizing, the HS-3
// prefix, the iso chain self-heal. What it does NOT know, after this
// header, is how a USB request reaches the device. That is a backend:
//
//   windows/transport/emusbk_transport_win.c   emusbk_usb.sys through its
//                                              IOCTLs, OVERLAPPED completion
//   macos/transport/emusbk_transport_iokit.c   IOKit's user-space USB
//                                              library, isochronous callbacks
//
// The engine's run loop is unchanged in shape: submit N iso requests,
// wait for any to complete, reap it, refill, resubmit. A backend whose
// completions are callbacks (IOKit) queues them and the wait pops the
// queue; one whose completions are events (Windows) waits on the events.
//
// THE ISO REQUEST LAYOUT IS THE KERNEL CONTRACT'S, BY DESIGN. EmuIsoRequest
// is field-for-field EMUSBK_ISO_REQUEST (windows/kernel/transport/
// emusbk_ioctl.h) so the Windows backend passes it through untouched;
// the backend static-asserts that. It is also a perfectly good portable
// description of an isochronous transfer: a pipe, a packet table with
// offsets in, lengths and statuses out, and a frame number.
//
// Errors are CLASSIFIED, because the engine acts on the class:
//   EMU_TR_BUSY   another client owns this interface (the per-interface
//                 claim; Windows ERROR_SHARING_VIOLATION). Not retried.
//   EMU_TR_GONE   the device left the bus. The run loop stops at once.
//   EMU_TR_FAIL   anything else; the run loop's consecutive-error net
//                 decides. The raw OS code is kept for the message.

#ifndef EMUSBK_TRANSPORT_H
#define EMUSBK_TRANSPORT_H

#include "emusbk_os.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- result classes ---------------------------------------------------
#define EMU_TR_OK    0
#define EMU_TR_FAIL  1
#define EMU_TR_BUSY  2
#define EMU_TR_GONE  3

// ---- the isochronous request (= EMUSBK_ISO_REQUEST) -------------------
typedef struct {
    ULONG  Offset;    // [in]  byte offset into the buffer
    USHORT Length;    // [out] bytes actually transferred this packet
    USHORT Status;    // [out] per-packet status, 0 = success
} EmuIsoPacket;

#define EMU_ISO_FLAG_NONE 0

typedef struct {
    UCHAR  PipeId;             // [in]  endpoint address (0x01 OUT, 0x81/0x82 IN)
    UCHAR  Reserved0;
    USHORT NumberOfPackets;    // [in]
    ULONG  Flags;              // [in]  EMU_ISO_FLAG_*
    UINT   StartFrame;         // [out] the frame the transfer was scheduled in
    UINT   UrbStatus;          // [out] whole-transfer status, 0 = success
    USHORT ErrorCount;         // [out] packets that did not succeed
    USHORT Reserved1;
    EmuIsoPacket Packets[1];   // [in/out] NumberOfPackets entries
} EmuIsoRequest;

#define EMU_ISO_REQUEST_SIZE(N) \
    (sizeof(EmuIsoRequest) - sizeof(EmuIsoPacket) + (N) * sizeof(EmuIsoPacket))

// ---- a control transfer's setup packet --------------------------------
typedef struct {
    UCHAR  bmRequestType;      // bit 7 = direction (1 = device to host)
    UCHAR  bRequest;
    USHORT wValue;
    USHORT wIndex;
    USHORT wLength;
} EmuSetupPacket;

// ---- a device, as enumeration reports it --------------------------------
// interface_path is what EmuTransportOpen takes. instance_id is the
// STABLE identity (the serial-bearing parent devnode on Windows; the
// serial itself on the Mac) - routing keys and settings hang off it.
typedef struct {
    wchar_t      interface_path[256];
    wchar_t      instance_id[128];
    unsigned int pid;                   // 0x3F02 / 0x3F04 / 0x3F0A / 0x3F19
    char         family_name[32];       // "0202 USB" / "Tracker Pre" / ...
} EmusbkDeviceInfo;

// The four models by USB PID; NULL for anything else.
static __inline const char* EmuFamilyNameForPid(unsigned pid) {
    switch (pid) {
        case 0x3F02: return "0202 USB";
        case 0x3F04: return "0404 USB";
        case 0x3F0A: return "Tracker Pre";
        case 0x3F19: return "0204 USB";
        default:     return NULL;
    }
}

// ---- the transport ----------------------------------------------------
typedef struct EmuTransport EmuTransport;   // one open device
typedef struct EmuIsoSlot   EmuIsoSlot;     // one in-flight transfer's completion state

// Open a device by its interface path (NULL = the first one present).
// NULL on failure; *os_err (may be NULL) receives the raw OS code, which
// is what EngineLastOpenError reports.
EmuTransport* EmuTransportOpen(const wchar_t* device_path, int* os_err);
void          EmuTransportClose(EmuTransport* t);

// The raw OS code of the last call on this transport that failed, for
// messages. Classification is in the return values.
unsigned EmuTransportLastOsError(const EmuTransport* t);

// Select an alternate setting. ONE attempt; the engine owns the retry
// policy. EMU_TR_BUSY when another client holds the interface.
int EmuTransportSetAlt(EmuTransport* t, UCHAR iface, UCHAR alt);

// A control transfer. `data` is the payload (setup->wLength bytes), in
// either direction per bmRequestType bit 7. *got (may be NULL) receives
// the bytes moved.
int EmuTransportControl(EmuTransport* t, const EmuSetupPacket* setup,
                        void* data, unsigned timeout_ms, unsigned* got);

// Re-base an iso pipe (the cheap remedy for a stalled frame chain), and
// the whole-device reset the panel offers.
int EmuTransportResetPipe(EmuTransport* t, UCHAR pipe_id);
int EmuTransportResetDevice(EmuTransport* t);

// Isochronous transfers. A slot is the per-transfer completion state;
// the engine keeps one per URB and reuses it for the stream's life.
EmuIsoSlot* EmuIsoSlotCreate(EmuTransport* t);
void        EmuIsoSlotDestroy(EmuIsoSlot* s);

// Submit. Direction from req->PipeId (bit 7). req_size is
// EMU_ISO_REQUEST_SIZE(req->NumberOfPackets). The request and the buffer
// belong to the caller and must stay valid until the completion is
// reaped. EMU_TR_OK means "in flight"; anything else means it never flew.
int EmuIsoSubmit(EmuTransport* t, EmuIsoSlot* s, EmuIsoRequest* req,
                 ULONG req_size, void* buf, ULONG bytes);

// Wait for any of n slots to complete: its index, or -1 on timeout.
int EmuIsoWaitAny(EmuIsoSlot* const* slots, unsigned n, unsigned timeout_ms);

// Reap a completion. wait = 1 blocks until the transfer is done (used
// after a cancel, to know the buffer is free). *got (may be NULL) receives
// the bytes moved. EMU_TR_OK / EMU_TR_FAIL / EMU_TR_GONE; the request's
// UrbStatus / ErrorCount / Packets[] are filled in either way.
int EmuIsoResult(EmuTransport* t, EmuIsoSlot* s, int wait, ULONG* got);

// Cancel every in-flight transfer on this device. Each still needs its
// EmuIsoResult(wait=1) before its buffer may be freed.
void EmuIsoCancelAll(EmuTransport* t);

// ---- enumeration ------------------------------------------------------
// Fills out[0..*count-1] with the devices present; *count is capacity in,
// found out. 0 on success (zero devices is success), non-zero on a
// lookup failure.
int      EmuTransportEnumerate(EmusbkDeviceInfo* out, int* count);
// The PID of the first device present, 0 if none.
unsigned EmuTransportFirstPid(void);

#ifdef __cplusplus
}
#endif
#endif /* EMUSBK_TRANSPORT_H */
