# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# kernel/transport/uninstall.ps1 - remove the device records, the INF
# and the service. MUST RUN ELEVATED.
#
# The work is Uninstall-EmuTransport in EmuSetup.psm1, shared with the
# packaged installer.
param()

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated
Uninstall-EmuTransport
