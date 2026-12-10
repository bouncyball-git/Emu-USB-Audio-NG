# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# render-icon.ps1 - render the project icon (emusbk_icon.svg) to a PNG.
#
# The SVG is the icon's one source; this draws it with WPF at any size, so
# a picture of the icon is never scaled up from a bitmap. It understands
# ONLY what the icon uses - <rect> (rx/ry), <path> (fill, stroke, round
# caps and joins) and a userSpaceOnUse <linearGradient> - and refuses
# anything else, so an edit to the SVG that this would draw wrongly fails
# loudly instead. WPF's path markup is SVG's, so a path's d is used as it is.
#
#   render-icon.ps1 -Out icon.png -Size 256
#       the icon alone, Size x Size, transparent corners
#   render-icon.ps1 -Out panel.png -Width 164 -Height 314 -Size 110 -Top 60 -Background '#FFFFFF'
#       the icon at Size, centred across a Width x Height canvas, its top at
#       Top (default: centred), on Background (default: transparent)
#
# WINDOWS POWERSHELL 5.1, which runs in a single-threaded apartment, as WPF
# needs.
param(
    [Parameter(Mandatory)][string]$Out,
    [Parameter(Mandatory)][int]$Size,
    [int]$Width = 0,
    [int]$Height = 0,
    [int]$Top = -1,
    [string]$Background = '',
    [string]$Svg = ''
)
$ErrorActionPreference = 'Stop'
# Here, not as the parameter's default: started with powershell.exe -File,
# 5.1 has no $PSScriptRoot yet while it binds the parameters.
if (-not $Svg) { $Svg = Join-Path $PSScriptRoot 'emusbk_icon.svg' }
Add-Type -AssemblyName PresentationCore, WindowsBase
if ([Threading.Thread]::CurrentThread.ApartmentState -ne 'STA') {
    throw 'render-icon.ps1 needs a single-threaded apartment (Windows PowerShell 5.1, or -STA)'
}
if ($Width -le 0) { $Width = $Size }
if ($Height -le 0) { $Height = $Size }
if ($Top -lt 0) { $Top = [int](($Height - $Size) / 2) }

function Get-Num($node, [string]$name, [double]$default = 0) {
    $v = $node.GetAttribute($name)
    if ($v) { return [double]::Parse($v, [Globalization.CultureInfo]::InvariantCulture) }
    return $default
}
function Get-Color([string]$hex) {
    return [Windows.Media.ColorConverter]::ConvertFromString($hex)
}

[xml]$doc = Get-Content -LiteralPath $Svg -Raw
$svgNode = $doc.DocumentElement
$vb = $svgNode.GetAttribute('viewBox') -split '[ ,]+' | ForEach-Object { [double]::Parse($_, [Globalization.CultureInfo]::InvariantCulture) }
if ($vb.Count -ne 4) { throw "$Svg has no usable viewBox" }

# The gradients, by id.
$brushes = @{}
function Get-Brush([string]$paint) {
    if (-not $paint -or $paint -eq 'none') { return $null }
    if ($paint -match '^url\(#(.+)\)$') {
        if (-not $brushes.ContainsKey($Matches[1])) { throw "no gradient '$($Matches[1])' in $Svg" }
        return $brushes[$Matches[1]]
    }
    return New-Object Windows.Media.SolidColorBrush (Get-Color $paint)
}

$dv = New-Object Windows.Media.DrawingVisual
$dc = $dv.RenderOpen()
if ($Background) {
    $dc.DrawRectangle((New-Object Windows.Media.SolidColorBrush (Get-Color $Background)), $null,
                      (New-Object Windows.Rect 0, 0, $Width, $Height))
}
# The viewBox onto the icon's square: scale, then move to its place.
$tg = New-Object Windows.Media.TransformGroup
$tg.Children.Add((New-Object Windows.Media.TranslateTransform (-$vb[0]), (-$vb[1])))
$tg.Children.Add((New-Object Windows.Media.ScaleTransform ($Size / $vb[2]), ($Size / $vb[3])))
$tg.Children.Add((New-Object Windows.Media.TranslateTransform ([int](($Width - $Size) / 2)), $Top))
$dc.PushTransform($tg)

foreach ($n in $svgNode.ChildNodes) {
    if ($n.NodeType -ne 'Element') { continue }
    switch ($n.LocalName) {
        'defs' {
            foreach ($g in $n.ChildNodes) {
                if ($g.NodeType -ne 'Element') { continue }
                if ($g.LocalName -ne 'linearGradient' -or $g.GetAttribute('gradientUnits') -ne 'userSpaceOnUse') {
                    throw "render-icon.ps1 draws only userSpaceOnUse linearGradients, not <$($g.LocalName)>"
                }
                $stops = New-Object Windows.Media.GradientStopCollection
                foreach ($s in $g.ChildNodes) {
                    if ($s.NodeType -ne 'Element') { continue }
                    $stops.Add((New-Object Windows.Media.GradientStop (Get-Color $s.GetAttribute('stop-color')), (Get-Num $s 'offset')))
                }
                # As ONE argument: PowerShell would spread a collection over the parameters.
                $b = New-Object Windows.Media.LinearGradientBrush -ArgumentList (, $stops)
                $b.MappingMode = 'Absolute'
                $b.StartPoint = New-Object Windows.Point (Get-Num $g 'x1'), (Get-Num $g 'y1')
                $b.EndPoint = New-Object Windows.Point (Get-Num $g 'x2'), (Get-Num $g 'y2')
                $brushes[$g.GetAttribute('id')] = $b
            }
        }
        'rect' {
            $rx = Get-Num $n 'rx'
            $ry = Get-Num $n 'ry' $rx
            $dc.DrawRoundedRectangle((Get-Brush $n.GetAttribute('fill')), $null,
                (New-Object Windows.Rect (Get-Num $n 'x'), (Get-Num $n 'y'), (Get-Num $n 'width'), (Get-Num $n 'height')),
                $rx, $ry)
        }
        'path' {
            $pen = $null
            $stroke = Get-Brush $n.GetAttribute('stroke')
            if ($stroke) {
                $pen = New-Object Windows.Media.Pen $stroke, (Get-Num $n 'stroke-width' 1)
                $cap = $n.GetAttribute('stroke-linecap')
                if ($cap) {
                    $pen.StartLineCap = (Get-Culture).TextInfo.ToTitleCase($cap)
                    $pen.EndLineCap = $pen.StartLineCap
                }
                $join = $n.GetAttribute('stroke-linejoin')
                if ($join) { $pen.LineJoin = (Get-Culture).TextInfo.ToTitleCase($join) }
            }
            $fill = $n.GetAttribute('fill')
            if (-not $fill) { $fill = '#000000' }      # SVG's default fill
            $dc.DrawGeometry((Get-Brush $fill), $pen, [Windows.Media.Geometry]::Parse($n.GetAttribute('d')))
        }
        default { throw "render-icon.ps1 does not draw <$($n.LocalName)>: extend it, or keep the icon to rect, path and linearGradient" }
    }
}
$dc.Pop()
$dc.Close()

$bmp = New-Object Windows.Media.Imaging.RenderTargetBitmap $Width, $Height, 96, 96, ([Windows.Media.PixelFormats]::Pbgra32)
$bmp.Render($dv)
$enc = New-Object Windows.Media.Imaging.PngBitmapEncoder
$enc.Frames.Add([Windows.Media.Imaging.BitmapFrame]::Create($bmp))
$dir = Split-Path -Parent ([IO.Path]::GetFullPath($Out))
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
$fs = [IO.File]::Create([IO.Path]::GetFullPath($Out))
try { $enc.Save($fs) } finally { $fs.Close() }
