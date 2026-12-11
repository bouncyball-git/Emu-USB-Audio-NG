// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_aggregates.c — aggregates: the dialogs and the actions over the model's records.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

// =====================================================================
// AGGREGATES - several physical devices presented as one ASIO endpoint.
// See docs/aggregate-plan.md for the design and the decisions.
//
// The SLOT (Name, Kind) lives in HKLM like every other endpoint,
// because registration needs it there. MEMBERSHIP lives in HKCU beside
// the routing it replaces:
//
//   Software\\emusbk\\Aggregates\\<name>
//       Members  REG_SZ    "hw_1a2b3c4d,hw_5e6f7a8b"
//       Master   REG_SZ    "hw_1a2b3c4d"
//
// HKCU because membership is a user's arrangement of their own rig, and
// because the ASIO driver reads it from inside the DAW's process where
// HKLM is not writable anyway. The same split routing already uses.
//
// The records are read and written by the model (AggregateMembersSet,
// AggregateMasterGet, AggregateForget, AggregateRoutingRename,
// AggregateOwnerOf in model/emusbk_model.c); this unit is the Win32
// half - the dialogs, the menus, and the elevated slot writes.
// =====================================================================

// A menu label for a name the USER typed.
//
// AppendMenuW reads "&" as the accelerator prefix, so an aggregate
// called "Mix & Master" would appear as "Mix  Master" with a stray
// underline - the one way a name can reach a menu and come out wrong.
// Doubling it prints the character.
void MenuLabelFromName(const wchar_t* in, wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    if (!in) return;
    size_t w = 0;
    for (size_t i = 0; in[i] && w + 2 < cch; i++) {
        if (in[i] == L'&') out[w++] = L'&';
        out[w++] = in[i];
    }
    out[w] = L'\0';
}

// Which PAIR a member occupies inside its aggregate: 0-based, or -1 if
// it is not a member.
//
// Position in the Members list IS the answer, because the Members order
// IS the channel order - the reason nothing anywhere may sort it.
int AggregateMemberPair(PanelState* st, const wchar_t* agg_name,
                               const wchar_t* hw_key) {
    if (!st || !agg_name || !agg_name[0] || !hw_key || !hw_key[0]) return -1;
    wchar_t members[512];
    if (!AggregateMembersGet(agg_name, members, _countof(members))) return -1;
    const wchar_t* q = members;
    int pair = 0;
    while (*q) {
        wchar_t k[64];
        const wchar_t* e = wcschr(q, L',');
        const size_t len = e ? (size_t)(e - q) : wcslen(q);
        if (len > 0 && len < _countof(k)) {
            wmemcpy(k, q, len);
            k[len] = L'\0';
            if (_wcsicmp(k, hw_key) == 0) return pair;
        }
        pair++;
        if (!e) break;
        q = e + 1;
    }
    return -1;
}

// "In use by" for an aggregate MEMBER: the aggregate's name and the ASIO
// channel pair this box actually carries - "0606 USB 3/4".
//
// It used to read `Aggregate "0606 USB"` on every member, which says the
// same thing three times and never the one thing you need: WHICH channels
// come out of THIS box. The pair is the useful half, and it is also the
// only half that differs between the rows.
void AggregateMemberLabel(PanelState* st, const wchar_t* hw_key,
                                 wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    wchar_t owner[80];
    if (!AggregateOwnerOf(&st->m, hw_key, owner, _countof(owner))) return;
    const int pair = AggregateMemberPair(st, owner, hw_key);
    if (pair < 0) {
        wcsncpy_s(out, cch, owner, _TRUNCATE);
        return;
    }

    // THE CLOCK, as the hardware-sync rule sees it (owner, 2026-10-20) -
    // said only for an aggregate that qualifies (0404s alone, a master
    // chosen); on the software clock no member has a clock role at all.
    // What each member is waiting for is the useful part: it is the one
    // thing to fix by hand (a cable).
    EmusbkAggSyncView v;
    AggregateSyncView(owner, &v);
    const wchar_t* role = L"";
    // Above the S/PDIF ceiling it runs on the software clock: no roles.
    if (v.qualified && pair < v.n && AggregateSyncPossibleNow(owner)) {
        switch (v.state[pair]) {
        case EMU_AGG_MEMBER_MASTER:         role = L" - clock master"; break;
        case EMU_AGG_MEMBER_MASTER_OUTSIDE: role = L" - clock master (outside clock)"; break;
        case EMU_AGG_MEMBER_SYNCED:         role = L" - synced"; break;
        // Hardware mode mutes a box without the master's clock (owner,
        // 2026-11-19): said where the person looks for the box.
        case EMU_AGG_MEMBER_NO_SIGNAL:      role = L" - no S/PDIF signal, muted"; break;
        case EMU_AGG_MEMBER_SIGNAL:
        case EMU_AGG_MEMBER_NOT_LOCKED:     role = L" - locking to S/PDIF, muted"; break;
        default: break;
        }
    }
    swprintf(out, cch, L"%s %d/%d%s", owner, pair * 2 + 1, pair * 2 + 2, role);
}

// Can this aggregate be hardware-synced at the rate it RUNS? The hub's and
// the driver's rule (EmusbkAggSyncPossibleAt): no sync above the 0404's
// S/PDIF ceiling, whatever the registers still say about the rate the boxes
// idled at. Idle (no host, no rate) the registers' view stands.
int AggregateSyncPossibleNow(const wchar_t* agg_name) {
    const int rate = AggregateLiveState(agg_name, NULL, NULL, NULL);
    return rate <= 0 || EmusbkAggSyncPossibleAt(rate);
}

int AggregateSyncView(const wchar_t* agg_name, EmusbkAggSyncView* v) {
    wchar_t members[512] = L"", master[64] = L"";
    AggregateMembersGet(agg_name, members, _countof(members));
    AggregateMasterGet(agg_name, master, _countof(master));
    return EmusbkAggSyncRead(agg_name, members, master, v);
}

void AggregatesEnforceClockRule(PanelState* st) {
    if (!st) return;
    for (int a = 0; a < st->m.n_aggregates; a++) {
        const wchar_t* name = st->m.aggregates[a].name;
        wchar_t members[512] = L"", master[64] = L"";
        if (!AggregateMembersGet(name, members, _countof(members))) continue;
        AggregateMasterGet(name, master, _countof(master));
        if (!master[0] || _wcsicmp(master, L"software") == 0) continue;
        if (AggregateAll0404(&st->m, members)) continue;
        AggregateMembersSet(&st->m, name, members, L"software");
        wchar_t msg[256];
        swprintf(msg, _countof(msg),
                 L"%s now runs on the software clock: hardware sync needs every "
                 L"member to be a 0404.", name);
        TrayNotify(st, L"Aggregate clock", msg);
    }
}

// Defined below, beside the other aggregate actions; declared here
// because the Devices context menu is built above them.
int  DevListSelectedAggregate(PanelState* st);
void AggregateRemove(HWND page, PanelState* st, int ai);
void AggregateRename(HWND page, PanelState* st, int ai);
void AggregateLeave(HWND page, PanelState* st);
void AggregateAddTo(HWND page, PanelState* st, int ai);
void AggregateSetClock(PanelState* st, int ai, int choice);
void AggregateMoveMember(HWND page, PanelState* st, int dev_idx,
                                int delta);
void AggregateOpenSettings(HWND page, PanelState* st, int ai);

// =====================================================================
// Create an aggregate from the selected device rows.
//
// The member list's ORDER is the channel order, and c->sel is that
// order: the ▲/▼ buttons move the selected row, and AggregateAction
// writes Members from c->sel. The Master Clock column is a radio per
// row and is a SEPARATE choice (owner, 2026-10-19): c->master_dev is a
// device, so it stays with its row as rows move, and picking it changes
// no channel. On the software clock no member is master and the radios
// are greyed.
//
// HARDWARE is offered only when every member is a 0404 (owner,
// 2026-10-20): the boxes then share the master's clock over S/PDIF, and
// the hub sets the others to External as the master's signal reaches
// them. The note under the radios says what the choice needs, or why it
// is not there.
// =====================================================================

static int AggDlgAll0404(const AggregateDlgCtx* c) {
    wchar_t csv[512];
    csv[0] = L'\0';
    for (int i = 0; i < c->n_sel; i++) {
        wchar_t hk[32];
        DevHwKey(&c->st->m, c->sel[i], hk, _countof(hk));
        if (i) wcsncat_s(csv, _countof(csv), L",", _TRUNCATE);
        wcsncat_s(csv, _countof(csv), hk, _TRUNCATE);
    }
    return AggregateAll0404(&c->st->m, csv);
}

static void AggDlgNote(HWND hDlg, const AggregateDlgCtx* c) {
    const wchar_t* t;
    if (!AggDlgAll0404(c)) {
        t = L"Hardware sync needs every member to be a 0404, so this aggregate "
            L"runs on the software clock: each box is resampled to a timer in "
            L"the PC.";
    } else if (IsDlgButtonChecked(hDlg, IDC_AGG_CLK_HW) == BST_CHECKED) {
        t = L"Hardware sync: connect the master's S/PDIF OUT to the next box's "
            L"S/PDIF IN (and on down a chain). The others are set to External "
            L"automatically and their S/PDIF ports carry only the clock. Until "
            L"they lock, the software clock runs.";
    } else {
        t = L"Software clock: each box is resampled to a timer in the PC. "
            L"Nothing is bit-transparent; no S/PDIF cabling is needed.";
    }
    SetDlgItemTextW(hDlg, IDC_AGG_SYNC_NOTE, t);
}

// State images of the Master Clock column: off, on, greyed.
enum { AGG_RADIO_OFF = 1, AGG_RADIO_ON = 2, AGG_RADIO_GREY = 3 };

// uxtheme is not in the panel's link line, so it is resolved at run time
// (as the mixer does); DrawFrameControl draws a classic radio without it.
typedef HANDLE  (WINAPI *PFN_OpenThemeData)(HWND, LPCWSTR);
typedef HRESULT (WINAPI *PFN_DrawThemeBackground)(HANDLE, HDC, int, int,
                                                  const RECT*, const RECT*);
typedef HRESULT (WINAPI *PFN_CloseThemeData)(HANDLE);

static HIMAGELIST AggRadioImages(HWND list) {
    const int dpi = (int)GetWindowDpi(list);
    const int sz  = MulDiv(16, dpi, 96);
    const int g   = MulDiv(13, dpi, 96);
    HIMAGELIST il = ImageList_Create(sz, sz, ILC_COLOR24 | ILC_MASK, 3, 0);
    if (!il) return NULL;

    HMODULE ux = LoadLibraryW(L"uxtheme.dll");
    PFN_OpenThemeData       open  = NULL;
    PFN_DrawThemeBackground draw  = NULL;
    PFN_CloseThemeData      close = NULL;
    if (ux) {
        open  = (PFN_OpenThemeData)(void*)GetProcAddress(ux, "OpenThemeData");
        draw  = (PFN_DrawThemeBackground)(void*)GetProcAddress(ux, "DrawThemeBackground");
        close = (PFN_CloseThemeData)(void*)GetProcAddress(ux, "CloseThemeData");
    }
    HANDLE th = (open && draw && close) ? open(list, L"BUTTON") : NULL;

    // BP_RADIOBUTTON = 2; RBS_UNCHECKEDNORMAL 1, RBS_CHECKEDNORMAL 5,
    // RBS_UNCHECKEDDISABLED 4 (vssym32.h).
    static const int  theme_state[3] = { 1, 5, 4 };
    static const UINT classic[3] = {
        DFCS_BUTTONRADIO, DFCS_BUTTONRADIO | DFCS_CHECKED,
        DFCS_BUTTONRADIO | DFCS_INACTIVE };
    const COLORREF bg = GetSysColor(COLOR_WINDOW);

    HDC screen = GetDC(list);
    HDC dc = CreateCompatibleDC(screen);
    for (int i = 0; i < 3; i++) {
        HBITMAP bmp = CreateCompatibleBitmap(screen, sz, sz);
        if (!bmp) continue;
        HGDIOBJ old = SelectObject(dc, bmp);
        RECT all = { 0, 0, sz, sz };
        HBRUSH b = CreateSolidBrush(bg);
        FillRect(dc, &all, b);
        DeleteObject(b);
        const int o = (sz - g) / 2;
        RECT r = { o, o, o + g, o + g };
        if (th) draw(th, dc, 2, theme_state[i], &r, NULL);
        else    DrawFrameControl(dc, &r, DFC_BUTTON, classic[i]);
        SelectObject(dc, old);
        ImageList_AddMasked(il, bmp, bg);
        DeleteObject(bmp);
    }
    DeleteDC(dc);
    ReleaseDC(list, screen);
    if (th) close(th);
    if (ux) FreeLibrary(ux);
    return il;
}

// ▲ only above row 0, ▼ only above the last row. A button disabled
// while it has the focus would leave the keyboard nowhere, so the focus
// moves to the list first.
static void AggDlgButtons(HWND hDlg, const AggregateDlgCtx* c) {
    HWND list = GetDlgItem(hDlg, IDC_AGG_MEMBERS);
    HWND up   = GetDlgItem(hDlg, IDC_AGG_DLG_UP);
    HWND down = GetDlgItem(hDlg, IDC_AGG_DLG_DOWN);
    const int s = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    const BOOL can_up   = s > 0;
    const BOOL can_down = s >= 0 && s < c->n_sel - 1;
    const HWND f = GetFocus();
    if ((f == up && !can_up) || (f == down && !can_down)) {
        SendMessageW(hDlg, WM_NEXTDLGCTL, (WPARAM)list, TRUE);
    }
    EnableWindow(up,   can_up);
    EnableWindow(down, can_down);
}

// Rebuild the rows from c->sel, the one copy of the order.
static void AggDlgFill(HWND hDlg, const AggregateDlgCtx* c, int select) {
    HWND list = GetDlgItem(hDlg, IDC_AGG_MEMBERS);
    const int hw = IsDlgButtonChecked(hDlg, IDC_AGG_CLK_HW) == BST_CHECKED;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(list);
    for (int i = 0; i < c->n_sel; i++) {
        wchar_t pair[16];
        swprintf(pair, _countof(pair), L"%d/%d", i * 2 + 1, i * 2 + 2);
        LVITEMW it;
        memset(&it, 0, sizeof(it));
        it.mask      = LVIF_TEXT | LVIF_STATE;
        it.iItem     = i;
        it.pszText   = (LPWSTR)L"";
        it.stateMask = LVIS_STATEIMAGEMASK;
        it.state     = INDEXTOSTATEIMAGEMASK(
                           !hw                         ? AGG_RADIO_GREY
                           : c->sel[i] == c->master_dev ? AGG_RADIO_ON
                                                        : AGG_RADIO_OFF);
        ListView_InsertItem(list, &it);
        ListView_SetItemText(list, i, 1, pair);
        ListView_SetItemText(list, i, 2, (LPWSTR)c->st->m.dev_label[c->sel[i]]);
    }
    if (select >= 0 && select < c->n_sel) {
        ListView_SetItemState(list, select, LVIS_SELECTED | LVIS_FOCUSED,
                              LVIS_SELECTED | LVIS_FOCUSED);
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, NULL, TRUE);
    AggDlgButtons(hDlg, c);
}

static void AggDlgMove(HWND hDlg, AggregateDlgCtx* c, int from, int to) {
    if (from < 0 || from >= c->n_sel || to < 0 || to >= c->n_sel ||
        from == to) {
        return;
    }
    const int d = c->sel[from];
    if (from < to) { for (int i = from; i < to; i++) c->sel[i] = c->sel[i + 1]; }
    else           { for (int i = from; i > to; i--) c->sel[i] = c->sel[i - 1]; }
    c->sel[to] = d;
    AggDlgFill(hDlg, c, to);
}

static INT_PTR CALLBACK AggregateDlgProc(HWND hDlg, UINT msg, WPARAM wp,
                                         LPARAM lp) {
    AggregateDlgCtx* c =
        (AggregateDlgCtx*)GetWindowLongPtrW(hDlg, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        c = (AggregateDlgCtx*)lp;
        SetWindowLongPtrW(hDlg, DWLP_USER, (LONG_PTR)c);
        SetDlgItemTextW(hDlg, IDC_AGG_NAME, c->name);
        // Hardware only for 0404s alone; anything else is the software
        // clock and the Hardware radio is not offered.
        {
            const int all = AggDlgAll0404(c);
            CheckRadioButton(hDlg, IDC_AGG_CLK_HW, IDC_AGG_CLK_SW,
                             all ? IDC_AGG_CLK_HW : IDC_AGG_CLK_SW);
            EnableWindow(GetDlgItem(hDlg, IDC_AGG_CLK_HW), all);
        }
        c->master_dev = c->n_sel > 0 ? c->sel[0] : -1;

        HWND list = GetDlgItem(hDlg, IDC_AGG_MEMBERS);
        // FULL-ROW select, or a selected row shows nothing: column 0
        // carries only the radio.
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT);
        HIMAGELIST il = AggRadioImages(list);
        if (il) ListView_SetImageList(list, il, LVSIL_STATE);

        const int pad = MulDiv(16, (int)GetWindowDpi(list), 96);
        const int w0  = ListView_GetStringWidth(list, L"Master Clock") + pad;
        const int w1  = ListView_GetStringWidth(list, L"Channels") + pad;
        RECT rc;
        GetClientRect(list, &rc);
        static const wchar_t* const head[3] = { L"Master Clock", L"Channels", L"Device" };
        const int width[3] = { w0, w1, rc.right - w0 - w1 };
        for (int i = 0; i < 3; i++) {
            LVCOLUMNW col;
            memset(&col, 0, sizeof(col));
            col.mask    = LVCF_TEXT | LVCF_WIDTH;
            col.pszText = (LPWSTR)head[i];
            col.cx      = width[i] > pad ? width[i] : pad;
            ListView_InsertColumn(list, i, &col);
        }
        AggDlgFill(hDlg, c, -1);
        AggDlgNote(hDlg, c);

        SetFocus(GetDlgItem(hDlg, IDC_AGG_NAME));
        SendDlgItemMessageW(hDlg, IDC_AGG_NAME, EM_SETSEL, 0, -1);
        return FALSE;
    }
    case WM_NOTIFY: {
        const NMHDR* nh = (const NMHDR*)lp;
        if (!c || nh->idFrom != IDC_AGG_MEMBERS) break;
        HWND list = nh->hwndFrom;
        if (nh->code == LVN_ITEMCHANGED) {
            AggDlgButtons(hDlg, c);
        } else if (nh->code == NM_CLICK || nh->code == NM_DBLCLK) {
            // A click anywhere in the Master Clock cell picks that row.
            LVHITTESTINFO ht;
            memset(&ht, 0, sizeof(ht));
            ht.pt = ((const NMITEMACTIVATE*)lp)->ptAction;
            ListView_SubItemHitTest(list, &ht);
            if (ht.iItem >= 0 && ht.iItem < c->n_sel && ht.iSubItem == 0 &&
                IsDlgButtonChecked(hDlg, IDC_AGG_CLK_HW) == BST_CHECKED) {
                c->master_dev = c->sel[ht.iItem];
                AggDlgFill(hDlg, c, ht.iItem);
            }
        } else if (nh->code == LVN_KEYDOWN &&
                   ((const NMLVKEYDOWN*)lp)->wVKey == VK_SPACE &&
                   IsDlgButtonChecked(hDlg, IDC_AGG_CLK_HW) == BST_CHECKED) {
            const int s = ListView_GetNextItem(list, -1, LVNI_SELECTED);
            if (s >= 0 && s < c->n_sel) {
                c->master_dev = c->sel[s];
                AggDlgFill(hDlg, c, s);
            }
        }
        break;
    }
    case WM_COMMAND:
        if (c && (LOWORD(wp) == IDC_AGG_DLG_UP || LOWORD(wp) == IDC_AGG_DLG_DOWN)) {
            const int s = ListView_GetNextItem(GetDlgItem(hDlg, IDC_AGG_MEMBERS),
                                               -1, LVNI_SELECTED);
            AggDlgMove(hDlg, c, s, LOWORD(wp) == IDC_AGG_DLG_UP ? s - 1 : s + 1);
            return TRUE;
        }
        if (c && (LOWORD(wp) == IDC_AGG_CLK_HW || LOWORD(wp) == IDC_AGG_CLK_SW) &&
            HIWORD(wp) == BN_CLICKED) {
            AggDlgFill(hDlg, c, ListView_GetNextItem(GetDlgItem(hDlg, IDC_AGG_MEMBERS),
                                                     -1, LVNI_SELECTED));
            AggDlgNote(hDlg, c);
            return TRUE;
        }
        if (LOWORD(wp) == IDOK && c) {
            GetDlgItemTextW(hDlg, IDC_AGG_NAME, c->name, _countof(c->name));
            if (!ValidateVirtualName(hDlg, c->name, c->st)) return TRUE;
            if (IsDlgButtonChecked(hDlg, IDC_AGG_CLK_SW) == BST_CHECKED) {
                wcsncpy_s(c->master, _countof(c->master), L"software",
                          _TRUNCATE);
            } else {
                // The row whose Master Clock radio is on, wherever it sits.
                DevHwKey(&c->st->m,
                         c->master_dev >= 0 ? c->master_dev : c->sel[0],
                         c->master, _countof(c->master));
            }
            c->accepted = 1;
            EndDialog(hDlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(hDlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

// ---------------------------------------------------------------------
// The aggregate's settings page.
//
// THE DEVICE PAGE, not a smaller one of its own.
//
// To a DAW an aggregate IS a device - it is the thing selected in the
// dropdown - so the page it deserves is the page a device gets, and a
// separate dialog would have to re-earn every behaviour that one
// already has: the live 250 ms refresh, the per-rate buffer tables, the
// tooltips on disabled controls, the greying rules while streaming.
//
// It is bound to the CLOCK MASTER, which is the member that is never
// resampled and therefore the one whose engine settings describe what
// the endpoint is really doing. The first tab carries the AGGREGATE's
// name, because that is what the user opened.
//
// Phase 11 makes an edit here reach every member; today it reaches the
// master, which is the one that was already deciding the rate.
// ---------------------------------------------------------------------
void AggregateOpenSettings(HWND page, PanelState* st, int ai) {
    if (!st || ai < 0 || ai >= st->m.n_aggregates) return;

    // NO DEVICE IS PASSED. The page is the aggregate's own - it needs the
    // membership so it can advertise the channel count and write the
    // settings back to each member, and nothing else. Binding it to a
    // member is what made an earlier version edit that member's own
    // settings instead of the aggregate's.
    const wchar_t* name = st->m.aggregates[ai].name;
    wchar_t members[512];
    if (!AggregateMembersGet(name, members, _countof(members))) {
        members[0] = L'\0';
    }
    const int n_pairs = members[0] ? AggregateCount(members) : 0;

    // The panel's own page (emusbk_settings_page.cpp) since the suite
    // split's step 5b; it was the ASIO DLL's, opened through an export.
    if (SettingsPageOpenAggregate(page, name, members, (unsigned int)n_pairs) != 0) {
        TrayNotify(st, L"Settings not opened",
                   L"The settings window could not be shown.");
    }

    PanelDevicesEnumerate(st);
    DevListPopulate(st);
}

void AggregateAction(HWND page, PanelState* st) {
    if (!st) return;
    int sel[MAX_DEVS];
    const int n_sel = DevListSelected(st, sel, MAX_DEVS);
    if (n_sel < 2 || n_sel > EMUSBK_MAX_DESTINATIONS) return;

    if (!st->asio_dll_path[0] &&
        !ResolveAsioDllPath(st->asio_dll_path, _countof(st->asio_dll_path))) {
        MessageBoxW(page, L"Could not locate emusbk_asio.dll.",
                    L"Aggregate devices", MB_OK | MB_ICONERROR);
        return;
    }

    // A free slot from the VIRTUAL pool - an aggregate needs exactly
    // what a virtual needs from a slot, a stable CLSID a DAW project
    // can name.
    int slot = -1;
    for (int i = EMUSBK_VIRT_SLOT_LO; i < MAX_VIRT_SLOTS; i++) {
        if (VirtualSlotIsEmpty(i)) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_VIRT_SLOTS && slot < 0; i++) {
            if (VirtualSlotIsEmpty(i)) slot = i;
        }
    }
    if (slot < 0) {
        MessageBoxW(page, L"No free endpoint slots.",
                    L"Aggregate devices", MB_OK | MB_ICONWARNING);
        return;
    }

    AggregateDlgCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    ctx.n_sel = n_sel;
    for (int i = 0; i < n_sel; i++) ctx.sel[i] = sel[i];
    // The first free "Aggregate", "Aggregate 2"...: a fixed "Aggregate"
    // made a name collision the default (audit 2 M2).
    AggregateSuggestName(&st->m, ctx.name, _countof(ctx.name));

    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(page, GWLP_HINSTANCE);
    if (DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_AGGREGATE), page,
                        AggregateDlgProc, (LPARAM)&ctx) != IDOK ||
        !ctx.accepted) {
        return;
    }

    // MEMBERSHIP FIRST, then the slot.
    //
    // The slot is what makes the endpoint appear to DAWs, so it must
    // not exist before the thing it describes. Written to HKCU, which
    // needs no elevation, so a cancelled UAC prompt below leaves a
    // membership record with no endpoint - inert, and overwritten by
    // the next attempt - rather than an endpoint with no members,
    // which would enumerate as a device with no channels.
    //
    // IN THE DIALOG'S ORDER (ctx.sel), which the user may have changed:
    // sel[] is still the Devices list's order.
    wchar_t members[512];
    members[0] = L'\0';
    for (int i = 0; i < n_sel; i++) {
        wchar_t hk[32];
        DevHwKey(&st->m, ctx.sel[i], hk, _countof(hk));
        if (i) wcsncat_s(members, _countof(members), L",", _TRUNCATE);
        wcsncat_s(members, _countof(members), hk, _TRUNCATE);
    }
    AggregateMembersSet(&st->m, ctx.name, members, ctx.master);

    // The members' own routing goes with them. The matrix stops drawing
    // those cells, but the hub reads the REGISTRY - a route left behind
    // would keep a second owner pointed at hardware the aggregate now
    // holds whole.
    for (int i = 0; i < n_sel; i++) {
        wchar_t hk[32];
        DevHwKey(&st->m, sel[i], hk, _countof(hk));
        DevicePurgeRouting(hk);
    }

    wchar_t cmd[1024 + MAX_PATH];
    swprintf(cmd, _countof(cmd),
             L"/c reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
             L"/v Name /t REG_SZ /d \"%s\" /f && "
             L"reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
             L"/v Kind /t REG_DWORD /d %d /f && "
             L"regsvr32 /s \"%s\"",
             slot, ctx.name, slot, EMU_SLOT_AGGREGATE, st->asio_dll_path);

    // Judged by the SLOT, not the exit code (audit 2 EP2): a refused
    // prompt or a failed `reg add` leaves no endpoint, so the record goes;
    // a slot that was written stays an aggregate even if `regsvr32` then
    // failed (RunElevatedCmd has said so).
    if (!RunElevatedCmd(page, cmd) &&
        !VirtualSlotHolds(slot, ctx.name, EMU_SLOT_AGGREGATE)) {
        AggregateForget(ctx.name);      // no endpoint; do not leave the record
        return;
    }
    OnVirtualsChanged(st);

    // RE-ENUMERATE AND REPOPULATE, both.
    //
    // OnVirtualsChanged refreshes the endpoint side only. Membership
    // changes two things it does not touch: which devices the matrix
    // may address, which is decided by the PARTITION in
    // DevicesEnumerate, and the shape of the device list, whose rows
    // and indents are built by DevListPopulate.
    //
    // Leaving them stale is what made a newly created aggregate look
    // half-applied: the 250 ms tick rewrites the TEXT of existing rows,
    // so "In use by" named the new aggregate immediately, while the
    // aggregate's own row, the indents and the router all stayed as
    // they were. It read as three separate bugs and was one missing
    // pair of calls.
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
}

// Which AGGREGATE row is selected, or -1. The device reader ignores
// these rows (their lParam is negative and out of range), so they need
// a reader of their own rather than a flag threaded through that one.
int DevListSelectedAggregate(PanelState* st) {
    if (!st || !st->hwnd_devlist) return -1;
    int row = -1, found = -1;
    for (;;) {
        row = ListView_GetNextItem(st->hwnd_devlist, row, LVNI_SELECTED);
        if (row < 0) break;
        LVITEMW li = {0};
        li.iItem = row;
        li.mask  = LVIF_PARAM;
        if (!ListView_GetItem(st->hwnd_devlist, &li)) continue;
        const int v = (int)li.lParam;
        if (v >= 0) continue;                   // a device row
        const int ai = -(v + 1);
        if (ai < 0 || ai >= st->m.n_aggregates) continue;
        if (found >= 0 && found != ai) return -1;   // two of them
        found = ai;
    }
    return found;
}

// Dissolve an aggregate: its slot goes, its membership goes, and its
// members become ordinary devices again on the next enumeration.
//
// The SLOT last, after the membership: while the slot exists the
// endpoint is offered to DAWs, and an endpoint whose members have
// already gone would enumerate with nothing behind it.
void AggregateRemove(HWND page, PanelState* st, int ai) {
    if (!st || ai < 0 || ai >= st->m.n_aggregates) return;

    wchar_t name[80];
    wcsncpy_s(name, _countof(name), st->m.aggregates[ai].name, _TRUNCATE);
    const int slot = st->m.aggregates[ai].slot_idx;

    wchar_t q[300];
    swprintf(q, _countof(q),
             L"Delete the aggregate \"%s\"?\r\n\r\n"
             L"Its devices become ordinary devices again. A DAW project "
             L"that selected this endpoint will lose that assignment.",
             name);
    // DELETE, not "remove", so it cannot be read as the neighbouring
    // `Remove from aggregate` - which takes ONE member out and leaves
    // the endpoint standing. The two live in the same menu and did the
    // same word's work, which is the one place a verb has to be exact.
    if (MessageBoxW(page, q, L"Delete aggregate",
                    MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }

    if (!st->asio_dll_path[0] &&
        !ResolveAsioDllPath(st->asio_dll_path, _countof(st->asio_dll_path))) {
        MessageBoxW(page, L"Could not locate emusbk_asio.dll.",
                    L"Delete aggregate", MB_OK | MB_ICONERROR);
        return;
    }

    wchar_t cmd[600 + MAX_PATH];
    swprintf(cmd, _countof(cmd),
             L"/c reg delete \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" /f "
             L"&& regsvr32 /s \"%s\"", slot, st->asio_dll_path);
    // Judged by the SLOT (audit 2 EP2): while it is still there the
    // aggregate exists, and its membership and routes stay with it.
    if (!RunElevatedCmd(page, cmd) && !VirtualSlotIsEmpty(slot)) return;

    AggregateForget(name);
    // Its routes go with it. Left behind they are unreachable from the
    // matrix and still read by the hub, which would keep driving the
    // devices of an aggregate that no longer exists.
    {
        wchar_t col[100];
        swprintf(col, _countof(col), L"agg_%s", name);
        RoutingColValueRename(col, NULL);
        AggregateRoutingRename(name, NULL);
    }
    OnVirtualsChanged(st);
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
}

// Rename an aggregate.
//
// Its MEMBERSHIP is keyed by name in HKCU, so the record has to move
// with the slot or the endpoint keeps its members and the old key is
// orphaned - inert, invisible, and the next aggregate to take that name
// would silently inherit it. Same trap VirtualPurgeRouting exists for.
void AggregateRename(HWND page, PanelState* st, int ai) {
    if (!st || ai < 0 || ai >= st->m.n_aggregates) return;

    wchar_t oldn[80];
    wcsncpy_s(oldn, _countof(oldn), st->m.aggregates[ai].name, _TRUNCATE);
    const int slot = st->m.aggregates[ai].slot_idx;

    if (!st->asio_dll_path[0] &&
        !ResolveAsioDllPath(st->asio_dll_path, _countof(st->asio_dll_path))) {
        MessageBoxW(page, L"Could not locate emusbk_asio.dll.",
                    L"Rename aggregate", MB_OK | MB_ICONERROR);
        return;
    }

    AddVirtualDlgCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    wcsncpy_s(ctx.out_name, _countof(ctx.out_name), oldn, _TRUNCATE);
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(page, GWLP_HINSTANCE);
    if (DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_REN_VIRTUAL), page,
                        RenameVirtualDlgProc, (LPARAM)&ctx) != IDOK ||
        !ctx.accepted || !ctx.out_name[0]) {
        return;
    }
    if (_wcsicmp(ctx.out_name, oldn) == 0) return;      // unchanged

    // MEMBERSHIP FIRST, under the new name, before the slot is told
    // about it. If elevation is refused below, the new record is
    // removed again and nothing has moved.
    wchar_t members[512], master[64];
    members[0] = master[0] = L'\0';
    AggregateMembersGet(oldn, members, _countof(members));
    {
        wchar_t key[256];
        swprintf(key, _countof(key), EMUSBK_REG_AGGREGATES_W L"\\%s", oldn);
        EmuSettingsGetString(EMU_SETTINGS_USER, key, L"Master", master, _countof(master));
    }
    // THE WHOLE KEY MOVES, not just Members and Master.
    //
    // That key is now also the aggregate's SETTINGS store - rate, buffer,
    // URB depth, poll, force - because the aggregate is an endpoint with
    // an identity of its own. Copying two values and deleting the rest
    // would silently reset a renamed aggregate to defaults, which is the
    // same shape as the routing key a rename used to drop: invisible
    // until someone notices their buffer changed.
    {
        wchar_t from[256], to[256];
        swprintf(from, _countof(from),
                 EMUSBK_REG_AGGREGATES_W L"\\%s", oldn);
        swprintf(to, _countof(to),
                 EMUSBK_REG_AGGREGATES_W L"\\%s", ctx.out_name);
        EmuSettingsCopyKey(EMU_SETTINGS_USER, from, to);
    }
    // After the copy, so the first-member normalisation still wins.
    AggregateMembersSet(&st->m, ctx.out_name, members, master);

    wchar_t cmd[600 + MAX_PATH];
    swprintf(cmd, _countof(cmd),
             L"/c reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
             L"/v Name /t REG_SZ /d \"%s\" /f && regsvr32 /s \"%s\"",
             slot, ctx.out_name, st->asio_dll_path);
    // Judged by the SLOT (audit 2 EP2): only a slot that took the new name
    // has been renamed; otherwise the copy goes and nothing moves.
    if (!RunElevatedCmd(page, cmd) &&
        !VirtualSlotHolds(slot, ctx.out_name, -1)) {
        AggregateForget(ctx.out_name);   // nothing moved; drop the copy
        return;
    }

    AggregateForget(oldn);
    // Carry the routes. The membership record moved above; this is the
    // other half, and missing it is what left a renamed aggregate with
    // its sink cell empty and the hub still driving it under the old
    // name.
    {
        wchar_t oldcol[100], newcol[100];
        swprintf(oldcol, _countof(oldcol), L"agg_%s", oldn);
        swprintf(newcol, _countof(newcol), L"agg_%s", ctx.out_name);
        RoutingColValueRename(oldcol, newcol);
        AggregateRoutingRename(oldn, ctx.out_name);
    }
    OnVirtualsChanged(st);
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
}

// Add the selected devices to an EXISTING aggregate.
//
// APPENDED, never inserted or sorted: the Members order IS the channel
// order, so a device joining later takes the next free pair instead of
// renumbering channels a DAW project already refers to.
//
// No elevation, unlike creating one. The slot exists already and its
// Name and Kind do not change - only the HKCU membership record moves.
// The clock master is left exactly as it was for the same reason: a
// device that has just arrived has no claim to be the clock.
void AggregateAddTo(HWND page, PanelState* st, int ai) {
    if (!st || ai < 0 || ai >= st->m.n_aggregates) return;
    int sel[MAX_DEVS];
    const int n_sel = DevListSelected(st, sel, MAX_DEVS);
    if (n_sel <= 0) return;

    wchar_t name[80];
    wcsncpy_s(name, _countof(name), st->m.aggregates[ai].name, _TRUNCATE);

    wchar_t members[512];
    if (!AggregateMembersGet(name, members, _countof(members))) return;

    const int have = AggregateCount(members);
    if (have + n_sel > EMUSBK_MAX_DESTINATIONS) {
        // Unreachable from the menu, which now lists only the ones
        // that fit. Kept because this is entered by command id and the
        // membership could have changed under a menu already open.
        wchar_t msg[300];
        swprintf(msg, _countof(msg),
                 L"There is no room in \"%s\" for %d more device%s.",
                 name, n_sel, n_sel == 1 ? L"" : L"s");
        MessageBoxW(page, msg, L"Add to aggregate",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }

    int added = 0;
    for (int i = 0; i < n_sel; i++) {
        wchar_t hk[32], owner[80];
        DevHwKey(&st->m, sel[i], hk, _countof(hk));
        if (!hk[0] || !st->m.dev_present[sel[i]]) continue;
        if (AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) continue;
        wcsncat_s(members, _countof(members), L",", _TRUNCATE);
        wcsncat_s(members, _countof(members), hk, _TRUNCATE);
        // Its routing goes with it, exactly as on creation: the matrix
        // stops drawing those cells but the hub reads the REGISTRY, and
        // a route left there points a second owner at hardware the
        // aggregate now holds whole.
        DevicePurgeRouting(hk);
        added++;
    }
    if (!added) return;

    AggregateMembersSet(&st->m, name, members, NULL);
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
}

// The clock source of an aggregate: a MEMBER, or the software clock.
//
// Written straight to the membership record, which both the endpoint
// and the hub re-read live - so the switch takes effect within half a
// second with nothing rebuilt and nothing audible. HKCU only, so no
// elevation: the slot's Name and Kind are untouched.
// Move ONE member up or down a pair inside its aggregate.
//
// The Members order IS the channel order, so this renumbers the ASIO
// channels the aggregate presents - which is why members have always
// been APPENDED and never sorted, and why this asks first. A DAW project
// that selected this endpoint refers to those channel numbers, and a
// silent reorder moves every track's output without telling anyone.
//
// It does NOT change the clock master: the master and the order are
// separate settings (owner, 2026-10-19), and the master is a device, so
// it moves with that device.
// Re-select the row for the device with this hardware key.
//
// DevListPopulate rebuilds the list from scratch, which drops the
// selection - so a reorder left nothing selected, the three buttons
// hid themselves, and moving a member two places meant selecting it
// again in between. The row a member SITS ON also changes, which is the
// point of the operation, so the selection has to be restored by
// IDENTITY rather than by remembering an index.
//
// By hw key rather than by device index for the same reason:
// DevicesEnumerate re-partitions devs[] and orders the aggregated ones
// by the membership list, so the very edit that moved the member is the
// one that can renumber it.
static void DevListSelectByHwKey(PanelState* st, const wchar_t* hw_key) {
    if (!st || !st->hwnd_devlist || !hw_key || !hw_key[0]) return;
    const int n = ListView_GetItemCount(st->hwnd_devlist);
    for (int row = 0; row < n; row++) {
        LVITEMW li = {0};
        li.iItem = row;
        li.mask  = LVIF_PARAM;
        if (!ListView_GetItem(st->hwnd_devlist, &li)) continue;
        const int d = (int)li.lParam;
        if (d < 0 || d >= st->m.n_devs) continue;      // an aggregate row
        wchar_t k[40];
        DevHwKey(&st->m, d, k, _countof(k));
        if (_wcsicmp(k, hw_key) != 0) continue;
        ListView_SetItemState(st->hwnd_devlist, row,
                              LVIS_SELECTED | LVIS_FOCUSED,
                              LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(st->hwnd_devlist, row, FALSE);
        // AND THE KEYBOARD FOCUS. LVS_SHOWSELALWAYS keeps the row drawn
        // when the list loses focus, but it draws it in the INACTIVE
        // colour - pale grey, which reads as "this was selected once"
        // rather than "this is what the buttons will act on". The click
        // moved focus to the button; give it back so the row is the
        // ordinary blue selection it was before the move.
        //
        // Costs nothing on the button: a further click re-focuses it,
        // runs the handler and lands back here.
        SetFocus(st->hwnd_devlist);
        return;
    }
}

void AggregateMoveMember(HWND page, PanelState* st, int dev_idx,
                                int delta) {
    if (!st || dev_idx < 0 || dev_idx >= st->m.n_devs || delta == 0) return;

    wchar_t hk[32], owner[80];
    DevHwKey(&st->m, dev_idx, hk, _countof(hk));
    if (!AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) return;

    wchar_t members[512];
    if (!AggregateMembersGet(owner, members, _countof(members))) return;

    // Split into keys so the swap is a swap rather than string surgery.
    wchar_t keys[EMUSBK_MAX_DESTINATIONS][64];
    int n = 0;
    {
        const wchar_t* p = members;
        while (*p && n < EMUSBK_MAX_DESTINATIONS) {
            const wchar_t* e = wcschr(p, L',');
            const size_t len = e ? (size_t)(e - p) : wcslen(p);
            if (len > 0 && len < _countof(keys[0])) {
                wmemcpy(keys[n], p, len);
                keys[n][len] = L'\0';
                n++;
            }
            if (!e) break;
            p = e + 1;
        }
    }

    int at = -1;
    for (int i = 0; i < n; i++) {
        if (_wcsicmp(keys[i], hk) == 0) { at = i; break; }
    }
    if (at < 0) return;
    const int to = at + delta;
    if (to < 0 || to >= n) return;              // already at the end

    // NO CONFIRMATION. Reordering renumbers the aggregate's ASIO
    // channels, which is worth knowing - but a Yes/No on every click
    // makes sorting three members into order a six-dialog chore, and a
    // prompt people learn to dismiss has stopped warning anyone. The
    // consequence lives in the buttons' tooltips instead, where it is
    // readable BEFORE the click rather than in the way of it.
    (void)page;

    {
        wchar_t tmp[64];
        wcsncpy_s(tmp, _countof(tmp), keys[at], _TRUNCATE);
        wcsncpy_s(keys[at], _countof(keys[0]), keys[to], _TRUNCATE);
        wcsncpy_s(keys[to], _countof(keys[0]), tmp, _TRUNCATE);
    }

    wchar_t rebuilt[512];
    rebuilt[0] = L'\0';
    for (int i = 0; i < n; i++) {
        if (i) wcsncat_s(rebuilt, _countof(rebuilt), L",", _TRUNCATE);
        wcsncat_s(rebuilt, _countof(rebuilt), keys[i], _TRUNCATE);
    }

    // THE MASTER STAYS WITH ITS DEVICE - a move changes channels, not
    // the clock. A record with no Master meant "the first member", so
    // that is named before the move rather than after it.
    wchar_t master[64];
    AggregateMasterGet(owner, master, _countof(master));
    if (!master[0]) {
        const wchar_t* e = wcschr(members, L',');
        const size_t len = e ? (size_t)(e - members) : wcslen(members);
        if (len > 0 && len < _countof(master)) {
            wmemcpy(master, members, len);
            master[len] = L'\0';
        }
    }
    AggregateMembersSet(&st->m, owner, rebuilt, master);

    // REPOPULATE, or nothing on screen moves - the indents and the
    // "<name> 3/4" labels are all computed while the rows are built.
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
    // THE SELECTION FOLLOWS THE MEMBER, so a second click carries on
    // from where the first left off. `hk` is the key read at the top,
    // which is exactly the identity that just moved.
    DevListSelectByHwKey(st, hk);
}

// Make a member the clock master, WHERE IT IS.
//
// The master and the order are separate settings (owner, 2026-10-19):
// this writes Master and leaves the channels alone, so a DAW project
// keeps every track where it was.
void AggregateMakeMaster(HWND page, PanelState* st, int dev_idx) {
    (void)page;
    if (!st || dev_idx < 0 || dev_idx >= st->m.n_devs) return;
    wchar_t hk[32], owner[80], members[512];
    DevHwKey(&st->m, dev_idx, hk, _countof(hk));
    if (!AggregateOwnerOf(&st->m, hk, owner, _countof(owner))) return;
    if (!AggregateMembersGet(owner, members, _countof(members))) return;
    AggregateMembersSet(&st->m, owner, members, hk);
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
    DevListSelectByHwKey(st, hk);
}

void AggregateSetClock(PanelState* st, int ai, int choice) {
    if (!st || ai < 0 || ai >= st->m.n_aggregates) return;

    wchar_t members[512];
    if (!AggregateMembersGet(st->m.aggregates[ai].name, members,
                             _countof(members))) {
        return;
    }

    // Two choices: the software clock, or a hardware one. Hardware keeps
    // the member already named (the master is its own setting, owner
    // 2026-10-19); coming from software it starts on the first member,
    // and Master on the Devices tab picks another.
    wchar_t value[64];
    value[0] = L'\0';
    if (choice == 0) {
        wcsncpy_s(value, _countof(value), L"software", _TRUNCATE);
    } else {
        AggregateMasterGet(st->m.aggregates[ai].name, value, _countof(value));
        if (_wcsicmp(value, L"software") == 0) value[0] = L'\0';
    }
    if (!value[0]) {
        const wchar_t* e = wcschr(members, L',');
        const size_t len = e ? (size_t)(e - members) : wcslen(members);
        if (len > 0 && len < _countof(value)) {
            wmemcpy(value, members, len);
            value[len] = L'\0';
        }
    }
    if (!value[0]) return;

    // Members unchanged - only the Master value moves.
    AggregateMembersSet(&st->m, st->m.aggregates[ai].name, members, value);

    // REPOPULATE, or nothing on screen moves.
    //
    // The members' labels are composed while the rows are built, so
    // writing the registry alone changes the audio - the
    // hub and the endpoint both re-read within half a second - while
    // the list keeps showing the old clock. The same missing pair of
    // calls that made a new aggregate look half-applied.
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
}

// Take selected devices OUT of the aggregate they belong to.
//
// An aggregate of one is not an aggregate, so dropping to fewer than
// two members dissolves it rather than leaving a bundle that bundles
// nothing.
void AggregateLeave(HWND page, PanelState* st) {
    if (!st) return;
    int sel[MAX_DEVS];
    const int n_sel = DevListSelected(st, sel, MAX_DEVS);
    if (n_sel <= 0) return;

    // All the selected devices must belong to the SAME aggregate -
    // otherwise "remove from aggregate" would silently mean two
    // different things at once.
    wchar_t owner[80];
    owner[0] = L'\0';
    for (int i = 0; i < n_sel; i++) {
        wchar_t hk[32], o[80];
        DevHwKey(&st->m, sel[i], hk, _countof(hk));
        if (!AggregateOwnerOf(&st->m, hk, o, _countof(o))) return;
        if (!owner[0]) wcsncpy_s(owner, _countof(owner), o, _TRUNCATE);
        else if (_wcsicmp(owner, o) != 0) return;
    }

    wchar_t members[512];
    if (!AggregateMembersGet(owner, members, _countof(members))) return;

    // Rebuild the list without them, keeping the order of the rest -
    // that order is the aggregate's channel order.
    wchar_t kept[512];
    kept[0] = L'\0';
    int n_kept = 0;
    const wchar_t* p = members;
    while (*p) {
        wchar_t tok[64];
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len < _countof(tok)) {
            wmemcpy(tok, p, len);
            tok[len] = L'\0';
            int dropped = 0;
            for (int i = 0; i < n_sel && !dropped; i++) {
                wchar_t hk[32];
                DevHwKey(&st->m, sel[i], hk, _countof(hk));
                if (_wcsicmp(hk, tok) == 0) dropped = 1;
            }
            if (!dropped) {
                if (kept[0]) wcsncat_s(kept, _countof(kept), L",", _TRUNCATE);
                wcsncat_s(kept, _countof(kept), tok, _TRUNCATE);
                n_kept++;
            }
        }
        if (!e) break;
        p = e + 1;
    }

    if (n_kept < 2) {
        for (int a = 0; a < st->m.n_aggregates; a++) {
            if (_wcsicmp(st->m.aggregates[a].name, owner) == 0) {
                AggregateRemove(page, st, a);
                return;
            }
        }
        return;
    }

    // The clock master may have just left. Hand it to the first
    // survivor rather than leaving the aggregate pointing at a device
    // it no longer contains. "software" is a mode, not a member: it
    // stays, or a member leaving a software aggregate of 0404s would
    // switch it to hardware sync.
    wchar_t master[64];
    wchar_t key[256];
    swprintf(key, _countof(key), EMUSBK_REG_AGGREGATES_W L"\\%s", owner);
    if (!EmuSettingsGetString(EMU_SETTINGS_USER, key, L"Master", master, _countof(master)) ||
        (_wcsicmp(master, L"software") != 0 && !AggregateListHas(kept, master))) {
        const wchar_t* e = wcschr(kept, L',');
        const size_t len = e ? (size_t)(e - kept) : wcslen(kept);
        if (len < _countof(master)) {
            wmemcpy(master, kept, len);
            master[len] = L'\0';
        }
    }

    AggregateMembersSet(&st->m, owner, kept, master);
    PanelDevicesEnumerate(st);
    DevListPopulate(st);
}
