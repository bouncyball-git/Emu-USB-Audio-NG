# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# uninstall.ps1  - remove emusbk_bridge completely. Elevated.
#
# Called by the root uninstall.ps1. Removes every bridge device node, the
# staged driver package(s), the leftover audio-endpoint records and the
# service - the SCM first, then the key, taking ownership of the
# SYSTEM-owned Wdf subkey when it has to. The work is Uninstall-EmuBridge
# in EmuSetup.psm1, shared with the packaged installer.
$ErrorActionPreference = 'Continue'

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force

# The in-tree helper first, then a deployed one; with neither, raw pnputil.
Uninstall-EmuBridge -Helper @("$PSScriptRoot\..\..\panel\emusbk_bridgedev.exe",
                              (Join-Path (Get-EmuDeployDir) 'emusbk_bridgedev.exe'))
