# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# secure-crt.ps1 - every secure-CRT copy/format call that can ABORT.
#
# Why this exists
# ---------------
# strcpy_s, wcsncpy_s, swprintf_s and friends do not truncate on overflow:
# they call the invalid-parameter handler, which kills the process - and
# in this project the process is a DAW. Three of them did exactly that
# before the rule was written. The
# safe forms are the _TRUNCATE ones (wcsncpy_s(dst, n, src, _TRUNCATE),
# _snwprintf_s(dst, n, _TRUNCATE, ...)) or a plain snprintf/swprintf with
# a size. This script lists every call that is not one of those, so the
# rule can be checked instead of remembered (2026-09-04 audit, process item 2).
#
# A call is parsed as a whole - the argument list across lines, balanced
# parentheses - because the interesting argument is often on the next
# line, and a per-line grep counted 226 where there are far fewer.
#
# Classification of a call WITHOUT _TRUNCATE:
#   literal   the source (copy/cat) or the format (printf) is a string
#             literal with no %s/%ls - bounded by what is written in the
#             source; can only abort if the literal outgrows the buffer,
#             which a reader can see
#   REVIEW    anything else: a variable source, or a format with a
#             string conversion - bounded only if the caller proves it
#
# Usage:
#   secure-crt.ps1                 list, with per-file counts and the REVIEW set
#   secure-crt.ps1 -All            also list the literal ones
#   secure-crt.ps1 -Baseline F     write the REVIEW set (normalised) to F
#   secure-crt.ps1 -Check F        exit 1 if a REVIEW call is not in F
#
# Entries are normalised (file, function name, the call's text without
# whitespace) so a line number moving does not count as a new finding.

param(
    [switch]$All,
    [string]$Baseline,
    [string]$Check
)

$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }

$files = @()
$RepoRoot = Split-Path $EmuRoot
foreach ($d in 'windows/asio', 'engine', 'windows/panel') {
    $files += Get-ChildItem (Join-Path $RepoRoot $d) -Include *.c, *.cpp, *.h -Recurse -File
}

$fnRe = '\b(?:str|wcs)n?(?:cpy|cat)_s\s*\(|\b(?:_v?sn?w?printf|sw?printf|_vsn?wprintf|_snwprintf)_s\s*\('
$strConv = '%[-+ #0-9.*]*(?:l|h|w|ll|I32|I64)?[sSZ]'

$found = @()
foreach ($f in $files) {
    $text = Get-Content $f.FullName -Raw
    if (-not $text) { continue }
    $m = [regex]::Matches($text, $fnRe)
    foreach ($hit in $m) {
        # walk to the matching ')'
        $i = $hit.Index + $hit.Length      # just past '('
        $depth = 1; $inStr = $false; $quote = ''
        while ($i -lt $text.Length -and $depth -gt 0) {
            $c = $text[$i]
            if ($inStr) {
                if ($c -eq '\') { $i++ }
                elseif ($c -eq $quote) { $inStr = $false }
            } else {
                if ($c -eq '"' -or $c -eq "'") { $inStr = $true; $quote = $c }
                elseif ($c -eq '(') { $depth++ }
                elseif ($c -eq ')') { $depth-- }
            }
            $i++
        }
        $call = $text.Substring($hit.Index, $i - $hit.Index)
        $line = ($text.Substring(0, $hit.Index) -split "`n").Count
        $fn   = ($hit.Value -replace '\s*\($', '')
        if ($call -match '_TRUNCATE') { continue }
        # A DEFINITION, not a call: the Mac side of engine/emusbk_os.h
        # provides these functions (truncating, by construction) for the
        # shared code. The line starts with the definition's own keyword.
        $lineStart = $text.LastIndexOf("`n", $hit.Index) + 1
        $lineText  = $text.Substring($lineStart, $hit.Index - $lineStart)
        if ($lineText -match '^\s*(EMU_INLINE|static|#define)\b') { continue }

        # split the top-level arguments
        $args = @(); $cur = ''; $depth = 0; $inStr = $false
        $body = $call.Substring($hit.Length, $call.Length - $hit.Length - 1)
        for ($k = 0; $k -lt $body.Length; $k++) {
            $c = $body[$k]
            if ($inStr) { $cur += $c; if ($c -eq '\') { $k++; $cur += $body[$k] } elseif ($c -eq $quote) { $inStr = $false }; continue }
            if ($c -eq '"' -or $c -eq "'") { $inStr = $true; $quote = $c; $cur += $c; continue }
            if ($c -eq '(' -or $c -eq '[' -or $c -eq '{') { $depth++ }
            if ($c -eq ')' -or $c -eq ']' -or $c -eq '}') { $depth-- }
            if ($c -eq ',' -and $depth -eq 0) { $args += $cur.Trim(); $cur = ''; continue }
            $cur += $c
        }
        if ($cur.Trim()) { $args += $cur.Trim() }

        $isPrintf = $fn -match 'printf'
        $class = 'REVIEW'
        if ($isPrintf) {
            # format is the 3rd arg (dst, size, fmt) for the *_s family
            $fmt = if ($args.Count -ge 3) { $args[2] } else { '' }
            if ($fmt -match '^L?"' -and $fmt -notmatch $strConv) { $class = 'literal' }
        } else {
            # source is the 3rd arg (dst, size, src); a 2-arg template
            # form (dst, src) puts it 2nd
            $src = if ($args.Count -ge 3) { $args[2] } elseif ($args.Count -eq 2) { $args[1] } else { '' }
            if ($src -match '^L?"') { $class = 'literal' }
        }
        $rel  = $f.FullName.Substring($RepoRoot.Length + 1) -replace '\\', '/'
        $norm = ($call -replace '\s+', '')
        $found += [pscustomobject]@{
            File = $rel; Line = $line; Fn = $fn; Class = $class
            Call = ($call -replace '\s+', ' ')
            Key  = "$rel|$fn|$norm"
        }
    }
}

$review  = @($found | Where-Object { $_.Class -eq 'REVIEW' })
$literal = @($found | Where-Object { $_.Class -eq 'literal' })

if ($Check) {
    $base = @{}
    if (Test-Path $Check) { Get-Content $Check | ForEach-Object { if ($_) { $base[$_] = $true } } }
    $new = @($review | Where-Object { -not $base.ContainsKey($_.Key) })
    if ($new.Count -gt 0) {
        Write-Host "NEW secure-CRT calls without _TRUNCATE (not in $Check):" -ForegroundColor Red
        $new | ForEach-Object { Write-Host ("  {0}:{1}  {2}" -f $_.File, $_.Line, $_.Call) }
        exit 1
    }
    Write-Host ("secure-crt: {0} REVIEW call(s), all in the baseline; {1} literal" -f $review.Count, $literal.Count) -ForegroundColor Green
    exit 0
}

if ($Baseline) {
    $review | ForEach-Object { $_.Key } | Sort-Object -Unique | Set-Content $Baseline -Encoding UTF8
    Write-Host ("wrote {0} REVIEW entries to {1}" -f $review.Count, $Baseline)
}

Write-Host ("secure-CRT copy/format calls without _TRUNCATE: {0}  (REVIEW {1}, literal {2})" -f $found.Count, $review.Count, $literal.Count)
Write-Host ""
Write-Host "per file (REVIEW / literal):"
$found | Group-Object File | Sort-Object { -$_.Count } | ForEach-Object {
    $r = @($_.Group | Where-Object { $_.Class -eq 'REVIEW' }).Count
    Write-Host ("  {0,-40} {1,3} / {2,3}" -f $_.Name, $r, ($_.Count - $r))
}
Write-Host ""
Write-Host "REVIEW:"
$review | Sort-Object File, Line | ForEach-Object {
    Write-Host ("  {0}:{1}  {2}" -f $_.File, $_.Line, ($_.Call.Substring(0, [Math]::Min(150, $_.Call.Length))))
}
if ($All) {
    Write-Host ""
    Write-Host "literal:"
    $literal | Sort-Object File, Line | ForEach-Object {
        Write-Host ("  {0}:{1}  {2}" -f $_.File, $_.Line, ($_.Call.Substring(0, [Math]::Min(120, $_.Call.Length))))
    }
}
