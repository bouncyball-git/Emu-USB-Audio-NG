# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# ksprobe/build.ps1 - see Emu.psm1 for the shared plumbing.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    Invoke-EmuCl -Out 'ksprobe.exe' `
                 -Sources 'ksprobe.c' `
                 -Libs 'setupapi.lib', 'ole32.lib', 'ksuser.lib' `
                 -ClFlags '/W3','/Od'
    Invoke-EmuCl -Out 'brprobe.exe' `
                 -Sources 'brprobe.c' `
                 -Libs 'ole32.lib' `
                 -ClFlags '/W3','/Od'
    Invoke-EmuCl -Out 'cprobe.exe' `
                 -Sources 'cprobe.c' `
                 -Libs 'ole32.lib' `
                 -ClFlags '/W3','/Od'
    Invoke-EmuCl -Out 'ioprobe.exe' `
                 -Sources 'ioprobe.c' `
                 -Libs 'ole32.lib', 'advapi32.lib' `
                 -ClFlags '/W3','/Od'
}
finally { Pop-Location }
