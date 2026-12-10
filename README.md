# Emu-USB-Audio-NG

The driver for the E-MU USB audio family: **E-MU 0202 USB**, **E-MU 0204
USB**, **E-MU 0404 USB** and **Tracker Pre USB**, on Windows, macOS and
Linux.

These interfaces were never USB Audio Class compliant: their streaming
interfaces are vendor-specific, so no operating system's built-in USB
audio driver binds to them, and the original driver is 32-bit and long
abandoned. This project is a new driver and control panel for all three
systems:

- **Windows 10/11 x64**: a kernel USB transport driver, an ASIO driver, a
  system-audio driver (Windows sound devices that play into the boxes),
  the hub service that runs the mixer, the routing and multi-box
  aggregates, the control panel, and the Netplay (audio to and from
  another computer).
- **macOS 13+** (Apple silicon and Intel): a Core Audio plug-in, the hub
  service, a CoreMIDI driver for the 0404's MIDI ports, the control app
  and the Netplay.
- **Linux**: the hub daemon, every box a PipeWire device, with a udev rule
  and a systemd user unit; an optional Qt 6 control app.

## Building and packaging

### Windows

Prerequisites:

- Visual Studio 2022 Build Tools with the C++ workload, and the Windows
  SDK 10
- WDK 10, for the two kernel drivers
- Inno Setup 6, for the setup package
- Windows PowerShell 5.1 or PowerShell 7

Build everything and make the setup:

```
windows\build.ps1 -Rebuild -Pkg
```

The setup is written to `windows\installer\out\EmuUsbAudioNG-Setup-<version>.exe`.
`windows\build.ps1` alone builds whatever is out of date; `-Sys`, `-Asio`,
`-Panel`, `-Bridge` and `-Netplay` pick components, `-Debug` builds with
logging, and `-Clean` removes the build outputs.

**Signing.** The drivers are test-signed. On first need the build makes a
signing key of your own in `%LOCALAPPDATA%\emusbk\signing\` and signs both
drivers with it; the setup carries that key's certificate and trusts it on
the machine it installs on. To sign with another key, set
`EMUSBK_SIGN_PFX` and `EMUSBK_SIGN_PASSWORD` (the certificate is
`EMUSBK_SIGN_CER`, or the `.pfx`'s name with `.cer`).

**Installing.** Test-signed drivers load only with test signing on: run
`bcdedit /set testsigning on` in an elevated prompt once and restart. Then
run the setup. From a build tree, `windows\install.ps1` (elevated) installs
the same parts, and `windows\uninstall.ps1` removes them.

The ASIO driver is built without Steinberg's ASIO SDK:
`windows\asio\asio_sdk.h` declares the interface from the public ABI every
ASIO driver conforms to.

### macOS

Prerequisites: the Xcode Command Line Tools (clang and swiftc).

```
cd macos
make            # everything, universal (arm64 + x86_64)
make pkg        # the installer: build/E-MU-USB-<version>.pkg
```

Without signing settings everything is ad-hoc signed, which runs on the
Mac it was built on; a package copied to another Mac is refused by
Gatekeeper until allowed in System Settings, Privacy & Security. For
distribution, `macos/packaging/build-pkg.sh` takes `EMUSBK_SIGN_APP` and
`EMUSBK_SIGN_PKG` (Developer ID identities).

### Linux

Prerequisites: meson, ninja, a C/C++ compiler, and the development files of
`libpipewire-0.3` and `libudev`. `libsystemd` and Qt 6 (Core, Gui, Widgets,
DBus) are optional; without Qt the control app is not built.

```
cd linux
meson setup build
meson compile -C build
sudo meson install -C build
systemctl --user enable --now emusbk-hubd
```

This installs the daemon `emusbk-hubd`, its systemd user unit, the udev
rule (access without root, USB autosuspend off for the boxes) and a
PipeWire setting that allows the boxes' sample rates.

## License

GPLv3, see [LICENSE](LICENSE). Two parts carry their own notices:

- `third_party/r8brain/`: the r8brain-free-src resampler, MIT (its
  README).
- `windows/kernel/bridge/`: started from Microsoft's ACX sample driver, MIT
  ([LICENSE-Microsoft-sample.txt](windows/kernel/bridge/LICENSE-Microsoft-sample.txt)).

E-MU is a trademark of its owner; this project is not affiliated with it.
ASIO is a trademark of Steinberg Media Technologies GmbH.
