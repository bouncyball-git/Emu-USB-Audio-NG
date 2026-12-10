// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_resource.h — Win32 resource IDs for the standalone panel.
//
// Naming convention: IDD_* = dialog templates, IDC_* = controls,
// IDS_* = strings (none yet), IDR_* = miscellaneous resources.

#ifndef EMUSBK_PANEL_RESOURCE_H
#define EMUSBK_PANEL_RESOURCE_H

// Standard "no-callback static label" sentinel — same value Visual
// Studio's resource editor uses. Defined here so we don't need to
// pull in afxres.h (which would drag in MFC).
#ifndef IDC_STATIC
#define IDC_STATIC              (-1)
#endif

// Application icon — used by Windows Explorer for the .exe file icon
// AND loaded at runtime to populate the dialog's title-bar / taskbar
// icon via WM_SETICON. Resource ID 1 (the bare numeric) is the Win32
// convention the shell looks for first when picking a file icon.
#define IDI_APPICON             1

// Dialog templates
#define IDD_PANEL_MAIN          1000
#define IDD_PAGE_DEVICES        1001
#define IDD_PAGE_ROUTING        1002
#define IDD_PAGE_MIXER          1003
#define IDD_PAGE_ABOUT          1004
#define IDD_DLG_ADD_VIRTUAL     1005
#define IDD_PAGE_STATUS         1006

// Main dialog controls
#define IDC_TAB                 2000

// Devices page controls
#define IDC_DEVLIST             2100
#define IDC_REFRESH_ASIO        2101
#define IDC_FORGET_DEV          2104   // "Forget device" button
#define IDC_DUMP_DESC           2102
#define IDC_DUMP_DESC_PROBE     2107   // "Dump descriptor + probe" (context menu)
#define IDC_RESET_DEVICE        2105   // "Reset device" (context menu)
#define IDC_EDIT_DEV            2106   // "Edit settings" (context menu)
#define IDC_MEASURE_LATENCY     2108   // "Calibrate latency..." (context menu)
#define IDC_IDENTIFY_DEV        2109   // "Identify" - the box says its name (context menu)
#define IDC_RENAME_DEV          2110   // "Rename..." - the panel's name for a box (context menu)

// The rename-device dialog (emusbk_panel_devtab.c). Its edit is IDC_NAME_EDIT.
#define IDD_DLG_REN_DEVICE      1009
#define IDC_RENDEV_NOTE         2111   // names the box's own name, filled at init
#define IDC_SHOW_ORIG_NAMES     2112   // Devices tab: "Show original names" checkbox

// The latency-calibration dialog (emusbk_panel_latcal.c).
#define IDD_DLG_LATCAL          1008
#define IDC_LATCAL_INFO         2700
#define IDC_LATCAL_LEVEL        2701
#define IDC_LATCAL_LIST         2702
#define IDC_LATCAL_MSG          2703
#define IDC_LATCAL_GO           2704   // Start / Continue
#define IDC_LATCAL_SAVE         2705
#define IDC_LATCAL_RESET        2706   // Reset to model
// "Update firmware..." (emusbk_panel_fwupdate.c).
#define IDC_FW_UPDATE_DEV       2113   // the context menu item
#define IDD_DLG_FWUPDATE        1010
#define IDC_FW_INFO             2800
#define IDC_FW_FILE             2801   // the .pkg's path (read-only edit)
#define IDC_FW_BROWSE           2802
#define IDC_FW_IMAGE            2803   // what the file is
#define IDC_FW_CURRENT          2804   // what the box runs now
#define IDC_FW_PROGRESS         2805
#define IDC_FW_MSG              2806
#define IDC_FW_GO               2807   // Update
// "Output delay..." (emusbk_panel_delay.c).
#define IDC_OUTDELAY_DEV        2114   // the context menu item
#define IDD_DLG_OUTDELAY        1011
#define IDC_DLY_INFO            2900
#define IDC_DLY_MODE_TIME       2901
#define IDC_DLY_DIST            2902   // Time: the distance tied to the delay
#define IDC_DLY_MODE_LISTEN     2903   // "Time-align speakers"
#define IDC_DLY_VALUE           2904   // Time: the delay; Time-align: speaker to listener
#define IDC_DLY_UNIT            2905   // "ms", "m" or "ft" beside the value
#define IDC_DLY_RESULT          2906   // what the value comes to
#define IDC_DLY_UNITS           2907   // metric / imperial
#define IDC_DLY_TEMP            2908
#define IDC_DLY_TEMPUNIT        2909   // degrees C or F
#define IDC_DLY_CLEAR           2910   // "Reset": the dialog back to no delay
#define IDC_DLY_VALUE_LBL       2911   // "Delay:" / "Speaker to listener:"
#define IDC_DLY_DIST_LBL        2912   // "Distance:" (Time only)
#define IDC_DLY_DIST_UNIT       2913   // "m" or "ft" (Time only)

// Routing page controls
#define IDC_MATRIX              2200    // custom-class child window
#define IDC_ADD_VIRTUAL         2201    // "Add virtual..." button
#define IDC_DEL_VIRTUAL         2202    // "Delete virtual" button
#define IDC_REN_VIRTUAL         2203    // "Rename virtual" button
#define IDC_RESET_ROUTING       2204    // "Reset routing" button
#define IDC_PRESET              2205    // preset combo (editable)
#define IDC_PRESET_SAVE         2206    // save the current setup
#define IDC_PRESET_DEL          2207    // delete the selected preset
#define IDC_PRESET_LOAD         2208    // load the named preset
// "Open settings" (owner, 2026-11-02): the selected row's settings - a
// Vasio's own page, a box's, an aggregate's - as its name's double-click.
#define IDC_OPEN_SETTINGS       2209
#define IDC_AGGREGATE_DEV       2212    // "Aggregate devices..." menu item
#define IDD_DLG_AGGREGATE       2213    // its dialog
#define IDC_AGG_NAME            2214    // name edit
#define IDC_AGG_MEMBERS         2215    // member list: Master Clock, pair, name
// 2216 was the clock-source combo; the two radios below replaced it.
#define IDC_AGG_REMOVE          2217    // dissolve the aggregate
#define IDC_AGG_LEAVE           2218    // take one device out of it
// 2219 was IDC_AGG_RENAME: Rename... now acts on the aggregate row.
// One per aggregate, for the "Add to aggregate" submenu. A RANGE
// rather than one id plus a dialog: which aggregate is the entire
// question, and 2240..2271 covers MAX_VIRT_SLOTS of them.
#define IDC_AGG_ADDTO_BASE      2240
// Clock-source submenu: 2280 = the software clock, 2281 = the hardware
// one, which is always the first member.
#define IDC_AGG_CLOCK_BASE      2280
// Member ordering, as BUTTONS on the Devices page rather than a menu:
// they are only meaningful for one selected member, and a button row
// can show that by simply not being there.
#define IDC_AGG_MOVE_UP         2290
#define IDC_AGG_MOVE_DOWN       2291
#define IDC_AGG_MAKE_MASTER     2292
// The create dialog's own order and clock controls.
#define IDC_AGG_DLG_UP          2293
#define IDC_AGG_DLG_DOWN        2294
#define IDC_AGG_CLK_HW          2295
#define IDC_AGG_CLK_SW          2296
#define IDC_AGG_SYNC_NOTE       2297    // what the chosen clock needs / does

// 2300-2307 were a panel-side aggregate settings dialog. It is gone: an
// aggregate opens the DEVICE settings page (the DLL's until suite split
// 5b, the panel's own since - emusbk_settings_page.cpp), labelled with the
// aggregate's name, because to a DAW an aggregate IS a device and a
// second dialog would have to re-earn every behaviour that one already has.
#define IDD_DLG_REN_VIRTUAL     1007    // rename dialog

// Mixer page controls
// 2400 was IDC_MIXER_STATUS - live status moved to the Status tab.
#define IDC_MIXER_RATE          2401    // bus sample-rate combobox (6 rates)
#define IDC_MIXER_HOLD_DEV      2402    // "keep the device open while idle"
#define IDC_MIXER_STRIPS        2403    // channel-strip child (custom class)
// The rate LABEL needs its own id (not IDC_STATIC) so the same tooltip
// can be attached to it as to the combo — people hover the words, not
// just the control.
#define IDC_MIXER_RATE_LABEL    2404

// Recorder transport on the mixer tab's settings row.
#define IDC_MIXREC_ARM          2405    // toggle: choose file / forget it
#define IDC_MIXREC_REC          2406
#define IDC_MIXREC_PAUSE        2407    // toggle: hold / resume, file open
#define IDC_MIXREC_STOP         2408
// Elapsed RECORDED time, left of the transport. Wall clock accumulated
// while RECORDING, not a frame count — frames arrive in disk-sized
// chunks and made the readout stutter. Holds through pause, survives
// stop, resets on a new take or unarm. "--.--.--" while unarmed.
#define IDC_MIXREC_TIME         2409
// 2403 was taken (IDC_MIXER_STRIPS), so this one continues past the
// recorder block rather than filling the gap left at 2400.
#define IDC_MIXER_SHOW_MIX      2410    // "show mix members only"

// Add-virtual dialog controls
#define IDC_NAME_EDIT           2300
#define IDC_AMOUNT_EDIT         2301
#define IDC_AMOUNT_LABEL        2302
#define IDC_AMOUNT_HINT         2303
#define IDC_AMOUNT_AVAIL        2304
#define IDC_AMOUNT_HINT2        2305
#define IDC_TYPE_LABEL          2306   // "Type" label, Add endpoint dialog
#define IDC_TYPE_COMBO          2307   // Virtual ASIO / Bridge / Vaux switcher

// The Vaux dialog (emusbk_panel_vaux.c, docs/vaux-plan.md):
// creates one after "Add endpoint" picks the type, and edits one.
#define IDD_DLG_VAUX        1040
#define IDC_NP_NAME             3100
#define IDC_NP_HOST             3101   // the Player's address
#define IDC_NP_PORT             3102
#define IDC_NP_FIND             3103   // "Find endpoints"
#define IDC_NP_OUTPUT           3104   // the Player's outputs
#define IDC_NP_STATUS           3105   // what Find found, or why not
#define IDC_NP_LATENCY          3106
#define IDC_NP_NOTE             3107
#define IDC_NP_INPUT            3108   // the Player's inputs (the redesign's step 2)
#define IDC_NP_MODE             3109   // the far side: this computer, a Netplay, or listening
#define IDC_NP_LISTEN           3114   // "Port and allowed computers..." (a listening Vaux, item 8)
#define IDC_NP_HOST_LBL         3115   // the address and port labels: hidden while listening
#define IDC_NP_PORT_LBL         3116
#define IDC_NP_SCAN             3117   // "Scan network" (2026-12-08, as the Mac's)
#define IDC_NP_FOUND            3118   // what it found: a drop-down, so the dialog keeps its size
#define IDC_NP_FOUND_LBL        3119

// The hub's listening, for every listening Vaux (emusbk_panel_vaux.c,
// item 8): its port and the computers allowed to connect.
#define IDD_DLG_VAUX_LISTEN     1043
#define IDC_VXL_PORT            3140
#define IDC_VXL_LIST            3141
#define IDC_VXL_ADDR            3142
#define IDC_VXL_ADD             3143
#define IDC_VXL_REMOVE          3144
#define IDC_VXL_NOTE            3145
#define IDC_VXL_PORT_HINT       3146   // "blank: 47000", or 47001 beside a Netplay

// A Vasio's own settings page (emusbk_panel_endpoints.c, EndpointSettingsOpen).
#define IDD_DLG_EP_SETTINGS     1041
#define IDC_EPS_BUFFER          3110   // buffer size, in time
#define IDC_EPS_FORCE           3111   // offer that size only
#define IDC_EPS_INFO            3112   // its rate and who has it open
#define IDC_EPS_NOTE            3113

// A bridge's own settings page (emusbk_panel_bridgeset.c, BridgeSettingsOpen).
#define IDD_DLG_BRIDGE_SETTINGS 1042
#define IDC_BRS_PLAY_INFO       3120   // the speaker: Windows' rate, where it goes, who plays
#define IDC_BRS_PLAY            3121   // playback buffer: Auto or ms
#define IDC_BRS_PLAY_WIN        3122   // "Speaker in Windows..."
#define IDC_BRS_REC_INFO        3123   // the mic: Windows' rate, where it comes from, who records
#define IDC_BRS_REC             3124   // recording buffer: Auto or ms
#define IDC_BRS_REC_WIN         3125   // "Mic in Windows..."
#define IDC_BRS_NOTE            3126
#define IDC_BRS_PLAY_HDR        3127   // the two group boxes, named with the bridge
#define IDC_BRS_REC_HDR         3128

// Apply on the endpoint settings dialogs - a Vasio's, a bridge's, a Vaux's:
// OK's save without closing, greyed until something differs from what is
// stored (the box page's Apply, IDC_APPLY, is the settings page's own).
#define IDC_DLG_APPLY           3130

// About page controls. Numbered clear of the Routing page's 22xx block
// — the two pages are separate dialogs, but duplicate IDs make any
// future GetDlgItem on the wrong page silently find the wrong control.
// Status tab: one scrollable pane for everything live. An EDIT, not a
// LTEXT, so the text can never be silently clipped again.
#define IDC_STATUS_TEXT         2600

// Cushion targets, in frames, for the mixer's INPUT members and its
// hardware OUTPUT destinations. They sit under the status pane because
// that is where their effect is read: the Buffer / target columns above
// are exactly what these two set.
//
// Separate controls because the two sides genuinely differ. A capture
// ring is filled by USB completions in ~1 ms bursts against a pull that
// is not phase-locked to them, so it ripples far harder than the
// MixerOut ring a destination reads, which the pump writes smoothly once
// per period. Measured over an hour, 512 was enough for outputs and left
// inputs starving 14 times; 768 fixed the inputs. One number could not
// serve both.
#define IDC_CUSHION_IN          2601
#define IDC_CUSHION_OUT         2602
#define IDC_CUSHION_IN_LABEL    2603
#define IDC_CUSHION_OUT_LABEL   2604
// "Buffer targets:" - an id only so the Mixer row can centre it on the
// combos (the controls moved there from the Status tab, 2026-10-20).
#define IDC_CUSHION_LABEL       2611

// Recent notices (2026-10-20): the Status tab's button, and the window it
// opens - every tray balloon the panel showed, kept (TrayNotify).
#define IDC_STATUS_NOTICES      2612
#define IDD_DLG_NOTICES         2613
#define IDC_NOTICES_TEXT        2614
#define IDC_NOTICES_CLEAR       2615

// Pause / resume the live readings. The pane repaints four times a
// second, which makes a number impossible to read off or compare against
// a neighbour while something is drifting. Freezing the TEXT only - the
// hub snapshot keeps being taken, so the matrix and the tray tip stay
// live and nothing about the audio changes.
#define IDC_STATUS_PAUSE        2605
#define IDC_STATUS_LOAD         2606

// The hub service (emusbk_hubd.exe): Start / Restart / Stop, beside Show
// load. The panel never hosts the hub; these act on the process that does.
#define IDC_STATUS_SVC_LABEL    2607
#define IDC_STATUS_SVC_START    2608
#define IDC_STATUS_SVC_RESTART  2609
#define IDC_STATUS_SVC_STOP     2610

#define IDC_ABOUT_TITLE         2500
#define IDC_ABOUT_PROJECT       2504
#define IDC_ABOUT_LICENSES      2505
#define IDC_ABOUT_V_PANEL       2506
#define IDC_ABOUT_V_ASIO        2507
#define IDC_ABOUT_V_BRIDGE      2508
#define IDC_ABOUT_V_SYS         2509
#define IDC_ABOUT_V_HELPER      2510
#define IDC_ABOUT_F_PANEL       2511
#define IDC_ABOUT_F_HELPER      2512
#define IDC_ABOUT_F_ASIO        2513
#define IDC_ABOUT_F_BRIDGE      2514
#define IDC_ABOUT_F_SYS         2515
#define IDC_ABOUT_L1            2516
#define IDC_ABOUT_L2            2517
#define IDC_ABOUT_L3            2518
#define IDC_ABOUT_L4            2519
#define IDC_ABOUT_GITHUB        2520
#define IDC_ABOUT_HELP          2521
#define IDC_ABOUT_S_PANEL       2522
#define IDC_ABOUT_S_HELPER      2523
#define IDC_ABOUT_S_ASIO        2524
#define IDC_ABOUT_S_BRIDGE      2525
#define IDC_ABOUT_S_SYS         2526
#define IDC_ABOUT_D_PANEL       2527
#define IDC_ABOUT_D_HELPER      2528
#define IDC_ABOUT_D_ASIO        2529
#define IDC_ABOUT_D_BRIDGE      2530
#define IDC_ABOUT_D_SYS         2531
#define IDC_ABOUT_H_FILE        2532
#define IDC_ABOUT_H_SIZE        2533
#define IDC_ABOUT_H_DATE        2534
#define IDC_ABOUT_H_VER         2535
#define IDC_ABOUT_H_PROJ        2536
#define IDC_ABOUT_H_GITHUB      2537
#define IDC_ABOUT_L_PANEL       2538
#define IDC_ABOUT_L_HELPER      2539
#define IDC_ABOUT_L_ASIO        2540
#define IDC_ABOUT_L_BRIDGE      2541
#define IDC_ABOUT_L_SYS         2542
// The hub's own process (emusbk_hubd.exe), the row between the panel and
// the node helper.
#define IDC_ABOUT_L_HUBD        2543
#define IDC_ABOUT_F_HUBD        2544
#define IDC_ABOUT_S_HUBD        2545
#define IDC_ABOUT_D_HUBD        2546
#define IDC_ABOUT_V_HUBD        2547
// The Netplay (emusbk_netplayd.exe), the last row - shown only where one is
// found: running, beside the panel, or installed by its own retired setup.
#define IDC_ABOUT_L_NETPLAY     2548
#define IDC_ABOUT_F_NETPLAY     2549
#define IDC_ABOUT_S_NETPLAY     2550
#define IDC_ABOUT_D_NETPLAY     2551
#define IDC_ABOUT_V_NETPLAY     2552
// The ASIO helper (emusbk_asiohelper.exe, beside the panel): another make's
// ASIO driver for a Vaux runs in it. The last row (owner, 2026-12-09); it
// moves up into the Netplay's place when that row is hidden.
#define IDC_ABOUT_L_ASIOHELPER  2553
#define IDC_ABOUT_F_ASIOHELPER  2554
#define IDC_ABOUT_S_ASIOHELPER  2555
#define IDC_ABOUT_D_ASIOHELPER  2556
#define IDC_ABOUT_V_ASIOHELPER  2557

#endif // EMUSBK_PANEL_RESOURCE_H
