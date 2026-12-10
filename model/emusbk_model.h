// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_model.h - the control panel's MODEL: what the user has (devices,
// virtual endpoints, aggregates), how it is wired (the routing matrix),
// and what the hub reports about it. No window handles, no Win32.
//
// This is the state the Windows control panel and the Mac control app
// both present (docs/macos-plan.md item 3). It was carved out of the
// panel's `PanelState`, which now embeds it as `m`: the dialogs read and
// write `st->m.devs`, `st->m.routing` and so on, and the model API in
// this directory takes an `EmuModel*`.
//
// Plain C, so Swift imports it directly. Wide strings throughout, as the
// engine and the settings store use them.

#ifndef EMUSBK_MODEL_H
#define EMUSBK_MODEL_H

#include "../engine/emusbk_transport.h"   // EmusbkDeviceInfo
#include "../engine/emusbk_devname.h"     // a box's name
#include "../engine/emusbk_limits.h"      // EMU_SLOT_*
#include "../engine/emusbk_box_settings.h" // a box's stored settings and their defaults
#include "../hub/emusbk_hub.h"            // EmusbkHubStatus
#include "../net/emusbk_netallow.h"       // EmuNetAllow: the listening Vauxes' allowed list

#ifdef __cplusplus
extern "C" {
#endif

// Capacities. The ASIO driver registers 16 device slots and 32 virtual
// slots; the matrix is sized for the mixer bus plus every endpoint.
#define EMU_MODEL_MAX_DEVS   16
#define EMU_MODEL_MAX_SLOTS  32

// Longest name a virtual or bridge endpoint may be given.
//
// A cap is needed because the name is a matrix COLUMN HEADER, and a
// column is floored at its own header's width - so without one, a long
// name could push the grid arbitrarily wide and there would be nothing
// the user could do about it but rename the endpoint. 32 is generous for
// "Studio Out" or "Cue A" and still bounds the table.
#define EMU_ENDPOINT_NAME_MAX  32

// The buffer a device's settings key starts with (frames): the box
// settings' default, which the ASIO driver advertises.
#define EMUSBK_DEFAULT_BUFFER_FRAMES   EMU_BOXSET_DEFAULT_BUFFER_FRAMES

// A virtual endpoint (or bridge, or aggregate): one of the 32
// pre-allocated slots, named by the user. Or a VAUX, which is no slot
// (slot_idx -1) but sits in the same list (EMU_SLOT_VAUX).
typedef struct {
    int     slot_idx;        // 0..31, position in the CLSID slot table; -1 = a Vaux
    wchar_t name[80];
    // EMU_SLOT_VIRTUAL, EMU_SLOT_BRIDGE, EMU_SLOT_AGGREGATE or
    // EMU_SLOT_VAUX. Virtual ASIO endpoints, system-audio BRIDGES and
    // VAUXES share this one list, because everything downstream is
    // keyed by the bare NAME - the ring hash, the routing keys, the matrix
    // labels, the mixer member list. The CLSID is only a consequence of
    // being a slot, and only for virtuals.
    int     kind;
} VirtualEntry;

// The endpoint list's capacity: every slot, and every Vaux after them.
#define EMU_MODEL_MAX_ENDPOINTS (EMU_MODEL_MAX_SLOTS + EMUSBK_MAX_VAUX)

// The matrix has one fixed row/column (the mixer bus) plus every endpoint
// (bridges, virtuals, Vauxes) and every device, and aggregates after
// the devices. Square.
#define EMU_MODEL_MATRIX_N (1 + EMU_MODEL_MAX_ENDPOINTS + EMU_MODEL_MAX_DEVS)

// The hub's surface: a function table the platform fills. On Windows the
// panel binds the ASIO DLL's exports (GetProcAddress); an entry left
// NULL means an older DLL, and the feature it serves stays disabled. On
// the Mac the control app fills it with property calls into the HAL
// plug-in that hosts the hub. The model itself uses only nudge: it wakes
// the hub's supervisor so a routing edit takes effect now rather than
// on its next tick.
typedef struct EmuHubApi {
    void (*nudge)(void);
    int  (*start)(void);                    // 1 = running
    void (*stop)(void);
    int  (*get_status)(EmusbkHubStatus* out);
    void (*set_load_prof)(int on);
    // The recorder: all present or all absent.
    int  (*rec_arm)(const wchar_t* base_path, int fmt);
    void (*rec_unarm)(void);
    int  (*rec_start)(void);
    void (*rec_pause)(int paused);
    void (*rec_stop)(void);
    int  (*rec_status)(EmusbkHubRecStatus* out);
} EmuHubApi;

typedef struct EmuModel {
    // ---- devices -------------------------------------------------------
    // Present devices FIRST, then devices that hold an ASIO slot binding
    // but are not currently connected. Both kinds live in one array so
    // the routing matrix, the device list and the hw_<hash> routing keys
    // all work off a single index space - a disconnected device keeps
    // its row, its column and its ticks instead of vanishing from the
    // UI while its routing quietly stays in the store.
    //
    // devs[] is PARTITIONED: unaggregated first, then the members of
    // aggregates. n_devs_routable is how many the MATRIX sees: it simply
    // stops early, and every "row - 1 - n_virtuals" conversion keeps
    // working untouched - indices 0..n_devs_routable-1 ARE the routable
    // devices. That is the whole reason for a partition rather than a
    // lookup table: the dangerous half, the twelve places that turn a
    // coordinate into a device, needs no edit at all.
    EmusbkDeviceInfo devs[EMU_MODEL_MAX_DEVS];
    int              n_devs;          // present + bound-absent
    int              n_devs_present;  // just the ones actually connected
    int              n_devs_routable; // how many the matrix sees (see above)
    // Whether each device is actually connected RIGHT NOW.
    //
    // This used to be positional: enumeration put present devices first
    // and n_devs_present was the boundary, so "is it connected" was
    // `idx < n_devs_present` in fifteen places. That forced the list to
    // be sorted in two blocks - connected A-Z, then disconnected A-Z -
    // because one global sort would let a disconnected device land at a
    // low index and read as connected everywhere. With the flag explicit
    // the order is free, so the rows sort A-Z as one list and a device
    // keeps its place when it is switched off.
    int              dev_present[EMU_MODEL_MAX_DEVS];
    // Slot index each bound-absent device came from, so "Forget" knows
    // which binding to remove. -1 for present devices.
    int              dev_slot[EMU_MODEL_MAX_DEVS];
    // What each device is CALLED - "0404 (2)" (engine/emusbk_devname.h) -
    // in every list, header, strip and row. devs[].family_name is the
    // MODEL ("0404 USB"): presets record and match boxes by it, so it is
    // never shown as a box's name. Parallel to devs[] and moved with it by
    // the sort and the partition, like dev_slot[] and dev_present[].
    wchar_t          dev_name[EMU_MODEL_MAX_DEVS][EMUSBK_DEV_NAME_CCH];
    // What the PANEL shows for each device: the name the user renamed it
    // to (DeviceLabelSet), else dev_name[] - and dev_name[] for every box
    // while "Show original names" is ticked. Shown, never matched: the hub
    // labels its rows, members and strips with dev_name[], so anything
    // compared against the hub, stored or keyed reads dev_name[] - and
    // the hub, the ASIO driver and DAWs keep the box's own name. Parallel
    // to devs[] like dev_name[], and moved with it.
    wchar_t          dev_label[EMU_MODEL_MAX_DEVS][EMUSBK_DEV_NAME_CCH];
    // DeviceIsRegistered() cached per device: the list's custom draw
    // needs it on every paint, and it reads the store.
    unsigned char    dev_registered[EMU_MODEL_MAX_DEVS];
    // 1 while this device belongs to an aggregate. It is then not its
    // own device any more: it takes no routing, and opening it alone
    // would fight the aggregate for both its interfaces.
    unsigned char    dev_aggregated[EMU_MODEL_MAX_DEVS];
    // Dead owner pid already reported for this device, so the balloon
    // fires once per crash rather than on every refresh tick. 0 = armed.
    DWORD            dev_stale_pid[EMU_MODEL_MAX_DEVS];

    // ---- endpoints -----------------------------------------------------
    // AGGREGATES ARE NOT IN virtuals[], and that is the whole point.
    //
    // That array's order IS the matrix row and column order, so anything
    // in it gets a row and a column. An aggregate is a bundle of hardware
    // addressed as one ASIO device, with its own block after the devices
    // (see the matrix layout below); filtering it out at every matrix
    // site was the alternative, and it is how "a column is not a strip
    // index" happened in the mixer.
    // Bridges A-Z, then virtuals A-Z, then VAUXES A-Z.
    VirtualEntry     virtuals[EMU_MODEL_MAX_ENDPOINTS];
    int              n_virtuals;
    VirtualEntry     aggregates[EMU_MODEL_MAX_SLOTS];
    int              n_aggregates;
    // VAUXES (docs/vaux-plan.md): a Player on another machine, both
    // ways - an endpoint like a Vasio, so they are the LAST n_vaux
    // entries of virtuals[] (EMU_SLOT_VAUX) and take their rows and
    // columns from it. Not slots - a settings key each
    // (EMUSBK_REG_VAUX_W\<name>, HKCU, no elevation). This is the same
    // names, in the same order, for the code that wants the Vauxes
    // alone: vaux[i] is virtuals[MatrixNetColFirst(m) - 1 + i].
    wchar_t          vaux[EMUSBK_MAX_VAUX][80];
    int              n_vaux;

    // ---- the routing matrix ----------------------------------------------
    // Indexed [row][col] where:
    //   row 0            = Mixer Out,
    //   rows 1..V        = virtual V-1 in `virtuals[]` (its OUTPUT as a source;
    //                      bridges, then Vasios, then Vauxes),
    //   rows V+1..V+M    = hardware M-1 in `devs[]` (its CAPTURE as a source),
    //   rows after that  = aggregates, in `aggregates[]` order;
    //   col 0            = Mixer In,
    //   cols 1..V        = virtual input V-1 in `virtuals[]`,
    //   cols V+1..V+M    = hardware M-1 in `devs[]` (its PLAYBACK as a dest),
    //   cols after that  = aggregates.
    // Rows are sources, columns are destinations; a virtual appears on
    // both axes - its output as a row, its input as a column - and
    // hardware too: capture as a row, playback as a column. hw-row x
    // hw-col cells are forbidden: device-to-device routing has no engine
    // to carry it. Persisted under Routing\<row-key>\<col-key>; live
    // edits write through immediately so changes survive a panel close.
    // 0 = off, 1 = live, 2 = ticked but SUSPENDED by a device rate clash.
    unsigned char    routing[EMU_MODEL_MATRIX_N][EMU_MODEL_MATRIX_N];
    // Routes dropped by the load's single-source repair, pending a tray
    // balloon. Counted rather than reported on the spot: the load runs
    // before the tray icon exists, and a route silently disappearing is
    // exactly what the user must not experience.
    int              routing_dropped;
    // Last rates seen while a device's two directions AGREED. When a
    // clash appears with no click to blame it on, whichever of the two
    // has moved since is the disrupter, and that is the side held. See
    // MatrixSyncSuspended. 0 = nothing recorded yet.
    int              clash_last_bus[EMU_MODEL_MAX_DEVS];
    int              clash_last_vrate[EMU_MODEL_MAX_DEVS];

    // ---- what the hub reports ---------------------------------------------
    // Latest hub snapshot (refreshed on the status tick). The routing
    // matrix reads it to show WHICH hardware column the hub currently
    // owns - a checked Mixer Out -> device cell means the hub holds that
    // device's streaming pipe, so no other app can open it.
    EmusbkHubStatus  hub;
    int              hub_valid;
    // The process hosting the hub when that is NOT this app - on Windows
    // the hub service (emusbk_hubd.exe), from its status block - so a
    // device claim published by that process reads as the hub's. 0 =
    // unknown or none; left 0 where the platform has nothing to fill it.
    unsigned long    hub_host_pid;

    // ---- the hub, as the control app reaches it -------------------------------
    EmuHubApi        hub_api;
} EmuModel;

// =====================================================================
// Keys and formats: the store's paths, which are the panel/hub contract.
// =====================================================================
#define EMUSBK_ROUTE_KEY_CCH 96
#define ROUTING_SINKMIX_KEY  EMUSBK_REG_MIXER_W L"\\SinkMix"
#define ROUTING_SINKPAIR_KEY EMUSBK_REG_MIXER_W L"\\SinkPair"
#define ROUTING_SRCPAIR_KEY  EMUSBK_REG_MIXER_W L"\\SourcePair"
#define AGG_KEY_FMT          EMUSBK_REG_AGGREGATES_W L"\\%ls"

// The per-pair statistics an aggregate endpoint and the hub publish
// (EmuAggPairStats in hub/emusbk_aggregate_cfg.h - mirrored here, like
// every other cross-process struct a reader keeps its own copy of).
// APPEND-ONLY: a field inserted mid-struct there and not here reads the
// wrong offsets silently.
typedef struct {
    LONG struct_size;
    LONG in_age;
    LONG in_starves;
    LONG in_live;
    LONG out_avail;
    LONG out_queue;
    LONG out_underruns;
    LONG out_ppm;
    LONG out_live;
} AggPairStatsView;

// =====================================================================
// The model API (emusbk_model.c). Behaviour and names are the panel's;
// only the first argument changed.
// =====================================================================

// The stable hash of a device instance id / endpoint name, the same
// FNV-1a the contract keys everything by.
unsigned int InstanceIdHash(const wchar_t* s);
// A registry-safe fragment of an instance id (the driver's own rule).
void SanitiseInstanceForKey(const wchar_t* in, wchar_t* out, size_t cch);
// One value from a device's own settings; 1 = present.
int  ReadDeviceDword(const wchar_t* instance_id, const wchar_t* value_name, DWORD* out);
// Materialise a device's settings key with its defaults (absent values only).
void EnsureDeviceKey(const wchar_t* instance_id, const char* family_name_a);

// The mixer bus rate the user set, validated, with the hub's fallback.
#define EMU_MIXER_RATE_COUNT 6
extern const int kMixerRates[EMU_MIXER_RATE_COUNT];   // 44.1k .. 192k
int   MixerRateIsValid(DWORD r);
DWORD MixerRateGet(void);
int   MixerBusRateHz(void);
// A sink on External clock sets the bus rate (the hub's EmuBusRateFollow):
// the followed rate and its device's name, or 0 on the stored setting.
int   MixerRateFollowed(const EmuModel* m, wchar_t* from, size_t cch);
// The rate the bus runs at: the followed one, else MixerRateGet().
DWORD MixerRateEffective(const EmuModel* m);
// A hw_ key's device name as shown (dev_label[]), or the key when no
// connected device has it.
void  ModelHwKeyName(const EmuModel* m, const wchar_t* key, wchar_t* out, size_t cch);

// A box renamed in the panel (dev_label[]). Stored per box under
// EMUSBK_REG_DEVLABELS_W, by hw_ key; read by DevicesEnumerate alone.
// DeviceLabelCheck says why a name is refused for device `dev`, or
// EMU_NAME_OK; an empty name, or the box's own name, is OK and means
// "back to its own name". DeviceLabelSet stores it (empty / own = removed)
// and returns 1 when the store took it - the caller re-enumerates.
#define EMU_DEV_LABEL_MAX 32      // characters
int  DeviceLabelCheck(const EmuModel* m, int dev, const wchar_t* name);
int  DeviceLabelSet(const EmuModel* m, int dev, const wchar_t* name);
// The panel's name for device `dev` whatever the switch below says: the
// stored one, else the box's own. The rename dialog opens on it.
void DeviceLabelGet(const EmuModel* m, int dev, wchar_t* out, size_t cch);
// "Show original names" (Devices tab, off by default): every dev_label[]
// is the box's own name, renames kept but not shown. A DWORD beside the
// names; the caller re-enumerates after setting it.
#define EMU_DEV_LABEL_SHOW_ORIGINAL L"ShowOriginal"
int  DeviceLabelsShowOriginal(void);
int  DeviceLabelsSetShowOriginal(int on);
// Drop a box's stored name by its instance id (Forget device).
void DeviceLabelForget(const wchar_t* instance_id);

// OUTPUT DELAY (owner, 2026-10-30): per box, the mixer's audio to it held
// back up to 1.5 s (hub/emusbk_delay.h). The ONE place time and distance meet: the hub
// reads only the applied microseconds this writes (EMUSBK_REG_OUTDELAY_W).
//   TIME      `value` = microseconds
//   DISTANCE  `value` = millimetres: the time sound takes to cover them.
//             The panel no longer writes it (its Time mode shows the delay
//             and that distance side by side, and stores the time); read
//             for a setting stored before
//   LISTENER  is the panel's "Time-align speakers"
//   LISTENER  `value` = millimetres from the box's speaker to the listening
//             place; the farthest such box gets 0 and each nearer one the
//             difference, so all arrive together
// Sound travels at 331.3 + 0.606 * T m/s (T in C, dry air). Altitude does
// not enter: pressure and density cancel; temperature is the whole story.
#define EMU_DELAY_MODE_TIME      0
#define EMU_DELAY_MODE_DISTANCE  1
#define EMU_DELAY_MODE_LISTENER  2
#define EMU_DELAY_MAX_US_MODEL   1500000UL   // = EMU_DELAY_MAX_US (hub): 1.5 s
#define EMU_DELAY_TEMP_DEFAULT   200         // tenths of a degree C: 20.0 C
#define EMU_DELAY_TEMP_MIN       (-300)      // -30 C
#define EMU_DELAY_TEMP_MAX       500         // +50 C
double        OutDelaySpeedOfSound(int temp_c10);                 // m/s
unsigned long OutDelayUsForMm(unsigned long mm, int temp_c10);    // clamped to the max
unsigned long OutDelayMmForUs(unsigned long us, int temp_c10);
// 1 and the box's stored setting; 0 (mode TIME, 0, 0) when it has none.
int           OutDelayGet(const wchar_t* hw_key, int* mode, unsigned long* value,
                          unsigned long* applied_us);
unsigned long OutDelayAppliedUs(const wchar_t* hw_key);
// Store a box's setting and recompute every box (a LISTENER change moves
// the others); nudges the hub. Clear drops the box's setting.
void          OutDelaySet(EmuModel* m, const wchar_t* hw_key, int mode, unsigned long value);
void          OutDelayClear(EmuModel* m, const wchar_t* hw_key);
// Every box's delay gone; the units and temperature stay (a preset load).
void          OutDelayClearAll(EmuModel* m);
void          OutDelayRecompute(EmuModel* m);
// For every box: units shown (0 metric, 1 imperial) and the room's
// temperature, tenths of a degree C. Setting the temperature recomputes.
int           OutDelayImperial(void);
void          OutDelaySetImperial(int imperial);
int           OutDelayTempC10(void);
void          OutDelaySetTempC10(EmuModel* m, int temp_c10);
// A label the HUB wrote - a member, sink, mesh end, "<box> DST 3/4",
// "<box> SRC", "<box> (absent)", or a ", " list of those - as the panel
// shows it: a box's own name at its start becomes its dev_label[]. Any
// other text is copied unchanged. The hub's text stays the key; this is
// for display only.
void ModelShownLabel(const EmuModel* m, const wchar_t* hub_label, wchar_t* out, size_t cch);

// Aggregate membership, as stored: a comma-separated list of hw_ keys.
int  AggregateMembersGet(const wchar_t* name, wchar_t* out, size_t cch);
int  AggregateListHas(const wchar_t* list, const wchar_t* hw_key);
// HARDWARE SYNC'S RULE 1 (owner, 2026-10-20): 1 when every key in `list`
// is a device this model knows to be a 0404 (connected or remembered).
// Anything else - another model, or a box it does not know - is 0: the
// software clock, no exception. AggregateMembersSet enforces it on every
// write; the panel uses it to grey the Hardware choice.
int  AggregateAll0404(const EmuModel* m, const wchar_t* list);
int  AggregateCount(const wchar_t* list);

// The matrix's shape.
int  MatrixRowCount(const EmuModel* m);
int  MatrixColCount(const EmuModel* m);
int  MatrixAggColFirst(const EmuModel* m);
int  MatrixColIsAggregate(const EmuModel* m, int c);
// The Vaux block: the end of the endpoint block, rows and columns
// alike (the matrix is square, so a row index asks the same question).
// Index into m->vaux via c - MatrixNetColFirst(m).
int  MatrixNetColFirst(const EmuModel* m);
int  MatrixColIsVaux(const EmuModel* m, int c);
void RoutingRowKey(EmuModel* m, int row, wchar_t* out, size_t cch);
void RoutingColKey(EmuModel* m, int col, wchar_t* out, size_t cch);

// Per-column and per-row choices: which mix a sink takes, which pair a
// sink or source uses.
int  RoutingSinkMixGet(EmuModel* m, int col);
void RoutingSinkMixSet(EmuModel* m, int col, int mix);
int  RoutingSinkPairCount(EmuModel* m, int col);
int  RoutingSinkPairGet(EmuModel* m, int col);
void RoutingSinkPairSet(EmuModel* m, int col, int pair);
// MIRRORING (owner, 2026-10-30): every pair the MIXER plays on in an
// aggregate column, bit p = pair p (EMUSBK_REG_SINKPAIRS_W). Get always has
// the sink pair above in it, and answers that pair alone for any other
// column. Set keeps at least one pair, makes the lowest the sink pair, and
// is refused for anything but an aggregate. RoutingSinkPairSet - one pair -
// clears the rest.
unsigned RoutingSinkPairMaskGet(EmuModel* m, int col);
void     RoutingSinkPairMaskSet(EmuModel* m, int col, unsigned mask);
int  RoutingSrcPairCount(EmuModel* m, int row);
int  RoutingSrcPairGet(EmuModel* m, int row);
void RoutingSrcPairSet(EmuModel* m, int row, int pair);

// The cells: load them all (with the single-source repair), save one.
void RoutingLoadAll(EmuModel* m);
void RoutingSaveCell(EmuModel* m, int row, int col, int checked);

// Live state read from other processes' published blocks.
int  AggregateLiveState(const wchar_t* name, int* streaming, int* buffer_frames, DWORD* host_pid);
int  AggregatePairStats(const wchar_t* agg_name, int pair, AggPairStatsView* out);

// The rules: what a cell means, when a device's two directions clash,
// which side is held, what a click does, and which cells would close a
// routing cycle.
int  MatrixCellDevice(EmuModel* m, int r, int c, int* is_playback);
// 1 when the cell expresses a route nothing can carry: draw it grey and
// ignore clicks on it. The rule in full is at the definition.
int  MatrixCellForbidden(const EmuModel* m, int r, int c);
// 1 when the cell is not part of the routable surface at all (the
// hardware x hardware block), so it is drawn as empty space.
int  MatrixCellAbsentNv(int r, int c, int n_virtuals);
// 1 when the hub is streaming the mix to this column's device, and so
// holds it open against every other app.
int  MatrixColHubOwned(const EmuModel* m, int c);
int  MatrixDeviceClash(EmuModel* m, int dev, int* v_row, int* v_rate, int* bus_rate, int* cap_col_out);
int  MatrixSyncSuspended(EmuModel* m, int prefer_r, int prefer_c);
void MatrixApplyClick(EmuModel* m, int row, int col);
int  MatrixCellClosesCycle(EmuModel* m, int r, int c);
int  MatrixCellCycleKind(EmuModel* m, int r, int c);

// The lists. DevicesEnumerate fills devs[] from the engine and the slot
// bindings, sorted and partitioned (n_devs, n_devs_present,
// n_devs_routable, dev_present[], dev_slot[]); VirtualsEnumerate fills
// virtuals[] and aggregates[] from the slots. Routing is reloaded by
// the caller after either.
void DevicesEnumerate(EmuModel* m);
// VirtualsEnumerate fills vaux[] too (VauxEnumerate), so every
// place that refreshes the endpoint lists refreshes the Vauxes with them.
void VirtualsEnumerate(EmuModel* m);

// VAUXES (docs/vaux-plan.md, stage 3). Their settings, as the hub's
// sender reads them (hub/emusbk_hub_vaux.cpp, HubVauxReadConfig): sized as
// net/'s control codec sizes the Player's answers (EMUNET_ID_MAX,
// EMUNET_NAME_MAX), so an id or a name the Player gave always fits.
typedef struct EmuVauxCfg {
    wchar_t host[256];              // an IPv4 address or a name; "" = none
    DWORD   port;                   // 0 = the Player's default port
    wchar_t endpoint[256];          // the Player's output id; "" = its default
    wchar_t endpoint_name[128];     // that output's name, for display only
    DWORD   latency_ms;             // the cushions, both ways; 0 = the defaults
    wchar_t input[256];             // the Player's input id; "" = its default
    wchar_t input_name[128];        // that input's name, for display only
    DWORD   mode;                   // EMUSBK_VAUX_MODE_*: the far side - a Netplay,
                                    //   this computer, or a hub that connects here
} EmuVauxCfg;
// THE HUB'S LISTENING (item 8, owner 2026-12-06): ONE port and ONE allowed
// list for every listening Vaux, values on EMUSBK_REG_VAUX_W itself. The
// list's rules are net/emusbk_netallow.h's (the Netplay's too).
typedef struct EmuVauxListenCfg {
    DWORD       port;               // 0 = EmuNetHubDefaultPort (net/emusbk_netplay_id.h)
    int         n_allowed;          // 0 = this computer only
    EmuNetAllow allowed[EMUNET_ALLOWED_MAX];
} EmuVauxListenCfg;
// What is stored (missing values: the defaults).
void VauxListenGet(EmuVauxListenCfg* out);
// Written, the hub nudged (it reopens on a new port, and a session whose
// computer left the list ends within a second). 1 = written.
int  VauxListenSet(EmuModel* m, const EmuVauxListenCfg* cfg);
void VauxEnumerate(EmuModel* m);
// The Netpoints become Vaux (2026-12-05): their settings move from the old
// root to EMUSBK_REG_VAUX_W, `NetpointN` renamed `VauxN` with its routes.
// Once; the hub service calls it at its start, VauxEnumerate before it
// lists. Returns how many moved.
int  VauxMigrate(void);
// 1 = *out holds the stored settings (missing values zeroed); 0 = no such
// Vaux.
int  VauxGet(const wchar_t* name, EmuVauxCfg* out);
// Create or update; the hub is nudged. 1 = written.
int  VauxSet(EmuModel* m, const wchar_t* name, const EmuVauxCfg* cfg);
// VirtualNameCheck's rules plus a Vaux's own (no ':' - its key would
// spell another name); `except` is the Vaux being renamed, whose own
// name does not count as taken. EMU_NAME_*.
int  VauxNameCheck(const EmuModel* m, const wchar_t* name, const wchar_t* except);
// Rename moves the settings and every `net_` value (routes, the sink's mix);
// Forget removes them. Both nudge the hub. 1 = done.
int  VauxRename(EmuModel* m, const wchar_t* oldn, const wchar_t* newn);
void VauxForget(EmuModel* m, const wchar_t* name);
// THE PLAYER'S ENDPOINTS as Find endpoints last listed them, kept with the
// Vaux (EMUSBK_VAUX_KNOWN_W): the dialog opens with them and saves
// a Find's with the rest of its settings. Rename moves them, Forget removes
// them (they are values of its key).
#define EMU_VAUX_KNOWN_MAX 64
typedef struct EmuVauxKnownEp {
    wchar_t id[256];                // as Find gives it; never ""
    wchar_t name[128];
    int     is_input;
    int     is_default;             // the Player's system default for its direction
} EmuVauxKnownEp;
typedef struct EmuVauxKnown {
    wchar_t player[128];            // who answered, "" = unknown
    wchar_t os[128];
    int     n;
    EmuVauxKnownEp eps[EMU_VAUX_KNOWN_MAX];
} EmuVauxKnown;
// 1 = a list is stored (*out filled, n may be 0: the Player offered none).
int  VauxKnownGet(const wchar_t* name, EmuVauxKnown* out);
// Store `k` with the Vaux, replacing what was. 1 = written.
int  VauxKnownSet(const wchar_t* name, const EmuVauxKnown* k);
// Current index of the device with this instance id, or -1. The index
// is only good until the next DevicesEnumerate; anything that acts on
// several devices resolves each one through this just before acting.
int  DevIndexByInstance(const EmuModel* m, const wchar_t* instance_id);

// What an idle device will run at when opened (its saved settings, else
// the driver's defaults), and the latency those settings give.
long   IdleDefaultRate(const wchar_t* instance_id);
long   IdleDefaultBuffer(const wchar_t* instance_id);
long   IdleDefaultUrbs(const wchar_t* instance_id);
// The box's model (EmusbkDeviceInfo.pid) is needed: the input side carries
// its measured residual (EmuHwLatencyFrames, engine/emusbk_contract.h), and
// so is whether it runs the 1 ms alts (IdleStreamsOn1ms), which add 2 ms.
// `cal` is the unit's own calibration (IdleLatencyCal), or
// EMU_LATENCY_CAL_NONE for the model's table.
double OutLatencyMsForDisplay(unsigned int pid, long rate_hz, int alts_1ms, long cal,
                              long buf_frames, long urbs);
double InLatencyMsForDisplay(unsigned int pid, long rate_hz, int alts_1ms, long cal,
                             long buf_frames, long urbs);
int    IdleStreamsOn1ms(const wchar_t* instance_id, long rate_hz);
long   IdleLatencyCal(const wchar_t* instance_id, long rate_hz, int alts_1ms);
// Writing the unit's calibration (the panel's "Calibrate latency"): one
// (rate, poll form); every value this unit has; does it have any.
int    LatencyCalSave(const wchar_t* instance_id, long rate_hz, int alts_1ms, long residual);
void   LatencyCalClearAll(const wchar_t* instance_id);
int    LatencyCalAny(const wchar_t* instance_id);

// Is the hub (this process) the one streaming to device idx? owner_pid
// is the claim in the device's published state, 0 when unknown.
int  HubOwnsDevice(EmuModel* m, int idx, LONG owner_pid);

// The endpoint slot pool. Virtuals and bridges share EMU_MODEL_MAX_SLOTS
// slots, each kind with its own ceiling and preferred range; a slot is
// read straight from the store so a dialog sees it as it is on disk.
int  VirtualSlotKind(int i);              // EMU_SLOT_VIRTUAL or EMU_SLOT_BRIDGE
int  VirtualSlotIsEmpty(int i);
int  VirtualSlotHolds(int i, const wchar_t* name, int kind);   // kind -1 = any
int  FirstEmptyVirtualSlot(void);
int  CountFreePoolSlots(void);            // free at all
int  CountCreatableOfKind(int kind);      // free, capped by the kind's ceiling
void SlotRangeForKind(int kind, int* lo, int* hi);
int  VirtualFreeSlotsForKind(int kind, int n_wanted, int* slots, int max_slots);
// The hw_ routing key of device idx (the FNV-1a of its instance id).
void DevHwKey(const EmuModel* m, int idx, wchar_t* out, size_t cch);

// Names. VirtualNameCheck says why a name is refused, or EMU_NAME_OK.
enum {
    EMU_NAME_OK = 0,
    EMU_NAME_EMPTY,
    EMU_NAME_TOO_LONG,        // over 64 characters
    EMU_NAME_BAD_CHAR,        // \ / " & | ^ < > % ! or a control character
    EMU_NAME_RESERVED,        // MixerOut, MixerIn, hw_*, agg_*, a box's name, "... (emusbk)"
    EMU_NAME_DUPLICATE        // an active virtual, bridge or aggregate has it
};
int  VirtualNameCheck(const EmuModel* m, const wchar_t* name);
void AggregateSuggestName(const EmuModel* m, wchar_t* out, size_t cch);
int  VirtualBatchNames(const EmuModel* m, const wchar_t* typed, int count,
                       wchar_t names[][80], int max_names);
void VirtualSuggestName(const EmuModel* m, int kind, wchar_t* out, size_t cch);
void VauxSuggestName(const EmuModel* m, wchar_t* out, size_t cch);
int  VirtualNameIsSuggestion(const wchar_t* s);

// What deleting, renaming and resetting do to the stored routing (and
// the strips and sink mixes keyed by the same names).
void RoutingColValueDelete(const wchar_t* colval);
void RoutingColValueRename(const wchar_t* oldval, const wchar_t* newval);
void DevicePurgeRouting(const wchar_t* hw_key);
void VirtualPurgeRouting(const wchar_t* name);
// VirtualPurgeRouting for every bridge slot on disk; returns how many.
int  BridgesPurgeRouting(void);

// The first-run routing: <bridge> -> Mixer In, Mixer Out -> <box>,
// <box> -> <bridge>, once per user, only for a user with no routing at all
// (the rule in full is at the definition). Called on a tick with the
// endpoint list current; `bridge` and `dev` name what it applied.
#define FIRSTRUN_KEY    EMUSBK_REG_ROOT_W
#define FIRSTRUN_VALUE  L"FirstRunRouting"     // DWORD 1 = settled for this user
// What was set up, in words, for the control panel to show once and
// delete (REG_SZ): the hub service sets it up while no panel may run.
#define FIRSTRUN_NOTICE_VALUE L"FirstRunNotice"
enum {
    EMU_FIRSTRUN_WAIT    = 0,   // not yet: no bridge, or no box connected
    EMU_FIRSTRUN_APPLIED = 1,   // applied now
    EMU_FIRSTRUN_DONE    = 2    // settled for good: stop calling
};
int  FirstRunRoutingApply(EmuModel* m, wchar_t* bridge, size_t bridge_cch, int* dev);
void VirtualRenameState(const wchar_t* oldn, const wchar_t* newn);
// A Vasio's own settings (EMUSBK_REG_ENDPOINTS_FMT_W): its buffer in whole
// ms (0 = the default, EmuVirtualBufferFrames) and Force. Setting the
// defaults removes its key.
void EndpointSettingsGet(const wchar_t* name, unsigned long* ms, int* force);
int  EndpointSettingsSet(const wchar_t* name, unsigned long ms, int force);
// A bridge's own, in the same key: its playback and recording buffers in
// whole ms (EMUSBK_EP_PLAY_MS_W / _REC_MS_W), 0 = Auto. Both Auto removes
// its key.
void BridgeBuffersGet(const wchar_t* name, unsigned long* play_ms, unsigned long* rec_ms);
int  BridgeBuffersSet(const wchar_t* name, unsigned long play_ms, unsigned long rec_ms);
void RoutingResetRows(EmuModel* m, const int* rows, int n);
void RoutingResetAll(EmuModel* m);

// The shown name of a row / column: Mixer, an endpoint's name, a
// device's name as the panel shows it (dev_label[]).
void MatrixRowHeaderText(const EmuModel* m, int r, wchar_t* out, size_t cch);
void MatrixColHeaderText(const EmuModel* m, int c, wchar_t* out, size_t cch);
// The same with a device's OWN name (dev_name[]) - the name the hub
// reports it by. For matching the hub's rows; never shown.
void MatrixRowHubName(const EmuModel* m, int r, wchar_t* out, size_t cch);
void MatrixColHubName(const EmuModel* m, int c, wchar_t* out, size_t cch);

// Aggregate records in the store: membership and clock (one write, and
// the hub is nudged), the clock read back, the record dropped, the row
// key and strip moved with a rename (NULL = dropped), and which
// aggregate a device belongs to.
void AggregateMembersSet(EmuModel* m, const wchar_t* name, const wchar_t* members, const wchar_t* master);
void AggregateMasterGet(const wchar_t* name, wchar_t* out, size_t cch);
void AggregateForget(const wchar_t* name);
void AggregateRoutingRename(const wchar_t* oldn, const wchar_t* newn);
int  AggregateOwnerOf(const EmuModel* m, const wchar_t* hw_key, wchar_t* out, size_t cch);

// The mixer's stored settings: any value, the cushions (0 = the hub's
// default), the bus rate.
#define EMUSBK_CUSHION_CHOICES 4
extern const int kCushionChoices[EMUSBK_CUSHION_CHOICES];
void  MixerWriteDword(const wchar_t* value, DWORD data);
DWORD CushionGet(const wchar_t* value);
void  MixerRateSet(DWORD rate);

// =====================================================================
// Presets (emusbk_presets.c): the whole setup as a text file.
// =====================================================================

// One change to the endpoint slots a load asks the platform to make. On
// Windows that is an elevated reg add / reg delete (the slots are HKLM)
// plus the bridge node helper and a regsvr32; on the Mac a write to the
// preferences domain.
enum { EMU_SLOT_EDIT_CREATE = 0, EMU_SLOT_EDIT_DELETE = 1 };
typedef struct EmuSlotEdit {
    int     op;         // EMU_SLOT_EDIT_*
    int     slot;       // the slot index
    int     kind;       // EMU_SLOT_VIRTUAL / EMU_SLOT_BRIDGE / EMU_SLOT_AGGREGATE
    wchar_t name[80];
} EmuSlotEdit;
#define EMU_PRESET_MAX_EDITS 128

// What the loader needs from the UI. Any pointer may be NULL: a missing
// confirm answers no, a missing apply_slots refuses the change.
//   notify        a message; warning = 1 for a refusal, 0 for a report
//   confirm       the rack-change question; destructive = deletes in it
//   apply_slots   make these slot changes, all or nothing; 1 = done
//   rack_changed  endpoints: re-enumerate the endpoints and reload the
//                 routing; devices: re-enumerate the devices too. The
//                 loader resolves the routes against the model after this,
//                 so the implementation MUST refresh the model it was given.
//   applied       everything is written: refresh what shows it
typedef struct EmuPresetUi {
    void* ctx;
    void (*notify)(void* ctx, const wchar_t* text, int warning);
    int  (*confirm)(void* ctx, const wchar_t* text, int destructive);
    int  (*apply_slots)(void* ctx, const EmuSlotEdit* edits, int n);
    void (*rack_changed)(void* ctx, int endpoints, int devices);
    void (*applied)(void* ctx);
} EmuPresetUi;

int PresetSaveFile(EmuModel* m, const wchar_t* name, const wchar_t* path);
int PresetLoadFile(EmuModel* m, const wchar_t* name, const wchar_t* path,
                   const EmuPresetUi* ui);

// The slot table's write side, for a platform whose slot store the app
// writes directly (the Mac). On Windows the slots are HKLM: the panel
// writes them through an elevated batch instead, and these would fail.
int VirtualSlotWrite(int slot, const wchar_t* name, int kind);   // Name and Kind
int VirtualSlotDelete(int slot);
// An EmuPresetUi.apply_slots for such a platform: the edits, in order.
int PresetApplySlotsDirect(void* ctx, const EmuSlotEdit* edits, int n);

#ifdef __cplusplus
}
#endif
#endif /* EMUSBK_MODEL_H */
