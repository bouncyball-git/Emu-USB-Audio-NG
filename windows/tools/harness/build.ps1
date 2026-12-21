# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# harness/build.ps1 - see Emu.psm1 for the shared plumbing.
#
# Same flag profile as the shipped binaries (Get-EmuBuildFlags), so a
# measurement taken with these tools is taken against the same codegen
# the DLL runs with.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    $c   = Get-EmuBuildFlags
    $cpp = Get-EmuBuildFlags -Cpp

    # Each tool is built only where its source is: the public source tree
    # carries asiohost, srctest and fbtest, not the rest.

    # Sources and libraries from Get-EmuSources, shared with
    # build-asan.ps1 so the instrumented host is the same program.
    if (Test-Path 'asiohost.cpp') {
        $ah = Get-EmuSources -Component ASIOHOST
        Invoke-EmuCl -Out 'asiohost.exe' `
                     -Sources $ah.Sources `
                     -Libs $ah.Libs `
                     -ClFlags $cpp.Cl -LinkFlags $cpp.Link
    }
    if (Test-Path 'ringmon.cpp') {
        Invoke-EmuCl -Out 'ringmon.exe' `
                     -Sources 'ringmon.cpp' `
                     -Libs 'user32.lib', 'advapi32.lib' `
                     -ClFlags $c.Cl -LinkFlags $c.Link
    }
    if (Test-Path 'ringpeak.cpp') {
        Invoke-EmuCl -Out 'ringpeak.exe' `
                     -Sources 'ringpeak.cpp' `
                     -Libs 'user32.lib', 'advapi32.lib' `
                     -ClFlags $c.Cl -LinkFlags $c.Link
    }
    # hubhost links the hub, as the hub service does (Get-EmuSources HUBHOST).
    if (Test-Path 'hubhost.cpp') {
        $hh     = Get-EmuSources -Component HUBHOST
        $hhlibs = @(Invoke-EmuLibs -Names $hh.Shared -ClFlags $cpp.Cl -Dir 'lib')
        Invoke-EmuCl -Out 'hubhost.exe' `
                     -Sources $hh.Sources `
                     -Libs ($hh.Libs + $hhlibs) `
                     -ClFlags $cpp.Cl -LinkFlags $cpp.Link
    }
    if (Test-Path 'hwhash.cpp') {
        Invoke-EmuCl -Out 'hwhash.exe' `
                     -Sources (@('hwhash.cpp') + (Get-EmuEngineSources)) `
                     -Libs 'user32.lib', 'advapi32.lib', 'cfgmgr32.lib' `
                     -ClFlags $c.Cl -LinkFlags $c.Link
    }
    if (Test-Path 'srctest.cpp') {
        Invoke-EmuCl -Out 'srctest.exe' `
                     -Sources 'srctest.cpp', "$(Get-EmuRepoRoot)/hub/emusbk_resampler.cpp", "$(Get-EmuRepoRoot)/hub/emusbk_resampler_var.cpp" `
                     -Libs 'advapi32.lib' `
                     -ClFlags $cpp.Cl -LinkFlags $cpp.Link
    }
    # ring2wav copies a ring's SAMPLES to a WAV so rampcheck.py can score
    # them; posprobe watches an endpoint's reported position for steps.
    # Both found real bugs (the bridge tears, 2026-09-04 audit, A4).
    if (Test-Path 'ring2wav.c') {
        Invoke-EmuCl -Out 'ring2wav.exe' `
                     -Sources 'ring2wav.c' `
                     -Libs 'advapi32.lib' `
                     -ClFlags $c.Cl -LinkFlags $c.Link
    }
    if (Test-Path 'posprobe.c') {
        Invoke-EmuCl -Out 'posprobe.exe' `
                     -Sources 'posprobe.c' `
                     -Libs 'ole32.lib', 'winmm.lib', 'uuid.lib' `
                     -ClFlags $c.Cl -LinkFlags $c.Link
    }
    # poke writes one field of a cross-process block - a false claim, to
    # prove the readers' clamp rules (2026-09-04 audit, process item 6).
    if (Test-Path 'poke.c') {
        Invoke-EmuCl -Out 'poke.exe' `
                     -Sources 'poke.c' `
                     -Libs 'advapi32.lib' `
                     -ClFlags $c.Cl -LinkFlags $c.Link
    }
    if (Test-Path 'fbtest.cpp') {
        Invoke-EmuCl -Out 'fbtest.exe' `
                     -Sources (@('fbtest.cpp') + (Get-EmuEngineSources)) `
                     -Libs 'user32.lib', 'advapi32.lib', 'cfgmgr32.lib' `
                     -ClFlags $c.Cl -LinkFlags $c.Link
    }
    # duptest also builds on Linux (build-duptest.sh), to compare one box on
    # both systems.
    if (Test-Path 'duptest.cpp') {
        Invoke-EmuCl -Out 'duptest.exe' `
                     -Sources (@('duptest.cpp') + (Get-EmuEngineSources)) `
                     -Libs 'user32.lib', 'advapi32.lib', 'cfgmgr32.lib', 'winmm.lib', 'shlwapi.lib' `
                     -ClFlags $cpp.Cl -LinkFlags $cpp.Link
    }
    # asioduptest includes duptest.cpp (one judge) and measures through an
    # ASIO driver, so the factory driver can be compared.
    if ((Test-Path 'asioduptest.cpp') -and (Test-Path 'duptest.cpp')) {
        Invoke-EmuCl -Out 'asioduptest.exe' `
                     -Sources (@('asioduptest.cpp') + (Get-EmuEngineSources)) `
                     -Libs 'user32.lib', 'advapi32.lib', 'cfgmgr32.lib', 'winmm.lib', 'shlwapi.lib', 'ole32.lib' `
                     -ClFlags $cpp.Cl -LinkFlags $cpp.Link
    }
    # crosstest: one box plays, another records.
    if ((Test-Path 'crosstest.cpp') -and (Test-Path 'duptest.cpp')) {
        Invoke-EmuCl -Out 'crosstest.exe' `
                     -Sources (@('crosstest.cpp') + (Get-EmuEngineSources)) `
                     -Libs 'user32.lib', 'advapi32.lib', 'cfgmgr32.lib', 'winmm.lib', 'shlwapi.lib' `
                     -ClFlags $cpp.Cl -LinkFlags $cpp.Link
    }
}
finally { Pop-Location }
