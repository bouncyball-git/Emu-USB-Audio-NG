// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*
 * test-spdif-clock.c - read and watch the 0404's S/PDIF and clock units.
 *
 * Modes:
 *
 *   --snapshot            Read all EU 12/13/14/15 selector readbacks
 *                         once. Decodes EU 14 sel 0x01 as the detected
 *                         S/PDIF input rate.
 *
 *   --watch [SECS]        Poll EU 14 sel 0x01 (the detected input rate)
 *                         every 250 ms for SECS seconds (default 30) and
 *                         print a timestamped line each time it changes:
 *                         plug, unplug or re-rate a source and see it.
 *
 *   --getx EU SEL LEN     One GET_CUR with an explicit length. wLength is
 *                         part of the address on these boxes: the wrong
 *                         length STALLs as if the control did not exist.
 *
 *   --apply EU SEL VAL [--bytes B]
 *                         WRITES TO THE BOX: one SET_CUR, then reports
 *                         STALL or accepted, with a readback diff.
 *                         Example: --apply 13 0x02 1 (sync source
 *                         External). Use it only for a selector whose
 *                         meaning is known (docs/findings.md, *The
 *                         control surface*).
 *
 *   --reset               The driver's pipe-level reset, with snapshots.
 *
 * Reading the snapshot: only BYTE 0 of a one-byte selector is the
 * device's answer - asked for four bytes, the box pads a one-byte reply
 * with leftovers from its previous one. EU 14 sel 0x03 reads 01 in every
 * state: it is NOT a lock bit. Lock is derived (a detected rate that
 * matches EU 12 sel 0x03).
 *
 * There is deliberately no sweep mode: a tool that writes guessed values
 * to every selector is the class of thing that once erased two boxes'
 * serial strings.
 *
 * Build: build.ps1. 0404 by default; --pid picks another model.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "../../../engine/emusbk_engine.h"
#include "../../kernel/transport/emusbk_ioctl.h"

/* EU table for the 0404 - derived from descriptor's bmControls fields.
 * Each EU's selectors are 1..n_selectors. What they are (docs/findings.md):
 *
 *   EU 12 = clock rate. Sel 0x03 is the rate id 0..5; 0x02 the
 *           supported-rate mask (0x3F).
 *   EU 13 = clock source. Sel 0x02: 00 Internal, 01 External; sel 0x01
 *           mirrors it.
 *   EU 14 = digital I/O. Sel 0x01 and 0x02: detected input rate, uint32
 *           LE Hz; 0x03 reads 01 always; 0x05 output format (01 S/PDIF,
 *           03 AES).
 *   EU 15 = device options. Sel 0x03: soft limiter; 0x02 (pad) is not
 *           writable; 0x01 a constant 01.
 */
typedef struct {
    int eu;
    int n_selectors;
} EuInfo;

static const EuInfo g_eus[] = {
    { 12, 3 },
    { 13, 2 },
    { 14, 5 },
    { 15, 3 },
};
static const int g_n_eus = (int)(sizeof(g_eus) / sizeof(g_eus[0]));

/* Snapshot of every (EU, selector) GET_CUR readback at CN=0. */
typedef struct {
    uint8_t eu;
    uint8_t sel;
    int     stalled;
    uint8_t bytes[4];
    int     n_bytes;
} CellRead;

typedef struct {
    CellRead cells[32];
    int n_cells;
} Snapshot;

/* ----- Control transfer wrappers ----- */

static int get_cur(HANDLE h, uint8_t eu, uint8_t sel, uint8_t* out, int outlen) {
    EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.Setup.bmRequestType = 0xA1;                    /* class, D->H, iface */
    hdr.Setup.bRequest      = 0x81;                    /* GET_CUR */
    hdr.Setup.wValue        = (USHORT)((sel << 8) | 0);  /* CS<<8 | CN=0 */
    hdr.Setup.wIndex        = (USHORT)((eu  << 8) | 0);  /* entity<<8 | iface=0 */
    hdr.Setup.wLength       = (USHORT)outlen;
    hdr.TimeoutMs           = 1000;
    DWORD got = 0;
    if (!DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                         &hdr, sizeof(hdr), out, outlen, &got, NULL)) {
        return -1;
    }
    return (int)got;
}

static int set_cur(HANDLE h, uint8_t eu, uint8_t sel,
                   const uint8_t* payload, int payload_len) {
    UCHAR buf[sizeof(EMUSBK_CONTROL_TRANSFER_IN_HEADER) + 64];
    EMUSBK_CONTROL_TRANSFER_IN_HEADER* hdr =
        (EMUSBK_CONTROL_TRANSFER_IN_HEADER*)buf;
    if (payload_len < 0 || payload_len > 64) return -2;
    memset(buf, 0, sizeof(buf));
    hdr->Setup.bmRequestType = 0x21;                   /* class, H->D, iface */
    hdr->Setup.bRequest      = 0x01;                   /* SET_CUR */
    hdr->Setup.wValue        = (USHORT)((sel << 8) | 0);
    hdr->Setup.wIndex        = (USHORT)((eu  << 8) | 0);
    hdr->Setup.wLength       = (USHORT)payload_len;
    hdr->TimeoutMs           = 1000;
    if (payload_len > 0) memcpy(buf + sizeof(*hdr), payload, payload_len);
    DWORD got = 0;
    if (!DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                         buf, sizeof(*hdr) + payload_len,
                         NULL, 0, &got, NULL)) {
        return (int)GetLastError();
    }
    return 0;
}

/* ----- Snapshot ----- */

static void take_snapshot(HANDLE h, Snapshot* s) {
    s->n_cells = 0;
    for (int i = 0; i < g_n_eus; i++) {
        const EuInfo* eu = &g_eus[i];
        for (int sel = 1; sel <= eu->n_selectors; sel++) {
            CellRead* c = &s->cells[s->n_cells++];
            c->eu      = (uint8_t)eu->eu;
            c->sel     = (uint8_t)sel;
            c->stalled = 0;
            c->n_bytes = 0;
            uint8_t buf[4] = {0};
            int got = get_cur(h, c->eu, c->sel, buf, 4);
            if (got <= 0) {
                c->stalled = 1;
            } else {
                c->n_bytes = got > 4 ? 4 : got;
                memcpy(c->bytes, buf, c->n_bytes);
            }
        }
    }
}

static void format_cell(const CellRead* c, char* out) {
    if (c->stalled) { strcpy(out, "<stall>"); return; }
    int p = 0;
    for (int i = 0; i < c->n_bytes; i++) {
        p += sprintf(out + p, "%02X ", c->bytes[i]);
    }
    if (p > 0) out[p - 1] = 0;
}

static int cells_differ(const CellRead* a, const CellRead* b) {
    if (a->stalled != b->stalled) return 1;
    if (a->n_bytes != b->n_bytes) return 1;
    return memcmp(a->bytes, b->bytes, a->n_bytes) != 0;
}

static void print_snapshot(const Snapshot* s) {
    int last_eu = -1;
    for (int i = 0; i < s->n_cells; i++) {
        const CellRead* c = &s->cells[i];
        if (c->eu != last_eu) {
            if (last_eu != -1) printf("\n");
            printf("    EU %2u :", c->eu);
            last_eu = c->eu;
        }
        char buf[64];
        format_cell(c, buf);
        printf("  sel%u=[%s]", c->sel, buf);
    }
    printf("\n");
}

static int print_snapshot_diff(const Snapshot* a, const Snapshot* b) {
    int any = 0;
    for (int i = 0; i < a->n_cells; i++) {
        if (cells_differ(&a->cells[i], &b->cells[i])) {
            char ba[32], bb[32];
            format_cell(&a->cells[i], ba);
            format_cell(&b->cells[i], bb);
            printf("        EU %2u sel %u :  [%s]  =>  [%s]\n",
                   a->cells[i].eu, a->cells[i].sel, ba, bb);
            any = 1;
        }
    }
    return any;
}

/* ----- Open a device by PID (default 0404) -----
 *
 * The extension-unit map is per-model: the 0204 declares eight EU 14
 * selectors where the 0404 has five, so probing has to be able to target
 * either device. --pid 0x3F19 selects the 0204.
 */
static unsigned g_target_pid = 0x3F04;

/* --match SUBSTR picks one of several boxes of the same model: the first
 * whose instance id (it carries the USB serial) contains SUBSTR. */
static wchar_t g_match[128];

static int open_0404(HANDLE* out_h) {
    EmusbkDeviceInfo devs[16];
    int n = (int)(sizeof(devs)/sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) {
        fprintf(stderr, "EngineEnumerateDevices failed.\n");
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (devs[i].pid == g_target_pid &&
            (!g_match[0] || wcsstr(devs[i].instance_id, g_match))) {
            HANDLE h = CreateFileW(devs[i].interface_path,
                                   GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                   OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                   NULL);
            if (h == INVALID_HANDLE_VALUE) {
                fprintf(stderr, "CreateFile failed: %lu\n", GetLastError());
                return -1;
            }
            printf("Found PID 0x%04X %ls\n  on %ls\n\n", g_target_pid,
                   devs[i].instance_id, devs[i].interface_path);
            *out_h = h;
            return 0;
        }
    }
    fprintf(stderr, "No box with PID 0x%04X%s%ls bound to emusbk_usb.sys.\n",
            g_target_pid, g_match[0] ? " matching " : "", g_match);
    return -1;
}

/* ----- Mode: --snapshot ----- */

static int run_snapshot(HANDLE h) {
    printf("[Snapshot of all EU readbacks]\n\n");
    Snapshot s;
    take_snapshot(h, &s);
    print_snapshot(&s);

    /* Decode EU 14 sel 0x01 as the detected S/PDIF rate (uint32 LE Hz). */
    for (int i = 0; i < s.n_cells; i++) {
        if (s.cells[i].eu == 14 && s.cells[i].sel == 1 && !s.cells[i].stalled) {
            uint32_t hz = 0;
            memcpy(&hz, s.cells[i].bytes, sizeof(hz));
            printf("\nEU 14 sel 0x01 decoded: %u Hz  ", hz);
            if (hz == 0)
                printf("(no S/PDIF input signal detected)\n");
            else
                printf("(S/PDIF input present at %u Hz)\n", hz);
            break;
        }
    }
    return 0;
}

/* ----- Mode: --watch ----- */

static int run_watch(HANDLE h, int seconds) {
    printf("[Watch mode - polling EU 14 sel 0x01 every 250 ms for %d s]\n",
           seconds);
    printf("\n");
    printf("WHILE THIS RUNS:\n");
    printf("  - Plug, unplug or re-rate the S/PDIF source; each change\n");
    printf("    prints the newly detected rate (0 = no signal).\n");
    printf("  - The rate is detected whether or not the box is locked.\n");
    printf("    It is locked when this rate matches the box's own rate\n");
    printf("    (EU 12 sel 0x03) - the Ext LED shows it.\n");
    printf("\n");
    printf("  t=  0.00s  (watch starting...)\n");

    DWORD start = GetTickCount();
    DWORD end   = start + (DWORD)seconds * 1000U;
    uint32_t last_hz = 0xFFFFFFFFu;     /* sentinel: forces first print */

    while (GetTickCount() < end) {
        uint8_t buf[4] = {0};
        int got = get_cur(h, 14, 1, buf, 4);
        uint32_t hz = 0;
        if (got >= 4) memcpy(&hz, buf, 4);

        if (hz != last_hz) {
            DWORD elapsed = GetTickCount() - start;
            printf("  t=%6.2fs  EU14 sel0x01 = [%02X %02X %02X %02X]  =  %u Hz  %s\n",
                   elapsed / 1000.0,
                   buf[0], buf[1], buf[2], buf[3], hz,
                   hz ? "(signal present)" : "(no signal)");
            last_hz = hz;
        }
        Sleep(250);
    }

    printf("\n[Watch ended after %d s]\n", seconds);
    return 0;
}

/* ----- Mode: --apply ----- */

static int run_apply(HANDLE h, int eu, int sel, int val, int payload_size) {
    printf("[Apply mode - SET_CUR(EU %d, sel 0x%02X) val=0x%02X (%d bytes)]\n\n",
           eu, sel, val, payload_size);

    Snapshot before;
    take_snapshot(h, &before);
    printf("Before:\n");
    print_snapshot(&before);
    printf("\n");

    uint8_t payload[64] = {0};
    payload[0] = (uint8_t)val;

    int rc = set_cur(h, (uint8_t)eu, (uint8_t)sel, payload, payload_size);
    if (rc != 0) {
        printf("SET_CUR STALLED (err %d).\n", rc);
        printf("UI implication: this command is not selectable in the\n");
        printf("device's current state.\n");
        return 0;
    }
    printf("SET_CUR accepted by device.\n\n");
    Sleep(500);

    Snapshot after;
    take_snapshot(h, &after);
    printf("After:\n");
    print_snapshot(&after);
    printf("\nDiff:\n");
    if (!print_snapshot_diff(&before, &after))
        printf("    (no readback change)\n");

    printf("\nWatch the top-panel Int/Ext LEDs and report any change.\n");
    return 0;
}

/* ----- CLI ----- */

static int parse_num(const char* s) {
    return (int)strtol(s, NULL, 0);     /* base 0 - "0x" prefix → hex */
}

static void usage(const char* prog) {
    fprintf(stderr,
        "Usage:\n"
        "  %s --snapshot\n"
        "  %s --watch [SECS]                              (default 30 s)\n"
        "  %s --getx EU SEL LEN                           (one read, explicit length)\n"
        "  %s --apply EU SEL VAL [--bytes B]              (WRITES: e.g. 13 0x02 1)\n"
        "  %s --reset                                     (pipe-level reset)\n"
        "\n"
        "Any mode takes --pid P (default 0x3F04, the 0404) and --match SUBSTR\n"
        "(a piece of the box's serial, to pick one of two same-model boxes).\n"
        "--apply writes to the box: use it only for a selector whose meaning\n"
        "is known.\n",
        prog, prog, prog, prog, prog);
}

int main(int argc, char** argv) {
    if (argc < 2) { usage(argv[0]); return 2; }
    const char* mode = argv[1];

    int seconds = 30;
    int payload_size = 1;
    int apply_eu = 0, apply_sel = 0, apply_val = 0;

    /* --pid and --match are global: scan anywhere in argv before mode
     * dispatch. */
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--pid") && i + 1 < argc)
            g_target_pid = (unsigned)parse_num(argv[i + 1]);
        if (!strcmp(argv[i], "--match") && i + 1 < argc)
            swprintf(g_match, sizeof(g_match) / sizeof(g_match[0]), L"%hs",
                     argv[i + 1]);
    }

    if (!strcmp(mode, "--help") || !strcmp(mode, "-h")) {
        usage(argv[0]);
        return 0;
    } else if (!strcmp(mode, "--snapshot")) {
        /* no extra args */
    } else if (!strcmp(mode, "--watch")) {
        if (argc >= 3 && argv[2][0] != '-') seconds = atoi(argv[2]);
        if (seconds < 1) seconds = 30;
    } else if (!strcmp(mode, "--reset")) {
        /* no extra args */
    } else if (!strcmp(mode, "--getx")) {
        /* --getx EU SEL LEN : GET_CUR with an EXPLICIT length.
         * wLength is part of the address on these devices - the 0204's
         * headphone-source selector answers only a 2-byte read and STALLs
         * a 1-byte one, which is how we missed it for so long. */
        if (argc < 5) {
            fprintf(stderr, "--getx requires EU SEL LEN\n\n");
            usage(argv[0]);
            return 2;
        }
        apply_eu  = parse_num(argv[2]);
        apply_sel = parse_num(argv[3]);
        payload_size = parse_num(argv[4]);
    } else if (!strcmp(mode, "--apply")) {
        if (argc < 5) {
            fprintf(stderr, "--apply requires EU SEL VAL\n\n");
            usage(argv[0]);
            return 2;
        }
        apply_eu  = parse_num(argv[2]);
        apply_sel = parse_num(argv[3]);
        apply_val = parse_num(argv[4]);
        for (int i = 5; i < argc; i++) {
            if (!strcmp(argv[i], "--bytes") && i + 1 < argc)
                payload_size = parse_num(argv[++i]);
        }
    } else {
        fprintf(stderr, "Unknown mode: %s\n\n", mode);
        usage(argv[0]);
        return 2;
    }

    if (payload_size < 1 || payload_size > 64) {
        fprintf(stderr, "--bytes must be in 1..64\n");
        return 2;
    }

    HANDLE h = INVALID_HANDLE_VALUE;
    if (open_0404(&h) != 0) return 2;

    int rc = 0;
    if      (!strcmp(mode, "--snapshot")) rc = run_snapshot(h);
    else if (!strcmp(mode, "--watch"))    rc = run_watch(h, seconds);
    else if (!strcmp(mode, "--reset")) {
        DWORD got = 0;
        Snapshot before, after;
        BOOL ok;
        printf("[Reset mode - EMUSBK_IOCTL_RESET_DEVICE (the driver's pipe-level reset)]\n\n");
        take_snapshot(h, &before);
        printf("Before:\n");
        print_snapshot(&before);
        printf("\n");
        ok = DeviceIoControl(h, EMUSBK_IOCTL_RESET_DEVICE,
                             NULL, 0, NULL, 0, &got, NULL);
        if (ok) printf("RESET accepted by driver.\n\n");
        else    printf("RESET FAILED (err %lu).\n\n", GetLastError());
        Sleep(2000);
        take_snapshot(h, &after);
        printf("After:\n");
        print_snapshot(&after);
        printf("\n");
        rc = 0;
    }
    else if (!strcmp(mode, "--getx")) {
        uint8_t buf[64] = {0};
        int got = get_cur(h, (uint8_t)apply_eu, (uint8_t)apply_sel,
                          buf, payload_size);
        printf("GET_CUR(EU %d, sel 0x%02X, %d bytes) -> ",
               apply_eu, apply_sel, payload_size);
        if (got == 0) {
            printf("STALLED / no data\n");
        } else {
            for (int i = 0; i < got; i++) printf("%02X ", buf[i]);
            printf("\n");
        }
        rc = 0;
    }
    else if (!strcmp(mode, "--apply"))    rc = run_apply(h, apply_eu, apply_sel,
                                                       apply_val, payload_size);

    CloseHandle(h);
    return rc;
}
