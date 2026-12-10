// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_identity.h - what makes a box THE SAME BOX across replugs.
//
// Routing cells (hw_<hash>) and per-device settings hang off
// EmusbkDeviceInfo::instance_id, so whatever this composes decides whether
// a box keeps its configuration when it moves. One copy, because the rule
// must not drift between the three platforms - not because the resulting
// STRINGS match across them (they do not, and need not: the settings
// stores are per-OS).
//
// THE RULE, in order:
//
//   1. A VALID SERIAL -> use it. Unchanged from what Windows has always
//      done, so a box with a readable serial keeps the exact identity it
//      has today and orphans nothing.
//
//   2. No valid serial, and it is the ONLY connected box of its model ->
//      key on the model. Its settings then follow it to any port, which
//      is the whole point: without this such a box takes a new identity
//      every time it moves, and silently loses its routing.
//
//   3. No valid serial and TWO OR MORE of that model -> fall back to the
//      port-based id the OS gives us. Two identical boxes with no serial
//      are genuinely indistinguishable; sharing one identity would let
//      them overwrite each other's settings, which is worse than being
//      port-bound.
//
// WHY THIS IS NEEDED (measured 2026-09-20, both OSes, same hardware):
// the 0204's serial string descriptor reads back empty and the Tracker
// Pre's reads back 67 characters of 0xFFFF - erased. Windows rejects both
// and names the devnode <hub>&<port>; Linux drops ID_SERIAL_SHORT and udev
// falls back to ID_PATH. Either way the identity became the USB PORT, so
// every port change orphaned that box's settings and routing. Only the
// 0404 still has its serial. See
// project-serial-string-erased-on-two-boxes.
//
// RULE 2's ONE SHARP EDGE, stated because it will surprise someone:
// plugging in a SECOND box of a model that was using a model identity
// pushes both to rule 3, so the first one's identity changes and its
// settings orphan at that moment. That is the price of not letting two
// boxes silently share one configuration. It cannot happen to a box whose
// serial is readable.

#ifndef EMUSBK_IDENTITY_H
#define EMUSBK_IDENTITY_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Is this string usable as a per-unit identity?
//
// Rejects empty, and anything with a character outside printable ASCII -
// which is exactly how both operating systems judge it, and what catches
// the Tracker Pre's 0xFFFF fill. Also rejects a string that is all the
// same character, because an erased field that happens to land inside
// ASCII (0x20 spaces, '?' fill) is not an identity either.
static __inline int EmuIdentitySerialUsable(const wchar_t* s) {
    size_t n = 0;
    wchar_t first;
    int varied = 0;
    if (!s || !s[0]) return 0;
    first = s[0];
    for (; s[n]; n++) {
        if (s[n] < 0x20 || s[n] > 0x7E) return 0;
        if (s[n] != first) varied = 1;
    }
    return (n >= 4) && varied;
}

// Windows hands us the PARENT devnode id, whose last segment is either the
// device's serial or an id Windows generated from the hub and port. The
// generated form always contains '&' (it is the separator Windows builds
// it from) and a USB serial containing '&' would have been rejected by
// Windows before it ever reached us - so "the last segment contains '&'"
// means "no usable serial", with no device I/O to find out.
static __inline int EmuIdentityWinSegmentIsGenerated(const wchar_t* devnode_id) {
    const wchar_t* seg = devnode_id;
    const wchar_t* p;
    if (!devnode_id) return 1;
    for (p = devnode_id; *p; p++) {
        if (*p == L'\\') seg = p + 1;
    }
    for (p = seg; *p; p++) {
        if (*p == L'&') return 1;
    }
    return seg[0] == L'\0';
}

// Compose the identity.
//
//   pid        the model, which is what rule 2 keys on
//   serial     the device's serial, or NULL/"" when it has none we can use
//   fallback   the OS's own port-bearing id, used by rules 1 and 3
//   unique     non-zero if no OTHER connected box shares this pid
//
// On a serial, whether the OS id ALREADY CARRIES IT decides the form:
//
//   Windows' parent devnode is literally "USB\VID_041E&PID_xxxx\<serial>",
//   so `fallback` is reused byte for byte and a box with a readable serial
//   keeps exactly the identity it had before this rule existed - its
//   settings and routing survive the change untouched.
//
//   Linux's id is "usb:<bus>-<port>:<vid>:<pid>" and never contains the
//   serial, so reusing it would leave a perfectly identifiable box bound
//   to its port - the very bug this file exists to fix. There we compose
//   an explicit serial form instead.
//
// The two platforms therefore spell the same box differently. That is
// fine: the settings stores are per-OS (registry vs settings.ini) and
// nothing carries keys between them.
static __inline int EmuIdentityContains(const wchar_t* hay, const wchar_t* needle) {
    size_t i, j;
    if (!hay || !needle || !needle[0]) return 0;
    for (i = 0; hay[i]; i++) {
        for (j = 0; needle[j] && hay[i + j] == needle[j]; j++) { }
        if (!needle[j]) return 1;
    }
    return 0;
}

static __inline void EmuIdentityCompose(unsigned pid,
                                        const wchar_t* serial,
                                        const wchar_t* fallback,
                                        int unique,
                                        wchar_t* out, size_t out_chars) {
    size_t i;
    const int has_serial = EmuIdentitySerialUsable(serial);
    if (!out || out_chars == 0) return;
    out[0] = L'\0';

    // Rule 1a (Windows): the OS id already encodes the serial - keep it.
    // Rule 3: two of a model and nothing to tell them apart - the port id
    // is all there is.
    if ((has_serial && EmuIdentityContains(fallback, serial)) ||
        (!has_serial && !unique)) {
        for (i = 0; fallback && fallback[i] && i + 1 < out_chars; i++) out[i] = fallback[i];
        out[i] = L'\0';
        return;
    }

    // Rule 1b (Linux): a serial the OS id does not carry.
    if (has_serial) {
        const wchar_t pfx[] = L"emu~serial~";
        size_t k = 0;
        for (i = 0; pfx[i] && k + 1 < out_chars; i++) out[k++] = pfx[i];
        for (i = 0; serial[i] && k + 1 < out_chars; i++) out[k++] = serial[i];
        out[k] = L'\0';
        return;
    }

    // Rule 2. The '~' marks a synthesised identity, so it can never collide
    // with a real devnode or serial, and it is obvious in the registry and
    // in the settings file which boxes are running without one.
    {
        static const wchar_t hex[] = L"0123456789ABCDEF";
        const wchar_t pfx[] = L"emu~model~";
        size_t k = 0;
        for (i = 0; pfx[i] && k + 1 < out_chars; i++) out[k++] = pfx[i];
        if (k + 5 < out_chars) {
            out[k++] = hex[(pid >> 12) & 0xF];
            out[k++] = hex[(pid >>  8) & 0xF];
            out[k++] = hex[(pid >>  4) & 0xF];
            out[k++] = hex[ pid        & 0xF];
        }
        out[k] = L'\0';
    }
}

// THE INVERSE: which model an identity string names, or 0 when the string
// alone cannot say. Kept beside the composer above so the two cannot drift.
//
// WHY THIS EXISTS. Before the fallback rule, every identity was a Windows
// devnode and carried "PID_xxxx", so code all over the tree asked "is this
// a 0404?" by looking for that substring. Two of those strings no longer
// contain it, and a substring test on them silently answered NO - which is
// how the 0204 and the Tracker Pre came to be offered the 0404's clock
// options (2026-09-20). Anything asking what model a box is must go
// through here.
//
// The forms, and what each can answer:
//
//   USB\VID_041E&PID_3F19\...   the Windows devnode (rule 1a) and the
//   usb:3-5:041e:3f19           Windows port-path fallback (rule 3)  -> yes
//   emu~model~3F19              rule 2                               -> yes
//   emu~serial~E-MU-9B-3F04-... rule 1b                              -> NO
//
// The last one is not a gap to be patched: a serial genuinely does not
// name a model, and the 0404's Linux identity is exactly that form. So a
// 0 here means "ask something that knows" - `EmusbkDeviceInfo.pid`, which
// enumeration fills from the interface path and which every device list in
// this tree carries. PREFER THAT FIELD WHEREVER IT IS IN REACH; this
// function is for the case where only the string survived (a remembered
// device that is not plugged in, a settings key, a routing row).
static __inline unsigned EmuIdentityPid(const wchar_t* instance_id) {
    const wchar_t* q;
    unsigned pid = 0;
    int n;
    if (!instance_id) return 0;

    // "emu~model~XXXX" - the four hex digits after the last '~'.
    if (EmuIdentityContains(instance_id, L"emu~model~")) {
        const wchar_t* last = 0;
        for (q = instance_id; *q; q++) if (*q == L'~') last = q;
        if (!last) return 0;
        q = last + 1;
        for (n = 0; n < 4 && q[n]; n++) {
            const wchar_t c = q[n];
            unsigned d;
            if      (c >= L'0' && c <= L'9') d = (unsigned)(c - L'0');
            else if (c >= L'a' && c <= L'f') d = (unsigned)(c - L'a') + 10u;
            else if (c >= L'A' && c <= L'F') d = (unsigned)(c - L'A') + 10u;
            else return 0;
            pid = (pid << 4) | d;
        }
        return (n == 4) ? pid : 0;
    }

    // A serial names no model. Say so rather than guessing from digits
    // that happen to appear inside it ("E-MU-9B-3F04-..." is a trap).
    if (EmuIdentityContains(instance_id, L"emu~serial~")) return 0;

    // "PID_xxxx", case-insensitive: the Windows devnode and its port-path
    // fallback.
    for (q = instance_id; *q; q++) {
        if ((q[0] == L'P' || q[0] == L'p') &&
            (q[1] == L'I' || q[1] == L'i') &&
            (q[2] == L'D' || q[2] == L'd') &&
             q[3] == L'_') {
            q += 4;
            for (n = 0; n < 4 && q[n]; n++) {
                const wchar_t c = q[n];
                unsigned d;
                if      (c >= L'0' && c <= L'9') d = (unsigned)(c - L'0');
                else if (c >= L'a' && c <= L'f') d = (unsigned)(c - L'a') + 10u;
                else if (c >= L'A' && c <= L'F') d = (unsigned)(c - L'A') + 10u;
                else return 0;
                pid = (pid << 4) | d;
            }
            return (n == 4) ? pid : 0;
        }
    }

    // Linux's port id, "usb:<bus>-<port>:<vid>:<pid>" - the last colon
    // field. Only accepted when the string starts with "usb:", so a
    // devnode that happens to contain colons cannot land here.
    if (instance_id[0] == L'u' && instance_id[1] == L's' &&
        instance_id[2] == L'b' && instance_id[3] == L':') {
        const wchar_t* last = 0;
        for (q = instance_id; *q; q++) if (*q == L':') last = q;
        if (!last) return 0;
        q = last + 1;
        for (n = 0; n < 4 && q[n]; n++) {
            const wchar_t c = q[n];
            unsigned d;
            if      (c >= L'0' && c <= L'9') d = (unsigned)(c - L'0');
            else if (c >= L'a' && c <= L'f') d = (unsigned)(c - L'a') + 10u;
            else if (c >= L'A' && c <= L'F') d = (unsigned)(c - L'A') + 10u;
            else return 0;
            pid = (pid << 4) | d;
        }
        return (n == 4 && q[4] == L'\0') ? pid : 0;
    }

    return 0;
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_IDENTITY_H
