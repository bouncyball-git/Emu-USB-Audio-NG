// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_identity_test.c - pins the rule in emusbk_identity.h.
//
// Worth a test of its own because the case that matters most cannot be
// produced with the hardware this project owns: rule 3 needs TWO boxes of
// one model with no readable serial, and there is one of each model here.
// A table test is the only way that path is ever exercised.
//
// Run: part of `meson test` in linux/. Exits non-zero on any failure.

#include <stdio.h>
#include <wchar.h>

#include "emusbk_identity.h"

static int fails;

static void expect_int(const char* what, int got, int want) {
    if (got != want) { printf("  FAIL %-44s got %d want %d\n", what, got, want); fails++; }
    else             { printf("  ok   %-44s %d\n", what, got); }
}

static void expect_id(const char* what, unsigned pid, const wchar_t* serial,
                      const wchar_t* fallback, int unique, const wchar_t* want) {
    wchar_t got[160];
    EmuIdentityCompose(pid, serial, fallback, unique, got, 160);
    if (wcscmp(got, want) != 0) {
        printf("  FAIL %-44s got [%ls] want [%ls]\n", what, got, want);
        fails++;
    } else {
        printf("  ok   %-44s %ls\n", what, got);
    }
}

int main(void) {
    // The real devnode of the one box whose serial still reads, and of one
    // whose does not - both copied from this hardware on 2026-09-20.
    const wchar_t* win_serial = L"USB\\VID_041E&PID_3F04\\E-MU-9B-3F04-07D90410-07657-STATION_1";
    const wchar_t* win_port   = L"USB\\VID_041E&PID_3F19\\5&dc4a972&0&3";
    wchar_t erased[68];
    int i;

    // What the Tracker Pre actually returns: 67 characters of 0xFFFF.
    for (i = 0; i < 67; i++) erased[i] = (wchar_t)0xFFFF;
    erased[67] = L'\0';

    printf("a serial we can key on?\n");
    expect_int("the 0404's real serial",
               EmuIdentitySerialUsable(L"E-MU-9B-3F04-07D90410-07657-STATION 1"), 1);
    expect_int("empty",                 EmuIdentitySerialUsable(L""), 0);
    expect_int("NULL",                  EmuIdentitySerialUsable(NULL), 0);
    expect_int("the Tracker Pre's 67 x 0xFFFF",
               EmuIdentitySerialUsable(erased), 0);
    expect_int("one repeated character", EmuIdentitySerialUsable(L"xxxx"), 0);
    expect_int("too short",             EmuIdentitySerialUsable(L"ab"), 0);

    printf("\ndid Windows generate that last segment?\n");
    expect_int("serial-bearing devnode", EmuIdentityWinSegmentIsGenerated(win_serial), 0);
    expect_int("hub&port devnode",       EmuIdentityWinSegmentIsGenerated(win_port), 1);

    printf("\nthe rule:\n");
    // 1a - the OS id already carries the serial, so it is returned
    // unchanged and such a box orphans NOTHING when this rule lands.
    expect_id("win, serial, alone", 0x3F04,
              L"E-MU-9B-3F04-07D90410-07657-STATION_1", win_serial, 1, win_serial);
    expect_id("win, serial, two of the model", 0x3F04,
              L"E-MU-9B-3F04-07D90410-07657-STATION_1", win_serial, 0, win_serial);

    // 1b - a serial the OS id does not carry (Linux).
    expect_id("linux, serial, alone", 0x3F04,
              L"E-MU-9B-3F04-07D90410-07657-STATION 1", L"usb:1-1:041e:3f04", 1,
              L"emu~serial~E-MU-9B-3F04-07D90410-07657-STATION 1");

    // 2 - no serial, the only box of its model: follows the box to any port.
    expect_id("no serial, alone (win)",   0x3F19, L"",     win_port, 1, L"emu~model~3F19");
    expect_id("no serial, alone (linux)", 0x3F0A, erased, L"usb:1-4:041e:3f0a", 1,
              L"emu~model~3F0A");

    // 3 - no serial and two of the model: the port is all there is.
    expect_id("no serial, two of the model (win)",   0x3F19, L"", win_port, 0, win_port);
    expect_id("no serial, two of the model (linux)", 0x3F0A, erased,
              L"usb:1-4:041e:3f0a", 0, L"usb:1-4:041e:3f0a");

    // ...and under rule 3 they must not collapse onto one identity.
    {
        wchar_t a[160], b[160];
        EmuIdentityCompose(0x3F19, L"", L"USB\\VID_041E&PID_3F19\\5&h&0&3", 0, a, 160);
        EmuIdentityCompose(0x3F19, L"", L"USB\\VID_041E&PID_3F19\\5&h&0&4", 0, b, 160);
        expect_int("two same-model boxes stay distinct", wcscmp(a, b) != 0, 1);
    }

    // ---- the inverse: which model does an identity string name? --------
    // Every form the composer can emit is fed back in. This is what the
    // 2026-09-20 regression needed and did not have: the 0204 and the
    // Tracker Pre stopped containing "PID_", the substring tests all over
    // the tree silently answered "not a 0404", and both boxes were handed
    // the 0404's capabilities.
    printf("\nthe inverse - which model is this?\n");
    expect_int("win devnode, serial",  (int)EmuIdentityPid(win_serial),        0x3F04);
    expect_int("win devnode, port",    (int)EmuIdentityPid(win_port),          0x3F19);
    expect_int("emu~model~3F19",       (int)EmuIdentityPid(L"emu~model~3F19"), 0x3F19);
    expect_int("emu~model~3f0a lower", (int)EmuIdentityPid(L"emu~model~3f0a"), 0x3F0A);
    expect_int("linux port id",        (int)EmuIdentityPid(L"usb:1-4:041e:3f0a"), 0x3F0A);

    // A SERIAL NAMES NO MODEL. "E-MU-9B-3F04-..." contains "3F04" and a
    // looser parser would happily return it - from a string that would
    // read the same on a relabelled box. 0 means "ask EmusbkDeviceInfo.pid".
    expect_int("emu~serial~ says nothing",
               (int)EmuIdentityPid(L"emu~serial~E-MU-9B-3F04-07D90410-07657-STATION 1"), 0);
    expect_int("empty",  (int)EmuIdentityPid(L""),   0);
    expect_int("null",   (int)EmuIdentityPid(NULL),  0);
    expect_int("truncated hex", (int)EmuIdentityPid(L"emu~model~3F1"), 0);
    expect_int("not hex",       (int)EmuIdentityPid(L"emu~model~ZZZZ"), 0);

    // Round trip: compose, then read the model back out. The two rules
    // that encode a PID must agree with the one that decodes it.
    {
        wchar_t id[160];
        EmuIdentityCompose(0x3F19, L"", L"USB\\VID_041E&PID_3F19\\5&h&0&3", 1, id, 160);
        expect_int("round trip, rule 2",  (int)EmuIdentityPid(id), 0x3F19);
        EmuIdentityCompose(0x3F04, L"E-MU-9B-3F04-07D90410-07657-STATION_1",
                           win_serial, 1, id, 160);
        expect_int("round trip, rule 1a", (int)EmuIdentityPid(id), 0x3F04);
    }

    printf("\n%s\n", fails ? "IDENTITY RULE BROKEN" : "identity rule holds");
    return fails != 0;
}
