// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_mixerpage.c — the Mixer page: bus rate, cushions, hold, the recorder transport.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"
#include "emusbk_hubd_ipc.h"     // EMUSBK_HUBD_RESULT_NO_SERVICE: the recorder is the service's

// Mixer tab: hub status line (timer-updated via HubStatusTick) + the
// bus sample-rate selector. The selector writes
// HKCU\Software\emusbk\Mixer\Rate (REG_DWORD); the hub's supervisor
// picks the change up within 500 ms and rebuilds the bus at that rate.
//
// The rate is ALWAYS explicit — there is deliberately no "Auto" entry.
// A bus that followed whatever the destination happened to be made
// wrong-rate recordings easy to miss (a 48 k bus recorded into a 44.1 k
// project came out pitched). Missing / unsupported registry value means
// EMUSBK_MIXER_DEFAULT_RATE, matching the hub's own fallback.

// kMixerRates: the model's table (model/emusbk_model.h).

// A strip's name as the panel shows it - a renamed box by its new name
// (ModelShownLabel). Installed into the strips view, which knows no model.
static void MixerPageShownName(const wchar_t* name, wchar_t* out, size_t cch) {
    ModelShownLabel(g_panel_st ? &g_panel_st->m : NULL, name, out, cch);
}

// The highest bus rate the CURRENT SINKS can actually run at.
//
// There is no 4-channel alt above 96 kHz - not a S/PDIF limit but the
// whole mode - so a device set to four channels and receiving the mix
// cannot follow the bus up there. It would fall back to stereo and play
// on 1/2 while the matrix still showed a 3/4 route: a rig that lies
// about where the audio went.
//
// Gated on being TICKED AS A SINK, not merely on the mode. A device set
// to four channels and routed nowhere constrains nothing, and capping
// the bus for it would be the panel refusing a rate for a reason the
// user cannot see.
static int MixerRateCeiling(PanelState* st) {
    if (!st) return 192000;
    const int nv = st->m.n_virtuals;
    for (int dev = 0; dev < st->m.n_devs_routable && dev < MAX_DEVS; dev++) {
        const int col = 1 + nv + dev;
        if (col >= EMU_MODEL_MATRIX_N) break;
        if (st->m.routing[0][col] != 1) continue;      // not fed by the mix
        DWORD out_ch = 2;
        if (ReadDeviceDword(st->m.devs[dev].instance_id, L"OutputChannels",
                            &out_ch) && out_ch == 4) {
            return 96000;
        }
    }
    return 192000;
}

// Fill the rate combo with what the ceiling allows, and pull the bus
// down if it is already above it.
//
// Rebuilt rather than merely disabled: an entry you can select and that
// then silently does something else is worse than one that is not
// offered. Called from the tick as well as at open, because the ceiling
// moves when a route is ticked or a device's mode changes - neither of
// which happens on this page.
static void MixerRateFillCombo(HWND hDlg) {
    HWND combo = GetDlgItem(hDlg, IDC_MIXER_RATE);
    if (!combo) return;
    // NOT WHILE THE LIST IS OPEN.
    //
    // This runs on the 250 ms tick, and CB_SETCURSEL moves the
    // highlight - so a user reading the list had the selection dragged
    // back to the running rate four times a second, which reads as the
    // cursor jumping the moment the mouse stops. Nothing here is urgent
    // enough to interrupt a choice in progress; the tick after the list
    // closes does the same work.
    if (SendMessageW(combo, CB_GETDROPPEDSTATE, 0, 0)) return;
    const int ceil_hz = MixerRateCeiling(g_panel_st);

    // A SINK ON EXTERNAL CLOCK SETS THE RATE (the hub's EmuBusRateFollow):
    // the combo shows the rate the bus runs at, greyed, and the label says
    // where it comes from; the Status tab names the device. The stored
    // setting is left alone - it is what the bus returns to - and nothing
    // here writes it.
    const int followed = g_panel_st ? MixerRateFollowed(&g_panel_st->m, NULL, 0) : 0;
    {
        const BOOL want_enabled = followed ? FALSE : TRUE;
        if (IsWindowEnabled(combo) != want_enabled) EnableWindow(combo, want_enabled);
        HWND lbl = GetDlgItem(hDlg, IDC_MIXER_RATE_LABEL);
        if (lbl) {
            const wchar_t* want_text = followed ? L"S/PDIF in rate:" : L"Bus sample rate:";
            wchar_t cur[40];
            GetWindowTextW(lbl, cur, _countof(cur));
            if (wcscmp(cur, want_text) != 0) SetWindowTextW(lbl, want_text);
        }
    }

    int want = 0;
    for (int i = 0; i < EMU_MIXER_RATE_COUNT; i++) {
        if (kMixerRates[i] <= ceil_hz) want++;
    }
    const int have = (int)SendMessageW(combo, CB_GETCOUNT, 0, 0);

    DWORD saved = MixerRateGet();
    if ((int)saved > ceil_hz) {
        // The bus was already above what the sink can do - clamp it and
        // say so by moving the visible selection with it, rather than
        // leaving the combo showing a rate nothing is running at.
        saved = (DWORD)ceil_hz;
        MixerRateSet(saved);
    }
    const DWORD shown = followed ? (DWORD)followed : saved;
    if (have == want) {
        // Same list; just keep the selection honest.
        for (int i = 0; i < want; i++) {
            if ((DWORD)kMixerRates[i] == shown) {
                if ((int)SendMessageW(combo, CB_GETCURSEL, 0, 0) != i) {
                    SendMessageW(combo, CB_SETCURSEL, i, 0);
                }
                break;
            }
        }
        return;
    }

    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    // The stored rate is clamped to the list above, so it is always found;
    // a followed one outside it shows no selection rather than a wrong one.
    int sel = followed ? -1 : 0;
    for (int i = 0; i < want; i++) {
        wchar_t label[24];
        swprintf(label, _countof(label), L"%d Hz", kMixerRates[i]);
        SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)label);
        if ((DWORD)kMixerRates[i] == shown) sel = i;
    }
    SendMessageW(combo, CB_SETCURSEL, sel, 0);
}

// Is the load measurement wanted? Persisted so the choice survives a
// restart, and OFF by default - the instrument should run because
// someone asked for it, not because it is cheap.
//
// CACHED, because the status refresh reconciles against this four times
// a second and the registry is not the place to read a bool that often.
// -1 means "not read yet"; the UI thread is the only writer.
int g_load_prof_want = -1;

int PanelWantLoadProf(void) {
    if (g_load_prof_want < 0) {
        DWORD v = 0;
        g_load_prof_want =
            (EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"ShowLoad", &v) && v) ? 1 : 0;
    }
    return g_load_prof_want;
}

// =====================================================================
// Recorder transport (mixer tab).
//
// Four buttons on the settings row: arm, record, pause, stop. Arm is a
// TOGGLE — first press picks the file, second press forgets it — and it
// is the only one enabled until a file has been chosen, so the transport
// cannot be pressed into a state where there is nowhere to write.
//
// The symbols are MIXED, and which is which was decided per symbol:
//
//   arm, record    Segoe UI glyphs (U+25C9, U+25CF), drawn as text
//   pause, stop    filled rectangles, drawn with FillRect
//
// The dividing line is whether a glyph exists that can be tied to the
// others. The proper transport characters at U+23F8..U+23FA are NOT in
// Segoe UI and fall back to whatever font Windows finds, at a visibly
// different weight; U+2016 for pause is spindly beside a solid disc;
// and U+25A0's ink is whatever the typeface decides, which cannot be
// derived from the record disc. Rectangles can be, exactly.
//
// Where a glyph does exist it is preferred, because TEXT IS
// ANTIALIASED and GDI shapes are not - a drawn disc has hard edges
// beside a typed one.
// =====================================================================

// ---------------------------------------------------------------------
// Transport colours. Each button keeps its OWN hue at all times — a
// disabled button pales rather than turning grey. Greying them out was
// the first attempt and made the whole row read as dead, because for
// most of its life only Arm is enabled; you could not tell at a glance
// which button was which.
//
// The blue and red are the mixer strips' own (active fader handle, clip
// indicator) so the row does not look bolted on. Amber is the one new
// hue, for "held": blue would have said "active", the opposite of what
// pause means.
//
// Three tiers per button — pale = disabled, mid = enabled and idle,
// full = doing the thing right now.
// ---------------------------------------------------------------------
#define REC_CLR_BLUE       RGB(0x2A, 0x7A, 0xD9)   // armed
#define REC_CLR_BLUE_MID   RGB(0x6E, 0xA3, 0xE0)
#define REC_CLR_RED        RGB(0xC4, 0x2B, 0x1C)   // writing to disk
#define REC_CLR_RED_MID    RGB(0xD4, 0x6B, 0x5F)
#define REC_CLR_RED_PALE   RGB(0xE8, 0xB2, 0xAC)
#define REC_CLR_AMBER      RGB(0xE0, 0xA0, 0x20)   // held
#define REC_CLR_AMBER_MID  RGB(0xC9, 0x9A, 0x4E)
#define REC_CLR_AMBER_PALE RGB(0xE8, 0xD2, 0x9E)
#define REC_CLR_SLATE      RGB(0x4A, 0x55, 0x68)   // stop
#define REC_CLR_SLATE_PALE RGB(0xB6, 0xBC, 0xC6)

// Glyphs, drawn in the custom-draw pass. Chosen for coverage in Segoe
// UI itself rather than looks: the "proper" transport characters at
// U+23F8..U+23FA are not in it and fall back to another font at a
// visibly different weight.
#define REC_GLYPH_ARM    L"\x25C9"   // fisheye - record-enable
#define REC_GLYPH_REC    L"\x25CF"   // black circle
// (Pause has no glyph: it is drawn as two filled bars — see
// RecCustomDrawGlyph. U+2016 was tried and reads far too thin next to
// the solid disc and square.)
// (Stop has no glyph either: it is a filled square sized to the record
// disc's measured diameter. U+25A0's ink is whatever the typeface
// decides, which cannot be tied to the disc.)

// Ink height of a glyph in the CURRENTLY SELECTED font, in pixels.
// GetTextExtentPoint32 is the obvious call and the wrong one: it
// reports the character CELL, which is the same for every glyph in the
// font, so it cannot tell a big circle from a small one. GGO_METRICS
// reports the black box - the ink itself.
static int RecGlyphInk(HDC hdc, wchar_t ch) {
    static const MAT2 kIdentity = { {0,1},{0,0},{0,0},{0,1} };
    GLYPHMETRICS gm;
    memset(&gm, 0, sizeof(gm));
    if (GetGlyphOutlineW(hdc, ch, GGO_METRICS, &gm, 0, NULL, &kIdentity)
            == GDI_ERROR) {
        return 0;
    }
    return (int)gm.gmBlackBoxY;
}

// REC_ICON_INK_PCT is defined above the Router page, which also
// draws glyph buttons and must match these.

// Record disc, as a percentage of the arm ring's achieved ink height.
// Under 100 on purpose — see the note at the call site. Rounded to
// nearest where it is applied, not truncated: the ink is only ~12 px,
// so truncation swallows a step and makes several nearby percentages
// produce the identical size.
#define REC_DOT_PCT       88

// A font in which `ch` has an ink height of about `want_px`. Cached per
// (glyph, size) because custom draw runs on every repaint, hover
// included. Two measuring passes: font heights quantise, so the first
// scale lands close and the second corrects the rounding.
// `face` NULL keeps the base font's own face; anything else swaps it,
// which is how the preset buttons borrow this routine for an ICON FONT
// while the transport keeps using Segoe UI. It is part of the CACHE KEY
// - two faces asking for the same glyph at the same size are different
// fonts, and handing one back for the other would draw the wrong
// picture. Compared by POINTER, which is exact here because every
// caller passes a string literal.
HFONT RecFontForInk(HDC hdc, HFONT base, wchar_t ch, int want_px,
                           const wchar_t* face) {
    static struct { wchar_t ch; int px; const wchar_t* face; HFONT f; }
        cache[8];
    if (!base || want_px < 4) return NULL;

    for (int i = 0; i < 8; i++) {
        if (cache[i].f && cache[i].ch == ch && cache[i].px == want_px &&
            cache[i].face == face) {
            return cache[i].f;
        }
    }

    LOGFONTW lf;
    if (!GetObjectW(base, sizeof(lf), &lf)) return NULL;
    if (face) wcsncpy_s(lf.lfFaceName, LF_FACESIZE, face, _TRUNCATE);

    // Search for the height whose ink is CLOSEST to the target, rather
    // than stopping after a fixed couple of passes. Font heights
    // quantise, so a scale-and-go lands within a pixel or two — and at
    // a 12-pixel icon one pixel is nearly 10%, which is exactly the
    // difference between two circles looking equal and looking wrong.
    // Keeping the best match makes glyphs asking for the same target
    // come out the same size as each other.
    HFONT built = NULL;
    int   best  = 1 << 30;
    LONG  h     = lf.lfHeight ? lf.lfHeight : -12;
    LONG  tried[8];
    int   n_tried = 0;

    for (int pass = 0; pass < 8; pass++) {
        // Don't re-measure a height already tried; the scale step can
        // oscillate between two neighbours once it is close.
        int seen = 0;
        for (int i = 0; i < n_tried; i++) if (tried[i] == h) { seen = 1; break; }
        if (seen) break;
        tried[n_tried++] = h;

        LOGFONTW t = lf;
        t.lfHeight = h;
        HFONT f = CreateFontIndirectW(&t);
        if (!f) break;
        HGDIOBJ ob  = SelectObject(hdc, f);
        const int ink = RecGlyphInk(hdc, ch);
        SelectObject(hdc, ob);
        if (ink <= 0) { DeleteObject(f); break; }

        const int err = ink > want_px ? ink - want_px : want_px - ink;
        if (err < best) {
            if (built) DeleteObject(built);
            built = f;
            best  = err;
        } else {
            DeleteObject(f);
        }
        if (err == 0) break;

        // lfHeight is negative (character height), so scale magnitude
        // and keep the sign. Nudge by a whole pixel when the scale
        // rounds back to where it already is.
        double k = (double)want_px / (double)ink;
        LONG next = (LONG)((double)h * k + (h < 0 ? -0.5 : 0.5));
        if (next == h) next = h + (ink < want_px ? (h < 0 ? -1 : 1)
                                                 : (h < 0 ?  1 : -1));
        h = next ? next : -12;
    }
    if (!built) return NULL;

    // Replace the oldest slot. Eight entries covers the five live
    // combinations (each button, plus the arm ring measured as the
    // record disc's reference) with room to spare, so this only churns
    // if the DPI changes.
    static int next;
    if (cache[next].f) DeleteObject(cache[next].f);
    cache[next].ch   = ch;
    cache[next].px   = want_px;
    cache[next].face = face;
    cache[next].f    = built;
    next = (next + 1) & 7;
    return built;
}

// Draw one glyph centred on its INK, not on its character cell.
// DrawText/DT_VCENTER centres the cell, and these symbols sit at very
// different heights inside theirs - the pause bars ride high, the
// circles sit near the baseline - so cell-centring leaves them visibly
// off. Positioning from the black box puts each symbol's actual mass in
// the middle of the button.
void RecDrawGlyphCentred(HDC hdc, const RECT* rc, wchar_t ch,
                                COLORREF colour) {
    static const MAT2 kIdentity = { {0,1},{0,0},{0,0},{0,1} };
    GLYPHMETRICS gm;
    memset(&gm, 0, sizeof(gm));
    if (GetGlyphOutlineW(hdc, ch, GGO_METRICS, &gm, 0, NULL, &kIdentity)
            == GDI_ERROR) {
        return;
    }

    const int bw = rc->right - rc->left;
    const int bh = rc->bottom - rc->top;
    // Where the ink should land. Round to nearest rather than letting
    // integer division truncate: truncation biases every glyph half a
    // pixel up and left, which is visible on a 12-pixel icon and is
    // exactly the kind of thing that makes a row of buttons look
    // subtly unaligned even though each one is "centred".
    const int ink_x = rc->left + (bw - (int)gm.gmBlackBoxX + 1) / 2;
    const int ink_y = rc->top  + (bh - (int)gm.gmBlackBoxY + 1) / 2;
    // ...converted to a pen position. gmptGlyphOrigin is the ink's
    // offset from the pen, measured from the BASELINE upwards.
    const int pen_x = ink_x - gm.gmptGlyphOrigin.x;
    const int pen_y = ink_y + gm.gmptGlyphOrigin.y;

    const UINT oal = SetTextAlign(hdc, TA_LEFT | TA_BASELINE | TA_NOUPDATECP);
    const int  obk = SetBkMode(hdc, TRANSPARENT);
    const COLORREF oc = SetTextColor(hdc, colour);
    ExtTextOutW(hdc, pen_x, pen_y, 0, NULL, &ch, 1, NULL);
    SetTextColor(hdc, oc);
    SetBkMode(hdc, obk);
    SetTextAlign(hdc, oal);
}

// The record disc's ACTUAL diameter in pixels — the reference every
// other symbol is sized against, so "same size" means the same measured
// number rather than four independent approximations of one intent.
//
// Derived, not assumed: the arm ring is built at `want` and measured,
// the disc target is a percentage of what the ring actually achieved
// (see REC_DOT_PCT), then the disc is built at that and measured in
// turn. Every step quantises, so only the final measurement is the
// truth.
static int RecDiscInk(HDC hdc, HFONT base, int want) {
    int target = want;

    HFONT af = RecFontForInk(hdc, base, REC_GLYPH_ARM[0], want, NULL);
    if (af) {
        HGDIOBJ ob = SelectObject(hdc, af);
        const int ink = RecGlyphInk(hdc, REC_GLYPH_ARM[0]);
        SelectObject(hdc, ob);
        if (ink > 0) target = ink;
    }
    target = (target * REC_DOT_PCT + 50) / 100;   // round, don't truncate
    if (target < 4) target = 4;

    HFONT rf = RecFontForInk(hdc, base, REC_GLYPH_REC[0], target, NULL);
    if (rf) {
        HGDIOBJ ob = SelectObject(hdc, rf);
        const int ink = RecGlyphInk(hdc, REC_GLYPH_REC[0]);
        SelectObject(hdc, ob);
        if (ink > 0) return ink;
    }
    return target;
}

// Paint the glyph over the button Windows has already drawn. Colour is
// the only thing we take over, so the chrome stays exactly the system
// button - hover, focus ring, pressed state and theme all intact.
static void RecCustomDrawGlyph(NMCUSTOMDRAW* nm, int id, int state) {
    const int recording = (state == EMUSBK_HUB_REC_RECORDING);
    const int paused    = (state == EMUSBK_HUB_REC_PAUSED);
    const int armed     = (state != EMUSBK_HUB_REC_IDLE);
    const int disabled  = (nm->uItemState & CDIS_DISABLED) != 0;

    const wchar_t* glyph;
    COLORREF c;
    switch (id) {
    case IDC_MIXREC_ARM:
        // Arm is never disabled, so it only has two tiers.
        glyph = REC_GLYPH_ARM;
        c = armed ? REC_CLR_BLUE : REC_CLR_BLUE_MID;
        break;
    case IDC_MIXREC_REC:
        // FULL red only while audio is really reaching the disk; pause
        // drops it a tier. Mid-take that is the one thing worth being
        // certain of at a glance.
        glyph = REC_GLYPH_REC;
        c = disabled  ? REC_CLR_RED_PALE
          : recording ? REC_CLR_RED
                      : REC_CLR_RED_MID;
        break;
    case IDC_MIXREC_PAUSE:
        glyph = NULL;                    // drawn as bars, see below
        c = disabled ? REC_CLR_AMBER_PALE
          : paused   ? REC_CLR_AMBER
                     : REC_CLR_AMBER_MID;
        break;
    case IDC_MIXREC_STOP:
        glyph = NULL;                    // drawn as a square, see below
        c = disabled ? REC_CLR_SLATE_PALE : REC_CLR_SLATE;
        break;
    default:
        return;
    }

    // Size every symbol to the same INK height, so they match each
    // other regardless of how big the font draws each character.
    const int bh = nm->rc.bottom - nm->rc.top;
    int want = (bh * REC_ICON_INK_PCT) / 100;
    if (want < 4) want = 4;

    HFONT base = (HFONT)SendMessageW(nm->hdr.hwndFrom, WM_GETFONT, 0, 0);

    // Pause and stop are drawn, not typed, and both are squared to the
    // record disc's ACTUAL diameter — width and height alike.
    //
    // Glyphs were the first attempt for both and are the wrong tool:
    // U+2016 is a thin DOUBLE VERTICAL LINE that looks spindly beside a
    // solid disc, the proper U+23F8 PAUSE is not in Segoe UI and falls
    // back at another weight, and U+25A0's ink is whatever the typeface
    // decides — none of which can be tied to the disc. Filling
    // rectangles can, exactly.
    if (!glyph) {
        const int side = RecDiscInk(nm->hdc, base, want);
        const int y    = nm->rc.top + (bh - side + 1) / 2;
        const int bw   = nm->rc.right - nm->rc.left;
        HBRUSH br = CreateSolidBrush(c);
        if (br) {
            if (id == IDC_MIXREC_STOP) {
                const int x = nm->rc.left + (bw - side + 1) / 2;
                RECT s = { x, y, x + side, y + side };
                FillRect(nm->hdc, &s, br);
            } else {
                // Two bars whose combined width is exactly `side`, so
                // the pause icon occupies the same box as the square
                // and the disc.
                const int gap  = (side * 26 + 50) / 100;
                const int bwid = (side - gap) / 2;
                const int w    = bwid * 2 + gap;
                const int x    = nm->rc.left + (bw - w + 1) / 2;
                RECT a = { x,              y, x + bwid, y + side };
                RECT b = { x + bwid + gap, y, x + w,    y + side };
                FillRect(nm->hdc, &a, br);
                FillRect(nm->hdc, &b, br);
            }
            DeleteObject(br);
        }
        return;
    }

    // The disc is sized from what the arm ring ACHIEVED, minus a few
    // per cent: a SOLID disc reads heavier than a ring of the same
    // diameter, so matching them exactly makes the record dot look the
    // larger of the two. RecDiscInk does that derivation.
    if (id == IDC_MIXREC_REC) want = RecDiscInk(nm->hdc, base, want);

    HFONT f = RecFontForInk(nm->hdc, base, glyph[0], want, NULL);
    if (!f) f = base;

    HGDIOBJ of = f ? SelectObject(nm->hdc, f) : NULL;
    RecDrawGlyphCentred(nm->hdc, &nm->rc, glyph[0], c);
    if (of) SelectObject(nm->hdc, of);
}

// The page dialogs are children of the main window, which owns the
// PanelState in its GWLP_USERDATA - same lookup the other pages use.
PanelState* RecPanelState(HWND hPage) {
    HWND parent = GetParent(hPage);
    if (!parent) return NULL;
    return (PanelState*)GetWindowLongPtrW(parent, GWLP_USERDATA);
}

// Enable states follow one rule: you can only press what makes sense in
// the state the recorder is actually in, read back from the hub rather
// than tracked here. The hub owns the truth; a local copy would drift
// the moment a take ended for any reason we did not initiate.
void RecUiRefresh(PanelState* st) {
    if (!st || !st->hwnd_page_mixer) return;
    HWND hDlg = st->hwnd_page_mixer;
    // The rate ceiling moves when a route is ticked or a device's
    // channel mode changes - neither of which happens on this page, so
    // it cannot be refreshed from its own input. The filler is cheap
    // and returns immediately when the list is already right.
    MixerRateFillCombo(hDlg);
    HWND arm   = GetDlgItem(hDlg, IDC_MIXREC_ARM);
    HWND rec   = GetDlgItem(hDlg, IDC_MIXREC_REC);
    HWND pause = GetDlgItem(hDlg, IDC_MIXREC_PAUSE);
    HWND stop  = GetDlgItem(hDlg, IDC_MIXREC_STOP);
    if (!arm || !rec || !pause || !stop) return;

    EmusbkHubRecStatus rs;
    memset(&rs, 0, sizeof(rs));
    rs.struct_size = sizeof(rs);
    // No recorder to show: the hub service is not running (or not
    // answering), since the recorder lives in it. Everything off, rather
    // than buttons left in whatever state they last had.
    if (!st->m.hub_api.rec_status || st->m.hub_api.rec_status(&rs) != 0) {
        EnableWindow(arm, FALSE);
        EnableWindow(rec, FALSE);
        EnableWindow(pause, FALSE);
        EnableWindow(stop, FALSE);
        // Blank the clock as well, or it freezes at whatever it last read
        // and keeps asserting a recording length nobody is tracking.
        SetDlgItemTextW(GetParent(arm), IDC_MIXREC_TIME, L"--.--.--");
        return;
    }

    const int armed     = (rs.state != EMUSBK_HUB_REC_IDLE);
    const int recording = (rs.state == EMUSBK_HUB_REC_RECORDING);
    const int paused    = (rs.state == EMUSBK_HUB_REC_PAUSED);

    EnableWindow(arm,   TRUE);
    EnableWindow(rec,   armed && !recording && !paused);
    EnableWindow(pause, recording || paused);
    EnableWindow(stop,  recording || paused);

    // Latched look is the native pushed state of the two push-like
    // checkboxes; the glyph colour follows in the custom-draw pass.
    SendMessageW(arm,   BM_SETCHECK,
                 (WPARAM)(armed  ? BST_CHECKED : BST_UNCHECKED), 0);
    SendMessageW(pause, BM_SETCHECK,
                 (WPARAM)(paused ? BST_CHECKED : BST_UNCHECKED), 0);

    // Elapsed RECORDED time.
    //
    // Measured as elapsed TIME, not frames written. Frames looked more
    // exact, but a take with no signal writes a header-only file, so the
    // clock sat at 00.00.00 through a recording that was plainly running.
    //
    // Accumulated only while RECORDING, so PAUSE holds the value. It is
    // NOT reset by stop — a finished take should still say how long it
    // was — only by starting a new take or unarming.
    {
        const unsigned long long now = GetTickCount64();
        if (rs.state == EMUSBK_HUB_REC_IDLE) {
            st->rec_ms_accum = 0;                    // unarmed
        } else if (rs.state == EMUSBK_HUB_REC_RECORDING) {
            if (st->rec_prev_state == EMUSBK_HUB_REC_RECORDING) {
                st->rec_ms_accum += now - st->rec_last_tick;
            } else if (st->rec_prev_state != EMUSBK_HUB_REC_PAUSED) {
                st->rec_ms_accum = 0;                // a NEW take
            }
            // Resuming from PAUSED keeps the total and adds nothing for
            // the paused span, since prev was neither RECORDING nor a
            // fresh start.
        }
        st->rec_last_tick  = now;
        st->rec_prev_state = rs.state;

        wchar_t t[16];
        if (!armed) {
            wcscpy_s(t, _countof(t), L"--.--.--");
        } else {
            const unsigned long long secs = st->rec_ms_accum / 1000ull;
            wchar_t buf[16];
            swprintf(buf, _countof(buf), L"%02llu.%02llu.%02llu",
                     secs / 3600ull, (secs / 60ull) % 60ull, secs % 60ull);
            wcsncpy_s(t, _countof(t), buf, _TRUNCATE);
        }
        wchar_t cur[16] = L"";
        GetDlgItemTextW(GetParent(arm), IDC_MIXREC_TIME, cur, (int)_countof(cur));
        // Skip-if-same: this runs on the refresh tick and SetDlgItemText
        // repaints unconditionally, which flickers a static control.
        if (wcscmp(cur, t) != 0) {
            SetDlgItemTextW(GetParent(arm), IDC_MIXREC_TIME, t);
        }
    }

    // Repaint only on a real change. This runs on the panel's refresh
    // tick, and invalidating four buttons several times a second would
    // flicker for no reason.
    if (st->rec_state_cached != rs.state) {
        st->rec_state_cached = rs.state;
        InvalidateRect(arm,   NULL, TRUE);
        InvalidateRect(rec,   NULL, TRUE);
        InvalidateRect(pause, NULL, TRUE);
        InvalidateRect(stop,  NULL, TRUE);
    }
}

// Arm: pick a file. The FORMAT is the save dialog's file-type, which is
// where a Windows user expects to choose it and saves inventing another
// control on an already busy row.
static void RecUiArmToggle(HWND hDlg, PanelState* st) {
    if (!st || !st->m.hub_api.rec_arm) return;

    EmusbkHubRecStatus rs;
    memset(&rs, 0, sizeof(rs));
    rs.struct_size = sizeof(rs);
    if (st->m.hub_api.rec_status && st->m.hub_api.rec_status(&rs) == 0 &&
        rs.state != EMUSBK_HUB_REC_IDLE) {
        st->m.hub_api.rec_unarm();                   // second press: forget it
        RecUiRefresh(st);
        return;
    }

    wchar_t path[MAX_PATH];
    wcscpy_s(path, _countof(path), L"mix.wav");

    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hDlg;
    ofn.lpstrFilter = L"24-bit WAV\0*.wav\0"
                      L"32-bit float WAV\0*.wav\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFile    = path;
    ofn.nMaxFile     = _countof(path);
    ofn.lpstrTitle   = L"Record the mix to\x2026";
    ofn.lpstrDefExt  = L"wav";
    // No OFN_OVERWRITEPROMPT: this name is a BASE, not the file that
    // gets written. Takes are numbered from it (mix0.wav, mix1.wav) and
    // existing ones are skipped, so there is nothing to overwrite and
    // the prompt would be asking about a file we will not touch.
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;

    if (!GetSaveFileNameW(&ofn)) return;       // cancelled

    const int fmt = (ofn.nFilterIndex == 2) ? EMUSBK_HUB_REC_FLOAT32
                                            : EMUSBK_HUB_REC_PCM24;
    const int r = st->m.hub_api.rec_arm(path, fmt);
    if (r == EMUSBK_HUBD_RESULT_NO_SERVICE) {
        MessageBoxW(hDlg, L"The hub service is not running, so there is no "
                          L"recorder to arm.\n\nStart it on the Status tab.",
                    L"E-mu USB Audio", MB_OK | MB_ICONINFORMATION);
    } else if (r != 0) {
        MessageBoxW(hDlg, L"Could not use that location for recording.",
                    L"E-mu USB Audio", MB_OK | MB_ICONWARNING);
    }
    RecUiRefresh(st);
}

static void RecUiRecord(HWND hDlg, PanelState* st) {
    if (!st || !st->m.hub_api.rec_start) return;
    const int r = st->m.hub_api.rec_start();
    if (r == EMUSBK_HUBD_RESULT_NO_SERVICE) {
        MessageBoxW(hDlg, L"The hub service is not running, so there is "
                          L"nothing to record.\n\nStart it on the Status tab.",
                    L"E-mu USB Audio", MB_OK | MB_ICONINFORMATION);
    } else if (r == -2) {
        MessageBoxW(hDlg,
            L"The mixer bus is not running, so there is nothing to "
            L"record yet.\n\nStart playback into a Mixer in source "
            L"first, then press record.",
            L"E-mu USB Audio", MB_OK | MB_ICONINFORMATION);
    } else if (r == -3) {
        MessageBoxW(hDlg, L"The recording file could not be created.",
                    L"E-mu USB Audio", MB_OK | MB_ICONWARNING);
    }
    RecUiRefresh(st);
}

INT_PTR CALLBACK PageMixerProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)lp;
        if (nh && nh->code == NM_CUSTOMDRAW &&
            (nh->idFrom == IDC_MIXREC_ARM   || nh->idFrom == IDC_MIXREC_REC ||
             nh->idFrom == IDC_MIXREC_PAUSE || nh->idFrom == IDC_MIXREC_STOP)) {
            NMCUSTOMDRAW* nm = (NMCUSTOMDRAW*)lp;
            if (nm->dwDrawStage == CDDS_PREPAINT) {
                // Let the theme draw the entire button, then come back
                // and lay our coloured glyph over it.
                SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_NOTIFYPOSTPAINT);
                return TRUE;
            }
            if (nm->dwDrawStage == CDDS_POSTPAINT) {
                PanelState* dst = RecPanelState(hDlg);
                RecCustomDrawGlyph(nm, (int)nh->idFrom,
                                   dst ? dst->rec_state_cached
                                       : EMUSBK_HUB_REC_IDLE);
                SetWindowLongPtrW(hDlg, DWLP_MSGRESULT, CDRF_DODEFAULT);
                return TRUE;
            }
        }
        return FALSE;
    }
    case WM_INITDIALOG: {
        // Replace the IDC_MIXER_STRIPS placeholder with the custom
        // strips view, sized from the .rc so the template stays the
        // source of truth for layout (same pattern as the matrix).
        {
            HWND ph = GetDlgItem(hDlg, IDC_MIXER_STRIPS);
            if (ph) {
                RECT r;
                GetWindowRect(ph, &r);
                MapWindowPoints(NULL, hDlg, (POINT*)&r, 2);
                DestroyWindow(ph);
                HINSTANCE hInst =
                    (HINSTANCE)GetWindowLongPtrW(hDlg, GWLP_HINSTANCE);
                MixerStripsRegisterClass(hInst);
                MixerStripsCreate(hDlg, &r, hInst, IDC_MIXER_STRIPS);
                MixerStripsSetShownName(MixerPageShownName);
            }
        }

        HWND combo = GetDlgItem(hDlg, IDC_MIXER_RATE);
        DWORD saved = MixerRateGet();   // never 0 — falls back to default
        (void)combo; (void)saved;
        // Through the shared filler, so the ceiling applies from the
        // first paint rather than only after the first tick.
        MixerRateFillCombo(hDlg);
        // Materialise the value so the registry always shows what the
        // UI shows (and what the hub runs at) even on a fresh install.
        MixerRateSet(saved);
        // (Device hold - "Keep devices open" - is the Router tab's now.)
        {
            // Default OFF: a mixer that opens showing a subset of what
            // is actually on the bus, with no hint that it is doing so,
            // is a bad first impression. You turn this on when you have
            // enough members to want it.
            DWORD v = 0;
            if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"ShowMixOnly", &v)) {
                v = 0;
            }
            CheckDlgButton(hDlg, IDC_MIXER_SHOW_MIX,
                           v ? BST_CHECKED : BST_UNCHECKED);
            MixerStripsShowMixOnly(v ? 1 : 0);
        }
        // Buffer targets (moved here from the Status tab, 2026-10-20).
        // Populated from one table so the two lists cannot drift apart,
        // and each selects the stored value or falls back to the hub's own
        // default entry.
        {
            static const struct { int id; const wchar_t* val; } kC[2] = {
                { IDC_CUSHION_IN,  L"InCushionFrames"  },
                { IDC_CUSHION_OUT, L"OutCushionFrames" },
            };
            for (int k = 0; k < 2; k++) {
                const DWORD cur = CushionGet(kC[k].val);
                // "Auto" first, and it is not a cosmetic entry: it means
                // the hub sizes the cushion from the period the way it
                // always did, which is what every existing install has.
                SendDlgItemMessageW(hDlg, kC[k].id, CB_ADDSTRING, 0,
                                    (LPARAM)EmuLoc_W(L"Auto"));
                int sel = 0;
                for (int i = 0; i < (int)_countof(kCushionChoices); i++) {
                    wchar_t t[16];
                    swprintf(t, _countof(t), L"%d", kCushionChoices[i]);
                    SendDlgItemMessageW(hDlg, kC[k].id, CB_ADDSTRING, 0,
                                        (LPARAM)t);
                    if (cur == (DWORD)kCushionChoices[i]) sel = i + 1;
                }
                SendDlgItemMessageW(hDlg, kC[k].id, CB_SETCURSEL,
                                    (WPARAM)sel, 0);
            }
        }

        // The page's tooltips (the bus rate, the buffer targets, the
        // recorder). Device hold's moved to the Router tab with it.
        {
            HWND tip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
                                       WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                       CW_USEDEFAULT, CW_USEDEFAULT,
                                       CW_USEDEFAULT, CW_USEDEFAULT,
                                       hDlg, NULL,
                                       (HINSTANCE)GetWindowLongPtrW(hDlg, GWLP_HINSTANCE),
                                       NULL);
            // Bus-rate tooltip, on the SAME tooltip window. This used to
            // be a label beside the combo; as a label it had room for one
            // short sentence, and the short sentence that fitted was
            // wrong — it claimed sources are silenced when in fact they
            // are converted, and it is DESTINATIONS that go silent.
            // There is room to say both correctly here.
            static const wchar_t kRateTip[] =
                L"The rate the mixer bus runs at. You set it here, and "
                L"everything downstream follows it.\n\n"
                L"EXCEPT when a device the mix plays to is on EXTERNAL "
                L"clock: its S/PDIF source owns its rate, so the bus runs "
                L"at that rate instead \x2014 greyed here, the device named "
                L"on the Status tab. Your setting is kept and comes back "
                L"when the device returns to Internal. A second device on "
                L"External at another rate cannot be followed too and is "
                L"left unrouted.\n\n"
                L"MEMBERS (sources ticked into Mixer in) at a different "
                L"rate are CONVERTED into the bus, so mixing 44.1 and 48 "
                L"kHz sources together works.\n\n"
                L"A virtual DESTINATION is the one that must match: if "
                L"its host runs at another rate it receives silence "
                L"until it follows, deliberately, so a rate mismatch is "
                L"obviously wrong rather than subtly wrong.";

            // Attach to the combo AND its label — people hover the words
            // as readily as the control, and a tip that only answers on
            // one of the two reads as no tip at all.
            const int rate_ids[2] = { IDC_MIXER_RATE, IDC_MIXER_RATE_LABEL };
            for (int i = 0; tip && i < 2; i++) {
                HWND h = GetDlgItem(hDlg, rate_ids[i]);
                if (!h) continue;
                TTTOOLINFOW ti2;
                memset(&ti2, 0, sizeof(ti2));
                ti2.cbSize   = sizeof(ti2);
                ti2.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
                ti2.hwnd     = hDlg;
                ti2.uId      = (UINT_PTR)h;
                ti2.lpszText = (LPWSTR)kRateTip;
                SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti2);
            }
            if (tip) {
                SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, 380);
                SendMessageW(tip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 30000);
                PanelTipDelays(tip);
            }

            // The buffer targets trade a real cost (latency) for a real
            // fault (a dropout), and neither is guessable from a number of
            // frames - so each says what it buys, what it costs, and how to
            // tell from the Status tab that it needs changing. On the
            // combo AND its label, as everywhere.
            static const wchar_t kCushionTip[] =
                L"How much audio the mixer keeps in hand: INPUT for each "
                L"source it mixes, OUTPUT for each hardware device it plays "
                L"to. More is safer against dropouts and adds latency. Hover "
                L"input or output for the details; Auto suits nearly every "
                L"rig.";
            static const wchar_t kCushionInTip[] =
                L"How much audio the mixer keeps in hand from each SOURCE "
                L"before mixing it \x2014 the target shown in the Sources "
                L"Buffer / target column on the Status tab.\n\n"
                L"A source runs on its own clock, so its buffer is always "
                L"rising and falling. If it dips to empty the mixer has "
                L"nothing to mix for that instant and puts in silence: the "
                L"Dropouts count goes up and you hear a tick. Raising this "
                L"makes that dip harder to reach.\n\n"
                L"Added input latency, at 48 kHz:\n"
                L"    256 = 5 ms      512 = 11 ms\n"
                L"    768 = 16 ms    1024 = 21 ms\n"
                L"Halve those at 96 kHz, quarter at 192 kHz.\n\n"
                L"WHEN IT APPLIES: to every source that does not share a "
                L"clock with the mix. The one exception is a single "
                L"device playing AND recording at once \x2014 there both "
                L"directions run off one crystal, no buffer is needed, and "
                L"the Status tab says 'same device, no drift'. Add a second "
                L"device on either side and this setting is in force for "
                L"everything.\n\n"
                L"Auto = 768 frames (16 ms) at 48 kHz, and tracks the "
                L"rate so it stays 16 ms at any of them.\n\n"
                L"Raise it above Auto if Dropouts climbs on a source, or "
                L"if its Buffer figure gets close to zero.\n\n"
                L"Sources need MORE than sinks: a recording device delivers "
                L"audio in small bursts that do not line up with the "
                L"mixer's own timing, so its buffer swings much harder.";
            static const wchar_t kCushionOutTip[] =
                L"How much audio the mixer keeps in hand for each hardware "
                L"SINK \x2014 the target shown in the Sinks Buffer / target "
                L"column on the Status tab.\n\n"
                L"Each device runs on its own crystal, slightly fast or "
                L"slow against the mix. The mixer corrects for that "
                L"continuously (the Correction column), and this buffer is "
                L"the room it has to work in. If it empties, that device "
                L"drops out.\n\n"
                L"Added output latency, at 48 kHz:\n"
                L"    256 = 5 ms      512 = 11 ms\n"
                L"    768 = 16 ms    1024 = 21 ms\n"
                L"Halve those at 96 kHz, quarter at 192 kHz.\n\n"
                L"WHEN IT APPLIES: only when the mix goes to MORE THAN ONE "
                L"device. With a single device the mixer simply follows "
                L"that device's clock \x2014 the Status tab calls it the "
                L"master clock \x2014 so there is nothing to buffer and this "
                L"setting does nothing at all.\n\n"
                L"Auto = 512 frames (11 ms) at 48 kHz, and tracks the "
                L"rate so it stays 11 ms at any of them.\n\n"
                L"Raise it above Auto only if a sink shows Dropouts. A "
                L"sink is fed smoothly by the mixer itself and needs less "
                L"headroom than a source does.";

            static const struct { int id; const wchar_t* tip; } kRecTips[] = {
                { IDC_CUSHION_LABEL,     kCushionTip    },
                { IDC_CUSHION_IN,        kCushionInTip  },
                { IDC_CUSHION_IN_LABEL,  kCushionInTip  },
                { IDC_CUSHION_OUT,       kCushionOutTip },
                { IDC_CUSHION_OUT_LABEL, kCushionOutTip },
                { IDC_MIXER_SHOW_MIX,
                  L"List only the members assigned to the mix the "
                  L"master strip is showing.\r\n\r\n"
                  L"Switching the master's Mix button then switches "
                  L"the whole rack with it, so you work on one mix "
                  L"at a time instead of scrolling past every source "
                  L"on the bus.\r\n\r\n"
                  L"This changes the VIEW and nothing else. A hidden "
                  L"strip is still mixed into its own mix, still "
                  L"metered, and keeps its fader, balance and mute "
                  L"exactly where you left them." },
                { IDC_MIXREC_ARM,
                  L"Arm \x2014 choose the file to record the mix to, and "
                  L"the format (24-bit, or 32-bit float which keeps peaks "
                  L"above 0 dBFS recoverable).\r\n\r\n"
                  L"Press again to unarm and forget the file." },
                { IDC_MIXREC_REC,
                  L"Record \x2014 start a new take. Each take gets the "
                  L"next number: mix0.wav, mix1.wav, and so on. Existing "
                  L"files are never overwritten." },
                { IDC_MIXREC_PAUSE,
                  L"Pause \x2014 stop writing but keep the file open. "
                  L"Press again to carry on into the same take." },
                { IDC_MIXREC_STOP,
                  L"Stop \x2014 finish the take and close the file. The "
                  L"file stays armed, so the next record starts a new "
                  L"numbered take." },
            };
            for (int i = 0; tip && i < (int)_countof(kRecTips); i++) {
                HWND h = GetDlgItem(hDlg, kRecTips[i].id);
                if (!h) continue;
                TTTOOLINFOW t3;
                memset(&t3, 0, sizeof(t3));
                t3.cbSize   = sizeof(t3);
                t3.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
                t3.hwnd     = hDlg;
                t3.uId      = (UINT_PTR)h;
                t3.lpszText = (LPWSTR)kRecTips[i].tip;
                SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&t3);
            }

            // Vertically centre the settings row on the combo.
            //
            // The .rc cannot do this. For a CBS_DROPDOWNLIST the cy in
            // the template is the height of the DROPPED LIST, not of the
            // closed control — the system picks the closed height from
            // the font — so a hard-coded y for the neighbours is only
            // right for one font at one DPI, and drifts on any other.
            // Measure the combo and align to it instead.
            {
                HWND cbo = GetDlgItem(hDlg, IDC_MIXER_RATE);
                if (cbo) {
                    RECT rc;
                    GetWindowRect(cbo, &rc);
                    MapWindowPoints(NULL, hDlg, (POINT*)&rc, 2);
                    const int mid = (rc.top + rc.bottom) / 2;

                    const int ids[] = { IDC_MIXER_RATE_LABEL,
                                        IDC_CUSHION_LABEL,
                                        IDC_CUSHION_IN_LABEL,
                                        IDC_CUSHION_OUT_LABEL,
                                        IDC_MIXER_SHOW_MIX };
                    for (int i = 0; i < (int)_countof(ids); i++) {
                        HWND h = GetDlgItem(hDlg, ids[i]);
                        if (!h) continue;
                        RECT r;
                        GetWindowRect(h, &r);
                        MapWindowPoints(NULL, hDlg, (POINT*)&r, 2);
                        if (ids[i] == IDC_MIXER_RATE_LABEL ||
                            ids[i] == IDC_CUSHION_LABEL ||
                            ids[i] == IDC_CUSHION_IN_LABEL ||
                            ids[i] == IDC_CUSHION_OUT_LABEL) {
                            // A static draws its text at the TOP of its
                            // box, so centring the box left the words a
                            // pixel or two high. Give it the combo's exact
                            // height and let SS_CENTERIMAGE (.rc) centre
                            // the text inside it.
                            SetWindowPos(h, NULL, r.left, rc.top,
                                         r.right - r.left, rc.bottom - rc.top,
                                         SWP_NOZORDER | SWP_NOACTIVATE);
                            continue;
                        }
                        const int hh = r.bottom - r.top;
                        SetWindowPos(h, NULL, r.left, mid - hh / 2, 0, 0,
                                     SWP_NOSIZE | SWP_NOZORDER |
                                     SWP_NOACTIVATE);
                    }
                }
            }

            RecUiRefresh(RecPanelState(hDlg));
        }
        return TRUE;
    }

    case WM_COMMAND:
        if (HIWORD(wp) == BN_CLICKED) {
            PanelState* pst = RecPanelState(hDlg);
            switch (LOWORD(wp)) {
            case IDC_MIXREC_ARM:
                RecUiArmToggle(hDlg, pst);
                return TRUE;
            case IDC_MIXREC_REC:
                RecUiRecord(hDlg, pst);
                return TRUE;
            case IDC_MIXREC_PAUSE:
                if (pst && pst->m.hub_api.rec_status && pst->m.hub_api.rec_pause) {
                    EmusbkHubRecStatus rs;
                    memset(&rs, 0, sizeof(rs));
                    rs.struct_size = sizeof(rs);
                    if (pst->m.hub_api.rec_status(&rs) == 0) {
                        pst->m.hub_api.rec_pause(
                            rs.state == EMUSBK_HUB_REC_PAUSED ? 0 : 1);
                    }
                    RecUiRefresh(pst);
                }
                return TRUE;
            case IDC_MIXREC_STOP:
                if (pst && pst->m.hub_api.rec_stop) {
                    pst->m.hub_api.rec_stop();
                    RecUiRefresh(pst);
                }
                return TRUE;
            default:
                break;
            }
        }
        // Buffer targets. Committed selection only: browsing an open list
        // fires CBN_SELCHANGE as the highlight moves, and acting on that
        // would retarget the servo for every item the cursor passes over.
        if (HIWORD(wp) == CBN_SELCHANGE &&
            (LOWORD(wp) == IDC_CUSHION_IN || LOWORD(wp) == IDC_CUSHION_OUT)) {
            const int id = (int)LOWORD(wp);
            const int sel = (int)SendDlgItemMessageW(hDlg, id,
                                                     CB_GETCURSEL, 0, 0);
            if (sel >= 0) {
                // Index 0 is Auto, so a stored 0 means "hub decides".
                const DWORD f = (sel == 0) ? 0
                                           : (DWORD)kCushionChoices[sel - 1];
                MixerWriteDword(id == IDC_CUSHION_IN ? L"InCushionFrames"
                                                     : L"OutCushionFrames", f);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_MIXER_RATE && HIWORD(wp) == CBN_SELCHANGE) {
            int sel = (int)SendDlgItemMessageW(hDlg, IDC_MIXER_RATE,
                                               CB_GETCURSEL, 0, 0);
            // The combo holds FEWER entries than kMixerRates when a
            // 4-channel sink caps the bus, and its indices line up with
            // the head of that table - so the bound is the combo's
            // count, not the table's length.
            const int n_cbo = (int)SendDlgItemMessageW(hDlg, IDC_MIXER_RATE,
                                                      CB_GETCOUNT, 0, 0);
            if (sel >= 0 && sel < n_cbo &&
                sel < EMU_MIXER_RATE_COUNT) {
                MixerRateSet((DWORD)kMixerRates[sel]);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_MIXER_SHOW_MIX && HIWORD(wp) == BN_CLICKED) {
            const int on =
                IsDlgButtonChecked(hDlg, IDC_MIXER_SHOW_MIX) == BST_CHECKED;
            MixerWriteDword(L"ShowMixOnly", on ? 1u : 0u);
            MixerStripsShowMixOnly(on);
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}
