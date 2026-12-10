# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# dumper/build.ps1 - see Emu.psm1 for the shared plumbing.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    # emusbk_descfmt.c is NOT in Get-EmuEngineSources on purpose: it is not
    # part of the streaming engine, and the audio binaries have no use for a
    # descriptor formatter. Each consumer that wants it names it.
    $repo = Get-EmuRepoRoot
    Invoke-EmuCl -Out 'dump.exe' `
                 -Sources (@('dump.c', "$repo/engine/emusbk_descfmt.c") + (Get-EmuEngineSources)) `
                 -Libs 'setupapi.lib', 'cfgmgr32.lib' `
                 -ClFlags '/W3','/O2'
}
finally { Pop-Location }
