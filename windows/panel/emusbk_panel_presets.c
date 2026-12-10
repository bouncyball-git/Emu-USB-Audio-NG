// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_presets.c — presets: the folder, the combo, the prompts and the slot writes.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

// =====================================================================
// PRESETS - the whole routing + mixer setup, saved as a file.
//
// A preset IS a file in %APPDATA%\Emusbk\Presets. There is deliberately
// no export or import: copying one of those files in or out is
// Explorer's job, and right-clicking the combo opens the folder. There
// is no "Save as" either - the combo is EDITABLE, so a name that is not
// already in the list is a new preset, which is all Save as ever meant.
//
// WHAT IT DOES NOT CARRY, on purpose: per-device hardware settings
// (rate, buffer, S/PDIF format, clock source). Those belong to the
// DEVICE rather than to the setup, and loading a preset must never yank
// the buffer size out from under a DAW that is using that device.
// =====================================================================

#define PRESET_EXT   L".emuset"

// %APPDATA%\Emusbk\Presets, created if missing. Returns 0 on failure.
//
// CASE IS NOT FREE ON WINDOWS, and CreateDirectory will not fix it. The
// filesystem is case-INSENSITIVE but case-PRESERVING: with a folder
// already made as "emusbk", creating "Emusbk" succeeds, changes
// nothing, and Explorer keeps showing the old spelling forever. The
// only thing that corrects it is renaming the folder to itself in the
// wanted case, which NTFS does allow.
int PresetFolder(wchar_t* out, size_t cch) {
    wchar_t base[MAX_PATH], root[MAX_PATH];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, base))) return 0;

    swprintf(root, _countof(root), L"%s\\Emusbk", base);
    if (!CreateDirectoryW(root, NULL) &&
        GetLastError() == ERROR_ALREADY_EXISTS) {
        // Already there, possibly under the old lower-case name. A
        // rename onto the same path is a no-op when the case already
        // matches and a case correction when it does not; either way
        // its failure is not worth reporting, because the folder is
        // usable regardless of how it is spelled.
        MoveFileW(root, root);
    }

    swprintf(out, cch, L"%s\\Emusbk\\Presets", base);
    CreateDirectoryW(out, NULL);
    return 1;
}

// A preset NAME is what the user typed; the FILE NAME is that with
// anything Windows forbids removed. Sanitising rather than rejecting:
// being told "Front / Back" is an illegal name teaches nothing, and the
// name is a label, not an identifier.
static void PresetSanitise(const wchar_t* in, wchar_t* out, size_t cch) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < cch; i++) {
        const wchar_t c = in[i];
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) continue;
        out[o++] = c;
    }
    // Trailing dots and spaces are legal to type and illegal to store.
    while (o > 0 && (out[o - 1] == L' ' || out[o - 1] == L'.')) o--;
    out[o] = L'\0';
}

int PresetPathFor(const wchar_t* name, wchar_t* out, size_t cch) {
    wchar_t dir[MAX_PATH], safe[128];
    if (!PresetFolder(dir, _countof(dir))) return 0;
    PresetSanitise(name, safe, _countof(safe));
    if (!safe[0]) return 0;
    swprintf(out, cch, L"%s\\%s%s", dir, safe, PRESET_EXT);
    return 1;
}

// 1 while the combo holds nothing but the placeholder. Every action
// that needs a real preset checks it, so the placeholder can never be
// treated as a name.
int g_preset_none;

// Shown when the folder holds no presets: an item, so the list still
// opens and says why it is empty (see where it is added).
#define PRESET_EMPTY_ITEM   L"No presets"

// Is the box showing a placeholder rather than a name? Everything that
// needs a real preset asks this, so neither word can be mistaken for
// one - including by the user typing over it, which is allowed and
// makes the answer no.
int PresetBoxPlaceholder(HWND hDlg) {
    wchar_t nm[128];
    GetDlgItemTextW(hDlg, IDC_PRESET, nm, _countof(nm));
    return !nm[0] ||
           _wcsicmp(nm, PRESET_SELECT_TEXT) == 0 ||
           _wcsicmp(nm, PRESET_EMPTY_ITEM) == 0;
}

// Match the combo's shut height to the glyph buttons beside it.
//
// CB_SETITEMHEIGHT with index -1 sizes the SELECTION FIELD, which is
// the only way to change a combo's shut height at all - the `h` in the
// .rc sets how far the LIST drops and nothing else, which is why every
// attempt to set it there did nothing.
//
// Driven by the BUTTON's measured height rather than a constant, so the
// two stay equal if either is ever resized, and at any DPI. The field
// is the control minus its frame, so the target is the button height
// less the border the theme draws.
void PresetShrinkCombo(HWND hDlg) {
    HWND cb  = GetDlgItem(hDlg, IDC_PRESET);
    HWND btn = GetDlgItem(hDlg, IDC_PRESET_SAVE);
    if (!cb || !btn) return;

    // Matched on what is DRAWN, not on the window rects.
    //
    // Those were made equal first and the combo still looked taller,
    // because a themed pushbutton paints its frame a pixel inside its
    // rectangle while a combo's border fills its own. Equal rectangles,
    // unequal boxes - and the eye compares the boxes.
    // ONE pixel, not two. The combo cannot shrink past the font's
    // floor, so a target it can never reach leaves the search running
    // its full six passes on every call - and this is called again on
    // every show and every DPI change. One is reachable, and the last
    // pixel of the difference is then taken out by the centring below.
    #define PRESET_BTN_INSET 1

    RECT rb, rc;
    if (!GetWindowRect(btn, &rb) || !GetWindowRect(cb, &rc)) return;
    const int want = (rb.bottom - rb.top) - PRESET_BTN_INSET;
    if (want < 8) return;

    // MEASURED to convergence, not computed once. The item height and
    // the control height are not the same number and do not move
    // together one for one - asking for two pixels less moved the
    // control by one - so the only reliable way there is to set, look,
    // and correct. Same shape as RecFontForInk's search, and for the
    // same reason: the quantisation is the platform's, not ours.
    for (int pass = 0; pass < 6; pass++) {
        // BREAK, never return: the centring below has to run whatever
        // the height search concludes, and returning out of here when
        // the height already agreed is exactly why the combo never
        // moved - the search succeeded and took the placement with it.
        if (!GetWindowRect(cb, &rc)) break;
        const int have = rc.bottom - rc.top;
        const int err  = want - have;
        if (err == 0) break;

        const LRESULT cur = SendMessageW(cb, CB_GETITEMHEIGHT, (WPARAM)-1, 0);
        if (cur == CB_ERR) break;
        const LRESULT next = cur + err;
        if (next < 6 || next == cur) break;
        SendMessageW(cb, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)next);
    }

    // CENTRE it on the buttons, at run time.
    //
    // The shut height stops one pixel short of theirs - that is the
    // font's floor, not a choice - so sharing a top edge leaves the box
    // riding high by the difference. Centring needs half a pixel of
    // dialog unit, which the template cannot express: one DLU moves
    // this control three pixels, so there is no y that lands on it.
    // Nudging the window itself is the only way to place it.
    if (GetWindowRect(btn, &rb) && GetWindowRect(cb, &rc)) {
        // Rounded AWAY FROM ZERO. The heights differ by one pixel, so
        // the exact centre is half a pixel and truncation throws the
        // whole correction away - the box stays where it was. Rounding
        // up spends that half pixel downwards, which also puts the
        // bottom edges flush, and a shared bottom edge is the one the
        // eye actually reads along a row of controls.
        const int raw = (rb.top + rb.bottom) - (rc.top + rc.bottom);
        const int dy  = (raw >= 0) ? (raw + 1) / 2 : (raw - 1) / 2;
        if (dy != 0) {
            POINT pt = { rc.left, rc.top + dy };
            ScreenToClient(hDlg, &pt);
            SetWindowPos(cb, NULL, pt.x, pt.y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
}

// Fill the combo from the folder, and re-select `select` if given.
void PresetFillCombo(HWND hDlg, const wchar_t* select) {
    HWND cb = GetDlgItem(hDlg, IDC_PRESET);
    if (!cb) return;
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);

    wchar_t dir[MAX_PATH], pat[MAX_PATH];
    if (!PresetFolder(dir, _countof(dir))) return;
    swprintf(pat, _countof(pat), L"%s\\*%s", dir, PRESET_EXT);

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            wchar_t nm[128];
            wcsncpy_s(nm, _countof(nm), fd.cFileName, _TRUNCATE);
            wchar_t* dot = wcsrchr(nm, L'.');
            if (dot) *dot = L'\0';
            if (nm[0]) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)nm);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    const LRESULT n = SendMessageW(cb, CB_GETCOUNT, 0, 0);
    g_preset_none = (n <= 0);
    if (g_preset_none) {
        // The list still opens, and says why it is empty. Blocking it
        // was tried and is worse: a control that refuses to respond
        // reads as broken, where one that opens and says "No presets"
        // has answered the question you clicked it to ask.
        SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)PRESET_EMPTY_ITEM);
    }

    // `select` names the preset just loaded or saved, and it STAYS in
    // the box until another one is - that is the box's whole job, to
    // say which preset this setup came from. Without a name there is
    // nothing to say, so it invites instead.
    if (select && select[0]) {
        const LRESULT i = SendMessageW(cb, CB_FINDSTRINGEXACT, (WPARAM)-1,
                                       (LPARAM)select);
        if (i != CB_ERR) SendMessageW(cb, CB_SETCURSEL, (WPARAM)i, 0);
        else             SetDlgItemTextW(hDlg, IDC_PRESET, select);
        return;
    }
    SendMessageW(cb, CB_SETCURSEL, (WPARAM)-1, 0);
    SetDlgItemTextW(hDlg, IDC_PRESET, PRESET_SELECT_TEXT);
}

// ---------------------------------------------------------------------
// The file format, the writer and the loader are model/emusbk_presets.c.
// This side supplies the path, the prompts, and the slot writes - on
// Windows an elevated reg add / reg delete batch (the slots are HKLM,
// and a bridge's device node goes with its slot) followed by regsvr32
// so the ASIO entries follow.
// ---------------------------------------------------------------------

int PresetSave(PanelState* st, const wchar_t* name) {
    wchar_t path[MAX_PATH];
    if (!PresetPathFor(name, path, _countof(path))) return 0;
    return PresetSaveFile(&st->m, name, path);
}

typedef struct { PanelState* st; HWND owner; } PresetUiCtx;

static void PresetUiNotify(void* ctx, const wchar_t* text, int warning) {
    PresetUiCtx* c = (PresetUiCtx*)ctx;
    MessageBoxW(c->owner, text, L"Preset",
                MB_OK | (warning ? MB_ICONWARNING : MB_ICONINFORMATION));
}

static int PresetUiConfirm(void* ctx, const wchar_t* text, int destructive) {
    PresetUiCtx* c = (PresetUiCtx*)ctx;
    return MessageBoxW(c->owner, text, L"Preset",
                       MB_YESNO | MB_ICONWARNING |
                       (destructive ? MB_DEFBUTTON2 : MB_DEFBUTTON1)) == IDYES;
}

// ONE elevated command for the whole batch: a prompt per endpoint would
// be intolerable, and a half-applied batch is worse than an all-or-
// nothing one. Wipe a deleted slot's HKLM subkey entirely (Name plus any
// future per-slot values); write a created slot's Name AND Kind; then
// re-register once - DllUnregisterServer's pass picks up the now-missing
// Names and skips re-emitting their host keys. `&`, not `&&`: a node
// that is already gone must not keep the slot alive. A batch too long
// for one command line is refused whole rather than cut short.
static int PresetUiApplySlots(void* ctx, const EmuSlotEdit* edits, int n) {
    PresetUiCtx* c = (PresetUiCtx*)ctx;
    PanelState* st = c->st;
    wchar_t cmd[8192];
    int o = swprintf(cmd, _countof(cmd), L"/c ");
    for (int i = 0; i < n && o > 0; i++) {
        const EmuSlotEdit* e = &edits[i];
        if (o + 340 + MAX_PATH >= (int)_countof(cmd)) return 0;
        if (e->op == EMU_SLOT_EDIT_DELETE) {
            o += swprintf(cmd + o, _countof(cmd) - o,
                L"reg delete \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
                L"/f & ", e->slot);
            // A bridge's device node goes with its slot.
            if (e->kind == EMU_SLOT_BRIDGE) {
                wchar_t helper[MAX_PATH];
                BridgeDevHelperPath(helper, _countof(helper));
                o += swprintf(cmd + o, _countof(cmd) - o,
                              L"\"%s\" remove \"%s\" & ", helper, e->name);
            }
        } else {
            o += swprintf(cmd + o, _countof(cmd) - o,
                L"reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
                L"/v Name /t REG_SZ /d \"%s\" /f & "
                L"reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
                L"/v Kind /t REG_DWORD /d %d /f & ",
                e->slot, e->name, e->slot, e->kind);
            // A bridge is also a DEVICE NODE, created here so the
            // endpoint exists the moment the slot does.
            if (e->kind == EMU_SLOT_BRIDGE) {
                wchar_t helper[MAX_PATH];
                BridgeDevHelperPath(helper, _countof(helper));
                o += swprintf(cmd + o, _countof(cmd) - o,
                              L"\"%s\" create \"%s\" & ", helper, e->name);
            }
        }
    }
    if (o <= 0) return 0;
    if (!st->asio_dll_path[0]) {
        ResolveAsioDllPath(st->asio_dll_path, _countof(st->asio_dll_path));
    }
    swprintf(cmd + o, _countof(cmd) - o, L"regsvr32 /s \"%s\"",
             st->asio_dll_path);
    return RunElevatedCmd(c->owner, cmd);
}

// The endpoint list changed (and, when a device joined or left an
// aggregate, the device list with it): re-enumerate, then repopulate.
static void PresetUiRackChanged(void* ctx, int endpoints, int devices) {
    PresetUiCtx* c = (PresetUiCtx*)ctx;
    if (endpoints) OnVirtualsChanged(c->st);
    if (devices) {
        PanelDevicesEnumerate(c->st);
        DevListPopulate(c->st);
    }
}

// Everything is written: the mixer page re-reads its strips, the matrix
// repaints.
static void PresetUiApplied(void* ctx) {
    PresetUiCtx* c = (PresetUiCtx*)ctx;
    MixerReloadSettings();
    if (c->st->hwnd_matrix) InvalidateRect(c->st->hwnd_matrix, NULL, TRUE);
    // The Devices list too: a load writes each box's output delay and its
    // settings, and the rows showed the old "(+Xms)" until something else
    // refilled them - the load looked like it had done nothing.
    if (c->st->hwnd_devlist) DevListPopulate(c->st);
}

int PresetLoad(PanelState* st, const wchar_t* name, HWND owner) {
    wchar_t path[MAX_PATH];
    if (!PresetPathFor(name, path, _countof(path))) return 0;
    PresetUiCtx c = { st, owner };
    EmuPresetUi ui;
    ui.ctx          = &c;
    ui.notify       = PresetUiNotify;
    ui.confirm      = PresetUiConfirm;
    ui.apply_slots  = PresetUiApplySlots;
    ui.rack_changed = PresetUiRackChanged;
    ui.applied      = PresetUiApplied;
    return PresetLoadFile(&st->m, name, path, &ui);
}

// Shared with the recorder transport, which is defined further down:
// one sizing routine and one centred draw, so a preset button and a
// transport button are the same size and weight by construction.
HFONT RecFontForInk(HDC hdc, HFONT base, wchar_t ch, int want_px,
                           const wchar_t* face);
void  RecDrawGlyphCentred(HDC hdc, const RECT* rc, wchar_t ch,
                                 COLORREF colour);

// Which Windows icon font this machine has, or NULL for none.
//
// PROBED, not assumed. Segoe Fluent Icons is Windows 11 (and reaches
// some Windows 10 builds by update); Segoe MDL2 Assets is Windows 10.
// Asking for a face that is absent does not fail - GDI SUBSTITUTES
// another font and draws whatever lives at that codepoint in it, which
// is how you get a random glyph rather than an error. GetTextFace after
// selecting is the only honest test.
//
// Resolved once: the answer cannot change while the panel runs.
static const wchar_t* PresetIconFace(HDC hdc) {
    static int done;
    static const wchar_t* chosen;
    if (done) return chosen;
    done = 1;

    static const wchar_t* const kTry[] = {
        L"Segoe Fluent Icons",      // Win11
        L"Segoe MDL2 Assets",       // Win10
    };
    for (int i = 0; i < (int)(sizeof(kTry) / sizeof(kTry[0])); i++) {
        LOGFONTW lf;
        memset(&lf, 0, sizeof(lf));
        lf.lfHeight = -16;
        lf.lfCharSet = DEFAULT_CHARSET;
        wcsncpy_s(lf.lfFaceName, LF_FACESIZE, kTry[i], _TRUNCATE);
        HFONT f = CreateFontIndirectW(&lf);
        if (!f) continue;
        HGDIOBJ of = SelectObject(hdc, f);
        wchar_t got[LF_FACESIZE];
        got[0] = L'\0';
        GetTextFaceW(hdc, LF_FACESIZE, got);
        SelectObject(hdc, of);
        DeleteObject(f);
        if (_wcsicmp(got, kTry[i]) == 0) { chosen = kTry[i]; break; }
    }
    return chosen;
}

// Segoe icon-font codepoints. These are REAL UI ICONS rather than
// characters pressed into service, which is what the triangles were.
#define PRESET_ICON_LOAD   0xE898   // Upload   - out of the tray
#define PRESET_ICON_SAVE   0xE896   // Download - into the tray
#define PRESET_ICON_DEL    0xE74D   // Delete (bin)

// Draw the preset row's glyph buttons. Returns 1 when it handled the
// notification, so the caller can fall through to its own.
//
// A FUNCTION rather than a case body: these buttons live on the main
// dialog, whose WM_NOTIFY also serves the tab control, and folding one
// into the other left the tab handling unreachable behind an
// unconditional return.
int PresetGlyphDraw(HWND owner, LPARAM lp) {
        // Glyph buttons for save and delete, drawn the way the mixer's
        // recorder transport draws its own: let the THEME paint the
        // button, then lay a GDI shape over it at POSTPAINT.
        //
        // Not a font character. A glyph has to be sized against the DPI
        // and then trusted to exist in whatever face the dialog got;
        // lines and polygons have neither problem, and they are the
        // reason every icon button in this panel matches at any scale.
        //
        // CDRF_SKIPDEFAULT is NOT an option here - comctl32 paints the
        // themed background before custom draw is consulted, so drawing
        // the whole button ourselves loses the frame and makes these two
        // the only buttons that look unlike the rest.
        LPNMHDR nh = (LPNMHDR)lp;
        if (!nh || nh->code != NM_CUSTOMDRAW) return FALSE;
        if (nh->idFrom != IDC_PRESET_SAVE && nh->idFrom != IDC_PRESET_DEL &&
            nh->idFrom != IDC_PRESET_LOAD) {
            return FALSE;
        }
        LPNMCUSTOMDRAW nm = (LPNMCUSTOMDRAW)lp;
        if (nm->dwDrawStage == CDDS_PREPAINT) {
            SetWindowLongPtrW(owner, DWLP_MSGRESULT, CDRF_NOTIFYPOSTPAINT);
            return TRUE;
        }
        if (nm->dwDrawStage != CDDS_POSTPAINT) return FALSE;

        const int h  = nm->rc.bottom - nm->rc.top;

        // Dark grey, and paler when disabled - the same two-tier scheme
        // every other control's label uses, so a disabled preset button
        // reads as disabled rather than as a different kind of button.
        const int off = (nm->uItemState & CDIS_DISABLED) != 0;
        const COLORREF ic = off ? RGB(0x9C, 0x9C, 0x9C)
                                : RGB(0x2A, 0x2A, 0x2A);
        HFONT base = (HFONT)SendMessageW(nh->hwndFrom, WM_GETFONT, 0, 0);
        int want = (h * REC_ICON_INK_PCT) / 100;
        if (want < 4) want = 4;

        // An ICON FONT when Windows has one: these are the real Save,
        // Open and Delete pictures rather than characters pressed into
        // service, and being a font they are antialiased, tintable and
        // sized by the same routine the transport uses.
        const wchar_t* iface = PresetIconFace(nm->hdc);
        if (iface) {
            const wchar_t ch =
                (nh->idFrom == IDC_PRESET_DEL)  ? PRESET_ICON_DEL  :
                (nh->idFrom == IDC_PRESET_SAVE) ? PRESET_ICON_SAVE :
                                                  PRESET_ICON_LOAD;
            HFONT f = RecFontForInk(nm->hdc, base, ch, want, iface);
            HGDIOBJ of = f ? SelectObject(nm->hdc, f) : NULL;
            RecDrawGlyphCentred(nm->hdc, &nm->rc, ch, ic);
            if (of) SelectObject(nm->hdc, of);
            SetWindowLongPtrW(owner, DWLP_MSGRESULT, CDRF_DODEFAULT);
            return TRUE;
        }

        // No icon font - draw it from Segoe UI's own characters. Kept
        // rather than deleted because the probe above can genuinely
        // come back empty, and a button with no picture is worse than
        // one with a plain triangle.
        // TYPED, not drawn, for the reason the transport section gives:
        // GDI has no antialiasing, so a plotted triangle or a diagonal
        // stroke has hard stair-stepped edges while a glyph rendered as
        // text is smoothed. The first version drew all three and looked
        // exactly that rough beside the recorder's disc.
        //
        // Segoe UI was PROBED rather than assumed, and every "arrow to
        // bar" character is missing from it - U+2913, U+2912, U+2B07,
        // U+2B06, U+21E9 all fall back to another font at another
        // weight. What it does have is the solid triangles and the
        // multiplication sign, so the arrows are a typed triangle over
        // a drawn bar: the smoothed part is the shape that needs it,
        // and the bar is axis-aligned, where antialiasing buys nothing.
        if (nh->idFrom == IDC_PRESET_DEL) {
            HFONT f = RecFontForInk(nm->hdc, base, 0x00D7, want, NULL);
            HGDIOBJ of = f ? SelectObject(nm->hdc, f) : NULL;
            RecDrawGlyphCentred(nm->hdc, &nm->rc, 0x00D7, ic);
            if (of) SelectObject(nm->hdc, of);
        } else {
            // Triangle and tray. The triangle takes most of the ink and
            // the bar the rest, with a gap between: three elements in
            // ten pixels was the other thing wrong with the first
            // version - a shaft as well as a head left nothing legible.
            const int down  = (nh->idFrom == IDC_PRESET_SAVE);
            const wchar_t g = down ? 0x25BC : 0x25B2;

            int barh = h / 11; if (barh < 2) barh = 2;
            const int gap = barh;
            int tri = want - barh - gap;
            if (tri < 4) tri = 4;

            // The glyph is centred in a rect that stops above the bar,
            // so the pair sits as one mark rather than the triangle
            // being centred in the button and the bar hanging off it.
            RECT tr = nm->rc;
            tr.bottom -= (barh + gap);
            HFONT f = RecFontForInk(nm->hdc, base, g, tri, NULL);
            HGDIOBJ of = f ? SelectObject(nm->hdc, f) : NULL;
            RecDrawGlyphCentred(nm->hdc, &tr, g, ic);
            if (of) SelectObject(nm->hdc, of);

            // Bar as wide as the triangle is, so the two read as one
            // object instead of a mark above an unrelated line.
            //
            const int bw = (tri * 11 + 5) / 10;
            const int cx = (nm->rc.left + nm->rc.right) / 2;
            const int cy2 = (tr.top + tr.bottom) / 2;
            const int by = cy2 + tri / 2 + gap;
            HBRUSH br = CreateSolidBrush(ic);
            if (br) {
                RECT bar = { cx - bw / 2, by, cx - bw / 2 + bw, by + barh };
                FillRect(nm->hdc, &bar, br);
                DeleteObject(br);
            }
        }

        SetWindowLongPtrW(owner, DWLP_MSGRESULT, CDRF_DODEFAULT);
        return TRUE;
}
