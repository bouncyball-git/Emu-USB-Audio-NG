// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_boxctl.h - the boxes' vendor controls, on the wire, in one place.
//
// Each was decoded against the hardware (docs/emu-control-surface.md), and
// the unit, the selector, the payload LENGTH and the values together are the
// address: a wrong length STALLs, or lands silently on another control.
// Before this unit the same bytes were written out in the ASIO driver's
// Push* (windows/asio/emusbk_asio.cpp) and again in the Linux daemon's
// BoxApplyControls. The driver and the hub - which applies them for every
// connected box from the Windows hub service, docs/windows-hubd-plan.md
// step 6 - send them through here. linux/hubd keeps its copy until it can be
// switched and compiled there; the ASIO driver's S/PDIF watcher keeps its
// own open handle and its own two requests.
//
// Every call opens the device, sends its control transfers and closes it,
// so it works beside a stream held by any process. 0 = success, as the
// engine returns.

#ifndef EMUSBK_BOXCTL_H
#define EMUSBK_BOXCTL_H

#include <wchar.h>

#include "emusbk_fwinfo.h"       // EmuFirmwareInfo and the request constants

#ifdef __cplusplus
extern "C" {
#endif

// 0204: which bus the headphone jack plays. 0 = Main Out 1/2, 1 = Aux 3/4.
// EU 14 sel 0x04, TWO bytes {0x01, 0x01 | 0x02}: a one-byte request STALLs.
int EmuBoxSetHeadphoneSource(const wchar_t* device_path, int aux34);

// 0404: the S/PDIF output format. 0 = consumer S/PDIF, 1 = AES PRO.
// EU 14 sel 0x05, one byte 0x01 | 0x03 - AES is THREE, not two.
int EmuBoxSetSpdifFormat(const wchar_t* device_path, int aes_pro);

// 0404: the analog soft limiter. EU 15 sel 0x03, one byte 0 | 1.
int EmuBoxSetSoftLimit(const wchar_t* device_path, int on);

// 0404: the sync source. 0 = Internal, 1 = External. EU 13 sel 0x02, one
// byte.
//
// SELECTING EXTERNAL WITHOUT AN S/PDIF INPUT IS A ONE-WAY DOOR: the box stops
// its S/PDIF transmitter and keeps it stopped until it is power-cycled
// (measured twice). This call does not check. Every caller reads the input
// first (EmuBoxReadSpdif) and refuses External when there is no signal.
int EmuBoxSetClockSource(const wchar_t* device_path, int external);

// 0404: the S/PDIF input. *rate_hz = the detected rate (EU 14 sel 0x01, four
// bytes little-endian, 0 = no signal). *locked = whether the box is locked
// to it.
//
// THERE IS NO LOCK BIT ON THIS HARDWARE - do not go looking for one again.
// `EU 14 sel 0x03 byte 0` was read as the PLL lock status for four months
// and is `0x01` in EVERY state: no signal, Internal, External, matched and
// mismatched. Disproved on hardware 2026-09-22 against the front-panel Ext
// LED. Believing it kept S/PDIF auto-sync - which fires only on "signal but
// not locked" - dead on every platform.
//
// Lock is DERIVED, from the rule the hardware follows: the receiver locks
// exactly when the incoming rate matches the box's own rate-id. So this
// reads EU 12 sel 0x03 (the rate-id) and compares with EmuSpdifLocked
// (engine/emusbk_contract.h), the one copy of the rule - which the ASIO
// driver's watcher calls too. (linux/hubd still has its own SpdifRead on the
// phantom bit: to be made one call to this, left for the Linux pass.)
//
// Returns 0 when the rate was read; *locked is 0 if the rate-id request
// failed, because an unknown rate-id cannot be claimed as a match. On
// failure both outputs are 0.
int EmuBoxReadSpdif(const wchar_t* device_path, unsigned* rate_hz, int* locked);

// THE RATE TO OPEN THIS BOX AT, asking the hardware who owns it.
//
// EmuEffectiveRateHz (engine/emusbk_contract.h) is the rule; this is the
// rule with its inputs fetched, so no caller has to know that "External"
// lives in EU 13 or the detected rate in EU 14. Pass the stored setting;
// get back what the box should be opened at. On External AND locked that is
// the detected rate - opening a slaved box at the stored rate would re-rate
// it and knock it out of lock. Otherwise the stored setting.
//
// On a box with no clock selection the EU 13 read stalls, which reads as
// Internal, and the stored setting comes straight back - so this is safe to
// call for any model. Costs up to three control reads: call it when OPENING
// a box, not per buffer. Never writes anything, to the device or the store.
int EmuBoxEffectiveRateHz(const wchar_t* device_path, int stored_hz);

// The device's rate selector, without an engine: EU 12 sel 0x03, one byte,
// the rate id 0..5 (EmuRateId). What makes the PLL lock to an input at that
// rate while nothing streams; an engine sends the same on open.
int EmuBoxSetRateId(const wchar_t* device_path, int rate_id);

// The firmware version and build date: the vendor read decoded in
// emusbk_fwinfo.h, which also holds the decode and what each box answered.
// Device-to-host only, so it is safe beside a running stream.
//
// Returns 0 when the block was read AND decoded; `out` is zeroed with
// valid = 0 on every failure path, so a caller may show it without
// checking the return. ALL FOUR MODELS ANSWER THIS - including the 0204,
// which no native driver of that era can even see.
int EmuBoxReadFirmware(const wchar_t* device_path, EmuFirmwareInfo* out);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_BOXCTL_H
