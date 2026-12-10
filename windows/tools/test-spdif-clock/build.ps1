# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# test-spdif-clock/build.ps1 - see Emu.psm1 for the shared plumbing.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    Invoke-EmuCl -Out 'test-spdif-clock.exe' `
                 -Sources (@('test-spdif-clock.c') + (Get-EmuEngineSources)) `
                 -Libs 'setupapi.lib', 'cfgmgr32.lib' `
                 -ClFlags '/W3','/O2'
}
finally { Pop-Location }

Write-Host ''
Write-Host 'Run:'
Write-Host '  test-spdif-clock.exe --snapshot         (every EU readback, once)'
Write-Host '  test-spdif-clock.exe --watch 30         (the detected input rate, live)'
Write-Host '  test-spdif-clock.exe --getx 14 0x04 2   (one read, explicit length)'
Write-Host '  test-spdif-clock.exe --apply 13 0x02 1  (WRITES: sync source External)'
