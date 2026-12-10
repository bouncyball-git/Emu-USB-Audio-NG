// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_status_block.h — the hub's status, published into shared
// memory for a process that does not host the hub.
//
// Why: the hub is moving out of the panel into a background process
// (docs/windows-hubd-plan.md). EmusbkHubGetStatus answers for the process
// that calls it, so a panel that does not host the hub gets nothing from
// it. Wherever the hub runs, it therefore also publishes the same status
// here, once per supervisor pass, and a panel that finds the hub in
// another process reads it back.
//
// THE SAME STATUS, NOT A SIMILAR ONE: the block and the two calls are
// filled by the same two functions (HubComposeStatus, HubComposeRecStatus
// in the hub), so what a reader finds here is exactly what
// EmusbkHubGetStatus / EmusbkHubRecGetStatus return in the hosting
// process at the moment of the publish.
//
// LAYOUT: a fixed header, then the two structs at the offsets and sizes
// the header names. Both structs are struct_size-versioned and
// append-only, and a reader copies min(its size, the block's) — the rule
// GetStatus applies. The offsets are what let the recorder's struct sit
// after a status struct that has since grown.
//
// CONCURRENCY: one writer (the hub's supervisor thread), any number of
// readers, no lock. `seq` is a seqlock, odd while the writer is inside the
// copy — the pattern the rings' commit stamp uses (ring_wseq). A reader
// copies, re-reads `seq`, and keeps the copy only if it was even and did
// not move.
//
// `seq` ONLY EVER INCREASES, across hub restarts too. A reader holding the
// section keeps it alive past the hub that made it, so the next hub can
// open the SAME section; if that hub zeroed `seq`, a reader that began a
// copy under the old hub could see the same even number again and keep a
// torn copy. The next hub continues from the value it finds.
//
// LIVENESS: `publish_tick_ms` is the system tick at the last publish
// (GetTickCount64, one clock for every process on the machine) and
// `heartbeat` counts publishes. A claim held with a frozen tick is a hung
// hub; no section at all is no hub. A supervisor pass is 500 ms apart but
// one pass can legitimately take seconds (opening a device, closing a
// recording), so a reader calls it hung only past
// EMUSBK_HUB_STATUS_STALE_MS.
//
// Windows only for now: the hub publishes the block only on Windows. On
// Linux the same status already crosses to the app over D-Bus
// (org.emusbk.Hub1).

#ifndef EMUSBK_HUB_STATUS_BLOCK_H
#define EMUSBK_HUB_STATUS_BLOCK_H

#include "emusbk_hub.h"

#include <stddef.h>   // offsetof: EmusbkHubStatusSanitize
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Narrow: EmuShmCreate / EmuShmOpen take narrow names.
// _v1: a layout change that moves the header renames the section, the way
// the strip block's name moves (hub/emusbk_strips.h).
#define EMUSBK_HUB_STATUS_MAP_NAME   "Local\\emusbk_hub_status_v1"
#define EMUSBK_HUB_STATUS_MAGIC      0x42534855L          // "UHSB"
// Fixed, and generous: the status struct is ~13 KB today. The hub checks
// at compile time that header + both structs fit.
#define EMUSBK_HUB_STATUS_MAP_BYTES  (64u * 1024u)
#define EMUSBK_HUB_STATUS_STALE_MS   5000u

typedef struct EmusbkHubStatusBlock {
    volatile LONG seq;             // seqlock: odd while the hub writes
    LONG          magic;           // EMUSBK_HUB_STATUS_MAGIC once published
    LONG          block_bytes;     // EMUSBK_HUB_STATUS_MAP_BYTES of the writer
    LONG          publisher_pid;   // the process hosting the hub
    LONG          heartbeat;       // publishes since that hub started, from 1
    LONG          status_offset;   // EmusbkHubStatus, from the block start
    LONG          status_size;
    LONG          rec_offset;      // EmusbkHubRecStatus; rec_size 0 = not
    LONG          rec_size;        //   published yet
    LONG          reserved[3];
    ULONGLONG     publish_tick_ms; // EmuTickMs() at the last publish
} EmusbkHubStatusBlock;

// What a read learned about the block itself.
typedef struct EmusbkHubStatusBlockInfo {
    unsigned           publisher_pid;
    LONG               heartbeat;
    unsigned long long age_ms;     // since the last publish
    int                rec_ok;     // *rec was filled
} EmusbkHubStatusBlockInfo;

// A span inside the block that a reader may copy. The header is shared
// memory, so every offset is checked before it is used. 64-bit sum: two
// LONGs near their top would wrap a 32-bit unsigned long.
EMU_INLINE int EmusbkHubStatusSpanOk(LONG off, LONG size) {
    return off  >= (LONG)sizeof(EmusbkHubStatusBlock) &&
           size >= (LONG)sizeof(unsigned int) &&
           (unsigned long long)off + (unsigned long long)size <=
               (unsigned long long)EMUSBK_HUB_STATUS_MAP_BYTES;
}

// A COPY SAFE TO LOOP OVER AND PRINT (audit 2 H3). The block is checked
// for shape (magic, size, spans), but its CONTENT was trusted: the row
// counts drove the panel's loops as they came, and the names were printed
// and compared with no terminator inside the field. Only a bug in our own
// hubd, or a mismatched build, writes a bad one - but this is where it is
// read, so this is where it is made harmless. Each count is clamped to its
// array, and to the rows the caller's struct holds (`have` bytes, the copy
// GetStatus/Read made); each string gets a terminator in its last element.
// Only fields the caller's struct contains are touched.
EMU_INLINE void EmusbkHubStatusSanitize(EmusbkHubStatus* st, unsigned int have) {
#define EMU_HSB_HAS(f)   (have >= (unsigned int)(offsetof(EmusbkHubStatus, f) + sizeof(st->f)))
#define EMU_HSB_TERM(s)  ((s)[sizeof(s) / sizeof((s)[0]) - 1] = 0)
#define EMU_HSB_COUNT(n, arr)                                                          \
    do {                                                                               \
        if (EMU_HSB_HAS(n)) {                                                          \
            unsigned int cap_ = (unsigned int)(sizeof(st->arr) / sizeof(st->arr[0]));  \
            const unsigned int at_ = (unsigned int)offsetof(EmusbkHubStatus, arr);     \
            const unsigned int fit_ = have > at_                                       \
                ? (unsigned int)((have - at_) / sizeof(st->arr[0])) : 0u;              \
            if (fit_ < cap_) cap_ = fit_;                                              \
            if (st->n < 0) st->n = 0;                                                  \
            if ((unsigned int)st->n > cap_) st->n = (int)cap_;                         \
        }                                                                              \
    } while (0)
    int i;
    if (EMU_HSB_HAS(dest_name))                EMU_HSB_TERM(st->dest_name);
    if (EMU_HSB_HAS(dest_hw_key))              EMU_HSB_TERM(st->dest_hw_key);
    if (EMU_HSB_HAS(dest_all_names))           EMU_HSB_TERM(st->dest_all_names);
    if (EMU_HSB_HAS(dest_all_keys))            EMU_HSB_TERM(st->dest_all_keys);
    if (EMU_HSB_HAS(vin_names))                EMU_HSB_TERM(st->vin_names);
    if (EMU_HSB_HAS(bus_rate_from_hw_key))     EMU_HSB_TERM(st->bus_rate_from_hw_key);
    if (EMU_HSB_HAS(bus_rate_conflict_hw_key)) EMU_HSB_TERM(st->bus_rate_conflict_hw_key);
    if (EMU_HSB_HAS(duplex_keys))              EMU_HSB_TERM(st->duplex_keys);
    EMU_HSB_COUNT(n_dest_info, dest_info);
    if (EMU_HSB_HAS(n_dest_info)) for (i = 0; i < st->n_dest_info; i++) EMU_HSB_TERM(st->dest_info[i].name);
    EMU_HSB_COUNT(n_mem_info, mem_info);
    if (EMU_HSB_HAS(n_mem_info))  for (i = 0; i < st->n_mem_info;  i++) EMU_HSB_TERM(st->mem_info[i].name);
    EMU_HSB_COUNT(n_vin_info, vin_info);
    if (EMU_HSB_HAS(n_vin_info))  for (i = 0; i < st->n_vin_info;  i++) EMU_HSB_TERM(st->vin_info[i].name);
    EMU_HSB_COUNT(n_mesh, mesh);
    if (EMU_HSB_HAS(n_mesh)) {
        for (i = 0; i < st->n_mesh; i++) {
            EMU_HSB_TERM(st->mesh[i].src);
            EMU_HSB_TERM(st->mesh[i].dst);
        }
    }
    EMU_HSB_COUNT(n_net_info, net_info);
    if (EMU_HSB_HAS(n_net_info))  for (i = 0; i < st->n_net_info;  i++) EMU_HSB_TERM(st->net_info[i].col);
#undef EMU_HSB_COUNT
#undef EMU_HSB_TERM
#undef EMU_HSB_HAS
}

// Read the published status.
//
// Returns 1 when *st holds a consistent copy (and *rec too, when rec is
// non-NULL and info->rec_ok says so). Returns 0 when no hub publishes, the
// block is from an incompatible build or not yet published, or the writer
// was mid-copy on every attempt — and then *st and *rec are UNSPECIFIED:
// read into scratch and keep the result only on 1.
//
// The caller sets struct_size on both, as for EmusbkHubGetStatus; the copy
// is min(that, what the block holds), and struct_size comes back as the
// caller set it. Opens and closes the section every call, so a reader
// never holds a hub's section alive after that hub has gone.
EMU_INLINE int EmusbkHubStatusBlockRead(EmusbkHubStatus* st,
                                        EmusbkHubRecStatus* rec,
                                        EmusbkHubStatusBlockInfo* info) {
    EmuShm m;
    const EmusbkHubStatusBlock* b;
    unsigned int st_caller, rec_caller;
    int attempt, ok = 0;

    if (!st || st->struct_size < sizeof(unsigned int)) return 0;
    st_caller  = st->struct_size;
    rec_caller = rec ? rec->struct_size : 0;
    if (info) memset(info, 0, sizeof(*info));

    if (!EmuShmOpen(&m, EMUSBK_HUB_STATUS_MAP_NAME, 0)) return 0;
    b = (const EmusbkHubStatusBlock*)EmuShmMap(&m, EMUSBK_HUB_STATUS_MAP_BYTES, 0);
    if (!b) {
        EmuShmClose(&m);
        return 0;
    }

    for (attempt = 0; attempt < 8; attempt++) {
        EmusbkHubStatusBlock h;
        const LONG s1 = b->seq;
        int shape_ok, rec_ok = 0;
        if (s1 & 1) {                  // mid-publish: a few memcpys long
            EmuSleepMs(1);
            continue;
        }
        memcpy(&h, b, sizeof(h));
        shape_ok = h.magic == EMUSBK_HUB_STATUS_MAGIC &&
                   h.block_bytes == (LONG)EMUSBK_HUB_STATUS_MAP_BYTES &&
                   EmusbkHubStatusSpanOk(h.status_offset, h.status_size);
        if (shape_ok) {
            unsigned int n = (unsigned int)h.status_size;
            if (n > st_caller) n = st_caller;
            memcpy(st, (const char*)b + h.status_offset, n);
            if (rec && rec_caller >= sizeof(unsigned int) && h.rec_size > 0 &&
                EmusbkHubStatusSpanOk(h.rec_offset, h.rec_size)) {
                unsigned int nr = (unsigned int)h.rec_size;
                if (nr > rec_caller) nr = rec_caller;
                memcpy(rec, (const char*)b + h.rec_offset, nr);
                rec_ok = 1;
            }
        }
        // Validated only once the copy is known not to be torn: a header
        // read mid-publish can look invalid without being so.
        if (b->seq != s1) continue;
        if (!shape_ok) break;          // stable, and not a block we can read

        // Clamp the counts and terminate the strings of the copy just kept
        // (EmusbkHubStatusSanitize, audit 2 H3), and the recorder's path.
        {
            const unsigned int got = (unsigned int)h.status_size < st_caller
                                         ? (unsigned int)h.status_size : st_caller;
            EmusbkHubStatusSanitize(st, got);
            if (rec_ok && (unsigned int)h.rec_size >= sizeof(EmusbkHubRecStatus) &&
                rec_caller >= sizeof(EmusbkHubRecStatus)) {
                rec->path[sizeof(rec->path) / sizeof(rec->path[0]) - 1] = 0;
            }
        }
        st->struct_size = st_caller;
        if (rec) rec->struct_size = rec_caller;
        if (info) {
            const unsigned long long now = EmuTickMs();
            info->publisher_pid = (unsigned)h.publisher_pid;
            info->heartbeat     = h.heartbeat;
            info->age_ms        = now > h.publish_tick_ms ? now - h.publish_tick_ms : 0;
            info->rec_ok        = rec_ok;
        }
        ok = 1;
        break;
    }
    EmuShmClose(&m);
    return ok;
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_HUB_STATUS_BLOCK_H
