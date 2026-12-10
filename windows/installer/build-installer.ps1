# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# installer/build-installer.ps1 - YOU RUN THIS to make the setup exe: it
# packages the already-built suite into one Inno Setup installer.
# (windows/build.ps1 builds the components; this only packages them.)
#
#   installer/build-installer.ps1      stage the prod build and compile it. Builds
#                            nothing itself: run windows/build.ps1 first.
#
# Output: installer/out/EmuUsbAudioNG-Setup-<suite version>.exe
#
# The SUITE version is EMUSBK_SUITE_VERSION_STR in engine/emusbk_version.h,
# bumped once per installer release. The component versions shown on the
# installer's Ready page are read from the FILES being packaged - never
# from the source header, which differs from the binary exactly when a
# build did not happen.
#
# Inno Setup 6 must be installed (winget install JRSoftware.InnoSetup). It
# is found through its uninstall entry (per-user or per-machine), or
# through $env:EMUSBK_ISCC pointing at ISCC.exe.
param()

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

$repo  = Get-EmuRepoRoot
$here  = $PSScriptRoot
$stage = Join-Path $here 'stage'
$out   = Join-Path $here 'out'

Write-EmuHead 'E-mu USB Audio NG installer'

# ----------------------------------------------------------------------
# 1. Everything packaged must exist, and be the PROD build. Checked up
#    front so nothing is half-staged.
# ----------------------------------------------------------------------
# One stage directory per component of emusbk.iss ([Files] names them):
# core, bridge (its node helper) and netplay land in {app}; shared (the
# ASIO helper, for routing and the Netplay alike) once; transport,
# bridgedrv and cert under {app}\drivers; setup always, setup-emu with the
# E-MU driver only.
$files = [ordered]@{
    'core'      = @("$EmuRoot/asio/emusbk_asio.dll",
                    "$EmuRoot/panel/emusbk_panel.exe",
                    "$EmuRoot/panel/emusbk_hubd.exe",
                    "$EmuRoot/panel/help.html")
    'bridge'    = @("$EmuRoot/panel/emusbk_bridgedev.exe")
    'netplay'   = @("$EmuRoot/netplayd/emusbk_netplayd.exe")
    # The panel's build of it; netplayd/build.ps1 makes the same one from
    # the same source, for the Netplay run from its build folder.
    'shared'    = @("$EmuRoot/panel/emusbk_asiohelper.exe")
    'transport' = @("$EmuRoot/kernel/transport/x64/Release/emusbk_usb/emusbk_usb.inf",
                    "$EmuRoot/kernel/transport/x64/Release/emusbk_usb/emusbk_usb.sys",
                    "$EmuRoot/kernel/transport/x64/Release/emusbk_usb/emusbk_usb.cat")
    'bridgedrv' = @("$EmuRoot/kernel/bridge/x64/Release/emusbk_bridge/emusbk_bridge.inf",
                    "$EmuRoot/kernel/bridge/x64/Release/emusbk_bridge/emusbk_bridge.sys",
                    "$EmuRoot/kernel/bridge/x64/Release/emusbk_bridge/emusbk_bridge.cat")
    # The .cer of the key the drivers were signed with (Get-EmuSigningCert);
    # staged as emusbk-codesign.cer, the name setup-actions.ps1 trusts.
    'cert'      = @((Get-EmuSigningCert).Cer)
    'setup'     = @("$EmuRoot/EmuSetup.psm1",
                    "$here/setup-actions.ps1")
    'setup-emu' = @("$EmuRoot/remove-factory-driver.ps1")
}
$missing = @()
foreach ($k in $files.Keys) { foreach ($f in $files[$k]) { if (-not (Test-Path $f)) { $missing += $f } } }
if ($missing) {
    $missing | ForEach-Object { Write-EmuWarn "missing: $([IO.Path]::GetFullPath($_))" }
    throw 'build the suite first: windows/build.ps1'
}

# A DEBUG binary must never ship. The user-mode builds mark it in the
# version resource (VS_FF_DEBUG); refuse rather than package one.
foreach ($k in 'core', 'bridge', 'netplay', 'shared') {
    foreach ($f in $files[$k]) {
        if ($f -notmatch '\.(exe|dll)$') { continue }
        if ((Get-Item $f).VersionInfo.IsDebug) { throw "a DEBUG build would be packaged: $f - build without -Debug" }
    }
}

# ----------------------------------------------------------------------
# 2. Stage - a clean copy, so nothing left over from an earlier build can
#    be packaged.
# ----------------------------------------------------------------------
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
foreach ($k in $files.Keys) {
    $dst = Join-Path $stage $k
    New-Item -ItemType Directory -Path $dst -Force | Out-Null
    foreach ($f in $files[$k]) {
        if ($k -eq 'cert') { Copy-Item $f (Join-Path $dst 'emusbk-codesign.cer') -Force }
        else               { Copy-Item $f $dst -Force }
    }
}
Write-EmuStep "staged to $stage"

# The .cer the setup trusts must be the one that signed the drivers: a
# driver signed with another key (another builder's, or a key made since)
# would not load on the machine that trusts this .cer.
$certTp = (New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 (Join-Path $stage 'cert/emusbk-codesign.cer')).Thumbprint
$signed = @(Get-ChildItem "$stage/transport", "$stage/bridgedrv" -Include '*.sys', '*.cat' -Recurse)
if ($signed.Count -ne 4) { throw "expected 2 .sys and 2 .cat in the stage, found $($signed.Count)" }
foreach ($f in $signed) {
    $sig = Get-AuthenticodeSignature $f.FullName
    if (-not $sig.SignerCertificate -or $sig.SignerCertificate.Thumbprint -ne $certTp) {
        throw "$($f.Name) is not signed by the packaged certificate $certTp - rebuild the drivers (build.ps1 -Sys -Bridge -Rebuild)"
    }
}
Write-EmuStep "drivers signed by the packaged certificate $certTp"

# ----------------------------------------------------------------------
# 2b. The wizard's pictures, rendered from the icon's vector source
#     (panel/emusbk_icon.svg) at every size Inno picks from by the
#     screen's DPI (New-EmuWizardPictures).
# ----------------------------------------------------------------------
$n = New-EmuWizardPictures -Out (Join-Path $stage 'wizard') -Svg (Join-Path $EmuRoot 'panel/emusbk_icon.svg')
Write-EmuStep "wizard pictures rendered: $n"

function Get-FileVer([string]$p) { (Get-Item $p).VersionInfo.FileVersion }
$suite = Get-EmuVersion SUITE
$vers = [ordered]@{
    VerUsb        = Get-FileVer "$stage/transport/emusbk_usb.sys"
    VerBridge     = Get-FileVer "$stage/bridgedrv/emusbk_bridge.sys"
    VerAsio       = Get-FileVer "$stage/core/emusbk_asio.dll"
    VerPanel      = Get-FileVer "$stage/core/emusbk_panel.exe"
    VerHubd       = Get-FileVer "$stage/core/emusbk_hubd.exe"
    VerBridgedev  = Get-FileVer "$stage/bridge/emusbk_bridgedev.exe"
    VerNetplay    = Get-FileVer "$stage/netplay/emusbk_netplayd.exe"
    VerAsiohelper = Get-FileVer "$stage/shared/emusbk_asiohelper.exe"
}
Write-EmuStep "suite $suite"
foreach ($k in $vers.Keys) { Write-EmuStep ("  {0,-13} {1}" -f $k, $vers[$k]) }
# The Netplay's build folder carries a helper of its own: say so if it is
# not the one packaged (the same source, so a mismatch is a stale build).
$npHelper = "$EmuRoot/netplayd/emusbk_asiohelper.exe"
if ((Test-Path $npHelper) -and ((Get-FileVer $npHelper) -ne $vers.VerAsiohelper)) {
    Write-EmuWarn "netplayd/emusbk_asiohelper.exe is $(Get-FileVer $npHelper), the packaged one $($vers.VerAsiohelper)"
}

# ----------------------------------------------------------------------
# 3. Find ISCC and compile.
# ----------------------------------------------------------------------
$iscc = Find-EmuIscc

New-Item -ItemType Directory -Path $out -Force | Out-Null
# The setup's AppId, from emusbk_version.h - the panel reads the installed
# suite's version under it, so it lives in one place (EMUSBK_SUITE_APPID).
$hdr = [IO.File]::ReadAllText((Join-Path $repo 'engine\emusbk_version.h'))
if ($hdr -notmatch '#define\s+EMUSBK_SUITE_APPID\s+"([0-9A-Fa-f-]{36})"') {
    throw 'EMUSBK_SUITE_APPID missing from engine/emusbk_version.h'
}
$appid = $Matches[1]
# The retired Netplay setup's, so an install of it is found and replaced.
if ($hdr -notmatch '#define\s+EMUSBK_NETPLAYD_APPID\s+"([0-9A-Fa-f-]{36})"') {
    throw 'EMUSBK_NETPLAYD_APPID missing from engine/emusbk_version.h'
}
$npappid = $Matches[1]
# The day this suite number was set, carried in the setup's version info.
if ($hdr -notmatch '#define\s+EMUSBK_SUITE_VERSION_DATE\s+"(\d{4}-\d{2}-\d{2})"') {
    throw 'EMUSBK_SUITE_VERSION_DATE missing from engine/emusbk_version.h'
}
$suitedate = $Matches[1]
$defs = @("/DSuiteVersion=$suite", "/DSuiteDate=$suitedate", "/DAppIdGuid=$appid",
          "/DNetplayAppIdGuid=$npappid", "/DStageDir=$stage", "/DOutDir=$out", "/DRepoRoot=$repo")
foreach ($k in $vers.Keys) { $defs += "/D$k=$($vers[$k])" }
Write-EmuStep "compiling with $iscc"
# Captured, and printed on failure: /Q would keep a failing compile down to
# its exit code, which says nothing about the line at fault. Through
# Invoke-EmuNative: under Windows PowerShell 5.1 a captured stderr line is a
# terminating error, and ISCC writes its messages there.
$r = Invoke-EmuNative $iscc (@($defs) + @((Join-Path $here 'emusbk.iss')))
if ($r.Code -ne 0) {
    $r.Out | Select-Object -Last 15 | ForEach-Object { Write-EmuWarn $_ }
    throw "ISCC failed (exit $($r.Code))"
}
# A successful compile can still warn (a deprecated function, an unused
# variable): say so, rather than keep it in a capture nobody reads.
$r.Out | Where-Object { $_ -match '\bWarning\b' } | ForEach-Object { Write-EmuWarn "ISCC: $_" }

$exe = Join-Path $out "EmuUsbAudioNG-Setup-$suite.exe"
if (-not (Test-Path $exe)) { throw "ISCC reported success but $exe is missing" }
Write-Host ''
Write-EmuOk "$exe  ($([math]::Round((Get-Item $exe).Length / 1MB, 2)) MB)"
