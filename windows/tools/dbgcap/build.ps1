# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# dbgcap/build.ps1 - see Emu.psm1 for the shared plumbing.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    Invoke-EmuCl -Out 'dbgcap.exe' `
                 -Sources 'dbgcap.c' `
                 -Libs 'user32.lib' `
                 -ClFlags '/W4','/WX','/Zi'
}
finally { Pop-Location }
