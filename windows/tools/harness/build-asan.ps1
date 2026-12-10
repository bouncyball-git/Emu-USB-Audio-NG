# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# harness/build-asan.ps1 - AddressSanitizer builds of the two test hosts:
# asiohost, which loads emusbk_asio.dll, and hubhost, which links the hub.
#
# Pair asiohost with asio/build-asan.ps1 and point it at that DLL:
#     .\asiohost-asan.exe --dll <repo>\asio\asan\emusbk_asio.dll
# hubhost-asan needs no DLL: its hub libraries are built instrumented here.
#
# /MD on both sides is required, not a preference: ASan needs ONE shared
# runtime across every module in the process, and a static CRT would give
# the host and the DLL a runtime each.
param()

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    if (-not (Test-Path 'asan-obj')) { New-Item -ItemType Directory 'asan-obj' | Out-Null }

    $base = @('/W4','/Zi','/EHsc','/MD','/Od','/fsanitize=address')
    $asan = $base + @('/Fo:asan-obj/')

    # Same sources and libraries as build.ps1 (Get-EmuSources). asiohost
    # grew the engine and four libraries for --expect-map and
    # --switch-channels; this script did not follow, and would not have
    # linked the next time anyone reached for it.
    $ah = Get-EmuSources -Component ASIOHOST
    $hh = Get-EmuSources -Component HUBHOST

    Invoke-EmuCl -Label 'asiohost-asan.exe [ASAN]' -Out 'asiohost-asan.exe' `
        -ClFlags ($asan + @('/Fd:asiohost-asan.pdb')) `
        -Sources $ah.Sources -Libs $ah.Libs

    # hubhost links the hub: the libraries are built instrumented too, so
    # this is an instrumented HUB, not only an instrumented host.
    $hhlibs = @(Invoke-EmuLibs -Names $hh.Shared -ClFlags $base -Dir 'asan-obj/lib')
    Invoke-EmuCl -Label 'hubhost-asan.exe [ASAN]' -Out 'hubhost-asan.exe' `
        -ClFlags ($asan + @('/Fd:hubhost-asan.pdb')) `
        -Sources $hh.Sources -Libs ($hh.Libs + $hhlibs)
}
finally { Pop-Location }

Write-Host ''
Write-EmuStep 'asiohost-asan: pass --dll asio\asan\emusbk_asio.dll (asio/build-asan.ps1)'
Write-EmuStep 'hubhost-asan: links an instrumented hub; stop the hub service first'
