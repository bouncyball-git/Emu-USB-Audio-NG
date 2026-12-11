# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# prefast.ps1 - PREfast (Code Analysis) on emusbk_usb.sys.
#
# Not wired into build.ps1 on purpose: analysis roughly triples build
# time. It is a deliberate act, not a per-build tax - the same policy
# as kernel/bridge/prefast.ps1, whose checker this reuses.
#
# The ruleset is pinned in emusbk_sys.vcxproj (DriverRecommendedRules),
# so every run compares like with like against prefast-baseline.txt in
# this directory. The first run creates the baseline; later runs exit 1
# on anything NEW.
param()

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

$log = Join-Path $env:TEMP 'prefast_transport.log'

Push-Location $PSScriptRoot
try {
    Write-EmuHead 'PREfast: emusbk_usb.sys'
    Enter-EmuMsbuild
    # Release, as the baseline was made, but built into a folder of its own:
    # into x64\Release it replaced the driver build.ps1 had signed with the
    # project key by one the WDK's test key signed, and the setup package
    # then refused it (2026-12-11). The bridge's script analyses Debug.
    $out = Join-Path $PSScriptRoot 'x64\prefast\'
    & msbuild.exe 'emusbk_sys.vcxproj' /nologo /t:Rebuild `
        /p:Configuration=Release /p:Platform=x64 `
        "/p:OutDir=$out" "/p:IntDir=$($out)obj\" `
        /p:RunCodeAnalysis=true /p:EnablePREfast=true /v:minimal *> $log

    if (Select-String -Path $log -Pattern 'error ' -Quiet) {
        Select-String -Path $log -Pattern 'error ' | ForEach-Object { Write-EmuWarn $_.Line }
        throw 'build failed - analysis did not complete'
    }

    & (Get-EmuPowerShell) -NoProfile -ExecutionPolicy Bypass `
        -File "$EmuRoot/kernel/bridge/prefast-check.ps1" `
        $log (Join-Path $PSScriptRoot 'prefast-baseline.txt')
    exit $LASTEXITCODE
}
finally { Pop-Location }
