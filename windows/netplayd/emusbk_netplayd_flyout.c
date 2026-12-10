// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_flyout.c — the panel a left click on the Netplay's tray
// icon opens (owner, 2026-12-06), above the icon as Windows' own volume
// panel is. It closes when it loses the focus (a click elsewhere, Esc).
// The right click keeps the menu.
//
// At the top, what the Netplay is doing. Below, one row per direction,
// PLAY (what this computer plays) and REC (what it records and sends) -
// named for what this end does, not "Out"/"In", which read as the far
// side's (owner, 2026-12-06): its name, the stream's rate and bit depth,
// the device's rate and mode, the device's name, and under that text its
// MIXER STRIP lying HORIZONTAL (owner, 2026-12-06: "make it similar to
// the mixer", then "horizontal, but maintain the shape" - upright strips
// made the panel tall and awkward). Each is the mixer master's strip,
// drawn and handled as the panel's Mixer tab does
// (windows/panel/emusbk_panel_mixer.c), turned on its side: the stereo
// meter (L over R) filling to the right with its clip band at the loud
// end, the fader under it, then the peak and gain figures, the balance
// knob, M and D side by side with Mono under them.
//   - The fader: the shared law (model/emusbk_mixer_view.h), -inf..+6 dB;
//     a press drags, the wheel trims 0.5 dB (Ctrl 0.1), a double-click
//     resets to 0 dB. Unity and the bottom snap.
//   - The knob: a vertical drag from where it was, the wheel steps 5
//     (Ctrl 1), a double-click centres it.
//   - M mutes; D is the master's dim - it MOVES the fader to -20 dB and
//     back, and moving the fader by hand cancels it; Mono folds, and a
//     right click on it chooses Fold, Left or Right.
//   - The clip band lights when the int32 clamp was needed; a click clears
//     it.
// Every change reaches the audio at once (NpStripSet) and is saved when
// the gesture ends (NpCfgSetStrip). At 0 dB, centre and nothing pressed
// the samples pass bit for bit.
//
// The meters read the strips' peaks (NpPeaksTake) at the mixer's tick,
// with its ballistics (EmuMeterStep), measured only while the panel is
// open (NpMetersEnable): closed, nothing meters.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "emusbk_netplayd_app.h"
#include "emusbk_netplayd_res.h"
#include "../../model/emusbk_mixer_view.h"

#define FLY_TIMER       1
#define FLY_TICK_MS     EMU_METER_TIMER_MS  // the rate the shared ballistics assume
#define FLY_W           360                 // the client's width, in 96-dpi units
#define FLY_PAD         14                  // the left and right margins
#define REOPEN_GUARD_MS 400u                // the click on the icon that closed it does not reopen it
#define CLIP_HOLD_TICKS (EMU_CLIP_HOLD_MS / EMU_METER_TIMER_MS)

// Windows 11's rounded corners (DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_ROUND);
// earlier Windows refuses the attribute, and the corners stay square.
#define FLY_DWMWA_CORNER 33
#define FLY_DWMWCP_ROUND 2

// ---- the strip's geometry: the mixer's constants (emusbk_panel_mixer.c) ----
// Thicknesses are the mixer's widths, lengths its heights: the strip is
// the same, on its side.
#define METER_W          14     // the meter's thickness (L over R)
#define FADER_W          22     // the fader's thickness
#define METER_FADER_GAP  2
#define FIG_W            42     // the peak and gain figures' column
#define FIG_GAP          4
#define CLIP_H           7      // the clip band's length, at the meter's loud end
#define CLIP_GAP         1
#define CLIP_HIT_PAD     3
#define PAN_H            24
#define PAN_COL_W        30     // the knob with its readout under it
#define PAN_KNOB_TRAVEL  120
#define PANTXT_H         13
#define PAN_GAP          8
#define BTN_SIZE         14
#define BTN_GAP          4
#define MONO_H           16
#define WHEEL_STEP_CDB      50
#define WHEEL_STEP_FINE_CDB 10
#define WHEEL_PAN_STEP      5
#define WHEEL_PAN_STEP_FINE 1

#define CLR_TEXT   RGB(0x20, 0x20, 0x20)
#define CLR_KNOB   RGB(0x8A, 0x8A, 0x8A)
#define CLR_ACTIVE RGB(0x2A, 0x7A, 0xD9)
#define CLR_MUTE   RGB(0xC4, 0x2B, 0x1C)
#define CLR_TRACK  RGB(0xD0, 0xD0, 0xD0)

// The mixer's minor scale marks, shared by the meter and the fader.
static const double kMarksDb[] = { -6.0, -12.0, -18.0, -24.0, -30.0 };
#define MARKS_N ((int)(sizeof(kMarksDb) / sizeof(kMarksDb[0])))

enum { Z_NONE, Z_GAIN, Z_PAN, Z_MUTE, Z_DIM, Z_MONO, Z_CLIP };

// One strip's rects, relative to the left margin and its row's strip top.
typedef struct {
    RECT peaktxt, clip, meter, fader, gaintxt, pan, pantxt, mute, dim, mono;
    int  height;
} StripGeom;

static HWND          g_fly;
static HINSTANCE     g_inst;
static HICON         g_head_icon;
static HFONT         g_font, g_bold, g_small;
static int           g_dpi = 96;
static ULONGLONG     g_closed_at;
static NpState       g_st;
static wchar_t       g_state_line[100];
static NpStripCfg    g_cfg[2];              // NP_STRIP_OUT, NP_STRIP_IN: what is shown and applied
static EmuMeterState g_m[2][2];             // [strip][channel]
static int           g_clip_hold[2][2];
static int           g_drag = Z_NONE, g_drag_strip;
static int           g_drag_y0;
static long          g_drag_v0;
static int           g_wheel_accum;
static StripGeom     g_g;

// Rows, in 96-dpi units (Layout): the title, the state line, then per
// direction its text (name and format; the device's name under) and its
// strip under that.
enum { Y_HEAD = 12, H_HEAD = 22, H_LINE = 18, H_NAME = 16, LABEL_W = 40, TXT_STRIP_GAP = 6,
       ROW_GAP = 16 };
static int g_y_state, g_y_sep, g_y_info[2], g_y_strip[2], g_y_rowsep, g_h;   // device pixels

static int S(int v) { return MulDiv(v, g_dpi, 96); }

// The strip, left to right: the meter over the fader (one travel), the
// clip band at the meter's loud end, the figures (peak on the meter's row,
// gain on the fader's), the knob with its readout under it, then M D with
// Mono under them. The travel takes what the rest leaves of the width.
static void StripLayout(StripGeom* g) {
    const int w = S(FLY_W) - 2 * S(FLY_PAD);
    const int mh = S(METER_W), fy = mh + S(METER_FADER_GAP), fh = S(FADER_W);
    const int bw = 2 * S(BTN_SIZE) + S(BTN_GAP);
    const int bx = w - bw;
    const int kx = bx - S(PAN_GAP) - S(PAN_COL_W);
    const int fx = kx - S(FIG_GAP) - S(FIG_W);
    const int cx = fx - S(FIG_GAP) - S(CLIP_H);
    const int travel = cx - S(CLIP_GAP);
    const int kcx = kx + S(PAN_COL_W) / 2;
    memset(g, 0, sizeof(*g));
    SetRect(&g->meter, 0, 0, travel, mh);
    SetRect(&g->fader, 0, fy, travel, fy + fh);
    SetRect(&g->clip, cx, 0, cx + S(CLIP_H), mh);
    SetRect(&g->peaktxt, fx, 0, fx + S(FIG_W), mh);
    SetRect(&g->gaintxt, fx, fy, fx + S(FIG_W), fy + fh);
    SetRect(&g->pan, kcx - S(PAN_H) / 2, 0, kcx + S(PAN_H) / 2, S(PAN_H));
    SetRect(&g->pantxt, kx, S(PAN_H), kx + S(PAN_COL_W), S(PAN_H) + S(PANTXT_H));
    SetRect(&g->mute, bx, S(2), bx + S(BTN_SIZE), S(2) + S(BTN_SIZE));
    SetRect(&g->dim, g->mute.right + S(BTN_GAP), g->mute.top, bx + bw, g->mute.bottom);
    SetRect(&g->mono, bx, g->mute.bottom + S(BTN_GAP), bx + bw, g->mute.bottom + S(BTN_GAP) + S(MONO_H));
    g->height = fy + fh;
    if (g->pantxt.bottom > g->height) g->height = g->pantxt.bottom;
    if (g->mono.bottom > g->height) g->height = g->mono.bottom;
}

static void Layout(void) {
    int y;
    StripLayout(&g_g);
    g_y_state = S(Y_HEAD + H_HEAD + 2);
    g_y_sep   = g_y_state + S(H_LINE + 8);
    y = g_y_sep + S(1 + 10);
    g_y_info[NP_STRIP_OUT]  = y;
    g_y_strip[NP_STRIP_OUT] = y + S(H_LINE + H_NAME + TXT_STRIP_GAP);
    y = g_y_strip[NP_STRIP_OUT] + g_g.height + S(ROW_GAP);
    g_y_rowsep = y - S(ROW_GAP) / 2;
    g_y_info[NP_STRIP_IN]  = y;
    g_y_strip[NP_STRIP_IN] = y + S(H_LINE + H_NAME + TXT_STRIP_GAP);
    g_h = g_y_strip[NP_STRIP_IN] + g_g.height + S(14);
}

static RECT At(const RECT* r, int which) {
    RECT o = *r;
    OffsetRect(&o, S(FLY_PAD), g_y_strip[which]);
    return o;
}

// ---- the text --------------------------------------------------------------

static void RateText(EmuNetU32 r, wchar_t* out, size_t cch) {
    if (r % 1000u == 0) {
        _snwprintf_s(out, cch, _TRUNCATE, L"%lu kHz", (unsigned long)(r / 1000u));
    } else if (r % 100u == 0) {
        _snwprintf_s(out, cch, _TRUNCATE, L"%lu.%lu kHz", (unsigned long)(r / 1000u),
                     (unsigned long)(r % 1000u / 100u));
    } else {
        _snwprintf_s(out, cch, _TRUNCATE, L"%.2f kHz", (double)r / 1000.0);
    }
}

// ---- drawing, as the mixer draws -------------------------------------------

static void Fill(HDC dc, const RECT* r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, r, b);
    DeleteObject(b);
}

static void FillXY(HDC dc, int l, int t, int r, int b, COLORREF c) {
    RECT rc;
    SetRect(&rc, l, t, r, b);
    Fill(dc, &rc, c);
}

// The balance knob (MixerDrawKnob): a grey body, blue while dragged, the
// centre detent tick at 12 o'clock, a white pointer over +-135 degrees.
static void DrawKnob(HDC dc, const RECT* r, long pan, int active) {
    const int cx = (r->left + r->right) / 2, cy = (r->top + r->bottom) / 2;
    int rad = (r->bottom - r->top) / 2 - S(1);
    const double ang = (double)pan / (double)EMUSBK_STRIP_PAN_MAX * (135.0 * 3.14159265358979323846 / 180.0);
    HBRUSH fb;
    HPEN pn, lp;
    HGDIOBJ ob, op;
    if (rad < S(4)) rad = S(4);
    fb = CreateSolidBrush(active ? CLR_ACTIVE : CLR_KNOB);
    pn = CreatePen(PS_SOLID, S(1), CLR_KNOB);
    ob = SelectObject(dc, fb);
    op = SelectObject(dc, pn);
    Ellipse(dc, cx - rad, cy - rad, cx + rad + 1, cy + rad + 1);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(fb);
    DeleteObject(pn);
    FillXY(dc, cx, r->top, cx + S(1), r->top + S(2), CLR_KNOB);
    lp = CreatePen(PS_SOLID, S(2), RGB(0xFF, 0xFF, 0xFF));
    op = SelectObject(dc, lp);
    MoveToEx(dc, cx, cy, NULL);
    LineTo(dc, cx + (int)(sin(ang) * (double)(rad - S(2))), cy - (int)(cos(ang) * (double)(rad - S(2))));
    SelectObject(dc, op);
    DeleteObject(lp);
}

// The fader (MixerDrawFader on its side): a groove, the scale ticks on the
// meter's side with unity among them, the cap and its light line.
static void DrawFader(HDC dc, const RECT* r, long cdb, int active) {
    const int cy = (r->top + r->bottom) / 2, tl = r->right - r->left;
    const int tw = (r->bottom - r->top) / 4;
    int i, x;
    FillXY(dc, r->left, cy - S(2), r->right, cy + S(2), CLR_TRACK);
    for (i = 0; i <= MARKS_N; i++) {
        const double db = i < MARKS_N ? kMarksDb[i] : 0.0;
        const int tx = r->left + (int)(tl * EmuFaderPosFromDb((long)(db * 100.0)) + 0.5);
        FillXY(dc, tx, r->top + S(4), tx + S(1), r->top + S(7), RGB(0x9A, 0x9A, 0x9A));
    }
    x = r->left + (int)((double)tl * EmuFaderPosFromDb(cdb) + 0.5);
    FillXY(dc, x - S(12), cy - tw, x + S(12), cy + tw, active ? CLR_ACTIVE : CLR_KNOB);
    FillXY(dc, x, r->top, x + S(1), r->bottom, RGB(0xF0, 0xF0, 0xF0));
}

// A dB figure shifted left by its ".0", so the digits sit on one axis
// (MixerDrawDbText).
static void DrawDbText(HDC dc, const RECT* r, const wchar_t* txt) {
    RECT rr = *r;
    SIZE sz;
    if (GetTextExtentPoint32W(dc, L".0", 2, &sz)) OffsetRect(&rr, -sz.cx, 0);
    DrawTextW(dc, txt, -1, &rr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

// The peak over the meter (MixerDrawPeakText): the louder channel's held
// peak; a dash for nothing yet, "0.0" exactly at full scale, else signed.
static void DrawPeakText(HDC dc, const RECT* r, const EmuMeterState* m, int on) {
    const double db = m[0].hold_db > m[1].hold_db ? m[0].hold_db : m[1].hold_db;
    wchar_t t[16];
    if (!on || db <= EMU_METER_FLOOR_DB) wcsncpy_s(t, _countof(t), L"\x2014", _TRUNCATE);
    else if (db == 0.0)                  wcsncpy_s(t, _countof(t), L"0.0", _TRUNCATE);
    else                                 _snwprintf_s(t, _countof(t), _TRUNCATE, L"%+.1f", db);
    SetTextColor(dc, on ? RGB(0x44, 0x44, 0x44) : GetSysColor(COLOR_GRAYTEXT));
    DrawDbText(dc, r, t);
}

// The meter (MixerDrawMeter on its side): a dark well, two lanes - L over
// R - filling to the right, ONE across the thickness when the strip is in
// mono; the whole bar in the colour of its level (green, amber from
// -6 dBFS, red above 0), the held peak as a light mark, then the scale
// ticks at the edges and the blue 0 dB line, last so they read over a lit
// bar.
static void DrawMeter(HDC dc, const RECT* r, const EmuMeterState* m, int mono, int on) {
    const int len = r->right - r->left, halfh = (r->bottom - r->top) / 2;
    const int lanes = mono ? 1 : 2;
    int ch, i, zx;
    Fill(dc, r, RGB(0x1C, 0x1C, 0x1C));
    for (ch = 0; on && ch < lanes; ch++) {
        RECT lane = *r;
        const double db = mono ? (m[0].display_db > m[1].display_db ? m[0].display_db : m[1].display_db)
                               : m[ch].display_db;
        const double hold = mono ? (m[0].hold_db > m[1].hold_db ? m[0].hold_db : m[1].hold_db)
                                 : m[ch].hold_db;
        if (!mono) {
            lane.top    = r->top + ch * halfh + (ch ? S(1) : 0);
            lane.bottom = r->top + (ch + 1) * halfh;
        }
        if (db > EMU_METER_FLOOR_DB) {
            const COLORREF c = db > 0.0   ? RGB(0xD9, 0x3A, 0x2B)
                             : db >= -6.0 ? RGB(0xE0, 0xA1, 0x2B)
                                          : RGB(0x35, 0xB5, 0x5E);
            FillXY(dc, lane.left, lane.top, lane.left + (int)(len * EmuMeterFrac(db) + 0.5),
                   lane.bottom, c);
        }
        if (hold > EMU_METER_FLOOR_DB) {
            const int hx = lane.left + (int)(len * EmuMeterFrac(hold) + 0.5);
            FillXY(dc, hx - S(1), lane.top, hx + S(1), lane.bottom, RGB(0xEE, 0xEE, 0xEE));
        }
    }
    for (i = 0; i < MARKS_N; i++) {
        const int tx = r->left + (int)(len * EmuMeterFrac(kMarksDb[i]) + 0.5);
        FillXY(dc, tx, r->top, tx + S(1), r->top + S(3), RGB(0xFF, 0xFF, 0xFF));
        FillXY(dc, tx, r->bottom - S(3), tx + S(1), r->bottom, RGB(0xFF, 0xFF, 0xFF));
    }
    zx = r->left + (int)(len * EmuMeterFrac(0.0) + 0.5);
    FillXY(dc, zx, r->top, zx + S(1), r->bottom, RGB(0x62, 0xA8, 0xF0));
}

// A button (MixerDrawButton): the off body is the knob's grey, the lit one
// its colour; white letters either way.
static void DrawButton(HDC dc, const RECT* r, const wchar_t* label, int on, COLORREF on_color) {
    RECT box = *r;
    HFONT prev;
    Fill(dc, &box, on ? on_color : CLR_KNOB);
    FrameRect(dc, &box, (HBRUSH)GetStockObject(GRAY_BRUSH));
    SetTextColor(dc, RGB(0xFF, 0xFF, 0xFF));
    prev = (HFONT)SelectObject(dc, g_small);
    DrawTextW(dc, label, -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, prev);
}

static void DrawStrip(HDC dc, int which, int on) {
    const NpStripCfg* c = &g_cfg[which];
    const EmuMeterState* m = g_m[which];
    RECT r;
    wchar_t t[32];
    int ch;

    r = At(&g_g.peaktxt, which);
    DrawPeakText(dc, &r, m, on);

    // The clip band, per lane (one across in mono). Red: the clamp is
    // where audio is lost, as on the mixer's master.
    r = At(&g_g.clip, which);
    if (c->mono) {
        if (g_clip_hold[which][0] > 0 || g_clip_hold[which][1] > 0) Fill(dc, &r, CLR_MUTE);
    } else {
        const int halfh = (r.bottom - r.top) / 2;   // L over R, as the meter's lanes
        for (ch = 0; ch < 2; ch++) {
            if (g_clip_hold[which][ch] > 0) {
                FillXY(dc, r.left, r.top + ch * halfh + (ch ? S(1) : 0), r.right,
                       r.top + (ch + 1) * halfh, CLR_MUTE);
            }
        }
    }
    r = At(&g_g.meter, which);
    DrawMeter(dc, &r, m, c->mono != 0, on);
    r = At(&g_g.fader, which);
    DrawFader(dc, &r, c->gain_cdb, g_drag == Z_GAIN && g_drag_strip == which);

    SetTextColor(dc, CLR_TEXT);
    if (c->gain_cdb <= EMUSBK_STRIP_GAIN_MIN) wcsncpy_s(t, _countof(t), L"-inf", _TRUNCATE);
    else _snwprintf_s(t, _countof(t), _TRUNCATE, L"%+.1f", (double)c->gain_cdb / 100.0);
    r = At(&g_g.gaintxt, which);
    DrawDbText(dc, &r, t);

    r = At(&g_g.pan, which);
    DrawKnob(dc, &r, c->pan, g_drag == Z_PAN && g_drag_strip == which);
    EmuPanLabelW(c->pan, t, _countof(t));
    {
        HFONT prev = (HFONT)SelectObject(dc, g_small);
        SetTextColor(dc, CLR_TEXT);
        r = At(&g_g.pantxt, which);
        DrawTextW(dc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, prev);
    }
    r = At(&g_g.mute, which);
    DrawButton(dc, &r, L"M", c->mute != 0, CLR_MUTE);
    r = At(&g_g.dim, which);
    DrawButton(dc, &r, L"D", c->dim != 0, CLR_ACTIVE);
    r = At(&g_g.mono, which);
    DrawButton(dc, &r,
               c->mono_src == EMUSBK_MONO_LEFT ? L"Mono L" : c->mono_src == EMUSBK_MONO_RIGHT ? L"Mono R" : L"Mono",
               c->mono != 0, CLR_ACTIVE);
}

// One direction's text over its strip: the name (blue while it runs, as a
// mixer strip's), "44.1 kHz, 24-bit  →  44.1 kHz, exclusive" (the stream,
// then the device's rate and mode - shared, exclusive or ASIO; the arrow is
// the way the sound goes), the device's name in grey under it. Off: "off"
// and why.
static void DrawInfo(HDC dc, int which, const wchar_t* label, int on, EmuNetU32 rate,
                     unsigned bits, EmuNetU32 dev_rate, unsigned mode, const wchar_t* arrow,
                     const wchar_t* why_off, const char* name) {
    const int l = S(FLY_PAD), lx = l + S(LABEL_W), rgt = S(FLY_W) - S(FLY_PAD);
    const UINT one = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX;
    const int y = g_y_info[which];
    wchar_t a[24], b[24], t[96], wname[EMUNET_NAME_MAX];
    RECT r;

    SelectObject(dc, g_bold);
    SetTextColor(dc, on ? CLR_ACTIVE : GetSysColor(COLOR_GRAYTEXT));
    SetRect(&r, l, y, lx, y + S(H_LINE));
    DrawTextW(dc, label, -1, &r, one);
    SelectObject(dc, g_font);
    if (!on) {
        _snwprintf_s(t, _countof(t), _TRUNCATE, L"off \x2013 %s", why_off);
        SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
        SetRect(&r, lx, y, rgt, y + S(H_LINE));
        DrawTextW(dc, t, -1, &r, one);
        return;
    }
    RateText(rate, a, _countof(a));
    RateText(dev_rate, b, _countof(b));
    _snwprintf_s(t, _countof(t), _TRUNCATE, L"%s, %u-bit  %s  %s, %s", a, bits, arrow, b,
                 mode == EMUNET_MODE_DRIVER ? L"ASIO" :
                 mode == EMUNET_MODE_EXCLUSIVE ? L"exclusive" : L"shared");
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    SetRect(&r, lx, y, rgt, y + S(H_LINE));
    DrawTextW(dc, t, -1, &r, one);
    if (name[0] && MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, (int)_countof(wname)) > 0) {
        SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
        SetRect(&r, lx, y + S(H_LINE), rgt, y + S(H_LINE + H_NAME));
        DrawTextW(dc, wname, -1, &r, one);
    }
}

static void Paint(HWND w) {
    PAINTSTRUCT ps;
    RECT rc, r;
    HDC dc = BeginPaint(w, &ps);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp, old_bmp;
    HFONT old_font;
    const int pad = S(FLY_PAD);

    GetClientRect(w, &rc);
    bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    old_bmp = (HBITMAP)SelectObject(mem, bmp);
    FillRect(mem, &rc, GetSysColorBrush(COLOR_WINDOW));
    SetBkMode(mem, TRANSPARENT);
    old_font = (HFONT)SelectObject(mem, g_bold);

    if (g_head_icon) DrawIconEx(mem, pad, S(Y_HEAD + 1), g_head_icon, S(20), S(20), 0, NULL, DI_NORMAL);
    SetTextColor(mem, GetSysColor(COLOR_WINDOWTEXT));
    SetRect(&r, pad + S(28), S(Y_HEAD), S(FLY_W) - pad, S(Y_HEAD + H_HEAD));
    DrawTextW(mem, L"emusbk Netplay", -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(mem, g_font);
    SetRect(&r, pad, g_y_state, S(FLY_W) - pad, g_y_state + S(H_LINE));
    DrawTextW(mem, g_state_line, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);

    FillXY(mem, pad, g_y_sep, S(FLY_W) - pad, g_y_sep + 1, RGB(226, 226, 226));
    FillXY(mem, pad, g_y_rowsep, S(FLY_W) - pad, g_y_rowsep + 1, RGB(236, 236, 236));

    // Off: the hub opens a direction only while the Router uses it - Play
    // while something is routed to the Vaux's column, Rec while the Vaux's
    // row is routed somewhere.
    DrawInfo(mem, NP_STRIP_OUT, L"Play", g_st.out_on, g_st.out_rate, g_st.out_bits,
             g_st.out_dev_rate, g_st.out_mode, L"\x2192", L"nothing is routed to the Vaux",
             g_st.out_name);
    DrawInfo(mem, NP_STRIP_IN, L"Rec", g_st.in_on, g_st.in_rate, g_st.in_bits,
             g_st.in_dev_rate, g_st.in_mode, L"\x2190", L"the Vaux's input is routed nowhere",
             g_st.in_name);

    SelectObject(mem, g_font);
    DrawStrip(mem, NP_STRIP_OUT, g_st.out_on);
    DrawStrip(mem, NP_STRIP_IN, g_st.in_on);

    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_font);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(w, &ps);
}

// ---- the controls ----------------------------------------------------------

static int InRect(const RECT* r, int x, int y) {
    return x >= r->left && x <= r->right && y >= r->top && y <= r->bottom;
}

static int HitTest(int x, int y, int* which) {
    int w;
    for (w = 0; w < 2; w++) {
        RECT r, band;
        *which = w;
        r = At(&g_g.clip, w);
        InflateRect(&r, S(CLIP_HIT_PAD), S(CLIP_HIT_PAD));
        if ((g_clip_hold[w][0] > 0 || g_clip_hold[w][1] > 0) && InRect(&r, x, y)) return Z_CLIP;
        // The whole meter+fader band grabs the fader, as on the mixer.
        band = At(&g_g.fader, w);
        band.top = At(&g_g.meter, w).top;
        if (InRect(&band, x, y)) return Z_GAIN;
        r = At(&g_g.pan, w);
        if (InRect(&r, x, y)) return Z_PAN;
        r = At(&g_g.mute, w);
        if (InRect(&r, x, y)) return Z_MUTE;
        r = At(&g_g.dim, w);
        if (InRect(&r, x, y)) return Z_DIM;
        r = At(&g_g.mono, w);
        if (InRect(&r, x, y)) return Z_MONO;
    }
    return Z_NONE;
}

// To the audio now; saved when the gesture ends (Commit).
static void Apply(int which) {
    NpStripSet(which, &g_cfg[which]);
    InvalidateRect(g_fly, NULL, FALSE);
}

static void Commit(int which) {
    NpCfgSetStrip(which, &g_cfg[which]);
}

// The fader to `cdb` by hand: a level decision, so it cancels dim rather
// than being undone by the dim's release (the mixer master's rule).
static void GainSet(int which, long cdb) {
    if (cdb < EMUSBK_STRIP_GAIN_MIN) cdb = EMUSBK_STRIP_GAIN_MIN;
    if (cdb > EMUSBK_STRIP_GAIN_MAX) cdb = EMUSBK_STRIP_GAIN_MAX;
    g_cfg[which].dim = 0;
    g_cfg[which].gain_cdb = cdb;
    Apply(which);
}

// Dim (MixerMasterDimToggle): the fader goes to the dim level, and back to
// where it was on release, so the figure under it is always the level.
static void DimToggle(int which) {
    NpStripCfg* c = &g_cfg[which];
    if (c->dim) {
        c->gain_cdb = c->dim_prev_cdb;
        c->dim = 0;
    } else {
        c->dim_prev_cdb = c->gain_cdb;
        c->gain_cdb = EMUSBK_MASTER_DIM_CDB;
        c->dim = 1;
    }
    Apply(which);
}

static void DragTo(int x, int y) {
    const int w = g_drag_strip;
    if (g_drag == Z_GAIN) {
        // Along the travel, left = -inf, right = +6 dB.
        const RECT f = At(&g_g.fader, w);
        const int len = f.right - f.left;
        double t = len > 0 ? (double)(x - f.left) / (double)len : 0.0;
        long v;
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        v = EmuFaderDbFromPos(t);
        // Unity and the -inf end snap, as on the mixer.
        if (v > -60 && v < 60) v = 0;
        if (v < EMUSBK_STRIP_GAIN_MIN + 60) v = EMUSBK_STRIP_GAIN_MIN;
        GainSet(w, v);
    } else if (g_drag == Z_PAN) {
        // Vertical, from where the grab started; up = right.
        const long span = EMUSBK_STRIP_PAN_MAX - EMUSBK_STRIP_PAN_MIN;
        long v = g_drag_v0 + (long)(g_drag_y0 - y) * span / (long)S(PAN_KNOB_TRAVEL);
        if (v < EMUSBK_STRIP_PAN_MIN) v = EMUSBK_STRIP_PAN_MIN;
        if (v > EMUSBK_STRIP_PAN_MAX) v = EMUSBK_STRIP_PAN_MAX;
        if (v > -6 && v < 6) v = 0;              // the centre detent
        g_cfg[w].pan = v;
        Apply(w);
    }
}

// ---- the Mono button's list (the mixer's MixMenuShow) ----------------------
// A list we draw, exactly the button's width, under it: Fold, Left, Right.
// Modal by capture; a click outside, or Esc, cancels.

typedef struct {
    const wchar_t* const* labels;
    int n, hot, pick, item_h, pad;
} MenuCtx;

static void MenuPaint(HWND hwnd, MenuCtx* c) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT cl;
    HFONT of;
    int i;
    GetClientRect(hwnd, &cl);
    Fill(dc, &cl, RGB(0xFF, 0xFF, 0xFF));
    of = (HFONT)SelectObject(dc, g_small);
    SetBkMode(dc, TRANSPARENT);
    for (i = 0; i < c->n; i++) {
        RECT r;
        const int lit = i == c->hot;
        SetRect(&r, cl.left, cl.top + c->pad + i * c->item_h, cl.right, cl.top + c->pad + (i + 1) * c->item_h);
        Fill(dc, &r, lit ? CLR_ACTIVE : RGB(0xFF, 0xFF, 0xFF));
        SetTextColor(dc, lit ? RGB(0xFF, 0xFF, 0xFF) : CLR_TEXT);
        DrawTextW(dc, c->labels[i], -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    FrameRect(dc, &cl, (HBRUSH)GetStockObject(GRAY_BRUSH));
    SelectObject(dc, of);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK MenuProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    MenuCtx* c = (MenuCtx*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
        return 0;
    case WM_MOUSEMOVE:
        if (c) {
            const int x = (int)(short)LOWORD(lp), y = (int)(short)HIWORD(lp);
            RECT cl;
            int hot = -1;
            GetClientRect(hwnd, &cl);
            if (x >= 0 && x < cl.right && y >= 0 && y < cl.bottom && y >= c->pad) {
                hot = (y - c->pad) / c->item_h;
                if (hot >= c->n) hot = -1;
            }
            if (hot != c->hot) {
                c->hot = hot;
                InvalidateRect(hwnd, NULL, FALSE);
            }
        }
        return 0;
    case WM_LBUTTONDOWN:
        if (c) c->pick = c->hot >= 0 ? c->hot : -1;
        return 0;
    case WM_LBUTTONUP:
        if (c && c->hot >= 0) c->pick = c->hot;  // released on an item; else it stays open
        return 0;
    case WM_KEYDOWN:
        if (c && wp == VK_ESCAPE) c->pick = -1;
        return 0;
    case WM_PAINT:
        if (c) {
            MenuPaint(hwnd, c);
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// The chosen index, or -1.
static int MenuShow(const RECT* at, int n, const wchar_t* const* labels) {
    static int registered;
    MenuCtx c;
    POINT org;
    HDC dc;
    HWND m;
    MSG msg;
    const int w = at->right - at->left;
    if (!registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_DROPSHADOW;
        wc.lpfnWndProc   = MenuProc;
        wc.hInstance     = g_inst;
        wc.hCursor       = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.lpszClassName = L"EmusbkNetplayList";
        if (!RegisterClassExW(&wc)) return -1;
        registered = 1;
    }
    memset(&c, 0, sizeof(c));
    c.labels = labels;
    c.n      = n;
    c.hot    = -1;
    c.pick   = -2;
    c.item_h = S(MONO_H);
    // Air above and below: three quarters of the air beside a label.
    dc = GetDC(g_fly);
    if (dc) {
        SIZE sz;
        HFONT of = (HFONT)SelectObject(dc, g_small);
        if (GetTextExtentPoint32W(dc, L"Right", 5, &sz)) c.pad = (w - sz.cx) / 2 * 3 / 4;
        if (c.pad < 0) c.pad = 0;
        SelectObject(dc, of);
        ReleaseDC(g_fly, dc);
    }
    org.x = at->left;
    org.y = at->bottom;
    ClientToScreen(g_fly, &org);
    m = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"EmusbkNetplayList",
                        NULL, WS_POPUP, org.x, org.y, w, c.item_h * n + 2 * c.pad, g_fly, NULL,
                        g_inst, &c);
    if (!m) return -1;
    ShowWindow(m, SW_SHOWNOACTIVATE);
    SetCapture(m);
    while (c.pick == -2 && g_fly) {
        const BOOL got = GetMessageW(&msg, NULL, 0, 0);
        if (got == 0) {
            // The program is quitting (its Quit, the setup's --quit): the
            // tray's own loop must still see it.
            PostQuitMessage((int)msg.wParam);
            break;
        }
        if (got < 0) break;
        if (msg.message == WM_LBUTTONDOWN || msg.message == WM_LBUTTONUP ||
            msg.message == WM_MOUSEMOVE || msg.message == WM_KEYDOWN ||
            msg.message == WM_RBUTTONDOWN) {
            MenuProc(m, msg.message == WM_RBUTTONDOWN ? WM_LBUTTONDOWN : msg.message, msg.wParam,
                     msg.lParam);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (!g_fly) return -1;                       // the panel closed under the list (and took it with it)
    ReleaseCapture();
    DestroyWindow(m);
    return c.pick >= 0 ? c.pick : -1;
}

static void MonoSourceMenu(int which) {
    static const wchar_t* const kLabels[] = { L"Fold", L"Left", L"Right" };
    const RECT at = At(&g_g.mono, which);
    const int pick = MenuShow(&at, 3, kLabels);
    if (pick < 0 || !g_fly || pick == g_cfg[which].mono_src) return;
    g_cfg[which].mono_src = pick;
    Apply(which);
    Commit(which);
}

// ---- the window ------------------------------------------------------------

static void MeterReset(EmuMeterState* m) {
    m->display_db = EMU_METER_FLOOR_DB;
    m->hold_db    = EMU_METER_FLOOR_DB;
    m->hold_ticks = 0;
}

// One tick of the mixer's ballistics per channel, and the clip bands' hold.
static void Tick(void) {
    int w, c;
    NpStateGet(&g_st);
    NpTrayStateText(g_state_line, _countof(g_state_line));
    for (w = 0; w < 2; w++) {
        const int on = w == NP_STRIP_OUT ? g_st.out_on : g_st.in_on;
        long cdb[2];
        int clip[2];
        NpPeaksTake(w, cdb, clip);
        for (c = 0; c < 2; c++) {
            if (on) EmuMeterStep(&g_m[w][c], EmuPeakToDb(cdb[c]));
            else    MeterReset(&g_m[w][c]);
            if (on && clip[c])             g_clip_hold[w][c] = CLIP_HOLD_TICKS;
            else if (g_clip_hold[w][c] > 0) g_clip_hold[w][c]--;
        }
    }
}

static void Fonts(void) {
    NONCLIENTMETRICSW ncm;
    LOGFONTW lf;
    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);
    if (!SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, (UINT)g_dpi)) {
        memset(&ncm.lfMessageFont, 0, sizeof(ncm.lfMessageFont));
        ncm.lfMessageFont.lfHeight = -S(12);
        wcsncpy_s(ncm.lfMessageFont.lfFaceName, LF_FACESIZE, L"Segoe UI", _TRUNCATE);
    }
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    lf = ncm.lfMessageFont;
    lf.lfWeight = FW_SEMIBOLD;
    g_bold = CreateFontIndirectW(&lf);
    // The mixer's small face: four fifths of the text, for the buttons and
    // the knob's readout.
    lf = ncm.lfMessageFont;
    lf.lfHeight = lf.lfHeight * 4 / 5;
    g_small = CreateFontIndirectW(&lf);
}

static LRESULT CALLBACK FlyProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT:
        Paint(w);
        return 0;
    case WM_ERASEBKGND:
        return 1;                           // Paint covers it all
    case WM_TIMER:
        if (wp == FLY_TIMER) {
            Tick();
            InvalidateRect(w, NULL, FALSE);
        }
        return 0;
    case WM_LBUTTONDBLCLK: {
        // A double-click resets the fader to 0 dB or centres the knob, as
        // the panel's mixer and the Mac's do (owner, 2026-12-08; it was a
        // right click). The first press has jumped the fader; this one
        // starts no drag. Anywhere else it is a second click: M, D and
        // Mono still toggle.
        int which = 0;
        const int z = HitTest((int)(short)LOWORD(lp), (int)(short)HIWORD(lp), &which);
        if (g_drag == Z_NONE && (z == Z_GAIN || z == Z_PAN)) {
            if (z == Z_GAIN) {
                GainSet(which, EMUSBK_STRIP_GAIN_UNITY);   // ends dim (GainSet)
            } else {
                g_cfg[which].pan = 0;
                Apply(which);
            }
            Commit(which);
            return 0;
        }
    }
        // fall through
    case WM_LBUTTONDOWN: {
        const int x = (int)(short)LOWORD(lp), y = (int)(short)HIWORD(lp);
        int which = 0;
        const int z = HitTest(x, y, &which);
        if (z == Z_GAIN || z == Z_PAN) {
            g_drag = z;
            g_drag_strip = which;
            SetCapture(w);
            if (z == Z_PAN) {
                // From where it was: touching the knob does not move it.
                g_drag_y0 = y;
                g_drag_v0 = g_cfg[which].pan;
                InvalidateRect(w, NULL, FALSE);
            } else {
                DragTo(x, y);
            }
        } else if (z == Z_MUTE || z == Z_MONO) {
            long* f = z == Z_MUTE ? &g_cfg[which].mute : &g_cfg[which].mono;
            *f = !*f;
            Apply(which);
            Commit(which);
        } else if (z == Z_DIM) {
            DimToggle(which);
            Commit(which);
        } else if (z == Z_CLIP) {
            g_clip_hold[which][0] = g_clip_hold[which][1] = 0;
            InvalidateRect(w, NULL, FALSE);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_drag != Z_NONE) DragTo((int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        return 0;
    case WM_LBUTTONUP:
        if (g_drag != Z_NONE) ReleaseCapture();  // WM_CAPTURECHANGED ends the drag
        return 0;
    case WM_CAPTURECHANGED:
        if (g_drag != Z_NONE) {
            const int which = g_drag_strip;
            g_drag = Z_NONE;
            Commit(which);
            InvalidateRect(w, NULL, FALSE);
        }
        return 0;
    case WM_RBUTTONDOWN: {
        // A right click on Mono chooses the source. The fader and the knob
        // reset on a double-click (WM_LBUTTONDBLCLK).
        int which = 0;
        const int z = HitTest((int)(short)LOWORD(lp), (int)(short)HIWORD(lp), &which);
        if (g_drag != Z_NONE) return 0;
        if (z == Z_MONO) MonoSourceMenu(which);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        // Screen coordinates, unlike the other mouse messages.
        POINT pt;
        int which = 0, z, notches;
        const int fine = (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0;
        pt.x = (int)(short)LOWORD(lp);
        pt.y = (int)(short)HIWORD(lp);
        ScreenToClient(w, &pt);
        z = HitTest(pt.x, pt.y, &which);
        if (z != Z_GAIN && z != Z_PAN) return 0;
        g_wheel_accum += GET_WHEEL_DELTA_WPARAM(wp);
        notches = g_wheel_accum / WHEEL_DELTA;
        if (notches == 0) return 0;
        g_wheel_accum -= notches * WHEEL_DELTA;
        if (z == Z_PAN) {
            long v = g_cfg[which].pan + (long)notches * (fine ? WHEEL_PAN_STEP_FINE : WHEEL_PAN_STEP);
            if (v < EMUSBK_STRIP_PAN_MIN) v = EMUSBK_STRIP_PAN_MIN;
            if (v > EMUSBK_STRIP_PAN_MAX) v = EMUSBK_STRIP_PAN_MAX;
            g_cfg[which].pan = v;
            Apply(which);
        } else {
            GainSet(which, g_cfg[which].gain_cdb +
                               (long)notches * (fine ? WHEEL_STEP_FINE_CDB : WHEEL_STEP_CDB));
        }
        Commit(which);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) DestroyWindow(w);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) DestroyWindow(w);
        return 0;
    case WM_DPICHANGED:
        DestroyWindow(w);                   // moved to another screen: opened again there
        return 0;
    case WM_DESTROY:
        KillTimer(w, FLY_TIMER);
        NpMetersEnable(0);                  // no metering while it is closed
        if (g_drag != Z_NONE) {
            Commit(g_drag_strip);
            g_drag = Z_NONE;
        }
        if (g_head_icon) DestroyIcon(g_head_icon);
        if (g_font) DeleteObject(g_font);
        if (g_bold) DeleteObject(g_bold);
        if (g_small) DeleteObject(g_small);
        g_head_icon = NULL;
        g_font = g_bold = g_small = NULL;
        g_fly = NULL;
        g_closed_at = GetTickCount64();
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

// Above the icon (or the cursor, where the icon's place is not known - it
// sits in the overflow), inside the screen's work area.
static void Anchor(HWND tray, UINT uid, POINT* at, int* icon_top) {
    NOTIFYICONIDENTIFIER id;
    RECT ir;
    memset(&id, 0, sizeof(id));
    id.cbSize = sizeof(id);
    id.hWnd   = tray;
    id.uID    = uid;
    if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &ir))) {
        at->x = (ir.left + ir.right) / 2;
        at->y = (ir.top + ir.bottom) / 2;
        *icon_top = ir.top;
    } else {
        GetCursorPos(at);
        *icon_top = at->y;
    }
}

static void Open(HINSTANCE inst, HWND tray, UINT uid) {
    static int registered;
    WNDCLASSEXW wc;
    POINT at;
    int icon_top, cw, ch, x, y, gap, s, c;
    RECT wr;
    MONITORINFO mi;
    const DWORD style = WS_POPUP | WS_BORDER;
    const DWORD ex = WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
    const DWORD corner = FLY_DWMWCP_ROUND;

    g_inst = inst;
    if (!registered) {
        memset(&wc, 0, sizeof(wc));
        wc.cbSize        = sizeof(wc);
        // CS_DBLCLKS: a double-click resets the fader or the knob.
        wc.style         = CS_DROPSHADOW | CS_DBLCLKS;
        wc.lpfnWndProc   = FlyProc;
        wc.hInstance     = inst;
        wc.hCursor       = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.lpszClassName = L"EmusbkNetplayPanel";
        if (!RegisterClassExW(&wc)) return;
        registered = 1;
    }
    Anchor(tray, uid, &at, &icon_top);
    // Made where it will stand, so it takes that screen's DPI.
    g_fly = CreateWindowExW(ex, L"EmusbkNetplayPanel", L"emusbk Netplay", style, at.x, at.y, 1, 1,
                            NULL, NULL, inst, NULL);
    if (!g_fly) return;
    g_dpi = (int)GetDpiForWindow(g_fly);
    if (g_dpi <= 0) g_dpi = 96;
    Layout();
    Fonts();
    g_head_icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_NP), IMAGE_ICON, S(20), S(20), 0);
    DwmSetWindowAttribute(g_fly, FLY_DWMWA_CORNER, &corner, sizeof(corner));

    cw = S(FLY_W);
    ch = g_h;
    SetRect(&wr, 0, 0, cw, ch);
    AdjustWindowRectExForDpi(&wr, style, FALSE, ex, (UINT)g_dpi);
    cw  = wr.right - wr.left;
    ch  = wr.bottom - wr.top;
    gap = S(12);
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST), &mi);
    x = at.x - cw / 2;
    if (x > mi.rcWork.right - cw - gap) x = mi.rcWork.right - cw - gap;
    if (x < mi.rcWork.left + gap) x = mi.rcWork.left + gap;
    y = icon_top - ch - gap;
    if (y > mi.rcWork.bottom - ch - gap) y = mi.rcWork.bottom - ch - gap;
    if (y < mi.rcWork.top + gap) y = mi.rcWork.top + gap;
    SetWindowPos(g_fly, HWND_TOPMOST, x, y, cw, ch, SWP_NOACTIVATE);

    // The strips as saved: the same values the audio has had since start.
    for (s = 0; s < 2; s++) {
        NpCfgStrip(s, &g_cfg[s]);
        for (c = 0; c < 2; c++) {
            MeterReset(&g_m[s][c]);
            g_clip_hold[s][c] = 0;
        }
    }
    g_drag = Z_NONE;
    g_wheel_accum = 0;
    NpMetersEnable(1);                      // measured from now, until it closes
    Tick();
    SetTimer(g_fly, FLY_TIMER, FLY_TICK_MS, NULL);
    ShowWindow(g_fly, SW_SHOW);
    SetForegroundWindow(g_fly);
    SetFocus(g_fly);
}

void NpFlyoutToggle(HINSTANCE inst, HWND tray_wnd, UINT tray_uid) {
    if (g_fly) {
        DestroyWindow(g_fly);
        return;
    }
    // The click on the icon took the focus first, and closed it: that
    // click means "close", not "open again".
    if (GetTickCount64() - g_closed_at < REOPEN_GUARD_MS) return;
    Open(inst, tray_wnd, tray_uid);
}

void NpFlyoutShow(HINSTANCE inst, HWND tray_wnd, UINT tray_uid) {
    if (g_fly) {
        SetForegroundWindow(g_fly);
        return;
    }
    Open(inst, tray_wnd, tray_uid);
}
