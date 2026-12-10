# Emu-USB-Audio-NG

Modern drivers for the old E-mu USB audio interfaces — **0202 USB**,
**0404 USB**, **0204 USB**, and **Tracker Pre USB** — replacing Creative's
abandoned 32-bit kernel driver on Windows, with ports to macOS and Linux
that share the same engine, routing hub and model.

## Why this project exists

These devices are USB audio interfaces from the late 2000s. They were never
USB Audio Class compliant — Creative declared the streaming interfaces as
**vendor-specific** (`bInterfaceClass = 0xFF`), so Windows' built-in USB audio
driver doesn't bind to them. The original Creative driver is **32-bit kernel
only** (not updated since 2009) and is unstable on modern x64 Windows.

The hardware itself is excellent — quality 24-bit converters at up to 192 kHz
and low self-noise. I have all four models and love them. They just
needed a modern, working driver and... maybe some more :).

The Linux ALSA kernel module (`sound/usb`) supports them through four small
quirks layered on top of generic UAC1 parsing, and this project ports three
of them to Windows.

## Contents

- [Getting started](#getting-started)
  - [1. Install](#1-install)
  - [2. Play something](#2-play-something)
  - [3. The control panel](#3-the-control-panel)
  - [4. Virtual endpoints, and why you would want one](#4-virtual-endpoints-and-why-you-would-want-one)
  - [5. Routing in one minute](#5-routing-in-one-minute)
  - [6. The mixer](#6-the-mixer)
  - [7. One mix, several devices](#7-one-mix-several-devices)
  - [8. Things that need the hub service running](#8-things-that-need-the-hub-service-running)
  - [9. Several boxes as one device: aggregates](#9-several-boxes-as-one-device-aggregates)
  - [10. Audio outside the suite: Vaux and the Netplay](#10-audio-outside-the-suite-vaux-and-the-netplay)
  - [Troubleshooting](#troubleshooting)
- [Architecture](#architecture)
- [Hardware coverage](#hardware-coverage)
- [Quick start (for developers)](#quick-start-for-developers)
  - [Prerequisites](#prerequisites)
  - [Build the kernel driver](#build-the-kernel-driver)
  - [Build the ASIO driver DLL](#build-the-asio-driver-dll)
  - [Build the control panel](#build-the-control-panel)
  - [Building everything at once](#building-everything-at-once)
  - [Install the kernel driver](#install-the-kernel-driver)
  - [macOS](#macos)
  - [Linux](#linux)
- [License](#license)
- [Heritage](#heritage)

## Getting started

Everything below is the user's view, on Windows. The Mac has the same
routing, mixer and Vaux in a menu bar app, installed from one package;
Linux runs the hub as a PipeWire daemon. Build instructions for all three
live further down in *Quick start (for developers)*.

### 1. Install

Run the setup package, `EmuUsbAudioNG-Setup-<version>.exe`, with your
E-mu devices **plugged in**. It deploys to
`C:\Program Files\Emu USB Audio NG` what you choose:

| Install type | What it installs |
|---|---|
| **All** (the default) | everything below |
| **Routing only** | the hub service, the control panel, the ASIO driver for the virtual endpoints and the ASIO helper: routing, the mixer and Vaux, for a computer without E-mu hardware |
| **Routing and the Windows audio bridge** | routing, plus the bridge driver: Windows playback and recording devices |
| **Routing and the E-MU driver** | routing, plus the USB driver for the E-mu boxes (the factory E-MU driver is removed first) |
| **Netplay only** | the Netplay, for a computer that only plays what a Vaux sends |

or **Custom**. The bridge and E-MU drivers are not signed by Microsoft:
they need Windows' test-signing mode (Secure Boot off, a restart, a
"Test Mode" mark on the desktop, and some programs refuse to run in it),
and setup says so before it goes on. Routing and its drivers need
Windows 10 version 2004 or later; the Netplay alone runs on any
Windows 10. With routing chosen, two more choices are offered, ticked on
a first install: **Register ASIO drivers**, and a **Windows Firewall**
rule that lets a Vaux on another computer reach a listening one here
(every network, or *Only on private and domain networks*; see step 10).
The Netplay has a firewall rule of its own, and starts at logon if you
leave that ticked.

Running setup again, or choosing the suite in Programs and Features,
opens a maintenance page: **Repair**, **Remove the system-audio
bridge**, or **Uninstall**. Uninstall asks whether to remove your
settings as well, and keeps them by default.

A box plugged in for the first time after installing works in the mixer
and the router straight away. The panel then offers to register it as an
ASIO driver so DAWs can see it too.

Developers who build from source use `windows\install.ps1` instead,
from an elevated shell. With no switches it installs everything;
`-Sys`, `-Asio`, `-Panel` or `-Bridge` installs just that component.

The drivers are test-signed (with the key of whoever built the setup), so
Windows must be willing to
load a test-signed driver. Setup warns you if test signing is off. See
*Install the kernel driver* below.

### 2. Play something

Each connected device appears in your DAW's ASIO device list as
**`ASIO <model> (<n>) (emusbk)`** — e.g. `ASIO 0204 (1) (emusbk)`. Every
box is numbered, and the number stays with the box: a second 0404 is
`ASIO 0404 (2) (emusbk)`. The control panel calls each box by the same
name, `0404 (2)`. Pick one and play.

If a device does not appear, the host cached the list at startup —
rescan or restart it.

### 3. The control panel

`emusbk_panel.exe` (Start it from `C:\Program Files\Emu USB Audio NG`) is
the settings UI and the control for everything in *Routing*, below; the
audio itself runs in the hub service, `emusbk_hubd.exe`.
It lives in the notification area: closing the window only hides it,
**Exit** in the tray menu really quits, and **Start with Windows** in the
same menu makes it available at logon.

Its five tabs are **Devices**, **Router**, **Mixer**, **Status** and
**About**. Sample rate, buffer size and the USB engine settings are
per-device: open them from the Devices tab, or from your DAW's "control
panel" button — it is the same dialog, and it always opens in the control
panel (started in the tray if it is not running). Applying a new rate,
buffer, channel mode or USB engine setting while a DAW plays the box makes
the DAW restart its audio with it.

Right-click a box on the Devices tab for more:
- **Rename…** gives it a name of your own ("Desk", "Rack left"), shown
  everywhere in the panel. Your DAW still lists it under its own name,
  and its routing and mixer settings stay as they were.
  **Show original names**, at the bottom of the tab, shows the boxes'
  own names again for as long as it is ticked.
- **Identify** makes the box say its own name out of outputs 1/2. That
  is how you tell two boxes of the same model apart.
- **Output delay…** holds back the mixer's audio to the box, up to 1.5 s,
  for speakers at different distances or in other rooms. See step 7.
- **Update firmware…** writes E-MU's own firmware (8.04) to a 0404,
  Tracker Pre or 0202. Only a file whose SHA-256 matches firmware known to flash
  correctly is sent. Not for the 0204, a box in an aggregate, or a box in
  use.
- **Forget device**, **Dump descriptor** and **Reset device** are on the
  same menu.

**Problems go to the tray.** When a DAW is turned away, a box is lost,
or an aggregate's clock changes, the panel says so in a notification
balloon. Windows does not keep those, so **Notifications…** on the
Status tab lists the last 20, with their times.

**The latency your DAW is told is measured, not estimated.** Each model's
figures come from a cable loop from its output to its input, split between
input and output by its converter chips' datasheets, so recordings land
where they should. **Calibrate latency…** on a device's right-click menu
measures *your* box the same way (Line Out 1 → Input 1, about two to three
minutes, every rate at both USB poll settings) and uses its own figures
from then on; **Reset to model** undoes it. Presets never copy one box's
calibration to another.

> **One application per device, and a DAW beats the hub.** A device
> interface can be claimed by exactly one client at a time, enforced in
> the kernel. Between two applications the first one keeps it, and the
> second gets a clear error rather than silence. But a DAW that opens a
> box's own entry always gets the box. The mixer, routes and bridges
> using it step aside, and they resume when the DAW closes it. A box
> that belongs to an aggregate opens only through the aggregate's entry.

### 4. Virtual endpoints, and why you would want one

A **virtual endpoint** is a user-named ASIO device that you create in the
panel. It appears in DAW lists like real hardware, but what it actually
plays through is decided by the routing matrix — not by the DAW.

That buys you three things:

- **Your project stops naming your hardware.** Save a project against
  `Studio Out`, then change which physical box `Studio Out` feeds
  without touching the project.
- **Several applications at once.** Hardware is one-client-only, but each
  application can own its own virtual endpoint, and the mixer sums them
  into one device.
- **Moving audio between applications**, since one virtual endpoint's
  output can feed another's input.

Create them on the **Router** tab: *Add virtual…*, give a name, and a
count if you want several at once.

### 5. Routing in one minute

The **Router** tab is a grid. **Rows are sources** (things that produce
audio), **columns are destinations** (things that consume it). Click a
cell to connect that row to that column.

- To hear a virtual endpoint on real hardware: tick
  *your virtual* × *the device column*.
- To put a source into the mixer: tick *your virtual* × **`Mixer In`**.
- To hear the mixer: tick **`Mixer Out`** × *the device column(s)*.
- To record a device: tick *`<device> in`* × *a virtual*, then open that
  virtual in your DAW and record it.

Most columns are single-source: clicking a cell replaces whatever fed
that destination. `Mixer In` is the exception — it sums any number of
rows. Cells that would create a feedback loop show a red ✗ instead of
connecting, so a loop cannot be built by accident. Routing is saved as
you click.

**Keep devices open**, under the grid, keeps routed boxes open while
nothing plays. The first note then has no warm-up, and an input routed
into the mixer keeps metering. Untick it and a box is closed a few
seconds after the audio stops, so other programs can have it.

### 6. The mixer

Anything ticked into `Mixer In` gets a channel strip on the **Mixer**
tab: fader, meter, balance, mute, solo, **Mono**, and a **Mix** button —
plus a master strip with mute and dim. Sources can be added and removed
while audio is playing without a click.

The mixer runs at one **bus rate**. A source arriving at any other rate
is resampled onto it, which is what the mixer is for; the Status tab
shows every member's rate so an unintended conversion is visible.

**A destination on External clock sets the bus rate.** When a 0404 the
mix plays to is locked to its S/PDIF input, the source owns its rate, so
the bus runs at that rate; your saved rate is kept and comes back when it
returns to Internal. The Mixer tab shows the rate greyed as *S/PDIF in
rate*, and a recording in progress stops at the change, since a file has
one rate.

**Buffer targets**, beside the bus rate, set how much audio the mixer
keeps in hand: *input* for each source and *output* for each device it
plays to. More is safer against dropouts but adds latency. **Auto**
suits nearly every rig.

**Four mixes.** Every member belongs to one of `Mix0`…`Mix3`, chosen
with its Mix button, or to `All`, which feeds every mix at once — useful
for a talkback or a click that everyone needs. Each mix has its own
master — fader, balance, mute, dim and meters, all separate. The master's own Mix button
chooses which one you are looking at; every mix is summed and metered
whether or not it is on screen. *Filter by mix* narrows the
strip list to the mix you are working on.

**Each destination plays the mix you point it at.** On the Router tab a
routed `Mixer Out` cell carries a small `Mix` label beside its dot:
click it, or scroll it, to choose which mix travels that route. So one
device can carry the main mix while another carries a cue, and the
recorder can capture a third.

Switching the master to a mix with nothing assigned to it is a normal
state, not an error: the strips list is empty and says so, and the
master stays put so you can switch back.

**How busy is the machine?** Tick **Show load** on the Status tab and it
grows a `Load` section at the top: how long the hub takes to produce one
period of audio, against how long it has. `Mixer` is the mixing itself,
`Dest` the per-device conversion when the mix drives more than one
device, and `Total` the two together. Read the **peak**, not the mean —
audio does not fail on average, and one period over budget is one gap
you hear. `LATE` means it already happened. The switch stops the
measuring as well as the display, and starts off.

**Mono** folds a strip to `0.5 × (L + R)` on both channels. Centred
material keeps its level, wide material sits about 3 dB back, and
anything out of phase disappears — which is the point of the check. With
Mono on the balance knob becomes a **pan**, and the strip meters as a
single bar rather than two lanes.

### 7. One mix, several devices

Tick `Mixer Out` into more than one device column and the same mix plays
on all of them at once. The devices have independent crystals, so the
hub service continuously measures and corrects the drift between them — that
correction means no destination is bit-exact while several are active,
which matters for measurement, not for listening.

**Output delay** lines them up in the room. Right-click a box on the
Devices tab → **Output delay…**:
- **Time**: the box's own delay. Two fields are tied, **Delay** in ms
  and **Distance**, how far sound travels in that time (10 ms is 3.43 m
  at 20 °C). Type either one.
- **Time-align speakers**: the same two fields, but **Distance** is from
  this box's speaker to the listening position. Enter it for every box
  that plays together. The farthest speaker plays undelayed and each
  nearer box waits for the difference, so the sound arrives at once.
  Move a speaker or change the temperature and they all re-align.

Units (metric or imperial) and the room temperature are shared by every
box. The temperature sets the speed of sound; altitude does not matter.
The delay is exact to the sample (measured: 10 ms set, 441 samples at
44.1 kHz), and changing it while the mix plays dips that box for a few
milliseconds instead of clicking. It applies to the mixer's audio only,
including the clock master of an aggregate. A DAW opening a box itself
is not delayed. Presets keep it.

### 8. Things that need the hub service running

**The control panel can be closed.** The mixer, the mixer's output to
hardware, hardware capture, aggregates, the system-audio bridges and the
Vauxes all run in the **hub service** (`emusbk_hubd.exe`). It starts by itself at
every logon and keeps playing whether or not the panel is open. Plain
virtual→virtual routing does not need the service at all.

If the service is stopped, everything that relies on it is silent, and
nothing else takes over. The **Status** tab shows the service's state
and has **Start**, **Restart** and **Stop** buttons. The panel's own
**Start with Windows** option is only for the panel's window and tray
icon. The audio does not need it.

### 9. Several boxes as one device: aggregates

An **aggregate** presents several boxes to a DAW as one ASIO device,
`ASIO <name> (emusbk)`, with two inputs and two outputs per box. Each
box's channels land on their own tracks. The mixer can carry audio
between boxes too, but it *sums* the channels, and an aggregate keeps
them apart.

To make one, select two or more boxes on the Devices tab, right-click,
choose **Aggregate devices…** and give it a name.
- **The order sets the channels.** The first member is 1/2, the second
  3/4, and so on. ▲/▼ beside the list move a member.
- **The clock source is Hardware or Software.** The **Master Clock**
  column picks which box is the clock. It is a separate choice from the
  channel order, so picking it never renumbers anything.

Later you can add a box, remove a member, rename the aggregate or
dissolve it from the same right-click menu. While a box is a member it
leaves the Router, and its own ASIO entry refuses to open: the DAW is
told to use the aggregate's entry instead.

**The clock** is what the two modes differ in:

| Clock | What you get |
|---|---|
| **Software** (any mix of models) | Every box is resampled to follow a timer in the PC. Nothing is bit-transparent. Measured, members land within about 0.5–2.5 ms of each other and drift by a millisecond or so a minute. Fine for separate sources on separate tracks, but not for two mics on one source. |
| **Hardware sync** (0404s only) | The boxes share one clock over S/PDIF: the master's S/PDIF OUT goes to the other box's IN; for three or more, best through an active S/PDIF splitter (a star), though a chain works too. The hub switches the other boxes to External by itself once the master's signal reaches them. Nothing is resampled in either direction, the boxes start within a few frames of each other, and the latency is the master box's own: a loopback measured it within a millisecond of a lone 0404 at the same buffer. |

Hardware sync has a few rules:
- **Only for 0404s.** If any member is another model, the aggregate runs
  on the software clock, with no exceptions.
- **Never half-synced.** Until every member is locked, it runs on the
  software clock. Pull a cable and it falls back at once. Plug it back
  in, and once the clock has held for 3 seconds it syncs again and
  re-aligns the members, without stopping the DAW (measured: within
  about 25 frames afterwards).
- **Your own clock settings are kept.** The hub overrides a member's
  clock source while it is a member. The device page shows that setting
  greyed, as *Set by the aggregate*. When the box leaves, it gets its
  own setting back.
- **An outside clock is followed.** If the master itself receives
  S/PDIF, after 3 s it follows that signal, and the whole aggregate with
  it. A member's OUT cabled back into the master's IN is detected as a
  loop and refused.
- **96 kHz at most.** The 0404's S/PDIF receiver does not lock above
  that, on coax or optical (measured, see below).

You can follow it all in the panel. The Devices tab's *In use by* column
shows each member's role: *clock master*, *synced*, *locking to S/PDIF*
or *waiting for S/PDIF signal*. The Status tab says what is missing, and
a tray notice says when sync starts, stops or changes.

**One mix on several boxes (mirroring).** Route `Mixer Out` into the
aggregate. Its cell's menu then says *Select one or more outs*: tick any
number of boxes and they all play the same mix. Ticking or unticking one
takes effect at once, without a gap on the others. Measured on hardware
sync, the mirrored boxes stay within one sample of each other; on the
software clock, within a few samples. Every box gets the mix through its
own converter, so it is not bit-exact. Only the mixer can mirror: a
virtual endpoint or a bridge routed straight into the aggregate plays
one box, so route it through the mixer for several. Add **Output delay**
(step 7) when the speakers stand at different distances.

### 10. Audio outside the suite: Vaux and the Netplay

A **Vaux** connects the router to audio the suite does not own, both
ways: a row and a column like a virtual endpoint's, stereo each way, each
direction used only while it is routed. Its far side is one of:

- **An audio device of this computer** — onboard sound, a USB headset, a
  monitor's HDMI output, another make of interface. Shared with other
  programs, or **exclusive** for audio Windows does not touch.
- **A Netplay on another computer** — `emusbk_netplayd.exe`, a small tray
  program for a computer without the suite (the setup's **Netplay only**
  install type; on the Mac, a menu bar app in the package). It
  plays and records on that computer's devices. Only the computers on its
  **allowed list** may connect; its tray menu edits the list and offers
  to allow one that was refused.
- **A Vaux on another computer with the suite** — one of the two
  **listens**, the other connects to it, and each router sees the other's
  audio. All the listening Vauxes of a computer share one port (47000, or
  47001 when a Netplay there has 47000) and one allowed list.

Make one on the Router tab: **Add endpoint**, type **Vaux (outside
audio)**; up to 8. **Find endpoints** in its settings asks the other
computer what it offers: a Netplay's devices or a hub's listening Vauxes.

**The far side is the clock.** A source routed only into a Vaux follows
the far side's device, so it arrives bit for bit (at 24 bits over the
network); one that also feeds a device with its own clock is trimmed a
few parts per million instead. Over the network the audio goes
uncompressed (RTP over UDP, a little over 2.3 Mbit/s each way at 48 kHz),
so it is for a LAN. The listening computer's firewall must let it in:
setup adds a rule for the Netplay, and one for the hub service (step 1). The Router's tooltip, the Status tab
and the tray say what a Vaux is doing. The panel's help has the details.

### Troubleshooting

| Symptom | What it means |
|---|---|
| Device missing from the DAW's list | The host cached the list — rescan or restart it. A device switched off at boot still keeps its entry, so it should reappear on its own. A box connected for the first time has no entry until you accept the panel's offer to register it. If you chose **Not now**, use **Refresh ASIO registrations** on the Devices tab. |
| "Device busy" / could not open | Another application holds that device: close it. The hub never causes this, because it steps aside for a DAW. A box in an aggregate opens only through the aggregate's entry. The tray notification says which case it is, and the Status tab's **Notifications…** keeps it. |
| Device row says **Disconnected** | It is switched off or unplugged. Its routing and mixer membership are kept, so powering it on restores the setup. *Forget device* drops it deliberately. |
| A mixer source is silent | Not a rate problem — an off-rate member is resampled onto the bus. Check its strip: muted, fader down, another strip soloed, or it is assigned to a mix you are not listening to. |
| A Vaux to another computer stays silent | Its state is in the Router's tooltip and on the Status tab. *refused* means this computer is not on the other side's allowed list; *not answering* usually means the other computer's firewall, or a wrong address or port. |
| The mixer, a hardware route or a bridge is silent everywhere | The hub service is probably stopped. Open the **Status** tab and press **Start** (or **Restart** if it says *not responding*). See step 8. Closing the panel does not cause this. |
| Clicks or dropouts | Raise the buffer size, or the URB depth, in that device's settings dialog. The **Dropouts** readout in that same dialog shows whether the engine is really losing packets, or whether the noise is coming from somewhere else. |


## Architecture

On Windows, a custom KMDF kernel driver (`emusbk_usb.sys`) under the
user-mode parts:

```
DAW / any ASIO host                             emusbk_hubd.exe (service)
        │ ASIO COM API                                  │ hosts the ROUTING HUB
        ▼                                               │ (mixer, SRC, capture,
emusbk_asio.dll ──── shared-memory rings ───────────────┤  mixer→hardware out,
        │                (audio between processes)      │  bridge + Vaux agents)
        │ DeviceIoControl(EMUSBK_IOCTL_*)               │
        ▼                                               ▼
emusbk_usb.sys                ← this project (KMDF, derived from libusbK)

emusbk_panel.exe (tray) ── status block + command pipe ──▶ the service
        controls and monitors it; runs no audio itself
        │ WdfRequestSend → URB
        ▼
USBD / usbxhci.sys → device
```

**Every part does one job:**

| Part | Its job |
|---|---|
| `emusbk_asio.dll` | the ASIO driver a DAW loads, **and nothing else**: the hardware, virtual and aggregate entries. No hub code, no user interface — its settings button asks the control panel to show the page. |
| `emusbk_hubd.exe` | **all audio** the suite runs itself, no GUI: the mixer, resampling, hardware capture, playing the mix to a device, the hub side of aggregates, the bridges, the Vauxes (a device here, a Netplay, or another computer's Vaux, and the listening port), the box controls, Identify's voice. Starts at logon and keeps playing with the panel closed. |
| `emusbk_panel.exe` | **all user interface**: every page, each box's settings page, and the utilities (firmware update, latency calibration, Identify's menu). It loads no DLL and runs no audio. |

Audio moves between processes through shared broadcast rings; the panel
reaches the service through its status blocks and a command pipe.

**Why a kernel driver?** The standard Microsoft `WinUSB.sys` and the
third-party `libusbK.sys` both impose constraints on isochronous URB
construction (`NumberOfPackets % 8 == 0` etc.) that prevent us from matching
Creative's captured URB recipe (2 packets per URB at HS-3, sequential
`StartFrame` chaining). Our `emusbk_usb.sys` strips all the libusbK extras and
exposes a small surface of IOCTLs — exactly what the user-mode side needs to
match ALSA / Creative behavior on the wire.

The drivers are test-signed, so Windows has to run in test-signing mode;
Microsoft attestation is not being pursued for now.

**The same core on three systems.** The streaming engine (`engine/`), the
routing hub (`hub/`), the panel's model (`model/`) and the Vaux network
code (`net/`) are shared C/C++. Each system adds only its transport and
its host:

| | Transport | Hub host | App-facing audio | Control |
|---|---|---|---|---|
| Windows | `emusbk_usb.sys` | `emusbk_hubd.exe` | ASIO (`emusbk_asio.dll`), the bridge driver | `emusbk_panel.exe` |
| macOS | IOKit, user mode | `emusbk-hubd` (a launch daemon) | a Core Audio plug-in, a CoreMIDI driver | the menu bar app |
| Linux | usbfs, user mode | `emusbk-hubd` (a user service) | PipeWire nodes | a Qt 6 app |


## Hardware coverage

The kernel INF binds all four E-mu USB audio interfaces released by Creative
in the late-2000s. They share firmware, descriptor layout, and the same
control protocol; per-device differences are physical I/O (jack count, mic
preamps, S/PDIF / MIDI presence) and the rate ceiling on the Tracker Pre.

| PID    | Model              | Analog I/O    | S/PDIF   | MIDI | Max rate | Status |
|--------|--------------------|---------------|----------|------|----------|--------|
| 0x3F19 | E-mu 0204 USB      | 2 in / 4 out  | —        | —    | 192 kHz  | ✅ Verified — all 6 rates (44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz) clean playback **and** recording at 2 ch and 4 ch; full ASIO duplex verified. |
| 0x3F04 | E-mu 0404 USB      | 2 in / 2 out  | in + out | yes¹ | 192 kHz  | ✅ Verified — all 6 rates clean playback; **S/PDIF in AND out confirmed bit-transparent by loopback** (4-ch alts, channels 3-4); **S/PDIF proven end to end**: output transmitting and externally locked at 44.1 / 48 / 88.2 / 96 kHz (every rate its S/PDIF supports), clock source + lock + detected rate, auto-sync and manual re-sync against a real mismatch, and the Consumer / AES-professional output format confirmed on the wire via DIGICheck channel status; analog soft limiter working; multi-device and multi-destination with 0204 / Tracker Pre confirmed. |
| 0x3F0A | E-mu Tracker Pre   | 2 in / 2 out  | —        | —    | 192 kHz  | ✅ Verified — all 6 rates clean playback; multi-device and multi-destination coexistence confirmed. |
| 0x3F02 | E-mu 0202 USB      | 2 in / 2 out  | —        | —    | 192 kHz  | ✅ Verified 2026-10-31 on a real unit: every rate both ways, duplex, the hub's routes, ASIO latency measured by loopback. |

¹ The 0404's MIDI interface (iface 3, endpoints `0x05` / `0x85`) works on
the Mac (a CoreMIDI driver, `macos/midi/`) and on Linux (the kernel's
`snd-usbmidi`). On Windows it **will not be implemented**.

The 0404 totals 4 in / 4 out when its stereo S/PDIF pair is counted alongside
the 2 analog channels in each direction. The 0204 reaches 4-channel output
through its dual headphone-amped front jacks (an independent AK4396 DAC —
channels 1-2 are the line outs, 3-4 the headphone pair), not via digital
expansion. Two 0404 caveats worth knowing: its S/PDIF tops out at 96 kHz
(no 4-channel alts above that, so the firmware forces stereo and S/PDIF
goes silent at 176.4 / 192 kHz), and its channel routing is strictly
orthogonal — in 4-channel mode channels 1-2 reach the analog outs only and
3-4 the S/PDIF only, with no mirroring.

### Chaining 0404s over S/PDIF — measured, 2026-09-02

Several interfaces can only be made **sample-accurate** by sharing one
clock in hardware; software drift correction is the fallback everywhere,
including here (see step 9, *aggregates*). The 0404 is
the only model in this family with a clock-source register, so a chain of
them — box 1 internal, each subsequent box locked to the one before — is
the route to it. Four things were measured on a single 0404 with a
TOSLINK cable looped from its own optical output back to its own optical
input:

- **A carrier is present with nothing streaming.** Idle, no host, no USB
  audio at all, the S/PDIF output transmits at 48 kHz. An upstream box
  therefore does not have to be playing, and does not have to give up
  its digital pair, for the next box to have something to lock to.
- **The S/PDIF output is clocked from the SELECTED source**, which is
  what makes a chain of three work: a box locked to its input
  re-transmits that clock rather than its own crystal. Shown by the
  collapse — selecting External on a self-loop took the detected rate
  from 48 kHz to zero, which only happens if the transmitter follows
  the clock source.
- **It locks in 2-channel mode**, proven against an RME Babyface Pro as
  the upstream clock: detected rate 48 kHz, lock bit set, stable, with
  the transmitter surviving. The control panel greys that row in
  2-channel mode; that is a decision about the digital AUDIO pair, not a
  hardware limit. **So a chain costs no channels** — every box keeps its
  digital pair free.
- **A rate change follows, but the host has to re-issue the rate.**
  Moving the source 48 k -> 44.1 k: the 0404 detected 44.1 immediately,
  dropped lock and flashed its Ext LED, because its own rate register
  still said 48 k. Setting the matching rate restored lock and the LED
  went steady. A flashing Ext LED therefore means "rate mismatch", not
  "no signal" - and the driver's auto-sync is what normally repairs it
  within about 750 ms.
- **The input is coax or optical by FRONT-PANEL BUTTON** — both outputs
  are always live in parallel, but only one input is selected. Probing
  the coax receiver with an optical cable connected reads a completely
  convincing `0 Hz`, which is what an entire first pass of this test
  measured before the button was pressed.

> **One trap worth knowing before wiring a chain: selecting External
> with no valid input is not recoverable in software.** The transmitter
> stops and stays stopped — through playback in either channel mode,
> through idle, and through setting the clock source back to Internal.
> Only a physical power cycle restored it. So an upstream box switched
> off does not merely unsync the next one; it silences that box's own
> S/PDIF output and everything below it in the chain.


**The rate ceiling for a CLOCK chain is 96 kHz, and it is a RECEIVE
limit, not a transmit one.** Measured against the RME at each rate:

| rate | 0404 transmits | 0404 receives + locks |
|---|---|---|
| 44.1 kHz | ✓ | ✓ |
| 48 kHz | ✓ | ✓ |
| 96 kHz | ✓ | ✓ |
| 176.4 kHz | not tested | not tested |
| **192 kHz** | **✓** — the RME locked to our output | **✗** — not even DETECTED, on optical (twice) or coax |

That asymmetry is worth stating plainly because it contradicts the
obvious reading of the old note: "S/PDIF maxes at 96 kHz" is about the
4-channel AUDIO alts, and the transmitter clearly exceeds it — a 192 kHz
stream from the 0404 is valid enough for another vendor's converter to
lock to. What stops at 96 kHz is the RECEIVER, and in a chain every box
after the first has to receive. So four boxes chained is a 96 kHz
proposition.

> **Coax does not lift the ceiling either** (measured 2026-10-19 on a
> second 0404, whose button does switch to coax). At 192 kHz the coax
> input is not detected, the same as optical, so 96 kHz is the
> receiver's limit whichever jack is used, not a TOSLINK limit.
>
> **The S/PDIF button only switches the INPUT.** Both outputs always
> transmit. On the first unit the button never switched: the Optical LED
> stayed lit through every press, and detection followed the optical
> jack. The second unit's button works, so that is a fault in that one
> box. Plugging a coax cable does not take over the selection either:
> with the optical input fed at 44.1 kHz and the coax loop carrying
> 48 kHz, the detector stayed on 44100.

> **A SELF-LOOP IS NOT A RELIABLE INSTRUMENT.** Looping the 0404's own
> optical output back to its own input worked once, early, and then
> stopped detecting for the rest of the session — with the transmitter
> visibly lit and the receiver provably fine, since an external source
> read correctly the moment it was plugged in. An hour went into
> chasing a dead cable, a stuck button and an unidentified register
> before the known-good source settled it. Use another device as the
> source; keep the self-loop for a first smoke test at most.

All four questions are therefore settled, and a three-box chain is
viable on this hardware without any box giving up its digital pair.
**Two of ours now run as one**: an aggregate of two 0404s, one clocking
the other over S/PDIF, is what *hardware sync* is (step 9 above). It
measured 0 ppm between the boxes and 1 frame apart in a loopback.

**Three and four boxes, measured since** (2026-10-29 to 11-19). A chain
of three syncs, but whichever box is LAST can lose both its streams for
up to about half a second on the first start after a rate change; it is
not the firmware, the box or the cable. Four in a chain made it worse, and
the loss cascaded down the chain. A **star** fixes it: the master's
S/PDIF out into a splitter, one splitter output to each other box. With
four 0404s on a splitter no box's stream ever stopped, members started
within ±3 frames at the same rate, and 16–59 frames apart after a rate
change. So for three or more boxes, use a splitter rather than a chain.
A hardware-synced aggregate also keeps its session rate on the boxes
afterwards when it is 96 kHz or less, which limits a chain's dropout to
the first start after a rate change.

All devices use:
- USB 2.0 high-speed, **vendor-specific** interface class (`bInterfaceClass=0xFF`)
  — which is why Microsoft's built-in USB audio class driver doesn't bind.
- IAD-grouped composite topology (`MI_00` is the single child PDO covering
  the audio control, playback, and capture interfaces).
- 24-bit signed little-endian, packed (3 bytes per sample) audio.
- Sample-rate switching via Extension Unit 12 + alt-setting `SET_INTERFACE`,
  not standard UAC1 endpoint sample-rate control.

All four expose the full 6-rate set: 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz.


## Quick start (for developers)

### Prerequisites

- Windows 10/11 x64
- Visual Studio 2022 Build Tools with the C++ workload (`cl.exe`)
- Windows SDK 10 (ships with Build Tools)
- WDK 10 (for building the kernel drivers)
- Inno Setup 6 (for the setup package)
- Windows PowerShell 5.1 or PowerShell 7
- Admin access on the target machine
- `bcdedit /set testsigning on` (one-time, then reboot)

**Signing.** Both drivers are re-signed after the build by
`Get-EmuSigningCert` in `windows\Emu.psm1`: a key in `EMUSBK_SIGN_PFX`
(password in `EMUSBK_SIGN_PASSWORD`, certificate in `EMUSBK_SIGN_CER` or
beside the `.pfx`) if set, else a key made for you on first need in
`%LOCALAPPDATA%\emusbk\signing\` and kept for every later build. The
setup carries the matching certificate, trusts it on the machine it
installs on, and refuses drivers signed by another.

### Build the kernel driver

A wrapper script handles vcvars setup, WDK content-root export, and
msbuild invocation:

```
windows\kernel\transport\build.ps1            # Release build (what gets deployed)
windows\kernel\transport\build.ps1 -Debug    # Debug build (DbgPrint logging on)
```

Output: `windows\kernel\transport\x64\{Debug,Release}\emusbk_usb\` —
`emusbk_usb.sys`, `emusbk_usb.inf`, `emusbk_usb.cat` (test-signed - see
*Signing* above). The system-audio bridge
driver builds the same way: `windows\kernel\bridge\build.ps1`.

### Build the ASIO driver DLL

Same `-Debug` semantics as the kernel build. Both variants are optimised.
The prod build is STRIPPED: no symbols, no PDB, no debug directory, no
path from the build machine, a reproducible link (`/Brepro`) and
`NDEBUG`. The debug build compiles `EMU_DBG` logging in and carries full
symbols, with the PDB recorded by bare file name only. The About page
marks a debug build as such on every row.

```
windows\asio\build.ps1               # prod build (EMU_DBG stripped) - deployed
windows\asio\build.ps1 -Debug       # EMU_DBG live
windows\asio\build.ps1 -NoOpt       # /Od for stepping through under a debugger
```

Output: `windows\asio\emusbk_asio.dll`. Register with:

```
regsvr32 windows\asio\emusbk_asio.dll
```

Or use the convenience script `windows\asio\install.ps1` (unregisters then
re-registers in one step; this is the same script `install.ps1`
calls). `windows\asio\uninstall.ps1` removes the registration.

### Build the control panel

```
windows\panel\build.ps1              # prod build (/O2, stripped) - deployed
windows\panel\build.ps1 -Debug       # same, with EMU_DEBUG defined
windows\panel\build.ps1 -NoOpt       # /Od for stepping through under a debugger
```

Output: `windows\panel\emusbk_panel.exe`, plus the node helper
`emusbk_bridgedev.exe`, the hub service `emusbk_hubd.exe` and the ASIO
helper `emusbk_asiohelper.exe` (a Vaux's third-party ASIO driver in a
process of its own) — one build, four binaries. None of them loads
`emusbk_asio.dll`: the service links
the hub itself, and the settings page is the panel's. Register the DLL for
the DAWs; the panel only uses its path, to re-register it.

### Building everything at once

`windows\build.ps1` drives every component, skipping anything
already built:

```
windows\build.ps1                    # whatever is out of date
windows\build.ps1 -Asio              # one component
windows\build.ps1 -Rebuild           # force
windows\build.ps1 -Clean             # remove build outputs
windows\build.ps1 -Rebuild -Pkg      # a release: rebuild, then the setup exe
```

It takes the same `-Sys` / `-Asio` / `-Panel` / `-Bridge` selection and
`-Debug` flag as `install.ps1`, and `-Netplay` (none selected: all five). Every user-mode binary is compiled with
the one flag profile in `Emu.psm1` (`Get-EmuBuildFlags`). `-Pkg` runs
`windows\installer\build-installer.ps1`, which needs Inno Setup 6 and
writes `windows\installer\out\EmuUsbAudioNG-Setup-<suite>.exe`. It
packages whatever is on disk, which is why a release always uses
`-Rebuild`. Every script runs under Windows PowerShell 5.1 as well as 7.

The Netplay, for the computer a Vaux plays to, is a component of the
same setup (`build.ps1 -Netplay` builds it alone; quit a Netplay
running from `windows\netplayd` first). Its own setup was retired on
2026-12-09; the suite's setup removes an install of it when the Netplay
is chosen, keeping its settings.

### Install the kernel driver

Run elevated. Default installs the Release / prod build; pass `-Debug`
for the variant with DbgPrint and `EMU_DBG` logging compiled in (visible
in DebugView):

```
windows\install.ps1                 # everything: transport, ASIO DLL, panel + hub, bridge
windows\install.ps1 -Debug         # the debug-logging build
windows\install.ps1 -Sys            # kernel driver only
windows\install.ps1 -Asio -Panel    # user-mode parts only
windows\install.ps1 -Bridge         # system-audio bridge driver only
```

`install.ps1` is an orchestrator: it deploys into
`%ProgramFiles%\Emu USB Audio NG` (use `-InPlace` to register the build
tree instead). The install steps themselves live once, in
`windows\EmuSetup.psm1`, which the setup package uses too. Both drivers
build reproducibly, so the kernel step **skips** when the driver in the
store is byte-identical to the new one. A rebind power-cycles a
bus-powered box, so that matters. `-Force` rebinds anyway. When the
driver has changed, the step removes the prior emusbk INF from the
driver store before installing the new one. `uninstall.ps1` takes the
same component flags.

After installing, the **hub service** (`emusbk_hubd.exe`) is started for
you and starts again at every logon: it runs the mixer, hardware capture,
mixer-to-hardware output, aggregates, the system-audio bridges and the
Vauxes. The **control
panel** only configures and monitors it — closing the panel leaves the
audio running, and the panel's Status tab can Start, Restart and Stop the
service. Its tray menu has a "Start with Windows" option of its own.

Verify post-install state:

```
> Get-PnpDevice | Where-Object { $_.InstanceId -match 'VID_041E.PID_3F19' }
E-mu 0204 USB (emusbk) OK     emusbk  CM_PROB_NONE
USB Composite Device   OK     usbccgp CM_PROB_NONE
```

### macOS

Needs the Xcode Command Line Tools (clang and swiftc); no Xcode.

```
cd macos
make            # everything, universal (arm64 + x86_64), ad-hoc signed
make pkg        # the installer: build/E-MU-USB-<version>.pkg
```

The package has three choices: **Routing** (the hub as a launch daemon,
the Core Audio plug-in, the app, and the MIDI driver), **Netplay**, and a
hidden part with the uninstaller. The app needs macOS 13 or later.
`macos/install.sh` installs a build tree directly, for development. For
distribution, `macos/packaging/build-pkg.sh` takes `EMUSBK_SIGN_APP` and
`EMUSBK_SIGN_PKG` (Developer ID identities).

### Linux

Needs meson, ninja, a C/C++ compiler and the development files of
`libpipewire-0.3` and `libudev`; `libsystemd` and Qt 6 (Core, Gui,
Widgets, DBus) are optional, and without Qt the app is not built.

```
cd linux
meson setup build
meson compile -C build
sudo meson install -C build
systemctl --user enable --now emusbk-hubd
```

The install puts in the daemon, its systemd user unit, the udev rule
(access without root, USB autosuspend off for the boxes) and a PipeWire
setting that allows the boxes' rates.


## License

This project is licensed under the **GNU General Public License v3.0** — see
`LICENSE` in the project root for the full text.

GPLv3 is required (not merely chosen): the kernel driver is a direct derivative
of libusbK, which is offered under **GPLv3 or a BSD-style license** at the
licensee's discretion. This project exercises the **GPLv3** option, so the
derivative driver — and the combined work — is GPLv3. Every source file
of this project carries the header `SPDX-License-Identifier:
GPL-3.0-or-later`.

Two parts carry their own notices: `third_party/r8brain/`, the
r8brain-free-src resampler (MIT, its README), and the files of
`windows/kernel/bridge/` that come from Microsoft's ACX AudioCodec sample
(MIT, [LICENSE-Microsoft-sample.txt](windows/kernel/bridge/LICENSE-Microsoft-sample.txt)).
The libusbK-derived files of the transport driver keep their original
headers.

> **Note on the ASIO SDK:** the user-mode ASIO driver implements Steinberg's
> ASIO interface, but it is built WITHOUT Steinberg's SDK:
> `windows/asio/asio_sdk.h` declares the interface's types and calls from
> the public ABI every ASIO driver conforms to. Nothing from the SDK is in
> this repository or needed to build it.


## Heritage

Built using the Linux ALSA driver (`sound/usb/quirks.c`,
`sound/usb/mixer_quirks.c`, `sound/usb/endpoint.c`, `sound/usb/pcm.c`) as a
protocol reference. ALSA is GPL-licensed; this project reads it for hardware
behavior and ports the algorithms (e.g. `next_packet_size`,
`snd_usb_handle_sync_urb`) into independent C code that targets the Windows
USBD/KMDF stack instead of Linux usbcore. The kernel driver itself is derived
from libusbK (dual BSD/GPLv3 — used here under **GPLv3**) with libusbK's
`% 8 == 0` iso constraint removed to match Creative's captured URB recipe.
