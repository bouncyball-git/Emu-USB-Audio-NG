// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_boxctl.cpp - the boxes' vendor controls, applied by the process
// that hosts the hub, for every connected box.
//
// docs/windows-hubd-plan.md step 6 (owner, 2026-09-17): the panel only
// controls and monitors, so a settings page opened from it no longer talks
// to the box. What that page used to send from the panel's process, and what
// its S/PDIF watcher did there, happens here, in the hub service:
//
//   * the four controls - the 0204's headphone source, the 0404's S/PDIF
//     format, soft limiter and sync source - sent when the stored value
//     changes, and whenever a box connects, so a box that lost power gets
//     its settings back with nothing else running;
//   * External clock refused - and the stored choice put back to Internal -
//     when the S/PDIF input has no signal: selecting it without one is a
//     one-way door on this hardware (engine/emusbk_boxctl.h);
//   * the 0404's S/PDIF input read every 250 ms and published for the
//     settings page (emusbk_box_status_block.h);
//   * every box's firmware version, read once per connection and published
//     the same way, for the page's About tab (suite split 5c);
//   * the signal-lost guard: External, and no signal for three polls, goes
//     back to Internal - "no signal" meaning the box ANSWERED 0 Hz; a box
//     that does not answer changes nothing;
//   * a box that stops answering is backed off (BOX_SLOW_MS), so it cannot
//     hold the other boxes and the status block hostage;
//   * THE RATE, by who owns it (CLAUDE1.md, "Who owns the rate"), only
//     ever for a box NOBODY streams:
//       - Internal: the stored SampleRate, sent on connect, on a change,
//         and on the way back from External;
//       - External: nothing from the store - it holds the user's Internal
//         rate. Auto-sync sends the detected rate while not locked, and the
//         page's Apply sends ONE attempt (EmusbkHubBoxRateOneShot).
//     Neither auto-sync nor a one-shot ever writes the store. A box the hub
//     or a DAW streams is never re-rated under its stream - a DAW's own
//     driver instance follows the input for the stream it owns, and the
//     rate of a box the hub streams is the mixer's.
//
// By the rules the ASIO driver applies (emusbk_asio.cpp: Push*,
// OnSpdifAutoSync, OnSpdifSignalLost, and the watcher's 3-poll hysteresis)
// and the settings page saves by (windows/panel/emusbk_settings_page.cpp,
// PanelOnOK), on the wire through engine/emusbk_boxctl.h. A DAW's own
// driver instance still sends the stored controls when it binds the box;
// the same stored value sent from two processes is the same bytes.
//
// Windows and the Mac (macos/hubd, since 2026-11-29: the hub runs in its own
// process there too, and the daemon publishes each box's device block while
// its own engines stream it, so the busy tests below hold). Not Linux:
// linux/hubd applies its own (BoxApplyControls) and must not get a second
// writer.

#include "emusbk_hub_internal.h"

#if defined(_WIN32) || defined(__APPLE__)

#include "emusbk_box_status_block.h"
#include "../engine/emusbk_boxctl.h"
#include "../engine/emusbk_notice.h"   // a one-shot not tried: the tray says why

#define BOX_POLL_MS      250u   // the S/PDIF watcher's period: its 3-poll rules are ~750 ms
#define BOX_ENUM_TICKS   8      // re-enumerate the connected boxes every 2 s
#define BOX_STORE_TICKS  8      // re-read the store at least that often (a failed send retries)
#define BOX_HYSTERESIS   3      // polls, as the watcher counts them
#define BOX_REIDLE_MS    2000u  // idle this long after a stream before the stored rate goes back
#define BOX_START_GRACE_MS 3000u // a session's first seconds: a slave's lost input is the master re-rating
#define BOX_KEY_ROOT     EMUSBK_REG_DEVICES_W
// A box whose pass takes this long is not answering. A healthy one answers a
// control transfer in about a millisecond (13 selectors in 10 ms, measured
// 2026-09-22); a wedged one times out at 1 s per request (26 s for the same
// 13). Nothing in between was ever seen, so the threshold is not delicate.
#define BOX_SLOW_MS      500u
// Passes skipped after the Nth slow one in a row: 4, 8, 16, then 32 for
// good (1, 2, 4, 8 s). A skipped box costs nothing, so the other boxes and
// the status block keep their 250 ms cadence.
#define BOX_BACKOFF_MAX_SHIFT 3

typedef struct HubBox {
    unsigned int         hash;       // EmuFnv1aHashW(instance id); 0 = free slot
    int                  present;    // in the latest enumeration
    int                  fresh;      // connected since the last pass: send everything
    EmusbkDeviceInfo     info;
    const EmuDeviceCaps* caps;       // NULL: a model with no vendor controls
    wchar_t              key[200];   // its settings key
    // What was last SENT since it connected; -1 = nothing yet.
    int                  hp, spdif_fmt, limit, clock, rate_id;
    // Something streamed it since the last idle pass (the loop): a stream
    // sets the rate without this thread, so its end re-sends the store's -
    // once the box has been idle since `idle_since` for BOX_REIDLE_MS.
    int                  was_busy;
    unsigned long long   idle_since;
    // The rate that stream ran at (its device block's), 0 = not known.
    int                  stream_rate;
    // A session's rate KEPT (a hardware-sync aggregate's box, 96 kHz or
    // below): the store's rate id at that moment, -1 = nothing kept. The kept
    // rate stands until the store's rate changes.
    int                  keep_store_rid;
    // The store, as last read.
    int                  auto_sync, out_ch, stored_rate;
    // The S/PDIF input (multi-clock boxes).
    int                  spdif_read;
    unsigned             spdif_rate;
    int                  spdif_locked;
    // The dropout hold (BoxPollSpdif): the last reading with a signal, and
    // how many answered-0 polls in a row have been covered by it.
    unsigned             held_rate;
    int                  held_locked;
    int                  zero_polls;
    // The last S/PDIF reading this box's log line said (rate + 1, 0 = never;
    // read and locked folded in) - see BoxPollSpdif's trace.
    unsigned             sig_said;
    unsigned             sync_rate;  // auto-sync hysteresis
    int                  sync_stable;
    int                  absent;     // signal-lost hysteresis
    int                  lost_fired;
    // Not answering: consecutive slow passes, and passes left to skip.
    int                  slow;
    int                  skip;
    // HARDWARE SYNC (owner, 2026-10-20): an aggregate's say over this box's
    // clock, in place of the user's stored ClockSource - which is never
    // written, so when the say ends the box simply goes back to it.
    int                  agg;          // g_box_aggs index + 1; 0 = no say
    int                  agg_master;   // this box is that aggregate's master
    wchar_t              agg_name[80]; // whose say it was (for the notice when it ends)
    int                  agg_want;     // the clock it wants: 0 / 1, -1 = none yet
    unsigned             agg_sig_rate; // the input, and how many polls it has held
    int                  agg_sig_polls;
    int                  agg_quiet;    // master: polls with no input signal
    int                  agg_loop;     // master: its input looked like its own clock
    unsigned long long   agg_ext_ms;   // master: when it went External for an outside source
    // A firmware update holds this box (BoxFwHeld): set while the thread
    // leaves it alone, so the pass that sees the hold gone can treat it as
    // freshly connected.
    int                  fw_held;
    // THE FIRMWARE VERSION (suite split 5c): read once per connection
    // (BoxReadFirmware) and published for the settings page's About tab.
    // EMU_BOX_FW_*; `fw_tries` counts failed reads, `fw_raw` is the row's.
    int                  fw_state;
    int                  fw_tries;
    LONG                 fw_raw;
    // JOINING (the row's `joining`, 2026-11-19): when this connection began,
    // and whether it has since been External and locked (or outlived
    // EMU_AGG_JOIN_GRACE_MS). An aggregate leaves a joining slave out of
    // its verdict (EmusbkAggSyncRead).
    unsigned long long   connect_ms;
    int                  joined;
    // THE FAILURE PASSED DOWN THE CHAIN (BoxAggClock): the partner rate id
    // this member was sent when it lost its input in a session (-1 = none),
    // and the session's rate id it goes back to when the input returns.
    int                  forced_rid;
    int                  home_rid;
    // When a session began streaming this box (0 = not streamed): a lost
    // input inside the first BOX_START_GRACE_MS is the master re-rating
    // (BoxAggClock), not a failure.
    unsigned long long   busy_since;
} HubBox;

// All of it owned by the box thread; Start and Stop touch it only while that
// thread does not exist.
static HubBox                g_boxes[EMUSBK_MAX_DEVICES];
static EmusbkDeviceInfo      g_box_enum[EMUSBK_MAX_DEVICES];
// Is this box held by a firmware update right now? Read fresh, not from
// b->fw_held, which only the box's own turn in the pass sets.
//
// HELD WHILE ITS FWBUSY EVENT EXISTS (EmuBoxFwBusyHash) - the event the
// flasher makes before anything else, in the panel's process since the
// suite's split by job (windows/panel/emusbk_fwflash.cpp). A named event
// rather than a call, because the flasher is another process: one that dies
// mid-flash takes its event with it, and the box comes back to the thread
// as freshly connected - no hold can be left behind. The flasher knows a
// pass that might still have been talking to the box is over when the box
// status block's heartbeat moves (EmusbkBoxStatusHeartbeat): one per pass.
// It was an in-process hold (HubBoxFwHold) while the flasher ran in here.
static int BoxFwHeld(const HubBox* b) {
    return b->hash && EmuBoxFwBusyHash(b->hash);
}
static EmuThread             g_box_thread;
static EmuEvent              g_box_stop;
static EmuShm                g_box_map;
static EmusbkBoxStatusBlock* g_box_blk;
static LONG                  g_box_heartbeat;

// A stored 0/1 control; anything else is the default, as the driver's
// LoadDword(name, 0, 1, ...) leaves it.
static int BoxStored01(const HubBox* b, const wchar_t* name, int def) {
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, b->key, name, &v)) return def;
    return (v == 0 || v == 1) ? (int)v : def;
}

static int BoxStoredDword(const HubBox* b, const wchar_t* name, int def) {
    DWORD v = 0;
    return EmuSettingsGetDword(EMU_SETTINGS_USER, b->key, name, &v) ? (int)v : def;
}

// Does anything have this box open - a DAW, a virtual's direct route, a
// bridge's, the hub? Its device block says so; no block at all means nothing
// has ever opened it. A crashed holder's stale claim reads as open, which
// only ever holds a re-rate back.
// `rate`, when given, receives the rate the block says is in use (0 = none).
static int BoxIdleRate(const HubBox* b, int* rate) {
    if (rate) *rate = 0;
    char name[80];
    EmuDeviceStateMapNameA(b->hash, name, sizeof(name));
    EmuShm m;
    if (!EmuShmOpen(&m, name, 0)) return 1;
    const EmuSharedState* s = (const EmuSharedState*)EmuShmMap(&m, sizeof(EmuSharedState), 0);
    int idle = 1;
    if (s) {
        idle = !(s->streaming || s->buffers_created || s->owner_pid > 0 || s->hub_claim);
        if (rate) *rate = (int)s->sample_rate;
    }
    EmuShmClose(&m);
    return idle;
}

static int BoxIdle(const HubBox* b) {
    return BoxIdleRate(b, NULL);
}

// Match the connected boxes to their slots. A box that went away frees its
// slot, so coming back is a fresh connection and everything is sent again.
static void BoxEnumerate(void) {
    int n = (int)_countof(g_box_enum);
    if (EngineEnumerateDevices(g_box_enum, &n) != 0) n = 0;
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) g_boxes[i].present = 0;
    for (int d = 0; d < n; d++) {
        const unsigned int h = EmuFnv1aHashW(g_box_enum[d].instance_id);
        if (!h) continue;
        HubBox* b = NULL;
        for (int i = 0; i < EMUSBK_MAX_DEVICES && !b; i++) {
            if (g_boxes[i].hash == h) b = &g_boxes[i];
        }
        if (!b) {
            for (int i = 0; i < EMUSBK_MAX_DEVICES && !b; i++) {
                if (!g_boxes[i].hash) b = &g_boxes[i];
            }
            if (!b) continue;
            memset(b, 0, sizeof(*b));
            b->hash  = h;
            b->fresh = 1;
            b->hp = b->spdif_fmt = b->limit = b->clock = b->rate_id = -1;
            b->keep_store_rid = -1;
            b->connect_ms     = EmuTickMs();
            b->forced_rid     = -1;
            b->home_rid       = -1;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x connected (pid %04X)\n", h,
                           g_box_enum[d].pid);
        }
        b->present = 1;
        b->info    = g_box_enum[d];      // the interface path can change on replug
        b->caps    = EmuDeviceCapsForPid(g_box_enum[d].pid);
        EmuDeviceSettingsKeyW(g_box_enum[d].instance_id, b->key, _countof(b->key));
    }
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        if (g_boxes[i].hash && !g_boxes[i].present) memset(&g_boxes[i], 0, sizeof(g_boxes[i]));
    }
}

// Read the S/PDIF input. A failed read publishes as no signal (rate 0), so
// no reader can find a clock the box is not showing - but spdif_read = 0
// says the box did not ANSWER, which is not the same fact as an empty
// cable, and nothing that WRITES may act on it (BoxSignalGuard, BoxApply).
//
// NO SIGNAL MUST HOLD FOR BOX_HYSTERESIS POLLS before it is published (owner,
// 2026-09-28). A 0404 whose rate differs from its input's (not locked)
// answers 0 Hz for single polls every couple of seconds - measured, not tied
// to this thread's cycle - and a single 0 was published as "no signal": the
// settings page flipped between "44100 Hz (not locked)" and "no signal", and
// BoxApply's refusal, reading that one poll, threw the box off External and
// rewrote the user's stored ClockSource. Up to BOX_HYSTERESIS - 1 answered-0
// polls in a row carry the last reading instead; the next one is a real
// absence (~750 ms), for every reader and every rule here alike.
static void BoxPollSpdif(HubBox* b) {
    unsigned rate = 0;
    int locked = 0;
    b->spdif_read = (EmuBoxReadSpdif(b->info.interface_path, &rate, &locked) == 0);
    if (b->spdif_read) {
        if (rate != 0) {
            b->held_rate   = rate;
            b->held_locked = locked;
            b->zero_polls  = 0;
        } else if (b->held_rate != 0 && b->zero_polls < BOX_HYSTERESIS - 1) {
            b->zero_polls++;
            rate   = b->held_rate;
            locked = b->held_locked;
        } else {
            b->held_rate  = 0;               // held long enough: it is gone
            b->zero_polls = 0;
        }
    }
    b->spdif_rate   = b->spdif_read ? rate : 0;
    b->spdif_locked = b->spdif_read ? locked : 0;
    // EVERY CHANGE OF AN AGGREGATE MEMBER'S READING, said once (2026-12-01):
    // a 0404 on a chain read "no S/PDIF signal" after its master came back
    // while the box before it was sending, until it was power-cycled, and
    // nothing showed whether the box answered nothing, 0 Hz, or a rate.
    if (b->agg) {
        const unsigned said = b->spdif_read ? ((b->spdif_rate + 1u) << 1 | (unsigned)(b->spdif_locked != 0)) : 1u;
        if (said != b->sig_said) {
            b->sig_said = said;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: S/PDIF in %s%u Hz%s\n", b->hash,
                           b->spdif_read ? "" : "(no answer) ", b->spdif_rate,
                           b->spdif_locked ? ", locked" : "");
        }
    }
}

// OnSpdifSignalLost: no signal for three polls, once per outage, and only
// when External is what the box is on or what is stored. Counted on the
// PUBLISHED reading, which BoxPollSpdif already holds over two dropout polls,
// so a signal that was present goes back to Internal after about 1.25 s.
//
// A poll the box did not answer is NO INFORMATION, and counts neither way.
// It used to count as "no signal": a box that stopped answering while on
// External had the user's stored ClockSource rewritten to Internal, and
// then a clock send that timed out too. Only a box that answered "0 Hz"
// has lost its signal.
static void BoxSignalGuard(HubBox* b) {
    // An aggregate's box: BoxAggClock owns its clock, and the user's store
    // is not this rule's to rewrite for a choice the user did not make.
    if (b->agg) return;
    if (!b->spdif_read) return;
    if (b->spdif_rate != 0) {
        b->absent     = 0;
        b->lost_fired = 0;
        return;
    }
    if (b->absent < BOX_HYSTERESIS) b->absent++;
    if (b->absent < BOX_HYSTERESIS || b->lost_fired) return;
    b->lost_fired = 1;
    if (b->clock != 1 && BoxStored01(b, L"ClockSource", 0) != 1) return;
    EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: S/PDIF signal lost - clock to Internal\n",
                   b->hash);
    (void)EmuSettingsSetDword(EMU_SETTINGS_USER, b->key, L"ClockSource", 0);
    if (EmuBoxSetClockSource(b->info.interface_path, 0) == 0) b->clock = 0;
}

// =====================================================================
// HARDWARE SYNC FOR 0404 AGGREGATES (owner, 2026-10-20) - the clocks.
//
// An aggregate made of 0404s alone, with a master chosen, is clocked over
// S/PDIF: every other member follows the master's clock. This thread is the
// one writer of a box's clock, so it is where that happens:
//
//   * a MEMBER goes to External once a signal has held on its input for
//     BOX_HYSTERESIS polls, and back to Internal the moment it is gone (the
//     published reading already holds a dropout ~750 ms) - never External
//     without a signal, the one-way door (engine/emusbk_boxctl.h);
//   * the MASTER stays Internal - it IS the clock - unless an outside source
//     has held on its own input for BOX_OUTSIDE_POLLS: then the master
//     follows that, and the whole aggregate with it. If that signal is gone
//     again within BOX_LOOP_MS of switching, it was the master's own clock
//     coming back through a member (a loop): back to Internal, and not
//     tried again until its input has been quiet for BOX_LOOP_QUIET polls;
//   * nothing writes the user's stored ClockSource. When the say ends -
//     the aggregate dissolved, the box removed, the aggregate no longer
//     qualifying - the box gets its own settings back (fresh = 1).
//
// "Qualifies" and "synced" are EmusbkAggSyncRead's, the rule the hub's
// destinations, the endpoint and the panel read too.
// =====================================================================

#define BOX_MAX_AGGS        16
#define BOX_OUTSIDE_POLLS   12      // 3 s of an outside signal before the master follows it
#define BOX_LOOP_MS         5000u   // gone again this soon after = a loop
#define BOX_LOOP_QUIET      12      // 3 s of silence on the master's input re-arms it

// A member without the master's clock this long is announced (hardware mode
// mutes it at once): a rate change re-locks every slave within ~2 s, and that
// is not news.
#define BOX_LOST_NOTICE_MS  3000u

typedef struct BoxAgg {
    wchar_t name[80];
    wchar_t members[512];
    wchar_t master[64];
    int     qualified;          // this pass
    int     was_qualified;      // last pass; -1 = never evaluated
    int     was_synced;         // last pass; -1 = never evaluated
    // PER MEMBER (by its index in `members`, owner 2026-11-19): since when it
    // has been without the master's clock (0 = it has it), and whether that
    // was announced - so its return is announced too.
    unsigned long long lost_since[EMUSBK_MAX_DESTINATIONS];
    int     lost_said[EMUSBK_MAX_DESTINATIONS];
    int     master_gone_said;   // "the master is not connected" was said
    int     quiet_sync;         // a member's loss was said: its return says it, not "synced"
    // "Hardware sync: every box runs on..." was said since the mode began (or
    // the master came back): said once, not at every rate change - a chain's
    // slaves lose lock for a moment at each, and every return was announced.
    int     sync_said;
    // WAITING TO BE SAID (BoxAggNoticeFlush): the record holds one notice,
    // the latest winning, and the panel takes it every 2 s - so what is due
    // is gathered and said together, never two posts in a row.
    int     lost_due[EMUSBK_MAX_DESTINATIONS];   // EMU_AGG_MEMBER_* why, 0 = none
    int     back_due[EMUSBK_MAX_DESTINATIONS];
    int     master_gone_due;
    int     master_back_due;
    unsigned long long master_back_ms;           // waits a moment for the sync to fold in
    int     synced_due;
    int     synced_rate;
    int     synced_outside;
    wchar_t off_due[200];                        // the mode ended: its text, empty = none
} BoxAgg;

// At most one notice this often (BoxAggNoticeFlush): the panel takes the one
// record every 2 s.
#define BOX_NOTICE_GAP_MS   2500u
static unsigned long long g_box_notice_ms;

static BoxAgg g_box_aggs[BOX_MAX_AGGS];
static int    g_box_n_aggs;
// Passes since the thread started. For the first BOX_NOTICE_WARMUP the
// state is recorded and nothing is announced: until every box has been read
// and its clock re-sent, an aggregate that was synced all along reads as not
// synced for a pass, and the next pass would announce a sync that is not news.
#define BOX_NOTICE_WARMUP 12
static int    g_box_warm;

// Is `key` one of the comma-separated keys in `csv`?
static int BoxCsvHas(const wchar_t* csv, const wchar_t* key) {
    const size_t kl = wcslen(key);
    const wchar_t* p = csv;
    while (p && *p) {
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len == kl && _wcsnicmp(p, key, kl) == 0) return 1;
        p = e ? e + 1 : NULL;
    }
    return 0;
}

static int BoxAggFind(const wchar_t* name) {
    for (int k = 0; k < g_box_n_aggs; k++) {
        if (_wcsicmp(g_box_aggs[k].name, name) == 0) return k;
    }
    return -1;
}

// "the 0404 on 3/4" - a member as a person can find it, from its hash.
static void BoxAggMemberLabel(const BoxAgg* a, unsigned int hash, wchar_t* out, size_t cch) {
    int pair = -1, i = 0;
    const wchar_t* p = a->members;
    while (p && *p) {
        wchar_t key[40];
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len > 0 && len < _countof(key)) {
            wmemcpy(key, p, len);
            key[len] = L'\0';
            if (EmusbkHwKeyHash(key) == hash) { pair = i; break; }
            i++;
        }
        p = e ? e + 1 : NULL;
    }
    if (pair < 0) _snwprintf_s(out, cch, _TRUNCATE, L"a member");
    else _snwprintf_s(out, cch, _TRUNCATE, L"the 0404 on %d/%d", pair * 2 + 1, pair * 2 + 2);
}

// Re-read the aggregates (every BOX_ENUM_TICKS): the slots, their members
// and masters. What was last said about each is carried over by name.
static void BoxAggRefresh(void) {
    // ~21 KB: static, not on the stack. The box thread is its only user.
    static BoxAgg fresh[BOX_MAX_AGGS];
    int n = 0;
    for (int s = 0; s < kEmuVirtualSlotCount && n < BOX_MAX_AGGS; s++) {
        if (ReadVirtualSlotKind(s) != EMU_SLOT_AGGREGATE) continue;
        BoxAgg* a = &fresh[n];
        memset(a, 0, sizeof(*a));
        if (!ReadVirtualSlotName(s, a->name, _countof(a->name)) || !a->name[0]) continue;
        if (!EmuAggregateReadMembersCsv(a->name, a->members, _countof(a->members))) continue;
        EmuAggregateReadMaster(a->name, a->master, _countof(a->master));
        a->was_qualified = -1;
        a->was_synced    = -1;
        // By name, else by the same members: a RENAME keeps the boxes, and
        // a sync that happens right after one is news, not a first reading.
        int prev = -1;
        for (int k = 0; k < g_box_n_aggs && prev < 0; k++) {
            if (_wcsicmp(g_box_aggs[k].name, a->name) == 0) prev = k;
        }
        for (int k = 0; k < g_box_n_aggs && prev < 0; k++) {
            if (_wcsicmp(g_box_aggs[k].members, a->members) == 0) prev = k;
        }
        if (prev >= 0) {
            const BoxAgg* o = &g_box_aggs[prev];
            a->was_qualified    = o->was_qualified;
            a->was_synced       = o->was_synced;
            a->master_gone_said = o->master_gone_said;
            a->quiet_sync       = o->quiet_sync;
            a->sync_said        = o->sync_said;
            a->master_gone_due  = o->master_gone_due;
            a->master_back_due  = o->master_back_due;
            a->master_back_ms   = o->master_back_ms;
            a->synced_due       = o->synced_due;
            a->synced_rate      = o->synced_rate;
            a->synced_outside   = o->synced_outside;
            wcsncpy_s(a->off_due, _countof(a->off_due), o->off_due, _TRUNCATE);
            // Per member by INDEX: only while the members are the same, in
            // the same order. A changed list starts over, saying nothing.
            if (_wcsicmp(o->members, a->members) == 0) {
                memcpy(a->lost_since, o->lost_since, sizeof(a->lost_since));
                memcpy(a->lost_said,  o->lost_said,  sizeof(a->lost_said));
                memcpy(a->lost_due,   o->lost_due,   sizeof(a->lost_due));
                memcpy(a->back_due,   o->back_due,   sizeof(a->back_due));
            }
        }
        n++;
    }
    memcpy(g_box_aggs, fresh, sizeof(fresh[0]) * (size_t)n);
    g_box_n_aggs = n;
}

// Which box each aggregate has a say over, this pass. A box whose say has
// just ended gets its own stored settings sent again.
static void BoxAggRoles(void) {
    for (int k = 0; k < g_box_n_aggs; k++) {
        EmusbkAggSyncView v;
        EmusbkAggSyncRead(NULL, g_box_aggs[k].members, g_box_aggs[k].master, &v);
        g_box_aggs[k].qualified = v.qualified;
    }
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        HubBox* b = &g_boxes[i];
        if (!b->hash || !b->present) continue;
        int agg = 0, master = 0;
        for (int k = 0; k < g_box_n_aggs && !agg; k++) {
            const BoxAgg* a = &g_box_aggs[k];
            if (!a->qualified) continue;
            wchar_t key[40];
            _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_HW_KEY_FMT_W, b->hash);
            if (!BoxCsvHas(a->members, key)) continue;
            agg    = k + 1;
            master = (_wcsicmp(a->master, key) == 0);
        }
        if (b->agg && !agg) {
            // THE SAY HAS ENDED: everything the store holds goes out again,
            // the clock first among it.
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: %ls no longer sets its clock - "
                           "its own settings again\n", b->hash, b->agg_name);
            b->fresh = 1;
            b->clock = -1;
            // A PARTNER RATE ENDS WITH THE SAY (2026-12-01). A member that
            // lost its input was put on its own clock at the partner rate
            // (THE FAILURE PASSED DOWN THE CHAIN), and only the say puts the
            // session's rate back ("input back"). The master switched off
            // ends the say while the slaves are on it: measured on a 4-box
            // chain, 0404 (3) was left at 44.1 kHz in a 48 kHz session, no
            // rule tracking it, and never read the signal again until it was
            // power-cycled. The session's rate goes back first, as on the way
            // back from any loss.
            if (b->forced_rid >= 0) {
                if (b->home_rid >= 0 && EmuBoxSetRateId(b->info.interface_path, b->home_rid) == 0) {
                    b->rate_id = b->home_rid;
                    EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: the partner rate ends with %ls's "
                                   "say - rate id %d again\n", b->hash, b->agg_name, b->home_rid);
                }
                b->forced_rid = -1;
                b->home_rid   = -1;
            }
            // Said here only when the aggregate is GONE, or the box left
            // it: an aggregate that stopped qualifying says so itself
            // (BoxAggNotices), for all its boxes at once.
            const int k = BoxAggFind(b->agg_name);
            wchar_t key[40];
            _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_HW_KEY_FMT_W, b->hash);
            if (k < 0) {
                HubClockNotice(b->agg_name,
                               L"The aggregate is gone: its boxes are back on their own "
                               L"clock settings.");
            } else if (!BoxCsvHas(g_box_aggs[k].members, key)) {
                HubClockNotice(b->agg_name,
                               L"A box left the aggregate: it is back on its own clock "
                               L"settings.");
            }
        }
        if (agg && (!b->agg || b->agg_master != master)) {
            b->agg_want      = -1;
            b->agg_sig_polls = 0;
            b->agg_quiet     = 0;
            b->agg_loop      = 0;
        }
        b->agg        = agg;
        b->agg_master = master;
        if (agg) wcsncpy_s(b->agg_name, _countof(b->agg_name), g_box_aggs[agg - 1].name, _TRUNCATE);
        else     b->agg_name[0] = L'\0';
    }
}

// The aggregate's clock for one box, after this pass's input reading.
static void BoxAggClock(HubBox* b) {
    if (!b->agg || !b->caps || !b->caps->supports_multi_clock) return;
    if (!b->spdif_read) return;            // no answer: no information, no change
    const unsigned rate = b->spdif_rate;
    if (rate && rate == b->agg_sig_rate) {
        if (b->agg_sig_polls < 100000) b->agg_sig_polls++;
    } else {
        b->agg_sig_rate  = rate;
        b->agg_sig_polls = rate ? 1 : 0;
    }

    const BoxAgg* a = &g_box_aggs[b->agg - 1];
    int want;
    if (!b->agg_master) {
        // FOLLOW THE MASTER: External once its signal has held, Internal
        // the moment it is gone.
        want = rate && (b->clock == 1 || b->agg_sig_polls >= BOX_HYSTERESIS);
    } else {
        if (!rate) { if (b->agg_quiet < 100000) b->agg_quiet++; }
        else         b->agg_quiet = 0;
        if (b->agg_loop && b->agg_quiet >= BOX_LOOP_QUIET) {
            b->agg_loop = 0;                // re-cabled: a new chance
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: master input quiet - loop guard re-armed\n",
                           b->hash);
        }
        if (b->clock == 1) {
            want = rate ? 1 : 0;
            if (!rate) {
                wchar_t lbl[40], text[300];
                BoxAggMemberLabel(a, b->hash, lbl, _countof(lbl));
                if (EmuTickMs() - b->agg_ext_ms < BOX_LOOP_MS) {
                    // Gone as soon as it was followed: nothing was making
                    // that clock but the boxes themselves.
                    b->agg_loop = 1;
                    // A tray balloon holds 256 characters, name included.
                    _snwprintf_s(text, _countof(text), _TRUNCATE,
                                 L"The master (%ls) stays on its own clock: the signal on its "
                                 L"S/PDIF IN was its own clock coming back through another box. "
                                 L"Connect only the master's OUT to the next box's IN.", lbl);
                } else {
                    _snwprintf_s(text, _countof(text), _TRUNCATE,
                                 L"The outside clock on the master's (%ls) S/PDIF input is gone. "
                                 L"The master is back on its own clock.", lbl);
                }
                HubClockNotice(a->name, text);
            }
        } else {
            want = rate && !b->agg_loop && b->agg_sig_polls >= BOX_OUTSIDE_POLLS;
            if (want) {
                b->agg_ext_ms = EmuTickMs();
                wchar_t lbl[40], text[300];
                BoxAggMemberLabel(a, b->hash, lbl, _countof(lbl));
                _snwprintf_s(text, _countof(text), _TRUNCATE,
                             L"The master (%ls) has a %u Hz signal on its S/PDIF input: it now "
                             L"follows that outside clock, and the whole aggregate with it.",
                             lbl, rate);
                HubClockNotice(a->name, text);
            }
        }
    }
    b->agg_want = want;

    // THE FAILURE PASSED DOWN THE CHAIN (owner, 2026-11-19). A slave that
    // loses its input during a session has to go to its own clock - External
    // with no input stops its S/PDIF transmitter until a power cycle (the
    // one-way door) - and its OUT then carries its own crystal at the
    // session's rate: the box cabled after it locks to that and reads synced,
    // on the wrong crystal (measured on a 4-box chain: never muted, 0.4 frames
    // a second adrift, 24 frames off for good). So the box that senses its
    // input failing runs at the PARTNER rate instead (44.1 <-> 48, 88.2 <->
    // 96: the same USB packet class): every box after it sees a wrong rate,
    // has no master's clock at the session's rate, and is muted by the rule
    // (EmusbkAggMemberHasClock). On a star nothing is cabled after it. Only
    // while a session streams the box - otherwise nothing is muted and the
    // idle rules own the rate. On the way back the session's rate goes first,
    // then External, so it locks at once; the boxes after it follow.
    int srate = 0;
    const int busy = !b->agg_master && !BoxIdleRate(b, &srate);
    if (b->forced_rid >= 0 && !busy) {
        b->forced_rid = -1;                 // the session ended: the idle rules take over
        b->home_rid   = -1;
    }
    if (!busy) {
        b->busy_since = 0;
    } else if (!b->busy_since) {
        b->busy_since = EmuTickMs();
    }
    // A SESSION'S FIRST SECONDS (2026-11-20): a session that starts at a new
    // rate re-rates the master, and its S/PDIF goes quiet while it does - a
    // slave caught in that moment read as one whose input had FAILED: sent to
    // Internal and the partner rate, it fell off the master's clock at the
    // start of an ordinary session (measured, 2 runs of 10 rate-change starts,
    // one slave and then two; the inputs jumped thousands of frames and the
    // session settled a transfer late). Inside BOX_START_GRACE_MS the slave
    // stays on External, as every slave does through a re-rate the poll does
    // not happen to catch, and re-locks by itself when the master's signal is
    // back. Selecting External with no input is the one-way door; staying on
    // it through a re-rate is what the box does anyway. Past the grace a lost
    // input is a loss, handled below.
    if (want == 0 && b->clock == 1 && busy && b->busy_since &&
        EmuTickMs() - b->busy_since < BOX_START_GRACE_MS) {
        return;
    }
    if (b->forced_rid >= 0 && want == 1 && rate && b->clock != 1 && b->home_rid >= 0) {
        if (EmuBoxSetRateId(b->info.interface_path, b->home_rid) == 0) {
            b->rate_id = b->home_rid;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: %ls member - input back, session rate "
                           "id %d again\n", b->hash, a->name, b->home_rid);
            b->forced_rid = -1;
            b->home_rid   = -1;
        } else {
            return;                         // not yet: External only at the session's rate
        }
    }

    if (want == b->clock) return;
    if (want == 1 && !rate) return;        // the one-way door: never External blind
    if (EmuBoxSetClockSource(b->info.interface_path, want) == 0) {
        b->clock = want;
        EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: %ls %s -> %s\n", b->hash, a->name,
                       b->agg_master ? "master" : "member", want ? "External" : "Internal");
        // Lost its input in a session: the partner rate, so the boxes after
        // it cannot take its own clock for the master's.
        const int home = busy ? EmuRateId(srate) : -1;
        // Not a box still JOINING (just switched on, its input settling): it
        // has carried nobody's clock yet, and forcing it made the boxes after
        // it bounce for 3 s as it came back (measured).
        if (want == 0 && busy && b->joined && home >= 0 && home <= 3 &&
            EmusbkAggSyncPossibleAt(srate) && b->forced_rid < 0) {
            const int partner = home ^ 1;
            if (EmuBoxSetRateId(b->info.interface_path, partner) == 0) {
                b->rate_id    = partner;
                b->forced_rid = partner;
                b->home_rid   = home;
                EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: %ls member lost its input at %d Hz - "
                               "own clock at the partner rate (id %d), so the boxes after it "
                               "lose the clock too\n", b->hash, a->name, srate, partner);
            }
        }
    }
}

// Why an aggregate is not synced, for the notice: the first member that
// is not where the rule needs it.
static void BoxAggWhy(const BoxAgg* a, const EmusbkAggSyncView* v, wchar_t* out, size_t cch) {
    out[0] = L'\0';
    for (int i = 0; i < v->n; i++) {
        wchar_t lbl[40];
        BoxAggMemberLabel(a, v->hash[i], lbl, _countof(lbl));
        switch (v->state[i]) {
        case EMU_AGG_MEMBER_ABSENT:
            _snwprintf_s(out, cch, _TRUNCATE, L"%ls is not connected", lbl); return;
        case EMU_AGG_MEMBER_NOT_0404:
            _snwprintf_s(out, cch, _TRUNCATE, L"%ls is not a 0404", lbl); return;
        case EMU_AGG_MEMBER_NO_SIGNAL:
            _snwprintf_s(out, cch, _TRUNCATE, L"%ls has no S/PDIF signal", lbl); return;
        case EMU_AGG_MEMBER_SIGNAL:
        case EMU_AGG_MEMBER_NOT_LOCKED:
            _snwprintf_s(out, cch, _TRUNCATE, L"%ls is not locked to it yet", lbl); return;
        default: break;
        }
    }
    _snwprintf_s(out, cch, _TRUNCATE, L"the boxes are not at one rate");
}

// SAY WHAT IS DUE, AS ONE NOTICE (2026-11-19). The notice record holds one
// message, the latest winning, and the panel takes it every 2 s: two posts
// in a row lose the first - measured, "the master is back" was overwritten
// by the sync notice 0.8 s later, and a chain failing box after box would
// keep only its last. So at most one post per BOX_NOTICE_GAP_MS, for one
// aggregate, gathering everything due for it in words that fit a balloon
// (256 characters with the name); what does not fit waits for the next.
static void BoxAggNoticeFlush(unsigned long long now) {
    if (g_box_notice_ms && now - g_box_notice_ms < BOX_NOTICE_GAP_MS) return;
    for (int k = 0; k < g_box_n_aggs; k++) {
        BoxAgg* a = &g_box_aggs[k];
        wchar_t text[230];
        size_t  used = 0;
        text[0] = L'\0';
        // Appends one sentence if it fits; 1 = it is in.
        auto add = [&](const wchar_t* s) -> int {
            const size_t l = wcslen(s);
            if (!l || used + (used ? 1 : 0) + l >= _countof(text)) return 0;
            if (used) text[used++] = L' ';
            wcscpy_s(text + used, _countof(text) - used, s);
            used += l;
            return 1;
        };
        wchar_t mlbl[40], s[230];
        BoxAggMemberLabel(a, EmusbkHwKeyHash(a->master), mlbl, _countof(mlbl));

        if (a->master_gone_due) {
            _snwprintf_s(s, _countof(s), _TRUNCATE,
                         L"The master (%ls) is not connected: the aggregate is silent until it "
                         L"is back.", mlbl);
            if (add(s)) a->master_gone_due = 0;
        }
        // The master back: folded into the sync that follows it, if that
        // comes within a few seconds.
        if (a->master_back_due && (a->synced_due || now - a->master_back_ms >= 5000u)) {
            if (a->synced_due) {
                _snwprintf_s(s, _countof(s), _TRUNCATE,
                             L"The master (%ls) is back: every box runs on its clock again, "
                             L"%d Hz.", mlbl, a->synced_rate);
            } else {
                _snwprintf_s(s, _countof(s), _TRUNCATE,
                             L"The master (%ls) is back: the boxes that lock to it play again.",
                             mlbl);
            }
            if (add(s)) { a->master_back_due = 0; a->synced_due = 0; }
        }
        // The members, by why: one sentence per reason, naming them all.
        static const struct { int why; const wchar_t* head; } kWhy[] = {
            { -1, L"Not connected, muted until it is back:" },
            { EMU_AGG_MEMBER_NO_SIGNAL,
              L"No S/PDIF signal, muted until it locks again - check the cable:" },
            { 0, L"Not locked to the master's clock, muted until it is:" },
        };
        int any_lost = 0;
        for (int w = 0; w < (int)_countof(kWhy); w++) {
            int n = 0;
            size_t sl = 0;
            sl = (size_t)_snwprintf_s(s, _countof(s), _TRUNCATE, L"%ls", kWhy[w].head);
            for (int i = 0; i < EMUSBK_MAX_DESTINATIONS; i++) {
                const int d = a->lost_due[i];
                if (!d) continue;
                const int match = kWhy[w].why == 0
                    ? (d != -1 && d != EMU_AGG_MEMBER_NO_SIGNAL) : (d == kWhy[w].why);
                if (!match) continue;
                _snwprintf_s(s + sl, _countof(s) - sl, _TRUNCATE, L"%ls the 0404 on %d/%d",
                             n ? L"," : L"", i * 2 + 1, i * 2 + 2);
                sl = wcslen(s);
                n++;
            }
            if (!n) continue;
            wcsncat_s(s, _countof(s), L".", _TRUNCATE);
            if (!add(s)) continue;
            any_lost = 1;
            for (int i = 0; i < EMUSBK_MAX_DESTINATIONS; i++) {
                const int d = a->lost_due[i];
                if (!d) continue;
                const int match = kWhy[w].why == 0
                    ? (d != -1 && d != EMU_AGG_MEMBER_NO_SIGNAL) : (d == kWhy[w].why);
                if (match) a->lost_due[i] = 0;
            }
        }
        if (any_lost && !a->master_gone_said) add(L"The other boxes stay on the master's clock.");
        {
            int n = 0;
            size_t sl = (size_t)_snwprintf_s(s, _countof(s), _TRUNCATE,
                                             L"On the master's clock again and playing:");
            for (int i = 0; i < EMUSBK_MAX_DESTINATIONS; i++) {
                if (!a->back_due[i]) continue;
                _snwprintf_s(s + sl, _countof(s) - sl, _TRUNCATE, L"%ls the 0404 on %d/%d",
                             n ? L"," : L"", i * 2 + 1, i * 2 + 2);
                sl = wcslen(s);
                n++;
            }
            if (n) {
                wcsncat_s(s, _countof(s), L".", _TRUNCATE);
                if (add(s)) memset(a->back_due, 0, sizeof(a->back_due));
            }
        }
        if (a->synced_due && !a->master_back_due) {
            _snwprintf_s(s, _countof(s), _TRUNCATE,
                         L"Hardware sync: every box runs on the clock of the master (%ls)%ls, "
                         L"%d Hz. Nothing is resampled.", mlbl,
                         a->synced_outside ? L", which follows an outside source" : L"",
                         a->synced_rate);
            if (add(s)) a->synced_due = 0;
        }
        if (a->off_due[0] && add(a->off_due)) a->off_due[0] = L'\0';

        if (used) {
            HubClockNotice(a->name, text);
            g_box_notice_ms = now ? now : 1;
            return;                                  // one post per gap
        }
    }
}

// What changed this pass, said once. Not on the first evaluation after the
// service starts: a state that was already true is not news.
//
// HARDWARE MODE NEVER FALLS BACK (owner, 2026-11-19): a box without the
// master's clock is muted, and the person is told WHICH box, so it can be
// fixed by hand - after BOX_LOST_NOTICE_MS, so a rate change's re-lock is
// not announced - and told again when it plays. The master gone is the
// aggregate silent, said once, and its return too.
static void BoxAggNotices(void) {
    const int warm = (g_box_warm >= BOX_NOTICE_WARMUP);
    if (!warm) g_box_warm++;
    const unsigned long long now = EmuTickMs();
    for (int k = 0; k < g_box_n_aggs; k++) {
        BoxAgg* a = &g_box_aggs[k];
        EmusbkAggSyncView v;
        const int synced = EmusbkAggSyncRead(a->name, a->members, a->master, &v);
        if (!warm) {
            a->was_synced    = synced;
            a->was_qualified = v.qualified;
            // Synced already when the service started: that sync is not news,
            // and neither is its next return (a rate change's re-lock) - it
            // used to be announced, the first "said" never having been set.
            if (synced) a->sync_said = 1;
            continue;
        }
        wchar_t why[120];
        const int master_gone = v.hw_mode && v.master >= 0 && !v.have[v.master];

        // THE MASTER: gone, and back.
        if (master_gone && !a->master_gone_said && a->was_qualified > 0) {
            a->master_gone_said = 1;
            a->master_gone_due  = 1;
            a->master_back_due  = 0;
        } else if (!master_gone && a->master_gone_said) {
            a->master_gone_said = 0;
            a->master_back_due  = 1;
            a->master_back_ms   = now;
        }

        // EACH SLAVE: without the master's clock, and back. Only while the
        // master is there (its absence is said, once, for all).
        for (int i = 0; i < v.n && i < EMUSBK_MAX_DESTINATIONS; i++) {
            if (i == v.master) continue;
            if (!v.qualified) {
                a->lost_since[i] = 0;
                a->lost_said[i]  = 0;
                a->lost_due[i]   = 0;
                a->back_due[i]   = 0;
                continue;
            }
            if (v.state[i] == EMU_AGG_MEMBER_SYNCED) {
                if (a->lost_said[i]) {
                    // Said lost, not said yet: say neither.
                    if (a->lost_due[i]) a->lost_due[i] = 0;
                    else                a->back_due[i] = 1;
                }
                a->lost_since[i] = 0;
                a->lost_said[i]  = 0;
                continue;
            }
            // Just switched on and still locking: not a failure (yet).
            if (v.have[i] && v.row[i].joining) continue;
            if (!a->lost_since[i]) a->lost_since[i] = now ? now : 1;
            if (a->lost_said[i] || now - a->lost_since[i] < BOX_LOST_NOTICE_MS) continue;
            a->lost_said[i] = 1;
            a->lost_due[i]  = v.state[i] ? v.state[i] : -1;   // ABSENT is 0
            a->back_due[i]  = 0;
            a->quiet_sync   = 1;
        }

        // SYNC AS A WHOLE: said when it first holds (cabling done), not when
        // a box announced lost comes back - that one says so itself.
        if (!v.qualified) a->sync_said = 0;     // the mode or the master gone: a new start
        if (a->was_synced >= 0 && synced && !a->was_synced) {
            if (!a->quiet_sync && (!a->sync_said || a->master_back_due)) {
                a->synced_due     = 1;
                a->synced_rate    = v.rate_hz;
                a->synced_outside = v.state[v.master] == EMU_AGG_MEMBER_MASTER_OUTSIDE;
                a->sync_said      = 1;
            }
            a->quiet_sync = 0;
        }

        // THE MODE ENDED by the person's choice or a member that is not a
        // 0404 - the software clock, rightly. (The master merely gone keeps
        // the mode: said above.)
        if (a->was_qualified > 0 && !v.qualified && !master_gone) {
            if (v.master < 0) {
                wcsncpy_s(why, _countof(why), L"the aggregate was set to the software clock",
                          _TRUNCATE);
            } else {
                BoxAggWhy(a, &v, why, _countof(why));
            }
            _snwprintf_s(a->off_due, _countof(a->off_due), _TRUNCATE,
                         L"Hardware sync is off - %ls. The boxes are back on their own clock "
                         L"settings; the aggregate runs on the software clock.", why);
        }
        a->was_synced    = synced;
        a->was_qualified = v.qualified;
    }
    BoxAggNoticeFlush(now);
}

// THE SLAVES GO WITH THE MASTER (owner, 2026-10-24). When the master of a
// hardware-synced aggregate is sent a new rate on Internal - its stored
// rate coming back after a stream, or a changed store - its S/PDIF output
// changes rate, and each slave on External used to follow only through
// auto-sync: the new input rate held for BOX_HYSTERESIS polls, then sent.
// For those ~0.8 s the slave ran at the old rate on a new input and read
// "not locked" - seen as a sync loss at every playback stop.
//
// So the same rate goes to the slaves in the same pass: what auto-sync
// would send a moment later, sent now, under auto-sync's own conditions -
// a slave that is following (External), answering, idle (a stream's rate
// is its own), and not in four-channel mode above 96 kHz (no such alt).
// One that is not gets auto-sync as before. Like auto-sync this writes the
// wire, never the store.
static void BoxAggSlavesFollow(const HubBox* m, int rid, int hz) {
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        HubBox* s = &g_boxes[i];
        if (s == m || !s->hash || !s->present || s->agg != m->agg) continue;
        if (BoxFwHeld(s)) continue;               // being flashed: nothing goes to it
        if (!s->caps || !s->caps->supports_multi_clock || s->clock != 1) continue;
        if (s->skip > 0 || !s->spdif_read) continue;
        if (s->out_ch == 4 && hz > 96000) continue;
        if (!BoxIdle(s)) continue;
        if (EmuBoxSetRateId(s->info.interface_path, rid) == 0) {
            s->rate_id     = rid;
            s->sync_stable = 0;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: rate id -> %d with its master "
                           "(%ls)\n", s->hash, rid, m->agg_name);
        }
    }
}

// The three plain controls - headphone source, soft limit, S/PDIF format -
// sent when the store differs from what was sent, or all of them (`force`) on
// a fresh connection. What was sent is recorded only on success, so a control
// whose send failed stays unknown (-1).
static void BoxSendControls(HubBox* b, int force) {
    const wchar_t* path = b->info.interface_path;
    if (b->caps->supports_hp_source) {
        const int want = BoxStored01(b, L"HeadphoneSource", 0);
        if ((force || want != b->hp) && EmuBoxSetHeadphoneSource(path, want) == 0) {
            b->hp = want;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: headphone source -> %s\n",
                           b->hash, want ? "Aux 3/4" : "Main Out 1/2");
        }
    }
    if (b->caps->supports_soft_limit) {
        const int want = BoxStored01(b, L"SoftLimit", 0);
        if ((force || want != b->limit) && EmuBoxSetSoftLimit(path, want) == 0) {
            b->limit = want;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: soft limit -> %d\n", b->hash, want);
        }
    }
    if (b->caps->supports_spdif_format) {
        const int want = BoxStored01(b, L"SpdifFormat", 0);
        if ((force || want != b->spdif_fmt) && EmuBoxSetSpdifFormat(path, want) == 0) {
            b->spdif_fmt = want;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: S/PDIF format -> %s\n",
                           b->hash, want ? "AES PRO" : "S/PDIF");
        }
    }
}

// A plain control the box has not taken yet: its send failed, so what it
// holds is unknown - on a box that has just been plugged in, its power-up
// default rather than the user's setting.
static int BoxControlsPending(const HubBox* b) {
    return b->caps &&
           ((b->caps->supports_hp_source    && b->hp        < 0) ||
            (b->caps->supports_soft_limit   && b->limit     < 0) ||
            (b->caps->supports_spdif_format && b->spdif_fmt < 0));
}

// THE FIRMWARE VERSION, once per connection (suite split 5c): the settings
// page's About tab shows it from the status block instead of reading the box
// itself, as Linux's hubd reads it once when a box comes up. One vendor
// read, device-to-host (engine/emusbk_fwinfo.h) - safe beside a stream, like
// the S/PDIF reads. A read that fails is tried on the next two passes too,
// then given up (EMU_BOX_FW_FAILED): this is information, never a gate.
// The caller makes it the pass's FIRST request and ends the pass if it was
// slow, so it is never a second timeout in one pass.
#define BOX_FW_TRIES 3
static void BoxReadFirmware(HubBox* b) {
    EmuFirmwareInfo fw;
    if (EmuBoxReadFirmware(b->info.interface_path, &fw) == 0 && fw.valid) {
        b->fw_raw   = (LONG)(((unsigned long)(fw.date_raw & 0xFFFFu) << 16) |
                             (unsigned long)(fw.version_raw & 0xFFFFu));
        b->fw_state = EMU_BOX_FW_READ;
        EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: firmware %d.%02d\n",
                       b->hash, fw.major, fw.minor);
    } else if (++b->fw_tries >= BOX_FW_TRIES) {
        b->fw_state = EMU_BOX_FW_FAILED;
        EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: firmware not readable\n", b->hash);
    }
}

// A plain control whose send failed is SENT AGAIN on the next pass, and every
// pass until the box takes it (2026-10-29). BoxApply runs only on a fresh
// connection, a store change or a stream ending, and a fresh connection is
// cleared after one try - so a send that failed right after a replug (the
// box just booted, a stream opening on it in the same second) was never
// retried: a 0204 replugged under a playing bridge kept its power-up
// headphone source, the headphones stayed silent, and only a stop/play (a
// stream ending) put it right. The clock and the rate keep their own rules.
static void BoxRetryControls(HubBox* b) {
    if (!b->fresh && BoxControlsPending(b)) BoxSendControls(b, 0);
}

// The four controls: sent when the store differs from what was sent, and all
// of them on a fresh connection.
static void BoxApply(HubBox* b, int store_changed) {
    if (!b->caps || !(store_changed || b->fresh)) return;
    const wchar_t* path  = b->info.interface_path;
    const int      force = b->fresh;

    b->auto_sync   = BoxStored01(b, L"AutoSyncSpdif", 1);   // the driver's default: on
    b->out_ch      = BoxStoredDword(b, L"OutputChannels", 2);
    b->stored_rate = BoxStoredDword(b, L"SampleRate", 0);

    BoxSendControls(b, force);
    // External with no answer from the box: nothing is known about the input,
    // so neither refuse (that rewrites the user's store) nor send External
    // (that is the one-way door if the cable is in fact empty). The clock is
    // left for a pass that can read the input: b->clock keeps its value, so
    // the periodic store re-read tries again.
    //
    // An aggregate's box: BoxAggClock sends its clock, not the store.
    const int clock_unknown = b->caps->supports_multi_clock && !b->spdif_read &&
                              BoxStored01(b, L"ClockSource", 0) == 1;
    if (b->caps->supports_multi_clock && !clock_unknown && !b->agg) {
        int want = BoxStored01(b, L"ClockSource", 0);
        // PushClockSource's refusal, on this pass's own reading of the input.
        if (want == 1 && !(b->spdif_read && b->spdif_rate != 0)) {
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: REFUSING External clock: no S/PDIF "
                           "signal - staying Internal\n", b->hash);
            (void)EmuSettingsSetDword(EMU_SETTINGS_USER, b->key, L"ClockSource", 0);
            want = 0;
        }
        if ((force || want != b->clock) && EmuBoxSetClockSource(path, want) == 0) {
            b->clock = want;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: sync source -> %s\n",
                           b->hash, want ? "External" : "Internal");
        }
    }

    // THE RATE ON INTERNAL: the store is the user's rate, and the box follows
    // it - on connect, on a change, and on the way back from External (the
    // last rate sent was then the source's, so the stored one differs from
    // it). Every model has the rate register, so this is not 0404-only.
    //
    // NOTHING ON EXTERNAL. The store holds the user's INTERNAL rate there,
    // not an instruction: pushing it at a slaved box fought auto-sync into a
    // 48000 <-> 44100 oscillation when auto-sync stopped writing the store
    // (2026-09-22). On External the rate comes from auto-sync and the page's
    // one-shot, and from nowhere else. "External" is judged by the STORE as
    // well as by what was sent, so a box whose External is still pending
    // (unanswered, above) is not handed the Internal rate meanwhile.
    //
    // Only while nothing streams the box: a stream's rate is its own. Not
    // sent is not recorded, so the periodic store re-read tries again once
    // the box is idle. A box a stream left at another rate comes back through
    // the loop's busy -> idle edge, which forgets the rate last sent: the
    // stream changed the box's rate without changing `rate_id`.
    // An aggregate's box is "External" by what the aggregate wants, not by
    // the store.
    const int stored_external = b->caps->supports_multi_clock &&
                                (b->agg ? b->agg_want == 1
                                        : BoxStored01(b, L"ClockSource", 0) == 1);
    if (!stored_external && b->clock != 1) {
        const int rid = EmuRateId(b->stored_rate);
        // A SESSION'S RATE KEPT (the loop) stands until the store's rate is
        // changed - or the box is fresh: connected again, or its aggregate's
        // say ended.
        if (b->keep_store_rid >= 0 && (force || rid != b->keep_store_rid)) {
            b->keep_store_rid = -1;
        }
        if (rid >= 0 && b->keep_store_rid < 0 && (force || rid != b->rate_id) && BoxIdle(b) &&
            EmuBoxSetRateId(path, rid) == 0) {
            b->rate_id = rid;
            EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: rate id -> %d (stored rate, Internal)\n",
                           b->hash, rid);
            if (b->agg && b->agg_master) BoxAggSlavesFollow(b, rid, b->stored_rate);
        }
    }
    b->fresh = 0;
}

// OnSpdifAutoSync, for a box nobody streams: on External with auto-sync on,
// a signal present, the box NOT locked (derived - there is no lock bit), and
// the same rate for three polls, send that rate so the box locks. Re-fires
// every three polls while it still does not lock, as the watcher does.
//
// THE WIRE, NOT THE STORE: the stored SampleRate is the user's rate for
// Internal and is never overwritten with the source's (owner's rule,
// 2026-09-22). This is safe now only because nothing pushes the store at a
// box on External (BoxApply) - the two used to agree only because this
// wrote the store, and removing one without the other deadlocked the box.
static void BoxAutoSync(HubBox* b) {
    if (!b->caps || !b->caps->supports_multi_clock) return;
    // An aggregate's box on External ALWAYS follows its input's rate: the
    // aggregate put it there to run on the master's clock, which is not a
    // choice the user's Auto-sync box was ever asked about.
    if (!(b->clock == 1 && (b->auto_sync == 1 || b->agg) &&
          b->spdif_rate != 0 && !b->spdif_locked)) {
        b->sync_rate   = b->spdif_rate;
        b->sync_stable = 0;
        return;
    }
    if (b->spdif_rate == b->sync_rate) {
        if (b->sync_stable < BOX_HYSTERESIS) b->sync_stable++;
    } else {
        b->sync_rate   = b->spdif_rate;
        b->sync_stable = 1;
    }
    if (b->sync_stable < BOX_HYSTERESIS) return;
    const int rid = EmuRateId((int)b->spdif_rate);
    if (rid < 0) return;
    b->sync_stable = 0;
    // canSampleRate's guard: four-channel mode has no alt above 96 kHz.
    if (b->out_ch == 4 && b->spdif_rate > 96000) return;
    if (!BoxIdle(b)) return;
    if (EmuBoxSetRateId(b->info.interface_path, rid) == 0) b->rate_id = rid;
    EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: auto-sync to S/PDIF %u Hz (rate id %d)\n",
                   b->hash, b->spdif_rate, rid);
}

// ---------------------------------------------------------------------
// The page's Apply on External: ONE attempt at lock (EmusbkHubBoxRateOneShot).
//
// Written by the service's pipe thread, drained by the box thread - the only
// state here that two threads touch, hence the lock. One slot per box: a
// second Apply before the first was sent replaces it, which is what the user
// meant. A request older than BOX_ONESHOT_MAX_MS is dropped rather than
// sent - normally one is taken within a pass (250 ms), and one that waited
// out a backed-off box would otherwise fire seconds after the click.
// ---------------------------------------------------------------------
#define BOX_ONESHOT_MAX_MS 1000u

typedef struct BoxOneShot {
    unsigned int       hash;       // 0 = free
    int                rate_hz;
    unsigned long long since_ms;
} BoxOneShot;

static EmuRwLock  g_oneshot_lock = EMU_RWLOCK_INIT;
static BoxOneShot g_oneshot[EMUSBK_MAX_DEVICES];

extern "C" EMUSBK_HUB_API int __cdecl EmusbkHubBoxRateOneShot(const wchar_t* instance_id,
                                                              int rate_hz) {
    if (!instance_id || !instance_id[0] || EmuRateId(rate_hz) < 0) return -1;
    if (!EmuThreadValid(&g_box_thread)) return -2;
    const unsigned int h = EmuFnv1aHashW(instance_id);
    if (!h) return -1;
    int queued = 0;
    EmuRwLockEnterExclusive(&g_oneshot_lock);
    // Same box first, then a free slot - where a request nobody took in time
    // (its box was unplugged, or backed off) counts as free, so the table
    // cannot silt up with them.
    const unsigned long long now = EmuTickMs();
    for (int pass = 0; pass < 2 && !queued; pass++) {
        for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
            BoxOneShot* s = &g_oneshot[i];
            const int free_slot = s->hash == 0 || now - s->since_ms > BOX_ONESHOT_MAX_MS;
            if (pass == 0 ? s->hash != h : !free_slot) continue;
            s->hash     = h;
            s->rate_hz  = rate_hz;
            s->since_ms = now;
            queued = 1;
            break;
        }
    }
    EmuRwLockLeaveExclusive(&g_oneshot_lock);
    return queued ? 0 : -2;
}

// This box's pending one-shot, if any and still fresh; 0 = none. `take`
// removes it (a stale one is removed either way).
static int BoxOneShotFor(unsigned int hash, int take) {
    int hz = 0;
    EmuRwLockEnterExclusive(&g_oneshot_lock);
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        BoxOneShot* s = &g_oneshot[i];
        if (s->hash != hash) continue;
        const int fresh = EmuTickMs() - s->since_ms <= BOX_ONESHOT_MAX_MS;
        if (fresh) hz = s->rate_hz;
        if (take || !fresh) memset(s, 0, sizeof(*s));
        break;
    }
    EmuRwLockLeaveExclusive(&g_oneshot_lock);
    return hz;
}

// Send it - once, and only where it means something: an S/PDIF box that is
// on External (as sent) and held by nothing. Anywhere else it is dropped;
// the page shows the result (locked or not) from the status block, and
// nothing retries. Never writes the store.
//
// WAITS, rather than drops, while External is STORED but not yet sent. The
// page's Apply writes ClockSource=1 and then queues the one-shot; nothing
// orders the registry notification against the pipe, so this pass may see
// the request before BoxApply has seen the new clock. Dropping it there
// would lose the one attempt the user asked for. BOX_ONESHOT_MAX_MS bounds
// the wait - and a refused External puts the store back to 0, which ends it.
static void BoxApplyOneShot(HubBox* b) {
    if (!BoxOneShotFor(b->hash, 0)) return;
    if (b->caps && b->caps->supports_multi_clock && b->clock != 1 &&
        BoxStored01(b, L"ClockSource", 0) == 1) {
        return;                                   // External on its way: next pass
    }
    const int hz = BoxOneShotFor(b->hash, 1);
    if (!hz) return;
    const int rid = EmuRateId(hz);
    if (rid < 0 || !b->caps || !b->caps->supports_multi_clock || b->clock != 1 ||
        (b->out_ch == 4 && hz > 96000)) {
        EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: one-shot %d Hz dropped (not External)\n",
                       b->hash, hz);
        return;
    }
    // HELD: something plays the box, and nothing re-rates a box under the
    // stream that holds it (BoxIdle). Not an error - but the Apply that asked
    // would look like it did nothing, so the tray says why (owner,
    // 2026-11-01).
    if (!BoxIdle(b)) {
        EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: one-shot %d Hz not tried (held)\n",
                       b->hash, hz);
        wchar_t hk[32], text[200];
        EmuHwKeyW(b->hash, hk, _countof(hk));
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"it is in use, so %d Hz was not tried. Stop what plays it, "
                     L"then apply again.", hz);
        EmuNoticePost(EMU_HOST_NOTICE_RATE, hk, L"emusbk", text);
        return;
    }
    if (EmuBoxSetRateId(b->info.interface_path, rid) == 0) b->rate_id = rid;
    EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: one-shot rate id -> %d (%d Hz)\n",
                   b->hash, rid, hz);
}

static LONG BoxBlockBegin(EmusbkBoxStatusBlock* blk) {
    const LONG odd = (LONG)((ULONG)blk->seq | 1u);
    InterlockedExchange(&blk->seq, odd);
    return odd;
}
static void BoxBlockCommit(EmusbkBoxStatusBlock* blk, LONG odd) {
    InterlockedExchange(&blk->seq, (LONG)((ULONG)odd + 1u));
}

static void BoxPublish(void) {
    if (!g_box_blk) {
        if (!EmuShmCreate(&g_box_map, EMUSBK_BOX_STATUS_MAP_NAME,
                          sizeof(EmusbkBoxStatusBlock), NULL)) return;
        EmusbkBoxStatusBlock* nb = (EmusbkBoxStatusBlock*)
            EmuShmMap(&g_box_map, sizeof(EmusbkBoxStatusBlock), 1);
        if (!nb) {
            EmuShmClose(&g_box_map);
            return;
        }
        // Clear what an earlier hub left - everything but `seq`.
        const LONG odd = BoxBlockBegin(nb);
        memset((char*)nb + sizeof(nb->seq), 0, sizeof(*nb) - sizeof(nb->seq));
        BoxBlockCommit(nb, odd);
        g_box_blk       = nb;
        g_box_heartbeat = 0;
    }

    EmusbkBoxStatusRow rows[EMUSBK_MAX_DEVICES];
    memset(rows, 0, sizeof(rows));
    LONG not_answering = 0;
    const unsigned long long now = EmuTickMs();
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        HubBox* b = &g_boxes[i];
        if (!b->hash || !b->present) continue;
        // JOINED once External and locked - the reading published below, so
        // every reader sees the two facts together - or once the grace is
        // over: a member that never locks then counts, as not synced.
        if (!b->joined &&
            (EmuExternalRateHz(b->clock == 1, b->spdif_read != 0, b->spdif_rate,
                               b->spdif_locked != 0) != 0 ||
             now - b->connect_ms >= (unsigned long long)EMU_AGG_JOIN_GRACE_MS)) {
            b->joined = 1;
        }
        rows[i].dev_hash      = b->hash;
        rows[i].pid           = (LONG)b->info.pid;
        const int watched     = b->caps && b->caps->supports_multi_clock;
        rows[i].spdif_read    = watched ? b->spdif_read : 0;
        rows[i].spdif_rate_hz = watched ? (LONG)b->spdif_rate : 0;
        rows[i].spdif_locked  = watched ? b->spdif_locked : 0;
        rows[i].clock_sent    = b->clock;
        rows[i].fw_state      = b->fw_state;
        rows[i].fw_raw        = (b->fw_state == EMU_BOX_FW_READ) ? b->fw_raw : 0;
        rows[i].joining       = !b->joined;
        if (b->slow > 0) not_answering |= (LONG)(1u << i);
    }

    EmusbkBoxStatusBlock* blk = g_box_blk;
    g_box_heartbeat = (LONG)((ULONG)g_box_heartbeat + 1u);
    const LONG odd = BoxBlockBegin(blk);
    blk->magic           = EMUSBK_BOX_STATUS_MAGIC;
    blk->publisher_pid   = (LONG)EmuProcessId();
    blk->heartbeat       = g_box_heartbeat;
    blk->n_rows          = (LONG)EMUSBK_MAX_DEVICES;
    blk->row_size        = (LONG)sizeof(EmusbkBoxStatusRow);
    blk->publish_tick_ms = EmuTickMs();
    blk->not_answering   = not_answering;
    memcpy(blk->row, rows, sizeof(rows));
    BoxBlockCommit(blk, odd);
}

// A box skipped or cut short this pass publishes as NOT READ - never as the
// reading it had before it stopped answering.
static void BoxNotRead(HubBox* b) {
    b->spdif_read   = 0;
    b->spdif_rate   = 0;
    b->spdif_locked = 0;
}

// This box's pass was slow: back it off (4, 8, 16, then 32 passes), and
// publish NOW. The slow pass has eaten into the status block's staleness
// window; publishing here restarts it, so a second box that is also dead
// later in the same pass cannot add its timeout to this one's.
static void BoxBackOff(HubBox* b, unsigned long long took_ms) {
    (void)took_ms;                     // only the debug print reads it
    const int shift = b->slow < BOX_BACKOFF_MAX_SHIFT ? b->slow : BOX_BACKOFF_MAX_SHIFT;
    b->slow++;
    b->skip = 4 << shift;
    EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: not answering (%llu ms) - skipping %d passes\n",
                   b->hash, took_ms, b->skip);
    BoxPublish();
}

static void BoxPublishClose(void) {
    EmusbkBoxStatusBlock* blk = g_box_blk;
    if (!blk) return;
    // Withdrawn before unmapping: a reader still holding the section must
    // not go on seeing a signal nobody is watching.
    const LONG odd = BoxBlockBegin(blk);
    blk->magic = 0;
    BoxBlockCommit(blk, odd);
    g_box_blk = NULL;
    EmuShmClose(&g_box_map);
}

static EMU_THREAD_PROC(HubBoxProc) {
    (void)arg;
    EmuSettingsWatch watch;
    memset(&watch, 0, sizeof(watch));
    (void)EmuSettingsWatchArm(&watch, EMU_SETTINGS_USER, BOX_KEY_ROOT);

    for (unsigned tick = 0;; tick++) {
        if ((tick % BOX_ENUM_TICKS) == 0) {
            BoxEnumerate();
            BoxAggRefresh();
        }
        // Which aggregate sets which box's clock: on the reading the last
        // pass published, the same one every other reader of the rule sees.
        BoxAggRoles();
        // `||` short-circuits past the watch on a periodic pass; its event
        // stays set and is taken on the next one, which only re-reads once more.
        const int store_changed = (tick % BOX_STORE_TICKS) == 0 ||
            EmuSettingsWatchChanged(&watch, EMU_SETTINGS_USER, BOX_KEY_ROOT);
        for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
            HubBox* b = &g_boxes[i];
            if (!b->hash || !b->present) continue;
            // BEING FLASHED (BoxFwHeld): not a single request, read or
            // write, until the update lets go - its control pipe is the
            // flashing's alone. Then the box comes back from a reboot at its
            // power-up defaults, so everything is forgotten and sent again,
            // exactly as for a box just plugged in.
            if (BoxFwHeld(b)) {
                b->fw_held = 1;
                BoxNotRead(b);
                continue;
            }
            if (b->fw_held) {
                b->fw_held        = 0;
                b->fresh          = 1;
                b->hp = b->spdif_fmt = b->limit = b->clock = b->rate_id = -1;
                b->keep_store_rid = -1;
                b->skip           = 0;
                b->slow           = 0;
                // The update may have changed it: read it again.
                b->fw_state       = EMU_BOX_FW_NOT_YET;
                b->fw_tries       = 0;
                b->fw_raw         = 0;
                // Back from a reboot: it joins again, like a box plugged in.
                b->connect_ms     = EmuTickMs();
                b->joined         = 0;
                b->forced_rid     = -1;
                b->home_rid       = -1;
            }
            // A box that is not answering is left alone for a while. The
            // loop is serial, so one box timing out at 1 s per request used
            // to stretch EVERY box's pass to ~2.3 s - past the status block's
            // 1.5 s staleness cut, so every reader saw no row at all and the
            // settings page said "hub service not running" (2026-09-22).
            // While skipped it publishes as not read; its sends wait for it
            // to answer again, and the periodic store re-read retries them.
            if (b->skip > 0) {
                b->skip--;
                BoxNotRead(b);
                continue;
            }
            const unsigned long long t0 = EmuTickMs();
            // The firmware version, until it has been read (or given up): as
            // this pass's FIRST request, and a slow answer ends the pass like
            // the probe below, so it never adds a second timeout.
            if (b->fw_state == EMU_BOX_FW_NOT_YET) {
                BoxReadFirmware(b);
                if (EmuTickMs() - t0 >= BOX_SLOW_MS) {
                    BoxNotRead(b);
                    BoxBackOff(b, EmuTickMs() - t0);
                    continue;
                }
            }
            // AT MOST ONE TIMEOUT PER PASS. A dead box costs 1 s per request,
            // and a pass of 1 s + the 250 ms wait still publishes inside the
            // 1.5 s staleness cut; two requests do not. The S/PDIF read makes
            // two and the sends up to four more, so a multi-clock box is first
            // asked ONE question - the rate register the read starts with -
            // and a slow answer ends its pass there. The retries while backed
            // off are this probe too. (A box with no S/PDIF input makes at most
            // one request per pass already: its only traffic is a changed
            // control, one per model.)
            if (b->caps && b->caps->supports_multi_clock) {
                unsigned char probe[4];
                (void)EngineGetExtensionUnit(b->info.interface_path, 14, 0x01, probe, sizeof(probe));
                if (EmuTickMs() - t0 >= BOX_SLOW_MS) {
                    BoxNotRead(b);
                    BoxBackOff(b, EmuTickMs() - t0);
                    continue;
                }
                BoxPollSpdif(b);
                BoxSignalGuard(b);
                BoxAggClock(b);
            }
            // A STREAM THAT ENDED LEFT ITS RATE BEHIND. Opening a stream sets
            // the box's rate through the engine, not through here, so `rate_id`
            // - what THIS thread last sent - still matched the store and the
            // box stayed at the stream's rate: measured, two 0404s left at
            // 192 kHz by an aggregate session, S/PDIF off and so no hardware
            // sync, until the next session at another rate (2026-10-22). On
            // the busy -> idle edge the record is dropped and the store's rate
            // sent again - on Internal only, as BoxApply always does; a box on
            // External (an aggregate's slave) follows its input as before.
            //
            // Not on the edge itself: only once the box has STAYED idle for
            // BOX_REIDLE_MS. A host resetting for a new rate (stop, dispose,
            // setSampleRate, create, start) leaves the box looking idle until
            // its start() has opened the engine at the new rate and only then
            // claims it - a send landing there would put the store's rate
            // under the host's fresh stream.
            //
            // EXCEPT A HARDWARE-SYNC AGGREGATE'S BOX AFTER A SESSION AT 96 kHz
            // OR BELOW (owner, 2026-10-29): it keeps the session's rate. Sent
            // back to the store, every stop/start at another rate re-rated the
            // whole S/PDIF chain at the next start, and the last box of a
            // three-0404 chain - its upstream re-locking first - stopped
            // streaming for ~0.5 s: every input silent, the sync flipping off
            // and on for ~4 s (traced). At the store's rate the same starts
            // were clean. Above 96 kHz the store's rate still comes back: the
            // 0404 has no S/PDIF there, and boxes left at 176.4 / 192 kHz are
            // the bug this rule was made for.
            int stream_ended = 0;
            int rate_now     = 0;
            if (!BoxIdleRate(b, &rate_now)) {
                b->was_busy   = 1;
                b->idle_since = 0;
                if (rate_now > 0) b->stream_rate = rate_now;
            } else if (b->was_busy) {
                const unsigned long long now = EmuTickMs();
                if (!b->idle_since) {
                    b->idle_since = now;
                } else if (now - b->idle_since >= BOX_REIDLE_MS) {
                    const int kept = EmuRateId(b->stream_rate);
                    b->was_busy   = 0;
                    b->idle_since = 0;
                    if (b->agg && kept >= 0 && EmusbkAggSyncPossibleAt(b->stream_rate)) {
                        // What the box runs now; BoxApply leaves it while the
                        // store's rate is the one it was kept against.
                        b->rate_id        = kept;
                        b->keep_store_rid = EmuRateId(BoxStoredDword(b, L"SampleRate", 0));
                        EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: keeps the session's %d Hz "
                                       "(%ls)\n", b->hash, b->stream_rate, b->agg_name);
                    } else {
                        b->rate_id        = -1;
                        b->keep_store_rid = -1;
                        stream_ended      = 1;
                    }
                    // A keep stands through the next stream and its 2 s
                    // re-idle: cleared there, BoxApply's periodic pass sent
                    // the store's rate under the wait (measured).
                    b->stream_rate = 0;
                }
            }
            BoxApply(b, store_changed || stream_ended);
            BoxRetryControls(b);
            BoxApplyOneShot(b);
            BoxAutoSync(b);
            if (EmuTickMs() - t0 >= BOX_SLOW_MS) {
                // Stopped answering between the probe and the rest - the one
                // moment a pass can still hold more than one timeout.
                BoxBackOff(b, EmuTickMs() - t0);
            } else if (b->slow) {
                EMU_DBG_PRINTF("[emusbk_hub] box hw_%08x: answering again\n", b->hash);
                b->slow = 0;
            }
        }
        BoxPublish();                             // the heartbeat a flasher waits on
        BoxAggNotices();
        if (EmuEventWait(&g_box_stop, BOX_POLL_MS)) break;
    }

    EmuSettingsWatchClose(&watch);
    BoxPublishClose();
    return 0;
}

void HubBoxCtlStart(void) {
    if (EmuThreadValid(&g_box_thread)) return;     // running, or leaked by a stop
    memset(g_boxes, 0, sizeof(g_boxes));
    memset(g_box_aggs, 0, sizeof(g_box_aggs));
    g_box_n_aggs = 0;
    g_box_warm   = 0;
    if (!EmuEventCreate(&g_box_stop, 1)) return;
    if (!EmuThreadStart(&g_box_thread, HubBoxProc, NULL)) {
        EmuEventClose(&g_box_stop);
        memset(&g_box_thread, 0, sizeof(g_box_thread));
        EMU_DBG("[emusbk_hub] box controls: thread did not start\n");
    }
}

void HubBoxCtlStop(void) {
    if (!EmuThreadValid(&g_box_thread)) return;
    EmuEventSet(&g_box_stop);
    // One pass reads each 0404's input and may send four controls, each a
    // control transfer bounded at 1 s: 10 s covers two boxes that stall.
    if (!EmuThreadJoin(&g_box_thread, 10000)) {
        // Still inside a pass, holding the event and the block: leave both.
        EMU_DBG("[emusbk_hub] box controls: thread did not exit; leaking it\n");
        return;
    }
    EmuThreadClose(&g_box_thread);
    EmuEventClose(&g_box_stop);
    memset(g_boxes, 0, sizeof(g_boxes));
}

#endif   // _WIN32 || __APPLE__
