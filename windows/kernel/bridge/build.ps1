# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# kernel/bridge/build.ps1 - emusbk_bridge.sys, the ACX system-audio
# bridge. Needs the WDK.
#
#   build.ps1              Release (what gets deployed)
#   build.ps1 -Debug       Debug
#   build.ps1 -Rebuild     force a full rebuild
#
# -Rebuild matters more here than elsewhere: WPP's .tmh preprocessing
# hides header changes from msbuild's incremental tracking, so editing a
# shared header and running a plain Build can silently link stale objects.
param([switch]$Debug, [switch]$Prod, [switch]$Rebuild)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    $config = if ($Debug)   { 'Debug' }   else { 'Release' }
    $target = if ($Rebuild) { 'Rebuild' } else { 'Build'  }

    # THE BUILD NUMBER is this driver's version revision, stamped into
    # emubridge_buildnum.h, the INF and the vcxproj. It moves ONLY WHEN THE
    # DRIVER DOES (owner, 2026-10-15): the build is reproducible (/Brepro,
    # no __DATE__), so a Release build at the current number either matches
    # the bytes recorded for it in buildhash.txt - nothing changed, nothing
    # moves - or it does not, and then the number goes up and the driver is
    # rebuilt to carry it. A version that moves with the bytes is still
    # what lets an install prove the deployed .sys is the one just built
    # (PLAN.md phase 5) and what makes pnputil copy it at all.
    #
    # DEBUG builds stamp the current number and never move it: they are
    # local, and their bytes always differ from the Release ones.
    # EVERY ACX CALL MUST BE IN BRIDGE_ACX_CALLS (Driver.cpp), which
    # DriverEntry checks against the ACX it was bound to: on an older ACX
    # (Windows 10's) a call to a function it lacks is a bugcheck. A call
    # missing from that list would skip the check, so the build refuses it.
    $drv  = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'Driver.cpp'))
    $m    = [regex]::Match($drv, '#define BRIDGE_ACX_CALLS\(X\)((?:[^\n]*\\\r?\n)*[^\n]*)')
    if (-not $m.Success) { throw 'BRIDGE_ACX_CALLS not found in Driver.cpp' }
    $listed = @([regex]::Matches($m.Groups[1].Value, 'X\((Acx\w+)\)') | ForEach-Object { $_.Groups[1].Value })
    $enum = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Include'
    $enum = Get-ChildItem $enum -Directory | Sort-Object Name -Descending |
            ForEach-Object { Join-Path $_.FullName 'km\acx\km\1.1\acxfuncenum.h' } |
            Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $enum) { throw 'acxfuncenum.h (ACX 1.1) not found in the WDK' }
    $table = @{}
    foreach ($l in [IO.File]::ReadAllLines($enum)) {
        if ($l -match '^\s*(Acx\w+)TableIndex\b') { $table[$Matches[1]] = 1 }
    }
    $called = @(Get-ChildItem (Join-Path $PSScriptRoot '*') -Include *.cpp, *.h -File |
                Select-String -Pattern '\b(Acx[A-Z]\w+)\s*\(' -AllMatches |
                ForEach-Object { $_.Matches | ForEach-Object { $_.Groups[1].Value } } |
                Where-Object { $table.ContainsKey($_) } | Sort-Object -Unique)
    $missing = @($called | Where-Object { $listed -notcontains $_ })
    if ($missing.Count -gt 0) {
        throw ("ACX function(s) called but not in BRIDGE_ACX_CALLS (Driver.cpp): " +
               ($missing -join ', ') + " - add them, or DriverEntry cannot check them on an older ACX")
    }
    Write-EmuStep "ACX calls checked: $($called.Count) used, all in BRIDGE_ACX_CALLS"

    $buildnum = [int](Get-Content 'buildnum.txt' -Raw).Trim()
    $pkg      = Join-Path $PSScriptRoot "x64\$config\emusbk_bridge"
    $sys      = Join-Path $pkg 'emusbk_bridge.sys'

    # Stamp, build and sign at one number. A CHILD process runs stamp.ps1:
    # it reads and writes by relative path through [IO.File], which
    # resolves against the PROCESS directory - Set-Location does not move
    # that, so in-process it looked for D:\engine\... (measured
    # 2026-10-15). The PowerShell running this one, not `pwsh`.
    function Invoke-BridgeBuild([int]$n, [switch]$KeepDate, [string]$Target) {
        $sa = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', 'stamp.ps1', $n)
        if ($KeepDate) { $sa += '-KeepDate' }
        & (Get-EmuPowerShell) @sa
        if ($LASTEXITCODE -ne 0) { throw 'stamping failed' }
        Invoke-EmuMsbuild -Project 'emusbk_bridge.vcxproj' -Config $config `
                          -Target $Target -Label "emusbk_bridge.sys build $n"
        Invoke-EmuSign -Path $sys, (Join-Path $pkg 'emusbk_bridge.cat')
    }

    # The driver's hash WITHOUT its signature: the signature is the
    # builder's key (Get-EmuSigningCert), so another key - anyone building
    # from the public source - must not read as a changed driver and move
    # the build number. Measured 2026-12-09: the same .sys signed with two
    # keys hashes the same once stripped. A copy is stripped; the shipped
    # .sys keeps its signature. (Invoke-EmuSign put signtool on the PATH.)
    function Get-BridgeSysHash {
        $tmp = Join-Path ([IO.Path]::GetTempPath()) "emusbk_bridge_$PID.sys"
        Copy-Item $sys $tmp -Force
        try {
            $global:LASTEXITCODE = 0
            & signtool.exe remove /s /q $tmp | Out-Null
            if ($LASTEXITCODE -ne 0) { throw 'signtool remove /s failed' }
            return (Get-FileHash $tmp -Algorithm SHA256).Hash
        }
        finally { Remove-Item $tmp -Force -ErrorAction SilentlyContinue }
    }

    Invoke-BridgeBuild $buildnum -KeepDate -Target $target
    if (-not $Debug) {
        $have = Get-BridgeSysHash
        $rec  = ''
        if (Test-Path 'buildhash.txt') { $rec = (Get-Content 'buildhash.txt' -Raw).Trim() }
        if ($have -eq $rec) {
            Write-EmuStep "unchanged since build $buildnum - the version stays"
        } else {
            $buildnum++
            Write-EmuStep "the driver changed - build $buildnum"
            Set-Content 'buildnum.txt' -Value $buildnum
            # Rebuild: the new number is in a header WPP's .tmh step hides
            # from msbuild's incremental tracking (see -Rebuild above).
            Invoke-BridgeBuild $buildnum -Target 'Rebuild'
            Set-Content 'buildhash.txt' -Value (Get-BridgeSysHash)
        }
    }

    Write-Host ''
    Write-EmuOk "build $buildnum ($(Get-EmuVersion BRIDGE)) OK: $sys"
}
finally { Pop-Location }
