// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_settings_page_resource.h - the settings page's dialog resource IDs.
//
// From windows/asio/emusbk_asio_resource.h (suite split 5b-2), with the names
// that clash with emusbk_panel_resource.h renamed (IDD_SETPAGE, IDD_SETPAGE_ABOUT,
// IDC_SETPAGE_TAB, IDC_SETPAGE_ABOUT_VERSION). Control IDs need only be unique
// within one dialog; the dialog IDs (101-103) are unique in the panel.

#pragma once

// "Static" placeholder IDs for about-page label captions that don't need to
// be referenced from code. Just need to be unique positive integers so the
// resource compiler accepts them; using -1 / IDC_STATIC works in some
// toolchains but not all.
#define IDC_STATIC_DRIVER      4001
#define IDC_STATIC_VERSION     4002
#define IDC_STATIC_DATE        4003
#define IDC_STATIC_CLSID       4004
#define IDC_STATIC_MODULE      4005

// ----- Dialog templates -----
#define IDD_SETPAGE              101    // main: tab control + OK/Cancel
#define IDD_PAGE_DEVICE        102    // child: full settings page (this device)
#define IDD_SETPAGE_ABOUT         103    // child: about page

// ----- Main dialog controls -----
#define IDC_SETPAGE_TAB                200
#define IDC_APPLY              201   // Apply button (between OK and Cancel)

// ----- Device-page controls -----
#define IDC_GRP_CLOCK          1100
#define IDC_GRP_ASIO           1103
#define IDC_GRP_ENGINE         1101
#define IDC_GRP_LATENCY        1102

#define IDC_CLOCK_LABEL        1013
#define IDC_CLOCK_COMBO        1014

// S/PDIF clock-source extras (only meaningful when m_supports_multi_clock,
// i.e. the 0404):
//   IDC_AUTOSYNC_CHECK   — "Auto-sync to S/PDIF input rate" checkbox
//   (1022 was the "Sync now" button - removed 2026-09-26; Apply on External
//    is the one attempt at lock. Not reused.)
//   IDC_SPDIF_STATUS     — the VALUE half of an Info-group row, e.g.
//                          "48000 Hz (locked)". It lives at the bottom of
//                          the Info group, not in the Clock group, so the
//                          "S/PDIF: " prefix is the static label beside it
//                          (IDC_SPDIF_STATUS_LABEL) and must NOT be baked
//                          into the string the code writes here.
#define IDC_AUTOSYNC_CHECK     1021
#define IDC_SPDIF_STATUS       1023
#define IDC_SPDIF_STATUS_LABEL 1024
#define IDC_RATE_MANUAL        1025   // "Manual" checkbox right of the rate combo

// ABOUT PAGE, under "Module:". The rows above it on that page describe
// this DLL; these describe the BOX it is bound to - its family name, and
// its own firmware version and build date.
//
// STATIC, both of them: read once when the panel opens and never polled,
// because neither can change while the box is plugged in. The vendor
// request behind the firmware is engine/emusbk_fwinfo.h.
#define IDC_STATIC_DEVICE      1026
#define IDC_ABOUT_DEVICE       1027
#define IDC_FIRMWARE_LABEL     1028
#define IDC_FIRMWARE_VALUE     1029

#define IDC_RATE_LABEL         1001
#define IDC_RATE_COMBO         1002
#define IDC_CHMODE_LABEL       1019
#define IDC_CHMODE_COMBO       1020

#define IDC_POLL_LABEL         10010
#define IDC_POLL_05MS          10011
#define IDC_POLL_1MS           10012

#define IDC_URB_LABEL          10020
#define IDC_URB_COMBO          10021

// Analog soft limiter — SET_CUR(EU 15, sel 0x03), 1 byte 0/1, one global
// switch covering both inputs. 0404 ONLY: that model is the only one with
// a 0xE304 (device options) extension unit, so the checkbox is HIDDEN
// outright elsewhere. Verified on hardware via the front-panel SL LEDs;
// see docs/emu-control-surface.md.
#define IDC_SOFTLIMIT          10040

// Headphone Source — 0204 ONLY. SET_CUR(EU 14, sel 0x04), 2 bytes:
// {01,01} = Main Out 1/2, {01,02} = Aux 3/4. Selects which internal bus
// feeds the headphone jack, and is what makes the 0204's channels 3-4
// audible at all. Hidden on every other model. Captured from the vendor
// driver and verified by ear — see docs/emu-control-surface.md.
#define IDC_HPSRC_LABEL        10050
#define IDC_HPSRC_COMBO        10051

// S/PDIF output format — 0404 ONLY. SET_CUR(EU 14, sel 0x05), 1 byte:
// 0x01 = S/PDIF, 0x03 = AES PRO (three, not two).
#define IDC_SPDIFFMT_LABEL     10052
#define IDC_SPDIFFMT_COMBO     10053

#define IDC_BUFFER_LABEL       1005
#define IDC_BUFFER_COMBO       1006
#define IDC_BUFFER_FORCE       1015   // "Force" checkbox right of buffer combo
#define IDC_OUT_LATENCY_LABEL  1007
#define IDC_OUT_LATENCY_VALUE  1008
#define IDC_IN_LATENCY_LABEL   1009
#define IDC_IN_LATENCY_VALUE   1010
#define IDC_STATUS_LABEL       1011
#define IDC_STATUS_VALUE       1012
#define IDC_DROPOUT_LABEL      1017
#define IDC_DROPOUT_VALUE      1018

// ----- About-page controls -----
#define IDC_ABOUT_NAME         3001
#define IDC_SETPAGE_ABOUT_VERSION      3002
#define IDC_ABOUT_DATE         3003
#define IDC_ABOUT_CLSID        3004
#define IDC_ABOUT_PATH         3005
#define IDC_ABOUT_NOTES        3006
