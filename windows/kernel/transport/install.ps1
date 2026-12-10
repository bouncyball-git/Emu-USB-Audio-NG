# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# kernel/transport/install.ps1 - stage emusbk_usb.inf and rebind the
# devices. MUST RUN ELEVATED.
#
#   install.ps1            Release (what gets deployed)
#   install.ps1 -Debug     Debug
#   install.ps1 -Force     rebind even when nothing would change
#
# The work is Install-EmuTransport in EmuSetup.psm1, shared with the
# packaged installer - including WHY it skips the rebind when the bound
# driver is byte-identical (a rebind is a POWER EVENT for a bus-powered
# box) and why that skip is never trusted. This script only says where
# the built package is.
param([switch]$Debug, [switch]$Prod, [switch]$Force)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated

$config = if ($Debug) { 'Debug' } else { 'Release' }
$inf    = Join-Path $PSScriptRoot "x64\$config\emusbk_usb\emusbk_usb.inf"
if (-not (Test-Path $inf)) {
    throw "not found: $inf  - build it first with kernel/transport/build.ps1"
}

Install-EmuTransport -Inf $inf -Force:$Force
