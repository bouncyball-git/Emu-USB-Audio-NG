// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_shared.c — the panel's shared constants: device-interface
// GUID, Run value, singleton and show-message names.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.

#include "emusbk_panel_internal.h"


// (The first slot CLSID, kEmuAsioSlot0, is in emusbk_asio_locate.c.)

// GUID_DEVINTERFACE_USB_DEVICE — published by usbiodef.h. Inlined here
// so we don't need the WDK headers in a user-mode build.
//   {A5DCBF10-6530-11D2-901F-00C04FB951ED}
// Used with RegisterDeviceNotificationW so we get WM_DEVICECHANGE
// notifications when a USB device interface arrives or is removed.
const GUID kUsbDeviceInterface = {
    0xA5DCBF10, 0x6530, 0x11D2,
    { 0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED }
};



// HKCU\...\Run value for the autostart option (tray menu toggle).
const wchar_t kRunKey[]       = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
// NOT capitalised, unlike every visible string above and below: this
// is the Run value NAME, and renaming it orphans the entry already in
// the registry. AutostartGet would stop finding it, so the tray
// checkbox would read OFF while the old value still launched the
// panel at logon, and ticking it would write a SECOND value.
const wchar_t kRunValueName[] = L"emusbk Control Panel";

// Single-instance guard + window title used to find/activate the prior
// instance. Must match the .rc CAPTION of IDD_PANEL_MAIN.
const wchar_t kSingletonName[] = L"Local\\emusbk_panel_singleton";

// Cross-process "surface yourself" message. RegisterWindowMessage yields
// the same value in every process, so a newly launched instance can ASK
// the resident one to show itself.
//
// The launcher used to call SetForegroundWindow on the other process's
// window directly. That fails whenever the two differ in integrity level
// (UIPI blocks it) and also under the ordinary foreground-lock rules,
// since the newcomer does not own the foreground. Both failures look the
// same to the user: "I ran it and nothing happened." Letting the RESIDENT
// instance do the showing avoids both.
UINT g_show_msg;   // RegisterWindowMessageW(kShowMsgName)
const wchar_t kShowMsgName[] = L"emusbk_panel_show_v1";
// The driver finds the panel by it too (emusbk_panel_request.h).
const wchar_t kMainCaption[]   = EMUSBK_PANEL_CAPTION_W;

// (The device claim a bridge agent publishes for a direct Bridge ->
// hardware route moved to emusbk_bridge_agent.c with the agents, into the
// hub service. The panel holds no device.)
