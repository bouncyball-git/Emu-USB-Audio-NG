// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_transport_usbfs.c - the Linux backend of engine/emusbk_transport.h:
// usbfs (/dev/bus/usb) straight through its ioctls, no library between.
//
// The third implementation of the interface (Windows: IOCTLs to our own
// driver; Mac: IOKit). The engine's URB recipe is untouched: one usbfs
// URB per iso request, the request's packet offsets become the URB's
// packet lengths, the kernel chains the frames itself. What the Windows
// driver did for the engine is mapped like this:
//
//   the StartFrame chain    the first submit on an endpoint (after open,
//                           a set-alt or a pipe reset) carries ISO_ASAP;
//                           the ones after it are contiguous. A submit
//                           that missed its slot comes back as -EXDEV
//                           with error_count > 0 - reported through
//                           UrbStatus / ErrorCount so the engine's own
//                           slip handling ("iso chain behind") fires.
//   IsFreshPipeReset        ResetPipe discards that endpoint's in-flight
//                           URBs, clears the halt, and arms ISO_ASAP for
//                           the next submit: the chain is re-based from
//                           the current frame, which is what the engine
//                           asks the reset for.
//   OVERLAPPED completion   a slot is DONE once its URB is reaped.
//                           WaitAny polls the device fd (POLLOUT = a
//                           completion can be reaped), reaps everything
//                           available, and answers the lowest done slot,
//                           as WaitForMultipleObjects did; a done slot
//                           stays done until it is submitted again.
//   CancelIoEx + reap       CancelAll discards every in-flight URB; the
//                           engine then reaps each slot with a blocking
//                           IsoResult, so a buffer is never freed under
//                           a DMA - the same rule as on Windows.
//   the kernel driver       DISCONNECT_CLAIM at open takes interfaces
//                           0, 1 and 2 off snd-usb-audio; releasing them
//                           at close (with USBDEVFS_CONNECT, so the
//                           kernel re-probes) gives the box back. An open
//                           usbfs file also holds a runtime-PM reference,
//                           so the kernel cannot suspend the box under us
//                           (docs/linux-plan.md, power management).
//   two handles per box     the hub opens a box twice, once per
//                           direction (the ASIO DLL and the hub always
//                           did). usbfs claims are per FILE, and a class
//                           request to interface 0 needs that interface
//                           claimed by the same file, so the second open
//                           of a path in this process SHARES the first
//                           one's file, claims and slot list (a
//                           refcounted record); the box is released when
//                           the last handle closes. Either handle's
//                           WaitAny may reap the other's URB - the slot
//                           list is shared, so the completion lands on
//                           the right slot whichever thread reaped it,
//                           and the reaper then pokes the slot owner's
//                           wake descriptor (an eventfd each handle polls
//                           beside the device), because the kernel will
//                           not signal the device again for a URB that
//                           is already reaped. Without that the other
//                           thread slept until ITS next completion, one
//                           period late every time - measured 2026-09-13
//                           as a capture engine running at 82 % of real
//                           time inside the daemon while alone it was
//                           exact.
//
// Errors are errno values (EmuTransportLastOsError). Classified the way
// the engine acts on them: ENODEV / ESHUTDOWN = the box is gone; EBUSY =
// someone else holds it; everything else is a failure it may retry.
//
// Identity: the sysfs port path ("3-5") plus vid:pid. NOT the serial -
// measured 2026-09-12, the Tracker Pre's serial string is all 0xFFFF and
// the 0204's is empty. A box moved to another port changes identity, as
// the Windows devnode identity does.

#if defined(__linux__)

#include "../../engine/emusbk_transport.h"
#include "../../engine/emusbk_identity.h"
#include "emusbk_transport_usbfs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define EMU_USB_VID       0x041E
#define EMU_IFACES_CLAIMED 3        // 0 control/rate, 1 playback, 2 capture; MIDI (0404, 3) stays the kernel's

typedef struct Shared Shared;

struct EmuIsoSlot {
    Shared*              sh;
    EmuTransport*        owner;     // the handle whose WaitAny waits on it
    struct usbdevfs_urb* urb;       // room for cap_packets frame descriptors
    unsigned             cap_packets;
    EmuIsoRequest*       req;       // the caller's request while in flight
    ULONG                got;       // bytes moved, summed at reap
    int                  in_flight;
    int                  done;      // reaped and not yet resubmitted
    int                  status;    // the reaped URB's status (negative errno or 0)
    EmuIsoSlot*          next;      // the transport's list, for CancelAll / ResetPipe
};

// One box, however many handles are open on it in this process.
struct Shared {
    int             fd;
    int             refs;
    char            path[128];
    unsigned char   asap[256];      // per endpoint address: next submit is ISO_ASAP
    int             claimed[EMU_IFACES_CLAIMED];
    // Which handle streams on an interface: the one that set it to a
    // non-zero alt. Another handle asking for a non-zero alt there is
    // refused with EBUSY - the Windows kernel driver's sharing violation,
    // which is how the hub learns a box's direction is in use (the Box's
    // own engine, or the other way round) and reports DEV_BUSY instead of
    // two engines streaming one endpoint.
    EmuTransport*   alt_owner[EMU_IFACES_CLAIMED];
    unsigned long long refused_ms[EMU_IFACES_CLAIMED];   // EmuTickMs of the last refusal
    pthread_mutex_t m;              // the slot list and the done flags
    EmuIsoSlot*     slots;
    Shared*         next;
};

struct EmuTransport {
    Shared* sh;
    int     last_err;
    int     wake_fd;    // eventfd: a completion of ours was reaped by another handle
};

static pthread_mutex_t g_boxes_m = PTHREAD_MUTEX_INITIALIZER;
static Shared*         g_boxes;

static int Classify(int e) {
    if (e == EBUSY) return EMU_TR_BUSY;
    if (e == ENODEV || e == ESHUTDOWN) return EMU_TR_GONE;
    return EMU_TR_FAIL;
}

static void AsapAll(Shared* sh) { memset(sh->asap, 1, sizeof(sh->asap)); }

// =====================================================================
// Open / close
// =====================================================================

static int ClaimInterfaces(Shared* sh, int* err) {
    unsigned i;
    for (i = 0; i < EMU_IFACES_CLAIMED; i++) {
        struct usbdevfs_disconnect_claim dc;
        memset(&dc, 0, sizeof(dc));
        dc.interface = i;
        dc.flags     = 0;                    // detach whatever driver holds it
        if (ioctl(sh->fd, USBDEVFS_DISCONNECT_CLAIM, &dc) == 0) { sh->claimed[i] = 1; continue; }
        if (i == 0) { *err = errno; return 0; }   // the control interface is not optional
        // A box without this interface (ENOENT / EINVAL) is fine; a box
        // someone else holds (EBUSY) is not.
        if (errno == EBUSY) { *err = errno; return 0; }
    }
    return 1;
}

// Release, then hand each interface back to the kernel: a release alone
// leaves it unbound (measured 2026-09-12: the ALSA card never returned),
// USBDEVFS_CONNECT makes the kernel re-probe it, and snd-usb-audio takes
// the box back.
//
// ALL are released before the first is handed back: snd-usb-audio binds to
// interface 0 and takes 1 and 2 itself at that moment. While they were
// still ours it could not, and the card came back with a mixer and no PCM
// (measured 2026-12-19).
static void ReleaseInterfaces(Shared* sh) {
    unsigned i;
    for (i = 0; i < EMU_IFACES_CLAIMED; i++) {
        if (sh->claimed[i]) ioctl(sh->fd, USBDEVFS_RELEASEINTERFACE, &i);
    }
    for (i = 0; i < EMU_IFACES_CLAIMED; i++) {
        struct usbdevfs_ioctl cmd;
        if (!sh->claimed[i]) continue;
        memset(&cmd, 0, sizeof(cmd));
        cmd.ifno       = (int)i;
        cmd.ioctl_code = USBDEVFS_CONNECT;
        cmd.data       = NULL;
        ioctl(sh->fd, USBDEVFS_IOCTL, &cmd);
        sh->claimed[i] = 0;
    }
}

static int FirstDevicePath(char* out, size_t cap);

// The box record for a path: the one already open in this process, or
// a new one (opened, claimed). Under g_boxes_m. err is errno on failure.
static Shared* SharedAcquire(const char* path, int* err) {
    Shared* sh;
    int fd;
    for (sh = g_boxes; sh; sh = sh->next) {
        if (strcmp(sh->path, path) == 0) { sh->refs++; return sh; }
    }
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) { *err = errno; return NULL; }
    sh = (Shared*)calloc(1, sizeof(*sh));
    if (!sh) { close(fd); *err = ENOMEM; return NULL; }
    sh->fd   = fd;
    sh->refs = 1;
    snprintf(sh->path, sizeof(sh->path), "%.127s", path);
    pthread_mutex_init(&sh->m, NULL);
    AsapAll(sh);
    if (!ClaimInterfaces(sh, err)) {
        ReleaseInterfaces(sh);
        close(fd);
        pthread_mutex_destroy(&sh->m);
        free(sh);
        return NULL;
    }
    sh->next = g_boxes;
    g_boxes  = sh;
    return sh;
}

static void SharedRelease(Shared* sh) {
    Shared** pp;
    pthread_mutex_lock(&g_boxes_m);
    if (--sh->refs > 0) { pthread_mutex_unlock(&g_boxes_m); return; }
    for (pp = &g_boxes; *pp; pp = &(*pp)->next) {
        if (*pp == sh) { *pp = sh->next; break; }
    }
    pthread_mutex_unlock(&g_boxes_m);
    ReleaseInterfaces(sh);
    close(sh->fd);
    pthread_mutex_destroy(&sh->m);
    free(sh);
}

EmuTransport* EmuTransportOpen(const wchar_t* device_path, int* os_err) {
    char path[256];
    EmuTransport* t;
    Shared* sh;
    int err = 0;
    if (os_err) *os_err = 0;
    if (device_path && device_path[0]) {
        EmuWideToUtf8(device_path, path, sizeof(path));
    } else if (!FirstDevicePath(path, sizeof(path))) {
        if (os_err) *os_err = ENOENT;
        return NULL;
    }
    t = (EmuTransport*)calloc(1, sizeof(*t));
    if (!t) { if (os_err) *os_err = ENOMEM; return NULL; }
    t->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_mutex_lock(&g_boxes_m);
    sh = SharedAcquire(path, &err);
    pthread_mutex_unlock(&g_boxes_m);
    if (!sh) {
        if (os_err) *os_err = err;
        if (t->wake_fd >= 0) close(t->wake_fd);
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
    if (t->wake_fd >= 0) close(t->wake_fd);
    free(t);
}

unsigned EmuTransportLastOsError(const EmuTransport* t) {
    return t ? (unsigned)t->last_err : 0;
}

// =====================================================================
// Control path
// =====================================================================

int EmuTransportSetAlt(EmuTransport* t, UCHAR iface, UCHAR alt) {
    struct usbdevfs_setinterface si;
    Shared* sh = t->sh;
    if (iface < EMU_IFACES_CLAIMED) {
        pthread_mutex_lock(&sh->m);
        // Another handle streams on this interface: refused, alt 0 included
        // - the engine's "deselect" before it engages its alt would take
        // the owner's endpoints off the wire (its URBs die with ECANCELED,
        // its re-arm with ENOENT) and the refusal that follows would be
        // moot. Nothing reaches the device; the owner is told through
        // refused_ms that someone asked.
        if (sh->alt_owner[iface] && sh->alt_owner[iface] != t) {
            sh->refused_ms[iface] = EmuTickMs();
            pthread_mutex_unlock(&sh->m);
            t->last_err = EBUSY;
            return EMU_TR_BUSY;
        }
        if (alt != 0) sh->alt_owner[iface] = t;
        else if (sh->alt_owner[iface] == t) sh->alt_owner[iface] = NULL;
        pthread_mutex_unlock(&sh->m);
    }
    si.interface  = iface;
    si.altsetting = alt;
    if (ioctl(sh->fd, USBDEVFS_SETINTERFACE, &si) == 0) {
        AsapAll(sh);                             // a new alt is a new chain
        return EMU_TR_OK;
    }
    t->last_err = errno;
    return Classify(errno);
}

int EmuTransportControl(EmuTransport* t, const EmuSetupPacket* setup,
                        void* data, unsigned timeout_ms, unsigned* got) {
    struct usbdevfs_ctrltransfer ct;
    int r;
    if (got) *got = 0;
    memset(&ct, 0, sizeof(ct));
    ct.bRequestType = setup->bmRequestType;
    ct.bRequest     = setup->bRequest;
    ct.wValue       = setup->wValue;
    ct.wIndex       = setup->wIndex;
    ct.wLength      = setup->wLength;
    ct.timeout      = timeout_ms ? timeout_ms : 1000;
    ct.data         = data;
    r = ioctl(t->sh->fd, USBDEVFS_CONTROL, &ct);
    if (r < 0) { t->last_err = errno; return Classify(errno); }   // EPIPE = STALL: a failure, not "gone"
    if (got) *got = (unsigned)r;
    return EMU_TR_OK;
}

static void DiscardEndpoint(EmuTransport* t, int ep_or_all);

int EmuTransportResetPipe(EmuTransport* t, UCHAR pipe_id) {
    unsigned ep = pipe_id;
    // Whatever is in flight on the pipe was moving nothing (that is why
    // the engine is here); discard it so the halt clear finds the
    // endpoint idle, and re-base the chain on the next submit.
    DiscardEndpoint(t, (int)pipe_id);
    if (ioctl(t->sh->fd, USBDEVFS_CLEAR_HALT, &ep) != 0) {
        t->last_err = errno;
        t->sh->asap[pipe_id] = 1;
        return Classify(errno);
    }
    t->sh->asap[pipe_id] = 1;
    return EMU_TR_OK;
}

int EmuTransportResetDevice(EmuTransport* t) {
    // A port reset. usbfs keeps our interface claims across it.
    DiscardEndpoint(t, -1);
    if (ioctl(t->sh->fd, USBDEVFS_RESET) != 0) { t->last_err = errno; return Classify(errno); }
    AsapAll(t->sh);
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

void EmuIsoSlotDestroy(EmuIsoSlot* s) {
    Shared* sh;
    EmuIsoSlot** pp;
    if (!s) return;
    sh = s->sh;
    pthread_mutex_lock(&sh->m);
    for (pp = &sh->slots; *pp; pp = &(*pp)->next) {
        if (*pp == s) { *pp = s->next; break; }
    }
    pthread_mutex_unlock(&sh->m);
    free(s->urb);
    free(s);
}

static int SlotReserve(EmuIsoSlot* s, unsigned packets) {
    if (s->urb && s->cap_packets >= packets) return 1;
    free(s->urb);
    s->urb = (struct usbdevfs_urb*)calloc(1, sizeof(struct usbdevfs_urb) +
                                             packets * sizeof(struct usbdevfs_iso_packet_desc));
    s->cap_packets = s->urb ? packets : 0;
    return s->urb != NULL;
}

int EmuIsoSubmit(EmuTransport* t, EmuIsoSlot* s, EmuIsoRequest* req,
                 ULONG req_size, void* buf, ULONG bytes) {
    const unsigned n = req->NumberOfPackets;
    struct usbdevfs_urb* u;
    unsigned i;
    (void)req_size;
    if (n == 0 || !SlotReserve(s, n)) { t->last_err = EINVAL; return EMU_TR_FAIL; }
    u = s->urb;
    memset(u, 0, sizeof(*u) + n * sizeof(struct usbdevfs_iso_packet_desc));
    u->type              = USBDEVFS_URB_TYPE_ISO;
    u->endpoint          = req->PipeId;
    u->flags             = t->sh->asap[req->PipeId] ? USBDEVFS_URB_ISO_ASAP : 0;
    u->buffer            = buf;
    u->buffer_length     = (int)bytes;
    u->number_of_packets = (int)n;
    u->usercontext       = s;
    for (i = 0; i < n; i++) {
        const ULONG start = req->Packets[i].Offset;
        const ULONG end   = (i + 1 < n) ? req->Packets[i + 1].Offset : bytes;
        u->iso_frame_desc[i].length = (end > start) ? (unsigned)(end - start) : 0;
    }
    pthread_mutex_lock(&t->sh->m);
    s->req = req; s->done = 0; s->got = 0; s->status = 0;
    s->in_flight = 1;
    pthread_mutex_unlock(&t->sh->m);
    if (ioctl(t->sh->fd, USBDEVFS_SUBMITURB, u) < 0) {
        const int e = errno;
        pthread_mutex_lock(&t->sh->m);
        s->in_flight = 0;
        pthread_mutex_unlock(&t->sh->m);
        t->last_err = e;
        return Classify(e);
    }
    t->sh->asap[req->PipeId] = 0;
    return EMU_TR_OK;
}

// Copy a reaped URB's results into its slot's request. Under the lock.
static void ReapInto(struct usbdevfs_urb* u) {
    EmuIsoSlot* s = (EmuIsoSlot*)u->usercontext;
    EmuIsoRequest* req;
    int i;
    ULONG sum = 0;
    if (!s) return;
    req = s->req;
    if (req) {
        req->UrbStatus  = (UINT)(u->status < 0 ? -u->status : u->status);
        req->ErrorCount = (USHORT)u->error_count;
        req->StartFrame = (UINT)u->start_frame;
        for (i = 0; i < u->number_of_packets && i < (int)req->NumberOfPackets; i++) {
            const int st = u->iso_frame_desc[i].status;
            req->Packets[i].Length = (USHORT)u->iso_frame_desc[i].actual_length;
            req->Packets[i].Status = (USHORT)(st < 0 ? -st : st);
            sum += u->iso_frame_desc[i].actual_length;
        }
    }
    s->got       = sum;
    s->status    = u->status;
    s->in_flight = 0;
    s->done      = 1;
    if (s->owner && s->owner->wake_fd >= 0) {
        const uint64_t one = 1;
        if (write(s->owner->wake_fd, &one, sizeof(one)) < 0) { /* full: a wake is pending already */ }
    }
}

// Reap everything the kernel has finished, without blocking. Under the
// lock. Returns the errno that stopped it (EAGAIN = nothing left).
static int ReapAvailable(Shared* sh) {
    for (;;) {
        struct usbdevfs_urb* u = NULL;
        if (ioctl(sh->fd, USBDEVFS_REAPURBNDELAY, &u) < 0) return errno;
        if (u) ReapInto(u);
    }
}

static int FirstDone(EmuIsoSlot* const* slots, unsigned n) {
    unsigned i;
    for (i = 0; i < n; i++) if (slots[i]->done) return (int)i;
    return -1;
}

int EmuIsoWaitAny(EmuIsoSlot* const* slots, unsigned n, unsigned timeout_ms) {
    Shared* sh;
    int wake_fd;
    unsigned long long deadline;
    int r;
    if (n == 0) return -1;
    sh = slots[0]->sh;
    wake_fd = slots[0]->owner ? slots[0]->owner->wake_fd : -1;
    deadline = EmuTickMs() + timeout_ms;
    for (;;) {
        struct pollfd pfd[2];
        unsigned long long now;
        int left;
        pthread_mutex_lock(&sh->m);
        ReapAvailable(sh);
        r = FirstDone(slots, n);
        pthread_mutex_unlock(&sh->m);
        if (r >= 0) return r;
        now = EmuTickMs();
        if (now >= deadline) return -1;
        left = (int)(deadline - now);
        pfd[0].fd = sh->fd;  pfd[0].events = POLLOUT; pfd[0].revents = 0;
        pfd[1].fd = wake_fd; pfd[1].events = POLLIN;  pfd[1].revents = 0;
        r = poll(pfd, wake_fd >= 0 ? 2 : 1, left);
        if (r < 0 && errno != EINTR) return -1;
        if (r > 0 && (pfd[1].revents & POLLIN)) {
            uint64_t v;
            if (read(wake_fd, &v, sizeof(v)) < 0) { /* drained by a racing wake: fine */ }
        }
        if (r == 0) {
            // One last look: a completion may have landed on the deadline.
            pthread_mutex_lock(&sh->m);
            ReapAvailable(sh);
            r = FirstDone(slots, n);
            pthread_mutex_unlock(&sh->m);
            return r;
        }
        // POLLERR / POLLHUP: the box is gone; the loop reaps what the
        // kernel completed with -ENODEV, and the engine reads it there.
        if (pfd[0].revents & (POLLERR | POLLHUP)) {
            pthread_mutex_lock(&sh->m);
            ReapAvailable(sh);
            r = FirstDone(slots, n);
            pthread_mutex_unlock(&sh->m);
            if (r >= 0) return r;
            EmuSleepMs(1);
        }
    }
}

int EmuIsoResult(EmuTransport* t, EmuIsoSlot* s, int wait, ULONG* got) {
    if (got) *got = 0;
    pthread_mutex_lock(&t->sh->m);
    while (!s->done) {
        struct usbdevfs_urb* u = NULL;
        int r;
        if (!s->in_flight) {                 // never submitted, or the submit failed
            pthread_mutex_unlock(&t->sh->m);
            t->last_err = EINVAL;
            return EMU_TR_FAIL;
        }
        if (!wait) {
            ReapAvailable(t->sh);
            if (s->done) break;
            pthread_mutex_unlock(&t->sh->m);
            t->last_err = EINPROGRESS;
            return EMU_TR_FAIL;
        }
        pthread_mutex_unlock(&t->sh->m);
        r = ioctl(t->sh->fd, USBDEVFS_REAPURB, &u);   // blocking
        pthread_mutex_lock(&t->sh->m);
        if (r == 0 && u) { ReapInto(u); continue; }
        if (r < 0 && errno == EINTR) continue;
        // ENODEV or worse: nothing will ever be reaped again. Complete
        // every in-flight slot as gone so no caller waits for ever.
        {
            EmuIsoSlot* p;
            for (p = t->sh->slots; p; p = p->next) {
                if (p->in_flight) {
                    if (p->req) { p->req->UrbStatus = ENODEV; p->req->ErrorCount = p->req->NumberOfPackets; }
                    p->status = -ENODEV; p->in_flight = 0; p->done = 1; p->got = 0;
                }
            }
        }
    }
    pthread_mutex_unlock(&t->sh->m);
    if (got) *got = s->got;
    switch (s->status) {
        case 0:
        case -EXDEV:                         // some packets failed: UrbStatus / ErrorCount say so
            return EMU_TR_OK;
        case -ENODEV:
        case -ESHUTDOWN:
            t->last_err = ENODEV;
            return EMU_TR_GONE;
        case -ENOENT:                        // discarded by us
        case -ECONNRESET:
            t->last_err = ECANCELED;
            return EMU_TR_FAIL;
        default:
            t->last_err = -s->status;
            return EMU_TR_FAIL;
    }
}

// Discard every in-flight URB (ep_or_all < 0) or those on one endpoint.
// The kernel completes each with -ENOENT; the caller reaps them as usual.
// This handle's URBs only: the slots on the shared file belong to two
// engines, and one direction stopping must not cancel the other's
// in-flight work (that was the burst of ECANCELED the capture engine
// logged at every playback handover).
static void DiscardEndpoint(EmuTransport* t, int ep_or_all) {
    EmuIsoSlot* s;
    pthread_mutex_lock(&t->sh->m);
    for (s = t->sh->slots; s; s = s->next) {
        if (s->owner != t) continue;
        if (!s->in_flight || !s->urb) continue;
        if (ep_or_all >= 0 && s->urb->endpoint != (unsigned char)ep_or_all) continue;
        ioctl(t->sh->fd, USBDEVFS_DISCARDURB, s->urb);   // EINVAL = already complete: fine
    }
    pthread_mutex_unlock(&t->sh->m);
}

void EmuIsoCancelAll(EmuTransport* t) {
    DiscardEndpoint(t, -1);
}

// =====================================================================
// The host's view of interface ownership (emusbk_transport_usbfs.h)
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

int EmuUsbfsIfaceContended(const wchar_t* device_path, unsigned iface, unsigned within_ms) {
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

int EmuUsbfsIfaceOwned(const wchar_t* device_path, unsigned iface) {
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
// Enumeration - sysfs
// =====================================================================

static int ReadSysfs(const char* dev, const char* attr, char* out, size_t cap) {
    char path[512];
    FILE* f;
    size_t n;
    snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/%s", dev, attr);
    f = fopen(path, "r");
    if (!f) return 0;
    n = fread(out, 1, cap - 1, f);
    fclose(f);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == ' ')) n--;
    out[n] = 0;
    return 1;
}

static int IsEmuBox(const char* dev, unsigned* pid) {
    char v[16], p[16];
    if (!ReadSysfs(dev, "idVendor", v, sizeof(v)) || strtoul(v, NULL, 16) != EMU_USB_VID) return 0;
    if (!ReadSysfs(dev, "idProduct", p, sizeof(p))) return 0;
    *pid = (unsigned)strtoul(p, NULL, 16);
    return EmuFamilyNameForPid(*pid) != NULL;
}

// Every box, in sysfs order (stable for a given set of ports).
typedef struct { char dev[32]; unsigned pid; } Found;

static int ScanBoxes(Found* out, int cap) {
    DIR* d = opendir("/sys/bus/usb/devices");
    struct dirent* e;
    int n = 0;
    if (!d) return 0;
    while ((e = readdir(d)) != NULL && n < cap) {
        unsigned pid;
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;      // "3-5", never "usb3"
        if (strchr(e->d_name, ':')) continue;                         // an interface, not a device
        if (!IsEmuBox(e->d_name, &pid)) continue;
        snprintf(out[n].dev, sizeof(out[n].dev), "%.31s", e->d_name);
        out[n].pid = pid;
        n++;
    }
    closedir(d);
    return n;
}

static int DevNodePath(const char* dev, char* out, size_t cap) {
    char b[16], d[16];
    if (!ReadSysfs(dev, "busnum", b, sizeof(b)) || !ReadSysfs(dev, "devnum", d, sizeof(d))) return 0;
    snprintf(out, cap, "/dev/bus/usb/%03lu/%03lu", strtoul(b, NULL, 10), strtoul(d, NULL, 10));
    return 1;
}

static int FirstDevicePath(char* out, size_t cap) {
    Found f[16];
    const int n = ScanBoxes(f, 16);
    if (n <= 0) return 0;
    return DevNodePath(f[0].dev, out, cap);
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
        char    node[64], inst[96], ser[96];
        wchar_t wser[96], wfb[96];
        const char* fam = EmuFamilyNameForPid(f[i].pid);
        int j, unique = 1;
        if (!DevNodePath(f[i].dev, node, sizeof(node))) continue;

        // The PORT-based id: what this used to hand out unconditionally,
        // and still the right answer when nothing better exists.
        snprintf(inst, sizeof(inst), "usb:%.31s:%04x:%04x", f[i].dev, EMU_USB_VID, f[i].pid);

        // The serial, if the box still has a readable one. sysfs simply
        // has no `serial` attribute when the string came back empty, and
        // holds the raw decode when it came back as fill - both are
        // rejected by EmuIdentitySerialUsable.
        if (!ReadSysfs(f[i].dev, "serial", ser, sizeof(ser))) ser[0] = '\0';

        // Rule 2 needs to know whether this model is the only one here.
        for (j = 0; j < n; j++) {
            if (j != i && f[j].pid == f[i].pid) { unique = 0; break; }
        }

        EmuAsciiToWide(ser,  wser, sizeof(wser) / sizeof(wchar_t));
        EmuAsciiToWide(inst, wfb,  sizeof(wfb)  / sizeof(wchar_t));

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

#endif /* __linux__ */
