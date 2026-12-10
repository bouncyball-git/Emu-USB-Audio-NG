# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# installer/setup-actions.ps1 - runs INSIDE the setup exe, on the machine
# being installed; never run it by hand. The packaged installer
# (emusbk.iss) starts it at four moments, below.
#
# WINDOWS POWERSHELL 5.1, started by Inno Setup as
#     powershell.exe -NoProfile -ExecutionPolicy Bypass -File setup-actions.ps1 ...
# from {app}\setup, beside EmuSetup.psm1. Every step is a function of that
# module, shared with the development scripts (install.ps1 and friends) -
# this file only decides WHICH steps, from what the wizard chose. It never
# holds install logic of its own: a second copy would drift from the one
# that carries the lessons.
#
#   -Action Prepare     before Inno copies files: stop the hub service, the
#                       panel and the Netplay, which hold the deployed files
#                       open (the hub and the Netplay through the ASIO
#                       helper they start, too).
#   -Action Install     after the copy, ELEVATED, by COMPONENT (emusbk.iss,
#                       [Components]; owner, 2026-12-09):
#                         -Emu      the factory E-MU driver's removal and
#                                   the transport driver
#                         -Bridge   the bridge driver
#                         -Emu or -Bridge: the driver certificate
#                         -Core     the ASIO registration (or its removal),
#                                   the hub's firewall rule (or its removal)
#                         -Netplay  the Netplay's firewall rule
#                       A component NOT chosen that is here from before is
#                       taken out - its driver, entries, rules and files -
#                       so unticking one on a repair removes it.
#   -Action UserSetup   after Install, as the ORIGINAL user (Inno's
#                       ExecAsOriginalUser): with -Core the hub service's
#                       logon entry in THAT user's HKCU, and starting the
#                       service; with -NetplayAutostart the Netplay's own.
#   -Action Uninstall   before Inno deletes files, ELEVATED: everything
#                       Install did, in reverse, whatever was chosen.
#                       -RemoveSettings 1 also deletes the configuration
#                       (slots, names, routing, mixer, presets; the Netplay's
#                       port and allowed computers) for every user. Run by
#                       the uninstaller - or by the maintenance page, which
#                       then tells the uninstaller so (/ACTIONSDONE=1).
#
# And from the MAINTENANCE page (a setup run where the suite is already
# installed), run from setup's temporary copy against the installed app:
#
#   -Action RemoveBridge       ELEVATED: the bridge driver, its nodes and
#                              audio endpoints (Uninstall-EmuBridge). Its
#                              slots stay; the suite hides them.
#   -Action RemoveBridgeSlots  ELEVATED: the bridge endpoints themselves,
#                              after `emusbk_hubd.exe --purge-bridge-routing`
#                              ran as the user (their routing).
#   (RemoveBridge leaves setup\restart-panel when it stopped a panel; setup
#   starts it again, as the user, once the hub is back.)
#
# Exit code 0 = done, 1 = failed (the log says why). The log is a
# transcript of everything printed, written to -Log.
param(
    [Parameter(Mandatory)][ValidateSet('Prepare','Install','UserSetup','Uninstall',
                                       'RemoveBridge','RemoveBridgeSlots')]
    [string]$Action,
    [string]$App = '',
    # The components (emusbk.iss). The defaults are the suite before them -
    # routing and the E-MU driver - for a caller that names none.
    [int]$Core = 1,
    [int]$Emu = 1,
    [int]$Bridge = 0,
    [int]$Netplay = 0,
    [int]$Asio = 1,
    # The hub's firewall rule (task "firewall"): every network, private and
    # domain ones only, or none.
    [ValidateSet('any','private','off')][string]$Firewall = 'off',
    # The Netplay's (task "netfirewall"), the same three.
    [ValidateSet('any','private','off')][string]$NetplayFirewall = 'off',
    # UserSetup: the Netplay starts at logon (task "autostart", or an
    # earlier Netplay setup's choice carried over).
    [int]$NetplayAutostart = 0,
    [int]$RemoveSettings = 0,
    [string]$Log = ''
)

$ErrorActionPreference = 'Stop'

# WINDOWS POWERSHELL'S OWN MODULES, FIRST THING. A setup started from a
# PowerShell 7 prompt passes 7's PSModulePath down to this 5.1 process, and
# 5.1 then auto-loads 7's Microsoft.PowerShell.Security - which fails
# ("The member AuditToString is already present"), so the Cert: drive never
# exists and the certificate step dies. Measured 2026-10-15 on the first
# packaged install. Rebuilt from what 5.1 itself would use.
$env:PSModulePath = (@("$PSHOME\Modules",
                       (Join-Path $env:ProgramFiles 'WindowsPowerShell\Modules'),
                       [Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')) |
                     Where-Object { $_ }) -join ';'

Import-Module (Join-Path $PSScriptRoot 'EmuSetup.psm1') -Force
if (-not $App) { $App = Get-EmuDeployDir }

# The setup's progress bar follows these: "@@progress <percent of this action
# done> <what is happening now>", read line by line as they are printed
# (emusbk.iss, ExecAndLogOutput). Its other indented lines are shown under
# the status as the detail. Plain output, so they are in the log too.
function Write-SetupProgress([int]$Percent, [string]$What) {
    Write-Host "@@progress $Percent $What"
}

if ($Log) {
    $dir = Split-Path $Log
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
    try { Start-Transcript -Path $Log -Append | Out-Null } catch { }
}

# Is OUR transport driver here - its service (either name it has had) or
# its package? Removal is asked only then: Uninstall-EmuTransport removes
# the device records of every E-MU box, and on a computer where the boxes
# run on the factory driver (one that took only routing or the Netplay)
# that would be theirs.
function Test-SetupTransportPresent {
    (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk_usb') -or
    (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk') -or
    (@(Get-EmuTransportPackages).Count -gt 0)
}

# The files of a component not chosen, here from an earlier install: Inno
# never deletes those itself. Called AFTER the component's own removal step,
# which may still need them (the DLL to unregister, the node helper). One
# that cannot go (a DAW holding the DLL) is told and left: what made it
# work is gone already, and the uninstaller takes it later.
function Remove-SetupFiles([string[]]$Names) {
    foreach ($n in $Names) {
        $p = Join-Path $App $n
        if (-not (Test-Path -LiteralPath $p)) { continue }
        Write-EmuStep "removing $p (not chosen)"
        try { Remove-Item -LiteralPath $p -Recurse -Force -ErrorAction Stop }
        catch { Write-EmuWarn "  could not remove it: $($_.Exception.Message)" }
    }
}

$code = 0
$bridgeFailed = $false
$factoryFailed = $false
try {
    Write-EmuHead "E-mu USB Audio NG setup: $Action ($(Get-Date -Format 'yyyy-MM-dd HH:mm:ss'))"
    $drivers = Join-Path $App 'drivers'
    $helper  = Join-Path $App 'emusbk_bridgedev.exe'
    $dll     = Join-Path $App 'emusbk_asio.dll'
    $hubExe  = Join-Path $App 'emusbk_hubd.exe'
    $npExe   = Join-Path $App 'emusbk_netplayd.exe'

    switch ($Action) {
        'Prepare' {
            # The files about to be overwritten are held open by these: the
            # hub service (its exe), the tray panel (its exe and the DLL)
            # and the Netplay (its exe); the hub and the Netplay also by the
            # ASIO helper each may have started, which ends with them (a job
            # object). Anything else holding the DLL - a DAW - is Inno's
            # Restart Manager page, which names it.
            Stop-EmuHubd  | Out-Null
            Stop-EmuPanel | Out-Null
            Stop-EmuNetplay -Exe $npExe | Out-Null
        }

        'Install' {
            Assert-EmuElevated
            Write-SetupProgress 0 'Stopping the hub service, the control panel and the Netplay...'
            Stop-EmuHubd  | Out-Null
            Stop-EmuPanel | Out-Null
            Stop-EmuNetplay -Exe $npExe | Out-Null
            # These files are the package's now: the About page names the
            # suite from setup's own record again.
            Clear-EmuDevSuiteVersion

            # The factory driver binds the same boxes and outranks ours
            # (Microsoft-signed), so it goes first, with its control panel and
            # what its own uninstaller leaves. Kept in a dated folder beside
            # the suite (deleted with it), so a mistake can be put back.
            # ONLY with the E-MU component: routing alone or the Netplay
            # never touch a box's driver.
            if ($Emu) {
                Write-Host ''
                Write-SetupProgress 2 'Looking for the factory E-MU driver...'
                $backup = Join-Path $App ("factory-backup\{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
                $factoryReboot = $false
                if (-not (Remove-EmuFactoryDriver -Backup $backup -RebootRequired ([ref]$factoryReboot))) { $factoryFailed = $true }
                # A box held open on the factory driver: setup's Finish page
                # offers the restart (NeedRestart in emusbk.iss).
                if ($factoryReboot) {
                    New-Item -ItemType File -Path (Join-Path $App 'setup\reboot-required') -Force | Out-Null
                }
            }

            Write-Host ''
            Write-EmuHead 'Kernel drivers'
            if ($Emu -or $Bridge) {
                if (-not (Test-EmuTestSigning)) {
                    # The owner's choice (2026-10-15): install anyway, and say so.
                    Write-EmuWarn 'TEST SIGNING IS OFF on this machine. The drivers are signed with'
                    Write-EmuWarn 'the project''s own certificate and will not load until it is on'
                    Write-EmuWarn '(bcdedit /set testsigning on, Secure Boot off, then reboot).'
                }
                Write-SetupProgress 5 'Installing the driver certificate...'
                Add-EmuCertificate -Cer (Join-Path $drivers 'emusbk-codesign.cer')
            } else {
                Write-EmuStep 'no driver chosen - no certificate'
            }
            if ($Emu) {
                Write-SetupProgress 10 'Installing the E-mu USB driver...'
                Install-EmuTransport -Inf (Join-Path $drivers 'transport\emusbk_usb.inf')
            } elseif (Test-SetupTransportPresent) {
                Write-SetupProgress 10 'Removing the E-mu USB driver...'
                Write-EmuStep 'E-MU driver not selected - removing the one installed earlier'
                Uninstall-EmuTransport
            } else {
                Write-EmuStep 'E-MU driver not selected'
            }

            Write-Host ''
            Write-EmuHead 'System-audio bridge'
            if ($Bridge) {
                Write-SetupProgress 40 'Installing the system-audio bridge...'
                # -CreateDefault: a machine with no bridge yet gets Bridge1,
                # so choosing the component gives a usable endpoint. One
                # that already has bridges keeps exactly those.
                $reboot = Install-EmuBridge -Inf (Join-Path $drivers 'bridge\emusbk_bridge.inf') `
                                            -Helper $helper -CreateDefault -NoHubdRestart
                if ($reboot) {
                    New-Item -ItemType File -Path (Join-Path $App 'setup\reboot-required') -Force | Out-Null
                }
                # A node that did not start is a bridge with no endpoints:
                # say so in the setup's failure box, not only in the log.
                # Not with test signing off - nothing of ours can load
                # then, and that has its own warning above. Not when a
                # reboot is pending either: the nodes then run the old
                # image until it, and are judged after it.
                if (-not $reboot -and (Test-EmuTestSigning) -and
                    -not (Test-EmuBridgeNodesStarted -Helper $helper)) {
                    $bridgeFailed = $true
                }
            } elseif ((Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk_bridge') -or
                      @(Get-EmuBridgePackages).Count -gt 0) {
                # (Its package found by the INF's content, not by pnputil's
                # labels, which are translated on a non-English Windows -
                # Get-EmuStorePackages, audit 2 SU2.)
                # Not chosen, but here from before: unticking the component
                # removes it. The bridge SLOTS stay (names and routing), and
                # the suite hides them until the driver is back.
                Write-SetupProgress 40 'Removing the system-audio bridge...'
                Write-EmuStep 'not selected - removing the bridge driver installed earlier'
                Uninstall-EmuBridge -Helper @($helper) -NoHubdRestart
            } else {
                Write-EmuStep 'not selected'
            }

            Write-Host ''
            Write-EmuHead 'ASIO registration'
            if (-not $Core) {
                # Routing not chosen (the Netplay alone): what an earlier
                # install of it left goes - its ASIO entries (settings and
                # slot bindings kept, as an uninstall keeps them), the logon
                # entries of the hub and the panel, the hub's firewall rule.
                Write-SetupProgress 75 'Removing the routing components...'
                Write-EmuStep 'routing not selected'
                Unregister-EmuAsio -Dll @($dll)
                Remove-EmuAutostart -AllUsers
            } else {
                Write-SetupProgress 75 $(if ($Asio) { 'Registering the ASIO drivers...' }
                                         else { 'Removing the ASIO registration...' })
                if ($Asio) {
                    Register-EmuAsio -Dll $dll
                } else {
                    # The DLL stays installed (the panel and the hub use the
                    # same engine); only its ASIO entries go. Settings and
                    # slot bindings are kept.
                    Write-EmuStep 'not selected - no ASIO entries'
                    Unregister-EmuAsio -Dll @($dll)
                }
            }

            # Only a knock on the door: the hub listens while a Vaux listens,
            # the Netplay while it runs, and each one's allowed list decides
            # who connects. Not chosen, a rule goes (and the pair Windows'
            # prompt made, under the same name).
            Write-Host ''
            Write-EmuHead 'Windows Firewall'
            Write-SetupProgress 90 'Setting the firewall rules...'
            if ($Core -and $Firewall -ne 'off') {
                Set-EmuHubdFirewall -Exe $hubExe -PrivateOnly:($Firewall -eq 'private')
            } else {
                Write-EmuStep 'no rule for the hub'
                Remove-EmuHubdFirewall -Exe $hubExe
            }
            if ($Netplay -and $NetplayFirewall -ne 'off') {
                Set-EmuNetplayFirewall -Exe $npExe -PrivateOnly:($NetplayFirewall -eq 'private')
            } else {
                Write-EmuStep 'no rule for the Netplay'
                Remove-EmuNetplayFirewall -Exe $npExe
            }

            # The rest of what was not chosen. The certificate last: only
            # once no driver of ours is left to need it.
            if (-not $Netplay) { Remove-EmuNetplayAutostart -Exe $npExe }
            if (-not ($Emu -or $Bridge)) { Remove-EmuCertificate }
            Write-SetupProgress 96 'Removing the files of the parts not chosen...'
            $gone = @()
            if (-not $Core)    { $gone += 'emusbk_hubd.exe', 'emusbk_panel.exe', 'emusbk_asio.dll', 'help.html' }
            if (-not $Bridge)  { $gone += 'emusbk_bridgedev.exe', 'drivers\bridge' }
            if (-not $Emu)     { $gone += 'drivers\transport', 'setup\remove-factory-driver.ps1' }
            if (-not ($Emu -or $Bridge)) { $gone += 'drivers\emusbk-codesign.cer' }
            if (-not $Netplay) { $gone += 'emusbk_netplayd.exe' }
            # Setup refuses a choice with neither (emusbk.iss): this is a guard.
            if (-not ($Core -or $Netplay)) { $gone += 'emusbk_asiohelper.exe' }
            Remove-SetupFiles $gone
            $dd = Join-Path $App 'drivers'
            if ((Test-Path $dd) -and -not (Get-ChildItem $dd -Force)) { Remove-Item $dd -Force }

            Write-Host ''
            if ($bridgeFailed -or $factoryFailed) {
                # Everything else is installed; the exit code alone makes
                # setup show "Part of the installation did not complete".
                if ($bridgeFailed) { Write-EmuWarn 'installed, EXCEPT a bridge that did not start (above).' }
                if ($factoryFailed) { Write-EmuWarn 'installed, but part of the factory E-MU driver could not be removed (above).' }
                $code = 1
            } else {
                Write-EmuOk 'installed. The hub service is started for the signed-in user next.'
            }
        }

        'UserSetup' {
            # As the user who ran setup, so the logon entry lands in THEIR
            # HKCU even when an administrator's credentials were typed in
            # over their shoulder - and the service runs as them, which is
            # who the panel talks to.
            if ($Core) {
                Set-EmuHubdAutostart -Exe $hubExe
                Start-EmuHubd | Out-Null
            }
            # The Netplay writes its own logon entry (one writer: its tray
            # menu owns it after this). Start-Process -Wait: a GUI exe.
            if ($Netplay -and $NetplayAutostart -and (Test-Path $npExe)) {
                Write-EmuStep 'the Netplay starts at logon (its --autostart on)'
                $p = Start-Process -FilePath $npExe -ArgumentList '--autostart', 'on' -Wait -PassThru -WindowStyle Hidden
                if ($p.ExitCode -ne 0) { Write-EmuWarn "  --autostart on exit $($p.ExitCode)" }
            }
        }

        'RemoveBridge' {
            Assert-EmuElevated
            # The hub's agents hold the bridge open; the panel shows the
            # bridges and would go on showing them. Both stop; setup brings
            # the hub back (UserSetup) and the panel if one ran.
            Write-SetupProgress 0 'Stopping the control panel...'
            $panelWas = Stop-EmuPanel
            Write-Host ''
            Write-EmuHead 'System-audio bridge'
            Write-SetupProgress 10 'Removing the system-audio bridge...'
            Uninstall-EmuBridge -Helper @($helper) -NoHubdRestart
            if ($panelWas) {
                New-Item -ItemType File -Path (Join-Path $App 'setup\restart-panel') -Force | Out-Null
            }
            if (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk_bridge') {
                throw 'the emusbk_bridge service is still there after the removal'
            }
            Write-EmuOk 'the bridge is removed'
        }

        'RemoveBridgeSlots' {
            Assert-EmuElevated
            Write-EmuHead 'Bridge endpoints'
            Write-SetupProgress 0 'Removing the bridge endpoints...'
            Remove-EmuBridgeSlots
        }

        'Uninstall' {
            Assert-EmuElevated
            Write-SetupProgress 0 'Stopping the hub service, the control panel and the Netplay...'
            Stop-EmuHubd  | Out-Null
            Stop-EmuPanel | Out-Null
            Stop-EmuNetplay -Exe $npExe | Out-Null

            # Every user's logon entries: the uninstaller runs elevated and
            # the entries live in whichever hive installed them.
            Remove-EmuAutostart -AllUsers
            Remove-EmuNetplayAutostart -Exe $npExe
            # The files go; a development record must not outlive them (it
            # sits in HKLM\SOFTWARE\emusbk, which a kept-settings uninstall keeps).
            Clear-EmuDevSuiteVersion

            Write-Host ''
            Write-EmuHead 'ASIO registration'
            Write-SetupProgress 15 $(if ($RemoveSettings) { 'Removing the ASIO registration and your settings...' }
                                     else { 'Removing the ASIO registration...' })
            Unregister-EmuAsio -Dll @($dll) -Purge:([bool]$RemoveSettings)
            if ($RemoveSettings) {
                Remove-EmuNetplaySettings
            } else {
                Write-EmuStep 'settings kept (HKLM\SOFTWARE\emusbk and each user''s HKCU\Software\emusbk and \emusbk Netplay)'
            }

            Write-Host ''
            Write-EmuHead 'System-audio bridge'
            Write-SetupProgress 35 'Removing the system-audio bridge...'
            Uninstall-EmuBridge -Helper @($helper) -NoHubdRestart

            Write-Host ''
            Write-EmuHead 'Transport driver'
            Write-SetupProgress 65 'Removing the E-mu USB driver...'
            if (Test-SetupTransportPresent) { Uninstall-EmuTransport }
            else { Write-EmuStep 'not installed' }

            Write-Host ''
            Write-EmuHead 'Traces'
            Write-SetupProgress 90 'Removing the driver certificate...'
            Remove-EmuCertificate
            Remove-EmuDescriptorDumps
            Remove-EmuHubdFirewall -Exe $hubExe
            Remove-EmuNetplayFirewall -Exe $npExe
        }
    }
} catch {
    Write-EmuWarn "FAILED: $($_.Exception.Message)"
    Write-EmuWarn "  at $($_.InvocationInfo.PositionMessage)"
    $code = 1
} finally {
    if ($Log) { try { Stop-Transcript | Out-Null } catch { } }
}
exit $code
