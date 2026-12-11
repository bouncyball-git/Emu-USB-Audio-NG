// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_box_status_block.h - what the hub knows about each connected box's
// hardware, published into shared memory for a process that does not host
// the hub.
//
// docs/windows-hubd-plan.md step 6: the hub (in the Windows hub service)
// applies the boxes' vendor controls and watches the 0404's S/PDIF input for
// every connected box (hub/emusbk_hub_boxctl.cpp). A device settings page
// opened from the panel no longer talks to the box itself, so the two things
// it needs from the hardware come from here: the S/PDIF input's rate and
// lock (the status row and the rate combo), and whether there is a signal at all -
// the check that refuses External clock, because selecting it without one is
// a one-way door on this hardware (engine/emusbk_boxctl.h). And, since suite
// split 5c, the box's firmware version for the page's About tab.
//
// One writer (the hub's box thread, every 250 ms), any number of readers, no
// lock: `seq` is a seqlock, odd while writing, that only ever increases - the
// hub status block's rules (emusbk_hub_status_block.h).
//
// STALE FAST. A reading older than EMUSBK_BOX_STATUS_STALE_MS is no reading:
// a reader must never find a signal the service is not still seeing.
//
// Windows and the Mac, where the hub applies the box controls (not Linux:
// linux/hubd applies its own; the hub status block is Windows only). A
// layout change renames the section (_v2: the row's `joining`, 2026-11-19).

#ifndef EMUSBK_BOX_STATUS_BLOCK_H
#define EMUSBK_BOX_STATUS_BLOCK_H

#include "../engine/emusbk_os.h"       // EmuShm, EmuTickMs, EmuSleepMs, EMU_INLINE
#include "../engine/emusbk_limits.h"   // EMUSBK_MAX_DEVICES
#include "../engine/emusbk_contract.h" // EmuExternalRateHz
#include "../engine/emusbk_fwinfo.h"   // EmuFirmwareInfo, EmuFirmwareDecode (EmusbkBoxFirmware)

#include <string.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EMUSBK_BOX_STATUS_MAP_NAME  "Local\\emusbk_box_status_v2"
#define EMUSBK_BOX_STATUS_MAGIC     0x53584F42L          // "BOXS"
// Six polls. Past it the service is stuck or gone, and nothing it published
// may be acted on.
#define EMUSBK_BOX_STATUS_STALE_MS  1500u

typedef struct EmusbkBoxStatusRow {
    unsigned int dev_hash;       // EmuFnv1aHashW(instance id); 0 = free row
    LONG         pid;            // the box's USB PID
    LONG         spdif_read;     // 1 = the S/PDIF input was read on the last poll
    LONG         spdif_rate_hz;  // the detected input rate, 0 = no signal
    LONG         spdif_locked;   // DERIVED lock: a signal, and the box's rate-id
                                 // matching it (EmuSpdifLocked). There is no
                                 // lock bit on this hardware.
    LONG         clock_sent;     // sync source last sent: 0 Internal, 1 External, -1 none yet
    // THE FIRMWARE (suite split 5c, hubd 1.0.0.80): the version block
    // (engine/emusbk_fwinfo.h), read ONCE per connection by the box thread so
    // the settings page never talks to a box. These were `reserved[2]`, zero
    // from every older hub - which reads as "not read yet". The row's size
    // is unchanged, so the section keeps its name.
    LONG         fw_state;       // EMU_BOX_FW_*
    LONG         fw_raw;         // EMU_BOX_FW_READ: date_raw << 16 | version_raw
    // JOINING (2026-11-19): 1 = this connection has not yet been External and
    // locked, and is younger than EMU_AGG_JOIN_GRACE_MS. A box just switched
    // on (or plugged in, or back from a flash) takes ~0.75 s to lock to the
    // master; meanwhile an aggregate's verdict leaves it out instead of
    // reading it as a sync loss (EmusbkAggSyncRead).
    LONG         joining;
} EmusbkBoxStatusRow;

#define EMU_BOX_FW_NOT_YET  0   // not read yet (a box just connected, or an older hub)
#define EMU_BOX_FW_READ     1   // fw_raw holds it
#define EMU_BOX_FW_FAILED   2   // the box did not answer the read (tried three times)

// A row's firmware as the shared decode (EmuFirmwareDecode) sees it: the
// two words put back where the 32-byte reply carries them ([4..5] the date,
// [6..7] the version), so there is one decode. 1 = *out is valid.
EMU_INLINE int EmusbkBoxFirmware(const EmusbkBoxStatusRow* row, EmuFirmwareInfo* out) {
    unsigned char r[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    if (!row || !out || row->fw_state != EMU_BOX_FW_READ) return 0;
    r[4] = (unsigned char)((unsigned long)row->fw_raw >> 16);
    r[5] = (unsigned char)((unsigned long)row->fw_raw >> 24);
    r[6] = (unsigned char)((unsigned long)row->fw_raw);
    r[7] = (unsigned char)((unsigned long)row->fw_raw >> 8);
    EmuFirmwareDecode(r, sizeof(r), out);
    return out->valid;
}

typedef struct EmusbkBoxStatusBlock {
    volatile LONG seq;           // seqlock: odd while the hub writes
    LONG          magic;         // EMUSBK_BOX_STATUS_MAGIC once published
    LONG          publisher_pid;
    LONG          heartbeat;     // publishes since that hub started, from 1
    LONG          n_rows;        // EMUSBK_MAX_DEVICES as the writer knew it
    LONG          row_size;      // sizeof(EmusbkBoxStatusRow) as the writer knew it
    // NOT ANSWERING (2026-12-01): bit i set while row i's box is backed off
    // for not answering control requests (the box thread's BoxBackOff) - for
    // every model, where `spdif_read` = 0 says it only for a box with an
    // S/PDIF input, and only as a reading not taken. Was reserved[0]: zero
    // from an older hub, "answering"; ignored by an older reader.
    LONG          not_answering;
    LONG          reserved;
    ULONGLONG     publish_tick_ms;
    EmusbkBoxStatusRow row[EMUSBK_MAX_DEVICES];
} EmusbkBoxStatusBlock;

// The row for one box, if a hub published it recently. 1 = *out holds it;
// 0 = no hub, an incompatible or stale block, no row for that box, or the
// writer was mid-copy on every attempt (then *out is unspecified).
EMU_INLINE int EmusbkBoxStatusRead(unsigned int dev_hash, EmusbkBoxStatusRow* out) {
    EmuShm m;
    const EmusbkBoxStatusBlock* b;
    int attempt, i, found = 0;

    if (!out || !dev_hash) return 0;
    if (!EmuShmOpen(&m, EMUSBK_BOX_STATUS_MAP_NAME, 0)) return 0;
    b = (const EmusbkBoxStatusBlock*)EmuShmMap(&m, sizeof(EmusbkBoxStatusBlock), 0);
    if (!b) {
        EmuShmClose(&m);
        return 0;
    }
    for (attempt = 0; attempt < 8; attempt++) {
        EmusbkBoxStatusBlock copy;
        const LONG s1 = b->seq;
        if (s1 & 1) {                            // mid-publish
            EmuSleepMs(1);
            continue;
        }
        memcpy(&copy, b, sizeof(copy));
        if (b->seq != s1) continue;              // moved under us: torn
        if (copy.magic != EMUSBK_BOX_STATUS_MAGIC ||
            copy.n_rows != (LONG)EMUSBK_MAX_DEVICES ||
            copy.row_size != (LONG)sizeof(EmusbkBoxStatusRow)) break;
        {
            const unsigned long long now = EmuTickMs();
            if (now < copy.publish_tick_ms ||
                now - copy.publish_tick_ms > EMUSBK_BOX_STATUS_STALE_MS) break;
        }
        for (i = 0; i < EMUSBK_MAX_DEVICES; i++) {
            if (copy.row[i].dev_hash == dev_hash) {
                *out  = copy.row[i];
                found = 1;
                break;
            }
        }
        break;
    }
    EmuShmClose(&m);
    return found;
}

// Is this box backed off for not answering (EmusbkBoxStatusBlock::
// not_answering)? 1 = yes; 0 = answering, or no recent block / no row for it.
EMU_INLINE int EmusbkBoxNotAnswering(unsigned int dev_hash) {
    EmuShm m;
    const EmusbkBoxStatusBlock* b;
    int attempt, i, yes = 0;

    if (!dev_hash) return 0;
    if (!EmuShmOpen(&m, EMUSBK_BOX_STATUS_MAP_NAME, 0)) return 0;
    b = (const EmusbkBoxStatusBlock*)EmuShmMap(&m, sizeof(EmusbkBoxStatusBlock), 0);
    if (!b) {
        EmuShmClose(&m);
        return 0;
    }
    for (attempt = 0; attempt < 8; attempt++) {
        const LONG s1 = b->seq;
        LONG mask;
        unsigned long long tick;
        int row = -1;
        if (s1 & 1) {
            EmuSleepMs(1);
            continue;
        }
        if (b->magic != EMUSBK_BOX_STATUS_MAGIC || b->n_rows != (LONG)EMUSBK_MAX_DEVICES ||
            b->row_size != (LONG)sizeof(EmusbkBoxStatusRow)) break;
        mask = b->not_answering;
        tick = b->publish_tick_ms;
        for (i = 0; i < EMUSBK_MAX_DEVICES; i++)
            if (b->row[i].dev_hash == dev_hash) { row = i; break; }
        if (b->seq != s1) continue;              // moved under us: torn
        {
            const unsigned long long now = EmuTickMs();
            if (now < tick || now - tick > EMUSBK_BOX_STATUS_STALE_MS) break;
        }
        yes = row >= 0 && ((unsigned long)mask >> row) & 1u;
        break;
    }
    EmuShmClose(&m);
    return yes;
}

// The box thread's HEARTBEAT - it moves once per pass (BoxPublish) - and who
// publishes it, whatever the block's age. 1 = both filled; 0 = no block, an
// incompatible one, or the writer was mid-copy on every attempt. A stale
// heartbeat is NOT "no box thread": a pass stuck in a slow transfer stops it
// too. Only a publisher that is gone means nothing is polling.
EMU_INLINE int EmusbkBoxStatusHeartbeat(LONG* heartbeat, LONG* publisher_pid) {
    EmuShm m;
    const EmusbkBoxStatusBlock* b;
    int attempt, ok = 0;

    if (!heartbeat || !publisher_pid) return 0;
    if (!EmuShmOpen(&m, EMUSBK_BOX_STATUS_MAP_NAME, 0)) return 0;
    b = (const EmusbkBoxStatusBlock*)EmuShmMap(&m, sizeof(EmusbkBoxStatusBlock), 0);
    if (!b) {
        EmuShmClose(&m);
        return 0;
    }
    for (attempt = 0; attempt < 8; attempt++) {
        const LONG s1 = b->seq;
        LONG magic, hb, pid;
        if (s1 & 1) {                            // mid-publish
            EmuSleepMs(1);
            continue;
        }
        magic = b->magic;
        hb    = b->heartbeat;
        pid   = b->publisher_pid;
        if (b->seq != s1) continue;              // moved under us: torn
        if (magic == EMUSBK_BOX_STATUS_MAGIC) {
            *heartbeat     = hb;
            *publisher_pid = pid;
            ok = 1;
        }
        break;
    }
    EmuShmClose(&m);
    return ok;
}

// The rate this box DICTATES because it is on External clock and locked to
// its S/PDIF input (EmuExternalRateHz), or 0: Internal, no signal, not
// locked, or no fresh reading. Instantaneous - a caller that acts on it owns
// any settling.
EMU_INLINE int EmusbkBoxExternalHz(unsigned int dev_hash) {
    EmusbkBoxStatusRow row;
    if (!EmusbkBoxStatusRead(dev_hash, &row)) return 0;
    return EmuExternalRateHz(row.clock_sent == 1, row.spdif_read != 0,
                             (unsigned)row.spdif_rate_hz, row.spdif_locked != 0);
}

// The dev hash in a hw_ key (EMUSBK_HW_KEY_FMT_W: "hw_" + the hash in hex),
// or 0 for anything that is not one.
EMU_INLINE unsigned int EmusbkHwKeyHash(const wchar_t* hw_key) {
    unsigned long h;
    wchar_t* end = NULL;
    if (!hw_key || wcsncmp(hw_key, L"hw_", 3) != 0) return 0;
    h = wcstoul(hw_key + 3, &end, 16);
    if (!end || *end != L'\0') return 0;
    return (unsigned int)h;
}

// The same, by hw_ key, for callers that hold only the key - an
// aggregate's member list.
EMU_INLINE int EmusbkBoxExternalHzByKey(const wchar_t* hw_key) {
    const unsigned int h = EmusbkHwKeyHash(hw_key);
    return h ? EmusbkBoxExternalHz(h) : 0;
}

// =====================================================================
// HARDWARE SYNC FOR 0404 AGGREGATES (owner, 2026-10-20) - THE RULE, ONCE.
//
// The hub's box thread SETS the members' clocks by it, the hub's
// destinations and the endpoint PIN their converters and MUTE members by
// it, and the panel SHOWS it - all through EmusbkAggSyncRead, so they cannot
// disagree. CLAUDE1.md, "Hardware sync for 0404 aggregates".
//
//   HARDWARE MODE (owner, 2026-11-19) - the person chose hardware sync: a
//     master is chosen and every connected member is a 0404 (the only model
//     with an S/PDIF input). At a session rate the 0404's S/PDIF can carry
//     (EmusbkAggSyncPossibleAt) the aggregate then runs on the MASTER'S
//     CLOCK, ALWAYS - every converter pinned, never the software clock. A
//     member that does not have the master's clock (EmusbkAggMemberHasClock)
//     is MUTED, output and input, and plays again once it has locked; the
//     tray says which and why. Master gone = the aggregate is silent. Above
//     the ceiling it is the software clock, always - that is no failure.
//     Measured before this rule (4-box splitter star): one slave switched
//     off sent the whole aggregate to the software clock for as long as it
//     was off, the round trip doubled, and coming back re-aligned everyone.
//   QUALIFIED - hardware mode with the master connected: the box thread's
//     say over the members' clocks.
//   SYNCED - qualified, and the boxes share ONE clock: every other member
//     that COUNTS on External and locked, all at one rate (at least one of
//     them), and the master on Internal (it IS the clock) or itself External
//     and locked at that rate (an outside source clocks the lot). What the
//     panel and the notices say; the audio path asks per member.
//
//   WHO COUNTS (2026-11-19): the master, and every other member that is
//     connected and not JOINING (the row's `joining`): a box just switched
//     on is "back, locking", not a failure.
// =====================================================================

// NO HARDWARE SYNC ABOVE THE 0404's S/PDIF CEILING. Its receiver locks to
// nothing above 96 kHz, on optical and coax alike (measured 2026-10-19), so
// at 176.4 / 192 kHz the boxes cannot share a clock and an aggregate runs on
// the software clock, whatever the members' registers still say about the
// rate they idled at. Judged on the SESSION's rate: a 192 kHz session opened
// from boxes locked at 48 kHz read "synced" for its first half second, and
// started pinned - one member never placed for its converter, the host told
// the master's latency, 22 ms short (traced 2026-10-22).
#define EMU_0404_SPDIF_MAX_HZ 96000
EMU_INLINE int EmusbkAggSyncPossibleAt(int rate_hz) {
    return rate_hz <= EMU_0404_SPDIF_MAX_HZ;
}

// How long a box just connected is JOINING at most (the row's `joining`):
// past it, a member still not locked counts - as not synced.
#define EMU_AGG_JOIN_GRACE_MS 5000u

// What one member's clock is doing, for the panel to say what is missing.
#define EMU_AGG_MEMBER_ABSENT        0   // no fresh row: not connected, or no hub
#define EMU_AGG_MEMBER_NOT_0404      1   // a model that cannot be clocked
#define EMU_AGG_MEMBER_MASTER        2   // the master, on Internal: it is the clock
#define EMU_AGG_MEMBER_MASTER_OUTSIDE 3  // the master, External and locked: an outside source
#define EMU_AGG_MEMBER_NO_SIGNAL     4   // nothing on its S/PDIF input
#define EMU_AGG_MEMBER_SIGNAL        5   // a signal, not yet External (the hub sets it)
#define EMU_AGG_MEMBER_NOT_LOCKED    6   // External, rate not yet matching the input
#define EMU_AGG_MEMBER_SYNCED        7   // External and locked

typedef struct EmusbkAggSyncView {
    int                n;           // members parsed
    int                master;      // the master's index, -1 = none chosen
    int                hw_mode;     // HARDWARE MODE (above): chosen, all 0404s
    int                qualified;
    int                synced;
    int                rate_hz;     // the shared rate when synced, else 0
    unsigned int       hash[EMUSBK_MAX_DESTINATIONS];
    int                have[EMUSBK_MAX_DESTINATIONS];   // a fresh row
    EmusbkBoxStatusRow row[EMUSBK_MAX_DESTINATIONS];
    int                ext_hz[EMUSBK_MAX_DESTINATIONS]; // EmuExternalRateHz, 0 = none
    int                state[EMUSBK_MAX_DESTINATIONS];  // EMU_AGG_MEMBER_*
    // 1 = this member's clock is part of the verdict (WHO COUNTS, above):
    // the master; a slave connected and not joining. A member that does not
    // count is not played while the aggregate is synced.
    int                counts[EMUSBK_MAX_DESTINATIONS];
} EmusbkAggSyncView;

// `members_csv`: the Members record ("hw_a,hw_b"); `master`: the Master
// record (a member's hw_ key, "software", or empty); `agg_name` is unused
// since the drift guard went, kept so the nine callers need no change, and
// may be NULL. Returns v->synced.
EMU_INLINE int EmusbkAggSyncRead(const wchar_t* agg_name,
                                 const wchar_t* members_csv,
                                 const wchar_t* master,
                                 EmusbkAggSyncView* v) {
    int i, rate = 0, ok = 1, n_slaves = 0;
    const wchar_t* p = members_csv;
    memset(v, 0, sizeof(*v));
    v->master = -1;
    while (p && *p && v->n < EMUSBK_MAX_DESTINATIONS) {
        wchar_t key[40];
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len > 0 && len < sizeof(key) / sizeof(key[0])) {
            wmemcpy(key, p, len);
            key[len] = L'\0';
            v->hash[v->n] = EmusbkHwKeyHash(key);
            if (master && master[0] && _wcsicmp(master, key) == 0) v->master = v->n;
            v->n++;
        }
        p = e ? e + 1 : NULL;
    }

    v->hw_mode   = (v->n >= 2 && v->master >= 0);
    v->qualified = v->hw_mode;
    for (i = 0; i < v->n; i++) {
        v->have[i] = v->hash[i] && EmusbkBoxStatusRead(v->hash[i], &v->row[i]);
        if (!v->have[i]) {
            v->state[i] = EMU_AGG_MEMBER_ABSENT;
            // The master's absence ends the box thread's say; the mode
            // stays - the aggregate is silent until it is back. A slave
            // switched off simply does not count (WHO COUNTS).
            if (i == v->master) v->qualified = 0;
            continue;
        }
        if ((unsigned)v->row[i].pid != EMUSBK_PID_0404) {
            v->state[i]  = EMU_AGG_MEMBER_NOT_0404;
            v->hw_mode   = 0;
            v->qualified = 0;
            continue;
        }
        v->counts[i] = (i == v->master) || !v->row[i].joining;
        v->ext_hz[i] = EmuExternalRateHz(v->row[i].clock_sent == 1,
                                         v->row[i].spdif_read != 0,
                                         (unsigned)v->row[i].spdif_rate_hz,
                                         v->row[i].spdif_locked != 0);
        if (i == v->master) {
            v->state[i] = v->ext_hz[i] ? EMU_AGG_MEMBER_MASTER_OUTSIDE
                                       : EMU_AGG_MEMBER_MASTER;
        } else if (v->ext_hz[i]) {
            v->state[i] = EMU_AGG_MEMBER_SYNCED;
        } else if (v->row[i].clock_sent == 1 && v->row[i].spdif_rate_hz) {
            v->state[i] = EMU_AGG_MEMBER_NOT_LOCKED;
        } else if (v->row[i].spdif_rate_hz) {
            v->state[i] = EMU_AGG_MEMBER_SIGNAL;
        } else {
            v->state[i] = EMU_AGG_MEMBER_NO_SIGNAL;
        }
    }
    if (!v->qualified) return 0;

    for (i = 0; i < v->n && ok; i++) {
        if (i == v->master || !v->counts[i]) continue;
        if (v->state[i] != EMU_AGG_MEMBER_SYNCED) { ok = 0; break; }
        n_slaves++;
        if (!rate) rate = v->ext_hz[i];
        else if (v->ext_hz[i] != rate) ok = 0;
    }
    // At least one slave locked: the rate comes from them (the master's own
    // on Internal is not in its row), and a master alone shares nothing.
    if (!n_slaves) ok = 0;
    // The master on External must be at the members' rate too; on Internal
    // it is what they locked to.
    if (ok && v->state[v->master] == EMU_AGG_MEMBER_MASTER_OUTSIDE &&
        v->ext_hz[v->master] != rate) {
        ok = 0;
    }
    (void)agg_name;
    v->synced  = ok;
    v->rate_hz = ok ? rate : 0;
    return v->synced;
}

// DOES THIS MEMBER HAVE THE MASTER'S CLOCK, at the session's rate (0 = not
// known)? The question hardware mode mutes by (HARDWARE MODE, above): the
// master, while connected - it IS the clock; a slave, while the master is
// connected and the slave is External and locked at that rate. The master
// on an outside source must be locked at the rate too. 0 for anything not
// in hardware mode: there nobody is muted, the converters are servoed.
EMU_INLINE int EmusbkAggMemberHasClock(const EmusbkAggSyncView* v, int i, int rate_hz) {
    if (!v || !v->hw_mode || i < 0 || i >= v->n || v->master < 0) return 0;
    if (!v->have[v->master]) return 0;                     // the master is gone
    if (v->state[v->master] == EMU_AGG_MEMBER_MASTER_OUTSIDE && rate_hz > 0 &&
        v->ext_hz[v->master] != rate_hz) {
        return 0;                                          // its source is elsewhere
    }
    if (i == v->master) return 1;
    if (v->state[i] != EMU_AGG_MEMBER_SYNCED) return 0;
    return rate_hz <= 0 || v->ext_hz[i] == rate_hz;
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_BOX_STATUS_BLOCK_H
