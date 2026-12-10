# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# probe/build.ps1 - see Emu.psm1 for the shared plumbing.
#
# Three proofs that need no device of their own:
#   handles.exe     what kernel objects a process holds (step 8's proof)
#   resetprobe.exe  RESET_DEVICE under a running stream
#   wedgetest.exe   the 0204's duplex capture fault, and a reset against it
# and serialprobe.exe, why a box's serial string reads empty.
#
# Each is built only where its source is: the public source tree carries
# handles alone.
#
# They include shared headers by repo-relative path ("engine/...",
# "hub/..."), so the repo root is on the include path.
$EmuRoot = $PSScriptRoot
while (-not (Test-Path "$EmuRoot/Emu.psm1")) { $EmuRoot = Split-Path $EmuRoot }
Import-Module "$EmuRoot/Emu.psm1" -Force
$ErrorActionPreference = 'Stop'

$repo = Get-EmuRepoRoot

Push-Location $PSScriptRoot
try {
    # handles.exe asks ntdll directly and needs none of the engine.
    if (Test-Path 'handles.c') {
        Invoke-EmuCl -Out 'handles.exe' `
                     -Sources @('handles.c') `
                     -ClFlags '/W3','/O2','/D','_UNICODE','/D','UNICODE'
    }

    # serialprobe.exe reads through usbhub - Windows' own path, with no
    # driver of ours in it - and then issues the SAME request through
    # emusbk_usb.sys for the A/B, which is why it links the engine.
    if (Test-Path 'serialprobe.c') {
        Invoke-EmuCl -Out 'serialprobe.exe' `
                     -Sources (@('serialprobe.c') + (Get-EmuEngineSources)) `
                     -Libs 'setupapi.lib', 'cfgmgr32.lib', 'advapi32.lib', 'user32.lib' `
                     -ClFlags '/W3','/O2',"/I$repo"
    }

    foreach ($t in @('resetprobe', 'wedgetest')) {
        if (-not (Test-Path "$t.c")) { continue }
        Invoke-EmuCl -Out "$t.exe" `
                     -Sources (@("$t.c") + (Get-EmuEngineSources)) `
                     -Libs 'setupapi.lib', 'cfgmgr32.lib', 'advapi32.lib', 'user32.lib' `
                     -ClFlags '/W3','/O2',"/I$repo",'/D','_UNICODE','/D','UNICODE'
    }
}
finally { Pop-Location }
