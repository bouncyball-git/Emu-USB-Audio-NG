# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# netsend/build.ps1 - netsend.exe, the Vaux test sender.
# See Emu.psm1 for the shared plumbing.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

$repo  = Get-EmuRepoRoot
$flags = Get-EmuBuildFlags

Push-Location $PSScriptRoot
try {
    Invoke-EmuCl -Out 'netsend.exe' `
                 -Sources @('netsend.c', "$repo/net/emusbk_netsys_win.c",
                            "$repo/net/emusbk_rtp.c", "$repo/net/emusbk_netctl.c") `
                 -Libs 'ws2_32.lib', 'winmm.lib' `
                 -ClFlags $flags.Cl `
                 -LinkFlags ($flags.Link + @('/SUBSYSTEM:CONSOLE'))
}
finally { Pop-Location }
