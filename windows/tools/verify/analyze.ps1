# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# analyze.ps1 - the static analyser over the user-mode set, against a baseline.
#
# The kernel drivers get PREfast through their vcxproj (kernel/*/prefast.ps1);
# the DLL, the panel and the node helper are built by cl directly and had no
# analysis at all (2026-09-04 audit, process item 2). This builds all three the way
# install.ps1 deploys them - prod flags, optimised - with /analyze on and
# /WX off, and hands the log to the same baseline checker the drivers use,
# so a NEW finding fails the run and a fixed one is reported.
#
#   analyze.ps1            build with /analyze, compare with analyze-baseline.txt
#   analyze.ps1 -Show      also print every finding
#
# The first run writes the baseline. Read it before trusting it: a
# baseline is a list of findings someone decided were benign, not a
# list of findings that are.

param([switch]$Show)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

$log = Join-Path $env:TEMP 'analyze_usermode.log'
$ps  = Get-EmuPowerShell       # the PowerShell running this one, 5.1 or 7
Write-EmuHead 'static analysis: emusbk_asio.dll, emusbk_panel.exe, emusbk_bridgedev.exe, emusbk_hubd.exe, emusbk_netplayd.exe'
& $ps -NoProfile -ExecutionPolicy Bypass -File "$EmuRoot/asio/build.ps1"  -Analyze *> $log
$rcA = $LASTEXITCODE
& $ps -NoProfile -ExecutionPolicy Bypass -File "$EmuRoot/panel/build.ps1" -Analyze *>> $log
$rcP = $LASTEXITCODE
& $ps -NoProfile -ExecutionPolicy Bypass -File "$EmuRoot/netplayd/build.ps1" -Analyze *>> $log
$rcN = $LASTEXITCODE
if ($rcA -ne 0 -or $rcP -ne 0 -or $rcN -ne 0) {
    Select-String -Path $log -Pattern 'error ' | ForEach-Object { Write-EmuWarn $_.Line }
    throw 'build failed - analysis did not complete'
}
if ($Show) {
    Select-String -Path $log -Pattern 'warning C\d+' | ForEach-Object { Write-Host ('  ' + $_.Line.Trim()) }
}
& $ps -NoProfile -ExecutionPolicy Bypass `
    -File "$EmuRoot/kernel/bridge/prefast-check.ps1" `
    $log (Join-Path $PSScriptRoot 'analyze-baseline.txt')
$rc = $LASTEXITCODE
# The analysed binaries carry no /WX and are not what ships: rebuild the
# real ones so a deploy after this run picks up prod objects.
Write-EmuStep 'restoring the prod binaries'
& $ps -NoProfile -ExecutionPolicy Bypass -File "$EmuRoot/asio/build.ps1"  *> $null
& $ps -NoProfile -ExecutionPolicy Bypass -File "$EmuRoot/panel/build.ps1" *> $null
& $ps -NoProfile -ExecutionPolicy Bypass -File "$EmuRoot/netplayd/build.ps1" *> $null
exit $rc
