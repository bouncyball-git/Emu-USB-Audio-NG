// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_agg.c - emusbk aggregates on the Mac panel (panel_agg.h). Each
// action is the Windows panel's (windows/panel/emusbk_panel_aggregates.c),
// line for line where the rules live, over the same shared records; what
// Windows does with an elevated `reg add` + regsvr32 (the slot, the ASIO
// entry) is the model's VirtualSlotWrite here, as for a virtual.

#include "panel_agg.h"
#include "panel_core.h"
#include "panel_internal.h"
#include "../../model/emusbk_model.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_settings.h"
#include "../../hub/emusbk_box_status_block.h"
#include "../../model/emusbk_status_view.h"
#include "../../engine/emusbk_box_settings.h"
#include "../../engine/emusbk_engine_settings.h"
#include "../../engine/emusbk_devname.h"

#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define MEM_CCH 512

static void U8(const wchar_t* w, char* out, int cap) {
    if (cap <= 0) return;
    out[0] = 0;
    if (w) EmuWideToUtf8(w, out, (size_t)cap);
}

static int ValidAgg(int ai) { return ai >= 0 && ai < PanelModel()->n_aggregates; }

static void Key(int dev, wchar_t* hk, size_t cch) { DevHwKey(PanelModel(), dev, hk, cch); }

// The device with this hw_ key, or -1.
static int DevOfKey(const wchar_t* hk) {
    EmuModel* m = PanelModel();
    int d;
    for (d = 0; d < m->n_devs; d++) {
        wchar_t k[40];
        Key(d, k, 40);
        if (_wcsicmp(k, hk) == 0) return d;
    }
    return -1;
}

// The i-th key of a comma list into out, 1 if there is one.
static int Tok(const wchar_t* list, int i, wchar_t* out, size_t cch) {
    const wchar_t* p = list;
    int k = 0;
    out[0] = 0;
    while (p && *p) {
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (k == i) {
            if (len >= cch) return 0;
            wmemcpy(out, p, len);
            out[len] = 0;
            return len > 0;
        }
        k++;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

// The selection as a comma list of hw_ keys, in the order given.
static void Csv(const int* devs, int n, wchar_t* out, size_t cch) {
    int i;
    out[0] = 0;
    for (i = 0; i < n; i++) {
        wchar_t hk[32];
        Key(devs[i], hk, 32);
        if (i) wcsncat_s(out, cch, L",", _TRUNCATE);
        wcsncat_s(out, cch, hk, _TRUNCATE);
    }
}

// Which pair `hk` occupies in aggregate `name`: its place in Members (the
// channel order), -1 = not a member.
static int PairOf(const wchar_t* name, const wchar_t* hk) {
    wchar_t mem[MEM_CCH], k[64];
    int i;
    if (!AggregateMembersGet(name, mem, MEM_CCH)) return -1;
    for (i = 0; Tok(mem, i, k, 64); i++) if (_wcsicmp(k, hk) == 0) return i;
    return -1;
}

static int SyncView(const wchar_t* name, EmusbkAggSyncView* v) {
    wchar_t mem[MEM_CCH] = L"", master[64] = L"";
    AggregateMembersGet(name, mem, MEM_CCH);
    AggregateMasterGet(name, master, 64);
    return EmusbkAggSyncRead(name, mem, master, v);
}

// Hardware sync at the rate it RUNS (no sync above the 0404's S/PDIF
// ceiling); idle, the registers' view stands. Windows AggregateSyncPossibleNow.
static int SyncPossibleNow(const wchar_t* name) {
    int streaming = 0;
    const int rate = AggregateLiveState(name, &streaming, NULL, NULL);   // the ring keeps its last rate
    return !streaming || rate <= 0 || EmusbkAggSyncPossibleAt(rate);
}

// THE CLOCK RULE (Windows AggregatesEnforceClockRule): hardware sync is
// for 0404s alone. A member swapped for another model - or a record from
// before the rule - puts the aggregate on the software clock, and says so.
void PanelAggEnforceClockRule(void) {
    EmuModel* m = PanelModel();
    int a;
    for (a = 0; a < m->n_aggregates; a++) {
        const wchar_t* name = m->aggregates[a].name;
        wchar_t mem[MEM_CCH] = L"", master[64] = L"";
        char n8[96], msg[256];
        if (!AggregateMembersGet(name, mem, MEM_CCH)) continue;
        AggregateMasterGet(name, master, 64);
        if (!master[0] || _wcsicmp(master, L"software") == 0 || AggregateAll0404(m, mem)) continue;
        AggregateMembersSet(m, name, mem, L"software");
        U8(name, n8, sizeof(n8));
        snprintf(msg, sizeof(msg), "%s now runs on the software clock: hardware sync needs every member to be a 0404.", n8);
        PanelNoticeRecord("Aggregate clock", msg);
    }
}

// =====================================================================
// Reading
// =====================================================================

int PanelAggCount(void) { return PanelModel()->n_aggregates; }

int PanelAggMembers(int ai, int* devs, int cap) {
    wchar_t mem[MEM_CCH], k[64];
    int i, n = 0;
    if (!ValidAgg(ai) || !AggregateMembersGet(PanelModel()->aggregates[ai].name, mem, MEM_CCH)) return 0;
    for (i = 0; n < cap && Tok(mem, i, k, 64); i++) {
        const int d = DevOfKey(k);
        if (d >= 0) devs[n++] = d;
    }
    return n;
}

int PanelDevAggregate(int dev) {
    EmuModel* m = PanelModel();
    wchar_t hk[32], owner[80];
    int a;
    if (dev < 0 || dev >= m->n_devs) return -1;
    Key(dev, hk, 32);
    if (!AggregateOwnerOf(m, hk, owner, 80)) return -1;
    for (a = 0; a < m->n_aggregates; a++) if (_wcsicmp(m->aggregates[a].name, owner) == 0) return a;
    return -1;
}

int PanelAggMemberInfo(int dev, int* pair, int* n, int* is_master, int* hardware) {
    EmuModel* m = PanelModel();
    const int ai = PanelDevAggregate(dev);
    wchar_t hk[32], mem[MEM_CCH], master[64];
    if (ai < 0) return 0;
    Key(dev, hk, 32);
    AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH);
    AggregateMasterGet(m->aggregates[ai].name, master, 64);
    if (pair) *pair = PairOf(m->aggregates[ai].name, hk);
    if (n) *n = AggregateCount(mem);
    // No master on the software clock; an empty Master means the first member.
    if (hardware) *hardware = _wcsicmp(master, L"software") != 0;
    if (is_master) *is_master = master[0] ? _wcsicmp(master, hk) == 0 : PairOf(m->aggregates[ai].name, hk) == 0;
    return 1;
}

void PanelAggMemberLabel(int dev, char* out, int cap) {
    EmuModel* m = PanelModel();
    const int ai = PanelDevAggregate(dev);
    wchar_t hk[32], w[200];
    const wchar_t* role = L"";
    const wchar_t* name;
    EmusbkAggSyncView v;
    int pair;
    if (cap > 0) out[0] = 0;
    if (ai < 0) return;
    name = m->aggregates[ai].name;
    Key(dev, hk, 32);
    pair = PairOf(name, hk);
    if (pair < 0) { U8(name, out, cap); return; }
    // The clock role, said only where hardware sync applies (0404s alone, a
    // master chosen, at a rate S/PDIF carries): what each member waits for
    // is the one thing to fix by hand - a cable.
    SyncView(name, &v);
    if (v.qualified && pair < v.n && SyncPossibleNow(name)) {
        switch (v.state[pair]) {
        case EMU_AGG_MEMBER_MASTER:         role = L" - clock master"; break;
        case EMU_AGG_MEMBER_MASTER_OUTSIDE: role = L" - clock master (outside clock)"; break;
        case EMU_AGG_MEMBER_SYNCED:         role = L" - synced"; break;
        case EMU_AGG_MEMBER_NO_SIGNAL:      role = L" - no S/PDIF signal, muted"; break;
        case EMU_AGG_MEMBER_SIGNAL:
        case EMU_AGG_MEMBER_NOT_LOCKED:     role = L" - locking to S/PDIF, muted"; break;
        default: break;
        }
    }
    swprintf(w, 200, L"%ls %d/%d%ls", name, pair * 2 + 1, pair * 2 + 2, role);
    U8(w, out, cap);
}

// Is the hub playing or capturing a member of this aggregate right now?
static int HubDrives(int ai) {
    EmuModel* m = PanelModel();
    const EmusbkHubStatus* h = &m->hub;
    wchar_t mem[MEM_CCH], k[64];
    int i;
    if (!m->hub_valid || !AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH)) return 0;
    if (h->pump_running && h->pump_state == EMUSBK_HUB_PUMP_RUNNING) {
        for (i = 0; Tok(mem, i, k, 64); i++) {
            if (h->dest_all_keys[0] ? wcsstr(h->dest_all_keys, k) != NULL : _wcsicmp(h->dest_hw_key, k) == 0) return 1;
        }
    }
    for (i = 0; i < h->n_mem_info && i < EMUSBK_MAX_MIXER_MEMBERS; i++)
        if (h->mem_info[i].live == EMU_MEMBER_STREAMING && _wcsicmp(h->mem_info[i].name, m->aggregates[ai].name) == 0)
            return 1;
    return 0;
}

// The aggregate's own settings key (Aggregates\<name>).
static void AggKey(int ai, wchar_t* key, size_t cch) {
    EmuAggregateSettingsKeyW(PanelModel()->aggregates[ai].name, key, cch);
}

// The driver's per-rate 8 ms default (Windows' table), so an aggregate never
// configured agrees with its own page.
static int DefaultBuffer(int rate) {
    return rate == 44100 ? 352 : rate == 88200 ? 704 : rate == 96000 ? 768
         : rate == 176400 ? 1408 : rate == 192000 ? 1536 : 384;
}

int PanelAggGet(int ai, PanelAgg* o) {
    EmuModel* m = PanelModel();
    const wchar_t* name;
    wchar_t mem[MEM_CCH] = L"", master[64] = L"", claims[160] = L"";
    EmusbkAggSyncView v;
    int col, r;
    if (!ValidAgg(ai) || !o) return 0;
    memset(o, 0, sizeof(*o));
    name = m->aggregates[ai].name;
    U8(name, o->name, sizeof(o->name));
    AggregateMembersGet(name, mem, MEM_CCH);
    AggregateMasterGet(name, master, 64);
    o->n_members = mem[0] ? AggregateCount(mem) : 0;
    o->software  = _wcsicmp(master, L"software") == 0;
    o->all_0404  = AggregateAll0404(m, mem);
    SyncView(name, &v);
    o->synced    = v.synced;
    {
        wchar_t key[220], k[64];
        EmuEngineSettings es;
        int i;
        AggKey(ai, key, 220);
        EmuEngineSettingsFor(name, NULL, &es);     // what the hub opens every member with
        o->urbs   = es.urbs;
        snprintf(o->uid, sizeof(o->uid), "emusbk~aggregate~");
        EmuWideToUtf8(name, o->uid + strlen(o->uid), sizeof(o->uid) - strlen(o->uid));
        for (i = 0; Tok(mem, i, k, 64); i++) {
            const int d = DevOfKey(k);
            if (d < 0 || !m->dev_present[d]) o->absent++;
        }
        o->show_rate = EmuBoxSetRateHz(key, 48000);
        o->buffer    = EmuBoxSetBufferFrames(key, DefaultBuffer(o->show_rate));
    }
    {
        // Its own Core Audio device streaming (hubd's endpoint, macos/hubd/
        // adev.h): the rate it runs at; the ring keeps the last rate after.
        int streaming = 0;
        const int rate = AggregateLiveState(name, &streaming, NULL, NULL);
        o->rate = streaming ? rate : 0;
        o->held = streaming;
        if (o->rate > 0) o->show_rate = o->rate;
    }
    if (o->software || !o->all_0404) {
        snprintf(o->clock, sizeof(o->clock), "Software clock");
    } else {
        wchar_t key[64] = L"";
        char nm[96] = "";
        int d;
        if (master[0]) wcsncpy_s(key, 64, master, _TRUNCATE);
        else           Tok(mem, 0, key, 64);
        d = DevOfKey(key);
        if (d >= 0) U8(m->dev_label[d], nm, sizeof(nm));
        snprintf(o->clock, sizeof(o->clock), "Hardware sync - master %s (%d/%d)", nm[0] ? nm : "?",
                 PairOf(name, key) * 2 + 1, PairOf(name, key) * 2 + 2);
    }
    // In use by: every partner that drives it or reads it, as a device row
    // composes it (Windows DevListWriteAggregateCells); Streaming only while
    // the hub really drives a member - a routed but silent aggregate is idle.
    col = MatrixAggColFirst(m) + ai;
    for (r = 0; col > 0 && col < EMU_MODEL_MATRIX_N && r < MatrixRowCount(m) && r < EMU_MODEL_MATRIX_N; r++) {
        wchar_t lbl[80], part[100];
        if (m->routing[r][col] == 1) {
            MatrixRowHeaderText(m, r, lbl, 80);
            swprintf(part, 100, L"%ls%ls->DST", claims[0] ? L" + " : L"", lbl);
            wcsncat_s(claims, 160, part, _TRUNCATE);
        }
        if (m->routing[col][r] == 1) {
            MatrixColHeaderText(m, r, lbl, 80);
            swprintf(part, 100, L"%lsSRC->%ls", claims[0] ? L" + " : L"", lbl);
            wcsncat_s(claims, 160, part, _TRUNCATE);
        }
    }
    if (o->held) {
        // A program plays and records through the aggregate's device: the
        // routes into it stand aside (EmuAggregateHeldByHost).
        snprintf(o->status, sizeof(o->status), "Streaming");
        snprintf(o->in_use, sizeof(o->in_use), "Core Audio");
        o->tint = PANEL_TINT_GREEN;
    } else if (HubDrives(ai)) {
        snprintf(o->status, sizeof(o->status), "Streaming");
        U8(claims[0] ? claims : L"emusbk hub", o->in_use, sizeof(o->in_use));
        o->tint = PANEL_TINT_GREEN;
    } else {
        snprintf(o->status, sizeof(o->status), "Idle");
        snprintf(o->in_use, sizeof(o->in_use), "-");
    }
    // A member not connected: said on the row, the rest play (Windows).
    if (o->absent > 0)
        snprintf(o->status + strlen(o->status), sizeof(o->status) - strlen(o->status),
                 " - %d of %d absent", o->absent, o->n_members);
    return 1;
}

// =====================================================================
// What a selection allows (the Windows menu's rules)
// =====================================================================

static int Free(int dev) {
    EmuModel* m = PanelModel();
    wchar_t hk[32], owner[80];
    if (dev < 0 || dev >= m->n_devs || !m->dev_present[dev]) return 0;
    Key(dev, hk, 32);
    return !AggregateOwnerOf(m, hk, owner, 80);
}

int PanelAggCanCreate(const int* devs, int n) {
    int i;
    if (n < 2 || n > EMUSBK_MAX_DESTINATIONS || CountCreatableOfKind(EMU_SLOT_AGGREGATE) <= 0) return 0;
    for (i = 0; i < n; i++) if (!Free(devs[i])) return 0;
    return 1;
}

int PanelAggCanJoin(int ai, const int* devs, int n) {
    wchar_t mem[MEM_CCH];
    int i;
    if (!ValidAgg(ai) || n < 1 || !AggregateMembersGet(PanelModel()->aggregates[ai].name, mem, MEM_CCH)) return 0;
    if (AggregateCount(mem) + n > EMUSBK_MAX_DESTINATIONS) return 0;     // only where it fits
    for (i = 0; i < n; i++) if (!Free(devs[i])) return 0;
    return 1;
}

int PanelAggAllMembers(const int* devs, int n) {
    int i, a0 = -1;
    if (n < 1) return 0;
    for (i = 0; i < n; i++) {
        const int a = PanelDevAggregate(devs[i]);
        if (a < 0 || (a0 >= 0 && a != a0)) return 0;                     // one aggregate, or none
        a0 = a;
    }
    return 1;
}

int PanelAggAll0404(const int* devs, int n) {
    wchar_t csv[MEM_CCH];
    Csv(devs, n, csv, MEM_CCH);
    return AggregateAll0404(PanelModel(), csv);
}

void PanelAggSuggest(char* out, int cap) {
    wchar_t w[80];
    AggregateSuggestName(PanelModel(), w, 80);
    U8(w, out, cap);
}

// =====================================================================
// The actions
// =====================================================================

int PanelAggCreate(const char* name, const int* devs, int n, int master_dev) {
    EmuModel* m = PanelModel();
    wchar_t w[80], csv[MEM_CCH], master[64];
    int code, slot, i;
    if (!PanelAggCanCreate(devs, n)) return -2;
    EmuUtf8ToWide(name, w, 80);
    code = VirtualNameCheck(m, w);
    if (code != EMU_NAME_OK) return code;
    slot = FirstEmptyVirtualSlot();
    if (slot < 0) return -1;
    // MEMBERSHIP FIRST, then the slot: the slot is what makes the aggregate
    // an endpoint, so it must not exist before what it describes. In the
    // dialog's order - the channel order.
    Csv(devs, n, csv, MEM_CCH);
    if (master_dev < 0 || !AggregateAll0404(m, csv)) wcsncpy_s(master, 64, L"software", _TRUNCATE);
    else                                             Key(master_dev, master, 64);
    AggregateMembersSet(m, w, csv, master);
    // The members' own routing goes with them: the Router stops drawing
    // those cells, but the hub reads the store, and a route left behind
    // would point a second owner at hardware the aggregate holds whole.
    for (i = 0; i < n; i++) {
        wchar_t hk[32];
        Key(devs[i], hk, 32);
        DevicePurgeRouting(hk);
    }
    if (!VirtualSlotWrite(slot, w, EMU_SLOT_AGGREGATE)) {
        AggregateForget(w);                      // no endpoint: do not leave the record
        PanelReload();
        return -2;
    }
    PanelReload();
    return 0;
}

void PanelAggDelete(int ai) {
    EmuModel* m = PanelModel();
    wchar_t name[80], col[100];
    int slot;
    if (!ValidAgg(ai)) return;
    wcsncpy_s(name, 80, m->aggregates[ai].name, _TRUNCATE);
    slot = m->aggregates[ai].slot_idx;
    // The slot last-but-routing: while it exists the endpoint is offered.
    if (!VirtualSlotDelete(slot)) return;
    AggregateForget(name);
    // Its routes go with it, or the hub keeps driving the devices of an
    // aggregate that no longer exists.
    swprintf(col, 100, L"agg_%ls", name);
    RoutingColValueRename(col, NULL);
    AggregateRoutingRename(name, NULL);
    PanelReload();
}

int PanelAggRename(int ai, const char* newname) {
    EmuModel* m = PanelModel();
    wchar_t oldn[80], neww[80], mem[MEM_CCH] = L"", master[64] = L"", from[256], to[256], oc[100], nc[100];
    int code, slot;
    if (!ValidAgg(ai)) return -2;
    wcsncpy_s(oldn, 80, m->aggregates[ai].name, _TRUNCATE);
    slot = m->aggregates[ai].slot_idx;
    EmuUtf8ToWide(newname, neww, 80);
    if (_wcsicmp(neww, oldn) == 0) return 0;
    code = VirtualNameCheck(m, neww);
    if (code != EMU_NAME_OK) return code;
    AggregateMembersGet(oldn, mem, MEM_CCH);
    AggregateMasterGet(oldn, master, 64);
    // THE WHOLE KEY MOVES (it is the aggregate's settings store too), then
    // the membership under the new name - the first-member rule still wins.
    EmuAggregateSettingsKeyW(oldn, from, 256);
    EmuAggregateSettingsKeyW(neww, to, 256);
    EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to);
    AggregateMembersSet(m, neww, mem, master);
    if (!VirtualSlotWrite(slot, neww, EMU_SLOT_AGGREGATE)) {
        AggregateForget(neww);                   // nothing moved: drop the copy
        return -2;
    }
    AggregateForget(oldn);
    swprintf(oc, 100, L"agg_%ls", oldn);
    swprintf(nc, 100, L"agg_%ls", neww);
    RoutingColValueRename(oc, nc);
    AggregateRoutingRename(oldn, neww);
    PanelReload();
    return 0;
}

void PanelAggAddTo(int ai, const int* devs, int n) {
    EmuModel* m = PanelModel();
    wchar_t mem[MEM_CCH];
    int i, added = 0;
    if (!PanelAggCanJoin(ai, devs, n) || !AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH)) return;
    // APPENDED, never inserted or sorted: a device joining later takes the
    // next free pair instead of renumbering channels already in use. The
    // clock master stays as it is.
    for (i = 0; i < n; i++) {
        wchar_t hk[32];
        Key(devs[i], hk, 32);
        wcsncat_s(mem, MEM_CCH, L",", _TRUNCATE);
        wcsncat_s(mem, MEM_CCH, hk, _TRUNCATE);
        DevicePurgeRouting(hk);
        added++;
    }
    if (!added) return;
    AggregateMembersSet(m, m->aggregates[ai].name, mem, NULL);
    PanelReload();
}

void PanelAggLeave(const int* devs, int n) {
    EmuModel* m = PanelModel();
    wchar_t owner[80], mem[MEM_CCH], kept[MEM_CCH] = L"", k[64], master[64] = L"", key[256];
    int i, j, n_kept = 0, ai;
    if (!PanelAggAllMembers(devs, n)) return;
    ai = PanelDevAggregate(devs[0]);
    wcsncpy_s(owner, 80, m->aggregates[ai].name, _TRUNCATE);
    if (!AggregateMembersGet(owner, mem, MEM_CCH)) return;
    // The rest in their order - that order is the channel order.
    for (i = 0; Tok(mem, i, k, 64); i++) {
        int dropped = 0;
        for (j = 0; j < n && !dropped; j++) {
            wchar_t hk[32];
            Key(devs[j], hk, 32);
            if (_wcsicmp(hk, k) == 0) dropped = 1;
        }
        if (dropped) continue;
        if (kept[0]) wcsncat_s(kept, MEM_CCH, L",", _TRUNCATE);
        wcsncat_s(kept, MEM_CCH, k, _TRUNCATE);
        n_kept++;
    }
    // An aggregate of one is not an aggregate: it goes.
    if (n_kept < 2) { PanelAggDelete(ai); return; }
    // The master may have just left: the first survivor takes it.
    // "software" is a mode, not a member - it stays.
    EmuAggregateSettingsKeyW(owner, key, 256);
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, L"Master", master, 64) ||
        (_wcsicmp(master, L"software") != 0 && !AggregateListHas(kept, master)))
        Tok(kept, 0, master, 64);
    AggregateMembersSet(m, owner, kept, master);
    PanelReload();
}

void PanelAggSetClock(int ai, int hardware) {
    EmuModel* m = PanelModel();
    wchar_t mem[MEM_CCH], value[64] = L"";
    if (!ValidAgg(ai) || !AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH)) return;
    // Hardware keeps the member already named; coming from software it
    // starts on the first member, and Master on a member's row picks another.
    if (!hardware) {
        wcsncpy_s(value, 64, L"software", _TRUNCATE);
    } else {
        if (!AggregateAll0404(m, mem)) return;                            // 0404s only
        AggregateMasterGet(m->aggregates[ai].name, value, 64);
        if (_wcsicmp(value, L"software") == 0) value[0] = 0;
        if (!value[0]) Tok(mem, 0, value, 64);
    }
    if (!value[0]) return;
    AggregateMembersSet(m, m->aggregates[ai].name, mem, value);
    PanelReload();
}

void PanelAggMakeMaster(int dev) {
    EmuModel* m = PanelModel();
    const int ai = PanelDevAggregate(dev);
    wchar_t hk[32], mem[MEM_CCH];
    if (ai < 0 || !AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH)) return;
    Key(dev, hk, 32);
    // The master and the order are separate settings: channels unchanged.
    AggregateMembersSet(m, m->aggregates[ai].name, mem, hk);
    PanelReload();
}

void PanelAggMoveMember(int dev, int delta) {
    EmuModel* m = PanelModel();
    const int ai = PanelDevAggregate(dev);
    wchar_t hk[32], mem[MEM_CCH], keys[EMUSBK_MAX_DESTINATIONS][64], rebuilt[MEM_CCH] = L"", master[64], tmp[64];
    int n = 0, at = -1, to, i;
    if (ai < 0 || delta == 0 || !AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH)) return;
    Key(dev, hk, 32);
    while (n < EMUSBK_MAX_DESTINATIONS && Tok(mem, n, keys[n], 64)) n++;
    for (i = 0; i < n; i++) if (_wcsicmp(keys[i], hk) == 0) at = i;
    to = at + delta;
    if (at < 0 || to < 0 || to >= n) return;
    wcsncpy_s(tmp, 64, keys[at], _TRUNCATE);
    wcsncpy_s(keys[at], 64, keys[to], _TRUNCATE);
    wcsncpy_s(keys[to], 64, tmp, _TRUNCATE);
    for (i = 0; i < n; i++) {
        if (i) wcsncat_s(rebuilt, MEM_CCH, L",", _TRUNCATE);
        wcsncat_s(rebuilt, MEM_CCH, keys[i], _TRUNCATE);
    }
    // THE MASTER STAYS WITH ITS DEVICE: a record with no Master meant "the
    // first member", so that is named before the move.
    AggregateMasterGet(m->aggregates[ai].name, master, 64);
    if (!master[0]) Tok(mem, 0, master, 64);
    AggregateMembersSet(m, m->aggregates[ai].name, rebuilt, master);
    PanelReload();
}

// =====================================================================
// The aggregate's settings page (Windows SettingsPage, aggregate mode)
// =====================================================================

int PanelAggSettingsGet(int ai, PanelDev* d) {
    EmuModel* m = PanelModel();
    wchar_t key[220];
    PanelAgg g;
    EmuEngineSettings es;
    DWORD v = 0;
    if (!d || !PanelAggGet(ai, &g)) return 0;
    memset(d, 0, sizeof(*d));
    AggKey(ai, key, 220);
    snprintf(d->name, sizeof(d->name), "%s", g.name);
    snprintf(d->label, sizeof(d->label), "%s", g.name);
    snprintf(d->uid, sizeof(d->uid), "%s", g.uid);
    snprintf(d->status, sizeof(d->status), "%s", g.status);
    snprintf(d->in_use, sizeof(d->in_use), "%s", g.in_use);
    snprintf(d->spdif, sizeof(d->spdif), "-");
    snprintf(d->state, sizeof(d->state), "aggregate");
    d->present  = g.absent < g.n_members;
    d->rate     = EmuBoxSetRateHz(key, 48000);
    if (g.rate > 0) d->rate = g.rate;                       // live: what it runs at
    d->buffer   = EmuBoxSetBufferFrames(key, DefaultBuffer(d->rate));
    EmuEngineSettingsFor(m->aggregates[ai].name, NULL, &es);
    d->urbs     = es.urbs;
    d->poll_us  = es.poll_us;
    d->request_ms = EmuSettingsGetDword(EMU_SETTINGS_USER, key, L"UsbRequestMs", &v) && (v == 1 || v == 2 || v == 4) ? (int)v : 1;
    d->force_buffer = EmuBoxSet01(key, EMU_BOXSET_FORCE_BUFFER, 0);
    // What it ADVERTISES: two per member, read-only - its membership, not a mode.
    d->channels = g.n_members * 2;
    d->in_ch_4  = g.n_members * 2;
    snprintf(d->channels_text, sizeof(d->channels_text), "%d/%d", d->channels, d->channels);
    // Every member opens as a stereo box: the poll's rules at two channels.
    if (EmuForcesHs3(d->rate, 2)) {
        d->poll_forced = 500;
        snprintf(d->poll_note, sizeof(d->poll_note),
                 "%.1f kHz needs more than one millisecond's worth of data per transaction, "
                 "so only the 0.5 ms form exists.", d->rate / 1000.0);
    }
    d->running = g.held;
    d->client  = g.held;
    d->dropouts = -1;
    d->tint    = g.tint;
    return 1;
}

int PanelAggSettingsApply(int ai, const PanelDev* s) {
    EmuModel* m = PanelModel();
    wchar_t key[220], mem[MEM_CCH], k[64];
    int i;
    if (!ValidAgg(ai) || !s) return 0;
    AggKey(ai, key, 220);
    // The aggregate's own store first: the master copy (the hub reads its
    // URB depth and poll from here for every member, connected or not).
#define PUT(name, v) EmuSettingsSetDword(EMU_SETTINGS_USER, key, name, (DWORD)(v))
    PUT(L"SampleRate",            s->rate);
    PUT(L"PreferredBufferFrames", s->buffer);
    PUT(L"UrbsInFlight",          s->urbs);
    PUT(L"UsbPollModeUs",         s->poll_us);
    PUT(L"UsbRequestMs",          s->request_ms);
    PUT(EMU_BOXSET_FORCE_BUFFER,  s->force_buffer ? 1 : 0);
#undef PUT
    // EVERY MEMBER GETS WHAT THIS PAGE JUST DECIDED (AggregateFanOutSettings):
    // each member's own key - the rate, buffer, URBs, poll, the request
    // length (the Mac's) - and stereo: an aggregate is N stereo boxes, never
    // an N-channel mode. Not the channel count it advertises.
    if (AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH)) {
        for (i = 0; Tok(mem, i, k, 64); i++) {
            const int d = DevOfKey(k);
            wchar_t dk[240];
            if (d < 0) continue;
            PanelDeviceKey(m->devs[d].instance_id, dk, 240);
            EmuSettingsSetDword(EMU_SETTINGS_USER, dk, L"SampleRate",            (DWORD)s->rate);
            EmuSettingsSetDword(EMU_SETTINGS_USER, dk, L"PreferredBufferFrames", (DWORD)s->buffer);
            EmuSettingsSetDword(EMU_SETTINGS_USER, dk, L"UrbsInFlight",          (DWORD)s->urbs);
            EmuSettingsSetDword(EMU_SETTINGS_USER, dk, L"UsbPollModeUs",         (DWORD)s->poll_us);
            EmuSettingsSetDword(EMU_SETTINGS_USER, dk, L"UsbRequestMs",          (DWORD)s->request_ms);
            EmuSettingsSetDword(EMU_SETTINGS_USER, dk, L"OutputChannels",        2);
        }
    }
    if (m->hub_api.nudge) m->hub_api.nudge();
    PanelReload();
    return 1;
}

// =====================================================================
// Renumber the members top to bottom
// =====================================================================

typedef struct RenumSlot { int slot; unsigned pid; int number, renum; wchar_t inst[128]; } RenumSlot;

// The plan: every device slot, the members' new numbers and the others'
// moves. ONE MODEL ONLY (owner, 2026-11-30): a numbering is per model, and
// "top to bottom" across two models would hand out two 1s. 1 = planned;
// -1 a member hubd has not numbered yet (no slot); -2 members of two models.
static int RenumPlan(int ai, RenumSlot* s, int* n_out) {
    EmuModel* m = PanelModel();
    wchar_t mem[MEM_CCH], k[64];
    int n = 0, i, j, count = 0, at[EMUSBK_MAX_DEVICES], is_member[EMUSBK_MAX_DEVICES];
    int freed[EMUSBK_DEV_NUMBER_MAX + 1], nf = 0, f;
    unsigned pid = 0;
    *n_out = 0;
    if (!ValidAgg(ai) || !AggregateMembersGet(m->aggregates[ai].name, mem, MEM_CCH)) return -1;
    for (i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        if (!EmuSlotRead(i, s[n].inst, 128, &s[n].pid, &s[n].number)) continue;
        s[n].slot  = i;
        s[n].renum = s[n].number;
        is_member[n] = 0;
        n++;
    }
    // The members' slots, in member order: the first gets 1.
    for (i = 0; Tok(mem, i, k, 64); i++) {
        int found = -1;
        for (j = 0; j < n; j++) {
            wchar_t hk[32];
            EmuHwKeyW(EmuFnv1aHashW(s[j].inst), hk, 32);
            if (_wcsicmp(hk, k) == 0) found = j;
        }
        if (found < 0) return -1;
        // A key listed twice (a hand-edited store): its first place only.
        // Each slot counted once keeps count <= n <= EMUSBK_MAX_DEVICES,
        // the size of at[] - Members holds 40 keys.
        if (is_member[found]) continue;
        if (pid && s[found].pid != pid) return -2;
        pid = s[found].pid;
        at[count++] = found;
        is_member[found] = 1;
    }
    for (i = 0; i < count; i++) s[at[i]].renum = i + 1;
    // The numbers the members gave up above 1..count, lowest first, for the
    // boxes of that model outside the aggregate that held 1..count.
    for (i = 0; i < count; i++) if (s[at[i]].number > count) freed[nf++] = s[at[i]].number;
    for (i = 0; i < nf; i++)
        for (j = i + 1; j < nf; j++) if (freed[j] < freed[i]) { f = freed[i]; freed[i] = freed[j]; freed[j] = f; }
    for (j = 0, f = 0; j < n; j++)
        if (!is_member[j] && s[j].pid == pid && s[j].number <= count && f < nf) s[j].renum = freed[f++];
    *n_out = n;
    return 1;
}

int PanelAggRenumberPreview(int ai, char* out, int cap) {
    RenumSlot s[EMUSBK_MAX_DEVICES];
    int n, i, changes = 0;
    if (out && cap > 0) out[0] = 0;
    {
        const int rc = RenumPlan(ai, s, &n);
        if (rc < 0) return rc;
    }
    for (i = 0; i < n; i++) {
        wchar_t a[40], b[40], line[120];
        char l8[160];
        if (s[i].renum == s[i].number) continue;
        EmuDeviceNameW(s[i].pid, s[i].number, a, 40);
        EmuDeviceNameW(s[i].pid, s[i].renum, b, 40);
        swprintf(line, 120, L"%ls \x2192 %ls\n", a, b);
        U8(line, l8, sizeof(l8));
        if (out && cap > (int)strlen(out) + (int)strlen(l8)) strcat(out, l8);   // NULL: the count alone
        changes++;
    }
    return changes;
}

int PanelAggRenumber(int ai) {
    RenumSlot s[EMUSBK_MAX_DEVICES];
    int n, i, changes = 0;
    {
        const int rc = RenumPlan(ai, s, &n);
        if (rc < 0) return rc;
    }
    // The strips first, in two steps (a swap moves one onto the other's
    // name): each moving box's strip to a parking name, then to its new one.
    for (int pass = 0; pass < 2; pass++) {
        for (i = 0; i < n; i++) {
            wchar_t a[40], b[40], from[200], to[200];
            if (s[i].renum == s[i].number) continue;
            EmuDeviceNameW(s[i].pid, s[i].number, a, 40);
            EmuDeviceNameW(s[i].pid, s[i].renum, b, 40);
            if (pass == 0) {
                swprintf(from, 200, EMUSBK_REG_MIXER_W L"\\Strips\\%ls", a);
                swprintf(to,   200, EMUSBK_REG_MIXER_W L"\\Strips\\~renumber~%ls", b);
            } else {
                swprintf(from, 200, EMUSBK_REG_MIXER_W L"\\Strips\\~renumber~%ls", b);
                swprintf(to,   200, EMUSBK_REG_MIXER_W L"\\Strips\\%ls", b);
            }
            {
                EmuSettingsKey h;
                if (!EmuSettingsOpen(EMU_SETTINGS_USER, from, &h)) continue;
                EmuSettingsClose(&h);
            }
            EmuSettingsDeleteKey(EMU_SETTINGS_USER, to);
            EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to);
            EmuSettingsDeleteKey(EMU_SETTINGS_USER, from);
        }
    }
    // The slots: Number and the ASIO name it gives (Windows reads it).
    for (i = 0; i < n; i++) {
        wchar_t key[64], asio[64];
        if (s[i].renum == s[i].number) continue;
        swprintf(key, 64, EMUSBK_REG_SLOTS_W L"\\%d", s[i].slot);
        EmuDeviceAsioNameW(s[i].pid, s[i].renum, asio, 64);
        EmuSettingsSetDword(EMU_SETTINGS_MACHINE, key, L"Number", (DWORD)s[i].renum);
        EmuSettingsSetString(EMU_SETTINGS_MACHINE, key, L"FriendlyName", asio);
        changes++;
    }
    // The hub names its boxes again on its 2 s refresh, hubd within a second
    // (Core Audio, CoreMIDI); the panel now.
    if (PanelModel()->hub_api.nudge) PanelModel()->hub_api.nudge();
    PanelReload();
    return changes;
}
