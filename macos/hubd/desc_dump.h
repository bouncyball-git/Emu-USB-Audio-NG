// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// desc_dump.h - a box's USB descriptors as the Windows panel's report
// (desc_dump.c). Any thread.
#ifndef EMUSBK_HUBD_DESC_DUMP_H
#define EMUSBK_HUBD_DESC_DUMP_H
#include <wchar.h>
#ifdef __cplusplus
extern "C" {
#endif
// The report for the box at `path` (its interface path), "\n" line ends;
// `probe` adds the live probe (strings, optional descriptors, every
// extension unit's controls). malloc'd; NULL if the box did not answer.
char* HubdDescDump(const wchar_t* path, const char* family, int probe);
#ifdef __cplusplus
}
#endif
#endif
