// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_midi.c - the 0404's MIDI In / MIDI Out in CoreMIDI: a MIDI driver
// plug-in (/Library/Audio/MIDI Drivers/emusbk.plugin) that MIDIServer loads.
//
// The 0404's interface 3 is ordinary USB-MIDI 1.0 (usbmidi.h) under the
// vendor class byte, so macOS's class driver never binds it - the same
// reason the audio side needs our HAL plug-in. The reference driver
// (bbatarelo/emu-apple-silicon midi-driver/, MIT) showed the shape on this
// hardware: MIDIServer claims interface 3 only, hubd claims 0..2, neither
// opens the DEVICE, so audio and MIDI run in separate processes without
// contention (docs/FINDINGS.md there, "It has a MIDI interface").
//
// What this one adds:
//   - every 0404 attached, not the first: a CoreMIDI device per box, found
//     again by the box's identity hash (the hw_<hash> of the panel and the
//     settings - the shared identity rule, engine/emusbk_identity.h, through
//     the same enumeration hubd uses), named as the panel and Core Audio name
//     it ("0404 (2)", or what it was renamed to: ../shared/emusbk_box_label.h)
//     and renamed when hubd says the names moved. A box that is unplugged stays in the MIDI setup,
//     offline, as other drivers' devices do, and comes back to it.
//   - a firmware flash: the box's interface is let go while hubd flashes it
//     (../shared/emusbk_midi_hold.h).
//   - input by asynchronous reads on the server's run loop (no polling
//     thread, no read timeouts).
//
// Threads (MIDIDriver.h): Start, Stop, the IOKit notifications, the hold
// notification and the read completions run on MIDIServer's main thread.
// Send() comes on the server's own thread and touches only the OUT pipe,
// under the box's lock - which is what detach takes before it closes.

#include "usbmidi.h"
#include "../shared/emusbk_midi_hold.h"
#include "../shared/emusbk_box_label.h"
#include "../../engine/emusbk_os.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_transport.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <CoreMIDI/MIDIDriver.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <os/log.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define MIDI_MAX_BOXES   8
#define MIDI_READ_BYTES  512                  // one bulk packet (wMaxPacketSize 512): 128 events
#define MIDI_WRITE_BYTES 512
#define MIDI_HASH_KEY    CFSTR("com.emusbk.hash")   // on the CoreMIDI device: whose it is
#define EMU_USB_VID      0x041E

typedef IOUSBInterfaceInterface942 Intf;

static os_log_t Log(void) {
    static os_log_t l;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ l = os_log_create("com.emusbk.midi", "driver"); });
    return l;
}
#define LOG(...) os_log(Log(), __VA_ARGS__)

typedef struct MidiBox {
    int             used;                     // a CoreMIDI device exists for this hash
    uint32_t        hash;                     // EmuFnv1aHashW(instance id)
    MIDIDeviceRef   dev;
    MIDIEndpointRef src, dst;
    // The USB side. intf/pipes change on the main thread under `lock`.
    pthread_mutex_t lock;
    Intf**          intf;
    CFRunLoopSourceRef rl_src;                // its completions' source (owned by the interface)
    uint64_t        entry;                    // the USB device's registry entry id while attached
    UInt8           pipe_in, pipe_out;
    unsigned        gen;                      // bumped at every attach: a stale completion is ignored
    UsbMidiEncoder  enc;                      // Send's: under `lock`
    uint8_t         rd[MIDI_READ_BYTES];      // the read in flight
    unsigned        stalls;
} MidiBox;

static MidiBox               g_box[MIDI_MAX_BOXES];
static MIDIDriverRef         g_self;
static IONotificationPortRef g_port;
static io_iterator_t         g_it_add, g_it_gone;
static int                   g_hold_token = NOTIFY_TOKEN_INVALID;
static int                   g_names_token = NOTIFY_TOKEN_INVALID;
static uint64_t              g_hold;          // the entry id hubd is flashing, 0 = none

// =====================================================================
// IORegistry helpers
// =====================================================================

static int RegU32(io_registry_entry_t e, const char* key, unsigned* out) {
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = k ? IORegistryEntryCreateCFProperty(e, k, NULL, 0) : NULL;
    int ok = 0;
    if (k) CFRelease(k);
    if (v) {
        SInt64 x = 0;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &x)) {
            *out = (unsigned)x;
            ok = 1;
        }
        CFRelease(v);
    }
    return ok;
}

// The MIDIStreaming interface of the USB device with this registry entry
// id, or IO_OBJECT_NULL (a box without one: every model but the 0404).
static io_service_t MidiInterfaceOf(uint64_t entry) {
    io_service_t dev = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(entry));
    io_iterator_t it = IO_OBJECT_NULL;
    io_service_t c, found = IO_OBJECT_NULL;
    if (!dev) return IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(dev, kIOServicePlane, &it) == KERN_SUCCESS) {
        while (!found && (c = IOIteratorNext(it)) != IO_OBJECT_NULL) {
            unsigned cls = 0, sub = 0;
            if (IOObjectConformsTo(c, "IOUSBHostInterface") && RegU32(c, "bInterfaceClass", &cls) && cls == 0xFF &&
                RegU32(c, "bInterfaceSubClass", &sub) && sub == EMUSBK_MIDI_IFACE_SUBCLASS)
                found = c;
            else
                IOObjectRelease(c);
        }
        IOObjectRelease(it);
    }
    IOObjectRelease(dev);
    return found;
}

static Intf** OpenInterface(io_service_t s, IOReturn* why) {
    IOCFPlugInInterface** plug = NULL;
    Intf** in = NULL;
    SInt32 score = 0;
    *why = IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
    if (*why != kIOReturnSuccess || !plug) return NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID942), (LPVOID*)&in);
    (*plug)->Release(plug);
    if (!in) { *why = kIOReturnUnsupported; return NULL; }
    *why = (*in)->USBInterfaceOpen(in);
    if (*why != kIOReturnSuccess) { (*in)->Release(in); return NULL; }
    return in;
}

// =====================================================================
// Input: one bulk read in flight per box, completing on the main run loop
// =====================================================================

static void ReadDone(void* refcon, IOReturn r, void* arg0);

static void ReadArm(MidiBox* b) {
    IOReturn r;
    if (!b->intf) return;
    r = (*b->intf)->ReadPipeAsync(b->intf, b->pipe_in, b->rd, sizeof(b->rd), ReadDone,
                                  (void*)(uintptr_t)(((uintptr_t)(b - g_box) << 24) | (b->gen & 0xFFFFFF)));
    if (r != kIOReturnSuccess) LOG("emusbk midi: %08x: read not armed (0x%08x)", b->hash, r);
}

static void ReadDone(void* refcon, IOReturn r, void* arg0) {
    const uintptr_t v = (uintptr_t)refcon;
    MidiBox* b = &g_box[(v >> 24) % MIDI_MAX_BOXES];
    const UInt32 got = (UInt32)(uintptr_t)arg0;
    if (!b->intf || (b->gen & 0xFFFFFF) != (v & 0xFFFFFF)) return;   // closed or reopened since
    if (r == kIOReturnAborted) return;                                // closing
    if (r == kIOUSBPipeStalled) {
        if (++b->stalls > 8) { LOG("emusbk midi: %08x: IN keeps stalling - input stopped", b->hash); return; }
        (*b->intf)->ClearPipeStallBothEnds(b->intf, b->pipe_in);
        ReadArm(b);
        return;
    }
    if (r != kIOReturnSuccess && r != kIOReturnUnderrun) {
        // Unplugged, mostly: the termination notification detaches it.
        LOG("emusbk midi: %08x: read 0x%08x", b->hash, r);
        return;
    }
    if (got >= 4 && b->src) {
        // One transfer is one MIDIPacket: the bytes in stream order - several
        // messages, or a SysEx fragment the next packet continues.
        uint8_t midi[MIDI_READ_BYTES / 4 * 3];
        unsigned n = 0, off;
        for (off = 0; off + 4 <= got; off += 4) n += UsbMidiDecode(b->rd + off, midi + n);
        if (n) {
            struct { MIDIPacketList l; uint8_t space[sizeof(midi) + 64]; } pl;
            MIDIPacket* p = MIDIPacketListInit(&pl.l);
            p = MIDIPacketListAdd(&pl.l, sizeof(pl), p, mach_absolute_time(), n, midi);
            if (p) MIDIReceived(b->src, &pl.l);
        }
    }
    b->stalls = 0;
    ReadArm(b);
}

// =====================================================================
// Attach / detach (main thread)
// =====================================================================

static void SetOffline(MidiBox* b, int off) {
    if (b->dev) MIDIObjectSetIntegerProperty(b->dev, kMIDIPropertyOffline, off ? 1 : 0);
}

static void Detach(MidiBox* b, const char* why) {
    Intf** in;
    if (!b->intf) return;
    pthread_mutex_lock(&b->lock);            // after any Send in progress
    in = b->intf;
    b->intf = NULL;
    b->entry = 0;
    b->gen++;
    pthread_mutex_unlock(&b->lock);
    if (b->rl_src) CFRunLoopRemoveSource(CFRunLoopGetMain(), b->rl_src, kCFRunLoopCommonModes);
    b->rl_src = NULL;
    (*in)->USBInterfaceClose(in);            // aborts the read (its completion is not delivered)
    (*in)->Release(in);
    SetOffline(b, 1);
    LOG("emusbk midi: %08x: let go (%{public}s)", b->hash, why);
}

static int FindPipes(Intf** in, UInt8* pin, UInt8* pout) {
    UInt8 n = 0, i;
    *pin = *pout = 0;
    if ((*in)->GetNumEndpoints(in, &n) != kIOReturnSuccess) return 0;
    for (i = 1; i <= n; i++) {
        UInt8 dir = 0, num = 0, type = 0, interval = 0;
        UInt16 mps = 0;
        if ((*in)->GetPipeProperties(in, i, &dir, &num, &type, &mps, &interval) != kIOReturnSuccess) continue;
        if (type != kUSBBulk) continue;
        if (dir == kUSBIn && !*pin) *pin = i;
        if (dir == kUSBOut && !*pout) *pout = i;
    }
    return *pin && *pout;
}

static void BindEndpoints(MidiBox* b) {
    MIDIEntityRef ent;
    b->src = b->dst = 0;
    if (!b->dev || MIDIDeviceGetNumberOfEntities(b->dev) < 1) return;
    ent = MIDIDeviceGetEntity(b->dev, 0);
    if (MIDIEntityGetNumberOfSources(ent) > 0) b->src = MIDIEntityGetSource(ent, 0);
    if (MIDIEntityGetNumberOfDestinations(ent) > 0) b->dst = MIDIEntityGetDestination(ent, 0);
    if (b->dst) MIDIEndpointSetRefCons(b->dst, b, NULL);
}

static MidiBox* SlotFor(uint32_t hash, const char* name) {
    int i, free_i = -1;
    MidiBox* b;
    CFStringRef cf;
    MIDIEntityRef ent = 0;
    for (i = 0; i < MIDI_MAX_BOXES; i++) {
        if (g_box[i].used && g_box[i].hash == hash) return &g_box[i];
        if (!g_box[i].used && free_i < 0) free_i = i;
    }
    if (free_i < 0) return NULL;
    b = &g_box[free_i];
    cf = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    if (!cf) return NULL;
    if (MIDIDeviceCreate(g_self, cf, CFSTR("E-MU Systems"), cf, &b->dev) != noErr) { CFRelease(cf); return NULL; }
    CFRelease(cf);
    if (MIDIDeviceNewEntity(b->dev, CFSTR("MIDI"), kMIDIProtocol_1_0, true, 1, 1, &ent) != noErr) {
        MIDIDeviceDispose(b->dev);
        b->dev = 0;
        return NULL;
    }
    MIDIObjectSetIntegerProperty(b->dev, MIDI_HASH_KEY, (SInt32)hash);
    MIDIObjectSetIntegerProperty(b->dev, kMIDIPropertyUniqueID, (SInt32)hash);   // stable across reinstalls (refused if taken)
    MIDISetupAddDevice(b->dev);
    b->used = 1;
    b->hash = hash;
    BindEndpoints(b);
    LOG("emusbk midi: %08x: new device \"%{public}s\"", hash, name);
    return b;
}

static void Attach(MidiBox* b, uint64_t entry) {
    io_service_t s = MidiInterfaceOf(entry);
    IOReturn why = 0;
    CFRunLoopSourceRef src = NULL;
    Intf** in;
    UInt8 pin, pout;
    if (!s) return;
    in = OpenInterface(s, &why);
    IOObjectRelease(s);
    if (!in) {
        // kIOReturnExclusiveAccess: hubd holds it for a flash, or a probe tool.
        LOG("emusbk midi: %08x: interface not opened (0x%08x)", b->hash, why);
        return;
    }
    if (!FindPipes(in, &pin, &pout) || (*in)->CreateInterfaceAsyncEventSource(in, &src) != kIOReturnSuccess) {
        LOG("emusbk midi: %08x: no bulk pipes", b->hash);
        (*in)->USBInterfaceClose(in);
        (*in)->Release(in);
        return;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), src, kCFRunLoopCommonModes);
    pthread_mutex_lock(&b->lock);
    b->intf = in;
    b->rl_src = src;
    b->entry = entry;
    b->pipe_in = pin;
    b->pipe_out = pout;
    b->gen++;
    b->stalls = 0;
    UsbMidiEncoderInit(&b->enc, 0);
    pthread_mutex_unlock(&b->lock);
    SetOffline(b, 0);
    ReadArm(b);
    LOG("emusbk midi: %08x: attached (pipes in %u out %u)", b->hash, pin, pout);
}

// Every box with a MIDI interface attached - except the one hubd is
// flashing - and every other let go.
static void Rescan(void) {
    EmusbkDeviceInfo info[16];
    int n = 16, i, k;
    int seen[MIDI_MAX_BOXES] = { 0 };
    if (EmuTransportEnumerate(info, &n) != 0) n = 0;
    for (i = 0; i < n; i++) {
        unsigned long long entry = 0;
        char path[64], name[64];
        uint32_t hash;
        io_service_t s;
        MidiBox* b;
        EmuWideToUtf8(info[i].interface_path, path, sizeof(path));
        if (sscanf(path, "iokit:%llx", &entry) != 1) continue;
        s = MidiInterfaceOf(entry);
        if (!s) continue;                                    // no MIDI on this model
        IOObjectRelease(s);
        hash = EmuFnv1aHashW(info[i].instance_id);
        {
            wchar_t w[EMUSBK_DEV_NAME_CCH + 16];
            EmuBoxLabelW(info, n, i, w, sizeof(w) / sizeof(w[0]));
            EmuWideToUtf8(w, name, sizeof(name));
            if (!name[0]) snprintf(name, sizeof(name), "%s", info[i].family_name);
        }
        b = SlotFor(hash, name);
        if (!b) continue;
        {
            CFStringRef have = NULL, want = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
            if (want && MIDIObjectGetStringProperty(b->dev, kMIDIPropertyName, &have) == noErr && have &&
                CFStringCompare(have, want, 0) != kCFCompareEqualTo) {
                MIDIObjectSetStringProperty(b->dev, kMIDIPropertyName, want);    // renamed, or numbered anew
                LOG("emusbk midi: %08x: named \"%{public}s\"", hash, name);
            }
            if (have) CFRelease(have);
            if (want) CFRelease(want);
        }
        seen[b - g_box] = 1;
        if (b->intf && b->entry != entry) Detach(b, "replugged");
        if (entry == g_hold) { Detach(b, "firmware update"); continue; }
        if (!b->intf) Attach(b, entry);
    }
    for (k = 0; k < MIDI_MAX_BOXES; k++) {
        if (!g_box[k].used) continue;
        if (!seen[k]) Detach(&g_box[k], "unplugged");
        if (!g_box[k].intf) SetOffline(&g_box[k], 1);
    }
}

// =====================================================================
// Notifications (main thread)
// =====================================================================

static void Drain(io_iterator_t it) {
    io_service_t s;
    while ((s = IOIteratorNext(it)) != IO_OBJECT_NULL) IOObjectRelease(s);
}

static void UsbChanged(void* refcon, io_iterator_t it) {
    (void)refcon;
    Drain(it);
    Rescan();
}

static void HoldChanged(void) {
    uint64_t st = 0;
    if (g_hold_token == NOTIFY_TOKEN_INVALID || notify_get_state(g_hold_token, &st) != NOTIFY_STATUS_OK) st = 0;
    if (st == g_hold) return;
    g_hold = st;
    Rescan();
}

static void WatchStart(void) {
    // Interfaces, not devices: a device's interfaces register after it, and
    // the MIDI one is what this wants. Every USB interface comes through
    // here (the USB family does not match an interface on a vendor alone);
    // Rescan filters.
    g_port = IONotificationPortCreate(kIOMainPortDefault);
    if (g_port) {
        CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(g_port), kCFRunLoopCommonModes);
        if (IOServiceAddMatchingNotification(g_port, kIOFirstMatchNotification, IOServiceMatching("IOUSBHostInterface"),
                                             UsbChanged, NULL, &g_it_add) == KERN_SUCCESS)
            Drain(g_it_add);
        if (IOServiceAddMatchingNotification(g_port, kIOTerminatedNotification, IOServiceMatching("IOUSBHostInterface"),
                                             UsbChanged, NULL, &g_it_gone) == KERN_SUCCESS)
            Drain(g_it_gone);
    }
    notify_register_dispatch(EMUSBK_MIDI_HOLD_NOTIFY, &g_hold_token, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        HoldChanged();
    });
    if (g_hold_token != NOTIFY_TOKEN_INVALID) {
        uint64_t st = 0;
        if (notify_get_state(g_hold_token, &st) == NOTIFY_STATUS_OK) g_hold = st;
    }
    // hubd: a box was renamed in the panel, or the numbers moved.
    notify_register_dispatch(EMUSBK_NAMES_NOTIFY, &g_names_token, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        Rescan();
    });
}

static void WatchStop(void) {
    if (g_hold_token != NOTIFY_TOKEN_INVALID) { notify_cancel(g_hold_token); g_hold_token = NOTIFY_TOKEN_INVALID; }
    if (g_names_token != NOTIFY_TOKEN_INVALID) { notify_cancel(g_names_token); g_names_token = NOTIFY_TOKEN_INVALID; }
    if (g_it_add)  { IOObjectRelease(g_it_add);  g_it_add = 0; }
    if (g_it_gone) { IOObjectRelease(g_it_gone); g_it_gone = 0; }
    if (g_port)    { IONotificationPortDestroy(g_port); g_port = NULL; }
}

// =====================================================================
// The MIDIDriverInterface
// =====================================================================

// Version 1 servers only; this one publishes from Start.
static OSStatus FindDevices(MIDIDriverRef self, MIDIDeviceListRef list) {
    (void)self; (void)list;
    return noErr;
}

static OSStatus Start(MIDIDriverRef self, MIDIDeviceListRef list) {
    ItemCount i, n = MIDIDeviceListGetNumberOfDevices(list);
    int k;
    g_self = self;
    for (k = 0; k < MIDI_MAX_BOXES; k++) pthread_mutex_init(&g_box[k].lock, NULL);
    // The devices of earlier runs come back in the setup: each to its box's
    // slot by the hash it carries (one without - from no version of this
    // driver - is removed, as is a second one for the same box).
    for (i = 0; i < n; i++) {
        MIDIDeviceRef d = MIDIDeviceListGetDevice(list, i);
        SInt32 h = 0;
        int taken = 0, free_k = -1;
        if (MIDIObjectGetIntegerProperty(d, MIDI_HASH_KEY, &h) != noErr) { MIDISetupRemoveDevice(d); continue; }
        for (k = 0; k < MIDI_MAX_BOXES; k++) {
            if (g_box[k].used && g_box[k].hash == (uint32_t)h) taken = 1;
            if (!g_box[k].used && free_k < 0) free_k = k;
        }
        if (taken || free_k < 0) { MIDISetupRemoveDevice(d); continue; }
        g_box[free_k].used = 1;
        g_box[free_k].hash = (uint32_t)h;
        g_box[free_k].dev = d;
        BindEndpoints(&g_box[free_k]);
        SetOffline(&g_box[free_k], 1);
    }
    WatchStart();
    Rescan();
    return noErr;
}

static OSStatus Stop(MIDIDriverRef self) {
    int k;
    (void)self;
    WatchStop();
    for (k = 0; k < MIDI_MAX_BOXES; k++) Detach(&g_box[k], "driver stopped");
    return noErr;
}

static OSStatus Configure(MIDIDriverRef self, MIDIDeviceRef d) {
    (void)self; (void)d;
    return noErr;
}

// The server's thread. The whole list encoded, written in as few bulk
// transfers as fit; the box paces them (its DIN port is 31.25 kbit/s).
static OSStatus Send(MIDIDriverRef self, const MIDIPacketList* pl, void* ref1, void* ref2) {
    MidiBox* b = (MidiBox*)ref1;
    uint8_t out[MIDI_WRITE_BYTES];
    UInt32 len = 0, p;
    OSStatus st = noErr;
    const MIDIPacket* pk;
    (void)self; (void)ref2;
    if (!b || b < g_box || b >= g_box + MIDI_MAX_BOXES) return kMIDIUnknownEndpoint;
    pthread_mutex_lock(&b->lock);
    if (!b->intf) { pthread_mutex_unlock(&b->lock); return kMIDINoConnection; }
    pk = &pl->packet[0];
    for (p = 0; p < pl->numPackets && st == noErr; p++) {
        UInt16 i;
        for (i = 0; i < pk->length; i++) {
            if (!UsbMidiEncode(&b->enc, pk->data[i], out + len)) continue;
            len += 4;
            if (len == sizeof(out)) {
                if ((*b->intf)->WritePipeTO(b->intf, b->pipe_out, out, len, 1000, 2000) != kIOReturnSuccess) {
                    st = kMIDIMessageSendErr;
                    break;
                }
                len = 0;
            }
        }
        pk = MIDIPacketNext(pk);
    }
    if (st == noErr && len && (*b->intf)->WritePipeTO(b->intf, b->pipe_out, out, len, 1000, 2000) != kIOReturnSuccess)
        st = kMIDIMessageSendErr;
    pthread_mutex_unlock(&b->lock);
    return st;
}

static OSStatus EnableSource(MIDIDriverRef self, MIDIEndpointRef src, Boolean on) {
    (void)self; (void)src; (void)on;
    return noErr;                            // the read stays armed: an idle bulk IN costs nothing
}

static OSStatus Flush(MIDIDriverRef self, MIDIEndpointRef dst, void* ref1, void* ref2) {
    (void)self; (void)dst; (void)ref1; (void)ref2;
    return noErr;                            // nothing is scheduled ahead: Send writes at once
}

static OSStatus Monitor(MIDIDriverRef self, MIDIEndpointRef dst, const MIDIPacketList* pl) {
    (void)self; (void)dst; (void)pl;
    return noErr;
}

// ---- the CFPlugIn object ------------------------------------------------------

typedef struct {
    MIDIDriverInterface* vt;
    CFUUIDRef            factory;
    UInt32               refs;
} Driver;

static HRESULT QueryInterface(void* self, REFIID iid, LPVOID* out);
static ULONG   AddRef(void* self);
static ULONG   Release(void* self);

static MIDIDriverInterface g_vtable = {
    NULL, QueryInterface, AddRef, Release,
    FindDevices, Start, Stop, Configure, Send, EnableSource, Flush, Monitor,
    NULL, NULL,
};

static HRESULT QueryInterface(void* self, REFIID iid, LPVOID* out) {
    CFUUIDRef want = CFUUIDCreateFromUUIDBytes(NULL, iid);
    const int ok = CFEqual(want, kMIDIDriverInterface2ID) || CFEqual(want, kMIDIDriverInterfaceID) ||
                   CFEqual(want, IUnknownUUID);
    CFRelease(want);
    if (!ok) { *out = NULL; return E_NOINTERFACE; }
    AddRef(self);
    *out = self;
    return S_OK;
}

static ULONG AddRef(void* self) { return ++((Driver*)self)->refs; }

static ULONG Release(void* self) {
    Driver* d = (Driver*)self;
    if (--d->refs) return d->refs;
    CFPlugInRemoveInstanceForFactory(d->factory);
    CFRelease(d->factory);
    free(d);
    return 0;
}

void* EmusbkMidiFactory(CFAllocatorRef alloc, CFUUIDRef type);
void* EmusbkMidiFactory(CFAllocatorRef alloc, CFUUIDRef type) {
    Driver* d;
    (void)alloc;
    if (!CFEqual(type, kMIDIDriverTypeID)) return NULL;
    d = (Driver*)calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->vt = &g_vtable;
    d->factory = CFUUIDCreateFromString(NULL, CFSTR("15B57C93-AD1B-4E0B-AC6D-C7CC66751CD8"));
    d->refs = 1;
    CFPlugInAddInstanceForFactory(d->factory);
    return d;
}
