# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# panel/build-asan.ps1 - AddressSanitizer build of emusbk_panel.exe.
#
# Output goes to asan\emusbk_panel.exe, deliberately OUT of the normal
# output path so install.ps1 can never deploy an instrumented exe.
#
# SCOPE: this instruments the panel's own code and the libraries linked
# into it. NOT the hub, mixer and virtuals: the hub runs in the hub
# service and the virtuals in emusbk_asio.dll, neither of which the panel
# loads. For those, build asio/build-asan.ps1 and drive it through
# asiohost, and the hub through hubhost.
#
# TRAP, and it cost an hour: ASan splits ASAN_OPTIONS on ':', so a
# log_path with a drive letter aborts the process before main with
#     AddressSanitizer: ERROR: expected '=' in ASAN_OPTIONS
# A GUI app has no console, so that message vanishes and it looks exactly
# like the panel refusing to start. Use a RELATIVE log path:
#     cd panel\asan
#     $env:ASAN_OPTIONS = 'log_path=report'
#     .\emusbk_panel.exe          -> findings land in asan\report.<pid>
param()

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

Push-Location $PSScriptRoot
try {
    if (-not (Test-Path 'asan')) { New-Item -ItemType Directory 'asan' | Out-Null }

    Invoke-EmuRc -Rc 'emusbk_panel.rc' -Out 'asan/emusbk_panel.res'

    # The SAME sources and libraries the shipping panel is built from.
    $src = Get-EmuSources -Component PANEL
    # The shared static libraries, instrumented the same way.
    $base = @('/W4','/Zi','/utf-8','/Od','/fsanitize=address')
    $libs = @(Invoke-EmuLibs -Names $src.Shared -ClFlags $base -Dir 'asan/lib')

    Invoke-EmuCl -Label 'emusbk_panel.exe [ASAN]' -Out 'asan/emusbk_panel.exe' `
        -ClFlags ($base + @('/EHsc','/D_UNICODE','/DUNICODE',
                            '/Fo:asan/','/Fd:asan/emusbk_panel.pdb')) `
        -Sources ($src.Sources + 'asan/emusbk_panel.res') `
        -LinkFlags '/SUBSYSTEM:WINDOWS','/ENTRY:wWinMainCRTStartup' `
        -Libs ($src.Libs + $libs)
}
finally { Pop-Location }

Write-Host ''
Write-EmuWarn 'instrumented - NOT deployable. install.ps1 never looks in asan\.'
Write-EmuStep "use a RELATIVE ASAN_OPTIONS log_path - see this script's header."
