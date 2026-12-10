// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_matrix.c — the routing matrix window and the Router page.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"
#include <math.h>                              // sqrt: the menu's smoothed mix dots
#include "../../engine/emusbk_sink_layout.h"   // the pair text in the hub's mesh labels
#include "../../engine/emusbk_box_hold.h"      // rule A: routes on a held box are paused
#include "../../hub/emusbk_aggregate_cfg.h"    // rule A: EmuAggregateHeldByHost, the hub's own gate

// =====================================================================
// Routing matrix — custom-window-class child rendering the grid.
//
// Owner-drawn grid: paint, hit-testing, per-column resize, tooltips,
// scrolling, and the single-source column radio all live here.
//
// Layout (all sizes in 96-DPI logical pixels; DPI-scaled at paint time):
//
//   ┌─ anchor ─┬─ Mixer In ─┬─ <hw 0> ─┬─ <hw 1> ─┬─ ...
//   │ (120 px) │   (80 px)  │  (80 px) │  (80 px) │
//   │  blank   │   header   │  header  │  header  │  header row = 36 px
//   ├──────────┼────────────┼──────────┼──────────┤
//   │ Mixer Out│   ░░░░░░   │   ☐      │    ☐     │  data row = 24 px
//   ├──────────┼────────────┼──────────┼──────────┤
//   │ virt 1   │     ☐      │   ☐      │    ☐     │
//   ...
//
// The hatched cell at (Mixer Out × Mixer In) prevents the only
// recursive routing the matrix could otherwise express.
// =====================================================================

static const wchar_t kMatrixClassName[] = L"EmusbkRoutingMatrix";

const int kMatrix_RowHdrW96  = 130;
static const int kMatrix_ColHdrH96  = 24;   // == kMatrix_CellH96 (header row same height as data rows)
const int kMatrix_CellW96    = 56;
static const int kMatrix_CellH96    = 24;

// Min/max column width in 96-dpi logical pixels. The lower bound has
// to leave room for the centered checkbox glyph; the upper bound is
// just sanity to keep the UI usable.
#define MATRIX_COL_W_MIN_96    32
// The upper bound is DERIVED from that cap rather than picked: a column
// never needs to be wider than the longest name it can be asked to show,
// and 600 was a round number with nothing behind it. Measured at run
// time, since it depends on the font.
#define MATRIX_COL_W_MAX_96    600
#define MATRIX_ROWHDR_W_MIN_96 60
#define MATRIX_ROWHDR_W_MAX_96 400

// The grid's one timer: the next cell's tooltip (see emusbk_panel_tip.h).
#define MATRIX_TIP_TIMER       0x7101

// Dot + gap + "Mix1" + padding, in pixels.
//
// Every column that the Mixer Out row can reach has to hold BOTH, so a
// short device name cannot squeeze the controls out of its own cell -
// the column width is otherwise driven by the header text, and "0204"
// is narrower than the pair.
#define MATRIX_MIX_DOT_96   9
#define MATRIX_MIX_GAP_96   4
#define MATRIX_MIX_PAD_96   6

// The button's own width: the label plus padding, and NOTHING to do with
// how wide the column is.
//
// It used to run to the cell's right edge, which made three things move
// with the column: the centred label (so the gap after the dot changed
// per column), the hit area, and - because the menu is sized from this
// rect - the popup itself. One fixed width settles all three.
// The LABEL's width. The pair is centred on the ink - dot, gap, label -
// and the button's padding is hit area around it rather than part of
// what has to look centred.
//
// Centring the padded button instead put the whole pair half a padding
// to the left, because the padding is only on the label's side: the
// group was wider than anything drawn in it.
static int MatrixMixTextW(HWND hwnd, int wide) {
    UINT dpi = GetWindowDpi(hwnd);
    int txt = MulDiv(26, (int)dpi, 96);      // fallback if the DC fails
    HDC dc = GetDC(hwnd);
    if (dc) {
        // The PARENT's font, which is what MatrixPaint selects into
        // its DC. A custom-painted child has none of its own, so
        // asking `hwnd` returned NULL and the measurement fell back
        // to the DC's default face - narrower than the one actually
        // drawn with, so the group came out short and everything
        // centred on it sat left of where it belonged.
        HFONT f = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
        HFONT o = f ? (HFONT)SelectObject(dc, f) : NULL;
        SIZE sz;
        // The WIDEST label a cell can carry, not the common one: a
        // Mixer Out cell feeding an aggregate shows both selectors, and
        // a column sized for `Mix1` would clip it.
        // `+`: a mirrored cell, `Mix0 1/2+` (MatrixCellSelectorText).
        if (GetTextExtentPoint32W(dc, wide ? L"Mix1 5/6+" : L"Mix1",
                                  wide ? 9 : 4, &sz)) txt = sz.cx;
        if (o) SelectObject(dc, o);
        ReleaseDC(hwnd, dc);
    }
    return txt;
}

// Width of the dot + gap + button as ONE group. The pair is centred in
// the cell as a unit, so a wide column leaves equal slack either side
// rather than pushing the button away from its dot.
static int MatrixMixGroupW(HWND hwnd, int wide) {
    UINT dpi = GetWindowDpi(hwnd);
    return MulDiv(MATRIX_MIX_DOT_96 + MATRIX_MIX_GAP_96, (int)dpi, 96) +
           MatrixMixTextW(hwnd, wide);
}

// Derived from the group plus a margin either side, so the floor and the
// thing it has to fit cannot drift apart.
// The ink plus a margin either side - and the margin is the button's
// padding, so a centred pair always has room for its own hit area.
// Does cell (r, c) carry BOTH selectors, and so need the long label?
//
// Only a Mixer Out row feeding an aggregate column: `Mix0 3/4`. Every
// other selector cell shows one of them - `Mix0` on the Mixer Out row,
// `1/2` on an aggregate row or into an aggregate column.
//
// ONE definition, because the painter, the hit test and the column
// minimum all have to agree. They did not: the paint asked for the wide
// group whenever EITHER axis was an aggregate, while the column minimum
// exempted column 0 entirely - so the group was wider than the Mixer
// column and MatrixMixCellParts clamped it hard against the left edge.
static int MatrixCellWide(PanelState* st, int r, int c) {
    // A Mixer Out cell into anything with two or more pairs shows both
    // labels - `Mix0 3/4` - and needs the room. Asked of the count for
    // the same reason as above: a 4-channel device qualifies now.
    return (r == 0) && RoutingSinkPairCount(&st->m, c) > 1;
}

static int MatrixMixCellMinPx(HWND hwnd, int wide) {
    return MatrixMixGroupW(hwnd, wide) +
           MulDiv(2 * MATRIX_MIX_PAD_96, (int)GetWindowDpi(hwnd), 96);
}

// Width of the longest name an endpoint may be given, plus header
// padding. The column ceiling: a column never needs to be wider than the
// widest thing it can be asked to show.
static int MatrixNameCapPx(HWND hwnd) {
    UINT dpi = GetWindowDpi(hwnd);
    int w = MulDiv(EMU_ENDPOINT_NAME_MAX * 8, (int)dpi, 96);  // fallback
    HDC dc = GetDC(hwnd);
    if (dc) {
        // The PARENT's font, which is what MatrixPaint selects into
        // its DC. A custom-painted child has none of its own, so
        // asking `hwnd` returned NULL and the measurement fell back
        // to the DC's default face - narrower than the one actually
        // drawn with, so the group came out short and everything
        // centred on it sat left of where it belonged.
        HFONT f = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
        HFONT o = f ? (HFONT)SelectObject(dc, f) : NULL;
        // A row of the widest digit-or-letter we are likely to meet;
        // measuring a real 32-character string beats multiplying an
        // average, which is wrong for both narrow and wide names.
        wchar_t sample[EMU_ENDPOINT_NAME_MAX + 1];
        for (int i = 0; i < EMU_ENDPOINT_NAME_MAX; i++) sample[i] = L'W';
        sample[EMU_ENDPOINT_NAME_MAX] = L'\0';
        SIZE sz;
        if (GetTextExtentPoint32W(dc, sample, EMU_ENDPOINT_NAME_MAX, &sz)) {
            w = sz.cx;
        }
        if (o) SelectObject(dc, o);
        ReleaseDC(hwnd, dc);
    }
    return w + MulDiv(16, (int)dpi, 96);      // header padding
}

// Forward decls — defined below MatrixColHeaderText / MatrixRowHeaderText.
static int MatrixColHeaderMinPx(HWND hwnd, PanelState* st, int c);
static int MatrixRowHdrMinPx(HWND hwnd, PanelState* st);

// Matrix profiling (audit Phase 2), gated on EMUSBK_PANEL_PROF like the
// panel's tick profiler. Geometry is recomputed from GDI text
// measurement at nine sites including every mouse move, and the paint
// evaluates forbidden / cycle / flowing for every cell; this counts and
// times both and reports totals once a second, so a baseline and each
// cache after it are measured the same way. -1 = gate not yet read.
static int           g_mx_prof = -1;
static LARGE_INTEGER g_mx_qpf, g_mx_last;
static LONGLONG      g_mx_geom_ticks, g_mx_paint_ticks;
static LONG          g_mx_geom_n,     g_mx_paint_n;
static LONG          g_mx_geom_hits;   // answered from the cache
static LONGLONG      g_mx_eval_ticks;  // the per-cell state evaluation inside a paint
// The paint's GDI work, split by pass, so a cost that survives the
// object cache can be aimed at rather than guessed at.
static LONGLONG      g_mx_ph[5];       // bg, fills, text, cells, grid
static const char* const kMxPhName[5] = { "bg", "fills", "text", "cells", "grid" };
static void MxProfReport(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - g_mx_last.QuadPart < g_mx_qpf.QuadPart) return;   // < 1 s
    {
        wchar_t m[320];
        const double us = 1e6 / (double)g_mx_qpf.QuadPart;
        _snwprintf_s(m, _countof(m), _TRUNCATE,
            L"[emusbk_panel] matrix/s: geom n=%ld %.0fus (cached %ld)  paint n=%ld %.0fus "
            L"(eval %.0f %S %.0f %S %.0f %S %.0f %S %.0f %S %.0f)\n",
            g_mx_geom_n,  (double)g_mx_geom_ticks  * us, g_mx_geom_hits,
            g_mx_paint_n, (double)g_mx_paint_ticks * us,
            (double)g_mx_eval_ticks * us,
            kMxPhName[0], (double)g_mx_ph[0] * us,
            kMxPhName[1], (double)g_mx_ph[1] * us,
            kMxPhName[2], (double)g_mx_ph[2] * us,
            kMxPhName[3], (double)g_mx_ph[3] * us,
            kMxPhName[4], (double)g_mx_ph[4] * us);
        OutputDebugStringW(m);
    }
    g_mx_last = now;
    g_mx_geom_ticks = g_mx_paint_ticks = g_mx_eval_ticks = 0;
    g_mx_geom_n = g_mx_paint_n = g_mx_geom_hits = 0;
    memset(g_mx_ph, 0, sizeof(g_mx_ph));
}
static int MxProfOn(void) {
    if (g_mx_prof < 0) {
        char v[4] = {0};
        g_mx_prof = GetEnvironmentVariableA("EMUSBK_PANEL_PROF", v, sizeof(v)) > 0;
        QueryPerformanceFrequency(&g_mx_qpf);
        QueryPerformanceCounter(&g_mx_last);
    }
    return g_mx_prof;
}

// THE GEOMETRY IS CACHED (audit Phase 2, item 2).
//
// Computing it measures text with GDI for every header and reads the
// registry for every column (channel mode, aggregate members, the bus
// rate), and it was computed from nine sites - every paint, every
// hit-test, every scroll, and EVERY MOUSE MOVE for the tooltip. The
// result depends on a short list of inputs, all cheap to gather, so the
// last result is kept beside a key made of them and handed back while
// the key matches:
//
//   - the window's DPI and the font it is drawn with;
//   - the user-dragged widths (row header and each column);
//   - the row and column counts, and the text of every header - which
//     is where the endpoint names, the device families and the
//     aggregate names enter;
//   - the HKCU\Software\emusbk tree, watched for change, which covers
//     every registry value the computation reads.
//
// The scalars are compared exactly; only the header text is hashed.
// Without a PanelState there is nothing to key on and the geometry is
// computed directly, as before.
typedef struct GeomKey {
    UINT     dpi;
    HFONT    font;
    int      rowhdr_w96;
    int      n_cols, n_rows;
    int      col_w96[EMU_MODEL_MATRIX_N];
    ULONGLONG names;           // FNV-1a 64 over every header's text
} GeomKey;
static RegWatch   g_geom_watch = { HKEY_CURRENT_USER, EMUSBK_REG_ROOT_W };
static GeomKey    g_geom_key;
static MatrixGeom g_geom_last;
static int        g_geom_valid;

static ULONGLONG GeomHashText(ULONGLONG h, const wchar_t* s) {
    for (; *s; s++) {
        h ^= (ULONGLONG)(unsigned short)*s;
        h *= 1099511628211ULL;
    }
    h ^= 0x1F;                 // separator, so "ab"+"c" != "a"+"bc"
    h *= 1099511628211ULL;
    return h;
}

static void GeomKeyBuild(HWND hwnd, PanelState* st, GeomKey* k) {
    memset(k, 0, sizeof(*k));  // the padding compares too
    k->dpi        = GetWindowDpi(hwnd);
    k->font       = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
    k->rowhdr_w96 = st->matrix_rowhdr_w96;
    k->n_cols     = MatrixColCount(&st->m);
    k->n_rows     = MatrixRowCount(&st->m);
    ULONGLONG h = 14695981039346656037ULL;
    for (int c = 0; c < k->n_cols && c < (int)_countof(k->col_w96); c++) {
        wchar_t lbl[64] = L"";
        k->col_w96[c] = st->matrix_col_w96[c];
        MatrixColHeaderText(&st->m, c, lbl, _countof(lbl));
        h = GeomHashText(h, lbl);
    }
    for (int r = 0; r < k->n_rows && r < EMU_MODEL_MATRIX_N; r++) {
        wchar_t lbl[64] = L"";
        MatrixRowHeaderText(&st->m, r, lbl, _countof(lbl));
        h = GeomHashText(h, lbl);
    }
    k->names = h;
}

static void MatrixComputeGeomUncached(HWND hwnd, PanelState* st, MatrixGeom* g);

static void MatrixComputeGeom(HWND hwnd, PanelState* st, MatrixGeom* g) {
    if (!st) {
        MatrixComputeGeomUncached(hwnd, st, g);
        return;
    }
    GeomKey k;
    GeomKeyBuild(hwnd, st, &k);
    if (RegWatchStale(&g_geom_watch)) g_geom_valid = 0;
    if (g_geom_valid && memcmp(&k, &g_geom_key, sizeof(k)) == 0) {
        *g = g_geom_last;
        if (MxProfOn()) { g_mx_geom_hits++; MxProfReport(); }
        return;
    }
    MatrixComputeGeomUncached(hwnd, st, g);
    g_geom_key   = k;
    g_geom_last  = *g;
    g_geom_valid = 1;
}

static void MatrixComputeGeomUncached(HWND hwnd, PanelState* st, MatrixGeom* g) {
    LARGE_INTEGER mx_t0 = {0};   // assigned only under mx_on; the optimiser cannot see that
    const int mx_on = MxProfOn();
    if (mx_on) QueryPerformanceCounter(&mx_t0);
    UINT dpi = GetWindowDpi(hwnd);
    if (st && st->matrix_rowhdr_w96 > 0) {
        // User-resized: honor the stored width as-is.
        g->rowHdrW = MulDiv(st->matrix_rowhdr_w96, (int)dpi, 96);
    } else {
        // Default: fit the widest row label ("Mixer Out" + virtual names).
        g->rowHdrW = MatrixRowHdrMinPx(hwnd, st);
    }
    g->colHdrH = MulDiv(kMatrix_ColHdrH96, (int)dpi, 96);
    g->cellH   = MulDiv(kMatrix_CellH96,   (int)dpi, 96);
    // A paint can arrive before GWLP_USERDATA is set, so st may be NULL
    // here; the model helpers answer 1x1 for a NULL model.
    EmuModel* m = st ? &st->m : NULL;
    g->n_cols  = MatrixColCount(m);
    g->n_rows  = MatrixRowCount(m);
    for (int c = 0; c < g->n_cols && c < (int)_countof(g->colW); c++) {
        int w96 = (st && st->matrix_col_w96[c] > 0)
                      ? st->matrix_col_w96[c]
                      : kMatrix_CellW96;
        int px = MulDiv(w96, (int)dpi, 96);
        // Ceiling: the widest name an endpoint may carry, plus the
        // header's own padding. Beyond that a column is only empty
        // space, and a stored width from a wider era should not
        // reinstate it.
        {
            const int cap = MatrixNameCapPx(hwnd);
            if (px > cap) px = cap;
        }
        // Floor each column at its header-text width so the title is
        // never truncated, regardless of the stored 96-dpi value or
        // current DPI scale.
        int min_px = MatrixColHeaderMinPx(hwnd, st, c);
        // Column 0 is Mixer In, which the Mixer Out row cannot reach, so
        // it needs no room for a mix selector. Every other column can be
        // a sink of the mixer and must fit one.
        // Only an AGGREGATE column can carry both selectors, so only it
        // pays for the wider label. Charging every column would push the
        // whole matrix out for a case most of them can never be in.
        //
        // COLUMN 0 IS NOT EXEMPT ANY MORE. It was, on the grounds that
        // the Mixer Out row cannot reach Mixer In so no selector could
        // land there - true until an aggregate ROW gained a pair
        // selector, which appears on exactly that cell.
        if (c > 0 || (st && st->m.n_aggregates > 0)) {
            const int mix_px =
                MatrixMixCellMinPx(hwnd, MatrixCellWide(st, 0, c));
            if (min_px < mix_px) min_px = mix_px;
        }
        if (px < min_px) px = min_px;
        g->colW[c] = px;
    }
    if (mx_on) {
        LARGE_INTEGER mx_t1;
        QueryPerformanceCounter(&mx_t1);
        g_mx_geom_ticks += mx_t1.QuadPart - mx_t0.QuadPart;
        g_mx_geom_n++;
        MxProfReport();
    }
}

// Cumulative left edge of column `c` (in content/grid coords). c=0
// returns rowHdrW; c=n_cols returns the right edge of the last col
// (= total content width).
static int MatrixColLeft(const MatrixGeom* g, int c) {
    int x = g->rowHdrW;
    int limit = c;
    if (limit > g->n_cols) limit = g->n_cols;
    for (int i = 0; i < limit; i++) x += g->colW[i];
    return x;
}

static int MatrixContentW(const MatrixGeom* g) {
    return MatrixColLeft(g, g->n_cols);
}

// Which hardware COLUMN does the routing hub currently hold open?
// Returns the column index, or -1 when the hub isn't streaming to any
// device. While the hub owns a device, no other application can open
// it (single kernel iso claim) — the matrix marks that cell so the
// reason is visible instead of mysterious.
// Does the hub currently own the device in column c?
//
// Must be a per-column TEST, not "which single column", because in
// multi-destination mode the hub holds several devices at once.
// dest_hw_key names only one of them, so the older single-column
// version left the other destinations drawn as unclaimed while the hub
// was actively streaming to them — the matrix said the opposite of
// what was happening.
static int MatrixHubOwnsCol(PanelState* st, int c) {
    // THE RULE IS THE MODEL'S (MatrixColHubOwned), so this panel and the
    // Qt app tint the same columns. Kept as a function of `st` because
    // that is what every call site here has.
    return st ? MatrixColHubOwned(&st->m, c) : 0;
}

// A cell is forbidden (rendered grey, ignores clicks) when it would
// express an illegal route:
//   - Mixer Out (r=0) x Mixer In (c=0): the only recursive mixer route.
//   - A virtual's output (row v+1) x its OWN input column (col v+1): a
//     self-loop. Virtual rows are 1..V and virtual-input columns are 1..V,
//     so a self-loop is c in 1..V with (r-1) == (c-1).
//   - Hardware capture row x hardware playback column: device-to-device
//     routing has no engine to carry it (no process hosts that path).
//   - Hardware x VIRTUAL, in either direction: hardware meets the MIXER
//     and nothing else. See below.
//
// A DEVICE'S CAPTURE IS MIXER-ONLY, and the reason is the device clock.
//
// An E-mu box has ONE crystal driving both interfaces: set the rate with
// EU 12 SET_CUR and playback and capture move together. Whoever opens
// an interface clocks the whole box.
//
// Capture therefore reaches the MIXER and nothing else. The hub opens it
// at the bus rate, and a capture ring has no consumer-side rate control,
// so a virtual reading one directly would have to make its DAW accept
// exactly that rate — with no node in the path allowed to convert.
//
// PLAYBACK is a different case and IS allowed direct: `<virtual> -> hw`
// is one clock domain, the virtual's host sets the rate, and the column
// is a single-source radio so exactly one thing ever clocks it.
//
// KNOWN GAP: those two rules are enforced per cell, and a device's two
// interfaces are separate kernel claims, so `<virtual> -> hw` (at the
// host's rate) and `hw in -> Mixer` (at the bus rate) can both be
// ticked on the SAME device. Two processes then SET_CUR one crystal and
// the loser streams at the wrong rate. Both opens SUCCEED, so it fails
// silently rather than cleanly. Nothing guards it yet.
// Digest of the mesh routes' identity + liveness, so the matrix can tell
// when a DIRECT route started or stopped carrying audio. Cheap enough to
// run twice per 250 ms tick, and it avoids storing a parallel copy.
// Digest of what tints the MIXER COLUMN and the Mixer->virtual cells:
// member liveness, and whether each virtual sink has a host taking input.
//
// This is the THIRD thing to be left out of the matrix repaint condition,
// after dest_all_keys and mesh liveness, and it fails the same way every
// time: the cell is painted once at click time - before the hub has
// started the route - and nothing repaints it when it goes live, so the
// tint appears only when something else forces a repaint. The rule is
// simply that everything MatrixCellFlowing reads has to drive the
// invalidate.
unsigned HubMemberSig(const EmusbkHubStatus* h) {
    unsigned sig = (unsigned)h->n_mem_info * 131u + (unsigned)h->n_vin_info;
    int n = h->n_mem_info;
    if (n > EMUSBK_MAX_MIXER_MEMBERS) n = EMUSBK_MAX_MIXER_MEMBERS;
    for (int i = 0; i < n; i++) {
        sig = sig * 31u + (unsigned)h->mem_info[i].live;
        for (const wchar_t* p = h->mem_info[i].name; *p; p++)
            sig = sig * 31u + (unsigned)*p;
    }
    int v = h->n_vin_info;
    if (v > EMUSBK_MAX_DESTINATIONS) v = EMUSBK_MAX_DESTINATIONS;
    for (int i = 0; i < v; i++) {
        sig = sig * 31u + (unsigned)(h->vin_info[i].owner_pid   > 0)
                        + (unsigned)(h->vin_info[i].host_inputs > 0) * 2u;
        for (const wchar_t* p = h->vin_info[i].name; *p; p++)
            sig = sig * 31u + (unsigned)*p;
    }
    return sig;
}

unsigned HubMeshSig(const EmusbkHubStatus* h) {
    unsigned sig = (unsigned)h->n_mesh;
    int n = h->n_mesh;
    if (n > EMUSBK_MAX_MESH_ROWS) n = EMUSBK_MAX_MESH_ROWS;
    for (int i = 0; i < n; i++) {
        sig = sig * 31u + (unsigned)(h->mesh[i].live * 4 + h->mesh[i].kind);
        for (const wchar_t* p = h->mesh[i].dst; *p; p++)
            sig = sig * 31u + (unsigned)*p;
    }
    // And the Vauxes' liveness: it drives their Mixer cells' green.
    int nn = h->n_net_info;
    if (nn > EMUSBK_MAX_VAUX) nn = EMUSBK_MAX_VAUX;
    sig = sig * 31u + (unsigned)nn;
    for (int i = 0; i < nn; i++) {
        sig = sig * 31u + (unsigned)EmuStatusNetPlaying(&h->net_info[i]);
        sig = sig * 31u + (unsigned)EmuStatusListenRateOff(h, &h->net_info[i]);
        sig = sig * 31u + (unsigned)EmuStatusNetInPlaying(h, &h->net_info[i]);
        for (const wchar_t* p = h->net_info[i].col; *p; p++)
            sig = sig * 31u + (unsigned)*p;
    }
    return sig;
}

// Is the direct route (virtual row r -> hardware column c) actually
// streaming right now?
//
// Answered from the hub's published mesh[], which carries every direct
// virtual->hardware route with the same 0/1/2 liveness scale the mixer
// members use. Deliberately NOT inferred from "the device is busy": a
// DAW holding the hardware entry directly would light the cell green for
// a route that is carrying nothing.
int MatrixMeshRouteStreaming(PanelState* st, int r, int c) {
    if (!st || !st->m.hub_valid) return 0;
    if (r < 1 || r - 1 >= st->m.n_virtuals) return 0;
    // AN AGGREGATE COLUMN is matched by NAME, because that is what the
    // hub's mesh row carries for one - the destination label is the
    // aggregate, not the member device it resolved to. Handled before
    // the device lookup below, which would otherwise index past the
    // routable devices and compare against some member's family.
    if (MatrixColIsAggregate(&st->m, c)) {
        const wchar_t* an = st->m.aggregates[c - MatrixAggColFirst(&st->m)].name;
        const wchar_t* sv = st->m.virtuals[r - 1].name;
        int na = st->m.hub.n_mesh;
        if (na > EMUSBK_MAX_MESH_ROWS) na = EMUSBK_MAX_MESH_ROWS;
        for (int i = 0; i < na; i++) {
            if (st->m.hub.mesh[i].kind != 0)  continue;
            if (st->m.hub.mesh[i].live  <  2) continue;
            if (_wcsicmp(st->m.hub.mesh[i].src, sv) != 0) continue;
            if (_wcsicmp(st->m.hub.mesh[i].dst, an) != 0) continue;
            return 1;
        }
        return 0;
    }

    const int dev = c - 1 - st->m.n_virtuals;
    if (dev < 0 || dev >= st->m.n_devs) return 0;

    // The device's NAME, which is what the hub labels its rows with
    // (HubHwKeyLabel): both come from engine/emusbk_devname.h.
    wchar_t fam[48] = L"";
    wcsncpy_s(fam, _countof(fam), st->m.dev_name[dev], _TRUNCATE);
    if (!fam[0]) return 0;
    const wchar_t* vname = st->m.virtuals[r - 1].name;

    int n = st->m.hub.n_mesh;
    if (n > EMUSBK_MAX_MESH_ROWS) n = EMUSBK_MAX_MESH_ROWS;
    for (int i = 0; i < n; i++) {
        if (st->m.hub.mesh[i].kind != 0)  continue;   // 0 = virtual -> hardware
        if (st->m.hub.mesh[i].live  <  2) continue;   // 2 = streaming
        if (_wcsicmp(st->m.hub.mesh[i].src, vname) != 0) continue;
        // The hub labels a hardware destination "<name> DST", and a box
        // in four-channel mode "<name> DST 1/2" or "... DST 3/4" - the
        // pair the route plays (HubHwKeyLabel). Compared exactly against
        // those, not by prefix: "0404 (1)" must not claim "0404 (12)".
        // The undecorated form is still accepted, so a hub from before
        // the DST suffix still matches.
        {
            const wchar_t* d = st->m.hub.mesh[i].dst;
            wchar_t want[64], want12[64], want34[64];
            swprintf(want,   _countof(want),   L"%s DST", fam);
            swprintf(want12, _countof(want12), L"%s DST %s", fam, EmuSinkPairText(0));
            swprintf(want34, _countof(want34), L"%s DST %s", fam, EmuSinkPairText(1));
            if (_wcsicmp(d, want)   != 0 && _wcsicmp(d, want12) != 0 &&
                _wcsicmp(d, want34) != 0 && _wcsicmp(d, fam)    != 0) continue;
        }
        return 1;
    }
    return 0;
}

// Cells that are not part of the routable surface AT ALL, drawn as empty
// space rather than as grey forbidden cells — no border, no tooltip.
//
// Everything a hardware endpoint can touch is the mixer, so its whole
// row is blank but for `Mixer In` and its whole column blank but for
// `Mixer Out`:
//   - hardware row × hardware column — device-to-device, which no
//     process hosts;
//   - hardware × virtual, in either direction — a device is clocked only
//     by the hub (see MatrixCellForbidden).
//
// A grey cell says "this pairing exists and is refused"; blank says "no
// such pairing". These are the second kind, and drawing a whole quadrant
// of grey for them made the matrix look mostly disabled rather than
// mostly simple. The self-route diagonals stay grey: those ARE
// meaningful ("this endpoint cannot feed itself"), and blanking them
// lost that.
static int MatrixCellAbsent(int r, int c, int n_virtuals) {
    // The model's rule (MatrixCellAbsentNv): what is empty space in this
    // grid must be empty space in the Qt one.
    return MatrixCellAbsentNv(r, c, n_virtuals);
}


// THE RULE ITSELF NOW LIVES IN THE MODEL (MatrixCellForbidden in
// model/emusbk_model.c), so this panel and the Qt app on Linux cannot
// drift on which cells are legal - a matrix that disagrees with its
// platform twin is a bug nobody sees until a route silently does
// nothing. The call sites below pass `&st->m` and no n_virtuals: the
// model reads its own.

// Tooltip text for body cell (r, c) — explains what the cell currently
// shows and what a click would do.
// Does this matrix row/column index a device that is bound but not
// currently connected? Rows and columns share the layout: 0 = MixerOut /
// MixerIn, 1..V virtuals, V+1.. hardware in st->m.devs order — and the
// absent ones are appended after the present ones by DevicesEnumerate.
static int MatrixIndexIsDisconnectedDev(const PanelState* st, int idx) {
    if (!st) return 0;
    // AN AGGREGATE INDEX IS NOT A DEVICE INDEX, and the arithmetic below
    // cannot tell: devs[] is partitioned with the routable ones first,
    // so an aggregate's row or column index lands among the aggregated
    // MEMBERS rather than failing. Its cells were then greyed or tinted
    // by whether some unrelated member happened to be plugged in.
    //
    // That is the whole family of aggregate bugs this project keeps
    // finding: a cell mapped to a device without translating first.
    //
    // Bounded by n_devs_routable rather than n_devs for the same reason
    // - only routable devices HAVE a row and a column.
    const int agg_first = 1 + st->m.n_virtuals + st->m.n_devs_routable;
    if (idx >= agg_first) return 0;
    int d = idx - 1 - st->m.n_virtuals;
    return (d >= 0 && d < st->m.n_devs_routable && !st->m.dev_present[d]);
}

// ---------------------------------------------------------------------
// Is audio actually MOVING through this ticked cell, right now?
//
// One answer for every kind of cell, so a green dot means the same thing
// everywhere in the grid. Anything ticked but idle - no host on it, a
// host open but stopped, a route held by a rate clash, a device
// unplugged - draws grey instead. Before this, liveness was only ever
// computed for hardware columns, so an idle "Vasio1 -> Vasio2" and a
// working one looked identical, and whether a tick told you anything
// depended on where in the grid it sat.
//
// Everything is read from the hub's published status. Deliberately NOT
// inferred from "something has the device open": a DAW holding a
// hardware entry directly would light a cell green for a route carrying
// nothing.
static int MatrixCellFlowing(PanelState* st, int r, int c);   // fwd decl

// Does the mix reach anybody? Any ticked Mixer Out cell that is itself
// carrying audio.
//
// Deliberately built out of MatrixCellFlowing rather than out of the
// routing bits: a sink that is ticked but idle - an unplugged device, a
// virtual nobody has open, a bridge with no app on it - is not a
// listener, and those are exactly the distinctions that function already
// makes for the Mixer ROW.
// Is row r, ticked into the Mixer column, streaming into the mix? Matched
// BY NAME against the hub's member list (MatrixRowHubName: the hub's name,
// not a panel rename) - an index would be a cached index into a list that
// compacts.
static int MatrixMixMemberStreaming(PanelState* st, int r) {
    const EmusbkHubStatus* h = &st->m.hub;
    wchar_t rl[64];
    MatrixRowHubName(&st->m, r, rl, _countof(rl));
    int n = h->n_mem_info;
    if (n > EMUSBK_MAX_MIXER_MEMBERS) n = EMUSBK_MAX_MIXER_MEMBERS;
    for (int i = 0; i < n; i++) {
        if (_wcsicmp(h->mem_info[i].name, rl) == 0) return h->mem_info[i].live >= 2;
    }
    return 0;
}

// Do member row r's strip and mix `mix` meet? The strip feeds one mix or
// ALL of them (MixerMixForMember: the strips block the hub sums from, by
// the hub's name). -1 = no answer (no strip yet, block not mapped): counted
// as a meeting, so an unknown never greys a cell that may be live - the
// rule before mixes were looked at. `mix` -1 = any mix.
static int MatrixMixMemberIn(PanelState* st, int r, int mix) {
    if (mix < 0) return 1;
    wchar_t rl[64];
    MatrixRowHubName(&st->m, r, rl, _countof(rl));
    const int m = MixerMixForMember(rl);
    return m < 0 || m == EMUSBK_MIX_ALL || m == mix;
}

// Does anything flow INTO mix `mix` (-1 = any)? Any ticked Mixer In cell
// whose source streams AND whose strip feeds that mix (owner, 2026-12-07:
// a Mixer Out cell is green only with BOTH ends live - before, the hub's
// always-running mix lit every taken sink, a Vaux's above all, with nothing
// in it; and a strip on Mix1 says nothing about a sink playing Mix0).
// Asked of the members directly, NOT through MatrixCellFlowing(r, 0),
// which asks about the listener and would come back here.
static const EmusbkHubVauxInfo* MatrixNetRow(PanelState* st, int c);

static int MatrixMixHasSource(PanelState* st, int mix) {
    if (!st || !st->m.hub_valid) return 0;
    const int n_rows = MatrixRowCount(&st->m);
    for (int r = 1; r < n_rows && r < EMU_MODEL_MATRIX_N; r++) {
        if (st->m.routing[r][0] != 1) continue;          // unticked, or held by a rate clash
        if (MatrixCellForbidden(&st->m, r, 0)) continue;
        if (MatrixIndexIsDisconnectedDev(st, r)) continue;
        if (!MatrixMixMemberIn(st, r, mix)) continue;
        // A Vaux row streams into the mix while its session runs, sound or
        // not: a source only while its input plays (EmuStatusNetInPlaying).
        if (MatrixColIsVaux(&st->m, r) &&
            !EmuStatusNetInPlaying(&st->m.hub, MatrixNetRow(st, r))) continue;
        if (MatrixMixMemberStreaming(st, r)) return 1;
    }
    return 0;
}

// Does mix `mix` (-1 = any) reach a listener? A ticked Mixer Out cell
// playing that mix (its selector, RoutingSinkMixGet - the value the hub's
// HubSinkMixFor reads) that is itself carrying audio.
static int MatrixMixHasListener(PanelState* st, int mix) {
    if (!st) return 0;
    const int n_cols = MatrixColCount(&st->m);
    for (int c = 1; c < n_cols && c < EMU_MODEL_MATRIX_N; c++) {
        if (st->m.routing[0][c] != 1) continue;
        if (mix >= 0 && RoutingSinkMixGet(&st->m, c) != mix) continue;
        if (MatrixCellFlowing(st, 0, c)) return 1;
    }
    return 0;
}

// ---- VAUXES (docs/vaux-plan.md) -----------------------------------
// The hub's agent row for Vaux `c` (a row or a column index: they are
// the same), by its id net_<name>; NULL when the hub runs no agent for it
// (EmuStatusNetState says what that means). The input half is net_in[] at
// the same index.
static const EmusbkHubVauxInfo* MatrixNetRow(PanelState* st, int c) {
    if (!st || !st->m.hub_valid || !MatrixColIsVaux(&st->m, c)) return NULL;
    wchar_t key[100];
    swprintf(key, _countof(key), EMUSBK_NET_COL_PREFIX_W L"%ls",
             st->m.vaux[c - MatrixNetColFirst(&st->m)]);
    return EmuStatusNetRow(&st->m.hub, key);
}

static const EmusbkHubVauxIn* MatrixNetIn(PanelState* st, int c) {
    const EmusbkHubVauxInfo* r = MatrixNetRow(st, c);
    return r ? &st->m.hub.net_in[r - st->m.hub.net_info] : NULL;
}

// Vaux `c`'s far side (EMUSBK_VAUX_MODE_*): a Netplay, a device of this
// computer, or a hub that connects here (listening).
static int MatrixNetMode(PanelState* st, int c) {
    EmuVauxCfg cfg;
    return VauxGet(st->m.vaux[c - MatrixNetColFirst(&st->m)], &cfg) ? (int)cfg.mode
                                                                     : (int)EMUSBK_VAUX_MODE_NETWORK;
}

// Where Vaux `c` connects: the Netplay, or this computer; its output and
// input, the latency.
static void MatrixVauxWhere(PanelState* st, int c, wchar_t* out, size_t cch) {
    EmuVauxCfg cfg;
    wchar_t lat[40];
    if (!VauxGet(st->m.vaux[c - MatrixNetColFirst(&st->m)], &cfg)) cfg.host[0] = L'\0';
    else if (cfg.mode == EMUSBK_VAUX_MODE_LISTEN) {
        // The hub's port, or who connected; the latency is the other Vaux's.
        wchar_t w[160], note[200];
        if (!st->m.hub_valid) {
            wcsncpy_s(w, _countof(w), L"the audio service is not running", _TRUNCATE);
            note[0] = L'\0';
        } else {
            EmuStatusListenText(&st->m.hub, MatrixNetRow(st, c), w, _countof(w),
                                note, _countof(note));
        }
        swprintf(out, cch, L"Listening: another computer's Vaux connects here\n%s%s%s", w,
                 note[0] ? L"\n" : L"", note);
        return;
    } else if (cfg.mode == EMUSBK_VAUX_MODE_LOCAL) {
        if (cfg.latency_ms) swprintf(lat, _countof(lat), L"%lu ms", (unsigned long)cfg.latency_ms);
        else                wcsncpy_s(lat, _countof(lat), L"the default", _TRUNCATE);
        swprintf(out, cch, L"This computer\nOutput: %s\nInput: %s\nLatency: %s",
                 !cfg.endpoint[0]      ? L"the system default" :
                 cfg.endpoint_name[0]  ? cfg.endpoint_name : cfg.endpoint,
                 !cfg.input[0]         ? L"the system default" :
                 cfg.input_name[0]     ? cfg.input_name : cfg.input,
                 lat);
        return;
    }
    if (!cfg.host[0]) {
        wcsncpy_s(out, cch, L"No Netplay address yet \x2014 click its name, then "
                  L"Edit endpoint.", _TRUNCATE);
        return;
    }
    if (cfg.latency_ms) swprintf(lat, _countof(lat), L"%lu ms", (unsigned long)cfg.latency_ms);
    else                wcsncpy_s(lat, _countof(lat), L"the default", _TRUNCATE);
    swprintf(out, cch, L"Netplay at %s:%lu\nOutput: %s\nInput: %s\nLatency: %s",
             cfg.host, (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT),
             !cfg.endpoint[0]      ? L"the Netplay's default" :
             cfg.endpoint_name[0]  ? cfg.endpoint_name : cfg.endpoint,
             !cfg.input[0]         ? L"the Netplay's default" :
             cfg.input_name[0]     ? cfg.input_name : cfg.input,
             lat);
}

// Its state, with the numbers while it streams: the output (what its
// column sends), then the input (what its row receives).
static void MatrixVauxState(PanelState* st, int c, wchar_t* out, size_t cch) {
    if (!st->m.hub_valid) {
        wcsncpy_s(out, cch, L"the audio service is not running", _TRUNCATE);
        return;
    }
    const EmusbkHubVauxInfo* r = MatrixNetRow(st, c);
    const EmusbkHubVauxIn*   q = MatrixNetIn(st, c);
    const int local = MatrixNetMode(st, c);          // the mode: EmuStatusNetStateFor's
    if (r && r->state == EMUSBK_HUB_NET_STREAMING) {
        int o = swprintf(out, cch, L"%d Hz", r->rate);
        if (o > 0 && r->remote_state && local == (int)EMUSBK_VAUX_MODE_LISTEN) {
            // No Player reports back to a listening Vaux: what was sent only.
            o += swprintf(out + o, cch - o, L"\nOutput: %s \x2014 %u packets sent",
                          EmuStatusNetStateFor(r, local), r->packets);
        } else if (o > 0 && r->remote_state) {
            o += swprintf(out + o, cch - o, L"\nOutput: %s \x2014 %u packets sent, %u lost, "
                          L"%u underruns, servo %+d ppm",
                          EmuStatusNetStateFor(r, local), r->packets, r->remote_lost,
                          r->remote_underruns, r->remote_ppm);
        }
        if (o > 0 && q && q->on) {
            swprintf(out + o, cch - o, L"\nInput: %s \x2014 %u packets in, %u lost, "
                     L"%u underruns, servo %+d ppm",
                     q->state == EMUNET_ST_PLAYING ? L"playing" : L"buffering",
                     q->packets, q->lost, q->underruns, q->servo_ppm);
        }
    } else {
        wcsncpy_s(out, cch, EmuStatusNetStateFor(r, local), _TRUNCATE);
    }
}

// A Vaux's column header: what it is, where it connects, how it is doing.
static void MatrixBuildNetHeaderTip(PanelState* st, int c, wchar_t* out, size_t cch) {
    wchar_t where[400], state[300];
    MatrixVauxWhere(st, c, where, _countof(where));
    if (MatrixNetRow(st, c)) MatrixVauxState(st, c, state, _countof(state));
    else wcsncpy_s(state, _countof(state), L"not routed \x2014 tick a cell on its row or column",
                   _TRUNCATE);
    swprintf(out, cch,
             L"Vaux %s: %s\n\n%s\n\n"
             L"State: %s\n\n"
             L"Click the name to select it for Edit or Delete endpoint.",
             st->m.vaux[c - MatrixNetColFirst(&st->m)],
             MatrixNetMode(st, c) == (int)EMUSBK_VAUX_MODE_LOCAL
                 ? L"an audio device of this computer, both ways - its column "
                   L"plays on it, its row is what it records."
             : MatrixNetMode(st, c) == (int)EMUSBK_VAUX_MODE_LISTEN
                 ? L"listening, both ways - its column plays on the computer that "
                   L"connects here, its row is what that computer sends."
                 : L"a Netplay on another computer, both ways - its column "
                   L"plays there, its row is that computer's input.",
             where, state);
}

static int MatrixCellFlowing(PanelState* st, int r, int c) {
    if (!st || !st->m.routing[r][c]) return 0;
    if (st->m.routing[r][c] == 2)    return 0;   // held by a rate clash
    // A FORBIDDEN CELL CARRIES NOTHING, whatever the table says. The
    // table is loaded straight from the registry, and the registry can
    // hold a tick in a cell that is forbidden today - a layout from an
    // older build, a column renumbered by a deleted virtual, a hand
    // edit. The branches below index virtuals[] by row or column on the
    // assumption that the cell is one the click path would have allowed;
    // a stale hardware-row x hardware-column tick met that assumption
    // with virtuals[c - 1] for a hardware column, reading past the live
    // entries and, with enough columns, past the array (audit P4). The
    // click path refuses these cells; so does this.
    if (MatrixCellForbidden(st ? &st->m : NULL, r, c)) return 0;
    if (MatrixIndexIsDisconnectedDev(st, r) ||
        MatrixIndexIsDisconnectedDev(st, c)) return 0;
    if (!st->m.hub_valid)            return 0;

    const int nv = st->m.n_virtuals;
    const EmusbkHubStatus* h = &st->m.hub;

    // A LISTENING Vaux's column whose source runs at another rate than the
    // session's sends nothing (EmuStatusListenRateOff): no cell into it is
    // green, whatever feeds it. Its tooltip and the Status tab say why.
    if (MatrixColIsVaux(&st->m, c) && EmuStatusListenRateOff(h, MatrixNetRow(st, c))) return 0;
    // A Vaux's ROW carries audio only while its input plays (packets arrive,
    // EmuStatusNetInPlaying): a far side that stopped sending leaves the
    // session, and a box fed from the row, running on silence - not green.
    if (r >= 1 && MatrixColIsVaux(&st->m, r) &&
        !EmuStatusNetInPlaying(h, MatrixNetRow(st, r))) return 0;

    // ---- Mixer column: a source feeding the mixer sum ----------------
    //
    // Matched BY NAME against the hub's member list, which labels a
    // virtual by its name and a device by its own name ("0404 (2)") -
    // MatrixRowHubName, not the header, which may show a panel rename.
    // Matching by index would be a cached index into a
    // list that compacts, which has bitten this project repeatedly.
    if (c == 0) {
        // THE MIX MUST REACH A LISTENER, or this cell is not carrying
        // audio to anywhere - and that is the question the tint asks.
        //
        // Without this it read the capture RING, which every consumer of
        // that device shares: recording from a bridge fed by the same
        // source lit this cell too, from two cells away, with the mix
        // itself going nowhere. A green cell has to mean "a listener at
        // the end of THIS path", never "a neighbour started the ring".
        //
        // Asked of the Mixer ROW, which is the same question one step
        // further on, so there is one definition of "the mix reaches
        // somewhere" rather than two that agree today. The recursion is
        // exactly one level deep and cannot loop: row 0 x column 0 is a
        // forbidden cell, so the branch below never asks about this one.
        //
        // The listener must play THIS member's mix: a strip on Mix1 with
        // only Mix0 routed is summed into a bus nobody hears. ALL, or a
        // strip the panel cannot see, takes any mix (MatrixMixMemberIn).
        {
            wchar_t rl[64];
            MatrixRowHubName(&st->m, r, rl, _countof(rl));
            int mix = MixerMixForMember(rl);
            if (mix == EMUSBK_MIX_ALL) mix = -1;
            if (!MatrixMixHasListener(st, mix)) return 0;
        }

        // The hub's name for the row, not the header's: a box renamed in
        // the panel keeps its own name in the hub's member list.
        return MatrixMixMemberStreaming(st, r);
    }

    // ---- Mixer row: the mix reaching a destination -------------------
    if (r == 0) {
        // BOTH ENDS (owner, 2026-12-07): the hub runs the mix whether
        // anything feeds it or not, so a sink taking it says nothing flows.
        // Something must stream into the mix first - into the mix THIS
        // sink plays (its selector), not just into any of the four.
        if (!MatrixMixHasSource(st, RoutingSinkMixGet(&st->m, c))) return 0;
        // A Vaux: green once its Player is PLAYING the mix.
        if (MatrixColIsVaux(&st->m, c)) return EmuStatusNetPlaying(MatrixNetRow(st, c));
        if (c - 1 >= nv) return MatrixHubOwnsCol(st, c);   // hardware
        // A virtual destination: its host must have the endpoint open
        // AND have created input channels. An open host that never made
        // any receives nothing, and counting it would claim the mix has
        // a listener it does not have.
        const wchar_t* vn = st->m.virtuals[c - 1].name;
        int n = h->n_vin_info;
        if (n > EMUSBK_MAX_DESTINATIONS) n = EMUSBK_MAX_DESTINATIONS;
        for (int i = 0; i < n; i++) {
            if (_wcsicmp(h->vin_info[i].name, vn) == 0) {
                return h->vin_info[i].owner_pid > 0 &&
                       h->vin_info[i].host_inputs > 0;
            }
        }
        return 0;
    }

    // ---- hardware / aggregate capture row -> endpoint column ---------
    if (r - 1 >= nv) {
        if (c - 1 >= nv) return 0;   // not a virtual column: nothing to read
        wchar_t rl[64];
        MatrixRowHubName(&st->m, r, rl, _countof(rl));   // the hub's, as above
        const wchar_t* dst = st->m.virtuals[c - 1].name;

        // The mesh row's own liveness already answers "is anyone
        // recording at the far end" - the hub builds it from the same
        // predicate that decides whether to claim the device, so this
        // cell and that decision cannot disagree.
        int n = h->n_mesh;
        if (n > EMUSBK_MAX_MESH_ROWS) n = EMUSBK_MAX_MESH_ROWS;
        for (int i = 0; i < n; i++) {
            if (h->mesh[i].kind != 2) continue;      // 2 = capture -> virtual
            if (h->mesh[i].live <  2) continue;
            if (_wcsicmp(h->mesh[i].dst, dst) != 0) continue;
            // The hub labels a capture source "<name> SRC" and `rl` is the
            // bare name ("0404 (2)"; both from engine/emusbk_devname.h).
            //
            // Was a PREFIX compare, which had the same flaw the
            // destination match just showed: "0404 (1)" is a prefix of
            // "0404 (12) SRC", so it could light another box's cell.
            // Exact against the decorated form instead, with the bare
            // form accepted for a hub built before the suffix.
            {
                wchar_t want[64];
                swprintf(want, _countof(want), L"%s SRC", rl);
                if (_wcsicmp(h->mesh[i].src, want) != 0 &&
                    _wcsicmp(h->mesh[i].src, rl)   != 0) continue;
            }
            return 1;
        }
        return 0;
    }

    // ---- virtual row -> hardware column: a direct playback route -----
    if (c - 1 >= nv) return MatrixMeshRouteStreaming(st, r, c);

    // ---- virtual row -> virtual column: the peer-to-peer bridge ------
    // Only a virtual row and a virtual column get here: row 0, column 0
    // and the hardware rows and columns all returned above. Said again
    // here so the indexing does not rest on the order of those branches.
    if (r < 1 || r > nv || c < 1 || c > nv) return 0;
    {
        const wchar_t* src = st->m.virtuals[r - 1].name;
        const wchar_t* dst = st->m.virtuals[c - 1].name;
        int n = h->n_mesh;
        if (n > EMUSBK_MAX_MESH_ROWS) n = EMUSBK_MAX_MESH_ROWS;
        for (int i = 0; i < n; i++) {
            if (h->mesh[i].kind != 1) continue;      // 1 = virtual -> virtual
            if (h->mesh[i].live <  2) continue;
            if (_wcsicmp(h->mesh[i].src, src) != 0) continue;
            if (_wcsicmp(h->mesh[i].dst, dst) != 0) continue;
            return 1;
        }
    }
    return 0;
}

// The line that explains the mix selector, for any routed Mixer Out
// cell. One wording, used by the hardware and the virtual branch alike.
static void MatrixMixTipLine(PanelState* st, int c,
                             wchar_t* out, size_t cch) {
    swprintf(out, cch,
             L"\n\nMix%d goes out here \x2014 click the label to send a "
             L"different mix. The dot is the route; the label is which "
             L"mix travels it.",
             RoutingSinkMixGet(&st->m, c));
}

// RULE A (CLAUDE2.md): does row/column `idx` name a box or an aggregate a
// HOST has open on its own ASIO entry? Then the hub yields it, and every
// route on it is kept but PAUSED until the host lets go - drawn pale red
// like a disconnected box's, said in the tooltip. Clicks are not refused:
// a route set now simply waits.
//
// The hub's own questions, so the Router and the hub cannot disagree: the
// box's held signal (EmuBoxHeldByHost) and the aggregate's gate
// (EmuAggregateHeldByHost, the shared library's - the same function the hub
// calls; until suite split 5b-3 the panel reached it through a DLL export).
// `what` / `who` may be NULL - the paint path asks only the signal; the
// tooltip gets the name as shown and the program (named while it streams,
// "a program" while it only has the entry open).
static int MatrixIndexHeldByHost(PanelState* st, int idx,
                                 wchar_t* what, size_t what_cch,
                                 wchar_t* who, size_t who_cch) {
    if (!st) return 0;
    const int d = idx - 1 - st->m.n_virtuals;
    DWORD pid = 0;
    if (d >= 0 && d < st->m.n_devs_routable && d < MAX_DEVS &&
        idx < MatrixAggColFirst(&st->m)) {
        if (!st->m.dev_present[d] ||
            !EmuBoxHeldByHostHash(InstanceIdHash(st->m.devs[d].instance_id))) {
            return 0;
        }
        if (what) wcsncpy_s(what, what_cch, st->m.dev_label[d], _TRUNCATE);
        if (who && st->shared_views[d]) {
            pid = (DWORD)EmuReadPid(st->shared_views[d]->owner_pid);
        }
    } else if (MatrixColIsAggregate(&st->m, idx)) {
        const wchar_t* name = st->m.aggregates[idx - MatrixAggColFirst(&st->m)].name;
        if (!EmuAggregateHeldByHost(name)) return 0;
        if (what) wcsncpy_s(what, what_cch, name, _TRUNCATE);
        if (who) AggregateLiveState(name, NULL, NULL, &pid);
    } else {
        return 0;
    }
    if (who && !(pid && PidToExeBasename(pid, who, who_cch))) {
        wcsncpy_s(who, who_cch, L"a program", _TRUNCATE);
    }
    return 1;
}

// A digest of which row/column indices are held (MatrixIndexHeldByHost),
// for the repaint condition (HubStatusTick): everything the paint reads
// has to drive the invalidate.
unsigned MatrixHeldSig(PanelState* st) {
    if (!st) return 0;
    unsigned sig = 2166136261u;
    const int n = MatrixColCount(&st->m);
    for (int i = 1 + st->m.n_virtuals; i < n; i++) {
        sig = (sig ^ (unsigned)(MatrixIndexHeldByHost(st, i, NULL, 0, NULL, 0) + 1)) * 16777619u;
    }
    return sig;
}

static void MatrixBuildCellTip(PanelState* st, int r, int c,
                               wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    if (!st) { out[0] = L'\0'; return; }
    wchar_t rl[64], cl[64];
    MatrixRowHeaderText(&st->m, r, rl, _countof(rl));
    MatrixColHeaderText(&st->m, c, cl, _countof(cl));
    int nv = st->m.n_virtuals;

    // The hardware area is drawn as empty space, so it must not
    // answer as a cell either: a tooltip popping up over blank canvas
    // reads as a rendering fault. Empty text suppresses the tip - the
    // caller starts the buffer empty for exactly this case.
    if (MatrixCellAbsent(r, c, nv)) { out[0] = L'\0'; return; }

    // A ticked route on what a host holds on its own entry (rule A): kept,
    // paused, and back by itself when the host lets go.
    if (st->m.routing[r][c]) {
        wchar_t what[96], who[80];
        if (MatrixIndexHeldByHost(st, r, what, _countof(what), who, _countof(who)) ||
            MatrixIndexHeldByHost(st, c, what, _countof(what), who, _countof(who))) {
            _snwprintf_s(out, cch, _TRUNCATE,
                         L"%s \x2192 %s\n\n"
                         L"PAUSED - %s has %s open through its own ASIO entry.\n"
                         L"The route is kept and starts again when it closes.",
                         rl, cl, who, what);
            return;
        }
    }

    // A ticked route to or from hardware that is not plugged in. The
    // setting is kept deliberately — it comes back the moment the device
    // does — but nothing is flowing, and without saying so a checked box
    // that does nothing is indistinguishable from a fault.
    if (st->m.routing[r][c] &&
        (MatrixIndexIsDisconnectedDev(st, r) ||
         MatrixIndexIsDisconnectedDev(st, c))) {
        swprintf(out, cch,
                 L"%s \x2192 %s\n\n"
                 L"INACTIVE - the device is disconnected.\n"
                 L"The routing is kept and resumes when it is connected "
                 L"again. Use Forget device on the Devices tab to drop it "
                 L"for good.", rl, cl);
        return;
    }

    // SUSPENDED: ticked, but held because the device's two directions
    // would need two different rates from one crystal. Checked BEFORE the
    // ordinary route tips, since the cell looks routed and is not.
    if (st && st->m.routing[r][c] == 2) {
        const int dev = MatrixCellDevice(&st->m, r, c, NULL);
        int v_row = -1, vr = 0, bus = 0;
        MatrixDeviceClash(&st->m, dev, &v_row, &vr, &bus, NULL);
        const wchar_t* vn = (v_row > 0) ? st->m.virtuals[v_row - 1].name
                                        : L"the source";
        swprintf(out, cch,
                 L"%s → %s\n\n"
                 L"HELD — input and output of one device must run at "
                 L"the same rate.\n\n"
                 L"%s is playing to this device at %d Hz, while its input "
                 L"is being captured at %d Hz. The device has ONE clock "
                 L"and cannot do both, so the route you ticked LAST is "
                 L"held "
                 L"rather than fighting for it — the one that was "
                 L"already working keeps working.\n\n"
                 L"Change the rate in the application feeding %s, or the "
                 L"Mixer bus rate, so the two agree. This route then "
                 L"resumes on its own.", rl, cl, vn, vr, bus, vn);
        return;
    }

    if (MatrixCellForbidden(st ? &st->m : NULL, r, c)) {
        if (r == 0 && c == 0) {
            wcsncpy_s(out, cch,
                L"Blocked: the mixer output cannot feed the mixer input\n"
                L"(that would be a feedback loop).", _TRUNCATE);
        } else if (r >= 1 && c >= 1 && c <= nv && (r - 1) == (c - 1)) {
            swprintf(out, cch,
                L"Blocked: %s cannot feed its own input (self-loop).", rl);
        } else if (r >= 1 && MatrixColIsVaux(&st->m, r)) {
            // MatrixCellForbidden's one Vaux rule: its input straight
            // into an AGGREGATE is not built yet (a box is).
            swprintf(out, cch,
                L"What %s receives cannot go straight to %s yet.\n"
                L"Tick %s into Mixer, then send the Mixer to %s.", rl, cl, rl, cl);
        }
        // No else: every remaining forbidden cell lives in the hardware
        // area, which is drawn as empty space and returned above with no
        // tip at all.
        return;
    }
    // Mixer Out → a VAUX: the mix over the network to a Player. Before
    // the hardware branch below, whose column test it would also meet.
    if (r == 0 && MatrixColIsVaux(&st->m, c)) {
        wchar_t where[400];
        MatrixVauxWhere(st, c, where, _countof(where));
        if (st->m.routing[r][c]) {
            wchar_t state[200];
            MatrixVauxState(st, c, state, _countof(state));
            swprintf(out, cch, L"Mixer \x2192 %s: %s\n\n%s\nClick the dot to remove.",
                     cl, state, where);
            wchar_t mixline[192];
            MatrixMixTipLine(st, c, mixline, _countof(mixline));
            wcsncat_s(out, cch, mixline, _TRUNCATE);
        } else {
            swprintf(out, cch, L"Click to send the mix to %s.\n\n%s", cl, where);
        }
        return;
    }
    // Mixer Out → hardware: the hub OWNS the device while this is
    // checked (it streams the mix there with no DAW involved), so no
    // other app can open that device. Spell that out — a silently
    // claimed device is otherwise very hard to explain.
    if (r == 0 && c > nv) {
        if (st->m.routing[r][c]) {
            const wchar_t* state = L"configured (hub starting or device busy)";
            if (MatrixHubOwnsCol(st, c)) {
                state = L"STREAMING now - the hub holds this device";
            } else if (st->m.hub_valid &&
                       st->m.hub.pump_state == EMUSBK_HUB_PUMP_DEV_ABSENT) {
                state = L"device not connected";
            }
            swprintf(out, cch,
                L"Mixer \x2192 %s: %s.\n"
                L"While checked, the panel streams the mix to this device "
                L"and no other app can open it directly.\nClick the dot to "
                L"remove.",
                cl, state);
            {
                wchar_t mixline[192];
                MatrixMixTipLine(st, c, mixline, _countof(mixline));
                wcsncat_s(out, cch, mixline, _TRUNCATE);
            }
        } else {
            swprintf(out, cch,
                L"Click to send the mix to %s.\n"
                L"The panel then holds this device (other apps cannot open "
                L"it directly) and must stay running.", cl);
        }
        return;
    }
    // Virtual row → hardware column. These are MUTUALLY EXCLUSIVE — one
    // hardware output per virtual — and the cell looks identical to the
    // Mixer out row's, where several ARE allowed. Same widget, two rules,
    // so the tooltip has to carry the difference.
    if (r >= 1 && r - 1 < nv && c > nv) {
        const int n_cols = 1 + nv + st->m.n_devs_routable;
        int other = -1;
        for (int c2 = 1 + nv; c2 < n_cols; c2++) {
            if (c2 != c && st->m.routing[r][c2]) { other = c2; break; }
        }
        if (st->m.routing[r][c]) {
            swprintf(out, cch,
                L"Active route: %s \x2192 %s.\n"
                L"One hardware output per virtual \x2014 picking another "
                L"moves it.\nFor several devices at once use "
                L"the Mixer column and row.\nClick to remove.", rl, cl);
        } else if (other >= 0) {
            wchar_t ol[64];
            MatrixColHeaderText(&st->m, other, ol, _countof(ol));
            swprintf(out, cch,
                L"Click to MOVE %s's output from %s to %s.\n"
                L"A virtual drives only one device: two direct outputs have "
                L"no drift correction and slowly slip apart.\n"
                L"For several at once, use the Mixer column and row.",
                rl, ol, cl);
        } else {
            swprintf(out, cch,
                L"Click to route %s \x2192 %s.\n"
                L"One hardware output per virtual. For several devices at "
                L"once, tick %s into Mixer and route the Mixer row to each.",
                rl, cl, rl);
        }
        return;
    }
    if (st->m.routing[r][c]) {
        swprintf(out, cch,
            L"Active route: %s \x2192 %s.\n%s",
            rl, cl,
            // Only a Mixer Out cell has a second control in it,
            // so only there does the dot need naming.
            (r == 0) ? L"Click the dot to remove it."
                     : L"Click to remove it.");
        if (r == 0 && c > 0) {
            wchar_t mixline[192];
            MatrixMixTipLine(st, c, mixline, _countof(mixline));
            wcsncat_s(out, cch, mixline, _TRUNCATE);
        }
        return;
    }
    int kind = MatrixCellCycleKind(&st->m, r, c);
    if (kind == 1) {
        swprintf(out, cch,
            L"Reverse of the active route %s \x2192 %s.\n"
            L"Click to FLIP the direction (becomes %s \x2192 %s).",
            cl, rl, rl, cl);
        return;
    }
    if (kind == 2) {
        swprintf(out, cch,
            L"Blocked: %s \x2192 %s would close a feedback loop\n"
            L"through the existing routes.", rl, cl);
        return;
    }
    if (c == 0) {
        swprintf(out, cch,
            L"Click to add %s to the mixer sum.\n"
            L"The mix plays wherever the Mixer row routes to.", rl);
        return;
    }
    swprintf(out, cch,
        L"Click to route %s \x2192 %s.\n"
        L"Each destination has one source - this replaces %s's current one.",
        rl, cl, cl);
}

// Minimum pixel width needed to draw column c's header text in full,
// using the parent dialog's font + a small margin. Returned value
// includes left/right cell padding so the label never visually kisses
// the grid lines.
static int MatrixColHeaderMinPx(HWND hwnd, PanelState* st, int c) {
    wchar_t lbl[64] = L"";
    MatrixColHeaderText(&st->m, c, lbl, _countof(lbl));
    if (!lbl[0]) return 0;
    UINT dpi = GetWindowDpi(hwnd);
    int pad = MulDiv(12, (int)dpi, 96);    // 6 dlu each side
    HDC hdc = GetDC(hwnd);
    if (!hdc) return pad;
    HFONT font = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
    HFONT old  = font ? (HFONT)SelectObject(hdc, font) : NULL;
    SIZE sz = {0};
    GetTextExtentPoint32W(hdc, lbl, (int)wcslen(lbl), &sz);
    if (old) SelectObject(hdc, old);
    ReleaseDC(hwnd, hdc);
    return sz.cx + pad;
}

// Default width for the row-header (1st) column: wide enough to fit the
// widest row label - "Mixer Out" plus every virtual name - with the same
// padding the column headers use. Clamped to the row-header min/max. Lets the
// column adapt to "Mixer Out" instead of a fixed guess. Pixels (DPI-scaled).
static int MatrixRowHdrMinPx(HWND hwnd, PanelState* st) {
    UINT dpi = GetWindowDpi(hwnd);
    int pad = MulDiv(12, (int)dpi, 96);    // 6 dlu each side
    HDC hdc = GetDC(hwnd);
    if (!hdc) return MulDiv(kMatrix_RowHdrW96, (int)dpi, 96);   // fallback
    HFONT font = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
    HFONT old  = font ? (HFONT)SelectObject(hdc, font) : NULL;
    // st is NULL before GWLP_USERDATA is set; the model helpers answer
    // for a NULL model.
    const EmuModel* m = st ? &st->m : NULL;
    // EVERY row the paint draws, the aggregates' included (MatrixRowCount):
    // counting only Mixer Out, the virtuals and the boxes left an aggregate's
    // name out of the fit, and it was the one cut off.
    int n_rows = MatrixRowCount(m);
    if (n_rows > EMU_MODEL_MATRIX_N) n_rows = EMU_MODEL_MATRIX_N;
    int maxw = 0;
    for (int r = 0; r < n_rows; r++) {
        wchar_t lbl[64];
        MatrixRowHeaderText(m, r, lbl, _countof(lbl));
        if (!lbl[0]) continue;
        SIZE sz = {0};
        GetTextExtentPoint32W(hdc, lbl, (int)wcslen(lbl), &sz);
        if (sz.cx > maxw) maxw = sz.cx;
    }
    if (old) SelectObject(hdc, old);
    ReleaseDC(hwnd, hdc);
    int px = maxw + pad;
    int minpx = MulDiv(MATRIX_ROWHDR_W_MIN_96, (int)dpi, 96);
    int maxpx = MulDiv(MATRIX_ROWHDR_W_MAX_96, (int)dpi, 96);
    if (px < minpx) px = minpx;
    if (px > maxpx) px = maxpx;
    return px;
}

// checked: 0 = off, 1 = active route, 2 = CONFIGURED BUT NOT IN FORCE.
//
// State 2 exists for the "Mixer Out -> hardware" cell while the hub is not
// actually holding that device. The tick then means intent, not ownership:
// the device is free, another app can take it, and the mix will not reach
// hardware until the hub can claim it. Drawing that identically to a live
// route was actively misleading, so it renders grey instead of green.
// Is this cell a SINK OF THE MIXER - a Mixer Out row cell that is
// routed? Only those carry a mix selector.
static int MatrixCellIsMixSink(int row, int col, int checked) {
    return row == 0 && col > 0 && checked;
}

// Does this cell carry a PAIR selector? Any routed cell in an aggregate
// column - the mixer's, a virtual's or a bridge's alike, because all
// three land on the same box and the choice belongs to the box.
static int MatrixCellIsPairSink(PanelState* st, int row, int col,
                                int checked) {
    (void)row;
    // THE COUNT DECIDES, not the kind of column.
    //
    // This tested `MatrixColIsAggregate` as well, from when an aggregate
    // was the only thing with more than one pair. RoutingSinkPairCount
    // now answers for a 4-channel DEVICE too, and leaving the extra
    // test in meant the count was computed, was right, and was then
    // thrown away - the selector simply never appeared on a device.
    return checked && st && RoutingSinkPairCount(&st->m, col) > 1;
}

// Does this cell carry a SOURCE pair selector? Any routed cell in an
// aggregate ROW - into the mixer, a virtual or a bridge alike, because
// all three read the same capture and the choice belongs to the box.
static int MatrixCellIsPairSrc(PanelState* st, int row, int col,
                               int checked) {
    (void)col;
    // The count decides, not the kind of row - the same correction the
    // sink predicate needed.
    return checked && st && RoutingSrcPairCount(&st->m, row) > 1;
}

// The text beside the dot. `Mix0`, `1/2`, or both when a Mixer Out cell
// happens to feed an aggregate - one label rather than two controls,
// because two would not fit a matrix cell and a menu can carry both.
static void MatrixCellSelectorText(PanelState* st, int row, int col,
                                   int checked, wchar_t* out, size_t cch) {
    const int has_mix  = MatrixCellIsMixSink(row, col, checked);
    const int has_src  = MatrixCellIsPairSrc(st, row, col, checked);
    const int has_pair = has_src ||
                         MatrixCellIsPairSink(st, row, col, checked);
    // A cell is never both: an aggregate row can only meet the mixer or
    // an endpoint COLUMN, and an aggregate column only a non-aggregate
    // row - aggregate x aggregate is a forbidden cell.
    const int pair = has_src  ? RoutingSrcPairGet(&st->m, row)
                   : has_pair ? RoutingSinkPairGet(&st->m, col) : 0;
    if (has_mix && has_pair) {
        // `+`: the mixer mirrors to more pairs than this one, the lowest
        // (MatrixPairMirrors); the menu says which.
        const unsigned mk = RoutingSinkPairMaskGet(&st->m, col);
        swprintf(out, cch, L"Mix%d %d/%d%s", RoutingSinkMixGet(&st->m, col),
                 pair * 2 + 1, pair * 2 + 2, (mk & (mk - 1u)) ? L"+" : L"");
    } else if (has_mix) {
        swprintf(out, cch, L"Mix%d", RoutingSinkMixGet(&st->m, col));
    } else if (has_pair) {
        swprintf(out, cch, L"%d/%d", pair * 2 + 1, pair * 2 + 2);
    } else {
        out[0] = L'\0';
    }
}

// MIRRORING (owner, 2026-10-30): the MIXER's cell into an aggregate ticks
// any number of pairs - the same mix out of several boxes. Only the mixer:
// a direct route (a virtual's, a bridge's) packs the program's audio into
// one box with no converter, so it keeps one pair
// (EmuAggregateSinkPairMask).
static int MatrixPairMirrors(PanelState* st, int row, int col) {
    return row == 0 && st && MatrixColIsAggregate(&st->m, col);
}

// Distance from (px, py) to the segment (ax, ay)-(bx, by).
static double MatrixSegDist(double px, double py, double ax, double ay,
                            double bx, double by) {
    const double vx = bx - ax, vy = by - ay;
    double t = ((px - ax) * vx + (py - ay) * vy) / (vx * vx + vy * vy);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    const double dx = px - (ax + t * vx), dy = py - (ay + t * vy);
    return sqrt(dx * dx + dy * dy);
}

// A mix's menu mark (owner, 2026-12-07: the Mac's menus put the mix's
// colour before its name): a 32-bit premultiplied bitmap two `side`
// squares wide - the TICK in the left square when `ticked`, the mix's dot
// (diameter `d`) in the right one, both smoothed. The tick is drawn here
// rather than by MF_CHECKED because a themed menu shows an item's bitmap
// IN PLACE of its tick: with both, the current mix lost its tick
// (measured). Caller deletes it once the menu is gone.
static HBITMAP MatrixMixDotBitmap(int mix, int ticked, int side, int d) {
    const int w = 2 * side;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -side;          // top-down
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    HBITMAP bmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) return bmp;
    const unsigned c = EmuMixColorRgb(mix);
    const double s  = side / 16.0;                  // the tick is laid out on 16
    const double cx = side + side / 2.0, cy = side / 2.0, rad = d / 2.0;
    const double half = 0.8 * s;                    // the tick's half stroke
    unsigned* px = (unsigned*)bits;
    for (int y = 0; y < side; y++) {
        for (int x = 0; x < w; x++) {
            const double fx = x + 0.5, fy = y + 0.5;
            double a = 0;
            unsigned rgb = 0;
            if (x >= side) {
                a = rad + 0.5 - sqrt((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
                rgb = c;
            } else if (ticked) {
                const double d1 = MatrixSegDist(fx, fy, 3.5 * s, 8.5 * s, 6.5 * s, 11.5 * s);
                const double d2 = MatrixSegDist(fx, fy, 6.5 * s, 11.5 * s, 12.5 * s, 4.5 * s);
                a = half + 0.5 - (d1 < d2 ? d1 : d2);
                rgb = 0x202020u;                    // the menu's text
            }
            if (a < 0) a = 0;
            if (a > 1) a = 1;
            const unsigned A = (unsigned)(a * 255 + 0.5);
            px[y * w + x] = (A << 24) |
                            ((unsigned)(((rgb >> 16) & 0xFF) * a + 0.5) << 16) |
                            ((unsigned)(((rgb >> 8) & 0xFF) * a + 0.5) << 8) |
                             (unsigned)((rgb & 0xFF) * a + 0.5);
        }
    }
    return bmp;
}

// One menu for whichever selectors the cell has. Returns the mix as
// 0..3, the pair as 100+n, a mirror tick toggled as 200+n, or -1.
static int MatrixSelectorMenu(HWND hwnd, const RECT* rc, PanelState* st,
                              int row, int col, int checked) {
    const int has_mix  = MatrixCellIsMixSink(row, col, checked);
    const int has_src  = MatrixCellIsPairSrc(st, row, col, checked);
    const int has_pair = has_src ||
                         MatrixCellIsPairSink(st, row, col, checked);
    // The pair list belongs to whichever END is the aggregate: the ROW
    // when this cell reads from one, the COLUMN when it feeds one. Both
    // indices are the same number - the blocks share the layout - but
    // naming the right one keeps the intent legible.
    const int pcol = has_src ? row : col;
    HMENU m = CreatePopupMenu();
    if (!m) return -1;
    HBITMAP dots[EMUSBK_MIX_COUNT] = { 0 };
    if (has_mix) {
        const int cur = RoutingSinkMixGet(&st->m, col);
        const UINT dpi = GetWindowDpi(hwnd);
        for (int i = 0; i < EMUSBK_MIX_COUNT; i++) {
            wchar_t t[16];
            swprintf(t, _countof(t), L"Mix%d", i);
            // The tick and the mix's dot are one bitmap (see
            // MatrixMixDotBitmap); with no bitmap the item ticks itself.
            dots[i] = MatrixMixDotBitmap(i, i == cur,
                                         MulDiv(16, (int)dpi, 96),
                                         MulDiv(8, (int)dpi, 96));
            AppendMenuW(m, MF_STRING | (i == cur && !dots[i] ? MF_CHECKED : 0),
                        (UINT_PTR)(1 + i), t);
            if (dots[i]) {
                MENUITEMINFOW mi;
                memset(&mi, 0, sizeof(mi));
                mi.cbSize   = sizeof(mi);
                mi.fMask    = MIIM_BITMAP;
                mi.hbmpItem = dots[i];
                // Not taken: the item ticks itself after all.
                if (!SetMenuItemInfoW(m, (UINT)(1 + i), FALSE, &mi) && i == cur) {
                    CheckMenuItem(m, (UINT)(1 + i), MF_BYCOMMAND | MF_CHECKED);
                }
            }
        }
    }
    if (has_mix && has_pair) AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    if (has_pair) {
        const int cur = has_src ? RoutingSrcPairGet(&st->m, row)
                                : RoutingSinkPairGet(&st->m, col);
        const int n   = RoutingSinkPairCount(&st->m, pcol);
        // ONLY IN HARDWARE MODE is a pair the clock master. On the
        // software clock the cadence is a timer, every member is servoed
        // to it, and no pair is bit-transparent - so the annotation would
        // be pointing at a member that has no such property, which is
        // worse than saying nothing.
        // ONLY AN AGGREGATE HAS A CLOCK MASTER. A device's pairs are
        // two halves of one converter, so none of them is special and
        // the annotation has nothing to point at - and indexing
        // st->m.aggregates with a device column would run off the end of
        // it entirely.
        // WHICH pair is asked of the record: the master is any member,
        // not the one at 1/2 (owner, 2026-10-19) - and there is one only in
        // hardware mode at the rate it runs (owner, 2026-10-20 / 2026-11-19:
        // a muted slave does not take the master's role away).
        int master_pair = -1;
        if (MatrixColIsAggregate(&st->m, pcol)) {
            const wchar_t* an =
                st->m.aggregates[pcol - MatrixAggColFirst(&st->m)].name;
            EmusbkAggSyncView v;
            AggregateSyncView(an, &v);
            if (v.hw_mode && AggregateSyncPossibleNow(an)) master_pair = v.master;
        }
        // The ceiling EMU_AGG_MAX_PAIRS is itself defined from - the
        // panel does not include the aggregate header, and two spellings
        // of one limit is how they come to disagree.
        const int mirrors = !has_src && MatrixPairMirrors(st, row, col);
        const unsigned ticks = mirrors ? RoutingSinkPairMaskGet(&st->m, col)
                                       : (1u << cur);
        // An aggregate's pairs are BOXES: named, so a tick says which box
        // plays (Members order is the channel order).
        wchar_t members[512];
        members[0] = L'\0';
        if (MatrixColIsAggregate(&st->m, pcol)) {
            AggregateMembersGet(st->m.aggregates[pcol - MatrixAggColFirst(&st->m)].name,
                                members, _countof(members));
        }
        // Checkboxes look like a single choice until a second is ticked:
        // say that several may be.
        if (mirrors) {
            AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"Select one or more outs");
        }
        const wchar_t* mk = members;
        for (int i = 0; i < n && i < EMUSBK_MAX_DESTINATIONS; i++) {
            wchar_t name[EMUSBK_DEV_NAME_CCH];
            name[0] = L'\0';
            if (mk && *mk) {
                wchar_t key[40];
                const wchar_t* e = wcschr(mk, L',');
                const size_t len = e ? (size_t)(e - mk) : wcslen(mk);
                if (len > 0 && len < _countof(key)) {
                    wmemcpy(key, mk, len);
                    key[len] = L'\0';
                    ModelHwKeyName(&st->m, key, name, _countof(name));
                }
                mk = e ? e + 1 : NULL;
            }
            wchar_t t[40 + EMUSBK_DEV_NAME_CCH];
            // Only the master's pair is bit-transparent - the one member
            // never resampled. Said here rather than left for someone to
            // discover by measuring two pairs and finding them different.
            swprintf(t, _countof(t), L"%d/%d%s%s%s", i * 2 + 1, i * 2 + 2,
                     name[0] ? L"   " : L"", name,
                     i == master_pair ? L" (clock master)" : L"");
            // Mirroring: each item TOGGLES its tick. The last tick stays -
            // a route lands somewhere (RoutingSinkPairMaskSet).
            AppendMenuW(m, MF_STRING | ((ticks & (1u << i)) ? MF_CHECKED : 0),
                        (UINT_PTR)((mirrors ? 201 : 101) + i), t);
        }
    }
    POINT pt; pt.x = rc->left; pt.y = rc->bottom;
    ClientToScreen(hwnd, &pt);
    SetForegroundWindow(hwnd);
    const int id = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN |
                                       TPM_TOPALIGN | TPM_RIGHTBUTTON,
                                       pt.x, pt.y, 0, hwnd, NULL);
    DestroyMenu(m);
    // DestroyMenu does not free an item's hbmpItem.
    for (int i = 0; i < EMUSBK_MIX_COUNT; i++) if (dots[i]) DeleteObject(dots[i]);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    if (id >= 201) return 200 + (id - 201);
    if (id >= 101) return 100 + (id - 101);
    if (id >= 1)   return id - 1;
    return -1;
}

// Both halves of a mix-sink cell: the dot on the left of the pair, the
// button on its right, the pair centred in the cell.
//
// ONE definition, used by the painter and the hit test alike - derived
// twice is how a control gets drawn in one place and clicked in another.
// Either pointer may be NULL.
static void MatrixMixCellParts(HWND hwnd, RECT cell, int wide,
                               RECT* dot, RECT* txt, RECT* hit) {
    UINT dpi = GetWindowDpi(hwnd);
    const int d   = MulDiv(MATRIX_MIX_DOT_96, (int)dpi, 96);
    const int gap = MulDiv(MATRIX_MIX_GAP_96, (int)dpi, 96);
    const int pad = MulDiv(MATRIX_MIX_PAD_96, (int)dpi, 96);
    const int tw  = MatrixMixTextW(hwnd, wide);

    // Centre the INK: dot, gap, label. Nothing else is visible, so
    // nothing else may decide where the middle is.
    int left = cell.left + ((cell.right - cell.left) -
                            MatrixMixGroupW(hwnd, wide)) / 2;
    // The column minimum guarantees the ink fits; the clamp is for the
    // one case it cannot cover - a stale stored width read back at a
    // different DPI.
    if (left < cell.left + 1) left = cell.left + 1;

    const int tx = left + d + gap;

    if (dot) {
        *dot = cell;
        dot->left  = left;
        dot->right = left + d;
    }
    if (txt) {
        *txt = cell;
        txt->left  = tx;
        txt->right = tx + tw;
    }
    if (hit) {
        // The label plus padding either side, so the target is bigger
        // than the glyphs - but never far enough left to reach the dot,
        // or a click meant for the route would open the list.
        *hit = cell;
        hit->left  = tx - pad;
        if (hit->left < left + d + 1) hit->left = left + d + 1;
        hit->right = tx + tw + pad;
        if (hit->right > cell.right - 1) hit->right = cell.right - 1;
    }
}

// A mix's colour (EmuMixColorRgb, the Mixer tab's and the Mac's) as GDI's.
static COLORREF MatrixMixRgb(int mix) {
    const unsigned c = EmuMixColorRgb(mix);
    return RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
}

// The route dot's colour, the Mac Router's rule (RouterPage.swift): where a
// mix is in play the dot is that mix's colour - a Mixer Out cell's its
// sink's mix, a Mixer In cell's the mix its strip feeds (All pink) - and
// green everywhere else, or when the strip is not known yet. A held route
// (2) is grey, whatever it carries.
static COLORREF MatrixDotColor(PanelState* st, int r, int c, int checked) {
    if (checked == 2) return RGB(0x9A, 0x9A, 0x9A);
    if (st && r == 0 && c > 0) return MatrixMixRgb(RoutingSinkMixGet(&st->m, c));
    if (st && c == 0 && r > 0) {
        wchar_t rl[64];
        MatrixRowHubName(&st->m, r, rl, _countof(rl));
        const int mix = MixerMixForMember(rl);
        if (mix >= 0) return MatrixMixRgb(mix);
    }
    return RGB(0x1E, 0x8E, 0x3E);
}

static void MatrixDrawCheck(HDC hdc, RECT cell, int checked, COLORREF clr) {
    // A filled dot when the route is on; empty cell when off (no box).
    //
    // Drawn with Ellipse rather than a glyph: a font character has to be
    // sized against the DPI and then trusted to centre itself, and the
    // check mark it replaced sat visibly low in the cell because the
    // glyph's own baseline is not the cell's middle. A circle is defined
    // by its centre, so it lands exactly where the cell's centre is at
    // any DPI, and needs no font to be installed.
    if (!checked) return;
    UINT dpi = (UINT)GetDeviceCaps(hdc, LOGPIXELSX);
    int d = MulDiv(9, (int)dpi, 96);          // diameter
    if (d < 5) d = 5;
    // `cell` is already narrowed to the dot's half on a mix-sink cell,
    // so centring in it puts the dot on the left of the whole cell
    // without this routine needing to know which kind it is.
    const int cx = (cell.left + cell.right) / 2;
    const int cy = (cell.top + cell.bottom) / 2;
    // It means one thing only: this cell is routed. Whether the route is
    // carrying audio, held or idle is said by the cell BACKGROUND. Its
    // colour is the caller's (MatrixDotColor): a mix's where one is in
    // play, green otherwise, grey for a held (2) route.
    HBRUSH br    = CreateSolidBrush(clr);
    HPEN   pen   = CreatePen(PS_SOLID, 1, clr);
    HBRUSH oldBr = (HBRUSH)SelectObject(hdc, br);
    HPEN   oldPn = (HPEN)SelectObject(hdc, pen);
    Ellipse(hdc, cx - d / 2, cy - d / 2, cx + d / 2 + 1, cy + d / 2 + 1);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPn);
    DeleteObject(br);
    DeleteObject(pen);
}

// Block-boundary separators: the mixer boundary (below Mixer out, right of
// Mixer in), after the bridges, after the Vasios while there are Vauxes,
// and the hardware boundary (above / left of the first device). ALL GREEN
// (owner, 2026-11-24): the lines say where a block ends, and one colour
// says it. Three names kept so a block can take its own colour again
// without touching the paint. At file scope because the pens made from
// them are cached below.
static const COLORREF kMixerSep  = RGB(0x1E, 0x8E, 0x3E);   // the first and the last pair
static const COLORREF kBridgeSep = RGB(0x1E, 0x8E, 0x3E);   // after the bridges
static const COLORREF kHwSep     = RGB(0x1E, 0x8E, 0x3E);   // after the Vasios (with Vauxes)

// =====================================================================
// GDI OBJECTS, MADE ONCE.
//
// The paint created and destroyed the same five brushes, five pens and a
// derived font on EVERY pass - and one more brush PER disconnected cell.
// That was invisible while the matrix only repainted on a click, and it
// stopped being invisible when the divider drag was measured: the drag
// repaints on every mouse move, about a hundred times a second, so the
// churn ran a hundred times a second with it.
//
// The colours are compile-time constants, so those objects are made once
// and never remade. The two that are NOT constant - the corner's smaller
// bold font, derived from the dialog's, and the diagonal pen, whose
// width scales - are remade when the DPI or the parent's font changes,
// which is the only time they can be wrong.
//
// Process lifetime, like the geometry cache above: one matrix window, a
// dozen handles, and the objects are reachable for as long as the class
// is registered. They are released in WM_NCDESTROY all the same, so a
// leak checker sees a clean exit rather than a dozen live handles.
// =====================================================================
static struct {
    int    ready;
    UINT   dpi;
    HFONT  base;        // the parent font `axis` was derived from
    HFONT  axis;        // corner labels: three-quarter height, bold
    HPEN   anchor;      // the corner's diagonal (width follows the DPI)
    HBRUSH hdr;         // header bands
    HBRUSH forb;        // a cell that is not a route you can switch on
    HBRUSH flow;        // carrying audio
    HBRUSH sel;         // selected row band
    HBRUSH disc;        // ticked but disconnected, or held by a clash
    HPEN   grid;
    HPEN   sep_mix, sep_bridge, sep_hw;
} g_gdi;

static void MatrixGdiEnsure(HWND hwnd, HFONT base, UINT dpi) {
    if (!g_gdi.ready) {
        g_gdi.hdr        = CreateSolidBrush(RGB(0xF0, 0xF0, 0xF0));
        g_gdi.forb       = CreateSolidBrush(RGB(0xF0, 0xF0, 0xF0));
        g_gdi.flow       = CreateSolidBrush(RGB(0xDC, 0xF0, 0xE2));
        g_gdi.sel        = CreateSolidBrush(RGB(0xCC, 0xE0, 0xF8));
        g_gdi.disc       = CreateSolidBrush(CLR_DISCONNECTED);
        g_gdi.grid       = CreatePen(PS_SOLID, 1, RGB(0xC8, 0xC8, 0xC8));
        g_gdi.sep_mix    = CreatePen(PS_SOLID, 1, kMixerSep);
        g_gdi.sep_bridge = CreatePen(PS_SOLID, 1, kBridgeSep);
        g_gdi.sep_hw     = CreatePen(PS_SOLID, 1, kHwSep);
        g_gdi.ready      = 1;
    }
    if (g_gdi.dpi == dpi && g_gdi.base == base && g_gdi.axis) return;

    if (g_gdi.axis)   DeleteObject(g_gdi.axis);
    if (g_gdi.anchor) DeleteObject(g_gdi.anchor);
    g_gdi.axis   = NULL;
    g_gdi.anchor = NULL;

    int pw = MulDiv(1, (int)dpi, 96); if (pw < 1) pw = 1;
    g_gdi.anchor = CreatePen(PS_SOLID, pw, RGB(0x90, 0x90, 0x90));

    // A SMALLER font than the dialog's, derived from it so it still
    // tracks the theme and the DPI. The corner labels are read once and
    // then never again, so at the header size they competed with the
    // endpoint names, which are read constantly. Bold at this size, not
    // at the header size: three-quarter height took enough weight out
    // that the words read as an afterthought rather than as axis names.
    LOGFONTW lf;
    memset(&lf, 0, sizeof(lf));
    if (base && GetObjectW(base, sizeof(lf), &lf)) {
        LONG h = lf.lfHeight;            // negative = character height
        lf.lfHeight = (h * 3) / 4;
        if (lf.lfHeight == 0) lf.lfHeight = h;
        lf.lfWeight = FW_BOLD;
        g_gdi.axis = CreateFontIndirectW(&lf);
    }
    g_gdi.dpi  = dpi;
    g_gdi.base = base;
    (void)hwnd;
}

static void MatrixGdiRelease(void) {
    if (!g_gdi.ready) return;
    DeleteObject(g_gdi.hdr);        DeleteObject(g_gdi.forb);
    DeleteObject(g_gdi.flow);       DeleteObject(g_gdi.sel);
    DeleteObject(g_gdi.disc);       DeleteObject(g_gdi.grid);
    DeleteObject(g_gdi.sep_mix);    DeleteObject(g_gdi.sep_bridge);
    DeleteObject(g_gdi.sep_hw);
    if (g_gdi.axis)   DeleteObject(g_gdi.axis);
    if (g_gdi.anchor) DeleteObject(g_gdi.anchor);
    memset(&g_gdi, 0, sizeof(g_gdi));
}

// The paint's per-cell state evaluation, timed separately from its GDI
// work so the two can be told apart (audit Phase 2, item 3). Wrappers
// rather than inline marks because the calls sit inside conditions,
// and C leaves the order of a function's argument evaluation open.
static LARGE_INTEGER MxEvalBegin(void) {
    LARGE_INTEGER t = {0};
    if (g_mx_prof > 0) QueryPerformanceCounter(&t);
    return t;
}
static int MxEvalEnd(int v, LARGE_INTEGER t0) {
    if (g_mx_prof > 0) {
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        g_mx_eval_ticks += t1.QuadPart - t0.QuadPart;
    }
    return v;
}
// =====================================================================
// GRID SEGMENTS, ISSUED IN BATCHES.
//
// The grid is drawn per SEGMENT so a boundary that only ever separates
// two unusable cells can be dropped - that is what turns the
// hardware x hardware block into empty space rather than an empty table.
// Per segment it was also a MoveToEx and a LineTo, so a modest grid cost
// several hundred round trips into GDI per paint, and the divider drag
// measured (2026-09-10) 974 us of every 2.12 ms paint in this pass alone
// - the largest single share.
//
// The segments are collected here instead and issued with one
// PolyPolyline. The pixels are the same: a two-point polyline covers
// exactly what MoveToEx+LineTo covers, both excluding the end point.
// Batched rather than collected whole because the worst-case grid is
// 49 x 49, and 5,000 segments do not belong on the stack.
// =====================================================================
#define MX_SEG_BATCH 256
typedef struct {
    HDC   hdc;
    int   n;
    POINT pt[MX_SEG_BATCH * 2];
    DWORD cnt[MX_SEG_BATCH];
} MxSegs;

static void MxSegFlush(MxSegs* s) {
    if (s->n > 0) PolyPolyline(s->hdc, s->pt, s->cnt, (DWORD)s->n);
    s->n = 0;
}
static void MxSegBegin(MxSegs* s, HDC hdc) { s->hdc = hdc; s->n = 0; }
static void MxSeg(MxSegs* s, int x0, int y0, int x1, int y1) {
    if (s->n >= MX_SEG_BATCH) MxSegFlush(s);
    // The flush above empties the batch, so this cannot be true - but it
    // is true through a pointer in another function, which is exactly
    // what a reader (and the analyser, C6386) cannot verify from here.
    // One compare buys the bound locally.
    if (s->n < 0 || s->n >= MX_SEG_BATCH) return;
    s->pt[s->n * 2 + 0].x = x0;  s->pt[s->n * 2 + 0].y = y0;
    s->pt[s->n * 2 + 1].x = x1;  s->pt[s->n * 2 + 1].y = y1;
    s->cnt[s->n] = 2;
    s->n++;
}

// Close one paint phase and open the next: adds the time since `since`
// to bucket `k` and moves the mark forward. A no-op unless profiling.
static void MxPhase(int k, LARGE_INTEGER* since) {
    if (g_mx_prof <= 0) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_mx_ph[k] += now.QuadPart - since->QuadPart;
    *since = now;
}

static int MxEvalForbidden(const EmuModel* m, int r, int c) {
    const LARGE_INTEGER t0 = MxEvalBegin();
    return MxEvalEnd(MatrixCellForbidden(m, r, c), t0);
}
static int MxEvalCycleKind(PanelState* st, int r, int c) {
    const LARGE_INTEGER t0 = MxEvalBegin();
    return MxEvalEnd(MatrixCellCycleKind(&st->m, r, c), t0);
}
static int MxEvalFlowing(PanelState* st, int r, int c) {
    const LARGE_INTEGER t0 = MxEvalBegin();
    return MxEvalEnd(MatrixCellFlowing(st, r, c), t0);
}

static void MatrixPaint(HWND hwnd, HDC hdc) {
    PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    // A paint can arrive before GWLP_USERDATA is set: st may be NULL
    // here, and the model helpers answer for a NULL model.
    const EmuModel* m = st ? &st->m : NULL;
    MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);

    // Phase marks (EMUSBK_PANEL_PROF). The geometry above is timed on
    // its own, so this starts after it.
    LARGE_INTEGER pmk = {0};
    if (g_mx_prof > 0) QueryPerformanceCounter(&pmk);

    RECT cl;
    GetClientRect(hwnd, &cl);

    // 1) Background fill in CLIENT coordinates — must cover the whole
    //    visible area regardless of scroll position.
    HBRUSH bg = (HBRUSH)GetStockObject(WHITE_BRUSH);
    FillRect(hdc, &cl, bg);

    // 2) Apply scroll offset. Everything below paints in CONTENT
    //    coordinates (i.e., position 0,0 = top-left of the full grid,
    //    even when scrolled out of view).
    int sx = st ? st->matrix_scroll_x : 0;
    int sy = st ? st->matrix_scroll_y : 0;
    POINT old_org;
    SetViewportOrgEx(hdc, -sx, -sy, &old_org);

    // Use the parent dialog's font so labels look native.
    HFONT font = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
    HFONT oldFont = (HFONT)SelectObject(hdc, font);
    SetBkMode(hdc, TRANSPARENT);
    MatrixGdiEnsure(hwnd, font, GetWindowDpi(hwnd));

    // Header backgrounds — light grey band. Extents are in CONTENT coords, so
    // they must reach the right/bottom edge of the VISIBLE area (scroll offset
    // + client size); using bare client size leaves the scrolled-in region
    // (rightmost columns / lowest rows) unpainted (white).
    RECT topBand = { 0, 0, sx + cl.right, g.colHdrH };
    FillRect(hdc, &topBand, g_gdi.hdr);
    RECT leftBand = { 0, 0, g.rowHdrW, sy + cl.bottom };
    FillRect(hdc, &leftBand, g_gdi.hdr);

    // Anchor cell (top-left corner): a diagonal splitting it, labelled
    // for each axis. Rows are SOURCES and columns are DESTINATIONS, so
    // the lower-left triangle — the one the row headers run down from —
    // is SRC, and the upper-right, which the column headers run across
    // from, is DST.
    //
    // SRC/DST rather than In/Out: In and Out are relative to whoever is
    // speaking (an endpoint's "out" is the router's "in"), and the same
    // two words already mean the device's own jacks elsewhere in this
    // panel. SRC and DST name the AXIS, which is what the cell is for.
    {
        UINT adpi = GetWindowDpi(hwnd);
        int pad = MulDiv(4, (int)adpi, 96);
        // Guarded: the cached pen is made once, so a failed CreatePen
        // would otherwise be a NULL selected on every paint for the life
        // of the process rather than a one-paint blip.
        HPEN aoldP = g_gdi.anchor ? (HPEN)SelectObject(hdc, g_gdi.anchor)
                                  : NULL;
        MoveToEx(hdc, 0, 0, NULL);
        LineTo(hdc, g.rowHdrW, g.colHdrH);
        if (aoldP) SelectObject(hdc, aoldP);

        // A SMALLER font than the dialog's, derived from it so it still
        // tracks the theme and the DPI. These two label the axes; they
        // are read once and then never again, so at the header size they
        // competed with the endpoint names, which are read constantly.
        // Height is scaled, not hard-coded, or the corner would be right
        // at 96 dpi and wrong everywhere else.
        // NOT named `small`: that is a typedef for char in the Windows
        // SDK (rpcndr.h), so the declaration parsed as two types in a
        // row and the error pointed at the line after it.
        // Derived once and cached; see MatrixGdiEnsure.
        HFONT oldAxis = g_gdi.axis
                            ? (HFONT)SelectObject(hdc, g_gdi.axis) : NULL;

        // Nudge each label away from the diagonal, deeper into its own
        // triangle: the corners are where the two triangles are thinnest,
        // so text sitting in them crowds the line.
        const int nudge = MulDiv(3, (int)adpi, 96);
        const int shift = MulDiv(3, (int)adpi, 96);   // vertical only

        SIZE sz;
        // Lengths from wcslen, not literals: the previous pair were 3 and
        // 2 characters and the counts were written out by hand, so
        // changing a word meant remembering to change two numbers with
        // it.
        //
        // DST: upper-right triangle, the side the COLUMN headers run
        // along. Green, matching the dot that marks an active route.
        const wchar_t* wo = L"DST";
        SetTextColor(hdc, RGB(0x1E, 0x8E, 0x3E));
        GetTextExtentPoint32W(hdc, wo, (int)wcslen(wo), &sz);
        {
            int ox = g.rowHdrW - pad - sz.cx - nudge;
            // DST a little DOWN, SRC a little UP: the two triangles are
            // widest away from the corners, so this puts each word where
            // its own half has the most room, and opens the gap between
            // them and the diagonal.
            int oy = pad - nudge + shift;
            if (ox < 0) ox = 0;
            if (oy < 0) oy = 0;
            TextOutW(hdc, ox, oy, wo, (int)wcslen(wo));
        }
        // SRC: lower-left triangle, the side the ROW headers run down.
        // Red, the same red the matrix uses for its direction marks.
        const wchar_t* wi = L"SRC";
        SetTextColor(hdc, RGB(0xC4, 0x2B, 0x1C));
        GetTextExtentPoint32W(hdc, wi, (int)wcslen(wi), &sz);
        {
            int ix = pad + nudge;
            int iy = g.colHdrH - pad - sz.cy + nudge - shift;
            if (iy + sz.cy > g.colHdrH) iy = g.colHdrH - sz.cy;
            if (iy < 0) iy = 0;
            TextOutW(hdc, ix, iy, wi, (int)wcslen(wi));
        }

        if (oldAxis) SelectObject(hdc, oldAxis);

        // Text colour is restored by the caller's own SetTextColor before
        // it draws anything else; nothing else here needs undoing.
    }

    MxPhase(0, &pmk);                      // background, bands, corner

    int contentW = MatrixContentW(&g);

    // The selection — light blue on the NAMES only (owner, 2026-12-05):
    // a selected Bridge's, Vasio's or Vaux's row name and its column name,
    // which share the index. Not across the row's cells: a band there
    // read as the routes being selected. Only persists while the panel is
    // open; not saved.
    // Every selected one, not just the last one clicked — with Ctrl+click
    // multi-select, highlighting only the anchor would hide exactly what
    // a batch delete is about to act on.
    if (st) {
        const int nc = MatrixSelNetCol(st);
        for (int r = 0; r < g.n_rows && r < g.n_cols &&
                        r < (int)_countof(st->matrix_row_sel); r++) {
            if (!st->matrix_row_sel[r] && r != nc) continue;
            RECT selRect;
            selRect.left   = 0;
            selRect.top    = g.colHdrH + r * g.cellH;
            selRect.right  = g.rowHdrW;
            selRect.bottom = selRect.top + g.cellH;
            FillRect(hdc, &selRect, g_gdi.sel);
            selRect.left   = MatrixColLeft(&g, r);
            selRect.top    = 0;
            selRect.right  = selRect.left + g.colW[r];
            selRect.bottom = g.colHdrH;
            FillRect(hdc, &selRect, g_gdi.sel);
        }
    }

    // Permanently unusable cells (Mixer-Out × Mixer-In, each virtual's own
    // output row × input column, and the whole hardware-row × hardware-column
    // block) are left BLANK rather than filled grey.
    //
    // Grey said "blocked", which invites the question "why can't I tick
    // this?" for combinations that can never be a route at all — a device
    // cannot feed itself, and no process hosts device-to-device. Drawing
    // nothing says "not applicable" without the reader having to ask. The
    // grid segments that only border these cells are dropped too (see the
    // grid-line pass), so the area reads as empty space instead of an
    // empty table.
    //
    // Everything ELSE that is forbidden keeps the grey: the anchor and
    // each virtual's self-route say "this pairing is not allowed", which
    // is information the user needs. The whole hardware area is erased
    // instead - hardware meets the mixer and nothing else, so those
    // pairings do not exist rather than being refused, and a quadrant of
    // grey made the matrix look mostly disabled rather than mostly
    // simple.
    {
        int nv = st ? st->m.n_virtuals : 0;
        for (int r = 0; r < g.n_rows; r++) {
            int x = g.rowHdrW;
            for (int c = 0; c < g.n_cols; c++) {
                // ONE grey for every cell that is not a route you can
                // simply switch on, whatever the reason. The reasons
                // differ - a fixed rule, a chain that cannot carry two
                // rates, a loop through existing routes - and that is
                // what the tooltip is for. Colour-coding them was two
                // extra things to learn (a red ✗ and a pale one) for a
                // distinction the cell shape could never carry anyway.
                if ((MxEvalForbidden(m, r, c) ||
                     (st && MxEvalCycleKind(st, r, c))) &&
                    !MatrixCellAbsent(r, c, nv)) {
                    RECT forb = { x, g.colHdrH + r * g.cellH,
                                  x + g.colW[c], g.colHdrH + (r + 1) * g.cellH };
                    FillRect(hdc, &forb, g_gdi.forb);
                }
                x += g.colW[c];
            }
        }
    }

    // Tint every cell that is actually carrying audio, whatever kind it
    // is - mixer sources, mixer destinations, direct routes to hardware
    // and the virtual-to-virtual bridge alike.
    //
    // This started out painting only row 0, then only hardware columns,
    // so an idle route and a working one looked identical everywhere
    // else. MatrixCellFlowing is now the single answer for all of them,
    // and it drives the DOT colour too, so the tint and the dot can
    // never disagree about what is running.
    {
        // st is NULL until the panel installs it in GWLP_USERDATA, and a
        // WM_PAINT can arrive before that during window creation — every
        // other read of st in this function is already guarded, this one
        // was not.
        for (int c = 0; st && c < g.n_cols; c++) {
            for (int r = 0; r < g.n_rows; r++) {
                if (!MxEvalFlowing(st, r, c)) continue;
                RECT cell = { MatrixColLeft(&g, c),
                              g.colHdrH + r * g.cellH,
                              MatrixColLeft(&g, c) + g.colW[c],
                              g.colHdrH + (r + 1) * g.cellH };
                FillRect(hdc, &cell, g_gdi.flow);
            }
        }
    }

    MxPhase(1, &pmk);                      // the three fill passes

    // Column header labels (across the top, starting at x = rowHdrW).
    SetTextColor(hdc, RGB(0x20, 0x20, 0x20));
    {
        int x = g.rowHdrW;
        for (int c = 0; c < g.n_cols; c++) {
            RECT hr;
            hr.left   = x;
            hr.top    = 0;
            hr.right  = x + g.colW[c];
            hr.bottom = g.colHdrH;
            wchar_t lbl[64];
            MatrixColHeaderText(m, c, lbl, _countof(lbl));
            DrawTextW(hdc, lbl, -1, &hr,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            x += g.colW[c];
        }
    }

    // Row header labels (down the left, starting at y = colHdrH).
    // 6-px left padding so labels don't kiss the border. Hoisted out of
    // the loop: it was one GetDpiForWindow per row, per paint.
    const int rowLabelPad = MulDiv(6, (int)GetWindowDpi(hwnd), 96);
    for (int r = 0; r < g.n_rows; r++) {
        RECT rr;
        rr.left   = rowLabelPad;
        rr.top    = g.colHdrH + r * g.cellH;
        rr.right  = g.rowHdrW;
        rr.bottom = rr.top + g.cellH;
        wchar_t lbl[64];
        MatrixRowHeaderText(m, r, lbl, _countof(lbl));
        DrawTextW(hdc, lbl, -1, &rr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    MxPhase(2, &pmk);                      // header text, both axes

    // Body cells — route dots (no box), state from st->m.routing.
    // (The `nv` this block existed to hold went with the forbidden
    // rule, which reads n_virtuals from the model itself now.)
    {
    for (int r = 0; r < g.n_rows; r++) {
        int x = g.rowHdrW;
        for (int c = 0; c < g.n_cols; c++) {
            if (!MxEvalForbidden(m, r, c)) {
                RECT cell;
                cell.left   = x;
                cell.top    = g.colHdrH + r * g.cellH;
                cell.right  = x + g.colW[c];
                cell.bottom = cell.top  + g.cellH;
                int checked = st ? st->m.routing[r][c] : 0;
                // A TICK THAT IS REAL BUT CARRIES NOTHING: the hardware
                // at one end is not plugged in, or a device rate clash
                // has the route held (checked == 2). Both keep the tick
                // on purpose - each resumes by itself, one when the
                // device returns and one when the clash clears - so the
                // pale red is what says nothing is flowing through it.
                // Without it a checked box that does nothing looks
                // exactly like one that works. The tooltip says which of
                // the two it is; the cell only has to say "not now".
                //
                // `checked` is read through `st`, so a non-zero value
                // already implies st.
                // And a third: the box or aggregate at one end is held by
                // a host on its own entry (rule A) - the route is paused
                // until the host lets go. Ticked cells only, so the paint
                // asks the held signal for those and nothing else.
                if (checked && (checked == 2 ||
                                MatrixIndexIsDisconnectedDev(st, r) ||
                                MatrixIndexIsDisconnectedDev(st, c) ||
                                MatrixIndexHeldByHost(st, r, NULL, 0, NULL, 0) ||
                                MatrixIndexHeldByHost(st, c, NULL, 0, NULL, 0))) {
                    RECT fill = cell;
                    fill.right  -= 1;   // leave the grid lines visible
                    fill.bottom -= 1;
                    FillRect(hdc, &fill, g_gdi.disc);
                }
                if (checked) {
                    // The dot means ROUTED, and is always green. State is
                    // carried by the cell BACKGROUND instead - pale green
                    // for carrying audio (painted above from
                    // MatrixCellFlowing), pale red for held or
                    // disconnected, plain for ticked and idle. Two things
                    // encoding state in one glyph made a working route
                    // and an idle one differ only in a shade of grey.
                    wchar_t mt[24];
                    MatrixCellSelectorText(st, r, c, checked, mt,
                                           _countof(mt));
                    if (mt[0]) {
                        // Dot on the left of the pair, selector on its
                        // right, the pair centred in the cell.
                        RECT dot, tr;
                        MatrixMixCellParts(hwnd, cell,
                                           MatrixCellWide(st, r, c),
                                           &dot, &tr, NULL);
                        MatrixDrawCheck(hdc, dot, checked,
                                        MatrixDotColor(st, r, c, checked));

                        // BORDERLESS and on the cell's own background:
                        // it is a label that happens to be clickable, and
                        // a framed button on every routed cell would turn
                        // the matrix into a wall of widgets. Discoverable
                        // from the text, which is the part that matters.
                        const int obk = SetBkMode(hdc, TRANSPARENT);
                        const COLORREF ofg =
                            SetTextColor(hdc, RGB(0x40, 0x40, 0x40));
                        DrawTextW(hdc, mt, -1, &tr,
                                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                        SetTextColor(hdc, ofg);
                        SetBkMode(hdc, obk);
                    } else {
                        MatrixDrawCheck(hdc, cell, 1,
                                        MatrixDotColor(st, r, c, 1));
                    }
                }
            }
            x += g.colW[c];
        }
    }
    }

    MxPhase(3, &pmk);                      // route dots and selectors

    // Grid lines. Drawn last so they appear on top of fills.
    HPEN oldPen = (HPEN)SelectObject(hdc, g_gdi.grid);
    // Drawn per SEGMENT rather than as full-width lines, so a boundary
    // that only ever separates two unusable cells can be dropped. That is
    // what turns the hardware-in × hardware-out block from an empty table
    // into empty space. Cells past the last row/column count as unusable,
    // so the block loses its outer edge too; cells before the first do
    // not, so the header borders always survive.
    {
        const int nvf = st ? st->m.n_virtuals : 0;
        const int bodyB = g.colHdrH + g.n_rows * g.cellH;
        MxSegs segs;
        MxSegBegin(&segs, hdc);

        // Row-header column keeps a full line at every row boundary.
        for (int r = 0; r <= g.n_rows; r++) {
            int y = g.colHdrH + r * g.cellH;
            MxSeg(&segs, 0, y, g.rowHdrW, y);
        }
        // Horizontal segments, one per (boundary, column) — CONSECUTIVE
        // ones merged into a single run, which is the whole boundary
        // whenever nothing along it is absent (the common case).
        for (int r = 0; r <= g.n_rows; r++) {
            const int y = g.colHdrH + r * g.cellH;
            int x = g.rowHdrW;
            int run_from = -1;               // -1 = no run open
            for (int c = 0; c < g.n_cols; c++) {
                const int above = (r == 0) ? 0
                                           : MatrixCellAbsent(r - 1, c, nvf);
                const int below = (r == g.n_rows) ? 1
                                                  : MatrixCellAbsent(r, c, nvf);
                if (!(above && below)) {
                    if (run_from < 0) run_from = x;
                } else if (run_from >= 0) {
                    MxSeg(&segs, run_from, y, x, y);
                    run_from = -1;
                }
                x += g.colW[c];
            }
            if (run_from >= 0) MxSeg(&segs, run_from, y, x, y);
        }
        // Vertical segments: row-header right edge, then one per
        // (boundary, row), merged the same way.
        MxSeg(&segs, g.rowHdrW, 0, g.rowHdrW, bodyB);
        {
            int x = g.rowHdrW;
            for (int c = 0; c <= g.n_cols; c++) {
                if (c > 0) x += g.colW[c - 1];
                if (c == 0) continue;            // already drawn above
                // Column headers always keep their divider.
                MxSeg(&segs, x, 0, x, g.colHdrH);
                int run_from = -1;
                for (int r = 0; r < g.n_rows; r++) {
                    const int lf = MatrixCellAbsent(r, c - 1, nvf);
                    const int rt = (c == g.n_cols) ? 1
                                                   : MatrixCellAbsent(r, c, nvf);
                    const int y = g.colHdrH + r * g.cellH;
                    if (!(lf && rt)) {
                        if (run_from < 0) run_from = y;
                    } else if (run_from >= 0) {
                        MxSeg(&segs, x, run_from, x, y);
                        run_from = -1;
                    }
                }
                if (run_from >= 0) MxSeg(&segs, x, run_from, x, bodyB);
            }
        }
        // Anchor horizontal line between col-headers and the body.
        MxSeg(&segs, 0, g.colHdrH, contentW, g.colHdrH);
        MxSegFlush(&segs);
    }
    SelectObject(hdc, oldPen);

    // Group separators, drawn over the normal grid.
    //
    // Both axes run in three blocks — mixer, virtuals, hardware — and at
    // one uniform line weight the reader has to count columns to work out
    // where one kind ends and the next begins. These four lines are the
    // block boundaries: below Mixer out, right of Mixer in, and above /
    // left of the first hardware row and column.
    //
    // With no virtuals defined the mixer and hardware boundaries land on
    // the same coordinate; drawing both is harmless (same pixels twice).
    {
        // All one colour now (kMixerSep); each pair still has its entry.
        const int nvv    = st ? st->m.n_virtuals : 0;
        const int hw_row = 1 + nvv;        // first hardware row index
        const int hw_col = 1 + nvv;        // first hardware column index
        const int bodyB  = g.colHdrH + g.n_rows * g.cellH;

        // First VIRTUAL after the bridges. Bridges sort first, so this is
        // simply where the run of them ends - and it is 1 (no boundary to
        // draw) when there are none, which is the common case.
        int n_bridges = 0;
        for (int i = 0; st && i < nvv; i++) {
            if (st->m.virtuals[i].kind != EMU_SLOT_BRIDGE) break;
            n_bridges++;
        }
        const int vrt_row = 1 + n_bridges;
        const int vrt_col = 1 + n_bridges;

        // `end` is where the line stops. ALL FOUR now run the full width
        // and height.
        //
        // The blue pair used to stop at each other, because past that
        // crossing they entered the hardware-row x hardware-column
        // quadrant, and back then hardware met only the mixer - so the
        // rest of both hardware bands was empty space and a boundary
        // line there separated blank from blank. A device's capture can
        // reach a virtual again, so those bands carry real cells for
        // their whole length and the boundary means something end to
        // end, exactly as the orange pair always has.
        const int hwX  = MatrixColLeft(&g, hw_col);
        const int hwY  = g.colHdrH + hw_row * g.cellH;
        const int vrtX = MatrixColLeft(&g, vrt_col);
        const int vrtY = g.colHdrH + vrt_row * g.cellH;
        // With VAUXES a blue pair closes the Vasios (between them and the
        // Vauxes). Drawn after the green, so with no Vasios - the two
        // lines then coincide - blue is the one left visible. The last
        // pair, before the hardware, is red like the first.
        const int n_np = st ? st->m.n_vaux : 0;
        const int netX = MatrixColLeft(&g, MatrixNetColFirst(st ? &st->m : NULL));
        const int netY = g.colHdrH + MatrixNetColFirst(st ? &st->m : NULL) * g.cellH;
        struct { int horiz; int at; int end; COLORREF clr; } seps[8] = {
            { 1, g.colHdrH + 1 * g.cellH, contentW, kMixerSep  }, // below Mixer out
            { 0, MatrixColLeft(&g, 1),    bodyB,    kMixerSep  }, // right of Mixer in
            { 1, vrtY,                    contentW, kBridgeSep }, // above 1st virtual
            { 0, vrtX,                    bodyB,    kBridgeSep }, // left of 1st virtual
            { 1, netY,                    contentW, kHwSep     }, // above 1st Vaux
            { 0, netX,                    bodyB,    kHwSep     }, // left of 1st Vaux
            { 1, hwY,                     contentW, kMixerSep  }, // above 1st device
            { 0, hwX,                     bodyB,    kMixerSep  }, // left of 1st device
        };
        // Hardware last, so where a boundary coincides (no virtuals
        // defined) the device colour is the one left visible.
        for (int i = 0; i < 8; i++) {
            // The pair before the Vauxes exists only with Vauxes.
            if ((i == 4 || i == 5) && n_np == 0) continue;
            // With no bridges the after-the-bridges pair lands exactly on
            // the Mixer's, and with nothing but bridges on the next one:
            // skipped rather than drawn twice. By POSITION, not colour -
            // the colours may all be one (they are now).
            if ((i == 2 || i == 3) && (n_bridges == 0 || n_bridges == nvv)) continue;
            // 1 px: at 2 px a PS_SOLID stroke centres on the
            // boundary and straddles a pixel into each cell, which
            // read as heavy.
            HPEN sepPen = (i == 2 || i == 3) ? g_gdi.sep_bridge
                        : (i == 4 || i == 5) ? g_gdi.sep_hw
                                             : g_gdi.sep_mix;
            HPEN oldSep = (HPEN)SelectObject(hdc, sepPen);
            if (seps[i].horiz) {
                MoveToEx(hdc, 0, seps[i].at, NULL);
                LineTo(hdc, seps[i].end, seps[i].at);
            } else {
                MoveToEx(hdc, seps[i].at, 0, NULL);
                LineTo(hdc, seps[i].at, seps[i].end);
            }
            SelectObject(hdc, oldSep);
        }
    }

    MxPhase(4, &pmk);                      // grid lines and separators

    SelectObject(hdc, oldFont);
    SetViewportOrgEx(hdc, old_org.x, old_org.y, NULL);
}

// Configure scroll bars to reflect total content size vs visible area.
// Called from WM_SIZE, after device or virtual count changes, and once
// at creation. Clamps the current scroll position so the viewport
// doesn't sit past the end of the content if the window grew.
void MatrixUpdateScrollbars(HWND hwnd) {
    PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!st) return;
    MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
    int total_w = MatrixContentW(&g);
    int total_h = g.colHdrH + g.n_rows * g.cellH;

    RECT cl;
    GetClientRect(hwnd, &cl);
    int visible_w = cl.right - cl.left;
    int visible_h = cl.bottom - cl.top;

    // Clamp current scroll positions if the visible area now exceeds
    // the content (window grew, or content shrank after a delete).
    int max_x = total_w > visible_w ? total_w - visible_w : 0;
    int max_y = total_h > visible_h ? total_h - visible_h : 0;
    if (st->matrix_scroll_x > max_x) st->matrix_scroll_x = max_x;
    if (st->matrix_scroll_y > max_y) st->matrix_scroll_y = max_y;
    if (st->matrix_scroll_x < 0)     st->matrix_scroll_x = 0;
    if (st->matrix_scroll_y < 0)     st->matrix_scroll_y = 0;

    SCROLLINFO si = { sizeof(si) };
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL;
    si.nMin  = 0;
    si.nMax  = (total_w > 0) ? (total_w - 1) : 0;
    si.nPage = (UINT)visible_w;
    si.nPos  = st->matrix_scroll_x;
    SetScrollInfo(hwnd, SB_HORZ, &si, TRUE);

    si.nMax  = (total_h > 0) ? (total_h - 1) : 0;
    si.nPage = (UINT)visible_h;
    si.nPos  = st->matrix_scroll_y;
    SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
}

// Hit-test client-coords against the row-header column. Fills *row
// and returns 1 when (mx, my) lands on a row-header cell. Used to
// implement row selection (highlight + Delete-button enable).
static int MatrixHitTestRowHeader(HWND hwnd, int mx, int my, int* row) {
    PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!st) return 0;
    MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
    int cx = mx + st->matrix_scroll_x;
    int cy = my + st->matrix_scroll_y;
    if (cx >= g.rowHdrW)  return 0;   // not in left column
    if (cy <  g.colHdrH)  return 0;   // in the anchor area, not a row
    int r = (cy - g.colHdrH) / g.cellH;
    if (r < 0 || r >= g.n_rows) return 0;
    *row = r;
    return 1;
}

// Map client coords to a BODY cell (any body cell, forbidden included —
// the tooltip needs those too). Returns 1 + (*row, *col) on a cell;
// 0 on headers / outside the grid.
static int MatrixCellFromPoint(HWND hwnd, PanelState* st, int mx, int my,
                               int* row, int* col) {
    MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
    int cx = mx + st->matrix_scroll_x;
    int cy = my + st->matrix_scroll_y;
    if (cx < g.rowHdrW || cy < g.colHdrH) return 0;
    int r = (cy - g.colHdrH) / g.cellH;
    if (r < 0 || r >= g.n_rows) return 0;
    int c = -1;
    int x = g.rowHdrW;
    for (int i = 0; i < g.n_cols; i++) {
        if (cx >= x && cx < x + g.colW[i]) { c = i; break; }
        x += g.colW[i];
    }
    if (c < 0) return 0;
    *row = r;
    *col = c;
    return 1;
}

// Map client coords to a COLUMN HEADER. 1 + *col on one; 0 elsewhere.
// A Vaux is selected here, or by its row header.
static int MatrixHeaderColFromPoint(HWND hwnd, PanelState* st, int mx, int my,
                                    int* col) {
    MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
    const int cx = mx + st->matrix_scroll_x;
    const int cy = my + st->matrix_scroll_y;
    if (cy < 0 || cy >= g.colHdrH || cx < g.rowHdrW) return 0;
    int x = g.rowHdrW;
    for (int i = 0; i < g.n_cols; i++) {
        if (cx >= x && cx < x + g.colW[i]) { *col = i; return 1; }
        x += g.colW[i];
    }
    return 0;
}

// The selected Vaux's column, looked up by NAME each time, or -1.
int MatrixSelNetCol(const PanelState* st) {
    if (!st || !st->matrix_sel_net[0]) return -1;
    for (int i = 0; i < st->m.n_vaux; i++) {
        if (_wcsicmp(st->m.vaux[i], st->matrix_sel_net) == 0) {
            return MatrixNetColFirst(&st->m) + i;
        }
    }
    return -1;
}

// The endpoint buttons follow the selection: virtual rows (Rename takes
// one, Delete a set) or one Vaux, which the first button EDITS - a
// Vaux is an address and an output as well as a name.
void MatrixEndpointButtonsSync(PanelState* st) {
    if (!st || !st->hwnd_page_routing) return;
    const int net  = MatrixSelNetCol(st) >= 0;
    const int nsel = MatrixSelectedVirtuals(st);
    HWND ren = GetDlgItem(st->hwnd_page_routing, IDC_REN_VIRTUAL);
    if (ren) {
        SetWindowTextW(ren, net ? L"Edit endpoint" : L"Rename endpoint");
        EnableWindow(ren, net || nsel == 1);
    }
    HWND del = GetDlgItem(st->hwnd_page_routing, IDC_DEL_VIRTUAL);
    if (del) EnableWindow(del, net || nsel > 0);
    // Open settings: ONE row that has a page, or a Vaux (its dialog).
    HWND os = GetDlgItem(st->hwnd_page_routing, IDC_OPEN_SETTINGS);
    if (os) EnableWindow(os, net || MatrixRowHasSettings(st, MatrixSingleSelectedRow(st)));
}

// The one selected row, or -1 (none, or several).
int MatrixSingleSelectedRow(const PanelState* st) {
    if (!st) return -1;
    int row = -1;
    for (int r = 0; r < (int)_countof(st->matrix_row_sel); r++) {
        if (!st->matrix_row_sel[r]) continue;
        if (row >= 0) return -1;
        row = r;
    }
    return row;
}

// CLIENT-coordinate rect of one body cell: the inverse of the function
// above, and deliberately next to it. Both go through MatrixColLeft and
// the same scroll offsets, so a control placed with this lands exactly
// where a click resolved with that will find it.
static int MatrixCellRectPx(HWND hwnd, PanelState* st,
                            int row, int col, RECT* out) {
    if (!st || !out) return 0;
    MatrixGeom g;
    MatrixComputeGeom(hwnd, st, &g);
    if (row < 0 || row >= g.n_rows || col < 0 || col >= g.n_cols) return 0;
    out->left   = MatrixColLeft(&g, col) - st->matrix_scroll_x;
    out->right  = out->left + g.colW[col];
    out->top    = g.colHdrH + row * g.cellH - st->matrix_scroll_y;
    out->bottom = out->top + g.cellH;
    return 1;
}

// Hit-test client-coords (mx, my) against the matrix for CLICKS. On hit,
// fills (*row, *col) and returns 1. Headers, the area outside the grid,
// and forbidden cells return 0.
static int MatrixHitTest(HWND hwnd, int mx, int my, int* row, int* col) {
    PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!st) return 0;
    int r = -1, c = -1;
    if (!MatrixCellFromPoint(hwnd, st, mx, my, &r, &c)) return 0;
    if (MatrixCellForbidden(st ? &st->m : NULL, r, c)) return 0;
    *col = c;
    *row = r;
    return 1;
}

// Hit-test for column-divider drag handles. Tests within the column-
// header band only (y in [0, colHdrH] in content coords). Returns:
//   -1  no divider under cursor
//   -2  row-header right edge (resizes the leftmost label column)
//   c   right edge of column c (0..n_cols-1)
// (mx, my) are client coords; the function converts to content coords
// using the current scroll offsets.
static int MatrixHitTestDivider(HWND hwnd, int mx, int my) {
    PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!st) return -1;
    MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
    int cy = my + st->matrix_scroll_y;
    if (cy < 0 || cy >= g.colHdrH) return -1;
    int cx = mx + st->matrix_scroll_x;
    UINT dpi = GetWindowDpi(hwnd);
    int slack = MulDiv(4, (int)dpi, 96);
    if (slack < 3) slack = 3;
    // Row-header right edge.
    if (cx >= g.rowHdrW - slack && cx <= g.rowHdrW + slack) return -2;
    // Each column's right edge.
    int x = g.rowHdrW;
    for (int c = 0; c < g.n_cols; c++) {
        x += g.colW[c];
        if (cx >= x - slack && cx <= x + slack) return c;
    }
    return -1;
}

// Drop the row-header selection and put the buttons that act on it back
// to disabled.
//
// Shared by the two places that must drop it: a click on empty space
// INSIDE the grid, and a click anywhere on the page OUTSIDE the grid. A
// selection that survives clicking away reads as a control that has
// stopped responding - worse, Delete and Rename stay live for rows the
// user no longer believes are chosen, and Delete is not undoable.
static void MatrixClearSelection(PanelState* st) {
    if (!st) return;
    if (st->matrix_selected_row < 0 && !st->matrix_sel_net[0]) {
        int any = 0;
        for (int r = 0; r < (int)_countof(st->matrix_row_sel); r++) {
            if (st->matrix_row_sel[r]) { any = 1; break; }
        }
        if (!any) return;                  // already clear - no repaint
    }
    memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
    st->matrix_selected_row = -1;
    st->matrix_sel_anchor   = -1;
    st->matrix_sel_net[0]   = L'\0';
    if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, FALSE);
    MatrixEndpointButtonsSync(st);         // nothing selected: both disabled
}

// Can Router name `i` - row or column, they share the index - be selected
// (owner, 2026-12-05)? A Bridge, a Vasio or a Vaux: 1..n_virtuals, the Vaux
// last. The Mixer, boxes and aggregates are not; their names select
// nothing (a box's or an aggregate's row name still opens its settings on
// a double-click, WM_LBUTTONDBLCLK).
static int MatrixIndexSelectable(const EmuModel* m, int i) {
    return m && i >= 1 && i <= m->n_virtuals;
}

// A Bridge's or Vasio's name clicked - its row's or its column's: select
// it. Ctrl+click ADDS to (or removes from) the selection so several can be
// deleted in one go; Shift+click takes the range from the anchor; a plain
// click replaces it, which is what every list control does. (A Vaux is
// selected apart, by name - matrix_sel_net.)
static void MatrixSelectVirtual(HWND hwnd, PanelState* st, int row) {
    const int ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const int shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
    if (row >= 0 && row < (int)_countof(st->matrix_row_sel)) {
        if (shift && st->matrix_sel_anchor >= 0) {
            // Range from the anchor to here. Ctrl+Shift extends the
            // existing selection; Shift alone replaces it.
            int a = st->matrix_sel_anchor, b = row;
            if (a > b) { int t = a; a = b; b = t; }
            if (!ctrl) memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
            for (int r = a; r <= b && r < (int)_countof(st->matrix_row_sel); r++) {
                // A Vaux's row is never a selected row (it is selected by
                // name), a range across it included; nor is anything else
                // that cannot be selected.
                if (MatrixColIsVaux(&st->m, r) || !MatrixIndexSelectable(&st->m, r)) continue;
                st->matrix_row_sel[r] = 1;
            }
            // Anchor deliberately NOT moved: successive shift-clicks should
            // grow or shrink one range from a fixed end, not drag it along.
        } else if (ctrl) {
            st->matrix_row_sel[row] = st->matrix_row_sel[row] ? 0 : 1;
            st->matrix_sel_anchor = row;
        } else {
            memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
            st->matrix_row_sel[row] = 1;
            st->matrix_sel_anchor = row;
        }
    }
    st->matrix_selected_row = row;
    st->matrix_sel_net[0]   = L'\0';   // these or a Vaux, not both
    InvalidateRect(hwnd, NULL, FALSE);
    // Rename takes ONE target; delete takes a set.
    MatrixEndpointButtonsSync(st);
}

static LRESULT CALLBACK MatrixWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCCREATE: {
        // Capture the PanelState pointer the creator passed via lpCreateParams.
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    case WM_NCDESTROY:
        // The cached brushes, pens and font (MatrixGdiEnsure) go with the
        // window. Windows would reclaim them at exit either way; released
        // here so a handle count taken at shutdown reads clean, and so a
        // matrix recreated later builds them against the new DPI.
        MatrixGdiRelease();
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_CREATE: {
        // Per-cell tooltip: one TTF_SUBCLASS tool spanning the client
        // area; WM_MOUSEMOVE swaps its text as the hovered cell changes.
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        st->matrix_tip_row = st->matrix_tip_col = -99;
        st->matrix_tip_wait = 0;
        st->matrix_tooltip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
            WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
            hwnd, NULL,
            (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE), NULL);
        if (st->matrix_tooltip) {
            TOOLINFOW ti;
            memset(&ti, 0, sizeof(ti));
            ti.cbSize   = sizeof(ti);
            ti.uFlags   = TTF_SUBCLASS;
            ti.hwnd     = hwnd;
            ti.uId      = 1;
            ti.lpszText = (LPWSTR)L"";
            GetClientRect(hwnd, &ti.rect);
            SendMessageW(st->matrix_tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            // Enable \n line breaks and give multi-line tips reading time.
            SendMessageW(st->matrix_tooltip, TTM_SETMAXTIPWIDTH, 0, 380);
            SendMessageW(st->matrix_tooltip, TTM_SETDELAYTIME,
                         TTDT_AUTOPOP, 15000);
            PanelTipDelays(st->matrix_tooltip);
        }
        return 0;
    }

    case WM_TIMER: {
        // The next cell's tip, EMU_TIP_RESHOW_MS after the shown one was
        // hidden - if the pointer still rests on the grid and that cell
        // has one (a header's is empty).
        if (wp != MATRIX_TIP_TIMER) break;
        KillTimer(hwnd, MATRIX_TIP_TIMER);
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st || !st->matrix_tip_wait) return 0;
        st->matrix_tip_wait = 0;
        POINT pt;
        if (!st->matrix_tooltip || st->matrix_drag_target != -1 ||
            (st->matrix_tip_row < 0 && st->matrix_tip_row != -2) ||
            !GetCursorPos(&pt) || WindowFromPoint(pt) != hwnd) return 0;
        SendMessageW(st->matrix_tooltip, TTM_POPUP, 0, 0);
        return 0;
    }
    case WM_SIZE: {
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (st && st->matrix_tooltip) {
            TOOLINFOW ti;
            memset(&ti, 0, sizeof(ti));
            ti.cbSize = sizeof(ti);
            ti.hwnd   = hwnd;
            ti.uId    = 1;
            GetClientRect(hwnd, &ti.rect);
            SendMessageW(st->matrix_tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
        }
        MatrixUpdateScrollbars(hwnd);
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        {
            LARGE_INTEGER mx_t0 = {0}, mx_t1;
            const int mx_on = MxProfOn();
            if (mx_on) QueryPerformanceCounter(&mx_t0);
            MatrixPaint(hwnd, hdc);
            if (mx_on) {
                QueryPerformanceCounter(&mx_t1);
                g_mx_paint_ticks += mx_t1.QuadPart - mx_t0.QuadPart;
                g_mx_paint_n++;
                MxProfReport();
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        // We paint the entire client area in WM_PAINT; tell the system
        // not to do its own erase-then-flicker.
        return 1;

    case WM_LBUTTONDOWN: {
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        int mx = (int)(short)LOWORD(lp);
        int my = (int)(short)HIWORD(lp);

        // Divider drag has priority over cell-click — clicking right on
        // a column edge starts a resize, not a checkbox toggle.
        int target = MatrixHitTestDivider(hwnd, mx, my);
        if (target != -1) {
            MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
            st->matrix_drag_target    = target;
            st->matrix_drag_start_mx  = mx;
            st->matrix_drag_start_w_px = (target == -2)
                                            ? g.rowHdrW
                                            : g.colW[target];
            SetCapture(hwnd);
            return 0;
        }

        int row = -1, col = -1;
        if (MatrixHitTest(hwnd, mx, my, &row, &col)) {
            // On a routed Mixer Out cell the right-hand half is the mix
            // selector, not part of the route toggle. Tested first, or
            // the toggle would swallow it and unticking the route would
            // be the only thing a click there could do.
            RECT cell;
            const int ck = st->m.routing[row][col];
            const int c_src = MatrixCellIsPairSrc(st, row, col, ck);
            if (MatrixCellRectPx(hwnd, st, row, col, &cell) &&
                (MatrixCellIsMixSink(row, col, ck) || c_src ||
                 MatrixCellIsPairSink(st, row, col, ck))) {
                RECT btn;
                MatrixMixCellParts(hwnd, cell,
                                   MatrixCellWide(st, row, col),
                                   NULL, NULL, &btn);
                if (mx >= btn.left && mx < btn.right &&
                    my >= btn.top  && my < btn.bottom) {
                    // ONE menu for whichever selectors this cell has - a
                    // Mixer Out cell into an aggregate has both, and two
                    // buttons do not fit a matrix cell.
                    const int pick = MatrixSelectorMenu(hwnd, &btn, st,
                                                        row, col, ck);
                    if (pick >= 200) {
                        // A mirror tick toggled; the last one stays.
                        const unsigned cur = RoutingSinkPairMaskGet(&st->m, col);
                        const unsigned want = cur ^ (1u << (pick - 200));
                        if (want) {
                            RoutingSinkPairMaskSet(&st->m, col, want);
                            InvalidateRect(hwnd, NULL, FALSE);
                        }
                    } else if (pick >= 100) {
                        const int want = pick - 100;
                        const int cur = c_src ? RoutingSrcPairGet(&st->m, row)
                                              : RoutingSinkPairGet(&st->m, col);
                        if (want != cur) {
                            if (c_src) RoutingSrcPairSet(&st->m, row, want);
                            else       RoutingSinkPairSet(&st->m, col, want);
                            InvalidateRect(hwnd, NULL, FALSE);
                        }
                    } else if (pick >= 0 &&
                               pick != RoutingSinkMixGet(&st->m, col)) {
                        RoutingSinkMixSet(&st->m, col, pick);
                        InvalidateRect(hwnd, NULL, FALSE);
                    }
                    return 0;
                }
            }
            // Body cell — toggle the routing. Onto a box or an aggregate
            // a host holds too: under rule A the route just waits
            // (MatrixIndexHeldByHost draws it paused).
            MatrixApplyClick(&st->m, row, col);
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (MatrixHitTestRowHeader(hwnd, mx, my, &row) &&
                   MatrixColIsVaux(&st->m, row)) {
            // A VAUX'S ROW header selects the Vaux, as its column
            // header does - never as a row: the row selection is what the
            // slot actions (rename, delete) act on, and a Vaux is no
            // slot. Edit and Delete endpoint then open its own dialog.
            memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
            st->matrix_selected_row = -1;
            st->matrix_sel_anchor   = -1;
            wcsncpy_s(st->matrix_sel_net, _countof(st->matrix_sel_net),
                      st->m.vaux[row - MatrixNetColFirst(&st->m)], _TRUNCATE);
            InvalidateRect(hwnd, NULL, FALSE);
            MatrixEndpointButtonsSync(st);
        } else if (MatrixHitTestRowHeader(hwnd, mx, my, &row) &&
                   MatrixIndexSelectable(&st->m, row)) {
            // A Bridge's or Vasio's row name - select it. The Mixer's, a
            // box's and an aggregate's select nothing (the last branch).
            MatrixSelectVirtual(hwnd, st, row);
        } else if (MatrixHeaderColFromPoint(hwnd, st, mx, my, &col) &&
                   MatrixColIsVaux(&st->m, col)) {
            // A VAUX'S column HEADER selects it too: what Edit and
            // Delete endpoint then act on.
            memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
            st->matrix_selected_row = -1;
            st->matrix_sel_anchor   = -1;
            wcsncpy_s(st->matrix_sel_net, _countof(st->matrix_sel_net),
                      st->m.vaux[col - MatrixNetColFirst(&st->m)], _TRUNCATE);
            InvalidateRect(hwnd, NULL, FALSE);
            MatrixEndpointButtonsSync(st);
        } else if (MatrixHeaderColFromPoint(hwnd, st, mx, my, &col) &&
                   MatrixIndexSelectable(&st->m, col)) {
            // A Bridge's or Vasio's COLUMN name selects it as its row name
            // does - the same index, so the same selection.
            MatrixSelectVirtual(hwnd, st, col);
        } else {
            // Empty space inside the grid - past the last row, a cell that
            // is not part of the routable surface, or a name that cannot be
            // selected (the Mixer, a box, an aggregate). Nothing selectable
            // was hit, so drop the selection instead of leaving it stranded.
            MatrixClearSelection(st);
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        int mx = (int)(short)LOWORD(lp);

        if (st->matrix_drag_target != -1) {
            UINT dpi = GetWindowDpi(hwnd);
            int delta_px = mx - st->matrix_drag_start_mx;
            int new_w_px = st->matrix_drag_start_w_px + delta_px;
            // Convert to 96-dpi logical and clamp.
            int new_w_96 = MulDiv(new_w_px, 96, (int)dpi);
            int min96, max96;
            if (st->matrix_drag_target == -2) {
                min96 = MATRIX_ROWHDR_W_MIN_96;
                max96 = MATRIX_ROWHDR_W_MAX_96;
            } else {
                min96 = MATRIX_COL_W_MIN_96;
                max96 = MATRIX_COL_W_MAX_96;
                // Don't allow dragging the column narrower than its
                // header text — keeps the title visible at all times.
                int hdr_min_96 = MulDiv(
                    MatrixColHeaderMinPx(hwnd, st, st->matrix_drag_target),
                    96, (int)dpi);
                if (min96 < hdr_min_96) min96 = hdr_min_96;
            }
            if (new_w_96 < min96) new_w_96 = min96;
            if (new_w_96 > max96) new_w_96 = max96;
            // NOTHING TO REDRAW IF NOTHING MOVED.
            //
            // Mouse moves arrive far faster than this width changes: the
            // pointer reports every pixel it crosses, the width is stored
            // at 96 dpi so several pointer positions round to one value,
            // and both ends are clamped so a drag pushed against a rail
            // reports a move a hundred times a second and changes nothing
            // each time. Every one of those repainted the whole matrix.
            {
                int* slot = (st->matrix_drag_target == -2)
                                ? &st->matrix_rowhdr_w96
                                : &st->matrix_col_w96[st->matrix_drag_target];
                if (*slot == new_w_96) return 0;
                *slot = new_w_96;
            }
            // EVERY MOVE REPAINTS, and that is deliberate.
            //
            // Rate-limiting this to one repaint per frame was tried
            // (2026-09-10) and reverted. It halved what a drag costs and
            // it was felt immediately: a divider is DIRECT MANIPULATION,
            // so any gate puts up to a frame between the pointer and the
            // line under it, and judder is what that reads as. Two
            // versions were judged - a coarse GetTickCount gate that
            // landed at ~31 fps, then a QPC one at a true 60 - and both
            // were worse to use than painting every move. Latency wins
            // here; the paint was made cheaper instead (the batched grid
            // segments and the GDI object cache).
            //
            // If it is ever worth revisiting, the lever is skipping work
            // outside `ps.rcPaint`: fewer pixels per paint rather than
            // fewer paints per second, which costs no latency at all.
            MatrixUpdateScrollbars(hwnd);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        // Not dragging — keep the per-cell tooltip's text in sync with
        // the hovered cell. Empty text on headers / outside hides it.
        if (st->matrix_tooltip) {
            int my = (int)(short)HIWORD(lp);
            int r = -1, c = -1;
            if (!MatrixCellFromPoint(hwnd, st, mx, my, &r, &c)) {
                r = c = -1;
                // A VAUX's header has a tip of its own (row -2): it is
                // the one column whose header is also a control.
                int hc = -1;
                if (MatrixHeaderColFromPoint(hwnd, st, mx, my, &hc) &&
                    MatrixColIsVaux(&st->m, hc)) {
                    r = -2;
                    c = hc;
                }
            }
            if (r != st->matrix_tip_row || c != st->matrix_tip_col) {
                st->matrix_tip_row = r;
                st->matrix_tip_col = c;
                // One tool covers every cell, so the tooltip would swap a
                // SHOWN tip's text at once. Hide it and show the new cell's
                // EMU_TIP_RESHOW_MS later instead (WM_TIMER), restarting
                // while the pointer keeps crossing cells. A tip not shown
                // waits for the pointer to rest EMU_TIP_INITIAL_MS
                // (emusbk_panel_tip.c).
                if (IsWindowVisible(st->matrix_tooltip) || st->matrix_tip_wait) {
                    SendMessageW(st->matrix_tooltip, TTM_POP, 0, 0);
                    st->matrix_tip_wait = 1;
                    SetTimer(hwnd, MATRIX_TIP_TIMER, EMU_TIP_RESHOW_MS, NULL);
                }
                wchar_t tip[512] = L"";
                if (r >= 0) MatrixBuildCellTip(st, r, c, tip, _countof(tip));
                else if (r == -2) MatrixBuildNetHeaderTip(st, c, tip, _countof(tip));
                TOOLINFOW ti;
                memset(&ti, 0, sizeof(ti));
                ti.cbSize   = sizeof(ti);
                ti.hwnd     = hwnd;
                ti.uId      = 1;
                ti.lpszText = tip;
                SendMessageW(st->matrix_tooltip, TTM_UPDATETIPTEXTW,
                             0, (LPARAM)&ti);
            }
        }
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        // A NAME DOUBLE-CLICKED opens its settings (owner, 2026-11-02; the
        // column names and the Vaux too, 2026-12-05): a Vasio's own page, a
        // Vaux's dialog, a box's - as on the Devices tab - an aggregate's.
        // A row's name or its column's: the matrix is square, one index.
        // The first click of the pair selected a Vasio or a Vaux; a box or
        // an aggregate is not selectable (owner, 2026-12-05) - this is the
        // one way its settings open from the Router. The Mixer and a
        // bridge have none.
        // A double-click anywhere else is two clicks, as before.
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        const int mx = (int)(short)LOWORD(lp);
        const int my = (int)(short)HIWORD(lp);
        int idx = -1;
        if (MatrixHitTestDivider(hwnd, mx, my) == -1 &&
            (MatrixHitTestRowHeader(hwnd, mx, my, &idx) ||
             MatrixHeaderColFromPoint(hwnd, st, mx, my, &idx))) {
            if (MatrixColIsVaux(&st->m, idx)) {
                // By name, not through the selection: a COPY - the dialog
                // can rename it, and the model re-enumerates under it.
                wchar_t name[80];
                wcsncpy_s(name, _countof(name),
                          st->m.vaux[idx - MatrixNetColFirst(&st->m)], _TRUNCATE);
                VauxDialog(GetParent(hwnd), st, name, NULL);
                return 0;
            }
            if (MatrixRowHasSettings(st, idx)) {
                MatrixRowOpenSettings(st, GetParent(hwnd), idx);
                return 0;
            }
        }
        return SendMessageW(hwnd, WM_LBUTTONDOWN, wp, lp);
    }

    case WM_LBUTTONUP: {
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        if (st->matrix_drag_target != -1) {
            st->matrix_drag_target = -1;
            ReleaseCapture();
        }
        return 0;
    }

    case WM_RBUTTONDOWN: {
        // Right-click a routed Mixer Out cell: back to Mix0.
        //
        // ANYWHERE in the cell, not just on the label. Right-click is
        // "reset this control to its default" throughout the mixer -
        // the fader to unity, the knob to centre, the Mix button to Mix0
        // - and the only resettable thing in this cell is the mix, so
        // demanding the label be hit exactly would be precision for no
        // purpose. The dot is not reset by it: unrouting is what the
        // left button does, and a right-click that silently removed a
        // route would be a nasty surprise.
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);
        int row = -1, col = -1;
        if (!MatrixHitTest(hwnd, mx, my, &row, &col)) return 0;
        {
            const int ck = st->m.routing[row][col];
            int did = 0;
            // BOTH, because right-click means "back to neutral" and a
            // cell with two selectors has two neutrals.
            if (MatrixCellIsMixSink(row, col, ck) &&
                RoutingSinkMixGet(&st->m, col) != 0) {
                RoutingSinkMixSet(&st->m, col, 0);
                did = 1;
            }
            // Neutral is 1/2 alone: mirror ticks reset with it.
            if (MatrixCellIsPairSink(st, row, col, ck) &&
                (RoutingSinkPairGet(&st->m, col) != 0 ||
                 RoutingSinkPairMaskGet(&st->m, col) != 1u)) {
                RoutingSinkPairSet(&st->m, col, 0);
                did = 1;
            }
            if (MatrixCellIsPairSrc(st, row, col, ck) &&
                RoutingSrcPairGet(&st->m, row) != 0) {
                RoutingSrcPairSet(&st->m, row, 0);
                did = 1;
            }
            if (did) InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_CAPTURECHANGED: {
        // If capture is yanked away (Esc, focus change), abort the
        // drag cleanly so the next click doesn't pick up where we
        // left off.
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (st) st->matrix_drag_target = -1;
        return 0;
    }

    case WM_SETCURSOR: {
        // Show the column-resize cursor when hovering on a divider
        // (only inside our own client area).
        if ((HWND)wp == hwnd && LOWORD(lp) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
            if (st && (st->matrix_drag_target != -1 ||
                       MatrixHitTestDivider(hwnd, pt.x, pt.y) != -1)) {
                SetCursor(LoadCursorW(NULL, IDC_SIZEWE));
                return TRUE;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    case WM_HSCROLL:
    case WM_VSCROLL: {
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        int bar = (msg == WM_HSCROLL) ? SB_HORZ : SB_VERT;
        SCROLLINFO si = { sizeof(si) };
        si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, bar, &si);
        int new_pos = si.nPos;
        MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
        int hline = (g.n_cols > 0) ? g.colW[0] : g.cellH;
        int line = (bar == SB_HORZ) ? hline : g.cellH;
        switch (LOWORD(wp)) {
        case SB_LINEUP:        new_pos -= line;     break;   // SB_LINELEFT alias
        case SB_LINEDOWN:      new_pos += line;     break;   // SB_LINERIGHT alias
        case SB_PAGEUP:        new_pos -= si.nPage; break;   // SB_PAGELEFT alias
        case SB_PAGEDOWN:      new_pos += si.nPage; break;   // SB_PAGERIGHT alias
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: new_pos = si.nTrackPos; break;
        case SB_TOP:           new_pos = si.nMin;   break;   // SB_LEFT alias
        case SB_BOTTOM:        new_pos = si.nMax;   break;   // SB_RIGHT alias
        }
        int max_pos = si.nMax - (int)si.nPage + 1;
        if (max_pos < 0) max_pos = 0;
        if (new_pos < 0)       new_pos = 0;
        if (new_pos > max_pos) new_pos = max_pos;
        si.fMask = SIF_POS;
        si.nPos  = new_pos;
        SetScrollInfo(hwnd, bar, &si, TRUE);
        if (bar == SB_HORZ) st->matrix_scroll_x = new_pos;
        else                st->matrix_scroll_y = new_pos;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        // Wheel = vertical scroll, three lines per detent (Windows default).
        PanelState* st = (PanelState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (!st) return 0;
        int delta = GET_WHEEL_DELTA_WPARAM(wp);

        // OVER A CELL'S MIX SELECTOR the wheel cycles the mix instead of
        // scrolling the matrix, the same as over a strip's Mix button.
        //
        // lParam is in SCREEN coordinates for this message - unlike
        // every button message in this proc, which is why the two do not
        // share their coordinate handling.
        {
            POINT pt;
            pt.x = (int)(short)LOWORD(lp);
            pt.y = (int)(short)HIWORD(lp);
            ScreenToClient(hwnd, &pt);
            int row = -1, col = -1;
            RECT cell, btn;
            const int ck = MatrixHitTest(hwnd, pt.x, pt.y, &row, &col)
                           ? st->m.routing[row][col] : 0;
            const int w_src = ck ? MatrixCellIsPairSrc(st, row, col, ck) : 0;
            if (ck &&
                (MatrixCellIsMixSink(row, col, ck) || w_src ||
                 MatrixCellIsPairSink(st, row, col, ck)) &&
                MatrixCellRectPx(hwnd, st, row, col, &cell)) {
                MatrixMixCellParts(hwnd, cell,
                                   MatrixCellWide(st, row, col),
                                   NULL, NULL, &btn);
                if (pt.x >= btn.left && pt.x < btn.right &&
                    pt.y >= btn.top  && pt.y < btn.bottom) {
                    st->matrix_mix_wheel += delta;
                    int notches = st->matrix_mix_wheel / WHEEL_DELTA;
                    if (notches == 0) return 0;   // eaten, not scrolled
                    st->matrix_mix_wheel -= notches * WHEEL_DELTA;

                    // THE MIX WHEN THERE IS ONE, else the pair.
                    //
                    // A Mixer Out cell into an aggregate carries both,
                    // and the wheel can only mean one thing - so it
                    // keeps the meaning it has had everywhere else and
                    // the pair is reached through the menu. A wheel that
                    // changed a different setting depending on which
                    // column it was over would be the surprise.
                    const int on_mix = MatrixCellIsMixSink(row, col, ck);
                    const int cur = on_mix ? RoutingSinkMixGet(&st->m, col)
                                  : w_src  ? RoutingSrcPairGet(&st->m, row)
                                           : RoutingSinkPairGet(&st->m, col);
                    const int n   = on_mix ? EMUSBK_MIX_COUNT
                                  : RoutingSinkPairCount(&st->m, w_src ? row : col);
                    if (n < 1) return 0;
                    // MINUS, matching the strips: wheel up steps toward
                    // the entry drawn at the top of the list. C's % keeps
                    // the sign of the dividend, so bias by a whole turn
                    // before taking it.
                    int next = cur - notches;
                    next %= n;
                    if (next < 0) next += n;
                    if (next != cur) {
                        if (on_mix)     RoutingSinkMixSet(&st->m, col, next);
                        else if (w_src) RoutingSrcPairSet(&st->m, row, next);
                        else            RoutingSinkPairSet(&st->m, col, next);
                        InvalidateRect(hwnd, NULL, FALSE);
                    }
                    return 0;
                }
            }
        }
        MatrixGeom g; MatrixComputeGeom(hwnd, st, &g);
        SCROLLINFO si = { sizeof(si) };
        si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, SB_VERT, &si);
        int new_pos = si.nPos - (delta * 3 * g.cellH) / WHEEL_DELTA;
        int max_pos = si.nMax - (int)si.nPage + 1;
        if (max_pos < 0) max_pos = 0;
        if (new_pos < 0)       new_pos = 0;
        if (new_pos > max_pos) new_pos = max_pos;
        si.fMask = SIF_POS;
        si.nPos  = new_pos;
        SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
        st->matrix_scroll_y = new_pos;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RegisterMatrixClass(HINSTANCE hInst) {
    static int registered = 0;
    if (registered) return;
    registered = 1;
    WNDCLASSEXW wc = { sizeof(wc) };
    // CS_DBLCLKS: a row's name double-clicked opens its settings.
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = MatrixWndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = kMatrixClassName;
    RegisterClassExW(&wc);
}

// =====================================================================
// Routing tab page proc.
// =====================================================================

// "Keep devices open" (Mixer\HoldDevice; on the Mixer tab until
// 2026-10-20 as "Reserve device when idle") - see
// EMUSBK_HUB_HOLD_DEVICE_DEFAULT, the single source of truth for the
// default.
//
// It covers INPUTS as well as outputs (HubCaptureWanted consults it): a
// setting that held only the output half of a device was not holding the
// device. With it OFF, an input ticked into Mixer in stops capturing once
// the mix has no destination - correct, but it also kills input metering
// exactly when a preamp gain is being set, which is what turning this ON
// restores.
static int RoutingHoldDeviceGet(void) {
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"HoldDevice", &v)) {
        return EMUSBK_HUB_HOLD_DEVICE_DEFAULT;
    }
    return v ? 1 : 0;
}

INT_PTR CALLBACK PageRoutingProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    (void)wp; (void)lp;
    switch (msg) {
    case WM_LBUTTONDOWN:
        // A click on the PAGE, which only arrives for the dialog's own
        // background - clicks on child controls go to those controls, so
        // pressing Delete or Rename does not clear the selection out from
        // under itself.
        {
            HWND parent = GetParent(hDlg);
            PanelState* st = (PanelState*)GetWindowLongPtrW(parent,
                                                            GWLP_USERDATA);
            MatrixClearSelection(st);
        }
        return TRUE;

    case WM_INITDIALOG: {
        HWND parent = GetParent(hDlg);
        PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);

        // Replace the IDC_MATRIX placeholder STATIC with our custom-class
        // child, sized identically so the .rc layout is the source of
        // truth for matrix position and the C code only deals with paint.
        HWND placeholder = GetDlgItem(hDlg, IDC_MATRIX);
        RECT r;
        GetWindowRect(placeholder, &r);
        MapWindowPoints(NULL, hDlg, (POINT*)&r, 2);
        DestroyWindow(placeholder);

        HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(hDlg, GWLP_HINSTANCE);
        st->hwnd_matrix = CreateWindowExW(
            0, kMatrixClassName, L"",
            WS_CHILD | WS_VISIBLE | WS_BORDER | WS_HSCROLL | WS_VSCROLL,
            r.left, r.top, r.right - r.left, r.bottom - r.top,
            hDlg, (HMENU)(LONG_PTR)IDC_MATRIX, hInst, st);

        // Initial population. Add/Delete refresh it via
        // OnVirtualsChanged, hotplug via the debounce timer, and
        // external edits via WMAPP_ROUTING_DIRTY.
        VirtualsEnumerate(&st->m);
        // Load persisted routing state from HKCU so reopening the
        // panel restores the user's last configuration.
        RoutingLoadAll(&st->m);
        // Re-range the scrollbars now the virtual count is known. The
        // matrix computed its range during CreateWindow's WM_SIZE, when
        // there were no virtuals and no devices — so without this the
        // grid paints every row and column while its bars stay sized
        // for an empty matrix, leaving them dead until an add/delete
        // happens to call OnVirtualsChanged.
        MatrixUpdateScrollbars(st->hwnd_matrix);
        // Selection starts unset — the Delete button is .rc-disabled
        // and the matrix shows no highlight band.
        st->matrix_selected_row = -1;
    st->matrix_sel_anchor   = -1;
    memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));

        // "Keep devices open". Materialised, so the registry, this box
        // and the hub never disagree on a fresh profile.
        CheckDlgButton(hDlg, IDC_MIXER_HOLD_DEV,
                       RoutingHoldDeviceGet() ? BST_CHECKED : BST_UNCHECKED);
        MixerWriteDword(L"HoldDevice", RoutingHoldDeviceGet() ? 1u : 0u);
        {
            HWND tip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
                                       WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                       CW_USEDEFAULT, CW_USEDEFAULT,
                                       CW_USEDEFAULT, CW_USEDEFAULT,
                                       hDlg, NULL, hInst, NULL);
            HWND cb = GetDlgItem(hDlg, IDC_MIXER_HOLD_DEV);
            if (tip && cb) {
                TTTOOLINFOW ti;
                memset(&ti, 0, sizeof(ti));
                ti.cbSize   = sizeof(ti);
                ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
                ti.hwnd     = hDlg;
                ti.uId      = (UINT_PTR)cb;
                ti.lpszText = (LPWSTR)
                    L"Keep routed devices open even while nothing is "
                    L"playing \x2014 OUTPUTS and INPUTS alike.\r\n\r\n"
                    L"ON: a device is open the moment a cell points at it. "
                    L"No warm-up on the first note. An input row keeps "
                    L"capturing with no destination, so its strip meters "
                    L"while you set the preamp gain.\r\n\r\n"
                    L"Either way, a program that opens the box's OWN ASIO "
                    L"entry gets it: the mixer steps aside until it closes "
                    L"the box, and the routes resume by themselves.\r\n\r\n"
                    L"OFF: a device is opened only while audio has somewhere "
                    L"to go, and closed a few seconds after it stops, "
                    L"leaving it free for other apps. An input ticked into "
                    L"Mixer in stops capturing when the mix has no "
                    L"destination \x2014 nothing would hear it, and holding "
                    L"the device would lock every DAW out of it. The cost "
                    L"is no input metering until a destination exists.";
                SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, 380);
                SendMessageW(tip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 30000);
                PanelTipDelays(tip);
            }
        }
        return TRUE;
    }

    case WM_COMMAND: {
        HWND parent = GetParent(hDlg);
        PanelState* st = (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
        if (!st) return FALSE;
        if (LOWORD(wp) == IDC_ADD_VIRTUAL) {
            AddVirtualAction(hDlg, st);
            return TRUE;
        }
        // HERE, on the page that owns the buttons: a button's WM_COMMAND
        // goes to its parent dialog and nowhere else. These two were moved
        // into the main dialog's handler on 2026-08-29 (with the preset
        // commands), which no click on this page ever reaches, and Rename
        // and Delete did nothing until 2026-09-17.
        if (LOWORD(wp) == IDC_REN_VIRTUAL) {
            RenameVirtualAction(hDlg, st);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_DEL_VIRTUAL) {
            DeleteVirtualAction(hDlg, st);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_OPEN_SETTINGS) {
            // The selected row's settings, or a selected Vaux's dialog.
            if (MatrixSelNetCol(st) >= 0) VauxEditAction(hDlg, st);
            else MatrixRowOpenSettings(st, hDlg, MatrixSingleSelectedRow(st));
            return TRUE;
        }
        if (LOWORD(wp) == IDC_RESET_ROUTING) {
            ResetRoutingAction(hDlg, st);
            return TRUE;
        }
        // BN_CLICKED ONLY. Buttons also send BN_SETFOCUS / BN_KILLFOCUS with
        // the same control id, and without this test every focus change wrote
        // the box's current state back - which once stamped a 0 over the
        // user's setting during dialog creation, turning device-hold off on
        // every panel start.
        if (LOWORD(wp) == IDC_MIXER_HOLD_DEV && HIWORD(wp) == BN_CLICKED) {
            MixerWriteDword(L"HoldDevice",
                IsDlgButtonChecked(hDlg, IDC_MIXER_HOLD_DEV) == BST_CHECKED
                    ? 1u : 0u);
            return TRUE;
        }
        return FALSE;
    }
    }
    return FALSE;
}
