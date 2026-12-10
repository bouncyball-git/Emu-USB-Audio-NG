# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# asio/build-asan.ps1 - AddressSanitizer build of emusbk_asio.dll.
#
# Output goes to asan\emusbk_asio.dll, deliberately OUT of the normal
# output path so install.ps1 can never deploy an instrumented DLL by
# accident.
#
# /MD is required, not a preference: this DLL is loaded into a host
# process, and ASan needs one shared runtime
# (clang_rt.asan_dynamic-x86_64.dll) across every module in that process.
# A static CRT here gives two ASan runtimes and undefined behaviour.
#
# Drive it with the harness, pointing at this DLL rather than the
# registered one:
#     asiohost.exe --dll <repo>\asio\asan\emusbk_asio.dll
param()

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    if (-not (Test-Path 'asan')) { New-Item -ItemType Directory 'asan' | Out-Null }

    Invoke-EmuRc -Rc 'emusbk_asio.rc' -Out 'asan/emusbk_asio.res'

    # The SAME sources and libraries the shipping DLL is built from - an
    # instrumented build of different code proves nothing about the one
    # that ships. See Get-EmuSources for what drift cost here.
    $src  = Get-EmuSources -Component ASIO
    # The shared static libraries, instrumented the same way.
    $base = @('/W4','/Zi','/EHsc','/MD','/Od','/fsanitize=address','/D','EMU_DEBUG=1')
    $libs = @(Invoke-EmuLibs -Names $src.Shared -ClFlags $base -Dir 'asan/lib')
    Invoke-EmuCl -Label 'emusbk_asio.dll [ASAN]' -Out 'asan/emusbk_asio.dll' `
        -ClFlags ($base + @('/LD','/Fo:asan/','/Fd:asan/emusbk_asio.pdb')) `
        -Sources ($src.Sources + 'asan/emusbk_asio.res') `
        -LinkFlags '/SUBSYSTEM:WINDOWS','/DLL','/DEF:emusbk_asio.def' `
        -Libs ($src.Libs + $libs)
}
finally { Pop-Location }

Write-Host ''
Write-EmuWarn 'instrumented - NOT deployable. install.ps1 never looks in asan\.'
