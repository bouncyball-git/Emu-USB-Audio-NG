// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_notice.h - a notice for the control panel's tray balloon, and the
// words of the ones more than one route raises.
//
// THE RECORD (contract: EMUSBK_REG_HOST_NOTICE_VALUE) is one REG_SZ under
// EMUSBK_REG_ROOT_W - "<unix time>|<kind>|<subject>|<program>|<text>" - that
// the panel takes and says in a balloon, the latest one winning. Three
// processes write it: a host's (the ASIO driver: EmuHostNotice), the hub
// service's (the hub: aggregate clock news, a route's silent pair; the bridge
// agents), and each used to format it itself. This is the one copy.
//
// Every platform: the Windows panel and the Mac's (macos/app) take it; the
// store is each platform's settings (engine/emusbk_settings.h). A platform
// whose panel does not read it yet (Linux) keeps only the latest, one value.

#ifndef EMUSBK_NOTICE_H
#define EMUSBK_NOTICE_H

#include "emusbk_settings.h"
#include "emusbk_contract.h"     // EMUSBK_REG_ROOT_W, EMUSBK_REG_HOST_NOTICE_VALUE, EMU_HOST_NOTICE_*
#include <time.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

// Leave the panel a notice. `kind` EMU_HOST_NOTICE_*; `subject` a box's hw_
// key (the panel names the box as it shows it) or an endpoint's name;
// `program` who hit it - a host's exe name, "Mixer", a bridge's name.
static __inline void EmuNoticePost(wchar_t kind, const wchar_t* subject,
                                   const wchar_t* program, const wchar_t* text) {
    wchar_t rec[600];
    _snwprintf_s(rec, sizeof(rec) / sizeof(rec[0]), _TRUNCATE, L"%lu|%c|%ls|%ls|%ls",
                 (unsigned long)((unsigned long long)time(NULL) & 0xFFFFFFFFull), kind,
                 (subject && subject[0]) ? subject : L"?",
                 (program && program[0]) ? program : L"emusbk",
                 text ? text : L"");
    (void)EmuSettingsSetString(EMU_SETTINGS_USER, EMUSBK_REG_ROOT_W,
                               EMUSBK_REG_HOST_NOTICE_VALUE, rec);
}

// A ROUTE ON 3/4 THAT PLAYS SILENCE (owner, 2026-10-24): the box is set to
// four channels, but at this rate it has no four-channel stream (above
// 96 kHz), so the route's pair is not in what opened (EmuSinkPairByteOffset
// -1) and the route plays silence rather than land on 1/2. Every route that
// can reach it - the hub's Mixer route, a virtual's, a bridge's - says so
// once, as it starts or as its pair moves to 3/4, in these words, as an
// EMU_HOST_NOTICE_LIMITED ("Device opened with a limit"). The text alone, for
// a writer that names its program itself (a host: EmuHostNoticeW).
static __inline void EmuSinkPairSilentText(int rate_hz, wchar_t* out, size_t cch) {
    _snwprintf_s(out, cch, _TRUNCATE,
                 L"its 3/4 outputs exist only in 4-channel mode up to 96 kHz, so at %d Hz "
                 L"this route plays silence. Use 1/2, or a rate up to 96 kHz.", rate_hz);
}

static __inline void EmuSinkPairSilentNotice(const wchar_t* hw_key, const wchar_t* program,
                                             int rate_hz) {
    wchar_t text[200];
    EmuSinkPairSilentText(rate_hz, text, sizeof(text) / sizeof(text[0]));
    EmuNoticePost(EMU_HOST_NOTICE_LIMITED, hw_key, program, text);
}

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_NOTICE_H
