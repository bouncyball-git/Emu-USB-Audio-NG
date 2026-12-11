# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

<#
  Emu.psm1 - shared build/install plumbing for every script in this repo.

  WHY THIS EXISTS. The scripts were 55 .cmd files that each rediscovered
  the same three things: where Visual Studio is, how to run cl and notice
  it failed, and whether the shell is elevated. Eight tool builds differed
  only in an exe name and a source list. This module holds the shared
  half so a script is the part that is actually specific to it.

  Every script starts with the same two-line prologue, which locates this
  file by walking up from itself - so nothing hard-codes a relative depth
  and moving a script between directories cannot break it:

      $EmuRoot = $PSScriptRoot
      while (-not (Test-Path "$EmuRoot\Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
      Import-Module "$EmuRoot\Emu.psm1" -Force
#>

Set-StrictMode -Version Latest

# WINDOWS POWERSHELL 5.1 AND 7, both (2026-10-15). Every script in this
# repo runs on the PowerShell that ships with Windows; nothing here needs
# 7. Keep it that way: Join-Path takes ONE child (put the separators in
# it: 'kernel\bridge\x.h'), no ternary / ?? / && between pipelines, and a
# child PowerShell is Get-EmuPowerShell, never a hard-coded `pwsh`.
#
# The INSTALL-TIME half - every step that puts the suite on a machine or
# takes it off, plus the Write-Emu* output helpers - lives in
# EmuSetup.psm1, which the packaged installer also ships. Imported here
# and re-exported below, so a script that imports only this module still
# sees every name it always did.
Import-Module (Join-Path $PSScriptRoot 'EmuSetup.psm1') -Force

function Get-EmuRoot {
    <#  The WINDOWS root (windows/): the directory holding this module.
        Everything Windows-specific lives under it. #>
    return $PSScriptRoot
}

function Get-EmuPowerShell {
    <#  The PowerShell executable running this script - powershell.exe
        under 5.1, pwsh.exe under 7 - for a script that must run another
        one in a CHILD process (its own log redirection, its own exit
        code). A hard-coded `pwsh` made the build fail outright on a
        machine with only the PowerShell Windows ships. #>
    return (Get-Process -Id $PID).Path
}

function Get-EmuRepoRoot {
    <#  The repository root: the parent of windows/. The shared code
        (engine/, third_party/, docs/, etc/) lives here. #>
    return (Split-Path $PSScriptRoot)
}

function Get-EmuHubSources {
    <#  The routing hub - SHARED code in hub/ (docs/macos-plan.md): the
        supervisor, bus, destinations, members, captures, aggregates,
        recorder, the resamplers and the WAV writer. The HUB library the
        hub service links on Windows (Get-EmuLibSources); the HAL plug-in
        on the Mac. #>
    $repo = Get-EmuRepoRoot
    # The Netplay's Windows-audio backend too: a Vaux whose far side is a
    # device of this computer opens it from the hub (emusbk_hub_vaux.cpp,
    # item 7). It needs avrt.lib and ole32.lib from whatever links the hub.
    # And a third-party ASIO driver's client (item 9): the driver runs in
    # emusbk_asiohelper.exe, which the service starts beside itself.
    return @(@('emusbk_hub.cpp', 'emusbk_hub_config.cpp', 'emusbk_hub_members.cpp',
               'emusbk_hub_bus.cpp', 'emusbk_hub_dest.cpp', 'emusbk_hub_agg.cpp',
               'emusbk_hub_capture.cpp', 'emusbk_hub_supervisor.cpp', 'emusbk_hub_rec.cpp',
               'emusbk_hub_boxctl.cpp', 'emusbk_hub_vaux.cpp', 'emusbk_hub_listen.cpp',
               'emusbk_resampler.cpp', 'emusbk_resampler_var.cpp', 'emusbk_wavwriter.cpp') |
             ForEach-Object { "$repo/hub/$_" }) +
           @("$repo/windows/netplayd/emusbk_netplayd_wasapi.c",
             "$PSScriptRoot/asiohelper/emusbk_asio_client.c")
}

function Get-EmuEngineSources {
    <#  What every consumer of the streaming engine compiles: the shared
        protocol core plus the Windows transport backend (the IOCTL side,
        docs/macos-plan.md item 2). One list, so a tool cannot pick up
        the engine without its transport. #>
    $repo = Get-EmuRepoRoot
    return @("$repo/engine/emusbk_engine.c",
             "$repo/engine/emusbk_boxctl.c",
             "$repo/engine/emusbk_fwupdate.c",
             "$PSScriptRoot/transport/emusbk_transport_win.c")
}

function Get-EmuLibSources {
    <#
      The sources of one SHARED STATIC LIBRARY (docs/hub-move-plan.md,
      "The suite, split by job", step 1). Code more than one binary runs
      is built once per binary as a library and LINKED, instead of each
      binary listing the files - so a binary takes only the objects it
      references, and a file added to a library reaches every binary.

        ENGINE   the streaming engine and its Windows transport
        MODEL    the panel's model: the routing rule, presets
        NET      the Vaux core: sockets, RTP, the control channel,
                 the receiver (only the Player references that one)
        SHARED   the rules both sides of the process line follow: the
                 device block's write rule, the MixerOut ring names, the
                 endpoint slot readers, an aggregate's config readers
        HUB      the routing hub (Get-EmuHubSources), for the hub service
                 and the hubhost test harness. Nothing exports it.

      Tools (windows/tools) still compile Get-EmuEngineSources directly.
    #>
    param(
        [Parameter(Mandatory)]
        [ValidateSet('ENGINE','MODEL','NET','SHARED','HUB')]
        [string]$Library
    )
    $repo = Get-EmuRepoRoot
    switch ($Library) {
        'HUB'    { return @(Get-EmuHubSources) }
        'ENGINE' { return @(Get-EmuEngineSources) }
        'MODEL'  { return @("$repo/model/emusbk_model.c", "$repo/model/emusbk_presets.c") }
        'NET'    { return @("$repo/net/emusbk_netsys_win.c", "$repo/net/emusbk_rtp.c",
                            "$repo/net/emusbk_netctl.c", "$repo/net/emusbk_netrecv.c") }
        'SHARED' { return @("$repo/hub/emusbk_hub_shared.cpp",
                            "$PSScriptRoot/shared/emusbk_slots.cpp",
                            "$PSScriptRoot/shared/emusbk_aggregate_cfg.cpp") }
    }
}

function Get-EmuLibPath {
    <#  Where Invoke-EmuLibs puts one library: <Dir>/emusbk_<name>.lib. #>
    param(
        [Parameter(Mandatory)][string] $Name,
        [Parameter(Mandatory)][string] $Dir
    )
    return "$Dir/emusbk_$($Name.ToLower()).lib"
}

function Invoke-EmuLibs {
    <#
      Build the shared static libraries a binary links, into $Dir, and
      return their paths for its link line. THROWS if one fails.

      $ClFlags are the binary's VARIANT flags (prod, -Debug, -NoOpt,
      -Analyze, ASan) without its own additions (/LD, a /Fo, /D UNICODE):
      the shared code uses no TCHAR and no API that UNICODE switches
      (checked 2026-10-31), so a library is the same code in the DLL and
      in an exe. The C++ library gets /EHsc whatever the binary is.

      ALWAYS rebuilt, never reused: a library carries its binary's
      variant, and a reuse check that missed one flag would link a prod
      DLL against debug objects without a word.
    #>
    param(
        [Parameter(Mandatory)][AllowEmptyCollection()][string[]] $Names,
        [Parameter(Mandatory)][string[]] $ClFlags,
        [Parameter(Mandatory)][string]   $Dir
    )
    Enter-EmuMsvc
    $libs = @()
    foreach ($n in $Names) {
        $name = 'emusbk_' + $n.ToLower()
        $obj  = "$Dir/$name"
        if (Test-Path $obj) { Remove-Item -Recurse -Force $obj }
        New-Item -ItemType Directory -Force $obj | Out-Null
        $f = @($ClFlags)
        if ($n -in 'SHARED','HUB' -and $f -notcontains '/EHsc') { $f += '/EHsc' }

        Write-EmuHead "Compiling $name.lib"
        $global:LASTEXITCODE = 0
        & cl.exe /nologo /c @f "/Fo:$obj/" "/Fd:$obj/$name.pdb" @(Get-EmuLibSources -Library $n) | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "build FAILED: $name.lib" }
        $objs = @(Get-ChildItem -Path $obj -Filter '*.obj' -File | ForEach-Object { $_.FullName })
        $lib = Get-EmuLibPath -Name $n -Dir $Dir
        $global:LASTEXITCODE = 0
        & lib.exe /nologo "/OUT:$lib" @objs | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "lib FAILED: $name.lib" }
        $libs += $lib
    }
    return $libs
}

function Enter-EmuMsvc {
    <#
      Import the MSVC x64 build environment into THIS PowerShell session.

      cmd scripts could `call vcvars64.bat` and inherit its variables.
      PowerShell cannot: the batch file sets them in a child cmd that
      then exits. So run it in cmd, dump the resulting environment, and
      copy it back - the standard technique, and the reason this needs to
      exist at all.

      Idempotent: the first call marks the session, later calls return
      immediately. Sourcing vcvars twice prepends the same paths again and
      eventually overflows PATH.

      Located via vswhere rather than a hard-coded BuildTools path, which
      is what every .cmd used - that path is wrong on any machine with a
      different edition or year installed.
    #>
    param([switch]$Force)

    if ($env:EMU_MSVC_READY -and -not $Force) { return }

    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vcvars = $null

    if (Test-Path $vswhere) {
        $install = & $vswhere -latest -products * `
                              -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
                              -property installationPath 2>$null | Select-Object -First 1
        if ($install) { $vcvars = Join-Path $install 'VC\Auxiliary\Build\vcvars64.bat' }
    }

    # Fallback: the path every .cmd used to hard-code.
    if (-not $vcvars -or -not (Test-Path $vcvars)) {
        $vcvars = Join-Path ${env:ProgramFiles(x86)} `
            'Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
    }
    if (-not (Test-Path $vcvars)) {
        throw "cannot find vcvars64.bat (looked via vswhere and at $vcvars)"
    }

    cmd /c "call `"$vcvars`" >nul 2>&1 && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') {
            Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] -ErrorAction SilentlyContinue
        }
    }
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        throw "vcvars64.bat ran but cl.exe is still not on PATH"
    }
    $env:EMU_MSVC_READY = '1'
}

function Get-EmuBuildFlags {
    <#
      THE ONE FLAG SET for every user-mode binary in this repo.

      Each build script used to write out its own cl flag list, and the
      lists drifted: the ASIO DLL was shipped for months without /O2
      because its list simply did not contain it, while the module
      default below it did. A script now asks for the profile and adds
      only what is specific to it (a /D, a /LD).

      Two variants:

        prod   (default)  no EMU_DEBUG - the logging macros compile to
                          ((void)0) - and NO SYMBOLS: no /Zi, no PDB, no
                          debug directory in the PE, NDEBUG defined,
                          /Brepro so the link is deterministic and the
                          header timestamp is not a build clock. This
                          is what install.ps1 deploys, and it carries
                          nothing about the machine it was built on.
        -Debug            EMU_DEBUG=1 - every OutputDebugString line is
                          live - with full symbols. The PDB path in the
                          binary is the bare file name (/PDBALTPATH), not
                          a path into this tree.

      BOTH are optimised. Optimisation is not a debugging trade-off
      here: /W4 /WX at /Od cannot see an uninitialised variable
      (C4701/C4703 need the optimiser), and an audio path measured at
      /Od measures nothing. -NoOpt exists for the one case that wants
      /Od - stepping through under a debugger - and is never what gets
      deployed.

      The cost of a stripped prod binary is that a crash dump from a
      user cannot be symbolised later. That is the trade the project
      chose (2026-09-05); the debug flavour is the one with symbols.

      Hardening is on in both: /guard:cf (control-flow guard, also passed
      to the linker), /Qspectre, and /sdl - which promotes the CRT's
      deprecated-function warning to an error, so getenv/strcpy and
      friends cannot come back.

      -Cpp adds /EHsc, which C sources do not want.
    #>
    param(
        [switch]$Debug,
        [switch]$NoOpt,
        [switch]$Cpp,
        [switch]$Analyze
    )
    # /w44505: C4505 (an unreferenced static function) is OFF by default in
    # current MSVC; this turns it on, and /WX makes it an error. It guards
    # the C++ units only: MSVC does not issue C4505 for C sources at any
    # level (measured 2026-10-24 - a planted uncalled static in a .c file
    # compiles silently, the same file as /TP warns), which is how four
    # uncalled statics piled up in the panel unseen. For C, the dead-code
    # pass (LINK=/VERBOSE:REF, docs/audit-2026-10-24.md) is the check.
    $cl = @('/W4', '/w44505', '/WX', '/utf-8', '/guard:cf', '/Qspectre', '/sdl')
    # -Analyze: the same prod build with the static analyser on (C6xxx).
    # /WX comes off so every finding is reported rather than the first
    # one stopping the compile; etc/tools/verify/analyze.ps1 diffs the
    # log against a baseline the way the kernel PREfast pass does.
    # Windows SDK headers are excluded from analysis (/analyze:external-)
    # or they drown the tree in their own warnings.
    if ($Analyze) {
        $cl = @($cl | Where-Object { $_ -ne '/WX' }) + @('/analyze', '/analyze:external-', '/external:W0')
    }
    if ($NoOpt) { $cl += '/Od' } else { $cl += @('/O2', '/Gy', '/Gw') }
    if ($Cpp)   { $cl += '/EHsc' }
    $link = @('/guard:cf', '/OPT:REF', '/OPT:ICF', '/INCREMENTAL:NO')
    if ($Debug) {
        $cl   += @('/Zi', '/D', 'EMU_DEBUG=1')
        # /Zi turns /OPT:REF,ICF off in the linker; the explicit ones
        # above put them back so /Gy /Gw section splitting removes
        # anything. %_PDB% is the linker's own token for the bare name.
        $link += @('/DEBUG:FULL', '/PDBALTPATH:%_PDB%')
    } else {
        $cl   += @('/D', 'NDEBUG')
        $link += @('/DEBUG:NONE', '/RELEASE', '/Brepro')
    }
    return @{ Cl = $cl; Link = $link }
}

function Invoke-EmuCl {
    <#
      Compile one target with cl and THROW if it fails.

      One target per call - several tools build more than one binary, so
      the loop lives in the caller where the list is.

      Throwing rather than returning a code is the point: a .cmd had to
      write `if errorlevel 1 (echo ... & exit /b 1)` after every compile,
      and a missing one failed silently. Here a failure stops the script.
    #>
    param(
        [Parameter(Mandatory)][string]   $Out,
        [Parameter(Mandatory)][string[]] $Sources,
        [string[]] $Libs      = @(),
        [string[]] $ClFlags   = @('/W3','/O2'),
        [string[]] $LinkFlags = @(),
        [string]   $Label
    )

    Enter-EmuMsvc
    if (-not $Label) { $Label = $Out }
    Write-EmuHead "Compiling $Label"

    $argv = @('/nologo') + $ClFlags + @("/Fe:$Out") + $Sources
    if ($Libs -or $LinkFlags) { $argv += @('/link') + $LinkFlags + $Libs }

    $global:LASTEXITCODE = 0
    & cl.exe @argv
    if ($LASTEXITCODE -ne 0) { throw "build FAILED: $Label" }
    Write-EmuOk "built $Out"
}

function Get-EmuSources {
    <#
      THE SOURCE LIST for one binary, in ONE place.

      Each component is built twice - the shipping build and an
      instrumented ASan build beside it - and the two lists were written
      out separately. They drifted, silently, because nothing builds the
      ASan variant on the way to a release: by 2026-09-10 the ASan DLL
      was missing emusbk_aggregate.cpp, the ASan panel was missing
      version.lib and advapi32.lib, and asiohost-asan had neither the
      engine nor the libraries its own new --expect-map needed. All three
      would have failed to link the moment anyone reached for them, which
      is exactly the moment you least want to be fixing a build.

      So the list lives here and both scripts ask for it. The RESOURCE
      file is deliberately NOT in it: prod and ASan compile it to
      different paths, so the caller appends its own.

      Returns @{ Sources = @(...); Libs = @(...); Shared = @(...) } -
      Shared names the shared static libraries it links (Get-EmuLibSources),
      which the caller builds with its own flags (Invoke-EmuLibs).
    #>
    param(
        [Parameter(Mandatory)]
        [ValidateSet('ASIO','PANEL','BRIDGEDEV','HUBD','ASIOHELPER','ASIOHOST','HUBHOST','NETPLAYD')]
        [string]$Component
    )
    $root = Get-EmuRoot
    $repo = Get-EmuRepoRoot
    switch ($Component) {
        'ASIO' {
            @{
                Sources = @(
                    'emusbk_asio.cpp','emusbk_asio_dll.cpp','emusbk_virtual.cpp',
                    'emusbk_spdif_watcher.cpp','emusbk_aggregate.cpp'
                )
                # NO HUB (docs/hub-move-plan.md, steps 3-4): the hub,
                # Identify and the Vaux core are the hub service's, the
                # firmware update and the latency calibration the panel's; a
                # DAW loads the driver and the rules both sides share,
                # nothing else. NO UI either (step 5b-3): the settings page
                # is the panel's, so no comctl32 / uxtheme.
                Libs = @('user32.lib','advapi32.lib','ole32.lib','cfgmgr32.lib',
                         'shlwapi.lib','winmm.lib')
                Shared = @('SHARED','ENGINE')
            }
        }
        'PANEL' {
            @{
                Sources = @(
                    'emusbk_panel.c','emusbk_panel_shared.c','emusbk_panel_util.c',
                    'emusbk_panel_registry.c','emusbk_panel_devices.c',
                    'emusbk_panel_devtab.c',
                    # The descriptor decoder the Devices tab's dump renders,
                    # shared with windows/tools/dumper. Not in
                    # Get-EmuEngineSources: it is not part of the streaming
                    # engine and the audio binaries have no use for it.
                    "$repo/engine/emusbk_descfmt.c",
                    'emusbk_panel_endpoints.c',
                    'emusbk_panel_aggregates.c','emusbk_panel_matrix.c','emusbk_panel_presets.c',
                    'emusbk_panel_mixerpage.c','emusbk_panel_status.c','emusbk_panel_about.c',
                    'emusbk_panel_tray.c','emusbk_panel_mixer.c','emusbk_panel_bridge.c',
                    'emusbk_asio_locate.c','emusbk_process_qos.c','emusbk_panel_hubclient.c',
                    'emusbk_panel_latcal.c','emusbk_panel_fwupdate.c','emusbk_panel_delay.c',
                    # The firmware update's flashing: the panel's own since
                    # the suite's split by job (docs/hub-move-plan.md, step 3).
                    # C++ - the build adds /EHsc. The latency calibration's
                    # measurement too (step 4), an ASIO host of the box's own
                    # entry through COM.
                    'emusbk_fwflash.cpp','emusbk_latcal.cpp',
                    # A box's (and an aggregate's) settings page: the ASIO
                    # driver's own dialog until step 5b, now the panel's.
                    'emusbk_settings_page.cpp',
                    # DefaultEndpointIsBridge: the one rule for a bridge's
                    # Windows endpoint, shared with the hub service (audit 2 BP1).
                    'emusbk_default_endpoint.c',
                    # A Vaux's dialog: Find endpoints asks the Netplay
                    # itself (docs/vaux-plan.md, stage 3).
                    'emusbk_panel_vaux.c',
                    # ...and a Vaux's device here is picked from this
                    # computer's own list (the Netplay's backend, list only).
                    'emusbk_panel_devlist.c',
                    # A bridge's own settings page: Windows' rates against
                    # its routes, its two buffers, who uses it.
                    'emusbk_panel_bridgeset.c',
                    # Every tooltip's timing: shown once the mouse is still.
                    'emusbk_panel_tip.c',
                    # ...and the third-party ASIO drivers' pairs, each driver
                    # asked by emusbk_asiohelper.exe (the panel loads none).
                    'emusbk_panel_asiolist.c',
                    # Scan network's connects (2026-12-08, as the Mac's).
                    'emusbk_panel_netscan.c'
                )
                # oleaut32 + uuid: the hub service is started through the
                # desktop shell's IShellDispatch2 (emusbk_panel_hubclient.c).
                # setupapi: the About page reads each driver's DriverVer
                # date from its device nodes (emusbk_panel_about.c).
                # ws2_32: Find endpoints (emusbk_panel_vaux.c). iphlpapi:
                # Scan network reads this computer's subnets.
                Libs = @('comdlg32.lib','ole32.lib','oleaut32.lib','uuid.lib','shlwapi.lib','version.lib','advapi32.lib','setupapi.lib','ws2_32.lib','iphlpapi.lib')
                # SHARED: the flasher refuses an aggregate's member
                # (EmuAggregateOwnerOf). NET: the Player's control codec.
                Shared = @('SHARED','MODEL','NET','ENGINE')
            }
        }
        'BRIDGEDEV' {
            @{
                Sources = @('emusbk_bridgedev.c')
                Libs    = @('setupapi.lib','cfgmgr32.lib')
                Shared  = @()
            }
        }
        'ASIOHELPER' {
            # One third-party ASIO driver in a process of its own, started by
            # the hub service for a Vaux and by the panel to list it
            # (docs/vaux-plan.md, item 9). C++: the build adds /EHsc. No
            # library: it moves samples, nothing else of the suite.
            @{
                Sources = @("$root/asiohelper/emusbk_asiohelper.cpp")
                Libs    = @('ole32.lib','advapi32.lib','user32.lib','shell32.lib')
                Shared  = @()
            }
        }
        'HUBD' {
            # The hub's own process. One shared unit is the panel's too: the
            # power-throttling opt-out. The bridge
            # agents are its alone (docs/windows-hubd-plan.md step 5); they
            # drive devices through the engine, and take the bridge order
            # from the model's endpoint list. The first-run setup is its too:
            # the model's routing rule, and Windows' default device.
            #
            # THE HUB IS LINKED IN (docs/hub-move-plan.md, step 2), with
            # Identify, which calls into it (its voice goes into the hub's
            # stream). It loads no DLL at all (step 4).
            # C++ units: the build adds /EHsc.
            # sapi: Identify's voice. ws2_32: the Vauxes' sender. avrt:
            # a Vaux's device here (the Netplay's backend, in the hub lib).
            @{
                Sources = @(
                    'emusbk_hubd.c','emusbk_process_qos.c',
                    'emusbk_bridge_agent.c','emusbk_default_endpoint.c','emusbk_identify.cpp'
                )
                Libs    = @('ole32.lib','advapi32.lib','shlwapi.lib','user32.lib',
                            'cfgmgr32.lib','winmm.lib','sapi.lib','ws2_32.lib','avrt.lib')
                Shared  = @('HUB','SHARED','NET','MODEL','ENGINE')
            }
        }
        'ASIOHOST' {
            # The engine is linked for --expect-map (it enumerates devices
            # the way the panel does); user32 for --switch-channels, which
            # drives the settings page (the panel's since suite split 5b) by
            # message.
            @{
                # A test tool: compiles the engine itself, as the other
                # tools do (Get-EmuLibSources).
                Sources = @('asiohost.cpp') + (Get-EmuEngineSources)
                Libs    = @('ole32.lib','advapi32.lib','user32.lib',
                            'setupapi.lib','winmm.lib','avrt.lib')
                Shared  = @()
            }
        }
        'HUBHOST' {
            # The test host of the hub: links it as the service does, so an
            # ASan build of it is an instrumented hub (tools/verify).
            @{
                Sources = @('hubhost.cpp')
                Libs    = @('user32.lib','advapi32.lib','ole32.lib','shlwapi.lib',
                            'cfgmgr32.lib','winmm.lib','ws2_32.lib','avrt.lib')
                Shared  = @('HUB','SHARED','NET','ENGINE')
            }
        }
        'NETPLAYD' {
            # The Netplay (docs/vaux-plan.md). The shared net/
            # core, and from hub/ only the variable-ratio converter its
            # servo trims (emusbk_resampler.cpp is the converter's front
            # end; it compiles r8brain's headers but this binary never
            # opens a fixed-ratio one). A third-party ASIO driver's client
            # too (2026-12-08): the driver runs in emusbk_asiohelper.exe,
            # which netplayd/build.ps1 builds beside the Netplay.
            @{
                Sources = @(
                    'emusbk_netplayd.c','emusbk_netplayd_wasapi.c',
                    'emusbk_netplayd_cfg.c','emusbk_netplayd_tray.c',
                    'emusbk_netplayd_flyout.c',
                    "$root/asiohelper/emusbk_asio_client.c",
                    "$repo/hub/emusbk_resampler.cpp","$repo/hub/emusbk_resampler_var.cpp"
                )
                # shell32: the tray icon and the command line; advapi32: the
                # configuration in the registry (owner, 2026-12-06); gdi32
                # and dwmapi (rounded corners): the icon's panel and its
                # mixer strips, all drawn (owner, 2026-12-06).
                Libs    = @('ws2_32.lib','ole32.lib','avrt.lib','user32.lib',
                            'shell32.lib','advapi32.lib','gdi32.lib','dwmapi.lib')
                Shared  = @('NET')
            }
        }
    }
}

function Get-EmuVersion {
    <#
      Read a component's version from engine/emusbk_version.h, which is
      the single source of truth for all three.
        Get-EmuVersion PANEL   ->  1.0.1.68
    #>
    param([Parameter(Mandatory)][ValidateSet('ASIO','PANEL','SYS','BRIDGE','BRIDGEDEV','HUBD','ASIOHELPER','SUITE','NETPLAYD')][string]$Component)

    # The BRIDGE is the odd one out, and deliberately so: its revision is
    # the auto-incrementing build counter that build.ps1 stamps, so its
    # full string lives in its own GENERATED header rather than the
    # hand-edited shared one. The other three are hand-bumped per deploy.
    if ($Component -eq 'BRIDGE') {
        $hdr = Join-Path (Get-EmuRoot) 'kernel\bridge\emubridge_buildnum.h'
        $pat = "EMUBRIDGE_VERSION_STR\s+`"([0-9.]+)`""
    } else {
        $hdr = Join-Path (Get-EmuRepoRoot) 'engine\emusbk_version.h'
        $pat = "EMUSBK_${Component}_VERSION_STR\s+`"([0-9.]+)`""
    }
    if (-not (Test-Path $hdr)) { throw "not found: $hdr" }
    $m = Select-String -Path $hdr -Pattern $pat | Select-Object -First 1
    if (-not $m) { throw "no version string for $Component in $hdr" }
    return $m.Matches[0].Groups[1].Value
}

function Remove-EmuBuildLeftovers {
    <#
      Delete MSVC intermediates plus the named outputs from one directory.
      Only ever touches build-generated extensions and the names given -
      never sources.
    #>
    param(
        [Parameter(Mandatory)][string]   $Path,
        [string[]] $Outputs = @()
    )
    if (-not (Test-Path $Path)) { return }
    $ext = '*.obj','*.res','*.exp','*.lib','*.ilk','*.pdb'
    foreach ($e in $ext) {
        Get-ChildItem -Path $Path -Filter $e -File -ErrorAction SilentlyContinue |
            Remove-Item -Force -ErrorAction SilentlyContinue
    }
    foreach ($o in $Outputs) {
        $p = Join-Path $Path $o
        if (Test-Path $p) { Remove-Item $p -Force -ErrorAction SilentlyContinue }
    }
    # The shared static libraries the build script made (Invoke-EmuLibs).
    $l = Join-Path $Path 'lib'
    if (Test-Path $l) { Remove-Item $l -Recurse -Force -ErrorAction SilentlyContinue }
}

function Enter-EmuMsbuild {
    <#
      The msbuild flavour of Enter-EmuMsvc, for the two driver projects.

      vsdevcmd rather than vcvars64: it sets up msbuild and the WDK
      targets as well as the compiler. WDKContentRoot has to be set by
      hand afterwards - the WDK's targets read it, and vsdevcmd does not
      export it.
    #>
    param([switch]$Force)

    if ($env:EMU_MSBUILD_READY -and -not $Force) { return }

    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vsdev = $null
    if (Test-Path $vswhere) {
        $install = & $vswhere -latest -products * -property installationPath 2>$null |
                   Select-Object -First 1
        if ($install) { $vsdev = Join-Path $install 'Common7\Tools\vsdevcmd.bat' }
    }
    if (-not $vsdev -or -not (Test-Path $vsdev)) {
        $vsdev = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\2022\BuildTools\Common7\Tools\vsdevcmd.bat'
    }
    if (-not (Test-Path $vsdev)) { throw "cannot find vsdevcmd.bat (tried $vsdev)" }

    cmd /c "call `"$vsdev`" -arch=x64 -no_logo >nul 2>&1 && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') {
            Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] -ErrorAction SilentlyContinue
        }
    }
    $env:WDKContentRoot = (Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10') + [IO.Path]::DirectorySeparatorChar
    if (-not (Get-Command msbuild.exe -ErrorAction SilentlyContinue)) {
        throw "vsdevcmd ran but msbuild.exe is still not on PATH"
    }
    $env:EMU_MSBUILD_READY = '1'
}

function Invoke-EmuMsbuild {
    <# Build one .vcxproj and throw on failure. #>
    param(
        [Parameter(Mandatory)][string]   $Project,
        [string]   $Config   = 'Debug',
        [string]   $Platform = 'x64',
        [string]   $Target   = 'Build',
        [string[]] $Properties = @(),
        [string]   $Label
    )
    Enter-EmuMsbuild
    if (-not $Label) { $Label = [IO.Path]::GetFileNameWithoutExtension($Project) }
    Write-EmuHead "Building $Label [$Config | $Platform]"

    $argv = @($Project, '/nologo', "/t:$Target",
              "/p:Configuration=$Config", "/p:Platform=$Platform", '/v:minimal')
    foreach ($kv in $Properties) { $argv += "/p:$kv" }

    $global:LASTEXITCODE = 0
    & msbuild.exe @argv
    if ($LASTEXITCODE -ne 0) { throw "build FAILED: $Label" }
}

function Invoke-EmuRc {
    <#
      Compile a Win32 resource script. -DebugBuild (not -Debug, which
      PowerShell reserves) defines _DEBUG for it, which
      every emusbk .rc turns into VS_FF_DEBUG in FILEFLAGS - the same flag
      the kernel projects' Debug configuration sets - so a debug binary
      says so in its version resource and the panel's About page can show
      "(debug)" beside the number. Without it the user-mode .rc files
      tested a symbol nothing ever defined.
    #>
    param(
        [Parameter(Mandatory)][string]$Rc,
        [Parameter(Mandatory)][string]$Out,
        [switch]$DebugBuild
    )
    Enter-EmuMsvc
    Write-EmuHead "Compiling $Rc"
    $global:LASTEXITCODE = 0
    $argv = @('/nologo')
    if ($DebugBuild) { $argv += '/D_DEBUG' }
    & rc.exe @argv /fo $Out $Rc
    if ($LASTEXITCODE -ne 0) { throw "resource compile FAILED: $Rc" }
}

function Get-EmuSigningCert {
    <#
      The key the drivers are signed with and the public .cer the setup
      trusts - one answer for the signer (Invoke-EmuSign), install.ps1 and
      the package (installer/build-installer.ps1), so the .cer shipped is
      always the one that signed the .sys. Returns @{ Pfx; Password; Cer;
      Kind }. The first that exists wins:

        1. $env:EMUSBK_SIGN_PFX (password $env:EMUSBK_SIGN_PASSWORD; the
           .cer is $env:EMUSBK_SIGN_CER, or the .pfx's name with .cer).
        2. The project key, etc/research/signing/ - only in the
           maintainer's tree; the private key is never published. Its
           password is the one line of emusbk-codesign.password beside it,
           never written here: this module is public, and the key's .cer
           is in the Root store of every machine the setup installed on.
        3. A BUILDER key, made here on first need and kept for every later
           build: %LOCALAPPDATA%\emusbk\signing\. So anyone can build the
           package from source and install it on a machine in test mode
           (bcdedit /set testsigning on); the setup trusts that builder's
           .cer. Same subject as the project's, so a full uninstall
           removes it as well (Remove-EmuCertificate matches the subject).
    #>
    if ($env:EMUSBK_SIGN_PFX) {
        $cer = if ($env:EMUSBK_SIGN_CER) { $env:EMUSBK_SIGN_CER } else { [IO.Path]::ChangeExtension($env:EMUSBK_SIGN_PFX, '.cer') }
        foreach ($f in $env:EMUSBK_SIGN_PFX, $cer) { if (-not (Test-Path $f)) { throw "EMUSBK_SIGN_PFX is set but $f is missing" } }
        return @{ Pfx = $env:EMUSBK_SIGN_PFX; Password = $env:EMUSBK_SIGN_PASSWORD; Cer = $cer; Kind = 'EMUSBK_SIGN_PFX' }
    }
    $proj = Join-Path (Get-EmuRepoRoot) 'etc\research\signing'
    if (Test-Path "$proj\emusbk-codesign.pfx") {
        $pwf = "$proj\emusbk-codesign.password"
        if (-not (Test-Path $pwf)) { throw "the project key's password file is missing: $pwf" }
        $pw = ([IO.File]::ReadAllText($pwf)).Trim()
        return @{ Pfx = "$proj\emusbk-codesign.pfx"; Password = $pw; Cer = "$proj\emusbk-codesign.cer"; Kind = 'project' }
    }
    $dir = Join-Path $env:LOCALAPPDATA 'emusbk\signing'
    $pfx = "$dir\emusbk-codesign.pfx"
    $cer = "$dir\emusbk-codesign.cer"
    $pw  = 'emusbk-builder'
    if (-not ((Test-Path $pfx) -and (Test-Path $cer))) {
        # .NET's CertificateRequest, not New-SelfSignedCertificate: the PKI
        # module is Windows PowerShell's, and builds run in either shell.
        # The extensions are the project certificate's: key usage, code
        # signing, a key identifier.
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
        $X   = 'System.Security.Cryptography.X509Certificates'
        $rsa = [System.Security.Cryptography.RSA]::Create(3072)
        # The subject is EmuSetup.psm1's $script:EmuCertSubject - keep the two equal.
        $req = New-Object "$X.CertificateRequest" ('CN=Emu USB Audio Opensource Project', $rsa,
                   [System.Security.Cryptography.HashAlgorithmName]::SHA256,
                   [System.Security.Cryptography.RSASignaturePadding]::Pkcs1)
        $req.CertificateExtensions.Add((New-Object "$X.X509KeyUsageExtension" (
            [System.Security.Cryptography.X509Certificates.X509KeyUsageFlags]::DigitalSignature, $true)))
        $eku = New-Object System.Security.Cryptography.OidCollection
        [void]$eku.Add((New-Object System.Security.Cryptography.Oid '1.3.6.1.5.5.7.3.3'))
        $req.CertificateExtensions.Add((New-Object "$X.X509EnhancedKeyUsageExtension" ($eku, $false)))
        $req.CertificateExtensions.Add((New-Object "$X.X509SubjectKeyIdentifierExtension" ($req.PublicKey, $false)))
        $now = [DateTimeOffset]::UtcNow
        $c   = $req.CreateSelfSigned($now.AddDays(-1), $now.AddYears(10))
        [IO.File]::WriteAllBytes($pfx, $c.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Pfx, $pw))
        [IO.File]::WriteAllBytes($cer, $c.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
        Write-EmuOk "made this builder's signing key $($c.Thumbprint) in $dir"
    }
    return @{ Pfx = $pfx; Password = $pw; Cer = $cer; Kind = 'builder' }
}

function Invoke-EmuSign {
    <#
      Sign with the PROJECT certificate (Get-EmuSigningCert: a release
      key, the project's, or this builder's own).

      msbuild test-signs drivers with the WDK's auto-generated per-user
      cert ("WDKTestCert <user>,<serial>"), which is what Device Manager
      then shows as the signer. Re-signing with the project cert is what
      makes the signer consistent across machines and rebuilds, and what
      the .cer the setup installs vouches for.
    #>
    param([Parameter(Mandatory)][string[]]$Path)

    Enter-EmuMsvc
    $k = Get-EmuSigningCert
    $global:LASTEXITCODE = 0
    & signtool.exe sign /q /f $k.Pfx /p $k.Password /fd sha256 @Path
    if ($LASTEXITCODE -ne 0) { throw "signing with the $($k.Kind) certificate failed" }
    Write-EmuOk "signed with the $($k.Kind) certificate"
}

function New-EmuWizardPictures {
    <#
      A setup wizard's pictures, rendered from an icon's vector source
      (through panel/render-icon.ps1) at every size Inno picks from by the
      screen's DPI, 100% to 250% - never scaled up from a bitmap. The small
      one sits at the top right of every page and of the uninstaller; the
      large one on the left of the Finished page. The suite's setup uses
      it (installer/build-installer.ps1, with the suite's icon); the
      Netplay's own setup did too, until it was retired (2026-12-09).
      A child PowerShell each, in a single-threaded apartment, as WPF needs.
      Returns how many were rendered.
    #>
    param(
        [Parameter(Mandatory)][string]$Out,
        [Parameter(Mandatory)][string]$Svg
    )
    New-Item -ItemType Directory -Path $Out -Force | Out-Null
    $ps = Get-EmuPowerShell
    $render = Join-Path (Get-EmuRoot) 'panel/render-icon.ps1'
    $pictures = @()
    foreach ($wh in '55x55', '64x68', '83x80', '92x97', '110x106', '119x123', '138x140') {
        $w, $h = $wh -split 'x' | ForEach-Object { [int]$_ }
        # At 80% of the box, centred: Inno puts the picture flush against the
        # header's top and the window's edge, so the margin has to be in it.
        $pictures += , @("small-$w.png", @('-Size', [int]([math]::Min($w, $h) * 0.8), '-Width', $w, '-Height', $h))
    }
    foreach ($wh in '164x314', '192x386', '246x459', '273x556', '328x604', '355x700', '410x797') {
        $w, $h = $wh -split 'x' | ForEach-Object { [int]$_ }
        # The icon at 40% of the panel's width, a fifth of the way down, on white.
        $pictures += , @("large-$w.png", @('-Size', [int]($w * 0.4), '-Width', $w, '-Height', $h,
                                           '-Top', [int]($h * 0.2), '-Background', '#FFFFFF'))
    }
    foreach ($p in $pictures) {
        # An array argument to a program goes as separate arguments.
        & $ps -NoProfile -ExecutionPolicy Bypass -STA -File $render -Svg $Svg -Out (Join-Path $Out $p[0]) $p[1]
        if ($LASTEXITCODE -ne 0) { throw "render-icon.ps1 failed for $($p[0]) (exit $LASTEXITCODE)" }
    }
    return $pictures.Count
}

function Find-EmuIscc {
    <#
      Inno Setup 6's compiler, ISCC.exe: $env:EMUSBK_ISCC, else found
      through Inno's uninstall entry (per-user or per-machine). Throws
      when there is none.
    #>
    $iscc = $env:EMUSBK_ISCC
    if (-not $iscc) {
        $roots = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall',
                 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall',
                 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall'
        $loc = Get-ChildItem $roots -ErrorAction SilentlyContinue |
               ForEach-Object { Get-ItemProperty $_.PSPath } |
               Where-Object { $_.PSObject.Properties['DisplayName'] -and $_.DisplayName -like 'Inno Setup version 6*' } |
               Select-Object -First 1
        if ($loc) { $iscc = Join-Path $loc.InstallLocation 'ISCC.exe' }
    }
    if (-not $iscc -or -not (Test-Path $iscc)) {
        throw 'Inno Setup 6 not found - winget install JRSoftware.InnoSetup, or set EMUSBK_ISCC'
    }
    return $iscc
}

Export-ModuleMember -Function Get-EmuRoot, Get-EmuRepoRoot, Get-EmuPowerShell, Get-EmuEngineSources, Get-EmuHubSources,
                              New-EmuWizardPictures, Find-EmuIscc,
                              Enter-EmuMsvc, Enter-EmuMsbuild, Get-EmuBuildFlags, Invoke-EmuCl,
                              Invoke-EmuMsbuild, Invoke-EmuRc, Invoke-EmuSign, Get-EmuSigningCert, Get-EmuVersion,
                              Get-EmuSources, Get-EmuLibSources, Get-EmuLibPath, Invoke-EmuLibs, Remove-EmuBuildLeftovers,
                              Write-EmuHead, Write-EmuStep, Write-EmuOk, Write-EmuWarn,
                              Assert-EmuElevated, Get-EmuDeployDir, Invoke-EmuNative, Test-EmuTestSigning,
                              Start-EmuPanel, Stop-EmuPanel, Stop-EmuHubd, Start-EmuHubd,
                              Copy-EmuDeploy, Get-EmuUserHives, Remove-EmuUserSettings, Remove-EmuKey,
                              Set-EmuDevSuiteVersion, Clear-EmuDevSuiteVersion, Set-EmuHubdAutostart, Remove-EmuAutostart, Remove-EmuDescriptorDumps,
                              Set-EmuHubdFirewall, Remove-EmuHubdFirewall,
                              Add-EmuCertificate, Remove-EmuCertificate,
                              Get-EmuUnbound, Install-EmuTransport, Uninstall-EmuTransport,
                              Get-EmuBridgeSlotNames, New-EmuBridgeSlot, Remove-EmuBridgeSlots, Test-EmuBridgeCurrent,
                              Test-EmuBridgeNodesStarted, Install-EmuBridge, Uninstall-EmuBridge,
                              Invoke-EmuRegsvr, Show-EmuAsioEntries, Register-EmuAsio, Unregister-EmuAsio,
                              Get-EmuFactoryPackages, Get-EmuFactoryPlan, Remove-EmuFactoryDriver
