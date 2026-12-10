# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# asio/build.ps1 - emusbk_asio.dll (the ASIO COM driver; no UI since suite
# split 5b-3 - the settings page is the control panel's).
#
#   build.ps1           prod  - logging stripped to ((void)0). Deployed.
#   build.ps1 -Debug    debug - EMU_DEBUG=1, every OutputDebugStringA line
#                               compiles in, full symbols. Prod is stripped
#                               (no symbols, no PDB record, /Brepro).
#   build.ps1 -NoOpt    /Od, for stepping through under a debugger
#
# Flags come from Get-EmuBuildFlags in Emu.psm1 - the one list every
# user-mode binary shares. Only what is specific to this DLL is added here.
param([switch]$Debug, [switch]$NoOpt, [switch]$Prod, [switch]$Analyze)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    $variant = if ($Debug) { 'debug' } else { 'prod' }
    $flags   = Get-EmuBuildFlags -Debug:$Debug -NoOpt:$NoOpt -Cpp -Analyze:$Analyze

    Invoke-EmuRc -Rc 'emusbk_asio.rc' -Out 'emusbk_asio.res' -DebugBuild:$Debug

    # No ISOLATION_AWARE_ENABLED and no Common Controls manifest since
    # suite split 5b-3: they themed the settings dialog, which is the
    # control panel's now. The DLL creates no window.
    $cl = $flags.Cl + @('/LD')

    # Sources and libraries come from Get-EmuSources, which build-asan.ps1
    # reads too: the instrumented DLL has to be the same code. The shared
    # static libraries are built with the variant's flags, not the DLL's
    # own additions (Invoke-EmuLibs).
    $src  = Get-EmuSources -Component ASIO
    $libs = @(Invoke-EmuLibs -Names $src.Shared -ClFlags $flags.Cl -Dir 'lib')

    Invoke-EmuCl -Label "emusbk_asio.dll [$variant]" -Out 'emusbk_asio.dll' `
        -ClFlags $cl `
        -Sources ($src.Sources + 'emusbk_asio.res') `
        -LinkFlags ($flags.Link + @('/SUBSYSTEM:WINDOWS','/DLL','/DEF:emusbk_asio.def')) `
        -Libs ($src.Libs + $libs)
}
finally { Pop-Location }

Write-Host ''
Write-EmuStep "version $(Get-EmuVersion ASIO) [$variant]"
Write-EmuStep 'register with: install.ps1 -Asio   (elevated)'
