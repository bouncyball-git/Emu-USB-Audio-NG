# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# asio/uninstall.ps1 - unregister emusbk_asio.dll and scrub its keys.
# ELEVATED.
#
#   uninstall.ps1
#   uninstall.ps1 -Dest "C:\Program Files\Emu USB Audio NG"
#
# A development uninstall is always a PURGE: the slot bindings, the
# endpoint names and every user's settings go too. The packaged
# uninstaller asks first (Unregister-EmuAsio -Purge in EmuSetup.psm1).
param([string]$Dest)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated
Stop-EmuHubd | Out-Null
Stop-EmuPanel | Out-Null

# Unregister the in-tree copy and the deployed one. Either may be the
# registered instance, and unregistering an absent one is harmless.
$dlls = @(Join-Path $PSScriptRoot 'emusbk_asio.dll')
if ($Dest) { $dlls += (Join-Path $Dest 'emusbk_asio.dll') }
Unregister-EmuAsio -Dll $dlls -Purge

if ($Dest) {
    $dll = Join-Path $Dest 'emusbk_asio.dll'
    if (Test-Path $dll) {
        Write-EmuStep "removing deployed emusbk_asio.dll from $Dest"
        Remove-Item $dll -Force -ErrorAction SilentlyContinue
    }
    # Only if it is now empty - never recursive, the user may keep things here.
    if ((Test-Path $Dest) -and -not (Get-ChildItem $Dest -Force)) {
        Remove-Item $Dest -Force -ErrorAction SilentlyContinue
    }
}

Write-Host ''
Write-EmuOk 'emusbk_asio unregistered and scrubbed'
