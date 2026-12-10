# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# make-icon.ps1 - emusbk_netplayd.ico from emusbk_netplayd_icon.svg.
#
# Each size is drawn from the vector by windows/panel/render-icon.ps1 (never
# scaled from another bitmap), and the frames are packed into one .ico, a
# PNG per frame - what Windows Vista and later read at every size. Run it
# again after an edit to the SVG; the .ico is committed beside it, so a
# build does not need it.
#
#   powershell.exe -STA -File make-icon.ps1
#
# WINDOWS POWERSHELL 5.1 with -STA, as render-icon.ps1 needs.
param(
    [string]$Svg = '',
    [string]$Out = ''
)
$ErrorActionPreference = 'Stop'
if (-not $Svg) { $Svg = Join-Path $PSScriptRoot 'emusbk_netplayd_icon.svg' }
if (-not $Out) { $Out = Join-Path $PSScriptRoot 'emusbk_netplayd.ico' }
$render = Join-Path $PSScriptRoot '..\panel\render-icon.ps1'
$sizes  = 16, 20, 24, 32, 40, 48, 64, 256       # the tray, the taskbar, Explorer's views

$tmp = Join-Path ([IO.Path]::GetTempPath()) ("emusbk-icon-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmp | Out-Null
try {
    $frames = @()
    foreach ($z in $sizes) {
        $png = Join-Path $tmp "$z.png"
        & $render -Svg $Svg -Out $png -Size $z
        $frames += , ([IO.File]::ReadAllBytes($png))
    }
    # ICONDIR, then one ICONDIRENTRY per frame, then the frames.
    $ms = New-Object IO.MemoryStream
    $w  = New-Object IO.BinaryWriter $ms
    $w.Write([UInt16]0); $w.Write([UInt16]1); $w.Write([UInt16]$sizes.Count)
    $offset = 6 + 16 * $sizes.Count
    for ($i = 0; $i -lt $sizes.Count; $i++) {
        $z = $sizes[$i]
        $w.Write([Byte]($z % 256)); $w.Write([Byte]($z % 256))   # 256 is written as 0
        $w.Write([Byte]0); $w.Write([Byte]0)                       # no palette, reserved
        $w.Write([UInt16]1); $w.Write([UInt16]32)                  # planes, bits per pixel
        $w.Write([UInt32]$frames[$i].Length); $w.Write([UInt32]$offset)
        $offset += $frames[$i].Length
    }
    foreach ($f in $frames) { $w.Write($f) }
    $w.Flush()
    [IO.File]::WriteAllBytes($Out, $ms.ToArray())
    Write-Host "wrote $Out ($($sizes -join ', ') px, $($ms.Length) bytes)"
} finally {
    Remove-Item -Recurse -Force $tmp
}
