# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# install.ps1 - install the E-mu USB driver suite. MUST RUN ELEVATED.
#
#   install.ps1                 deploy the prod build to Program Files and register
#   install.ps1 -Debug          the debug-logging variant instead
#   install.ps1 -InPlace        register the in-tree DLL, deploy nothing
#
# Component selection (default: everything):
#   install.ps1 -Sys            transport driver only
#   install.ps1 -Asio           ASIO DLL only
#   install.ps1 -Panel          panel exe only
#   install.ps1 -Bridge         system-audio bridge driver only
#
#   install.ps1 -Force          rebind the USB devices even when the
#                               transport driver has not changed. Normally
#                               an unchanged driver leaves them alone: a
#                               remove-device + rescan is a POWER EVENT for
#                               a bus-powered box, and that is how two of
#                               them lost their USB serial string on
#                               2026-09-08. See kernel/transport/install.ps1.
#
#   install.ps1 -NoCert         do not add the project certificate to the
#                               machine's Root / TrustedPublisher stores.
#                               The self-signed drivers will then only load
#                               if it is already trusted there.
#
# Registration enumerates the CONNECTED devices, so install with the
# hardware plugged in - a device that is absent gets no ASIO entry. (An
# existing entry whose device is absent reports "not connected"; it no
# longer falls back to whichever device IS present.)
param(
    [switch]$Debug,
    [switch]$Prod,       # accepted for old habits; prod is the default now
    [switch]$InPlace,
    [switch]$Sys,
    [switch]$Asio,
    [switch]$Panel,
    [switch]$Bridge,
    [switch]$NoCert,     # do not touch the machine certificate stores
    [switch]$Force       # rebind the USB devices even if nothing changed
)

$EmuRoot = $PSScriptRoot
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Assert-EmuElevated
if (-not ($Sys -or $Asio -or $Panel -or $Bridge)) { $Sys = $Asio = $Panel = $Bridge = $true }

$config  = if ($Debug) { 'Debug' } else { 'Release' }
$variant = if ($Debug) { 'debug' } else { 'prod' }
$dest    = Join-Path $env:ProgramFiles 'Emu USB Audio NG'

Write-EmuHead "E-mu USB driver suite installer [$variant]"

# ----------------------------------------------------------------------
# 1. Everything selected must actually be built. Checked UP FRONT so a
#    missing output is reported before anything has been changed, rather
#    than half way through with the driver already staged.
# ----------------------------------------------------------------------
Write-Host ''
Write-EmuHead '[1/3] Verifying built components'
$need = @()
if ($Sys)    { $need += @{ N = 'transport INF'; P = "$EmuRoot/kernel/transport/x64/$config/emusbk_usb/emusbk_usb.inf" } }
if ($Bridge) { $need += @{ N = 'bridge INF';    P = "$EmuRoot/kernel/bridge/x64/$config/emusbk_bridge/emusbk_bridge.inf" } }
if ($Asio)   { $need += @{ N = 'ASIO DLL';      P = "$EmuRoot/asio/emusbk_asio.dll" } }
if ($Panel -and -not $InPlace) {
             $need += @{ N = 'panel exe';       P = "$EmuRoot/panel/emusbk_panel.exe" }
             $need += @{ N = 'hub service exe'; P = "$EmuRoot/panel/emusbk_hubd.exe" } }

$missing = $need | Where-Object { -not (Test-Path $_.P) }
if ($missing) {
    Write-Host ''
    foreach ($m in $missing) { Write-EmuWarn "missing $($m.N): $([IO.Path]::GetFullPath($m.P))" }
    $hint = if ($Debug) { 'build.ps1 -Debug' } else { 'build.ps1' }
    throw "build them first (no elevation needed):  $hint"
}
foreach ($n in $need) { Write-EmuStep "$($n.N.PadRight(15)) $([IO.Path]::GetFullPath($n.P))" }

# ----------------------------------------------------------------------
# 2. Kernel drivers.
# ----------------------------------------------------------------------
Write-Host ''
Write-EmuHead '[2/3] Kernel drivers'

# THE TRUST ANCHOR, without which neither .sys will load (Add-EmuCertificate
# in EmuSetup.psm1 says why it is both Root and TrustedPublisher).
#
# -NoCert skips this. Installing a root CA is not a small thing and there
# are machines where it should be someone's deliberate decision.
if (($Sys -or $Bridge) -and -not $NoCert) {
    Add-EmuCertificate -Cer (Get-EmuSigningCert).Cer
} elseif ($NoCert) {
    Write-EmuStep 'certificate: skipped (-NoCert); the drivers will not load unless already trusted'
}

if ($Sys) {
    & "$EmuRoot/kernel/transport/install.ps1" -Debug:$Debug -Force:$Force
} else { Write-EmuStep 'transport: skipped (not selected)' }

if ($Bridge) {
    # The bridge installer stops the hub service (its bridge agents hold the
    # driver's control device). When a step below deploys over the service -
    # the panel or ASIO step outside -InPlace, both of which stop it - it is
    # left stopped here, so it is not relaunched only to race that stop; the
    # end of this script starts it once the new files are in place.
    & "$EmuRoot/kernel/bridge/install.ps1" -Debug:$Debug `
        -NoHubdRestart:(-not $InPlace -and ($Panel -or $Asio))
} else { Write-EmuStep 'bridge: skipped (not selected)' }

# ----------------------------------------------------------------------
# 3. User-mode half.
# ----------------------------------------------------------------------
Write-Host ''
if ($InPlace) {
    Write-EmuHead '[3/3] Registering the in-tree ASIO DLL'
    if ($Asio) { & "$EmuRoot/asio/install.ps1" }
    else       { Write-EmuStep 'asio: skipped (not selected)' }
}
else {
    Write-EmuHead "[3/3] Deploying to $dest"
    # Panel first: its installer stops any running tray instance, which
    # is what releases the deployed DLL the ASIO step then overwrites.
    if ($Panel) { & "$EmuRoot/panel/install.ps1" -Dest $dest }
    else        { Write-EmuStep 'panel: skipped (not selected)' }

    if ($Asio)  { & "$EmuRoot/asio/install.ps1"  -Dest $dest }
    else        { Write-EmuStep 'asio: skipped (not selected)' }

    # Both steps stop the hub service (it holds the DLL and its own exe),
    # and the panel never hosts the hub, so nothing is mixed until it runs
    # again. Started LAST, once the DLL it loads is the new one - through
    # Explorer, never as this console's child (see Start-EmuHubd).
    if ($Panel -or $Asio) { Start-EmuHubd | Out-Null }
}

# Whatever was deployed, this machine now runs files that no package put
# there: the About page names the suite from this record (as a development
# install) rather than from the last package's (Set-EmuDevSuiteVersion).
Set-EmuDevSuiteVersion -Version (Get-EmuVersion SUITE)

Write-Host ''
Write-EmuHead 'Installation complete'
Write-EmuStep 'E-mu USB devices in Device Manager:'
Get-PnpDevice -ErrorAction SilentlyContinue |
    Where-Object { $_.InstanceId -match 'USB\\VID_041E.PID_(3F02|3F04|3F0A|3F19)&MI_00' } |
    Format-Table FriendlyName, Status, Class -AutoSize

if (-not $InPlace) {
    Write-Host ''
    Write-EmuStep "deployed to:   $dest"
    Write-EmuStep "control panel: $(Join-Path $dest 'emusbk_panel.exe')"
    Write-EmuStep "hub service:   $(Join-Path $dest 'emusbk_hubd.exe')"
}
Write-Host ''
Write-EmuStep 'The ROUTING HUB - the mixer, sample-rate conversion, hardware capture,'
Write-EmuStep 'and playing the mix straight to a device - and the system-audio bridges'
Write-EmuStep 'run in the hub service, which starts at logon. The control panel shows'
Write-EmuStep 'its status and starts, restarts and stops it (Status tab); it never'
Write-EmuStep 'runs any audio itself.'
