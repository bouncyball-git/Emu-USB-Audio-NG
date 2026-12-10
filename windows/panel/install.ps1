# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# panel/install.ps1 - deploy emusbk_panel.exe + emusbk_bridgedev.exe +
# emusbk_hubd.exe. ELEVATED.
#
#   install.ps1 -Dest "C:\Program Files\Emu USB Audio NG"
#
# emusbk_bridgedev.exe travels with the panel because the panel shells
# out to it (elevated) to create and delete bridge device nodes.
# emusbk_hubd.exe, the routing hub's own process, travels with it too:
# the two are the hub's two possible hosts and must come from one build.
param([Parameter(Mandatory)][string]$Dest)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated

$exe = Join-Path $PSScriptRoot 'emusbk_panel.exe'
$dev = Join-Path $PSScriptRoot 'emusbk_bridgedev.exe'
$hbd = Join-Path $PSScriptRoot 'emusbk_hubd.exe'
# A third-party ASIO driver's host (docs/vaux-plan.md, item 9): the hub
# service and the panel start it from their own folder.
$ash = Join-Path $PSScriptRoot 'emusbk_asiohelper.exe'
# The user manual. Deployed beside the exe because OpenHelp() looks
# for it there and nowhere else.
$hlp = Join-Path $PSScriptRoot 'help.html'
foreach ($f in $exe, $dev, $hbd, $ash) {
    if (-not (Test-Path $f)) { throw "not found: $f  - build it first with panel/build.ps1" }
}

# Both hold the deployed files open: the hub service its exe and the DLL,
# the running tray instance its exe and the DLL. Either order ends with
# neither running; a panel may host the hub for the moment between. The
# service's ASIO helpers end with it (its job object).
Stop-EmuHubd | Out-Null
Stop-EmuPanel | Out-Null
Copy-EmuDeploy -Path $exe, $dev, $hbd, $ash, $hlp -Destination $Dest

# The hub service's logon entry - HKCU of the user running this elevated
# install, which under UAC is the same user (Set-EmuHubdAutostart).
Set-EmuHubdAutostart -Exe (Join-Path $Dest 'emusbk_hubd.exe')

# Its inbound rule, as the packaged setup's default (every network): a Vaux
# on another computer reaches a listening one here (Set-EmuHubdFirewall).
Set-EmuHubdFirewall -Exe (Join-Path $Dest 'emusbk_hubd.exe')

Write-Host ''
Write-EmuOk "emusbk_panel $(Get-EmuVersion PANEL) deployed to $Dest"
Write-EmuOk "emusbk_hubd $(Get-EmuVersion HUBD) deployed to $Dest"
