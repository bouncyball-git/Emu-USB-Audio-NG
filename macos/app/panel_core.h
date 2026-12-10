// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_core.h - the control panel's model, for the Swift app (docs/
// macos-plan.md, step 5).
//
// The app is the Linux app's shape (linux/app): it owns no hardware and no
// audio - emusbk-hubd does. It reads the shared model's stores, draws them,
// and writes a setting back; every RULE is the model's (which matrix cell
// is allowed, what a click does, which controls a box has, which names are
// valid), so the Mac panel cannot disagree with Windows or Linux about any
// of them. This layer only turns the model's wchar_t strings and tables
// into UTF-8 and plain ints that Swift reads without ceremony.
//
// One model per process, like hubclient's one hub: every call is on the
// main thread (the SwiftUI app's), so nothing here locks.

#ifndef EMUSBK_APP_PANEL_CORE_H
#define EMUSBK_APP_PANEL_CORE_H

#include <dispatch/dispatch.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- life --------------------------------------------------------------------
// Once at launch: the model, the hub client. Then Reload for the rack
// (devices, virtuals, routing) and HubTick for the daemon's status.
void PanelInit(void);
void PanelReload(void);
int  PanelHubTick(void);                    // 1 if emusbk-hubd answers
// 1 while the mixer's bus runs (a destination, the pump going): what the
// recorder records from.
int  PanelBusRunning(void);
// The daemon's version ("1.0.0.1"), "" when it does not answer.
void PanelVersion(char* out, int cap);
// The daemon's "changed" (a box or a virtual came or went), on `q`.
void PanelOnChanged(dispatch_queue_t q, void (*cb)(void* ctx), void* ctx);

// ---- devices -------------------------------------------------------------------
typedef struct PanelDev {
    char name[64];           // "0404 USB"
    char key[16];            // the routing key, hw_<8hex>
    char uid[160];           // the instance id: the Core Audio device UID
    char state[32];          // "connected", "in an aggregate", "not connected"
    char firmware[32];       // from the daemon, "" if it has not read it
    int  present;
    // The stored settings (the device key; the daemon reads the same).
    int  rate, buffer, urbs, poll_us, channels, request_ms;
    int  hp_source, clock_source, spdif_format, soft_limit;
    // Which controls this model has (the contract's table, engine/emusbk_contract.h).
    int  has_hp, has_clock, has_spdif, has_limit, has_4ch;
    // What the contract leaves of the poll choice at these settings:
    // 0 free, 500 or 1000 = forced (and `poll_note` says why).
    int  poll_forced;
    char poll_note[200];
    // The daemon's view: its engines (0 = it does not run the box).
    int  running, idle, out_with_hub, in_with_hub, settings_stale;
    int  client;             // a Core Audio program streams on it now (not just engines kept up)

    // The Windows panel's Devices list (emusbk_panel_devtab.c), cell by cell.
    char label[80];          // the panel's name for it ("0404 (1)", or its original with Show original names)
    char in_use[160];        // "-", "emusbk hub", "Core Audio" ...
    char status[24];         // Disconnected / Streaming / Idle ...
    char channels_text[8];   // "2/2", "4/4"
    int  tint;               // PANEL_TINT_*

    // The Windows settings page's extras: "Force" beside the buffer size
    // (ForceBufferSize), "Auto-sync rate" (AutoSyncSpdif, the hub follows the
    // S/PDIF input's rate), the Info group's S/PDIF readout - the input's rate
    // and lock from the hub's box status block, in the page's words - and how
    // many input channels a 4-channel mode gives (4 on a 0404, 2 on a 0204).
    int  force_buffer, auto_sync;
    char spdif[64];
    int  in_ch_4;
    long out_delay_us;       // the mixer's audio held back to this box (Output delay), 0 = none
    long dropouts;           // URB errors since the daemon added the box; -1 = not known
} PanelDev;

// The Windows settings page's buffer list for a rate: 1, 2, 4, 8, 16, 32 and
// 64 ms in frames, snapped to the rate (kRateBufferChoices). Count.
int  PanelBufferChoices(int rate, int* out, int cap);

enum {                       // the row tints (DevStatusBk): none, red, green, yellow
    PANEL_TINT_NONE = 0, PANEL_TINT_RED, PANEL_TINT_GREEN, PANEL_TINT_YELLOW,
};

// The device names: the panel's labels, or the boxes' own ("Show original names").
int  PanelShowOriginalNames(void);
void PanelSetShowOriginalNames(int on);
// Rename device i: 0 = done, else the model's EMU_NAME_* refusal (PanelNameRefusal).
int  PanelDevRename(int i, const char* name);
// Forget a disconnected device's stored settings and name. 1 = done.
int  PanelDevForget(int i);
// "Dump descriptor" / "+ probe...": the daemon's report on device i, written
// to a .txt in the temporary folder (the Windows panel's
// emusbk_descriptor_<pid>_<tick>.txt) for the app to open. 1 with its path
// in `path`; 0 with the reason there.
int  PanelDevDumpDescriptor(int i, int probe, char* path, int cap);

// ---- Update firmware (the Windows dialog's checks and words) -----------------------
// 0 = device i can be updated; else why not: 1 not connected, 2 not a model
// E-MU's firmware is for (the 0204), 4 in use (a program, the hub).
int  PanelFwBlocked(int i);
// The dialog's text: "Write E-MU firmware to X. ... v8.04, SHA-256:\n<hex>".
void PanelFwIntro(int i, char* out, int cap);
// "This box runs firmware 8.04 (built 19.11.2007)." (the hub's reading).
void PanelFwCurrent(int i, char* out, int cap);
// Read and check a file: the verdict and its SHA-256, as Windows words them.
// 1 = a known image (Update may send it), 0 = not.
int  PanelFwCheckFile(const char* path, char* out, int cap);
// The image's version, for the question before writing: major << 8 | minor, or -1.
int  PanelFwFileVersion(const char* path);
// Send it: HUBD_FW_START_* (-1 = the daemon does not answer, -2 the file
// could not be read). Then the progress (the daemon's status).
int  PanelFwStart(int i, const char* path);
int  PanelFwStatusGet(int* phase, unsigned* done, unsigned* total, int* intact, int* version_after,
                      char* message, int cap);

// ---- Output delay (the shared model's; the hub applies it) ------------------------
// Device i's setting: listener (Time-align speakers) or not, and its figure -
// microseconds in Time mode, millimetres in Time-align. 1 if it has one.
int  PanelDelayGet(int i, int* listener, long* us, long* mm);
void PanelDelaySet(int i, int listener, long us, long mm);   // us 0 in Time mode = no setting
long PanelDelayUsForMm(long mm, int temp_c10);
long PanelDelayMmForUs(long us, int temp_c10);
long PanelDelayMaxUs(void);
int  PanelDelayImperial(void);
void PanelDelaySetImperial(int on);
int  PanelDelayTempC10(void);
void PanelDelaySetTempC10(int c10);
// The farthest OTHER time-aligned box: its distance (mm) and name; the count of others.
int  PanelDelayFarthest(int i, long* far_mm, char* name, int cap);

// ---- Notifications (the Windows tray's RecentNotices, the same store) -------------
// "<unix time>\t<title>\t<text>" lines, newest first.
int  PanelNotices(char* out, int cap);
void PanelNoticesClear(void);
// The next thing to tell the user, as the Windows tray does (emusbk_panel_
// status.c): the record the hub left (EMUSBK_REG_HOST_NOTICE_VALUE - taken,
// and said only if under a minute old), or capture routes the model dropped.
// Worded as Windows words it; recorded in the list. 1 if there is one.
int  PanelNoticeTake(char* title, int tcap, char* text, int xcap);
// Keep a notice in the list (newest first, the last 20), as TrayNotify does.
void PanelNoticeRecord(const char* title, const char* text);
// The hub service's pid, 0 = not running.
int  PanelHubdPid(void);
// What the Devices and Router pages show, and the Status page's text, each
// as one number: the app redraws a page only when its number moved.
unsigned PanelShownSig(void);
unsigned PanelStatusSig(void);

int  PanelDevCount(void);
int  PanelDevGet(int i, PanelDev* out);
// Write the settings fields of `s` to device i's key - only the controls its
// model has - and nudge. 1 on success.
int  PanelDevApply(int i, const PanelDev* s);
// Restart the box with its stored settings: 0 done, -1 no such box / no
// daemon, -2 deferred (a direction is with the hub).
int  PanelDevRestart(int i);

// ---- the matrix --------------------------------------------------------------------
enum {
    PANEL_CELL_ABSENT    = 1,       // not a place a route can go (draw nothing)
    PANEL_CELL_FORBIDDEN = 2,       // a refused combination (grey)
    PANEL_CELL_CYCLE     = 4,       // would close a loop (inert, grey)
    PANEL_CELL_ROUTED    = 8,
    PANEL_CELL_HELD      = 16,      // routed but suspended (a rate clash)
    PANEL_CELL_FLOWING   = 32,      // routed and carrying audio (pale green)
    PANEL_CELL_STALLED   = 64,      // routed, not carrying: held, or a box absent (pale red)
};
enum {                              // what a row (or column) is: the separators fall between kinds
    PANEL_ROW_MIXER = 0, PANEL_ROW_ENDPOINT, PANEL_ROW_BRIDGE, PANEL_ROW_VAUX,
    PANEL_ROW_DEVICE, PANEL_ROW_AGGREGATE,
};
int  PanelMatrixRowKind(int r);
int  PanelMatrixColKind(int c);
// The index into the virtual list of an endpoint row, or -1.
int  PanelMatrixRowVirt(int r);
// The device index of a device row, or -1.
int  PanelMatrixRowDev(int r);
// Row r is an aggregate: its index (PanelAgg*), else -1.
int  PanelMatrixRowAgg(int r);
// The selector on a ticked Mixer-row cell: which mix the destination gets
// ("Mix0".."Mix3"), -1 where there is none.
int  PanelMatrixCellMix(int r, int c);
void PanelMatrixSetCellMix(int c, int mix);
// A routed cell's stereo pair on a 4-channel box (1/2 = 0, 3/4 = 1): how
// many it has (0 = no selector), which, and set it.
int  PanelMatrixCellPairCount(int r, int c);
int  PanelMatrixCellPair(int r, int c);
void PanelMatrixSetCellPair(int r, int c, int pair);
// Mirroring: the mixer's cell into an aggregate ticks several pairs.
int      PanelMatrixCellMirrors(int r, int c);
unsigned PanelMatrixCellPairMask(int r, int c);
void     PanelMatrixToggleCellPair(int r, int c, int pair);
// A pair's box in an aggregate, and " (clock master)" on hardware sync.
void     PanelMatrixPairNote(int r, int c, int pair, char* out, int cap);
// A right-click: the cell back to neutral (its mix to 0).
void PanelMatrixResetCell(int r, int c);
// The tooltip the Windows matrix shows for a cell.
void PanelMatrixCellTip(int r, int c, char* out, int cap);
// A Vaux's row or column name: what it is, where, its state. "" for others.
void PanelMatrixHeaderTip(int i, char* out, int cap);
// Reset routing: every route out of these rows, or (n = 0) every route.
void PanelRoutingReset(const int* rows, int n);
// "Keep devices open": Mixer\HoldDevice.
int  PanelHoldDevices(void);
void PanelSetHoldDevices(int on);
int  PanelMatrixRows(void);
int  PanelMatrixCols(void);
void PanelMatrixRowName(int r, char* out, int cap);
void PanelMatrixColName(int c, char* out, int cap);
int  PanelMatrixCell(int r, int c);         // PANEL_CELL_* bits
int  PanelMatrixColHubOwned(int c);         // the hub streams the mix to this column's device
// A click on a cell: the model's rules (eviction, loops, the store), then a nudge.
void PanelMatrixClick(int r, int c);

// ---- the virtual endpoints (one kind on the Mac: Vaudio) ---------------------------
int  PanelVirtCount(void);
void PanelVirtName(int i, char* out, int cap);
void PanelVirtSuggest(char* out, int cap);  // "Vaudio2"
// 0 added; > 0 the model's EMU_NAME_* refusal; -1 no free slot; -2 not written.
int  PanelVirtAdd(const char* name);
// Why a name was refused, for the dialog (the model's codes in words).
const char* PanelNameRefusal(int code);
void PanelVirtRemove(int i);                // and every route through it
// The Add endpoint dialog: the names `count` of `typed` would create, as its
// preview line ("Creates: Vaudio2" / "Creates: A, B  (2 endpoints)"); the
// free slots; and the batch itself (0 = all added, else the first refusal).
int  PanelVirtBatchPreview(const char* typed, int count, char* out, int cap);
int  PanelVirtFreeSlots(void);
int  PanelVirtAddBatch(const char* typed, int count);
// Rename endpoint i: routing and mixer settings follow. 0 = done, else a refusal.
int  PanelVirtRename(int i, const char* name);
// The endpoint's settings (Open settings): its buffer in ms (0 = default) and
// whether programs are offered only that size.
void PanelEndpointSettingsGet(int i, int* ms, int* force);
void PanelEndpointSettingsSet(int i, int ms, int force);

// ---- the mixer's bus rate ------------------------------------------------------------
int  PanelBusRate(void);
int  PanelBusRateCount(void);
int  PanelBusRateAt(int i);
void PanelBusRateSet(int hz);

// ---- status --------------------------------------------------------------------------
// The daemon's state as text (the Linux status page's), and one line for the
// menu bar. Each returns the length written.
int  PanelStatusText(char* out, int cap);
// "Show load": Mixer\ShowLoad, and the hub's measurement on or off with it.
int  PanelShowLoad(void);
void PanelSetShowLoad(int on);
int  PanelSummary(char* out, int cap);

#ifdef __cplusplus
}
#endif
#endif
