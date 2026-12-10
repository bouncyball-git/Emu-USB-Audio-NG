# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# prefast-check.ps1 <logfile> - compare a PREfast run against the
# recorded baseline and report only what CHANGED.
#
# WHY A BASELINE RATHER THAN ZERO WARNINGS. Six findings survive that
# should not be "fixed":
#
#   5x C28172 in Microsoft's sample circuits - PAGED_CODE() in functions
#   not declared paged. The only real fix is to add PAGED_CODE_SEG,
#   which would make power and unload callbacks PAGEABLE. Changing
#   residency in kernel power paths to quiet a cosmetic annotation
#   mismatch is a bad trade, so they stay.
#
#   1x C28252 in NewDelete.h - an annotation on an operator-delete
#   override the compiler also declares internally.
#
# Since 2026-09-04 both drivers pin the RECOMMENDED ruleset (the WDK
# silently falls back to Minimum without a full Visual Studio, which is
# what the first baseline was recorded under). Recommended adds:
#
#   20x C28023 across the two circuit files - the ACX callback tables
#   are filled with functions declared without their EVT_ACX_* function-
#   class typedef. Sample style; declaring each with its typedef is the
#   fix, and it is cosmetic. CircuitHelper.cpp carried one more, and a
#   C28193 in a function nothing called; both went with the dead helpers
#   on 2026-09-05. The two real C28193s (an unchecked
#   AcxCircuitInitAllocate in each circuit) were fixed the day the
#   ruleset changed.
#
# The transport driver (kernel/transport/prefast.ps1) uses this checker
# with its own baseline: three SAL annotation mismatches between
# drv_device.h and drv_device.c (C28251/2/3), and four C6385/C6386 where
# the analyser cannot see that WdfRequestRetrieveOutputBuffer's minimum
# size, or the InterfaceCount clamp, already bounds the write.
#
# A run that always prints the same set means nobody notices the next. Keying
# on (file, code, count) makes a new finding loud and a fixed one
# visible, while line numbers - which shift on every edit - are ignored.
param(
    [Parameter(Mandatory)][string]$Log,
    # Baseline to compare against. Defaults to this directory's, so the
    # bridge's prefast.ps1 is unchanged; the transport's passes its own.
    [string]$Baseline
)

$ErrorActionPreference = 'Stop'
$baseFile = if ($Baseline) { $Baseline } else { Join-Path $PSScriptRoot 'prefast-baseline.txt' }

function Read-Findings([string]$path) {
    $h = @{}
    foreach ($l in Get-Content $path) {
        # .c as well as .cpp: the transport driver is C, and without it
        # every one of its findings was silently dropped and its first
        # baseline came out empty.
        if ($l -match '\\([A-Za-z0-9_]+\.(?:cpp|c|h))\(\d+\)\s*:\s*warning\s+(C\d+)') {
            $k = "$($Matches[1]):$($Matches[2])"
            $h[$k] = 1 + $(if ($h.ContainsKey($k)) { $h[$k] } else { 0 })
        }
    }
    return $h
}

$now = Read-Findings $Log
$nowTotal = ($now.Values | Measure-Object -Sum).Sum
if (-not $nowTotal) { $nowTotal = 0 }

if (-not (Test-Path $baseFile)) {
    ($now.Keys | Sort-Object | ForEach-Object { "$_ $($now[$_])" }) |
        Set-Content $baseFile
    Write-Host "  baseline created: $baseFile ($nowTotal finding(s))"
    exit 0
}

$base = @{}
foreach ($l in Get-Content $baseFile) {
    if ($l -match '^(\S+)\s+(\d+)$') { $base[$Matches[1]] = [int]$Matches[2] }
}

$new = @(); $fixed = @()
foreach ($k in $now.Keys) {
    $was = $(if ($base.ContainsKey($k)) { $base[$k] } else { 0 })
    if ($now[$k] -gt $was) { $new += "  NEW    $k  ($was -> $($now[$k]))" }
}
foreach ($k in $base.Keys) {
    $is = $(if ($now.ContainsKey($k)) { $now[$k] } else { 0 })
    if ($is -lt $base[$k]) { $fixed += "  FIXED  $k  ($($base[$k]) -> $is)" }
}

$baseTotal = ($base.Values | Measure-Object -Sum).Sum
Write-Host ""
Write-Host "  findings: $nowTotal   baseline: $baseTotal"
if ($fixed) { Write-Host ""; $fixed | ForEach-Object { Write-Host $_ } }
if ($new) {
    Write-Host ""
    $new | ForEach-Object { Write-Host $_ }
    Write-Host ""
    Write-Host "  NEW FINDINGS. Read them, then either fix the code or - if"
    Write-Host "  genuinely benign - record why and update prefast-baseline.txt."
    exit 1
}
Write-Host "  no new findings."
exit 0
