// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_hub_supervisor.cpp — mesh scan, config scan, pump management, the supervisor thread.
//
// One of the routing hub's translation units; the shared declarations
// and the map of the others are in emusbk_hub_internal.h.

#include <type_traits>
#include "emusbk_hub_internal.h"
#include "../engine/emusbk_sink_layout.h"   // the pair a direct route plays
#include "emusbk_box_status_block.h"        // EmusbkBoxExternalHz: a slaved sink's rate
#include "../engine/emusbk_clock_retry.h"   // a failed clock-only destination's retry
#include "../engine/emusbk_notice.h"        // EmuSinkPairSilentNotice: a silent 3/4 route

// A box's External rate ONCE IT HAS HELD for kExtSteadyMs (owner's rule
// 4, 2026-09-27): the bus re-rates every sink and stops the recorder, so a
// source being switched, or a reading that flickers, must not do that on
// every change. Either direction is held - a signal going away returns the
// bus to its stored rate only once the absence has held too.
//
// Keyed by the device hash; a slot not asked about for a while is reused.
// Supervisor thread only. Windows and the Mac, as the reading is (the box
// status block's External rate, published where the hub runs the box
// controls); on Linux HubSteadyExternalHz has nothing to hold.
#if defined(_WIN32) || defined(__APPLE__)
static const unsigned long long kExtSteadyMs = 750;
static struct {
    unsigned int       dev_hash;
    int                raw_hz;      // the last instantaneous reading
    int                steady_hz;   // what callers get
    unsigned long long since_ms;    // when raw_hz last changed
    unsigned long long seen_ms;     // last asked about
} g_ext_steady[EMUSBK_MAX_DEVICES];
#endif

static int HubSteadyExternalHz(unsigned int dev_hash) {
#if defined(_WIN32) || defined(__APPLE__)
    const unsigned long long now = EmuTickMs();
    int slot = -1, oldest = 0;
    for (int i = 0; i < EMUSBK_MAX_DEVICES; i++) {
        if (g_ext_steady[i].dev_hash == dev_hash) { slot = i; break; }
        if (g_ext_steady[i].seen_ms < g_ext_steady[oldest].seen_ms) oldest = i;
    }
    const int raw = EmusbkBoxExternalHz(dev_hash);
    if (slot < 0) {
        // First sight: no history to hold against, and a box that was
        // already slaved when the service started must not make the bus
        // play a wrong-rate second first.
        slot = oldest;
        g_ext_steady[slot].dev_hash  = dev_hash;
        g_ext_steady[slot].raw_hz    = raw;
        g_ext_steady[slot].steady_hz = raw;
        g_ext_steady[slot].since_ms  = now;
    } else if (raw != g_ext_steady[slot].raw_hz) {
        g_ext_steady[slot].raw_hz   = raw;
        g_ext_steady[slot].since_ms = now;
    } else if (now - g_ext_steady[slot].since_ms >= kExtSteadyMs) {
        g_ext_steady[slot].steady_hz = raw;
    }
    g_ext_steady[slot].seen_ms = now;
    return g_ext_steady[slot].steady_hz;
#else
    (void)dev_hash;
    return 0;   // Linux: no box status block (linux/hubd runs its own box controls)
#endif
}

// THE ROWS AS WRITTEN, one per BOX the mix drives, before HubFoldAggRows
// makes an aggregate's members one row. The report has room for
// EMUSBK_MAX_DESTINATIONS rows - sinks as the Router shows them - while
// the bus drives up to one engine per box (HUB_MAX_DESTS): an aggregate
// of four boxes beside a fifth box is two sinks. Written straight into
// the status, the members took every row before the fold, and the fifth
// box had none (its engine was not even started: the limit was the
// report's). Supervisor thread only; emptied at each pass.
typedef std::remove_extent<decltype(EmusbkHubStatus::dest_info)>::type HubDestRow;
static struct {
    HubDestRow info[HUB_MAX_DESTS];
    int        state[HUB_MAX_DESTS];
    int        n;
} g_rows;

// Which aggregate each dest_info row came through ("agg_<name>", empty
// for a plain box) and whether it is the member that PLAYS (the others
// keep the clock, HubDesired.hw_silent). Written beside every row the
// report writes, read by HubFoldAggRows. Supervisor thread only.
static struct {
    wchar_t col[80];
    int     play;
} g_row_tag[HUB_MAX_DESTS];

static void HubTagRow(int r, const wchar_t* col, int play) {
    if (r < 0 || r >= HUB_MAX_DESTS) return;
    wcsncpy_s(g_row_tag[r].col, _countof(g_row_tag[r].col),
              (col && wcsncmp(col, L"agg_", 4) == 0) ? col : L"", _TRUNCATE);
    g_row_tag[r].play = play;
}

static int HubTagIsAgg(int r) {
    return r >= 0 && r < HUB_MAX_DESTS && g_row_tag[r].col[0];
}

static int HubTagSameAgg(int q, int r) {
    return HubTagIsAgg(q) && HubTagIsAgg(r) &&
           wcscmp(g_row_tag[q].col, g_row_tag[r].col) == 0;
}

static int HubDestStateIsFault(int s) {
    return s == EMUSBK_HUB_PUMP_DEV_ABSENT || s == EMUSBK_HUB_PUMP_DEV_BUSY ||
           s == EMUSBK_HUB_PUMP_OPEN_FAILED || s == EMUSBK_HUB_PUMP_DEV_LOST;
}

// AN AGGREGATE IS ONE SINK IN THE REPORT TOO (owner, 2026-10-24): its
// members' rows fold into ONE row, named after the aggregate alone, the
// way a box is one row whatever its channel count. The panel finds the
// column by that name and shows the Mix and the chosen pair as for any
// box. Rows of members as "<aggregate> 3/4 (clock)" read as a clock
// master and as two sinks.
//
// The member that PLAYS supplies the buffer, target and correction, and
// decides whether the row is live. Dropouts and USB err are the sum over
// the members, so a clock member's fault still shows. A live row whose
// other member is not streaming carries that member's state in
// dest_state (its fault, else its idle state) instead of RUNNING: "live,
// and not RUNNING" is "one member is not streaming". Per-member detail is
// the pane's Aggregates block.
static void HubFoldAggRows(EmusbkHubStatus* st) {
    const int cap = (int)(sizeof(st->dest_info) / sizeof(st->dest_info[0]));
    const int n = g_rows.n < HUB_MAX_DESTS ? g_rows.n : HUB_MAX_DESTS;
    const HubDestRow* in       = g_rows.info;
    const int*        in_state = g_rows.state;

    int out = 0;
    for (int r = 0; r < n && out < cap; r++) {
        if (!HubTagIsAgg(r)) {
            st->dest_info[out]  = in[r];
            st->dest_state[out] = in_state[r];
            out++;
            continue;
        }
        int first = 1;
        for (int q = 0; q < r; q++) {
            if (HubTagSameAgg(q, r)) { first = 0; break; }
        }
        if (!first) continue;               // folded into its group's row

        int p = -1;
        for (int q = r; q < n; q++) {
            if (HubTagSameAgg(q, r) && g_row_tag[q].play) { p = q; break; }
        }
        if (p < 0) p = r;
        st->dest_info[out]            = in[p];
        st->dest_state[out]           = in_state[p];
        st->dest_info[out].underruns  = 0;
        st->dest_info[out].urb_errors = 0;
        int other = 0;
        for (int q = r; q < n; q++) {
            if (!HubTagSameAgg(q, r)) continue;
            st->dest_info[out].underruns  += in[q].underruns;
            st->dest_info[out].urb_errors += in[q].urb_errors;
            if (q != p && in[q].target < 0 &&
                (!other || HubDestStateIsFault(in_state[q]))) {
                other = in_state[q];
            }
        }
        if (in[p].target >= 0 && other) st->dest_state[out] = other;
        out++;
    }
    for (int r = out; r < cap; r++) {
        memset(&st->dest_info[r], 0, sizeof(st->dest_info[r]));
        st->dest_state[r] = 0;
    }
    st->n_dest_info = out;
}

// Add one name to dest_all_names. An aggregate's (`once`) only when the
// ", " list does not have it yet: its members all report the aggregate,
// which is one device. A box's always - two boxes may share a name.
static void HubDestNamesAdd(EmusbkHubStatus* st, const wchar_t* name, int once) {
    if (!name || !name[0]) return;
    const size_t len = wcslen(name);
    for (const wchar_t* p = st->dest_all_names; once && *p; ) {
        const wchar_t* e = wcsstr(p, L", ");
        const size_t pl = e ? (size_t)(e - p) : wcslen(p);
        if (pl == len && wcsncmp(p, name, len) == 0) return;
        if (!e) break;
        p = e + 2;
    }
    if (st->dest_all_names[0]) {
        wcsncat_s(st->dest_all_names, _countof(st->dest_all_names),
                  L", ", _TRUNCATE);
    }
    wcsncat_s(st->dest_all_names, _countof(st->dest_all_names),
              name, _TRUNCATE);
}

// A Mixer route whose 3/4 its stream does not carry plays silence
// (EmuSinkPairByteOffset; owner, 2026-10-24) - and says why in a tray
// notice (EmuSinkPairSilentNotice), ONCE, as it enters that state: at the
// open, or when its pair moves to 3/4. `*said` remembers it, per pump and
// per destination, so a route that stays silent is not announced every
// supervisor pass. Supervisor thread only.
static void HubPairSilentSay(const wchar_t* hw_key, int out_ch, int out_pair, int rate,
                             int* said) {
    const int silent = EmuSinkPairByteOffset(out_ch, out_pair) < 0;
    if (silent && !*said) EmuSinkPairSilentNotice(hw_key, L"Mixer", rate);
    *said = silent;
}

// The retry timer of a routed aggregate's CLOCK-ONLY destination that
// failed (engine/emusbk_clock_retry.h): it waits for its timer instead of
// being rebuilt on the next tick, so a faulty box that dies as soon as it
// opens does not restart its S/PDIF twice a second - which, when it is
// the master, made the playing slave relock every time. Keyed by hw_ key;
// a key the routing no longer wants is dropped (HubClockRetryPrune).
// Supervisor thread only.
static struct {
    wchar_t       key[32];
    EmuClockRetry r;
} g_clk_retry[HUB_MAX_DESTS];

// The key's timer; with `create`, a fresh one when it has none (NULL when
// every slot is taken, which leaves that member on the per-tick retry).
static EmuClockRetry* HubClockRetryFor(const wchar_t* key, int create) {
    int free_slot = -1;
    for (int i = 0; i < HUB_MAX_DESTS; i++) {
        if (g_clk_retry[i].key[0] == 0) {
            if (free_slot < 0) free_slot = i;
            continue;
        }
        if (_wcsicmp(g_clk_retry[i].key, key) == 0) return &g_clk_retry[i].r;
    }
    if (!create || free_slot < 0) return NULL;
    wcsncpy_s(g_clk_retry[free_slot].key, _countof(g_clk_retry[free_slot].key),
              key, _TRUNCATE);
    EmuClockRetryReset(&g_clk_retry[free_slot].r);
    return &g_clk_retry[free_slot].r;
}

static void HubClockRetryPrune(const HubDesired* want) {
    for (int i = 0; i < HUB_MAX_DESTS; i++) {
        if (g_clk_retry[i].key[0] == 0) continue;
        int still = 0;
        for (int k = 0; k < want->n_hw && k < HUB_MAX_DESTS; k++) {
            if (_wcsicmp(want->hw_keys[k], g_clk_retry[i].key) == 0) { still = 1; break; }
        }
        if (!still) g_clk_retry[i].key[0] = 0;
    }
}

// =====================================================================
// Mesh scan: every configured route that BYPASSES the mixer.
//
// The matrix minus the "Mixer in" column and the "Mixer out" row —
// virtual->hardware (a DAW playing straight to a device), virtual->virtual
// (the peer-to-peer bridge) and hardware-capture->virtual. None of
// these touch the bus, so nothing else in the status describes them.
//
// Direct routes are resolved INSIDE the ASIO driver when a host opens
// the endpoint, not by the hub, so this reports what is CONFIGURED and
// leaves liveness to src_pid.
// =====================================================================
static void HubAddMesh(EmusbkHubStatus* out, const wchar_t* src,
                       const wchar_t* dst, int kind, int src_pid,
                       int rate, int live) {
    const int cap = (int)(sizeof(out->mesh) / sizeof(out->mesh[0]));
    if (out->n_mesh >= cap) { out->n_mesh_dropped++; return; }
    const int k = out->n_mesh++;
    wcsncpy_s(out->mesh[k].src, sizeof(out->mesh[k].src) / sizeof(wchar_t),
              src, _TRUNCATE);
    wcsncpy_s(out->mesh[k].dst, sizeof(out->mesh[k].dst) / sizeof(wchar_t),
              dst, _TRUNCATE);
    out->mesh[k].kind    = kind;
    out->mesh[k].src_pid = src_pid;
    out->mesh[k].rate    = rate;
    out->mesh[k].live    = live;
}

// Friendly name for a hw_ routing key, or the key itself when the
// device is not currently connected — a stale key must still be
// listed, otherwise a route that silently goes nowhere looks absent.
// Suffixed "DST" to match the "<device> SRC" a capture row carries.
// A hardware key only ever appears here as something being PLAYED TO, so
// the suffix is never wrong, and it makes the pair symmetric: a device
// reads the same way whichever end of a route it is on.
//
// A box set to FOUR channels is two stereo destinations, and the route
// plays the pair its router cell chose - so the label names it, "0204 USB
// DST 3/4" (engine/emusbk_sink_layout.h). Only there: a two-channel box has
// no choice, and the router draws no selector for it. The Router matches
// these labels exactly (MatrixMeshRouteStreaming) - change both together.
static void HubHwKeyLabel(const wchar_t* hw_key, wchar_t* out, size_t cch) {
    const int di = HubFindDeviceByHwKey(hw_key);
    if (di >= 0) {
        wcsncpy_s(out, cch, g_hub_dev_name[di], _TRUNCATE);
        if (out[0]) {
            wcsncat_s(out, cch, L" DST", _TRUNCATE);
            if (EmuDeviceOutChannelsStored(g_hub_devs[di].instance_id) == 4) {
                wcsncat_s(out, cch, L" ", _TRUNCATE);
                wcsncat_s(out, cch, EmuSinkPairText(EmuSinkPairStored(hw_key)), _TRUNCATE);
            }
            return;
        }
    }
    swprintf(out, cch, L"%ls DST (absent)", hw_key);
}

// One endpoint's row: its routes to hardware, aggregates and endpoints.
// Then the capture rows - a box's, an aggregate's - feeding endpoints.
static void HubScanMeshEndpointRow(EmusbkHubStatus* out, const wchar_t* row);
static void HubScanMeshCaptureRows(EmusbkHubStatus* out);

static void HubScanMesh(EmusbkHubStatus* out) {
    // ---- virtual rows: their outputs to hardware and to virtuals ----
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        wchar_t row[80];
        if (!ReadVirtualSlotName(i, row, _countof(row))) continue;
        HubScanMeshEndpointRow(out, row);
    }
    // ---- VAUX rows: endpoints like a Vasio, but no slots ----------
    {
        wchar_t nps[EMUSBK_MAX_VAUX][80];
        const int nn = HubVauxNames(nps, EMUSBK_MAX_VAUX);
        for (int i = 0; i < nn; i++) HubScanMeshEndpointRow(out, nps[i]);
    }
    HubScanMeshCaptureRows(out);
}

static void HubScanMeshEndpointRow(EmusbkHubStatus* out, const wchar_t* row) {
    {
        wchar_t key[200];
        _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, row);
        EmuSettingsKey h;
        if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) return;

        const int pid   = HubQueryVirtualOwner(row);
        const int vrate = HubQueryVirtualRate(row);
        const int vlive = VirtualRingLiveness(row);
        for (unsigned idx = 0; ; idx++) {
            wchar_t vname[80];
            int is_dword = 0; DWORD data = 0;
            if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
            if (!is_dword || data != 1) continue;
            // "MixerIn" is mixer membership, not a mesh route.
            if (_wcsicmp(vname, L"MixerIn") == 0) continue;
            if (wcsncmp(vname, L"vin_", 4) == 0) {
                // Weaker end again: a source virtual broadcasts to any
                // number of destinations, so its own liveness says
                // nothing about whether THIS one is being read.
                const int dlive = VirtualRingLiveness(vname + 4);
                HubAddMesh(out, row, vname + 4, 1, pid, vrate,
                           vlive < dlive ? vlive : dlive);
            } else if (wcsncmp(vname, L"hw_", 3) == 0) {
                wchar_t lbl[40];
                HubHwKeyLabel(vname, lbl, _countof(lbl));
                // RULE A: a box a host holds on its own entry is not
                // reached, however live the source is - at most "idle",
                // or the matrix lights a route that carries nothing.
                HubAddMesh(out, row, lbl, 0, pid, vrate,
                           (vlive > 1 && EmuBoxHeldByHost(vname)) ? 1 : vlive);
            } else if (wcsncmp(vname, L"agg_", 4) == 0) {
                // An aggregate destination is a hardware one wearing a
                // name: it resolves to a member device. Reported under
                // the AGGREGATE's name, because that is the cell the
                // user ticked and the one the matrix has to light.
                //
                // Without this the route worked and the matrix stayed
                // grey - the tint reads these rows, so a destination
                // kind it does not know about is a working route that
                // looks idle.
                //
                // A held aggregate resolves to nothing (its host owns the
                // members), so the route reaches nothing: at most idle.
                HubAddMesh(out, row, vname + 4, 0, pid, vrate,
                           (vlive > 1 && EmuAggregateHeldByHost(vname + 4)) ? 1 : vlive);
            }
        }
        EmuSettingsClose(&h);
    }
}

static void HubScanMeshCaptureRows(EmusbkHubStatus* out) {
    // ---- hardware capture rows: device inputs feeding virtuals ------
    for (int d = 0; d < g_hub_n_devs; d++) {
        wchar_t hw_key[32];
        _snwprintf_s(hw_key, _countof(hw_key), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                   EmuFnv1aHashW(g_hub_devs[d].instance_id));

        wchar_t key[200];
        _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, hw_key);
        EmuSettingsKey h;
        if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) continue;

        wchar_t src[64];
        wchar_t fam[EMUSBK_DEV_NAME_CCH];
        wcsncpy_s(fam, _countof(fam), g_hub_dev_name[d], _TRUNCATE);
        // "SRC", not "in". The device's two interfaces are named the
        // same way everywhere now - the Devices tab's "In use by" column
        // reads SRC->x->DST, where SRC and DST are always THIS DEVICE's
        // input and output. "in" invited the other reading: the input of
        // what, and in which direction?
        _snwprintf_s(src, _countof(src), _TRUNCATE, L"%ls SRC",
                   fam[0] ? fam : hw_key);

        const int crate = HubQueryVirtualRate(hw_key);
        // A box a host holds (rule A) is not captured by the hub: at most
        // idle, whatever the ring's last state says.
        const int clive_ring = VirtualRingLiveness(hw_key);
        const int clive = (clive_ring > 1 && EmuBoxHeldByHost(hw_key)) ? 1 : clive_ring;
        for (unsigned idx = 0; ; idx++) {
            wchar_t vname[80];
            int is_dword = 0; DWORD data = 0;
            if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
            if (!is_dword || data != 1) continue;
            if (wcsncmp(vname, L"vin_", 4) == 0) {
                // Liveness of the ROUTE, not of the source. `clive`
                // describes the capture engine, which is ONE broadcast
                // ring shared by every destination - so publishing it
                // unchanged marked every `<device> in -> Vasio*` row
                // streaming the moment the engine ran, including
                // virtuals nothing has open. Take the weaker of the
                // two ends: a route is only carrying audio if the
                // producer is running AND something is there to read.
                const int dlive = HubConsumerMeshLive(vname);
                HubAddMesh(out, src, vname + 4, 2, 0, crate,
                           clive < dlive ? clive : dlive);
            }
        }
        EmuSettingsClose(&h);
    }

    // ---- aggregate capture rows: the same, one level of naming up ----
    //
    // A MEMBER HAS NO ROW, so the loop above can never find this route:
    // the tick lives on `Routing\agg_<name>` and the ring is published
    // under the CLOCK MASTER's hw_ key. Both facts have to be undone
    // here - the row is read by aggregate name and the liveness by
    // master key - which is the same translation the mixer-member pass
    // and the destination resolver do.
    //
    // Reported under the AGGREGATE's name, because that is the row the
    // user ticked and the one the matrix has to light. Without this the
    // route worked and its cell stayed grey.
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        if (ReadVirtualSlotKind(i) != EMU_SLOT_AGGREGATE) continue;
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;

        wchar_t master[40];
        if (!EmuAggregateResolveSource(name, master, _countof(master))) {
            // A host holds it: the members are its own and the hub is
            // off them, so there is no route to report.
            continue;
        }

        wchar_t row[100], key[200];
        _snwprintf_s(row, _countof(row), _TRUNCATE, L"agg_%ls", name);
        _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, row);
        EmuSettingsKey h;
        if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) continue;

        wchar_t src[64];
        _snwprintf_s(src, _countof(src), _TRUNCATE, L"%ls SRC", name);
        const int crate = HubQueryVirtualRate(master);
        const int clive = VirtualRingLiveness(master);
        for (unsigned idx = 0; ; idx++) {
            wchar_t vname[80];
            int is_dword = 0; DWORD data = 0;
            if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
            if (!is_dword || data != 1) continue;
            if (wcsncmp(vname, L"vin_", 4) != 0) continue;
            const int dlive = HubConsumerMeshLive(vname);
            HubAddMesh(out, src, vname + 4, 2, 0, crate,
                       clive < dlive ? clive : dlive);
        }
        EmuSettingsClose(&h);
    }
}
// =====================================================================
// One full config scan: status fields for the UI + the desired pump
// parameters for lifecycle management.
// =====================================================================
// The name of the box an ASIO slot binding (HKLM Slots\N, written by the
// driver's registration) gives the device whose routing key is `hw_key`,
// or 0 when no binding names it. The same source, and the same " (emusbk)"
// strip, as the model's list of disconnected devices (DevicesEnumerate):
// bindings are identity-based and pruned by "Forget", so unlike the hw_
// keys in the routing tree they cannot rot into port ghosts. Scans the
// eight fixed CLSID slots (CLSID_EmuAsio_Slot[]).
static int HubBoundSlotName(const wchar_t* hw_key, wchar_t* name, size_t cch) {
    for (int slot = 0; slot < EMUSBK_MAX_DEVICES; slot++) {
        wchar_t key[64], inst[128] = L"", nm[80] = L"", k[32];
        swprintf(key, _countof(key), EMUSBK_REG_SLOTS_W L"\\%d", slot);
        if (!EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"InstanceId",
                                  inst, _countof(inst)) || !inst[0]) {
            continue;
        }
        EmuHwKeyW(EmuFnv1aHashW(inst), k, _countof(k));
        if (_wcsicmp(k, hw_key) != 0) continue;
        // The box's own name, from the model and number its slot holds -
        // the name it has when it is plugged in.
        unsigned pid = 0;
        int number = 0;
        if (EmuSlotRead(slot, NULL, 0, &pid, &number)) {
            EmuDeviceNameW(pid, number, name, cch);
            return 1;
        }
        // A slot from before numbers existed: its ASIO name, undressed.
        EmuSettingsGetString(EMU_SETTINGS_MACHINE, key, L"FriendlyName",
                             nm, _countof(nm));
        const wchar_t* sfx = L" (emusbk)";
        const size_t nl = wcslen(nm), sl = wcslen(sfx);
        if (nl > sl && _wcsicmp(nm + nl - sl, sfx) == 0) nm[nl - sl] = L'\0';
        wcsncpy_s(name, cch, nm[0] ? nm : hw_key, _TRUNCATE);
        return 1;
    }
    return 0;
}

static void HubScanConfig(EmusbkHubStatus* out, HubDesired* want) {
    memset(out, 0, sizeof(*out));
    memset(want, 0, sizeof(*want));
    out->struct_size = sizeof(*out);
    want->dev_idx = -1;

    // ---- Mixer members + membership/liveness signature.
    unsigned int sig = 2166136261u;
    wchar_t member_names[EMUSBK_STRIPS_MAX][80];
    int     member_live[EMUSBK_STRIPS_MAX];
    int     n_named = 0;
    // Same enumerator the audio pump uses, so a member can never exist for
    // one and not the other. `ring` is what liveness/rate/owner are keyed
    // by; `label` is what the user sees.
    HubMemberRef mrefs[EMUSBK_STRIPS_MAX];
    const int n_mrefs = HubEnumMembers(mrefs, EMUSBK_STRIPS_MAX);
    for (int i = 0; i < n_mrefs; i++) {
        const wchar_t* name = mrefs[i].label;
        const wchar_t* ring = mrefs[i].ring;
        out->n_members++;
        int live = VirtualRingLiveness(ring);
        if (live)      out->n_live_members++;
        if (live == 2) out->n_streaming_members++;
        if (n_named < EMUSBK_STRIPS_MAX) {
            wcsncpy_s(member_names[n_named], _countof(member_names[0]),
                      name, _TRUNCATE);
            member_live[n_named] = live;
            n_named++;
        }
        // Per-member row for the status pane: name + the rate it
        // actually publishes. A member at another rate is converted into
        // the bus, and seeing WHICH one is at 44.1 while the bus runs 48
        // is what makes an unintended conversion visible at a glance.
        if (out->n_mem_info < (int)(sizeof(out->mem_info) /
                                    sizeof(out->mem_info[0]))) {
            const int m = out->n_mem_info++;
            wcsncpy_s(out->mem_info[m].name,
                      sizeof(out->mem_info[m].name) / sizeof(wchar_t),
                      name, _TRUNCATE);
            out->mem_info[m].rate = live ? HubQueryVirtualRate(ring) : 0;
            out->mem_info[m].live = live;
            out->mem_owner_pid[m] = live ? HubQueryVirtualOwner(ring) : 0;
            // Applied input trim, matched to this member BY NAME rather
            // than by position: the scan order here and the pump's mix[]
            // order are independent, and a cached index into a list that
            // compacts has bitten this project three times.
            out->mem_drift_ppm[m]   = 0;
            out->mem_backlog[m]     = 0;
            out->mem_target[m]      = 0;
            out->mem_starves[m]     = 0;
            out->mem_urb_errors[m]  = 0;
            out->mem_is_hw[m]       = (wcsncmp(ring, L"hw_", 3) == 0);
            out->mem_servoed[m]     = 0;
            if (g_pump) {
                for (int q = 0; q < g_pump->n_mix; q++) {
                    if (_wcsicmp(g_pump->mix[q].name, name) == 0) {
                        out->mem_drift_ppm[m] = g_pump->mix[q].drift_ppm;
                        out->mem_backlog[m]   = g_pump->mix[q].ring_avail;
                        out->mem_target[m]    = g_pump->mix[q].ring_cushion;
                        out->mem_starves[m]   = g_pump->mix[q].starves;
                        out->mem_servoed[m]   = g_pump->mix[q].servoed;
                        break;
                    }
                }
            }
            // URB errors come from the CAPTURE engine behind this row,
            // not from the member: the member only reads a ring, and the
            // bus errors happen a layer below it. Matched by row key,
            // which is what both objects are named after.
            if (out->mem_is_hw[m]) {
                for (int q = 0; q < HUB_MAX_CAPTURES; q++) {
                    if (!g_caps[q] || !g_caps[q]->engine) continue;
                    if (_wcsicmp(g_caps[q]->hw_key, ring) != 0) continue;
                    EmusbkEngineStats es;
                    EngineGetStats(g_caps[q]->engine, &es);
                    out->mem_urb_errors[m] = es.data_urbs_errored;
                    break;
                }
            }
        }
        for (const wchar_t* p = name; *p; p++) {
            sig ^= (unsigned int)*p;
            sig *= 16777619u;
        }
        // Only EXISTENCE folds into the signature — a member starting or
        // stopping playback must not rebuild the whole bus.
        sig ^= live ? 0xA5u : 0x5Au;
        sig *= 16777619u;
        sig ^= 0x7Cu;
        sig *= 16777619u;
    }
    want->members_sig       = sig;
    want->members_streaming = out->n_streaming_members;
    // n_members counts everything ticked into MixerIn; the pump only
    // carries HUB_MAX_MEMBERS of them. Publish the difference so the
    // shortfall is stated rather than left looking like a routing error.
    out->n_members_dropped  = (out->n_members > HUB_MAX_MEMBERS)
                              ? out->n_members - HUB_MAX_MEMBERS : 0;
    HubStripsPublish(member_names, member_live, n_named);

    // Rebind the RUNNING pump's strip indices immediately.
    //
    // The publish above compacts the strip list, so from here until the
    // pump reconcile (far below, same tick) every strip_idx the pump
    // holds points one slot too high. A pull landing in that window
    // applies a NEIGHBOUR's fader, pan and mute to a member — a gain
    // step, which is a click. Removal is what compacts the list, which
    // is why the click survived the fade and only on removal.
    if (g_pump) {
        if (g_pump->mix_lock_ok) EmuLockEnter(&g_pump->mix_lock);
        HubPumpBindStrips(g_pump);
        if (g_pump->mix_lock_ok) EmuLockLeave(&g_pump->mix_lock);
    }

    // Device-hold policy (see EMUSBK_HUB_HOLD_DEVICE_DEFAULT).
    {
        DWORD hold = 0;
        if (!EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, L"HoldDevice", &hold)) {
            hold = EMUSBK_HUB_HOLD_DEVICE_DEFAULT;
        }
        want->hold_device = hold ? 1 : 0;
    }

    // ---- MixerOut destination: walk the MixerOut row's values. The
    // ROW can hold several checked columns; the v1 rule (hub-plan) is
    // "hardware wins, first found" — a hardware destination is what
    // the pump drives; a virtual destination merely also consumes the
    // bus. Report the one the hub acts on.
    {
        wchar_t key[200];
        _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, L"MixerOut");
        EmuSettingsKey h;
        wchar_t first_vin[80]  = L"";
        wchar_t agg_dest[80]   = L"";   // aggregate that produced a destination
        wchar_t first_hw[32]   = L"";   // first checked hw key, connected or not
        wchar_t live_hw[32]    = L"";   // first checked hw key that IS connected
        int     live_hw_idx    = -1;
        if (EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) {
            for (unsigned idx = 0; ; idx++) {
                wchar_t vname[80];
                int is_dword = 0; DWORD data = 0;
                if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
                if (!is_dword || data != 1) continue;

                // An AGGREGATE destination becomes the hw_ key of the
                // member its 1/2 | 3/4 cell chose (the SINK resolver) right
                // here, so everything downstream - the connected/absent
                // preference, the multi-destination collection, the cushion
                // and the servo - is the same code that already carries
                // hardware. `vname` is a local copy, so rewriting it costs
                // nothing. The aggregate's OTHER members are added after
                // that code, silent, for the clock (agg_col below).
                wchar_t agg_col[80] = L"";
                if (wcsncmp(vname, L"agg_", 4) == 0) {
                    wchar_t agg_hw[32];
                    if (!HubAggResolveDest(vname + 4, agg_hw, _countof(agg_hw))) {
                        continue;   // held by a host, or no members yet
                    }
                    if (!agg_dest[0]) {
                        wcsncpy_s(agg_dest, _countof(agg_dest),
                                  vname + 4, _TRUNCATE);
                    }
                    wcsncpy_s(agg_col, _countof(agg_col), vname, _TRUNCATE);
                    wcsncpy_s(vname, _countof(vname), agg_hw, _TRUNCATE);
                }

                if (wcsncmp(vname, L"hw_", 3) == 0) {
                    if (!first_hw[0]) {
                        wcsncpy_s(first_hw, _countof(first_hw), vname, _TRUNCATE);
                    }
                    // Collect every CONNECTED destination. Absent keys are
                    // deliberately skipped: a device moved between USB ports
                    // leaves its old hw_ key checked forever, and counting
                    // those would flip the hub into multi-destination mode
                    // for a device that does not exist.
                    {
                        const int di2 = HubFindDeviceByHwKey(vname);
                        // RULE A (CLAUDE2.md): a host has this box's own
                        // ASIO entry open, so the hub yields it - not a
                        // destination while it does, as a held aggregate
                        // above is not. Reported on its own row (held,
                        // not absent), and `continue` keeps it out of
                        // live_hw too: the pump must not pace on it. The
                        // route stays ticked and resumes by itself.
                        if (di2 >= 0 && EmuBoxHeldByHost(vname)) {
                            int dup = 0;
                            for (int k = 0; k < want->n_hw_held; k++)
                                if (want->hw_held_dev_idx[k] == di2) { dup = 1; break; }
                            if (!dup && want->n_hw_held < HUB_MAX_DESTS) {
                                const int hh = want->n_hw_held++;
                                wcsncpy_s(want->hw_held_keys[hh],
                                          _countof(want->hw_held_keys[hh]),
                                          vname, _TRUNCATE);
                                want->hw_held_dev_idx[hh] = di2;
                                wcsncpy_s(want->hw_held_cols[hh],
                                          _countof(want->hw_held_cols[hh]),
                                          agg_col, _TRUNCATE);
                            }
                            continue;
                        }
                        if (di2 >= 0 && want->n_hw < HUB_MAX_DESTS) {
                            int dup = 0;
                            for (int k = 0; k < want->n_hw; k++)
                                if (want->hw_dev_idx[k] == di2) { dup = 1; break; }
                            if (!dup) {
                                wcsncpy_s(want->hw_keys[want->n_hw],
                                          _countof(want->hw_keys[0]),
                                          vname, _TRUNCATE);
                                want->hw_dev_idx[want->n_hw] = di2;
                                want->n_hw++;
                            }
                        }
                        // Absent: kept for the report when a slot binding
                        // says it is a real box (see HubDesired).
                        if (di2 < 0 && want->n_hw_absent < HUB_MAX_DESTS) {
                            int dup = 0;
                            for (int k = 0; k < want->n_hw_absent; k++)
                                if (wcscmp(want->hw_absent_keys[k], vname) == 0) { dup = 1; break; }
                            const int a = want->n_hw_absent;
                            if (!dup &&
                                HubBoundSlotName(vname, want->hw_absent_names[a],
                                                 _countof(want->hw_absent_names[a]))) {
                                wcsncpy_s(want->hw_absent_keys[a],
                                          _countof(want->hw_absent_keys[a]),
                                          vname, _TRUNCATE);
                                wcsncpy_s(want->hw_absent_cols[a],
                                          _countof(want->hw_absent_cols[a]),
                                          agg_col, _TRUNCATE);
                                want->n_hw_absent++;
                            }
                        }
                    }
                    // A CONNECTED device always wins over an absent one.
                    // hw_<hash> keys are port-specific (the hash covers the
                    // USB instance id), so a device moved between ports
                    // leaves its old key checked forever — without this
                    // preference a stale key shadows the live device and
                    // the hardware silently gets nothing.
                    if (live_hw_idx < 0) {
                        int di = HubFindDeviceByHwKey(vname);
                        if (di >= 0) {
                            live_hw_idx = di;
                            wcsncpy_s(live_hw, _countof(live_hw), vname, _TRUNCATE);
                        }
                    }
                }
                // THE REST OF A ROUTED AGGREGATE, for its CLOCK (owner,
                // 2026-10-24: an aggregate is one device). The member the
                // cell chose went through the code above; every OTHER
                // connected member joins it SILENT, so the whole aggregate
                // runs at the bus rate. With only the chosen box streaming,
                // a route on 3/4 left the clock master idle at its own
                // stored rate, its S/PDIF carried THAT rate to the box on
                // 3/4, and the hardware sync broke whenever the two rates
                // differed (measured 2026-10-24: master idle at 48k, bus at
                // 44.1k, the 3/4 box unlocked for as long as it played).
                // Only once the chosen member is itself a destination: a
                // cell whose box is absent or held stays the row it was.
                if (agg_col[0]) {
                    int chosen = -1;
                    for (int k = 0; k < want->n_hw; k++) {
                        if (wcscmp(want->hw_keys[k], vname) == 0) { chosen = k; break; }
                    }
                    if (chosen >= 0) {
                        wcsncpy_s(want->hw_col[chosen], _countof(want->hw_col[0]),
                                  agg_col, _TRUNCATE);
                        want->hw_silent[chosen] = 0;
                        wchar_t mkeys[EMU_AGG_MAX_PAIRS][32];
                        const int n_mem = EmuAggregateReadMembers(agg_col + 4, mkeys,
                                                                  EMU_AGG_MAX_PAIRS);
                        // MIRRORING (owner, 2026-10-30): a member whose pair
                        // is ticked as well plays the same mix instead of
                        // silence - the same live flag a pair switch flips,
                        // so ticking one costs no reopen. The member index
                        // IS the pair: Members order is the channel order.
                        const unsigned plays = EmuAggregateSinkPairMask(agg_col + 4);
                        for (int p = 0; p < n_mem && want->n_hw < HUB_MAX_DESTS; p++) {
                            const int dm = HubFindDeviceByHwKey(mkeys[p]);
                            if (dm < 0 || EmuBoxHeldByHost(mkeys[p])) continue;
                            int dup = 0;
                            for (int k = 0; k < want->n_hw; k++)
                                if (want->hw_dev_idx[k] == dm) { dup = 1; break; }
                            if (dup) continue;
                            const int n = want->n_hw++;
                            wcsncpy_s(want->hw_keys[n], _countof(want->hw_keys[0]),
                                      mkeys[p], _TRUNCATE);
                            want->hw_dev_idx[n] = dm;
                            wcsncpy_s(want->hw_col[n], _countof(want->hw_col[0]),
                                      agg_col, _TRUNCATE);
                            want->hw_silent[n] = (plays & (1u << p)) ? 0 : 1;
                        }
                    }
                }
                // (A VAUX is `vin_<name>` below since the redesign's
                // step 2: a virtual sink, its agent the reader.)
                if (wcsncmp(vname, L"vin_", 4) == 0) {
                    if (!first_vin[0]) {
                        wcsncpy_s(first_vin, _countof(first_vin),
                                  vname + 4, _TRUNCATE);
                    }
                    // Collect them ALL. The mix can feed several
                    // virtuals at once, and naming only the first left
                    // the others invisible in the status pane.
                    if (out->vin_names[0]) {
                        wcsncat_s(out->vin_names, _countof(out->vin_names),
                                  L", ", _TRUNCATE);
                    }
                    wcsncat_s(out->vin_names, _countof(out->vin_names),
                              vname + 4, _TRUNCATE);
                    // Per-virtual row so the panel can name the ASIO host
                    // holding each one, rather than listing bare names.
                    if (out->n_vin_info < (int)(sizeof(out->vin_info) /
                                                sizeof(out->vin_info[0]))) {
                        const int vi = out->n_vin_info++;
                        wcsncpy_s(out->vin_info[vi].name,
                                  sizeof(out->vin_info[vi].name) / sizeof(wchar_t),
                                  vname + 4, _TRUNCATE);
                        out->vin_info[vi].owner_pid =
                            HubQueryVirtualOwner(vname + 4);
                        out->vin_info[vi].host_inputs =
                            HubQueryVirtualHostInputs(vname + 4);
                        out->vin_starves[vi] =
                            HubQueryVirtualStarves(vname + 4);
                        // THIS sink's rate, not the first one's. vin_rate
                        // below is a single number and the panel printed
                        // it on every row, so two sinks at different
                        // rates both showed the first one's and the
                        // "SILENT: it runs at N Hz" warning landed on the
                        // wrong row.
                        out->vin_rates[vi] =
                            HubQueryVirtualRate(vname + 4);
                    }
                }
            }
            EmuSettingsClose(&h);
        }
        if (first_hw[0]) {
            out->mixer_active   = 1;
            out->dest_kind      = EMUSBK_HUB_DEST_HARDWARE;
            want->hw_configured = 1;
            want->dev_idx       = live_hw_idx;
            wcsncpy_s(want->hw_key, _countof(want->hw_key),
                      live_hw[0] ? live_hw : first_hw, _TRUNCATE);
            wcsncpy_s(out->dest_hw_key, _countof(out->dest_hw_key),
                      want->hw_key, _TRUNCATE);
            // Rule A: no live destination and the one named is HELD by a
            // host - present, so neither "(absent)" nor DEV_ABSENT.
            int held_idx = -1;
            if (want->dev_idx < 0) {
                for (int k = 0; k < want->n_hw_held; k++) {
                    if (wcscmp(want->hw_held_keys[k], want->hw_key) == 0) {
                        held_idx = want->hw_held_dev_idx[k];
                        break;
                    }
                }
            }
            want->hw_key_held = (held_idx >= 0);
            if (want->dev_idx >= 0) {
                wcsncpy_s(out->dest_name, _countof(out->dest_name),
                          g_hub_dev_name[want->dev_idx], _TRUNCATE);
            } else if (held_idx >= 0 && held_idx < g_hub_n_devs) {
                wcsncpy_s(out->dest_name, _countof(out->dest_name),
                          g_hub_dev_name[held_idx], _TRUNCATE);
            } else {
                // The box's name when a slot binding knows it, as its
                // NOT CONNECTED row does; the bare key only for a stale
                // port key that names nothing.
                wchar_t bound[40];
                _snwprintf_s(out->dest_name, _countof(out->dest_name), _TRUNCATE,
                           L"%ls (absent)",
                           HubBoundSlotName(first_hw, bound, _countof(bound))
                               ? bound : first_hw);
            }
            // Say AGGREGATE, not the member device it resolved to -
            // "0404 USB" where the user routed "0606 Audio" reads like
            // the route went somewhere else. Only when it is the sole
            // destination: with several, the per-device rows below
            // already name each one and a single label would have to
            // pick a winner.
            //
            // The aggregate's NAME alone, as a box's is its name alone: the
            // panel finds the column by it (Mix, pair) and appends the
            // chosen pair the way it does for a four-channel box.
            if (agg_dest[0] && want->n_hw <= 1) {
                wcsncpy_s(out->dest_name, _countof(out->dest_name),
                          agg_dest, _TRUNCATE);
            }
        } else if (first_vin[0]) {
            out->mixer_active = 1;
            out->dest_kind    = EMUSBK_HUB_DEST_VIRTUAL;
            wcsncpy_s(out->dest_name, _countof(out->dest_name),
                      first_vin, _TRUNCATE);
        }
        // Virtual destination is tracked independently of the hardware
        // one — the bus feeds BOTH sinks when both are routed (the
        // MixerOut ring is published in either pump mode).
        if (first_vin[0]) {
            want->vin_configured = 1;
            out->vin_configured  = 1;
            wcsncpy_s(want->vin_name, _countof(want->vin_name),
                      first_vin, _TRUNCATE);
            // Destination's published rate, for the panel's mismatch
            // warning (a consumer at the wrong rate gets silence from
            // the guard in BridgeFillInputs until it follows the bus).
            out->vin_rate = HubQueryVirtualRate(first_vin);
        }
    }

    // ---- Bus rate (Mixer page): HKCU Mixer\Rate, an explicit user
    // setting. There is NO auto mode: a bus that followed whatever the
    // destination happened to be made wrong-rate recordings easy to
    // miss. Missing / unsupported value falls back to the hardcoded
    // default, and the bus imposes that rate on everything downstream
    // (the pump SET_CURs the device; consumers follow via source-wins
    // enforcement, receiving silence until they do).
    //
    // EXCEPT when a routed sink is on External clock (EmuBusRateFollow, the
    // owner's rules of 2026-09-27): then the bus runs at that sink's S/PDIF
    // rate, the stored setting stays as it is, and a second slaved sink at
    // another rate is taken out of the destinations - it cannot be obeyed
    // too - and named in the status.
    {
        DWORD rate = 0;
        int hz = EMUSBK_HUB_DEFAULT_RATE;
        if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, L"Rate", &rate) && HubValidRate((int)rate)) {
            hz = (int)rate;
        }
        out->bus_rate_stored_hz = hz;

        int ext_hz[HUB_MAX_DESTS] = { 0 };
        int n_sinks = want->n_hw;
        if (n_sinks > HUB_MAX_DESTS) n_sinks = HUB_MAX_DESTS;
        for (int k = 0; k < n_sinks; k++) {
            const int di = want->hw_dev_idx[k];
            if (want->hw_col[k][0]) {
                // A ROUTED AGGREGATE'S MEMBERS are on External because the
                // hub put them there to follow their master; reading their
                // lock as a dictate would pin the bus to whatever rate the
                // master idles at. The aggregate's own rule answers instead
                // - only the master on an OUTSIDE source dictates - once,
                // on the member that plays.
                if (!want->hw_silent[k]) {
                    ext_hz[k] = EmuAggregateExternalRate(want->hw_col[k] + 4, NULL, 0);
                }
                continue;
            }
            if (di >= 0 && di < g_hub_n_devs) {
                ext_hz[k] = HubSteadyExternalHz(EmuFnv1aHashW(g_hub_devs[di].instance_id));
            }
        }
        int from = -1;
        unsigned int conflicts = 0;
        hz = EmuBusRateFollow(hz, ext_hz, n_sinks, &from, &conflicts);
        if (from >= 0) {
            wcsncpy_s(out->bus_rate_from_hw_key, _countof(out->bus_rate_from_hw_key),
                      want->hw_keys[from], _TRUNCATE);
        }
        if (conflicts) {
            // Compact the conflicting sinks out. `from` precedes every one of
            // them, so hw_keys[0] - the key want->hw_key / dev_idx name -
            // always survives.
            int w = 0;
            for (int k = 0; k < want->n_hw; k++) {
                if (k < 32 && (conflicts & (1u << k))) {
                    if (!out->bus_rate_conflict_hw_key[0]) {
                        wcsncpy_s(out->bus_rate_conflict_hw_key,
                                  _countof(out->bus_rate_conflict_hw_key),
                                  want->hw_keys[k], _TRUNCATE);
                    }
                    continue;
                }
                if (w != k) {
                    // EVERY per-sink field moves with its entry (HubDesired).
                    wcsncpy_s(want->hw_keys[w], _countof(want->hw_keys[0]),
                              want->hw_keys[k], _TRUNCATE);
                    want->hw_dev_idx[w] = want->hw_dev_idx[k];
                    want->hw_silent[w]  = want->hw_silent[k];
                    wcsncpy_s(want->hw_col[w], _countof(want->hw_col[0]),
                              want->hw_col[k], _TRUNCATE);
                }
                w++;
            }
            want->n_hw = w;
        }
        if (from >= 0 || conflicts) {
            static int s_last_hz = 0;
            static unsigned int s_last_conflicts = 0;
            if (hz != s_last_hz || conflicts != s_last_conflicts) {
                EMU_DBG_PRINTF("[emusbk_hub] bus rate follows %ls: %d Hz (stored %d)%s%ls\n",
                               out->bus_rate_from_hw_key, hz, out->bus_rate_stored_hz,
                               conflicts ? ", unrouted at another rate: " : "",
                               out->bus_rate_conflict_hw_key);
                s_last_hz = hz;
                s_last_conflicts = conflicts;
            }
        }
        out->bus_rate_hz = hz;
        want->rate       = hz;
    }

    // Cushion overrides, refreshed on the same scan as the rate. An
    // unreadable or out-of-range value means 0 = size it from the period,
    // which is what every install had before the setting existed.
    {
        // The panel's choices only (EmuCushionOverride, the contract's,
        // which the driver and the panel read the setting through too).
        const wchar_t* names[2] = { L"InCushionFrames", L"OutCushionFrames" };
        volatile LONG* dst[2]   = { &g_cushion_in_frames,
                                    &g_cushion_out_frames };
        for (int i = 0; i < 2; i++) {
            DWORD v = 0;
            LONG use = 0;
            if (EmuSettingsGetDword(EMU_SETTINGS_USER, kMixerKey, names[i], &v)) {
                use = (LONG)EmuCushionOverride((unsigned long)v);
            }
            InterlockedExchange(dst[i], use);
        }
    }

    // ---- Capture rows: connected devices whose
    // hw_<hash> routing row feeds at least one virtual input.
    for (int i = 0; i < g_hub_n_devs; i++) {
        wchar_t row[32];
        _snwprintf_s(row, _countof(row), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                   EmuFnv1aHashW(g_hub_devs[i].instance_id));
        wchar_t key[200];
        _snwprintf_s(key, _countof(key), _TRUNCATE, kRoutingKeyFmt, row);
        EmuSettingsKey h;
        if (!EmuSettingsOpen(EMU_SETTINGS_USER, key, &h)) continue;
        int routed = 0;
        for (unsigned idx = 0; !routed; idx++) {
            wchar_t vname[80];
            int is_dword = 0; DWORD data = 0;
            if (!EmuSettingsEnumValue(&h, idx, vname, _countof(vname), &is_dword, &data)) break;
            if (is_dword && data == 1 &&
                wcsncmp(vname, L"vin_", 4) == 0) {
                routed = 1;
            }
        }
        EmuSettingsClose(&h);
        if (routed) out->n_capture_routes++;
    }

    HubScanMesh(out);
}

// The mix a routed box plays: its routing COLUMN's Mix - a routed
// aggregate's ("agg_<name>") for its members, else the box's own hw_
// key's. The one rule the wire (stage_mix), the consumers and the silence
// release all read.
static int HubBoxMixFor(const HubDesired* want, const wchar_t* hw_key) {
    const wchar_t* col = hw_key;
    for (int k = 0; k < want->n_hw && k < HUB_MAX_DESTS; k++) {
        if (wcscmp(want->hw_keys[k], hw_key) == 0) {
            if (want->hw_col[k][0]) col = want->hw_col[k];
            break;
        }
    }
    return HubSinkMixFor(col);
}

// Has mix m carried signal within HUB_SILENCE_RELEASE_MS, and not been
// released since? See g_silence_released.
static int HubMixAudible(int m) {
    if (m < 0 || m >= EMUSBK_MIX_COUNT) m = 0;
    return !InterlockedCompareExchange(&g_silence_released[m], 0, 0) &&
           (EmuTickMs() - g_last_signal_ms[m]) <= HUB_SILENCE_RELEASE_MS;
}

// =====================================================================
// Pump lifecycle — supervisor-thread only. Diffs the running pump
// against the desired config, rebuilds on mismatch, retries failures
// with a 4-tick (~2 s) backoff.
// =====================================================================
static void HubManagePumpRun(const HubDesired* want, EmusbkHubStatus* st,
                             int* dest_fault) {
    st->pump_state = EMUSBK_HUB_PUMP_IDLE;

    // Device-hold policy: claim the hardware only while something is
    // actually feeding the mixer. A routed-but-silent mixer used to sit
    // on the device forever, so a direct-ASIO app (an ASIO host on the 0204)
    // could never open it even though not a byte was flowing. The
    // linger keeps the engine through short gaps (track changes,
    // transport stops) so we don't thrash SET_INTERFACE on the device.
    if (want->members_streaming > 0) {
        g_pump_idle_linger = HUB_IDLE_LINGER_TICKS;
    } else if (g_pump_idle_linger > 0) {
        g_pump_idle_linger--;
    }
    // "Feeding" has two levels: a member's stream is RUNNING, and that
    // stream is actually carrying audio. Most DAWs never stop their
    // stream, so the second test is what really frees the device.
    int feeding = (want->members_streaming > 0 || g_pump_idle_linger > 0);

    // EACH BOX BY ITS OWN MIX (owner, 2026-12-09: "on no signal the box
    // must not be held"). The signal test used to be one for the whole
    // bus - any of the four mixes audible held EVERY routed box - so with
    // two boxes on different mixes, the one whose mix was silent stayed
    // held as long as the other played, and a mix that went nowhere (a
    // meter, the recorder) held them all. Now a box is held only while
    // the mix IT plays (HubBoxMixFor, the rule the wire and the consumers
    // read) has carried signal within HUB_SILENCE_RELEASE_MS. need_device
    // is "some box is held": it still picks the bus mode below.
    //
    // Latch the release AS IT IS DECIDED, so the rebuild it causes
    // cannot immediately argue its way back in. Only the audio path
    // clears it, and only on real signal in that mix.
    int box_need[HUB_MAX_DESTS] = {0};
    int need_device = want->hold_device;
    if (want->n_hw >= 2) {
        for (int k = 0; k < want->n_hw && k < HUB_MAX_DESTS; k++) {
            const int m = HubBoxMixFor(want, want->hw_keys[k]);
            box_need[k] = want->hold_device || (feeding && HubMixAudible(m));
            if (!box_need[k] && feeding) {
                InterlockedExchange(&g_silence_released[m], 1);
            }
            if (box_need[k]) need_device = 1;
        }
    } else if (want->hw_configured) {
        const int m = HubBoxMixFor(want, want->hw_key);
        need_device = want->hold_device || (feeding && HubMixAudible(m));
        if (!need_device && feeding) {
            InterlockedExchange(&g_silence_released[m], 1);
        }
    }

    // Which mode should the bus run in? A connected hardware
    // destination paces with its engine; otherwise the QPC pacer runs
    // whenever there is a virtual sink OR a live member — the latter
    // matters because the pacer is what keeps measuring the bus while
    // the device is released, so signal returning is noticed at once.
    //
    // MULTI-DESTINATION: with two or more connected destinations no
    // device may pace, because they share no clock — whichever paced
    // would force the others to chase it, and the plan's "no master
    // device" rule exists so the outputs do not differ in latency.
    // The bus runs on the pacer and each device becomes an independent
    // consumer (HubDest) with its own cushion and SRC.
    const int multi = (want->n_hw >= 2);

    int desired_mode = -1;
    if (multi) {
        desired_mode = (need_device || want->vin_configured || feeding)
                           ? HUB_PUMP_MODE_PACER : -1;
    } else if (want->hw_configured && want->dev_idx >= 0 && need_device) {
        desired_mode = HUB_PUMP_MODE_ENGINE;
    } else if (want->vin_configured || feeding) {
        desired_mode = HUB_PUMP_MODE_PACER;
    }

    // LEAVING multi-destination: retire the consumers BEFORE anything
    // touches the pump.
    //
    // Each consumer holds its device's iso pipe. Dropping from two
    // destinations to one flips the bus to ENGINE mode, and
    // HubPumpCreate then tries to open the surviving device — which its
    // own consumer, further down this function, has not released yet.
    // The open failed with ERROR_SHARING_VIOLATION against ourselves,
    // took the 4-tick backoff, and only recovered on the retry two
    // seconds later. Visible as the remaining device going silent and
    // its matrix cell losing the owned tint until it came back.
    if (!multi) HubDestsDestroyAll();

    if (desired_mode < 0) {
        HubDestsDestroyAll();      // consumers cannot outlive the bus
        HubPumpDestroy();
        g_pump_backoff = 0;
        if (want->hw_configured) {
            st->pump_state = (want->dev_idx < 0)
                                 ? (want->hw_key_held ? EMUSBK_HUB_PUMP_DEV_HELD
                                                      : EMUSBK_HUB_PUMP_DEV_ABSENT)
                                 : EMUSBK_HUB_PUMP_DEV_RELEASED;
        }
        return;
    }

    // THE CHOSEN PAIR IS A LIVE SETTING, not a build parameter.
    //
    // It was read once, at engine open, so moving the selector did
    // nothing at all until something else happened to rebuild the pump -
    // and whatever the registry happened to say at open time stuck.
    //
    // Refreshed here, on the supervisor tick, and read by the audio
    // thread as a plain int: the same treatment the cushion overrides
    // get, and for the same reason - a registry read per period would be
    // absurd, and a rebuild per click is a device stop/start for a value
    // that changes nothing about how the stream is built.
    // At any opened width: a 3/4 on a stereo stream is silence, decided by
    // the packer (HubSinkPairForKey, EmuSinkPairByteOffset).
    if (g_pump) {
        g_pump->out_pair = HubSinkPairForKey(g_pump->hw_key);
        HubPairSilentSay(g_pump->hw_key, g_pump->out_ch, g_pump->out_pair,
                         g_pump->rate, &g_pump->pair_silent);
        // A live setting, as the pair: the packet callback fades to it.
        // Unopened (pacer mode, no box of its own) it is a no-op.
        InterlockedExchange(&g_pump->delay.want,
                            EmuDelayFrames(&g_pump->delay, HubOutputDelayUs(g_pump->hw_key),
                                           g_pump->rate));
    }

    if (g_pump) {
        if (g_pump->died) {
            EMU_DBG("[emusbk_hub] pump died (device lost / engine error)\n");
            HubPumpDestroy();
            // A device that VANISHED is not a race with ourselves -
            // there is nothing to retry quickly for, so this one keeps
            // the full wait.
            g_pump_fails      = 2;
            g_pump_backoff    = 4;
            g_pump_fail_state = EMUSBK_HUB_PUMP_DEV_LOST;
        } else if (g_pump->mode != desired_mode ||
                   (desired_mode == HUB_PUMP_MODE_ENGINE &&
                    wcscmp(g_pump->hw_key, want->hw_key) != 0) ||
                   (desired_mode == HUB_PUMP_MODE_PACER &&
                    _wcsicmp(g_pump->vin_name, want->vin_name) != 0) ||
                   g_pump->rate != want->rate) {
            // Destination / mode / RATE changed — these define how the
            // bus itself is built, so it has to be rebuilt.
            HubPumpDestroy();
        } else if (desired_mode == HUB_PUMP_MODE_ENGINE &&
                   (g_pump->play_1ms != HubPlaybackPrefer1ms(g_pump->hw_key, g_pump->rate) ||
                    g_pump->urbs != HubEngineUrbs(g_pump->hw_key))) {
            // The box went into or out of DUPLEX (a capture row on the
            // pump's own device ticked or unticked) and the contract's
            // rule wants the other playback alt form for it - or its page
            // moved the poll or the URB depth. Both are the engine's, so
            // this is a rebuild - one gap, as the box's own Apply has.
            EMU_DBG_PRINTF("[emusbk_hub] pump %ls: engine settings moved (%s, %d URBs), "
                           "rebuilding\n", g_pump->hw_key,
                           g_pump->play_1ms ? "1 ms" : "0.5 ms", g_pump->urbs);
            HubPumpDestroy();
        } else if (g_pump->members_sig != want->members_sig) {
            // MEMBERSHIP alone. Deliberately NOT a rebuild: tearing the
            // pump down closes the engine, the device claim, the ring
            // and the worker, so one source joining or leaving stopped
            // and restarted the device. That gap is the click users
            // heard, and it is far larger than the sample-level step a
            // fade addresses. Members that stayed keep their cursor,
            // resampler and ramp; only the joiner or leaver moves.
            HubPumpRefreshMembers(g_pump);
            g_pump->members_sig = want->members_sig;
        }
        if (g_pump) HubPumpRenewRemade(g_pump);
        if (g_pump) HubPumpSweepRetired(g_pump);
    }

    if (!g_pump) {
        if (g_pump_backoff > 0) {
            g_pump_backoff--;
            st->pump_state = g_pump_fail_state;
            // No bus ⇒ nothing writes the MixerOut ring. Leaving the
            // consumers up would hold their devices open while feeding
            // them silence, which reads to the user as "the hub has my
            // 0404 and I hear nothing".
            HubDestsDestroyAll();
            return;
        }
        if (HubPumpCreate(want, desired_mode)) {
            g_pump_fails = 0;          // it opened; the streak is over
        } else {
            // Distinguish "someone else owns it" from any other open
            // failure. The kernel claim is per interface and reports
            // ERROR_SHARING_VIOLATION; the engine records it (see
            // EngineLastOpenError). Without this the mix silently never
            // reaches the hardware and the UI could only guess why.
            int oe = EngineLastOpenError();
            int state = (oe == ERROR_SHARING_VIOLATION)
                            ? EMUSBK_HUB_PUMP_DEV_BUSY
                            : EMUSBK_HUB_PUMP_OPEN_FAILED;
            // One free retry on the next tick, then back off. `died`
            // above sets g_pump_fails itself, so a lost device never
            // gets the fast path.
            g_pump_backoff    = (g_pump_fails == 0) ? 0 : 4;
            g_pump_fails++;
            g_pump_fail_state = state;
            st->pump_state    = state;
            HubDestsDestroyAll();      // as above: no bus, no consumers
            return;
        }
    }

    // Every path above that leaves without a pump has returned; this is
    // the guard the analyser cannot derive from that (C6011).
    if (!g_pump) return;

    st->pump_running = 1;
    st->pump_state   = EMUSBK_HUB_PUMP_RUNNING;
    if (g_pump->engine) {
        EmusbkEngineStats pes;
        EngineGetStats(g_pump->engine, &pes);
        st->pump_urb_errors = pes.data_urbs_errored;
    }
    st->bus_rate_hz  = g_pump->rate;    // what the bus actually runs at
    st->underruns    = g_pump->underruns;
    // The bus can be running for a VIRTUAL destination while the routed
    // hardware is missing (unplugged, or a stale port-specific hw_ key).
    // Say so — otherwise "hub running" reads as success while the
    // speakers stay silent, which is exactly how this went unnoticed.
    if (want->hw_configured && g_pump->mode != HUB_PUMP_MODE_ENGINE) {
        st->pump_state = (want->dev_idx < 0)
                             ? (want->hw_key_held ? EMUSBK_HUB_PUMP_DEV_HELD
                                                  : EMUSBK_HUB_PUMP_DEV_ABSENT)
                             : EMUSBK_HUB_PUMP_DEV_RELEASED;
    }

    // ---- which mix the single device hears --------------------------
    //
    // Engine mode only. Unlike a multi-destination consumer this needs
    // no rebuild: the pump fills the same stage buffer whichever
    // accumulator it reads, there is no ring to re-map and no cushion
    // wound around one. So a mix change here is heard within a period.
    if (g_pump) {
        // Under the routing COLUMN: a routed aggregate whose other members
        // are not connected runs on its one box here, and its Mix is the
        // aggregate's ("agg_<name>"), not that box's own key's.
        const int sm = (g_pump->mode == HUB_PUMP_MODE_ENGINE)
                           ? HubBoxMixFor(want, g_pump->hw_key) : 0;
        if (sm != (int)g_pump->stage_mix) {
            EMU_DBG_PRINTF("[emusbk_hub] wire mix %d -> %d\n",
                           (int)g_pump->stage_mix, sm);
            InterlockedExchange(&g_pump->stage_mix, (LONG)sm);
        }
    }

    // ---- multi-destination consumers -------------------------------
    // Only in multi mode, and only once the bus is actually running:
    // a consumer opens the MixerOut ring, which the pump publishes.
    HubClockRetryPrune(want);     // timers of boxes no longer routed
    if (!multi || !need_device) {
        HubDestsDestroyAll();
    } else {
        // Retire consumers that died, changed rate, or are no longer
        // routed. Matching is by hw_key, so a device unplugged and
        // replugged into another port retires cleanly.
        for (int i = 0; i < HUB_MAX_DESTS; i++) {
            HubDest* d = g_dests[i];
            if (!d) continue;
            int still = 0, sk = -1;
            for (int k = 0; k < want->n_hw; k++)
                if (wcscmp(d->hw_key, want->hw_keys[k]) == 0) { still = 1; sk = k; break; }
            // A MIX CHANGE retires the consumer the same way a rate
            // change does. It has to: the ring is a different mapping,
            // and the cushion and drift servo are both wound around the
            // one it snapped to. Swapping the pointer under a running
            // servo would keep every counter and apply them to a
            // producer whose cursor has no relationship to them. Read
            // under the routing COLUMN (HubDest.col_key), which for a
            // routed aggregate's member is the aggregate's - and a box
            // that moved between that and being its own column rebuilds.
            const wchar_t* want_col = (sk >= 0) ? want->hw_col[sk] : L"";
            const int want_mix = HubSinkMixFor(want_col[0] ? want_col : d->hw_key);
            // The alt form follows duplex on the device and its poll
            // setting, and the URB depth its page, as the pump's do.
            const int want_1ms = still ? HubPlaybackPrefer1ms(d->hw_key, want->rate) : d->play_1ms;
            const int want_urbs = still ? HubEngineUrbs(d->hw_key) : d->urbs;
            // Its mix silent (box_need, above): released, while a box on
            // a mix that plays keeps going. The start loop below leaves it
            // down, and its row reads "released".
            if (still && sk < HUB_MAX_DESTS && !box_need[sk]) {
                EMU_DBG_PRINTF("[emusbk_hub] dest %ls: mix %d silent, released\n",
                               d->hw_key, want_mix);
                HubDestDestroy(i);
                continue;
            }
            if (!still || d->died || d->rate != want->rate ||
                d->mix != want_mix || d->play_1ms != want_1ms ||
                d->urbs != want_urbs ||
                wcscmp(d->col_key, want_col) != 0) {
                if (d->died) EMU_DBG("[emusbk_hub] dest died; rebuilding\n");
                // A CLOCK-ONLY member that died waits on its timer before
                // the rebuild below takes it again.
                if (d->died && still && want->hw_silent[sk]) {
                    EmuClockRetry* r = HubClockRetryFor(d->hw_key, 1);
                    if (r) {
                        EmuClockRetryFailed(r, EmuTickMs());
                        EMU_DBG_PRINTF("[emusbk_hub] clock member %ls died; "
                                       "again in %u ms\n", d->hw_key, r->wait_ms);
                    }
                }
                if (still && !d->died && d->rate == want->rate) {
                    EMU_DBG_PRINTF("[emusbk_hub] dest %ls: mix %d -> %d, "
                                   "%s -> %s, %d -> %d URBs, rebuilding\n",
                                   d->hw_key, d->mix, want_mix,
                                   d->play_1ms ? "1 ms" : "0.5 ms",
                                   want_1ms ? "1 ms" : "0.5 ms",
                                   d->urbs, want_urbs);
                }
                HubDestDestroy(i);
            }
        }
        // Start the ones that are missing. A failure here is left for
        // the next tick rather than backed off individually — the pump's
        // own backoff already paces device-open retries, and one wedged
        // device must not stall the others. The exception is a routed
        // aggregate's clock-only member, which waits on its own timer
        // (g_clk_retry) - and that skips only itself, never the others.
        int running = 0;
        (void)running;
        for (int k = 0; k < want->n_hw && k < HUB_MAX_DESTS; k++) {
            int have = 0;
            for (int i = 0; i < HUB_MAX_DESTS; i++)
                if (g_dests[i] && wcscmp(g_dests[i]->hw_key, want->hw_keys[k]) == 0) {
                    // A routed aggregate's pair moved: which member plays
                    // and which keeps the clock swaps HERE, live - every
                    // member keeps running, so the switch costs no reopen.
                    InterlockedExchange(&g_dests[i]->silent,
                                        want->hw_silent[k] ? 1 : 0);
                    have = 1; break;
                }
            // Released for silence in its own mix: not started, no fault.
            if (!have && !box_need[k]) continue;
            if (!have) {
                // RECORD WHY it did not start. The retry is still the
                // next tick's job, but "another app owns it" and "it is
                // not plugged in" are different answers and the pane
                // could give neither: every failed device simply read
                // `routed, idle`.
                if (want->hw_dev_idx[k] < 0) {
                    dest_fault[k] = EMUSBK_HUB_PUMP_DEV_ABSENT;
                    continue;
                }
                // A clock-only member still waiting out a failure
                // (g_clk_retry). Only a CLOCK member waits: the one that
                // plays is the audio, and is taken again at once.
                EmuClockRetry* cr = want->hw_silent[k]
                                        ? HubClockRetryFor(want->hw_keys[k], 0) : NULL;
                if (cr && !EmuClockRetryDue(cr, EmuTickMs())) continue;
                for (int i = 0; i < HUB_MAX_DESTS; i++) {
                    if (g_dests[i]) continue;
                    if (!HubDestCreate(i, want->hw_keys[k],
                                       want->hw_dev_idx[k], want->rate,
                                       want->hw_col[k], want->hw_silent[k])) {
                        dest_fault[k] =
                            (EngineLastOpenError() == ERROR_SHARING_VIOLATION)
                                ? EMUSBK_HUB_PUMP_DEV_BUSY
                                : EMUSBK_HUB_PUMP_OPEN_FAILED;
                        // BUSY is not a fault (EmuClockRetryBusy): taken
                        // again on the next tick, as before.
                        if (want->hw_silent[k]) {
                            EmuClockRetry* r = HubClockRetryFor(want->hw_keys[k], 1);
                            if (r && dest_fault[k] == EMUSBK_HUB_PUMP_DEV_BUSY) {
                                EmuClockRetryBusy(r, EmuTickMs());
                            } else if (r) {
                                EmuClockRetryFailed(r, EmuTickMs());
                            }
                        }
                    } else if (want->hw_silent[k]) {
                        EmuClockRetry* r = HubClockRetryFor(want->hw_keys[k], 1);
                        if (r) EmuClockRetryOpened(r, EmuTickMs());
                    }
                    break;
                }
            }
        }
        // Servo every live consumer toward the bus. Order does not
        // matter — each device is corrected against the bus clock, not
        // against the other devices, which is what keeps their latencies
        // equal instead of chasing one another.
        int max_ppm = 0, max_app = 0, clamped = 0, settled = 0, saturated = 0;
        int minb = -1, target = 0;
        unsigned int urun = 0, uerr = 0;

        // Walk the destinations in a STABLE order, not slot order.
        //
        // g_dests[] slots are assigned first-free at creation, so a
        // consumer destroyed and rebuilt (rate change, device re-open,
        // hub restart) reappears in whatever slot happened to be vacant.
        // Reporting in slot order made the status rows — and the
        // Destination name list — silently swap places under the user,
        // which is exactly what a live display must not do: you cannot
        // compare a row against what it read a moment ago if it moved.
        // Sort by displayed name, tie-broken on the unique hw_ key so
        // two identical models still order deterministically.
        HubDest* list[HUB_MAX_DESTS];
        int n_list = 0;
        for (int i = 0; i < HUB_MAX_DESTS; i++) {
            if (g_dests[i]) list[n_list++] = g_dests[i];
        }
        for (int i = 1; i < n_list; i++) {          // insertion sort, n <= 4
            HubDest* key = list[i];
            int j = i - 1;
            while (j >= 0) {
                int c = _wcsicmp(list[j]->name, key->name);
                if (c == 0) c = _wcsicmp(list[j]->hw_key, key->hw_key);
                if (c <= 0) break;
                list[j + 1] = list[j];
                j--;
            }
            list[j + 1] = key;
        }

        // Same 30 s cadence as the input trace, so one dbgcap log shows
        // BOTH directions against a common clock and they can be read
        // side by side. Its own counter because this loop runs in a
        // different function from the supervisor's tick.
        static unsigned dest_trace_tick = 0;
        const int dest_trace = ((dest_trace_tick++ % 60) == 0);

        for (int i = 0; i < n_list; i++) {
            HubDest* d = list[i];
            d->out_pair = HubSinkPairForKey(d->hw_key);    // see the pump's, above
            HubPairSilentSay(d->hw_key, d->out_ch, d->out_pair, d->rate, &d->pair_silent);
            // A LIVE SETTING: the fill fades to a new delay by itself.
            InterlockedExchange(&d->delay.want,
                                EmuDelayFrames(&d->delay, HubOutputDelayUs(d->hw_key), d->rate));
            HubDestServo(d);
            if (dest_trace) {
                EMU_DBG_PRINTF("[emusbk_hub] servo OUT %ls: avail=%d "
                               "target=%d ppm=%+d underruns=%u%s%s\n",
                               d->hw_key, d->ring_avail, d->ring_cushion,
                               d->drift_ppm, d->underruns,
                               d->servo_saturated ? " AT-RAIL" : "",
                               d->servo_clamped ? " CLAMPED" : "");
            }
            running++;
            urun += d->underruns;
            unsigned int dev_uerr = 0;
            if (d->engine) {
                // data_urbs_errored IS live (incremented in the run
                // loop), unlike freqm which only publishes at exit.
                EmusbkEngineStats es;
                EngineGetStats(d->engine, &es);
                dev_uerr = es.data_urbs_errored;
                uerr += dev_uerr;
            }
            const int a = d->ff_ppm < 0 ? -d->ff_ppm : d->ff_ppm;
            if (a > max_ppm) max_ppm = a;
            // The correction in force — what the servo is really doing,
            // as opposed to the raw feedback above which it ignores.
            const int ap = d->drift_ppm < 0 ? -d->drift_ppm : d->drift_ppm;
            if (ap > max_app) max_app = ap;
            if (d->servo_clamped)   clamped = 1;
            if (d->servo_saturated) saturated = 1;
            if (d->servo_settled)   settled++;
            // Report the SMOOTHED backlog — the quantity the servo
            // actually controls. The raw sample only ever lands on a
            // multiple of the period, so displaying it against a target
            // in between looks like a permanent shortfall when the loop
            // is in fact sitting exactly on target.
            const int avg = (int)(d->avail_ema + 0.5);
            if (minb < 0 || avg < minb) minb = avg;
            // Report the target the servo actually aims at, so the panel
            // shows a number the backlog can sit on rather than one it
            // permanently falls short of.
            const int t = d->ring_cushion;      // matches HubDestServo
            if (t > target) target = t;

            // Per-destination row. The aggregates cannot tell "one device
            // is off" from "all of them are" — dest_min_backlog is a
            // minimum, so a single outlier and a uniform offset look
            // identical. Attribution needs the individual rows.
            if (g_rows.n < (int)(sizeof(g_rows.info) /
                                        sizeof(g_rows.info[0]))) {
                const int k = g_rows.n++;
                const int silent = InterlockedCompareExchange(&d->silent, 0, 0) ? 1 : 0;
                HubTagRow(k, d->col_key, !silent);
                wcsncpy_s(g_rows.info[k].name,
                          sizeof(g_rows.info[k].name) / sizeof(wchar_t),
                          HubTagIsAgg(k) ? d->col_key + 4
                                         : (d->name[0] ? d->name : d->hw_key),
                          _TRUNCATE);
                g_rows.info[k].backlog     = (int)(d->avail_ema + 0.5);
                g_rows.info[k].target      = t;
                g_rows.info[k].applied_ppm = d->drift_ppm;
                g_rows.info[k].saturated   = d->servo_saturated;
                g_rows.info[k].underruns   = d->underruns;
                g_rows.info[k].urb_errors  = dev_uerr;
                g_rows.state[k]            = EMUSBK_HUB_PUMP_RUNNING;
            }

            // An aggregate's member by the aggregate's name, once.
            {
                const int agg = wcsncmp(d->col_key, L"agg_", 4) == 0;
                HubDestNamesAdd(st, agg ? d->col_key + 4 : d->name, agg);
            }
            if (d->hw_key[0]) {
                if (st->dest_all_keys[0]) {
                    wcsncat_s(st->dest_all_keys, _countof(st->dest_all_keys),
                              L",", _TRUNCATE);
                }
                wcsncat_s(st->dest_all_keys, _countof(st->dest_all_keys),
                          d->hw_key, _TRUNCATE);
            }
        }
        st->n_dests             = want->n_hw;
        st->n_dests_running     = running;
        st->dest_max_drift_ppm   = max_ppm;
        st->dest_max_applied_ppm = max_app;
        st->dest_min_backlog    = minb < 0 ? 0 : minb;
        st->dest_backlog_target = target;
        st->dest_fb_valid       = settled;
        st->dest_underruns      = urun;
        st->dest_urb_errors     = uerr;
        // Tracking (rate is being corrected) and converged (the trim has
        // come off its rail) are DIFFERENT questions. Filling the
        // cushion from empty pins the trim for minutes at every start,
        // and reporting that as locked would hide a servo that is stuck
        // there permanently — which looks identical from outside.
        st->dest_sync_locked    = (!clamped && settled == running && running > 0);
        st->dest_sync_converged = (st->dest_sync_locked && !saturated);
        // In multi mode the pacer IS the correct state, so the
        // "hardware released" note above would be actively misleading.
        st->pump_state = running > 0 ? EMUSBK_HUB_PUMP_RUNNING
                                     : EMUSBK_HUB_PUMP_OPEN_FAILED;
    }

}

// ---- ROUTED BUT NOT RUNNING ----------------------------------------
//
// ITS OWN FUNCTION, called on EVERY exit of HubManagePumpRun - see
// HubManagePump. It used to be the tail of that function, below four
// early returns: nothing to run (`desired_mode < 0`), a backoff, a
// failed open, and no pump. So with two boxes ticked and nothing
// playing the whole report was skipped, the panel fell back to
// dest_name - the singular "first hardware found" - and showed one sink
// where two were routed. Ticking a virtual sink as well started the bus
// on the pacer, the function ran to the end, and the second box
// appeared; unticking it made the box vanish again.
static void HubReportRoutedDests(const HubDesired* want, EmusbkHubStatus* st,
                                 const int* dest_fault) {
    // OUTSIDE the pump's branch on purpose. That branch only runs when
    // multi-destination is live (`multi && need_device`); with nothing
    // playing the other arm destroys the consumers, so anything written
    // in there describes a state that by definition is not this one.
    // Both n_dests and the per-destination rows used to live there, so
    // an idle rig reported neither - and the panel fell back to
    // dest_name, the singular "hardware wins, first found" pick, and
    // showed ONE device where three were routed.
    //
    // A sink is a sink because it is ROUTED, not because it started.
    //
    // THE PUMP IS A DESTINATION TOO. With a single device there is no
    // HubDest consumer at all - the pump's own engine drives the box -
    // so "no consumers" does not mean "nothing is running", and the one
    // routed device fell straight through to the idle rows below. A
    // playing rig then reported `1 sink, 0 streaming` and drew its
    // device as `routed, idle` with every column dashed, because the
    // panel prefers these rows over what the pump itself knows. Skip
    // the device the pump is streaming and let that row come from the
    // pump's state, which has the engine's real counters.
    //
    // FILLS THE GAPS, rather than running only when nothing is live.
    // Gated on `n_live == 0` it did nothing at all once ONE consumer had
    // started, so in a two-box rig where one device was unplugged or
    // held by another app the working one got a row and the broken one
    // simply VANISHED from the list - the pane showed one sink where two
    // were routed, which is the opposite of what a fault display is for.
    int n_live = 0;
    for (int i = 0; i < HUB_MAX_DESTS; i++) if (g_dests[i]) n_live++;
    const wchar_t* pump_key =
        (g_pump && g_pump->mode == HUB_PUMP_MODE_ENGINE && g_pump->hw_key[0])
            ? g_pump->hw_key : NULL;
    {
        st->n_dests = want->n_hw;
        // Only when the branch above did not already count them.
        if (n_live == 0) st->n_dests_running = 0;
        for (int k = 0; k < want->n_hw; k++) {
            // Already reported, with real numbers, by the live-consumer
            // loop above - including its name and key.
            int live_row = 0;
            for (int i = 0; i < HUB_MAX_DESTS; i++) {
                if (g_dests[i] &&
                    wcscmp(g_dests[i]->hw_key, want->hw_keys[k]) == 0) {
                    live_row = 1;
                    break;
                }
            }
            if (live_row) continue;
            // Resolve the display name FIRST, for both paths. The name
            // and key lists say what the hub HOLDS, and the pump's
            // device belongs in them whether or not it gets a row here:
            // the matrix tint and the ASIO driver's "in use by the hub"
            // test are both a search of dest_all_keys, so dropping the
            // key would free the cell of a device that is streaming.
            // An aggregate's member by the AGGREGATE's name: its rows fold
            // into one (HubFoldAggRows).
            wchar_t nm[40];
            const int di = HubFindDeviceByHwKey(want->hw_keys[k]);
            nm[0] = L'\0';
            if (wcsncmp(want->hw_col[k], L"agg_", 4) == 0) {
                wcsncpy_s(nm, _countof(nm), want->hw_col[k] + 4, _TRUNCATE);
            } else if (di >= 0) {
                wcsncpy_s(nm, _countof(nm), g_hub_dev_name[di], _TRUNCATE);
            }
            // A device that is routed but NOT CONNECTED keeps its row.
            // The matrix keeps the cell, so the pane must keep the line,
            // or powering a box off would look like the route was lost.
            // Its key is the honest name when there is nothing to
            // resolve it against.
            if (!nm[0]) {
                wcsncpy_s(nm, _countof(nm), want->hw_keys[k], _TRUNCATE);
            }

            // The pump's own device is STREAMING. It gets no synthetic
            // idle row: the panel prefers these rows over the pump's own
            // state, so one here would overrule the truth and report a
            // playing device as `routed, idle`.
            if (pump_key && wcscmp(want->hw_keys[k], pump_key) == 0) {
                st->n_dests_running++;
            } else if (g_rows.n < (int)(sizeof(g_rows.info) /
                                               sizeof(g_rows.info[0]))) {
                const int r = g_rows.n++;
                wcsncpy_s(g_rows.info[r].name,
                          sizeof(g_rows.info[r].name) / sizeof(wchar_t),
                          nm, _TRUNCATE);
                // target = -1 is the "not applicable" marker every
                // consumer of these rows already understands - it is
                // what the single-device idle row passes, and
                // StatusFmtPhys dashes the column on it. Using it avoids
                // growing the row struct, which sits inside a fixed
                // array and would move every field after it.
                g_rows.info[r].backlog     = 0;
                g_rows.info[r].target      = -1;
                g_rows.info[r].applied_ppm = 0;
                g_rows.info[r].saturated   = 0;
                g_rows.info[r].underruns   = 0;
                g_rows.info[r].urb_errors  = 0;
                HubTagRow(r, want->hw_col[k], !want->hw_silent[k]);
                // WHY it is not running. A device that is unplugged, one
                // another application has taken, and one the hub has
                // simply released are three different answers, and this
                // row reported all three as `routed, idle`.
                int state = dest_fault[k];
                // ONE destination: the bus-wide pump state IS this
                // device's, and it is the only place a failed open is
                // recorded - dest_fault is filled by the multi-destination
                // consumers alone. Without this a box another app had
                // taken read as released.
                if (!state && want->n_hw < 2 &&
                    st->pump_state != EMUSBK_HUB_PUMP_IDLE &&
                    st->pump_state != EMUSBK_HUB_PUMP_RUNNING) {
                    state = st->pump_state;
                }
                if (!state) {
                    state = (di < 0) ? EMUSBK_HUB_PUMP_DEV_ABSENT
                                     : EMUSBK_HUB_PUMP_DEV_RELEASED;
                }
                g_rows.state[r] = state;
            }

            HubDestNamesAdd(st, nm, wcsncmp(want->hw_col[k], L"agg_", 4) == 0);
            if (st->dest_all_keys[0]) {
                wcsncat_s(st->dest_all_keys, _countof(st->dest_all_keys),
                          L",", _TRUNCATE);
            }
            wcsncat_s(st->dest_all_keys, _countof(st->dest_all_keys),
                      want->hw_keys[k], _TRUNCATE);
        }
        // UNPLUGGED, and still routed. want->hw_keys[] holds connected
        // devices only, so a routed box that was switched off simply
        // vanished from the list while its cell stayed ticked. A row, and
        // nothing more: not counted in n_dests (it does not make the bus
        // multi-destination) and not in dest_all_names / dest_all_keys
        // (those say what the hub holds).
        for (int k = 0; k < want->n_hw_absent; k++) {
            if (g_rows.n >= (int)(sizeof(g_rows.info) /
                                         sizeof(g_rows.info[0]))) {
                break;
            }
            const int r = g_rows.n++;
            const int agg = wcsncmp(want->hw_absent_cols[k], L"agg_", 4) == 0;
            HubTagRow(r, want->hw_absent_cols[k], 1);   // only the chosen member is listed absent
            wcsncpy_s(g_rows.info[r].name,
                      sizeof(g_rows.info[r].name) / sizeof(wchar_t),
                      agg ? want->hw_absent_cols[k] + 4 : want->hw_absent_names[k],
                      _TRUNCATE);
            g_rows.info[r].backlog     = 0;
            g_rows.info[r].target      = -1;   // routed, not running
            g_rows.info[r].applied_ppm = 0;
            g_rows.info[r].saturated   = 0;
            g_rows.info[r].underruns   = 0;
            g_rows.info[r].urb_errors  = 0;
            g_rows.state[r]            = EMUSBK_HUB_PUMP_DEV_ABSENT;
        }
        // HELD by a host on its own entry (rule A): the same kind of row
        // as an absent box - routed, not running, not counted - but the
        // box is there and nothing is wrong; DEV_HELD says so.
        for (int k = 0; k < want->n_hw_held; k++) {
            if (g_rows.n >= (int)(sizeof(g_rows.info) /
                                         sizeof(g_rows.info[0]))) {
                break;
            }
            const int di = want->hw_held_dev_idx[k];
            const int r = g_rows.n++;
            const int agg = wcsncmp(want->hw_held_cols[k], L"agg_", 4) == 0;
            HubTagRow(r, want->hw_held_cols[k], 1);
            wcsncpy_s(g_rows.info[r].name,
                      sizeof(g_rows.info[r].name) / sizeof(wchar_t),
                      agg ? want->hw_held_cols[k] + 4
                          : (di >= 0 && di < g_hub_n_devs) ? g_hub_dev_name[di]
                                                           : want->hw_held_keys[k],
                      _TRUNCATE);
            g_rows.info[r].backlog     = 0;
            g_rows.info[r].target      = -1;   // routed, not running
            g_rows.info[r].applied_ppm = 0;
            g_rows.info[r].saturated   = 0;
            g_rows.info[r].underruns   = 0;
            g_rows.info[r].urb_errors  = 0;
            g_rows.state[r]            = EMUSBK_HUB_PUMP_DEV_HELD;
        }
    }
}

// The pump lifecycle, then the destination report - UNCONDITIONALLY.
// HubManagePumpRun leaves through several early returns and the report
// must describe every one of those states, not only the one where the
// bus is up; see HubReportRoutedDests.
static void HubManagePump(const HubDesired* want, EmusbkHubStatus* st) {
    g_rows.n = 0;                       // this pass's rows (HubFoldAggRows)
    // WHY a routed destination has no consumer, when it has none.
    // EMUSBK_HUB_PUMP_* per entry of want->hw_keys[], 0 = nothing to
    // report. pump_state is bus-wide, so without this a device another
    // app had taken looked exactly like one the hub had released.
    int dest_fault[HUB_MAX_DESTS];
    for (int i = 0; i < HUB_MAX_DESTS; i++) dest_fault[i] = 0;
    HubManagePumpRun(want, st, dest_fault);
    HubReportRoutedDests(want, st, dest_fault);
    HubFoldAggRows(st);
}

// =====================================================================
// Supervisor thread — scan every 500 ms, manage the pump and the
// capture engines, publish the status snapshot.
// =====================================================================
EMU_THREAD_PROC(HubSupervisorProc) {
    (void)arg;
    EMU_DBG("[emusbk_hub] supervisor up\n");

    unsigned tick = 0;
    for (;;) {
        if ((tick++ % 4) == 0) HubRefreshDevices();

        EmusbkHubStatus snap;
        HubDesired      want;
        HubScanConfig(&snap, &want);
        HubManagePump(&want, &snap);
#if defined(_WIN32) || defined(__APPLE__)   // Linux: when its build links net/
        // After the pump: an agent sending the mix follows the bus rate this
        // pass left running.
        HubManageVaux();
#endif
        HubManageCaptures(&snap);
        HubManageAggregates();
        // Identify: after the managers, so it finds this pass's streams.
        HubClipService();
        // The aggregate destinations are ordinary destinations, so they
        // want the ordinary servo tick. Run it here rather than inside
        // HubManageAggregates: managing is about which consumers should
        // exist, servoing is about the ones that do.
        // WHO IS THE MASTER, re-read every tick.
        //
        // The setting is changeable while an aggregate streams, and the
        // only thing it changes here is which member skips its servo -
        // no consumer is rebuilt, so the switch is inaudible. A member
        // that STOPS being the master starts from a clean integrator:
        // the one it stopped accumulating while pinned at unity would
        // otherwise unwind into the first correction.
        // ---- CROSS-MEMBER PLACEMENT SNAPSHOT ------------------------
        //
        // One pass, one instant, every member: the ring counter it is
        // reading, its cursor, and the difference. All pairs of one
        // aggregate are written by a SINGLE publish call, so their
        // counters should advance together - if they do, equal backlog
        // means equal content position and the servo can fix a
        // misplacement. If they do NOT, a member can sit at a perfect
        // backlog while reading from somewhere else entirely, which is
        // invisible to every metric the hub keeps and is the shape of
        // the sessions that never converge.
        //
        // Logged for the first few ticks only: this is a startup
        // question, and a line every half second forever would bury the
        // rest of the narration.
        {
            static unsigned int placed_ticks = 0;
            if (placed_ticks < 8) {
                int any = 0;
                for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
                    HubDest* d = g_agg_dests[i];
                    if (!d || !g_agg_owner[i][0] || !d->in_view) continue;
                    if (!d->snapped) continue;
                    const unsigned long w =
                        (unsigned long)d->in_view->ring_wpos;
                    EMU_DBG_PRINTF("[emusbk_hub] placed %ls pair %d "
                                   "(%ls): w=%lu rpos=%lu avail=%lu\n",
                                   g_agg_owner[i], g_agg_pair[i], d->name,
                                   w, d->rpos, w - d->rpos);
                    (void)w;   // referenced only inside EMU_DBG_PRINTF
                    any = 1;
                }
                if (any) placed_ticks++;
            }
        }

        // Aggregates whose sync RETURNED this tick - re-aligned once each,
        // after the loop (HubAggRealign).
        wchar_t realign[HUB_MAX_AGG_DESTS][80];
        int     n_realign = 0;
        for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
            if (!g_agg_dests[i] || !g_agg_owner[i][0]) continue;
            // NOT YET PLACED: its clock is decided at its placement
            // (HubAggPlaceCursors), which a new session holds until the
            // slaves are locked at its rate - a session's FIRST sync, never a
            // returning one. Judged here it would be: sync arriving during
            // that wait took the returning branch below, its 3 s settle and
            // a re-alignment (2026-10-31). A member re-placed by
            // HubAggRealign is unplaced for a tick and keeps its state.
            if (!g_agg_dests[i]->placed) continue;
            wchar_t master[64];
            // HARDWARE MODE OR THE SOFTWARE CLOCK (owner, 2026-10-20 /
            // 2026-11-19). Hardware mode at this rate: every member shares
            // the master's crystal, so every converter is pinned and the
            // master is the endpoint's reference - a member WITHOUT that
            // clock is muted (HubAggMuteSweep), never a reason to leave it.
            // Otherwise the software clock: every member servoed, no
            // master. EmuAggregateClockMaster is the rule; the endpoint
            // asks it too. Within a session this changes only when the
            // person changes the aggregate's clock.
            const int synced = EmuAggregateClockMaster(g_agg_owner[i],
                                                       g_agg_dests[i]->rate, master,
                                                       _countof(master));
            // A SYNC RETURNING MID-SESSION MUST HOLD BEFORE IT IS USED.
            // "Synced" is read the moment a member is External and locked,
            // but a box that has just switched its clock is still settling
            // - measured: re-aligned at once, the boxes then drifted to
            // +19 / -35 / -125 / -225 frames apart, where the same
            // re-alignment with the boxes' clocks untouched lands at +4.
            // So the members stay on the software clock until the sync has
            // held HUB_SYNC_SETTLE_TICKS sweeps, then pin and re-align.
            // Losing sync acts at once; a session that STARTS synced was
            // pinned at creation and never comes through here.
            int pinned = synced;
            if (!synced) {
                g_agg_sync_hold[i] = 0;
            } else if (!g_agg_pinned[i] && g_agg_sync_seen[i] &&
                       g_agg_sync_hold[i] < HUB_SYNC_SETTLE_TICKS) {
                g_agg_sync_hold[i]++;
                pinned = 0;
            }
            const int is_ref = pinned &&
                               _wcsicmp(master, g_agg_dests[i]->hw_key) == 0;
            g_agg_is_ref[i] = is_ref;
            if (pinned != g_agg_pinned[i]) {
                // SYNC RETURNED mid-session (the slot was judged before,
                // unpinned): note the aggregate once for a re-alignment.
                // A session's FIRST sync needs none - it was just placed.
                if (pinned && g_agg_sync_seen[i]) {
                    int dup = 0;
                    for (int r = 0; r < n_realign && !dup; r++) {
                        dup = (_wcsicmp(realign[r], g_agg_owner[i]) == 0);
                    }
                    if (!dup && n_realign < HUB_MAX_AGG_DESTS) {
                        wcsncpy_s(realign[n_realign++], 80, g_agg_owner[i], _TRUNCATE);
                    }
                }
                g_agg_pinned[i] = pinned;
                g_agg_dests[i]->integ = 0.0;
                if (pinned) {
                    // NO CONVERTER from here on - but not yet: the
                    // playback bypass is latched when the member is
                    // PLACED, and a sync returning mid-session re-places
                    // every member (HubAggRealign, below), so the switch
                    // happens while it plays silence, never mid-stream.
                    g_agg_dests[i]->drift_ppm = 0;
                } else {
                    // SYNC LOST: back through the converter, at once - the
                    // box is no longer on the host's clock. Flushed first
                    // (rs_reset, by the audio thread that owns it): what it
                    // held is audio from before the bypass.
                    InterlockedExchange(&g_agg_dests[i]->rs_reset, 1);
                    InterlockedExchange(&g_agg_dests[i]->bypass, 0);
                    // ...and PLACED AGAIN for it, at its next fill
                    // (HubDestPlaceAtFill, after `bypass` above): the
                    // software clock's placement - the averaged trim onto the
                    // servo's target, the integrator reseeded - is armed only
                    // there, and only off the bypass. A member placed while
                    // still pinned never had it: a session at 192 kHz STARTS
                    // pinned on the boxes' stale 48 kHz sync and unpins in
                    // the tick that places it, and the member whose fill ran
                    // in between started ~1500 frames short and spent 30 s+
                    // filling at the trim's rail, the latency climbing and
                    // the members apart all the while (traced 2026-10-22).
                    // Not yet placed, the flag waits for the placement.
                    InterlockedExchange(&g_agg_dests[i]->place_at_fill, 1);
                }
                if (g_agg_caps[i]) {
                    // The INPUT side switches with it. Whatever the
                    // converter had queued is dropped on the way into
                    // the copy path - a few frames, once, at the moment
                    // the clock changes.
                    g_agg_caps[i]->pinned = pinned;
                    g_agg_caps[i]->integ  = 0.0;
                }
                EMU_DBG_PRINTF("[emusbk_hub] %ls pair %d is %s\n",
                               g_agg_owner[i], g_agg_pair[i],
                               pinned ? (is_ref ? "PINNED, clock master"
                                                : "PINNED, hardware-synced")
                                      : "servoed (software clock)");
            }
            g_agg_sync_seen[i] = 1;
        }
        for (int r = 0; r < n_realign; r++) HubAggRealign(realign[r]);
        HubAggMuteSweep();
        HubAggSyncGuard();

        HubAggCalibrate();
        for (int i = 0; i < HUB_MAX_AGG_DESTS; i++) {
            HubDest* ad = g_agg_dests[i];
            if (!ad) continue;
            // A PINNED MEMBER IS NOT SERVOED. Leaving its converter at
            // unity is the whole point: it plays the host's samples
            // untouched, and the endpoint's cadence (following the
            // master, whose crystal they all share) is what keeps the
            // rings level instead. Running both loops would also put two
            // controllers on one error.
            if (!g_agg_pinned[i]) HubDestServo(ad);
            if (g_agg_caps[i]) HubAggCapServo(g_agg_caps[i]);
            HubAggPublishStats(i);
            HubAggClockService(i);
            // Traced on the same 30 s cadence as the mixer's two servos,
            // so one dbgcap log shows all of them against a common
            // clock. It is also the ONLY visibility these have: the
            // Status pane's destination table belongs to the mixer, and
            // an aggregate section of its own is phase 4.
            if ((tick % 60) == 0) {
                // `ema` and `strv` for the same reason the member
                // servo prints them: HubDestServo controls on the
                // SMOOTHED backlog and gives up while `starved`, and
                // neither was on the line - so a stalled aggregate pair
                // would show the same "raw backlog looks wrong" picture
                // that cost two wrong fixes on the member side.
                EMU_DBG_PRINTF("[emusbk_hub] servo AGG %ls pair %d -> %ls: "
                               "avail=%d+%d ema=%.2f strv=%d "
                               "target=%d(bias %+d) ppm=%+d "
                               "underruns=%u%s%s\n",
                               g_agg_owner[i], g_agg_pair[i], ad->hw_key,
                               ad->ring_avail, ad->queue_frames,
                               ad->avail_ema, ad->starved,
                               ad->ring_cushion, ad->align_bias,
                               ad->drift_ppm, ad->underruns,
                               ad->servo_saturated ? " AT-RAIL" : "",
                               ad->servo_clamped ? " CLAMPED" : "");
                const HubAggCap* ac = g_agg_caps[i];
                if (ac) {
                    // `age` is the raw reading; `ema` is what
                    // HubAggCapServo actually controls on. And the
                    // newline was `\\n` - a literal backslash-n, so
                    // every one of these ran into the next line.
                    EMU_DBG_PRINTF("[emusbk_hub] servo AGGIN %ls pair %d: "
                                   "age=%d ema=%.2f target=%d ppm=%+d "
                                   "resnaps=%u%s%s\n",
                                   g_agg_owner[i], g_agg_pair[i], ac->age,
                                   ac->age_ema,
                                   ac->target, ac->ppm, ac->resnaps,
                                   ac->settled ? "" : " NOT-SERVOED",
                                   ac->saturated ? " AT-RAIL" : "");
                }
            }
        }

        // Input drift servo, same cadence as the destination one. Under
        // the mix lock because the supervisor may not read mix[] while
        // the audio thread splices it; the servo itself only touches its
        // own member's state and the converter's ratio, which is
        // documented safe between blocks.
        if (g_pump) {
            HubPump* pp = g_pump;
            // The trace below is printed AFTER the lock is released: a
            // printf under mix_lock is a printf the audio thread waits
            // on (audit Phase 1). The values are copied out here.
            struct { wchar_t name[EMUSBK_STRIP_NAME_CCH]; int avail; double ema;
                     int strv; int cushion; int ppm; unsigned starves;
                     int servoed; int sat; } tr[HUB_MAX_MEMBERS];
            int n_tr = 0;
            if (pp->mix_lock_ok) EmuLockEnter(&pp->mix_lock);
            int worst = 0;
            for (int i = 0; i < pp->n_mix; i++) {
                HubMemberServo(pp, &pp->mix[i]);
                const int a = pp->mix[i].drift_ppm < 0
                                  ? -pp->mix[i].drift_ppm : pp->mix[i].drift_ppm;
                if (a > worst) worst = a;
                // Periodic trace of the input servo, one line per member.
                //
                // These numbers exist only inside the panel's Status pane,
                // which cannot be sampled unattended - so proving the loop
                // HOLDS over an hour meant a human copying text every few
                // minutes. Narrated here instead, where dbgcap can record
                // it and the trend can be read afterwards.
                //
                // What to look for: `avail` parked at `target` rather than
                // walking, `ppm` settling to a constant (the crystal
                // offset) rather than drifting or sitting on its rail, and
                // `starves` flat. An uncorrected member at ~50 ppm eats a
                // 2-period cushion in about 3-4 minutes, so a flat hour is
                // roughly 17 events that did not happen.
                //
                // Every 30 s: 60 supervisor ticks at HUB_SERVO_DT_S.
                if ((tick % 60) == 0 && n_tr < HUB_MAX_MEMBERS) {
                    // `ema` and `strv` are what the LOOP reads; `avail`
                    // and `starves` are what a human would guess it
                    // reads, and they are not the same thing.
                    //
                    //   avail   the raw backlog at this instant
                    //   ema     the smoothed value the servo controls on
                    //   starves how many times it has EVER starved
                    //   strv    whether it is starving NOW - the latch
                    //           that gates the servo
                    //
                    // Printing only the first and third cost two wrong
                    // fixes in a row: each deploy came back still saying
                    // AT-RAIL, and the line could not say WHICH of the
                    // candidate states was the wrong one because none of
                    // them were on it. With these two the same question
                    // was answered by a single line.
                    wcsncpy_s(tr[n_tr].name, _countof(tr[n_tr].name),
                              pp->mix[i].name, _TRUNCATE);
                    tr[n_tr].avail   = pp->mix[i].ring_avail;
                    tr[n_tr].ema     = pp->mix[i].avail_ema;
                    tr[n_tr].strv    = pp->mix[i].starved;
                    tr[n_tr].cushion = pp->mix[i].ring_cushion;
                    tr[n_tr].ppm     = pp->mix[i].drift_ppm;
                    tr[n_tr].starves = pp->mix[i].starves;
                    tr[n_tr].servoed = pp->mix[i].servoed;
                    tr[n_tr].sat     = pp->mix[i].servo_sat;
                    n_tr++;
                }
            }
            if (pp->mix_lock_ok) EmuLockLeave(&pp->mix_lock);
            snap.member_max_drift_ppm = worst;
            for (int i = 0; i < n_tr; i++) {
                EMU_DBG_PRINTF("[emusbk_hub] servo %ls: avail=%d "
                               "ema=%.2f strv=%d "
                               "target=%d ppm=%+d starves=%u%s%s\n",
                               tr[i].name, tr[i].avail, tr[i].ema, tr[i].strv,
                               tr[i].cushion, tr[i].ppm, tr[i].starves,
                               tr[i].servoed ? "" : " NOT-SERVOED",
                               tr[i].strv ? " IDLE - nothing produced"
                                          : (tr[i].sat ? " AT-RAIL" : ""));
            }
            (void)tr; (void)n_tr; // referenced only inside EMU_DBG_PRINTF

            // THE BUS RATE, MEASURED: frames handed to the device since
            // the last print, over QPC elapsed (engine mode; the pacer
            // mode's rate is QPC by construction). Every member trim
            // above is relative to this; printing it makes "the bus
            // moved" or "did not move" a reading rather than an
            // inference. Exact to a frame, so ~0.8 ppm per 30 s.
            if ((tick % 60) == 0) {
                static LONG     last_frames = 0, last_packets = 0;
                static LONGLONG last_qpc    = 0;
                LARGE_INTEGER now, fq;
                QueryPerformanceCounter(&now);
                QueryPerformanceFrequency(&fq);
                const LONG frames  = InterlockedCompareExchange(&pp->out_frames, 0, 0);
                const LONG packets = InterlockedCompareExchange(&pp->out_packets, 0, 0);
                if (last_qpc && fq.QuadPart) {
                    const double dt  = (double)(now.QuadPart - last_qpc) / (double)fq.QuadPart;
                    const double fps = (double)(frames - last_frames) / dt;
                    const double pps = (double)(packets - last_packets) / dt;
                    EMU_DBG_PRINTF("[emusbk_hub] bus rate: %.2f frames/s over %.1f s "
                                   "(%+.1f ppm of %d), %.3f packets/s, "
                                   "%.5f frames/packet, %s mode\n",
                                   fps, dt, (fps / pp->rate - 1.0) * 1e6, pp->rate,
                                   pps, pps > 0 ? fps / pps : 0.0,
                                   pp->mode == HUB_PUMP_MODE_ENGINE ? "engine" : "pacer");
                    (void)fps; (void)pps;   // referenced only inside EMU_DBG_PRINTF
                }
                last_frames  = frames;
                last_packets = packets;
                last_qpc     = now.QuadPart;
            }
        }

        // Which of the boxes it plays the hub also wants a capture on
        // (EmusbkHubStatus::duplex_keys): asked here, where the device list
        // the question needs lives - the same question HubPlaybackPrefer1ms
        // asks when it opens them.
        snap.duplex_keys[0] = L'\0';
        {
            wchar_t keys[_countof(snap.dest_all_keys) + _countof(snap.dest_hw_key) + 1];
            _snwprintf_s(keys, _countof(keys), _TRUNCATE, L"%ls,%ls",
                         snap.dest_hw_key, snap.dest_all_keys);
            wchar_t* ctx = NULL;
            for (wchar_t* k = wcstok_s(keys, L",", &ctx); k; k = wcstok_s(NULL, L",", &ctx)) {
                if (wcsstr(snap.duplex_keys, k) || !HubCaptureWantedForHwKey(k)) continue;
                if (snap.duplex_keys[0]) {
                    wcsncat_s(snap.duplex_keys, _countof(snap.duplex_keys), L",", _TRUNCATE);
                }
                wcsncat_s(snap.duplex_keys, _countof(snap.duplex_keys), k, _TRUNCATE);
            }
        }
#if defined(_WIN32) || defined(__APPLE__)   // Linux: when its build links net/
        // The Vauxes' senders, as this pass left them (stage 3c).
        HubVauxFillStatus(&snap);
#endif

        EmuRwLockEnterExclusive(&g_hub_lock);
        g_hub_snapshot = snap;
        EmuRwLockLeaveExclusive(&g_hub_lock);
        // The same status for a process that does not host the hub
        // (emusbk_hub_status_block.h). After the snapshot and outside the
        // lock: it composes through EmusbkHubGetStatus's own path, which
        // takes that lock shared.
        HubStatusBlockPublish();

        // Wake early when the bus goes from silent to audible so the
        // device re-opens immediately (see HUB_SILENCE_RELEASE_MS).
        EmuEvent* waits[2] = { &g_hub_stop, &g_hub_wake };
        unsigned n = EmuEventValid(&g_hub_wake) ? 2u : 1u;
        if (EmuEventWaitAny(waits, n, 500) == 0) break;   // 0 = stop; 1 = wake, loop
    }

    // Order matters: the destination consumers read the pump's MixerOut
    // ring, so they must be stopped and joined BEFORE the pump unmaps it.
    HubAggDestroyAll();
    HubAggCapDestroyAll();
    HubDestsDestroyAll();
#if defined(_WIN32) || defined(__APPLE__)   // Linux: when its build links net/
    HubVauxDestroyAll();         // they read the MixerOut ring too
#endif
    HubPumpDestroy();
    HubBusOutRingsRelease();    // after every reader and the pump
    HubCaptureDestroyAll();
    EMU_DBG("[emusbk_hub] supervisor down\n");
    return 0;
}
