# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# inspect.ps1 - build wav_inspect and run it over cap.wav.
#
# NOTE wav_inspect is STEREO-only. A 4-channel capture needs a 12-byte
# stride, so reading one with this reports nonsense rather than failing.
param([string]$Wav = 'cap.wav')

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    Invoke-EmuCl -Out 'wav_inspect.exe' -Sources 'wav_inspect.c' -ClFlags '/O2'
    if (-not (Test-Path $Wav)) { throw "not found: $Wav" }
    Write-Host ''
    & (Join-Path $PSScriptRoot 'wav_inspect.exe') (Join-Path $PSScriptRoot $Wav)
}
finally { Pop-Location }
