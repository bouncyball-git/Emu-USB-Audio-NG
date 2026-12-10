// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_devices.c — the device scan wrapper, view attach, in-use labels.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

// The device scan itself is DevicesEnumerate in model/emusbk_model.c,
// with the virtual-slot scan, the idle defaults, the latency formulas
// and the hub-ownership test; the Windows side wraps the scan with the
// shared-state views, which are file mappings the model does not know.
// =====================================================================

// Attach a device's shared block, READ-ONLY. The block is created by the
// DLL when a host opens the device; the panel only ever reports it.
// Leaves shared_mappings[i] NULL when nothing holds the block yet, and
// never leaves a handle without a view. Three places did this by hand
// (enumeration, the per-tick retry, the list refresh) and drifted on
// what to do when the map succeeded but the view failed (audit, Phase 3).
void DevAttachView(PanelState* st, int i) {
    if (!st || i < 0 || i >= MAX_DEVS || st->shared_mappings[i]) return;
    char map_name[80];
    EmuDeviceStateMapNameA(InstanceIdHash(st->m.devs[i].instance_id),
                           map_name, sizeof(map_name));
    wchar_t map_w[80] = {0};
    if (!MultiByteToWideChar(CP_ACP, 0, map_name, -1, map_w, 80)) return;
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, map_w);
    if (!h) return;                        // nothing holding it yet
    st->shared_mappings[i] = h;
    st->shared_views[i] = (EmusbkSharedView*)MapViewOfFile(
        h, FILE_MAP_READ, 0, 0, sizeof(EmusbkSharedView));
    if (!st->shared_views[i]) {
        CloseHandle(h);
        st->shared_mappings[i] = NULL;
    }
}

// The device scan, wrapped. The model builds the list (DevicesEnumerate
// in model/emusbk_model.c: the engine's devices, then the bound absent
// ones, A-Z, unaggregated first); this side drops the shared-state
// views of the old list first and attaches those of the new one after,
// the same order the one function had before the model was carved out.
void PanelDevicesEnumerate(PanelState* st) {
    for (int i = 0; i < st->m.n_devs; i++) {
        if (st->shared_views[i]) {
            UnmapViewOfFile(st->shared_views[i]);
            st->shared_views[i] = NULL;
        }
        if (st->shared_mappings[i]) {
            CloseHandle(st->shared_mappings[i]);
            st->shared_mappings[i] = NULL;
        }
    }

    DevicesEnumerate(&st->m);

    for (int i = 0; i < st->m.n_devs; i++) {
        // Present devices only - an absent one has no live shared block
        // to attach. They are INTERLEAVED with present ones since the
        // sort became global, so this is a filter rather than a range.
        if (!st->m.dev_present[i]) continue;
        // Read-only attach (DevAttachView). If no host has opened the
        // device yet the block does not exist and the row reads Idle.
        DevAttachView(st, i);
    }

    // Hardware sync's rule 1 needs the models, which this scan just read.
    AggregatesEnforceClockRule(st);
}

// Display name for a slot (a virtual or a bridge) in the "In use by"
// column.
//
// A BRIDGE carries the app holding it, but ONLY in exclusive mode:
// "Bridge1/Player". In shared mode the audio engine mixes any number of
// applications and there is no single answer, so it stays bare - the
// same rule this column follows everywhere else, which is why the mixer
// is never credited to one of its members either.
//
// A VIRTUAL is always bare here; its host is named by DevInUseLabel,
// which has the owning pid.
static void SlotDisplayName(PanelState* st, int v, wchar_t* out, size_t cch)
{
    out[0] = L'\0';
    if (!st || v < 0 || v >= st->m.n_virtuals) return;
    wcsncpy_s(out, cch, st->m.virtuals[v].name, _TRUNCATE);
    if (st->m.virtuals[v].kind != EMU_SLOT_BRIDGE) return;

    wchar_t app[64];
    if (BridgeExclusiveOwner(st->m.virtuals[v].name, app, _countof(app)) && app[0]) {
        wcsncat_s(out, cch, L"/", _TRUNCATE);
        wcsncat_s(out, cch, app, _TRUNCATE);
    }
}

void InUseAdd(InUseClaim* c, int* n, int max,
                     const wchar_t* name, int role)
{
    if (!name || !name[0]) return;
    for (int i = 0; i < *n; i++) {
        if (_wcsicmp(c[i].name, name) == 0) { c[i].roles |= role; return; }
    }
    if (*n >= max) return;
    wcsncpy_s(c[*n].name, _countof(c[*n].name), name, _TRUNCATE);
    c[*n].roles = role;
    (*n)++;
}

// One rule for every claimant, written as SIGNAL FLOW through the
// device rather than as a tag to decode:
//
//   SRC->Bridge1        the device's INPUT is read by Bridge1
//   Bridge1->DST        Bridge1 feeds the device's OUTPUT
//   SRC->Bridge1->DST   both, one claimant holding both interfaces
//
// SRC and DST are the DEVICE's two interfaces, so an arrow always points
// away from its input and into its output. An absent half means that
// interface is FREE, which is the actionable fact. Several claimants
// join with " + ".
//
// TRUNCATING appends, never wcscat_s. The secure CRT does not truncate
// on overflow, it calls the invalid-parameter handler and the process
// dies - and this ran on the 750 ms tick against a 64-character cell.
// One capture row ticked into the mixer plus four default-named virtuals
// is 67 characters, routing persists, so the panel aborted within a
// second of every launch until the registry was edited by hand.
void InUseCompose(const InUseClaim* c, int n, wchar_t* out, size_t cch)
{
    out[0] = L'\0';
    for (int i = 0; i < n; i++) {
        if (!c[i].roles) continue;
        if (out[0]) wcsncat_s(out, cch, L" + ", _TRUNCATE);
        if (c[i].roles & ROLE_SRC) wcsncat_s(out, cch, L"SRC->", _TRUNCATE);
        wcsncat_s(out, cch, c[i].name, _TRUNCATE);
        if (c[i].roles & ROLE_DST) wcsncat_s(out, cch, L"->DST", _TRUNCATE);
    }
}

// The "In use by" cell for a device held by the ROUTING HUB. It names the
// matrix cell rather than emusbk_panel.exe: the user wants to know which
// tick to clear.
//
// The direction is spelled out (Src / Dst). The hub holds a device for
// two different reasons, and a device being CAPTURED is not receiving the
// mix. The matrix headers say bare "Mixer" because the axis carries the
// direction; this column has no axis.
//
// Every reason is read from the MATRIX, not from the hub's live pump
// state: mixing the two meant a tick plainly visible in the matrix could
// be missing from the cell that is supposed to name it.
//
// The MIXER is never credited to one of its members. It sums up to 16,
// so naming one would be arbitrary and would churn as members come and
// go - the same reason a bridge in shared mode stays bare.
void HubOwnerLabelFor(PanelState* st, int dev_idx,
                             wchar_t* out, size_t cch)
{
    const int kMatrixMax = EMU_MODEL_MATRIX_N;
    const int dev_rc = 1 + st->m.n_virtuals + dev_idx;

    out[0] = L'\0';

    // AN AGGREGATE MEMBER IS NOT A MIXER SOURCE.
    //
    // A member is removed from the matrix by construction, so every
    // lookup below finds nothing and the fallback used to credit the
    // MIXER for a device the aggregate was capturing. Its idle siblings
    // read `Aggregate "<name>"` from a different path, so one member
    // streaming made the same aggregate appear as two different owners
    // in one list.
    {
        wchar_t hk[32], owner[80];
        DevHwKey(&st->m, dev_idx, hk, _countof(hk));
        if (AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) {
            // The member's pair, and on hardware sync its clock role
            // ("- clock master", "- synced", ...): AggregateMemberLabel.
            AggregateMemberLabel(st, hk, out, cch);
            return;
        }
    }

    if (dev_rc >= kMatrixMax) {
        // Out of range of the matrix: nothing can explain the claim, so
        // do not invent a cause.
        wcsncpy_s(out, cch, L"emusbk hub", _TRUNCATE);
        return;
    }

    InUseClaim claims[8];
    int n = 0;

    // Row 0 is "Mixer out", column 0 is "Mixer in"; a device occupies the
    // same index as a row (its capture) and as a column (its playback).
    if (st->m.routing[0][dev_rc]) InUseAdd(claims, &n, 8, L"Mixer", ROLE_DST);
    if (st->m.routing[dev_rc][0]) InUseAdd(claims, &n, 8, L"Mixer", ROLE_SRC);

    for (int v = 0; v < st->m.n_virtuals && (1 + v) < kMatrixMax; v++) {
        const int to_dev   = st->m.routing[1 + v][dev_rc];  // slot -> device
        const int from_dev = st->m.routing[dev_rc][1 + v];  // device -> slot
        if (!to_dev && !from_dev) continue;
        wchar_t nm[96];
        SlotDisplayName(st, v, nm, _countof(nm));
        if (to_dev)   InUseAdd(claims, &n, 8, nm, ROLE_DST);
        if (from_dev) InUseAdd(claims, &n, 8, nm, ROLE_SRC);
    }

    if (!n) {
        // The hub holds it with nothing in the matrix to explain it -
        // worth saying plainly rather than inventing a cause. It used to
        // say "SRC->Mixer", which IS inventing one: the mixer is the
        // commonest reason, not the only one, and naming it sent anyone
        // debugging a stuck claim to look at a mixer that had nothing to
        // do with it.
        wcsncpy_s(out, cch, L"emusbk hub", _TRUNCATE);
        return;
    }
    InUseCompose(claims, n, out, cch);
}

int MatrixMeshRouteStreaming(PanelState* st, int r, int c);

// Fill the "In use by" cell for a device NOT held by the hub.
//
// Two questions matter and they have different answers: WHICH TICK frees
// the device, and WHICH APP is holding it. So the cell carries both,
// "<virtual>/<app>", e.g. "Vasio1/DAW" - the same reasoning behind
// the hub's cell naming the matrix tick rather than emusbk_panel.exe.
//
// The virtual half only appears when the hub reports that route actually
// STREAMING. A configured-but-idle route must not be credited when some
// app opened the hardware entry directly; that would name a tick which
// is doing nothing. ".exe" is dropped - the column is narrow and it
// carries no information.
// The "In use by" cell for a device NOT held by the hub.
//
// A hardware ASIO entry is DUPLEX, so an ordinary host takes both
// interfaces: "DAW Src,Dst". The exception is the playback-only
// fallback - capture was refused, the host kept playing, and its input
// channels exist but are permanently silent. That is "DAW Dst", and
// the empty Src half is the only place anything says so: the driver
// returns success, so no host ever calls getErrorMessage().
//
// A route through a virtual keeps both halves, "<app>/<virtual>",
// because a virtual permits exactly ONE publisher - there is a single
// true answer. ".exe" is dropped; the column is narrow and it carries
// nothing.
void DevInUseLabel(PanelState* st, int dev_idx, LONG owner_pid,
                          int capture_refused, wchar_t* out, size_t cch)
{
    wchar_t exe[64] = L"";
    if (!PidToExeBasename((DWORD)owner_pid, exe, _countof(exe))) {
        // Process gone (crashed without stop()) - show the pid so the
        // user knows the claim is stale rather than active.
        swprintf(out, cch, L"pid %ld (gone)", (long)owner_pid);
        return;
    }
    size_t el = wcslen(exe);
    if (el > 4 && _wcsicmp(exe + el - 4, L".exe") == 0) exe[el - 4] = L'\0';

    // Attribution comes from the ROUTING TICK, not the hub's mesh: the
    // mesh is authoritative but only refreshes on the hub's 500 ms tick,
    // so gating on it made the cell show the bare app name and grow the
    // prefix a moment later. A hardware column is a single-source radio,
    // so at most ONE row can be ticked.
    wchar_t who[96];
    int via = -1;
    if (st && dev_idx >= 0 && dev_idx < st->m.n_devs) {
        const int col = 1 + st->m.n_virtuals + dev_idx;
        for (int r = 1; r <= st->m.n_virtuals; r++) {
            if (st->m.routing[r][col]) { via = r - 1; break; }
        }
    }
    if (via >= 0) {
        wchar_t vn[96];
        SlotDisplayName(st, via, vn, _countof(vn));
        swprintf(who, _countof(who), L"%s/%s", exe, vn);
    } else {
        wcsncpy_s(who, _countof(who), exe, _TRUNCATE);
    }

    InUseClaim c[1];
    int n = 0;
    InUseAdd(c, &n, 1, who, ROLE_DST);
    if (!capture_refused) InUseAdd(c, &n, 1, who, ROLE_SRC);
    InUseCompose(c, n, out, cch);
}
