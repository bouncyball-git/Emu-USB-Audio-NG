# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# install.ps1 [-Debug]  - called by the root install.ps1 (elevated).
# Release is the default; -Debug deploys the Debug build.
#
# Dev deploy of the bridge driver: remove every existing bridge node,
# re-stage the freshly built package, then re-create one node per
# bridge SLOT (HKLM\SOFTWARE\emusbk\VirtualSlots\<i>, Kind=1) through
# the same helper the panel uses. With no bridge slots at all, NOTHING
# is created unless -Gate is passed.
#
# -Gate makes one unnamed node so the ioprobe gates have something to
# open with no endpoints configured. It used to happen automatically,
# which was fine while the bridge was opt-in and only developers ever
# installed it. The bridge now installs BY DEFAULT, so that placeholder
# would put a nameless "Emusbk Audio" device carrying no endpoints into
# Device Manager on every fresh machine - clutter the user cannot
# explain and did not ask for. A developer who wants one runs this with
# -Gate, or `emusbk_bridgedev.exe create ""` directly.
#
# -NoHubdRestart leaves the hub service stopped at the end. The root
# install.ps1 passes it when a later step deploys over the service anyway
# and starts it itself once the new files are in place.
#
# The work is Install-EmuBridge in EmuSetup.psm1, shared with the packaged
# installer - including why the hub service is stopped FIRST (its agents
# hold the control device open, which pins the old image in memory).
param([switch]$Debug, [switch]$Prod, [switch]$Gate, [switch]$NoHubdRestart)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force

$config = if ($Debug) { 'Debug' } else { 'Release' }
$inf    = Join-Path $PSScriptRoot "x64\$config\emusbk_bridge\emusbk_bridge.inf"
$helper = Join-Path $PSScriptRoot '..\..\panel\emusbk_bridgedev.exe'

if (-not (Test-Path $inf))    { throw "build first: $inf not found" }
if (-not (Test-Path $helper)) { throw "build the panel first: $helper not found" }

$reboot = Install-EmuBridge -Inf $inf -Helper $helper -Gate:$Gate -NoHubdRestart:$NoHubdRestart
# Warns, with the driver's own load record, for a node that did not start
# (Test-EmuBridgeNodesStarted). Not while a reboot is pending: the nodes
# run the old image until then.
if (-not $reboot) { Test-EmuBridgeNodesStarted -Helper $helper | Out-Null }
