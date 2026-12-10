# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# panel/build.ps1 - emusbk_panel.exe (the control panel),
# emusbk_bridgedev.exe (the elevated device-node helper it shells out
# to for Add/Delete of a bridge endpoint), and emusbk_hubd.exe (the hub
# service: the routing hub and the bridge agents, docs/windows-hubd-plan.md).
#
#   build.ps1           prod  - optimised and STRIPPED (no symbols). Deployed.
#   build.ps1 -Debug    same optimiser, EMU_DEBUG=1 defined, full symbols
#   build.ps1 -NoOpt    /Od, for stepping through under a debugger
#
# Flags come from Get-EmuBuildFlags in Emu.psm1 - the one list every
# user-mode binary shares.
param([switch]$Debug, [switch]$NoOpt, [switch]$Prod, [switch]$Analyze)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    $variant = if ($Debug) { 'debug' } else { 'prod' }
    $flags   = Get-EmuBuildFlags -Debug:$Debug -NoOpt:$NoOpt -Analyze:$Analyze
    $cl      = $flags.Cl + @('/D_UNICODE', '/DUNICODE')

    Invoke-EmuRc -Rc 'emusbk_panel.rc' -Out 'emusbk_panel.res' -DebugBuild:$Debug
    Invoke-EmuRc -Rc 'emusbk_bridgedev.rc' -Out 'emusbk_bridgedev.res' -DebugBuild:$Debug
    Invoke-EmuRc -Rc 'emusbk_hubd.rc' -Out 'emusbk_hubd.res' -DebugBuild:$Debug
    Invoke-EmuRc -Rc '../asiohelper/emusbk_asiohelper.rc' -Out 'emusbk_asiohelper.res' -DebugBuild:$Debug

    # Shared with build-asan.ps1, so the instrumented panel is the same
    # code as the shipping one (see Get-EmuSources).
    $src = Get-EmuSources -Component PANEL
    $bd  = Get-EmuSources -Component BRIDGEDEV
    $hd  = Get-EmuSources -Component HUBD

    # The shared static libraries, built once with the variant's flags
    # (Invoke-EmuLibs) - every one any of the three links - and each binary
    # given the ones it names.
    $names = @(@($src.Shared) + @($hd.Shared) + @($bd.Shared) | Select-Object -Unique)
    Invoke-EmuLibs -Names $names -ClFlags $flags.Cl -Dir 'lib' | Out-Null
    function LibsOf($s) { @($s.Shared | ForEach-Object { Get-EmuLibPath -Name $_ -Dir 'lib' }) }

    # /EHsc for the panel's one C++ unit, the flasher (emusbk_fwflash.cpp).
    Invoke-EmuCl -Label "emusbk_panel.exe [$variant]" -Out 'emusbk_panel.exe' `
        -ClFlags ($cl + @('/EHsc')) `
        -Sources ($src.Sources + 'emusbk_panel.res') `
        -LinkFlags ($flags.Link + @('/SUBSYSTEM:WINDOWS','/ENTRY:wWinMainCRTStartup')) `
        -Libs ($src.Libs + (LibsOf $src))

    Invoke-EmuCl -Label "emusbk_bridgedev.exe [$variant]" -Out 'emusbk_bridgedev.exe' `
        -ClFlags $cl `
        -Sources ($bd.Sources + 'emusbk_bridgedev.res') `
        -LinkFlags ($flags.Link + @('/SUBSYSTEM:CONSOLE')) `
        -Libs ($bd.Libs + (LibsOf $bd))

    # The hub's own process (docs/windows-hubd-plan.md). WINDOWS
    # subsystem with no window at all: no console appears when it starts.
    # The hub is linked in (Get-EmuSources HUBD): its C++ units want /EHsc.
    Invoke-EmuCl -Label "emusbk_hubd.exe [$variant]" -Out 'emusbk_hubd.exe' `
        -ClFlags ($cl + @('/EHsc')) `
        -Sources ($hd.Sources + 'emusbk_hubd.res') `
        -LinkFlags ($flags.Link + @('/SUBSYSTEM:WINDOWS','/ENTRY:wWinMainCRTStartup')) `
        -Libs ($hd.Libs + (LibsOf $hd))

    # One third-party ASIO driver in a process of its own (docs/vaux-plan.md,
    # item 9): the hub service starts it for a Vaux, the panel to list a
    # driver. Built here so it lands beside both, where they look for it.
    $ah = Get-EmuSources -Component ASIOHELPER
    Invoke-EmuCl -Label "emusbk_asiohelper.exe [$variant]" -Out 'emusbk_asiohelper.exe' `
        -ClFlags ($cl + @('/EHsc')) `
        -Sources ($ah.Sources + 'emusbk_asiohelper.res') `
        -LinkFlags ($flags.Link + @('/SUBSYSTEM:WINDOWS','/ENTRY:wWinMainCRTStartup')) `
        -Libs $ah.Libs
}
finally { Pop-Location }

Write-Host ''
Write-EmuStep "emusbk_panel.exe     $(Get-EmuVersion PANEL) [$variant]"
Write-EmuStep "emusbk_hubd.exe      $(Get-EmuVersion HUBD) [$variant]"
Write-EmuStep "emusbk_bridgedev.exe $(Get-EmuVersion BRIDGEDEV)"
Write-EmuStep "emusbk_asiohelper.exe $(Get-EmuVersion ASIOHELPER)"
Write-EmuStep 'none of the three loads emusbk_asio.dll; register it (install.ps1) for DAWs'
