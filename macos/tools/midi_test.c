// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// midi_test.c - the 0404's MIDI: the USB-MIDI codec without hardware, and
// the installed driver through CoreMIDI.
//
//   midi_test                 the codec's unit tests (make test)
//   midi_test --list          every CoreMIDI device, its endpoints, online or not
//   midi_test --monitor [s]   print what E-MU sources receive, for s seconds (10)
//   midi_test --send          a note on and off, a CC and a SysEx to every E-MU destination
//   midi_test --loopback      with a DIN cable from the 0404's MIDI OUT to its MIDI IN:
//                             a stream covering every message length, running status,
//                             real time inside SysEx and a long SysEx, sent and compared
//
// A loopback through the box's own jacks shares the codec at both ends, so a
// symmetric codec bug would cancel out; the unit tests check the packets
// against the spec's tables for that reason.

#include "../midi/usbmidi.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// =====================================================================
// The codec
// =====================================================================

static int g_fail;

static void Check(int ok, const char* what) {
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail = 1;
}

// Encode `in`, compare with the expected packets.
static void EncodeCase(const char* what, const uint8_t* in, unsigned n, const uint8_t* want, unsigned want_pk) {
    UsbMidiEncoder e;
    uint8_t got[64 * 4], pk[4];
    unsigned i, k = 0;
    UsbMidiEncoderInit(&e, 0);
    for (i = 0; i < n; i++)
        if (UsbMidiEncode(&e, in[i], pk) && k < 64) memcpy(got + 4 * k++, pk, 4);
    if (k != want_pk || memcmp(got, want, 4 * k) != 0) {
        Check(0, what);
        printf("        got %u packets:", k);
        for (i = 0; i < 4 * k; i++) printf("%s%02x", i % 4 ? " " : " | ", got[i]);
        printf("\n");
        return;
    }
    Check(1, what);
}

// Bytes -> packets -> bytes: the same stream, with running status expanded.
static void RoundTrip(const char* what, const uint8_t* in, unsigned n, const uint8_t* want, unsigned want_n) {
    UsbMidiEncoder e;
    uint8_t pk[4], out[512], b[3];
    unsigned i, m = 0, j, d;
    UsbMidiEncoderInit(&e, 0);
    for (i = 0; i < n; i++) {
        if (!UsbMidiEncode(&e, in[i], pk)) continue;
        d = UsbMidiDecode(pk, b);
        for (j = 0; j < d && m < sizeof(out); j++) out[m++] = b[j];
    }
    Check(m == want_n && memcmp(out, want, m) == 0, what);
}

static int CodecTests(void) {
    printf("USB-MIDI 1.0 event packets (macos/midi/usbmidi.c)\n");
    {
        static const uint8_t in[] = { 0x90, 0x3C, 0x64 }, out[] = { 0x09, 0x90, 0x3C, 0x64 };
        EncodeCase("note on: CIN 9", in, 3, out, 1);
    }
    {
        static const uint8_t in[] = { 0xC5, 0x07 }, out[] = { 0x0C, 0xC5, 0x07, 0x00 };
        EncodeCase("program change: CIN C, two bytes", in, 2, out, 1);
    }
    {
        static const uint8_t in[] = { 0xD0, 0x40 }, out[] = { 0x0D, 0xD0, 0x40, 0x00 };
        EncodeCase("channel pressure: CIN D, two bytes", in, 2, out, 1);
    }
    {
        static const uint8_t in[] = { 0x90, 0x3C, 0x64, 0x40, 0x50 },
                             out[] = { 0x09, 0x90, 0x3C, 0x64, 0x09, 0x90, 0x40, 0x50 };
        EncodeCase("running status: the status repeated in every packet", in, 5, out, 2);
    }
    {
        static const uint8_t in[] = { 0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7 },
                             out[] = { 0x04, 0xF0, 0x7E, 0x7F, 0x07, 0x06, 0x01, 0xF7 };
        EncodeCase("SysEx of 6: CIN 4 then CIN 7", in, 6, out, 2);
    }
    {
        static const uint8_t in[] = { 0xF0, 0x01, 0x02, 0x03, 0xF7 },
                             out[] = { 0x04, 0xF0, 0x01, 0x02, 0x06, 0x03, 0xF7, 0x00 };
        EncodeCase("SysEx of 5: ends with CIN 6", in, 5, out, 2);
    }
    {
        static const uint8_t in[] = { 0xF0, 0x01, 0x02, 0xF7 },
                             out[] = { 0x04, 0xF0, 0x01, 0x02, 0x05, 0xF7, 0x00, 0x00 };
        EncodeCase("SysEx of 4: ends with CIN 5", in, 4, out, 2);
    }
    {
        static const uint8_t in[] = { 0xF0, 0xF7 }, out[] = { 0x06, 0xF0, 0xF7, 0x00 };
        EncodeCase("empty SysEx: CIN 6", in, 2, out, 1);
    }
    {
        static const uint8_t in[] = { 0xF0, 0x01, 0xF8, 0x02, 0xF7 },
                             out[] = { 0x0F, 0xF8, 0x00, 0x00, 0x04, 0xF0, 0x01, 0x02, 0x05, 0xF7, 0x00, 0x00 };
        EncodeCase("clock inside SysEx: CIN F at once, ahead of the SysEx bytes still held", in, 5, out, 3);
    }
    {
        static const uint8_t in[] = { 0xF2, 0x10, 0x20, 0xF3, 0x05, 0xF1, 0x31, 0xF6 },
                             out[] = { 0x03, 0xF2, 0x10, 0x20, 0x02, 0xF3, 0x05, 0x00, 0x02, 0xF1, 0x31, 0x00,
                                       0x05, 0xF6, 0x00, 0x00 };
        EncodeCase("system common: song position CIN 3, select / MTC CIN 2, tune request CIN 5", in, 8, out, 4);
    }
    {
        static const uint8_t in[] = { 0x90, 0x3C, 0x64, 0xF1, 0x31, 0x40, 0x50 },
                             out[] = { 0x09, 0x90, 0x3C, 0x64, 0x02, 0xF1, 0x31, 0x00 };
        EncodeCase("system common cancels running status (the data after it dropped)", in, 7, out, 2);
    }
    {
        static const uint8_t in[] = { 0x40, 0x50, 0xF4, 0xF9, 0xFD, 0x80, 0x3C, 0x00 },
                             out[] = { 0x08, 0x80, 0x3C, 0x00 };
        EncodeCase("stray data and undefined status dropped", in, 8, out, 1);
    }
    {
        static const uint8_t in[] = { 0x01, 0x23, 0x00, 0x00 };   // reserved CIN 1
        uint8_t b[3];
        Check(UsbMidiDecode(in, b) == 0, "reserved CIN decodes to nothing");
    }
    {
        static const uint8_t in[] = { 0x00, 0x00, 0x00, 0x00 };
        uint8_t b[3];
        Check(UsbMidiDecode(in, b) == 0, "a padding packet of zeros decodes to nothing");
    }
    {
        static const uint8_t in[] = { 0x19, 0x90, 0x3C, 0x64 };
        uint8_t b[3];
        Check(UsbMidiDecode(in, b) == 3 && b[0] == 0x90 && b[2] == 0x64, "another cable's packet decodes the same");
    }
    {
        static const uint8_t in[] = { 0x90, 0x3C, 0x64, 0x3C, 0x00, 0xB0, 0x07, 0x64, 0xC1, 0x05, 0xE0, 0x00, 0x40,
                                      0xF0, 0x41, 0x10, 0x42, 0x12, 0xF8, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7, 0xFE };
        static const uint8_t want[] = { 0x90, 0x3C, 0x64, 0x90, 0x3C, 0x00, 0xB0, 0x07, 0x64, 0xC1, 0x05, 0xE0, 0x00,
                                        0x40, 0xF0, 0x41, 0x10, 0xF8, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7,
                                        0xFE };
        RoundTrip("round trip of a mixed stream", in, sizeof(in), want, sizeof(want));
    }
    printf(g_fail ? "codec tests FAILED\n" : "codec tests passed\n");
    return g_fail;
}

// =====================================================================
// CoreMIDI
// =====================================================================

static void Str(MIDIObjectRef o, CFStringRef key, char* out, size_t cap) {
    CFStringRef s = NULL;
    out[0] = 0;
    if (MIDIObjectGetStringProperty(o, key, &s) == noErr && s) {
        CFStringGetCString(s, out, (CFIndex)cap, kCFStringEncodingUTF8);
        CFRelease(s);
    }
}

static int IsEmu(MIDIObjectRef o) {
    char m[128];
    Str(o, kMIDIPropertyManufacturer, m, sizeof(m));
    return strcmp(m, "E-MU Systems") == 0;
}

static int List(void) {
    ItemCount i, n = MIDIGetNumberOfDevices();
    for (i = 0; i < n; i++) {
        MIDIDeviceRef d = MIDIGetDevice(i);
        char name[128], man[128], drv[128];
        SInt32 off = 0, uid = 0;
        ItemCount e;
        Str(d, kMIDIPropertyName, name, sizeof(name));
        Str(d, kMIDIPropertyManufacturer, man, sizeof(man));
        Str(d, kMIDIPropertyDriverOwner, drv, sizeof(drv));
        MIDIObjectGetIntegerProperty(d, kMIDIPropertyOffline, &off);
        MIDIObjectGetIntegerProperty(d, kMIDIPropertyUniqueID, &uid);
        printf("%-24s %-18s %-8s uid %08x  driver %s\n", name, man, off ? "offline" : "online", (unsigned)uid, drv);
        for (e = 0; e < MIDIDeviceGetNumberOfEntities(d); e++) {
            MIDIEntityRef en = MIDIDeviceGetEntity(d, e);
            printf("    entity %lu: %lu source(s), %lu destination(s)\n", (unsigned long)e,
                   (unsigned long)MIDIEntityGetNumberOfSources(en), (unsigned long)MIDIEntityGetNumberOfDestinations(en));
        }
    }
    return 0;
}

static uint8_t       g_rx[8192];
static atomic_uint   g_rx_n;

static void ReadProc(const MIDIPacketList* pl, void* ref, void* src) {
    const MIDIPacket* p = &pl->packet[0];
    UInt32 i;
    (void)ref; (void)src;
    for (i = 0; i < pl->numPackets; i++) {
        unsigned k;
        for (k = 0; k < p->length; k++) {
            unsigned at = atomic_fetch_add(&g_rx_n, 1);
            if (at < sizeof(g_rx)) g_rx[at] = p->data[k];
        }
        p = MIDIPacketNext(p);
    }
}

static int Connect(MIDIClientRef* c, MIDIPortRef* in, MIDIPortRef* out, int* n_src) {
    ItemCount i;
    *n_src = 0;
    if (MIDIClientCreate(CFSTR("midi_test"), NULL, NULL, c) != noErr) { fprintf(stderr, "midi_test: no MIDI client\n"); return 0; }
    MIDIInputPortCreate(*c, CFSTR("in"), ReadProc, NULL, in);
    MIDIOutputPortCreate(*c, CFSTR("out"), out);
    for (i = 0; i < MIDIGetNumberOfSources(); i++) {
        MIDIEndpointRef s = MIDIGetSource(i);
        MIDIEntityRef en = 0;
        MIDIDeviceRef d = 0;
        if (MIDIEndpointGetEntity(s, &en) != noErr || MIDIEntityGetDevice(en, &d) != noErr || !IsEmu(d)) continue;
        MIDIPortConnectSource(*in, s, NULL);
        (*n_src)++;
    }
    return 1;
}

static int SendAll(MIDIPortRef out, const uint8_t* b, unsigned n) {
    ItemCount i;
    int sent = 0;
    for (i = 0; i < MIDIGetNumberOfDestinations(); i++) {
        MIDIEndpointRef dst = MIDIGetDestination(i);
        MIDIEntityRef en = 0;
        MIDIDeviceRef d = 0;
        struct { MIDIPacketList l; uint8_t space[1024]; } pl;
        MIDIPacket* p;
        unsigned off = 0;
        if (MIDIEndpointGetEntity(dst, &en) != noErr || MIDIEntityGetDevice(en, &d) != noErr || !IsEmu(d)) continue;
        // In pieces of at most 256 bytes, the way an app sends a long SysEx.
        while (off < n) {
            const unsigned k = n - off > 256 ? 256 : n - off;
            p = MIDIPacketListInit(&pl.l);
            p = MIDIPacketListAdd(&pl.l, sizeof(pl), p, 0, k, b + off);
            if (!p || MIDISend(out, dst, &pl.l) != noErr) { fprintf(stderr, "midi_test: send failed\n"); return sent; }
            off += k;
        }
        sent++;
    }
    return sent;
}

static void Wait(double s) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, s, false);
}

static int Monitor(double secs) {
    MIDIClientRef c; MIDIPortRef in, out; int n;
    unsigned shown = 0;
    double t;
    if (!Connect(&c, &in, &out, &n)) return 1;
    printf("listening on %d E-MU source(s) for %.0f s\n", n, secs);
    for (t = 0; t < secs; t += 0.1) {
        unsigned have = atomic_load(&g_rx_n);
        Wait(0.1);
        if (have > sizeof(g_rx)) have = sizeof(g_rx);
        for (; shown < have; shown++) printf("%s%02x", (g_rx[shown] & 0x80) && shown ? "\n" : " ", g_rx[shown]);
        fflush(stdout);
    }
    printf("\n%u bytes\n", (unsigned)atomic_load(&g_rx_n));
    return 0;
}

static int SendTest(void) {
    static const uint8_t s[] = { 0x90, 0x3C, 0x64, 0xB0, 0x07, 0x64, 0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7 };
    static const uint8_t off[] = { 0x80, 0x3C, 0x00 };
    MIDIClientRef c; MIDIPortRef in, out; int n, k;
    if (!Connect(&c, &in, &out, &n)) return 1;
    k = SendAll(out, s, sizeof(s));
    Wait(0.5);
    SendAll(out, off, sizeof(off));
    Wait(0.2);
    printf("sent to %d E-MU destination(s)\n", k);
    return k ? 0 : 1;
}

static int Loopback(void) {
    uint8_t s[600];
    unsigned n = 0, i, got;
    MIDIClientRef c; MIDIPortRef in, out; int srcs;
    // Every channel message length, running status (expanded on the way
    // back: every USB-MIDI packet carries its status), system common, real
    // time between and inside messages, and a SysEx of 400 bytes - longer
    // than one 256-byte send and than one bulk packet's 128 events.
    const uint8_t head[] = { 0x90, 0x3C, 0x64, 0x3E, 0x50, 0x80, 0x3C, 0x00, 0xB3, 0x07, 0x64, 0xC2, 0x05, 0xD1, 0x40,
                             0xE0, 0x00, 0x40, 0xF2, 0x10, 0x20, 0xF3, 0x03, 0xF8, 0xF6 };
    memcpy(s, head, sizeof(head));
    n = sizeof(head);
    s[n++] = 0xF0;
    // ID 0x7D (non-commercial / test use): no product acts on it. A
    // counting payload from 0x00 addressed the 3-byte manufacturer ID
    // 00 01 02 - a real maker's - and a synth on MIDI OUT instead of the
    // loopback cable would have been sent 400 bytes in its name.
    for (i = 0; i < 400; i++) {
        s[n++] = (uint8_t)(i == 0 ? 0x7D : (i & 0x7F));
        if (i == 200) s[n++] = 0xF8;              // a clock inside the SysEx
    }
    s[n++] = 0xF7;
    {
        static const uint8_t tail[] = { 0xA0, 0x3C, 0x22 };
        memcpy(s + n, tail, sizeof(tail));
        n += sizeof(tail);
    }
    if (!Connect(&c, &in, &out, &srcs)) return 1;
    if (srcs == 0) { fprintf(stderr, "midi_test: no E-MU MIDI source - is the driver installed and a 0404 attached?\n"); return 1; }
    Wait(0.3);
    atomic_store(&g_rx_n, 0);                     // a first exchange can carry stray bytes in flight
    if (!SendAll(out, s, n)) { fprintf(stderr, "midi_test: no E-MU MIDI destination\n"); return 1; }
    // 31.25 kbit/s: 3125 bytes a second - n bytes in n / 3.1 ms, plus margin.
    for (i = 0; i < 40 && atomic_load(&g_rx_n) < n + 1; i++) Wait(0.1);
    got = atomic_load(&g_rx_n);
    {
        // The expected stream: what the wire carries - the sent one with
        // running status expanded, and the clock inside the SysEx ahead of
        // the up to two SysEx bytes the encoder was still holding (the
        // unit tests pin both against the spec).
        uint8_t want[700], pk[4], d[3];
        unsigned m = 0, k, j;
        UsbMidiEncoder e;
        UsbMidiEncoderInit(&e, 0);
        for (i = 0; i < n; i++) {
            if (!UsbMidiEncode(&e, s[i], pk)) continue;
            k = UsbMidiDecode(pk, d);
            for (j = 0; j < k; j++) want[m++] = d[j];
        }
        printf("sent %u bytes, received %u (expected %u)\n", n, got, m);
        if (got == m && memcmp(g_rx, want, m) == 0) { printf("loopback: identical\n"); return 0; }
        for (i = 0; i < m && i < got; i++) {
            if (g_rx[i] != want[i]) { printf("first difference at byte %u: got %02x, expected %02x\n", i, g_rx[i], want[i]); break; }
        }
        printf("loopback FAILED%s\n", got == 0 ? " - nothing came back: is a DIN cable from MIDI OUT to MIDI IN?" : "");
        return 1;
    }
}

int main(int argc, char** argv) {
    if (argc < 2) return CodecTests();
    if (!strcmp(argv[1], "--list"))     return List();
    if (!strcmp(argv[1], "--monitor"))  return Monitor(argc > 2 ? atof(argv[2]) : 10);
    if (!strcmp(argv[1], "--send"))     return SendTest();
    if (!strcmp(argv[1], "--loopback")) return Loopback();
    fprintf(stderr, "usage: midi_test [--list | --monitor [seconds] | --send | --loopback]\n");
    return 2;
}
