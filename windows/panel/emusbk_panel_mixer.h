// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_mixer.h — the Mixer tab's channel-strip child window.
//
// Self-contained: it owns its own meter timer and talks to the hub only
// through the shared strip block, so the panel just registers the class
// and creates the window over a placeholder rect from the .rc.

#ifndef EMUSBK_PANEL_MIXER_H
#define EMUSBK_PANEL_MIXER_H

#include <windows.h>

// Colour of every framed box in the panel — the Mixer's own sections and
// the GROUPBOX controls on the other tabs, which are subclassed so they
// can share it. Defined here because both files draw with it and a
// second copy would drift the moment one is tuned.
#define EMUSBK_BOX_BORDER RGB(0xBE, 0xBE, 0xBE)

// Give every GROUPBOX under `page` the border colour above. Idempotent.
void PanelStyleGroupBoxes(HWND page);

// Idempotent — safe to call on every panel start.
void MixerStripsRegisterClass(HINSTANCE hInst);

// Create the strips view at `rc` (client coords of `parent`).
HWND MixerStripsCreate(HWND parent, const RECT* rc, HINSTANCE hInst, int id);

// The mixer's four-item Mix list, shown under `at` (client coords of
// `owner`) with `cur` pre-lit. Returns the chosen 0-based mix, or -1 if
// cancelled. The Router uses it on a Mixer Out cell, so a sink's mix is
// chosen from exactly the same list a strip's is.
//
// `allow_all` adds a trailing "All" entry, worth EMUSBK_MIX_ALL. Only a
// MEMBER strip passes it: a master shows one mix and a sink receives
// one, so neither has a use for "all of them".
int MixerMixMenu(HWND owner, const RECT* at, int cur, int allow_all);

// Re-seed every strip and master from HKCU into the live block. Loading
// a preset needs it: the hub seeds a strip from the registry only when
// a member JOINS, so new values would otherwise move nothing that is
// already running.
void MixerReloadSettings(void);

// How a strip's name is SHOWN. The strip's own name is its key - its
// settings are stored under it and the hub binds by it - but the panel
// shows a box by the name it was renamed to. The page installs that rule
// here, so this view stays free of the panel's state; unset, a strip
// shows its own name.
typedef void (*MixerShownNameFn)(const wchar_t* name, wchar_t* out, size_t cch);
void MixerStripsSetShownName(MixerShownNameFn fn);

// Which mix a mixer member is assigned to, by name. -1 when there is no
// such member, or the strips block is not mapped - the Status pane
// prints a dash for that rather than guessing at Mix1.
int MixerMixForMember(const wchar_t* name);

// "Filter by mix": list just the members of the mix the master
// is showing, instead of every member on the bus.
//
// A VIEW filter and nothing more - a hidden strip is still mixed, still
// metered, and its fader keeps whatever it was set to. The setting lives
// on the page (it is a checkbox there) and is pushed in here, because
// the strips view is the thing that knows what a column means.
void MixerStripsShowMixOnly(int on);

// Keyboard shortcut for the master section: 'M' = mute, 'D' = dim.
//
// Returns 1 when it acted, so the caller can swallow the key. Does
// nothing (returns 0) unless the strips view exists and is VISIBLE —
// i.e. the Mixer tab is the one on screen — so the letters stay
// ordinary typing everywhere else in the panel.
int MixerHotkey(int vk);

#endif // EMUSBK_PANEL_MIXER_H
