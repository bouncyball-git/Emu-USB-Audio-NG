# E-mu USB control surface — complete map

What can actually be controlled on an E-mu USB interface over the wire, and
what cannot. Compiled 2026-08-17 by cross-referencing three sources:

1. Our own descriptor dumps — `docs/Dump - E-mu *.txt`.
2. `Wouter1/EMU-driver` — the macOS port of Creative's driver, cloned to
   `../EMU-driver`. Its `src/EMUUSBAudio/EMUUSBDeviceDefines.h` names every
   extension unit and selector.
3. An Avisoft app-note on the 0404's installation, which happens to
   contain a screenshot of the original Creative control panel (both
   third-party, no longer kept in the repository). Every widget in it maps
   onto a selector below, which is what makes the mapping trustworthy.
4. `../EMU-driver/ControlPanel/` — the real Creative control-panel app. Its
   skins are XML and its Objective-C class names survive in the binary, so
   the per-model control sets and every tooltip are readable.

Verification status is marked per row, and the distinction matters here:
most of this is **named** from the reference driver and **confirmed present**
in our own descriptor dumps, not measured. Where something was actually
exercised on hardware it says so.

Two controls have been driven end to end, with opposite results — the
**Feature Unit** (playback volume/mute) is declared on two devices and does
nothing at all, while the **soft limiter** is real and verified. That is the
whole reason the untested rows stay marked untested: on this hardware,
"declared in the descriptor" and "accepts the write" are both worthless as
evidence. Only an observable side-effect counts, tested **both ways**.

---

## TO IMPLEMENT in emusbk — verified wire commands

Everything below was captured from the **native Creative driver** with
USBPcap on 2026-08-17 (`capture-hpsource.pcap`,
`capture-0404-ctl2.pcap`) by toggling each control in the vendor
panel and reading the resulting transfer. These are not guesses.

All are `bmRequestType = 0x21` (OUT | class | interface), `bRequest = 0x01`
(SET_CUR), `wValue = (selector << 8) | 0`, `wIndex = (entity << 8) | 0`.

| # | Control | Device | Entity / sel | Len | Values |
|---|---|---|---|---|---|
| 1 | **Headphone Source** ✅ *IMPLEMENTED* | 0204 | 14 / `0x04` | **2** | `01 01` = Main Out 1/2, `01 02` = Aux 3/4 |
| 2 | **Sync Source** ✅ *IMPLEMENTED* | 0404 | 13 / `0x02` | 1 | `00` = Internal, `01` = External |
| 3 | **S/PDIF Output Format** ✅ *IMPLEMENTED* | 0404 | 14 / `0x05` | 1 | `01` = S/PDIF, `03` = AES PRO |
| 4 | Soft limiter *(done)* | 0404 | 15 / `0x03` | 1 | `00` = off, `01` = on |
| 5 | Sample rate *(done)* | all | 12 / `0x03` | 1 | rate id `0..5` |

Reads the vendor panel polls, roughly 2×/second, worth mirroring for status:

| Read | Entity / sel | Len | Meaning |
|---|---|---|---|
| `GET_CUR` | 14 / `0x01` | 1 | — (reads `00` on the 0404) |
| `GET_CUR` | 14 / `0x02` | **4** | detected digital input rate |
| `GET_CUR` | 14 / `0x03` | 1 | PLL lock (`01` = locked) |
| `GET_MEM` (`0x85`) | 14 / `0x00` | 4 | status blob |

**Priority 1 is the 0204 Headphone Source**, and it is fully proven. With the
vendor driver set to `Aux 3/4`, a tone on ASIO channels 3-4 is **audible in
the headphones** while channels 1-2 go to the line outs — and with `Main Out
1/2` selected the headphones carry 1-2 instead. The vendor driver even names
the channels: `out 1 Analog Out-L`, `out 2 Analog Out-R`, **`out 3 Aux
Out-L`**, **`out 4 Aux Out-R`**.

So the 0204 has a real second stereo pair. We twice concluded those channels
were dead hardware; both times the routing switch was simply unset. Expose it
as a per-device combo (Main Out 1/2 / Aux 3/4).

### Gating: we deliberately differ from the vendor here

The register itself is **not** a selector over USB channels — it switches an
internal mixer bus, and that bus exists whatever the host streams. Mixer Unit
5 on the 0204 is a **4-channel** unit fed by *both* the USB-streaming
terminal and the line-input terminal. The vendor panel reflects that
literally: it offers `Aux 3/4` even at **192 kHz**, where the 0204 has no
4-channel alt at all (alts 11-16 stop at 96 kHz), and selecting it there does
**not** coerce the rate down.

**Our panel gates it on channel mode anyway** — enabled only in 4-channel
mode, snapping back to `Main Out 1/2` and greying out when you switch to
2-channel, with the OK path forcing the stored value to match.

The reasoning: with two channels streaming, nothing feeds the Aux bus, so
selecting it is guaranteed silence — and that exact state is what made us
twice conclude these channels were dead hardware. Offering a choice whose
only possible outcome is silence is not a feature. The vendor is being
faithful to the register; we are being useful to the user. Divergence noted
in the code so it does not read as an oversight.

Still open, one test: at 192 kHz with `Aux 3/4` selected on the *vendor*
driver, do the headphones carry silence or the **line inputs**? If the
inputs, the 0204 has a hardware direct-monitoring path we did not know about
— no `0xE305` direct-monitor unit exists on this device, so that would be
the only route to one.

Two rules this exercise established, both of which cost us real time:

- **`wLength` is part of the address.** Ask for the wrong length and the
  device STALLs exactly as if the control did not exist. That is why we
  recorded the 0204's headphone control as "not supported" — we read it with
  1 byte; it needs 2. Sweep 1/2/4 before concluding anything is absent.
- **Do not trust the reference driver's enum ordering.** Its
  `eDigitalFormat {notdefined, spdif, aes}` implies AES = `2`; the wire says
  **`3`**. The header gives you names, not values.

---

## Extension units are keyed by `wExtensionCode`, not entity ID

The reference driver never hardcodes entity IDs. It calls
`FindExtensionUnitID(interfaceNum, extCode)`, which scans the audio-control
descriptors for an extension unit whose `wExtensionCode` matches. Entity IDs
differ per device; the codes do not.

| `wExtensionCode` | Function | 0204 | 0404 | Tracker Pre |
|---|---|---|---|---|
| `0xE301` | Clock rate | EU 12 | EU 12 | EU 12 |
| `0xE302` | Clock source | EU 13 | EU 13 | — |
| `0xE303` | Digital I/O status | EU 14 | EU 14 | — |
| `0xE304` | Device options | — | EU 15 | — |
| `0xE305` | Direct monitoring | — | — | — |
| `0xE306` | Metering | — | — | — |

The 0202 (dumped 2026-10-31) has `0xE301` only, as EU 12, like the Tracker
Pre.

### Selectors

Data lengths from the reference driver: `kStdDataLen = 1`,
`kDigIOSampleRateLen = 4`, `kDirectMonitorLen = 20`.

| Unit | Sel | Name | Len | Status |
|---|---|---|---|---|
| `0xE301` | `0x02` | Supported-rate bitmask | 1 | **Verified** — our 0404 dump reads `0x3F` = six rates |
| `0xE301` | `0x03` | Current rate ID `0..5` | 1 | **Verified on hardware** — this is the selector the whole project runs on |
| `0xE302` | `0x01` | Mirrors the sync source | 1 | **Measured.** Writing `sel 0x02` moves BOTH: `01 -> 00` together when the clock returned to Internal. The vendor driver reads it and never writes it, so treat `sel 0x02` as the setter |
| `0xE302` | `0x02` | Sync source: `0` = Internal, `1` = External | 1 | **VERIFIED** — captured from the native driver |
| `0xE303` | `0x02` | Detected digital input rate — **needs `wLength=4`** | 4 | **VERIFIED against a live source.** Reports the same rate as `sel 0x01` — 48000 and 44100 read back identically on both while an RME drove the input. The vendor polls this one and never writes it |
| `0xE303` | `0x03` | Sync lock, byte[0] | 1 | **Verified on hardware** |
| `0xE303` | `0x04` | 0404: digital SRC. **0204: HEADPHONE SOURCE, `wLength=2`** — `{01,01}` = Main Out 1/2, `{01,02}` = Aux 3/4 | 1 / 2 | **VERIFIED on the 0204** — captured |
| `0xE303` | `0x05` | Digital output format: `01` = S/PDIF, `03` = AES PRO | 1 | **VERIFIED** — captured (note: NOT `2` for AES) |
| `0xE304` | `0x01` | Unknown — reads a constant `01` | 1 | **Read-only, and it lies about it.** Accepts a `SET_CUR` of `00`, `02` or `FF` and DISCARDS all three; the vendor driver polls it and never writes it. Best guess: a capability flag the panel reads to decide whether the analog options apply — unconfirmable, since `0xE304` exists only on the 0404 and this project owns one |
| `0xE304` | `0x02` | Analog pad | 1 | **Write STALLS (err 31)** on the 0404 — read-only / not settable over USB |
| `0xE304` | `0x03` | Analog soft limiter, `0`=off `1`=on, **global (both channels)** | 1 | **VERIFIED ON HARDWARE** — drives the front-panel `SL` LEDs |
| `0xE305` | `0x02` / `0x03` | Direct monitor stereo / control | 1 / 20 | **Unit absent on all our devices** |

The control transfer is composed exactly as we already do it:

```
bmRequestType = class | interface       (IN for GET_CUR, OUT for SET_CUR)
wValue        = (controlSelector << 8) | channelNumber
wIndex        = (unitID << 8) | interfaceNum
```

The reference driver always uses `channelNumber = 0`. Our earlier probe swept
`CN = 0..4` and saw the same value on every channel, consistent with that.

**Two caveats on our existing notes, one of them now closed.** First, our
note recorded `EU 14 sel 0x01` as the detected S/PDIF rate in Hz, whereas the
reference driver reads `sel 0x02` with a 4-byte length. **Both exist and both
report the rate** — see "Two rate registers, not one" below. Second,
our earlier sweep of `0xE302`/`0xE304` concluded "no observable function" —
but that sweep only issued `GET_CUR`, and these are write registers. A write
register reads back a dull constant whether or not it does anything. Any
re-test must `SET_CUR` and look for an audible or visible effect.

---

## The vendor driver's whole command set, captured on the wire

Creative's `emusba10` (driver 6.0.1.1, package 1.04.05) was installed on a
machine with all three devices attached, and every control in its panel was
exercised under a USBPcap capture — the whole rate list, the S/PDIF output
format, the soft limiter, each device selected in turn, and every physical
button pressed twice. 2026-09-02.

**Every `SET_CUR` it issues. All of them:**

| Panel control | Command | Values seen |
|---|---|---|
| Sample Rate | `SET_CUR` EU 12 sel `0x03`, 1 byte | `00 01 02 03 04 05` = 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz |
| S/PDIF Output Format | `SET_CUR` EU 14 sel `0x05`, 1 byte | `03` = AES/EBU, `01` = S/PDIF |
| Soft Limit | `SET_CUR` EU 15 sel `0x03`, 1 byte | `01` on, `00` off |
| Sync Source | `SET_CUR` EU 13 sel `0x02`, 1 byte | `00` Internal, `01` External |

No unknown selector appeared, and no longer payload. Every one was already
implemented here, so **the capture confirms our map rather than extending
it** — including the two that are easiest to get wrong: AES is `03` and not
`02`, and the rate selector is `0x03` and not `0x01`.

> **SCOPE, and it matters before quoting "all of them".** The scan matched
> `bRequest` `0x01` / `0x81` — `SET_CUR` and `GET_CUR` — and nothing else, so
> it is silent about `GET_MEM` (`0x85`), which the 2026-08-17 capture above
> DID see as a 4-byte read of entity 14 selector `0x00`. Read the tables here
> as complete for the `*_CUR` traffic the control surface is actually built
> from, not for every byte on the wire.

**Every `GET_CUR` it issues,** with the lengths it uses — and the length is
part of the address, so these are not incidental:

| Register | Len | Reads in one session |
|---|---|---|
| EU 12 sel `0x01` | 1 | 8 |
| EU 12 sel `0x03` | 1 | 150 |
| EU 13 sel `0x02` | 1 | 4 |
| EU 14 sel `0x01` | 1 | 8 |
| **EU 14 sel `0x02`** | **4** | 8 |
| EU 14 sel `0x03` | 1 | 14 |
| EU 14 sel `0x04` | 2 | 4 |
| EU 14 sel `0x05` | 1 | 2 |
| EU 15 sel `0x01` | 1 | 3 |
| EU 15 sel `0x03` | 1 | 2 |

The rate register is polled ~150 times against a handful for everything
else: the panel watches the clock continuously and reads the rest once, when
it opens or when the selected device changes.

### The physical buttons are invisible to USB — IN BOTH DIRECTIONS

No button on any of the three devices produces a control transfer, and no
button moves a register the host can read. Two measurements, and each is
worthless without the other:

- **Nothing is written.** Every button on all three devices, pressed twice,
  under the capture above: S/PDIF source, Direct Monitor, Mono, 48V. Zero
  `SET_CUR`s. That is a MEANINGFUL negative rather than a null result,
  because the same capture file holds 12 of them from the panel controls —
  the instrument demonstrably sees writes when they occur.
- **Nothing is readable.** With our own driver bound, all thirteen 0404
  selectors were polled every 0.4 s for 180 s while every button was worked.
  Zero changes. A latch that self-clears in under 400 ms would be missed, but
  a state a button HOLDS — 48V on versus off — could not be.

So the front and top panels are firmware-only. A driver cannot read the
S/PDIF input selection, cannot set it, and cannot show phantom-power state.
**That closes the coax-versus-optical question**: there is no command for it
in Creative's driver or in ours, and the selection is the top-panel button
alone. It is not stored either: a 0404 powers up on **optical** every time,
whatever was selected before (0404 (2), 2026-10-19). On a working box the
button is a real input switch, measured the same day: with 48 kHz on the
coax cable only, four presses read 48000 / 0 / 48000 / 0 Hz, each within
one 250 ms poll. The outputs need no switch: coax and optical always both
transmit. So a box whose button
does nothing — 0404 (1), whose Coax/Optical LED does not move on a press —
is a hardware fault between the button and the firmware, not a stuck
setting; there is nothing for a reset or a reflash to clear.

It is also consistent with the interrupt endpoint. EP `0x83` is documented as
carrying status events and measurably never fires, so there is no path by
which a button could reach the host even in principle.

### An accepted `SET_CUR` is not proof either

A `GET_CUR` round-trip proving nothing is already a rule here. The write
direction has the identical trap, and `0xE304` shows all three outcomes in
one unit, on one device, minutes apart:

| Selector | `SET_CUR` | Readback | Meaning |
|---|---|---|---|
| `0x01` | **accepted** for `00`, `02`, `FF` | always `01` | accept-and-**DISCARD** |
| `0x02` | **STALLS, err 31** | — | not writable |
| `0x03` | accepted | tracks what was written | genuinely settable |

A stall is honest. An accepted write is not — `sel 0x01` swallows whatever
you send and goes on reporting `01`. Only the third row is a control.

The soft limiter is what makes that readable as a result: the selector that
SHOULD have moved did move, on the same unit, through the same code path,
seconds apart. Without a positive control in the same run, "it did not
change" is indistinguishable from a broken test.

### Two rate registers, not one — `0xE303` sel `0x01` AND sel `0x02`

Measured with an RME Babyface Pro driving the 0404's optical input, the 0404
left on its own Internal clock throughout (detection does not need External,
and staying Internal keeps well away from the state that kills its
transmitter). The RME was moved 48 kHz -> 44.1 kHz and both were read:

| | 48 kHz | 44.1 kHz |
|---|---|---|
| `sel 0x01` | `80 BB 00 00` = 48000 | `44 AC 00 00` = 44100 |
| `sel 0x02` | `80 BB 00 00` = 48000 | `44 AC 00 00` = 44100 |

So they MIRROR each other, our use of `sel 0x01` is right, and the vendor's
choice of `sel 0x02` is equally right. Nothing to change.

> **READING THAT TABLE TAKES CARE, and the trap nearly swallowed the
> result.** Both of our tools read 4 bytes for EVERY selector and REUSE the
> buffer between reads, so a 1-byte control shows its own byte 0 followed by
> three bytes of the PREVIOUS value. `sel 0x03` gives it away: the lock bit
> reads `01 BB 00 00` at 48 kHz and `01 AC 00 00` at 44.1 — the tail is last
> read's rate, not data. And because `sel 0x02` is read immediately AFTER
> `sel 0x01`, a stale tail there would imitate a real rate perfectly.
>
> Two things break the tie, and neither is the obvious one:
>
> - For `sel 0x01`, the read before it is `EU 13 sel 0x02`, which reads
>   `00 00 00 00`. A 1-byte `sel 0x01` would therefore have shown
>   `80 00 00 00` — 128 Hz. It showed `80 BB 00 00`, so the upper bytes came
>   from the device. It is genuinely a 4-byte register.
> - For `sel 0x02`, only BYTE 0 is trustworthy, and byte 0 moved `80` -> `44`
>   with the rate. A 1-byte status register has no reason to equal the rate's
>   low byte at two different rates.
>
> What this still cannot prove is `sel 0x02`'s LENGTH from readback alone;
> that rests on the vendor requesting 4 bytes and not being stalled, which
> means the 4-byte address exists. Any future probe of this pair should ZERO
> its buffer before each read — then the tail is evidence instead of noise.

---

## The original control panel, decoded

| Widget | Backing control |
|---|---|
| Sample Rate | `0xE301` sel `0x03` |
| Sync Source (Internal / External) | `0xE302` sel `0x02` |
| Lock LED | `0xE303` sel `0x03` byte[0] |
| Digital Input Status | `0xE303` sel `0x02` |
| S/PDIF Output Format | `0xE303` sel `0x05` |
| Soft Limit | `0xE304` sel `0x03` |
| USB Speed, ToolTips, Skin | host-side only |

Nothing in that panel lacks a backing selector, and no selector we found is
missing from the panel. That is the strongest evidence the map is complete.

---

## How the original panel was built

`../EMU-driver/ControlPanel/` ships the real Creative app —
`E-MU USB Audio Control Panel.app`, v1.50.07, a fat i386/x86_64 Mach-O with
no source. Two things in it are still readable.

**Skins are data, not code.** `ControlPanel/Skins/{Default,Classic,BlueSilver,
ProteusX}/` each hold a `skin.xml` (background, widget PNGs, font family,
label vs widget colour) and a `strings.xml`. All four `strings.xml` are
byte-identical — the skin changes appearance only. `strings.xml` is the full
UI string table: window titles per model, menus, control labels, tray menu,
and every tooltip.

**The UI is capability-gated by hardware family.** Objective-C class names
survive in the binary, and there is one `…Mode` class per family, each
showing only the controls that model has:

| Mode class | Controls it drives |
|---|---|
| `NoDeviceMode` | nothing — the "no hardware" state |
| `MicroPodMode` | sample rate only |
| `MicroPodPlusMode` | sample rate + **headphone source** |
| `MicroPreMode` / `MicroPrePlusMode` | minimal (2 methods each) |
| `HulaPodMode` | sample rate, sync source, digital input status, S/PDIF output format, lock light, **soft limit**, `extSyncAtMost96kHz` |
| `HulaPodPlusMode` | as above + **headphone source** |
| `ZebraTailMode` | sample rate, sync source, lock, **input mode**, **output mode**, input status |
| `ZulaPodMode` | sync source, **optical mode**, headphone source |

`HulaPodMode` matches our decoded 0404 screenshot control-for-control, and
its `extSyncAtMost96kHz` flag independently corroborates our own
finding that the 0404's S/PDIF tops out at 96 kHz — external sync is capped
there too.

The panel supports **eight** models, four more than we handle: 0202, 0204,
0404, **0406**, **0808**, **1214**, Tracker Pre, **Tracker Pre+**. The
`ZebraTail`/`ZulaPod` Analog / S/PDIF / ADAT input-and-output-mode switching
belongs to those larger interfaces, not ours.

Underneath, the app calls a `HulaDevice` layer (`setSoftLimit(bool)`,
`setSyncSource(eClockSourceType)`, `setHeadphoneSource(int, eHeadphoneSource)`,
`syncLockState()`, `get/setClockRateSetting`, `get/setClockSourceSetting`,
plus `HulaDeviceConverters::convertToUSBValue`), and posts
`HulaDeviceSyncLockStatusChangedNotification` on lock changes. Tooltips worth
keeping, because they define semantics we had guessed at:

- **SRC** — *"Indicates that the S/PDIF input is not locked to the sample rate
  and is being sample rate converted."* So `0xE303` sel `0x04` is a **status
  indicator**, not a control.
- **Soft Limit** — *"Turns the analog soft limiters on or off (both
  channels)."* A real control, and analog.
- **Sync Source** — *"Selects internal or external clock source."*
- **Headphone Source** — *"Selects the output channels for headphone
  monitoring."*

### The 0404 front panel decides a lot of this

Photographed 2026-08-17. The 0404's top panel carries, in hardware:
**Direct Monitor** (Main / S/PDIF / Off + **Mono On**), **48V**, **S/PDIF
Coaxial / Optical**, Main Output level, Headphone level, and per-input gain
with a meter row of `-18 / -12 / -6 / -3 / Clip / **SL**`.

Direct Monitor being physical matches the descriptors exactly: `0xE305`
(direct monitoring) is **absent from all three devices**, and the reference
driver's direct-monitor code is `#if 0`'d out with *"currently no support for
direct monitoring"*. Those buttons route analog inside the box; USB never
sees them. Same for 48V and the coax/optical selector. So the front panel is
not a duplicate of the software panel — it owns controls the software one
never had.

**Analog pad is not settable over USB.** `SET_CUR(EU 15, sel 0x02)` **stalls
with err 31** on the 0404 — the device refuses the write, whatever value.
It reads back `01` and stays there. There is no pad button on the front panel
either, so this selector describes a fixed hardware state, not a control.

### Soft limiter — VERIFIED WORKING

`SET_CUR(EU 15, sel 0x03)`, 1 byte, `0` = off / `1` = on, addressed to
channel 0 (master). **This is a real control** — the only one this whole
research pass turned up.

Verified on hardware 2026-08-17 with a condenser mic on the 0404's XLR input
and 48V engaged, driving the preamp to clipping:

| Limiter | Same input level | Front-panel `SL` |
|---|---|---|
| `01` on | loud clap | **lights** |
| `00` off | loud clap | **stays dark** |
| `01` on, mic moved to input **B** | loud clap | **lights** |

So it is a single **global** switch covering both channels, matching the
reference driver's tooltip — *"Turns the analog soft limiters on or off
(both channels)"* — and there is nothing per-channel to address. Reads `00`
at power-on.

Note what made this conclusive where the Feature Unit fooled us: the control
has an **observable that is independent of the register** (an LED driven by
analog hardware), and it was tested **both ways at the same input level**.
`SL` lighting with the limiter on proves nothing by itself; `SL` going dark
with it off is the half that carries the result.

The limiter is analog and sits on the preamps, so there is **no
software-only way to exercise it** — host audio cannot reach the physical
Line/Mic jacks, and the S/PDIF loopback rig is downstream of the analog input
stage entirely. Any retest needs a real source at the jacks.

**Panel implication:** a "Soft Limit" checkbox for the 0404, one `SET_CUR`,
mirroring the original Creative panel. Unlike the Feature Unit, this one is
proven before any code exists.

### OPEN: the 0204 headphone source

`MicroPodPlusMode` carries `uiHeadphoneSourceChanged` / `updateHeadphoneSource`
and the binary has a `positionMicroPodPlusHPSource` layout routine, so that
model's panel really did have a Headphone Source dropdown. By elimination
across the eight models — Micro* for the small line, `Plus` for the higher
model of each pair — `MicroPodPlus` should be the **0204**. That mapping was
an *inference* when written; the Windows INF has since confirmed it (PID
3F19 = `EM8740A`, a MicroPod revision — see "The vendor Windows packages on
disk" below).

It matters because the 0204 is dual-DAC: channels 1-2 feed the line outs,
3-4 an independent headphone DAC (measured previously; the descriptor's
Headphones and Speaker terminals both hang off the same 4-channel bus). "Selects the output channels for headphone
monitoring" is exactly the control that would make the 0204's 3-4 pair
useful — the thing we have wanted and could not find.

**But it contradicts the driver.** `EMUUSBUserClient::SetHeadPhoneSource`
sends selector `0x02` (`UD_MODE_SELECT_CONTROL`, 2 bytes) to
`mProcessingUnitID`, and `GetVariousUnits` assigns that only when the
descriptor walk hits `PROCESSING_UNIT = 0x07`. **Our 0204 dump declares no
processing unit at all** (its AC descriptors are: header, 2 input terminals,
mixer unit 5, extension units 12/13/14, four output terminals). On our
hardware that call returns `kIOReturnError`.

So one of these is true, and we do not know which:

1. `MicroPodPlus` is not the 0204 — the control belongs to another model.
2. The panel targeted a 0204 firmware revision that does declare a
   processing unit, and ours does not.
3. The panel reaches the control by a route other than the kext's user
   client.

Cheapest next step is (1): confirm the codename mapping, rather than probing
our hardware for a unit its descriptor says isn't there.

---

## Per-device capability flags

From the reference driver's `Info.plist` (`IOKitPersonalities`), keyed by PID:

| Device | PID | `bHasSPDIFClock` |
|---|---|---|
| 0202 | `0x3F02` | absent (= no) |
| 0404 | `0x3F04` | **1** |
| Tracker Pre | `0x3F0A` | absent (= no) |
| 0204 | `0x3F19` | **0** |

Only the 0404 can slave to an external S/PDIF clock. The driver hides the
"External SPDIF" entry in its clock-source list unless this flag is set —
with the comment *"bad things happen if we don't"*.

---

## Feature units — declared, and VESTIGIAL. Do not build on them.

| Device | Feature unit | Declares |
|---|---|---|
| 0404 | FU 4, source T1 (USB streaming) | master Mute + Volume on 4 channels |
| Tracker Pre | FU 4, source T1 (USB streaming) | master Mute + Volume on 2 channels |
| 0204 | **none** | — |

On paper this is a gain stage on the host-playback path, ahead of the DAC.
The 0404's back-trace puts it exactly where a playback volume belongs:

```
T8 Speaker / T7 Headphones / T9 S/PDIF
   <- EU15 <- EU13 <- EU12 <- MU5 <- { FU4 <- T1 [USB streaming],
                                       T2 [Line connector],
                                       EU14 <- T3 [S/PDIF in] }
```

The device answers every request: standard UAC1 `MUTE_CONTROL` (0x01, 1 byte,
channel 0) and `VOLUME_CONTROL` (0x02, 2 bytes signed, 1/256 dB, channels
1..n), reporting a **−100..0 dB** range at **0.5 dB** resolution, and
`GET_CUR` faithfully reads back whatever was written.

**None of it does anything.** Tested 2026-08-17 by ear on both devices: a
440 Hz tone at unity, then the same tone with the unit at −100 dB *and* mute
ON. Both bursts were equally loud, on the 0404 and on the Tracker Pre. Volume
and mute are stored and ignored.

This was briefly implemented as a panel control and reverted. The trap that
made it look like it worked: an early single listen at `--amp 0.2` sounded
quiet, which was read as the attenuation taking effect when in fact the tone
was simply quiet and nothing had changed. **One ambiguous listen is not a
result** — the A/B against an unattenuated reference is what settled it, and
it should have been the first test, not the fourth.

Two detection traps are worth keeping even though the control is dead:

- **Never probe for the channel count — read the descriptor.** The Tracker
  Pre declares two volume channels but answers `GET_CUR` on channels 3 and 4
  as well, so "walk channels until one stalls" reports four.
- **E-mu declares `bInterfaceClass = 0xFF` (vendor-specific), not `0x01`
  (audio)** — which is exactly why these devices need a custom driver and why
  `usbaudio.sys` ignores them. The *subclass* still follows the UAC1
  convention (`0x01` control, `0x02` streaming, `0x03` MIDI) and the
  descriptors inside are ordinary UAC1. A descriptor walk keyed off the class
  finds nothing on every E-mu device.

---

## Confirmed absent — stop looking for these

**Device reset.** `IOUSBDevice1::ResetDevice()` in the reference driver is
`return kIOReturnSuccess; //Replacement: none...` — a stub left behind when
Apple deprecated `IOUSBDevice`. Even before that it was a USB *port* reset,
not a wire command, and it was only ever called defensively (string-descriptor
retry, wake-from-sleep). Combined with ALSA issuing nothing similar and no
reset-shaped selector in any descriptor: **there is no device-reset control
transfer.** Re-enumeration is the only reset.

**0204 headphone source.** The reference driver's `SetHeadPhoneSource` does
*not* touch an extension unit — it sends selector `0x02`
(`UD_MODE_SELECT_CONTROL`, 2 bytes) to `mProcessingUnitID`, a UAC1 **Processing
Unit**. None of our three devices declare a processing unit (`bDescriptorSubtype
= 0x07`), so `mProcessingUnitID` is `0` and that path returns an error. There
is no headphone-source control on this hardware.

**Programmable mixing.** Every device has a Mixer Unit — 0204 MU 5, 0404 MU 5
and MU 11, Tracker Pre MU 5 — and in every case `bmControls` is **entirely
zero**. UAC1 uses that bitmap to mark programmable crosspoints, so all these
mixers are fixed-function. Nothing to set.

**Phantom power, analog pad, meters, mixer values via the vendor API.** The
reference driver's user client declares `kGetPhantomPower` / `kSetAnalogPad` /
`kGetMeterData` / `kSetMixerValue` and friends, but every implementation is a
commented-out block referencing `m_pDiceInterfaceDevice`, `pDice1394Device`,
and `ioMixerPhantomPower`. That is E-mu's **FireWire DICE** product line. The
`EMU_*_DATA` structs are a shared Creative "HULA" API surface across FireWire
and USB; on USB almost all of it was never implemented. Do not chase it.

**Metering and direct monitoring units** (`0xE306`, `0xE305`) are absent from
all three descriptor dumps.

---

## Firmware version and build date — vendor read `0xC3` / `0x01`

Decoded 2026-09-20 by capturing the native E-mu panel with USBPcap and
matching the bytes against the About box it was filling. This is the one
piece of device information the project could not previously obtain:
`bcdDevice` is `0x0100` on every model (a family constant), and
`GET_MEM` / `GET_STAT` stall at every shape swept — 448 of them on the
0404.

It is invisible to a standard walk because the recipient is **OTHER**,
not device and not interface:

```
bmRequestType 0xC3      IN | vendor | other
bRequest      0x01
wValue        0x0000
wIndex        0x0000
wLength       32
```

| bytes | meaning |
|---|---|
| `[4..5]` | build date, LE u16, DOS-packed with a **2000** epoch: `day = v & 0x1F`, `month = (v>>5) & 0x0F`, `year = 2000 + ((v>>9) & 0x7F)` |
| `[6..7]` | firmware version, LE u16: major = high byte, minor = low byte. `0x0804` -> **8.04** |
| `[8]` | `0x01` on all three boxes |
| `[9..11]` | **not constant** - see below |
| rest | `00` on the 8.04 boxes; `FF` at `[12..27]` on the 0204 |

The epoch is measured against two independent dates, not fitted to one
sample: `0x0F73` -> 19.11.2007 and `0x1571` -> 17.11.2010.

**Measured on all three boxes, through our own driver:**

| box | version | build | `[8..11]` | `[12..27]` |
|---|---|---|---|---|
| 0404 | 8.04 | 19.11.07 | `01 00 00 00` | all `00` |
| Tracker Pre | 8.04 | 19.11.07 | `01 00 00 00` | all `00` |
| **0204** | **0.00** | **17.11.10** | `01 00 BB 62` | all `FF` |

So they are **not** all on the same firmware. The 0404 and the Tracker
Pre are byte-identical, and 8.04 is the version the last Creative
package (`EMUU_PCAppDrvFw_L6_1_30_07.exe`) shipped - the newest ever
released for those two. The 0204 reports a null version with a build
date three years newer.

**The 0204's `0.00` is the device's own answer**, not a misread: the
bytes really are `00 00`. Show it honestly rather than inventing a
number.

`[9..11]` are undecoded **and not stable**. The native-driver capture
showed `8A BB 40` there; our own reads showed `8A BB 62` once and
`00 BB 62` on every read after. Do not treat them as identity bytes.

Do **not** read the 0204's `FF` tail as evidence about its erased serial
string either: the Tracker Pre's serial is equally erased while its tail
is all zeros, so the tail tracks the 2010 firmware generation, not
serial health.

A second vendor read appears alongside it in the capture, polled a few
times per panel session and answering a single `0x01`:
`bmRequestType 0xC3, bRequest 0x2A, wValue 0, wIndex 0, wLength 1`.
Purpose unknown; possibly a "device ready" probe.

**Where it lives in the tree:** the request, the decode and this table
are `engine/emusbk_fwinfo.h`; `EmuBoxReadFirmware` in
`engine/emusbk_boxctl.c` performs it; `engine/emusbk_descfmt.c` prints
it in the descriptor probe; the ASIO panel's **About** tab shows it
under `Module:`, beside a `Device:` line naming the box, and the Linux
devices page shows the same value. Both are read ONCE when the panel
opens and never polled - firmware cannot change while the box is
plugged in. Everything here is device-to-host, so it is safe beside a
running stream.

**The native panel never reads the serial and never shows one.** It
fetches string index 2 (product) with `wLength=254` - one shot, never a
two-stage read - and never asks for index 3. The 32-byte block above
carries no serial either. The string `Serial Number:` exists in
`EmuUsbAudioCP.exe` but no page displays it. So the native panel is
**not** an independent check on the erased serials, in either direction.

---

## Status endpoint

The reference driver installs a read on the UAC1 status interrupt endpoint and
parses the high byte of a 16-bit buffer as the originating unit ID, dispatching
on `mDigitalIOXU` / `mClockSrcXU`. The interesting half — pushing the change
into the control layer — is `#if 0`'d out, and a `mStatusCheckTimer` polls
every `kStatusCheckInterval = 20` ms as the real mechanism. This matches our
own measurement that EP `0x83` never fires: the reference driver does not rely
on it either.

---

## The vendor Windows packages on disk (read 2026-09-23)

Two complete Creative driver packages and the firmware updater were read.
None of it is in the repository.

| package | driver `emusba10.sys` | INF | binds |
|---|---|---|---|
| the 1.30.07 download, `Audio\Drivers\driver\` | 1.02.00.0006, build 560, 2007-11-26 | 1.2.0.06, 2007-10-01 | 3F02, 3F04, 3F0A |
| the 2010 install CD, `Audio\Drivers\driver\` | 1.02.00.0029, build 790, 2010-11-12, marked *Beta* | 1.2.0.29, 2010-11-12 | + **3F19** |
| the 1.30.07 download, `Audio\UFU\` | — | — | firmware updater, see below |

`EMUU_PCAppDrvFw_L6_1_30_07.exe` (73 MB) is E-MU's combined app + driver +
firmware 1.30.07 download.

### Codenames — item 7 below is CLOSED

The INF names every model, and the 2010 one adds the 0204:

| PID | INF comment | model |
|---|---|---|
| 3F02 | `EM8740 (MicroPod)` | 0202 |
| 3F04 | `EM8761 (HulaPod)` | 0404 |
| 3F0A | `EM8730 (MicroPre)` | Tracker Pre |
| 3F19 | `EM8740A` | **0204 — a MicroPod revision** |

So `MicroPodPlus` in the macOS panel is the 0204, exactly as inferred in
"OPEN: the 0204 headphone source" above. The `emasio.dat` channel names
confirm it from the other side: the 3F19 entry is `L-Mic/Line Input 1`,
`R-Line Input 2`, `Analog Out-L/R`, `Aux  Out-L/R` — the dual-DAC layout.

### The vendor's device-latency table — the reference `getLatencies` lacked

`emusba10.dat` is a per-PID table the kernel driver reads through its
`CFGFILE` registry value, in units of 100 ns, one row per rate, two rows
per model. In ms:

| rate | 0202 row 0 | 0202 row 1 | 0404 row 0 | 0404 row 1 |
|---|---|---|---|---|
| 44100 | 1.7047 | 4.7273 | 1.8864 | 4.9091 |
| 48000 | 1.6459 | 4.6667 | 1.8125 | 4.8334 |
| 88200 | 1.3182 | 4.3182 | 1.4545 | 4.4545 |
| 96000 | 1.2813 | 4.2813 | 1.4167 | 4.4167 |
| 176400 | 1.1420 | 4.1420 | 1.2102 | 4.2102 |
| 192000 | 1.1355 | 4.1355 | 1.1928 | 4.1928 |

Row 1 is row 0 + **3.000 ms** at 88.2 kHz and above, and + 3.000 ms +
one sample at 44.1/48 kHz (22.6 µs, 20.8 µs). There is no entry for the
Tracker Pre or the 0204 in either package.

How the driver uses it, from `emusba10.sys`: the lookup is
`Latency(device, index, rate)`; it first tries the key
`USB\VID_%04X&PID_%04X.%03X.Audio.Latency.%d` with `%03X` =
**`bcdDevice`** (a firmware-keyed override — moot here, since `bcdDevice`
is `0x0100` on every model, see the firmware section above) and falls back
to `USB\VID_%04X&PID_%04X.Audio.Latency.%d`. One caller fills a six-rate
table for a KS pin, another asks for the current rate. The row index is a
per-pin field; the +3 ms is consistent with row 1 being **capture** and
row 0 **render**, but what sets that field was not traced — treat the
assignment as unconfirmed. The same file also has a `FIXUP.%03X` key, a
per-firmware fixup hook, unused in both `.dat` files.

**Decoded (2026-09-26): every entry is whole milliseconds plus a fixed
sample count.** In samples at the entry's own rate:

| | normal (44.1/48) | double (88.2/96) | quad (176.4/192) |
|---|---|---|---|
| 0404 row 0 | 1 ms + 39 | 1 ms + 40 | 1 ms + 37 |
| 0404 row 1 | 4 ms + 40 | 4 ms + 40 | 4 ms + 37 |
| 0202 row 0 | 1 ms + 31 | 1 ms + 27–28 | 1 ms + 25–26 |
| 0202 row 1 | 4 ms + 32 | 4 ms + 27–28 | 4 ms + 25–26 |

The 44.1-family entries read 0.09 samples high because the author took
44.1 kHz as 44 kHz (39 / 44000 = 0.8864 ms, the table's figure).

Against our own loopback on the 0404 ([findings.md](findings.md),
*Latency*):

- **The sample terms are the converters, and they agree with ours.**
  Row 0 + row 1 = 79 / 80 / 74 samples round trip; the analog-minus-S/PDIF
  loopback measured 75–81 at normal speed and 79 at double, and the
  datasheets plus the analog stages give ~72 at quad. Two independent
  sources, one answer.
- **The vendor split them EQUALLY** (~40 a side), not by the datasheets
  (ADC AK5385A 43/fs, DAC AK4396 28/fs). A reporting choice, not a
  measurement; ours follows the datasheets.
- **The whole milliseconds (1 ms, 4 ms) are the vendor driver's own
  buffering**, not the box's, and do not carry over to our driver. Which
  row is capture is still untraced.
- **No 44.1-family step.** The vendor gives 44.1 and 48 kHz the same
  sample count; our loopback finds the 44.1 family ~0.9 ms slower at every
  multiple. So that step is either something this table ignores or
  something in OUR 44.1 handling (packet pattern, FIFO preroll) - not
  established as the box's. OPEN; worth an experiment.
- **0204 candidate.** 3F19 (EM8740A) is a MicroPod revision and 3F02 is
  the original MicroPod, so the 0202's terms (62 / 55 / 51 samples round
  trip) are the likely converter delay of the 0204 - a candidate only,
  until a loopback on the 0204 confirms it. The Tracker Pre is not in the
  table.

`emasio.dat` also carries per-model `ArrayOffset=7` (buffer-size list
offset), `Sync=3`, and two `AppHacks` entries, each naming a version of
one host (`EnableResyncRequest=0`) — the vendor ASIO suppressed its resync
request for those two.

### How the vendor apps reach the driver

The INF registers three private KS categories on the device — `Audio`,
`Midi`, and a **`Control`** filter under
`KSCATEGORY_DEVICECONTROL = {50894FA4-9206-4A91-8728-CF6F268F271D}`
(with `AUDIOCONTROL = {4B8F9AFB-EE9F-4890-94EC-636414BD3768}` and
`MIDICONTROL = {83BDBE60-0C31-4634-9C95-F4DF21DEA769}`). Both the control
panel's `EmuUsbAudioCPServices.dll` and the firmware updater open that
Control filter with `SetupDi*` + `CreateFile` and talk to it with
`IOCTL_KS_PROPERTY` (`0x002F0003`) against one private property set,
`{F6D7C04D-C5C3-4181-9ED7-504ABE0CDDFF}`. Neither app speaks USB itself;
`emusba10.sys` is the only thing that turns those properties into the
wire commands captured earlier in this document. The apps carry no
decryption or compression code.

### The private property set is a USB tunnel, not a feature list

Read 2026-09-23 in Ghidra from `emu_1.3.0\...\amd64\emusba10.sys` (driver
1.02.00.0006). The set `{F6D7C04D-...}` is a declared
`KSPROPERTY_SET` at `0x20a10` — ten properties, no fast-I/O table — with its
`KSPROPERTY_ITEM` array just before it at `0x20740`. The GUID itself sits at
`0x1fe00`; the four code cross-references that appear right after it
point at `0x1fe10`, a C++ vtable, not at the GUID.

The set is declared **four times** — a memory search for the GUID's
address as a 64-bit pointer finds exactly four `KSPROPERTY_SET`s:

| set @ | items @ | count | GET / SET handlers | differences |
|---|---|---|---|---|
| `0x20a10` | `0x20740` | 10 | `FUN_00041d0c` / `FUN_00042184` | the table below |
| `0x20aa8` | `0x20ad0` | 10 | same two | identical to the first |
| `0x216e0` | `0x21350` | 10 | `FUN_0003f768` / `FUN_0003fbc8` | id 0x20 SET-only |
| `0x21fa0` | `0x21b10` | **13** | `FUN_000393b8` / `FUN_00039850` | ids 0x20, 0x21 SET-only, **plus 0x10000, 0x10001, 0x10002** |

Each is presumably attached to a different KS object (filter or pin);
which object owns which set was not traced.

CONFIRMED against the GET handler's decompiled branches (`FUN_00041d0c`,
2026-09-23). Request parameters start at offset 0x18, right after the
`KSPROPERTY` header.

| Id | GET | SET | MinProperty | MinData | what the GET branch does |
|---|---|---|---|---|---|
| 0 | yes | — | 0x18 | 0x12 (18) | copies the **device descriptor** the driver holds |
| 1 | yes | — | 0x18 | 9 | copies the **configuration descriptor**, up to `wTotalLength` if the buffer allows |
| 2 | yes | — | 0x30 | 9 | **interface descriptor** found by interface, alt, class, subclass, protocol — `USBD_ParseConfigurationDescriptorEx`'s five keys |
| 3 | yes | — | 0x20 | 7 | **endpoint descriptor** by interface, alt, endpoint index |
| 4 | yes | — | 0x20 | 4 | **string descriptor** read from the device by index + LANGID — the updater's "Serial Number" read (LANGID 0x0409) |
| 5 | yes | — | 0x20 | 9 | **class-specific interface descriptor** (type 0x24, `CS_INTERFACE`); for AudioControl / MIDIStreaming the whole block, by its total length at offset 5 |
| 6 | yes | — | 0x20 | 7 | **class-specific endpoint descriptor** (type 0x25, `CS_ENDPOINT`) |
| 7 | yes | yes | 0x30 | 0 | **raw control request**: bytes 0x18 `bmRequestType`, 0x19 `bRequest`, 0x1a `wValue`, 0x1c `wIndex`; data returned into the caller's buffer |
| 0x20 | yes | yes | 0x18 | 0 | GET queries a claim/lock state on another object (no data); SET is the updater's lock |
| 0x21 | — | yes | 0x18 | 0 | payload-less, SET only — the matching unlock |

Ids 0-3, 5 and 6 answer from descriptors the driver already holds; only 4
and 7 go to the device.

`MinProperty` 0x18 is the bare `KSPROPERTY` header, so anything above it is
request parameters. Every GET goes to one handler (`FUN_00041d0c`) and every
SET to one (`FUN_00042184`), which switch on the id internally.

**What it means.** The Control filter exposes no device features of its
own. Ids 0-6 hand back the standard USB descriptors, sized exactly as
descriptors are (18 / 9 / 7); id 7 lets user mode issue any control
request; 0x20 / 0x21 take and release exclusive access. Every
device-specific command — the `0xE30x` extension-unit controls, the
`0xC3` firmware read — is a *payload* through id 7, so the vendor apps and
the driver carry no protocol knowledge beyond what was captured on the wire
above. **There are no hidden device commands in this table.** Our driver
already has the equivalent of id 7 (`EmuTransportControl`); nothing here
needs adding to emusbk.

**The three extra properties on the fourth set** are a different kind of
thing from the tunnel:

| Id | GET | SET | MinProperty | MinData |
|---|---|---|---|---|
| 0x10000 | — | yes | 0x18 | 4 |
| 0x10001 | — | yes | 0x18 | 4 |
| 0x10002 | yes | yes | 0x18 | 4 |

CONFIRMED driver-internal from the fourth set's SET handler
(`FUN_00039850`, 2026-09-23): each branch only stores the value in the
filter's own context and returns — nothing reaches the device.

| Id | SET branch |
|---|---|
| 0x10000 | `ctx+0x74 = value` |
| 0x10001 | `ctx+0x70 = value` |
| 0x10002 | `ctx+0x78 = 1; ctx+0x7c = value` — a value plus a "was set" flag, i.e. an override of a driver default |

Knobs the vendor ASIO or service turns on Creative's own driver — of no
use to a different driver. What the three values mean would need the
readers of those context fields; not pursued, because nothing about the
device depends on it. (The suspects were the vendor ASIO's `emasio.dat`
options: `Sync`, `PreferredBufferSize`, `EnableResyncRequest`.)

The same handler confirms the SET side of the tunnel: **id 7** SET is the
raw control request in the OUT direction (length at 0x24, data from 0x28);
**0x20 / 0x21** call one method on another object with `1` / `0` —
claim and release.

Which vendor binaries use the set at all (GUID occurrences /
`IOCTL_KS_PROPERTY` immediates): `emasio.dll` x64 1 / 10, x86 1 / 9;
`emaudsv.exe` 1 / 5; `EmuUsbAudioCPServices.dll` 1 / 11; `updater.exe`
1 / 10; `emcoinst.dll` and `EmuUsbAudioCP.exe` none.

**Closed.** Every property on every declaration is accounted for: a
descriptor read, a raw control request, claim/release, or a driver-internal
setting. The vendor driver has no device command beyond what is captured on
the wire in this document.

### The firmware updater (`UFU`) — and why it cannot restore a serial

`updater.exe` (Qt 4, 2007-11-26) with
`EMU_USB_AUDIO_2007-11-19_v8.04.pkg`. Its `config.xml` targets **3F02,
3F04, 3F0A only** — the 0204 is outside it — and kills the E-MU control
panel before flashing. Firmware 8.04, built 2007-11-19, is exactly what
the 0404 and Tracker Pre report today (see the `0xC3`/`0x01` read above),
so both are already on this image. The 0204's own firmware (built
2010-11-17) is five days newer than the 2010 CD driver and exists nowhere
on this disk.

The `.pkg` is high-entropy from byte 0 (7.99 bits/byte, no header, no
VID/PID, no plaintext) and the updater has no code to open it: no DES,
TEA, Blowfish or AES constants in `updater.exe`, which `readAll`s the file
and sends it to the box **as-is** in parts (`getPart`, `blockSize`)
through `DeviceIoControl`; the box's bootloader decodes it.

**It is a 64-bit block cipher in ECB mode** (re-measured 2026-10-19).
228 336 bytes = 28 542 eight-byte blocks, of which only 24 722 are
distinct: one block occurs 287 times, including a single run of 222 at
`0x24D00`..`0x253F0` (padding — `00` or `FF` under the key). Repeats are
8-aligned and 16-byte repeats are far fewer, so the block is 8 bytes. A
repeating 8-byte XOR is ruled out (neither `00` nor `FF` as the padding
plaintext yields text). The layout splits at the padding run: `0x0`..
`~0x1E000` is dense with repeated blocks (bitstream-like),
`0x25400`..end has almost none (code-like). Which chip each half feeds
is a guess, not a finding. The key is in the device; without it the
image stays out of reach, and — the point
for the erased-serial question — **nothing in the updater or the control
panel writes a serial**. The "Serial Number" both display is the standard
USB iSerial string descriptor, read back through the driver. Re-flashing
8.04 would leave the erased slots at `0xFF`. The USB iSerial is also not
the registration serial: the CD readme calls that an 18-digit number on
the bottom label, while the iSerial is a structured string
(`E-MU-9B-3F04-07D90410-07657-STATION_1` on the 0404).

### The flashing protocol — recovered and CAPTURED (2026-10-29)

Read from `updater.exe` (`Win32USBClassicUpdater`: lock, start, parts,
finish, unlock) and from `emusba10.sys` (the helper at `0x18ACC` builds the
URB with **Function = the request-type byte**, so `0x20` is
`URB_FUNCTION_VENDOR_OTHER`, direction from GET/SET), then confirmed on the
wire with USBPcap while the stock updater re-flashed 8.04 onto 0404 (1)
(`STATION_1`, factory driver 1.30.07, 2026-10-29). Every request below
appeared exactly as decoded:

| Step | bmRequestType | bRequest | wValue | wIndex | wLength | Reply / check |
|---|---|---|---|---|---|---|
| Version | `0xC3` | `0x01` | 0 | 0 | 32 | the firmware block (`emusbk_fwinfo.h`) |
| **Start** | `0xC3` | `0x04` | size >> 16 | size & 0xFFFF | 8 | u32 status (0 = ok), u32 **part size** — the 0404 answered `0x40` (64) |
| **Part** ×N | `0x43` | `0x05` | 0 | 0 | ≤ part size | the `.pkg` bytes in order, last part short |
| **Status** after each part | `0xC3` | `0x00` | 0 | 0 | 4 | u32, 0 = ok |
| **Finish** | `0xC3` | `0x06` | 0 | 0 | 4 | u32 0 — but see below |

Measured on the 8.04 package (228 336 bytes): Start `wValue=0003
wIndex=7BF0`, reply `00 00 00 00 40 00 00 00`; **3 567 parts of 64 + one of
48**, byte-identical to the `.pkg` (no header, nothing re-encoded); 3 568
status reads, every one `00 00 00 00`.

- **The first part takes ~945 ms** to be accepted (the box erasing, by the
  look of it); every later part ~1.1 ms plus ~0.15 ms for its status read.
  The whole image went in 5.6 s. A first-part timeout under ~2 s would fail.
- **Finish reboots the box.** On the 8.04 box the `0xC3/0x06` request never
  completed: after 155 ms it ended `C0000011` (`USBD_STATUS_XACT_ERROR`) —
  the box left the bus. On the 4.03 box (below) it COMPLETED, `00 00 00 00`
  after 160 ms. Either way ~260-280 ms later the box re-enumerates as a NEW
  device (new address) and the driver re-initialises it normally. Both a
  clean reply and a transfer error on Finish are expected; success is the
  box coming back and reporting its version.
- **Same protocol from a 4.03 bootloader** (0404 (3), `EM8761T2A`, captured
  4.03 → 8.04 the same day): version block `ED 0C 03 04` (4.03, built
  2006-07-13), Start reply `00 00 00 00 40 00 00 00` (part size 64 again),
  first part ~922 ms, 3 567 × 64 + 48, byte-identical to the `.pkg`, every
  status 0, image in 5.4 s. Only Finish differed, as above.
- Before Start the factory driver had both audio interfaces on alt 0:
  nothing streaming. The updater's "lock" is the factory driver's own claim;
  for us the equivalent is no stream open on the box and **no other control
  traffic** to it for the duration (the hub's 250 ms S/PDIF poll included).
- The updater flashes the same version too: ticking the box in its list
  enables Update even at 8.04 → 8.04 (`allowDowngrade` defaults to on).
- **Implemented** as the panel's "Update firmware…" (2026-10-29):
  `engine/emusbk_fwupdate.{h,c}` sends exactly the requests above, only for
  an image whose SHA-256 matches one seen flash correctly (E-MU's package,
  from its updater, is in the repo's `firmware/` folder). Our code has flashed 8.04 onto a 0404 once
  (5.0 s writing, back in 1.4 s).

The `UsbAudio` subfolder beside the updater is the InstallShield package
for the **control panel 1.30.07** (`EmuUsbAudioCP.exe`,
`EmuUsbAudioCPServices.dll`, Qt 4, skins), not the driver.

---

## Open items worth a hardware pass

1. ~~Feature unit 4 volume/mute~~ — **tested, vestigial.** See above.
2. ~~Soft limiter `0xE304` sel `0x03`~~ — **VERIFIED WORKING**, see above.
   Ready to expose as a 0404 panel checkbox whenever we want it.
3. ~~Analog pad `0xE304` sel `0x02`~~ — **closed. Not settable**: the write
   STALLS with err 31, and the vendor driver never issues it either.
4. ~~S/PDIF output format `0xE303` sel `0x05`~~ — **VERIFIED ON THE WIRE**,
   not merely by readback: DIGICheck decodes a different channel-status
   block in each state. `01` consumer, `03` AES.
5. ~~Clock source `0xE302` sel `0x02`~~ — **VERIFIED**, against an RME
   Babyface Pro as the external source: the 0404 locks, re-transmits the
   recovered clock, and follows a rate change once the host re-issues the
   rate-set. See *S/PDIF and clocking* in [findings.md](findings.md).
6. **0204 `0xE303` has eight selectors** (`0x01`..`0x08`) against the 0404's
   five, on a device with no S/PDIF jack. Unexplained.
7. ~~Confirm the panel codename → model mapping~~ — **closed 2026-09-23,
   from the vendor's own INF**: PID 3F19 is `EM8740A`, a revision of the
   `EM8740 (MicroPod)` = 0202, so `MicroPodPlus` is the 0204. See "The
   vendor Windows packages on disk" above.
8. ~~Tell `0xE303` sel `0x01` and sel `0x02` apart~~ — **closed.** Both
   report the detected rate; measured against an RME at two rates. See "Two
   rate registers, not one" above.
9. **What `0xE304` sel `0x01` reports.** Constant `01`, read-only, polled by
   the vendor panel. A second 0404 would settle whether it is a capability
   flag or something per-unit.

Every one of these must be judged by an observable side-effect — never by a
`GET_CUR` round-trip, and never by a `SET_CUR` coming back accepted. Items 3
to 5 were all settled that way: a stall, a channel-status decode on a third
party's meter, and a rate change on an external clock. See "An accepted
`SET_CUR` is not proof either" above.
