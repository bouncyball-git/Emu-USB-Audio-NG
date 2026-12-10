# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# asio/install.ps1 - deploy and register emusbk_asio.dll. ELEVATED.
#
#   install.ps1                     register in place (dev)
#   install.ps1 -Dest "C:\Program Files\Emu USB Audio NG"
#
# Registration enumerates the CONNECTED devices and writes one CLSID slot
# per device, so register with the hardware plugged in. The registration
# and its proof are Register-EmuAsio in EmuSetup.psm1, shared with the
# packaged installer.
param([string]$Dest)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated

$src = Join-Path $PSScriptRoot 'emusbk_asio.dll'
if (-not (Test-Path $src)) { throw "not found: $src  - build it first with asio/build.ps1" }

$dll = $src
if ($Dest) {
    Stop-EmuHubd | Out-Null       # both LoadLibrary the deployed DLL
    Stop-EmuPanel | Out-Null
    Copy-EmuDeploy -Path $src -Destination $Dest
    $dll = Join-Path $Dest 'emusbk_asio.dll'
}

Register-EmuAsio -Dll $dll
