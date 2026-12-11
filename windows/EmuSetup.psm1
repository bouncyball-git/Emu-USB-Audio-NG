# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

<#
  EmuSetup.psm1 - the INSTALL-TIME half of the plumbing: every step that
  puts the suite on a machine or takes it off, written ONCE and called by
  both the development scripts (install.ps1, uninstall.ps1 and the
  per-component ones) and the packaged installer (installer/setup-actions.ps1).

  The steps carry lessons that each cost a session - the transport's
  byte-identical skip (a rebind is a POWER EVENT for a bus-powered box),
  the bridge's stale-SCM-service clear, the SYSTEM-owned Wdf key, the ASIO
  slot ownership check, starting the hub through Explorer. A second copy
  in the installer would drift from these, so there is none: the dev
  scripts only work out WHERE the files are, and call in here.

  WINDOWS POWERSHELL 5.1, deliberately. The installer runs this on a
  machine that has only what Windows ships, and that is 5.1, not 7. So:

    - Join-Path takes ONE child here (5.1 has no -AdditionalChildPath);
    - no ternary, no ??, no && / || between pipelines;
    - native tools whose stderr is captured go through Invoke-EmuNative.
      In 5.1, `exe 2>&1` turns every stderr line into an ErrorRecord, and
      under ErrorActionPreference=Stop the first one is a terminating
      error - pnputil and sc.exe would abort an install by complaining.

  Emu.psm1 (the build half) imports this and re-exports it, so every dev
  script that only imports Emu.psm1 keeps working unchanged.
#>

# Not Set-StrictMode Latest, unlike Emu.psm1: several steps read registry
# values that are legitimately absent (a slot written before Kind existed
# has no Kind), and under strict mode reading an absent property throws.
Set-StrictMode -Off

# Every E-mu model the transport binds, by PID - one definition.
$script:EmuUsbIdPattern  = 'USB\\VID_041E.PID_(3F02|3F04|3F0A|3F19)'
$script:EmuUsbFnPattern  = 'USB\\VID_041E&PID_(3F02|3F04|3F0A|3F19)&MI_00'
$script:EmuCertSubject   = 'CN=Emu USB Audio Opensource Project'
$script:EmuRunKey        = 'Software\Microsoft\Windows\CurrentVersion\Run'
$script:EmuRunHubd       = 'emusbk Hub Service'
# The panel's own logon entry. The value NAME stays lower-case "emusbk":
# it is a registry value name, not a display string, and renaming it would
# orphan what is already there (kRunValueName in emusbk_panel.c).
$script:EmuRunPanel      = 'emusbk Control Panel'
# The Netplay's logon entry (EMUNET_NETPLAY_RUN_VALUE_W, net/emusbk_netplay_id.h)
# and its settings key (EMUNET_NETPLAY_REG_KEY_W): the program writes both
# itself; setup only removes them.
$script:EmuRunNetplay    = 'emusbk Netplay'
$script:EmuNetplayKey    = 'Software\emusbk Netplay'

# ---------------------------------------------------------------------
# Output
# ---------------------------------------------------------------------

function Write-EmuHead {
    param([Parameter(Mandatory)][string]$Text)
    Write-Host "=== $Text ===" -ForegroundColor Cyan
}

function Write-EmuStep {
    param([Parameter(Mandatory)][AllowEmptyString()][string]$Text)
    Write-Host "  $Text"
}

function Write-EmuOk {
    param([Parameter(Mandatory)][string]$Text)
    Write-Host "  $Text" -ForegroundColor Green
}

function Write-EmuWarn {
    param([Parameter(Mandatory)][string]$Text)
    Write-Host "  $Text" -ForegroundColor Yellow
}

# ---------------------------------------------------------------------
# Environment
# ---------------------------------------------------------------------

function Assert-EmuElevated {
    <#
      Throws unless running as administrator.

      The .cmd scripts used `net session >nul` for this. The identity
      check is direct and does not depend on the Server service running.
    #>
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $pr = New-Object Security.Principal.WindowsPrincipal($id)
    if (-not $pr.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "must run elevated - start the shell with 'Run as administrator'"
    }
}

function Get-EmuDeployDir {
    <#  Where the suite is deployed. Fixed, not chosen: the hub service's
        Run entry, Start-EmuHubd and the panel's own lookups all name it,
        and the packaged installer does not offer a directory page. #>
    return (Join-Path $env:ProgramFiles 'Emu USB Audio NG')
}

function Invoke-EmuNative {
    <#
      Run a native tool, capture stdout and stderr as text, and return
      @{ Code; Out } - never throw on what the tool prints.

      See the module header: under Windows PowerShell 5.1 with
      ErrorActionPreference=Stop, a captured stderr line is a terminating
      error. Callers decide from Code what is a failure.
    #>
    param(
        [Parameter(Mandatory)][string]$Exe,
        [string[]]$ArgList = @()
    )
    $eap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = & $Exe @ArgList 2>&1 | ForEach-Object { "$_" }
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $eap
    }
    return [pscustomobject]@{ Code = $code; Out = @($out) }
}

function Test-EmuTestSigning {
    <#
      Is the machine booted with test signing on?

      The drivers are signed with the project's own certificate, which no
      Microsoft root vouches for, so a 64-bit Windows loads them only in
      TESTSIGNING mode (and that in turn needs Secure Boot off). Read from
      the options the CURRENT boot started with - a `bcdedit /set` that
      has not been through a reboot yet does not count, and needs no
      elevation to read.
    #>
    $opt = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control' `
                            -Name SystemStartOptions -ErrorAction SilentlyContinue).SystemStartOptions
    return ($opt -match '(^|\s)TESTSIGNING(\s|$)')
}

# ---------------------------------------------------------------------
# The processes that hold the deployed files
# ---------------------------------------------------------------------

function Start-EmuPanel {
    <#
      Start the deployed tray panel, if it is installed and not running.

      The counterpart of Stop-EmuPanel for scripts that stop the panel to
      borrow the hub or the devices (asan-scenarios, verify-all) and owe
      the user their panel back afterwards. Returns $true if it started
      one.

      Through EXPLORER, as Start-EmuHubd starts the service: this runs
      elevated (install, setup), and a panel started as its child was
      elevated too (2026-11-01). An elevated panel's "Refresh ASIO
      registrations" asks for no UAC confirmation - it already is the
      administrator - and Windows keeps a normal program's messages out of
      an elevated window. Explorer starts it at the user's own level.
    #>
    if (Get-Process emusbk_panel -ErrorAction SilentlyContinue) { return $false }
    $exe = Join-Path (Get-EmuDeployDir) 'emusbk_panel.exe'
    if (-not (Test-Path $exe)) { return $false }
    Write-EmuStep 'starting emusbk_panel.exe again (through Explorer)'
    Start-Process -FilePath explorer.exe -ArgumentList "`"$exe`"" | Out-Null
    return $true
}

function Stop-EmuPanel {
    <#
      Stop the tray panel and wait for the handle to actually go.

      Every deploy path needs this: the panel LoadLibrary's the deployed
      emusbk_asio.dll (for its dialogs), so a copy over the top fails - and
      a panel older than the hub service's bridge agents also holds the
      bridge control device open, pinning a driver image in memory. The
      .cmd scripts did `taskkill` then `ping -n 2 127.0.0.1` as a sleep;
      waiting for the process to exit is both quicker and actually
      correct.

      ASKED first, the way the tray menu's Exit does it: a killed panel
      never removes its tray icon, which then stays in the notification
      area until the mouse passes over it (seen after an uninstall,
      2026-10-15). Killed only if it is still there after AskMs - or when
      its window cannot be reached (another desktop, an ssh session).
    #>
    param([int]$TimeoutMs = 4000, [int]$AskMs = 8000)

    $procs = @(Get-Process emusbk_panel -ErrorAction SilentlyContinue)
    if (-not $procs) { return $false }

    Write-EmuStep 'stopping emusbk_panel.exe (it holds the deployed files open)'
    $asked = @($procs | Where-Object { Send-EmuPanelExit -ProcessId $_.Id })
    foreach ($pr in $asked) {
        try { $pr.WaitForExit($AskMs) | Out-Null } catch { }
    }
    $left = @($procs | Where-Object { try { -not $_.HasExited } catch { $true } })
    if ($left) {
        if ($asked) { Write-EmuWarn 'emusbk_panel.exe did not exit when asked; killing it' }
        $left | Stop-Process -Force -ErrorAction SilentlyContinue
        foreach ($pr in $left) {
            try { $pr.WaitForExit($TimeoutMs) | Out-Null } catch { }
        }
    }
    return $true
}

function Send-EmuPanelExit {
    <#
      Post the tray menu's Exit (WM_COMMAND IDM_TRAY_EXIT, 40003 in
      emusbk_panel_internal.h) to one panel process's main window, hidden
      or not. Its WM_DESTROY removes the tray icon. The window is the
      unowned "#32770" dialog captioned kMainCaption with the tab control
      (IDD_PANEL_MAIN): the panel's message boxes share that caption and
      class, and have no tab control. Returns $true if it was posted.
      Elevated to the user's panel is allowed (UIPI only blocks upward).
    #>
    param([Parameter(Mandatory)][int]$ProcessId)

    if (-not ('EmuPanelWin' -as [type])) {
        Add-Type -TypeDefinition @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class EmuPanelWin {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] static extern IntPtr GetWindow(IntPtr h, uint cmd);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern IntPtr FindWindowExW(IntPtr p, IntPtr a, string c, string t);
  [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static bool PostCommand(int pid, string caption, int cmd) {
    bool posted = false;
    EnumWindows((h, l) => {
      uint p; GetWindowThreadProcessId(h, out p);
      if (p != (uint)pid || GetWindow(h, 4 /* GW_OWNER */) != IntPtr.Zero) return true;
      var c = new StringBuilder(64); GetClassNameW(h, c, 64);
      var t = new StringBuilder(256); GetWindowTextW(h, t, 256);
      if (c.ToString() != "#32770" || t.ToString() != caption) return true;
      if (FindWindowExW(h, IntPtr.Zero, "SysTabControl32", null) == IntPtr.Zero) return true;
      posted = PostMessageW(h, 0x0111 /* WM_COMMAND */, (IntPtr)cmd, IntPtr.Zero);
      return false;
    }, IntPtr.Zero);
    return posted;
  }
}
"@ -ErrorAction SilentlyContinue
    }
    if (-not ('EmuPanelWin' -as [type])) { return $false }
    try {
        return [EmuPanelWin]::PostCommand($ProcessId, 'Emusbk Control Panel', 40003)
    } catch {
        return $false
    }
}

function Stop-EmuHubd {
    <#
      Stop the hub's own process, emusbk_hubd.exe, and wait for it to go.

      Every deploy path that stops the panel needs this too: its exe is
      deployed beside the panel's, and a running one holds its file. (It
      no longer loads emusbk_asio.dll - the hub is linked into it since the
      suite's split, docs/hub-move-plan.md.) The bridge driver's
      installers need it as well: its bridge agents hold the bridge control
      device open (docs/windows-hubd-plan.md step 5).

      Asked to stop first: its stop event is set, as `emusbk_hubd.exe
      --stop` sets it (EMUSBK_HUBD_STOP_NAME, emusbk_hubd_ipc.h), and the
      hub then tears down, releasing the devices and its claim the way a
      normal exit does, so a recording in progress is closed properly.
      Killed only if it is still there after that.

      SET HERE, not by running --stop from the running copy's path (audit 3,
      the setup read): this runs elevated, and any program can be named
      emusbk_hubd.exe in a folder its user may write - run from there, it
      got the administrator's rights without UAC asking. The event is in
      this session's Local namespace, which an elevated setup shares with
      the user's hub. Its instance makes the event just after its mutex, so
      a missing event is tried again for a moment.
      Returns $true if one was running.
    #>
    param([int]$TimeoutMs = 25000)

    $procs = @(Get-Process emusbk_hubd -ErrorAction SilentlyContinue)
    if (-not $procs) { return $false }

    Write-EmuStep 'stopping emusbk_hubd.exe (the hub service: the deployed DLL and the bridge driver)'
    $end = (Get-Date).AddSeconds(2)
    $signalled = $false
    while (-not $signalled -and (Get-Date) -lt $end) {
        try {
            $ev = [System.Threading.EventWaitHandle]::OpenExisting('Local\emusbk_hubd_stop_v1')
            try { [void]$ev.Set(); $signalled = $true } finally { $ev.Dispose() }
        } catch {
            Start-Sleep -Milliseconds 100
        }
    }
    if (-not $signalled) { Write-EmuWarn 'emusbk_hubd.exe has no stop event to set (another session''s, or starting)' }
    foreach ($pr in $procs) {
        try {
            if (-not $pr.WaitForExit($TimeoutMs)) {
                Write-EmuWarn "emusbk_hubd.exe (pid $($pr.Id)) did not stop when asked; killing it"
                $pr | Stop-Process -Force -ErrorAction SilentlyContinue
                $pr.WaitForExit(4000) | Out-Null
            }
        } catch { }
    }
    return $true
}

function Start-EmuHubd {
    <#
      Start the deployed hub service, emusbk_hubd.exe, if it is installed
      and not running. Returns $true if it asked for one.

      Through EXPLORER, never as this script's child: Windows attributes a
      process to whatever launched it, and a child of a console window is
      throttled with that window (docs/windows-hubd-plan.md, step 1). A
      launch handed to explorer.exe was measured unthrottled (step 4). It
      also runs the service at the user's normal integrity even from this
      elevated script, which is what the panel - not elevated - needs in
      order to reach its pipe and events.
    #>
    if (Get-Process emusbk_hubd -ErrorAction SilentlyContinue) { return $false }
    $exe = Join-Path (Get-EmuDeployDir) 'emusbk_hubd.exe'
    if (-not (Test-Path $exe)) { return $false }
    Write-EmuStep 'starting emusbk_hubd.exe (through Explorer)'
    Start-Process -FilePath explorer.exe -ArgumentList "`"$exe`"" | Out-Null
    return $true
}

# ---------------------------------------------------------------------
# Files and registry
# ---------------------------------------------------------------------

function Copy-EmuDeploy {
    <# Create the destination if needed and copy files into it. #>
    param(
        [Parameter(Mandatory)][string[]]$Path,
        [Parameter(Mandatory)][string]  $Destination
    )
    if (-not (Test-Path $Destination)) {
        New-Item -ItemType Directory -Path $Destination -Force | Out-Null
    }
    foreach ($f in $Path) {
        if (-not (Test-Path $f)) { throw "not found: $f" }
        Write-EmuStep "copying $(Split-Path $f -Leaf) -> $Destination"
        # -ErrorAction Stop, and it matters more than it looks.
        #
        # Copy-Item's failure is NON-TERMINATING by default, so a copy
        # that could not happen printed one red line and the install
        # carried on to its success banner - and the banner reported the
        # version of the file it had just failed to deploy, because that
        # is read from the SOURCE. The observable result was an install
        # that announced a new build while the old one stayed on disk and
        # in memory. That cost a debugging session chasing a fix that was
        # never running.
        try {
            Copy-Item -Path $f -Destination $Destination -Force -ErrorAction Stop
        } catch {
            throw ("could not deploy $(Split-Path $f -Leaf): " +
                   "$($_.Exception.Message)`n" +
                   "  A FILE THAT IS LOADED CANNOT BE OVERWRITTEN. This " +
                   "installer stops the panel, but anything else holding " +
                   "the ASIO driver - a DAW, or a media player with the " +
                   "device open - holds emusbk_asio.dll too. Close it and " +
                   "run this again.`n" +
                   "  Nothing was deployed for this file: the PREVIOUS " +
                   "build is still in place and still what will run.")
        }
    }
}

function Get-EmuUserHives {
    <#  Every loaded REAL user hive under HKEY_USERS: S-1-5-21 SIDs only,
        no _Classes. An elevated script's HKCU is the administrator's, which
        need not be the hive that holds a user's settings. #>
    Get-ChildItem 'Registry::HKEY_USERS' -ErrorAction SilentlyContinue |
        Where-Object { $_.PSChildName -match '^S-1-5-21-' -and
                       -not $_.PSChildName.EndsWith('_Classes') }
}

function Remove-EmuUserSettings {
    <#
      Remove Software\emusbk from every real user hive.

      Walks HKEY_USERS rather than HKCU because an elevated uninstall
      runs as the administrator, whose HKCU is not the hive holding the
      settings. Skips _Classes and non-S-1-5-21 (service) SIDs.
    #>
    Get-EmuUserHives | ForEach-Object {
        $sub = Join-Path (Join-Path $_.PSPath 'Software') 'emusbk'
        if (Test-Path $sub) {
            Write-EmuStep "HKEY_USERS\$($_.PSChildName)\Software\emusbk"
            Remove-Item -Path $sub -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Remove-EmuKey {
    <# Delete a registry key if it is there, quietly if not. #>
    param([Parameter(Mandatory)][string[]]$Path)
    foreach ($k in $Path) {
        if (Test-Path $k) {
            Write-EmuStep "removing $k"
            Remove-Item -Path $k -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

# THE DEVELOPMENT INSTALL'S SUITE NUMBER (owner, 2026-10-23). The About page
# names the suite from setup's uninstall record (DisplayVersion), which only
# the package writes - so a machine updated by install.ps1 since went on
# naming the last package it had, beside newer files. install.ps1 records the
# tree's EMUSBK_SUITE_VERSION here and the page shows it as a development
# install; the package's install and uninstall clear it, so it never outlives
# the files it describes. A purge removes it with the rest of the key.
$script:EmuDevSuiteKey   = 'HKLM:\SOFTWARE\emusbk'
$script:EmuDevSuiteValue = 'DevSuiteVersion'

function Set-EmuDevSuiteVersion {
    <# Record that this machine's files came from a development install. #>
    param([Parameter(Mandatory)][string]$Version)
    if (-not (Test-Path $script:EmuDevSuiteKey)) {
        New-Item -Path $script:EmuDevSuiteKey -Force | Out-Null
    }
    New-ItemProperty -Path $script:EmuDevSuiteKey -Name $script:EmuDevSuiteValue `
                     -Value $Version -PropertyType String -Force | Out-Null
    Write-EmuStep "suite $Version recorded as a development install"
}

function Clear-EmuDevSuiteVersion {
    <# The package installed or removed the files: drop the development record. #>
    if (Get-ItemProperty -Path $script:EmuDevSuiteKey -Name $script:EmuDevSuiteValue `
                         -ErrorAction SilentlyContinue) {
        Remove-ItemProperty -Path $script:EmuDevSuiteKey -Name $script:EmuDevSuiteValue `
                            -ErrorAction SilentlyContinue
        Write-EmuStep 'development install record cleared'
    }
}

function Set-EmuHubdAutostart {
    <#
      The hub service starts at EVERY logon, whether or not the panel does
      (owner's decision, 2026-09-16: the panel never hosts the hub, so
      without the service nothing is mixed or routed). Its own Run value,
      apart from the panel's "emusbk Control Panel" one, which the panel's
      tray toggle owns.

      HKCU of whoever runs this. The dev install runs it elevated as the
      same user (UAC); the packaged installer runs it as the ORIGINAL user
      - the one who started setup - which is right even when an
      administrator's credentials were typed in over the user's shoulder.
    #>
    param([Parameter(Mandatory)][string]$Exe)
    Write-EmuStep 'hub service starts at logon (Run: emusbk Hub Service)'
    Set-ItemProperty -Path "HKCU:\$script:EmuRunKey" -Name $script:EmuRunHubd `
                     -Value "`"$Exe`"" -Type String
}

function Remove-EmuAutostart {
    <#
      Remove both logon entries - the hub service's and the panel's.

      -AllUsers walks every loaded user hive instead of HKCU: the packaged
      uninstaller runs elevated, and the entries live in the hive of
      whoever installed or ticked "start with Windows".
    #>
    param([switch]$AllUsers)
    $roots = @()
    if ($AllUsers) {
        $roots = @(Get-EmuUserHives | ForEach-Object { $_.PSPath })
    } else {
        $roots = @('HKCU:')
    }
    foreach ($r in $roots) {
        $run = Join-Path $r $script:EmuRunKey
        foreach ($n in $script:EmuRunPanel, $script:EmuRunHubd) {
            if (Get-ItemProperty -Path $run -Name $n -ErrorAction SilentlyContinue) {
                Write-EmuStep "removing the logon entry '$n'"
                Remove-ItemProperty -Path $run -Name $n -Force -ErrorAction SilentlyContinue
            }
        }
    }
}

# ---------------------------------------------------------------------
# Windows Firewall: the hub's listening port
# ---------------------------------------------------------------------

# The hub's inbound rule (docs/vaux-plan.md, 8c). Its NAME is the hub's
# FileDescription (windows/panel/emusbk_hubd.rc): when Windows' own prompt is
# answered, it makes a TCP and a UDP rule under that name for the program
# (measured 2026-12-07), so one removal by name and program takes those too.
$script:EmuHubdFwRule = 'Emusbk routing hub'

function Get-EmuHubdFirewallRules {
    <#  The rules named $script:EmuHubdFwRule for THIS copy of the hub; one
        under that name for a copy elsewhere is not ours. Compared case-blind
        and with variables expanded: Windows' prompt stores the path in lower
        case. #>
    param([Parameter(Mandatory)][string]$Exe)
    $want = [Environment]::ExpandEnvironmentVariables($Exe)
    Get-NetFirewallRule -DisplayName $script:EmuHubdFwRule -ErrorAction SilentlyContinue |
        Where-Object {
            $p = ($_ | Get-NetFirewallApplicationFilter).Program
            $p -and ([Environment]::ExpandEnvironmentVariables($p) -ieq $want)
        }
}

function Remove-EmuHubdFirewall {
    <#  The hub's inbound rules for this copy go: ours, and the pair Windows'
        prompt made. ELEVATED. Told, never thrown. #>
    param([Parameter(Mandatory)][string]$Exe)
    try {
        # @() here: a function's one-item array arrives as the item itself.
        $rules = @(Get-EmuHubdFirewallRules -Exe $Exe)
        if ($rules.Count -eq 0) {
            Write-EmuStep "no firewall rule '$script:EmuHubdFwRule'"
            return
        }
        Write-EmuStep "removing $($rules.Count) firewall rule(s) '$script:EmuHubdFwRule'"
        $rules | Remove-NetFirewallRule -ErrorAction Stop
    } catch {
        Write-EmuWarn "the hub's firewall rule could not be removed: $($_.Exception.Message)"
    }
}

function Set-EmuHubdFirewall {
    <#
      Let other computers reach the hub's listening port: a Vaux on another
      computer that connects to a Vaux listening here (docs/vaux-plan.md,
      decision 8). One rule for the program, TCP and UDP on whatever port it
      is set to. It only lets a computer knock: the hub listens only while a
      Vaux listens, and its allowed list (empty = this computer only) decides
      who connects.

      Every network by default, as the Netplay's (owner, 2026-12-06): Windows
      calls most new networks Public. -PrivateOnly narrows it to private and
      domain networks. Replaced whole, so a rule from before never keeps
      other networks; the pair Windows' prompt made goes too. ELEVATED. A
      failure is told, not thrown: the suite works without it.
    #>
    param([Parameter(Mandatory)][string]$Exe, [switch]$PrivateOnly)
    Remove-EmuHubdFirewall -Exe $Exe
    $prof = @('Any')
    $where = 'every network'
    if ($PrivateOnly) {
        $prof = @('Private', 'Domain')
        $where = 'private and domain networks'
    }
    try {
        New-NetFirewallRule -DisplayName $script:EmuHubdFwRule -Direction Inbound -Action Allow `
            -Program $Exe -Profile $prof -Enabled True `
            -Description ('The E-mu USB Audio NG audio service: a Vaux on another computer ' +
                          'connects to a listening Vaux here. Who may connect is its allowed list.') `
            -ErrorAction Stop | Out-Null
        Write-EmuStep "firewall: other computers may reach the hub ($where)"
    } catch {
        Write-EmuWarn "the hub's firewall rule could not be added: $($_.Exception.Message)"
    }
}

# ---------------------------------------------------------------------
# The Netplay (emusbk_netplayd.exe), the suite's "Netplay" component
# ---------------------------------------------------------------------

# Its inbound rule. The NAME is the Netplay's FileDescription
# (netplayd/emusbk_netplayd.rc), as the hub's is: the pair Windows' own
# prompt makes carries it too, so one removal by name and program takes all.
$script:EmuNetplayFwRule = 'emusbk Netplay'

function Stop-EmuNetplay {
    <#
      Every Netplay on this desktop quits, as from its own menu: the
      program's `--quit` (any version knows it, and it quits every copy),
      run from -Exe, or else from a running copy in Program Files. It waits
      for them itself, 10 s at most. A Netplay it cannot reach (another
      user's) is left to the setup's "applications are using files" page.
      Returns $true if one was running.

      NEVER A RUNNING COPY FROM ANYWHERE ELSE: this runs elevated, and any
      program can be named emusbk_netplayd.exe in a folder its user may
      write - run from there, it would get the administrator's rights
      without UAC asking (audit 3, the setup read). -Exe is the suite's own
      folder, and Program Files only an administrator writes.
    #>
    param([string]$Exe = '')
    $procs = @(Get-Process emusbk_netplayd -ErrorAction SilentlyContinue)
    if (-not $procs) { return $false }
    Write-EmuStep 'quitting the Netplay (it holds its exe and the ASIO helper)'
    $run = $Exe
    if (-not ($run -and (Test-Path -LiteralPath $run))) {
        $roots = @([Environment]::GetFolderPath('ProgramFiles'), [Environment]::GetFolderPath('ProgramFilesX86')) |
                 Where-Object { $_ } | ForEach-Object { $_.TrimEnd('\') + '\' }
        $run = $procs | ForEach-Object { $_.Path } |
               Where-Object { $p = $_; $p -and ($roots | Where-Object { $p.StartsWith($_, [StringComparison]::OrdinalIgnoreCase) }) } |
               Select-Object -First 1
    }
    if (-not ($run -and (Test-Path -LiteralPath $run))) {
        Write-EmuWarn 'no Netplay in Program Files to ask: one running elsewhere is left to quit by hand'
        return $true
    }
    try { Start-Process -FilePath $run -ArgumentList '--quit' -Wait -WindowStyle Hidden } catch { }
    foreach ($pr in $procs) {
        try {
            if (-not $pr.WaitForExit(2000)) {
                Write-EmuWarn "the Netplay (pid $($pr.Id)) did not quit when asked"
            }
        } catch { }
    }
    return $true
}

function Get-EmuNetplayFirewallRules {
    <#  The rules named $script:EmuNetplayFwRule for THIS copy, compared as
        Get-EmuHubdFirewallRules does. #>
    param([Parameter(Mandatory)][string]$Exe)
    $want = [Environment]::ExpandEnvironmentVariables($Exe)
    Get-NetFirewallRule -DisplayName $script:EmuNetplayFwRule -ErrorAction SilentlyContinue |
        Where-Object {
            $p = ($_ | Get-NetFirewallApplicationFilter).Program
            $p -and ([Environment]::ExpandEnvironmentVariables($p) -ieq $want)
        }
}

function Remove-EmuNetplayFirewall {
    <#  The Netplay's inbound rules for this copy go. ELEVATED. Told, never
        thrown. #>
    param([Parameter(Mandatory)][string]$Exe)
    try {
        $rules = @(Get-EmuNetplayFirewallRules -Exe $Exe)
        if ($rules.Count -eq 0) {
            Write-EmuStep "no firewall rule '$script:EmuNetplayFwRule'"
            return
        }
        Write-EmuStep "removing $($rules.Count) firewall rule(s) '$script:EmuNetplayFwRule'"
        $rules | Remove-NetFirewallRule -ErrorAction Stop
    } catch {
        Write-EmuWarn "the Netplay's firewall rule could not be removed: $($_.Exception.Message)"
    }
}

function Set-EmuNetplayFirewall {
    <#
      Let a Vaux on another computer reach the Netplay: one rule for the
      program, TCP control and UDP audio on whatever port it is set to.
      Every network by default (owner, 2026-12-06: Windows calls most new
      networks Public, and a private-only rule left the Netplay unreachable
      there); -PrivateOnly narrows it. Only the knock: its allowed list
      (empty = this computer only) decides who connects. Replaced whole.
      ELEVATED. A failure is told, not thrown.
    #>
    param([Parameter(Mandatory)][string]$Exe, [switch]$PrivateOnly)
    Remove-EmuNetplayFirewall -Exe $Exe
    $prof = @('Any')
    $where = 'every network'
    if ($PrivateOnly) {
        $prof = @('Private', 'Domain')
        $where = 'private and domain networks'
    }
    try {
        New-NetFirewallRule -DisplayName $script:EmuNetplayFwRule -Direction Inbound -Action Allow `
            -Program $Exe -Profile $prof -Enabled True `
            -Description ('The emusbk Netplay: a Vaux on another computer plays here. ' +
                          'Who may connect is its allowed list.') `
            -ErrorAction Stop | Out-Null
        Write-EmuStep "firewall: other computers may reach the Netplay ($where)"
    } catch {
        Write-EmuWarn "the Netplay's firewall rule could not be added: $($_.Exception.Message)"
    }
}

function Remove-EmuNetplayAutostart {
    <#
      The Netplay's logon entry, in every user hive - only one that starts
      THIS copy (-Exe), as its own `--autostart off` decides: an entry for a
      copy elsewhere is not ours. Elevated, so HKEY_USERS rather than HKCU.
    #>
    param([Parameter(Mandatory)][string]$Exe)
    $mine = "`"$Exe`""
    foreach ($h in Get-EmuUserHives) {
        $run = Join-Path $h.PSPath $script:EmuRunKey
        $v = (Get-ItemProperty -Path $run -Name $script:EmuRunNetplay -ErrorAction SilentlyContinue).$script:EmuRunNetplay
        if ($v -and ($v -ieq $mine)) {
            Write-EmuStep "removing the logon entry '$script:EmuRunNetplay' (HKEY_USERS\$($h.PSChildName))"
            Remove-ItemProperty -Path $run -Name $script:EmuRunNetplay -Force -ErrorAction SilentlyContinue
        }
    }
}

function Remove-EmuNetplaySettings {
    <#  The Netplay's settings (its port, its allowed computers) and its
        logs, for every user: HKEY_USERS\<sid>\Software\emusbk Netplay, and
        netplay.log / netplay.old.log in each profile's
        AppData\Local\emusbk (the folder the suite shares: only these). #>
    foreach ($h in Get-EmuUserHives) {
        $sub = Join-Path $h.PSPath $script:EmuNetplayKey
        if (Test-Path $sub) {
            Write-EmuStep "HKEY_USERS\$($h.PSChildName)\$script:EmuNetplayKey"
            Remove-Item -Path $sub -Recurse -Force -ErrorAction SilentlyContinue
        }
        $prof = (Get-ItemProperty -Path "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$($h.PSChildName)" `
                                  -Name ProfileImagePath -ErrorAction SilentlyContinue).ProfileImagePath
        if (-not $prof) { continue }
        $dir = Join-Path $prof 'AppData\Local\emusbk'
        foreach ($f in 'netplay.log', 'netplay.old.log') {
            $p = Join-Path $dir $f
            if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue }
        }
    }
}

function Remove-EmuDescriptorDumps {
    <#  Descriptor dumps the Devices tab writes before handing them to
        notepad. One per click, never cleaned up, and they accumulate. #>
    $dumps = Get-ChildItem $env:TEMP -Filter 'emusbk_descriptor_*.txt' -ErrorAction SilentlyContinue
    if ($dumps) {
        Write-EmuStep "removing $(@($dumps).Count) descriptor dump(s) from %TEMP%"
        $dumps | Remove-Item -Force -ErrorAction SilentlyContinue
    } else {
        Write-EmuStep 'no descriptor dumps in %TEMP%'
    }
}

# ---------------------------------------------------------------------
# The trust anchor
# ---------------------------------------------------------------------

function Add-EmuCertificate {
    <#
      THE TRUST ANCHOR, without which neither .sys will load.

      Both drivers are signed with the project's own certificate, so
      Windows needs it in TrustedPublisher (install without a prompt) and,
      because it is SELF-SIGNED, in Root as well (nothing else can vouch
      for it). This used to be placed by hand, once, on each machine - so
      it was invisible, unowned, and survived every uninstall until the
      uninstaller started removing it (2026-09-20). Now the two sides are
      symmetric.

      Only the PUBLIC .cer is imported; the .pfx with the private key is
      for signing and is never needed to trust a signature.
    #>
    param([Parameter(Mandatory)][string]$Cer)
    if (-not (Test-Path $Cer)) {
        Write-EmuWarn "project certificate not found: $Cer"
        Write-EmuWarn 'the drivers will not load unless it is already trusted'
        return
    }
    $c = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 $Cer
    Write-EmuStep "trusting the project certificate $($c.Thumbprint)"
    Write-EmuStep "  $($c.Subject), self-signed, expires $($c.NotAfter.ToString('yyyy-MM-dd'))"
    foreach ($store in 'Root', 'TrustedPublisher') {
        $have = Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue |
                Where-Object { $_.Thumbprint -eq $c.Thumbprint }
        if ($have) {
            Write-EmuStep "  $store : already trusted"
        } else {
            Import-Certificate -FilePath $Cer -CertStoreLocation "Cert:\LocalMachine\$store" |
                Out-Null
            Write-EmuStep "  $store : added"
        }
    }
}

function Remove-EmuCertificate {
    <#
      THE SIGNING CERTIFICATE, removed. Leaving a self-signed CA in the
      machine Root store after the software that needed it is gone is a
      trust anchor nobody is watching, so a FULL uninstall takes it out.
    #>
    Write-EmuStep 'removing the project signing certificate'
    $found = 0
    foreach ($store in 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue |
            Where-Object { $_.Subject -eq $script:EmuCertSubject } |
            ForEach-Object {
                Write-EmuStep "  $store : $($_.Thumbprint)"
                Remove-Item $_.PSPath -Force -ErrorAction SilentlyContinue
                $found++
            }
    }
    if ($found -eq 0) { Write-EmuStep '  not present' }
}

# ---------------------------------------------------------------------
# Transport driver (emusbk_usb.sys)
# ---------------------------------------------------------------------
#
# WHY THE INSTALL SKIPS WORK WHEN IT CAN (2026-09-22)
#
# Rebinding means pnputil /remove-device on every connected box, then
# /delete-driver /uninstall /force, then /add-driver /install and a
# rescan. For a SELF-powered box that is churn. For a BUS-powered one it
# is a POWER EVENT: the box loses VBUS and runs its whole init path.
#
# On 2026-09-08 our own ioctlfuzz bugchecked a notebook twice
# (stale pipe handle -> WdfUsbTargetPipeAbortSynchronously, fixed in
# d1948e0). Both E-mu boxes attached to it were bus-powered, and both
# came back with their USB serial string erased to 0xFF with an odd
# bLength left behind - the signature of a write interrupted by a power
# cut. The desktop's own log shows 85 rebind bursts in 6 working days,
# nearly all of them on installs where the transport had not changed at
# all because only the panel or the DLL was being iterated on.
#
# So: if the driver already bound is BYTE-IDENTICAL to the one about to
# be staged, and every present box is bound to it and healthy, none of
# that work changes anything, and it is skipped.
#
# TWO RULES LEARNED THE HARD WAY, both encoded below:
#
#  1. Compare the BINARY, never the version. During development DriverVer
#     usually does not move while the .sys does - and "same DriverVer" is
#     precisely the case that left all three devices driverless once
#     (see the /add-driver comment further down). A version-based skip
#     would silently leave the OLD driver running, which is worse than
#     the churn: you would be testing a binary you did not build.
#
#  2. NEVER TRUST THE SKIP. The binding is proved at the end either way,
#     and if a skipped run turns out not to have held, the full rebind
#     runs as a repair and the proof is repeated. An installer that
#     assumes its own shortcut worked is how the uninstaller came to
#     report success while leaving the driver bound to all three boxes.

function Get-EmuUnbound {
    <#  A present function node that is NOT bound: a bound one is reclassed
        to USBDevice, so an MI_00 node in any other class has no transport
        on it. One definition, used by the health check and the proof. #>
    @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -match $script:EmuUsbFnPattern -and
        $_.Class -ne 'USBDevice' })
}

function Get-EmuSha256 {
    <#  SHA-256 of a file as upper-case hex, or $null when it cannot be read.
        Through .NET rather than Get-FileHash: Windows PowerShell started
        from PowerShell 7 inherits 7's PSModulePath, and Get-FileHash is then
        simply not found (2026-10-24) - which made both hashes $null, and
        $null -ne $null is false, so the install decided the driver was
        already current and skipped it. A caller treats $null as "not
        current", never as a match. #>
    param([Parameter(Mandatory)][string]$Path)
    try {
        $s = [IO.File]::OpenRead($Path)
        try {
            $h = [Security.Cryptography.SHA256]::Create()
            try { return (-join ($h.ComputeHash($s) | ForEach-Object { $_.ToString('X2') })) }
            finally { $h.Dispose() }
        } finally { $s.Dispose() }
    } catch { return $null }
}

# PACKAGES IN THE DRIVER STORE, found by what their INF INSTALLS (audit 2
# SU2). Each staged package's INF is kept as %SystemRoot%\INF\oemNN.inf, a
# copy of the original, so its driver file names it on any Windows. This
# used to read `pnputil /enum-drivers` and match its "Published Name:" and
# "Original Name:" labels - which pnputil TRANSLATES: on a non-English
# Windows an uninstall left our packages in the store (the boxes re-bound
# to them later), every install took the rebind path because the current
# package was never found, and an unticked bridge was not detected by its
# package. The factory cleaner already worked this way (Get-EmuFactoryPackages).
#
# The transport was renamed emusbk -> emusbk_usb (2026-09-05) and BOTH
# names are matched: an uninstall that only knew the new one left the old
# package in the store, and /scan-devices re-bound all three boxes to it
# (2026-09-20).
$script:EmuTransportSysPattern = '(?<![\w])emusbk(_usb)?\.sys\b'
$script:EmuBridgeSysPattern    = '(?<![\w])emusbk_bridge\.sys\b'

function Get-EmuStorePackages {
    <#  The store's packages (published names, oemNN.inf) whose INF names a
        driver file matching $SysPattern. #>
    param([Parameter(Mandatory)][string]$SysPattern)
    Get-ChildItem -Path (Join-Path $env:SystemRoot 'INF') -Filter 'oem*.inf' -ErrorAction SilentlyContinue |
        Where-Object { Select-String -LiteralPath $_.FullName -Pattern $SysPattern -Quiet -ErrorAction SilentlyContinue } |
        ForEach-Object { $_.Name }
}

function Get-EmuTransportPackages { Get-EmuStorePackages -SysPattern $script:EmuTransportSysPattern }
function Get-EmuBridgePackages    { Get-EmuStorePackages -SysPattern $script:EmuBridgeSysPattern }

function Remove-EmuDriverPackages {
    <#  Delete these staged packages (published names, from
        Get-EmuTransportPackages / Get-EmuBridgePackages). #>
    param([string[]]$Published)
    foreach ($oem in @($Published)) {
        if (-not $oem) { continue }
        Write-EmuStep "  removing $oem"
        Invoke-EmuNative pnputil @('/delete-driver', $oem, '/uninstall', '/force') | Out-Null
    }
}

function Test-EmuTransportCurrent {
    <#  Is the driver already installed the one we are about to install,
        with every present box bound to it and well? Writes the reason
        either way - a silent skip is indistinguishable from a broken
        check. #>
    param([Parameter(Mandatory)][string]$NewSys)

    $svc = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk_usb' -ErrorAction SilentlyContinue
    if (-not $svc) { Write-EmuStep '  no emusbk_usb service yet'; return $false }

    # ImagePath is \SystemRoot\System32\drivers\emusbk_usb.sys; resolve it
    # rather than assuming the location.
    $running = $svc.ImagePath -replace '^\\SystemRoot\\', "$env:SystemRoot\" -replace '^\\\?\?\\', ''
    if (-not (Test-Path $running)) { Write-EmuStep "  running image missing: $running"; return $false }

    $a = Get-EmuSha256 $running
    $b = Get-EmuSha256 $NewSys
    if (-not $a -or -not $b) {
        Write-EmuWarn '  could not hash the installed or the built driver - treating it as changed'
        return $false
    }
    if ($a -ne $b) {
        Write-EmuStep '  the built driver differs from the one installed'
        Write-EmuStep "    installed $($a.Substring(0,16))...  built $($b.Substring(0,16))..."
        return $false
    }

    # The service can outlive its driver package - the uninstaller did
    # exactly that once. Without a staged INF a rescan has nothing to
    # select, so an identical hash alone is not enough.
    # The CURRENT package (emusbk_usb.sys), by content - see Get-EmuStorePackages.
    if (@(Get-EmuStorePackages -SysPattern '(?<![\w])emusbk_usb\.sys\b').Count -eq 0) {
        Write-EmuStep '  the driver package is not in the driver store'
        return $false
    }

    $unbound = Get-EmuUnbound
    if ($unbound.Count -gt 0) {
        Write-EmuStep "  $($unbound.Count) present device(s) are not bound"
        return $false
    }
    $sick = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
              Where-Object { $_.InstanceId -match $script:EmuUsbIdPattern -and $_.Status -ne 'OK' })
    if ($sick.Count -gt 0) {
        foreach ($d in $sick) { Write-EmuStep "  not healthy: $($d.InstanceId) [$($d.Status)]" }
        return $false
    }

    Write-EmuStep "  installed driver is byte-identical ($($a.Substring(0,16))...)"
    return $true
}

function Invoke-EmuTransportRebind {
    <#  The disruptive half, as one unit so the repair path is the SAME
        code and cannot drift from the normal one. #>
    param([Parameter(Mandatory)][string]$Inf)

    Write-EmuStep 'force-rebinding any connected E-mu USB devices'
    Get-PnpDevice -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match $script:EmuUsbIdPattern } |
        ForEach-Object {
            Write-EmuStep "  $($_.InstanceId)"
            Invoke-EmuNative pnputil @('/remove-device', $_.InstanceId) | Out-Null
        }

    Write-EmuStep 'removing prior emusbk INFs from the driver store (either name)'
    Remove-EmuDriverPackages -Published @(Get-EmuTransportPackages)

    # The service was renamed from `emusbk` to `emusbk_usb` with the binary
    # (2026-09-05). Deleting the old package unbinds it but leaves the
    # service entry behind; drop it so driverquery, the panel's About page
    # and Device Manager never show two transports.
    if (Get-Service -Name emusbk -ErrorAction SilentlyContinue) {
        Write-EmuStep 'deleting the old emusbk service entry'
        Invoke-EmuNative sc.exe @('delete', 'emusbk') | Out-Null
    }

    Write-EmuStep "staging $Inf"
    # /install binds the package to every matching device that is present,
    # rather than only staging it and trusting the rescan below. Staging
    # alone left all three devices driverless once (2026-09-05): the old
    # package had just been deleted, the new one had the SAME DriverVer,
    # and /scan-devices did not re-run driver selection for nodes that were
    # already present.
    $r = Invoke-EmuNative pnputil @('/add-driver', $Inf, '/install')
    $r.Out | ForEach-Object { Write-EmuStep "    $_" }
    # 0 = done, 3010 = done, reboot recommended. Anything else did not stage.
    if ($r.Code -ne 0 -and $r.Code -ne 3010) { throw "pnputil /add-driver failed to stage the INF (exit $($r.Code))" }
}

function Invoke-EmuTransportTidy {
    <#  Everything here touches no connected device's power: ghosts are
        records of absent hardware, the FriendlyName scrub is registry
        only, and a rescan re-selects drivers without cycling a bound
        device. So it runs on every path, skipped or not. #>
    Write-EmuStep 'removing ghost (disconnected) E-mu PnP records'
    Get-PnpDevice -PresentOnly:$false -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match $script:EmuUsbIdPattern -and $_.Status -ne 'OK' } |
        ForEach-Object {
            Write-EmuStep "  ghost: $($_.InstanceId)"
            Invoke-EmuNative pnputil @('/remove-device', $_.InstanceId) | Out-Null
        }

    # A stale FriendlyName on the PnP record outlives a driver change and
    # then shows the OLD name in Device Manager, which reads as the wrong
    # driver having bound.
    Write-EmuStep 'stripping stale FriendlyName values from the PnP records'
    Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Enum\USB' -ErrorAction SilentlyContinue |
        Where-Object { $_.PSChildName -match 'VID_041E.PID_(3F02|3F04|3F0A|3F19)' } |
        ForEach-Object {
            Get-ChildItem $_.PSPath -ErrorAction SilentlyContinue | ForEach-Object {
                if (Get-ItemProperty -Path $_.PSPath -Name FriendlyName -ErrorAction SilentlyContinue) {
                    Remove-ItemProperty -Path $_.PSPath -Name FriendlyName -ErrorAction SilentlyContinue
                    Write-EmuStep "  scrubbed FriendlyName on $($_.PSChildName)"
                }
            }
        }

    Write-EmuStep 're-scanning hardware'
    Invoke-EmuNative pnputil @('/scan-devices') | Out-Null
}

function Install-EmuTransport {
    <#
      Stage emusbk_usb.inf and bind every connected box to it - or leave
      them alone when nothing would change (see the block above). Proves
      the binding at the end and throws if a present box is unbound.
      -Force rebinds even when the installed driver is byte-identical.
    #>
    param(
        [Parameter(Mandatory)][string]$Inf,
        [switch]$Force
    )
    if (-not (Test-Path $Inf)) { throw "not found: $Inf" }
    $sys = Join-Path (Split-Path $Inf) 'emusbk_usb.sys'
    if (-not (Test-Path $sys)) {
        throw "not found: $sys  - the INF is staged with its driver beside it"
    }

    $skipped = $false
    if ($Force) {
        Write-EmuStep 'rebinding: -Force given'
    } else {
        Write-EmuStep 'checking whether anything would actually change'
        if (Test-EmuTransportCurrent -NewSys $sys) {
            $skipped = $true
            Write-EmuOk '  nothing to do - leaving the connected devices alone'
            Write-EmuStep '  (bus-powered boxes are not re-enumerated; -Force overrides)'
        }
    }
    if (-not $skipped) { Invoke-EmuTransportRebind -Inf $Inf }

    Invoke-EmuTransportTidy

    # Prove the binding rather than report the staging. A present E-mu
    # function node with no service is exactly the silent failure above,
    # and the panel then shows every device Disconnected.
    Start-Sleep 2
    $unbound = Get-EmuUnbound

    # THE SKIP IS NEVER TRUSTED. If it did not hold, do the real thing and
    # prove it again - the shortcut is an optimisation, not a promise.
    if ($unbound.Count -gt 0 -and $skipped) {
        Write-EmuWarn "  $($unbound.Count) device(s) unbound after skipping - repairing with a full rebind"
        Invoke-EmuTransportRebind -Inf $Inf
        Invoke-EmuTransportTidy
        Start-Sleep 2
        $unbound = Get-EmuUnbound
        $skipped = $false
    }

    $bound = @(Get-CimInstance Win32_PnPEntity | Where-Object { $_.Service -eq 'emusbk_usb' })
    foreach ($d in $bound)   { Write-EmuStep "  bound:   $($d.Name)" }
    foreach ($d in $unbound) { Write-EmuWarn "  UNBOUND: $($d.FriendlyName) ($($d.InstanceId))" }
    if ($unbound.Count -gt 0) {
        throw "$($unbound.Count) E-mu device(s) present without the transport driver - see above"
    }

    Write-Host ''
    $how = ''
    if ($skipped) { $how = ' (already current - devices untouched)' }
    # The version of the FILE being installed, not of a source header.
    $ver = (Get-Item $sys).VersionInfo.FileVersion
    Write-EmuOk "emusbk_usb.sys $ver installed on $($bound.Count) device(s)$how"
}

function Uninstall-EmuTransport {
    <# Remove the device records, the INF (either name) and the service. #>
    Write-EmuStep 'removing E-mu USB device records'
    Get-PnpDevice -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match $script:EmuUsbIdPattern } |
        ForEach-Object {
            Write-EmuStep "  $($_.InstanceId)"
            Invoke-EmuNative pnputil @('/remove-device', $_.InstanceId) | Out-Null
        }

    Write-EmuStep 'removing emusbk INFs from the driver store'
    Remove-EmuDriverPackages -Published @(Get-EmuTransportPackages)

    # Both names again, and for the same reason.
    Write-EmuStep 'stopping and deleting the transport service'
    foreach ($svc in 'emusbk_usb', 'emusbk') {
        Invoke-EmuNative sc.exe @('stop', $svc)   | Out-Null
        Invoke-EmuNative sc.exe @('delete', $svc) | Out-Null
    }

    Write-EmuStep 're-scanning hardware'
    Invoke-EmuNative pnputil @('/scan-devices') | Out-Null

    # The boxes are vendor-class (0xFF), so nothing in-box claims them: after
    # this they sit as "E-MU ... | USB" with CM_PROB_FAILED_INSTALL and no
    # service. That is the CORRECT end state - an unclaimed device, ready for
    # whatever driver is installed next - not a failure to report.
    $still = Get-PnpDevice -ErrorAction SilentlyContinue |
             Where-Object { $_.InstanceId -match $script:EmuUsbIdPattern } |
             Where-Object { (Get-PnpDeviceProperty -InstanceId $_.InstanceId `
                                -KeyName 'DEVPKEY_Device_Service' `
                                -ErrorAction SilentlyContinue).Data -match 'emusbk' }
    if ($still) {
        Write-EmuWarn 'a box is STILL bound to emusbk after the removal:'
        $still | ForEach-Object { Write-EmuWarn "  $($_.InstanceId)" }
    } else {
        Write-EmuStep 'no box is bound to emusbk any more'
    }

    Write-Host ''
    Write-EmuOk 'transport driver removed'
}

# ---------------------------------------------------------------------
# System-audio bridge (emusbk_bridge.sys)
# ---------------------------------------------------------------------

function Get-EmuBridgeSlotNames {
    <#  Names of the bridge slots: HKLM\SOFTWARE\emusbk\VirtualSlots\<i>
        with Kind=1 and a non-empty Name. #>
    $names = @()
    Get-ChildItem 'HKLM:\SOFTWARE\emusbk\VirtualSlots' -ErrorAction SilentlyContinue | ForEach-Object {
        $p = Get-ItemProperty $_.PSPath
        if ($p.Kind -eq 1 -and $p.Name) { $names += $p.Name }
    }
    return ,$names
}

function Remove-EmuBridgeSlots {
    <#
      Delete every bridge endpoint's slot: HKLM\SOFTWARE\emusbk\VirtualSlots\<i>
      with Kind=1 - the HKLM half of the panel's Delete, for removing the
      bridge WITH its settings (the setup's maintenance page). The per-user
      half, routing and mixer strips, is `emusbk_hubd.exe
      --purge-bridge-routing` (BridgesPurgeRouting in the model), run as the
      user BEFORE this, while the names it purges by still exist. Virtual
      endpoints are left alone. Bridges carry no ASIO entries, so nothing
      needs registering again.
    #>
    Get-ChildItem 'HKLM:\SOFTWARE\emusbk\VirtualSlots' -ErrorAction SilentlyContinue | ForEach-Object {
        $p = Get-ItemProperty $_.PSPath
        if ($p.Kind -eq 1) {
            Write-EmuStep "removing bridge endpoint '$($p.Name)' (slot $($_.PSChildName))"
            Remove-Item -Path $_.PSPath -Recurse -Force
        }
    }
}

function New-EmuBridgeSlot {
    <#
      Give a machine with NO bridge its first one, so choosing the bridge
      at install yields an endpoint that is usable immediately (CLAUDE2.md
      "Inno Setup package": a real endpoint, not a nameless node - and with
      zero nodes the driver never loads at all).

      The slot is chosen by the panel's own rule (VirtualFreeSlotsForKind):
      the bridge range 0..7 first, then anywhere free - an empty slot being
      one with no Name or an empty one. The name is "Bridge1" unless that
      is taken, then the next free BridgeN. Does nothing when a bridge slot
      already exists. Returns the name it created, or $null.
    #>
    if ((Get-EmuBridgeSlotNames).Count -gt 0) { return $null }

    $root = 'HKLM:\SOFTWARE\emusbk\VirtualSlots'
    $taken = @{}
    $empty = @()
    for ($i = 0; $i -lt 32; $i++) {
        $p = Get-ItemProperty (Join-Path $root "$i") -ErrorAction SilentlyContinue
        if ($p -and $p.Name) { $taken[$p.Name.ToLower()] = $true } else { $empty += $i }
    }
    # Bridge range first (EMUSBK_BRIDGE_SLOT_LO..HI in engine/emusbk_limits.h).
    $slot = @($empty | Where-Object { $_ -lt 8 }) + @($empty | Where-Object { $_ -ge 8 }) |
            Select-Object -First 1
    if ($null -eq $slot) { Write-EmuWarn 'no free endpoint slot for a bridge'; return $null }

    $n = 1
    while ($taken.ContainsKey("bridge$n")) { $n++ }
    $name = "Bridge$n"

    $key = Join-Path $root "$slot"
    if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
    # Name AND Kind, as the panel writes them (emusbk_panel_endpoints.c).
    Set-ItemProperty -Path $key -Name Name -Value $name -Type String
    Set-ItemProperty -Path $key -Name Kind -Value 1 -Type DWord
    Write-EmuStep "created bridge slot $slot '$name'"
    return $name
}

function Test-EmuBridgeCurrent {
    <#
      Is the bridge already exactly what this install would leave behind?
      The mirror of Test-EmuTransportCurrent (2026-10-15):

        - the driver the service runs from is BYTE-IDENTICAL to the
          package's .sys (both builds are reproducible: /Brepro, and the
          version moves only when the bytes do), and
        - every bridge slot has its node, STARTED, and no node is left
          over without a slot.

      Then a reinstall changes nothing - but it would still stop the hub,
      tear the nodes down and bring them back, and every app using a bridge
      would watch its audio device vanish and reappear (some players
      do not come back to it). Writes the reason either way.
    #>
    param([Parameter(Mandatory)][string]$NewSys,
          [Parameter(Mandatory)][string]$Helper)

    $svc = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk_bridge' -ErrorAction SilentlyContinue
    if (-not $svc -or -not $svc.ImagePath) { Write-EmuStep '  no emusbk_bridge service yet'; return $false }
    $img = $svc.ImagePath -replace '^\\SystemRoot\\', "$env:SystemRoot\" -replace '^\\\?\?\\', ''
    if (-not (Test-Path $img)) { Write-EmuStep "  installed image missing: $img"; return $false }
    $a = Get-EmuSha256 $img
    $b = Get-EmuSha256 $NewSys
    if (-not $a -or -not $b) {
        Write-EmuWarn '  could not hash the installed or the package driver - treating it as changed'
        return $false
    }
    if ($a -ne $b) {
        Write-EmuStep '  the package driver differs from the one installed'
        Write-EmuStep "    installed $($a.Substring(0,16))...  package $($b.Substring(0,16))..."
        return $false
    }

    # The nodes, by name, from the same helper that makes them.
    $nodes = @{}
    foreach ($line in (Invoke-EmuNative $Helper @('list')).Out) {
        # The state is "started" or "not started" - two words, so not \S+
        # (which never matched a stopped node and called it missing).
        if ($line -match '^\s*(.+?)\s+(ROOT\\\S+)\s+(not started|started)\s*$') {
            $nodes[$Matches[1].ToLower()] = $Matches[3]
        }
    }
    # In parentheses: the function returns its list as ONE object (`,$names`),
    # so piped bare the block got the whole array - .ToLower() worked on it by
    # member enumeration, and threw when there were no bridges at all.
    $slots = @((Get-EmuBridgeSlotNames) | ForEach-Object { $_.ToLower() })
    foreach ($s in $slots) {
        if (-not $nodes.ContainsKey($s)) { Write-EmuStep "  bridge '$s' has no node"; return $false }
        if ($nodes[$s] -ne 'started')    { Write-EmuStep "  bridge '$s' is $($nodes[$s]), not started"; return $false }
    }
    foreach ($n in $nodes.Keys) {
        if ($slots -notcontains $n) { Write-EmuStep "  node '$n' has no bridge slot"; return $false }
    }

    Write-EmuStep "  installed driver is byte-identical ($($a.Substring(0,16))...) and all $($slots.Count) bridge(s) are up"
    return $true
}

function Test-EmuBridgeNodesStarted {
    <#
      Did every bridge slot's node actually START? Warns for each one that
      did not, with what Windows and the driver say about why, and returns
      $false then.

      Creating a node succeeds whether or not the driver then loads, so a
      bridge install that "worked" could leave nothing but a dead device -
      what Windows 10 did until the bridge accepted an older ACX
      (2026-10-15): problem code 37, a log that said "not started" once
      among the step lines, and setup reporting success.

      The driver records which step of its DriverEntry failed, and with what
      status, in its service key (LoadFailStep / LoadFailStatus,
      kernel/bridge/Driver.cpp), and which ACX it was bound to
      (AcxHigherThanFramework / AcxFunctionCount). They are printed here
      because there is nowhere else on a user's machine to read them.

      A node can still be starting just after it was created, so this waits
      up to five seconds for one before calling it failed.
    #>
    param([Parameter(Mandatory)][string]$Helper)

    $slots = @((Get-EmuBridgeSlotNames) | ForEach-Object { $_.ToLower() })   # see Test-EmuBridgeCurrent
    if ($slots.Count -eq 0) { return $true }

    $bad = @{}
    for ($i = 0; $i -lt 20; $i++) {
        $nodes = @{}
        foreach ($line in (Invoke-EmuNative $Helper @('list')).Out) {
            if ($line -match '^\s*(.+?)\s+(ROOT\\\S+)\s+(not started|started)\s*$') {
                $nodes[$Matches[1].ToLower()] = @{ Id = $Matches[2]; State = $Matches[3] }
            }
        }
        $bad = @{}
        foreach ($s in $slots) {
            if (-not $nodes.ContainsKey($s))            { $bad[$s] = $null }
            elseif ($nodes[$s].State -ne 'started')     { $bad[$s] = $nodes[$s].Id }
        }
        if ($bad.Count -eq 0) { return $true }
        Start-Sleep -Milliseconds 250
    }

    $svc = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk_bridge' -ErrorAction SilentlyContinue
    foreach ($s in $bad.Keys) {
        if (-not $bad[$s]) { Write-EmuWarn "bridge '$s' has NO node - it has no audio endpoints"; continue }
        $prob = (Get-PnpDeviceProperty -InstanceId $bad[$s] -KeyName 'DEVPKEY_Device_ProblemCode' `
                    -ErrorAction SilentlyContinue).Data
        Write-EmuWarn "bridge '$s' did NOT START ($($bad[$s]), problem code $prob) - it has no audio endpoints"
    }
    if ($svc -and $null -ne $svc.LoadFailStep) {
        $steps = @{ 1 = 'registry path copy'; 2 = 'WdfDriverCreate'; 3 = 'AcxDriverInitialize';
                    4 = 'instance table'; 5 = 'this Windows'' ACX lacks a function the driver calls' }
        Write-EmuWarn ("  the driver failed to load at step {0} ({1}), status 0x{2:X8}" -f
                       $svc.LoadFailStep, $steps[[int]$svc.LoadFailStep], [uint32]$svc.LoadFailStatus)
    }
    if ($svc -and $null -ne $svc.AcxFunctionCount) {
        Write-EmuWarn ("  ACX bound: {0} functions, older than the build's headers: {1}" -f
                       $svc.AcxFunctionCount, $(if ($svc.AcxHigherThanFramework) { 'yes' } else { 'no' }))
    }
    return $false
}

function Install-EmuBridge {
    <#
      Deploy the bridge driver: remove every existing bridge node, re-stage
      the package, then re-create one node per bridge SLOT
      (HKLM\SOFTWARE\emusbk\VirtualSlots\<i>, Kind=1) through the same
      helper the panel uses - so the nodes carry their names and the agent
      binds to them exactly as in production.

      -CreateDefault makes Bridge1 first when there is no bridge slot at
      all (New-EmuBridgeSlot). Without it, and without -Gate, a machine
      with no bridge slots gets no node: a nameless "Emusbk Audio" device
      carrying no endpoints is clutter nobody asked for.

      -Gate makes one unnamed node when there are no slots, so the ioprobe
      gates have something to open (developers only).

      -NoHubdRestart leaves the hub service stopped at the end, for a caller
      that deploys over the service next and starts it itself.

      Returns $true when a reboot is needed before the new build runs.
    #>
    param(
        [Parameter(Mandatory)][string]$Inf,
        [Parameter(Mandatory)][string]$Helper,
        [switch]$CreateDefault,
        [switch]$Gate,
        [switch]$NoHubdRestart
    )
    $sys = Join-Path (Split-Path $Inf) 'emusbk_bridge.sys'
    if (-not (Test-Path $Inf))    { throw "not found: $Inf" }
    if (-not (Test-Path $Helper)) { throw "not found: $Helper" }
    $needReboot = $false

    # NOTHING TO DO? Checked before anything is stopped, so a current bridge
    # never so much as blinks (Test-EmuBridgeCurrent). A first bridge is
    # made here when asked, so the check sees the slot it will need a node
    # for. -Gate wants a node the check does not know about: never skipped.
    if ($CreateDefault) { New-EmuBridgeSlot | Out-Null }
    if (-not $Gate) {
        Write-EmuStep 'checking whether anything would actually change'
        if (Test-EmuBridgeCurrent -NewSys $sys -Helper $Helper) {
            Write-EmuOk '  nothing to do - the bridges are left running'
            return $false
        }
    }

    # STOP THE AGENTS FIRST.
    #
    # The bridge agents hold an open handle to \\.\EmusbkBridge for as long
    # as they run - in the hub service, emusbk_hubd.exe, since
    # docs/windows-hubd-plan.md step 5, and in the panel before it. A
    # control device with an open handle cannot be deleted, so the driver
    # image stays loaded even with every node removed - and the next node
    # then binds to the image in memory rather than the package staged
    # below. That is the whole reason this installer used to demand a
    # reboot on every single build, while the transport driver never does:
    # the transport has no control device and nothing in user mode holding
    # it.
    $hubdWasRunning = Stop-EmuHubd
    $panelWasRunning = Stop-EmuPanel

    Write-EmuStep 'removing bridge nodes'
    (Invoke-EmuNative $Helper @('remove-all')).Out | ForEach-Object { Write-EmuStep "  $_" }

    # With no node left the driver must UNLOAD, or the next node binds to
    # the image still in memory instead of the package about to be staged.
    # A driver that stays Running here is pinned by a control device
    # (builds before 13) or by an open handle to \\.\EmusbkBridge (a hub
    # service or an older panel still running): the new build will not
    # execute until a reboot. WAIT for the unload rather than guessing at
    # it: the service goes from Running to Stopped when the last reference
    # drops, which can take a moment after the last node goes.
    $svc = $null
    for ($i = 0; $i -lt 20; $i++) {
        $svc = Get-CimInstance Win32_SystemDriver -Filter "Name='emusbk_bridge'" -ErrorAction SilentlyContinue
        if (-not $svc -or $svc.State -ne 'Running') { break }
        Start-Sleep -Milliseconds 250
    }
    if ($svc -and $svc.State -eq 'Running') {
        Write-EmuWarn 'emusbk_bridge.sys is still loaded with no nodes present.'
        Write-EmuWarn 'The build staged below will NOT run until you REBOOT.'
        $needReboot = $true
    }

    # Endpoint records of removed devices linger as non-present
    # AudioEndpoint devices. Harmless, but they pile up one pair per build.
    Write-EmuStep 'removing stale bridge endpoint records'
    Get-PnpDevice -Class AudioEndpoint -ErrorAction SilentlyContinue |
        Where-Object { $_.FriendlyName -match 'Emusbk' -and $_.Status -ne 'OK' } |
        ForEach-Object { Invoke-EmuNative pnputil @('/remove-device', $_.InstanceId) | Out-Null }

    Write-EmuStep 'removing previous bridge packages'
    Remove-EmuDriverPackages -Published @(Get-EmuBridgePackages)

    # A SERVICE THE SCM STILL KNOWS, WITH NO KEY BEHIND IT, BLOCKS EVERY
    # INSTALL.
    #
    # `sc query` answering anything but 1060 while the registry key is gone
    # means the service was deleted behind the SCM's back - what this
    # project's own uninstall did before 2026-09-18. `AddService` then fails
    # with "Failed to query service configuration. Error = 0x00000002" and
    # the node is rolled back, for our helper and for `pnputil /add-driver
    # /install` alike. One `sc delete` clears it, so clear it rather than
    # stage onto a machine where nothing can install.
    $q = Invoke-EmuNative sc.exe @('query', 'emusbk_bridge')
    if ((($q.Out -join "`n") -notmatch '1060') -and
        -not (Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\emusbk_bridge')) {
        Write-EmuStep 'clearing a stale emusbk_bridge service the SCM still holds'
        Invoke-EmuNative sc.exe @('delete', 'emusbk_bridge') | Out-Null
        Start-Sleep -Milliseconds 500
    }

    Write-EmuStep "staging $Inf"
    $r = Invoke-EmuNative pnputil @('/add-driver', $Inf)
    if ($r.Code -ne 0 -and $r.Code -ne 3010) { throw "pnputil /add-driver failed ($($r.Code))" }

    if ($CreateDefault) { New-EmuBridgeSlot | Out-Null }

    Write-EmuStep 'creating a node per bridge slot'
    $names = Get-EmuBridgeSlotNames
    if ($names.Count -eq 0) {
        if ($Gate) {
            Write-EmuStep '  (no bridge slots - creating one unnamed node for the gates)'
            # An EMPTY name, which Windows PowerShell 5.1 does not pass to a
            # native exe at all (the argument vanishes); 7 passes '' as "".
            $empty = '""'
            if ($PSVersionTable.PSVersion.Major -ge 7) { $empty = '' }
            (Invoke-EmuNative $Helper @('create', $empty)).Out | ForEach-Object { Write-EmuStep "  $_" }
        } else {
            Write-EmuStep '  (no bridge slots - no nodes created)'
            Write-EmuStep '  add bridge endpoints in the panel, or re-run with -Gate'
            Write-EmuStep '  for an unnamed node to point the ioprobe gates at.'
        }
    } else {
        foreach ($n in $names) {
            $r = Invoke-EmuNative $Helper @('create', $n)
            $r.Out | ForEach-Object { Write-EmuStep "  $_" }
            if ($r.Code -ne 0) { Write-EmuWarn "  creating the node for '$n' failed (exit $($r.Code))" }
        }
    }

    Write-Host ''
    (Invoke-EmuNative $Helper @('list')).Out | ForEach-Object { Write-EmuStep $_ }
    Get-PnpDevice -Class AudioEndpoint -ErrorAction SilentlyContinue |
        Where-Object { $_.FriendlyName -match 'Emusbk' -and $_.Status -eq 'OK' } |
        Format-Table -AutoSize Status, FriendlyName | Out-String | Write-Host

    # DefaultDestDir=13: the .sys lives in the DriverStore, never
    # System32\drivers.
    $built = Get-EmuSha256 $sys
    $match = Get-ChildItem (Join-Path $env:SystemRoot 'System32\DriverStore\FileRepository') `
                           -Filter emusbk_bridge.sys -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $built -and (Get-EmuSha256 $_.FullName) -eq $built }
    if ($match) { Write-EmuStep 'deployed .sys matches the package: OK' }
    else        { Write-EmuWarn 'no DriverStore copy matches the package - pnputil may have skipped the copy' }
    if ($needReboot) { Write-Host ''; Write-EmuWarn '*** REBOOT REQUIRED before this build runs ***' }

    # The service carries the bridges' audio, so it comes back now -
    # through Explorer, never as this console's child (Start-EmuHubd) -
    # unless a later install step is about to replace it and start it
    # itself.
    if ($hubdWasRunning -and -not $NoHubdRestart) {
        Write-Host ''
        Start-EmuHubd | Out-Null
    }
    if ($panelWasRunning) {
        Write-Host ''
        Write-EmuStep 'The panel was stopped to release the control device; start it again'
        Write-EmuStep 'when you are ready.'
    }
    return $needReboot
}

# Privilege + take-ownership helper for Uninstall-EmuBridge.
function Enable-EmuPrivilegeType {
    if ('EmuPriv' -as [type]) { return }
    Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class EmuPriv {
  [StructLayout(LayoutKind.Sequential)] struct LUID { public uint Lo; public int Hi; }
  [StructLayout(LayoutKind.Sequential)] struct TP { public int Count; public LUID Luid; public int Attr; }
  [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr h, int a, out IntPtr t);
  [DllImport("advapi32.dll", SetLastError=true)] static extern bool LookupPrivilegeValue(string s, string n, out LUID l);
  [DllImport("advapi32.dll", SetLastError=true)] static extern bool AdjustTokenPrivileges(IntPtr t, bool d, ref TP p, int len, IntPtr pr, IntPtr rl);
  [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
  public static bool Enable(string name) {
    IntPtr t; if (!OpenProcessToken(GetCurrentProcess(), 0x28, out t)) return false;
    LUID l; if (!LookupPrivilegeValue(null, name, out l)) return false;
    TP tp = new TP(); tp.Count = 1; tp.Luid = l; tp.Attr = 0x2;
    return AdjustTokenPrivileges(t, false, ref tp, 0, IntPtr.Zero, IntPtr.Zero) && Marshal.GetLastWin32Error() == 0;
  }
}
"@ -ErrorAction SilentlyContinue
}

function Remove-EmuLockedKeyTree {
    <#  Delete HKLM\$SubPath even when subkeys are owned by SYSTEM - a KMDF
        driver's Services\<name>\State\Wdf is, so a plain delete gets
        Access Denied and orphans it. Admins hold SeTakeOwnershipPrivilege,
        so take ownership, grant ourselves full control, and delete. #>
    param([Parameter(Mandatory)][string]$SubPath)
    if (-not [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($SubPath)) { return }
    Enable-EmuPrivilegeType
    [void][EmuPriv]::Enable('SeTakeOwnershipPrivilege')
    [void][EmuPriv]::Enable('SeRestorePrivilege')
    [void][EmuPriv]::Enable('SeBackupPrivilege')
    $admins = New-Object System.Security.Principal.SecurityIdentifier('S-1-5-32-544')
    $paths = New-Object System.Collections.ArrayList
    $walk = {
        param($p)
        [void]$paths.Add($p)
        try {
            $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($p, $false)
            if ($k) { foreach ($s in $k.GetSubKeyNames()) { & $walk "$p\$s" }; $k.Close() }
        } catch {}
    }
    & $walk $SubPath
    for ($i = $paths.Count - 1; $i -ge 0; $i--) {
        $p = $paths[$i]
        try {
            $k = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($p,
                    [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
                    [System.Security.AccessControl.RegistryRights]::TakeOwnership)
            $s = $k.GetAccessControl([System.Security.AccessControl.AccessControlSections]::None)
            $s.SetOwner($admins); $k.SetAccessControl($s); $k.Close()
        } catch {}
        try {
            $k2 = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($p,
                    [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
                    [System.Security.AccessControl.RegistryRights]::ChangePermissions)
            $a2 = $k2.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Access)
            $a2.AddAccessRule((New-Object System.Security.AccessControl.RegistryAccessRule(
                $admins, 'FullControl', 'ContainerInherit', 'None', 'Allow')))
            $k2.SetAccessControl($a2); $k2.Close()
        } catch {}
    }
    try { [Microsoft.Win32.Registry]::LocalMachine.DeleteSubKeyTree($SubPath, $true) } catch {}
}

function Uninstall-EmuBridge {
    <#
      Remove emusbk_bridge completely, in order:
        0. the agents (the hub service holds \\.\EmusbkBridge open)
        1. every bridge device node (ROOT\emusbk_bridge)
        2. the staged driver package(s) (this SHOULD remove the service key)
        3. the leftover audio-endpoint records
        4. the service - the SCM FIRST, then the key IF the package removal
           left it behind, taking ownership of the SYSTEM-owned Wdf subkey
      The bridge SLOTS (VirtualSlots names) are configuration and are left.

      -Helper: candidate paths to emusbk_bridgedev.exe; the first that
      exists is used, else raw pnputil does the node removal alone.
      -NoHubdRestart leaves the hub service stopped (an uninstall that is
      removing it next).
    #>
    param(
        [string[]]$Helper = @(),
        [switch]$NoHubdRestart
    )
    $eap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $hubdWasRunning = Stop-EmuHubd

        Write-EmuStep 'removing bridge device nodes'
        # The helper is the clean path; fall back to raw pnputil if absent.
        $h = $Helper | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
        if ($h) { & $h remove-all 2>&1 | ForEach-Object { Write-EmuStep "  $_" } }
        Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object {
            $_.Service -eq 'emusbk_bridge' -or
            (($_.InstanceId -like 'ROOT\MEDIA\*' -or $_.InstanceId -like 'ROOT\EMUSBK_BRIDGE\*') -and
             ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds `
                                     -ErrorAction SilentlyContinue).Data -contains 'ROOT\emusbk_bridge'))
        } | ForEach-Object {
            Write-EmuStep "  $($_.InstanceId)"
            Invoke-EmuNative pnputil @('/remove-device', $_.InstanceId) | Out-Null
        }
        Start-Sleep -Seconds 2

        Write-EmuStep 'removing bridge driver packages'
        Remove-EmuDriverPackages -Published @(Get-EmuBridgePackages)

        Write-EmuStep 'removing bridge audio-endpoint records'
        Get-PnpDevice -Class AudioEndpoint -ErrorAction SilentlyContinue |
            Where-Object { $_.FriendlyName -match 'Emusbk Audio Bridge' } |
            ForEach-Object { Invoke-EmuNative pnputil @('/remove-device', $_.InstanceId) | Out-Null }

        # THE SCM IS TOLD FIRST, always. Deleting the key behind its back
        # leaves the Service Control Manager holding the service in memory
        # with no registry behind it, and then EVERY later install fails at
        # `AddService` with "Failed to query service configuration. Error =
        # 0x00000002" - our helper and `pnputil /add-driver /install` alike,
        # until a reboot. Measured 2026-09-18: after the old uninstall,
        # `sc create` answered 1073 (already exists) while `sc query`
        # answered 2 and the key was gone; one `sc delete` cleared it and
        # creates worked again immediately.
        $svcKey = 'SYSTEM\CurrentControlSet\Services\emusbk_bridge'
        $scmKnows = { ((Invoke-EmuNative sc.exe @('query', 'emusbk_bridge')).Out -join "`n") -notmatch '1060' }
        if ((& $scmKnows) -or [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($svcKey)) {
            Write-EmuStep 'removing the emusbk_bridge service'
            Invoke-EmuNative sc.exe @('delete', 'emusbk_bridge') | Out-Null
            Start-Sleep -Milliseconds 500
        }
        if ([Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($svcKey)) {
            Write-EmuStep 'removing the leftover service key'
            try { [Microsoft.Win32.Registry]::LocalMachine.DeleteSubKeyTree($svcKey, $true) } catch {}
            if ([Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($svcKey)) {
                Remove-EmuLockedKeyTree -SubPath $svcKey
            }
            if ([Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($svcKey)) {
                Write-EmuWarn 'service key still present (a subkey is held open); it will clear on reboot.'
            } else {
                Write-EmuStep '  removed.'
            }
        }
        # And the state the next install actually depends on: the SCM must
        # no longer know the name. If it still does - the key deletion above
        # raced it - say so, because an install before the next reboot will
        # fail at AddService.
        if (& $scmKnows) {
            Invoke-EmuNative sc.exe @('delete', 'emusbk_bridge') | Out-Null
            Start-Sleep -Milliseconds 500
            if (& $scmKnows) {
                Write-EmuWarn 'the SCM still holds emusbk_bridge. Installing the'
                Write-EmuWarn 'bridge again before a reboot will fail at AddService.'
            }
        }

        Write-EmuStep 'bridge removed.'
        if ($hubdWasRunning -and -not $NoHubdRestart) { Start-EmuHubd | Out-Null }
    } finally {
        $ErrorActionPreference = $eap
    }
}

# ---------------------------------------------------------------------
# ASIO registration (emusbk_asio.dll)
# ---------------------------------------------------------------------

function Invoke-EmuRegsvr {
    <#
      Register or unregister a COM DLL, and CHECK THE EFFECT - not the
      exit code, and not merely that a key exists.

      TWO TRAPS, and the first one produced the second.

      Start-Process joins an -ArgumentList ARRAY with spaces and quotes
      NOTHING, so the deploy path - "C:\Program Files\Emu USB Audio NG"
      by default - reaches regsvr32 split at the space, LoadLibrary fails
      and it exits 3. Every argument is therefore quoted here.

      This file used to record exit 3 as a regsvr32 quirk to be ignored,
      "measured with the CLSID and all three ASIO entries correctly
      written by the run that reported failure". That measurement was
      confounded: those entries were already there from an earlier
      registration of the IN-TREE DLL, which has no space in its path and
      so really did succeed. Quoted, the identical call exits 0; unquoted
      it exits 3 and registers nothing. The exit code was telling the
      truth all along.

      Which is the second trap. Testing that -Verify EXISTS cannot tell a
      fresh registration from a stale one naming a different copy of the
      DLL, so a silently-failed deploy inherits the previous run's key and
      reports success - the deployed file never becoming the registered
      one. -Verify therefore also checks that InprocServer32 names the
      file we just registered.
    #>
    param(
        [Parameter(Mandatory)][string]$Path,
        [string]$Verify,
        [switch]$VerifyAsioOwned,
        [switch]$Unregister
    )
    if (-not (Test-Path $Path)) { throw "not found: $Path" }
    $Path = (Resolve-Path $Path).ProviderPath

    $argv = @('/s')
    if ($Unregister) { $argv += '/u' }
    $argv += "`"$Path`""

    $proc = Start-Process regsvr32.exe -ArgumentList $argv -Wait -PassThru `
                          -WindowStyle Hidden
    if ($proc.ExitCode -ne 0) {
        Write-EmuWarn "regsvr32 exit $($proc.ExitCode) for $Path"
    }

    # Verify the EFFECT without naming a fixed CLSID.
    #
    # A fixed CLSID cannot be used here: the DLL hands out hardware CLSIDs
    # from a SLOT TABLE (HKLM\SOFTWARE\emusbk\Slots), and a box only holds
    # slot 0 until its identity changes - a new port on a box whose USB
    # serial is unreadable is enough. On 2026-09-20 the 0204 had drifted to
    # slot 5 ("#3") and the Tracker Pre to slot 4 ("#2"), leaving slot 0
    # empty, so a perfectly good registration aborted the installer at the
    # last step - after the drivers were in and before the hub service was
    # started, which is the worst place to stop.
    #
    # So: every emusbk ASIO entry must resolve to a CLSID whose
    # InprocServer32 names the file we just registered. Nothing registered
    # at all is NOT an error - a machine with no box connected and no
    # virtual endpoints has nothing to register - but an entry pointing at
    # some other copy of the DLL is exactly the stale-registration trap
    # this function exists to catch.
    if ($VerifyAsioOwned -and -not $Unregister) {
        $entries = Get-ChildItem 'HKLM:\SOFTWARE\ASIO' -ErrorAction SilentlyContinue |
                   Where-Object { $_.PSChildName -like '*(emusbk)*' -or
                                  $_.PSChildName -like 'Vasio*' }
        if (-not $entries) {
            Write-EmuWarn 'no emusbk ASIO entries registered (no device and no virtual slot?)'
            return
        }
        $ours = 0
        foreach ($e in $entries) {
            $clsid = (Get-ItemProperty $e.PSPath -Name 'CLSID' -ErrorAction SilentlyContinue).CLSID
            if (-not $clsid) { continue }
            $srv = (Get-ItemProperty "Registry::HKEY_CLASSES_ROOT\CLSID\$clsid\InprocServer32" `
                                     -ErrorAction SilentlyContinue).'(default)'
            if ($srv -eq $Path) { $ours++ }
            elseif ($srv)       { throw "ASIO entry '$($e.PSChildName)' names a DIFFERENT file - $srv (expected $Path)" }
            else                { throw "ASIO entry '$($e.PSChildName)' has no InprocServer32 - registration did not take" }
        }
        if ($ours -eq 0) { throw "registration did not take - no ASIO entry resolves to $Path" }
        return
    }

    if (-not $Verify) { return }

    $present = Test-Path $Verify
    if ($Unregister) {
        if ($present) { Write-EmuWarn "still present after unregister: $Verify" }
        return
    }
    if (-not $present) {
        throw "registration did not take - $Verify was not created by $Path"
    }

    # The key existing is not enough - it may name a different copy.
    $server = (Get-ItemProperty "$Verify\InprocServer32" -ErrorAction SilentlyContinue).'(default)'
    if ($server -and $server -ne $Path) {
        throw "registration names a DIFFERENT file - $Verify -> $server (expected $Path)"
    }
}

function Show-EmuAsioEntries {
    <# Print the ASIO entries this driver currently owns. #>
    $e = Get-ChildItem 'HKLM:\SOFTWARE\ASIO' -ErrorAction SilentlyContinue |
         Where-Object { $_.PSChildName -like '*(emusbk)*' }
    if ($e) { $e | ForEach-Object { Write-EmuStep $_.PSChildName } }
    else    { Write-EmuWarn '(none - no E-mu USB device currently connected)' }
}

function Register-EmuAsio {
    <#
      Register a deployed emusbk_asio.dll and prove every ASIO entry names
      it. Registration enumerates the CONNECTED devices and writes one
      CLSID slot per device; a box already bound keeps its slot and name
      even when it is switched off (DllRegisterServer).
    #>
    param([Parameter(Mandatory)][string]$Dll)
    Write-EmuStep 'unregistering any prior instance'
    Invoke-EmuRegsvr -Path $Dll -Unregister

    Write-EmuStep "registering $Dll"
    # Not a fixed CLSID: that one is hardware SLOT 0, and a box only holds
    # it until its identity changes. See Invoke-EmuRegsvr.
    Invoke-EmuRegsvr -Path $Dll -VerifyAsioOwned

    Write-Host ''
    # The version of the DLL that is actually THERE, read from the file,
    # not a reading of the source header. The two differ exactly when a
    # deploy did not happen, which is the moment this line is the only
    # thing that would tell you.
    $deployed = 'unknown'
    try { $deployed = (Get-Item $Dll).VersionInfo.FileVersion } catch { }
    Write-EmuHead "Registered ASIO entries (emusbk_asio $deployed)"
    Show-EmuAsioEntries
}

function Unregister-EmuAsio {
    <#
      Unregister every given copy of emusbk_asio.dll that exists, then
      scrub the COM and ASIO keys an older build could have left.

      -Purge also removes the CONFIGURATION: HKLM\SOFTWARE\emusbk (the
      hardware slot bindings and the virtual/bridge slot names) and every
      user's HKCU\Software\emusbk (routing, mixer, presets). Unregistering
      alone keeps both on purpose: the slot bindings are what keep a DAW
      project pointing at the same box after a reinstall.
    #>
    param(
        [string[]]$Dll = @(),
        [switch]$Purge
    )
    foreach ($d in $Dll) {
        if ($d -and (Test-Path $d)) {
            Write-EmuStep "unregistering $d"
            Invoke-EmuRegsvr -Path $d -Unregister
        }
    }

    Write-EmuHead 'Scrubbing registry'
    # The legacy single-device names an early build registered under.
    Remove-EmuKey -Path 'HKLM:\SOFTWARE\ASIO\E-mu 0204 (emusbk)',
                        'Registry::HKEY_CLASSES_ROOT\CLSID\{B7E4D5A1-2F3D-4A8B-9C1E-7D5A8C3F2E4B}'
    if ($Purge) {
        Remove-EmuKey -Path 'HKLM:\SOFTWARE\emusbk'
        Write-EmuHead 'Removing per-user settings'
        Remove-EmuUserSettings
    }
}

# ---------------------------------------------------------------------
# THE FACTORY DRIVER - E-MU's own (Creative's) "E-MU USB Audio" package -
# found, removed, and what it leaves cleaned (owner, 2026-10-16).
#
# It binds the very boxes ours does (emaud.inf: USB\VID_041E&PID_3F02,
# 3F04, 3F0A, 3F19 &MI_00) and it is Microsoft-signed, so Windows ranks it
# ABOVE our test-signed driver: left in the store, it takes a box back. Its
# own uninstaller does not remove it - measured on the Windows 10 notebook
# with application 1.30 + driver 6.0.1.1 (package 1.02.00.0029), installed
# and uninstalled between snapshots: the driver package stays, half
# registered (pnputil lists it, the driver database does not), its files
# deleted, so the box sits at code 39; the emusba10 service entry, product
# registration, Creative's shared files, the InstallShield 9 runtime and
# Creative's signing certificate all stay too.
#
# Found by NAME and CONTENT, never by a list of what one machine had: a
# store package is the factory one when its INF installs emusba10.sys -
# read from the INF itself, because pnputil's output is translated on
# other languages and the driver database may not list it.
#
# SHARED pieces - product registration, Creative's shared files and PID
# installer, INRES.DLL, UpdReg and Ctregrun, Creative's certificate, the
# Creative Tech keys - go only when no OTHER Creative product is installed;
# the InstallShield 9 runtime only when no other program's uninstaller
# uses it. Windows' own records stay: the wdmaud aliases in Drivers32
# (added for any audio device) and the audio service's store of endpoints
# it has seen (MMDevices; only that service may delete it, and an endpoint
# whose device is gone shows nowhere).
# ---------------------------------------------------------------------
$script:EmuFactoryGuids = @(
    '{1C99893D-BC98-4456-AA3E-B67AB42301A6}',    # "E-MU USB Audio", the master package
    '{2CE8719B-0EA4-4911-A1EF-D9AAC800C53A}')    # the control panel application
$script:EmuFactoryEntries = @('E-MU Control', 'E-MU USB Audio', 'E-MU USB Audio Windows Drivers')
$script:EmuFactoryPidGuid = '{23A1BE2A-32D5-4232-B375-AB805B50774B}'    # Creative's PID installer
$script:EmuFactoryRuntime = 'InstallShield\\Professional\\RunTime|INSTAL~1\\PROFES~1\\RunTime'

function Open-EmuRegKey {
    <#  A native path (HKEY_LOCAL_MACHINE\... or HKEY_USERS\...) opened
        through .NET in the 64-bit view, or $null. Through .NET, not the
        registry provider: key names may hold "/" (PnpLockdownFiles), and
        the provider is slow to list large keys. #>
    param([Parameter(Mandatory)][string]$Native, [bool]$Writable = $false)
    if ($Native -notmatch '^(HKEY_LOCAL_MACHINE|HKEY_USERS)\\(.+)$') { return $null }
    $hive = 'LocalMachine'; if ($Matches[1] -eq 'HKEY_USERS') { $hive = 'Users' }
    $sub = $Matches[2]
    $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey($hive, [Microsoft.Win32.RegistryView]::Registry64)
    try { return $base.OpenSubKey($sub, $Writable) } catch { return $null }
}

function Remove-EmuRegKey {
    <#  Delete a key (native path) and everything under it; -IfEmpty only
        when it has no subkeys and no values. $true when it was deleted. #>
    param([Parameter(Mandatory)][string]$Native, [switch]$IfEmpty)
    $k = Open-EmuRegKey $Native
    if (-not $k) { return $false }
    $empty = ($k.SubKeyCount -eq 0 -and $k.ValueCount -eq 0)
    $k.Close()
    if ($IfEmpty -and -not $empty) { return $false }
    $i = $Native.LastIndexOf('\')
    $parent = Open-EmuRegKey $Native.Substring(0, $i) $true
    if (-not $parent) { throw "cannot open the parent of $Native for writing" }
    try { $parent.DeleteSubKeyTree($Native.Substring($i + 1), $false) } finally { $parent.Close() }
    return $true
}

function Find-EmuRegData {
    <#  The keys under Root (a native path, HKEY_...) holding a value whose
        DATA contains Text - reg.exe's own search, which is fast; its key
        lines are not translated, only its summary line is, and that one
        does not start with HKEY_. #>
    param([Parameter(Mandatory)][string]$Root, [Parameter(Mandatory)][string]$Text)
    $r = Invoke-EmuNative 'reg.exe' @('query', $Root, '/s', '/f', $Text, '/d')
    return @($r.Out | Where-Object { $_ -match '^HKEY_' } | ForEach-Object { $_.Trim() })
}

function Close-EmuProgramGracefully {
    <#  Close the programs running these executables the way Windows does
        at logoff - Restart Manager's shutdown: WM_QUERYENDSESSION and
        WM_ENDSESSION, then WM_CLOSE - so they exit through their own
        code and take their tray icons with them. Killed instead, a tray
        program leaves its icon behind until the mouse passes over it
        (the factory control panel did, 2026-10-16). Returns Restart
        Manager's error code, 0 when they were closed. #>
    param([Parameter(Mandatory)][string[]]$Path)
    if (-not ('EmuRestartManager' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class EmuRestartManager {
    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    static extern int RmStartSession(out uint session, int flags, StringBuilder key);
    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    static extern int RmRegisterResources(uint session, uint nFiles, string[] files,
                                          uint nApps, IntPtr apps, uint nServices, string[] services);
    [DllImport("rstrtmgr.dll")]
    static extern int RmShutdown(uint session, uint flags, IntPtr callback);
    [DllImport("rstrtmgr.dll")]
    static extern int RmEndSession(uint session);
    public static int Shutdown(string[] files) {
        uint session;
        int r = RmStartSession(out session, 0, new StringBuilder(64));
        if (r != 0) return r;
        try {
            r = RmRegisterResources(session, (uint)files.Length, files, 0, IntPtr.Zero, 0, null);
            if (r != 0) return r;
            return RmShutdown(session, 0, IntPtr.Zero);
        } finally { RmEndSession(session); }
    }
}
'@
    }
    return [EmuRestartManager]::Shutdown($Path)
}

function Get-EmuFactoryPackages {
    <#  The factory driver's packages in the driver store (oemNN.inf): the
        INFs that install emusba10.sys. #>
    Get-EmuStorePackages -SysPattern 'emusba10\.sys'
}

function Get-EmuFactoryPlan {
    <#
      Everything of the factory driver and application on this machine, as
      the ORDERED list of removals Remove-EmuFactoryDriver performs:
      @{ Kind; Target; Extra }. Empty when nothing of it is here - the
      shared Creative pieces are never touched on a machine that has no
      trace of the E-MU package itself.
    #>
    $plan = New-Object System.Collections.Generic.List[object]
    $seen = @{}
    function Add-Step([string]$Kind, [string]$Target, [string]$Extra = '') {
        $id = "$Kind|$Target|$Extra".ToLowerInvariant()
        if ($seen.ContainsKey($id)) { return }
        $seen[$id] = 1
        $plan.Add([pscustomobject]@{ Kind = $Kind; Target = $Target; Extra = $Extra })
    }
    function Test-Key([string]$Native) { return (Test-Path -LiteralPath "Registry::$Native") }

    $pf86 = ${env:ProgramFiles(x86)}; if (-not $pf86) { $pf86 = $env:ProgramFiles }
    $cf86 = ${env:CommonProgramFiles(x86)}; if (-not $cf86) { $cf86 = $env:CommonProgramFiles }
    $cp = Join-Path $pf86 'Creative Professional'
    $isInfo = Join-Path $pf86 'InstallShield Installation Information'
    $startCp = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Creative Professional'
    $pubDesk = Join-Path $env:PUBLIC 'Desktop'
    $sys = $env:SystemRoot
    $roots = @('HKEY_LOCAL_MACHINE\SOFTWARE', 'HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node')
    $classRoots = @('HKEY_LOCAL_MACHINE\SOFTWARE\Classes', 'HKEY_LOCAL_MACHINE\SOFTWARE\Classes\WOW6432Node')
    $users = @(Get-EmuUserHives | ForEach-Object { $_.PSChildName })

    # ---- is there anything of it at all? ----
    $packages = @(Get-EmuFactoryPackages)
    $driverFiles = @('System32\drivers\emusba10.sys', 'System32\drivers\emusba10.dat', 'System32\emasio.dll',
                     'System32\emaudsv.exe', 'System32\emcoinst.dll', 'SysWOW64\emasio.dll', 'emasio.dat') |
                   ForEach-Object { Join-Path $sys $_ } | Where-Object { Test-Path -LiteralPath $_ }
    $entries = @()
    foreach ($r in $roots) {
        $u = "$r\Microsoft\Windows\CurrentVersion\Uninstall"
        foreach ($n in ($script:EmuFactoryEntries + $script:EmuFactoryGuids)) { if (Test-Key "$u\$n") { $entries += "$u\$n" } }
        # Another version may use other GUIDs: the entry's own words say whose it is.
        Get-ChildItem -LiteralPath "Registry::$u" -ErrorAction SilentlyContinue | ForEach-Object {
            $p = Get-ItemProperty -LiteralPath $_.PSPath -ErrorAction SilentlyContinue
            if ($p.DisplayName -eq 'E-MU USB Audio' -or "$($p.InstallLocation)" -like '*\Creative Professional\E-MU USB Audio*') {
                $entries += "$u\$($_.PSChildName)"
            }
        }
    }
    # Programs and Features' cache of each entry's size and use, which
    # outlives the entry.
    $arpCache = @(($script:EmuFactoryEntries + $script:EmuFactoryGuids + @($entries | ForEach-Object { Split-Path -Leaf $_ })) |
                  ForEach-Object { "HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\App Management\ARPCache\$_" } |
                  Where-Object { Test-Key $_ })
    $services = @('emaudsv', 'emusba10') | Where-Object { Test-Key "HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\$_" }
    $appDirs = @((Join-Path $cp 'E-MU USB Audio'), (Join-Path $cp 'Program')) | Where-Object { Test-Path -LiteralPath $_ }
    $isDirs = @($script:EmuFactoryGuids | ForEach-Object { Join-Path $isInfo $_ } | Where-Object { Test-Path -LiteralPath $_ })
    # Its driver setup tool (ctzapxx.exe) leaves its log in the Temp folder
    # it ran from - the user's who ran setup, or Windows' own - beside its
    # REBOOT GATE: an empty install.bin (uninstall.bin after an uninstall)
    # whose deletion it schedules for the next restart. Finding that file
    # still there, the factory setup says Windows was not restarted and
    # stops. Only a Temp folder holding CTZapLog.txt is theirs: install.bin
    # alone is too common a name.
    $zapTemps = @(@((Join-Path $sys 'Temp')) + @(Get-ChildItem -LiteralPath (Split-Path $env:PUBLIC) -Directory -Force -ErrorAction SilentlyContinue |
                    ForEach-Object { Join-Path $_.FullName 'AppData\Local\Temp' }) |
                  Where-Object { Test-Path -LiteralPath (Join-Path $_ 'CTZapLog.txt') })
    $found = $packages -or $driverFiles -or $entries -or $arpCache -or $services -or $appDirs -or $isDirs -or $zapTemps -or
             (Test-Key 'HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Creative Tech\E-MU USB Audio') -or
             (Test-Path -LiteralPath (Join-Path $pf86 'Creative\Shared Files\EmuAudio.pid'))
    if (-not $found) { return @() }

    # ---- the driver: running parts first, then the package, then its leftovers ----
    if (Get-Process -Name 'EmuUsbAudioCP' -ErrorAction SilentlyContinue) { Add-Step 'Process' 'EmuUsbAudioCP' }
    if ($services -contains 'emaudsv') { Add-Step 'ServiceStop' 'emaudsv' }
    foreach ($p in $packages) { Add-Step 'Package' $p }
    # Its audio endpoints ("Speakers (E-MU 0204 | USB)"): devices whose
    # parent is a box's interface. Ours makes none there - the boxes'
    # interfaces are vendor class and our driver is no audio miniport - so
    # every one is the factory driver's. Removing the package leaves them
    # as hidden, non-present devices.
    Get-PnpDevice -Class AudioEndpoint -ErrorAction SilentlyContinue | ForEach-Object {
        $parent = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Parent -ErrorAction SilentlyContinue).Data
        if ("$parent" -match '^USB\\VID_041E&PID_3F(02|04|0A|19)&MI_') { Add-Step 'Device' $_.InstanceId $_.FriendlyName }
    }
    # Its device interfaces on a box's interface (kernel streaming Audio,
    # Render, Capture, Midi, Control): Windows keeps their records while
    # the box stays plugged in, even once ours is bound in its place. Ours
    # registers only {73CDF6FF-...} (kernel/transport/emusbk_guid.h).
    $dc = 'HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\DeviceClasses'
    $k = Open-EmuRegKey $dc
    if ($k) {
        try {
            foreach ($g in $k.GetSubKeyNames()) {
                if ($g -ieq '{73CDF6FF-CDDD-43C3-A50D-27E2382B8353}') { continue }
                $gk = $k.OpenSubKey($g)
                if (-not $gk) { continue }
                try {
                    $gk.GetSubKeyNames() | Where-Object { $_ -match '^##\?#USB#VID_041E&PID_3F(02|04|0A|19)&MI_' } |
                        ForEach-Object { Add-Step 'Key' "$dc\$g\$_" }
                } finally { $gk.Close() }
            }
        } finally { $k.Close() }
    }
    foreach ($s in $services) { Add-Step 'ServiceDelete' $s }
    foreach ($f in $driverFiles) { Add-Step 'File' $f }
    # Windows' list of protected driver files. Through .NET: the registry
    # provider took 40 s to list its ~850 keys on the notebook, .NET 9 ms.
    foreach ($r in $roots) {
        $lk = "$r\Microsoft\Windows\CurrentVersion\Setup\PnpLockdownFiles"
        $k = Open-EmuRegKey $lk
        if (-not $k) { continue }
        try {
            $k.GetSubKeyNames() | Where-Object { $_ -match '/(emasio\.(dll|dat)|emusba10\.(sys|dat)|emaudsv\.exe|emcoinst\.dll)$' } |
                ForEach-Object { Add-Step 'Key' "$lk\$_" }
        } finally { $k.Close() }
    }
    # Its ASIO entries are named after each box ("ASIO E-MU 0204 | USB"):
    # found by the DLL their CLSID loads.
    for ($i = 0; $i -lt 2; $i++) {
        $asio = "$($roots[$i])\ASIO"
        Get-ChildItem -LiteralPath "Registry::$asio" -ErrorAction SilentlyContinue | ForEach-Object {
            $clsid = (Get-ItemProperty -LiteralPath $_.PSPath -ErrorAction SilentlyContinue).CLSID
            if (-not $clsid) { return }
            $srv = (Get-ItemProperty -LiteralPath "Registry::$($classRoots[$i])\CLSID\$clsid\InprocServer32" -ErrorAction SilentlyContinue).'(default)'
            if ($srv -and (Split-Path -Leaf $srv) -ieq 'emasio.dll') {
                Add-Step 'Key' "$asio\$($_.PSChildName)"
                Add-Step 'Key' "$($classRoots[$i])\CLSID\$clsid"
            }
        }
        # Its map of box interface -> ASIO class, one value per box.
        $map = "$($roots[$i])\E-MU\{EB5A82E1-B4E7-47e8-97B0-F0751F97C2D1}"
        if (Test-Key $map) { Add-Step 'Key' $map }
    }

    # Its private kernel-streaming categories (Audio, Control, Midi; see
    # docs/emu-control-surface.md), emptied by the package's removal.
    foreach ($g in '{4B8F9AFB-EE9F-4890-94EC-636414BD3768}', '{50894FA4-9206-4A91-8728-CF6F268F271D}',
                   '{83BDBE60-0C31-4634-9C95-F4DF21DEA769}') {
        Add-Step 'KeyIfEmpty' "HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\DeviceClasses\$g"
    }

    # ---- the application ----
    foreach ($e in $entries) { Add-Step 'Key' $e }
    foreach ($c in $arpCache) { Add-Step 'Key' $c }
    foreach ($d in $appDirs) { Add-Step 'Dir' $d }
    Get-ChildItem -LiteralPath $cp -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^E-MU .* USB$' } |
        ForEach-Object { Add-Step 'Dir' $_.FullName }
    foreach ($g in $script:EmuFactoryGuids) { if (Test-Path -LiteralPath (Join-Path $isInfo $g)) { Add-Step 'Dir' (Join-Path $isInfo $g) } }
    if (Test-Path -LiteralPath (Join-Path $startCp 'E-MU USB Audio')) { Add-Step 'Dir' (Join-Path $startCp 'E-MU USB Audio') }
    Get-ChildItem -LiteralPath $startCp -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '^E-MU .* USB Documents$' } |
        ForEach-Object { Add-Step 'Dir' $_.FullName }
    foreach ($f in (Join-Path $pubDesk 'E-MU USB Audio Application.lnk'),
                   (Join-Path $pf86 'Creative\Shared Files\EmuAudio.pid'),
                   (Join-Path $pf86 'Creative\Shared Files\emuedsp.dat')) {
        if (Test-Path -LiteralPath $f) { Add-Step 'File' $f }
    }
    # InstallShield's silent-run log, left in the Windows folder by the
    # driver's silent uninstaller.
    $slog = Join-Path $sys 'setuplog'
    if ((Test-Path -LiteralPath $slog) -and ((Get-Content -LiteralPath $slog -TotalCount 1 -ErrorAction SilentlyContinue) -eq '[InstallShield Silent]')) {
        Add-Step 'File' $slog
    }
    foreach ($t in $zapTemps) {
        foreach ($n in 'install.bin', 'uninstall.bin') {
            $f = Join-Path $t $n
            if ((Test-Path -LiteralPath $f) -and (Get-Item -LiteralPath $f -Force).Length -eq 0) { Add-Step 'File' $f }
            # Its delete-at-restart entry goes too: nothing is left for
            # the restart to do.
            Add-Step 'PendingDelete' $f
        }
        foreach ($f in @((Join-Path $t 'CTZapLog.txt'), (Join-Path $t 'ctzphelp.txt')) +
                       @(Get-ChildItem -LiteralPath $t -Filter 'Ctf*.xlx' -Force -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })) {
            if (Test-Path -LiteralPath $f) { Add-Step 'File' $f }
        }
        # InstallShield's extraction folder of the package, left when its
        # setup ended without the restart: a {GUID} folder holding the
        # master package's own.
        foreach ($d in @(Get-ChildItem -LiteralPath $t -Directory -Force -ErrorAction SilentlyContinue)) {
            if ($d.Name -notmatch '^\{[0-9A-Fa-f-]{36}\}$') { continue }
            foreach ($g in $script:EmuFactoryGuids) {
                if (Test-Path -LiteralPath (Join-Path $d.FullName $g)) { Add-Step 'Dir' $d.FullName; break }
            }
        }
    }
    foreach ($r in $roots) {
        foreach ($k in 'Creative Tech\E-MU USB Audio', 'Creative Tech\Installation\Log\E-MU USB Audio',
                       'Creative Tech\Software Installed\E-MU USB Audio',
                       'Creative Tech\Software Installed\Software Update\1033\E-MU USB Audio',
                       'Creative Professional\E-MU USB Audio', 'Creative Professional\E-MU USB Audio Control Panel',
                       'Microsoft\Windows\CurrentVersion\App Paths\EmuUsbAudioCP.exe') {
            if (Test-Key "$r\$k") { Add-Step 'Key' "$r\$k" }
        }
        $run = "$r\Microsoft\Windows\CurrentVersion\Run"
        $rk = Get-Item -LiteralPath "Registry::$run" -ErrorAction SilentlyContinue
        if ($rk) { foreach ($v in $rk.GetValueNames()) { if ("$($rk.GetValue($v))" -match 'EmuUsbAudioCP\.exe') { Add-Step 'Value' $run $v } } }
    }
    foreach ($sid in $users) {
        $k = "HKEY_USERS\$sid\Software\Creative Professional\E-MU USB Audio Control Panel"
        if (Test-Key $k) { Add-Step 'Key' $k }
        $run = "HKEY_USERS\$sid\Software\Microsoft\Windows\CurrentVersion\Run"
        $rk = Get-Item -LiteralPath "Registry::$run" -ErrorAction SilentlyContinue
        if ($rk) { foreach ($v in $rk.GetValueNames()) { if ("$($rk.GetValue($v))" -match 'EmuUsbAudioCP\.exe') { Add-Step 'Value' $run $v } } }
    }

    # ---- the pieces Creative's other products share ----
    $mine = @('E-MU USB Audio', 'Creative Product Registration', 'PID', 'Software Update')
    $others = @(Get-ChildItem -LiteralPath 'Registry::HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Creative Tech\Software Installed' -ErrorAction SilentlyContinue |
                Where-Object { $mine -notcontains $_.PSChildName } | ForEach-Object { $_.PSChildName })
    $mineDirs = @('E-MU USB Audio', 'Program', 'Product Registration')
    $others += @(Get-ChildItem -LiteralPath $cp -Directory -ErrorAction SilentlyContinue |
                 Where-Object { ($mineDirs -notcontains $_.Name) -and ($_.Name -notmatch '^E-MU .* USB$') } |
                 ForEach-Object { $_.FullName })
    $others += @(Get-ChildItem -LiteralPath (Join-Path $pf86 'Creative') -Directory -ErrorAction SilentlyContinue |
                 Where-Object { $_.Name -ne 'Shared Files' } | ForEach-Object { $_.FullName })
    if ($others) {
        Add-Step 'Note' "Creative's shared parts kept - also used by: $($others -join ', ')"
    } else {
        foreach ($d in (Join-Path $cp 'Product Registration'), (Join-Path $env:ProgramData 'Creative Professional'),
                       (Join-Path $isInfo $script:EmuFactoryPidGuid)) {
            if (Test-Path -LiteralPath $d) { Add-Step 'Dir' $d }
        }
        foreach ($f in (Join-Path $startCp 'Product Registration.lnk'), (Join-Path $pubDesk 'Creative Professional Product Registration.lnk'),
                       (Join-Path $pf86 'Creative\Shared Files\CTRegSvr.exe'), (Join-Path $pf86 'Creative\Shared Files\PdtIdMgr.pid'),
                       (Join-Path $sys 'Ctregrun.exe'), (Join-Path $sys 'Updreg.exe')) {
            if (Test-Path -LiteralPath $f) { Add-Step 'File' $f }
        }
        # INRES.DLL is a common name: only Creative's own copy.
        foreach ($f in (Join-Path $sys 'System32\INRES.DLL'), (Join-Path $sys 'SysWOW64\INRES.DLL')) {
            if ((Test-Path -LiteralPath $f) -and (Get-Item -LiteralPath $f).VersionInfo.CompanyName -match 'Creative') { Add-Step 'File' $f }
        }
        foreach ($r in $roots) {
            foreach ($k in 'Creative Tech', 'Creative Professional', 'Microsoft\Windows\CurrentVersion\App Paths\CTRegSvr.exe') {
                if (Test-Key "$r\$k") { Add-Step 'Key' "$r\$k" }
            }
        }
        # The driver setup tool's database, shared by Creative's drivers;
        # here it only names INRES.DLL.
        $ctl = 'HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Creative Tech'
        if (Test-Key $ctl) { Add-Step 'Key' $ctl }
        foreach ($r in $roots) {
            $run = "$r\Microsoft\Windows\CurrentVersion\Run"
            $rk = Get-Item -LiteralPath "Registry::$run" -ErrorAction SilentlyContinue
            if ($rk) { foreach ($v in $rk.GetValueNames()) { if ("$($rk.GetValue($v))" -match '\\Updreg\.exe') { Add-Step 'Value' $run $v } } }
        }
        foreach ($sid in $users) {
            foreach ($k in "HKEY_USERS\$sid\Software\Creative Tech", "HKEY_USERS\$sid\Software\Creative Professional",
                           "HKEY_USERS\${sid}_Classes\VirtualStore\MACHINE\SOFTWARE\WOW6432Node\Creative Professional") {
                if (Test-Key $k) { Add-Step 'Key' $k }
            }
        }
        Get-ChildItem Cert:\LocalMachine\TrustedPublisher -ErrorAction SilentlyContinue |
            Where-Object { $_.Subject -match '(^|,\s*)O=Creative Labs Inc(,|$)' } |
            ForEach-Object { Add-Step 'Cert' "Cert:\LocalMachine\TrustedPublisher\$($_.Thumbprint)" $_.Subject }
    }

    # ---- the InstallShield 9 runtime, when nothing else's uninstaller needs it ----
    $rt = Join-Path $cf86 'InstallShield\Professional\RunTime'
    if (Test-Path -LiteralPath $rt) {
        $rtUsers = @()
        foreach ($r in $roots) {
            Get-ChildItem -LiteralPath "Registry::$r\Microsoft\Windows\CurrentVersion\Uninstall" -ErrorAction SilentlyContinue | ForEach-Object {
                $name = $_.PSChildName
                if ($entries -contains "$r\Microsoft\Windows\CurrentVersion\Uninstall\$name") { return }
                $us = (Get-ItemProperty -LiteralPath $_.PSPath -ErrorAction SilentlyContinue).UninstallString
                if ("$us" -match $script:EmuFactoryRuntime) { $rtUsers += $name }
            }
        }
        if ($rtUsers) {
            Add-Step 'Note' "InstallShield 9 runtime kept - also used by: $($rtUsers -join ', ')"
        } else {
            # Its COM registrations: type libraries and classes whose file is
            # in the runtime, then the interfaces that name them. Through
            # reg.exe's own data search: walking every class and interface
            # key from here took 83 s on the notebook.
            foreach ($cr in $classRoots) {
                $tlbs = @{}; $clsids = @{}
                foreach ($needle in 'InstallShield\Professional\RunTime', 'PROFES~1\RunTime') {
                    foreach ($k in (Find-EmuRegData "$cr\TypeLib" $needle)) {
                        if ($k -match '\\TypeLib\\(\{[^}]+\})\\') { $tlbs[$Matches[1].ToUpperInvariant()] = 1 }
                    }
                    foreach ($k in (Find-EmuRegData "$cr\CLSID" $needle)) {
                        if ($k -match '\\CLSID\\(\{[^}]+\})\\(InprocServer32|LocalServer32|InprocHandler32)$') { $clsids[$Matches[1].ToUpperInvariant()] = 1 }
                    }
                }
                foreach ($g in @($tlbs.Keys) + @($clsids.Keys)) {
                    foreach ($k in (Find-EmuRegData "$cr\Interface" $g)) {
                        if ($k -match '^(.*\\Interface\\\{[^}]+\})\\(TypeLib|ProxyStubClsid32|ProxyStubClsid)$') { Add-Step 'Key' $Matches[1] }
                    }
                }
                foreach ($g in $tlbs.Keys) { Add-Step 'Key' "$cr\TypeLib\$g" }
                foreach ($g in $clsids.Keys) { Add-Step 'Key' "$cr\CLSID\$g" }
            }
            Add-Step 'Dir' (Join-Path $rt '09')
            foreach ($f in 'IsProBE.tlb', 'Objectps.dll', 'iKernel.rgs') {
                if (Test-Path -LiteralPath (Join-Path $rt $f)) { Add-Step 'File' (Join-Path $rt $f) }
            }
        }
    }

    # ---- folders and keys left empty ----
    foreach ($d in $cp, (Join-Path $pf86 'Creative\Shared Files'), (Join-Path $pf86 'Creative'), $startCp,
                   $rt, (Join-Path $cf86 'InstallShield\Professional'), (Join-Path $cf86 'InstallShield')) {
        Add-Step 'DirIfEmpty' $d
    }
    foreach ($r in $roots) {
        foreach ($k in 'Creative Tech\Software Installed\Software Update\1033', 'Creative Tech\Software Installed\Software Update',
                       'Creative Tech\Software Installed', 'Creative Tech\Installation\Log\E-MU USB Audio\1033',
                       'Creative Tech\Installation\Log', 'Creative Tech\Installation', 'Creative Tech',
                       'Creative Professional', 'E-MU', 'ASIO') {
            Add-Step 'KeyIfEmpty' "$r\$k"
        }
    }
    foreach ($sid in $users) {
        foreach ($k in "HKEY_USERS\$sid\Software\Creative Professional", "HKEY_USERS\$sid\Software\Creative Tech") { Add-Step 'KeyIfEmpty' $k }
        # The control panel's writes to HKLM, redirected: the chain above
        # the Creative key it leaves, which Windows recreates when needed.
        $vs = "HKEY_USERS\${sid}_Classes\VirtualStore"
        foreach ($k in "$vs\MACHINE\SOFTWARE\WOW6432Node", "$vs\MACHINE\SOFTWARE", "$vs\MACHINE", $vs) { Add-Step 'KeyIfEmpty' $k }
    }
    return $plan.ToArray()
}

function Remove-EmuFactoryDriver {
    <#
      Remove the factory E-MU driver and application, and what they leave
      (Get-EmuFactoryPlan says what that is). -WhatIf lists it only.
      -Backup <dir>: everything removed is kept there first - files and
      folders moved under it by their full path, keys exported to .reg
      files, driver packages exported, the certificate saved - so a
      mistake can be put back.

      Returns $true when every step succeeded (or nothing was there).
      -RebootRequired ([ref]$var): set to $true when Windows finishes the
      removal only at the next restart (a box still in use).

      Of running programs it stops only the factory ones - its control
      panel and its emaudsv service. A program with its ASIO DLL loaded is
      left running: the DLL is moved into the backup (a loaded file can be
      moved, not deleted), and its device waits for the restart.
    #>
    param([string]$Backup = '', [switch]$WhatIf, [ref]$RebootRequired)

    $reboot = $false

    $plan = @(Get-EmuFactoryPlan)
    if (-not $plan) { Write-EmuStep 'no factory E-MU driver or application found'; return $true }
    if ($WhatIf) {
        foreach ($a in $plan) { Write-EmuStep ("{0,-13} {1} {2}" -f $a.Kind, $a.Target, $a.Extra) }
        return $true
    }
    if ($Backup) { New-Item -ItemType Directory -Path $Backup -Force | Out-Null }
    $n = 0; $failed = 0
    function Save-Key([string]$Native) {
        if (-not $Backup) { return $true }
        $script:EmuFactoryRegNo++
        $out = Join-Path $Backup ("reg\{0:D4}.reg" -f $script:EmuFactoryRegNo)
        New-Item -ItemType Directory -Path (Split-Path $out) -Force | Out-Null
        return ((Invoke-EmuNative 'reg.exe' @('export', $Native, $out, '/y')).Code -eq 0)
    }
    function Save-Path([string]$Path) {
        # The item itself is MOVED into the backup; without one, deleted.
        if (-not $Backup) { Remove-Item -LiteralPath $Path -Recurse -Force -ErrorAction Stop; return }
        $dst = Join-Path (Join-Path $Backup 'files') ($Path -replace '^[A-Za-z]:\\', '')
        New-Item -ItemType Directory -Path (Split-Path $dst) -Force | Out-Null
        Move-Item -LiteralPath $Path -Destination $dst -Force -ErrorAction Stop
    }
    $script:EmuFactoryRegNo = 0
    Write-EmuHead 'Factory E-MU driver and application'
    foreach ($a in $plan) {
        # A step whose target is already gone is no step: $did goes false.
        # (break, not continue: inside a switch, continue only leaves it.)
        $did = $true
        try {
            switch ($a.Kind) {
                'Note' { Write-EmuStep $a.Target; $did = $false }
                'Process' {
                    $procs = @(Get-Process -Name $a.Target -ErrorAction SilentlyContinue)
                    if (-not $procs) { $did = $false; break }
                    $paths = @($procs | ForEach-Object { $_.Path } | Where-Object { $_ } | Select-Object -Unique)
                    $rm = -1
                    if ($paths) { $rm = Close-EmuProgramGracefully -Path $paths }
                    $left = @(Get-Process -Name $a.Target -ErrorAction SilentlyContinue)
                    if ($left) {
                        # It did not close: killed, its tray icon may linger
                        # until the mouse passes over it.
                        $left | Stop-Process -Force -ErrorAction Stop
                        Write-EmuStep "stopped $($a.Target).exe (it did not close when asked; Restart Manager $rm)"
                    } else {
                        Write-EmuStep "closed $($a.Target).exe"
                    }
                }
                'ServiceStop' {
                    Stop-Service -Name $a.Target -Force -ErrorAction SilentlyContinue
                    Write-EmuStep "stopped the $($a.Target) service"
                }
                'Package' {
                    if ($Backup) {
                        $dst = Join-Path $Backup "drivers\$($a.Target)"
                        New-Item -ItemType Directory -Path $dst -Force | Out-Null
                        Invoke-EmuNative 'pnputil.exe' @('/export-driver', $a.Target, $dst) | Out-Null
                    }
                    # /uninstall first uninstalls every device using it,
                    # which unloads the driver; a box some program still
                    # holds open (an ASIO host on the factory driver) can
                    # only go at the next restart: 3010, not a failure.
                    $r = Invoke-EmuNative 'pnputil.exe' @('/delete-driver', $a.Target, '/uninstall', '/force')
                    if ($r.Code -eq 3010) {
                        $reboot = $true
                        Write-EmuWarn "the driver package $($a.Target) is removed; a device still in use goes at the next restart"
                    } elseif ($r.Code -ne 0) {
                        throw "pnputil /delete-driver exit $($r.Code): $($r.Out -join ' ')"
                    } else {
                        Write-EmuStep "removed the driver package $($a.Target) (emaud.inf)"
                    }
                }
                'PendingDelete' {
                    # Session Manager's restart-time work: pairs of (file,
                    # new name), an empty new name meaning delete. Only
                    # the delete pairs of this one file go; every other
                    # entry stays as it was, in order.
                    $sm = Open-EmuRegKey 'HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Session Manager' $true
                    if (-not $sm) { throw 'cannot open Session Manager for writing' }
                    try {
                        $v = @($sm.GetValue('PendingFileRenameOperations', $null, 'DoNotExpandEnvironmentNames'))
                        $keep = New-Object System.Collections.Generic.List[string]
                        $gone = @()
                        # The value's own terminator can read back as one
                        # more empty string: a pair with no source is no
                        # entry, and is dropped rather than written back as
                        # a value that still says "restart pending".
                        for ($i = 0; $i -lt $v.Count; $i += 2) {
                            $src = "$($v[$i])"
                            $dst = if ($i + 1 -lt $v.Count) { "$($v[$i + 1])" } else { '' }
                            if ($src -eq '') { continue }
                            $path = $src -replace '^\*\d+', '' -replace '^\\\?\?\\', ''
                            if ($dst -eq '' -and $path -ieq $a.Target) { $gone += $src; continue }
                            $keep.Add($src)
                            $keep.Add($dst)
                        }
                        if (-not $gone) { $did = $false }
                        else {
                            if ($Backup) {
                                Add-Content -LiteralPath (Join-Path $Backup 'pending-file-renames.txt') -Value ($gone | ForEach-Object { "$_ -> (delete)" })
                            }
                            if ($keep.Count) { $sm.SetValue('PendingFileRenameOperations', [string[]]$keep.ToArray(), 'MultiString') }
                            else { $sm.DeleteValue('PendingFileRenameOperations') }
                            Write-EmuStep "removed the restart-time deletion of $($a.Target)"
                        }
                    } finally { $sm.Close() }
                }
                'Device' {
                    # Not backed up: a device record is no file to put back.
                    $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($a.Target)"
                    if (-not (Test-Path -LiteralPath $key)) { $did = $false; break }
                    $r = Invoke-EmuNative 'pnputil.exe' @('/remove-device', $a.Target)
                    if (Test-Path -LiteralPath $key) { throw "pnputil /remove-device exit $($r.Code): $($r.Out -join ' ')" }
                    Write-EmuStep "removed the device $($a.Extra)"
                }
                'ServiceDelete' {
                    $key = "HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\$($a.Target)"
                    if (-not (Test-Path -LiteralPath "Registry::$key")) { $did = $false; break }
                    if (-not (Save-Key $key)) { throw "could not back up $key" }
                    $r = Invoke-EmuNative 'sc.exe' @('delete', $a.Target)
                    if ($r.Code -ne 0 -and (Test-Path -LiteralPath "Registry::$key")) { throw "sc delete exit $($r.Code): $($r.Out -join ' ')" }
                    Write-EmuStep "removed the $($a.Target) service"
                }
                { $_ -in 'File', 'Dir' } {
                    if (-not (Test-Path -LiteralPath $a.Target)) { $did = $false; break }
                    Save-Path $a.Target
                    Write-EmuStep "removed $($a.Target)"
                }
                'DirIfEmpty' {
                    if ((Test-Path -LiteralPath $a.Target) -and -not (Get-ChildItem -LiteralPath $a.Target -Force -ErrorAction SilentlyContinue)) {
                        Remove-Item -LiteralPath $a.Target -Force -ErrorAction Stop
                        Write-EmuStep "removed the empty folder $($a.Target)"
                    } else { $did = $false }
                }
                'Key' {
                    $k = Open-EmuRegKey $a.Target
                    if (-not $k) { $did = $false; break }
                    $k.Close()
                    if (-not (Save-Key $a.Target)) { throw "could not back up $($a.Target)" }
                    [void](Remove-EmuRegKey $a.Target)
                    Write-EmuStep "removed $($a.Target)"
                }
                'KeyIfEmpty' {
                    if (Remove-EmuRegKey $a.Target -IfEmpty) { Write-EmuStep "removed the empty key $($a.Target)" }
                    else { $did = $false }
                }
                'Value' {
                    if (-not (Save-Key $a.Target)) { throw "could not back up $($a.Target)" }
                    Remove-ItemProperty -LiteralPath "Registry::$($a.Target)" -Name $a.Extra -Force -ErrorAction Stop
                    Write-EmuStep "removed the value $($a.Extra) from $($a.Target)"
                }
                'Cert' {
                    $c = Get-Item -LiteralPath $a.Target -ErrorAction SilentlyContinue
                    if (-not $c) { $did = $false; break }
                    if ($Backup) {
                        $dst = Join-Path $Backup "certificates\$($c.Thumbprint).cer"
                        New-Item -ItemType Directory -Path (Split-Path $dst) -Force | Out-Null
                        [IO.File]::WriteAllBytes($dst, $c.Export('Cert'))
                    }
                    Remove-Item -LiteralPath $a.Target -Force -ErrorAction Stop
                    Write-EmuStep "removed the certificate $($a.Extra)"
                }
            }
            if ($did) { $n++ }
        } catch {
            $failed++
            Write-EmuWarn "$($a.Kind) $($a.Target) $($a.Extra): $($_.Exception.Message)"
        }
    }
    if ($failed) { Write-EmuWarn "factory driver: $failed step(s) failed (above)" }
    else { Write-EmuOk "factory driver and application removed ($n steps)" }
    if ($Backup) { Write-EmuStep "what was removed is kept in $Backup" }
    if ($reboot) {
        Write-EmuWarn 'restart Windows to finish removing the factory driver'
        if ($RebootRequired) { $RebootRequired.Value = $true }
    }
    return ($failed -eq 0)
}

Export-ModuleMember -Function `
    Write-EmuHead, Write-EmuStep, Write-EmuOk, Write-EmuWarn,
    Assert-EmuElevated, Get-EmuDeployDir, Invoke-EmuNative, Test-EmuTestSigning,
    Start-EmuPanel, Stop-EmuPanel, Stop-EmuHubd, Start-EmuHubd,
    Copy-EmuDeploy, Get-EmuUserHives, Remove-EmuUserSettings, Remove-EmuKey,
    Set-EmuDevSuiteVersion, Clear-EmuDevSuiteVersion,
    Set-EmuHubdAutostart, Remove-EmuAutostart, Remove-EmuDescriptorDumps,
    Set-EmuHubdFirewall, Remove-EmuHubdFirewall,
    Stop-EmuNetplay, Set-EmuNetplayFirewall, Remove-EmuNetplayFirewall,
    Remove-EmuNetplayAutostart, Remove-EmuNetplaySettings,
    Add-EmuCertificate, Remove-EmuCertificate,
    Get-EmuUnbound, Install-EmuTransport, Uninstall-EmuTransport,
    Get-EmuStorePackages, Get-EmuTransportPackages, Get-EmuBridgePackages,
    Get-EmuBridgeSlotNames, New-EmuBridgeSlot, Remove-EmuBridgeSlots, Test-EmuBridgeCurrent,
    Test-EmuBridgeNodesStarted, Install-EmuBridge, Uninstall-EmuBridge,
    Invoke-EmuRegsvr, Show-EmuAsioEntries, Register-EmuAsio, Unregister-EmuAsio,
    Get-EmuFactoryPackages, Get-EmuFactoryPlan, Remove-EmuFactoryDriver
