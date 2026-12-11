// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_transport_iokit.c - the macOS backend of engine/emusbk_transport.h:
// IOKit's user-space USB library (IOUSBLib), the low-latency isochronous
// calls, completions on one CFRunLoop thread for the whole process.
//
// The fourth implementation of the interface (Windows: IOCTLs to our own
// driver; Linux: usbfs). The engine's URB recipe is untouched: one IOKit
// isochronous request per EmuIsoRequest, one frame-list entry per packet.
// What the other backends did for the engine is mapped like this (the
// macOS facts are the reference driver's measurements, bbatarelo/
// emu-apple-silicon docs/FINDINGS.md "macOS platform behaviour"):
//
//   low-latency calls only  LowLatencyRead/WriteIsochPipeAsync give one
//                           frame-list entry per SERVICE INTERVAL; the
//                           classic Read/WriteIsochPipeAsync give one per
//                           1 ms frame and so drive a bInterval 3 endpoint
//                           (HS-3, two packets a millisecond) at half rate.
//                           Their buffers must come from
//                           LowLatencyCreateBuffer, so each slot owns a
//                           data buffer and a frame list made that way and
//                           the engine's buffer is copied in (OUT, at
//                           submit) or out (IN, at completion).
//   buffer layout           IOKit lays a request's packets out by
//                           frReqCount: OUT packed (frReqCount = the packet
//                           size), IN at a fixed stride (frReqCount =
//                           wMaxPacketSize, a short packet leaves a gap).
//                           The engine's Packets[i].Offset already IS that
//                           layout on every platform (FillURB: IN at
//                           pktMaxBytes stride), so frReqCount = the offset
//                           delta, as usbfs does.
//   the StartFrame chain    IOKit has no ISO_ASAP: every request names its
//                           bus frame. Each endpoint keeps the next frame;
//                           the first submit after open, a set-alt or a
//                           pipe reset starts EMU_IOKIT_LEAD_MS ahead of
//                           GetBusFrameNumber, the ones after it are
//                           contiguous. A submit whose frame is already
//                           past (kIOReturnIsoTooOld, the engine ran late)
//                           is re-based from the current frame with twice
//                           the lead and tried once more - what the Windows
//                           driver's IsFreshPipeReset and usbfs's ASAP do
//                           for a chain that fell behind.
//   kIOReturnUnderrun       is the NORMAL completion of an IN packet shorter
//                           than wMaxPacketSize - on an asynchronous
//                           endpoint, every packet. It is success here.
//   OVERLAPPED completion   a slot is DONE once its callback ran (on the
//                           run-loop thread, which copies the results into
//                           the request). WaitAny sleeps on the box's
//                           condition variable and answers the done slot
//                           that completed FIRST - the oldest, the order
//                           the engine wants (on Windows it needs
//                           EngOldestDone to get it back).
//   CancelIoEx + reap       CancelAll aborts every pipe this handle has
//                           requests on; each comes back kIOReturnAborted
//                           and the engine reaps it with a blocking
//                           IsoResult, so a buffer is never freed under a
//                           DMA - the same rule as everywhere.
//   two handles per box     the hub opens a box once per direction. IOKit
//                           interface opens are exclusive, so the second
//                           open of a path in this process SHARES the
//                           first one's interfaces, run-loop sources and
//                           slot list (a refcounted record); the box is
//                           released when the last handle closes. A
//                           non-zero alt is owned by the handle that set
//                           it and refused to the other (EMU_TR_BUSY), as
//                           usbfs does, which is how the hub learns a
//                           direction is in use.
//
// No kernel driver has to be detached: the four boxes are vendor-class
// (0xFF) on every audio interface, so nothing in macOS binds them. The
// interfaces open from any user process - no entitlement, no root. The
// 0404's MIDI interface (3) is not opened.
//
// Errors are IOReturn values (EmuTransportLastOsError). Classified the
// way the engine acts on them: no device / not attached / offline = gone;
// exclusive access = someone else holds it; everything else a failure -
// unless the box has left the registry, which is gone too: an unplug
// mid-stream returns none of the "gone" codes (StillAttached).
//
// Identity: the serial string where it is usable (the 0404 here reports
// "E-MU-CC-3F04-..."), else the port (locationID) plus vid:pid, through
// the shared rule in engine/emusbk_identity.h, as on Linux. The interface
// path EmuTransportOpen takes is "iokit:<registry entry id>", valid while
// the box stays plugged in (a replug is a new path, as on the others).

#if defined(__APPLE__)

#include "../../engine/emusbk_transport.h"
#include "../../engine/emusbk_identity.h"
#include "emusbk_transport_iokit.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOReturn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EMU_USB_VID         0x041E
#define EMU_IFACES_CLAIMED  3      // 0 control/rate, 1 playback (+ feedback), 2 capture
#define EMU_IOKIT_LEAD_MS   4      // first frame of a fresh chain, ahead of the bus
#define EMU_REAP_CAP_MS     3000   // a blocking reap never waits longer than this

typedef IOUSBInterfaceInterface942 Intf;
typedef IOUSBDeviceInterface942    Dev;

typedef struct Shared Shared;

struct EmuIsoSlot {
    Shared*                   sh;
    EmuTransport*             owner;
    // The low-latency buffers, made on (and only valid with) ll_intf.
    Intf**                    ll_intf;
    void*                     ll_buf;
    IOByteCount               ll_buf_cap;
    UInt32                    ll_buf_kind;     // kUSBLowLatencyReadBuffer / WriteBuffer
    IOUSBLowLatencyIsocFrame* ll_frames;
    unsigned                  ll_frames_cap;
    // The request in flight.
    EmuIsoRequest*            req;
    void*                     user_buf;        // the engine's buffer (IN: copied into at completion)
    ULONG                     bytes;
    unsigned                  packets;
    UInt8                     pipe_id;
    UInt64                    frame_start;
    ULONG                     got;
    UInt64                    stamp;           // frTimeStamp of the last frame processed (mach ticks), 0 = none
    IOReturn                  status;
    unsigned long long        done_seq;        // completion order, for "oldest first"
    int                       in_flight;
    int                       done;
    // Completed by the reap cap while IOKit still held it (audit 3 T1): its
    // buffers and the slot itself (IsoComplete's refcon) stay IOKit's, so it
    // is never submitted again and never freed - leaked, as Windows leaks a
    // stuck engine. Cleared if IOKit gives it back after all.
    int                       abandoned;
    EmuIsoSlot*               next;
};

typedef struct {
    UInt8  iface;      // 0..EMU_IFACES_CLAIMED-1, valid when ref != 0
    UInt8  ref;        // the pipeRef (1..GetNumEndpoints)
    UInt8  interval;   // raw bInterval (HS: 2^(n-1) microframes)
    UInt16 maxpkt;
} PipeInfo;

struct Shared {
    uint64_t           entry_id;
    char               path[64];
    int                refs;
    io_service_t       service;
    Intf**             intf[EMU_IFACES_CLAIMED];
    CFRunLoopSourceRef src[EMU_IFACES_CLAIMED];
    PipeInfo           pipe[256];                 // by endpoint address
    UInt64             next_frame[256];
    unsigned char      fresh[256];                // next submit re-bases the chain
    // The hardware completion time of the request the engine REAPED last on
    // each endpoint, and a count of them (EmuIokitLastStamp).
    UInt64             stamp[256];
    unsigned long long stamp_seq[256];
    EmuTransport*      alt_owner[EMU_IFACES_CLAIMED];
    unsigned long long refused_ms[EMU_IFACES_CLAIMED];
    pthread_mutex_t    m;                         // slots, done flags, pipe map, frames
    pthread_cond_t     cv;                        // a completion landed
    EmuIsoSlot*        slots;
    unsigned long long seq;
    int                gone;
    Shared*            next;
};

struct EmuTransport {
    Shared*  sh;
    IOReturn last_err;
};

static pthread_mutex_t g_boxes_m = PTHREAD_MUTEX_INITIALIZER;
static Shared*         g_boxes;

// ---- THE COMMAND LOG (2026-12-01) --------------------------------------------
// Every request that WRITES to a box (a SET), every request that fails, and
// every time a box's interfaces are claimed or let go: when, which box
// (its IORegistry id), which thread, the request and its first bytes, how
// long it took, what came back. Reads are polled all the time and are only
// counted. To find the sequence that leaves a box not answering - a box that
// passes everything under the Windows driver, so the cause is in what the
// Mac sends it.
static void CtrlLog(const Shared* sh, const char* what, const IOUSBDevRequestTO* rq,
                    double ms, IOReturn r) {
    char thread[32] = "";
    unsigned long long now = EmuTickMs();
    pthread_getname_np(pthread_self(), thread, sizeof(thread));
    if (rq) {
        const unsigned char* d = (const unsigned char*)rq->pData;
        char bytes[24] = "";
        unsigned i;
        for (i = 0; d && i < rq->wLength && i < 4; i++) snprintf(bytes + strlen(bytes), sizeof(bytes) - strlen(bytes), "%02X", d[i]);
        fprintf(stderr, "ctrl %llu.%03llu %s box %llx [%s] %s rt %02X rq %02X val %04X idx %04X len %u data %s %.1f ms -> 0x%08X\n",
                now / 1000ull, now % 1000ull, what, sh ? (unsigned long long)sh->entry_id : 0ull,
                thread[0] ? thread : "?", (rq->bmRequestType & 0x80) ? "GET" : "SET",
                rq->bmRequestType, rq->bRequest, rq->wValue, rq->wIndex, rq->wLength, bytes, ms, (unsigned)r);
    } else {
        fprintf(stderr, "ctrl %llu.%03llu %s box %llx [%s]\n", now / 1000ull, now % 1000ull, what,
                sh ? (unsigned long long)sh->entry_id : 0ull, thread[0] ? thread : "?");
    }
}

// ---- the completion thread ------------------------------------------------
// One CFRunLoop for the process. Every interface's async event source is
// added to it; IOKit runs the callbacks there.
static pthread_mutex_t g_rl_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rl_cv = PTHREAD_COND_INITIALIZER;
static CFRunLoopRef    g_rl;

static void KeepAlive(CFRunLoopTimerRef t, void* info) { (void)t; (void)info; }

static void* RunLoopThread(void* arg) {
    CFRunLoopTimerRef keep;
    (void)arg;
    pthread_setname_np("emusbk usb completions");
    // The completions feed real-time engines; the copy they do is small.
    (void)EmuThreadRealtime();
    keep = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 1e9, 1e9,
                                0, 0, KeepAlive, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), keep, kCFRunLoopCommonModes);
    pthread_mutex_lock(&g_rl_m);
    g_rl = CFRunLoopGetCurrent();
    CFRetain(g_rl);
    pthread_cond_broadcast(&g_rl_cv);
    pthread_mutex_unlock(&g_rl_m);
    for (;;) CFRunLoopRun();
    return NULL;
}

static CFRunLoopRef CompletionLoop(void) {
    pthread_mutex_lock(&g_rl_m);
    if (!g_rl) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, RunLoopThread, NULL) == 0) {
            while (!g_rl) pthread_cond_wait(&g_rl_cv, &g_rl_m);
        }
        pthread_attr_destroy(&at);
    }
    pthread_mutex_unlock(&g_rl_m);
    return g_rl;
}

// ---- classification ---------------------------------------------------------
static int IsGoneCode(IOReturn r) {
    return r == kIOReturnNoDevice || r == kIOReturnNotAttached ||
           r == kIOReturnOffline  || r == kIOReturnNotOpen;
}

static int Classify(IOReturn r) {
    if (r == kIOReturnSuccess) return EMU_TR_OK;
    if (r == kIOReturnExclusiveAccess) return EMU_TR_BUSY;
    if (IsGoneCode(r)) return EMU_TR_GONE;
    return EMU_TR_FAIL;
}

// Is the box still on the bus? IOKit does NOT say "no device" when it is
// unplugged mid-stream - measured 2026-11-29 on the 0404: the completions
// came back 0xE000400E, the submits kIOReturnNotFound / NotReady, the
// set-alts kIOReturnBadArgument, and the engine needed 37 errors to give up.
// So a failure asks the registry: a terminated device no longer matches its
// own entry id. A mach call, only ever on an error path.
static int StillAttached(const Shared* sh) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(sh->entry_id));
    if (s == IO_OBJECT_NULL) return 0;
    IOObjectRelease(s);
    return 1;
}

// Classify a failure on this box: gone when the code says so OR the box has
// left the registry (and then the record is marked, so the next open makes a
// fresh one instead of sharing a dead one).
static int ClassifyOn(Shared* sh, IOReturn r) {
    const int c = Classify(r);
    if (c == EMU_TR_FAIL && !StillAttached(sh)) { sh->gone = 1; return EMU_TR_GONE; }
    if (c == EMU_TR_GONE) sh->gone = 1;
    return c;
}

static void FreshAll(Shared* sh) { memset(sh->fresh, 1, sizeof(sh->fresh)); }

// =====================================================================
// Registry helpers
// =====================================================================

static int RegU32(io_service_t s, const char* key, unsigned* out) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFTypeRef v;
    int ok = 0;
    if (!k) return 0;
    v = IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0);
    CFRelease(k);
    if (!v) return 0;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        SInt64 n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n)) { *out = (unsigned)n; ok = 1; }
    }
    CFRelease(v);
    return ok;
}

static int RegStr(io_service_t s, const char* key, char* out, size_t cap) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFTypeRef v;
    int ok = 0;
    if (!k) return 0;
    v = IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0);
    CFRelease(k);
    if (!v) return 0;
    if (CFGetTypeID(v) == CFStringGetTypeID())
        ok = CFStringGetCString((CFStringRef)v, out, (CFIndex)cap, kCFStringEncodingUTF8) ? 1 : 0;
    CFRelease(v);
    return ok;
}

// =====================================================================
// Open / close
// =====================================================================

static Intf** InterfaceFor(io_service_t ifsvc) {
    IOCFPlugInInterface** plug = NULL;
    Intf** intf = NULL;
    SInt32 score = 0;
    if (IOCreatePlugInInterfaceForService(ifsvc, kIOUSBInterfaceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &plug, &score) != kIOReturnSuccess || !plug)
        return NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID942), (LPVOID*)&intf);
    IODestroyPlugInInterface(plug);
    return intf;
}

// Refresh the pipe map for one interface after its alt changed. Under sh->m.
static void MapPipes(Shared* sh, unsigned iface) {
    UInt8 n = 0, i;
    unsigned a;
    Intf** intf = sh->intf[iface];
    for (a = 0; a < 256; a++) if (sh->pipe[a].ref && sh->pipe[a].iface == iface) memset(&sh->pipe[a], 0, sizeof(PipeInfo));
    if (!intf || (*intf)->GetNumEndpoints(intf, &n) != kIOReturnSuccess) return;
    for (i = 1; i <= n; i++) {
        UInt8 dir = 0, num = 0, type = 0, interval = 0;
        UInt16 maxpkt = 0;
        if ((*intf)->GetPipeProperties(intf, i, &dir, &num, &type, &maxpkt, &interval) != kIOReturnSuccess) continue;
        a = (unsigned)(num & 0x0F) | (dir == kUSBIn ? 0x80u : 0u);
        sh->pipe[a].iface    = (UInt8)iface;
        sh->pipe[a].ref      = i;
        sh->pipe[a].interval = interval ? interval : 1;
        sh->pipe[a].maxpkt   = maxpkt;
        sh->fresh[a]         = 1;
    }
}

static void ReleaseInterfaces(Shared* sh) {
    unsigned i;
    for (i = 0; i < EMU_IFACES_CLAIMED; i++) {
        if (sh->src[i]) {
            if (g_rl) CFRunLoopRemoveSource(g_rl, sh->src[i], kCFRunLoopCommonModes);
            sh->src[i] = NULL;       // owned by the interface; not released here
        }
        if (sh->intf[i]) {
            (*sh->intf[i])->USBInterfaceClose(sh->intf[i]);
            (*sh->intf[i])->Release(sh->intf[i]);
            sh->intf[i] = NULL;
        }
    }
}

static int OpenInterfaces(Shared* sh, IOReturn* err) {
    io_iterator_t it = IO_OBJECT_NULL;
    io_service_t  child;
    CFRunLoopRef  rl = CompletionLoop();
    if (!rl) { *err = kIOReturnNoResources; return 0; }
    if (IORegistryEntryGetChildIterator(sh->service, kIOServicePlane, &it) != KERN_SUCCESS) {
        *err = kIOReturnNotFound;
        return 0;
    }
    while ((child = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        unsigned num = 0xFF;
        Intf** intf;
        IOReturn r;
        if (!IOObjectConformsTo(child, "IOUSBHostInterface") ||
            !RegU32(child, "bInterfaceNumber", &num) || num >= EMU_IFACES_CLAIMED || sh->intf[num]) {
            IOObjectRelease(child);
            continue;
        }
        intf = InterfaceFor(child);
        IOObjectRelease(child);
        if (!intf) continue;
        r = (*intf)->USBInterfaceOpen(intf);
        if (r != kIOReturnSuccess) {
            (*intf)->Release(intf);
            if (num == 0 || r == kIOReturnExclusiveAccess) {
                // The control interface is not optional; an interface another
                // process holds (a HAL plug-in, a second copy of us) is not ours.
                *err = r;
                IOObjectRelease(it);
                return 0;
            }
            continue;
        }
        sh->intf[num] = intf;
        if ((*intf)->CreateInterfaceAsyncEventSource(intf, &sh->src[num]) == kIOReturnSuccess && sh->src[num]) {
            CFRunLoopAddSource(rl, sh->src[num], kCFRunLoopCommonModes);
            CFRunLoopWakeUp(rl);
        }
        MapPipes(sh, num);
    }
    IOObjectRelease(it);
    if (!sh->intf[0]) { *err = kIOReturnNotFound; return 0; }
    return 1;
}

static int ParsePath(const char* path, uint64_t* id) {
    char* end = NULL;
    unsigned long long v;
    if (strncmp(path, "iokit:", 6) != 0) return 0;
    v = strtoull(path + 6, &end, 16);
    if (!end || *end || v == 0) return 0;
    *id = (uint64_t)v;
    return 1;
}

static int FirstDevicePath(char* out, size_t cap);

// The box record for a path: the one already open in this process, or a
// new one (opened, interfaces claimed). Under g_boxes_m.
static Shared* SharedAcquire(const char* path, IOReturn* err) {
    Shared* sh;
    uint64_t id;
    io_service_t svc;
    for (sh = g_boxes; sh; sh = sh->next) {
        if (strcmp(sh->path, path) == 0 && !sh->gone) { sh->refs++; return sh; }
    }
    // A kept record whose box has gone (unplugged, re-enumerated): let go of
    // it now - nothing holds it, and its interfaces are dead.
    {
        Shared** pp = &g_boxes;
        while (*pp) {
            Shared* k = *pp;
            if (k->refs == 0 && (k->gone || !StillAttached(k))) {
                *pp = k->next;
                CtrlLog(k, "DROP", NULL, 0, 0);
                ReleaseInterfaces(k);
                IOObjectRelease(k->service);
                pthread_cond_destroy(&k->cv);
                pthread_mutex_destroy(&k->m);
                free(k);
                continue;
            }
            pp = &k->next;
        }
    }
    if (!ParsePath(path, &id)) { *err = kIOReturnBadArgument; return NULL; }
    svc = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(id));
    if (svc == IO_OBJECT_NULL) { *err = kIOReturnNoDevice; return NULL; }
    sh = (Shared*)calloc(1, sizeof(*sh));
    if (!sh) { IOObjectRelease(svc); *err = kIOReturnNoMemory; return NULL; }
    sh->entry_id = id;
    sh->service  = svc;
    sh->refs     = 1;
    snprintf(sh->path, sizeof(sh->path), "%.63s", path);
    pthread_mutex_init(&sh->m, NULL);
    pthread_cond_init(&sh->cv, NULL);
    FreshAll(sh);
    CtrlLog(sh, "OPEN", NULL, 0, 0);
    if (!OpenInterfaces(sh, err)) {
        ReleaseInterfaces(sh);
        IOObjectRelease(svc);
        pthread_cond_destroy(&sh->cv);
        pthread_mutex_destroy(&sh->m);
        free(sh);
        return NULL;
    }
    sh->next = g_boxes;
    g_boxes  = sh;
    return sh;
}

// A BOX STAYS CLAIMED WHILE IT IS ATTACHED (2026-12-01). The last handle
// closing used to let go of its interfaces, so every control request on an
// idle box - the hub's box thread polls each box several times a second -
// claimed all three interfaces (USBInterfaceOpen), sent, and released them
// again: ~7 claims a second per box, measured, and two boxes that pass every
// test under the Windows driver stopped answering on the Mac (0xE00002ED)
// after hours of it. Windows' driver holds the device for as long as it is
// there; so does this now: the record stays, its interfaces claimed and its
// pipes idle, and the next open takes it at once. It goes when the box does
// (`gone`: a request found it detached), and a record found gone is freed.
static void SharedRelease(Shared* sh) {
    Shared** pp;
    pthread_mutex_lock(&g_boxes_m);
    if (--sh->refs > 0) { pthread_mutex_unlock(&g_boxes_m); return; }
    if (!sh->gone && StillAttached(sh)) { pthread_mutex_unlock(&g_boxes_m); return; }   // kept, claimed
    for (pp = &g_boxes; *pp; pp = &(*pp)->next) {
        if (*pp == sh) { *pp = sh->next; break; }
    }
    pthread_mutex_unlock(&g_boxes_m);
    CtrlLog(sh, "CLOSE", NULL, 0, 0);
    ReleaseInterfaces(sh);
    IOObjectRelease(sh->service);
    pthread_cond_destroy(&sh->cv);
    pthread_mutex_destroy(&sh->m);
    free(sh);
}

EmuTransport* EmuTransportOpen(const wchar_t* device_path, int* os_err) {
    char path[256];
    EmuTransport* t;
    Shared* sh;
    IOReturn err = kIOReturnSuccess;
    if (os_err) *os_err = 0;
    if (device_path && device_path[0]) {
        EmuWideToUtf8(device_path, path, sizeof(path));
    } else if (!FirstDevicePath(path, sizeof(path))) {
        if (os_err) *os_err = (int)kIOReturnNoDevice;
        return NULL;
    }
    t = (EmuTransport*)calloc(1, sizeof(*t));
    if (!t) { if (os_err) *os_err = (int)kIOReturnNoMemory; return NULL; }
    pthread_mutex_lock(&g_boxes_m);
    sh = SharedAcquire(path, &err);
    pthread_mutex_unlock(&g_boxes_m);
    if (!sh) {
        if (os_err) *os_err = (int)err;
        free(t);
        return NULL;
    }
    t->sh = sh;
    return t;
}

void EmuTransportClose(EmuTransport* t) {
    unsigned i;
    if (!t) return;
    if (t->sh) {
        pthread_mutex_lock(&t->sh->m);
        for (i = 0; i < EMU_IFACES_CLAIMED; i++) {
            if (t->sh->alt_owner[i] == t) t->sh->alt_owner[i] = NULL;
        }
        pthread_mutex_unlock(&t->sh->m);
        SharedRelease(t->sh);
    }
    free(t);
}

unsigned EmuTransportLastOsError(const EmuTransport* t) {
    return t ? (unsigned)t->last_err : 0;
}

// =====================================================================
// Control path
// =====================================================================

int EmuTransportSetAlt(EmuTransport* t, UCHAR iface, UCHAR alt) {
    Shared* sh = t->sh;
    IOReturn r;
    if (iface >= EMU_IFACES_CLAIMED || !sh->intf[iface]) {
        t->last_err = kIOReturnNotFound;
        return EMU_TR_FAIL;
    }
    pthread_mutex_lock(&sh->m);
    // Another handle streams on this interface: refused, alt 0 included -
    // the engine's "deselect" before it engages its alt would take the
    // owner's endpoints off the wire. The owner is told through refused_ms
    // that someone asked (the usbfs rule, for the same host logic).
    if (sh->alt_owner[iface] && sh->alt_owner[iface] != t) {
        sh->refused_ms[iface] = EmuTickMs();
        pthread_mutex_unlock(&sh->m);
        t->last_err = kIOReturnExclusiveAccess;
        return EMU_TR_BUSY;
    }
    if (alt != 0) sh->alt_owner[iface] = t;
    else if (sh->alt_owner[iface] == t) sh->alt_owner[iface] = NULL;
    pthread_mutex_unlock(&sh->m);
    r = (*sh->intf[iface])->SetAlternateInterface(sh->intf[iface], alt);
    pthread_mutex_lock(&sh->m);
    MapPipes(sh, iface);                 // the endpoints are the new alt's (a new chain)
    if (r != kIOReturnSuccess && alt != 0 && sh->alt_owner[iface] == t) sh->alt_owner[iface] = NULL;
    pthread_mutex_unlock(&sh->m);
    if (r != kIOReturnSuccess) { t->last_err = r; return ClassifyOn(t->sh, r); }
    return EMU_TR_OK;
}

int EmuTransportControl(EmuTransport* t, const EmuSetupPacket* setup,
                        void* data, unsigned timeout_ms, unsigned* got) {
    IOUSBDevRequestTO rq;
    Intf** i0 = t->sh->intf[0];
    IOReturn r;
    if (got) *got = 0;
    if (!i0) { t->last_err = kIOReturnNotOpen; return EMU_TR_GONE; }
    memset(&rq, 0, sizeof(rq));
    rq.bmRequestType     = setup->bmRequestType;
    rq.bRequest          = setup->bRequest;
    rq.wValue            = setup->wValue;
    rq.wIndex            = setup->wIndex;
    rq.wLength           = setup->wLength;
    rq.pData             = data;
    rq.noDataTimeout     = timeout_ms ? timeout_ms : 1000;
    rq.completionTimeout = timeout_ms ? timeout_ms : 1000;
    // Pipe 0 of an open interface is the device's default pipe; the
    // recipient is whatever bmRequestType says, so this carries device,
    // interface and endpoint requests alike.
    {
        const unsigned long long t0 = EmuOsNowNs();
        r = (*i0)->ControlRequestTO(i0, 0, &rq);
        if (r != kIOReturnSuccess || !(rq.bmRequestType & 0x80))
            CtrlLog(t->sh, r != kIOReturnSuccess ? "FAIL" : "ok  ", &rq, (double)(EmuOsNowNs() - t0) / 1e6, r);
    }
    if (r != kIOReturnSuccess) { t->last_err = r; return ClassifyOn(t->sh, r); }   // a STALL is a failure, not "gone"
    if (got) *got = (unsigned)rq.wLenDone;
    return EMU_TR_OK;
}

static void AbortOwnPipes(EmuTransport* t, int ep_or_all);

int EmuTransportResetPipe(EmuTransport* t, UCHAR pipe_id) {
    // Whatever is in flight on the pipe was moving nothing (that is why the
    // engine is here): abort it and re-base the chain on the next submit.
    AbortOwnPipes(t, (int)pipe_id);
    pthread_mutex_lock(&t->sh->m);
    t->sh->fresh[pipe_id] = 1;
    pthread_mutex_unlock(&t->sh->m);
    return EMU_TR_OK;
}

int EmuTransportResetDevice(EmuTransport* t) {
    io_service_t svc = t->sh->service;
    IOCFPlugInInterface** plug = NULL;
    Dev** dev = NULL;
    SInt32 score = 0;
    IOReturn r;
    AbortOwnPipes(t, -1);
    if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID,
                                          &plug, &score) != kIOReturnSuccess || !plug) {
        t->last_err = kIOReturnNoDevice;
        return EMU_TR_GONE;
    }
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID942), (LPVOID*)&dev);
    IODestroyPlugInInterface(plug);
    if (!dev) { t->last_err = kIOReturnUnsupported; return EMU_TR_FAIL; }
    r = (*dev)->USBDeviceOpen(dev);
    if (r == kIOReturnSuccess) {
        r = (*dev)->ResetDevice(dev);
        (*dev)->USBDeviceClose(dev);
    }
    (*dev)->Release(dev);
    pthread_mutex_lock(&t->sh->m);
    FreshAll(t->sh);
    pthread_mutex_unlock(&t->sh->m);
    if (r != kIOReturnSuccess) { t->last_err = r; return ClassifyOn(t->sh, r); }
    return EMU_TR_OK;
}

// =====================================================================
// Isochronous path
// =====================================================================

EmuIsoSlot* EmuIsoSlotCreate(EmuTransport* t) {
    EmuIsoSlot* s = (EmuIsoSlot*)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->sh    = t->sh;
    s->owner = t;
    pthread_mutex_lock(&t->sh->m);
    s->next      = t->sh->slots;
    t->sh->slots = s;
    pthread_mutex_unlock(&t->sh->m);
    return s;
}

static void SlotFreeBuffers(EmuIsoSlot* s) {
    if (s->ll_intf) {
        if (s->ll_buf)    (*s->ll_intf)->LowLatencyDestroyBuffer(s->ll_intf, s->ll_buf);
        if (s->ll_frames) (*s->ll_intf)->LowLatencyDestroyBuffer(s->ll_intf, s->ll_frames);
    }
    s->ll_intf = NULL;
    s->ll_buf = NULL;     s->ll_buf_cap = 0;   s->ll_buf_kind = 0;
    s->ll_frames = NULL;  s->ll_frames_cap = 0;
}

void EmuIsoSlotDestroy(EmuIsoSlot* s) {
    Shared* sh;
    EmuIsoSlot** pp;
    int abandoned;
    if (!s) return;
    sh = s->sh;
    pthread_mutex_lock(&sh->m);
    for (pp = &sh->slots; *pp; pp = &(*pp)->next) {
        if (*pp == s) { *pp = s->next; break; }
    }
    abandoned = s->abandoned;
    pthread_mutex_unlock(&sh->m);
    // IOKit may still write its buffers and call back with it: leaked.
    if (abandoned) return;
    SlotFreeBuffers(s);   // the engine destroys slots before it closes the transport
    free(s);
}

static int SlotReserve(EmuIsoSlot* s, Intf** intf, UInt32 kind, IOByteCount bytes, unsigned packets) {
    if (s->ll_intf == intf && s->ll_buf_kind == kind && s->ll_buf_cap >= bytes && s->ll_frames_cap >= packets)
        return 1;
    SlotFreeBuffers(s);
    s->ll_intf = intf;
    if ((*intf)->LowLatencyCreateBuffer(intf, &s->ll_buf, bytes, kind) != kIOReturnSuccess) {
        s->ll_buf = NULL;
        SlotFreeBuffers(s);
        return 0;
    }
    s->ll_buf_cap  = bytes;
    s->ll_buf_kind = kind;
    if ((*intf)->LowLatencyCreateBuffer(intf, (void**)&s->ll_frames,
                                        packets * sizeof(IOUSBLowLatencyIsocFrame),
                                        kUSBLowLatencyFrameListBuffer) != kIOReturnSuccess) {
        s->ll_frames = NULL;
        SlotFreeBuffers(s);
        return 0;
    }
    s->ll_frames_cap = packets;
    return 1;
}

// The run-loop thread: a request finished. Copy its results into the
// caller's request (and, IN, the data into the caller's buffer).
static void IsoComplete(void* refcon, IOReturn result, void* arg0) {
    EmuIsoSlot* s = (EmuIsoSlot*)refcon;
    Shared* sh = s->sh;
    EmuIsoRequest* req;
    unsigned i;
    ULONG sum = 0;
    USHORT errs = 0;
    (void)arg0;
    pthread_mutex_lock(&sh->m);
    if (s->abandoned) {
        // IOKit gave back a request the reap cap already completed: the
        // engine has had its answer (s->req is NULL), so this is no
        // completion to report - only the slot is the caller's again.
        s->abandoned = 0;
        s->in_flight = 0;
        if (IsGoneCode(result)) sh->gone = 1;
        pthread_cond_broadcast(&sh->cv);
        pthread_mutex_unlock(&sh->m);
        return;
    }
    req = s->req;
    if (req) {
        s->stamp = 0;
        for (i = 0; i < s->packets && i < req->NumberOfPackets; i++) {
            const IOUSBLowLatencyIsocFrame* f = &s->ll_frames[i];
            const int ok = (f->frStatus == kIOReturnSuccess || f->frStatus == kIOReturnUnderrun);
            // The time the USB stack recorded for the frame, not now: a
            // callback-time stamp only ever runs late, and the reference
            // measured 1880 ppm of drift from it, 1.4 ppm from this.
            if (ok) {
                union { AbsoluteTime at; UInt64 ticks; } u;
                u.at = f->frTimeStamp;
                if (u.ticks) s->stamp = u.ticks;
            }
            req->Packets[i].Length = ok ? f->frActCount : 0;
            req->Packets[i].Status = ok ? 0 : (USHORT)((f->frStatus & 0xFFFF) ? (f->frStatus & 0xFFFF) : 1);
            if (!ok) errs++;
            sum += req->Packets[i].Length;
        }
        req->ErrorCount = errs;
        req->UrbStatus  = (result == kIOReturnSuccess || result == kIOReturnUnderrun) ? 0 : (UINT)result;
        req->StartFrame = (UINT)(s->frame_start & 0xFFFFFFFFu);
        if ((s->pipe_id & 0x80) && s->user_buf && s->ll_buf)
            memcpy(s->user_buf, s->ll_buf, s->bytes);   // the frReqCount layout = the request's offsets
    }
    if (IsGoneCode(result) ||
        (result != kIOReturnSuccess && result != kIOReturnUnderrun && result != kIOReturnAborted &&
         !sh->gone && !StillAttached(sh)))
        sh->gone = 1;
    s->got       = sum;
    s->status    = result;
    s->in_flight = 0;
    s->done      = 1;
    s->done_seq  = ++sh->seq;
    pthread_cond_broadcast(&sh->cv);
    pthread_mutex_unlock(&sh->m);
}

int EmuIsoSubmit(EmuTransport* t, EmuIsoSlot* s, EmuIsoRequest* req,
                 ULONG req_size, void* buf, ULONG bytes) {
    Shared* sh = t->sh;
    const unsigned n = req->NumberOfPackets;
    const UInt8 ep = req->PipeId;
    const int is_in = (ep & 0x80) != 0;
    PipeInfo pi;
    Intf** intf;
    unsigned period, ms, i, attempt;
    IOReturn r = kIOReturnSuccess;
    (void)req_size;

    pthread_mutex_lock(&sh->m);
    if (s->abandoned) {
        // IOKit still holds its buffers (audit 3 T1); the reap cap fires only
        // for a box that vanished under its requests. Not a completion to
        // report either (`done` cleared, as below, or WaitAny spins on it).
        s->done = 0;
        pthread_mutex_unlock(&sh->m);
        t->last_err = kIOReturnNoDevice;
        return EMU_TR_GONE;
    }
    pi = sh->pipe[ep];
    // A slot handed back for submission is no longer a completion to
    // report, whether or not this submit flies. Left set by a refusal below,
    // WaitAny answered the stale slot at once, for ever: measured 2026-11-29,
    // the playback engine spun ~1 s at 9.4 million refused submits after an
    // unplug, until something else stopped it.
    s->done = 0;
    s->in_flight = 0;
    pthread_mutex_unlock(&sh->m);
    if (n == 0 || !pi.ref || bytes == 0) { t->last_err = kIOReturnBadArgument; return EMU_TR_FAIL; }
    if (sh->gone) { t->last_err = kIOReturnNoDevice; return EMU_TR_GONE; }
    intf = sh->intf[pi.iface];

    // A request has to cover whole 1 ms bus frames: n entries of 2^(b-1)
    // microframes each. The engine's recipe (2 packets at HS-3, 1 at HS-4,
    // 2 for the 1 ms feedback endpoint) always does.
    period = 1u << (pi.interval > 1 ? (pi.interval - 1) : 0);
    if ((n * period) % 8 != 0) { t->last_err = kIOReturnBadArgument; return EMU_TR_FAIL; }
    ms = (n * period) / 8;

    if (!SlotReserve(s, intf, is_in ? kUSBLowLatencyReadBuffer : kUSBLowLatencyWriteBuffer, bytes, n)) {
        t->last_err = kIOReturnNoMemory;
        return EMU_TR_FAIL;
    }
    for (i = 0; i < n; i++) {
        const ULONG start = req->Packets[i].Offset;
        const ULONG end   = (i + 1 < n) ? req->Packets[i + 1].Offset : bytes;
        s->ll_frames[i].frStatus   = kUSBLowLatencyIsochTransferKey;
        s->ll_frames[i].frReqCount = (UInt16)((end > start) ? (end - start) : 0);
        s->ll_frames[i].frActCount = 0;
    }
    if (!is_in) memcpy(s->ll_buf, buf, bytes);

    for (attempt = 0; attempt < 2; attempt++) {
        UInt64 start;
        pthread_mutex_lock(&sh->m);
        if (sh->fresh[ep] || sh->next_frame[ep] == 0 || attempt > 0) {
            UInt64 now = 0;
            AbsoluteTime at;
            if ((*intf)->GetBusFrameNumber(intf, &now, &at) != kIOReturnSuccess) {
                pthread_mutex_unlock(&sh->m);
                t->last_err = kIOReturnNoDevice;
                return EMU_TR_GONE;
            }
            sh->next_frame[ep] = now + (UInt64)EMU_IOKIT_LEAD_MS * (attempt ? 2u : 1u);
            sh->fresh[ep] = 0;
        }
        start = sh->next_frame[ep];
        s->req = req; s->user_buf = buf; s->bytes = bytes; s->packets = n;
        s->pipe_id = ep; s->frame_start = start;
        s->done = 0; s->got = 0; s->status = kIOReturnSuccess; s->in_flight = 1;
        sh->next_frame[ep] = start + ms;
        pthread_mutex_unlock(&sh->m);

        r = is_in
            ? (*intf)->LowLatencyReadIsochPipeAsync(intf, pi.ref, s->ll_buf, start, n, 1,
                                                    s->ll_frames, IsoComplete, s)
            : (*intf)->LowLatencyWriteIsochPipeAsync(intf, pi.ref, s->ll_buf, start, n, 1,
                                                     s->ll_frames, IsoComplete, s);
        if (r == kIOReturnSuccess) return EMU_TR_OK;

        pthread_mutex_lock(&sh->m);
        s->in_flight = 0;
        sh->next_frame[ep] = start;     // never flew: its frames stay unclaimed
        pthread_mutex_unlock(&sh->m);
        if (r != kIOReturnIsoTooOld) break;
    }
    t->last_err = r;
    return ClassifyOn(sh, r);
}

// The done slot that completed first, or -1. Under sh->m.
static int OldestDone(EmuIsoSlot* const* slots, unsigned n) {
    unsigned i;
    int best = -1;
    for (i = 0; i < n; i++) {
        if (slots[i]->done && (best < 0 || slots[i]->done_seq < slots[best]->done_seq)) best = (int)i;
    }
    return best;
}

static void RelWait(Shared* sh, unsigned ms) {
    struct timespec rel;
    rel.tv_sec  = (time_t)(ms / 1000);
    rel.tv_nsec = (long)(ms % 1000) * 1000000L;
    // Relative to now on the monotonic clock: a wall-clock step cannot
    // stretch it (the audit's PX1, which the shared POSIX layer still has).
    pthread_cond_timedwait_relative_np(&sh->cv, &sh->m, &rel);
}

int EmuIsoWaitAny(EmuIsoSlot* const* slots, unsigned n, unsigned timeout_ms) {
    Shared* sh;
    unsigned long long deadline;
    int r;
    if (n == 0) return -1;
    sh = slots[0]->sh;
    deadline = EmuTickMs() + timeout_ms;
    pthread_mutex_lock(&sh->m);
    for (;;) {
        unsigned long long now;
        r = OldestDone(slots, n);
        if (r >= 0) break;
        now = EmuTickMs();
        if (now >= deadline) break;
        RelWait(sh, (unsigned)(deadline - now));
    }
    pthread_mutex_unlock(&sh->m);
    return r;
}

int EmuIsoResult(EmuTransport* t, EmuIsoSlot* s, int wait, ULONG* got) {
    Shared* sh = t->sh;
    IOReturn st;
    if (got) *got = 0;
    pthread_mutex_lock(&sh->m);
    if (!s->done) {
        unsigned long long deadline;
        if (!s->in_flight) {                 // never submitted, or the submit failed
            pthread_mutex_unlock(&sh->m);
            t->last_err = kIOReturnNotReady;
            return EMU_TR_FAIL;
        }
        if (!wait) {
            pthread_mutex_unlock(&sh->m);
            t->last_err = kIOReturnNotReady;
            return EMU_TR_FAIL;
        }
        deadline = EmuTickMs() + EMU_REAP_CAP_MS;
        while (!s->done) {
            const unsigned long long now = EmuTickMs();
            if (now >= deadline) {
                // A request IOKit never returned (the box vanished under
                // it): complete it as gone so no caller waits for ever.
                if (s->req) { s->req->UrbStatus = (UINT)kIOReturnNoDevice; s->req->ErrorCount = s->req->NumberOfPackets; }
                s->status = kIOReturnNoDevice; s->in_flight = 0; s->done = 1; s->got = 0;
                s->done_seq = ++sh->seq;
                // IOKit still owns it: a late IsoComplete must not write the
                // caller's request, and the slot is not reused or freed
                // (audit 3 T1).
                s->req = NULL;
                s->user_buf = NULL;
                s->abandoned = 1;
                break;
            }
            RelWait(sh, (unsigned)(deadline - now));
        }
    }
    st = s->status;
    if ((st == kIOReturnSuccess || st == kIOReturnUnderrun) && s->stamp) {
        sh->stamp[s->pipe_id] = s->stamp;          // the engine's callbacks for it follow
        sh->stamp_seq[s->pipe_id]++;
    }
    if (got) *got = s->got;
    pthread_mutex_unlock(&sh->m);
    if (st == kIOReturnSuccess || st == kIOReturnUnderrun) return EMU_TR_OK;
    if (IsGoneCode(st) || sh->gone) { t->last_err = st; return EMU_TR_GONE; }
    if (st == kIOReturnAborted) { t->last_err = st; return EMU_TR_FAIL; }   // cancelled by us
    // Some packets failed, the request as a whole moved: the packet table
    // says which (UrbStatus / ErrorCount), and the engine's own accounting -
    // a run of empty requests means "iso chain behind" - takes it from there,
    // as usbfs's -EXDEV does.
    if (s->got > 0 || st == kIOReturnIsoTooOld || st == kIOReturnOverrun) return EMU_TR_OK;
    t->last_err = st;
    return EMU_TR_FAIL;
}

// Abort the pipes this handle has requests in flight on (ep_or_all < 0) or
// one endpoint. IOKit completes each with kIOReturnAborted; the caller
// reaps them as usual. This handle's pipes only: the other direction's
// engine shares the box and must not lose its requests.
static void AbortOwnPipes(EmuTransport* t, int ep_or_all) {
    Shared* sh = t->sh;
    unsigned char want[256];
    EmuIsoSlot* s;
    unsigned a;
    memset(want, 0, sizeof(want));
    pthread_mutex_lock(&sh->m);
    for (s = sh->slots; s; s = s->next) {
        if (s->owner != t || !s->in_flight) continue;
        if (ep_or_all >= 0 && s->pipe_id != (UInt8)ep_or_all) continue;
        want[s->pipe_id] = 1;
    }
    if (ep_or_all >= 0) want[(unsigned)ep_or_all & 0xFF] = 1;
    pthread_mutex_unlock(&sh->m);
    for (a = 0; a < 256; a++) {
        PipeInfo pi;
        if (!want[a]) continue;
        pthread_mutex_lock(&sh->m);
        pi = sh->pipe[a];
        sh->fresh[a] = 1;
        pthread_mutex_unlock(&sh->m);
        if (pi.ref && sh->intf[pi.iface]) (*sh->intf[pi.iface])->AbortPipe(sh->intf[pi.iface], pi.ref);
    }
}

void EmuIsoCancelAll(EmuTransport* t) {
    AbortOwnPipes(t, -1);
}

// =====================================================================
// The host's view of interface ownership (emusbk_transport_iokit.h)
// =====================================================================

static Shared* SharedFind(const wchar_t* device_path) {
    char path[256];
    Shared* sh;
    EmuWideToUtf8(device_path, path, sizeof(path));
    for (sh = g_boxes; sh; sh = sh->next) {
        if (strcmp(sh->path, path) == 0) return sh;
    }
    return NULL;
}

int EmuIokitIfaceContended(const wchar_t* device_path, unsigned iface, unsigned within_ms) {
    Shared* sh;
    int r = 0;
    if (iface >= EMU_IFACES_CLAIMED) return 0;
    pthread_mutex_lock(&g_boxes_m);
    sh = SharedFind(device_path);
    if (sh) {
        pthread_mutex_lock(&sh->m);
        r = sh->refused_ms[iface] != 0 && EmuTickMs() - sh->refused_ms[iface] <= within_ms;
        pthread_mutex_unlock(&sh->m);
    }
    pthread_mutex_unlock(&g_boxes_m);
    return r;
}

int EmuIokitLastStamp(const wchar_t* device_path, unsigned ep,
                      unsigned long long* host_ticks, unsigned long long* seq) {
    Shared* sh;
    int r = 0;
    if (ep > 255) return 0;
    pthread_mutex_lock(&g_boxes_m);
    sh = SharedFind(device_path);
    if (sh && !sh->gone) {
        pthread_mutex_lock(&sh->m);
        if (sh->stamp_seq[ep]) {
            if (host_ticks) *host_ticks = sh->stamp[ep];
            if (seq) *seq = sh->stamp_seq[ep];
            r = 1;
        }
        pthread_mutex_unlock(&sh->m);
    }
    pthread_mutex_unlock(&g_boxes_m);
    return r;
}

int EmuIokitIfaceOwned(const wchar_t* device_path, unsigned iface) {
    Shared* sh;
    int r = 0;
    if (iface >= EMU_IFACES_CLAIMED) return 0;
    pthread_mutex_lock(&g_boxes_m);
    sh = SharedFind(device_path);
    if (sh) {
        pthread_mutex_lock(&sh->m);
        r = sh->alt_owner[iface] != NULL;
        pthread_mutex_unlock(&sh->m);
    }
    pthread_mutex_unlock(&g_boxes_m);
    return r;
}

// =====================================================================
// Enumeration - the IORegistry
// =====================================================================

typedef struct {
    uint64_t entry_id;
    unsigned pid;
    unsigned location;
    char     serial[96];
} Found;

static int CmpLocation(const void* a, const void* b) {
    const Found* x = (const Found*)a;
    const Found* y = (const Found*)b;
    return x->location < y->location ? -1 : x->location > y->location ? 1 : 0;
}

// Every box, by port (locationID): stable for a given set of ports.
static int ScanBoxes(Found* out, int cap) {
    CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
    io_iterator_t it = IO_OBJECT_NULL;
    io_service_t  s;
    int n = 0;
    // Every USB device, filtered here: USB device matching does not match on
    // idVendor alone (measured 2026-11-29: a dictionary with only idVendor
    // 0x041E returned nothing with the 0404 plugged in), and there are few.
    if (!match) return 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) != KERN_SUCCESS) return 0;  // consumes match
    while ((s = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        unsigned vid = 0, pid = 0, loc = 0;
        uint64_t id = 0;
        if (n < cap && RegU32(s, "idVendor", &vid) && vid == EMU_USB_VID &&
            RegU32(s, "idProduct", &pid) && EmuFamilyNameForPid(pid) &&
            IORegistryEntryGetRegistryEntryID(s, &id) == KERN_SUCCESS) {
            memset(&out[n], 0, sizeof(out[n]));
            out[n].entry_id = id;
            out[n].pid      = pid;
            out[n].location = RegU32(s, "locationID", &loc) ? loc : 0;
            if (!RegStr(s, "USB Serial Number", out[n].serial, sizeof(out[n].serial)) &&
                !RegStr(s, "kUSBSerialNumberString", out[n].serial, sizeof(out[n].serial)))
                out[n].serial[0] = '\0';
            n++;
        }
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    qsort(out, (size_t)n, sizeof(Found), CmpLocation);
    return n;
}

static void PathFor(const Found* f, char* out, size_t cap) {
    snprintf(out, cap, "iokit:%llx", (unsigned long long)f->entry_id);
}

static int FirstDevicePath(char* out, size_t cap) {
    Found f[16];
    const int n = ScanBoxes(f, 16);
    if (n <= 0) return 0;
    PathFor(&f[0], out, cap);
    return 1;
}

unsigned EmuTransportFirstPid(void) {
    Found f[16];
    const int n = ScanBoxes(f, 16);
    return n > 0 ? f[0].pid : 0;
}

int EmuTransportEnumerate(EmusbkDeviceInfo* out, int* out_count) {
    Found f[16];
    int n, i, cap;
    if (!out || !out_count) return -1;
    cap = *out_count;
    *out_count = 0;
    if (cap < 1) return 0;
    n = ScanBoxes(f, cap < 16 ? cap : 16);
    for (i = 0; i < n; i++) {
        char    node[64], inst[96];
        wchar_t wser[96], wfb[96];
        const char* fam = EmuFamilyNameForPid(f[i].pid);
        int j, unique = 1;
        PathFor(&f[i], node, sizeof(node));
        // The PORT-based id, for a box whose serial is unusable.
        snprintf(inst, sizeof(inst), "usb:%08x:%04x:%04x", f[i].location, EMU_USB_VID, f[i].pid);
        for (j = 0; j < n; j++) {
            if (j != i && f[j].pid == f[i].pid) { unique = 0; break; }
        }
        EmuAsciiToWide(f[i].serial, wser, sizeof(wser) / sizeof(wchar_t));
        EmuAsciiToWide(inst,        wfb,  sizeof(wfb)  / sizeof(wchar_t));
        memset(&out[*out_count], 0, sizeof(out[0]));
        EmuAsciiToWide(node, out[*out_count].interface_path, sizeof(out[0].interface_path) / sizeof(wchar_t));
        EmuIdentityCompose(f[i].pid, wser, wfb, unique,
                           out[*out_count].instance_id,
                           sizeof(out[0].instance_id) / sizeof(wchar_t));
        out[*out_count].pid = f[i].pid;
        snprintf(out[*out_count].family_name, sizeof(out[0].family_name), "%s", fam ? fam : "USB Audio");
        (*out_count)++;
    }
    return 0;
}

#endif /* __APPLE__ */
