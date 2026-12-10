# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# build.ps1 - build the E-mu USB driver components. No elevation needed.
#
#   build.ps1                    prod (optimised, logging stripped), skip
#                                anything already built - what gets deployed
#   build.ps1 -Debug             same optimiser, debug logging compiled in
#   build.ps1 -Rebuild           force-rebuild the selected components
#   build.ps1 -Clean             delete outputs and exit
#   build.ps1 -Pkg               build, then package the setup exe
#                                (installer/build-installer.ps1 ->
#                                installer/out/EmuUsbAudioNG-Setup-<suite>.exe)
#   build.ps1 -Rebuild -Pkg      the release build: rebuild everything, package
#
# Component selection (default: everything). Combine freely; applies to
# building AND to -Clean:
#   build.ps1 -Sys               transport driver only
#   build.ps1 -Asio              ASIO DLL only
#   build.ps1 -Panel             panel exe only (with the node helper and
#                                the hub service, emusbk_hubd.exe)
#   build.ps1 -Bridge            system-audio bridge driver only
#   build.ps1 -Netplay           the Netplay only (netplayd/build.ps1; with
#                                its own ASIO helper beside it). Quit a
#                                Netplay running from netplayd/ first: it
#                                holds the file
#   build.ps1 -Asio -Rebuild     force-rebuild just the ASIO DLL
#
# "Already built" means the output file exists. The asio and panel
# outputs share one filename across debug and prod, so to SWITCH variant
# use -Rebuild (or -Clean first) - a plain rerun would see the file and
# skip it - and that is why a RELEASE is -Rebuild -Pkg: a plain -Pkg
# packages whatever is on disk, stale or not.
#
# -Pkg packages the WHOLE suite whatever is selected here: a component
# selection only narrows what gets (re)built first, and the packaging step
# refuses, naming the files, if anything it needs was never built.
param(
    [switch]$Debug,
    [switch]$Prod,       # accepted for old habits; prod is the default now
    [switch]$Rebuild,
    [switch]$Clean,
    [switch]$Sys,
    [switch]$Asio,
    [switch]$Panel,
    [switch]$Bridge,
    [switch]$Netplay,
    [switch]$Pkg        # then package the setup exe (installer/build-installer.ps1)
)

$EmuRoot = $PSScriptRoot
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

# Refused before anything is built, not after a long build: the installer
# ships the prod build only (build-installer.ps1 rejects a debug binary),
# and -Clean deletes the very outputs a package is made from.
if ($Pkg -and $Debug) { throw '-Pkg packages the prod build; it cannot be combined with -Debug' }
if ($Pkg -and $Clean) { throw '-Pkg cannot be combined with -Clean (that deletes what it would package)' }

# No component flag -> all of them.
if (-not ($Sys -or $Asio -or $Panel -or $Bridge -or $Netplay)) {
    $Sys = $Asio = $Panel = $Bridge = $Netplay = $true
}

$config  = if ($Debug) { 'Debug' } else { 'Release' }
$variant = if ($Debug) { 'debug' } else { 'prod' }

$components = @(
    @{ Sel = $Sys;   Name = 'transport'; Dir = "$EmuRoot/kernel/transport"
       Out = "$EmuRoot/kernel/transport/x64/$config/emusbk_usb/emusbk_usb.sys" }
    @{ Sel = $Bridge; Name = 'bridge';   Dir = "$EmuRoot/kernel/bridge"
       Out = "$EmuRoot/kernel/bridge/x64/$config/emusbk_bridge/emusbk_bridge.sys" }
    @{ Sel = $Asio;  Name = 'asio';      Dir = "$EmuRoot/asio"
       Out = "$EmuRoot/asio/emusbk_asio.dll" }
    @{ Sel = $Panel; Name = 'panel';     Dir = "$EmuRoot/panel"
       Out = "$EmuRoot/panel/emusbk_panel.exe" }
    # Packaged in the suite's setup since 2026-12-09 (its own retired).
    @{ Sel = $Netplay; Name = 'netplay'; Dir = "$EmuRoot/netplayd"
       Out = "$EmuRoot/netplayd/emusbk_netplayd.exe" }
)

# ----------------------------------------------------------------------
# -Clean: remove build outputs and stop.
# ----------------------------------------------------------------------
if ($Clean) {
    Write-EmuHead 'Cleaning build outputs'
    $kdirs = @()
    if ($Sys)    { $kdirs += "$EmuRoot/kernel/transport" }
    if ($Bridge) { $kdirs += "$EmuRoot/kernel/bridge" }
    if ($kdirs) {
        foreach ($d in $kdirs) {
            foreach ($arch in 'x64','ARM64') {
                $p = Join-Path $d $arch
                if (Test-Path $p) {
                    Write-EmuStep "removing $p"
                    Remove-Item $p -Recurse -Force
                }
            }
        }
    }
    if ($Asio) {
        Write-EmuStep 'asio: emusbk_asio.dll + intermediates'
        Remove-EmuBuildLeftovers -Path "$EmuRoot/asio" -Outputs 'emusbk_asio.dll'
    }
    if ($Panel) {
        Write-EmuStep 'panel: emusbk_panel.exe + intermediates'
        Remove-EmuBuildLeftovers -Path "$EmuRoot/panel" `
            -Outputs 'emusbk_panel.exe','emusbk_bridgedev.exe','emusbk_hubd.exe','emusbk_asiohelper.exe'
    }
    if ($Netplay) {
        Write-EmuStep 'netplay: emusbk_netplayd.exe + intermediates'
        Remove-EmuBuildLeftovers -Path "$EmuRoot/netplayd" `
            -Outputs 'emusbk_netplayd.exe','emusbk_asiohelper.exe'
    }
    Write-Host ''
    Write-EmuOk 'clean complete'
    return
}

# ----------------------------------------------------------------------
# Build.
# ----------------------------------------------------------------------
Write-EmuHead "Building selected components [$variant]"
if ($Rebuild) { Write-EmuStep '-Rebuild: ignoring the already-built check' }
Write-Host ''

$built = @()
foreach ($c in $components) {
    if (-not $c.Sel) {
        Write-EmuStep "$($c.Name): skipped (not selected)"
        continue
    }
    if (-not $Rebuild -and (Test-Path $c.Out)) {
        Write-EmuStep "$($c.Name): SKIP - already built"
        $built += $c
        continue
    }

    $argv = @{}
    if ($Debug) { $argv['Debug'] = $true }
    # The two DRIVER builds take -Rebuild (msbuild is incremental: without
    # it, -Rebuild here left the transport's objects in place - the comment
    # said "rebuild every time anyway", which was true only of the cl-based
    # user-mode builds). Those still rebuild every time.
    if ($Rebuild -and ($c.Name -eq 'bridge' -or $c.Name -eq 'transport')) { $argv['Rebuild'] = $true }

    & (Join-Path $c.Dir 'build.ps1') @argv
    if (-not (Test-Path $c.Out)) {
        throw "$($c.Name): build reported success but $($c.Out) is missing"
    }
    $built += $c
    Write-Host ''
}

Write-EmuHead "Ready [$variant]"
foreach ($c in $built) {
    $shown = [IO.Path]::GetFullPath($c.Out)      # one slash style, not two
    Write-EmuStep "$($c.Name.PadRight(10)) $shown"
}
Write-Host ''

if ($Pkg) {
    # Its own banner, checks and result line. A throw there (a missing
    # output, a debug binary, ISCC failing) ends this script with it.
    & (Join-Path $EmuRoot 'installer/build-installer.ps1')
    return
}

$hint = if ($Debug) { 'install.ps1 -Debug' } else { 'install.ps1' }
Write-EmuStep "next: $hint   (elevated)"
# The other thing a build is for, and the one this used to leave unsaid:
# this script never makes the packaged installer.
if (-not $Debug) { Write-EmuStep '  or: build.ps1 -Pkg   (package the setup exe; no elevation)' }
