// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// desc_dump.c - "Dump descriptor" and "Dump descriptor + probe..." for the
// control app (XPC dump_desc): the Windows panel's report (emusbk_panel_
// devtab.c, DumpDescriptorToNotepad), its words and its order, decoded by the
// one shared decoder (engine/emusbk_descfmt.c).
//
// The daemon holds the box, so the report is made here: a second transport
// handle on it (the firmware read's way - the IOKit transport shares one
// device between handles), the descriptors read with standard GET_DESCRIPTOR
// requests and, for the probe, the shared decoder's own device-to-host reads.
// Nothing is written to the box. Runs off the main queue: a probe is live bus
// traffic and takes a moment.

#include "desc_dump.h"
#include "../../engine/emusbk_os.h"
#include "../../engine/emusbk_transport.h"
#include "../../engine/emusbk_descfmt.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char*  buf;
    size_t cap, pos;
} Out;

static void Add(Out* o, const char* fmt, ...) {
    va_list ap;
    int n;
    if (!o->buf || o->pos + 1 >= o->cap) return;
    va_start(ap, fmt);
    n = vsnprintf(o->buf + o->pos, o->cap - o->pos, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    o->pos += (size_t)n < o->cap - o->pos ? (size_t)n : o->cap - o->pos - 1;
}

static void Emit(void* ctx, const char* fmt, ...) {
    Out* o = (Out*)ctx;
    va_list ap;
    int n;
    if (!o->buf || o->pos + 1 >= o->cap) return;
    va_start(ap, fmt);
    n = vsnprintf(o->buf + o->pos, o->cap - o->pos, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    o->pos += (size_t)n < o->cap - o->pos ? (size_t)n : o->cap - o->pos - 1;
}

// The decoder's device-to-host read: a control transfer on our handle. A
// STALL is an answer ("no such thing"), so any failure is just <= 0.
static int Read(void* io, unsigned char type, unsigned char req, unsigned short value,
                unsigned short index, unsigned char* out, unsigned short len) {
    EmuSetupPacket s;
    unsigned got = 0;
    s.bmRequestType = type;
    s.bRequest = req;
    s.wValue = value;
    s.wIndex = index;
    s.wLength = len;
    if (EmuTransportControl((EmuTransport*)io, &s, out, 1000, &got) != EMU_TR_OK) return -1;
    return (int)got;
}

char* HubdDescDump(const wchar_t* path, const char* family, int probe) {
    EmuTransport* t;
    unsigned char dd[18], head[9];
    unsigned char* cfg = NULL;
    int cfg_bytes = 0, i;
    Out o;

    t = EmuTransportOpen(path, NULL);
    if (!t) return NULL;
    memset(dd, 0, sizeof(dd));
    if (Read(t, 0x80, 6, 0x0100, 0, dd, sizeof(dd)) < (int)sizeof(dd)) {   // GET_DESCRIPTOR(DEVICE)
        EmuTransportClose(t);
        return NULL;
    }
    // The configuration: its 9-byte header says the whole length.
    if (Read(t, 0x80, 6, 0x0200, 0, head, sizeof(head)) == (int)sizeof(head)) {
        const int total = head[2] | (head[3] << 8);
        if (total >= 9 && total <= 65535 && (cfg = (unsigned char*)calloc(1, (size_t)total)) != NULL)
            cfg_bytes = Read(t, 0x80, 6, 0x0200, 0, cfg, (unsigned short)total);
        if (cfg_bytes < 0) cfg_bytes = 0;
    }

    // ~35 bytes of text per descriptor byte decoded (the 0404's 1824 bytes
    // make ~63 KB); the probe adds the strings and every unit's controls.
    o.cap = 64 * 1024 + (size_t)cfg_bytes * 64 + (probe ? 256 * 1024 : 0);
    o.buf = (char*)calloc(1, o.cap);
    o.pos = 0;
    if (!o.buf) { EmuTransportClose(t); free(cfg); return NULL; }

    Add(&o, "emusbk USB Descriptor Dump\n"
            "==========================\n\n"
            "Device: %s\n"
            "Path:   %ls\n\n", family && family[0] ? family : "(unknown)", path);
    Add(&o, "Device Descriptor (%u bytes)\n"
            "----------------------------\n", (unsigned)sizeof(dd));
    EmuDescFormatDevice(Emit, &o, dd, (unsigned long)sizeof(dd));
    Add(&o, "\n  Raw bytes:\n    ");
    for (i = 0; i < (int)sizeof(dd); i++)
        Add(&o, "%02X%s", dd[i], ((i % 16) == 15 || i == (int)sizeof(dd) - 1) ? "\n    " : " ");
    Add(&o, "\n");
    if (cfg_bytes > 0) {
        Add(&o, "Configuration Descriptor (%d bytes total)\n"
                "----------------------------------------\n", cfg_bytes);
        EmuDescFormatConfig(Emit, &o, cfg, (unsigned long)cfg_bytes);
        Add(&o, "\n");
    } else {
        Add(&o, "Configuration descriptor unavailable.\n\n");
    }
    if (probe) {
        Add(&o, "\n=======================================================\n"
                " LIVE PROBE - the sections below were read from the device\n"
                "=======================================================\n");
        EmuDescFormatProbe(Emit, &o, Read, t, dd, cfg, (unsigned long)cfg_bytes);
    }
    EmuTransportClose(t);
    free(cfg);
    return o.buf;
}
