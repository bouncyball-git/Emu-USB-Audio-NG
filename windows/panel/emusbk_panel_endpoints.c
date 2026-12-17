// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_endpoints.c — virtual endpoints: the dialogs and the elevated slot writes.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"

// =====================================================================
// Add / Rename / Delete virtual endpoints, and Reset routing.
//
// The model side - the slot pool and its counts, the name rules, the
// batch names, the routing purge / rename / reset - is in
// model/emusbk_model.c. What stays here is the Win32 half: the dialogs,
// and the slot WRITES, which on Windows are an elevated `reg add` (the
// slots are HKLM) followed by regsvr32 so the ASIO entries follow.
// =====================================================================

// Validate a user-entered name, wording the model's verdict.
int ValidateVirtualName(HWND parent, const wchar_t* name, PanelState* st) {
    const wchar_t* msg;
    switch (VirtualNameCheck(&st->m, name)) {
    case EMU_NAME_OK:       return 1;
    case EMU_NAME_EMPTY:    msg = L"Name cannot be empty."; break;
    case EMU_NAME_TOO_LONG: msg = L"Name too long (max 64 characters)."; break;
    case EMU_NAME_BAD_CHAR: msg = L"Name contains an invalid character.\n\n"
                                  L"Not allowed: \\ / \" & | ^ < > % ! or control "
                                  L"characters."; break;
    case EMU_NAME_RESERVED: msg = L"This name is reserved: MixerOut, MixerIn, hw_*, "
                                  L"agg_*, the devices' names such as \"0404 (1)\", "
                                  L"and names ending in \"(emusbk)\"."; break;
    default:                msg = L"An endpoint or aggregate with this name already "
                                  L"exists."; break;
    }
    MessageBoxW(parent, msg, L"Add virtual", MB_OK | MB_ICONWARNING);
    return 0;
}

// Kind currently chosen in the Type combo.
//
// Read from the CONTROL rather than from ctx, so every consumer sees the
// same answer at the same instant. The availability count, the preview
// clamp, the Count field's clamp and the OK validation all depend on it,
// and a copy kept in ctx would be one edge behind the one that matters.
static int AddDlgSelectedKind(HWND hDlg) {
    HWND cb = GetDlgItem(hDlg, IDC_TYPE_COMBO);
    if (!cb) return EMU_SLOT_VIRTUAL;
    const int sel = (int)SendMessageW(cb, CB_GETCURSEL, 0, 0);
    if (sel == CB_ERR) return EMU_SLOT_VIRTUAL;
    const LRESULT data = SendMessageW(cb, CB_GETITEMDATA, sel, 0);
    if (data == ADD_KIND_VAUX) return ADD_KIND_VAUX;
    return (data == EMU_SLOT_BRIDGE) ? EMU_SLOT_BRIDGE : EMU_SLOT_VIRTUAL;
}

// How many more of `kind` may be made. A Vaux takes no slot: its own
// ceiling, less the ones there are (`m` may be NULL: none counted).
static int AddDlgCreatable(const EmuModel* m, int kind) {
    if (kind == ADD_KIND_VAUX) {
        const int left = EMUSBK_MAX_VAUX - (m ? m->n_vaux : 0);
        return left > 0 ? left : 0;
    }
    return CountCreatableOfKind(kind);
}

// A VAUX is made one at a time, its Player and output in the dialog
// that follows (emusbk_panel_vaux.c): Count does not apply, and OK
// says it leads on.
static void AddDlgRefreshVaux(HWND hDlg, const EmuModel* m) {
    const int net = AddDlgSelectedKind(hDlg) == ADD_KIND_VAUX;
    if (net) SetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, 1, FALSE);
    EnableWindow(GetDlgItem(hDlg, IDC_AMOUNT_EDIT), !net);
    SetDlgItemTextW(hDlg, IDOK, net ? L"Next \x203A" : L"OK");
    if (!net) return;
    wchar_t avail[40];
    swprintf(avail, _countof(avail), L"of %d", AddDlgCreatable(m, ADD_KIND_VAUX));
    SetDlgItemTextW(hDlg, IDC_AMOUNT_AVAIL, avail);
    SetDlgItemTextW(hDlg, IDC_AMOUNT_HINT,
                    L"Vaux: audio outside the suite - a device of this computer, or a "
                    L"Netplay on another - both ways.");
    EnableWindow(GetDlgItem(hDlg, IDOK), AddDlgCreatable(m, ADD_KIND_VAUX) > 0);
}

// The two per-kind facts the dialog shows, in one place so the label and
// the preview cannot disagree.
static void AddDlgRefreshForKind(HWND hDlg) {
    const int kind = AddDlgSelectedKind(hDlg);
    // A bridge needs its driver, which is an optional part of the install
    // (EmuBridgeAvailable). The type stays LISTED so the option is not a
    // mystery, but it says why it cannot be used and OK is greyed while
    // it is selected - the dialog never accepts what cannot be made.
    const int no_driver = (kind == EMU_SLOT_BRIDGE) && !EmuBridgeAvailable();
    wchar_t avail[40];
    swprintf(avail, _countof(avail), L"of %d slots",
             CountFreePoolSlots());
    SetDlgItemTextW(hDlg, IDC_AMOUNT_AVAIL, avail);
    SetDlgItemTextW(hDlg, IDC_AMOUNT_HINT,
        no_driver
            ? L"Bridge: driver not installed \x2014 re-run setup to add it."
        : kind == EMU_SLOT_BRIDGE
            ? L"Bridge: a Windows audio device, in and out of the mixer."
            : L"Virtual ASIO: appears in DAW driver lists.");
    HWND ok = GetDlgItem(hDlg, IDOK);
    if (ok) EnableWindow(ok, !no_driver);
}

// Show exactly what OK will create. A rule stated in prose ("more than
// one appends a number, continuing from the highest already in use")
// makes the reader simulate it; the names themselves do not.
static void AddVirtualUpdatePreview(HWND hDlg, AddVirtualDlgCtx* ctx) {
    wchar_t typed[120] = L"";
    GetDlgItemTextW(hDlg, IDC_NAME_EDIT, typed, _countof(typed));
    size_t len = wcslen(typed);
    while (len > 0 && (typed[len-1] == L' ' || typed[len-1] == L'\t')) {
        typed[--len] = L'\0';
    }

    BOOL got = FALSE;
    int count = (int)GetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, &got, FALSE);
    if (!got || count < 1) count = 1;

    // Clamp to what can actually be created BEFORE previewing. The field
    // itself is only corrected when focus leaves it, so mid-typing it can
    // hold 40 with 27 slots free — and a preview that promised 40
    // endpoints would be describing something that cannot happen.
    const int kind = AddDlgSelectedKind(hDlg);
    if (kind == ADD_KIND_VAUX) {
        wchar_t out[220];
        if (AddDlgCreatable((ctx && ctx->st) ? &ctx->st->m : NULL, kind) < 1) {
            swprintf(out, _countof(out), L"Creates: nothing \x2014 all %d Vaux "
                     L"exist.", EMUSBK_MAX_VAUX);
        } else {
            swprintf(out, _countof(out), L"Creates: %s \x2014 its far side is set next.",
                     typed[0] ? typed : L"\x2014");
        }
        SetDlgItemTextW(hDlg, IDC_AMOUNT_HINT2, out);
        return;
    }
    if (kind == EMU_SLOT_BRIDGE && !EmuBridgeAvailable()) {
        SetDlgItemTextW(hDlg, IDC_AMOUNT_HINT2,
                        L"Creates: nothing \x2014 the bridge driver is not "
                        L"installed.");
        return;
    }
    const int freeslots = CountCreatableOfKind(kind);
    if (count > freeslots) count = freeslots;
    if (count < 1) {
        SetDlgItemTextW(hDlg, IDC_AMOUNT_HINT2,
                        L"Creates: nothing \x2014 no endpoint slots free.");
        return;
    }

    wchar_t names[MAX_VIRT_SLOTS][80];
    int n = VirtualBatchNames((ctx && ctx->st) ? &ctx->st->m : NULL, typed, count,
                              names, MAX_VIRT_SLOTS);

    wchar_t out[220];
    if (n <= 0) {
        wcscpy_s(out, _countof(out), L"Creates: \x2014");
    } else if (n == 1) {
        swprintf(out, _countof(out), L"Creates: %s", names[0]);
    } else if (n == 2) {
        swprintf(out, _countof(out), L"Creates: %s, %s  (2 endpoints)",
                 names[0], names[1]);
    } else {
        // First two and the last: enough to show the pattern AND where
        // it stops, which is the pair of facts the count decides.
        swprintf(out, _countof(out),
                 L"Creates: %s, %s \x2026 %s  (%d endpoints)",
                 names[0], names[1], names[n - 1], n);
    }
    SetDlgItemTextW(hDlg, IDC_AMOUNT_HINT2, out);
}

static INT_PTR CALLBACK AddVirtualDlgProc(HWND hDlg, UINT msg,
                                           WPARAM wp, LPARAM lp) {
    AddVirtualDlgCtx* ctx =
        (AddVirtualDlgCtx*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG:
        ctx = (AddVirtualDlgCtx*)lp;
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)ctx);
        // Suggest the next available default name. The user can overwrite -
        // this just gives a short, sane starting point. "Vasio" (Virtual
        // ASIO) marks these as virtual emusbk endpoints, distinct from the
        // hardware "(emusbk)" entries, while keeping the name compact.
        {
            wchar_t suggested[80];
            VirtualSuggestName((ctx && ctx->st) ? &ctx->st->m : NULL, EMU_SLOT_VIRTUAL,
                               suggested, _countof(suggested));
            SetDlgItemTextW(hDlg, IDC_NAME_EDIT, suggested);
            SetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, 1, FALSE);
            SendDlgItemMessageW(hDlg, IDC_AMOUNT_EDIT, EM_SETLIMITTEXT, 2, 0);
            // Capped in the CONTROL, not checked on OK: a field that
            // simply stops accepting characters says what the limit is
            // without an error box, and the value can never be too long
            // by the time anything reads it.
            SendDlgItemMessageW(hDlg, IDC_NAME_EDIT, EM_SETLIMITTEXT,
                                EMU_ENDPOINT_NAME_MAX, 0);
            // Show the ceiling before anything is typed, so the clamp
            // below is a confirmation rather than a surprise.
            // "of N available", beside the amount field. The ceiling
            // belongs to the SLOT POOL, not to the name — endpoints come
            // from a fixed set of MAX_VIRT_SLOTS CLSIDs and every one
            // consumes a slot whatever it is called — so it reads next
            // to the number it limits, not next to the name.
            {
                // Type first: the availability count and the default name
                // both depend on it, so it has to exist before either is
                // written.
                HWND cb = GetDlgItem(hDlg, IDC_TYPE_COMBO);
                if (cb) {
                    int i = (int)SendMessageW(cb, CB_ADDSTRING, 0,
                                              (LPARAM)EmuLoc_W(L"Virtual ASIO endpoint"));
                    SendMessageW(cb, CB_SETITEMDATA, i, EMU_SLOT_VIRTUAL);
                    i = (int)SendMessageW(cb, CB_ADDSTRING, 0,
                                          (LPARAM)EmuLoc_W(EmuBridgeAvailable()
                                              ? L"Bridge (Windows audio)"
                                              : L"Bridge (not installed)"));
                    SendMessageW(cb, CB_SETITEMDATA, i, EMU_SLOT_BRIDGE);
                    // The third (owner, 2026-11-02, the Vaux; a Vaux
                    // since 2026-12-05): audio outside the suite.
                    i = (int)SendMessageW(cb, CB_ADDSTRING, 0,
                                          (LPARAM)EmuLoc_W(L"Vaux (outside audio)"));
                    SendMessageW(cb, CB_SETITEMDATA, i, ADD_KIND_VAUX);
                    SendMessageW(cb, CB_SETCURSEL, 0, 0);
                }
                AddDlgRefreshForKind(hDlg);
                AddDlgRefreshVaux(hDlg, (ctx && ctx->st) ? &ctx->st->m : NULL);
            }
            // Pre-select the suggestion so typing replaces it.
            SendDlgItemMessageW(hDlg, IDC_NAME_EDIT, EM_SETSEL, 0, -1);
            SetFocus(GetDlgItem(hDlg, IDC_NAME_EDIT));
        }
        AddVirtualUpdatePreview(hDlg, ctx);
        return FALSE;   // we set focus ourselves

    case WM_COMMAND:
        if (!ctx) return FALSE;
        // Correct the amount when the field is left, not while typing.
        // Clamping on every keystroke rewrites the value under the
        // cursor — typing "30" with 22 free would flip to "22" the
        // instant the second digit landed, which reads as the control
        // fighting you. On leave, with the maximum shown in the label,
        // it is expected.
        // Keep the preview in step with either field as it is typed.
        // TYPE CHANGED: everything downstream of it has to move together
        // - the availability ceiling, the wording, the suggested name and
        // the preview. Doing any of them later, or not at all, leaves the
        // dialog describing the other kind.
        if (LOWORD(wp) == IDC_TYPE_COMBO && HIWORD(wp) == CBN_SELCHANGE) {
            const int kind = AddDlgSelectedKind(hDlg);
            const EmuModel* dm = (ctx && ctx->st) ? &ctx->st->m : NULL;
            AddDlgRefreshForKind(hDlg);
            AddDlgRefreshVaux(hDlg, dm);

            // Re-suggest the default name, but ONLY while the user has
            // not typed their own. Overwriting a typed name because the
            // type changed would throw away work they did deliberately.
            wchar_t typed[120] = L"";
            GetDlgItemTextW(hDlg, IDC_NAME_EDIT, typed, _countof(typed));
            if (VirtualNameIsSuggestion(typed)) {
                wchar_t sug[80];
                if (kind == ADD_KIND_VAUX) VauxSuggestName(dm, sug, _countof(sug));
                else VirtualSuggestName(dm, kind, sug, _countof(sug));
                SetDlgItemTextW(hDlg, IDC_NAME_EDIT, sug);
            }

            // Clamp now rather than at kill-focus: switching to a kind
            // with a lower ceiling can leave a count that is already
            // impossible, and the preview would describe it.
            BOOL got = FALSE;
            int v = (int)GetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, &got, FALSE);
            int lim = AddDlgCreatable(dm, kind);
            if (lim < 1) lim = 1;
            if (!got || v < 1) v = 1;
            if (v > lim) SetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, (UINT)lim, FALSE);

            AddVirtualUpdatePreview(hDlg, ctx);
            return TRUE;
        }
        if (HIWORD(wp) == EN_CHANGE &&
            (LOWORD(wp) == IDC_NAME_EDIT || LOWORD(wp) == IDC_AMOUNT_EDIT)) {
            AddVirtualUpdatePreview(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_AMOUNT_EDIT && HIWORD(wp) == EN_KILLFOCUS) {
            BOOL ok = FALSE;
            int v = (int)GetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, &ok, FALSE);
            int lim = AddDlgCreatable(ctx->st ? &ctx->st->m : NULL,
                                      AddDlgSelectedKind(hDlg));
            if (lim < 1) lim = 1;
            if (!ok || v < 1) v = 1;
            if (v > lim) v = lim;
            SetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, (UINT)v, FALSE);
            AddVirtualUpdatePreview(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            wchar_t buf[120];
            GetDlgItemTextW(hDlg, IDC_NAME_EDIT, buf, _countof(buf));
            // Trim trailing whitespace.
            size_t len = wcslen(buf);
            while (len > 0 && (buf[len-1] == L' ' || buf[len-1] == L'\t')) {
                buf[--len] = L'\0';
            }
            BOOL got = FALSE;
            int amount = (int)GetDlgItemInt(hDlg, IDC_AMOUNT_EDIT,
                                            &got, FALSE);
            if (!got || amount < 1) amount = 1;
            // Clamp to what is actually free, not to the 32 ceiling.
            // Asking for more than exists is an ordinary thing to do —
            // "give me as many as you can" — so it is corrected rather
            // than refused. The clamp IS announced: quietly creating 5
            // when 20 were asked for is the kind of silent shortfall
            // that gets mistaken for a fault.
            const int kind = AddDlgSelectedKind(hDlg);
            if (kind == ADD_KIND_VAUX) {
                if (AddDlgCreatable(&ctx->st->m, kind) < 1) {
                    wchar_t warn[160];
                    swprintf(warn, _countof(warn), L"All %d Vaux exist. Delete "
                             L"one before adding another.", EMUSBK_MAX_VAUX);
                    MessageBoxW(hDlg, warn, L"Add endpoint", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                // The name is checked by the next dialog, under the
                // Vaux's own rule (VauxNameCheck).
                wcsncpy_s(ctx->out_name, _countof(ctx->out_name), buf, _TRUNCATE);
                ctx->out_amount = 1;
                ctx->out_kind   = kind;
                ctx->accepted   = 1;
                EndDialog(hDlg, IDOK);
                return TRUE;
            }
            if (kind == EMU_SLOT_BRIDGE && !EmuBridgeAvailable()) {
                MessageBoxW(hDlg,
                            L"The system-audio bridge driver is not "
                            L"installed, so a bridge cannot be created.\n\n"
                            L"Run setup again and choose \"System-audio "
                            L"bridge\".",
                            L"Add endpoint", MB_OK | MB_ICONINFORMATION);
                return TRUE;   // stay open
            }
            const int freeslots = CountCreatableOfKind(kind);
            if (freeslots <= 0) {
                // Two different exhaustions, and saying which one matters:
                // the slot pool is shared, but bridges have their own
                // lower ceiling, so "all 32 slots are in use" would be a
                // lie when 20 are free and you already have 8 bridges.
                wchar_t warn[220];
                // The pool is PARTITIONED, so only this kind's own range
                // can be the blocker - deleting an endpoint of the other
                // kind would not help, and saying "all 32 slots are in
                // use" when 20 are free would be a lie. Name the range
                // and the remedy that actually works.
                if (kind == EMU_SLOT_BRIDGE) {
                    swprintf(warn, _countof(warn),
                             L"All %d bridges are in use. Delete a bridge "
                             L"before adding another, or add a virtual "
                             L"ASIO endpoint instead.",
                             EMUSBK_MAX_BRIDGES);
                } else {
                    swprintf(warn, _countof(warn),
                             L"All %d virtual ASIO endpoints are in use. "
                             L"Delete one before adding another, or add a "
                             L"bridge instead.",
                             EMUSBK_MAX_VIRTUALS);
                }
                MessageBoxW(hDlg, warn, L"Add endpoint",
                            MB_OK | MB_ICONWARNING);
                return TRUE;   // stay open
            }
            if (amount > freeslots) {
                wchar_t warn[220];
                swprintf(warn, _countof(warn),
                         L"Only %d more %s can be created.\n\n"
                         L"The amount has been reduced to %d.",
                         freeslots,
                         kind == EMU_SLOT_BRIDGE
                             ? L"bridges" : L"virtual ASIO endpoints",
                         freeslots);
                MessageBoxW(hDlg, warn, L"Add endpoint",
                            MB_OK | MB_ICONINFORMATION);
                amount = freeslots;
                SetDlgItemInt(hDlg, IDC_AMOUNT_EDIT, (UINT)amount, FALSE);
            }
            if (amount == 1 && !ValidateVirtualName(hDlg, buf, ctx->st)) {
                return TRUE;   // stay open
            }
            if (amount > 1 && buf[0] == L'\0') {
                MessageBoxW(hDlg, L"Enter a name to number from.",
                            L"Add endpoint", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            // A BATCH IS CHECKED NAME BY NAME (audit 2 EP1). It does not use
            // the typed text verbatim - it numbers from it - and this used
            // to say the numbered names "are checked as they are generated",
            // which nothing did: a stem with a quote or an ampersand went
            // straight into the elevated `reg add`, and so did a box's name,
            // an aggregate's, or a name past 64 characters once numbered.
            // The same names AddVirtualAction will create, by the same rule
            // a single name meets; the dialog stays open on the first that
            // fails.
            if (amount > 1) {
                wchar_t names[MAX_VIRT_SLOTS][80];
                const int nn = VirtualBatchNames(&ctx->st->m, buf, amount,
                                                 names, MAX_VIRT_SLOTS);
                if (nn <= 0) {
                    MessageBoxW(hDlg, L"A numbered batch needs a name that is "
                                L"not all digits.", L"Add endpoint",
                                MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                for (int i = 0; i < nn; i++) {
                    if (!ValidateVirtualName(hDlg, names[i], ctx->st)) return TRUE;
                }
            }
            wcsncpy_s(ctx->out_name, _countof(ctx->out_name), buf, _TRUNCATE);
            ctx->out_amount = amount;
            ctx->out_kind   = kind;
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

// Forward decl — defined further down with the matrix WndProc.
void MatrixUpdateScrollbars(HWND hwnd);

// Re-enumerate virtuals + reload routing + repaint matrix. Called after
// any successful Add or Delete.
void OnVirtualsChanged(PanelState* st) {
    VirtualsEnumerate(&st->m);
    RoutingLoadAll(&st->m);
    // The previously-selected row may no longer correspond to the same
    // virtual after add/delete; clear the selection to be safe.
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

void AddVirtualAction(HWND page, PanelState* st) {
    // Refuse to even open the dialog only when NEITHER kind can be
    // created. Checking one kind here would block the other for no
    // reason, and the dialog itself reports the per-kind ceiling with
    // the remedy attached.
    if (CountCreatableOfKind(EMU_SLOT_VIRTUAL) <= 0 &&
        CountCreatableOfKind(EMU_SLOT_BRIDGE)  <= 0 &&
        AddDlgCreatable(&st->m, ADD_KIND_VAUX) <= 0) {
        MessageBoxW(page,
                    L"All endpoint slots are in use. Delete an endpoint "
                    L"before adding another.",
                    L"Add endpoint", MB_OK | MB_ICONWARNING);
        return;
    }

    AddVirtualDlgCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(page, GWLP_HINSTANCE);
    INT_PTR rc = DialogBoxParamW(hInst,
        MAKEINTRESOURCEW(IDD_DLG_ADD_VIRTUAL), page,
        AddVirtualDlgProc, (LPARAM)&ctx);
    if (rc != IDOK || !ctx.accepted || !ctx.out_name[0]) return;

    // A VAUX: its Player and output next, in its own dialog. No slot,
    // no registration - none of what follows applies.
    if (ctx.out_kind == ADD_KIND_VAUX) {
        VauxDialog(page, st, NULL, ctx.out_name);
        return;
    }

    // Locate the DLL once — needed for the regsvr32 portion of the
    // elevated command. Cached on PanelState for both Add and Delete.
    // After the dialog: a Vaux needs none of it.
    if (!st->asio_dll_path[0]) {
        if (!ResolveAsioDllPath(st->asio_dll_path,
                                _countof(st->asio_dll_path))) {
            MessageBoxW(page,
                        L"Could not locate emusbk_asio.dll.\n"
                        L"Run install.ps1 elevated to register the ASIO driver.",
                        L"Add virtual", MB_OK | MB_ICONERROR);
            return;
        }
    }

    const int amount = ctx.out_amount > 0 ? ctx.out_amount : 1;

    // Work out the names to create.
    //
    // Amount 1 uses the typed text verbatim — asking for one "Talkback"
    // should not produce "Talkback1". Above that, the trailing digits of
    // the typed name are a HINT, not part of the stem: "Vasio7" and
    // "Vasio" both mean the Vasio family, and numbering continues from
    // the highest member that already exists rather than restarting and
    // colliding.
    wchar_t names[MAX_VIRT_SLOTS][80];
    int n_names = VirtualBatchNames(&st->m, ctx.out_name, amount,
                                    names, MAX_VIRT_SLOTS);
    if (n_names <= 0) {
        MessageBoxW(page,
                    L"A numbered batch needs a name that is not all "
                    L"digits.", L"Add virtual", MB_OK | MB_ICONWARNING);
        return;
    }
    // THE NAMES THAT GO ON THE ELEVATED COMMAND LINE are checked here, at
    // the last moment, whatever the dialog did (audit 2 EP1): a name that
    // breaks the quoting must never reach `cmd.exe` running as
    // administrator.
    for (int i = 0; i < n_names; i++) {
        if (!ValidateVirtualName(page, names[i], st)) return;
    }

    // Collect the slots to fill. The dialog already clamped the amount
    // to the free count, so this normally finds exactly enough; the
    // clamp here only covers a slot being taken in between (another
    // panel instance, a hand edit) and keeps the batch consistent with
    // the names it actually creates.
    // PREFERRED RANGE FIRST, then anywhere free.
    //
    // The partition keeps the table tidy and self-describing in the
    // normal case, but it is not allowed to cost you an endpoint the
    // ceiling says you may have: a legacy virtual sitting below slot 8
    // would otherwise reduce your bridges to seven. Those are left where
    // they are rather than moved - moving one changes its CLSID
    // underneath any DAW project that saved it.
    int free_slots[MAX_VIRT_SLOTS];
    int n_free = VirtualFreeSlotsForKind(ctx.out_kind, n_names,
                                         free_slots, MAX_VIRT_SLOTS);
    if (n_free <= 0) {
        MessageBoxW(page, L"No free virtual slots.",
                    L"Add virtual", MB_OK | MB_ICONWARNING);
        return;
    }
    if (n_free < n_names) n_names = n_free;

    // One elevated command for the batch — a UAC prompt per endpoint
    // would be unusable. && before regsvr32 so a failed write does not
    // re-register a half-built set.
    wchar_t cmd[8192];
    int o = swprintf(cmd, _countof(cmd), L"/c ");
    for (int i = 0; i < n_names && o > 0; i++) {
        const int need = 300 + MAX_PATH;   // Name + Kind + a bridge's node create
        if (o + need >= (int)_countof(cmd)) {
            MessageBoxW(page,
                        L"Too many endpoints to create in one go. "
                        L"Add them in smaller batches.",
                        L"Add virtual", MB_OK | MB_ICONWARNING);
            return;
        }
        // Name AND Kind, in that order, in one elevated batch.
        //
        // Kind is written even for a virtual, rather than left absent
        // to mean the same thing: a slot with an explicit Kind can be
        // read the same way by everything, and a value that is only
        // sometimes present is how "absent means X" quietly becomes
        // two rules. Slots created before bridges existed still read
        // as virtual, which is why the DEFAULT stays virtual.
        o += swprintf(cmd + o, _countof(cmd) - o,
                      L"reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
                      L"/v Name /t REG_SZ /d \"%s\" /f && "
                      L"reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
                      L"/v Kind /t REG_DWORD /d %d /f && ",
                      free_slots[i], names[i],
                      free_slots[i], ctx.out_kind);
        // A bridge is also a DEVICE NODE, created here so the endpoint
        // exists the moment the slot does. Failure stops the batch before
        // regsvr32, leaving neither a slot without a node nor the reverse.
        if (ctx.out_kind == EMU_SLOT_BRIDGE) {
            wchar_t helper[MAX_PATH];
            BridgeDevHelperPath(helper, _countof(helper));
            o += swprintf(cmd + o, _countof(cmd) - o,
                          L"\"%s\" create \"%s\" && ", helper, names[i]);
        }
    }
    swprintf(cmd + o, _countof(cmd) - o, L"regsvr32 /s \"%s\"",
             st->asio_dll_path);

    // Re-read whatever the outcome (audit 2 EP2): a batch that failed part
    // way has still made the slots before the failure, and the panel shows
    // the table as it is. Nothing here moves or purges, so nothing waits
    // on the verdict - RunElevatedCmd has reported a failure itself.
    (void)RunElevatedCmd(page, cmd);
    OnVirtualsChanged(st);
}

// How many VIRTUAL rows are selected - slots: a Vasio or a bridge.
// Hardware rows and Mixer Out can be highlighted but never deleted, so they
// do not count, nor does a Vaux, which is no slot (its row selects it
// as a Vaux, MatrixSelNetCol).
int MatrixSelectedVirtuals(const PanelState* st) {
    if (!st) return 0;
    int n = 0;
    for (int r = 1; r <= st->m.n_virtuals &&
                    r < (int)_countof(st->matrix_row_sel); r++) {
        if (st->matrix_row_sel[r] && st->m.virtuals[r - 1].slot_idx >= 0) n++;
    }
    return n;
}

// Rename dialog. Shares AddVirtualDlgCtx: out_name arrives holding the
// CURRENT name and leaves holding the new one.
INT_PTR CALLBACK RenameVirtualDlgProc(HWND hDlg, UINT msg,
                                             WPARAM wp, LPARAM lp) {
    AddVirtualDlgCtx* ctx =
        (AddVirtualDlgCtx*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG:
        ctx = (AddVirtualDlgCtx*)lp;
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)ctx);
        SendDlgItemMessageW(hDlg, IDC_NAME_EDIT, EM_SETLIMITTEXT,
                            EMU_ENDPOINT_NAME_MAX, 0);
        SetDlgItemTextW(hDlg, IDC_NAME_EDIT, ctx->out_name);
        SendDlgItemMessageW(hDlg, IDC_NAME_EDIT, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(hDlg, IDC_NAME_EDIT));
        return FALSE;   // focus set here

    case WM_COMMAND:
        if (!ctx) return FALSE;
        if (LOWORD(wp) == IDOK) {
            wchar_t buf[120];
            GetDlgItemTextW(hDlg, IDC_NAME_EDIT, buf, _countof(buf));
            size_t len = wcslen(buf);
            while (len > 0 && (buf[len-1] == L' ' || buf[len-1] == L'\t')) {
                buf[--len] = L'\0';
            }
            // Unchanged is a no-op, not an error — and it must skip the
            // in-use check, which would otherwise reject the endpoint's
            // own current name.
            if (_wcsicmp(buf, ctx->out_name) == 0) {
                EndDialog(hDlg, IDCANCEL);
                return TRUE;
            }
            if (!ValidateVirtualName(hDlg, buf, ctx->st)) return TRUE;
            wcsncpy_s(ctx->out_name, _countof(ctx->out_name), buf, _TRUNCATE);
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

void RenameVirtualAction(HWND page, PanelState* st) {
    // A selected VAUX: the button reads "Edit endpoint" and opens its
    // dialog - a Vaux is an address and an output as well as a name.
    if (MatrixSelNetCol(st) >= 0) {
        VauxEditAction(page, st);
        return;
    }
    // Exactly one virtual — a rename has a single target by nature, so
    // the button is only enabled for one and this is the backstop.
    if (MatrixSelectedVirtuals(st) != 1) return;
    int row = -1;
    for (int r = 1; r <= st->m.n_virtuals; r++) {
        if (st->matrix_row_sel[r] && st->m.virtuals[r - 1].slot_idx >= 0) { row = r; break; }
    }
    if (row < 1) return;

    const int slot = st->m.virtuals[row - 1].slot_idx;
    wchar_t oldn[80];
    wcsncpy_s(oldn, _countof(oldn), st->m.virtuals[row - 1].name, _TRUNCATE);

    if (!st->asio_dll_path[0]) {
        if (!ResolveAsioDllPath(st->asio_dll_path,
                                _countof(st->asio_dll_path))) {
            MessageBoxW(page, L"Could not locate emusbk_asio.dll.",
                        L"Rename virtual", MB_OK | MB_ICONERROR);
            return;
        }
    }

    AddVirtualDlgCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    wcsncpy_s(ctx.out_name, _countof(ctx.out_name), oldn, _TRUNCATE);
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(page, GWLP_HINSTANCE);
    INT_PTR rc = DialogBoxParamW(hInst,
        MAKEINTRESOURCEW(IDD_DLG_REN_VIRTUAL), page,
        RenameVirtualDlgProc, (LPARAM)&ctx);
    if (rc != IDOK || !ctx.accepted || !ctx.out_name[0]) return;
    if (_wcsicmp(ctx.out_name, oldn) == 0) return;   // unchanged

    wchar_t cmd[1024 + MAX_PATH];
    int o = swprintf(cmd, _countof(cmd),
        L"/c reg add \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\" "
        L"/v Name /t REG_SZ /d \"%s\" /f && ",
        slot, ctx.out_name);
    // A bridge's node carries its name too; the driver re-reads it on
    // the restart the helper performs, and the agent re-binds by it.
    if (VirtualSlotKind(slot) == EMU_SLOT_BRIDGE) {
        wchar_t helper[MAX_PATH];
        BridgeDevHelperPath(helper, _countof(helper));
        o += swprintf(cmd + o, _countof(cmd) - o,
                      L"\"%s\" rename \"%s\" \"%s\" && ",
                      helper, oldn, ctx.out_name);
    }
    swprintf(cmd + o, _countof(cmd) - o, L"regsvr32 /s \"%s\"",
             st->asio_dll_path);
    // Only once the SLOT took the new name (audit 2 EP2): doing it first
    // would move the routing onto a name that does not exist if UAC is
    // refused, and trusting the command's launch did the same when its
    // `reg add` failed.
    if (!RunElevatedCmd(page, cmd) && !VirtualSlotHolds(slot, ctx.out_name, -1)) {
        OnVirtualsChanged(st);
        return;
    }
    VirtualRenameState(oldn, ctx.out_name);

    st->matrix_selected_row = -1;
    st->matrix_sel_anchor   = -1;
    memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
    OnVirtualsChanged(st);
}

// =====================================================================
// A VASIO'S OWN SETTINGS (owner, 2026-11-02). Opened by a DAW's ASIO
// settings button (EMUSBK_PANEL_OPEN_ENDPOINT), the Router row's name and
// Open settings. Its buffer, in time - the box page's whole-millisecond
// steps - which its driver offers as the preferred size
// (EmuVirtualBufferFrames, one rule for both). A host that has it open is
// asked by the driver to restart with the new size.
// =====================================================================

// The box page's steps: 1, 2, 4, 8, 16, 32, 64 ms (EMU_VBUF_MS_MIN..MAX).
static const unsigned long kEpBufferMs[] = { 1, 2, 4, 8, 16, 32, 64 };

typedef struct {
    PanelState* st;
    wchar_t     name[80];
    int         rate;          // the rate the sizes are shown at
    unsigned long ms;          // what is stored: at open, then after each save
    int         force;
} EpSettingsCtx;

// Apply on an endpoint settings dialog (IDC_DLG_APPLY), on or greyed. A
// press that greys it would leave the focus nowhere: it goes to OK.
void DlgApplyEnable(HWND hDlg, int enable) {
    HWND b = GetDlgItem(hDlg, IDC_DLG_APPLY);
    if (!b) return;
    if (!enable && GetFocus() == b) {
        SendMessageW(hDlg, WM_NEXTDLGCTL, (WPARAM)GetDlgItem(hDlg, IDOK), TRUE);
    }
    EnableWindow(b, enable ? TRUE : FALSE);
}

// The page's choice: the buffer (0 = the default) and Offer only this size.
static void EpFormRead(HWND hDlg, unsigned long* ms, int* force) {
    const int sel = (int)SendDlgItemMessageW(hDlg, IDC_EPS_BUFFER, CB_GETCURSEL, 0, 0);
    const LRESULT d = sel >= 0
        ? SendDlgItemMessageW(hDlg, IDC_EPS_BUFFER, CB_GETITEMDATA, sel, 0) : 0;
    *ms    = (d > 0 && d <= EMU_VBUF_MS_MAX) ? (unsigned long)d : 0;
    *force = IsDlgButtonChecked(hDlg, IDC_EPS_FORCE) == BST_CHECKED;
}

static void EpApplySync(HWND hDlg, const EpSettingsCtx* ctx) {
    unsigned long ms;
    int force;
    EpFormRead(hDlg, &ms, &force);
    DlgApplyEnable(hDlg, ms != ctx->ms || force != ctx->force);
}

// OK and Apply: the choice saved when it differs from what is stored.
static void EpCommit(HWND hDlg, EpSettingsCtx* ctx) {
    unsigned long ms;
    int force;
    EpFormRead(hDlg, &ms, &force);
    if (ms == ctx->ms && force == ctx->force) return;
    if (!EndpointSettingsSet(ctx->name, ms, force)) {
        TrayNotify(ctx->st, L"Settings not saved",
                   L"The endpoint's settings could not be written.");
        return;
    }
    ctx->ms    = ms;
    ctx->force = force;
    EpApplySync(hDlg, ctx);
}

// What the endpoint's own block says now: its rate, buffer and holder.
// 0 when no process has it mapped.
static int EpReadLive(const wchar_t* name, int* rate, int* buffer, DWORD* pid) {
    char map_name[80];
    *rate = 0; *buffer = 0; *pid = 0;
    EmuVirtualStateMapNameA(name, map_name, sizeof(map_name));
    HANDLE m = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
    if (!m) return 0;
    const EmuVirtualSharedState* v = (const EmuVirtualSharedState*)MapViewOfFile(
        m, FILE_MAP_READ, 0, 0, sizeof(EmuVirtualSharedState));
    if (v) {
        // Another process's block: claims, read through the contract's rules.
        *rate   = EmuReadRate(v->sample_rate);
        *buffer = v->streaming ? EmuReadBufferFrames(v->buffer_frames) : 0;
        const LONG p = v->owner_pid ? v->owner_pid : v->open_pid;
        *pid    = p > 0 ? (DWORD)p : 0;
        UnmapViewOfFile((LPCVOID)v);
    }
    CloseHandle(m);
    return 1;
}

static INT_PTR CALLBACK EpSettingsDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    EpSettingsCtx* ctx = (EpSettingsCtx*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        ctx = (EpSettingsCtx*)lp;
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)ctx);
        wchar_t title[120];
        swprintf(title, _countof(title), L"%s settings", ctx->name);
        SetWindowTextW(hDlg, title);

        int live_rate = 0, live_buf = 0;
        DWORD pid = 0;
        EpReadLive(ctx->name, &live_rate, &live_buf, &pid);
        ctx->rate = live_rate > 0 ? live_rate : 48000;

        HWND cb = GetDlgItem(hDlg, IDC_EPS_BUFFER);
        wchar_t t[80];
        const long def = EmuVirtualBufferFrames(ctx->rate, 0);
        swprintf(t, _countof(t), L"Default \x2014 %.1f ms (%ld frames)",
                 (double)def * 1000.0 / ctx->rate, def);
        int i = (int)SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_W(t));
        SendMessageW(cb, CB_SETITEMDATA, i, 0);
        int sel = 0;
        for (size_t k = 0; k < _countof(kEpBufferMs); k++) {
            const long f = EmuVirtualBufferFrames(ctx->rate, kEpBufferMs[k]);
            swprintf(t, _countof(t), L"%lu ms (%ld frames)", kEpBufferMs[k], f);
            i = (int)SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_W(t));
            SendMessageW(cb, CB_SETITEMDATA, i, (LPARAM)kEpBufferMs[k]);
            if (kEpBufferMs[k] == ctx->ms) sel = i;
        }
        SendMessageW(cb, CB_SETCURSEL, sel, 0);
        CheckDlgButton(hDlg, IDC_EPS_FORCE, ctx->force ? BST_CHECKED : BST_UNCHECKED);

        wchar_t who[80] = L"", info[300];
        if (pid && !PidToExeBasename(pid, who, _countof(who))) {
            wcsncpy_s(who, _countof(who), L"a program", _TRUNCATE);
        }
        if (live_buf > 0) {
            swprintf(info, _countof(info),
                     L"Running in %s at %d Hz, buffer %d frames (%.1f ms).",
                     who[0] ? who : L"a program", ctx->rate, live_buf,
                     (double)live_buf * 1000.0 / ctx->rate);
        } else if (who[0]) {
            swprintf(info, _countof(info), L"Open in %s, not running. Sizes at %d Hz.",
                     who, ctx->rate);
        } else {
            swprintf(info, _countof(info), L"Not open in any program. Sizes at %d Hz%s.",
                     ctx->rate, live_rate > 0 ? L", the rate it last ran at" : L"");
        }
        SetDlgItemTextW(hDlg, IDC_EPS_INFO, info);
        SetDlgItemTextW(hDlg, IDC_EPS_NOTE,
                        L"Programs without a buffer setting of their own use this "
                        L"size. Others may pick any size from 1 ms up in their own "
                        L"settings. A program "
                        L"that has this endpoint open restarts its audio with the "
                        L"new size.");
        return TRUE;
    }
    case WM_COMMAND:
        if (!ctx) return FALSE;
        if ((LOWORD(wp) == IDC_EPS_BUFFER && HIWORD(wp) == CBN_SELCHANGE) ||
            (LOWORD(wp) == IDC_EPS_FORCE  && HIWORD(wp) == BN_CLICKED)) {
            EpApplySync(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_DLG_APPLY) {
            EpCommit(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            EpCommit(hDlg, ctx);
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

int EndpointSettingsOpen(PanelState* st, HWND owner, const wchar_t* name) {
    if (!st || !name || !name[0]) return 0;
    int found = 0;
    for (int v = 0; v < st->m.n_virtuals && !found; v++) {
        if (_wcsicmp(st->m.virtuals[v].name, name) != 0) continue;
        // A bridge has a page of its own (emusbk_panel_bridgeset.c).
        if (st->m.virtuals[v].kind == EMU_SLOT_BRIDGE) return BridgeSettingsOpen(st, owner, name);
        found = st->m.virtuals[v].kind == EMU_SLOT_VIRTUAL;
    }
    if (!found) return 0;              // a Vaux has its dialog
    EpSettingsCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    wcsncpy_s(ctx.name, _countof(ctx.name), name, _TRUNCATE);
    EndpointSettingsGet(ctx.name, &ctx.ms, &ctx.force);
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(owner ? owner : st->hwnd_main,
                                                   GWLP_HINSTANCE);
    // OK and Apply save in the dialog (EpCommit); Cancel keeps what an
    // Apply saved.
    DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_EP_SETTINGS),
                    owner ? owner : st->hwnd_main, EpSettingsDlgProc, (LPARAM)&ctx);
    return 1;
}

// Is there a settings page for matrix row `r`? A Vasio, a bridge, a
// routable box, an aggregate - not the Mixer row, not a Vaux (its row
// selects it, and its dialog is Edit endpoint).
int MatrixRowHasSettings(const PanelState* st, int r) {
    if (!st || r <= 0 || r >= MatrixRowCount(&st->m)) return 0;
    const int nv = st->m.n_virtuals;
    if (r - 1 < nv) {
        return st->m.virtuals[r - 1].kind == EMU_SLOT_VIRTUAL ||
               st->m.virtuals[r - 1].kind == EMU_SLOT_BRIDGE;
    }
    return 1;                          // a box or an aggregate
}

// Open matrix row `r`'s settings: a Vasio's or a bridge's own page, a
// box's (a member's are its aggregate's), an aggregate's.
void MatrixRowOpenSettings(PanelState* st, HWND owner, int r) {
    if (!MatrixRowHasSettings(st, r)) return;
    const int nv = st->m.n_virtuals;
    if (r - 1 < nv) {
        wchar_t name[80];
        wcsncpy_s(name, _countof(name), st->m.virtuals[r - 1].name, _TRUNCATE);
        EndpointSettingsOpen(st, owner, name);
        return;
    }
    if (MatrixColIsAggregate(&st->m, r)) {
        AggregateOpenSettings(owner, st, r - MatrixAggColFirst(&st->m));
        return;
    }
    const int dev = r - 1 - nv;
    if (dev >= 0 && dev < st->m.n_devs_routable) DevOpenSettings(st, owner, dev);
}

// Clear every route: untick the whole matrix and delete the stored
// routing tree.
//
// Wipes HKCU\Software\emusbk\Routing entirely rather than writing a 0
// into each cell. Zeros and absent values mean the same thing to every
// reader — the panel only marks a cell checked when the value exists AND
// is non-zero, and the hub skips anything that is not 1 — so deleting is
// both cleaner and the only way to shed accumulated rows for endpoints
// and devices that no longer exist.
//
// Endpoints are NOT touched: virtuals keep their slots and their ASIO
// registrations, so no UAC prompt and no DAW sees a device vanish. This
// resets the WIRING, not the patchbay.
//
// The hub needs no telling: its supervisor re-reads the tree on the next
// 500 ms tick, finds nothing routed, and releases whatever it held.

void ResetRoutingAction(HWND page, PanelState* st) {
    if (!st) return;

    // SCOPE: the selected rows, or everything when nothing is selected.
    // The same convention every selection-driven command uses - act on
    // what is selected if anything is, otherwise on the whole list. It
    // also makes the destructive case the one you have to ask for by
    // NOT selecting, rather than the one you get by default.
    int sel[EMU_MODEL_MATRIX_N];
    int n_sel = 0;
    // Aggregates included: they have a row, they can be selected, and
    // "clear every route out of this" means the same thing for one.
    const int n_rows = MatrixRowCount(&st->m);
    for (int r = 0; r < n_rows && r < (int)_countof(st->matrix_row_sel); r++) {
        if (st->matrix_row_sel[r]) sel[n_sel++] = r;
    }

    if (n_sel > 0) {
        wchar_t names[256] = L"";
        for (int i = 0; i < n_sel; i++) {
            wchar_t lbl[64];
            MatrixRowHeaderText(&st->m, sel[i], lbl, _countof(lbl));
            if (names[0]) wcsncat_s(names, _countof(names), L", ", _TRUNCATE);
            wcsncat_s(names, _countof(names), lbl, _TRUNCATE);
        }
        wchar_t msg[600];
        swprintf(msg, _countof(msg),
                 L"Clear every route OUT OF %s?\n\n"
                 L"Only what %s send%s is removed - routes INTO %s from "
                 L"other rows are left alone.\n\n"
                 L"This cannot be undone.",
                 names,
                 n_sel == 1 ? L"it" : L"they",
                 n_sel == 1 ? L"s"  : L"",
                 n_sel == 1 ? L"it" : L"them");
        if (MessageBoxW(page, msg, L"Reset routing",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        RoutingResetRows(&st->m, sel, n_sel);
        if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, TRUE);
        return;
    }

    if (MessageBoxW(page,
            L"Clear every route in the matrix?\n\n"
            L"All mixer memberships, destinations and direct routes are "
            L"removed, and the saved routing is deleted.\n\n"
            L"Virtual endpoints themselves are kept — only the wiring "
            L"between them is reset. This cannot be undone.",
            L"Reset routing",
            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }

    RoutingResetAll(&st->m);
    if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, TRUE);
}

void DeleteVirtualAction(HWND page, PanelState* st) {
    if (MatrixSelNetCol(st) >= 0) {          // a Vaux: HKCU only, no UAC
        VauxDeleteAction(page, st);
        return;
    }
    const int n_sel = MatrixSelectedVirtuals(st);
    if (n_sel <= 0) return;

    if (!st->asio_dll_path[0]) {
        if (!ResolveAsioDllPath(st->asio_dll_path,
                                _countof(st->asio_dll_path))) {
            MessageBoxW(page,
                        L"Could not locate emusbk_asio.dll.",
                        L"Delete virtual", MB_OK | MB_ICONERROR);
            return;
        }
    }

    // Snapshot the selection before anything mutates the list.
    wchar_t names[MAX_VIRT_SLOTS][80];
    int     slots[MAX_VIRT_SLOTS];
    int     n = 0;
    for (int r = 1; r <= st->m.n_virtuals && n < MAX_VIRT_SLOTS; r++) {
        if (!st->matrix_row_sel[r]) continue;
        // Slots only: a Vaux (slot -1) is deleted by its own action.
        if (st->m.virtuals[r - 1].slot_idx < 0) continue;
        wcsncpy_s(names[n], _countof(names[0]),
                  st->m.virtuals[r - 1].name, _TRUNCATE);
        slots[n] = st->m.virtuals[r - 1].slot_idx;
        n++;
    }
    if (n <= 0) return;

    wchar_t prompt[1024];
    int po = swprintf(prompt, _countof(prompt),
                      n == 1 ? L"Delete virtual ASIO endpoint:\n\n"
                             : L"Delete %d virtual ASIO endpoints:\n\n",
                      n);
    for (int i = 0; i < n && po > 0 && po < (int)_countof(prompt) - 80; i++) {
        po += swprintf(prompt + po, _countof(prompt) - po,
                       L"    %s\n", names[i]);
    }
    if (po > 0 && po < (int)_countof(prompt) - 120) {
        swprintf(prompt + po, _countof(prompt) - po,
                 L"\nTheir registrations and every routing entry that "
                 L"uses them \x2014 in either direction \x2014 will be "
                 L"removed.");
    }
    if (MessageBoxW(page, prompt, L"Delete virtual",
                    MB_YESNO | MB_ICONQUESTION) != IDYES) return;

    // ONE elevated command for the whole batch: a prompt per endpoint
    // would be intolerable, and a half-applied batch is worse than an
    // all-or-nothing one. Wipe each slot's HKLM subkey entirely (Name
    // plus any future per-slot values), then re-register once —
    // DllUnregisterServer's pass picks up the now-missing Names and
    // skips re-emitting their host keys.
    wchar_t cmd[4096];
    int o = swprintf(cmd, _countof(cmd), L"/c ");
    for (int i = 0; i < n && o > 0; i++) {
        int need = 96 + MAX_PATH + 96;   // reg-delete, plus a bridge's node remove
        if (o + need >= (int)_countof(cmd)) {
            MessageBoxW(page,
                        L"Too many endpoints selected to delete at once. "
                        L"Delete them in smaller batches.",
                        L"Delete virtual", MB_OK | MB_ICONWARNING);
            return;
        }
        o += swprintf(cmd + o, _countof(cmd) - o,
                      L"reg delete \"HKLM\\" EMUSBK_REG_VIRTUALSLOTS_W L"\\%d\""
                      L" /f & ", slots[i]);
        // A bridge's device node goes with its slot. `&`, not `&&`: a
        // node that is already gone must not keep the slot alive.
        if (VirtualSlotKind(slots[i]) == EMU_SLOT_BRIDGE) {
            wchar_t helper[MAX_PATH];
            BridgeDevHelperPath(helper, _countof(helper));
            o += swprintf(cmd + o, _countof(cmd) - o,
                          L"\"%s\" remove \"%s\" & ", helper, names[i]);
        }
    }
    swprintf(cmd + o, _countof(cmd) - o, L"regsvr32 /s \"%s\"",
             st->asio_dll_path);
    (void)RunElevatedCmd(page, cmd);

    // HKCU cleanup needs no elevation. Done per endpoint AFTER the
    // registrations are gone, and only for the ones that ARE gone (audit 2
    // EP2): the batch chains with `&`, so a slot whose delete failed still
    // exists and keeps its routes - the command's exit code is regsvr32's
    // alone and could not have said. A refused prompt deletes nothing, so
    // every check below fails and nothing is purged.
    for (int i = 0; i < n; i++) {
        if (VirtualSlotIsEmpty(slots[i])) VirtualPurgeRouting(names[i]);
    }

    st->matrix_selected_row = -1;
    st->matrix_sel_anchor   = -1;
    memset(st->matrix_row_sel, 0, sizeof(st->matrix_row_sel));
    OnVirtualsChanged(st);
}
