// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// fw_flash.c - "Update firmware..." on the Mac (fw_flash.h).
//
// THE FLASH MUST BE THE ONLY TRAFFIC ON THE BOX (the Windows flasher's rule,
// windows/panel/emusbk_fwflash.cpp). Here everything that could reach it is
// in this one process:
//   - the daemon's own engines on it: the caller stops them, and while
//     HubdFwBusy says so nothing starts them again (a Core Audio client's
//     wake, a restart, a rate change, the hand-over tick);
//   - the hub (its routes, captures, direct routes): Rule A's HELD event, as
//     a host makes it - the hub yields a held box and opens nothing on it;
//   - the hub's box thread (S/PDIF polls, the controls): the FWBUSY event,
//     which it checks at the box's turn of every pass - so the flash waits a
//     pass's length after making it, for the one that may be talking now.
// One thing is in ANOTHER process: the MIDI driver in MIDIServer keeps a
// bulk read on the 0404's MIDI interface. It is asked to let go (../shared/
// emusbk_midi_hold.h), and this process then opens that interface itself -
// which only succeeds once nobody else has it - and holds it, idle, until
// the flash is over.
// The named events are this process's (engine/emusbk_os_posix.c), which is
// where the hub runs. Nothing can cancel a flash once its first part is
// written: a half-written box is worse than a late one.

#include "fw_flash.h"
#include "../../engine/emusbk_os.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_transport.h"
#include "../../engine/emusbk_fwupdate.h"

#include "../shared/emusbk_midi_hold.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <dispatch/dispatch.h>
#include <notify.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BACK_WITHIN_MS   20000ull     // the box re-enumerates within this after Finish
#define REPLUG_WITHIN_MS 120000ull    // a box back but hung: the replug awaited this long
#define MIDI_LET_GO_MS   3000         // the MIDI driver closes its interface within this

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static HubdFwStatus    g_st = { HUBD_FW_IDLE, 0, 0, 0, 0, -1, "" };
static EmuEvent        g_busy, g_held;            // FWBUSY, HELD: while the box is ours
static int             g_have_events;
static unsigned char*  g_img;
static unsigned        g_len;
static wchar_t         g_path[512];
static unsigned long long g_back_by;              // EmuTickMs deadline while RESTARTING
static int             g_written;                 // the whole image went in (under g_lock)
static int             g_hung;                    // it came back answering nothing (under g_lock)
static IOUSBInterfaceInterface942** g_midi;       // the box's MIDI interface, held through the flash

// ---- the MIDI interface ---------------------------------------------------------

static void MidiPost(uint64_t entry) {
    int t = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(EMUSBK_MIDI_HOLD_NOTIFY, &t) == NOTIFY_STATUS_OK) {
        notify_set_state(t, entry);
        notify_post(EMUSBK_MIDI_HOLD_NOTIFY);
        notify_cancel(t);
    }
}

// The MIDIStreaming interface of the USB device `entry`, or none (every
// model but the 0404).
static io_service_t MidiInterface(uint64_t entry) {
    io_service_t dev = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(entry));
    io_iterator_t it = IO_OBJECT_NULL;
    io_service_t c, found = IO_OBJECT_NULL;
    if (!dev) return IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(dev, kIOServicePlane, &it) == KERN_SUCCESS) {
        while (!found && (c = IOIteratorNext(it)) != IO_OBJECT_NULL) {
            CFTypeRef cls = IORegistryEntryCreateCFProperty(c, CFSTR("bInterfaceClass"), NULL, 0);
            CFTypeRef sub = IORegistryEntryCreateCFProperty(c, CFSTR("bInterfaceSubClass"), NULL, 0);
            int a = 0, b = 0;
            if (cls && CFGetTypeID(cls) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)cls, kCFNumberIntType, &a);
            if (sub && CFGetTypeID(sub) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)sub, kCFNumberIntType, &b);
            if (cls) CFRelease(cls);
            if (sub) CFRelease(sub);
            if (IOObjectConformsTo(c, "IOUSBHostInterface") && a == 0xFF && b == EMUSBK_MIDI_IFACE_SUBCLASS) found = c;
            else IOObjectRelease(c);
        }
        IOObjectRelease(it);
    }
    IOObjectRelease(dev);
    return found;
}

// The MIDI driver asked to let go of the box at `path`, and its interface
// then held here. 1 = nothing else can reach it (or it has none), 0 = it
// was not let go.
static int MidiTake(const wchar_t* path) {
    char p[64];
    unsigned long long entry = 0;
    unsigned long long until;
    io_service_t s;
    IOReturn r = kIOReturnError;
    EmuWideToUtf8(path, p, sizeof(p));
    if (sscanf(p, "iokit:%llx", &entry) != 1) return 1;
    s = MidiInterface(entry);
    if (!s) return 1;
    MidiPost(entry);
    until = EmuTickMs() + MIDI_LET_GO_MS;
    do {
        IOCFPlugInInterface** plug = NULL;
        IOUSBInterfaceInterface942** in = NULL;
        SInt32 score = 0;
        if (IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug,
                                              &score) == kIOReturnSuccess && plug) {
            (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID942), (LPVOID*)&in);
            (*plug)->Release(plug);
        }
        if (in) {
            r = (*in)->USBInterfaceOpen(in);
            if (r == kIOReturnSuccess) { g_midi = in; break; }
            (*in)->Release(in);
        }
        usleep(100 * 1000);
    } while (EmuTickMs() < until);
    IOObjectRelease(s);
    if (!g_midi) fprintf(stderr, "hubd: firmware: the MIDI interface was not let go (0x%x)\n", r);
    return g_midi != NULL;
}

// The interface back to the MIDI driver (main queue, or the worker before
// it publishes the end).
static void MidiGive(void) {
    if (g_midi) {
        (*g_midi)->USBInterfaceClose(g_midi);     // fails harmlessly on a box that re-enumerated
        (*g_midi)->Release(g_midi);
        g_midi = NULL;
    }
    MidiPost(0);
}

static void Publish(int phase, const char* msg) {
    pthread_mutex_lock(&g_lock);
    g_st.phase = phase;
    if (msg) snprintf(g_st.message, sizeof(g_st.message), "%s", msg);
    pthread_mutex_unlock(&g_lock);
}

void HubdFwStatusGet(HubdFwStatus* out) {
    pthread_mutex_lock(&g_lock);
    *out = g_st;
    pthread_mutex_unlock(&g_lock);
}

int HubdFwBusy(uint32_t hash) {
    int busy;
    pthread_mutex_lock(&g_lock);
    busy = g_st.hash == hash && (g_st.phase == HUBD_FW_PREPARING || g_st.phase == HUBD_FW_WRITING ||
                                 g_st.phase == HUBD_FW_RESTARTING);
    pthread_mutex_unlock(&g_lock);
    return busy;
}

// The box is let go: the hub may take it again, its box thread send to it.
static void Release(void) {
    MidiGive();
    if (!g_have_events) return;
    EmuEventClose(&g_busy);
    EmuEventClose(&g_held);
    g_have_events = 0;
}

static void Progress(void* user, unsigned done, unsigned total) {
    (void)user;
    pthread_mutex_lock(&g_lock);
    g_st.parts_done = done;
    g_st.parts_total = total;
    pthread_mutex_unlock(&g_lock);
}

static void* Worker(void* arg) {
    EmuTransport* t;
    EmuFwOutcome o;
    char m[300];
    int rc;
    (void)arg;
    // The hub's box thread's pass that may be talking to the box now (it
    // checks FWBUSY at the box's turn; a pass is 250 ms), and the hub's
    // yield of anything it held.
    usleep(800 * 1000);
    if (!MidiTake(g_path)) {
        pthread_mutex_lock(&g_lock); g_st.box_intact = 1; pthread_mutex_unlock(&g_lock);
        Publish(HUBD_FW_FAILED, "The box's MIDI port did not stop. Quit the programs using its MIDI, then run the "
                                "update again. Nothing was changed.");
        goto out;
    }
    t = EmuTransportOpen(g_path, NULL);
    if (!t) {
        pthread_mutex_lock(&g_lock); g_st.box_intact = 1; pthread_mutex_unlock(&g_lock);
        Publish(HUBD_FW_FAILED, "Could not open the box.");
        goto out;
    }
    Publish(HUBD_FW_WRITING, "Writing the firmware - do not disconnect or switch off the box.");
    memset(&o, 0, sizeof(o));
    rc = EmuFwFlash(t, g_img, g_len, Progress, NULL, &o);
    EmuTransportClose(t);
    fprintf(stderr, "hubd: firmware flash: %d (%u of %u parts, status %u, error 0x%x)\n",
            rc, o.parts_done, o.parts_total, o.box_status, o.os_error);
    if (rc != EMU_FW_OK) {
        if (rc == EMU_FW_PART_FAILED || o.wrote_any) {
            snprintf(m, sizeof(m), "The update stopped at part %u of %u (status %u, error %u). The box's firmware is "
                     "incomplete: do not switch it off - run the update again.",
                     o.parts_done + 1, o.parts_total, o.box_status, o.os_error);
        } else {
            snprintf(m, sizeof(m), "The box did not start the update (status %u, error %u). Nothing was changed.",
                     o.box_status, o.os_error);
            pthread_mutex_lock(&g_lock); g_st.box_intact = 1; pthread_mutex_unlock(&g_lock);
        }
        Publish(HUBD_FW_FAILED, m);
        goto out;
    }
    // The box reboots at Finish; the 0202 then answers nothing until it is
    // replugged (fw_flash.h, HubdFwBoxHung): say what to do while waiting,
    // not only after.
    pthread_mutex_lock(&g_lock);
    g_back_by = EmuTickMs() + BACK_WITHIN_MS;
    g_written = 1;
    pthread_mutex_unlock(&g_lock);
    Publish(HUBD_FW_RESTARTING, "The box is restarting... If it does not come back within 20 seconds, unplug the "
                                "box and plug it in again.");
    free(g_img); g_img = NULL; g_len = 0;
    return NULL;                         // the main queue finishes it (HubdFwBoxBack / HubdFwTick)
out:
    free(g_img); g_img = NULL; g_len = 0;
    dispatch_async(dispatch_get_main_queue(), ^{ Release(); });
    return NULL;
}

int HubdFwBegin(uint32_t hash, const wchar_t* path, const unsigned char* img, unsigned len) {
    char name[80];
    pthread_t th;
    if (g_st.phase == HUBD_FW_PREPARING || g_st.phase == HUBD_FW_WRITING || g_st.phase == HUBD_FW_RESTARTING)
        return HUBD_FW_START_RUNNING;
    g_img = (unsigned char*)malloc(len);
    if (!g_img) return HUBD_FW_START_FAILED;
    memcpy(g_img, img, len);
    g_len = len;
    wcsncpy(g_path, path, 511);
    g_path[511] = 0;
    EmuBoxFwBusyEventNameA(hash, name, sizeof(name));
    if (!EmuEventCreateNamed(&g_busy, 1, name)) { free(g_img); g_img = NULL; return HUBD_FW_START_FAILED; }
    EmuBoxHeldEventNameA(hash, name, sizeof(name));
    if (!EmuEventCreateNamed(&g_held, 1, name)) { EmuEventClose(&g_busy); free(g_img); g_img = NULL; return HUBD_FW_START_FAILED; }
    g_have_events = 1;
    pthread_mutex_lock(&g_lock);
    memset(&g_st, 0, sizeof(g_st));
    g_st.phase = HUBD_FW_PREPARING;
    g_st.hash = hash;
    g_written = 0;
    g_hung = 0;
    g_st.version_after = -1;
    snprintf(g_st.message, sizeof(g_st.message), "Preparing the box...");
    pthread_mutex_unlock(&g_lock);
    if (pthread_create(&th, NULL, Worker, NULL) != 0) {
        Release();
        free(g_img); g_img = NULL;
        Publish(HUBD_FW_FAILED, "Could not start the update.");
        return HUBD_FW_START_FAILED;
    }
    pthread_detach(th);
    return HUBD_FW_START_OK;
}

void HubdFwBoxBack(uint32_t hash, const EmuFirmwareInfo* fw) {
    char m[200];
    int back;
    // RESTARTING, or past its wait with the whole image written (a replug
    // after the two minutes): still a success.
    pthread_mutex_lock(&g_lock);
    back = g_st.hash == hash &&
           (g_st.phase == HUBD_FW_RESTARTING || (g_st.phase == HUBD_FW_FAILED && g_written));
    if (back) { g_written = 0; g_hung = 0; }
    pthread_mutex_unlock(&g_lock);
    if (!back) return;
    if (fw && fw->valid) {
        snprintf(m, sizeof(m), "Done. The box now runs firmware %d.%02d (built %02d.%02d.%04d).",
                 fw->major, fw->minor, fw->day, fw->month, fw->year);
        pthread_mutex_lock(&g_lock);
        g_st.version_after = (fw->major << 8) | fw->minor;
        pthread_mutex_unlock(&g_lock);
    } else {
        snprintf(m, sizeof(m), "Done. The box is back; its firmware version could not be read.");
    }
    Release();
    Publish(HUBD_FW_DONE, m);
}

int HubdFwAwaitingBox(uint32_t hash) {
    int r;
    pthread_mutex_lock(&g_lock);
    r = g_st.hash == hash && g_written &&
        (g_st.phase == HUBD_FW_RESTARTING || g_st.phase == HUBD_FW_FAILED);
    pthread_mutex_unlock(&g_lock);
    return r;
}

// Still RESTARTING, the box still ours (nothing may talk to a box in that
// state), the wait now the replug's (fw_flash.h).
void HubdFwBoxHung(uint32_t hash) {
    pthread_mutex_lock(&g_lock);
    if (g_st.hash == hash && g_written && g_st.phase == HUBD_FW_RESTARTING && !g_hung) {
        g_hung = 1;
        g_back_by = EmuTickMs() + REPLUG_WITHIN_MS;
        snprintf(g_st.message, sizeof(g_st.message), "%s",
                 "The firmware was written and the box restarted, but it does not answer. Unplug the box and "
                 "plug it in again: its new version shows here when it is back.");
    }
    pthread_mutex_unlock(&g_lock);
}

void HubdFwTick(void) {
    if (g_st.phase != HUBD_FW_RESTARTING || EmuTickMs() < g_back_by) return;
    Release();
    Publish(HUBD_FW_FAILED, "The firmware was written, but the box did not come back. Switch it off and on again; "
                            "if it still does not appear, run the update again.");
}
