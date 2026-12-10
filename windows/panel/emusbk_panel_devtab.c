// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_devtab.c — the Devices tab: list population, status cells, context menu, dump, reset, forget, the page proc.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

// The descriptor decoding the Dump descriptor menu item renders, shared
// with windows/tools/dumper so there is one decoder for one wire format.
#include "../../engine/emusbk_descfmt.h"
#include "../../engine/emusbk_engine_settings.h"   // an aggregate's URB depth and poll
#include "../../hub/emusbk_aggregate_cfg.h"        // EmuAggregateLatency: an aggregate row's latency
#include "emusbk_hubd_ipc.h"   // EMUSBK_IDENTIFY_*: what Identify answers
#include "../../engine/emusbk_fwupdate.h"   // EmuFwPidSupported: which boxes "Update firmware" offers
#include "emusbk_fwupdate_ipc.h"            // EmusbkFwBoxInUse: ...and only when nothing has it open

#define CLR_ST_STREAMING RGB(0xDC, 0xF0, 0xE2)   // pale green - same as the
                                                 // router's live-route tint
#define CLR_ST_OPEN      RGB(0xFC, 0xF4, 0xD9)   // pale yellow
// Idle takes no tint at all: it is the resting state of a healthy
// device, and colouring the common case makes the ones that matter
// (streaming, open, lost) harder to pick out. CLR_DEFAULT tells the
// custom draw to leave the row alone.
#define CLR_ST_NONE      CLR_DEFAULT
#define CLR_ST_UNREG     RGB(0xFD, 0xE5, 0xCC)   // pale orange - no
                                                 // ASIO slot, so no DAW
                                                 // can select it


// Re-apply the active sort to the listview. Called from LVN_COLUMNCLICK
// (toggle / set sort) and from DevListPopulate (preserve sort across
// device re-enumeration after a Refresh).
void DevListApplySort(PanelState* st) {
    if (!st || !st->hwnd_devlist || st->sort_column < 0) return;
    DevListSortCtx ctx = {
        .hwnd_devlist   = st->hwnd_devlist,
        .sort_column    = st->sort_column,
        .sort_ascending = st->sort_ascending,
    };
    ListView_SortItemsEx(st->hwnd_devlist, DevListCompare, (LPARAM)&ctx);
    DevListUpdateSortArrow(st->hwnd_devlist, st->sort_column,
                           st->sort_ascending);
}

// =====================================================================
// =====================================================================
// Populate the list-view from current state.
// =====================================================================
// Does this device have an ASIO registration?
//
// DllRegisterServer enumerates devices AT REGISTRATION TIME and writes one
// HKLM\SOFTWARE\emusbk\Slots\<n>\InstanceId per device found. Plug in a
// device afterwards and it enumerates here, streams fine, and shows healthy
// in every column - but no DAW can select it, with nothing on screen saying
// why. Surface that instead of leaving the user to guess.
// =====================================================================
// REGISTRY SNAPSHOTS, RELOADED ON CHANGE RATHER THAN ON EVERY TICK
// (audit Phase 2, item 1).
//
// The tick re-read everything this tab shows from the registry on every
// 750 ms pass: the 16 ASIO slot bindings for EVERY row, and four HKCU
// values per device (rate, buffer, URB depth, channel count). With two
// devices that was ~40 key opens a tick, ~400 us of a ~900 us refresh,
// spent on values that change a few times a day.
//
// Both trees are now read into a snapshot that is kept until Windows
// says the tree changed - a RegWatch (emusbk_panel_util.c) on each
// tree's root. Every writer - DllRegisterServer, the per-device settings
// dialog in whichever process hosts it, this panel's own Forget/Reset,
// the elevated reg.exe those spawn - lands in one of these two trees, so
// the notification is the one place they all meet.

// ---- the ASIO slot table: HKLM\SOFTWARE\emusbk\Slots\<n>\InstanceId --
//
// DevListWriteDeviceCells is the sole reader (the custom draw uses the
// cached per-row flag, not this), so no other path can see an answer
// older than the one it gets.
static RegWatch g_slot_watch = { HKEY_LOCAL_MACHINE, EMUSBK_REG_SLOTS_W };
static wchar_t  g_slot_inst[16][128];

// Force a reload on the next read - the list rebuild uses it, so a row
// composed right after a registration cannot show the old answer.
void DevRegSnapshotInvalidate(void) { g_slot_watch.loaded_at = 0; }

static void DevRegSnapshotLoad(void) {
    if (!RegWatchStale(&g_slot_watch)) return;
    for (int slot = 0; slot < 16; slot++) {
        wchar_t key[80];
        swprintf(key, _countof(key), EMUSBK_REG_SLOTS_W L"\\%d", slot);
        EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"InstanceId",
                             g_slot_inst[slot], _countof(g_slot_inst[slot]));   // empty when absent
    }
}

int DeviceIsRegistered(const wchar_t* instance_id) {
    if (!instance_id || !instance_id[0]) return 0;
    DevRegSnapshotLoad();
    for (int slot = 0; slot < 16; slot++) {
        if (g_slot_inst[slot][0] &&
            _wcsicmp(g_slot_inst[slot], instance_id) == 0) {
            return 1;
        }
    }
    return 0;
}

// ---- the per-device idle values: HKCU\Software\emusbk\Devices\<id> ---
//
// What an idle row shows: its saved rate, buffer, URB depth and channel
// count. Cached per device INDEX, checked against the instance id so a
// re-enumeration that moves a device to another index cannot hand it a
// neighbour's numbers.
typedef struct IdleVals {
    wchar_t inst[128];
    long    rate, buf, urbs;
    DWORD   out_ch;
    int     valid;
    DWORD   poll_us;    // UsbPollModeUs: the 1 ms alts add 2 ms (contract)
    // The unit's latency calibration per [rate id][poll form: 0 = 0.5 ms,
    // 1 = 1 ms]. cal_have 0 = none (a zero-filled entry must read as "not
    // calibrated", since 0 frames is a real residual).
    int     cal_have[EMUSBK_RATE_COUNT][2];
    long    cal[EMUSBK_RATE_COUNT][2];
} IdleVals;

static long DevIdleCal(const IdleVals* v, long rate_hz, int alts_1ms) {
    const int id = EmuRateId((int)rate_hz);
    const int p  = alts_1ms ? 1 : 0;
    if (!v || id < 0 || id >= EMUSBK_RATE_COUNT || !v->cal_have[id][p]) {
        return EMU_LATENCY_CAL_NONE;
    }
    return v->cal[id][p];
}
static RegWatch g_dev_watch = { HKEY_CURRENT_USER, EMUSBK_REG_DEVICES_W };
static IdleVals g_idle[MAX_DEVS];

static const IdleVals* DevIdleVals(PanelState* st, int i) {
    // No such device: the same answers the readers give for a missing
    // key, without touching devs[] at an index it does not have.
    static const IdleVals kDefaults =
        { L"", 48000, EMUSBK_DEFAULT_BUFFER_FRAMES, 8, 2, 1 };
    if (!st || i < 0 || i >= MAX_DEVS || i >= st->m.n_devs) return &kDefaults;
    IdleVals* v = &g_idle[i];
    if (RegWatchStale(&g_dev_watch)) {
        for (int k = 0; k < MAX_DEVS; k++) g_idle[k].valid = 0;
    }
    const wchar_t* inst = st->m.devs[i].instance_id;
    if (!v->valid || _wcsicmp(v->inst, inst) != 0) {
        wcsncpy_s(v->inst, _countof(v->inst), inst, _TRUNCATE);
        v->rate = IdleDefaultRate(inst);
        v->buf  = IdleDefaultBuffer(inst);
        v->urbs = IdleDefaultUrbs(inst);
        // The box settings' readers, as its driver reads them - the channel
        // mode clamped to the model (a 0202 with a stored 4 opens stereo).
        wchar_t key[220];
        EmuDeviceSettingsKeyW(inst, key, _countof(key));
        const EmuDeviceCaps* caps = EmuDeviceCapsForPid(st->m.devs[i].pid);
        v->out_ch  = (DWORD)EmuBoxSetOutChannels(key, EMU_BOXSET_DEFAULT_OUT_CHANNELS,
                                                 caps && caps->supports_4ch);
        v->poll_us = (DWORD)EmuBoxSetPollUs(key, EMU_BOXSET_DEFAULT_POLL_US);
        for (int r = 0; r < EMUSBK_RATE_COUNT; r++) {
            for (int p = 0; p < 2; p++) {
                const long c = IdleLatencyCal(inst, (long)EMUSBK_RATES[r], p);
                v->cal_have[r][p] = (c != EMU_LATENCY_CAL_NONE);
                v->cal[r][p]      = v->cal_have[r][p] ? c : 0;
            }
        }
        v->valid  = 1;
    }
    return v;
}

// An aggregate member's model and calibration from THIS tab's list - the
// lookup EmuAggregateLatency (the shared library's rule, the page's too)
// asks with, without a device scan on every refresh. 1 = connected.
static int DevAggMemberLookup(const wchar_t* hw_key, int rate_hz, int alts_1ms,
                              unsigned int* pid, long* cal, void* ctx) {
    PanelState* st = (PanelState*)ctx;
    for (int di = 0; st && di < st->m.n_devs && di < MAX_DEVS; di++) {
        if (!st->m.dev_present[di]) continue;
        wchar_t hk[32];
        DevHwKey(&st->m, di, hk, _countof(hk));
        if (_wcsicmp(hk, hw_key) != 0) continue;
        *pid = st->m.devs[di].pid;
        *cal = DevIdleCal(DevIdleVals(st, di), (long)rate_hz, alts_1ms);
        return 1;
    }
    return 0;
}

// ---- column text last SENT to the list ------------------------------
//
// ListView_SetItemText invalidates the cell it touches whether or not
// the text changed, so rewriting every column on every tick repainted
// sixteen cells a pass for nothing. A cell is now sent only when its
// text differs from what the list already holds.
//
// Keyed by ROW IDENTITY (device index, or MAX_DEVS + aggregate index),
// not by row number: the sort moves rows, and an item carries its text
// with it. Reset whenever the list is rebuilt, since the rows then start
// empty again.
#define CELL_ROWS (MAX_DEVS + MAX_VIRT_SLOTS)
#define CELL_COLS 9
#define CELL_CCH  128
static wchar_t       g_cell_last[CELL_ROWS][CELL_COLS][CELL_CCH];
static unsigned char g_cell_valid[CELL_ROWS][CELL_COLS];

static void DevCellCacheReset(void) { memset(g_cell_valid, 0, sizeof(g_cell_valid)); }

static void DevListSetCell(HWND lv, int row, int ident, int col,
                           const wchar_t* text) {
    if (!text) text = L"";
    if (ident >= 0 && ident < CELL_ROWS && col >= 0 && col < CELL_COLS) {
        if (wcslen(text) < CELL_CCH) {
            if (g_cell_valid[ident][col] &&
                wcscmp(g_cell_last[ident][col], text) == 0) {
                return;
            }
            wcsncpy_s(g_cell_last[ident][col], CELL_CCH, text, _TRUNCATE);
            g_cell_valid[ident][col] = 1;
        } else {
            // Too long to remember: always sent, and the cell forgets
            // what it held so the next shorter text is sent too.
            g_cell_valid[ident][col] = 0;
        }
    }
    ListView_SetItemText(lv, row, col, (LPWSTR)text);
}


// Is `pid` a process that still exists?
//
// Biased towards ALIVE on purpose. The caller acts on the answer by
// clearing another process's claim, so a false "dead" is far worse than
// a false "alive": it would wipe the state of a DAW that is streaming
// right now and report the device Idle. Only ERROR_INVALID_PARAMETER
// means "no such pid" — access-denied means the process exists but is
// out of our reach (different integrity level or session), which is not
// evidence of death.
static int PidIsAlive(DWORD pid) {
    if (pid == 0) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return (GetLastError() != ERROR_INVALID_PARAMETER);
    DWORD code = 0;
    int alive = !GetExitCodeProcess(h, &code) || code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}

// NOTE ON WHY THE PANEL DOES NOT *CLEAR* A STALE CLAIM.
//
// `streaming` / `buffers_created` are assertions the owner writes and
// only the owner clears, in stop() and the destructor. Kill a host and
// neither runs, so the block keeps saying "streaming".
//
// Two facts make clearing it the wrong job for the panel:
//
//  1. The panel maps this section FILE_MAP_READ. Writing through that
//     view is an access violation - so a "fix" that cleared it would
//     have crashed the panel the first time it fired.
//  2. The section only OUTLIVES its creator because the panel is
//     holding a view of it. Measured: with no panel view, the block
//     vanishes the instant the owning process dies, so there is nothing
//     stale for anyone else to read. The stale state is an artefact of
//     the panel's own handle, not a condition other consumers see.
//
// The KERNEL claim is never affected either way: it hangs off the file
// handle, so Windows released it at process death and the device is
// genuinely free the moment the owner dies.
//
// So the panel simply disbelieves what it cannot trust (see
// DevStatusOf) and says so once (DevSweepStaleClaims).

static DevStatus DevStatusOf(PanelState* st, int idx) {
    // Bounded by the ARRAYS as well as by n_devs, once, for every array
    // below (dev_present, dev_not_answering, shared_views - all MAX_DEVS).
    if (!st || idx < 0 || idx >= st->m.n_devs || idx >= MAX_DEVS) return DEV_ST_IDLE;
    // Decided before the shared block is even consulted: an absent device
    // has no live state to read.
    if (!st->m.dev_present[idx]) return DEV_ST_DISCONNECTED;
    // NOT ANSWERING outranks what the box's shared block says (2026-12-01):
    // its pipes can outlive its control endpoint, so it may still read as
    // streaming while nothing sent to it lands. Only the S/PDIF row of its
    // settings page said so, and never for a box without S/PDIF (a 0204).
    if (st->dev_not_answering[idx]) return DEV_ST_NOT_ANSWERING;
    if (st->shared_views[idx]) {
        volatile EmusbkSharedView* v = st->shared_views[idx];
        // A dead owner cannot be streaming. Check liveness BEFORE
        // believing the flags: they are what the owner last said, not
        // what is happening. Without this the panel reported Streaming
        // for a process it had already resolved as "(gone)" in the very
        // next column.
        const LONG owner = v->owner_pid;
        if (owner != 0 && !PidIsAlive((DWORD)owner)) {
            // Report only. The CLEARING (and the notification) happen once
            // per tick in DevListRefreshDynamic - this function is called
            // from the list custom draw, so it runs several times per
            // repaint and must not mutate shared state or raise UI.
            return DEV_ST_IDLE;
        }
        if (v->device_lost)     return DEV_ST_LOST;
        if (v->streaming)       return v->capture_fallback ? DEV_ST_PLAYBACK_ONLY
                                                           : DEV_ST_STREAMING;
        if (v->buffers_created) return DEV_ST_OPEN;
    }
    return DEV_ST_IDLE;
}

static const wchar_t* DevStatusText(DevStatus s) {
    switch (s) {
    case DEV_ST_DISCONNECTED: return L"Disconnected";
    case DEV_ST_LOST:         return L"Lost";
    case DEV_ST_NOT_ANSWERING: return L"Not answering";
    case DEV_ST_STREAMING:    return L"Streaming";
    // Must fit the 90-unit Status column without ellipsis — the point of
    // this state is that the user can READ it. The device page has room
    // for the full "capture held by another app" wording.
    case DEV_ST_PLAYBACK_ONLY: return L"No capture";
    case DEV_ST_OPEN:         return L"Open";
    default:                  return L"Idle";
    }
}

// Row background per status. Lost shares the pale red of Disconnected:
// both mean "not usable right now", and Lost is the more alarming of the
// two, so it should never read as calmly as Idle did.
static COLORREF DevStatusBk(DevStatus s) {
    switch (s) {
    case DEV_ST_DISCONNECTED: return CLR_DISCONNECTED;
    case DEV_ST_LOST:         return CLR_DISCONNECTED;
    case DEV_ST_NOT_ANSWERING: return CLR_DISCONNECTED;
    case DEV_ST_STREAMING:    return CLR_ST_STREAMING;
    case DEV_ST_PLAYBACK_ONLY: return CLR_ST_OPEN;
    case DEV_ST_OPEN:         return CLR_ST_OPEN;
    default:                  return CLR_ST_NONE;   // Idle - untinted
    }
}

// Write an AGGREGATE row's live cells: In use by, Status, Rate, Buffer,
// and dashes for what it does not own.
//
// Called from BOTH DevListPopulate, when the row is created, and
// DevListRefreshDynamic, on every tick. It has to be both, and it was
// only the first: the tick opens with
//
//     int i = (int)li.lParam;
//     if (i < 0 || i >= st->m.n_devs) continue;
//
// and an aggregate row carries lParam = -(ai + 1). So aggregate rows
// were skipped four times a second and only written when the whole list
// was rebuilt - a host could hold the endpoint for a minute with the row
// still reading "Idle" and "In use by -", while its MEMBER rows, which
// are device rows and so ARE ticked, correctly said Streaming. An idle
// aggregate above three streaming members is a contradiction, and the
// obvious way to resolve it is the wrong one.
// One DWORD from an aggregate's own settings store.
//
// The same key the settings PAGE reads and writes
// (Software\\emusbk\\Aggregates\\<name>), so the Devices row and the
// dialog cannot disagree. They did: the row printed hardcoded defaults
// of 48000 / 256 / 8 ms while the page showed the saved 384-frame
// buffer, and the two latency readouts differed by 8 ms with no way to
// tell which was lying.
static DWORD AggregateSettingDword(const wchar_t* agg_name,
                                   const wchar_t* value, DWORD dflt) {
    if (!agg_name || !agg_name[0]) return dflt;
    wchar_t key[256];
    swprintf(key, _countof(key), AGG_KEY_FMT, agg_name);
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, value, &v)) {
        return dflt;
    }
    return v;
}

// The device's channel mode, as `in/out`.
//
// Compact on purpose: the column sits between Status and Rate and the
// value is read at a glance against the setting that produced it, which
// the settings page spells out in full.
//
// INPUT IS NOT ALWAYS TWO. Only the 0404 exposes four capture channels;
// the 0204 has four outputs and two inputs, and the Tracker Pre is 2/2.
// The driver keeps that as a capability table keyed by PID, which the
// panel does not carry - but the instance id does, so the model is read
// from there rather than guessed from the friendly name (which the user
// can rename, and which gains a "(2)" ordinal on a duplicate).
//
// One setting drives both: the ASIO side computes its input count as
// `supports_4ch_in && out >= 4`, and this has to match or the list would
// describe a device differently from its own settings page.
static void DevChannelsText(PanelState* st, int dev,
                            wchar_t* out, size_t cch) {
    if (out && cch) out[0] = L'\0';
    if (!st || dev < 0 || dev >= st->m.n_devs || dev >= MAX_DEVS) return;

    // Four capture channels is a capability of the MODEL, and the model
    // comes from enumeration - not from whether the identity string still
    // happens to spell "PID_3F04", which since engine/emusbk_identity.h it
    // may not.
    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(st->m.devs[dev].pid);
    const DWORD out_ch = DevIdleVals(st, dev)->out_ch;
    const int four_in = (out_ch == 4) && caps && caps->supports_4ch_in;
    swprintf(out, cch, L"%d/%lu", four_in ? 4 : 2, (unsigned long)out_ch);
}

static void DevListWriteAggregateCells(PanelState* st, HWND lv,
                                       int row, int ai) {
    if (!st || !lv || ai < 0 || ai >= st->m.n_aggregates) return;

    // IS THE HUB DRIVING IT? Not the same question as "does a host hold
    // the endpoint", and the row has to answer both. With the mix routed
    // to an aggregate the hub plays through its clock master, so no host
    // is involved at all - and the row showed a bare dash while audio
    // was coming out of the box.
    //
    // A regular device row gets exactly this from HubOwnerLabelFor,
    // which reads the very same routing cell. An aggregate has a column
    // of its own now, so it can be asked the same question.
    //
    // GATED ON A MEMBER ACTUALLY STREAMING, not merely on the route
    // being ticked. The hub keeps a device for about ten seconds after
    // the audio stops, and a routed-but-silent aggregate is idle - which
    // is what this column exists to say.
    int hub_driven = 0, drv_rate = 0, drv_buf = 0;
    wchar_t drivers[160];
    drivers[0] = 0;
    {
        const int col = MatrixAggColFirst(&st->m) + ai;

        // BOTH DIRECTIONS, and every partner in each - exactly what a
        // device row composes.
        //
        // A bridge or a virtual can drive an aggregate directly, and can
        // read from it directly, and neither leaves a hub route behind -
        // so testing routing[0][col] alone left this column blank while
        // audio was moving. The row and column headers name each
        // partner ("Mixer", "Bridge1") and InUseCompose renders the same
        // "<name>->DST" / "<name>->SRC" a device row gets, so one idiom
        // covers all of it.
        //
        // The aggregate's row index equals its column index - the two
        // blocks share the layout - which is why one variable serves.
        InUseClaim claims[8];
        int n_claims = 0;
        int any_route = 0;
        if (col > 0 && col < EMU_MODEL_MATRIX_N) {
            const int n = MatrixRowCount(&st->m);
            for (int i2 = 0; i2 < n && i2 < EMU_MODEL_MATRIX_N; i2++) {
                wchar_t lbl[80];
                // == 1: a 2 is a route the panel has HELD, and a held
                // route carries nothing.
                if (st->m.routing[i2][col] == 1) {       // someone drives it
                    any_route = 1;
                    MatrixRowHeaderText(&st->m, i2, lbl, _countof(lbl));
                    InUseAdd(claims, &n_claims, 8, lbl, ROLE_DST);
                }
                if (st->m.routing[col][i2] == 1) {       // someone reads it
                    any_route = 1;
                    MatrixColHeaderText(&st->m, i2, lbl, _countof(lbl));
                    InUseAdd(claims, &n_claims, 8, lbl, ROLE_SRC);
                }
            }
        }
        if (any_route) {
            for (int d = 0; d < st->m.n_devs && d < MAX_DEVS; d++) {
                wchar_t hk[32], own[80];
                DevHwKey(&st->m, d, hk, _countof(hk));
                if (!AggregateOwnerOf(&st->m, hk, own, _countof(own))) continue;
                if (_wcsicmp(own, st->m.aggregates[ai].name) != 0) continue;
                if (DevStatusOf(st, d) != DEV_ST_STREAMING) continue;
                hub_driven = 1;
                // Its rate and buffer ARE the aggregate's while the hub
                // drives it, so the row shows what is playing rather
                // than the endpoint's untouched defaults.
                if (st->shared_views[d]) {
                    drv_rate = (int)st->shared_views[d]->sample_rate;
                    drv_buf  = (int)st->shared_views[d]->buffer_frames;
                }
                break;
            }
        }
        if (hub_driven) {
            InUseCompose(claims, n_claims, drivers, _countof(drivers));
        }
    }
    // "In use by" means THE APPLICATION on every other row in
    // this list, and the aggregate's row is the only place a
    // DAW holding the endpoint can be named at all - its members
    // are held by the hub, not by the host. The clock lives on
    // the member rows, which say "(master)".
    {
        DWORD hpid = 0;
        int live2 = 0, bufr2 = 0;
        AggregateLiveState(st->m.aggregates[ai].name, &live2, &bufr2,
                           &hpid);
        wchar_t cell[120], app[80];
        cell[0] = L'\0';
        if (hpid && PidToExeBasename(hpid, app, _countof(app))) {
            wcsncpy_s(cell, _countof(cell), app, _TRUNCATE);
        } else if (hub_driven && drivers[0]) {
            wcsncpy_s(cell, _countof(cell), drivers, _TRUNCATE);
        } else {
            // The SAME placeholder a free device row uses. This was
            // an em dash, which set the aggregate apart from every
            // other row in the list for no reason a reader could
            // act on.
            wcsncpy_s(cell, _countof(cell), L"-", _TRUNCATE);
        }
        // Nothing about the clock is written here: on hardware
        // sync the members' rows say it ("- clock master").
        DevListSetCell(lv, row, MAX_DEVS + ai, 1, cell);
    }
    // Its OWN state, from the ring it publishes - not the
    // members'. A member says what its device is doing; this
    // says whether a host has the endpoint open, which is a
    // different question and the one this row is asked.
    {
        int live = 0, bufr = 0;
        const int rate = AggregateLiveState(st->m.aggregates[ai].name,
                                            &live, &bufr, NULL);
        // HOW MANY MEMBERS ARE ACTUALLY THERE.
        //
        // An aggregate whose device has been switched off keeps
        // every channel it advertised - ASIO cannot change a
        // channel count on an open driver - so the missing pair
        // records silence and the row would otherwise read a
        // contented "Streaming". The count is the only thing
        // that says the take is short a box.
        int n_mem2 = 0, n_gone = 0;
        {
            wchar_t mem2[512];
            if (AggregateMembersGet(st->m.aggregates[ai].name, mem2,
                                    _countof(mem2))) {
                const wchar_t* q = mem2;
                while (*q) {
                    wchar_t k2[64];
                    const wchar_t* e2 = wcschr(q, L',');
                    const size_t l2 = e2 ? (size_t)(e2 - q) : wcslen(q);
                    if (l2 > 0 && l2 < _countof(k2)) {
                        wmemcpy(k2, q, l2);
                        k2[l2] = L'\0';
                        n_mem2++;
                        int found = 0;
                        for (int di = 0; di < st->m.n_devs; di++) {
                            wchar_t hk3[32];
                            DevHwKey(&st->m, di, hk3, _countof(hk3));
                            if (_wcsicmp(hk3, k2) == 0) {
                                found = (di < MAX_DEVS)
                                            ? st->m.dev_present[di] : 0;
                                break;
                            }
                        }
                        if (!found) n_gone++;
                    }
                    if (!e2) break;
                    q = e2 + 1;
                }
            }
        }

        wchar_t txt[64];
        if (n_gone > 0) {
            swprintf(txt, _countof(txt), L"%s - %d of %d absent",
                     (live || hub_driven) ? L"Streaming" : L"Idle",
                     n_gone, n_mem2);
            DevListSetCell(lv, row, MAX_DEVS + ai, 2, txt);
        } else {
            DevListSetCell(lv, row, MAX_DEVS + ai, 2,
                           (live || hub_driven) ? L"Streaming" : L"Idle");
        }
        // AN AGGREGATE ROW READS LIKE A DEVICE ROW. It used to dash
        // rate, buffer, URB and both latencies on the grounds that it
        // owns none of them - the URB belongs to each member's engine,
        // and the latency is the worst member's plus alignment padding.
        // True, and unhelpful: this row IS the device a DAW selects, so
        // the figures wanted here are the ones the ENDPOINT reports, and
        // it has a definite answer for every one of them.
        //
        // Idle values are the driver's own defaults, exactly as an idle
        // device row shows its saved preferences. They become the
        // aggregate's saved settings once it has a settings page.
        // SAVED SETTINGS, not invented defaults. Idle, this row shows
        // what the aggregate is configured to do - exactly as an idle
        // device row shows its own saved preferences - and that is what
        // its settings page shows too.
        const wchar_t* an = st->m.aggregates[ai].name;
        const int saved_rate = (int)AggregateSettingDword(an, L"SampleRate",
                                                          48000);
        const int show_rate = (live && rate > 0) ? rate
                            : (drv_rate > 0)      ? drv_rate
                            : saved_rate;
        // The driver's per-rate 8 ms default, the same table the device
        // page uses, so an aggregate that has never been configured
        // still agrees with its own dialog.
        const int dflt_buf = (show_rate == 44100)  ? 352
                           : (show_rate == 88200)  ? 704
                           : (show_rate == 96000)  ? 768
                           : (show_rate == 176400) ? 1408
                           : (show_rate == 192000) ? 1536
                                                   : 384;
        const int saved_buf = (int)AggregateSettingDword(
            an, L"PreferredBufferFrames", (DWORD)dflt_buf);
        const int show_buf  = (live && bufr > 0) ? bufr
                            : (drv_buf > 0)       ? drv_buf
                            : saved_buf;
        // The URB depth and poll the hub opens every member with: the
        // aggregate's, read and clamped by the one rule every open uses
        // (engine/emusbk_engine_settings.h). The latency below uses the same.
        EmuEngineSettings es;
        EmuEngineSettingsFor(an, NULL, &es);
        const int show_urbs = es.urbs;
        swprintf(txt, _countof(txt), L"%d Hz", show_rate);
        {
            // An aggregate advertises every member pair at once, and
            // both directions are the same width by construction.
            wchar_t mem[512], ch_w[16];
            const int pairs =
                AggregateMembersGet(st->m.aggregates[ai].name, mem,
                                    _countof(mem))
                    ? AggregateCount(mem) : 0;
            swprintf(ch_w, _countof(ch_w), L"%d/%d", pairs * 2, pairs * 2);
            DevListSetCell(lv, row, MAX_DEVS + ai, 3, ch_w);
        }
        DevListSetCell(lv, row, MAX_DEVS + ai, 4, txt);
        swprintf(txt, _countof(txt), L"%d", show_buf);
        DevListSetCell(lv, row, MAX_DEVS + ai, 5, txt);

        swprintf(txt, _countof(txt), L"%d ms", show_urbs);
        DevListSetCell(lv, row, MAX_DEVS + ai, 6, txt);

        // THE SHARED RULE, EmuAggregateLatency (hub/emusbk_aggregate_cfg.h)
        // - the one the aggregate's settings page shows, on the contract's
        // EmuAggLatencyFrames that the driver reports to a host with, so the
        // panel and the DAW cannot disagree. This row used to carry its own
        // copy of the old formula and kept showing 32 / 40 ms after the
        // driver moved (2026-10-22), and then its own copy of the selection
        // (suite split 5b-1 made it one). Hardware-synced, the master's own
        // figure; on the software clock, the slowest connected member's;
        // with the user's output buffer target. The members come from this
        // tab's list (DevAggMemberLookup), not a device scan per refresh.
        {
            // The AGGREGATE's URB depth and poll (es, above): the hub opens
            // every member with them.
            const int alts_1ms = EmuStreamsOn1msAlts(es.poll_us == EMU_POLL_US_1,
                                                     show_rate, 2);
            long in_fr = 0, out_fr = 0;
            EmuAggregateLatency(an, show_rate, (long)show_buf, es.urbs, alts_1ms,
                                DevAggMemberLookup, st, &in_fr, &out_fr);
            swprintf(txt, _countof(txt), L"%.1f ms",
                     (double)out_fr * 1000.0 / (double)show_rate);
            DevListSetCell(lv, row, MAX_DEVS + ai, 7, txt);
            swprintf(txt, _countof(txt), L"%.1f ms",
                     (double)in_fr * 1000.0 / (double)show_rate);
            DevListSetCell(lv, row, MAX_DEVS + ai, 8, txt);
        }
    }
}

// Columns 1-8 of a DEVICE row: in use by, status, channels, rate,
// buffer, URB depth, latencies. One writer, called by the rebuild
// (DevListPopulate) and by the tick (DevListRefreshDynamic), which
// used to carry two verbatim copies of it (audit, Phase 3).
//
// Display contract by device state:
//   Idle:      HKCU saved values  (fallback 48000 / 256)
//   Streaming: live shared-mapping values
//   Open:      live shared-mapping values (DAW allocated
//              buffers but is not running yet)
//   Lost:      last-seen live values (fallback to HKCU/default
//              if the shared mapping has nothing live recorded)
//
// An idle device CAN have a populated shared mapping (a DAW opened
// it earlier, then called stop). Stop only clears streaming and
// owner_pid, NOT sample_rate/buffer_frames, so the live-value
// override is gated on the active state, not on the mapping being
// present.
static void DevListWriteDeviceCells(PanelState* st, HWND lv, int row, int i) {
    // Every array below is indexed by `i`: check it once, here, rather than
    // at one read and leave the analyzer (and a reader) to wonder about the
    // rest. Callers pass a valid device index; this only makes it provable.
    if (i < 0 || i >= EMU_MODEL_MAX_DEVS) return;
    const EmusbkDeviceInfo* dev = &st->m.devs[i];   // this row's device
    const wchar_t* status_text = DevStatusText(DevStatusOf(st, i));
    // Wide enough for every claimant the matrix can express at once
    // (InUseClaim names are 96 each); truncation is the backstop, not
    // the normal case.
    wchar_t in_use_w[256] = L"-";
    wchar_t rate_w[16];
    wchar_t buf_w[16];
    // A device with no ASIO registration is invisible to every DAW.
    // Say so here rather than letting it look perfectly healthy.
    int registered = DeviceIsRegistered(st->m.devs[i].instance_id);
    if (i < MAX_DEVS) st->m.dev_registered[i] = (unsigned char)(registered != 0);
    if (!registered) {
        wcsncpy_s(in_use_w, _countof(in_use_w), L"Not registered", _TRUNCATE);
    }
    // AN AGGREGATE'S MEMBER is spoken for, and by name - with two
    // aggregates, "aggregation member" would not say which. Set
    // before the live-state reads below deliberately: those describe
    // what a device is doing on its OWN account, and a member has
    // no own account while it belongs to a bundle.
    int is_member = 0;
    {
        wchar_t hk[32], owner[64];
        DevHwKey(&st->m, i, hk, _countof(hk));
        if (AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) {
            AggregateMemberLabel(st, hk, in_use_w, _countof(in_use_w));
            is_member = 1;
        }
    }
    const IdleVals* idle = DevIdleVals(st, i);
    long display_rate = idle->rate;
    long display_buf  = idle->buf;
    if (i < MAX_DEVS && st->shared_views[i]) {
        volatile EmusbkSharedView* v = st->shared_views[i];
        LONG streaming      = v->streaming;
        LONG buffers_alive  = v->buffers_created;
        LONG dev_lost       = v->device_lost;
        // Through the contract's read rules: these feed the latency
        // arithmetic below, not just the columns.
        LONG rate_hz        = EmuReadRate(v->sample_rate);
        LONG buf_frames     = EmuReadBufferFrames(v->buffer_frames);
        LONG owner_pid      = EmuReadPid(v->owner_pid);

        int active = (streaming || buffers_alive || dev_lost);
        status_text = DevStatusText(DevStatusOf(st, i));

        // Override defaults with live values ONLY when the device
        // is in an active state. Plain "Idle" with stale shared
        // values keeps showing HKCU defaults, matching the table.
        if (active) {
            if (rate_hz > 0)    display_rate = (long)rate_hz;
            if (buf_frames > 0) display_buf  = (long)buf_frames;
        }

        if (HubOwnsDevice(&st->m, i, owner_pid)) {
            // Held by our own routing hub — name the matrix cell
            // ("Mixer Out"), not this process: that is what the user
            // unchecks to release the device.
            HubOwnerLabelFor(st, i, in_use_w, _countof(in_use_w));
        } else if (owner_pid > 0 && !is_member) {
            // NOT FOR A MEMBER: it keeps the aggregate label set above,
            // whoever drives it. A member's own ASIO entry is refused, so
            // the only host that can hold one is a DAW playing a virtual
            // route into the aggregate - and that label read the app as a
            // duplex host ("SRC->ASIOhost64/...->DST") where the hub's and
            // a bridge's route read "SuperAudio 1/2 - clock master".
            DevInUseLabel(st, i, owner_pid, (int)v->capture_fallback,
                          in_use_w, _countof(in_use_w));
        }
    }
    swprintf(rate_w, _countof(rate_w), L"%ld Hz", display_rate);
    swprintf(buf_w,  _countof(buf_w),  L"%ld",    display_buf);
    // What getLatencies() in emusbk_asio.cpp reports: both are one call to
    // the contract's EmuHwLatencyFrames, which needs the box's model for
    // its measured residual. Single source of truth for the table's
    // settings is HKCU per-device values.
    long display_urbs = idle->urbs;
    wchar_t urb_w[16];
    swprintf(urb_w, _countof(urb_w), L"%ld ms", display_urbs);
    wchar_t lat_out_w[16];
    wchar_t lat_in_w[16];
    // A box that is NOT THERE - disconnected, or lost mid-stream - has no
    // latency to report: the figure would be a prediction from its saved
    // settings, which reads as a measurement in a column beside live ones
    // (owner, 2026-09-28). Its rate, buffer and URB columns stay - those ARE
    // its settings.
    const int dev_st = DevStatusOf(st, i);
    if (dev_st == DEV_ST_DISCONNECTED || dev_st == DEV_ST_LOST ||
        dev_st == DEV_ST_NOT_ANSWERING) {
        wcscpy_s(lat_out_w, _countof(lat_out_w), L"-");
        wcscpy_s(lat_in_w,  _countof(lat_in_w),  L"-");
    } else if (display_rate > 0 && display_buf > 0) {
        // The box's model, for its measured residual (i is checked on entry).
        const unsigned int pid = dev->pid;
        const int alts_1ms = EmuStreamsOn1msAlts(idle->poll_us == 1000,
                                                 (int)display_rate, (int)idle->out_ch);
        const long cal = DevIdleCal(idle, display_rate, alts_1ms);   // the unit's own, if measured
        double ms_out = OutLatencyMsForDisplay(pid, display_rate, alts_1ms, cal, display_buf, display_urbs);
        double ms_in  = InLatencyMsForDisplay (pid, display_rate, alts_1ms, cal, display_buf, display_urbs);
        swprintf(lat_out_w, _countof(lat_out_w), L"%.1f ms", ms_out);
        swprintf(lat_in_w,  _countof(lat_in_w),  L"%.1f ms", ms_in);
    } else {
        wcscpy_s(lat_out_w, _countof(lat_out_w), L"-");
        wcscpy_s(lat_in_w,  _countof(lat_in_w),  L"-");
    }
    // BY ROW, not by device index. Those were the same number
    // until aggregates put their own rows in the list; writing the
    // columns by index then lands them on whichever device happens
    // to sit at that display position.
    // AN AGGREGATED MEMBER HAS NO RATE OF ITS OWN.
    //
    // Same rule the "In use by" column already follows - these
    // columns describe what a device is doing on its OWN account,
    // and a member has no own account while it belongs to a bundle.
    // Idle, the numbers came from that device's SAVED preferences,
    // which is not what it will run at: the aggregate decides. It
    // showed as a master sitting at 44100 Hz beneath two members at
    // 48000, none of which would survive the endpoint opening.
    //
    // Live, none of them either (owner, 2026-10-22): the device block then
    // carries the hub's own mixing period as the buffer, the latencies were
    // this box's bare figure at that buffer and its saved URB depth - no path
    // anything takes, read as a member several ms and a buffer size away
    // from its aggregate - and the rate is the aggregate's by construction.
    // A member row shows what the member itself decides: its role, its
    // status, its channels. The aggregate's row carries the rest.
    if (i < MAX_DEVS && st->m.dev_aggregated[i]) {
        wcscpy_s(rate_w,    _countof(rate_w),    L"-");
        wcscpy_s(buf_w,     _countof(buf_w),     L"-");
        wcscpy_s(urb_w,     _countof(urb_w),     L"-");
        wcscpy_s(lat_out_w, _countof(lat_out_w), L"-");
        wcscpy_s(lat_in_w,  _countof(lat_in_w),  L"-");
    }
    wchar_t ch_w[16];
    DevChannelsText(st, i, ch_w, _countof(ch_w));
    DevListSetCell(lv, row, i, 1, in_use_w);
    DevListSetCell(lv, row, i, 2, status_text);
    DevListSetCell(lv, row, i, 3, ch_w);
    DevListSetCell(lv, row, i, 4, rate_w);
    DevListSetCell(lv, row, i, 5, buf_w);
    DevListSetCell(lv, row, i, 6, urb_w);
    DevListSetCell(lv, row, i, 7, lat_out_w);
    DevListSetCell(lv, row, i, 8, lat_in_w);
}

void DevListPopulate(PanelState* st) {
    HWND lv = st->hwnd_devlist;
    DevRegSnapshotInvalidate();   // this pass re-reads the slot table
    ListView_DeleteAllItems(lv);
    DevCellCacheReset();          // the rows start empty again
    // Rows are being rebuilt, so nothing has been painted yet. 0xFF is
    // not a valid DevStatus, so the first refresh always redraws rather
    // than matching a zero-initialised value by accident.
    memset(st->dev_last_status, 0xFF, sizeof(st->dev_last_status));

    // MEMBERSHIP FIRST, for every device, before a single row is
    // composed.
    //
    // It was decided inside the column fill, which runs AFTER the row's
    // name is built - so the flag was always one refresh behind, and
    // the rebuild that first shows an aggregate composed its members'
    // names while they still read as unaggregated. Nothing looked
    // wrong; the indent was simply never there.
    for (int d = 0; d < st->m.n_devs && d < MAX_DEVS; d++) {
        wchar_t hk[32], owner[64];
        DevHwKey(&st->m, d, hk, _countof(hk));
        st->m.dev_aggregated[d] =
            (unsigned char)(AggregateOwnerOf(&st->m, hk, owner,
                                             _countof(owner)) ? 1 : 0);
    }

    // ---- DISPLAY ORDER -----------------------------------------------
    //
    // Each aggregate, then ITS MEMBERS INDENTED UNDER IT, then every
    // device that belongs to no aggregate. A row is no longer a device:
    // `lParam` carries the device index, or a NEGATIVE tag for an
    // aggregate row, which DevListSelected already skips because it
    // only accepts indices in range.
    //
    // Members follow the ORDER IN THE Members VALUE, not device order -
    // that order is the aggregate's channel order, and showing it any
    // other way would make the pane disagree with the channels a DAW
    // sees.
    int order[MAX_DEVS + MAX_VIRT_SLOTS];
    int n_order = 0;
    unsigned char placed[MAX_DEVS];
    memset(placed, 0, sizeof(placed));

    for (int a = 0; a < st->m.n_aggregates &&
                    n_order < (int)_countof(order); a++) {
        order[n_order++] = -(a + 1);
        wchar_t members[512];
        if (!AggregateMembersGet(st->m.aggregates[a].name, members,
                                 _countof(members))) {
            continue;
        }
        const wchar_t* q = members;
        while (*q && n_order < (int)_countof(order)) {
            wchar_t tok[64];
            const wchar_t* e = wcschr(q, L',');
            const size_t len = e ? (size_t)(e - q) : wcslen(q);
            if (len < _countof(tok)) {
                wmemcpy(tok, q, len);
                tok[len] = L'\0';
                for (int d = 0; d < st->m.n_devs && d < MAX_DEVS; d++) {
                    wchar_t hk[32];
                    DevHwKey(&st->m, d, hk, _countof(hk));
                    if (_wcsicmp(hk, tok) == 0 && !placed[d]) {
                        order[n_order++] = d;
                        placed[d] = 1;
                        break;
                    }
                }
            }
            if (!e) break;
            q = e + 1;
        }
    }
    for (int d = 0; d < st->m.n_devs && n_order < (int)_countof(order); d++) {
        if (d < MAX_DEVS && !placed[d]) order[n_order++] = d;
    }

    for (int row = 0; row < n_order; row++) {
        const int i = order[row];

        // ---- an AGGREGATE row ----------------------------------------
        //
        // Dashes where it has nothing of its own: URB depth belongs to
        // each member, and its latency is not its own either - it is the
        // worst member's plus the alignment padding, which does not
        // exist until audio flows.
        if (i < 0) {
            const int ai = -(i + 1);
            LVITEMW ai_it = {0};
            ai_it.mask = LVIF_TEXT | LVIF_PARAM;
            ai_it.iItem = row;
            ai_it.iSubItem = 0;
            ai_it.pszText = st->m.aggregates[ai].name;
            ai_it.lParam = (LPARAM)i;
            ListView_InsertItem(lv, &ai_it);
            DevListWriteAggregateCells(st, lv, row, ai);
            continue;
        }

        // Column 0: the device's name, indented when it is a member.
        wchar_t family_w[112] = {0};   // indent + name + "  (+1500.0ms)"
        wchar_t fam_raw[64] = {0};
        wcsncpy_s(fam_raw, _countof(fam_raw), st->m.dev_label[i], _TRUNCATE);
        if (i < MAX_DEVS && st->m.dev_aggregated[i]) {
            // Plain indent, no branch glyph: the offset already says
            // it belongs to the row above. LVITEM.iIndent is not used
            // because it indents by the image list's width, and this
            // list has none.
            swprintf(family_w, _countof(family_w), L"      %s", fam_raw);
        } else {
            wcsncpy_s(family_w, _countof(family_w), fam_raw, _TRUNCATE);
        }
        // Its OUTPUT DELAY, when it has one: the setting that is otherwise
        // invisible until the speakers are heard (emusbk_panel_delay.c).
        {
            wchar_t hk[40];
            DevHwKey(&st->m, i, hk, _countof(hk));
            const unsigned long us = OutDelayAppliedUs(hk);
            if (us > 0) {
                const size_t used = wcslen(family_w);
                swprintf(family_w + used, _countof(family_w) - used,
                         L"  (+%.1fms)", (double)us / 1000.0);
            }
        }

        LVITEMW it = {0};
        it.mask = LVIF_TEXT | LVIF_PARAM;
        it.iItem = row;
        it.iSubItem = 0;
        it.pszText = family_w;
        it.lParam = (LPARAM)i;   // index into st->m.devs
        ListView_InsertItem(lv, &it);

        DevListWriteDeviceCells(st, lv, row, i);
    }

    if (st->m.n_devs == 0) {
        // Insert a single placeholder row so the user sees *something*
        // instead of an empty list.
        LVITEMW it = {0};
        it.mask = LVIF_TEXT;
        it.iItem = 0;
        it.iSubItem = 0;
        it.pszText = (LPWSTR)L"(no emusbk devices detected)";
        ListView_InsertItem(lv, &it);
    }

    // Re-apply the user's active sort so a Refresh-driven re-populate
    // doesn't snap the order back to enumeration sequence.
    DevListApplySort(st);
    // The Device column fits the names just written; "In use by" takes the
    // rest (DevListSetColumnWidths).
    if (lv) DevListSetColumnWidths(lv);
}

// Refresh the per-device columns (everything except the name) — called
// from the periodic timer. Re-attaches any mappings that just appeared
// (e.g. a DAW just opened a previously-idle device).
//
// Walks the listview by ROW (not by device index) and reads each row's
// lParam to discover the underlying device. This is necessary because
// column-header sorting reorders the rows: row N may not correspond to
// devs[N] after a sort, but lParam is preserved. With sort_column == -1
// the order is still device-index order, so the same code works.
void TrayNotify(PanelState* st, const wchar_t* title,
                       const wchar_t* text);   // defined with the tray helpers

// Find devices whose claiming process died without unwinding, clear the
// stale state, and say so.
//
// Runs on every refresh tick REGARDLESS of what is on screen: a host can
// crash while the panel sits in the tray, and that is precisely when the
// user has no other way to learn that the device is free again.
//
// Self-limiting: clearing owner_pid means the next tick sees 0 and does
// nothing, so the balloon appears once per crash rather than every tick.
// Attach any device shared block we do not have yet.
//
// The block is CREATED BY THE DLL when a host opens the device, so at
// enumeration time it usually does not exist - and enumeration only runs
// on a device change or a tab switch. A DAW started afterwards therefore
// stayed invisible: shared_views[] held NULL, the Devices row read Idle
// and the Hosts section listed nothing, until something unrelated forced
// a re-enumeration. Switching tabs and back "fixing" it was the tell.
//
// Retried every tick instead. Only devices still missing a view are
// tried, so once attached this costs nothing, and a handful of
// OpenFileMapping calls at 750 ms is nothing either.
void DevAttachMissingViews(PanelState* st) {
    if (!st) return;
    for (int i = 0; i < st->m.n_devs && i < MAX_DEVS; i++) {
        if (!st->m.dev_present[i] || st->shared_views[i]) continue;
        DevAttachView(st, i);
    }
}

void DevSweepStaleClaims(PanelState* st) {
    if (!st) return;
    for (int i = 0; i < st->m.n_devs && i < MAX_DEVS; i++) {
        if (!st->m.dev_present[i]) continue;
        volatile EmusbkSharedView* v = st->shared_views[i];
        LONG owner = v ? v->owner_pid : 0;

        // Owner changed (or went away) - re-arm, so a later crash on the
        // same device notifies again.
        if (owner == 0 || (DWORD)owner != st->m.dev_stale_pid[i]) {
            if (owner == 0) { st->m.dev_stale_pid[i] = 0; continue; }
        }
        if (PidIsAlive((DWORD)owner)) { st->m.dev_stale_pid[i] = 0; continue; }
        if (st->m.dev_stale_pid[i] == (DWORD)owner) continue;   // already said so

        // Only worth saying when the claim actually mattered. A dead pid
        // holding nothing is bookkeeping, not news.
        if (v->streaming || v->buffers_created) {
            wchar_t fam[64] = L"device";
            if (st->m.dev_label[i][0]) wcsncpy_s(fam, _countof(fam), st->m.dev_label[i], _TRUNCATE);
            wchar_t msg[256];
            swprintf(msg, _countof(msg),
                     L"%s was left claimed by process %ld, which is no "
                     L"longer running.\nThe device is free to use again.",
                     fam, (long)owner);
            TrayNotify(st, L"E-mu USB Audio", msg);
        }
        st->m.dev_stale_pid[i] = (DWORD)owner;   // notify once per dead owner
    }
}

void DevListRefreshDynamic(PanelState* st) {
    // Same gate the Status pane uses: only refresh what is on screen.
    // This ran on every 750 ms tick regardless — reading each device's
    // shared mapping and writing subitems into a ListView nobody could
    // see, including while the panel sat in the tray. Cheap, but it was
    // the one path not following the rule the rest of the panel keeps.
    //
    // Nothing is lost by skipping it: these are live columns (rate,
    // buffer, in-use-by), not state we accumulate. On returning to the
    // tab the next tick refreshes them within 750 ms — the same latency
    // they already have while the tab IS open.
    if (!st->hwnd_page_devices || !IsWindowVisible(st->hwnd_page_devices) ||
        !IsWindowVisible(st->hwnd_main)) {
        return;
    }

    // (The slot table and the idle values are NOT invalidated here: the
    // registry watches above reload them when something changed.)

    // Which boxes the hub has backed off for not answering, once a tick.
    for (int i = 0; i < st->m.n_devs && i < MAX_DEVS; i++) {
        st->dev_not_answering[i] = (unsigned char)(st->m.dev_present[i] &&
            EmusbkBoxNotAnswering(EmuFnv1aHashW(st->m.devs[i].instance_id)));
    }

    int row_count = ListView_GetItemCount(st->hwnd_devlist);
    for (int row = 0; row < row_count; row++) {
        LVITEMW li = {0};
        li.iItem = row;
        li.iSubItem = 0;
        li.mask = LVIF_PARAM;
        if (!ListView_GetItem(st->hwnd_devlist, &li)) continue;
        int i = (int)li.lParam;
        // An AGGREGATE row, encoded as -(ai + 1). It used to fall
        // straight through the guard below and never refresh at all.
        if (i < 0) {
            DevListWriteAggregateCells(st, st->hwnd_devlist, row, -(i + 1));
            continue;
        }
        if (i >= st->m.n_devs) continue;

        // Re-attach the mapping if it was not there before but is now.
        DevAttachView(st, i);
        // A device that holds a slot binding but is not plugged in.
        // DISTINCT from "Lost", which means the hardware vanished under
        // a running stream and is a fault worth chasing — this one just
        // is not switched on. They are distinguishable in the data too:
        // a lost device still has a live shared mapping, an absent one
        // has none at all.
        DevListWriteDeviceCells(st, st->hwnd_devlist, row, i);

        // Redraw the WHOLE row when the status colour changes.
        //
        // ListView_SetItemText invalidates only the subitem it touched,
        // so columns 1-7 repainted with the new colour while column 0 -
        // whose text never changes - kept the background from whenever it
        // was last drawn. That left a green "Device" cell sitting in an
        // otherwise yellow Idle row. Colour is a row-level property here,
        // so the row has to be invalidated as a whole.
        // Registration folded in: it changes the row COLOUR too, so a
        // device gaining or losing its ASIO slot must repaint the row.
        const unsigned char paint_key =
            (unsigned char)(DevStatusOf(st, i) |
                            (st->m.dev_registered[i] ? 0x80 : 0));
        if (i < MAX_DEVS && st->dev_last_status[i] != paint_key) {
            st->dev_last_status[i] = paint_key;
            ListView_RedrawItems(st->hwnd_devlist, row, row);
        }
    }
}

// =====================================================================
// USB descriptor dump.
//
// Opens the selected device via the same CreateFileW path the engine
// uses, issues EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR + GET_CONFIG_DESCRIPTOR,
// formats the bytes as a human-readable text report, writes it to a
// temp file under %TEMP%, and shells out to notepad.exe.
//
// Works while a DAW has the device open - descriptor IOCTLs read the
// driver's cached descriptors and don't touch any pipe.
// =====================================================================

// Append to a growing text blob, TRUNCATING rather than overflowing.
//
// This deliberately does not use sprintf_s: on overflow sprintf_s does not
// return an error, it invokes the CRT invalid-parameter handler and kills
// the process. The buffer here is sized by a heuristic against a
// device-supplied descriptor blob (16 KB + 8 bytes per descriptor byte),
// and a descriptor stream made of many very short descriptors costs ~55
// fixed characters each — far more than the 8-per-byte budget. Truncating
// turns "hostile or malformed device kills the panel" into "the dump ends
// early".
static void DumpAppend(char* buf, DWORD cap, DWORD* pos, const char* fmt, ...) {
    if (!buf || !pos || *pos + 1 >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf_s(buf + *pos, cap - *pos, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0) {
        *pos += (DWORD)n;
    } else {
        // _TRUNCATE returns -1 when the text did not fit; the buffer is
        // full and NUL-terminated, so stop appending.
        *pos = cap - 1;
    }
}

// The sink the shared descriptor decoder writes through.
//
// Two jobs: carry the buffer triple that DumpAppend needs, and translate
// the decoder's "\n" into the "\r\n" this file is about to hand to
// notepad. emusbk_descfmt.c emits LF only, deliberately, so its output
// can be diffed against the dumper's - the CRLF belongs to this caller.
typedef struct {
    char*  buf;
    DWORD  cap;
    DWORD* pos;
} DumpEmitCtx;

static void DumpEmit(void* ctx, const char* fmt, ...) {
    DumpEmitCtx* c = (DumpEmitCtx*)ctx;
    char line[1024];
    va_list ap;
    int n;
    int i;

    if (!c || !c->buf) return;
    va_start(ap, fmt);
    n = _vsnprintf_s(line, sizeof(line), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n <= 0) return;

    // Translate in one pass into a local buffer, then append once. Calling
    // DumpAppend per character would work but costs a _vsnprintf_s each,
    // and a full dump is ~60 KB.
    {
        char out[2048];
        int  o = 0;
        for (i = 0; i < n && o < (int)sizeof(out) - 3; i++) {
            if (line[i] == '\n') { out[o++] = '\r'; out[o++] = '\n'; }
            else                 { out[o++] = line[i]; }
        }
        out[o] = '\0';
        // "%s", not the text itself: a descriptor byte can produce any
        // character, and a stray % must never be read as a format spec.
        DumpAppend(c->buf, c->cap, c->pos, "%s", out);
    }
}

// The device-to-host control read the probe sections are given. Returns
// bytes received; 0 or less means the device STALLed, which the probe
// treats as an answer ("no such thing") rather than an error.
static int DumpCtrlRead(void* io, unsigned char bmRequestType,
                        unsigned char bRequest, unsigned short wValue,
                        unsigned short wIndex,
                        unsigned char* out, unsigned short len) {
    EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr;
    DWORD got = 0;

    memset(&hdr, 0, sizeof(hdr));
    hdr.Setup.bmRequestType = bmRequestType;
    hdr.Setup.bRequest      = bRequest;
    hdr.Setup.wValue        = wValue;
    hdr.Setup.wIndex        = wIndex;
    hdr.Setup.wLength       = len;
    hdr.TimeoutMs           = 5000;

    if (!DeviceIoControl((HANDLE)io, EMUSBK_IOCTL_CONTROL_TRANSFER,
                         &hdr, sizeof(hdr), out, len, &got, NULL)) {
        return 0;
    }
    return (int)got;
}

// Build a single text blob in memory, then write+open notepad once.
//
// `probe` adds the sections that must ASK THE DEVICE - strings, LANGIDs,
// the optional descriptors and the extension-unit sweep. Without it this
// reads only the driver's descriptor cache and is safe to run while a DAW
// is streaming, which is why the two are separate menu items.
static void DumpDescriptorToNotepad(HWND hwnd_owner, const EmusbkDeviceInfo* dev,
                                    int probe) {
    if (!dev || !dev->interface_path[0]) return;

    HANDLE h = CreateFileW(dev->interface_path,
                           GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                           NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wchar_t err[256];
        swprintf(err, _countof(err),
                 L"Could not open the device for descriptor dump.\n\n"
                 L"GetLastError = %lu", GetLastError());
        MessageBoxW(hwnd_owner, err, L"Emusbk Control Panel",
                    MB_OK | MB_ICONERROR);
        return;
    }

    BYTE devdesc[18] = {0};
    DWORD bytes = 0;
    BOOL ok = DeviceIoControl(h, EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR,
                              NULL, 0, devdesc, sizeof(devdesc),
                              &bytes, NULL);
    if (!ok || bytes < sizeof(devdesc)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        wchar_t err[256];
        swprintf(err, _countof(err),
                 L"GET_DEVICE_DESCRIPTOR failed (GetLastError = %lu).", e);
        MessageBoxW(hwnd_owner, err, L"Emusbk Control Panel",
                    MB_OK | MB_ICONERROR);
        return;
    }

    // emusbk's GET_CONFIG_DESCRIPTOR IOCTL requires the user-mode
    // output buffer to be >= the full ConfigurationDescriptorSize.
    // Hand it a generously oversized 8 KB buffer rather than probing.
    BYTE* cfg = (BYTE*)calloc(1, 8192);
    DWORD cfg_bytes = 0;
    if (cfg && DeviceIoControl(h, EMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR,
                               NULL, 0, cfg, 8192,
                               &bytes, NULL)) {
        cfg_bytes = bytes;
    }
    // The handle stays open past this point when probing: the probe
    // sections issue live control transfers through it. It is closed once
    // the report is composed.

    // Compose the report into a generous heap buffer.
    //
    // 64 bytes per descriptor byte, not the 8 that sufficed when this
    // printed one hex line per descriptor: the field-by-field decode runs
    // about 35 bytes of text per descriptor byte on the 0404 (1824 bytes
    // of descriptor -> ~63 KB), and short descriptors cost proportionally
    // more. DumpAppend truncates rather than overflowing either way.
    DWORD txt_cap = 64 * 1024 + (DWORD)cfg_bytes * 64;
    char* txt = (char*)calloc(1, txt_cap);
    if (!txt) { CloseHandle(h); free(cfg); return; }   // h outlives the cfg read now
    DWORD pos = 0;
    DumpEmitCtx emitctx;
    emitctx.buf = txt;
    emitctx.cap = txt_cap;
    emitctx.pos = &pos;

    DumpAppend(txt, txt_cap, &pos, "emusbk USB Descriptor Dump\r\n"
                  "==========================\r\n\r\n"
                  "Device: %s\r\n"
                  "Path:   %ls\r\n\r\n",
                  dev->family_name[0] ? dev->family_name : "(unknown)",
                  dev->interface_path);

    DumpAppend(txt, txt_cap, &pos, "Device Descriptor (%u bytes)\r\n"
                  "----------------------------\r\n",
                  (unsigned)sizeof(devdesc));
    EmuDescFormatDevice(DumpEmit, &emitctx, devdesc, (unsigned long)sizeof(devdesc));
    DumpAppend(txt, txt_cap, &pos, "\r\n");

    DumpAppend(txt, txt_cap, &pos, "  Raw bytes:\r\n    ");
    {
        int i;
        for (i = 0; i < (int)sizeof(devdesc); i++) {
            const char* sep = ((i % 16) == 15 || i == (int)sizeof(devdesc) - 1)
                                  ? "\r\n    " : " ";
            DumpAppend(txt, txt_cap, &pos, "%02X%s", devdesc[i], sep);
        }
    }
    DumpAppend(txt, txt_cap, &pos, "\r\n");

    if (cfg_bytes > 0) {
        DumpAppend(txt, txt_cap, &pos, "Configuration Descriptor (%lu bytes total)\r\n"
                      "----------------------------------------\r\n",
                      cfg_bytes);

        // One line of raw hex per descriptor used to be all this produced.
        // The full field-by-field decode is engine/emusbk_descfmt.c, shared
        // with windows/tools/dumper, so the panel and the dumper render the
        // same text from the same code.
        EmuDescFormatConfig(DumpEmit, &emitctx, cfg, cfg_bytes);
        DumpAppend(txt, txt_cap, &pos, "\r\n");
    } else {
        DumpAppend(txt, txt_cap, &pos, "Configuration descriptor unavailable.\r\n\r\n");
    }

    // Everything above came from the driver's descriptor cache. Everything
    // below asks the device.
    if (probe) {
        DumpAppend(txt, txt_cap, &pos,
                   "\r\n=======================================================\r\n"
                   " LIVE PROBE - the sections below were read from the device\r\n"
                   "=======================================================\r\n");
        EmuDescFormatProbe(DumpEmit, &emitctx, DumpCtrlRead, (void*)h,
                           devdesc, cfg, cfg_bytes);
    }
    CloseHandle(h);
    free(cfg);

    // Build a unique temp-file path. PID + tick keeps repeated dumps
    // in the same session from clobbering an already-open notepad.
    wchar_t tmpdir[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmpdir) == 0) { free(txt); return; }
    wchar_t tmpfile[MAX_PATH];
    swprintf(tmpfile, _countof(tmpfile),
             L"%semusbk_descriptor_%lu_%lu.txt",
             tmpdir, GetCurrentProcessId(), GetTickCount());

    HANDLE fh = CreateFileW(tmpfile, GENERIC_WRITE, 0, NULL,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) { free(txt); return; }
    DWORD wrote = 0;
    WriteFile(fh, txt, pos, &wrote, NULL);
    CloseHandle(fh);
    free(txt);

    // Open in notepad; don't wait - user owns the file's lifecycle.
    ShellExecuteW(hwnd_owner, L"open", L"notepad.exe", tmpfile,
                  NULL, SW_SHOW);
}

// =====================================================================
// Open the DLL panel for a specific device. Loads the DLL on first
// call, caches the handle + function pointer for subsequent calls.
// =====================================================================
// A MEMBER HAS NO SETTINGS PAGE OF ITS OWN - nor a calibration.
//
// Everything that page would edit - rate, buffer, URB depth, poll - is
// decided by the aggregate and written to every member together, so
// opening it would show values that are about to be overwritten and
// offer edits that would be. Worse, it would look authoritative: two
// pages disagreeing about one device, with no hint which one wins. And a
// calibration needs the box to itself, which the aggregate's hub does not
// give up.
//
// So the menu GREYS both on a member row, and a double-click opens the
// AGGREGATE's page instead (owner, 2026-10-22). It used to open them and
// then refuse in a message box naming the aggregate to open.
//
// The aggregate index (into st->m.aggregates) this device belongs to, or
// -1 for a device that is its own.
static int DevMemberOfAggregate(PanelState* st, int dev_idx) {
    if (!st || dev_idx < 0 || dev_idx >= st->m.n_devs) return -1;
    if (dev_idx >= MAX_DEVS || !st->m.dev_aggregated[dev_idx]) return -1;
    wchar_t hk[32], owner[80];
    DevHwKey(&st->m, dev_idx, hk, _countof(hk));
    if (!AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) return -1;
    for (int ai = 0; ai < st->m.n_aggregates && ai < MAX_VIRT_SLOTS; ai++) {
        if (_wcsicmp(st->m.aggregates[ai].name, owner) == 0) return ai;
    }
    return -1;
}

// "Update firmware..." (owner, 2026-10-29): ONE present box of a model E-MU's
// firmware is for - never the 0204 - that is no aggregate's member and that
// nothing has open, playing or not (EmusbkFwBoxInUse). The dialog and the
// hub service ask again. 0 = can be updated, else why not.
#define DEV_FW_NO       1   // no box (not one row, or not connected)
#define DEV_FW_MODEL    2   // not a model the firmware is for (the 0204)
#define DEV_FW_MEMBER   3
#define DEV_FW_IN_USE   4
static int DevFwBlocked(PanelState* st, int idx) {
    if (idx < 0 || idx >= st->m.n_devs || !st->m.dev_present[idx]) return DEV_FW_NO;
    if (!EmuFwPidSupported(st->m.devs[idx].pid)) return DEV_FW_MODEL;
    if (DevMemberOfAggregate(st, idx) >= 0) return DEV_FW_MEMBER;
    if (EmusbkFwBoxInUse(EmuFnv1aHashW(st->m.devs[idx].instance_id))) return DEV_FW_IN_USE;
    return 0;
}

// asked_by: the process whose request opens the page (a DAW's settings
// button, through its driver), 0 when the user opened it here. A host that
// asked for its own box's page is not asked "edit anyway?" about itself.
static int OpenDevicePanelEx(PanelState* st, int idx, DWORD asked_by) {
    if (idx < 0 || idx >= st->m.n_devs) return -1;

    // SOMETHING ELSE IS USING THIS DEVICE: say what this dialog will do to
    // it, BEFORE the user spends time in it.
    //
    // Two kinds of holder, and they are NOT the same fact - see the
    // two messages below: a host on this device's OWN ASIO entry
    // (owner_pid), or a virtual routed straight to it (the matrix). The
    // HUB is deliberately excluded - it re-reads these settings on its
    // own tick, so a change there really does take effect live.
    //
    // A host on the box's own entry WATCHES the box's settings (the
    // driver's settings watch, suite split step 5) and is asked to reset
    // when Apply changes one that needs it - so an Apply here interrupts
    // its audio, which is what the question warns about. Not asked when
    // that host is the one that asked for this page: its user pressed its
    // settings button.
    if (st->m.dev_present[idx]) {
        wchar_t holder[80] = L"";
        int     holder_is_virtual = 0;
        // PLAIN read, never Interlocked*: this view is mapped READ-ONLY,
        // and lock cmpxchg stores back even when the compare matches, so
        // an "atomic read" faults here. An aligned LONG load is atomic
        // on x86/x64 anyway.
        const LONG owner = st->shared_views[idx]
                         ? st->shared_views[idx]->owner_pid : 0;
        // The hub and the bridge agents live in the service, so "the hub"
        // is that process. This one holds no device any more; testing for
        // it as well is harmless.
        if (owner > 0 && asked_by != 0 && (DWORD)owner == asked_by) {
            // The holder asked for this page itself: nothing to warn about.
        } else if (owner > 0 && (DWORD)owner != GetCurrentProcessId() &&
            (unsigned long)owner != st->m.hub_host_pid) {
            if (!PidToExeBasename((DWORD)owner, holder, _countof(holder))) {
                wcsncpy_s(holder, _countof(holder), L"another application",
                          _TRUNCATE);
            }
        } else {
            // A virtual routed straight to this device drives it from
            // ITS host's process and never publishes owner_pid, so the
            // matrix is the only place that knows.
            const int col = 1 + st->m.n_virtuals + idx;
            for (int r = 1; r <= st->m.n_virtuals; r++) {
                if (st->m.routing[r][col] == 1) {
                    wcsncpy_s(holder, _countof(holder),
                              st->m.virtuals[r - 1].name, _TRUNCATE);
                    holder_is_virtual = 1;
                    break;
                }
            }
        }
        if (holder[0]) {
            wchar_t msg[640];
            // TWO DIFFERENT FACTS, so two messages.
            //
            // A host on this device's own entry is asked to reset when an
            // Apply changes the rate, buffer, channel mode or USB engine
            // settings, and comes back with them - a short break in its
            // audio, and the host may keep its own rate or buffer.
            //
            // A virtual DRIVING this device is not "later" at all: that
            // route opens the device at ITS HOST'S rate (the clocking
            // rule - a direct route obeys its source), so the rate on
            // this page never governs the device while the route exists.
            // Saying "when it is next re-opened" there would be a
            // promise the driver does not keep. The other settings on
            // the page are still the device's own, so they do apply.
            if (holder_is_virtual) {
                swprintf(msg, _countof(msg),
                         L"%s is being driven by %s.\n\n"
                         L"Its sample rate follows whatever %s's host is "
                         L"running at, so changing the rate here will NOT "
                         L"affect the device while that route exists. "
                         L"Buffer size and the USB engine settings do "
                         L"apply, from the next time it is opened.\n\n"
                         L"Edit settings in this panel anyway?",
                         st->m.dev_label[idx], holder, holder);
            } else {
                swprintf(msg, _countof(msg),
                         L"%s is in use by %s.\n\n"
                         L"Applying a new sample rate, buffer size, channel "
                         L"mode or USB engine setting asks %s to restart its "
                         L"audio with it - a short break in its sound.\n\n"
                         L"Edit settings in this panel anyway?",
                         st->m.dev_label[idx], holder, holder);
            }
            // Yes/No, not OK/Cancel: the prompt asks a question
            // ("Edit settings in this panel anyway?"), and OK/Cancel
            // answers a command.
            if (MessageBoxW(st->hwnd_main, msg, L"Device in use",
                            MB_YESNO | MB_ICONINFORMATION) != IDYES) {
                return -1;
            }
        }
    }

    // THE PAGE IS THE PANEL'S OWN since the suite split's step 5b
    // (emusbk_settings_page.cpp; it was the ASIO DLL's dialog, opened
    // through its exports). It only saves: the hub service sends the box
    // its controls - the panel does not talk to a box.
    //
    // Its tab carries the name THIS panel shows for the box - a rename, or
    // its own name while "Show original names" is ticked. COPIES, not
    // pointers into st->m: the panel's timers run under the modal page, and
    // a hotplug re-enumerates and re-sorts the list.
    wchar_t inst[128], shown[EMUSBK_DEV_NAME_CCH];
    wcsncpy_s(inst,  _countof(inst),  st->m.devs[idx].instance_id, _TRUNCATE);
    wcsncpy_s(shown, _countof(shown), st->m.dev_label[idx], _TRUNCATE);
    const int rc = SettingsPageOpenBox(st->hwnd_main, inst, shown);
    if (rc != 0) {
        // Problems go to the tray, not to a message box.
        TrayNotify(st, L"Settings not opened",
                   rc == 1 ? L"That box is not connected."
                           : L"The settings window could not be shown.");
    }

    // Refresh state in case the user changed buffer / rate.
    DevListRefreshDynamic(st);
    return rc;
}

static int OpenDevicePanelByIndex(PanelState* st, int idx) {
    return OpenDevicePanelEx(st, idx, 0);
}

// A box's settings as its double-click on this tab opens them - a member's
// are its aggregate's. For the Router (a row's name, Open settings).
void DevOpenSettings(PanelState* st, HWND owner, int idx) {
    if (!st || idx < 0 || idx >= st->m.n_devs) return;
    const int ai = DevMemberOfAggregate(st, idx);
    if (ai >= 0) AggregateOpenSettings(owner, st, ai);
    else         (void)OpenDevicePanelByIndex(st, idx);
}

// The row of the box with this USB instance id, or -1.
static int DevIndexOfInstance(PanelState* st, const wchar_t* inst) {
    for (int i = 0; i < st->m.n_devs; i++) {
        if (_wcsicmp(st->m.devs[i].instance_id, inst) == 0) return i;
    }
    return -1;
}

// "OPEN THIS BOX'S PAGE" - a DAW's settings button (through its driver) or
// a second panel's command line (emusbk_panel_request.h).
//
// The page is modal on the main window, shown or not: a panel started for
// the request sits in the tray and the page is all the user sees. While any
// modal window of the panel is already up - a page, a question, the
// firmware or calibration dialog - nothing nests on it: that window is
// brought to the front, and - unless it is the very page asked for (the
// DAW's button pressed again, its page hidden behind the DAW) - the tray
// says why the asked-for page did not open.
void DevOpenRequested(PanelState* st) {
    static EmusbkPanelOpenRequest showing;       // the requested page now open
    if (!st || !st->open_rq_pending || !st->hwnd_main) return;
    EmusbkPanelOpenRequest rq = st->open_rq;     // a copy: a newer request may land
    st->open_rq_pending = 0;

    if (st->open_rq_busy || !IsWindowEnabled(st->hwnd_main)) {
        HWND pop = GetLastActivePopup(st->hwnd_main);
        if (pop && pop != st->hwnd_main && IsWindowVisible(pop)) {
            SetForegroundWindow(pop);
        } else {
            PanelShowFromTray(st->hwnd_main);
        }
        const int same = st->open_rq_busy && showing.kind == rq.kind &&
                         _wcsicmp(showing.id, rq.id) == 0;
        if (!same) {
            TrayNotify(st, L"Settings not opened",
                       L"The control panel has a window open. Close it, then "
                       L"open the settings again.");
        }
        return;
    }

    // A VIRTUAL ENDPOINT'S BUTTON from a driver older than its settings page
    // (ASIO 1.0.2.132): the panel itself, on the Router tab, where its
    // routing is. Through the tab control's own change notification, so the
    // page is filled as for a click.
    if (rq.kind == EMUSBK_PANEL_OPEN_ROUTER) {
        PanelShowFromTray(st->hwnd_main);
        if (st->hwnd_tab) {
            TabCtrl_SetCurSel(st->hwnd_tab, 1);          // " Router "
            NMHDR nh;
            nh.hwndFrom = st->hwnd_tab;
            nh.idFrom   = (UINT_PTR)GetDlgCtrlID(st->hwnd_tab);
            nh.code     = TCN_SELCHANGE;
            SendMessageW(st->hwnd_main, WM_NOTIFY, nh.idFrom, (LPARAM)&nh);
        }
        return;
    }

    st->open_rq_busy = 1;
    showing = rq;
    if (rq.kind == EMUSBK_PANEL_OPEN_ENDPOINT) {
        // A VASIO'S BUTTON: its own settings page (EndpointSettingsOpen).
        if (!EndpointSettingsOpen(st, st->hwnd_main, rq.id)) {
            wchar_t text[256];
            swprintf(text, _countof(text),
                     L"No endpoint named \"%s\" has settings here.", rq.id);
            TrayNotify(st, L"Settings not opened", text);
        }
    } else if (rq.kind == EMUSBK_PANEL_OPEN_AGG) {
        // The list is the panel's own: aggregates are made and named here.
        int ai = -1;
        for (int i = 0; i < st->m.n_aggregates && i < MAX_VIRT_SLOTS; i++) {
            if (_wcsicmp(st->m.aggregates[i].name, rq.id) == 0) { ai = i; break; }
        }
        if (ai >= 0) {
            AggregateOpenSettings(st->hwnd_main, st, ai);
        } else {
            wchar_t text[256];
            swprintf(text, _countof(text),
                     L"No aggregate named \"%s\" is set up.", rq.id);
            TrayNotify(st, L"Settings not opened", text);
        }
    } else {
        int idx = DevIndexOfInstance(st, rq.id);
        if (idx < 0 || !st->m.dev_present[idx]) {
            // Plugged in a moment ago: the list may not have caught up.
            PanelDevicesEnumerate(st);
            DevListPopulate(st);
            idx = DevIndexOfInstance(st, rq.id);
        }
        if (idx < 0 || !st->m.dev_present[idx]) {
            TrayNotify(st, L"Settings not opened",
                       L"That box is not connected.");
        } else {
            // A member's settings ARE its aggregate's (as a double-click).
            const int ai = DevMemberOfAggregate(st, idx);
            if (ai >= 0) AggregateOpenSettings(st->hwnd_main, st, ai);
            else         (void)OpenDevicePanelEx(st, idx, rq.requester_pid);
        }
    }
    st->open_rq_busy = 0;
    memset(&showing, 0, sizeof(showing));
}

// =====================================================================
// Refresh ASIO registrations — shells out to regsvr32 elevated.
// =====================================================================
// Forget a device: drop its ASIO slot binding and everything keyed to
// its identity.
//
// Needed because registration is persistent now. A slot keeps its device
// and name across reboots and power states, which is what every other
// ASIO driver does — but it also means nothing ever removes a binding on
// its own, so retiring hardware would otherwise leave a permanent ghost
// entry in every DAW's driver list.
// Re-enumerate the device: the "it is wedged, kick it" action.
//
// Resets the HARDWARE only. Saved settings and routing are deliberately
// untouched — the device comes back with the same rate, buffer, URB
// depth and the same matrix cells ticked. This is not "restore
// defaults"; it is a power cycle without reaching behind the desk.
//
// REMOVE + SCAN, not /restart-device. Measured 2026-08-17: restart-device
// leaves the MI_00 child's instance id BYTE-IDENTICAL
// (...6&9DCB64&30&0000 before and after), i.e. it stops and restarts the
// driver stack and the USB device is never re-enumerated. remove-device
// followed by scan-devices advances the suffix (&30 -> &31), which is
// the device genuinely coming back. The Tracker Pre flashing its LEDs on
// a plain restart is firmware reacting to SET_CONFIGURATION, not
// evidence of a reset — the 0204 and 0404 stayed silent because nothing
// had actually happened to them.
//
// The removal orphans the old devnode as a ghost, so sweep those after
// the scan the same way kernel/transport/install.ps1 does; otherwise
// they accumulate one per reset.
//
// The SERIAL-bearing parent id does not change, so ASIO slot bindings
// and hw_ routing keys survive — only the MI_00 child is renumbered.
static void ResetDeviceAction(PanelState* st, int dev_idx) {
    if (!st || dev_idx < 0 || dev_idx >= st->m.n_devs ||
        !st->m.dev_present[dev_idx]) return;

    wchar_t fam[64] = L"";
    wcsncpy_s(fam, _countof(fam), st->m.dev_label[dev_idx], _TRUNCATE);

    // What this is FOR: the firmware occasionally hiccups and the device
    // starts clicking / distorting / rambling. That is a wedged or desynced
    // isochronous endpoint, and tearing every pipe down and rebuilding it is
    // the standard cure. EMUSBK_IOCTL_RESET_DEVICE does exactly that —
    // Pipe_StopAll then Pipe_StartAll — and nothing more.
    //
    // It used to also issue a USB PORT reset. That BUGCHECKED the machine
    // (0x10D WDF_VIOLATION): WdfUsbTargetDeviceResetPortSynchronously cannot
    // run while a request from the device's own queue is outstanding, and the
    // IOCTL handler is exactly that. Removed in sys 1.0.0.12; doing it
    // properly needs a WDF work item after the request completes.
    //
    // What it is NOT, and never was: a power-on reset. Measured 2026-08-17
    // by setting the device to 192 kHz and seeing whether the rate survived:
    //
    //   pnputil /remove-device + /scan-devices ... rate survived
    //   USB port reset (while we still had it) ... rate survived
    //   physical unplug / replug ................. rate back to 44.1 kHz
    //
    // No USB-level reset cuts VBUS, so the firmware never sees a power-on.
    // Note those two properties are independent: clearing a wedged endpoint
    // does not require clearing firmware state, so "the rate survived" is
    // NOT evidence the reset is useless — it is the wrong question for this
    // symptom. Losing the port reset therefore costs little: it was the
    // weaker half of what this button did.
    //
    // AND IT DOES NOT CLEAR EVERY WEDGE (measured 2026-09-27). The 0204's
    // capture wedged by its known fault (0.5 ms playback alt at 44.1 kHz
    // while recording, via the smoke tool - the driver never runs that): a
    // Reset aborted all 8 capture URBs in flight (err 995), playback played
    // on, and the capture stayed empty until the stream ended. A condition
    // inside the box, as the contract already noted ("stayed empty through
    // pipe resets and alt cycles"); only a power cycle clears it. The text
    // below promises no more than that.
    wchar_t q[1000];
    swprintf(q, _countof(q),
             L"Reset %s?\n\n"
             L"Try this when the device has started clicking, distorting, "
             L"or dropping out. Every audio pipe is stopped and started "
             L"again.\n\n"
             // MEASURED 2026-09-17, not assumed: seven resets into a playing
             // mix cost three clicks by ear, and the hub kept the device
             // every time - no reopen, nothing marked lost. The old wording
             // ("LOSES it mid-stream and will have to reopen it") described
             // a teardown that does not happen to a healthy stream.
             L"Anything using it — a DAW, or the mixer — usually plays on, "
             L"with a click at that moment; it can also lose the device and "
             L"have to reopen it. Your settings and routing are kept.\n\n"
             L"If the glitching survives this, or its recording has gone "
             L"silent, the box itself needs a power-on reset, which USB "
             L"cannot do: unplug the device — and on the 0404, switch off "
             L"its power supply, since it does not run on USB power. Its "
             L"settings come back by themselves.",
             fam[0] ? fam : L"this device");
    if (MessageBoxW(st->hwnd_main, q, L"Reset device",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }

    // Straight to the driver — no pnputil, so no UAC prompt, and it is the
    // stronger of the two anyway: only a driver can issue a port reset.
    if (EngineResetDevice(st->m.devs[dev_idx].interface_path) != 0) {
        MessageBoxW(st->hwnd_main,
                    L"The reset request failed.\n\n"
                    L"The device may be open by another process, or it may "
                    L"have been unplugged.",
                    L"Reset device", MB_OK | MB_ICONERROR);
        return;
    }
    Sleep(1500);                                       // let PnP settle

    // The device drops and returns, so the instance the list is holding
    // is stale until PnP settles. Re-enumerate rather than waiting for
    // the hotplug debounce, so the row is right immediately.
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
    RoutingLoadAll(&st->m);
    if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, TRUE);
}

static void ForgetDeviceAction(PanelState* st, int dev_idx) {
    if (!st || dev_idx < 0 || dev_idx >= st->m.n_devs) return;

    wchar_t inst[128];
    wcsncpy_s(inst, _countof(inst), st->m.devs[dev_idx].instance_id, _TRUNCATE);
    if (!inst[0]) return;

    // Which slot holds it? Known already for a bound-absent row; a
    // present device has to be looked up.
    int slot = st->m.dev_slot[dev_idx];
    if (slot < 0) {
        for (int i = 0; i < MAX_DEVS; i++) {
            wchar_t key[96];
            swprintf(key, _countof(key), EMUSBK_REG_SLOTS_W L"\\%d", i);
            wchar_t bound[128] = L"";
            if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"InstanceId", bound, _countof(bound))) continue;
            if (_wcsicmp(bound, inst) == 0) { slot = i; break; }
        }
    }
    if (slot < 0) {
        MessageBoxW(st->hwnd_main,
                    L"This device has no ASIO slot binding to forget.",
                    L"Forget device", MB_OK | MB_ICONINFORMATION);
        return;
    }

    wchar_t name_w[80] = L"";
    wcsncpy_s(name_w, _countof(name_w), st->m.dev_label[dev_idx], _TRUNCATE);

    // Disconnected rows only. The button is disabled for connected
    // devices, but enforce it here as well: forgetting one would delete
    // a binding that the next registration immediately recreates, quite
    // possibly under a different name, breaking DAW projects that saved
    // the old one. Button state is a hint, not a guarantee.
    if (st->m.dev_present[dev_idx]) {
        MessageBoxW(st->hwnd_main,
                    L"This device is connected.\n\n"
                    L"Forget is for hardware you have retired — switch it "
                    L"off or unplug it first, then forget it.",
                    L"Forget device", MB_OK | MB_ICONINFORMATION);
        return;
    }

    wchar_t prompt[600];
    swprintf(prompt, _countof(prompt),
             L"Forget \"%s\"?\n\n"
             L"Its ASIO entry, its routing and its saved settings are "
             L"removed. If it is ever reconnected it will be treated as "
             L"new hardware.",
             name_w);
    if (MessageBoxW(st->hwnd_main, prompt, L"Forget device",
                    MB_YESNO | MB_ICONQUESTION) != IDYES) return;

    if (!st->asio_dll_path[0]) {
        if (!ResolveAsioDllPath(st->asio_dll_path,
                                _countof(st->asio_dll_path))) {
            MessageBoxW(st->hwnd_main, L"Could not locate emusbk_asio.dll.",
                        L"Forget device", MB_OK | MB_ICONERROR);
            return;
        }
    }

    // Elevated: delete the binding, then re-register. Re-registering is
    // what actually clears the ASIO host key and CLSID entries — the
    // unregister pass drops every host key and the register pass re-emits
    // only the bindings that remain, so the forgotten one simply is not
    // written back. Doing it this way keeps one source of truth for the
    // COM surface instead of hand-deleting keys here and hoping the two
    // agree.
    wchar_t cmd[1024];
    swprintf(cmd, _countof(cmd),
             L"/c reg delete \"HKLM\\" EMUSBK_REG_SLOTS_W L"\\%d\" /f "
             L"& regsvr32 /s \"%s\"",
             slot, st->asio_dll_path);
    // Judged by the BINDING (audit 2 EP2), not the exit code: the command
    // chains with `&`, so its code is regsvr32's alone. While the slot key
    // is still there the device is still known, and its routing and
    // settings stay with it - a refused prompt lands here too.
    (void)RunElevatedCmd(st->hwnd_main, cmd);
    {
        wchar_t sk[80];
        swprintf(sk, _countof(sk), EMUSBK_REG_SLOTS_W L"\\%d", slot);
        EmuSettingsKey k;
        if (EmuSettingsOpen(EMU_SETTINGS_MACHINE, sk, &k)) {
            EmuSettingsClose(&k);
            return;
        }
    }

    // HKCU leftovers need no elevation. Same shape as deleting a virtual,
    // and the same reason: these are keyed by identity, so a device that
    // ever came back would silently inherit routing and settings the user
    // thought they had discarded.
    {
        wchar_t hw_key[40];
        swprintf(hw_key, _countof(hw_key), EMUSBK_HW_KEY_FMT_W, InstanceIdHash(inst));

        // Its own routing row.
        wchar_t rk[200];
        swprintf(rk, _countof(rk), EMUSBK_REG_ROUTING_W L"\\%s", hw_key);
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, rk);   // the key itself too, see above

        // Its column, in every other row.
        RoutingColValueDelete(hw_key);

        // Its saved per-device settings.
        wchar_t safe[160];
        SanitiseInstanceForKey(inst, safe, _countof(safe));
        wchar_t dk[300];
        swprintf(dk, _countof(dk), EMUSBK_REG_DEVICES_W L"\\%s", safe);
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, dk);

        // The name it was given in this panel.
        DeviceLabelForget(inst);
        // Its output delay - and the others' if it was the farthest box
        // in "distance to listener" (OutDelayClear recomputes).
        OutDelayClear(&st->m, hw_key);
    }

    PanelDevicesEnumerate(st);
    DevListPopulate(st);
    RoutingLoadAll(&st->m);
    if (st->hwnd_matrix) {
        MatrixUpdateScrollbars(st->hwnd_matrix);
        InvalidateRect(st->hwnd_matrix, NULL, FALSE);
    }
}

// ---- Rename a device - in this panel only --------------------------
//
// The panel's name for a box (dev_label[], DeviceLabelSet in the model).
// The audio service, the ASIO driver, DAWs and Windows keep the box's own
// name ("0404 (2)", engine/emusbk_devname.h): strips, routes and DAW
// projects are keyed by it, so nothing moves and nothing is elevated.

static void DevNamesChanged(PanelState* st);

typedef struct RenameDevCtx {
    PanelState* st;
    wchar_t     inst[128];    // the box, by identity: see RenameDevIndex
    wchar_t     name[80];     // in: its current name; out: the new one
    int         accepted;
} RenameDevCtx;

// Where the box is in the list NOW. The dialog is modal and the panel's
// timers keep running under it, so a hotplug can re-enumerate - and
// re-sort - the devices while it is open; an index taken before would
// name another box. -1 once it is gone.
static int RenameDevIndex(const PanelState* st, const wchar_t* inst) {
    for (int i = 0; st && inst[0] && i < st->m.n_devs; i++) {
        if (_wcsicmp(st->m.devs[i].instance_id, inst) == 0) return i;
    }
    return -1;
}

static INT_PTR CALLBACK RenameDevDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    RenameDevCtx* ctx = (RenameDevCtx*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        ctx = (RenameDevCtx*)lp;
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)ctx);
        const int di = RenameDevIndex(ctx->st, ctx->inst);
        wchar_t note[160];
        _snwprintf_s(note, _countof(note), _TRUNCATE,
                     L"Shown only in this panel. The audio service, DAWs and "
                     L"Windows keep calling it \"%s\".",
                     di >= 0 ? ctx->st->m.dev_name[di] : L"?");
        SetDlgItemTextW(hDlg, IDC_RENDEV_NOTE, note);
        SendDlgItemMessageW(hDlg, IDC_NAME_EDIT, EM_SETLIMITTEXT, EMU_DEV_LABEL_MAX, 0);
        SetDlgItemTextW(hDlg, IDC_NAME_EDIT, ctx->name);
        SendDlgItemMessageW(hDlg, IDC_NAME_EDIT, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(hDlg, IDC_NAME_EDIT));
        return FALSE;   // focus set here
    }
    case WM_COMMAND:
        if (!ctx) return FALSE;
        if (LOWORD(wp) == IDOK) {
            wchar_t buf[120];
            GetDlgItemTextW(hDlg, IDC_NAME_EDIT, buf, _countof(buf));
            const int di = RenameDevIndex(ctx->st, ctx->inst);
            if (di < 0) {                  // unplugged and forgotten meanwhile
                EndDialog(hDlg, IDCANCEL);
                return TRUE;
            }
            const wchar_t* why = NULL;
            switch (DeviceLabelCheck(&ctx->st->m, di, buf)) {
            case EMU_NAME_OK:       break;
            case EMU_NAME_TOO_LONG: why = L"Name too long (max 32 characters)."; break;
            case EMU_NAME_BAD_CHAR: why = L"Name contains a control character."; break;
            case EMU_NAME_RESERVED: why = L"This name is reserved: Mixer, MixerOut, MixerIn, "
                                          L"hw_*, and the devices' own names such as "
                                          L"\"0404 (1)\"."; break;
            default:                why = L"Another device, endpoint or aggregate already "
                                          L"has this name."; break;
            }
            if (why) {
                MessageBoxW(hDlg, why, L"Rename device", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            wcsncpy_s(ctx->name, _countof(ctx->name), buf, _TRUNCATE);
            ctx->accepted = 1;
            EndDialog(hDlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}

static void RenameDeviceAction(HWND page, PanelState* st, int dev_idx) {
    if (!st || dev_idx < 0 || dev_idx >= st->m.n_devs) return;

    RenameDevCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    wcsncpy_s(ctx.inst, _countof(ctx.inst), st->m.devs[dev_idx].instance_id, _TRUNCATE);
    if (!ctx.inst[0]) return;
    // Opens on its panel name - kept while "Show original names" hides
    // it - or, never renamed, on its own, ready to type over.
    DeviceLabelGet(&st->m, dev_idx, ctx.name, _countof(ctx.name));
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(page, GWLP_HINSTANCE);
    if (DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_REN_DEVICE), page,
                        RenameDevDlgProc, (LPARAM)&ctx) != IDOK || !ctx.accepted) {
        return;
    }
    const int di = RenameDevIndex(st, ctx.inst);
    if (di < 0) return;
    if (!DeviceLabelSet(&st->m, di, ctx.name)) {
        MessageBoxW(page, L"The name could not be saved.", L"Rename device",
                    MB_OK | MB_ICONERROR);
        return;
    }
    DevNamesChanged(st);
}

// The names the panel shows changed - a rename, or "Show original names".
//
// The list is sorted by the shown name, so a box may change places - in
// the list and in the matrix. What a hotplug does after re-enumerating
// (emusbk_panel.c), for the same reason: indices moved.
static void DevNamesChanged(PanelState* st) {
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
    RoutingLoadAll(&st->m);
    st->matrix_selected_row = -1;
    st->matrix_sel_anchor   = -1;
    memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
    st->matrix_sel_net[0]   = L'\0';
    if (st->hwnd_matrix) {
        MatrixUpdateScrollbars(st->hwnd_matrix);
        InvalidateRect(st->hwnd_matrix, NULL, FALSE);
    }
    MatrixEndpointButtonsSync(st);         // nothing selected: both disabled
}

static void RefreshAsioRegistrations(PanelState* st) {
    if (!st->asio_dll_path[0]) {
        if (!ResolveAsioDllPath(st->asio_dll_path,
                                _countof(st->asio_dll_path))) {
            MessageBoxW(st->hwnd_main,
                        L"Could not locate emusbk_asio.dll.\n"
                        L"Run install.ps1 elevated to register the ASIO driver.",
                        L"Emusbk Control Panel",
                        MB_OK | MB_ICONERROR);
            return;
        }
    }

    wchar_t args[MAX_PATH + 16];
    swprintf(args, _countof(args), L"/s \"%s\"", st->asio_dll_path);

    SHELLEXECUTEINFOW si = { sizeof(si) };
    si.lpVerb        = L"runas";   // triggers UAC for elevation
    si.lpFile        = L"regsvr32.exe";
    si.lpParameters  = args;
    si.nShow         = SW_HIDE;
    si.fMask         = SEE_MASK_NOCLOSEPROCESS;

    if (!ShellExecuteExW(&si)) {
        DWORD err = GetLastError();
        if (err == ERROR_CANCELLED) {
            // User clicked No on UAC prompt — silent.
            return;
        }
        wchar_t msg[256];
        swprintf(msg, _countof(msg),
                 L"Could not launch regsvr32 (GetLastError = %lu).", err);
        MessageBoxW(st->hwnd_main, msg,
                    L"Emusbk Control Panel", MB_OK | MB_ICONERROR);
        return;
    }

    // Wait for regsvr32 to finish so we re-enumerate against fresh state -
    // and keep its answer: /s silences regsvr32's own message box, success
    // and failure alike, so without this the button said nothing either
    // way (2026-11-01).
    DWORD code = 0;
    int   done = 0;
    if (si.hProcess) {
        done = WaitForSingleObject(si.hProcess, 30000) == WAIT_OBJECT_0 &&
               GetExitCodeProcess(si.hProcess, &code);
        CloseHandle(si.hProcess);
    }

    // Re-enumerate and repopulate.
    PanelDevicesEnumerate(st);
    DevListPopulate(st);

    // Said in the tray, as every outcome is.
    if (!done) {
        TrayNotify(st, L"ASIO registrations",
                   L"The refresh did not finish within 30 seconds. Look at the "
                   L"Devices list, and refresh again if a box is still not registered.");
    } else if (code != 0) {
        wchar_t m[200];
        swprintf(m, _countof(m), L"The refresh failed (regsvr32 exit code %lu). "
                                 L"The ASIO entries are as they were.", code);
        TrayNotify(st, L"ASIO registrations", m);
    } else {
        TrayNotify(st, L"ASIO registrations",
                   L"Refreshed: every connected box has its ASIO entry.");
    }
}

// =====================================================================
// OFFER ASIO REGISTRATION FOR A NEWLY CONNECTED BOX.
//
// Registration is what puts a box in a DAW's ASIO driver list, and it
// happens only when DllRegisterServer runs: it gives every box PRESENT at
// that moment a slot of its own. A box connected afterwards binds to the
// driver and works everywhere else at once - mixer, matrix, bridges - but
// no DAW can see it, and the only hint used to be its row reading "Not
// registered" and a button to find. The panel now asks, in words that say
// what registering does and what it does not (2026-10-15).
//
// WHEN: after every enumeration that could have found one - start-up and
// each hotplug pass - and when the window comes back from the tray.
// Hidden in the tray it does NOT open a dialog over whatever the user is
// doing (a DAW, mid-take): a balloon says the box is here, and the
// question waits until the window is opened (or the balloon clicked).
//
// NOT NAGGING: a box is asked about once per session. "Don't ask again"
// is remembered per box (HKCU\Software\emusbk\AsioDeclined, value name =
// instance id) and forgotten once the box is registered by any route.
//
// Register runs RefreshAsioRegistrations - the same elevated regsvr32 the
// button runs. DllRegisterServer registers EVERY unregistered box present
// (it has no per-device form), so a box someone declined is registered
// too if it happens to be connected then; boxes already registered keep
// their slots and names either way.
// =====================================================================
static const wchar_t kAsioDeclinedKey[] = EMUSBK_REG_ASIODECLINED_W;

static int AsioDeclined(const wchar_t* inst) {
    DWORD v = 0, cb = sizeof(v);
    return RegGetValueW(HKEY_CURRENT_USER, kAsioDeclinedKey, inst,
                        RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS && v != 0;
}

static void AsioSetDeclined(const wchar_t* inst, int on) {
    HKEY h = NULL;
    if (on) {
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kAsioDeclinedKey, 0, NULL, 0,
                            KEY_SET_VALUE, NULL, &h, NULL) != ERROR_SUCCESS) return;
        const DWORD v = 1;
        RegSetValueExW(h, inst, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    } else {
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kAsioDeclinedKey, 0,
                          KEY_SET_VALUE, &h) != ERROR_SUCCESS) return;
        RegDeleteValueW(h, inst);
    }
    RegCloseKey(h);
}

static int AsioListHas(wchar_t (*list)[128], int n, const wchar_t* inst) {
    for (int i = 0; i < n; i++) {
        if (_wcsicmp(list[i], inst) == 0) return 1;
    }
    return 0;
}

static void AsioListAdd(wchar_t (*list)[128], int* n, const wchar_t* inst) {
    if (*n >= MAX_DEVS || AsioListHas(list, *n, inst)) return;
    wcsncpy_s(list[*n], 128, inst, _TRUNCATE);
    (*n)++;
}

#define ASIO_OFFER_REGISTER 100
#define ASIO_OFFER_LATER    101

// The shield on Register: it IS an administrator action, and saying so on
// the button beats a UAC prompt that seems to come from nowhere.
static HRESULT CALLBACK AsioOfferCallback(HWND h, UINT note, WPARAM wp,
                                          LPARAM lp, LONG_PTR ref) {
    (void)wp; (void)lp; (void)ref;
    if (note == TDN_CREATED) {
        SendMessageW(h, TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE,
                     ASIO_OFFER_REGISTER, TRUE);
    }
    return S_OK;
}

void OfferAsioRegistration(PanelState* st) {
    if (!st || !st->hwnd_main) return;
    if (st->asio_offer_busy) { st->asio_offer_again = 1; return; }

    // ONLY WHERE ASIO IS IN USE. Registration is optional (the packaged
    // installer's "Register ASIO drivers"); a machine set up without it
    // has no hardware slot registered at all, and asking about every box
    // that arrives would be nagging someone who already said no.
    {
        wchar_t reg[MAX_PATH];
        if (!ResolveRegisteredAsioDllPath(reg, _countof(reg))) return;
    }

    // The candidates: connected, not registered, not declined, not asked
    // about yet this session.
    int idx[MAX_DEVS];
    int n = 0;
    for (int i = 0; i < st->m.n_devs && i < MAX_DEVS; i++) {
        const wchar_t* inst = st->m.devs[i].instance_id;
        if (!st->m.dev_present[i] || !inst[0]) continue;
        if (DeviceIsRegistered(inst)) {
            if (AsioDeclined(inst)) AsioSetDeclined(inst, 0);
            continue;
        }
        if (AsioDeclined(inst)) continue;
        if (AsioListHas(st->asio_asked, st->n_asio_asked, inst)) continue;
        idx[n++] = i;
    }
    if (n == 0) return;

    // "the 0404 (1)" / "the 0404 (1) and the 0204 (1)" / a list.
    wchar_t names[300] = L"";
    for (int k = 0; k < n; k++) {
        wchar_t fam[40] = L"";
        wcsncpy_s(fam, _countof(fam), st->m.dev_label[idx[k]], _TRUNCATE);
        if (!fam[0]) wcscpy_s(fam, _countof(fam), L"E-mu device");
        if (k > 0) {
            wcsncat_s(names, _countof(names), (k == n - 1) ? L" and " : L", ",
                      _TRUNCATE);
        }
        wcsncat_s(names, _countof(names), L"the ", _TRUNCATE);
        wcsncat_s(names, _countof(names), fam, _TRUNCATE);
    }

    // IN THE TRAY: announce, once per box per session, and leave the
    // question for when the window is opened.
    const int shown = IsWindowVisible(st->hwnd_main) && !IsIconic(st->hwnd_main);
    if (!shown) {
        int fresh = 0;
        for (int k = 0; k < n; k++) {
            const wchar_t* inst = st->m.devs[idx[k]].instance_id;
            if (!AsioListHas(st->asio_told, st->n_asio_told, inst)) {
                AsioListAdd(st->asio_told, &st->n_asio_told, inst);
                fresh = 1;
            }
        }
        if (fresh) {
            wchar_t text[256];
            _snwprintf_s(text, _countof(text), _TRUNCATE,
                         L"%s %s connected and working. Open the control panel "
                         L"to add %s to your DAW's list of ASIO drivers.",
                         names, n == 1 ? L"is" : L"are", n == 1 ? L"it" : L"them");
            // Capitalise the leading "the" for a sentence start.
            if (text[0] == L't') text[0] = L'T';
            TrayNotify(st, L"New E-mu device", text);
        }
        return;
    }

    st->asio_offer_busy = 1;
    for (int k = 0; k < n; k++) {
        AsioListAdd(st->asio_asked, &st->n_asio_asked, st->m.devs[idx[k]].instance_id);
    }

    wchar_t instruction[256];
    _snwprintf_s(instruction, _countof(instruction), _TRUNCATE,
                 L"Add %s to your DAW?", names);
    wchar_t content[1200];
    // Where it already works - the bridges only when their driver is here.
    const wchar_t* works_in = EmuBridgeAvailable()
        ? L"in the mixer, in the routing matrix and through the "
          L"system-audio bridges"
        : L"in the mixer and in the routing matrix";
    _snwprintf_s(content, _countof(content), _TRUNCATE,
        L"%s %s connected and already %s: %s.\n\n"
        L"Registering %s as an ASIO driver adds %s to the driver list of "
        L"recording software, so a DAW can play and record through %s "
        L"directly. Nothing else "
        L"changes: devices that are already registered keep their entries, "
        L"and your settings and routing stay as they are.\n\n"
        L"Windows will ask for administrator permission once, because ASIO "
        L"drivers are registered for the whole computer.",
        names, n == 1 ? L"is" : L"are", n == 1 ? L"works" : L"work",
        works_in,
        n == 1 ? L"it" : L"them", n == 1 ? L"it" : L"them",
        n == 1 ? L"it" : L"them");
    if (content[0] == L't') content[0] = L'T';

    TASKDIALOG_BUTTON buttons[2] = {
        { ASIO_OFFER_REGISTER, L"Register" },
        { ASIO_OFFER_LATER,    L"Not now" },
    };
    TASKDIALOGCONFIG tc;
    memset(&tc, 0, sizeof(tc));
    tc.cbSize             = sizeof(tc);
    tc.hwndParent         = st->hwnd_main;
    tc.dwFlags            = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    tc.pszWindowTitle     = L"New E-mu device";
    tc.pszMainIcon        = TD_INFORMATION_ICON;
    tc.pszMainInstruction = instruction;
    tc.pszContent         = content;
    tc.cButtons           = 2;
    tc.pButtons           = buttons;
    tc.nDefaultButton     = ASIO_OFFER_REGISTER;
    tc.pszVerificationText = (n == 1) ? L"Don't ask again for this device"
                                      : L"Don't ask again for these devices";
    tc.pszFooter          = L"You can do it later with \"Refresh ASIO "
                            L"registrations\" on the Devices tab.";
    tc.pszFooterIcon      = TD_INFORMATION_ICON;
    tc.pfCallback         = AsioOfferCallback;

    int  button = 0;
    BOOL never  = FALSE;
    if (SUCCEEDED(TaskDialogIndirect(&tc, &button, NULL, &never))) {
        if (button == ASIO_OFFER_REGISTER) {
            RefreshAsioRegistrations(st);
        } else if (never) {
            for (int k = 0; k < n; k++) {
                AsioSetDeclined(st->m.devs[idx[k]].instance_id, 1);
            }
        }
    }
    st->asio_offer_busy = 0;
    if (st->asio_offer_again) {
        st->asio_offer_again = 0;
        PostMessageW(st->hwnd_main, WMAPP_ASIO_OFFER, 0, 0);
    }
}

// =====================================================================
// Tab-page dialog procs — minimal, just route notifications back up
// to the main dialog where the state lives.
// =====================================================================
// WM_NOTIFY / WM_COMMAND from controls inside a child dialog go to the
// child's dialog proc — NOT the main dialog. So the ListView's NM_DBLCLK
// and the Refresh button's BN_CLICKED both land here. Resolve PanelState
// via the main dialog's GWLP_USERDATA (the main dialog is our parent).
// Device indices for every SELECTED row, resolved through lParam.
//
// Through lParam and not the visual row: the list sorts, so row order and
// device order are unrelated. Getting that wrong acts on the wrong
// device, and two of these actions are destructive.
int DevListSelected(PanelState* st, int* out, int max) {
    int n = 0;
    if (!st || !st->hwnd_devlist) return 0;
    int row = -1;
    while (n < max) {
        row = ListView_GetNextItem(st->hwnd_devlist, row, LVNI_SELECTED);
        if (row < 0) break;
        LVITEMW li = {0};
        li.iItem = row;
        li.mask  = LVIF_PARAM;
        if (ListView_GetItem(st->hwnd_devlist, &li)) {
            const int idx = (int)li.lParam;
            if (idx >= 0 && idx < st->m.n_devs) out[n++] = idx;
        }
    }
    return n;
}

// Right-click menu for the device list.
//
// Edit / Forget / Dump / Reset are per-ROW actions, so the row is where
// they belong. As buttons they sat at the far end of the dialog from the
// thing they acted on, and were greyed most of the time.
//
// Each item keeps the ID its button had, so the existing WM_COMMAND
// handlers serve both without duplication.
static void DevListContextMenu(HWND hDlg, PanelState* st, POINT pt) {
    if (!st || !st->hwnd_devlist) return;
    int sel[MAX_DEVS];
    const int n_sel = DevListSelected(st, sel, MAX_DEVS);

    // What the selection allows. A mixed selection enables an action if
    // ANY row can take it; the handlers skip the rows that cannot, which
    // is friendlier than greying the item and saying nothing.
    int any_present = 0, any_absent = 0;
    for (int i = 0; i < n_sel; i++) {
        if (st->m.dev_present[sel[i]]) any_present = 1;
        else                             any_absent  = 1;
    }

    // An AGGREGATE row selected on its own, and whether the selected
    // devices are all in one aggregate. Both decide a menu item each.
    const int sel_agg = DevListSelectedAggregate(st);
    int all_members = (n_sel > 0);
    for (int i = 0; all_members && i < n_sel; i++) {
        if (sel[i] >= MAX_DEVS || !st->m.dev_aggregated[sel[i]]) {
            all_members = 0;
        }
    }

    // Devices that could JOIN an existing aggregate: present, and not
    // already in one. The same test as can_aggregate below minus its
    // "two of them" rule - two devices are needed to CREATE an
    // aggregate, but adding one to an aggregate that exists is an
    // ordinary thing to want.
    int can_join = (n_sel >= 1) && (st->m.n_aggregates > 0);
    for (int i = 0; can_join && i < n_sel; i++) {
        wchar_t hk[32], owner[80];
        DevHwKey(&st->m, sel[i], hk, _countof(hk));
        if (!st->m.dev_present[sel[i]] ||
            AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) {
            can_join = 0;
        }
    }

    // Aggregating needs at least two devices, all present, none already
    // in an aggregate, and a free slot to hold the endpoint. Offered
    // exactly when it would work rather than offered always and refused
    // afterwards.
    int can_aggregate = (n_sel >= 2) &&
                        (n_sel <= EMUSBK_MAX_DESTINATIONS) &&
                        (CountCreatableOfKind(EMU_SLOT_AGGREGATE) > 0);
    for (int i = 0; can_aggregate && i < n_sel; i++) {
        wchar_t hk[32], owner[64];
        DevHwKey(&st->m, sel[i], hk, _countof(hk));
        if (!st->m.dev_present[sel[i]] ||
            AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) {
            can_aggregate = 0;
        }
    }

    if (pt.x == -1 && pt.y == -1) {          // keyboard (Shift+F10)
        RECT rc;
        GetWindowRect(st->hwnd_devlist, &rc);
        pt.x = rc.left + 16;
        pt.y = rc.top  + 16;
    }

    HMENU m = CreatePopupMenu();
    if (!m) return;
    // ONE ROW, a device or an aggregate: Edit and Rename act on whichever
    // it is (their handlers fall back to DevListSelectedAggregate). The
    // aggregate row is not a device, so n_sel alone greyed both on it.
    const int one_row = (n_sel == 1) || (n_sel == 0 && sel_agg >= 0);
    // A MEMBER row has neither a settings page nor a calibration of its
    // own (DevMemberOfAggregate): both greyed rather than opened and then
    // refused. Its aggregate's row has the settings.
    const int sel_member = (n_sel == 1) && DevMemberOfAggregate(st, sel[0]) >= 0;
    // Edit takes ONE row: it opens that device's (or aggregate's)
    // settings dialog, and four dialogs at once is not a feature.
    AppendMenuW(m, MF_STRING | ((one_row && !sel_member) ? MF_ENABLED : MF_GRAYED),
                IDC_EDIT_DEV, L"Edit settings");
    // ONE present device: the measurement loops that box's own Line Out
    // into its Input (emusbk_panel_latcal.c).
    AppendMenuW(m, MF_STRING | ((n_sel == 1 && st->m.dev_present[sel[0]] && !sel_member)
                                    ? MF_ENABLED : MF_GRAYED),
                IDC_MEASURE_LATENCY, L"Calibrate latency\x2026");
    // ONE present device: it says its own name out of outputs 1/2, over
    // whatever it is playing - the way to tell two alike boxes apart.
    AppendMenuW(m, MF_STRING | ((n_sel == 1 && st->m.dev_present[sel[0]]) ? MF_ENABLED
                                                                         : MF_GRAYED),
                IDC_IDENTIFY_DEV, L"Identify (say its name)");
    // ONE box, connected or not: the delay is where its speaker stands, set
    // ahead of plugging in as well as after (emusbk_panel_delay.c).
    AppendMenuW(m, MF_STRING | (n_sel == 1 ? MF_ENABLED : MF_GRAYED),
                IDC_OUTDELAY_DEV, L"Output delay\x2026");
    // DevFwBlocked: one free box of a model the firmware is for. Greyed with
    // the reason when it is the wrong model, a member or in use, so it is
    // not a mystery.
    {
        const int fw = (n_sel == 1) ? DevFwBlocked(st, sel[0]) : DEV_FW_NO;
        AppendMenuW(m, MF_STRING | (fw == 0 ? MF_ENABLED : MF_GRAYED), IDC_FW_UPDATE_DEV,
                    fw == DEV_FW_MODEL  ? L"Update firmware (not supported)"
                  : fw == DEV_FW_MEMBER ? L"Update firmware (aggregate member)"
                  : fw == DEV_FW_IN_USE ? L"Update firmware (in use)"
                  :                       L"Update firmware\x2026");
    }
    // ONE row: a device, connected or not, gets the name this panel
    // shows for it; an aggregate is renamed (its ASIO entry too).
    AppendMenuW(m, MF_STRING | (one_row ? MF_ENABLED : MF_GRAYED),
                IDC_RENAME_DEV, L"Rename\x2026");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (any_absent  ? MF_ENABLED : MF_GRAYED),
                IDC_FORGET_DEV, L"Forget device");
    AppendMenuW(m, MF_STRING | (any_present ? MF_ENABLED : MF_GRAYED),
                IDC_DUMP_DESC, L"Dump descriptor");
    // Two items, not one: the plain dump reads the driver's descriptor
    // cache and is safe while a DAW streams; the probe issues live control
    // transfers to the box. The ellipsis follows the file's convention for
    // an item that goes and does something further.
    AppendMenuW(m, MF_STRING | (any_present ? MF_ENABLED : MF_GRAYED),
                IDC_DUMP_DESC_PROBE, L"Dump descriptor + probe\x2026");
    AppendMenuW(m, MF_STRING | (any_present ? MF_ENABLED : MF_GRAYED),
                IDC_RESET_DEVICE, L"Reset device");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    // TWO OR MORE present devices, none already spoken for. Aggregating
    // one device is just that device, and a device can only belong to
    // one aggregate - so the item is offered exactly when it would
    // work, rather than offered always and refused afterwards.
    AppendMenuW(m, MF_STRING | (can_aggregate ? MF_ENABLED : MF_GRAYED),
                IDC_AGGREGATE_DEV, L"Aggregate devices\x2026");
    // A SUBMENU rather than a prompt: which aggregate is the entire
    // question, and a dialog to answer it would be a dialog holding one
    // combo box.
    //
    // It lists ONLY the ones the selection would fit in. The list
    // answers "where can this go", so an aggregate with no room is not
    // an answer to it - and its occupancy is a number the reader would
    // have to be told the meaning of (devices, not channels) to learn
    // nothing they can act on.
    HMENU addto = CreatePopupMenu();
    if (addto) {
        int n_fit = 0;
        for (int i = 0; i < st->m.n_aggregates && i < MAX_VIRT_SLOTS; i++) {
            wchar_t mem[512];
            const int have =
                AggregateMembersGet(st->m.aggregates[i].name, mem,
                                    _countof(mem))
                ? AggregateCount(mem) : 0;
            if (have + n_sel > EMUSBK_MAX_DESTINATIONS) continue;
            // Nothing sets a width here on purpose: Windows sizes a
            // popup menu to its widest item, so the list already grows
            // to the longest name and shrinks back when that one goes.
            wchar_t label[176];
            MenuLabelFromName(st->m.aggregates[i].name, label,
                              _countof(label));
            AppendMenuW(addto, MF_STRING, IDC_AGG_ADDTO_BASE + i, label);
            n_fit++;
        }
        // Nowhere to put it is the same state as no aggregates at all,
        // so it greys out the same way rather than opening an empty
        // submenu.
        AppendMenuW(m, MF_POPUP | (can_join && n_fit ? MF_ENABLED
                                                     : MF_GRAYED),
                    (UINT_PTR)addto, L"Add to aggregate");
    }
    // WHICH CLOCK the aggregate runs on: hardware sync (0404s sharing
    // the master's clock over S/PDIF, nothing resampled) or the software
    // clock (every member resampled to a PC timer).
    HMENU clockm = CreatePopupMenu();
    if (clockm && sel_agg >= 0) {
        wchar_t cur[64], mem[512];
        AggregateMasterGet(st->m.aggregates[sel_agg].name, cur, _countof(cur));
        const int soft = (_wcsicmp(cur, L"software") == 0);

        // TWO ITEMS, not one per member: this picks the MODE. Which
        // member is the hardware clock is the Master button's job on
        // the member's row (the master is its own setting, owner
        // 2026-10-19), and two places to pick it could disagree.
        AppendMenuW(clockm, MF_STRING | (soft ? MF_CHECKED : MF_UNCHECKED),
                    IDC_AGG_CLOCK_BASE, L"Software clock");

        // Name the box it lands on: the master if one is named, else
        // the first member - what AggregateSetClock picks coming from
        // software.
        wchar_t label[120];
        wchar_t nm[80], key[64];
        nm[0] = key[0] = L'\0';
        if (!soft && cur[0]) {
            wcsncpy_s(key, _countof(key), cur, _TRUNCATE);
        } else if (AggregateMembersGet(st->m.aggregates[sel_agg].name, mem,
                                       _countof(mem))) {
            const wchar_t* e = wcschr(mem, L',');
            const size_t len = e ? (size_t)(e - mem) : wcslen(mem);
            if (len > 0 && len < _countof(key)) {
                wmemcpy(key, mem, len);
                key[len] = L'\0';
            }
        }
        const int pair = key[0] ? AggregateMemberPair(
                             st, st->m.aggregates[sel_agg].name, key) : -1;
        for (int di = 0; key[0] && di < st->m.n_devs; di++) {
            wchar_t hk[32];
            DevHwKey(&st->m, di, hk, _countof(hk));
            if (_wcsicmp(hk, key) == 0) {
                MenuLabelFromName(st->m.dev_label[di], nm, _countof(nm));
                break;
            }
        }
        // HARDWARE SYNC IS FOR 0404s ALONE (owner, 2026-10-20): for any
        // other members the item is there, greyed, saying why - a missing
        // item would leave the user hunting for it.
        mem[0] = L'\0';
        AggregateMembersGet(st->m.aggregates[sel_agg].name, mem, _countof(mem));
        const int all_0404 = AggregateAll0404(&st->m, mem);
        if (!all_0404) {
            wcsncpy_s(label, _countof(label),
                      L"Hardware sync  -  needs every member to be a 0404",
                      _TRUNCATE);
        } else if (nm[0] && pair >= 0) {
            swprintf(label, _countof(label), L"Hardware sync  -  master %s (%d/%d)",
                     nm, pair * 2 + 1, pair * 2 + 2);
        } else {
            wcsncpy_s(label, _countof(label), L"Hardware sync", _TRUNCATE);
        }
        AppendMenuW(clockm, MF_STRING | (soft ? MF_UNCHECKED : MF_CHECKED) |
                            (all_0404 ? 0 : MF_GRAYED),
                    IDC_AGG_CLOCK_BASE + 1, label);

        AppendMenuW(m, MF_POPUP, (UINT_PTR)clockm, L"Clock source");
    } else if (clockm) {
        DestroyMenu(clockm);
    }
    // On the AGGREGATE row: dissolve the whole thing. On a MEMBER row:
    // take just that device out. Two items rather than one that means
    // different things depending on what is highlighted. (Renaming it is
    // Rename... at the top, which acts on the aggregate row.)
    AppendMenuW(m, MF_STRING | (sel_agg >= 0 ? MF_ENABLED : MF_GRAYED),
                IDC_AGG_REMOVE, L"Delete aggregate");
    AppendMenuW(m, MF_STRING | (all_members ? MF_ENABLED : MF_GRAYED),
                IDC_AGG_LEAVE, L"Remove from aggregate");


    const int cmd = (int)TrackPopupMenu(
        m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
        pt.x, pt.y, 0, hDlg, NULL);
    DestroyMenu(m);
    if (cmd) SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
}

INT_PTR CALLBACK PageDevicesProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        // Tooltips for the three member-ordering buttons.
        //
        // THEY CARRY THE WHOLE EXPLANATION, because there is no longer a
        // confirmation dialog to carry it. Reordering renumbers the
        // aggregate's ASIO channels, which people should know - and a
        // Yes/No on every click turned sorting three members into a
        // six-dialog chore, after which the prompt is dismissed unread
        // and warns nobody. Here it is readable BEFORE the click instead
        // of in the way of it.
        HWND tip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
                                   WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                   CW_USEDEFAULT, CW_USEDEFAULT,
                                   CW_USEDEFAULT, CW_USEDEFAULT,
                                   hDlg, NULL,
                                   (HINSTANCE)GetWindowLongPtrW(
                                       hDlg, GWLP_HINSTANCE), NULL);
        if (tip) {
            // Wide enough for a paragraph; the default is one line and
            // silently truncates the rest.
            SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, 420);
            PanelTipDelays(tip);
            static const struct { int id; const wchar_t* text; } kTips[] = {
                { IDC_AGG_MAKE_MASTER,
                  L"Make this device the aggregate's clock master.\n\n"
                  L"That member is never resampled; the others are "
                  L"servoed to it.\n\n"
                  L"It stays on the channels it has \x2014 nothing is "
                  L"renumbered, so a DAW project using this endpoint "
                  L"keeps every track where it was." },
                { IDC_AGG_MOVE_UP,
                  L"Move this device one pair earlier \x2014 5/6 to 3/4, "
                  L"3/4 to 1/2.\n\n"
                  L"The member order IS the channel order, so this "
                  L"RENUMBERS the aggregate's ASIO channels and a DAW "
                  L"project using this endpoint will find its tracks on "
                  L"different outputs.\n\n"
                  L"The clock master does not change." },
                { IDC_AGG_MOVE_DOWN,
                  L"Move this device one pair later \x2014 1/2 to 3/4, "
                  L"3/4 to 5/6.\n\n"
                  L"The member order IS the channel order, so this "
                  L"RENUMBERS the aggregate's ASIO channels and a DAW "
                  L"project using this endpoint will find its tracks on "
                  L"different outputs.\n\n"
                  L"The clock master does not change." },
            };
            for (int i = 0; i < (int)(sizeof(kTips) / sizeof(kTips[0])); i++) {
                HWND b = GetDlgItem(hDlg, kTips[i].id);
                if (!b) continue;
                TTTOOLINFOW ti;
                memset(&ti, 0, sizeof(ti));
                ti.cbSize   = sizeof(ti);
                ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
                ti.hwnd     = hDlg;
                ti.uId      = (UINT_PTR)b;
                ti.lpszText = (LPWSTR)kTips[i].text;
                SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            }
        }
        // The store's state: the first enumeration has already read it.
        CheckDlgButton(hDlg, IDC_SHOW_ORIG_NAMES,
                       DeviceLabelsShowOriginal() ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    }

    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)lp;
        HWND parent = GetParent(hDlg);
        PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
        if (!st) return FALSE;
        if (nh->hwndFrom != st->hwnd_devlist) return FALSE;

        // Tint Disconnected rows to match the routing matrix. The list
        // is owner-drawn only for this; everything else stays default,
        // so sorting, selection and theming keep working.
        if (nh->code == NM_CUSTOMDRAW) {
            NMLVCUSTOMDRAW* cd = (NMLVCUSTOMDRAW*)lp;
            switch (cd->nmcd.dwDrawStage) {
            case CDDS_PREPAINT:
                SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_NOTIFYITEMDRAW);
                return TRUE;
            case CDDS_ITEMPREPAINT: {
                // lParam, not the row index: the list sorts.
                LVITEMW li = {0};
                li.iItem = (int)cd->nmcd.dwItemSpec;
                li.mask  = LVIF_PARAM;
                int idx = -1;
                if (ListView_GetItem(st->hwnd_devlist, &li)) idx = (int)li.lParam;
                if (idx >= 0 && idx < st->m.n_devs) {
                    const DevStatus dsx = DevStatusOf(st, idx);
                    COLORREF bk = DevStatusBk(dsx);
                    // An unregistered device is a CONFIGURATION fault -
                    // it works but no DAW can select it - so it outranks
                    // the running states. Disconnected / Lost still win:
                    // those say the hardware is unusable at all.
                    if (!st->m.dev_registered[idx] &&
                        dsx != DEV_ST_DISCONNECTED && dsx != DEV_ST_LOST &&
                        dsx != DEV_ST_NOT_ANSWERING) {
                        bk = CLR_ST_UNREG;
                    }
                    // Assigning CLR_DEFAULT would still override the
                    // theme; skip the write entirely so Idle rows draw
                    // exactly as an untouched list does.
                    if (bk != CLR_ST_NONE) cd->clrTextBk = bk;
                }
                // No per-column pass: the clock master is named in the
                // "In use by" column, not drawn bold (2026-10-20).
                SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_DODEFAULT);
                return TRUE;
            }
            default:
                SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_DODEFAULT);
                return TRUE;
            }
        }

        if (nh->code == NM_RCLICK) {
            POINT pt;
            GetCursorPos(&pt);
            DevListContextMenu(hDlg, st, pt);
            return TRUE;
        }

        if (nh->code == NM_DBLCLK) {
            int sel = ListView_GetNextItem(st->hwnd_devlist, -1, LVNI_SELECTED);
            if (sel >= 0) {
                // sel is the physical row; resolve to the underlying
                // device via lParam so sorting doesn't break this.
                LVITEMW li = {0};
                li.iItem = sel;
                li.mask  = LVIF_PARAM;
                if (ListView_GetItem(st->hwnd_devlist, &li)) {
                    int dev_idx = (int)li.lParam;
                    if (dev_idx >= 0 && dev_idx < st->m.n_devs) {
                        // A member's settings ARE its aggregate's.
                        const int ai = DevMemberOfAggregate(st, dev_idx);
                        if (ai >= 0) AggregateOpenSettings(hDlg, st, ai);
                        else         OpenDevicePanelByIndex(st, dev_idx);
                    } else if (dev_idx < 0) {
                        // An aggregate row, lParam = -(ai + 1). It gets
                        // its OWN page: the members' settings are not
                        // separately meaningful once they are bundled.
                        AggregateOpenSettings(hDlg, st, -(dev_idx + 1));
                    }
                }
            }
            return TRUE;
        }

        if (nh->code == LVN_COLUMNCLICK) {
            NMLISTVIEW* nlv = (NMLISTVIEW*)nh;
            int col = nlv->iSubItem;
            // Toggle direction when re-clicking the same column,
            // otherwise switch to the new column ascending-first.
            if (col >= 0 && col <= DEVLIST_COL_IN_LATENCY) {
                if (st->sort_column == col) {
                    st->sort_ascending = !st->sort_ascending;
                } else {
                    st->sort_column    = col;
                    st->sort_ascending = 1;
                }
                DevListApplySort(st);
            }
            return TRUE;
        }

        if (nh->code == LVN_ITEMCHANGED) {
            // Enable "Dump device descriptor" only when a real device
            // row is selected. The placeholder row inserted when
            // n_devs == 0 has lParam = -1, so we'd skip it anyway,
            // but the simple "is anything selected" probe is enough.
            int sel = ListView_GetNextItem(st->hwnd_devlist, -1, LVNI_SELECTED);
            HWND btn = GetDlgItem(hDlg, IDC_DUMP_DESC);
            // Dump reads a live descriptor over USB, so it needs the
            // hardware actually present — a Disconnected row has nothing
            // to ask.
            int dev_idx = -1;
            if (sel >= 0) {
                LVITEMW li = {0};
                li.iItem = sel;
                li.mask  = LVIF_PARAM;
                if (ListView_GetItem(st->hwnd_devlist, &li)) dev_idx = (int)li.lParam;
            }
            if (btn) EnableWindow(btn, dev_idx >= 0 && dev_idx < st->m.n_devs &&
                                       st->m.dev_present[dev_idx]);

            // The three aggregate-ordering buttons appear only for a
            // single selected MEMBER, and each is enabled only where it
            // can do something: no "up" on the first member, no "down"
            // on the last, no "Master" on the one that already is.
            {
                int at = -1, n_mem = 0, hw_clock = 1, is_master = 0;
                int sel2[MAX_DEVS];
                const int n_sel2 = DevListSelected(st, sel2, MAX_DEVS);
                if (n_sel2 == 1 && sel2[0] < MAX_DEVS &&
                    st->m.dev_aggregated[sel2[0]]) {
                    wchar_t hk2[32], own2[80], mem2[512];
                    DevHwKey(&st->m, sel2[0], hk2, _countof(hk2));
                    if (AggregateOwnerOf(&st->m, hk2, own2, _countof(own2)) &&
                        AggregateMembersGet(own2, mem2, _countof(mem2))) {
                        at    = AggregateMemberPair(st, own2, hk2);
                        n_mem = AggregateCount(mem2);
                        // NO MASTER ON THE SOFTWARE CLOCK. The cadence is
                        // a timer, no member generates it, and a button
                        // offering to promote one to a role that does not
                        // exist is worse than a missing button - it
                        // implies the role does.
                        //
                        // The arrows stay: reordering is channel order,
                        // which means the same thing in both modes.
                        wchar_t master2[64];
                        AggregateMasterGet(own2, master2, _countof(master2));
                        hw_clock = (_wcsicmp(master2, L"software") != 0);
                        // An empty Master means the first member.
                        is_master = master2[0] ? (_wcsicmp(master2, hk2) == 0)
                                               : (at == 0);
                    }
                }
                const int show = (at >= 0);
                const struct { int id; int vis; int on; } bs[3] = {
                    { IDC_AGG_MAKE_MASTER, show && hw_clock, !is_master },
                    { IDC_AGG_MOVE_UP,     show, at > 0 },
                    { IDC_AGG_MOVE_DOWN,   show, at >= 0 && at < n_mem - 1 },
                };
                for (int k = 0; k < 3; k++) {
                    HWND h2 = GetDlgItem(hDlg, bs[k].id);
                    if (!h2) continue;
                    ShowWindow(h2, bs[k].vis ? SW_SHOW : SW_HIDE);
                    EnableWindow(h2, bs[k].vis && bs[k].on);
                }
            }
            // Forget is for RETIRED hardware only — Disconnected rows.
            // On a connected device it would delete a binding that the
            // very next registration recreates, possibly under a
            // different name, breaking DAW projects that saved the old
            // one. That is damage with no purpose: you cannot retire
            // something that is plugged in and working.
            HWND fbtn = GetDlgItem(hDlg, IDC_FORGET_DEV);
            if (fbtn) EnableWindow(fbtn, dev_idx >= 0 &&
                                         dev_idx <  st->m.n_devs &&
                                         !st->m.dev_present[dev_idx]);
            // Reset is the mirror image: PRESENT hardware only. You
            // cannot re-enumerate something that is not plugged in.
            HWND rbtn = GetDlgItem(hDlg, IDC_RESET_DEVICE);
            if (rbtn) EnableWindow(rbtn, dev_idx >= 0 &&
                                         dev_idx < st->m.n_devs &&
                                         st->m.dev_present[dev_idx]);
            return FALSE;
        }
        return FALSE;
    }

    case WM_COMMAND:
        if (LOWORD(wp) == IDC_IDENTIFY_DEV) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            if (DevListSelected(st, sel, MAX_DEVS) != 1 || !st->m.dev_present[sel[0]]) {
                return TRUE;
            }
            const int di = sel[0];
            // A second or so: the voice is synthesised and the box found
            // or opened before the answer comes back.
            HCURSOR old = SetCursor(LoadCursorW(NULL, IDC_WAIT));
            const LONG r = HubClientIdentify(st->m.devs[di].instance_id);
            SetCursor(old);
            const wchar_t* why = NULL;
            switch (r) {
            case EMUSBK_IDENTIFY_IN_STREAM:
            case EMUSBK_IDENTIFY_OPENED:   break;   // it is speaking
            case EMUSBK_IDENTIFY_ALREADY:  why = L"A device is already saying its name. Try again in a moment."; break;
            case EMUSBK_IDENTIFY_NO_VOICE: why = L"Windows' speech synthesis is not available, so the device cannot say its name."; break;
            case EMUSBK_IDENTIFY_IN_USE:   why = L"Another program is using this device, so it cannot say its name now. Close that program, or use Identify while the device plays through the mixer."; break;
            case EMUSBK_HUBD_RESULT_NO_SERVICE: why = L"The audio service is not running (Status tab), and it is what plays the device's voice."; break;
            case EMUSBK_HUBD_RESULT_UNSUPPORTED: why = L"The installed audio service is too old to identify devices. Reinstall the suite."; break;
            default:                       why = L"The device could not say its name."; break;
            }
            if (why) {
                wchar_t title[80];
                _snwprintf_s(title, _countof(title), _TRUNCATE, L"Identify %s", st->m.dev_label[di]);
                MessageBoxW(hDlg, why, title, MB_OK | MB_ICONINFORMATION);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_MEASURE_LATENCY) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            // Greyed on a member row; this is the backstop.
            if (DevListSelected(st, sel, MAX_DEVS) == 1 && st->m.dev_present[sel[0]] &&
                DevMemberOfAggregate(st, sel[0]) < 0) {
                LatCalDialog(hDlg, st, sel[0]);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_OUTDELAY_DEV) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            if (DevListSelected(st, sel, MAX_DEVS) == 1 && OutDelayDialog(hDlg, st, sel[0])) {
                DevListPopulate(st);           // the rows show the delay
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_FW_UPDATE_DEV) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            // Greyed for anything else; this is the backstop.
            if (DevListSelected(st, sel, MAX_DEVS) == 1 && DevFwBlocked(st, sel[0]) == 0) {
                FwUpdateDialog(hDlg, st, sel[0]);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_EDIT_DEV) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            if (DevListSelected(st, sel, MAX_DEVS) == 1) {
                // Greyed on a member row; this is the backstop.
                if (DevMemberOfAggregate(st, sel[0]) < 0) {
                    OpenDevicePanelByIndex(st, sel[0]);
                }
            } else {
                // No device row selected - it may be an aggregate one.
                const int ai = DevListSelectedAggregate(st);
                if (ai >= 0) AggregateOpenSettings(hDlg, st, ai);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_RENAME_DEV) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            if (DevListSelected(st, sel, MAX_DEVS) == 1) {
                RenameDeviceAction(hDlg, st, sel[0]);
            } else {
                // No device row selected - it may be an aggregate one.
                const int ai = DevListSelectedAggregate(st);
                if (ai >= 0) AggregateRename(hDlg, st, ai);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_SHOW_ORIG_NAMES && HIWORD(wp) == BN_CLICKED) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            DeviceLabelsSetShowOriginal(IsDlgButtonChecked(hDlg, IDC_SHOW_ORIG_NAMES) == BST_CHECKED);
            if (st) DevNamesChanged(st);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_REFRESH_ASIO) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (st) RefreshAsioRegistrations(st);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_FORGET_DEV) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            const int n_sel = DevListSelected(st, sel, MAX_DEVS);
            // BY IDENTITY, never by index. Each action ends in a full
            // DevicesEnumerate, and that does not merely compact the
            // list: it rebuilds it - present devices in whatever order
            // Windows returns them this time, then the bound-absent ones
            // in slot order, after an elevated re-registration that
            // renumbers slots. Walking the selection backwards (the
            // previous fix here) survives one removal; it does not
            // survive a rebuild, and forgetting is destructive. So the
            // selection is captured as instance ids, and each is looked
            // up again in the CURRENT list just before it is acted on;
            // one that has gone is skipped (audit P3).
            wchar_t ids[MAX_DEVS][128];
            for (int i = 0; i < n_sel; i++) {
                wcsncpy_s(ids[i], _countof(ids[i]),
                          st->m.devs[sel[i]].instance_id, _TRUNCATE);
            }
            for (int i = 0; i < n_sel; i++) {
                const int idx = DevIndexByInstance(&st->m, ids[i]);
                if (idx >= 0 && !st->m.dev_present[idx]) {   // disconnected only
                    ForgetDeviceAction(st, idx);
                }
            }
            return TRUE;
        }
        if (LOWORD(wp) >= IDC_AGG_CLOCK_BASE &&
            LOWORD(wp) <= IDC_AGG_CLOCK_BASE + EMUSBK_MAX_DESTINATIONS) {
            HWND parent = GetParent(hDlg);
            PanelState* st =
                (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (st) {
                AggregateSetClock(st, DevListSelectedAggregate(st),
                                  (int)LOWORD(wp) - IDC_AGG_CLOCK_BASE);
            }
            return TRUE;
        }
        if (LOWORD(wp) >= IDC_AGG_ADDTO_BASE &&
            LOWORD(wp) <  IDC_AGG_ADDTO_BASE + MAX_VIRT_SLOTS) {
            HWND parent = GetParent(hDlg);
            PanelState* st =
                (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (st) {
                AggregateAddTo(hDlg, st,
                               (int)LOWORD(wp) - IDC_AGG_ADDTO_BASE);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_AGG_MOVE_UP ||
            LOWORD(wp) == IDC_AGG_MOVE_DOWN ||
            LOWORD(wp) == IDC_AGG_MAKE_MASTER) {
            HWND parent = GetParent(hDlg);
            PanelState* st =
                (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (st) {
                int sel[MAX_DEVS];
                if (DevListSelected(st, sel, MAX_DEVS) == 1) {
                    if (LOWORD(wp) == IDC_AGG_MAKE_MASTER) {
                        AggregateMakeMaster(hDlg, st, sel[0]);
                    } else {
                        AggregateMoveMember(hDlg, st, sel[0],
                                            LOWORD(wp) == IDC_AGG_MOVE_UP
                                                ? -1 : +1);
                    }
                }
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_AGG_REMOVE) {
            HWND parent = GetParent(hDlg);
            PanelState* st =
                (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (st) AggregateRemove(hDlg, st, DevListSelectedAggregate(st));
            return TRUE;
        }
        if (LOWORD(wp) == IDC_AGG_LEAVE) {
            HWND parent = GetParent(hDlg);
            PanelState* st =
                (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (st) AggregateLeave(hDlg, st);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_AGGREGATE_DEV) {
            HWND parent = GetParent(hDlg);
            PanelState* st =
                (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (st) AggregateAction(hDlg, st);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_RESET_DEVICE) {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            const int n_sel = DevListSelected(st, sel, MAX_DEVS);
            // By identity, as for Forget: a reset drops the device off
            // the bus and back, then re-enumerates, and the device that
            // returns can land at a different index - as can every other
            // one. Resolve each selected device in the current list just
            // before resetting it (audit P3).
            wchar_t ids[MAX_DEVS][128];
            for (int i = 0; i < n_sel; i++) {
                wcsncpy_s(ids[i], _countof(ids[i]),
                          st->m.devs[sel[i]].instance_id, _TRUNCATE);
            }
            for (int i = 0; i < n_sel; i++) {
                const int idx = DevIndexByInstance(&st->m, ids[i]);
                if (idx >= 0 && st->m.dev_present[idx]) {    // present only
                    ResetDeviceAction(st, idx);
                }
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_DUMP_DESC || LOWORD(wp) == IDC_DUMP_DESC_PROBE) {
            const int probe = (LOWORD(wp) == IDC_DUMP_DESC_PROBE);
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
            if (!st) return TRUE;
            int sel[MAX_DEVS];
            const int n_sel = DevListSelected(st, sel, MAX_DEVS);
            for (int i = 0; i < n_sel; i++) {
                // Reads a live descriptor over USB, so the hardware has
                // to be there; a disconnected row has nothing to ask.
                if (st->m.dev_present[sel[i]]) {
                    DumpDescriptorToNotepad(parent, &st->m.devs[sel[i]], probe);
                }
            }
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}
