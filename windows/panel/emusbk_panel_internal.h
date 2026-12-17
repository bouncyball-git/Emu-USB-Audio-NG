// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_internal.h - what the panel's translation units share.
//
// The panel was one 17,000-line file until 2026-09-05; it is now cut
// along its section seams (shared views, utilities, DLL binding, the
// registry watcher, the Devices tab, endpoints, aggregates, the matrix
// window, presets, the Mixer page, the Status pane, the About page,
// the tray, and the main dialog). The model they all present is
// model/emusbk_model.c, shared with the Mac. Everything that crosses
// a seam is declared here: the shared constants and types, the
// globals, and the functions one unit calls in another. Anything not
// listed is private to its unit and stays static there.
//
// emusbk_panel_mixer.h and emusbk_panel_bridge.h are the two units
// that predate the split and keep their own headers.

#ifndef EMUSBK_PANEL_INTERNAL_H
#define EMUSBK_PANEL_INTERNAL_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>    // CTL_CODE, METHOD_BUFFERED, FILE_DEVICE_UNKNOWN
#include <commctrl.h>
#include <shellapi.h>
#include <objbase.h>     // StringFromGUID2
#include <dbt.h>         // DEV_BROADCAST_*, DBT_DEVICEARRIVAL, etc.
// The SDK's richedit.h uses nameless structs (C4201), which /W4 /WX
// rejects. Relax it for this header ONLY — our own code stays at /W4 /WX.
#pragma warning(push)
#pragma warning(disable: 4201)
#include <richedit.h>    // CHARFORMAT2W, EM_SETCHARFORMAT (Status pane)
#include <commdlg.h>     // GetSaveFileNameW (recorder file picker)
#include <shlobj.h>      // SHGetFolderPathW (the presets folder)
#include <shlwapi.h>     // StrCmpLogicalW (natural A-Z for the matrix)
#pragma warning(pop)
#include <stdio.h>
#include <stdlib.h>      // _countof
#include <stdarg.h>      // va_list (DumpAppend)
#include <wchar.h>
#include <string.h>
#include <time.h>        // _time64, _localtime64_s (Recent notices)

#include "emusbk_l10n.h" // Simplified Chinese display wrappers
#include "emusbk_panel_resource.h"
#include "../../engine/emusbk_version.h"   // one source of truth for versions
#include "../../engine/emusbk_limits.h"    // EMU_SLOT_* : endpoint slot kinds
#include "../../engine/emusbk_contract.h"  // shared layouts, names, hash, alts
#include "emusbk_panel_mixer.h"
#include "emusbk_panel_bridge.h"

// Engine API — linked statically. Gives us EngineEnumerateDevices and
// the EmusbkDeviceInfo struct without needing to talk to the DLL.
#include "../../engine/emusbk_engine.h"

// IOCTLs into the emusbk kernel driver — used for the per-device USB
// descriptor dump that the "Dump device descriptor" button writes to a
// temp file and opens in notepad.
#include "../kernel/transport/emusbk_ioctl.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")     // StringFromGUID2
#pragma comment(lib, "gdi32.lib")     // GetDeviceCaps (DPI fallback)

// The hub's types and status (hub/emusbk_hub.h). The panel calls none of
// its functions: status comes from the status block, commands go over the
// service's pipe.
#include "../../hub/emusbk_hub.h"
#include "../../engine/emusbk_settings.h"   // the settings store (registry here, CFPreferences on the Mac)
#include "../../model/emusbk_model.h"       // EmuModel, VirtualEntry
#include "../../model/emusbk_mixer_view.h"   // the mixer's numbers
#include "../../model/emusbk_status_view.h"  // the Status report's vocabulary
#include "../../hub/emusbk_box_status_block.h" // EmusbkAggSyncRead: hardware sync's rule
// Shared with emusbk_hubd.exe, the hub's own process: which DLL to load,
// and the power-throttling opt-out every audio-hosting process makes.
#include "emusbk_asio_locate.h"
#include "emusbk_process_qos.h"
#include "emusbk_panel_tip.h"               // how long every tooltip waits

// ---------------------------------------------------------------------
// Constants and types, in the order the sections defined them.
// ---------------------------------------------------------------------

// THE PANEL LOADS NO DLL (suite split 5b-3). The settings page is its own
// (emusbk_settings_page.cpp) and the Router's "does a DAW hold this
// aggregate" is the shared library's EmuAggregateHeldByHost; it keeps only
// the DLL's PATH (asio_dll_path, ResolveAsioDllPath), for regsvr32.
#include "../asio/emusbk_panel_request.h"   // "open box X" from a DAW's driver
#include "emusbk_settings_page.h"           // a box's / an aggregate's settings page

// No EmusbkHub* export types: the panel never calls into the hub. Its hub
// entry points (st->m.hub_api) are the service's client - see
// emusbk_panel_hubclient.c.

// Tray + lifecycle plumbing (phase A of docs/hub-plan.md: the panel is
// the tray-resident hub host — closing the window hides it, the hub
// keeps running, real exit only via the tray menu).
#define WMAPP_TRAYICON        (WM_APP + 1)

// Posted by the routing-registry watcher thread when anything under
// HKCU\Software\emusbk\Routing changes.
#define WMAPP_ROUTING_DIRTY   (WM_APP + 2)

// Fit the preset combo to the buttons, AFTER the dialog is built.
//
// Doing it in WM_INITDIALOG does not work: CB_SETITEMHEIGHT is accepted
// there but the control has not taken its new size yet, so measuring it
// in the same breath reads the old height and the correction computes
// as zero. Posted to ourselves instead, so it runs once the dialog is
// finished and the numbers are real.
#define WMAPP_PRESET_FIT      (WM_APP + 3)

// Ask about registering a newly connected box for ASIO
// (OfferAsioRegistration). Posted rather than called: after start-up so
// the window exists and is shown first, and from the tray paths so the
// question comes after the window does.
#define WMAPP_ASIO_OFFER      (WM_APP + 4)

// Open the page a request asked for (st->open_rq): a DAW's settings button
// through its driver, or a second panel's command line. Posted, so the page
// runs from the message loop and never inside the sender's SendMessage.
#define WMAPP_OPEN_REQUEST    (WM_APP + 5)

#define TRAY_ICON_UID         1

#define IDM_TRAY_OPEN         40001

#define IDM_TRAY_AUTOSTART    40002

#define IDM_TRAY_EXIT         40003

#define IDM_TRAY_HELP         40004

// =====================================================================
// Cross-process shared state. The layout is EmuSharedState in
// engine/emusbk_contract.h - the same definition the DLL publishes,
// not a mirror. Read-only access from this exe so the device list can
// show live status without disturbing a streaming DAW.
// =====================================================================
typedef EmuSharedState EmusbkSharedView;

// =====================================================================
// Virtual ASIO endpoint enumeration.
//
// Walks HKLM\SOFTWARE\emusbk\VirtualSlots\<i>\Name for each of the 32
// pre-allocated slots. Slots with non-empty Name are "active" — they
// appear as a row in the routing matrix. Read-only access; the panel
// only writes when adding/deleting a virtual (an elevated path,
// because the slot names live in HKLM).
// =====================================================================
#define MAX_VIRT_SLOTS EMU_MODEL_MAX_SLOTS   // the model owns the capacity

// VirtualEntry and EMU_ENDPOINT_NAME_MAX are in model/emusbk_model.h.

// Get the DPI for a window. Falls back to system DPI on Win versions
// older than 1607 (where GetDpiForWindow doesn't exist).
typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);

#define DEVLIST_COL_IN_LATENCY  7

typedef struct {
    HWND hwnd_devlist;
    int  sort_column;
    int  sort_ascending;
} DevListSortCtx;

// =====================================================================
// State held by the main dialog while it's open.
// =====================================================================
// Wash for anything belonging to a device that is bound but not
// connected: the Devices row and every ticked routing cell on its row or
// column. ONE constant so the list and the matrix cannot drift into two
// different reds for the same condition.
#define CLR_DISCONNECTED RGB(0xFA, 0xE3, 0xE3)   // pale red

#define MAX_DEVS EMU_MODEL_MAX_DEVS

typedef struct {
    // THE MODEL: devices, endpoints, aggregates, the routing matrix and
    // the hub's status - everything a control app presents, with no
    // window in it. model/emusbk_model.h. The dialogs use st->m.*.
    EmuModel         m;

    // Last status each row was PAINTED with, so a change can invalidate
    // the whole row (see DevListRefreshDynamic). 0xFF = never drawn.
    unsigned char    dev_last_status[MAX_DEVS];
    HANDLE           shared_mappings[MAX_DEVS];   // OpenFileMappingW handles
    EmusbkSharedView* shared_views[MAX_DEVS];     // MapViewOfFile pointers
    // The box status block's not_answering, per device: read once a
    // refresh tick (DevListRefreshDynamic), because DevStatusOf runs from
    // the list's custom draw several times a repaint.
    unsigned char    dev_not_answering[MAX_DEVS];
    HWND             hwnd_main;
    HWND             hwnd_tab;
    HWND             hwnd_page_devices;
    HWND             hwnd_page_status;      // Status tab: all live detail
    HWND             hwnd_page_about;
    HWND             hwnd_devlist;
    UINT_PTR         refresh_timer;
    wchar_t          asio_dll_path[MAX_PATH];   // for regsvr32 only: never loaded
    int              sort_column;     // currently-sorted column index, -1 = unsorted
    int              sort_ascending;  // 1 = ascending, 0 = descending

    // Router tab state (populated lazily by PageRoutingProc::WM_INITDIALOG).
    HWND             hwnd_page_routing;
    HWND             hwnd_page_mixer;       // Mixer tab: channel strips,
                                             // hub status, bus rate.
    HWND             hwnd_matrix;

    // Per-cell tooltip: one TTF_SUBCLASS tool covering the matrix client
    // area; text swapped via TTM_UPDATETIPTEXT whenever the hovered cell
    // changes (tracked in matrix_tip_row/col). Moving off a SHOWN tip hides
    // it and shows the new cell's EMU_TIP_RESHOW_MS later (matrix_tip_wait
    // while that timer runs), as moving between two controls would.
    HWND             matrix_tooltip;
    int              matrix_tip_row;
    int              matrix_tip_col;
    int              matrix_tip_wait;

    int              matrix_scroll_x;
    int              matrix_scroll_y;
    // Wheel remainder for the Mix selector in a cell. High-resolution
    // wheels send fractions of a detent; dropping them would make a
    // slow scroll do nothing at all.
    int              matrix_mix_wheel;
    int              matrix_selected_row;   // -1 = none, 0 = Mixer Out,
                                             // 1..V virtuals, V+1.. hw
                                             // capture rows. With a
                                             // multi-selection this is the
                                             // most recently clicked row.
    // Ctrl+click multi-selection, parallel to the row indices above.
    // Kept ALONGSIDE matrix_selected_row rather than replacing it: the
    // highlight band and the hit tests all key off a single row, and a
    // set is only needed by the batch delete.
    // Sized by the model's matrix bound: every row, Vauxes and
    // aggregates included (a Vaux's row is never set - its row header
    // selects it as a Vaux, below).
    unsigned char    matrix_row_sel[EMU_MODEL_MATRIX_N];
    // Where a Shift+click range starts. Distinct from
    // matrix_selected_row, which follows EVERY click — using that as the
    // anchor would make each shift-click re-anchor on the previous
    // shift-click, so extending a range would walk instead of grow.
    // -1 = no anchor yet.
    int              matrix_sel_anchor;
    // The VAUX whose row or column header was clicked, by NAME ("" =
    // none): a Vaux is no slot, so it is not a selected row, and an
    // index into vaux[] would name another one after the list is
    // re-read. Exclusive with the row selection - each click clears the
    // other (MatrixEndpointButtonsSync).
    wchar_t          matrix_sel_net[80];

    // Resizable column widths in 96-dpi logical pixels. 0 = use the
    // built-in default (kMatrix_CellW96 / kMatrix_RowHdrW96). Index 0
    // = "Mixer In", 1..V = endpoint-input columns (Vauxes last),
    // V+1.. = hardware columns, then aggregates. Sized by the model's
    // matrix bound.
    // Storage keyed by column index — session-only (not persisted across
    // panel restarts).
    int              matrix_rowhdr_w96;
    int              matrix_col_w96[EMU_MODEL_MATRIX_N];

    // Active divider drag. -1 = not dragging; -2 = row-header right
    // edge; 0..n_cols-1 = right edge of column N.
    int              matrix_drag_target;
    int              matrix_drag_start_mx;   // mouse client-x at drag start
    int              matrix_drag_start_w_px; // column width (in px) at drag start

    // USB device-arrival/removal notifications. Registered against
    // GUID_DEVINTERFACE_USB_DEVICE so the panel is woken up for any
    // USB plug/unplug. The handler debounces via a short timer
    // because a single composite USB device produces several
    // WM_DEVICECHANGE messages (parent + each child interface).
    HDEVNOTIFY       hdev_notify;

    // The hub's entry points are st->m.hub_api (EmuHubApi): the hub
    // service's client, bound by HubClientBind. The panel never hosts the
    // hub; with no service running they answer "no service".
    // Last recorder state seen, so the transport's custom draw
    // (RecCustomDrawGlyph) can colour it without calling into the hub on
    // every repaint.
    int              rec_state_cached;
    // Recorder clock. Measured as ELAPSED TIME, not frames written: a
    // take with no signal still writes a header-only file, and counting
    // frames left an obviously-running recording sitting at 00.00.00.
    // Accumulated only while RECORDING, so pause holds it.
    unsigned long long rec_ms_accum;
    unsigned long long rec_last_tick;
    int              rec_prev_state;
    // Status pane frozen by the user. Freezes the TEXT only: the hub
    // snapshot is still taken every tick, so the routing matrix and the
    // tray tooltip stay live and the audio path is untouched.
    int              status_paused;
    int              start_hidden;     // --tray: come up in the tray only
    // The page asked for by a DAW's driver or a second instance, held from
    // the WM_COPYDATA (or the command line) until WMAPP_OPEN_REQUEST opens
    // it. A newer request replaces one not yet opened.
    EmusbkPanelOpenRequest open_rq;
    int              open_rq_pending;
    int              open_rq_busy;     // a requested page is open (no nesting)
    int              tray_added;       // Shell_NotifyIcon NIM_ADD done
    wchar_t          tray_tip[128];    // last tip (skip redundant NIM_MODIFY)

    // Routing-registry watcher. Matrix state lives in st->m.routing[][],
    // loaded from HKCU; it must be reloaded whenever the tree changes
    // under us (another panel instance, a script, an uninstall) —
    // otherwise the grid shows stale checkmarks and, worse, a click
    // writes decisions based on them.
    HANDLE           route_watch_thread;
    HANDLE           route_watch_stop;

    // OfferAsioRegistration, per session, by instance id: the boxes
    // already ASKED about (the dialog was shown) and the ones already
    // ANNOUNCED from the tray, so neither repeats. busy: the dialog is up
    // and pumping messages; again: a hotplug came in meanwhile.
    wchar_t          asio_asked[MAX_DEVS][128];
    int              n_asio_asked;
    wchar_t          asio_told[MAX_DEVS][128];
    int              n_asio_told;
    int              asio_offer_busy;
    int              asio_offer_again;
} PanelState;

// Defaults: the box settings' one copy (EMU_BOXSET_DEFAULT_*,
// engine/emusbk_box_settings.h), which the driver uses too.
// EMUSBK_DEFAULT_BUFFER_FRAMES (model/emusbk_model.h) is its alias there.

// Routing keys must hold the longest thing we ever format into one:
// "vin_" + a virtual name. ValidateVirtualName accepts up to 64 chars and
// VirtualEntry::name holds 79, so 4 + 79 + NUL = 84. A 64-wchar buffer
// (the old size) silently truncated any name past 59 characters, which
// both corrupted the key and aliased two long names onto one registry
// value.

// Which mix leaves the mixer through one destination.
//
// Keyed by the same COLUMN KEY the routing uses (`hw_<hash>` /
// `vin_<name>`), under Mixer rather than under Routing: the routing keys
// are read directly by the hub and the ASIO driver, and a value that
// appears beside a route without being one of them is a good way to
// confuse both. Absent means Mix1, which is what every destination did
// before there was a choice.

// WHICH PAIR of an aggregate a route into it lands on, 0-based.
//
// Per COLUMN and keyed like SinkMix, because it is a property of the
// DESTINATION: the matrix gives a column one source, and "where does
// incoming audio arrive on this box" does not depend on who is talking.
//
// Without it every path into an aggregate landed on the clock master's
// 1/2 - not a rule anybody chose, but what fell out of "the mix goes to
// the master" - so channels 3/4 and 5/6 existed for a DAW opening the
// endpoint directly and were unreachable from the router.

// And which pair a route OUT of an aggregate reads from.
//
// Per ROW, the mirror of SinkPair being per column. A capture is one
// ring on one device, so an aggregate reads from one pair however many
// destinations it feeds - and the row key is what identifies it.

// ---------------------------------------------------------------------
// One aggregate pair's measurements, from the block the DLL and the hub
// publish (EmuAggPairStats in asio/emusbk_aggregate.h — mirrored here,
// like every other cross-process struct the panel reads).
//
// APPEND-ONLY, and the panel keeps its own mirror, so a field inserted
// mid-struct there and not here reads the wrong offsets silently.
// ---------------------------------------------------------------------
// (AggPairStatsView is in model/emusbk_model.h.)


// Modal dialog proc for IDD_DLG_ADD_VIRTUAL. lParam is an
// AddVirtualDlgCtx*, stashed in GWLP_USERDATA; OK validates the text
// and writes it to ctx->out_name.
typedef struct {
    PanelState* st;
    wchar_t     out_name[80];
    int         out_amount;   // 1 = create out_name verbatim
    int         out_kind;     // EMU_SLOT_VIRTUAL, EMU_SLOT_BRIDGE or ADD_KIND_VAUX
    int         accepted;
} AddVirtualDlgCtx;

// "Add endpoint"'s third Type. Not a slot kind - a Vaux takes no ASIO
// slot (EMUSBK_MAX_VAUX) - so it lives here, clear of EMU_SLOT_*.
#define ADD_KIND_VAUX 100

// One claimant and what it holds. `roles` is what THIS DEVICE is in
// the relationship, which is the axis the routing matrix already uses:
//
//   Src  the device's INPUT is being read  - it is a source
//   Dst  the device's OUTPUT is being fed  - it is a destination
//
// Saying it from the device's side is what lets one cell describe two
// independent claims: playback (iface 1) and capture (iface 2) are
// separate, so "Mixer Src,Dst" and "Mixer Dst" are different facts, and
// an empty half means that interface is FREE.
#define ROLE_SRC 1

#define ROLE_DST 2

typedef struct {
    wchar_t name[96];
    int     roles;
} InUseClaim;

// Device status, resolved ONCE.
//
// The same five-way ladder previously appeared in DevListPopulate and in
// the 250 ms refresh, and the row colouring needed it a third time.
// Duplicated state machines drift, so it lives here and the callers ask
// for the text or the colour they need.
typedef enum {
    DEV_ST_DISCONNECTED = 0,   // bound but absent: switched off / unplugged
    DEV_ST_LOST,               // vanished MID-STREAM - a failure, not a rest state
    DEV_ST_NOT_ANSWERING,      // present, but the hub's box thread has backed it
                               // off: its control requests time out
    DEV_ST_STREAMING,
    DEV_ST_PLAYBACK_ONLY,      // streaming, but capture was refused - the
                               // host has input channels that can never
                               // carry audio, and nothing else says so
    DEV_ST_OPEN,               // buffers created, transport stopped
    DEV_ST_IDLE                // present, nobody using it
} DevStatus;

typedef struct {
    PanelState* st;
    int         sel[EMUSBK_MAX_DESTINATIONS];
    int         n_sel;
    wchar_t     name[80];
    wchar_t     master[32];        // hw_ key of the clock master
    int         master_dev;        // the dialog's pick: a device index
    int         accepted;
} AggregateDlgCtx;

// The matrix needs to know its rectangle for each part of the grid so
// future click/scroll handlers can hit-test consistently. Computed
// from current DPI on demand. Per-column widths come from
// PanelState::matrix_col_w96 (with 0 meaning "use kMatrix_CellW96").
typedef struct {
    int rowHdrW;
    int colHdrH;
    int cellH;
    int colW[EMU_MODEL_MATRIX_N];   // pixel width per column
    int n_cols;     // MatrixColCount: Mixer In, virtuals, devs, aggregates, Vauxes
    int n_rows;     // MatrixRowCount: Mixer Out, virtuals, devs, aggregates
} MatrixGeom;

// Two placeholders, and they are different things.
//
// PRESET_SELECT_TEXT is what the BOX says when it is not showing a
// preset - at startup, and whenever there is nothing to show. It is an
// invitation, not a value.
//
// PRESET_EMPTY_ITEM is what the LIST says when the folder is empty.
// That is a separate string because it answers a separate question:
// the box says "you have not picked one", the list says "there are none
// to pick". Using one word for both made an empty rack and an unmade
// choice look identical.
#define PRESET_SELECT_TEXT  L"Select..."

#define PRESET_NAME_CCH 128

// How tall each symbol's INK should be, as a percentage of the button's
// height. Every glyph is sized to this, which is also what makes them
// all match each other: in Segoe UI these four characters have very
// different natural sizes (U+25CF draws far smaller than U+25C9), and
// asking for one ink height sidesteps that instead of hard-coding a
// per-glyph fudge factor that would be wrong at another DPI.
// Reduced from 58: at 58% the glyphs crowded their buttons, and the
// preset row made it obvious because those buttons are smaller than the
// transport's. One constant for every glyph button in the panel, so they
// stay one family whatever it is set to.
#define REC_ICON_INK_PCT  46

// =====================================================================
// Status-pane colouring.
//
// Colours are chosen by what a line IS, not by matching values, so the
// palette stays stable while the numbers move. Muted rather than truly
// pastel: a real pastel on the white window background does not have
// enough contrast to read, and this pane exists to be read.
//
// Deliberately NOT colour-coding good/bad values. A number turning red
// on a threshold invites the eye to treat the threshold as meaningful,
// and every threshold in this pane so far has turned out to be an
// aggregate or a setpoint that misled. Faults get colour; readings do not.
// =====================================================================
// Two roles, two colours. Everything that LABELS or EXPLAINS is green;
// everything that IS data — device names, member names, numbers — is
// grey. Faults keep their own colour because they are neither, and
// losing them would cost the one signal worth interrupting for.
#define STC_TITLE   RGB(0x00, 0x5A, 0xD1)   // "Mixer" — blue

#define STC_LABEL   RGB(0x00, 0x94, 0x6E)   // labels, captions, notes

// ---------------------------------------------------------------------
// Globals shared across units. Defined in the unit named.
// ---------------------------------------------------------------------
// emusbk_panel_shared.c
// (kEmuAsioSlot0: emusbk_asio_locate.h, shared with emusbk_hubd.exe)
extern const GUID kUsbDeviceInterface;
extern const wchar_t kRunKey[];
extern const wchar_t kRunValueName[];
extern const wchar_t kSingletonName[];
extern UINT g_show_msg;
extern const wchar_t kShowMsgName[];
extern const wchar_t kMainCaption[];
// emusbk_panel_registry.c
extern PanelState* g_panel_st;
// emusbk_panel_matrix.c
extern const int kMatrix_RowHdrW96;
extern const int kMatrix_CellW96;
// emusbk_panel_presets.c
extern int g_preset_none;
// emusbk_panel_mixerpage.c
extern int g_load_prof_want;

// ---------------------------------------------------------------------
// Functions called across units. Defined in the unit named.
// ---------------------------------------------------------------------
// emusbk_panel_util.c
UINT GetWindowDpi(HWND hwnd);
// A registry tree watched for change, so a snapshot of it can be kept
// until Windows says it moved instead of being re-read on every tick.
// Initialise with the root and path only; the rest is state.
typedef struct RegWatch {
    HKEY           root;
    const wchar_t* path;
    HKEY           key;        // open with KEY_NOTIFY while watching
    HANDLE         evt;        // auto-reset, set once per change
    ULONGLONG      loaded_at;  // GetTickCount64 at the last load; 0 = never
} RegWatch;
int RegWatchStale(RegWatch* w);
int CALLBACK DevListCompare(LPARAM row1, LPARAM row2, LPARAM lp);
void DevListUpdateSortArrow(HWND lv, int col, int ascending);
void DevListSetColumnWidths(HWND hwnd_devlist);
const wchar_t* LivenessWord(int live);
int PidToExeBasename(DWORD pid, wchar_t* out, size_t cch);
// emusbk_panel_devtab.c
void DevListApplySort(PanelState* st);
// (ResolveAsioDllPath - the DLL's path for regsvr32: emusbk_asio_locate.h.)
// emusbk_panel_devices.c
void DevAttachView(PanelState* st, int i);
// The model's DevicesEnumerate with the shared-state views dropped
// before and attached after.
void PanelDevicesEnumerate(PanelState* st);
// emusbk_panel_util.c
void OpenHelp(HWND parent, const wchar_t* anchor);
const wchar_t* HelpAnchorForTab(int tab);
void BridgeDevHelperPath(wchar_t* out, size_t cch);
void HubdPath(wchar_t* out, size_t cch);
int RunElevatedCmd(HWND parent, const wchar_t* cmd_line);
// emusbk_panel_registry.c
DWORD WINAPI RoutingWatchProc(LPVOID arg);
// emusbk_panel_aggregates.c
void MenuLabelFromName(const wchar_t* in, wchar_t* out, size_t cch);
int AggregateMemberPair(PanelState* st, const wchar_t* agg_name, const wchar_t* hw_key);
void AggregateMemberLabel(PanelState* st, const wchar_t* hw_key, wchar_t* out, size_t cch);
// An aggregate's hardware-sync picture, by name - EmusbkAggSyncRead over its
// records, the rule the hub and the endpoint run on. Returns v->synced.
int  AggregateSyncView(const wchar_t* agg_name, EmusbkAggSyncView* v);
int  AggregateSyncPossibleNow(const wchar_t* agg_name);   // at the rate it runs
// Rule 1 for records written before it, or by hand: an aggregate on the
// hardware clock with any member that is not a 0404 is put on the software
// clock, and the tray says so. Cheap; run after every enumeration.
void AggregatesEnforceClockRule(PanelState* st);
// emusbk_panel_endpoints.c
int ValidateVirtualName(HWND parent, const wchar_t* name, PanelState* st);
void OnVirtualsChanged(PanelState* st);
void AddVirtualAction(HWND page, PanelState* st);
int MatrixSelectedVirtuals(const PanelState* st);
INT_PTR CALLBACK RenameVirtualDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
void RenameVirtualAction(HWND page, PanelState* st);
void ResetRoutingAction(HWND page, PanelState* st);
void DeleteVirtualAction(HWND page, PanelState* st);
// An endpoint's own settings page: a Vasio's (its buffer) or a bridge's
// (emusbk_panel_bridgeset.c); 0 = no such endpoint (a Vaux has its
// dialog). And a Router row's settings: an endpoint's, a box's, an
// aggregate's - the row name's double-click and Open settings.
int  EndpointSettingsOpen(PanelState* st, HWND owner, const wchar_t* name);
// Their Apply (IDC_DLG_APPLY), on or greyed; greying it moves the focus to OK.
void DlgApplyEnable(HWND hDlg, int enable);
int  MatrixRowHasSettings(const PanelState* st, int r);
void MatrixRowOpenSettings(PanelState* st, HWND owner, int r);
// emusbk_panel_bridgeset.c - a bridge's page: Windows' rates against its
// routes, who uses it, its playback and recording buffers. 0 = no bridge
// of that name.
int  BridgeSettingsOpen(PanelState* st, HWND owner, const wchar_t* name);
// emusbk_panel_vaux.c - the Vaux dialog. `name` NULL creates one
// (`suggest` prefills the name); otherwise it edits that Vaux. 1 = saved.
int  VauxDialog(HWND parent, PanelState* st, const wchar_t* name,
                    const wchar_t* suggest);
// The hub's listening port and allowed computers, for every listening
// Vaux (item 8); saved by its own OK or Apply.
void VauxListenDialog(HWND parent, PanelState* st);
void VauxEditAction(HWND page, PanelState* st);
void VauxDeleteAction(HWND page, PanelState* st);
// A routed Vaux that cannot reach its Player: the tray, once per
// outage. From the hub status tick, after st->m.hub is refreshed.
void VauxOutageTick(PanelState* st);
// emusbk_panel_matrix.c - the selected Vaux's column, or -1; and the
// Rename/Edit and Delete endpoint buttons put in step with the selection.
int  MatrixSelNetCol(const PanelState* st);
void MatrixEndpointButtonsSync(PanelState* st);
int  MatrixSingleSelectedRow(const PanelState* st);
// emusbk_panel_devices.c
void InUseAdd(InUseClaim* c, int* n, int max, const wchar_t* name, int role);
void InUseCompose(const InUseClaim* c, int n, wchar_t* out, size_t cch);
void HubOwnerLabelFor(PanelState* st, int dev_idx, wchar_t* out, size_t cch);
void DevInUseLabel(PanelState* st, int dev_idx, LONG owner_pid, int capture_refused, wchar_t* out, size_t cch);
// emusbk_panel_devtab.c
int DeviceIsRegistered(const wchar_t* instance_id);
void OfferAsioRegistration(PanelState* st);
// Drop the cached ASIO slot table so the next DeviceIsRegistered re-reads
// it. Called at the top of each device-list refresh pass.
void DevRegSnapshotInvalidate(void);
void DevListPopulate(PanelState* st);
void DevAttachMissingViews(PanelState* st);
void DevSweepStaleClaims(PanelState* st);
void DevListRefreshDynamic(PanelState* st);
int DevListSelected(PanelState* st, int* out, int max);
// Open the page st->open_rq asks for (WMAPP_OPEN_REQUEST).
void DevOpenRequested(PanelState* st);
// A box's settings as the Devices tab's double-click opens them (a member's
// are its aggregate's).
void DevOpenSettings(PanelState* st, HWND owner, int idx);
// emusbk_panel_aggregates.c
void AggregateOpenSettings(HWND page, PanelState* st, int ai);
void AggregateAction(HWND page, PanelState* st);
int DevListSelectedAggregate(PanelState* st);
void AggregateRemove(HWND page, PanelState* st, int ai);
void AggregateRename(HWND page, PanelState* st, int ai);
void AggregateAddTo(HWND page, PanelState* st, int ai);
void AggregateMoveMember(HWND page, PanelState* st, int dev_idx, int delta);
void AggregateMakeMaster(HWND page, PanelState* st, int dev_idx);
void AggregateSetClock(PanelState* st, int ai, int choice);
void AggregateLeave(HWND page, PanelState* st);
// emusbk_panel_devtab.c
INT_PTR CALLBACK PageDevicesProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
// emusbk_panel_matrix.c
unsigned HubMemberSig(const EmusbkHubStatus* h);
unsigned HubMeshSig(const EmusbkHubStatus* h);
int MatrixMeshRouteStreaming(PanelState* st, int r, int c);
// Which boxes / aggregates a host holds on its own entry (rule A), as a
// digest: a change repaints the matrix, whose ticked cells there are paused.
unsigned MatrixHeldSig(PanelState* st);
void MatrixUpdateScrollbars(HWND hwnd);
void RegisterMatrixClass(HINSTANCE hInst);
// emusbk_panel_presets.c
int PresetFolder(wchar_t* out, size_t cch);
int PresetPathFor(const wchar_t* name, wchar_t* out, size_t cch);
int PresetBoxPlaceholder(HWND hDlg);
void PresetShrinkCombo(HWND hDlg);
void PresetFillCombo(HWND hDlg, const wchar_t* select);
int PresetSave(PanelState* st, const wchar_t* name);
int PresetLoad(PanelState* st, const wchar_t* name, HWND owner);
int PresetGlyphDraw(HWND owner, LPARAM lp);
// emusbk_panel_matrix.c
INT_PTR CALLBACK PageRoutingProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
// emusbk_panel_mixerpage.c
int PanelWantLoadProf(void);
HFONT RecFontForInk(HDC hdc, HFONT base, wchar_t ch, int want_px, const wchar_t* face);
void RecDrawGlyphCentred(HDC hdc, const RECT* rc, wchar_t ch, COLORREF colour);
PanelState* RecPanelState(HWND hPage);
void RecUiRefresh(PanelState* st);
INT_PTR CALLBACK PageMixerProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
// emusbk_panel_status.c
INT_PTR CALLBACK PageStatusProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
// emusbk_panel_about.c
INT_PTR CALLBACK PageAboutProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
// emusbk_panel_tray.c
void TrayAdd(PanelState* st);
void TrayNotify(PanelState* st, const wchar_t* title, const wchar_t* text);
// Every balloon TrayNotify was asked for, newest first ([0]), the last
// TRAY_NOTICE_MAX of them, kept across restarts - the Status tab's
// "Notifications" window.
#define TRAY_NOTICE_MAX 20
typedef struct {
    __time64_t when;
    wchar_t    title[64];
    wchar_t    text[300];
} TrayNotice;
int               TrayNoticeCount(void);
const TrayNotice* TrayNoticeAt(int i);
// The "Notifications" window: the list above, modal over `owner`'s
// top-level window.
void              NoticesDialog(HWND owner);
void TrayRemove(PanelState* st);
void TraySetTip(PanelState* st, const wchar_t* tip);
int AutostartGet(void);
void AutostartSet(int enable);
void PanelShowFromTray(HWND hDlg);
void TrayShowMenu(HWND hDlg);
// emusbk_panel_status.c
void HubStatusTick(PanelState* st);
// emusbk_panel_hubclient.c - the hub service, as this panel sees it.
typedef enum {
    HUBSVC_STOPPED = 0,       // not running (no instance)
    HUBSVC_STARTING,          // asked to start, or running with nothing published yet
    HUBSVC_RUNNING,           // running and publishing
    HUBSVC_NOT_RESPONDING,    // running, but its status stopped arriving
    HUBSVC_STOPPING           // asked to stop, still there
} HubServiceState;
// Why the last Start did not take (HubServiceView.start_failed; 0 = it did).
#define HUBSVC_FAIL_LAUNCH  1     // emusbk_hubd.exe could not be launched at all
#define HUBSVC_FAIL_EXITED  2     // launched, but gone before it published a status
typedef struct HubServiceView {
    HubServiceState    state;
    unsigned           pid;           // the service's pid when known, else 0
    unsigned long long age_ms;        // NOT_RESPONDING: since its last status
    int                restarting;    // a Restart is between its stop and start
    int                start_failed;  // STOPPED because the last Start did not take: HUBSVC_FAIL_*
    int                killed;        // a Stop was ignored and escalated to a kill
} HubServiceView;
// Fill st->m.hub_api with the service's client (start/stop left NULL).
void HubClientBind(EmuHubApi* api);
// Run `path` (with `args`, or NULL) through the desktop shell, at the
// shell's level - never an elevated panel's. On an STA thread.
HRESULT PanelShellLaunch(const wchar_t* path, const wchar_t* args, int show_cmd);
// Once per status tick: the service's state, and - when RUNNING - its
// status copied into *status (struct_size set by the caller).
void HubServiceTick(HubServiceView* v, EmusbkHubStatus* status);
void HubServiceStart(void);
void HubServiceStop(void);
void HubServiceRestart(void);
LONG HubClientIdentify(const wchar_t* instance_id);

// emusbk_panel_latcal.c - "Calibrate latency" on a device's menu.
void LatCalDialog(HWND owner, PanelState* st, int dev_index);

// emusbk_panel_fwupdate.c - "Update firmware" on a device's menu.
void FwUpdateDialog(HWND owner, PanelState* st, int dev_index);

// emusbk_panel_delay.c - "Output delay" on a device's menu. 1 when a
// setting was stored (the caller repopulates the list).
int OutDelayDialog(HWND owner, PanelState* st, int dev_index);

#endif // EMUSBK_PANEL_INTERNAL_H
