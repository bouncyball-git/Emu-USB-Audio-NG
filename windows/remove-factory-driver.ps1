# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# remove-factory-driver.ps1 - remove the factory E-MU USB driver and its
# control panel, with everything their own uninstaller leaves behind.
# Needs administrator rights: started without them, it asks (UAC) and runs
# itself again elevated. Needs EmuSetup.psm1 beside it (as in windows/ of
# the repository, and in the installed suite's setup folder).
#
#   remove-factory-driver.ps1                remove it all, keeping a copy
#                                            (below)
#   remove-factory-driver.ps1 -WhatIf        only list what would go
#   remove-factory-driver.ps1 -Backup <dir>  keep the copy there instead
#   remove-factory-driver.ps1 -NoBackup      keep no copy
#   remove-factory-driver.ps1 -Pause         wait for Enter before closing
#                                            (the Start menu shortcut: its
#                                            window would close at once)
#
# The same step setup runs before it installs our driver (Install, and
# Repair): this file only says where the copy goes - the logic is
# Remove-EmuFactoryDriver in EmuSetup.psm1, one copy for both. It covers
# every Windows release Creative put out (1.30.07, the 1.40 beta, the 0204
# CD's 1.2.0.29, and the bare driver package), installed or already
# uninstalled by their own uninstaller; see CLAUDE2.md, installer item 8.
#
# The copy: files and folders moved under it by their full path, registry
# keys as .reg files, the driver package exported, the certificate saved -
# so a mistake can be put back. By default under the installed suite's
# factory-backup\<date-time> (as setup's, deleted with the suite) when run
# from there, else under %ProgramData%\EmuFactoryDriverBackup\<date-time>.
#
# Of running programs it stops only the factory ones (its control panel and
# its emaudsv service). A box some program holds open - an ASIO host on the
# factory driver - goes at the next restart, and it says so; close audio
# programs first to avoid that.
#
# Exit code 0 = removed (or nothing was there), 1 = a step failed,
# 3010 = removed, a restart finishes it.
param(
    [switch]$WhatIf,
    [string]$Backup = '',
    [switch]$NoBackup,
    [switch]$Pause
)

# The same switches, for running this file again (elevated, or under 5.1).
function Get-OwnArguments {
    $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"")
    if ($WhatIf)   { $a += '-WhatIf' }
    if ($Backup)   { $a += @('-Backup', "`"$Backup`"") }
    if ($NoBackup) { $a += '-NoBackup' }
    if ($Pause)    { $a += '-Pause' }
    return $a
}

function Exit-Script([int]$Code) {
    if ($Pause) {
        Write-Host ''
        Read-Host 'Press Enter to close' | Out-Null
    }
    exit $Code
}

# Windows PowerShell 5.1, which every machine has and the module is written
# for. Started from PowerShell 7, hand over to it.
$ps51 = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
if ($PSVersionTable.PSEdition -eq 'Core') {
    $p = Start-Process $ps51 -ArgumentList (Get-OwnArguments) -NoNewWindow -Wait -PassThru
    exit $p.ExitCode
}

# Not elevated (the Start menu shortcut): ask once, and hand over to the
# elevated copy - which pauses in its own window when -Pause is given.
$me = New-Object Security.Principal.WindowsPrincipal ([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    try {
        $p = Start-Process $ps51 -ArgumentList (Get-OwnArguments) -Verb RunAs -Wait -PassThru
        exit $p.ExitCode
    } catch {
        Write-Host 'Removing the factory E-MU driver needs administrator rights, and they were not given.'
        Exit-Script 1
    }
}

$ErrorActionPreference = 'Stop'

# 5.1's own modules: a 5.1 started from a PowerShell 7 prompt inherits 7's
# PSModulePath and then loads 7's Microsoft.PowerShell.Security, which
# fails - no Cert: drive, no certificate step (installer/setup-actions.ps1).
$env:PSModulePath = (@("$PSHOME\Modules",
                       (Join-Path $env:ProgramFiles 'WindowsPowerShell\Modules'),
                       [Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')) |
                     Where-Object { $_ }) -join ';'

Import-Module (Join-Path $PSScriptRoot 'EmuSetup.psm1') -Force

Assert-EmuElevated
Write-EmuHead 'Factory E-MU driver removal'

if ($WhatIf) {
    Remove-EmuFactoryDriver -WhatIf | Out-Null
    Exit-Script 0
}

if ($NoBackup) { $Backup = '' }
elseif (-not $Backup) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $app = Split-Path $PSScriptRoot
    if ((Split-Path -Leaf $PSScriptRoot) -eq 'setup' -and (Test-Path -LiteralPath (Join-Path $app 'emusbk_panel.exe'))) {
        $Backup = Join-Path $app "factory-backup\$stamp"
    } else {
        $Backup = Join-Path $env:ProgramData "EmuFactoryDriverBackup\$stamp"
    }
}
$reboot = $false
$ok = Remove-EmuFactoryDriver -Backup $Backup -RebootRequired ([ref]$reboot)

# A box still connected now has no driver at all (Device Manager: code 28)
# until one is installed - ours, or the factory one again.
if (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match '^USB\\VID_041E&PID_3F(02|04|0A|19)&MI_00\\' -and $_.Status -ne 'OK' }) {
    Write-EmuStep 'a connected E-MU box now has no driver until one is installed'
}
if (-not $ok) { Exit-Script 1 }
if ($reboot) { Exit-Script 3010 }
Exit-Script 0
