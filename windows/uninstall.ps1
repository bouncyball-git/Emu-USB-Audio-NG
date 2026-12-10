# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# uninstall.ps1 - remove the E-mu USB driver suite. MUST RUN ELEVATED.
#
#   uninstall.ps1               everything
#   uninstall.ps1 -Sys          both kernel drivers only
#   uninstall.ps1 -Asio         ASIO registration + settings only
#   uninstall.ps1 -Panel        deployed control panel only
#
# -Sys removes the transport AND the bridge, which matches build and
# install - both now cover every component by default. The bridge was
# opt-in there for a while, and the gap that closes is this: a plain
# reinstall silently left a machine without the system-audio endpoints
# it had before, and the only place that said so was the About tab.
param(
    [switch]$Sys,
    [switch]$Asio,
    [switch]$Panel
)

$EmuRoot = $PSScriptRoot
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated
if (-not ($Sys -or $Asio -or $Panel)) { $Sys = $Asio = $Panel = $true }

$dest = Join-Path $env:ProgramFiles 'Emu USB Audio NG'

Write-EmuHead 'E-mu USB driver suite uninstaller'

Write-Host ''
Write-EmuHead '[1/5] ASIO registration and settings'
if ($Asio) { & "$EmuRoot/asio/uninstall.ps1" -Dest $dest }
else       { Write-EmuStep 'skipped (not selected)' }

Write-Host ''
Write-EmuHead '[2/5] Deployed control panel'
if ($Panel) { & "$EmuRoot/panel/uninstall.ps1" -Dest $dest }
else        { Write-EmuStep 'skipped (not selected)' }

Write-Host ''
Write-EmuHead '[3/5] Transport driver'
if ($Sys) { & "$EmuRoot/kernel/transport/uninstall.ps1" }
else      { Write-EmuStep 'skipped (not selected)' }

Write-Host ''
Write-EmuHead '[4/5] System-audio bridge'
if ($Sys) { & "$EmuRoot/kernel/bridge/uninstall.ps1" }
else      { Write-EmuStep 'skipped (not selected)' }

Write-Host ''
Write-EmuHead '[5/5] Traces left outside the components'
if ($Sys -and $Asio -and $Panel) {
    # The project signing certificate (a self-signed CA nobody would be
    # watching once the drivers are gone) and the Devices tab's descriptor
    # dumps. Both in EmuSetup.psm1, shared with the packaged uninstaller.
    Remove-EmuCertificate
    Remove-EmuDescriptorDumps
} else {
    Write-EmuStep 'skipped (only run on a full uninstall)'
}

Write-Host ''
Write-EmuHead 'Uninstall complete'
Write-EmuStep 'Any E-mu USB device still plugged in will re-enumerate on the'
Write-EmuStep 'in-box driver, or as an unknown device if none claims it.'
Write-EmuStep 'The boxes are vendor-class, so nothing in-box claims them:'
Write-EmuStep 'expect CM_PROB_FAILED_INSTALL and no service. That is clean.'
