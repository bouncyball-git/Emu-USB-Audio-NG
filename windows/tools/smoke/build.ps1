# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# smoke/build.ps1 - see Emu.psm1 for the shared plumbing.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    Invoke-EmuCl -Out 'emusbk_smoke.exe' `
                 -Sources 'emusbk_smoke.c' `
                 -LinkFlags '/SUBSYSTEM:CONSOLE' `
                 -ClFlags '/W4','/WX','/Zi'
    Invoke-EmuCl -Out 'emusbk_stream.exe' `
                 -Sources (@('emusbk_stream.c') + (Get-EmuEngineSources)) `
                 -LinkFlags '/SUBSYSTEM:CONSOLE' `
                 -ClFlags '/W4','/WX','/Zi'
}
finally { Pop-Location }

Write-Host ''
Write-Host 'Run:'
Write-Host '  emusbk_smoke.exe                       (probe IOCTLs)'
Write-Host '  emusbk_stream.exe --help               (show all options)'
Write-Host '  emusbk_stream.exe                      (default: 3 sec, alt 1)'
Write-Host '  emusbk_stream.exe --alt=7 --rate-id=3  (3 sec at 96 kHz)'
