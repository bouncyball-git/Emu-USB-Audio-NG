# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# kernel/transport/build.ps1 - emusbk_usb.sys, the USB transport driver.
# Needs the WDK.
#
#   build.ps1           Release (what gets deployed)
#   build.ps1 -Debug    Debug - DBG/_DEBUG on, USB* macros print
#   build.ps1 -Rebuild  msbuild /t:Rebuild - every object recompiled
param([switch]$Debug, [switch]$Prod, [switch]$Rebuild)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    $config = if ($Debug) { 'Debug' } else { 'Release' }

    $target = if ($Rebuild) { 'Rebuild' } else { 'Build' }
    Invoke-EmuMsbuild -Project 'emusbk_sys.vcxproj' -Config $config -Target $target -Label 'emusbk_usb.sys'

    # Re-sign with the PROJECT certificate - see Invoke-EmuSign for why
    # msbuild's own test signature is not what we want to ship with.
    $pkg = Join-Path $PSScriptRoot "x64\$config\emusbk_usb"
    Invoke-EmuSign -Path (Join-Path $pkg 'emusbk_usb.sys'), (Join-Path $pkg 'emusbk_usb.cat')

    Write-Host ''
    Write-EmuOk "emusbk_usb.sys $(Get-EmuVersion SYS) [$config]"
    Write-EmuStep $pkg
    Write-EmuStep 'deploy with install.ps1 -Sys   (elevated)'
}
finally { Pop-Location }
