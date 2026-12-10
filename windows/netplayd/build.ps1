# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# netplayd/build.ps1 - emusbk_netplayd.exe, the Netplay (a Vaux's far side
# on another computer, docs/vaux-plan.md).
# The file is emusbk_netplayd.exe again since 2026-12-06 (owner), the
# folder's and the sources' stem; users see "Netplay".
#
#   build.ps1           prod  - optimised and STRIPPED (no symbols)
#   build.ps1 -Debug    same optimiser, EMU_DEBUG=1 defined, full symbols
#   build.ps1 -NoOpt    /Od, for stepping through under a debugger
#
# Flags come from Get-EmuBuildFlags in Emu.psm1 - the one list every
# user-mode binary shares - and the sources from Get-EmuSources NETPLAYD.
param([switch]$Debug, [switch]$NoOpt, [switch]$Analyze)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    $variant = if ($Debug) { 'debug' } else { 'prod' }
    # -Cpp: the resampler is C++.
    $flags   = Get-EmuBuildFlags -Debug:$Debug -NoOpt:$NoOpt -Analyze:$Analyze -Cpp
    $cl      = $flags.Cl + @('/D_UNICODE', '/DUNICODE')

    Invoke-EmuRc -Rc 'emusbk_netplayd.rc' -Out 'emusbk_netplayd.res' -DebugBuild:$Debug
    $src  = Get-EmuSources -Component NETPLAYD
    $libs = @(Invoke-EmuLibs -Names $src.Shared -ClFlags $flags.Cl -Dir 'lib')

    # A program in the notification area since 2026-12-06 (no console; its
    # log is a file, emusbk_netplayd_tray.c).
    Invoke-EmuCl -Label "emusbk_netplayd.exe [$variant]" -Out 'emusbk_netplayd.exe' `
        -ClFlags $cl `
        -Sources ($src.Sources + 'emusbk_netplayd.res') `
        -LinkFlags ($flags.Link + @('/SUBSYSTEM:WINDOWS')) `
        -Libs ($src.Libs + $libs)

    # A third-party ASIO driver in a process of its own (docs/vaux-plan.md,
    # item 9): the Netplay starts it from beside itself, as the hub service
    # does. The same source and flags as the panel's build of it.
    Invoke-EmuRc -Rc '../asiohelper/emusbk_asiohelper.rc' -Out 'emusbk_asiohelper.res' -DebugBuild:$Debug
    $ah = Get-EmuSources -Component ASIOHELPER
    Invoke-EmuCl -Label "emusbk_asiohelper.exe [$variant]" -Out 'emusbk_asiohelper.exe' `
        -ClFlags ($cl + @('/EHsc')) `
        -Sources ($ah.Sources + 'emusbk_asiohelper.res') `
        -LinkFlags ($flags.Link + @('/SUBSYSTEM:WINDOWS','/ENTRY:wWinMainCRTStartup')) `
        -Libs $ah.Libs
}
finally { Pop-Location }

Write-Host ''
Write-EmuStep "emusbk_netplayd.exe  $(Get-EmuVersion NETPLAYD) [$variant]"
Write-EmuStep "emusbk_asiohelper.exe $(Get-EmuVersion ASIOHELPER)"
