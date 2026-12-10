// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_descfmt.h - USB descriptor blobs -> readable text, one copy.
//
// The decoding lived in windows/tools/dumper/dump.c and printed straight
// to stdout, so the control panel could not use it and grew a second,
// far shallower dumper of its own (one line of raw hex per descriptor).
// Two decoders for one wire format is exactly what the "one rule, one
// copy" rule exists to prevent, so the decoding moved here and both call
// it. Being free of OS types, the Linux and macOS panels can use it too.
//
// Output goes through an EMIT CALLBACK rather than a FILE* or a buffer,
// because the callers want different sinks: the dumper writes stdout,
// the panel appends into a fixed buffer it later hands to notepad.
//
// NEWLINES: this module emits "\n" only. A caller that needs CRLF - the
// panel, whose output goes to a .txt for notepad - translates in its own
// emit callback. Keeping one convention here means the two callers'
// output can be diffed against each other.
//
// SCOPE: pure decoding of bytes the caller already has. Nothing here
// talks to a device. String descriptors, the LANGID table, the device
// qualifier and the extension-unit probe all need live control
// transfers, so they stay with the caller - which also keeps this safe
// to run while a DAW is streaming, since the descriptors come from the
// driver's cache.

#ifndef EMUSBK_DESCFMT_H
#define EMUSBK_DESCFMT_H

#ifdef __cplusplus
extern "C" {
#endif

// printf-style. `ctx` is the caller's sink.
typedef void (*EmuDescEmitFn)(void* ctx, const char* fmt, ...);

// A device-to-host control read, supplied by the caller so this file stays
// free of any transport. Returns bytes received, or <= 0 for a STALL or
// failure - a STALL is an ANSWER here (it means "no such thing"), not an
// error to report upwards. `io` is the caller's handle.
typedef int (*EmuDescReadFn)(void* io, unsigned char bmRequestType,
                             unsigned char bRequest, unsigned short wValue,
                             unsigned short wIndex,
                             unsigned char* out, unsigned short len);

// The 18-byte DEVICE descriptor, field by field. iManufacturer, iProduct
// and iSerialNumber are printed as the INDICES they are; resolving them
// to text needs a control transfer and belongs to the caller.
void EmuDescFormatDevice(EmuDescEmitFn emit, void* ctx,
                         const unsigned char* dd, unsigned long bytes);

// The whole CONFIGURATION blob: walks every descriptor and decodes
// interfaces, endpoints and the UAC class-specific ones (AC header,
// terminals, feature/mixer/extension units, AS general, format type),
// each followed by its raw bytes. An unknown type is hex-dumped rather
// than skipped, and a zero bLength stops the walk instead of looping.
void EmuDescFormatConfig(EmuDescEmitFn emit, void* ctx,
                         const unsigned char* cfg, unsigned long bytes);

// Everything that needs to ASK THE DEVICE, and therefore cannot run from
// the driver's descriptor cache: the LANGID table, every string index as
// raw bytes AND text, the optional descriptors (device qualifier, other
// speed, BOS), and a GET_CUR/MIN/MAX/RES sweep of every selector each
// extension unit advertises.
//
// Strings are printed as HEX FIRST, text second, deliberately: on
// 2026-09-20 two boxes' serial descriptors turned out to be erased - all
// 0xFF with an odd bLength - and an ASCII-clamped view rendered that as a
// row of '?' that told us nothing. See
// project-serial-string-erased-on-two-boxes.
//
// Every request here is device-to-host. Nothing is written. It is still
// live bus traffic, so a caller offering this from a UI should say so
// rather than running it where a cache read is expected.
void EmuDescFormatProbe(EmuDescEmitFn emit, void* ctx,
                        EmuDescReadFn read, void* io,
                        const unsigned char* dd,
                        const unsigned char* cfg, unsigned long cfg_bytes);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_DESCFMT_H
