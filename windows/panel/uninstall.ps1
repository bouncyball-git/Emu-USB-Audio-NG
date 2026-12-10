# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# panel/uninstall.ps1 - remove the deployed panel and its autostart entry.
# ELEVATED.
#
#   uninstall.ps1 -Dest "C:\Program Files\Emu USB Audio NG"
param([Parameter(Mandatory)][string]$Dest)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated
Stop-EmuHubd | Out-Null
Stop-EmuPanel | Out-Null

# Both logon entries - the panel's and the hub service's.
Remove-EmuAutostart
# The hub's firewall rule (and the pair Windows' prompt made).
Remove-EmuHubdFirewall -Exe (Join-Path $Dest 'emusbk_hubd.exe')

# help.html belongs in this list: install.ps1 deploys it beside the three
# binaries, and leaving it behind kept the whole install directory alive
# after a full uninstall - measured 2026-09-18, the only thing left on the
# machine. Anything install.ps1 copies, this removes.
foreach ($n in 'emusbk_panel.exe','emusbk_bridgedev.exe','emusbk_hubd.exe','emusbk_asiohelper.exe','help.html') {
    $p = Join-Path $Dest $n
    if (Test-Path $p) {
        Write-EmuStep "removing $p"
        Remove-Item $p -Force -ErrorAction SilentlyContinue
    }
}

# Only if empty - the ASIO DLL may still live here, or the user's files.
if ((Test-Path $Dest) -and -not (Get-ChildItem $Dest -Force)) {
    Remove-Item $Dest -Force -ErrorAction SilentlyContinue
}

Write-Host ''
Write-EmuOk 'panel removed'
