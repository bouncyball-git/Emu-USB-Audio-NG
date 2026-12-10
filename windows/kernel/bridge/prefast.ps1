# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# prefast.ps1 - PREfast (Code Analysis) on emusbk_bridge.sys.
#
# Not wired into build.ps1 on purpose: analysis roughly triples build
# time, and every build here is already a stamp + rebuild + re-sign
# cycle. It is a deliberate act, not a per-build tax.
#
# -Rebuild always: analysis only runs on files that actually compile, and
# WPP's .tmh step already hides header changes from msbuild's incremental
# tracking.
#
# Reports only what CHANGED against prefast-baseline.txt. Nine findings
# survive that should not be "fixed" - see prefast-check.ps1 for why. A
# run that always prints nine means nobody notices the tenth.
#
# Exits 1 on new findings.
param()

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

$log = Join-Path $env:TEMP 'prefast_bridge.log'

Push-Location $PSScriptRoot
try {
    Write-EmuHead 'PREfast: emusbk_bridge.sys'
    Enter-EmuMsbuild
    & msbuild.exe 'emusbk_bridge.vcxproj' /nologo /t:Rebuild `
        /p:Configuration=Debug /p:Platform=x64 `
        /p:RunCodeAnalysis=true /p:EnablePREfast=true /v:minimal *> $log

    if (Select-String -Path $log -Pattern 'error ' -Quiet) {
        Select-String -Path $log -Pattern 'error ' | ForEach-Object { Write-EmuWarn $_.Line }
        throw 'build failed - analysis did not complete'
    }

    & (Get-EmuPowerShell) -NoProfile -ExecutionPolicy Bypass -File 'prefast-check.ps1' $log
    exit $LASTEXITCODE
}
finally { Pop-Location }
