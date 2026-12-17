// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_mixer.c — the Mixer tab's channel strips.
//
// A self-contained custom-drawn child window: one vertical strip per
// mixer member (name, level meter, fader, balance, mute, solo) plus a
// master meter column.
// It talks to the hub only through the shared strip block
// (asio/emusbk_strips.h) — live control one way, peak meters the other —
// and mirrors every change into HKCU so it survives a restart.
//
// Why custom-drawn rather than real controls: membership changes at
// runtime (a member's DAW starts or stops), so a control-per-field
// layout would mean creating and destroying dozens of HWNDs on the fly.
// Drawing it is less code, repaints cleanly at meter rate, and keeps
// this file independent of the panel's own state struct.
//
// Layout is a classic vertical channel strip per member — meter and
// fader side by side, balance under them, mute/solo at the bottom —
// with the master meter as the last column. Column width adapts to the
// window so the 8-member cap always fits without scrolling.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>   // tooltips for the strip name row
#include <stdio.h>
#include <stdlib.h>     // _countof, calloc/free
#include <math.h>
#include <wchar.h>

#include "../../hub/emusbk_strips.h"
#include "../../model/emusbk_mixer_view.h"  // the fader law, the meter scale and
#include "emusbk_l10n.h"
                                            // ballistics, the mix labels and
                                            // colours - shared, so the Qt mixer
                                            // is the same mixer
#include "../../engine/emusbk_contract.h"   // EmuRead*: the strip block is another process's
#include "../../engine/emusbk_settings.h"   // the settings store
#include "emusbk_panel_mixer.h"
#include "emusbk_panel_tip.h"                // how long a tooltip waits

// ---------------------------------------------------------------- layout ---
// All in 96-dpi logical pixels; scaled at paint time. A strip is a
// column: name / (meter | fader) / gain readout / balance / M+S.
// Preferred strip width. The meter+fader pair is only METER_W + gap +
// FADER_W wide and is centred in the column, so the column width is
// what sets the visible distance between one channel's pair and the
// next — not COL_GAP, which is already small.
#define COL_W_MAX    58     // preferred strip width
#define COL_GAP       4
#define PAD           6
#define SECT_GAP      8     // divide between the Channels and Master boxes
#define SECT_INSET    5     // breathing room inside a section frame
#define SECT_CAP_H   14     // caption band at the top of a section
// Extra tightening of the Master box's right edge, past the point where
// its two gaps are arithmetically equal. Purely by eye: the strip's
// right-hand side ends in the fader's empty track while its left ends in
// the solid meter, so matched gaps still read as loose on the right.
#define MASTER_BOX_TRIM 8
// Margin between the Mix box's right border and the window edge. Its own
// constant rather than PAD: the Channels box's left margin was the
// starting point, but the Mix box sits closer to the edge by eye.
#define MIX_RIGHT_MARGIN 0
#define NAME_H       15
#define GAINTXT_H    14
// Numeric peak readout, above the meter. Deliberately the SAME height
// as the gain readout below it: both rows centre their text, so a
// shorter row here left less padding under its glyphs and the gap above
// the meter read as tighter than the one below, even though the rects
// were separated by an identical S(2) either side.
#define PEAKTXT_H    GAINTXT_H
#define PAN_H        24     // balance knob: square-ish, so this is its size
// Mouse travel, in logical pixels, for the knob's full L..R sweep.
#define PAN_KNOB_TRAVEL 120
#define PANTXT_H     13
// The buttons SPAN THE STRIP (owner, 2026-12-07: the Mac strip's look),
// BTN_ROW_INSET in from either side of the column and centred on the
// COLUMN, not on the knob's nudged axis: M and S share a row half and
// half, Mono and Mix take all of it. Rounded (BTN_RADIUS), the Mac's
// light body when off. The Mac's sizes: 52 of a 58 strip, 16 high, the
// Mix button 18.
#define BTN_ROW_INSET 3
#define BTN_H        16     // the M / S (D) row
#define BTN_RADIUS    4
#define BTN_GAP       4     // between ANY two adjacent buttons: M to S
                            // across, and M/S to Mono to Mix down. One
                            // constant, so the horizontal and vertical
                            // spacing cannot drift apart - as BTN_GAP 4
                            // and a separate ROW_GAP 3, they scaled to 5
                            // and 4 device pixels and did.
// Mono, under M and S. WIDE rather than square: "Mono" does not
// abbreviate to one letter the way Mute, Solo and Dim do, and "MO"
// reads as nothing.
//
// No WIDTH constant: Mono and Mix take their left and right edges from
// the M and S rects themselves, so the three rows line up by
// construction. A width defined here as "2 * BTN_W + BTN_GAP" would
// be the same number by arithmetic and could still land a pixel off,
// because the pair's own left edge comes from an integer division.
#define MONO_H       16
// The Mix button, under Mono: the Mac's small pop-up button - the plain
// off body with the mix's colour as a DOT, its name, and the up/down
// chevron (MixerDrawMixButton). A little taller than the rows above, as
// on the Mac.
//
// It is not a COMBOBOX. The strips are custom-painted and scroll
// horizontally, so a child control would have to be created, moved and
// destroyed as members come and go.
#define MIXSEL_H     18
// One row of the drawn mix / mono list (MixMenuShow).
#define MIXMENU_ITEM_H 20

// Every mix has its colour (EmuMixColorRgb, the Mac's palette since
// 2026-12-07): the dot on the Mix button, in the list, and on the Mac's
// Router. A dot rather than a lit body, so a strip on Mix2 does not read
// as a button that is ON.
// The label for a mix value, ALL included. One function, so the strip
// button, the menu, the Status column and the tooltip cannot disagree
// about what a value is called.
static void MixLabel(int mix, wchar_t* out, size_t cch) {
    if (mix == EMUSBK_MIX_ALL) wcsncpy_s(out, cch, L"All", _TRUNCATE);
    else                       swprintf(out, cch, L"Mix%d", mix);
}

static COLORREF MixColor(int mix) {
    // The shared unit picks the colour (EmuMixColorRgb, 0xRRGGBB); this
    // only turns it into the platform's own type, so the two panels
    // colour a mix the same.
    const unsigned c = EmuMixColorRgb(mix);
    return RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
}

// No MIXMENU_W: the menu is exactly as wide as the button that opens it,
// and the button's width is computed (it spans M through S), so the menu
// takes the MEASURED rect rather than a constant that would have to be
// kept in step by hand. MixerUi::menu_w carries it from the click to
// WM_MEASUREITEM.
#define METER_W      14     // the meter column beside the fader
#define FADER_W      22
#define METER_FADER_GAP 2   // space between the meter and its fader

// Gain change per wheel notch, in centi-dB. 0.5 dB is a trim step:
// fine enough to place a level by ear, coarse enough that reaching
// silence from unity is not a scrolling marathon. Ctrl drops to 0.1 dB
// for matching two sources by ear, where half a dB is already audible.
#define MIXER_WHEEL_STEP_CDB      50
#define MIXER_WHEEL_STEP_FINE_CDB 10

// Balance per wheel notch, in the same -100..+100 the knob uses.
//
// Five is a twentieth of the throw: coarse enough to cross the image in
// a few flicks, fine enough to place a source by ear. Ctrl drops to one,
// which is the smallest step the control has - the same relationship the
// fader's two steps have, so one modifier means "finer" everywhere on
// this tab rather than something different per control.
#define MIXER_WHEEL_PAN_STEP      5
#define MIXER_WHEEL_PAN_STEP_FINE 1
#define TRAVEL_MIN   40     // don't draw a fader shorter than this
// The clip band has a ROW OF ITS OWN, directly above the meter.
//
// It used to be painted over the meter's top edge, which cost nothing
// most of the time but hid the very top of the scale exactly when a
// signal was up there - the band covered roughly +5 to +6 dB while lit.
// A few pixels of permanent travel is a better trade than an
// indication that disappears under the thing indicating it.
//
// The gap below it is deliberately a hairline: the band belongs to the
// meter and should read as its cap, not as a separate widget floating
// above it.
// The fader groove.
#define CLR_TRACK    RGB(0xD0, 0xD0, 0xD0)

#define CLIP_H       7      // painted height — the row
#define CLIP_GAP     1      // hairline between the band and the meter
// Still CLICKED taller than it is painted: 7 DIP of red reads clearly
// with no text on it, but is a mean mouse target for an acknowledge
// action. The extra height is taken UPWARD, into the space under the
// peak readout, which nothing else claims — so a generous target costs
// the meter nothing.
#define CLIP_HIT_H   14     // clickable height (>= CLIP_H)

// The bottom of the fader's travel, in centi-dB (= -inf).
#define FADER_MIN  EMUSBK_STRIP_GAIN_MIN

// Meter scale and ballistics.
// The meter's scale and ballistics are the shared unit's
// (model/emusbk_mixer_view.h): a meter on another scale reads a
// different level for the same signal.
#define METER_FLOOR_DB     EMU_METER_FLOOR_DB
#define METER_DECAY_DB     EMU_METER_DECAY_DB
#define METER_HOLD_TICKS   EMU_METER_HOLD_TICKS
#define METER_TIMER_ID      1
#define METER_TIMER_MS     50
// The next name's tooltip, EMU_TIP_RESHOW_MS after the shown one was hidden
// (MixerTipUpdate; emusbk_panel_tip.h).
#define MIXER_TIP_TIMER     2

// What the mouse is currently dragging.
#define DRAG_NONE   0
#define DRAG_GAIN   1
#define DRAG_PAN    2

typedef EmuMeterState MeterState;   // the shared unit's

typedef struct {
    HANDLE            map;
    EmusbkStripBlock* blk;
    LONG              generation;      // last seen; refresh names on change
    MeterState        meter[EMUSBK_STRIPS_MAX][2];
    MeterState        master[2];
    int               was_visible;     // for the hidden -> visible edge
    int               drag;            // DRAG_*
    int               drag_col;        // strip being dragged
    // Leftover wheel travel. High-resolution wheels and touchpads send
    // deltas smaller than WHEEL_DELTA, so dividing each message on its
    // own would floor every one of them to zero and the fader would
    // never move.
    int               wheel_accum;
    // Drag origin for RELATIVE controls. The fader maps mouse position
    // straight onto a value, which is right for a track you can point
    // at — but a knob has no position to point at, so grabbing one has
    // to move it from where it already is, not jump it to wherever the
    // pointer happens to be.
    int               drag_y0;
    LONG              drag_v0;
    // Horizontal scroll of the Channels box, in pixels. Members only —
    // the master is anchored to the right edge and never scrolls.
    int               scroll_x;
    // Clip-band hold, in meter ticks, per strip per stereo channel plus
    // the master. The latch in the shared block is read-and-CLEARED like
    // the peaks; what keeps the band lit is this countdown, re-armed on
    // every fresh detection. Without it the band stayed until clicked,
    // so a single transient from an hour ago still looked current.
    int               clip_hold[EMUSBK_STRIPS_MAX][2];
    int               master_clip_hold[2];
    // Tooltip for the strip NAME row. The name is drawn with
    // DT_END_ELLIPSIS in a column narrower than some member names
    // ("Tracker Pre in" and friends), so the one thing identifying a
    // strip is the first thing to get cut. A single rect tool spans the
    // window and its text is swapped on hover — dozens of per-strip
    // tools would have to be rebuilt on every scroll and resize.
    HWND              tip;
    int               tip_row;      // strip under the cursor; -2 = none yet
    int               tip_wait;     // MIXER_TIP_TIMER runs: a tip follows
    // "Filter by mix": the Channels box lists just the members
    // of the mix the master is showing. A VIEW filter - nothing is muted
    // or unrouted by it, and the mixing is unchanged.
    int               show_mix_only;
} MixerUi;

// The master strip currently on screen.
//
// There are EMUSBK_MIX_COUNT masters and the Mix selector under the
// master's Mono button chooses which one this panel shows and drives.
// One helper rather than blk->master[blk->master_sel] spelled out at
// thirty call sites — and it CLAMPS, because master_sel lives in shared
// memory where another process could put anything in it.
// Which mix is on screen, clamped. Separate from MixMaster because
// several places want the INDEX - to save under, to draw in the
// selector, to hand to the popup as the checked item.
static int MixSelected(MixerUi* ui) {
    const int sel = ui->blk ? EmuReadIndex(ui->blk->master_sel, EMUSBK_MIX_COUNT) : -1;
    return sel < 0 ? 0 : sel;
}

// Registry value name for one mix's copy of a master setting. The mirror
// of HubMixValueName in asio/emusbk_hub.cpp - the two must agree, and
// the reason Mix0 is unsuffixed is written up there.
static void MixValueName(wchar_t* out, size_t cch,
                         const wchar_t* base, int mix) {
    if (mix <= 0) wcsncpy_s(out, cch, base, _TRUNCATE);
    else          swprintf(out, cch, L"%s%d", base, mix);
}

static EmusbkMasterMix* MixMaster(MixerUi* ui) {
    return (EmusbkMasterMix*)&ui->blk->master[MixSelected(ui)];
}

// OVER, on a member: the signal passed 0 dBFS and NOTHING WAS LOST,
// because the bus is 64-bit double. Deliberately off the green-amber-red
// ramp — amber sat on it and read as "one step from red", a milder
// version of the same event, when this is a different event entirely.
//
// Violet-leaning so the blue channel is unambiguous: a pink-leaning
// magenta reads as red on a 14-pixel band, which would defeat the point.
// It also survives red-green colourblindness against the master's red,
// where amber did not — both of those collapse toward yellow-brown.
//
// The BAR and the BAND share it. They did not at first, and a member
// over 0 then showed a red bar under a magenta band, which is the same
// contradiction one element over.
#define CLR_OVER_MEMBER  RGB(0xFF, 0x74, 0x56)

// How long a clip band stays lit after the last detection. Long enough
// to catch out of the corner of an eye, short enough that what it shows
// is still what is happening.
#define CLIP_HOLD_MS   2500
#define CLIP_HOLD_TICKS (CLIP_HOLD_MS / METER_TIMER_MS)

#define ZONE_MUTE 3
#define ZONE_SOLO 4
#define ZONE_CLIP 5   // master CLIP latch — click to acknowledge
#define ZONE_MONO 6   // the Mono button (no audio effect yet)
#define ZONE_MIX  7   // the Mix selector — opens a four-item popup

static const wchar_t kMixerClass[] = L"EmusbkMixerStrips";

// ------------------------------------------------ group-box restyling ---
//
// The other tabs use real GROUPBOX controls, whose frame is drawn by the
// theme — there is no colour to set. To give every box in the panel one
// border colour they are subclassed and painted here, which also keeps
// the Mixer's custom sections and the ordinary boxes from drifting apart
// again.
//
// Classic subclassing (GWLP_WNDPROC) rather than SetWindowSubclass: the
// latter lives in comctl32.lib, which the panel does not link, and one
// subclass per control does not need the chaining the newer API buys.

// Defined with the utilities below; the S() macro is not in scope up
// here, so this block scales with MulDiv directly.
static UINT MixDpi(HWND hwnd);

static LRESULT CALLBACK PanelGroupBoxProc(HWND h, UINT msg,
                                          WPARAM wp, LPARAM lp) {
    WNDPROC prev = (WNDPROC)GetPropW(h, L"emusbkPrevProc");
    if (!prev) return DefWindowProcW(h, msg, wp, lp);

    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        UINT dpi = MixDpi(h);
        RECT r;
        GetClientRect(h, &r);

        wchar_t cap[128] = L"";
        GetWindowTextW(h, cap, (int)_countof(cap));

        HFONT font = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
        HFONT oldf = font ? (HFONT)SelectObject(hdc, font) : NULL;
        SetBkMode(hdc, TRANSPARENT);

        // Safe only because the control carries WS_CLIPSIBLINGS and sits
        // at the bottom of the z-order (see PanelStyleGroupBoxProc):
        // these boxes ENCLOSE sibling controls — the routing matrix, the
        // device list, the status pane — so an unclipped fill paints over
        // them and erases their scrollbars with them.
        FillRect(hdc, &r, GetSysColorBrush(COLOR_BTNFACE));

        // Frame starts half a caption-height down, so the text sits ON
        // the top edge the way a themed group box draws it.
        TEXTMETRICW tm;
        GetTextMetricsW(hdc, &tm);
        RECT box = r;
        box.top += tm.tmHeight / 2;

        HPEN    pn = CreatePen(PS_SOLID, MulDiv(1,(int)dpi,96), EMUSBK_BOX_BORDER);
        HGDIOBJ op = SelectObject(hdc, pn);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, box.left, box.top, box.right, box.bottom);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(pn);

        if (cap[0]) {
            SIZE sz;
            int len = (int)wcslen(cap);
            if (GetTextExtentPoint32W(hdc, cap, len, &sz)) {
                RECT c = { r.left + MulDiv(8,(int)dpi,96), r.top,
                           r.left + MulDiv(8,(int)dpi,96) + sz.cx, r.top + tm.tmHeight };
                FillRect(hdc, &c, GetSysColorBrush(COLOR_BTNFACE));
                SetTextColor(hdc, GetSysColor(COLOR_BTNTEXT));
                DrawTextW(hdc, cap, -1, &c,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            }
        }

        if (oldf) SelectObject(hdc, oldf);
        EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_NCDESTROY) {
        // Restore before the window dies, or the prop outlives the HWND.
        SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)prev);
        RemovePropW(h, L"emusbkPrevProc");
    }
    return CallWindowProcW(prev, h, msg, wp, lp);
}

static BOOL CALLBACK PanelStyleGroupBoxProc(HWND child, LPARAM lp) {
    (void)lp;
    wchar_t cls[32] = L"";
    GetClassNameW(child, cls, (int)_countof(cls));
    if (_wcsicmp(cls, L"Button") != 0) return TRUE;
    LONG_PTR st = GetWindowLongPtrW(child, GWL_STYLE);
    if ((st & BS_TYPEMASK) != BS_GROUPBOX) return TRUE;
    if (GetPropW(child, L"emusbkPrevProc")) return TRUE;   // already done

    // A group box ENCLOSES other controls, so its own painting has to be
    // kept off them. The theme's frame-only drawing never had to care;
    // ours fills the client, so two things are required:
    //
    //   WS_CLIPSIBLINGS — excludes siblings ABOVE it in z-order from its
    //                     drawing, which is what makes the fill legal.
    //   HWND_BOTTOM     — puts the enclosed controls above it, so there
    //                     is something for that clip to exclude.
    //
    // Without the pair, the Router tab's matrix and its scrollbars get
    // painted over on every refresh.
    SetWindowLongPtrW(child, GWL_STYLE, st | WS_CLIPSIBLINGS);
    SetWindowPos(child, HWND_BOTTOM, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    WNDPROC prev = (WNDPROC)SetWindowLongPtrW(child, GWLP_WNDPROC,
                                              (LONG_PTR)PanelGroupBoxProc);
    SetPropW(child, L"emusbkPrevProc", (HANDLE)prev);
    InvalidateRect(child, NULL, TRUE);
    return TRUE;
}

void PanelStyleGroupBoxes(HWND page) {
    if (page) EnumChildWindows(page, PanelStyleGroupBoxProc, 0);
}

// ------------------------------------------------------------- utilities ---

typedef UINT (WINAPI *PFN_GetDpiForWindowM)(HWND);
static UINT MixDpi(HWND hwnd) {
    static PFN_GetDpiForWindowM pfn = NULL;
    static int resolved = 0;
    if (!resolved) {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        if (u) pfn = (PFN_GetDpiForWindowM)GetProcAddress(u, "GetDpiForWindow");
        resolved = 1;
    }
    if (pfn) return pfn(hwnd);
    HDC dc = GetDC(NULL);
    UINT d = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(NULL, dc);
    return d ? d : 96;
}
#define S(px) MulDiv((px), (int)dpi, 96)

// The hub publishes peaks already in centi-dBFS, so there is no
// conversion left to do here — only the silence sentinel to decode.
// It used to take a raw magnitude and do the log itself, which could
// not represent an over because the magnitude had been saturated to
// full scale before it was stored.
static double PeakToDb(LONG peak_cdb) {
    return EmuPeakToDb((long)peak_cdb);          // the shared unit's
}

// Attach to the hub's strip block; returns 0 while the hub isn't
// running (the tab then shows the "hub not running" hint).
static int MixerAttach(MixerUi* ui) {
    if (ui->blk) return 1;
    ui->map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE,
                               EMUSBK_STRIPS_MAP_NAME);
    if (!ui->map) return 0;
    ui->blk = (EmusbkStripBlock*)MapViewOfFile(ui->map, FILE_MAP_ALL_ACCESS,
                                               0, 0, sizeof(EmusbkStripBlock));
    if (!ui->blk) {
        CloseHandle(ui->map);
        ui->map = NULL;
        return 0;
    }
    return 1;
}

static void MixerDetach(MixerUi* ui) {
    if (ui->blk) { UnmapViewOfFile(ui->blk); ui->blk = NULL; }
    if (ui->map) { CloseHandle(ui->map);     ui->map = NULL; }
}

// The strip block lives in shared memory. The hub is its only writer, but
// the panel must not trust the fields blindly — a count past the array
// bound indexes off the end of the mapping, and an unterminated name walks
// into whatever follows it. Both are clamped at every read.

// Every member the hub has published, shown or not. Meters, clip
// latches and peak decay all run over THIS - a strip that is hidden is
// still mixing, and coming back to it should not find its meter frozen
// at whatever it read when you looked away.
static int MixerStripCountAll(const MixerUi* ui) {
    return EmuMixStripCountAll(ui ? ui->blk : NULL);   // the shared unit's
}

// How many strips are on SCREEN, which is what a column index counts.
//
// With "Filter by mix" ticked that is the members of the mix the
// master is showing, so the Channels box becomes the mix you are working
// on instead of every source in the system. Untucked it is everything,
// and a column is its own strip index again.
static int MixerStripCount(const MixerUi* ui) {
    if (!ui || !ui->blk) return 0;
    return EmuMixVisibleCount(ui->blk, ui->show_mix_only,
                              MixSelected((MixerUi*)ui));
}

// Which strip a visible column is. -1 if there is none.
//
// The identity when the filter is off, so the untouched case pays
// nothing but a comparison. Linear when it is on, which is fine: there
// are at most sixteen members and this runs at meter rate.
static int MixerStripIdx(const MixerUi* ui, int col) {
    if (!ui || !ui->blk) return -1;
    return EmuMixVisibleStripIdx(ui->blk, ui->show_mix_only,
                                 MixSelected((MixerUi*)ui), col);
}

// Copy a strip name out of the shared block, guaranteeing termination.
static void MixerStripName(const EmusbkStrip* s, wchar_t* out, size_t cch) {
    if (!out || cch == 0) return;
    out[0] = L'\0';
    if (!s) return;
    size_t n = cch - 1;
    if (n > EMUSBK_STRIP_NAME_CCH) n = EMUSBK_STRIP_NAME_CCH;
    size_t i = 0;
    for (; i < n && s->name[i]; i++) out[i] = s->name[i];
    out[i] = L'\0';
}

// The strip's name as the panel SHOWS it (MixerStripsSetShownName): a box
// renamed in the panel by that name. MixerStripName stays the key - the
// strip's settings are stored under it and the hub binds by it.
static MixerShownNameFn g_shown_name;

void MixerStripsSetShownName(MixerShownNameFn fn) { g_shown_name = fn; }

static void MixerStripShownName(const EmusbkStrip* s, wchar_t* out, size_t cch) {
    if (!out || cch == 0) return;
    if (!g_shown_name) { MixerStripName(s, out, cch); return; }
    wchar_t raw[EMUSBK_STRIP_NAME_CCH + 1];
    MixerStripName(s, raw, _countof(raw));
    g_shown_name(raw, out, cch);
}


// Read one persisted strip field, or `dflt` when it is absent.
static DWORD MixerLoadField(const wchar_t* member, const wchar_t* field,
                            DWORD dflt) {
    wchar_t key[240];
    swprintf(key, _countof(key),
             EMUSBK_REG_MIXER_W L"\\Strips\\%s", member);
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, field, &v)) return dflt;
    return v;
}

static DWORD MixerLoadMaster(const wchar_t* value, DWORD dflt) {
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, value, &v)) {
        return dflt;
    }
    return v;
}

static void MixerSaveField(const wchar_t* member, const wchar_t* field,
                           LONG value) {
    wchar_t key[240];
    swprintf(key, _countof(key),
             EMUSBK_REG_MIXER_W L"\\Strips\\%s", member);
    // signed values round-trip through the DWORD
    EmuSettingsSetDword(EMU_SETTINGS_USER, key, field, (DWORD)value);
}

// --------------------------------------------------------------- geometry ---
//
// Columns 0..count-1 are members; the master meter is the column after
// them. Everything derives from the client rect so the strips fill the
// window at any DPI.

typedef struct {
    int col_w;          // width of one strip (FIXED — strips never squeeze)
    int col_gap;        // gap between strips (DPI-scaled)
    int col_x0;         // left edge of column 0, already scrolled
    int master_col;     // index of the master column (== n_cols - 1)
    int master_x;       // left edge of the master column (absolute)
    RECT sect_members;  // the two framed sections, in client coords
    RECT sect_master;
    RECT clip_members;  // members must not paint outside this
    int  scroll_range;  // total member width beyond the visible box, or 0
    // peaktxt sits between the name and the top of the meter/fader pair.
    RECT name, peaktxt, meter, fader, gaintxt, pan, pantxt, mute, solo;
    RECT clip;      // the clip band, its own row above the meter
    RECT mono, mixsel;
} MixerGeom;

// Left edge of a column. Defined below, but the geometry needs it to
// place the section frames around the columns it has just laid out.
static int MixerColLeft(const MixerGeom* g, int col);

// Compute the layout for `n_cols` columns (members + master).
//
// `scroll` is the horizontal scroll offset in pixels, applied to the
// MEMBER columns only — the master is anchored and never moves.
static void MixerComputeGeom(HWND hwnd, int n_cols, MixerGeom* g,
                             int scroll) {
    UINT dpi = MixDpi(hwnd);
    RECT cl;
    GetClientRect(hwnd, &cl);
    if (n_cols < 1) n_cols = 1;

    // Strips are a FIXED width. They used to divide the available space
    // and squeeze toward COL_W_MIN as members were added, which made
    // every strip narrower each time a DAW opened one. Now they keep
    // their size and the Channels box scrolls instead.
    const int w   = S(COL_W_MAX);
    const int gap = S(COL_GAP);
    g->col_w      = w;
    g->col_gap    = gap;
    g->master_col = n_cols - 1;

    // Master box: pinned to the RIGHT edge, always, whatever the member
    // count is. Its width is one strip plus the frame's insets.
    const int master_box_w = w + 2 * S(SECT_INSET);
    int master_box_l = cl.right - S(PAD) - master_box_w;
    // Provisional. The box is content-fitted and then pinned to the
    // right margin at the end of this function, which supersedes this.
    if (master_box_l < S(PAD)) master_box_l = S(PAD);
    g->master_x = master_box_l + S(SECT_INSET);

    // Channels box: everything from the left edge up to the divide.
    const int members_l = S(PAD);
    int members_r = master_box_l - S(SECT_GAP);
    if (members_r < members_l + w) members_r = members_l + w;

    // How much member content there is, and therefore how far it can
    // scroll. n_cols includes the master, which is not in this box.
    const int members     = (n_cols > 1) ? n_cols - 1 : 0;
    const int content_w   = members > 0 ? members * w + (members - 1) * gap : 0;
    const int viewport_w  = (members_r - members_l) - 2 * S(SECT_INSET);
    int over = content_w - viewport_w;
    if (over < 0) over = 0;
    g->scroll_range = over;

    if (scroll < 0)    scroll = 0;
    if (scroll > over) scroll = over;
    g->col_x0 = members_l + S(SECT_INSET) - scroll;

    SetRect(&g->sect_members, members_l, 0, members_r, cl.bottom - S(1));
    SetRect(&g->sect_master,  master_box_l, 0,
            master_box_l + master_box_w, cl.bottom - S(1));
    // Members are clipped to the inside of their box, so a strip
    // scrolled past the edge cannot paint over the master.
    SetRect(&g->clip_members, members_l + S(1), 0,
            members_r - S(1), cl.bottom);

    // Horizontal split inside the column: meter | fader, centred.
    // The gap is ONE constant used by both the width sum and the fader's
    // left edge — as two separate literals, changing one and not the
    // other silently throws the pair off centre.
    int mw = S(METER_W), fw = S(FADER_W);
    int mf_gap = S(METER_FADER_GAP);
    // Centred on what is SEEN (owner, 2026-12-07): the meter's left edge
    // to the fader cap's right edge. The cap is half the fader rect wide,
    // centred in it (MixerDrawFader), so the rect's last quarter is empty
    // and centring the rects left the pair visibly off to the left of the
    // strip-wide buttons below.
    int seen = mw + mf_gap + fw * 3 / 4;
    int x = (w - seen) / 2;
    if (x < 0) x = 0;
    g->meter.left  = x;            g->meter.right = x + mw;
    g->fader.left  = x + mw + mf_gap;
    g->fader.right = g->fader.left + fw;
    // Exactly the meter's width: the band is its cap, and the two lanes
    // below it are the halves this one splits into.
    g->clip.left   = g->meter.left;
    g->clip.right  = g->meter.right;

    g->name.left    = 0;      g->name.right    = w;
    g->peaktxt.left = 0;      g->peaktxt.right = w;
    g->gaintxt.left = 0;      g->gaintxt.right = w;
    // ONE AXIS, the strip's own centre (owner, 2026-12-07): the name, the
    // knob and its readout sit on it, as do the strip-wide buttons and the
    // seen meter+fader pair above. The knob used to hang off the pair's
    // rect centre less an optical nudge, which put it left of the buttons
    // once they spanned the strip.
    const int strip_cx = w / 2;
    {
        int khalf = S(PAN_H) / 2;
        g->pan.left    = strip_cx - khalf;
        g->pan.right   = strip_cx + khalf;
        // Full column width for the text, recentred on the same axis, so
        // DT_CENTER lands it under the knob rather than under the column.
        g->pantxt.left  = strip_cx - w / 2;
        g->pantxt.right = g->pantxt.left + w;
        // The name row too — including the master's "Master" label,
        // which uses this same rect. Left on the column axis it was the
        // only thing in the strip not lining up with the rest.
        g->name.left  = strip_cx - w / 2;
        g->name.right = g->name.left + w;
    }
    // M and S split the strip-wide row, BTN_GAP between them (the Mac
    // strip). S takes its right edge from the row, so an odd pixel left
    // by the halving goes to the gap's left, never past the row.
    {
        const int row_l = S(BTN_ROW_INSET);
        const int row_r = w - S(BTN_ROW_INSET);
        const int half  = (row_r - row_l - S(BTN_GAP)) / 2;
        g->mute.left  = row_l;                  g->mute.right = row_l + half;
        g->solo.right = row_r;                  g->solo.left  = row_r - half;
    }

    // Mono and Mix span exactly M-through-S: same left edge as M, same
    // right edge as S. Taken from those rects rather than re-derived
    // from the same arithmetic, so the three rows cannot end up a pixel
    // apart at some DPI where a division rounds the other way.
    g->mono.left    = g->mute.left;
    g->mono.right   = g->solo.right;
    g->mixsel.left  = g->mute.left;
    g->mixsel.right = g->solo.right;

    // How much air the strip has at its SIDES, and therefore how much it
    // gets underneath.
    //
    // The master box closes on its content: its border sits SECT_INSET
    // outside the column, and the leftmost control sits `content_l` into
    // it, less the optical trim. That distance is the gap you see beside
    // the strip — so the bottom row is placed the same distance above the
    // frame, and the block sits in its box with equal air all round.
    //
    // Derived from the rects rather than set as a second constant beside
    // PAD, which is what it replaces: two hand-tuned numbers for one
    // visual relationship drift apart the moment either side changes.
    int content_l = g->meter.left;
    if (g->mute.left   < content_l) content_l = g->mute.left;
    if (g->pan.left    < content_l) content_l = g->pan.left;
    if (g->mono.left   < content_l) content_l = g->mono.left;
    if (g->mixsel.left < content_l) content_l = g->mixsel.left;

    int content_r = g->fader.right;
    if (g->solo.right   > content_r) content_r = g->solo.right;
    if (g->pan.right    > content_r) content_r = g->pan.right;
    if (g->mono.right   > content_r) content_r = g->mono.right;
    if (g->mixsel.right > content_r) content_r = g->mixsel.right;

    // The optical trim is for a strip whose right edge is the fader's
    // empty track. Since the buttons span the strip (2026-12-07) they are
    // its widest part, solid edge to edge, so no trim: trimmed, the Mix
    // box's border cut into D and Mix and the bottom row sat on the frame.
    const int box_trim = (g->fader.right >= content_r) ? S(MASTER_BOX_TRIM) : 0;

    // The gap the box leaves beside its WIDEST control.
    int edge_gap = S(SECT_INSET) + content_l - box_trim;
    if (edge_gap < S(2)) edge_gap = S(2);

    // ...but the row we are placing is the MIX BUTTON, which is narrower
    // than the fader, so the white space you actually see to its right is
    // the box gap PLUS however far it falls short of the widest control.
    // Matching the border-to-fader distance instead put visibly more air
    // under the button than beside it - which is the version that looked
    // wrong.
    int side_gap = edge_gap + (content_r - g->mixsel.right);

    // Vertical stack, bottom-up: buttons, balance text, balance, gain
    // readout — whatever height is left goes to the meter+fader pair,
    // which is what should grow on a big window.
    // Starts below the section caption band, which the frames occupy.
    int top    = S(SECT_CAP_H) + S(2);
    // S(1) is the frame line itself; side_gap is the air below the last
    // row, matching the air beside the strip.
    int bottom = cl.bottom - S(1) - side_gap;

    g->name.top    = top;
    g->name.bottom = top + S(NAME_H);

    int y = bottom;
    // Bottom-most: the Mix selector, then Mono above it, then the M/S
    // row. Their x positions are already set - the horizontal pass runs
    // first now, because `side_gap` above comes out of it.
    // Each row is placed from the TOP EDGE of the one below it, so all
    // three gaps are the same BTN_GAP.
    //
    // M and S used to be centred inside a taller BTN_H band, which is
    // what put 5 pixels between them and Mono while Mono and Mix had 3:
    // the extra came from the band's padding, not from any gap anyone
    // chose. Their own height is the layout unit now.
    g->mixsel.bottom = y;
    g->mixsel.top    = y - S(MIXSEL_H);
    y = g->mixsel.top - S(BTN_GAP);

    g->mono.bottom = y;
    g->mono.top    = y - S(MONO_H);
    y = g->mono.top - S(BTN_GAP);

    {
        g->solo.bottom = g->mute.bottom = y;
        g->solo.top    = g->mute.top    = y - S(BTN_H);
    }
    y = g->mute.top - S(2);
    g->pantxt.bottom = y;
    g->pantxt.top    = y - S(PANTXT_H);
    y -= S(PANTXT_H);
    g->pan.bottom = y;
    g->pan.top    = y - S(PAN_H);
    y -= S(PAN_H) + S(2);
    g->gaintxt.bottom = y;
    g->gaintxt.top    = y - S(GAINTXT_H);
    y -= S(GAINTXT_H) + S(2);

    g->peaktxt.top    = g->name.bottom;
    g->peaktxt.bottom = g->peaktxt.top + S(PEAKTXT_H);

    g->clip.top    = g->peaktxt.bottom + S(2);
    g->clip.bottom = g->clip.top + S(CLIP_H);

    int travel_top = g->clip.bottom + S(CLIP_GAP);
    if (y - travel_top < S(TRAVEL_MIN)) y = travel_top + S(TRAVEL_MIN);
    g->meter.top = g->fader.top = travel_top;
    g->meter.bottom = g->fader.bottom = y;


    // Close the Master box on its CONTENT, not on the column width.
    //
    // Everything sits on the strip's centre now, but the drawn bounds are
    // still measured from the rects rather than assumed symmetric, so the
    // box stays right if any of those widths change.
    //
    // The name/pantxt rects are excluded: they span nearly the whole
    // column so their text can centre, and would swamp the measurement.
    {
        // content_l and content_r were measured above, where the bottom
        // margin needed them.

        const int left_gap = (g->master_x + content_l) - g->sect_master.left;
        g->sect_master.right = g->master_x + content_r + left_gap
                               - box_trim;

        // Pin the finished box to the right margin: the gap between its
        // border and the window edge matches the gap the Channels box
        // has on the left. Content-fitting above decided the box's
        // WIDTH; this decides where it sits, so trimming it no longer
        // leaves it floating short of the edge.
        const int dx = (cl.right - S(MIX_RIGHT_MARGIN)) - g->sect_master.right;
        g->sect_master.left  += dx;
        g->sect_master.right += dx;
        g->master_x          += dx;

        // The Channels box fills whatever is left, so it has to follow.
        g->sect_members.right = g->sect_master.left - S(SECT_GAP);
        g->clip_members.right = g->sect_members.right - S(1);

        // Its viewport changed with it — without recomputing, the
        // scrollbar would offer positions the content no longer has.
        const int viewport2 = (g->sect_members.right - g->sect_members.left)
                              - 2 * S(SECT_INSET);
        int over2 = content_w - viewport2;
        g->scroll_range = over2 < 0 ? 0 : over2;
    }
}

static int MixerColLeft(const MixerGeom* g, int col) {
    // The master is anchored, not laid out in the member run — col_x0
    // carries the scroll offset and must not reach it.
    if (col == g->master_col) return g->master_x;
    return g->col_x0 + col * (g->col_w + g->col_gap);
}

// Which column is x in? -1 outside any strip.
//
// Must mirror MixerColLeft exactly, scroll offset included: the master
// is tested against its own anchored edge first, and a member hit is
// rejected unless it also falls inside the Channels box, so a strip
// scrolled out of view cannot be clicked through the frame.
static int MixerColFromX(const MixerGeom* g, int x, int n_cols) {
    if (g->master_col >= 0 && g->master_col < n_cols) {
        if (x >= g->master_x) {
            return (x - g->master_x <= g->col_w) ? g->master_col : -1;
        }
    }
    if (x < g->clip_members.left || x >= g->clip_members.right) return -1;
    int step = g->col_w + g->col_gap;
    if (step <= 0 || x < g->col_x0) return -1;
    int c = (x - g->col_x0) / step;
    if (c < 0 || c >= n_cols - 1) return -1;            // members only
    if (x - MixerColLeft(g, c) > g->col_w) return -1;   // in the gap
    return c;
}

// Offset a column-local rect into client coordinates.
static RECT MixerRectAt(const MixerGeom* g, const RECT* local, int col) {
    int dx = MixerColLeft(g, col);
    RECT r = *local;
    r.left  += dx;
    r.right += dx;
    return r;
}

// Vertical track: the TOP is the maximum (faders go up for louder).
// Where a click sits on a vertical track, 0.0 = bottom, 1.0 = top.
static double MixerTrackFracV(const RECT* track, int my) {
    int h = track->bottom - track->top;
    if (h <= 0) return 0.0;
    double t = (double)(track->bottom - my) / (double)h;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return t;
}

// ------------------------------------------------------------ fader law ---
//
// Travel -> gain taper, the way a console fader behaves rather than a
// straight line. Mapping travel linearly onto dB spends over half the
// throw on -60..-27 dB, a range nobody mixes in, and leaves the useful
// +/-10 dB around unity squeezed into a few pixels.
//
// Piecewise linear between these knots, chosen so the dB-per-travel
// slope falls monotonically as the fader rises: ~250 dB/throw at the
// bottom down to 24 near unity. Fine control where mixing happens, a
// quick collapse to silence at the bottom.
//
// Unity sits at 0.75 of the travel, which is where consoles put it.
//
// One table drives BOTH directions — the drag maps travel to dB, the
// drawing maps dB back to a thumb position. Deriving them separately
// is how a fader ends up not landing where you dropped it.
// The law itself is the shared unit's (EMU_FADER_LAW): one table for
// every panel, or a fader does not land where you dropped it on the
// other platform.

// Minor scale marks, shared by the meter and the fader so the two
// scales carry the SAME ladder. They sit at identical heights on both
// (one taper, one geometry), which is the property that lets you read a
// level straight across to the fader position that would produce it.
static const double kMinorMarksDb[] = { -6.0, -12.0, -18.0, -24.0, -30.0 };
#define MINOR_MARKS_N ((int)(sizeof(kMinorMarksDb) / sizeof(kMinorMarksDb[0])))

static LONG FaderDbFromPos(double pos) {
    return (LONG)EmuFaderDbFromPos(pos);         // the shared unit's
}

static double FaderPosFromDb(LONG cdb) {
    return EmuFaderPosFromDb((long)cdb);         // the shared unit's
}

// Where a level sits on the meter, 0.0 = floor, 1.0 = top of scale.
//
// Deliberately the SAME taper as the fader, not a uniform dB scale.
// The meter and the fader stand side by side in one vertical band, so
// with different laws their 0 dB marks sat at different heights — 91%
// against 75% — which reads as a misprint. Sharing the law lines them
// up at 0 by construction, and at every other level too: a bar at
// -10 dBFS is exactly as high as a fader set to -10 dB.
//
// It also matches what digital meters normally do, giving the top of
// the range far more room than the bottom, where nobody is reading.
//
// EMU_METER_FLOOR_DB / EMU_METER_TOP_DB must stay equal to the law's
// end knots; they are the clamp that keeps a level inside the table.
static double MeterFrac(double db) {
    return EmuMeterFrac(db);                     // the shared unit's
}

// ---------------------------------------------------------------- drawing ---

// Keep the horizontal scrollbar's range and thumb matching the layout,
// and hide it entirely when everything fits — a permanently visible but
// dead scrollbar reads as broken.
//
// Clamps scroll_x too: shrinking the window or losing a member can
// leave the offset past the end, which would scroll the strips off into
// blank space with no way back except dragging.
static void MixerSyncScrollBar(HWND hwnd, MixerUi* ui, const MixerGeom* g) {
    const int page = g->clip_members.right - g->clip_members.left;

    if (ui->scroll_x > g->scroll_range) ui->scroll_x = g->scroll_range;
    if (ui->scroll_x < 0)               ui->scroll_x = 0;

    if (g->scroll_range <= 0) {
        ShowScrollBar(hwnd, SB_HORZ, FALSE);
        return;
    }
    SCROLLINFO si = { sizeof(si) };
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin  = 0;
    si.nMax  = g->scroll_range + page - 1;   // Win32: max is inclusive
    si.nPage = (UINT)page;
    si.nPos  = ui->scroll_x;
    SetScrollInfo(hwnd, SB_HORZ, &si, TRUE);
    ShowScrollBar(hwnd, SB_HORZ, TRUE);
}

// A framed section with a caption, standing in for the dialog GROUPBOX
// this view used to sit inside. Drawn here rather than in the .rc
// because the child window paints over anything behind it, so a real
// group box could not enclose part of it.
//
// The caption sits ON the top edge with the frame broken behind it, the
// way a group box does — a label floating inside the box instead reads
// as content rather than as a title.
static void MixerDrawSection(HDC hdc, UINT dpi, const RECT* r,
                             const wchar_t* caption) {
    RECT box = *r;
    box.top += S(SECT_CAP_H) / 2;

    // Ask the theme for the real group-box frame, so these match the
    // GROUPBOX controls on the other tabs exactly. Hand-picking a pen
    // is what made this border two shades darker than every other box
    // in the panel.
    //
    // uxtheme is not in the link line, so it is resolved at run time
    // like GetDpiForWindow above; the pen below is the fallback for a
    // themeless session, and is light rather than the old 0xA8.
    // Same pen the subclassed GROUPBOX controls use, so every framed box
    // in the panel is one colour. The theme path is gone: it could not
    // be tinted, which is what put these two out of step to begin with.
    {
        HPEN    pn = CreatePen(PS_SOLID, S(1), EMUSBK_BOX_BORDER);
        HGDIOBJ op = SelectObject(hdc, pn);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, box.left, box.top, box.right, box.bottom);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(pn);
    }

    SIZE sz;
    if (GetTextExtentPoint32W(hdc, caption, (int)wcslen(caption), &sz)) {
        RECT cap = { box.left + S(8), r->top,
                     box.left + S(8) + sz.cx, r->top + S(SECT_CAP_H) };
        HBRUSH bg = GetSysColorBrush(COLOR_BTNFACE);
        FillRect(hdc, &cap, bg);          // break the frame behind the text
        SetTextColor(hdc, RGB(0x40, 0x40, 0x40));
        DrawTextW(hdc, caption, -1, &cap,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(hdc, RGB(0x20, 0x20, 0x20));
    }
}

// Balance knob. Pointer sweeps +/-135 degrees from 12 o'clock, the
// range every hardware pan pot uses, with an arc from centre showing
// how far off-centre it is — the arc is what makes a glance tell you
// "slightly left" without reading the number.
static void MixerDrawKnob(HDC hdc, UINT dpi, const RECT* r, LONG pan,
                          int active) {
    const int cx = (r->left + r->right) / 2;
    const int cy = (r->top + r->bottom) / 2;
    int rad = (r->bottom - r->top) / 2 - S(1);
    if (rad < S(4)) rad = S(4);

    const double frac = (double)pan /
                        (double)EMUSBK_STRIP_PAN_MAX;      // -1 .. +1
    const double ang  = frac * (135.0 * 3.14159265358979323846 / 180.0);

    // Body.
    // Matches the fader cap exactly — same grey at rest, same blue while
    // being dragged.
    HBRUSH  fb = CreateSolidBrush(active ? RGB(0x2A, 0x7A, 0xD9)
                                         : RGB(0x8A, 0x8A, 0x8A));
    HPEN    pn = CreatePen(PS_SOLID, S(1), RGB(0x8A, 0x8A, 0x8A));
    HGDIOBJ ob = SelectObject(hdc, fb);
    HGDIOBJ op = SelectObject(hdc, pn);
    Ellipse(hdc, cx - rad, cy - rad, cx + rad + 1, cy + rad + 1);
    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    DeleteObject(fb);
    DeleteObject(pn);

    // Centre detent tick, outside the body at 12 o'clock.
    {
        RECT t = { cx, r->top, cx + S(1), r->top + S(2) };
        HBRUSH tb = CreateSolidBrush(RGB(0x8A, 0x8A, 0x8A));
        FillRect(hdc, &t, tb);
        DeleteObject(tb);
    }

    // Pointer. Screen y grows downward, so 12 o'clock is -sin/-cos.
    {
        const int x1 = cx + (int)(sin(ang) * (rad - S(2)));
        const int y1 = cy - (int)(cos(ang) * (rad - S(2)));
        // White in both states: the body is now dark enough that the old
        // near-black pointer disappeared into it, and blue-on-blue while
        // dragging would have hidden it exactly when it is being moved.
        HPEN  lp = CreatePen(PS_SOLID, S(2), RGB(0xFF, 0xFF, 0xFF));
        HGDIOBJ olp = SelectObject(hdc, lp);
        MoveToEx(hdc, cx, cy, NULL);
        LineTo(hdc, x1, y1);
        SelectObject(hdc, olp);
        DeleteObject(lp);
    }
}

// Vertical fader: groove up the middle, cap-style thumb.
static void MixerDrawFader(HDC hdc, UINT dpi, const RECT* r, double pos,
                           int active) {
    int cx = (r->left + r->right) / 2;
    RECT groove = { cx - S(2), r->top, cx + S(2), r->bottom };
    HBRUSH gb = CreateSolidBrush(CLR_TRACK);
    FillRect(hdc, &groove, gb);
    DeleteObject(gb);

    // Scale ticks down the LEFT of the track only, inset from the edge.
    // Same ladder as the meter, and unity is drawn exactly like the
    // rest — on the fader the cap already shows where the level is, so
    // 0 dB does not need to be picked out the way it does on the meter.
    //
    // Grey rather than the meter's white: this sits on the light dialog
    // face, not in a black well, where white would be invisible.
    {
        const int th  = r->bottom - r->top;
        const int tx0 = r->left + S(4);
        const int tx1 = tx0 + S(3);
        HBRUSH tb = CreateSolidBrush(RGB(0x9A, 0x9A, 0x9A));
        for (int i = 0; i <= MINOR_MARKS_N; i++) {
            // The extra pass is unity, so it cannot be styled apart
            // from the ladder it belongs to.
            const double db = (i < MINOR_MARKS_N) ? kMinorMarksDb[i]
                                                  : 0.0;
            int ty = r->bottom -
                     (int)(th * FaderPosFromDb((LONG)(db * 100.0)) + 0.5);
            RECT tick = { tx0, ty, tx1, ty + S(1) };
            FillRect(hdc, &tick, tb);
        }
        DeleteObject(tb);
    }

    int y = r->bottom - (int)((double)(r->bottom - r->top) * pos + 0.5);
    // Half the track's width, centred. The grab zone is unaffected —
    // it spans the whole meter+fader band (MixerHitTest), so a narrower
    // cap does not make the fader harder to catch.
    int tw = (r->right - r->left) / 4;      // quarter each side = half total
    RECT thumb = { cx - tw, y - S(12), cx + tw, y + S(12) };
    // Same pair the balance knob uses, so the two controls in a strip
    // read as the same family of thing.
    HBRUSH hb = CreateSolidBrush(active ? RGB(0x2A, 0x7A, 0xD9)
                                        : RGB(0x8A, 0x8A, 0x8A));
    FillRect(hdc, &thumb, hb);
    DeleteObject(hb);
    RECT line = { r->left, y - S(1), r->right, y };
    HBRUSH lb = CreateSolidBrush(RGB(0xF0, 0xF0, 0xF0));
    FillRect(hdc, &line, lb);
    DeleteObject(lb);
}

// Draw a dB figure shifted left by the width of its fractional part,
// so the final digit lands where the digit BEFORE the dot would
// otherwise sit. Centring the whole string pushes the significant
// figures right and leaves the column looking lopsided.
//
// The offset is measured from the live font rather than hardcoded: the
// panel is DPI-scaled, so a fixed pixel count would be right at 96 dpi
// and drift at 125% or 150%.
//
// Shared by the peak readout and the gain readouts so every number in a
// strip sits on the same axis.
static void MixerDrawDbText(HDC hdc, const RECT* r, const wchar_t* txt) {
    RECT rr = *r;
    SIZE sz;
    if (GetTextExtentPoint32W(hdc, L".0", 2, &sz)) {
        OffsetRect(&rr, -sz.cx, 0);
    }
    DrawTextW(hdc, txt, -1, &rr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

// Numeric peak above the meter: the LOUDER of the two channels, taken
// from the held peak rather than the decaying bar so the number stays
// still long enough to read. One figure, not two — what you want to
// know is how close this strip came to full scale, and that is the
// higher channel by definition.
static void MixerDrawPeakText(HDC hdc, const RECT* r, const MeterState* m) {
    double db = m[0].hold_db > m[1].hold_db ? m[0].hold_db : m[1].hold_db;
    wchar_t txt[16];
    if (db <= METER_FLOOR_DB) {
        wcscpy_s(txt, _countof(txt), L"\x2014");     // em dash: nothing yet
    } else if (db == 0.0) {
        // EXACTLY full scale, and the only value that prints unsigned.
        //
        // That is what makes the sign mean something at zero: "+0.0" is
        // a peak genuinely above 0 but under a twentieth of a dB - it
        // clipped, subtly - and "-0.0" is just under. Unconditional
        // "%+.1f" could not say that, since it signs exact zero too, so
        // "+0.0" covered both "clipped" and "didn't" and read as though
        // zero itself were a clip.
        //
        // One decimal, as every professional meter uses: the digits
        // report the LEVEL and the colour reports the over. Two decimals
        // here was the number trying to do both jobs.
        wcscpy_s(txt, _countof(txt), L"0.0");
    } else {
        swprintf(txt, _countof(txt), L"%+.1f", db);
    }
    // NOT coloured. The figure reports the LEVEL and nothing else; the
    // clip band above it reports the over, per channel, with its own
    // hold and its own severity (amber on a member, red at the master
    // clamp).
    //
    // It used to do both, and the two jobs would not share one object.
    // Colouring on `db > 0.0` disagreed with the band, which lights on a
    // real container overflow. Colouring on the band's latch instead
    // fixed that but broke the other half: the latch runs 2.5 s while
    // this figure is `hold_db`, which decays after ~1 s - so a clip left
    // a red "-3.2" behind. And `hold_db` cannot simply be frozen to
    // match, because the white peak marker IS that same variable and
    // would freeze with it.
    SetTextColor(hdc, RGB(0x44, 0x44, 0x44));
    MixerDrawDbText(hdc, r, txt);
    SetTextColor(hdc, RGB(0x20, 0x20, 0x20));
}

// Vertical stereo meter: two lanes filling upward, with peak-hold.
// `mono`: the strip is folded, so draw ONE bar across the full width
// instead of two lanes with a seam. There is only one signal to show and
// a split would invite reading a difference into two halves that carry
// the same thing.
//
// The single bar takes the PEAK OF THE TWO lanes, and under the linear
// pan law that is exactly the folded level before panning: the law
// attenuates the far side and never boosts the near one, so the louder
// lane always reads the same regardless of where the knob sits. The bar
// therefore stays put as you pan, and the L/C/R readout is what places
// the signal in the image.
static void MixerDrawMeter(HDC hdc, UINT dpi, const RECT* r,
                           const MeterState* m, int is_master, int mono) {
    // Meter well. Dark grey rather than near-black: this sits on a light
    // dialog, where a black rectangle reads as a hole punched in the
    // page. The bar colours are saturated enough to carry against it.
    HBRUSH bb = CreateSolidBrush(RGB(0x1C, 0x1C, 0x1C));
    FillRect(hdc, r, bb);
    DeleteObject(bb);

    int h = r->bottom - r->top;
    int halfw = (r->right - r->left) / 2;

    const int lanes = mono ? 1 : 2;
    for (int ch = 0; ch < lanes; ch++) {
        RECT lane = *r;
        if (!mono) {
            lane.left  = r->left + ch * halfw + (ch ? S(1) : 0);
            lane.right = r->left + (ch + 1) * halfw;
        }
        double db = mono ? (m[0].display_db > m[1].display_db
                                ? m[0].display_db : m[1].display_db)
                         : m[ch].display_db;
        if (db > METER_FLOOR_DB) {
            double t = MeterFrac(db);
            RECT fill = lane;
            fill.top = lane.bottom - (int)(h * t + 0.5);
            // Green below -6 dBFS, amber up to full scale, red only
            // ABOVE it. Red means the signal actually passed 0, not
            // that it came close.
            // Over reads MAGENTA on a member and RED on the master,
            // matching that strip's own clip band. The whole bar takes
            // the colour, so this is a severity statement rather than a
            // scale position - which is exactly why it must agree with
            // the band rather than being fixed for both strips.
            COLORREF c = db >  0.0   ? (is_master ? RGB(0xD9, 0x3A, 0x2B)
                                                  : CLR_OVER_MEMBER)
                       : db >= -6.0  ? RGB(0xE0, 0xA1, 0x2B)
                                     : RGB(0x35, 0xB5, 0x5E);
            HBRUSH fb = CreateSolidBrush(c);
            FillRect(hdc, &fill, fb);
            DeleteObject(fb);
        }
        // not `hold` - that name is the RECT a few lines down
        const double hold_db = mono ? (m[0].hold_db > m[1].hold_db
                                           ? m[0].hold_db : m[1].hold_db)
                                    : m[ch].hold_db;
        if (hold_db > METER_FLOOR_DB) {
            double t = MeterFrac(hold_db);
            int hy = lane.bottom - (int)(h * t + 0.5);
            RECT hold = { lane.left, hy - S(1), lane.right, hy + S(1) };
            HBRUSH hb = CreateSolidBrush(RGB(0xEE, 0xEE, 0xEE));
            FillRect(hdc, &hold, hb);
            DeleteObject(hb);
        }
    }

    // Scale marks, drawn LAST so they stay readable over a lit bar.
    // Painted before the lanes they were covered by the fill exactly
    // when a level reached them — the reference vanishing at the moment
    // it was worth having.
    //
    // Minor marks are short ticks at the two edges rather than lines
    // across the meter: the scale is deliberately non-uniform now, so it
    // needs more than one reference to read against, but four full-width
    // lines through the bars is noise. 0 dBFS stays full width because
    // it is the one level that means something on its own.
    {
        HBRUSH tb = CreateSolidBrush(RGB(0xFF, 0xFF, 0xFF));
        for (int i = 0; i < MINOR_MARKS_N; i++) {
            int ty = r->bottom - (int)(h * MeterFrac(kMinorMarksDb[i]) + 0.5);
            RECT tl = { r->left, ty - S(1), r->left + S(3), ty };
            RECT tr = { r->right - S(3), ty - S(1), r->right, ty };
            FillRect(hdc, &tl, tb);
            FillRect(hdc, &tr, tb);
        }
        DeleteObject(tb);

        int zy = r->bottom - (int)(h * MeterFrac(0.0) + 0.5);
        RECT z = { r->left, zy - S(1), r->right, zy };
        // Blue: no bar colour is blue, so this reads as a scale
        // reference rather than as part of the level it crosses.
        // Lighter than the fader's unity line because it sits in the
        // black well rather than on the dialog face.
        HBRUSH zb = CreateSolidBrush(RGB(0x62, 0xA8, 0xF0));
        FillRect(hdc, &z, zb);
        DeleteObject(zb);
    }
}

// `small_font` is the label font — a reduction of the dialog font, so
// the letter does not fill a square button edge to edge. NULL just
// leaves whatever is selected.
// The small face the strips are lettered in: the page's dialog font at
// 80%. Caller owns the returned HFONT.
//
// Derived from the PARENT window's font rather than from a device
// context, so every caller gets the same face regardless of what is
// selected into the DC it happens to be drawing on. The Mix menu is the
// reason: its DC arrives carrying the system MENU font, so deriving from
// the DC lettered the list in a different, larger type than the button
// that opened it.
static HFONT MixSmallFont(HWND hwnd) {
    HFONT base = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
    if (!base) base = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    LOGFONTW lf;
    if (!GetObjectW(base, sizeof(lf), &lf)) return NULL;
    lf.lfHeight = lf.lfHeight * 4 / 5;   // negative height: 20% smaller
    return CreateFontIndirectW(&lf);
}

// The strip buttons' body, the Mac's (MixerPage.swift StripToggleStyle):
// off, a light grey a shade under the page with a hairline edge and dark
// lettering; on, the button's colour edge to edge with white lettering.
// Rounded by BTN_RADIUS. The rect IS the box.
#define CLR_BTN_OFF      RGB(0xDA, 0xDA, 0xDA)
#define CLR_BTN_EDGE     RGB(0xBD, 0xBD, 0xBD)
#define CLR_BTN_TEXT     RGB(0x26, 0x26, 0x26)

static void MixerDrawButtonBody(HDC hdc, UINT dpi, const RECT* r,
                                int on, COLORREF on_color) {
    const COLORREF fill = on ? on_color : CLR_BTN_OFF;
    HBRUSH  b  = CreateSolidBrush(fill);
    HPEN    pn = CreatePen(PS_SOLID, 1, on ? fill : CLR_BTN_EDGE);
    HGDIOBJ ob = SelectObject(hdc, b);
    HGDIOBJ op = SelectObject(hdc, pn);
    // RoundRect's outline stays inside right-1 / bottom-1, so the rect
    // passed is the box exactly.
    RoundRect(hdc, r->left, r->top, r->right, r->bottom,
              2 * S(BTN_RADIUS), 2 * S(BTN_RADIUS));
    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    DeleteObject(pn);
    DeleteObject(b);
}

static void MixerDrawButton(HDC hdc, UINT dpi, const RECT* r,
                            const wchar_t* label, int on, COLORREF on_color,
                            HFONT small_font) {
    MixerDrawButtonBody(hdc, dpi, r, on, on_color);
    COLORREF old = SetTextColor(hdc, on ? RGB(0xFF, 0xFF, 0xFF) : CLR_BTN_TEXT);
    HFONT prev = small_font ? (HFONT)SelectObject(hdc, small_font) : NULL;
    RECT box = *r;
    DrawTextW(hdc, label, -1, &box,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (prev) SelectObject(hdc, prev);
    SetTextColor(hdc, old);
}

// A filled circle of diameter `d`, left edge x, centred on y = cy, in `c`.
static void MixerDrawDot(HDC hdc, int x, int cy, int d, COLORREF c) {
    HBRUSH  b  = CreateSolidBrush(c);
    HPEN    pn = CreatePen(PS_SOLID, 1, c);
    HGDIOBJ ob = SelectObject(hdc, b);
    HGDIOBJ op = SelectObject(hdc, pn);
    Ellipse(hdc, x, cy - d / 2, x + d, cy - d / 2 + d);
    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    DeleteObject(pn);
    DeleteObject(b);
}

// The Mix button, the Mac's small pop-up button: the off body, then the
// mix's colour as a dot, its name and the up/down chevron, centred as one
// group. Never drawn "on" - the dot says which mix, and a lit body would
// say the button is engaged.
static void MixerDrawMixButton(HDC hdc, UINT dpi, const RECT* r, int mix,
                               HFONT small_font) {
    MixerDrawButtonBody(hdc, dpi, r, 0, 0);
    wchar_t lbl[16];
    MixLabel(mix, lbl, _countof(lbl));
    HFONT prev = small_font ? (HFONT)SelectObject(hdc, small_font) : NULL;
    SIZE sz = { 0, 0 };
    GetTextExtentPoint32W(hdc, lbl, (int)wcslen(lbl), &sz);
    const int dot = S(7), gap = S(3), chev_w = S(5);
    const int total = dot + gap + sz.cx + gap + chev_w;
    int x = r->left + ((r->right - r->left) - total) / 2;
    if (x < r->left + S(2)) x = r->left + S(2);
    const int cy = (r->top + r->bottom) / 2;

    MixerDrawDot(hdc, x, cy, dot, MixColor(mix));
    x += dot + gap;

    RECT tr = { x, r->top, x + sz.cx, r->bottom };
    COLORREF old = SetTextColor(hdc, CLR_BTN_TEXT);
    DrawTextW(hdc, lbl, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
    SetTextColor(hdc, old);
    x += sz.cx + gap;

    // The chevron: a small "^" over a small "v", in the secondary grey.
    {
        const int hw = chev_w / 2;            // half width
        const int hh = S(2);                  // each chevron's height
        const int sep = S(1);                 // between the two
        HPEN    pn = CreatePen(PS_SOLID, S(1), RGB(0x70, 0x70, 0x70));
        HGDIOBJ op = SelectObject(hdc, pn);
        const int mx = x + hw;
        POINT up[3]   = { { x, cy - sep }, { mx, cy - sep - hh - 1 }, { x + chev_w, cy - sep } };
        POINT down[3] = { { x, cy + sep }, { mx, cy + sep + hh + 1 }, { x + chev_w, cy + sep } };
        Polyline(hdc, up, 3);
        Polyline(hdc, down, 3);
        SelectObject(hdc, op);
        DeleteObject(pn);
    }
    if (prev) SelectObject(hdc, prev);
}

static void MixerPaint(HWND hwnd, MixerUi* ui, HDC target) {
    UINT dpi = MixDpi(hwnd);
    RECT cl;
    GetClientRect(hwnd, &cl);

    // Double-buffer: meters repaint 20×/s and would flicker otherwise.
    HDC     hdc = CreateCompatibleDC(target);
    HBITMAP bmp = CreateCompatibleBitmap(target, cl.right, cl.bottom);
    HBITMAP oldbmp = (HBITMAP)SelectObject(hdc, bmp);
    HBRUSH  bg = GetSysColorBrush(COLOR_BTNFACE);
    FillRect(hdc, &cl, bg);

    HFONT font = (HFONT)SendMessageW(GetParent(hwnd), WM_GETFONT, 0, 0);
    HFONT oldfont = font ? (HFONT)SelectObject(hdc, font) : NULL;

    // Smaller face for the M/S glyphs and the balance readout. Made once
    // per paint, not once per use — there are up to two dozen and this
    // runs 20x a second.
    HFONT smallfont = MixSmallFont(hwnd);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(0x20, 0x20, 0x20));

    if (!ui->blk) {
        // Nothing to scroll. The bar is ONLY ever hidden by
        // MixerSyncScrollBar, which both of these early returns skip,
        // so without this the bar left over from the last populated
        // paint stays on screen and dead.
        ui->scroll_x = 0;
        ShowScrollBar(hwnd, SB_HORZ, FALSE);
        RECT t = cl;
        t.left += S(PAD);
        t.top  += S(PAD);
        DrawTextW(hdc,
            L"The routing hub is not running, so there are no mixer "
            L"channels to show.", -1, &t, DT_LEFT | DT_WORDBREAK);
        goto done;
    }

    // The "nothing here" screen is about the HUB having no members at
    // all - keyed off the RAW count, never the visible one.
    //
    // Keyed off the visible count, selecting a mix with nothing assigned
    // to it replaced the whole tab with the get-started text and took
    // the MASTER with it - and the master's Mix button is the only way
    // back to a mix that has members. The one control you needed was the
    // one that disappeared.
    if (MixerStripCountAll(ui) <= 0) {
        ui->scroll_x = 0;                        // see above
        ShowScrollBar(hwnd, SB_HORZ, FALSE);
        RECT t = cl;
        t.left += S(PAD);
        t.top  += S(PAD);
        DrawTextW(hdc,
            L"Tick any SRC in the Router tab's Mixer column to "
            L"add it to the mix.", -1, &t, DT_LEFT | DT_WORDBREAK);
        goto done;
    }

    // May be zero with the mix filter on: the hub has members, none of
    // them are on the mix being shown. Everything below copes - the
    // geometry asks for one column (the master) and the strip loop
    // simply does not run.
    int count = MixerStripCount(ui);

    MixerGeom g;
    MixerComputeGeom(hwnd, count + 1, &g, ui->scroll_x);  // +1 = master

    // Frames first, so the strips draw inside them.
    MixerDrawSection(hdc, dpi, &g.sect_members, L" Channels ");

    if (count == 0) {
        // An empty Channels box with no explanation reads as a fault.
        // Name the mix, because the fix is on the master beside it.
        wchar_t msg[96];
        swprintf(msg, _countof(msg),
                 L"No members on Mix%d.", MixSelected(ui));
        RECT t = g.sect_members;
        t.left += S(PAD);
        t.top  += S(SECT_CAP_H) + S(PAD);
        t.right -= S(PAD);
        SetTextColor(hdc, RGB(0x62, 0x62, 0x6A));
        DrawTextW(hdc, msg, -1, &t, DT_LEFT | DT_WORDBREAK);
        SetTextColor(hdc, RGB(0x20, 0x20, 0x20));
    }
    MixerDrawSection(hdc, dpi, &g.sect_master,  L" Mix ");

    // Keep the scrollbar in step with the layout. Done here because the
    // range depends on geometry, which depends on the client size — so
    // a resize has to revise it, not just a membership change.
    MixerSyncScrollBar(hwnd, ui, &g);

    // Members are clipped to their box: a strip scrolled past the edge
    // must not paint across the divide and over the master.
    HRGN clip = CreateRectRgn(g.clip_members.left,  g.clip_members.top,
                              g.clip_members.right, g.clip_members.bottom);
    SelectClipRgn(hdc, clip);

    for (int i = 0; i < count && i < EMUSBK_STRIPS_MAX; i++) {
        // `i` is the COLUMN; the strip behind it may be any slot once
        // the mix filter is on. Everything per-strip below - the block
        // fields, the meter, the clip latch - keys off `si`.
        const int si = MixerStripIdx(ui, i);
        if (si < 0) continue;
        EmusbkStrip* s = &ui->blk->strip[si];
        RECT rn  = MixerRectAt(&g, &g.name, i);
        RECT rm  = MixerRectAt(&g, &g.meter, i);
        RECT rf  = MixerRectAt(&g, &g.fader, i);
        RECT rgt = MixerRectAt(&g, &g.gaintxt, i);
        RECT rp  = MixerRectAt(&g, &g.pan, i);
        RECT rpt = MixerRectAt(&g, &g.pantxt, i);
        RECT rcb = MixerRectAt(&g, &g.clip, i);
        RECT rmu = MixerRectAt(&g, &g.mute, i);
        RECT rso = MixerRectAt(&g, &g.solo, i);

        // Green either way — the pale variant for a non-streaming member
        // was too washed out to read. Which strips are actually feeding
        // the bus is still visible from their meters, and the Status tab
        // names it outright.
        SetTextColor(hdc, RGB(0x1E, 0x8E, 0x3E));
        wchar_t name_w[EMUSBK_STRIP_NAME_CCH + 1];
        MixerStripShownName(s, name_w, _countof(name_w));
        DrawTextW(hdc, name_w, -1, &rn,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SetTextColor(hdc, RGB(0x20, 0x20, 0x20));

        {
            RECT rpk = MixerRectAt(&g, &g.peaktxt, i);
            MixerDrawPeakText(hdc, &rpk, ui->meter[si]);
        }
        MixerDrawMeter(hdc, dpi, &rm, ui->meter[si], 0, s->mono != 0);
        // Per-channel clip, same band as the master. Only drawn when
        // latched, so a clean mix shows nothing at all. Colour alone —
        // a red block at the top of a meter is unambiguous, and the
        // word only crowded a 14-pixel band.
        // One band per stereo lane, aligned with the meter's own two
        // lanes, so it says WHICH side went over rather than just that
        // something did.
        //
        // MAGENTA, not the master's red and no longer amber: this means
        // "this source passed 0 dBFS", which costs nothing on a double
        // bus and is routine after a sample-rate conversion —
        // reconstruction lands the new grid on intersample peaks the old
        // grid stepped over (measured ~+0.2 dB for 96k->48k). Red is
        // reserved for the master, where audio is actually destroyed.
        //
        // Off the traffic-light ramp deliberately. Amber sits ON it, so
        // it read as "one step from red" — a milder version of the same
        // thing. This is not milder, it is a DIFFERENT thing: over, but
        // nothing lost, because the bus is 64-bit double. A hue that is
        // not on the ramp cannot be misread as a position along it.
        //
        // Two lesser reasons, both real. Amber was triple-booked on this
        // strip — the meter's -6..0 zone, this band and the Solo button
        // were all 0xE0A12B, three unrelated meanings in one colour. And
        // red/amber is the WORST pairing for red-green colourblindness,
        // where both collapse toward yellow-brown; magenta keeps its
        // blue channel and stays separable.
        // Folded: ONE band, no seam - the two latches describe the same
        // signal, so either one lights the whole width.
        if (s->mono) {
            if (ui->clip_hold[si][0] > 0 || ui->clip_hold[si][1] > 0) {
                HBRUSH hb = CreateSolidBrush(CLR_OVER_MEMBER);
                FillRect(hdc, &rcb, hb);
                DeleteObject(hb);
            }
        } else {
            for (int ch = 0; ch < 2; ch++) {
                if (ui->clip_hold[si][ch] <= 0) continue;
                int halfw = (rcb.right - rcb.left) / 2;
                RECT rc = rcb;
                rc.left  = rcb.left + ch * halfw + (ch ? S(1) : 0);
                rc.right = rcb.left + (ch + 1) * halfw;
                HBRUSH hb = CreateSolidBrush(CLR_OVER_MEMBER);
                FillRect(hdc, &rc, hb);
                DeleteObject(hb);
            }
        }

        LONG cdb = s->gain_cdb;
        double fpos = FaderPosFromDb(cdb);
        MixerDrawFader(hdc, dpi, &rf, fpos,
                       ui->drag == DRAG_GAIN && ui->drag_col == i);

        wchar_t txt[32];
        if (cdb <= FADER_MIN) wcscpy_s(txt, _countof(txt), L"-inf");
        else swprintf(txt, _countof(txt), L"%+.1f", (double)cdb / 100.0);
        MixerDrawDbText(hdc, &rgt, txt);

        LONG pan = s->pan;
        MixerDrawKnob(hdc, dpi, &rp, pan,
                      ui->drag == DRAG_PAN && ui->drag_col == i);
        EmuPanLabelW((long)pan, txt, _countof(txt));   // the shared unit's
        {
            // Same reduced face as M and S — this is a secondary
            // readout under a knob, not a level figure.
            HFONT prev = smallfont ? (HFONT)SelectObject(hdc, smallfont)
                                   : NULL;
            DrawTextW(hdc, txt, -1, &rpt,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (prev) SelectObject(hdc, prev);
        }

        MixerDrawButton(hdc, dpi, &rmu, L"M", s->mute != 0,
                        RGB(0xC4, 0x2B, 0x1C), smallfont);
        MixerDrawButton(hdc, dpi, &rso, L"S", s->solo != 0,
                        RGB(0xE0, 0xA1, 0x2B), smallfont);
        {
            RECT rmo = MixerRectAt(&g, &g.mono,   i);
            RECT rms = MixerRectAt(&g, &g.mixsel, i);
            // The label says WHICH signal Mono puts on both sides, so a
            // strip set to Left or Right (a mono source) is told apart
            // from the fold at a glance.
            const wchar_t* mono_lbl = s->mono_src == EMUSBK_MONO_LEFT  ? L"Mono L"
                                    : s->mono_src == EMUSBK_MONO_RIGHT ? L"Mono R"
                                    : L"Mono";
            MixerDrawButton(hdc, dpi, &rmo, mono_lbl, s->mono != 0,
                            RGB(0x2A, 0x7A, 0xD9), smallfont);
            LONG mv = s->mix;
            if (mv < 0 || mv > EMUSBK_MIX_ALL) mv = 0;
            MixerDrawMixButton(hdc, dpi, &rms, (int)mv, smallfont);
        }
    }

    // Back to the whole client area — the master lives outside the
    // members' clip and would otherwise be cut off entirely.
    SelectClipRgn(hdc, NULL);
    DeleteObject(clip);

    // Master column: label, meter, CLIP indicator, and an output fader.
    //
    // The fader exists because the bus sums at unity with 53 bits of
    // headroom — two full-scale members reach +6 dBFS and are hard
    // clipped at the int32 clamp, with nothing before this to pull them
    // back. Trimming every channel fader instead changes the balance;
    // this does not.
    {
        RECT rn  = MixerRectAt(&g, &g.name, count);
        RECT rm  = MixerRectAt(&g, &g.meter, count);
        RECT rf  = MixerRectAt(&g, &g.fader, count);
        RECT rgt = MixerRectAt(&g, &g.gaintxt, count);
        SetTextColor(hdc, RGB(0x2A, 0x7A, 0xD9));
        DrawTextW(hdc, L"Master", -1, &rn,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SetTextColor(hdc, RGB(0x20, 0x20, 0x20));
        {
            RECT rpk = MixerRectAt(&g, &g.peaktxt, count);
            MixerDrawPeakText(hdc, &rpk, ui->master);
        }
        RECT rcb = MixerRectAt(&g, &g.clip, count);
        MixerDrawMeter(hdc, dpi, &rm, ui->master, 1,
                       MixMaster(ui)->mono != 0);

        LONG mcdb = MixMaster(ui)->gain_cdb;
        double mpos = FaderPosFromDb(mcdb);
        MixerDrawFader(hdc, dpi, &rf, mpos,
                       ui->drag == DRAG_GAIN && ui->drag_col == count);

        wchar_t mtxt[32];
        if (mcdb <= FADER_MIN) wcscpy_s(mtxt, _countof(mtxt), L"-inf");
        else swprintf(mtxt, _countof(mtxt), L"%+.1f", (double)mcdb / 100.0);
        MixerDrawDbText(hdc, &rgt, mtxt);

        // Clip, per stereo lane. RED here: the master clamp is the one
        // place in the whole path where audio is actually destroyed.
        if (MixMaster(ui)->mono) {
            if (ui->master_clip_hold[0] > 0 || ui->master_clip_hold[1] > 0) {
                HBRUSH hb = CreateSolidBrush(RGB(0xC4, 0x2B, 0x1C));
                FillRect(hdc, &rcb, hb);
                DeleteObject(hb);
            }
        } else {
            for (int ch = 0; ch < 2; ch++) {
                if (ui->master_clip_hold[ch] <= 0) continue;
                int halfw = (rcb.right - rcb.left) / 2;
                RECT rc = rcb;
                rc.left  = rcb.left + ch * halfw + (ch ? S(1) : 0);
                rc.right = rcb.left + (ch + 1) * halfw;
                HBRUSH hb = CreateSolidBrush(RGB(0xC4, 0x2B, 0x1C));
                FillRect(hdc, &rc, hb);
                DeleteObject(hb);
            }
        }

        // Balance, mute and dim — the master's own, not a strip's. D
        // rather than S: soloing the master is meaningless, while a dim
        // is what a monitor path actually needs.
        RECT rp  = MixerRectAt(&g, &g.pan,    count);
        RECT rpt = MixerRectAt(&g, &g.pantxt, count);
        RECT rmu = MixerRectAt(&g, &g.mute,   count);
        RECT rso = MixerRectAt(&g, &g.solo,   count);

        LONG mpan = MixMaster(ui)->pan;
        MixerDrawKnob(hdc, dpi, &rp, mpan,
                      ui->drag == DRAG_PAN && ui->drag_col == count);
        EmuPanLabelW((long)mpan, mtxt, _countof(mtxt));
        {
            HFONT prev = smallfont ? (HFONT)SelectObject(hdc, smallfont)
                                   : NULL;
            DrawTextW(hdc, mtxt, -1, &rpt,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (prev) SelectObject(hdc, prev);
        }
        MixerDrawButton(hdc, dpi, &rmu, L"M", MixMaster(ui)->mute != 0,
                        RGB(0xC4, 0x2B, 0x1C), smallfont);
        MixerDrawButton(hdc, dpi, &rso, L"D", MixMaster(ui)->dim != 0,
                        RGB(0x2A, 0x7A, 0xD9), smallfont);
        {
            RECT rmo = MixerRectAt(&g, &g.mono,   count);
            RECT rms = MixerRectAt(&g, &g.mixsel, count);
            const LONG msrc = MixMaster(ui)->mono_src;
            const wchar_t* mono_lbl = msrc == EMUSBK_MONO_LEFT  ? L"Mono L"
                                    : msrc == EMUSBK_MONO_RIGHT ? L"Mono R"
                                    : L"Mono";
            MixerDrawButton(hdc, dpi, &rmo, mono_lbl, MixMaster(ui)->mono != 0,
                            RGB(0x2A, 0x7A, 0xD9), smallfont);
            // On the master the button chooses which mix is SHOWN, not
            // where anything is sent.
            MixerDrawMixButton(hdc, dpi, &rms, MixSelected(ui), smallfont);
        }
    }

done:
    BitBlt(target, 0, 0, cl.right, cl.bottom, hdc, 0, 0, SRCCOPY);
    if (oldfont) SelectObject(hdc, oldfont);
    if (smallfont) DeleteObject(smallfont);
    SelectObject(hdc, oldbmp);
    DeleteObject(bmp);
    DeleteDC(hdc);
}

// ----------------------------------------------------------------- meters ---

// Discard everything the hub accumulated while the tab was HIDDEN.
//
// The peak fields hold "the loudest sample since the last read" and the
// clip flags latch, so a tab nobody is reading is not idle - it is
// integrating. Switching to the Mixer tab after a while then showed
// every strip at its loudest moment since you last looked, clip bands
// lit, and it never repeated on a second switch because that first read
// had cleared it all. It looked like a burst of overload that was not
// happening.
//
// Reading and throwing away is the whole fix: the first DISPLAYED tick
// then covers only the period since the tab came on screen.
static void MixerMeterFlush(MixerUi* ui) {
    if (!ui->blk) return;
    for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
        InterlockedExchange(&ui->blk->strip[i].peak_l, EMUSBK_PEAK_SILENT);
        InterlockedExchange(&ui->blk->strip[i].peak_r, EMUSBK_PEAK_SILENT);
        InterlockedExchange(&ui->blk->strip[i].clip_l, 0);
        InterlockedExchange(&ui->blk->strip[i].clip_r, 0);
        ui->clip_hold[i][0] = 0;
        ui->clip_hold[i][1] = 0;
        for (int ch = 0; ch < 2; ch++) {
            ui->meter[i][ch].display_db = METER_FLOOR_DB;
            ui->meter[i][ch].hold_db    = METER_FLOOR_DB;
            ui->meter[i][ch].hold_ticks = 0;
        }
    }
    InterlockedExchange(&MixMaster(ui)->peak_l, EMUSBK_PEAK_SILENT);
    InterlockedExchange(&MixMaster(ui)->peak_r, EMUSBK_PEAK_SILENT);
    InterlockedExchange(&MixMaster(ui)->clip_l, 0);
    InterlockedExchange(&MixMaster(ui)->clip_r, 0);
    ui->master_clip_hold[0] = 0;
    ui->master_clip_hold[1] = 0;
    for (int ch = 0; ch < 2; ch++) {
        ui->master[ch].display_db = METER_FLOOR_DB;
        ui->master[ch].hold_db    = METER_FLOOR_DB;
        ui->master[ch].hold_ticks = 0;
    }
}

static void MixerMeterTick(MixerUi* ui) {
    if (!ui->blk) return;
    // ALL members, not the visible ones: a strip hidden by the mix
    // filter is still mixing, and its peak has to keep being read and
    // cleared or it would come back stale when you switch to its mix.
    int count = MixerStripCountAll(ui);

    // Clip latches: read-and-CLEAR, exactly like the peaks. The band is
    // then lit by a countdown re-armed on every fresh detection, so it
    // shows "went over recently" instead of "went over at some point
    // since you last clicked it" — which is what a sticky latch with no
    // timeout actually means, and it ages into noise.
    for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
        if (InterlockedExchange(&ui->blk->strip[i].clip_l, 0)) {
            ui->clip_hold[i][0] = CLIP_HOLD_TICKS;
        } else if (ui->clip_hold[i][0] > 0) {
            ui->clip_hold[i][0]--;
        }
        if (InterlockedExchange(&ui->blk->strip[i].clip_r, 0)) {
            ui->clip_hold[i][1] = CLIP_HOLD_TICKS;
        } else if (ui->clip_hold[i][1] > 0) {
            ui->clip_hold[i][1]--;
        }
    }
    if (InterlockedExchange(&MixMaster(ui)->clip_l, 0)) {
        ui->master_clip_hold[0] = CLIP_HOLD_TICKS;
    } else if (ui->master_clip_hold[0] > 0) {
        ui->master_clip_hold[0]--;
    }
    if (InterlockedExchange(&MixMaster(ui)->clip_r, 0)) {
        ui->master_clip_hold[1] = CLIP_HOLD_TICKS;
    } else if (ui->master_clip_hold[1] > 0) {
        ui->master_clip_hold[1]--;
    }
    for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
        for (int ch = 0; ch < 2; ch++) {
            MeterState* m = &ui->meter[i][ch];
            LONG peak = EMUSBK_PEAK_SILENT;
            if (i < count) {
                // Read-and-clear: the hub holds the highest sample since
                // our last read, so a transient can't slip between ticks.
                // Cleared to the SILENT sentinel — in centi-dBFS, zero
                // would mean full scale.
                peak = InterlockedExchange(ch == 0 ? &ui->blk->strip[i].peak_l
                                                   : &ui->blk->strip[i].peak_r,
                                           EMUSBK_PEAK_SILENT);
            }
            const double db = PeakToDb(peak);
            // Attack instantly, fall at the PPM rate — but never fall BELOW
            // the level currently being measured. Without that clamp a
            // dead-steady tone still jitters a full METER_DECAY_DB every
            // tick: the tiny fluctuation in a held peak means each tick
            // either snaps up to the new value or subtracts a whole decay
            // step, so the bar can never sit still.
            // The ballistics are the shared unit's: attack instantly,
            // fall at the PPM rate but never below the live level, hold
            // the peak mark. See EmuMeterStep for why the clamp matters.
            EmuMeterStep(m, db);
        }
    }
    for (int ch = 0; ch < 2; ch++) {
        MeterState* m = &ui->master[ch];
        LONG peak = InterlockedExchange(ch == 0 ? &MixMaster(ui)->peak_l
                                                : &MixMaster(ui)->peak_r,
                                        EMUSBK_PEAK_SILENT);
        double db = PeakToDb(peak);
        EmuMeterStep(m, db);
        if (m->display_db < METER_FLOOR_DB) m->display_db = METER_FLOOR_DB;
        if (db >= m->hold_db) {
            m->hold_db = db;
            m->hold_ticks = METER_HOLD_TICKS;
        } else if (m->hold_ticks > 0) {
            m->hold_ticks--;
        } else {
            m->hold_db -= METER_DECAY_DB;
            if (m->hold_db < METER_FLOOR_DB) m->hold_db = METER_FLOOR_DB;
        }
    }
}

// ------------------------------------------------------------- interaction ---

// The master lives at row == count and has no EmusbkStrip behind it, so
// every control it shares with a strip needs the same two-way split.
// Written once here rather than at each site: getting it wrong indexes
// strip[count], which is a neighbouring slot at best and one past the
// end of the array at worst.
static volatile LONG* MixerPanPtr(MixerUi* ui, int row) {
    const int n = MixerStripCount(ui);
    if (!ui->blk) return NULL;
    if (row == n) return &MixMaster(ui)->pan;
    {
        const int si = MixerStripIdx(ui, row);
        if (si >= 0) return &ui->blk->strip[si].pan;
    }
    return NULL;
}

// The same split for the gain fader, and the same reason a NULL comes
// back: with "Filter by mix" on, a member leaving the shown mix
// mid-drag makes the next mouse move resolve its column to no strip at
// all. Indexed straight, strip[-1].gain_cdb is inside the master-mix
// area of the shared block, and the drag wrote the fader value there
// (audit M1). Every gain site goes through here and bails on NULL.
static volatile LONG* MixerGainPtr(MixerUi* ui, int row) {
    const int n = MixerStripCount(ui);
    if (!ui->blk) return NULL;
    if (row == n) return &MixMaster(ui)->gain_cdb;
    {
        const int si = MixerStripIdx(ui, row);
        if (si >= 0) return &ui->blk->strip[si].gain_cdb;
    }
    return NULL;
}

// The mix a row shows: the selected mix for the master, the strip's
// own for a member, -1 when the row names no strip (see MixerGainPtr).
static int MixerRowMix(MixerUi* ui, int row) {
    const int n = MixerStripCount(ui);
    if (!ui->blk) return -1;
    if (row == n) return MixSelected(ui);
    {
        const int si = MixerStripIdx(ui, row);
        if (si >= 0) return (int)ui->blk->strip[si].mix;
    }
    return -1;
}

// zone is ZONE_MUTE or ZONE_SOLO. On the master, ZONE_SOLO is the DIM
// button — same slot, different meaning.
static volatile LONG* MixerTogglePtr(MixerUi* ui, int row, int zone) {
    const int n = MixerStripCount(ui);
    if (!ui->blk) return NULL;
    if (row == n) {
        if (zone == ZONE_MONO) return &MixMaster(ui)->mono;
        return (zone == ZONE_MUTE) ? &MixMaster(ui)->mute
                                   : &MixMaster(ui)->dim;
    }
    if (row >= 0 && row < n) {
        const int si = MixerStripIdx(ui, row);
        if (si < 0) return NULL;
        if (zone == ZONE_MONO) return &ui->blk->strip[si].mono;
        return (zone == ZONE_MUTE) ? &ui->blk->strip[si].mute
                                   : &ui->blk->strip[si].solo;
    }
    return NULL;
}

// Which control did the pointer land on? Returns DRAG_*/ZONE_* and the
// row, or DRAG_NONE.
// Which strip's NAME cell is at (mx,my)? Returns the column index, with
// `count` meaning the master, or -1 for anywhere else. Used only by the
// tooltip, so it deliberately tests the name rect alone rather than the
// whole column — hovering a fader should not explain a name.
static int MixerNameColAt(HWND hwnd, MixerUi* ui, int mx, int my) {
    if (!ui || !ui->blk) return -1;
    int count = MixerStripCount(ui);
    if (count < 0) return -1;
    MixerGeom g;
    MixerComputeGeom(hwnd, count + 1, &g, ui->scroll_x);
    POINT pt = { mx, my };
    for (int col = 0; col <= count; col++) {
        RECT rn = MixerRectAt(&g, &g.name, col);
        // Members are clipped to their box; without this a name scrolled
        // out of view would still answer for its old position.
        if (col < count && !PtInRect(&g.clip_members, pt)) continue;
        if (PtInRect(&rn, pt)) return col;
    }
    return -1;
}

// Show the full name for whatever the cursor is over, replacing the text
// only when the target changes — TTM_POP forces the balloon to re-show so
// a move between adjacent strips does not keep the previous name.
//
// Moving off a SHOWN name, the next one's tip comes EMU_TIP_RESHOW_MS
// later (MIXER_TIP_TIMER, restarted while the pointer keeps moving across
// names); otherwise it would wait for the pointer to rest
// EMU_TIP_INITIAL_MS again (emusbk_panel_tip.c), the tool being one for
// every strip.
static void MixerTipUpdate(HWND hwnd, MixerUi* ui, int mx, int my) {
    if (!ui || !ui->tip) return;
    int col = MixerNameColAt(hwnd, ui, mx, my);
    if (col == ui->tip_row) return;
    ui->tip_row = col;
    const int follow = IsWindowVisible(ui->tip) || ui->tip_wait;

    wchar_t text[EMUSBK_STRIP_NAME_CCH + 16] = L"";
    int count = MixerStripCount(ui);
    if (col == count && count >= 0) {
        wcscpy_s(text, _countof(text), L"Master");
    } else if (col >= 0 && col < EMUSBK_STRIPS_MAX && ui->blk) {
        const int si = MixerStripIdx(ui, col);
        if (si >= 0) MixerStripShownName(&ui->blk->strip[si], text, _countof(text));
    }

    TTTOOLINFOW ti;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize   = sizeof(ti);
    ti.hwnd     = hwnd;
    ti.uId      = 1;
    ti.lpszText = text;
    // Keep the tool covering the whole client area. There is no WM_SIZE
    // handler here, and a stale rect means the tip stops appearing in
    // whatever the window gained by growing.
    GetClientRect(hwnd, &ti.rect);
    SendMessageW(ui->tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
    SendMessageW(ui->tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    SendMessageW(ui->tip, TTM_POP, 0, 0);
    SendMessageW(ui->tip, TTM_ACTIVATE, text[0] ? TRUE : FALSE, 0);
    if (follow) {
        ui->tip_wait = 1;
        SetTimer(hwnd, MIXER_TIP_TIMER, EMU_TIP_RESHOW_MS, NULL);
    }
}

static int MixerHitTest(HWND hwnd, MixerUi* ui, int mx, int my, int* out_col) {
    if (!ui->blk) return DRAG_NONE;
    // Keyed off the RAW count: zero VISIBLE strips is a normal state
    // with the mix filter on, and the master is still there to be
    // clicked - indeed it is the only way back to a mix that has
    // members.
    if (MixerStripCountAll(ui) <= 0) return DRAG_NONE;
    int count = MixerStripCount(ui);
    MixerGeom g;
    MixerComputeGeom(hwnd, count + 1, &g, ui->scroll_x);
    int col = MixerColFromX(&g, mx, count + 1);   // includes the master column
    if (col < 0) return DRAG_NONE;

    // Master column. It has a balance, a mute and a dim of its own now,
    // so it answers the same zones a strip does — with D where S sits,
    // since soloing the master means nothing.
    if (col == count) {
        UINT dpi = MixDpi(hwnd);          // S() needs it in scope
        RECT rmf = MixerRectAt(&g, &g.fader, col);
        RECT rmp = MixerRectAt(&g, &g.pan,   col);
        RECT rmu = MixerRectAt(&g, &g.mute,  col);
        RECT rso = MixerRectAt(&g, &g.solo,  col);
        // The band's own row, extended upward into the space below the
        // peak readout so the target is bigger than the paint without
        // reaching down into the meter.
        RECT rcl = MixerRectAt(&g, &g.clip, col);
        rcl.top = rcl.bottom - S(CLIP_HIT_H);
        *out_col = col;
        if ((ui->master_clip_hold[0] > 0 || ui->master_clip_hold[1] > 0) &&
            my >= rcl.top && my <= rcl.bottom &&
            mx >= rcl.left && mx <= rcl.right) return ZONE_CLIP;
        if (my >= rmf.top && my <= rmf.bottom &&
            mx >= rmf.left && mx <= rmf.right) return DRAG_GAIN;
        if (my >= rmp.top && my <= rmp.bottom &&
            mx >= rmp.left && mx <= rmp.right) return DRAG_PAN;
        if (my >= rmu.top && my <= rmu.bottom) {
            if (mx >= rmu.left && mx <= rmu.right) return ZONE_MUTE;
            if (mx >= rso.left && mx <= rso.right) return ZONE_SOLO;
        }
        {
            RECT rmo = MixerRectAt(&g, &g.mono,   col);
            RECT rms = MixerRectAt(&g, &g.mixsel, col);
            if (my >= rmo.top && my <= rmo.bottom &&
                mx >= rmo.left && mx <= rmo.right) return ZONE_MONO;
            if (my >= rms.top && my <= rms.bottom &&
                mx >= rms.left && mx <= rms.right) return ZONE_MIX;
        }
        return DRAG_NONE;
    }

    UINT dpi = MixDpi(hwnd);          // S() needs it in scope
    RECT rf  = MixerRectAt(&g, &g.fader, col);
    RECT rm  = MixerRectAt(&g, &g.meter, col);
    RECT rp  = MixerRectAt(&g, &g.pan, col);
    // The CLIP band sits ON the meter, which is otherwise part of the
    // fader zone — so it is still tested first. It no longer OVERLAPS
    // that zone, having a row of its own, but the fader is grabbable
    // from meter-left to fader-right and the two rects are adjacent.
    const int hit_si = MixerStripIdx(ui, col);
    if (hit_si >= 0 &&
        (ui->clip_hold[hit_si][0] > 0 || ui->clip_hold[hit_si][1] > 0)) {
        RECT rc = MixerRectAt(&g, &g.clip, col);
        rc.top = rc.bottom - S(CLIP_HIT_H);
        if (my >= rc.top && my <= rc.bottom &&
            mx >= rc.left && mx <= rc.right) {
            *out_col = col;
            return ZONE_CLIP;
        }
    }
    RECT rmu = MixerRectAt(&g, &g.mute, col);
    RECT rso = MixerRectAt(&g, &g.solo, col);
    *out_col = col;

    // Grabbing anywhere in the fader/meter band drives the fader — the
    // thumb alone is a small target at 96 dpi.
    if (my >= rf.top && my <= rf.bottom &&
        mx >= rm.left && mx <= rf.right) return DRAG_GAIN;
    if (my >= rp.top && my <= rp.bottom) return DRAG_PAN;
    if (my >= rmu.top && my <= rmu.bottom) {
        if (mx >= rmu.left && mx <= rmu.right) return ZONE_MUTE;
        if (mx >= rso.left && mx <= rso.right) return ZONE_SOLO;
    }
    {
        RECT rmo = MixerRectAt(&g, &g.mono,   col);
        RECT rms = MixerRectAt(&g, &g.mixsel, col);
        if (my >= rmo.top && my <= rmo.bottom &&
            mx >= rmo.left && mx <= rmo.right) return ZONE_MONO;
        if (my >= rms.top && my <= rms.bottom &&
            mx >= rms.left && mx <= rms.right) return ZONE_MIX;
    }
    return DRAG_NONE;
}

// Both draggable controls are vertical now — the fader always was, and
// the balance is a knob rather than a horizontal track — so there is no
// x to consult.
static void MixerApplyDrag(HWND hwnd, MixerUi* ui, int my) {
    if (!ui->blk || ui->drag == DRAG_NONE) return;
    int col = ui->drag_col;
    int count = MixerStripCount(ui);
    // col == count is the MASTER column, which has a gain fader but
    // no strip behind it.
    if (col < 0 || col > count) return;
    MixerGeom g;
    MixerComputeGeom(hwnd, count + 1, &g, ui->scroll_x);
    if (ui->drag == DRAG_GAIN) {
        RECT rf = MixerRectAt(&g, &g.fader, col);
        LONG v = FaderDbFromPos(MixerTrackFracV(&rf, my));
        // Snap to unity near it — a fader that can't find 0 dB is
        // annoying — and to -inf at the very bottom of the throw.
        if (v > -60 && v < 60) v = 0;
        if (v < FADER_MIN + 60) v = FADER_MIN;
        // Moving the master by hand cancels dim rather than being undone
        // by the next release: the fader is the level, so whatever the
        // user just set IS the level, and there is no earlier one to go
        // back to.
        volatile LONG* gain = MixerGainPtr(ui, col);
        if (!gain) return;                 // strip left the shown mix mid-drag
        if (col == count && MixMaster(ui)->dim) {
            InterlockedExchange(&MixMaster(ui)->dim, 0);
        }
        InterlockedExchange(gain, v);
    } else if (ui->drag == DRAG_PAN) {
        // Vertical, relative to where the grab started. Up = right,
        // which is the convention every DAW knob uses; dragging around
        // the circle is accurate only near the rim and awful near the
        // centre, so nobody does it that way.
        volatile LONG* pan = MixerPanPtr(ui, col);
        if (!pan) return;
        UINT dpi = MixDpi(hwnd);
        const int travel = S(PAN_KNOB_TRAVEL);
        const LONG span  = EMUSBK_STRIP_PAN_MAX - EMUSBK_STRIP_PAN_MIN;
        LONG v = ui->drag_v0 +
                 (LONG)(((LONG)(ui->drag_y0 - my) * span) / travel);
        if (v < EMUSBK_STRIP_PAN_MIN) v = EMUSBK_STRIP_PAN_MIN;
        if (v > EMUSBK_STRIP_PAN_MAX) v = EMUSBK_STRIP_PAN_MAX;
        if (v > -6 && v < 6) v = 0;      // centre detent
        InterlockedExchange(pan, v);
    }
    InvalidateRect(hwnd, NULL, FALSE);
}

// Write the dragged/toggled value to the registry once the gesture ends
// (dragging writes the shared block continuously; the registry only
// needs the final value).
// Master DIM: drives the fader to the dim level and puts it back on
// release, rather than attenuating behind it — so the number under the
// fader always states the real level.
//
// One implementation for the D button and the D key. Duplicated, the
// two would drift over the save/restore of the pre-dim position, and a
// dim engaged by one and released by the other would land on the wrong
// level.
static void MixerMasterDimToggle(MixerUi* ui) {
    if (!ui || !ui->blk) return;
    if (MixMaster(ui)->dim) {
        InterlockedExchange(&MixMaster(ui)->gain_cdb,
                            MixMaster(ui)->dim_prev_cdb);
        InterlockedExchange(&MixMaster(ui)->dim, 0);
    } else {
        InterlockedExchange(&MixMaster(ui)->dim_prev_cdb,
                            MixMaster(ui)->gain_cdb);
        InterlockedExchange(&MixMaster(ui)->gain_cdb,
                            EMUSBK_MASTER_DIM_CDB);
        InterlockedExchange(&MixMaster(ui)->dim, 1);
    }
}

// Persist by IDENTITY rather than by column: the master, or one strip
// slot. Safe across a change that moves columns, which is exactly what
// changing a mix does.
static void MixerCommitMaster(MixerUi* ui);
static void MixerCommitStrip(MixerUi* ui, int si);

static void MixerCommit(MixerUi* ui, int col) {
    if (!ui->blk || col < 0) return;
    const int n = MixerStripCount(ui);
    if (col == n) { MixerCommitMaster(ui); return; }
    if (col >= n) return;
    MixerCommitStrip(ui, MixerStripIdx(ui, col));
}

static void MixerCommitMaster(MixerUi* ui) {
    if (!ui->blk) return;
    {
        // Master lives under Mixer itself — it belongs to the bus,
        // not to any member, and must survive members coming and going.
        if (EmuSettingsEnsureKey(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W)) {
            const wchar_t* const mk = EMUSBK_REG_MIXER_W;
            // While dimmed, persist the level the fader will RETURN to,
            // not the dim level it is parked at. Saving the parked value
            // would bring the mix back 20 dB down after a restart with
            // nothing on screen explaining why — the exact fault-hunt
            // this design is meant to avoid.
            // Under the name for THIS MIX. Mix 1 keeps the unsuffixed
            // names the single master always used, so an existing
            // installation comes back where it was left rather than at
            // unity because the value grew a suffix. The hub reads the
            // same scheme back (HubMixValueName).
            const int mx = MixSelected(ui);
            wchar_t vn[64];
            DWORD v = (DWORD)(MixMaster(ui)->dim
                              ? MixMaster(ui)->dim_prev_cdb
                              : MixMaster(ui)->gain_cdb);
            MixValueName(vn, _countof(vn), L"MasterGainCentiDb", mx);
            EmuSettingsSetDword(EMU_SETTINGS_USER, mk, vn, v);
            v = (DWORD)MixMaster(ui)->pan;
            MixValueName(vn, _countof(vn), L"MasterPan", mx);
            EmuSettingsSetDword(EMU_SETTINGS_USER, mk, vn, v);
            v = (DWORD)MixMaster(ui)->mute;
            MixValueName(vn, _countof(vn), L"MasterMute", mx);
            EmuSettingsSetDword(EMU_SETTINGS_USER, mk, vn, v);
            v = (DWORD)MixMaster(ui)->mono;
            MixValueName(vn, _countof(vn), L"MasterMono", mx);
            EmuSettingsSetDword(EMU_SETTINGS_USER, mk, vn, v);
            v = (DWORD)MixMaster(ui)->mono_src;
            MixValueName(vn, _countof(vn), L"MasterMonoSrc", mx);
            EmuSettingsSetDword(EMU_SETTINGS_USER, mk, vn, v);
            // Which mix is on screen, so reopening the panel comes back
            // to the one you were working on.
            EmuSettingsSetDword(EMU_SETTINGS_USER, mk, L"MasterSel", (DWORD)mx);
            // Dim is intentionally not persisted — a momentary monitoring
            // action, not a setting. See HubStripsOpen.
        }
    }
}

static void MixerCommitStrip(MixerUi* ui, int si) {
    if (!ui->blk || si < 0 || si >= EMUSBK_STRIPS_MAX) return;
    EmusbkStrip* s = &ui->blk->strip[si];
    wchar_t name_w[EMUSBK_STRIP_NAME_CCH + 1];
    MixerStripName(s, name_w, _countof(name_w));
    if (!name_w[0]) return;
    MixerSaveField(name_w, L"GainCentiDb", s->gain_cdb);
    MixerSaveField(name_w, L"Pan",         s->pan);
    MixerSaveField(name_w, L"Mute",        s->mute);
    MixerSaveField(name_w, L"Solo",        s->solo);
    MixerSaveField(name_w, L"Mix",         s->mix);
    MixerSaveField(name_w, L"Mono",        s->mono);
    MixerSaveField(name_w, L"MonoSrc",     s->mono_src);
}

// A double-click's reset at (mx, my): the fader (or a strip's meter, the
// same zone) to unity, the knob to centre. 1 = it was on one of them and is
// done; 0 = elsewhere, for the caller to treat as a click.
static int MixerResetAt(HWND hwnd, MixerUi* ui, int mx, int my) {
    int row = -1;
    const int zone = MixerHitTest(hwnd, ui, mx, my, &row);
    // row == count is the MASTER column, which has a gain but no strip
    // behind it (MixerGainPtr / MixerPanPtr make the same split).
    const int n = MixerStripCount(ui);
    if (zone != DRAG_GAIN && zone != DRAG_PAN) return 0;
    if (row < 0 || row > n) return 1;
    if (zone == DRAG_GAIN) {
        volatile LONG* gain = MixerGainPtr(ui, row);
        if (!gain) return 1;
        // Same rule as a drag and the wheel: resetting the master is a
        // level decision, so it ends dim - else D stayed lit with the fader
        // at unity, and the next D press "restored" the old level.
        if (row == n && MixMaster(ui)->dim) {
            InterlockedExchange(&MixMaster(ui)->dim, 0);
        }
        InterlockedExchange(gain, EMUSBK_STRIP_GAIN_UNITY);
    } else {
        volatile LONG* pan = MixerPanPtr(ui, row);
        if (!pan) return 1;
        InterlockedExchange(pan, 0);
    }
    MixerCommit(ui, row);
    InvalidateRect(hwnd, NULL, FALSE);
    return 1;
}

// =====================================================================
// Anything a mix change invalidates.
//
// With "Filter by mix" on, moving the shown mix - or moving a
// member out of it - changes the column set, so a carried-over scroll
// offset points at strips that are no longer there and the tooltip's
// cached row means nothing. Harmless with the filter off, where a
// column is its own strip either way.
static void MixSelChanged(MixerUi* ui) {
    if (!ui->show_mix_only) return;
    ui->scroll_x = 0;
    ui->tip_row  = -2;
}

// The Mix selector's list.
//
// A WINDOW WE DRAW, not a menu. TrackPopupMenu was the obvious choice
// and it cannot be made to work here: a themed popup adds its own
// padding around every item, on top of whatever WM_MEASUREITEM reports,
// so the list came out wider than the button that opened it no matter
// what width was measured. MNS_NOCHECK removes the check-mark column but
// not the rest. There is no message that says "be exactly this wide".
//
// Drawing it ourselves also makes the list share the strip's vocabulary
// for free: same face, same colours, same corner radius as the button.
// =====================================================================
#define MIXMENU_CLASS L"EmusbkMixMenu"

typedef struct MixMenuCtx {
    HWND owner;      // the strips window, for the font and the colours
    // The entries' labels, or NULL for the mix names (MixLabel). The
    // same drawn list serves the Mono button's source choice.
    const wchar_t* const* labels;
    // The entry currently set. The MIX list ticks it, as the Mac's menu
    // does (owner, 2026-12-07: the Mac's menus); the Mono list does not,
    // as the Mac's does not - its button already says Mono L / Mono R.
    int  cur;
    int  hot;        // item under the pointer, -1 for none
    int  pick;       // chosen item; -2 while still open, -1 if cancelled
    int  n;          // entries: EMUSBK_MIX_COUNT, or one more with All
    int  item_h;
    int  pad;        // above the first item and below the last
    int  side;       // left of the tick column, right of the longest name
    int  check_w;    // the tick column, left of every label
    int  dot;        // a mix's dot diameter, 0 for a list without dots
} MixMenuCtx;

static int MixDpiScale(HWND hwnd, int px96);   // below, with the list's show

static void MixMenuPaint(HWND hwnd, MixMenuCtx* c) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT cl;
    GetClientRect(hwnd, &cl);

    // The padding bands top and bottom belong to no item, so paint the
    // whole client in the list colour first and let the items draw over
    // it. Cheaper than two extra FillRects and impossible to get wrong.
    //
    // WHITE, matching the matrix cell and the mixer strip the list opens
    // over - a popup in a slightly different off-white reads as a
    // rendering artefact rather than as a menu.
    HBRUSH base = CreateSolidBrush(RGB(0xFF, 0xFF, 0xFF));
    FillRect(hdc, &cl, base);
    DeleteObject(base);

    HFONT f  = MixSmallFont(c->owner);
    HFONT of = f ? (HFONT)SelectObject(hdc, f) : NULL;
    SetBkMode(hdc, TRANSPARENT);

    for (int i = 0; i < c->n; i++) {
        RECT r = { cl.left,  cl.top + c->pad + i * c->item_h,
                   cl.right, cl.top + c->pad + (i + 1) * c->item_h };
        // The hovered row in the highlight blue, the Mac's menu way: a
        // rounded bar inset from the sides, white lettering on it.
        const int lit = (i == c->hot);
        if (lit) {
            const int in = MixDpiScale(c->owner, 3);
            HBRUSH  hb = CreateSolidBrush(RGB(0x2A, 0x7A, 0xD9));
            HPEN    hp = CreatePen(PS_SOLID, 1, RGB(0x2A, 0x7A, 0xD9));
            HGDIOBJ ob = SelectObject(hdc, hb);
            HGDIOBJ op = SelectObject(hdc, hp);
            const int rr = MixDpiScale(c->owner, 2 * BTN_RADIUS);
            RoundRect(hdc, r.left + in, r.top, r.right - in, r.bottom, rr, rr);
            SelectObject(hdc, op);
            SelectObject(hdc, ob);
            DeleteObject(hp);
            DeleteObject(hb);
        }
        const COLORREF fg = lit ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x20, 0x20, 0x20);
        const int cy = (r.top + r.bottom) / 2;
        int x = r.left + c->side;

        // The tick, the Mac menu's own: on the current mix only.
        if (c->dot && i == c->cur) {
            const int u = MixDpiScale(c->owner, 1);
            HPEN    pn = CreatePen(PS_SOLID, 2 * u, fg);
            HGDIOBJ op = SelectObject(hdc, pn);
            POINT tk[3] = { { x + u,     cy },
                            { x + 3 * u, cy + 3 * u },
                            { x + 8 * u, cy - 3 * u } };
            Polyline(hdc, tk, 3);
            SelectObject(hdc, op);
            DeleteObject(pn);
        }
        x += c->check_w;

        // A mix's colour as a dot before its name (the Mac's "●").
        if (c->dot) {
            MixerDrawDot(hdc, x, cy, c->dot, MixColor(i));
            x += c->dot + MixDpiScale(c->owner, 6);
        }

        wchar_t t[16];
        const wchar_t* lbl = t;
        if (c->labels) lbl = c->labels[i];
        else           MixLabel(i, t, _countof(t));
        SetTextColor(hdc, fg);
        RECT tr = { x, r.top, r.right - c->side, r.bottom };
        DrawTextW(hdc, lbl, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
    FrameRect(hdc, &cl, (HBRUSH)GetStockObject(GRAY_BRUSH));

    if (of) SelectObject(hdc, of);
    if (f)  DeleteObject(f);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK MixMenuProc(HWND hwnd, UINT msg,
                                    WPARAM wp, LPARAM lp) {
    MixMenuCtx* c = (MixMenuCtx*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
        return 0;

    case WM_MOUSEMOVE: {
        if (!c) break;
        // With the mouse captured, coordinates are relative to THIS
        // window even when the pointer is outside it - which is what
        // lets a drag off the list un-highlight instead of sticking.
        const int y = (int)(short)HIWORD(lp);
        const int x = (int)(short)LOWORD(lp);
        RECT cl; GetClientRect(hwnd, &cl);
        int hot = -1;
        if (x >= 0 && x < cl.right && y >= 0 && y < cl.bottom) {
            // Clicking in the padding selects nothing - it is margin,
            // not a fifth item with no label.
            const int iy = y - c->pad;
            hot = (iy >= 0) ? iy / c->item_h : -1;
            if (hot < 0 || hot >= c->n) hot = -1;
        }
        if (hot != c->hot) { c->hot = hot; InvalidateRect(hwnd, NULL, FALSE); }
        return 0;
    }

    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP: {
        if (!c) break;
        // A click outside cancels. Inside, the item under the pointer
        // wins - taken on the BUTTON DOWN so a click-through from the
        // press that opened the list cannot select anything.
        c->pick = (msg == WM_LBUTTONDOWN) ? (c->hot >= 0 ? c->hot : -1)
                                          : (c->hot >= 0 ? c->hot : -2);
        if (c->pick == -2) return 0;      // released without leaving: keep open
        return 0;
    }

    case WM_KEYDOWN:
        if (c && wp == VK_ESCAPE) c->pick = -1;
        return 0;

    case WM_PAINT:
        if (c) { MixMenuPaint(hwnd, c); return 0; }
        break;

    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Show the list under `at` (client coords of `owner`), with `cur`
// pre-lit. Returns the chosen 0-based mix, or -1 if it was cancelled.
//
// Exported, because the Router's Mixer Out cells need exactly this list:
// one implementation, so the two cannot drift into two four-item
// choosers that look almost the same.
// Logical pixels to device pixels at this window's DPI.
static int MixDpiScale(HWND hwnd, int px96) {
    return MulDiv(px96, (int)MixDpi(hwnd), 96);
}

// The drawn list itself: `n` entries labelled by `labels`, or the mix
// names when `labels` is NULL. Returns the chosen index or -1.
static int MixMenuShow(HWND owner, const RECT* at, int cur, int n,
                       const wchar_t* const* labels) {
    static int registered;
    if (!registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize        = sizeof(wc);
        // CS_DROPSHADOW: a list with no shadow reads as part of whatever
        // it covers. It is the one cue that says "this is above the
        // page", and the system draws it for us.
        wc.style         = CS_DROPSHADOW;
        wc.lpfnWndProc   = MixMenuProc;
        wc.hInstance     = (HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE);
        wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
        wc.lpszClassName = MIXMENU_CLASS;
        RegisterClassExW(&wc);
        registered = 1;
    }

    MixMenuCtx c;
    c.owner  = owner;
    c.labels = labels;
    c.cur    = cur;
    c.hot    = -1;
    c.pick   = -2;
    c.n      = n;
    c.item_h = MixDpiScale(owner, MIXMENU_ITEM_H);
    // The Mac's menu layout (WinLook.swift DigitMenu): a tick column, a
    // mix's dot, the name. Only the MIX list has dots and a tick; the
    // Mono list is its three words in the same columns.
    c.pad     = MixDpiScale(owner, 4);
    c.side    = MixDpiScale(owner, 8);
    c.check_w = MixDpiScale(owner, 14);
    c.dot     = labels ? 0 : MixDpiScale(owner, 8);

    // Directly under the button, at least its width - wider when the
    // tick, the dot and the longest name need it. Measured in the list's
    // own face, so it holds at any DPI.
    POINT org = { at->left, at->bottom };
    ClientToScreen(owner, &org);
    int w = at->right - at->left;
    {
        int text_w = 0;
        HDC dc = GetDC(owner);
        if (dc) {
            HFONT f  = MixSmallFont(owner);
            HFONT of = f ? (HFONT)SelectObject(dc, f) : NULL;
            for (int i = 0; i < n; i++) {
                wchar_t t[16];
                const wchar_t* lbl = t;
                if (labels) lbl = labels[i];
                else        MixLabel(i, t, _countof(t));
                SIZE sz;
                if (GetTextExtentPoint32W(dc, lbl, (int)wcslen(lbl), &sz) &&
                    sz.cx > text_w) text_w = sz.cx;
            }
            if (of) SelectObject(dc, of);
            if (f)  DeleteObject(f);
            ReleaseDC(owner, dc);
        }
        const int need = 2 * c.side + c.check_w +
                         (c.dot ? c.dot + MixDpiScale(owner, 6) : 0) +
                         text_w + MixDpiScale(owner, 6);
        if (need > w) w = need;
    }
    const int h = c.item_h * c.n + 2 * c.pad;

    HWND m = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        MIXMENU_CLASS, NULL, WS_POPUP,
        org.x, org.y, w, h,
        owner, NULL, (HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE), &c);
    // -1, never 0: 0 is Mix0, and a list that failed to open must not
    // choose for the user.
    if (!m) return -1;
    ShowWindow(m, SW_SHOWNOACTIVATE);

    // Modal by capture: every mouse message comes here, in THIS window's
    // coordinates, so a click anywhere - on the list or off it - is
    // answered without a hook or a second window to watch.
    SetCapture(m);
    MSG msg;
    while (c.pick == -2 && GetMessageW(&msg, NULL, 0, 0)) {
        if (msg.message == WM_LBUTTONDOWN || msg.message == WM_LBUTTONUP ||
            msg.message == WM_MOUSEMOVE   || msg.message == WM_KEYDOWN ||
            msg.message == WM_RBUTTONDOWN) {
            MixMenuProc(m, msg.message == WM_RBUTTONDOWN ? WM_LBUTTONDOWN
                                                         : msg.message,
                        msg.wParam, msg.lParam);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ReleaseCapture();
    DestroyWindow(m);
    return c.pick;
}

// `allow_all` adds the trailing "All" entry. MEMBERS ONLY: the master
// shows one mix and a Router sink receives one, so neither has anything
// to do with "all of them".
int MixerMixMenu(HWND owner, const RECT* at, int cur, int allow_all) {
    return MixMenuShow(owner, at, cur, EMUSBK_MIX_COUNT + (allow_all ? 1 : 0), NULL);
}

// The Mono button's source, from its right-click list: which signal the
// button puts on both sides. Fold is the compatibility check; Left and
// Right are for a mono SOURCE on one input of a stereo pair, which the
// fold would halve. Members only - a master folds what it is given.
static int MixerMonoSrcPopup(HWND hwnd, MixerUi* ui, int row, const RECT* at) {
    static const wchar_t* const kLabels[] = { L"Fold", L"Left", L"Right" };
    const int n = MixerStripCount(ui);
    volatile LONG* field = NULL;
    LONG cur;
    if (!ui->blk || row < 0 || row > n) return 0;
    if (row == n) {
        // THE MASTER. Same three choices and the same menu; the meaning
        // is what differs. A member's Left rescues a mono SOURCE the
        // fold would halve; a master's Left is a monitoring choice -
        // listen to one side of the finished mix - because a mix is a
        // stereo sum with no mono source in it. Applied after every
        // member has been summed, which is where the master stage runs.
        field = &MixMaster(ui)->mono_src;
    } else {
        const int si = MixerStripIdx(ui, row);
        if (si < 0) return 0;
        field = &ui->blk->strip[si].mono_src;
    }
    cur = *field;
    if (cur < 0 || cur > EMUSBK_MONO_RIGHT) cur = EMUSBK_MONO_FOLD;
    {
        const int pick = MixMenuShow(hwnd, at, (int)cur, 3, kLabels);
        if (pick < 0 || pick == cur) return 0;
        // Read once per period by the hub, like Mix and Mono themselves.
        InterlockedExchange(field, pick);
    }
    if (row == n) MixerCommitMaster(ui);
    else          MixerCommitStrip(ui, MixerStripIdx(ui, row));
    return 1;
}

// `row` is the strip index, or MixerStripCount() for the master. On a
// member the choice says which mix that member FEEDS; on the master it
// says which mix the strip SHOWS. Returns 1 if something changed.
static int MixerMixPopup(HWND hwnd, MixerUi* ui, int row, const RECT* at) {
    if (!ui->blk) return 0;
    const int count = MixerStripCount(ui);
    const int cur   = MixerRowMix(ui, row);
    if (cur < 0) return 0;                 // row names no strip any more

    // A member may feed every mix; the master selects one to look at.
    const int pick = MixerMixMenu(hwnd, at, cur, row != count);
    if (pick < 0 || pick == cur) return 0;

    // Resolve the target BEFORE the change: with the mix filter on, this
    // very edit moves strips in and out of the visible list, so `row`
    // stops naming the thing it named a moment ago.
    if (row == count) {
        InterlockedExchange(&ui->blk->master_sel, pick);
        MixerCommitMaster(ui);
    } else {
        // The hub reads this once per period and ramps the member's gain
        // across the period either way, so a live reassignment moves the
        // source between sums without a click.
        const int si = MixerStripIdx(ui, row);
        if (si < 0) return 0;
        InterlockedExchange(&ui->blk->strip[si].mix, pick);
        MixerCommitStrip(ui, si);
    }
    MixSelChanged(ui);
    return 1;
}

static LRESULT CALLBACK MixerWndProc(HWND hwnd, UINT msg,
                                     WPARAM wp, LPARAM lp) {
    MixerUi* ui = (MixerUi*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
    case WM_CREATE: {
        ui = (MixerUi*)calloc(1, sizeof(MixerUi));
        if (!ui) return -1;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)ui);
        for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
            for (int ch = 0; ch < 2; ch++) {
                ui->meter[i][ch].display_db = METER_FLOOR_DB;
                ui->meter[i][ch].hold_db    = METER_FLOOR_DB;
            }
        }
        ui->master[0].display_db = ui->master[1].display_db = METER_FLOOR_DB;
        ui->master[0].hold_db    = ui->master[1].hold_db    = METER_FLOOR_DB;
        MixerAttach(ui);
        // One rect tool spanning the window; text swapped on hover. See
        // MixerTipUpdate for why this beats a tool per strip.
        ui->tip_row = -2;
        ui->tip_wait = 0;
        ui->tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                  WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                  0, 0, 0, 0, hwnd, NULL, NULL, NULL);
        if (ui->tip) {
            TTTOOLINFOW ti;
            memset(&ti, 0, sizeof(ti));
            ti.cbSize   = sizeof(ti);
            ti.uFlags   = TTF_TRANSPARENT;   // rect tool; we relay the mouse
            ti.hwnd     = hwnd;
            ti.uId      = 1;
            ti.lpszText = (LPWSTR)L"";
            GetClientRect(hwnd, &ti.rect);
            SendMessageW(ui->tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            SendMessageW(ui->tip, TTM_SETMAXTIPWIDTH, 0, 400);
            PanelTipDelays(ui->tip);
        }
        SetTimer(hwnd, METER_TIMER_ID, METER_TIMER_MS, NULL);
        return 0;
    }

    case WM_TIMER:
        if (wp == MIXER_TIP_TIMER) {
            // The next name's tip (MixerTipUpdate) - if the pointer still
            // rests on a name of this window and no fader is moving.
            KillTimer(hwnd, MIXER_TIP_TIMER);
            if (!ui || !ui->tip_wait) return 0;
            ui->tip_wait = 0;
            POINT pt;
            if (ui->tip && ui->drag == DRAG_NONE && ui->tip_row >= 0 &&
                GetCursorPos(&pt) && WindowFromPoint(pt) == hwnd)
                SendMessageW(ui->tip, TTM_POPUP, 0, 0);
            return 0;
        }
        if (wp == METER_TIMER_ID && ui) {
            // The hub may have started (or restarted) since last tick.
            if (!ui->blk) MixerAttach(ui);
            if (ui->blk && ui->blk->generation != ui->generation) {
                ui->generation = ui->blk->generation;
                // Meter state is indexed by SLOT, and the hub compacts
                // the member list on a rebuild — dropping one member
                // shifts every later one up. Without this reset the new
                // occupant of a slot inherits the previous member's
                // decaying level and peak hold, so a strip with no host
                // at all shows audio falling away.
                //
                // Worse for being invisible until you look: the tick is
                // skipped while the tab is hidden, so the stale value
                // sits frozen and only starts decaying when you switch
                // to the Mixer tab, which makes the tab switch look
                // like the cause.
                //
                // Blanket reset, unlike the hub's clip latch: meter
                // state is regenerated from the next read-and-clear, so
                // a member that did NOT move loses at most one 50 ms
                // frame — its bar jumps straight back up, because the
                // meter rise is instantaneous. A sticky clip has no
                // such second chance, which is why that one is cleared
                // per slot instead.
                for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
                    for (int ch = 0; ch < 2; ch++) {
                        ui->meter[i][ch].display_db = METER_FLOOR_DB;
                        ui->meter[i][ch].hold_db    = METER_FLOOR_DB;
                        ui->meter[i][ch].hold_ticks = 0;
                    }
                }
                InvalidateRect(hwnd, NULL, FALSE);
            }
            // Meters only matter while the tab is on screen - but
            // skipping is NOT free, because the fields we skip keep
            // accumulating. Flush once on the way back in; see
            // MixerMeterFlush.
            const int vis = IsWindowVisible(hwnd) ? 1 : 0;
            if (vis && !ui->was_visible) MixerMeterFlush(ui);
            ui->was_visible = vis;
            if (vis) {
                MixerMeterTick(ui);
                InvalidateRect(hwnd, NULL, FALSE);
            }
        }
        return 0;

    case WM_SHOWWINDOW:
        // Flush HERE, not on the next timer tick.
        //
        // The tick runs 50 ms later, by which time the tab has already
        // painted its stale decayed levels once - so the reset to the
        // floor showed up as a visible second repaint. Doing it on the
        // show message means the first paint is already correct.
        if (wp && ui) {
            MixerMeterFlush(ui);
            ui->was_visible = 1;
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (ui) MixerPaint(hwnd, ui, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;   // fully painted in WM_PAINT (double-buffered)

    case WM_LBUTTONDBLCLK:
        // A double-click on the fader (or a strip's meter) is unity, on the
        // knob centre (owner, 2026-12-08: as the Mac does; the right-click
        // reset is gone). The first press has already jumped the fader, as
        // on the Mac; this second one starts no drag, so the reset holds
        // until the button is let go. Anywhere else a double-click is two
        // clicks: a quick second press on M, S, D or Mono still toggles.
        if (ui && MixerResetAt(hwnd, ui, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp))) {
            return 0;
        }
        // fall through
    case WM_LBUTTONDOWN: {
        if (!ui) return 0;
        int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);
        int row = -1;
        int zone = MixerHitTest(hwnd, ui, mx, my, &row);
        if (zone == DRAG_GAIN || zone == DRAG_PAN) {
            ui->drag = zone;
            ui->drag_col = row;
            SetCapture(hwnd);
            if (zone == DRAG_PAN) {
                // Remember where the knob started; do NOT apply on the
                // press. Applying here would snap the balance to a value
                // derived from the click point, so merely touching a
                // knob would move it.
                volatile LONG* pan = MixerPanPtr(ui, row);
                ui->drag_y0 = my;
                ui->drag_v0 = pan ? *pan : 0;
            } else {
                MixerApplyDrag(hwnd, ui, my);
            }
        } else if (zone == ZONE_CLIP) {
            if (row == MixerStripCount(ui)) {
                ui->master_clip_hold[0] = 0;
                ui->master_clip_hold[1] = 0;
            } else {
                const int si = MixerStripIdx(ui, row);
                if (si >= 0) {
                    ui->clip_hold[si][0] = 0;
                    ui->clip_hold[si][1] = 0;
                }
            }
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (zone == ZONE_SOLO && row == MixerStripCount(ui)) {
            MixerMasterDimToggle(ui);
            MixerCommit(ui, row);
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (zone == ZONE_MUTE || zone == ZONE_SOLO ||
                   zone == ZONE_MONO) {
            volatile LONG* f = MixerTogglePtr(ui, row, zone);
            if (!f) return 0;
            InterlockedExchange(f, *f ? 0 : 1);
            MixerCommit(ui, row);
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (zone == ZONE_MIX) {
            MixerGeom g;
            MixerComputeGeom(hwnd, MixerStripCount(ui) + 1, &g,
                             ui->scroll_x);
            RECT rms = MixerRectAt(&g, &g.mixsel, row);
            if (MixerMixPopup(hwnd, ui, row, &rms)) {
                InvalidateRect(hwnd, NULL, FALSE);
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE:
        if (ui && ui->drag != DRAG_NONE) {
            MixerApplyDrag(hwnd, ui, (int)(short)HIWORD(lp));
        } else if (ui && ui->tip) {
            // Rect tools get no mouse messages of their own, so relay —
            // and only while NOT dragging, or a fader drag would raise
            // tooltips over the control being moved.
            MSG m;
            memset(&m, 0, sizeof(m));
            m.hwnd    = hwnd;
            m.message = WM_MOUSEMOVE;
            m.wParam  = wp;
            m.lParam  = lp;
            SendMessageW(ui->tip, TTM_RELAYEVENT, 0, (LPARAM)&m);
            MixerTipUpdate(hwnd, ui, (int)(short)LOWORD(lp),
                                     (int)(short)HIWORD(lp));
        }
        return 0;

    case WM_LBUTTONUP:
        if (ui && ui->drag != DRAG_NONE) {
            int row = ui->drag_col;
            ui->drag = DRAG_NONE;
            ReleaseCapture();
            MixerCommit(ui, row);
        }
        return 0;

    case WM_RBUTTONDOWN: {
        // Right-click: Mono's source list, the Mix button back to Mix0. The
        // fader and the knob reset on a DOUBLE-click (owner, 2026-12-08:
        // as the Mac does; WM_LBUTTONDBLCLK).
        if (!ui) return 0;
        int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);
        int row = -1;
        int zone = MixerHitTest(hwnd, ui, mx, my, &row);
        // row == count is the MASTER column, which has a gain but no
        // strip behind it. Same split MixerCommit makes.
        const int n = MixerStripCount(ui);
        if (row < 0 || row > n) return 0;
        if (zone == ZONE_MONO) {
            // Right-click on a Mono button, member or master: choose
            // what it puts on both sides - Fold, Left or Right.
            MixerGeom g;
            MixerComputeGeom(hwnd, n + 1, &g, ui->scroll_x);
            RECT rmo = MixerRectAt(&g, &g.mono, row);
            if (MixerMonoSrcPopup(hwnd, ui, row, &rmo)) {
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        } else if (zone == ZONE_MIX) {
            // Mix1 is this control's neutral, the same way unity is the
            // fader's and centre is the knob's: it is what every member
            // starts on and where the routed output goes.
            if (row == n) {
                InterlockedExchange(&ui->blk->master_sel, 0);
                MixerCommitMaster(ui);
            } else {
                const int si = MixerStripIdx(ui, row);
                if (si < 0) return 0;
                InterlockedExchange(&ui->blk->strip[si].mix, 0);
                MixerCommitStrip(ui, si);
            }
            // The column set moves when the shown mix does, or when a
            // member leaves the one being shown - same as the menu and
            // the wheel.
            MixSelChanged(ui);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_HSCROLL: {
        if (!ui) return 0;
        SCROLLINFO si = { sizeof(si) };
        si.fMask = SIF_ALL;
        if (!GetScrollInfo(hwnd, SB_HORZ, &si)) return 0;
        int pos = ui->scroll_x;
        const int line = MixDpi(hwnd) * (COL_W_MAX + COL_GAP) / 96;
        switch (LOWORD(wp)) {
        case SB_LINELEFT:  pos -= line; break;
        case SB_LINERIGHT: pos += line; break;
        case SB_PAGELEFT:  pos -= (int)si.nPage; break;
        case SB_PAGERIGHT: pos += (int)si.nPage; break;
        // The 32-bit position, not LOWORD(wp)'s 16-bit one — with wide
        // content the thumb would otherwise jump on the way past 65535.
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        default: return 0;
        }
        if (pos < 0) pos = 0;
        if (pos != ui->scroll_x) {
            ui->scroll_x = pos;              // clamped in MixerSyncScrollBar
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        // Scroll over a meter or its fader to trim that channel.
        //
        // Unlike the other mouse messages here, WM_MOUSEWHEEL carries
        // SCREEN coordinates — using them as client coords would apply
        // the scroll to whatever column happens to sit at that offset,
        // which is only the right one when the window is at 0,0.
        if (!ui || !ui->blk) return 0;
        POINT pt = { (int)(short)LOWORD(lp), (int)(short)HIWORD(lp) };
        ScreenToClient(hwnd, &pt);

        // Shift+wheel scrolls the Channels box instead of trimming a
        // fader. Plain wheel keeps its meaning — trimming is the far
        // more frequent action, so it keeps the unmodified gesture.
        if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) {
            ui->wheel_accum += GET_WHEEL_DELTA_WPARAM(wp);
            int n = ui->wheel_accum / WHEEL_DELTA;
            if (n == 0) return 0;
            ui->wheel_accum -= n * WHEEL_DELTA;
            const int line = MixDpi(hwnd) * (COL_W_MAX + COL_GAP) / 96;
            ui->scroll_x -= n * line;        // wheel up = scroll left
            if (ui->scroll_x < 0) ui->scroll_x = 0;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        int row = -1;
        const int zone = MixerHitTest(hwnd, ui, pt.x, pt.y, &row);
        if (zone != DRAG_GAIN && zone != DRAG_PAN && zone != ZONE_MIX) {
            return 0;
        }

        const int n = MixerStripCount(ui);
        if (row < 0 || row > n) return 0;

        ui->wheel_accum += GET_WHEEL_DELTA_WPARAM(wp);
        int notches = ui->wheel_accum / WHEEL_DELTA;
        if (notches == 0) return 0;
        ui->wheel_accum -= notches * WHEEL_DELTA;

        // Over the MIX BUTTON: cycle. Up goes forward, down back, and
        // both WRAP - with four entries and no visible list to run off
        // the end of, stopping at Mix4 would just feel like the wheel
        // had stopped working.
        //
        // No Ctrl variant: the steps are whole mixes, and there is
        // nothing finer than one of them.
        if (zone == ZONE_MIX) {
            const int count = MixerStripCount(ui);
            const int cur = MixerRowMix(ui, row);
            if (cur < 0) return 0;         // row names no strip any more
            // A member's cycle includes ALL; the master's does not, so
            // the wheel offers exactly what the menu does on that strip.
            const int span = EMUSBK_MIX_COUNT + (row != count ? 1 : 0);
            // MINUS: wheel UP steps DOWN the list, matching the way the
            // list itself reads - Mix0 at the top - so scrolling up
            // moves toward the entry drawn higher. The balance knob is
            // the deliberate exception, where up is right because it
            // maps to the knob's rotation rather than to a list.
            //
            // C's % keeps the sign of the dividend, so either direction
            // can land on a negative index. Bias by a whole number of
            // turns before taking it.
            int next = cur - notches;
            next %= span;
            if (next < 0) next += span;
            if (next == cur) return 0;

            if (row == count) {
                InterlockedExchange(&ui->blk->master_sel, next);
                MixerCommitMaster(ui);
            } else {
                const int si = MixerStripIdx(ui, row);
                if (si < 0) return 0;
                InterlockedExchange(&ui->blk->strip[si].mix, next);
                MixerCommitStrip(ui, si);
            }
            MixSelChanged(ui);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        // Over the KNOB: wheel up moves right, down moves left, matching
        // the drag - which takes upward as clockwise. Both gestures move
        // the control the same way, so neither has to be learnt twice.
        if (zone == DRAG_PAN) {
            volatile LONG* pan = MixerPanPtr(ui, row);
            if (!pan) return 0;
            const LONG pstep = (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)
                               ? MIXER_WHEEL_PAN_STEP_FINE
                               : MIXER_WHEEL_PAN_STEP;
            LONG pv = *pan + (LONG)notches * pstep;
            if (pv > EMUSBK_STRIP_PAN_MAX) pv = EMUSBK_STRIP_PAN_MAX;
            if (pv < EMUSBK_STRIP_PAN_MIN) pv = EMUSBK_STRIP_PAN_MIN;
            InterlockedExchange(pan, pv);
            MixerCommit(ui, row);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        // row == n is the master, which has no strip behind it — the
        // same split MixerCommit and the double-click reset make.
        const LONG step = (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)
                          ? MIXER_WHEEL_STEP_FINE_CDB
                          : MIXER_WHEEL_STEP_CDB;

        // Same rule as a drag: trimming the master by wheel is a level
        // decision, so it cancels dim instead of being reverted later.
        if (row == n && MixMaster(ui)->dim) {
            InterlockedExchange(&MixMaster(ui)->dim, 0);
        }
        volatile LONG* target = MixerGainPtr(ui, row);
        if (!target) return 0;
        LONG v = *target + (LONG)notches * step;
        if (v > EMUSBK_STRIP_GAIN_MAX) v = EMUSBK_STRIP_GAIN_MAX;
        if (v < EMUSBK_STRIP_GAIN_MIN) v = EMUSBK_STRIP_GAIN_MIN;
        InterlockedExchange(target, v);
        MixerCommit(ui, row);
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (ui) ui->drag = DRAG_NONE;
        return 0;

    case WM_DESTROY:
        if (ui) {
            KillTimer(hwnd, METER_TIMER_ID);
            KillTimer(hwnd, MIXER_TIP_TIMER);
            MixerDetach(ui);
            free(ui);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void MixerStripsRegisterClass(HINSTANCE hInst) {
    static int registered = 0;
    if (registered) return;
    registered = 1;
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    // CS_DBLCLKS: a double-click resets the fader or the knob (MixerResetAt).
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = MixerWndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = kMixerClass;
    RegisterClassExW(&wc);
}

// The one strips view in this process. Kept so MixerHotkey can reach it
// without the caller threading a handle down from the message pump.
static HWND g_mixer_strips;

HWND MixerStripsCreate(HWND parent, const RECT* rc, HINSTANCE hInst, int id) {
    // WS_HSCROLL: the Channels box scrolls when the strips outgrow it.
    // The bar is hidden while everything fits (MixerSyncScrollBar), but
    // the style has to be present from creation or it can never show.
    g_mixer_strips = CreateWindowExW(0, kMixerClass, L"",
                           WS_CHILD | WS_VISIBLE | WS_HSCROLL,
                           rc->left, rc->top,
                           rc->right - rc->left, rc->bottom - rc->top,
                           parent, (HMENU)(LONG_PTR)id, hInst, NULL);
    return g_mixer_strips;
}

int MixerMixForMember(const wchar_t* name) {
    if (!name || !name[0] || !g_mixer_strips) return -1;
    MixerUi* ui = (MixerUi*)GetWindowLongPtrW(g_mixer_strips, GWLP_USERDATA);
    if (!ui || !ui->blk) return -1;
    // The RAW list: this answers a question about a member, not about
    // what the Mixer tab is currently showing, so the view filter must
    // not hide rows from it.
    const int n = MixerStripCountAll(ui);
    for (int i = 0; i < n; i++) {
        wchar_t nm[EMUSBK_STRIP_NAME_CCH + 1];
        MixerStripName(&ui->blk->strip[i], nm, _countof(nm));
        if (_wcsicmp(nm, name) != 0) continue;
        LONG m = ui->blk->strip[i].mix;
        // ALL is a legal answer here - the Status pane prints it as
        // "All", and clamping it to a number would report the member
        // as feeding only Mix0.
        return (m >= 0 && m <= EMUSBK_MIX_ALL) ? (int)m : 0;
    }
    return -1;
}

void MixerStripsShowMixOnly(int on) {
    if (!g_mixer_strips) return;
    MixerUi* ui = (MixerUi*)GetWindowLongPtrW(g_mixer_strips, GWLP_USERDATA);
    if (!ui) return;
    const int v = on ? 1 : 0;
    if (ui->show_mix_only == v) return;
    ui->show_mix_only = v;
    // The column count just changed, so anything derived from it - the
    // scroll range, the tooltip's idea of which strip is under the
    // cursor - has to be recomputed rather than carried over.
    ui->scroll_x = 0;
    ui->tip_row  = -2;
    InvalidateRect(g_mixer_strips, NULL, FALSE);
}

int MixerHotkey(int vk) {
    // Visible == the Mixer tab is on screen. Without this the letters
    // would fire while the user is on Devices or Router, where M and D
    // are just characters.
    if (!g_mixer_strips || !IsWindow(g_mixer_strips) ||
        !IsWindowVisible(g_mixer_strips)) {
        return 0;
    }
    MixerUi* ui = (MixerUi*)GetWindowLongPtrW(g_mixer_strips, GWLP_USERDATA);
    if (!ui || !ui->blk) return 0;

    const int master = MixerStripCount(ui);   // master's column index
    if (vk == 'M') {
        InterlockedExchange(&MixMaster(ui)->mute,
                            MixMaster(ui)->mute ? 0 : 1);
    } else if (vk == 'D') {
        MixerMasterDimToggle(ui);
    } else {
        return 0;
    }
    MixerCommit(ui, master);
    InvalidateRect(g_mixer_strips, NULL, FALSE);
    return 1;
}

// =====================================================================
// Re-seed every strip and master from HKCU into the live block.
//
// Loading a PRESET needs this. The hub seeds a strip from the registry
// only when a member JOINS, so writing new values there moves nothing
// that is already running - the faders would sit where they were until
// the source was removed and re-added. This is the same write the mixer
// makes when you move a control, applied in the other direction.
//
// Safe with no mixer window: everything is skipped and the hub picks
// the values up as members arrive, which is the pre-existing path.
// =====================================================================
void MixerReloadSettings(void) {
    if (!g_mixer_strips) return;
    MixerUi* ui = (MixerUi*)GetWindowLongPtrW(g_mixer_strips, GWLP_USERDATA);
    if (!ui || !ui->blk) return;

    for (int i = 0; i < EMUSBK_STRIPS_MAX; i++) {
        EmusbkStrip* s = &ui->blk->strip[i];
        wchar_t name_w[EMUSBK_STRIP_NAME_CCH + 1];
        MixerStripName(s, name_w, _countof(name_w));
        if (!name_w[0]) continue;
        // Absent values keep what the strip already has rather than
        // snapping to a default: a preset written before a member
        // existed says nothing about it, and silence is not "unity".
        s->gain_cdb = (LONG)MixerLoadField(name_w, L"GainCentiDb",
                                           (DWORD)s->gain_cdb);
        s->pan      = (LONG)MixerLoadField(name_w, L"Pan",  (DWORD)s->pan);
        s->mute     = (LONG)MixerLoadField(name_w, L"Mute", (DWORD)s->mute);
        s->solo     = (LONG)MixerLoadField(name_w, L"Solo", (DWORD)s->solo);
        s->mix      = (LONG)MixerLoadField(name_w, L"Mix",  (DWORD)s->mix);
        s->mono     = (LONG)MixerLoadField(name_w, L"Mono", (DWORD)s->mono);
        s->mono_src = (LONG)MixerLoadField(name_w, L"MonoSrc", (DWORD)s->mono_src);
        if (s->mono_src < 0 || s->mono_src > EMUSBK_MONO_RIGHT) s->mono_src = EMUSBK_MONO_FOLD;
    }

    for (int m = 0; m < EMUSBK_MIX_COUNT; m++) {
        EmusbkMasterMix* mm = &ui->blk->master[m];
        wchar_t g[40], p[40], mu[40], mo[40], ms[40];
        // (out, cch, base, mix). These had the order backwards - name and
        // mix first - which C accepts silently, a string literal being a
        // plain wchar_t[]: a preset load with the Mixer page built wrote
        // into the literal and crashed the panel (2026-10-19).
        MixValueName(g,  _countof(g),  L"MasterGainCentiDb", m);
        MixValueName(p,  _countof(p),  L"MasterPan",         m);
        MixValueName(mu, _countof(mu), L"MasterMute",        m);
        MixValueName(mo, _countof(mo), L"MasterMono",        m);
        MixValueName(ms, _countof(ms), L"MasterMonoSrc",     m);
        mm->gain_cdb = (LONG)MixerLoadMaster(g,  (DWORD)mm->gain_cdb);
        mm->pan      = (LONG)MixerLoadMaster(p,  (DWORD)mm->pan);
        mm->mute     = (LONG)MixerLoadMaster(mu, (DWORD)mm->mute);
        mm->mono     = (LONG)MixerLoadMaster(mo, (DWORD)mm->mono);
        mm->mono_src = (LONG)MixerLoadMaster(ms, (DWORD)mm->mono_src);
        if (mm->mono_src < 0 || mm->mono_src > EMUSBK_MONO_RIGHT)
            mm->mono_src = EMUSBK_MONO_FOLD;
    }
    InterlockedExchange(&ui->blk->master_sel,
                        (LONG)MixerLoadMaster(L"MasterSel",
                                              (DWORD)ui->blk->master_sel));
    MixSelChanged(ui);
    InvalidateRect(g_mixer_strips, NULL, FALSE);
}
