# E-MU USB family: findings

Everything this project learned about the E-MU USB family on the way to a
working driver: spec sheets, descriptor-dump analysis, what the boxes do on
the wire, what we reverse-engineered from the vendor's software, and every
trap that cost real time. The detailed write-ups live elsewhere (links at
the end). This page gathers the conclusions in one place, in their
**corrected** form: where an early note was later disproved, only the
answer that held up is given here.

**How each finding is known.** Each one is tagged with its source.

| Tag | Source |
|---|---|
| **M** | **Measured** on our own boxes, through our own driver or the stream test |
| **C** | **Captured** on the wire with USBPcap while the vendor's driver ran |
| **R** | **Reverse-engineered** from the vendor's binaries, INF and data files |
| **D** | **Documented** by the descriptor dump, the owner's manual or a datasheet |

A **D** row says what the hardware *claims*. On this family a claim is not
proof of what the hardware actually does. See [the rules](#rules-this-hardware-taught-us).

---

## Contents

1. [The family at a glance](#1-the-family-at-a-glance)
2. [The fifteen that cost the most](#2-the-fifteen-that-cost-the-most)
3. [Identity, descriptors and enumeration](#3-identity-descriptors-and-enumeration)
4. [Inside the box: units and topology](#4-inside-the-box-units-and-topology)
5. [Sample rate](#5-sample-rate)
6. [The alt-setting matrix](#6-the-alt-setting-matrix)
7. [Isochronous streaming](#7-isochronous-streaming)
8. [The control surface](#8-the-control-surface)
9. [S/PDIF and clocking (0404)](#9-spdif-and-clocking-0404)
10. [Latency](#10-latency)
11. [Firmware](#11-firmware)
12. [Power, cables and operating systems](#12-power-cables-and-operating-systems)
13. [The vendor's software, taken apart](#13-the-vendors-software-taken-apart)
14. [Confirmed absent: stop looking](#14-confirmed-absent-stop-looking)
15. [Still open](#15-still-open)
16. [Rules this hardware taught us](#rules-this-hardware-taught-us)
17. [Where the details live](#where-the-details-live)

---

## 1. The family at a glance

All four boxes are USB 2.0 Hi-Speed, VID `0x041E` (Creative), 24-bit, and
run at 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz from an internal crystal
(no sample-rate converter).

| | **0202 USB** | **0204 USB** | **0404 USB** | **Tracker Pre USB** |
|---|---|---|---|---|
| PID | `0x3F02` | `0x3F19` | `0x3F04` | `0x3F0A` |
| Model / codename **R** | EM8740 "MicroPod" | EM8740A, a MicroPod revision ("MicroPodPlus") | EM8761 "HulaPod" | EM8730 "MicroPre" |
| Year | 2006 | 2010 | 2006 | 2006 |
| Generation | CA0189 | 2010 firmware generation | CA0189 | CA0189 |
| USB I/O (in / out) | 2 / 2 | 2 / **4** (3-4 = headphone DAC) | **4 / 4** (3-4 = S/PDIF); 2 / 2 above 96 kHz | 2 / 2 |
| ADC **D** | AK5385A | AK5385 | 2 × AK5385A | AK5385 |
| DAC **D** | CS4392, shared by line out + phones | **4 × AK4396** (Main L/R, Phones L/R) | AK4396, shared by line out + phones | CS4392, shared |
| Preamp gain **D** | 0..+60 dB | 0..+60 dB | **0..+65 dB** | 0..+60 dB |
| Phantom **D** | none | none (+5 V plug-in on the 1/8" jack) | **+48 V**, both XLRs | **+48 V**, both XLRs |
| Digital I/O | none | none (a phantom terminal, see §4) | S/PDIF coax + optical, in and out | none |
| MIDI | none | none | 1 in / 1 out (USB MIDIStreaming) | none |
| Extras **D** | — | Headphone Source switch | soft limiter, direct monitor to S/PDIF, AC-3/DTS passthrough | insert loops, optional 5 V jack |
| Power (descriptor) **D** | bus, `0x80`, 450 mA | bus, `0x80`, 500 mA | **self**, `0xC0`, `bMaxPower` 1 (2 mA) | bus, `0x80`, 500 mA |
| Interfaces | 3 | 3 | 4 (+ MIDI) | 3 |
| AS alts OUT / IN | 11 / 11 | 16 / 10 | 18 / 16 | 11 / 11 |
| Extension units | 12 | 12, 13, 14 | 12, 13, 14, 15 | 12 |
| Feature Unit 4 | declared, **does nothing** **M** | none | declared, **does nothing** **M** | declared, **does nothing** **M** |
| Firmware seen **M** | 4.03 (2006-07-13), flashed to 8.04 | "0.00", built 2010-11-17 | 8.04 (2007-11-19); one box shipped 4.03 | 8.04 (2007-11-19) |
| Feedback word **M** | not measured | `/65536` | `/64000` | `/64000` |

The 0404 is the only one that **must** have its 5 VDC adapter. It does not
run on bus power at all. The Tracker Pre's DC jack is optional, and its
descriptor still declares bus power.

**The 0202 is the Tracker Pre, byte for byte**, apart from the power fields.
Every interface, alt, endpoint, terminal and unit matches **M**.

Full spec sheets, panel by panel and jack by jack:
[0202](Info%20-%20E-mu%200202%20USB.md) ·
[0204](Info%20-%20E-mu%200204%20USB.md) ·
[0404](Info%20-%20E-mu%200404%20USB.md) ·
[Tracker Pre](Info%20-%20E-mu%20Tracker%20Pre%20USB.md).

---

## 2. The fifteen that cost the most

If you only read one section, read this one. Each entry links to where it
is explained in full.

1. **The rate selector is `0x03`.** `SET_CUR` to EU 12 selectors `0x01`
   or `0x02` is accepted, and `GET_CUR` reads the byte back, but the clock
   never changes. This cost months. → [§5](#5-sample-rate)
2. **The interface class is `0xFF`, not Audio.** The descriptors inside
   are ordinary UAC1, but a walk keyed on `bInterfaceClass = 0x01` finds
   nothing. That is why the OS class driver ignores these boxes. → [§3](#3-identity-descriptors-and-enumeration)
3. **`wLength` is part of the address.** Ask a control for the wrong
   length and it STALLs exactly as if it did not exist. The 0204's
   headphone switch was written off as absent for that reason. → [§8](#8-the-control-surface)
4. **There is no S/PDIF lock bit.** EU 14 selector `0x03` reads `01` in
   every state. Lock has to be *derived*: a detected rate that equals the
   box's own rate. → [§9](#9-spdif-and-clocking-0404)
5. **A readback proves nothing, and neither does an accepted write.**
   Feature Unit 4 stores volume and mute and ignores both. One selector
   accepts any byte and discards it. Only an observable effect counts. → [§8](#8-the-control-surface)
6. **A standard two-stage string read gets an empty string.** Ask for 2
   bytes and the box writes the *requested* length into `bLength`. Always
   ask for 255. → [§3](#3-identity-descriptors-and-enumeration)
7. **A "read-only" vendor request can erase flash.** A fuzzer that sent
   only device-to-host vendor requests erased the serial string on two
   boxes. The direction bit says where the data goes, not what the device
   does. → [§3](#3-identity-descriptors-and-enumeration)
8. **Every 0.5 ms capture packet starts with a 4-byte length.** The audio
   starts at byte 4. It is there at every rate, not only where ALSA skips
   it. → [§7](#7-isochronous-streaming)
9. **The CA0189 boxes replay two stale packets.** After a 1 ms capture,
   the next 0.5 ms capture at 176.4 / 192 kHz starts with the previous
   stream's last two packets. → [§7](#7-isochronous-streaming)
10. **The 0204 loses its capture in one duplex form.** At 44.1 / 88.2 kHz
    with playback on the 0.5 ms alt, the capture empties every 15-30 s.
    Playback has to go on the 1 ms alt. → [§7](#7-isochronous-streaming)
11. **Alt numbers mean different things per model.** Alt 11 is 4-channel
    44.1 kHz on the 0404 and a duplicate 2-channel 48 kHz on the Tracker
    Pre. → [§6](#6-the-alt-setting-matrix)
12. **Linux autosuspend can hang the firmware.** On resume a box can stop
    answering, with every LED lit, until the cable is pulled. → [§12](#12-power-cables-and-operating-systems)
13. **A port reset from an IOCTL handler bugchecks Windows** (`0x10D
    WDF_VIOLATION`), and it does not reset the firmware anyway. → [§12](#12-power-cables-and-operating-systems)
14. **The physical buttons are invisible to USB.** S/PDIF source, Direct
    Monitor, Mono and 48 V produce no transfer, and no register a host can
    read moves when they are pressed. → [§8](#8-the-control-surface)
15. **The S/PDIF chain tops out at 96 kHz, and the limit is the
    receiver.** Coax does no better than optical. → [§9](#9-spdif-and-clocking-0404)

---

## 3. Identity, descriptors and enumeration

**Class `0xFF`, UAC1 inside.** **D** Every interface declares
`bInterfaceClass = 0xFF` (vendor-specific). The *subclass* still follows
UAC1 (`0x01` control, `0x02` streaming, `0x03` MIDI), and the
class-specific descriptors are standard UAC1. Parse them by subclass.

**One PnP child on Windows.** **M** An Interface Association Descriptor
groups the audio interfaces, so the composite driver creates a single
child, `USB\VID_041E&PID_xxxx&MI_00`. There are no `MI_01` / `MI_02`
children, and a driver must bind `MI_00` to reach every interface. The
vendor's INF binds the same ID.

**Interfaces and endpoints**

| Iface | Subclass | Job | Endpoints |
|---|---|---|---|
| 0 | AudioControl | units, rate, controls | `0x83` interrupt IN (`mps` 2, `bInterval` 10) |
| 1 | AudioStreaming | playback | `0x01` iso OUT, `0x81` iso IN (feedback) |
| 2 | AudioStreaming | capture | `0x82` iso IN (implicit feedback) |
| 3 (0404 only) | MIDIStreaming | MIDI 1×1 | `0x05` bulk OUT, `0x85` bulk IN |

**`bcdDevice` is `0x0100` on every model.** **D** It is a family constant
and identifies neither the firmware nor the unit.

**Strings**

- **The box writes the requested length into `bLength`.** **M** Asked for
  2 bytes, the 0404 answers `02 03` instead of its true 76. A
  standards-compliant two-stage read (ask 2, learn the length, ask again)
  therefore reads every string on this hardware as empty. Ask for 255 in
  one shot. The vendor's own panel does exactly that.
- **The firmware ignores the LANGID.** **M** `0x0409`, `0x0000` and the
  impossible `0xDEAD` all return the same bytes.
- **The serial format** is structured, `E-MU-<xx>-<PID>-<hex>-<hex>-<tag>`.
  It is not the 18-digit registration number on the label.

**The erased serials.** **M** On the 0204 and the Tracker Pre, string 3
now returns erased flash. The header partly survives (`bLength` 3 and
`0x89`, both odd, so the descriptor is malformed), and the payload is all
`FF`. Windows' hub driver rejects the malformed descriptor and names the
box by its **port** instead, so its identity moves whenever it changes
port.

- **What erased them:** our own fuzz runs. They fired random
  device-to-host vendor requests at the boxes. Bit 7 of `bmRequestType`
  only sets the direction of the *data stage*; a device may erase, commit
  or change mode before it answers. This firmware has undocumented vendor
  IN requests (`0xC3/0x01`, `0xC3/0x2A`), squarely inside the fuzzed
  space.
- **The damage is confined to that one slot.** A diff against dumps taken
  in May, when every serial was intact, shows the device descriptor, the
  configuration, every alt, unit and endpoint byte-identical. Only string
  3 changed.
- **It cannot be recovered by reading.** Re-flashing does not write a
  serial, and the vendor's tools only read one.
- **There is no other per-unit value.** Every readable register, the
  firmware block and every descriptor is per-*model*. On the 0404, 448
  more vendor request shapes all stall.
- **The fix is in software.** Identity falls back from serial, to model
  (when there is only one box of that model), to port. The panel says so
  when a box has no serial.

**EP `0x83` never fires.** **M C** Across about 140,000 captured packets,
including rate changes, the status interrupt endpoint delivered zero
bytes. The vendor driver never even opens it. It polls the units instead,
and so does ours.

---

## 4. Inside the box: units and topology

**Extension units are found by `wExtensionCode`, not entity ID.** **R** The
vendor's macOS driver looks units up by code. Entity IDs happen to match
across our four boxes, but the code is the contract.

| Code | Function | 0202 | 0204 | 0404 | Tracker Pre |
|---|---|---|---|---|---|
| `0xE301` | clock rate | EU 12 | EU 12 | EU 12 | EU 12 |
| `0xE302` | clock source | — | EU 13 | EU 13 | — |
| `0xE303` | digital I/O status (0204: headphone source) | — | EU 14 | EU 14 | — |
| `0xE304` | device options | — | — | EU 15 | — |
| `0xE305` | direct monitoring | — | — | — | — |
| `0xE306` | metering | — | — | — | — |

**The 0404's signal chain, from the descriptor** **D**

```
T8 Speaker / T7 Headphones / T9 S/PDIF out
   <- EU15 <- EU13 <- EU12 <- MU5 <- { FU4 <- T1 [USB streaming],
                                       T2 [line connector],
                                       EU14 <- T3 [S/PDIF in] }
```

**Every mixer unit is fixed-function.** **D** `bmControls` is all zero on
every mixer unit of every box (0204 MU 5, 0404 MU 5 and MU 11, Tracker Pre
MU 5). There is nothing to program.

**The 0204's phantom S/PDIF terminal.** **D M** The 0204 declares Output
Terminal 9 as `0x0602` (digital audio interface), but the chassis has no
S/PDIF jack. It is a leftover from the firmware it shares with the 0404.
Never offer S/PDIF on a 0204.

**The 0204's channels 3-4 are real.** **C M** We twice concluded they were
dead hardware. They feed the headphone DAC pair, but only after the
**Headphone Source** switch (EU 14 sel `0x04`, see §8) is set to Aux 3/4.
By default the phones mirror channels 1-2. The vendor's ASIO names them
`Aux Out-L/R`.

**The 0404's routing is strictly orthogonal.** **M** It was verified with
a different tone on each channel, captured on an external interface:

| Mode | Main L / R | S/PDIF L / R |
|---|---|---|
| 2-channel | USB 1 / 2 | **silent** |
| 4-channel | USB 1 / 2 | USB 3 / 4 |

No bleed either way; the noise floor stays below -120 dB. In 2-channel
mode the S/PDIF transmitter sends null subframes, and the box never
mirrors 1-2 to S/PDIF. To send audio to S/PDIF you must stream 4 channels.

---

## 5. Sample rate

The rate is not set through the standard UAC1 endpoint control. It is a
`SET_CUR` to Extension Unit 12. **M C**

```
bmRequestType = 0x21    OUT | class | interface
bRequest      = 0x01    SET_CUR
wValue        = 0x0300  selector 0x03 << 8 | channel 0
wIndex        = 0x0C00  entity 12 << 8 | interface 0
wLength       = 1
data          = rate id: 0 = 44.1, 1 = 48, 2 = 88.2, 3 = 96, 4 = 176.4, 5 = 192 kHz
```

- **Selector `0x03` is the only one that moves the clock.** Selectors
  `0x01` and `0x02` accept the byte, store it and read it back, and the
  clock stays where it was. **M**
- **EU 12 sel `0x02` is the supported-rate bitmask.** It reads `0x3F`
  (six rates). **M**
- **The order matters.** Select alt 0, then the target alt, then send the
  rate. Sending the rate before the alt leaves the clock unstable. ALSA
  does it in this order and documents why. **D**
- **The rate lives in RAM.** It survives a USB port reset and a devnode
  rebuild, and a physical replug clears it. **M** Since firmware 8.04 the
  box also no longer keeps 176.4 / 192 kHz across a power cycle **D** (from
  the vendor's changelog).
- **The vendor polls the rate register about 150 times per session** and
  everything else a handful of times. **C**

---

## 6. The alt-setting matrix

**The ten 2-channel profiles every box has** **D**, in both directions:

| Alt | Rate | Poll | `wMaxPacketSize` (0202, 0404, Tracker Pre) | 0204 |
|---|---|---|---|---|
| 1 | 44.1 kHz | 1 ms (HS-4) | 274 | **270** |
| 2 | 44.1 kHz | 0.5 ms (HS-3) | 142 | 142 |
| 3 | 48 kHz | 1 ms | 298 | **294** |
| 4 | 48 kHz | 0.5 ms | 154 | 154 |
| 5 | 88.2 kHz | 1 ms | 538 | **534** |
| 6 | 88.2 kHz | 0.5 ms | 274 | 274 |
| 7 | 96 kHz | 1 ms | 586 | **582** |
| 8 | 96 kHz | 0.5 ms | 298 | 298 |
| 9 | 176.4 kHz | 0.5 ms | 538 | 538 |
| 10 | 192 kHz | 0.5 ms | 586 | 586 |

The 0204's four 1 ms alts declare 4 bytes less than the rest of the
family. Its 0.5 ms alts are the same as everyone else's.

**176.4 / 192 kHz have no 1 ms alt on any box.** The packets would not fit
the bandwidth of one transaction.

**What differs per model** **D**

| | 0202 / Tracker Pre | 0204 | 0404 |
|---|---|---|---|
| Alt 11 | duplicate of alt 3 (48 kHz, 1 ms), both directions | 4-ch 44.1 kHz 1 ms, OUT | 4-ch 44.1 kHz 1 ms, OUT + IN |
| 4-channel alts 11-16 | — | **OUT only** | OUT **and** IN |
| 4-channel ladder | — | 44.1 / 48 on both polls; 88.2 / 96 on 0.5 ms only; nothing above 96 kHz | same as the 0204 |
| 16-bit alts | — | — | OUT alts 17 / 18 (44.1 / 48 kHz, 1 ms): **AC-3 / DTS passthrough only** |

- **Alt 11 on the 0202 / Tracker Pre is a firmware oddity.** It is
  identical to alt 3. Ignore it.
- **The 0404's 16-bit alts play nothing but bitstreams.** **M** Linear PCM
  on alts 17 / 18 is silent on every output, and the box lights its "AC-3
  mode, no valid bitstream" indicator. Never expose them as a 16-bit mode.
- **Alt numbers are per device.** Any alt table must be keyed by model, or
  the caller must state the rate and channel count it expects and refuse a
  row that disagrees. A wrong row streams and sounds wrong rather than
  failing cleanly.

The full inventory, alt by alt: [all-device-alt-comparison.md](all-device-alt-comparison.md).

---

## 7. Isochronous streaming

**Formats.** All audio is 24-bit signed little-endian, packed into 3 bytes
per sample. A frame is 6 bytes in stereo and 12 in 4-channel.

**Playback packets carry nothing but audio.** **M** At a fractional rate
the frame count alternates between floor and ceiling, as ALSA's
`next_packet_size` computes:

| Rate | Frames per packet, 1 ms / 0.5 ms | Share of ceiling packets |
|---|---|---|
| 44.1 kHz | 44/45 · 22/23 | 20 % · 5 % |
| 48 kHz | 48 · 24 | 0 |
| 88.2 kHz | 88/89 · 44/45 | 20 % · 10 % |
| 96 kHz | 96 · 48 | 0 |
| 176.4 kHz | — · 88/89 | 20 % |
| 192 kHz | — · 96 | 0 |

**Capture packets on the 0.5 ms alts start with a 4-byte length.** **M**
The layout is `[u32 LE packet length][audio]`, and the value tracks each
packet's real size, floor and ceiling alike. It is a genuine length
field, not a magic number or a sequence count:

| Rate | Floor packet / prefix | Ceiling packet / prefix |
|---|---|---|
| 44.1 kHz | 136 / `88 00 00 00` | 142 / `8E 00 00 00` |
| 48 kHz | 148 / `94 00 00 00` | — |
| 88.2 kHz | 268 / `0C 01 00 00` | 274 / `12 01 00 00` |
| 96 kHz | 292 / `24 01 00 00` | — |
| 176.4 kHz | 532 / `14 02 00 00` | 538 / `1A 02 00 00` |
| 192 kHz | 580 / `44 02 00 00` | — |

The 1 ms alts have no prefix. ALSA skips the prefix only at 176.4 kHz and
above, because Linux picks the 1 ms alts at the lower rates; on the wire
the prefix is there at every rate.

**Capture start-up.** **M** A capture stream's first packets arrive at
full size with an all-zero prefix: the box has not started writing yet.
So a zero prefix marks a start-up packet, and a prefix that equals the
packet length marks real audio.

**Stale packets on the CA0189 boxes.** **M** This happens every time on
the 0202, 0404 and Tracker Pre, on firmware 4.03 and 8.04 alike, and never
on the 0204:

- **The trigger:** a capture on a 1 ms alt, followed by a capture on a
  0.5 ms alt big enough to hold one of its packets (176.4 / 192 kHz).
- **What arrives:** the second stream begins with the previous stream's
  last two packets. They are 264 bytes and carry no prefix.
- **The cure:** drop any 0.5 ms capture packet whose prefix is neither its
  length nor found within 8 bytes. Nothing real is ever dropped by this
  rule.

**Other start-up transients** **M**

- **The first capture URB after a rate change** fails with error 31 on
  the Tracker Pre and the 0202. Treat it as a start transient.
- **A 48 kHz capture on the 1 ms alt** starts with 2 failed URBs on the
  0404 when a 176.4 / 192 kHz capture preceded it. The Tracker Pre shows
  the same 2 errors even from cold. The 0204 never does. The data is
  intact.

**URB recipe.** **C M** This is what the vendor's driver does, and what
ALSA does:

- **One URB carries 1 ms of audio:** 1 packet on the 1 ms alts, 2 packets
  on the 0.5 ms alts.
- **About 8 URBs are in flight**, an 8 ms pipeline.
- **`StartFrame` is chained in sequence** (not ASAP); each URB starts one
  USB frame after the last.

The vendor's driver streams every rate on the 0.5 ms alts with 2 packets
per URB.

**The Windows floor: an iso URB must span at least one USB frame** (8
microframes). **M** That means at least 1 packet on the 1 ms alts and 2 on
the 0.5 ms alts. Anything smaller is rejected with error 87 before it
reaches the controller. The "multiple of 8 packets" rule some libraries
enforce is their own convention, not a Windows limit.

**The feedback endpoint (`0x81`) is live, coarse and dithered.** **M**

- **The base** is the nominal frames per service interval; 48 kHz reads
  exactly 24.0000.
- **The dither:** for one 16 ms period every few seconds, the box sends a
  word `0x1000` (1/16 frame) above or below the base, in whichever
  direction its buffer needs.
- **The encoding differs.** The CA0189 boxes encode the fraction over
  **64000**, not 65536. Read as Q16.16, their 44.1-family base looks 53
  ppm low (`0x00160C80` where the 0204 sends `0x00160CCC`).
- **None of this matters to the loop.** Fed either reading, the ALSA loop
  landed within 2 ppm of the box's true rate. The crystal is in the
  *average* of the word, never in any one value.
- **A once-a-second sampler sees a constant**, because it almost never
  lands on a dither word. That is why it first looked static.

**The 0204's duplex fault.** **M**

- **The fault:** at 44.1 or 88.2 kHz, with playback on a 0.5 ms alt and a
  capture running, the capture goes empty every 15-30 s. The URBs still
  complete, but with zero-length packets.
- **Forms that are clean:** 48 kHz, the Tracker Pre and the 0202 in the
  same form, and 0204 playback on the 1 ms alt.
- **The worst form:** 0.5 ms playback with 1 ms capture gives 430-450
  errors a minute.
- **Both directions on 1 ms** gives paired capture URB failures every few
  seconds.
- **The rule:** on the 0204 in duplex at 44.1 / 88.2 kHz, playback goes on
  the 1 ms alt and capture stays on 0.5 ms.

The fault predates every change we made: builds from before the
refactors lose the capture the same way. ALSA never sees it, because it
picks the 1 ms alt first.

**Duplex at 176.4 / 192 kHz is damaged on the 0204 and the 0404.** **M**
(2026-12-19/20)

- **The fault:** with playback and capture running together, a loopback
  comes back with clicks and lost or repeated samples. Every USB counter
  usually reads 0, so nothing but the sound shows it.
- **How often:** nearly every 8 s start. The 0204 is the worse one, with up
  to 437 damaged 5 ms blocks of 1593 on the notebook; the two 0404s had
  3 to 52.
- **Clean:** 44.1 to 96 kHz, and the 0.5 ms alts at 48 and 96 kHz. So the
  0.5 ms packets alone are not the cause.
- **Ruled out:** one computer or USB controller (two of each), the cables,
  the operating system (Windows and Linux), one bad 0404 (two units).
- **Both do it on the factory driver too** (6.0.1.1 beta, 24 of 24 starts).
  The 0404 often slips by the same amounts as on ours: 45, 50, 90 or 99
  samples. The 0204 at 192 kHz is worse there: every block damaged in all 6
  starts. Ours, ALSA and the vendor's driver agree, so the boxes are the
  likely cause. Firmware or hardware is not told apart.
- **One direction at a time, the 0204 is clean**, playing or recording (one
  box plays, another records, 24 starts). Its fault needs both.
- **The 0404 clicks even when it only plays** (one unit), at 176.4 and 192 kHz,
  with our engine on Windows and Linux and with ALSA: a few blocks of 1600,
  small, nothing lost, some starts clean. A USB recording shows that the audio
  sent was perfect, so the box makes the clicks. Recording only, it has no
  damaged block; doing both, only its playback is damaged.
- **The 0204 doing both** damages both directions, the recording most.
- **The 0202 and the Tracker Pre do not have this fault.** Doing both at
  176.4 and 192 kHz they lost no samples. Their playback was clean but for
  one 5 ms block in each of two Tracker Pre starts at 192 kHz. Their
  recordings carry the box's own noise above 48 kHz, there with nothing
  playing too; below 20 kHz the rest stayed under -103 dBFS in 114 of 120.
- **Not measured:** a second 0204, and the first 0404 playing only.
- **Do not send the rate to a 0204 that is streaming.** **M** (2026-12-20) If
  recording starts while the 0204 plays at 176.4 or 192 kHz, and the rate
  (unit 12) is sent again, its playback can fall silent until the recording
  ends: 16 of 20 starts on our engine, none of 36 without the command. If
  playback joins a recording, the command cuts the recording for a moment even
  at 96 kHz (8 of 8 starts, none of 16 without). No USB error shows it. The
  0404 does not do this. The engine leaves the command out since ASIO
  1.0.2.156 / hubd 1.0.0.122; the first one after power-on must still go.
- **Switching the recording on while the box plays can silence it.** **M**
  (2026-12-21) At 176.4 kHz the 0202 and the Tracker Pre fall silent in about
  1 start in 40 when the recording interface gets its alt setting while
  playback streams; at 192 kHz it is rarer. The sound stops right then and stays away until
  playback is restarted. It is the box: the USB traffic of silent and good
  starts is the same, the rate is not sent again, and our engine does it too.

  | Tracker Pre, 176.4 kHz | silent |
  |---|---|
  | recording switched on during playback (ALSA, two runs) | 7 of 200, 7 of 300 |
  | the same with our engine | 2 of 306 |
  | both switched on before playback, recording data later | 0 of 400 |
  | recording started first | 0 of 300 |
  | recording switched on during playback, 48 and 96 kHz | 0 of 500 |

  The 0202: 16 of 630 at 176.4 kHz, at any moment from 70 to 300 ms after
  playback started, 1 of 250 at 192 kHz and 0 of 500 at 48 and 96 kHz. The
  ASIO driver opens both directions before either runs, which is the safe
  order; a recording that another program starts on a playing box is not.
  The 0204 and the 0404 do not do it: 0 of 300 and 0 of 270 at 176.4 kHz with
  the rate sent once. Plain ALSA sends it again, and there the 0204 fell
  silent in 20 of 60 starts, the 0404 in none of 30.
- **A 1 kHz tone alone hides it.** The tools are `duptest` (our engine),
  `asioduptest` (any ASIO driver) and `crosstest` (two boxes).

---

## 8. The control surface

Every control below was captured from the vendor's driver with USBPcap,
or derived by us and then confirmed against that capture. All are class
requests to interface 0, channel 0. **C M**

**What the vendor's driver writes (all of it)**

| Control | Box | Request | Values |
|---|---|---|---|
| Sample rate | all | `SET_CUR` EU 12 sel `0x03`, 1 byte | rate id 0..5 |
| Sync source | 0404 | `SET_CUR` EU 13 sel `0x02`, 1 byte | `00` Internal, `01` External |
| S/PDIF output format | 0404 | `SET_CUR` EU 14 sel `0x05`, 1 byte | `01` consumer (S/PDIF), **`03`** professional (AES) |
| Soft limiter | 0404 | `SET_CUR` EU 15 sel `0x03`, 1 byte | `00` off, `01` on |
| Headphone source | 0204 | `SET_CUR` EU 14 sel `0x04`, **2 bytes** | `01 01` Main Out 1/2, `01 02` Aux 3/4 |

No other selector and no longer payload appeared, with every control in
the vendor's panel exercised.

**What it reads.** It polls the rate constantly and reads the rest when
its panel opens:

| Register | Length | Meaning |
|---|---|---|
| EU 14 sel `0x01` | 4 | detected S/PDIF input rate, u32 LE Hz; 0 = no signal |
| EU 14 sel `0x02` | **4** | the same detected rate (the two mirror each other) |
| EU 14 sel `0x03` | 1 | reads `01` in every state; **not** a lock bit (§9) |
| EU 14 sel `0x04` | 0404: 1, 0204: **2** | 0404: SRC indicator; 0204: headphone source |
| EU 15 sel `0x01` | 1 | a constant `01`; it accepts writes and discards them |
| `GET_MEM` EU 14 sel `0x00` | 4 | a status blob |

`bRequest 0x85` is GET_MEM and `0xFF` is GET_STAT. Both are standard
UAC1, not secret vendor requests.

**Details worth knowing** **M**

- **AES is `03`, not `02`.** The reference driver's enum order suggests
  `2`. A header gives you names, not values.
- **The format byte changes what is transmitted.** An external meter
  decodes a completely different channel-status block in each state.
- **The soft limiter is one global switch** for both channels. The `SL`
  LEDs light when it is enabled, whatever the input. It reads `00` at
  power-on, so re-apply it after one.
- **The headphone source is not gated by the channel count** in the box:
  the vendor offers Aux 3/4 even at 192 kHz, where no 4-channel alt
  exists. Our panel gates it on 4-channel mode, because with two channels
  streaming Aux 3/4 is guaranteed silence.
- **Analog pad (EU 15 sel `0x02`) is not settable.** The write STALLs
  (error 31), it reads `01`, and the panel has no pad button either.
- **The 0204's EU 14 declares eight selectors**, on a box with no S/PDIF.
  Only the headphone source is understood.

**One unit, three outcomes.** **M** EU 15 on the 0404 shows every way a
write can behave:

| Selector | `SET_CUR` | Readback | So it is |
|---|---|---|---|
| `0x01` | accepted (`00`, `02`, `FF`) | always `01` | accept-and-discard |
| `0x02` | STALL, error 31 | `01` | not writable |
| `0x03` | accepted | follows the write | a real control |

**Feature Unit 4 is vestigial.** **M** On the 0404, the Tracker Pre and
the 0202 it answers every request: master mute, per-channel volume over a
−100..0 dB range at 0.5 dB steps, and faithful readback. Then it does
nothing. A tone at unity and the same tone at −100 dB with mute on were
equally loud, in an A/B within one run. Through a loopback, the level
moved by less than 0.01 dB, and mute alone changes nothing either
(0404, 2026-12-20).

On plain ALSA the Linux desktop still hands its volume to this unit, so its
slider is dead: 40% gave 0.4 dB less instead of 24 (0404, PipeWire). The
desktop's mute and 0% do work, because PipeWire silences the stream itself.
Two traps in the unit:

- **The Tracker Pre declares 2 volume channels but answers on channels 3
  and 4 too.** Read the channel count from the descriptor, never by
  probing until something stalls.
- **One quiet listen is not a result.** The first "it works" was a quiet
  test tone.

**The panels and their buttons are firmware-only.** **C M** Two
measurements, each worthless without the other:

- **Nothing is written.** Every button on three boxes, pressed twice under
  capture, produced zero transfers. The same capture holds 12 writes from
  the panel controls, so it demonstrably sees writes when they happen.
- **Nothing is readable.** All thirteen 0404 selectors were polled every
  0.4 s for 180 s while every button was worked. Nothing changed.

So a driver can neither read nor set the S/PDIF input (coax or optical),
direct monitoring, mono or phantom power. The vendor's panel cannot
either.

---

## 9. S/PDIF and clocking (0404)

**Rates.** **M** Both directions work at 44.1, 48, 88.2 and 96 kHz.

- **The receiver detects nothing above 96 kHz**, over optical and coax
  alike. The limit is the receiver, not the cable; the manual says the
  same.
- **No audio can reach the transmitter above 96 kHz**, because there are
  no 4-channel alts there.
- **The carrier above 96 kHz is inconsistent.** One early measurement saw
  an external receiver lock to the 0404's carrier at 192 kHz; later
  sessions found every S/PDIF output dark at 176.4 / 192 kHz.

The vendor's panel greys out external sync above 96 kHz, and its binary
carries an `extSyncAtMost96kHz` flag. **R**

**The input rate registers.** **M** EU 14 sel `0x01` and sel `0x02` both
report the detected input rate in Hz, and mirror each other. This was
checked against an external source at 48 and 44.1 kHz. The rate is
detected even when the box is not locked, and even on the Internal clock.

**There is no lock bit.** **M** EU 14 sel `0x03` byte 0 reads `01` with
no signal, with a mismatched rate and with a matched one. The front-panel
Ext LED moves; the byte never does. Lock is derived:

```
locked = detected rate != 0  &&  rate id of (detected rate) == EU 12 sel 0x03
```

Believing in the lock bit had a cost: S/PDIF auto-sync never fired on
either platform, and the panel said "locked" with no cable plugged in.

**Sync source (EU 13 sel `0x02`) is real.** **C M** At matched rates both
settings look identical, so a first test saw nothing and called it dead.
A deliberate rate mismatch tells them apart:

| EU 13 sel `0x02` | Source vs box | Int LED | Ext LED |
|---|---|---|---|
| `00` Internal | matched | on | on |
| `01` External | matched | **off** | on |
| `00` Internal | mismatched | on | on |
| `01` External | mismatched | off | **flashing** |

- **The two LEDs are independent.** Int shows the *selection* and Ext
  shows *lock*.
- **EU 13 sel `0x01` mirrors sel `0x02`.** The vendor never writes it.

**Following an external clock** means three steps:

1. Read the detected rate.
2. Set EU 12 to its rate id.
3. Select External.

With External selected and the rates matching, the box slaves to the
incoming clock, re-transmits the recovered clock, and follows a source
rate change once the host re-issues the rate.

**What makes a chain of boxes possible** **M**

- **The output carries a carrier with nothing streaming.** Idle, with no
  host and no USB audio, the S/PDIF output transmits at 48 kHz. An
  upstream box does not have to be playing for the next one to lock.
- **The output is clocked from the selected source.** A box locked to its
  input re-transmits that clock, not its own crystal. On a self-loop,
  selecting External took the detected rate from 48 kHz to zero, which
  only happens if the transmitter follows the clock source.
- **It locks in 2-channel mode.** Against an external clock it read 48
  kHz, stable, with the transmitter alive. So a chain costs no channels:
  every box keeps its digital audio pair free.
- **A flashing Ext LED means a rate mismatch, not "no signal".** Moving
  the source from 48 to 44.1 kHz, the box detected 44.1 at once and
  dropped lock until its own rate was set to match. An auto-sync that
  polls every 250 ms and waits for three equal reads repairs it in about
  750 ms.
- **Two hardware-synced 0404s** measured 0 ppm apart and 1 frame apart in
  a loopback.

> **Trap: External with no valid input can silence the transmitter for
> good.** **M** In the 2026-09-02 tests, selecting External with nothing
> valid on the input stopped the S/PDIF output. It stayed stopped through
> playback in either channel mode, through idle, and through setting the
> source back to Internal. Only a power cycle restored it. So an upstream
> box switched off may silence the next box's own output, and everything
> after it in a chain.

**Channel status.** **M** A consumer-format field once read 96 kHz for an
88.2 kHz link. That did not reproduce once the meter followed the input
rate. Trust a channel-status table only when the meter's own rate equals
the rate sent and both subframes agree.

**Bit-transparent.** **M** A coax loop from the 0404's S/PDIF out to its
own S/PDIF in returned exactly the generated peak (±2,097,151, -12 dBFS),
and zero URB errors over about 4,000 URBs. With no cable, channels 3-4
were bit-exact zero across 190,000 frames. (A self-loop is not a reliable
instrument for *lock* testing, though: it detected once and then
stopped.)

**The input selector**

- **It is not stored.** **M** A 0404 powers up on **optical** every time.
- **On a working box it is a real input switch.** **M** With a signal on
  coax only, four presses read 48000 / 0 / 48000 / 0 Hz.
- **One of our boxes has a dead button.** Its LED does not move on a
  press: a hardware fault past the ribbon cable. No reset or reflash can
  fix it.
- **Plugging a cable does not take over the selection.** **M** With the
  optical input fed at 44.1 kHz and coax carrying 48 kHz, the detector
  stayed on 44100. Probing the coax jack while optical is selected reads a
  convincing `0 Hz`, which cost a whole first pass of testing.
- **The outputs need no selector.** Coax and optical always transmit in
  parallel.

**Chain or star?** **M** With 0404s synced over S/PDIF:

| Wiring | Same-rate starts | Starts after a rate change |
|---|---|---|
| **Chain** (out → in → out → in), 3-4 boxes | clean | the **last** box can drop both streams for up to ~0.5 s; with 4 boxes, lock loss cascades down the chain, sometimes 2-3 s into the session |
| **Star** (master → splitter → every box), 4 boxes | clean; members within ±3 frames | no stream ever stopped; slaves re-lock in 0.1-2 s, inside the start's silence; slaves settle 16-59 frames early |

The chain's dropouts were not the firmware, the box or the cable: they
followed whichever box was last. The star is the recommended wiring.

**After a power cycle, give the 0404's analog input a few minutes.** **M**
Loopback correlation went from 0.81 to 0.99 and the level drifted by about
4 dB while it settled. Do not judge a loopback right after a replug.

---

## 10. Latency

**What the box adds on its own** (converters plus transfer fill), measured
with a line-out-to-line-in loopback on the 0.5 ms alts **M**:

| Rate | 0404 | Tracker Pre | 0204 |
|---|---|---|---|
| 44.1 kHz | 112 fr (2.5 ms) | 100 fr (2.27 ms) | 210 fr (4.76 ms) |
| 48 kHz | 70 fr (1.5 ms) | 57 fr (1.19 ms) | 147 fr (3.06 ms) |
| 88.2 kHz | 146 fr (1.7 ms) | 130 fr (1.47 ms) | 337 fr (3.82 ms) |
| 96 kHz | 60 fr (0.6 ms) | 44 fr (0.46 ms) | 208 fr (2.17 ms) |
| 176.4 kHz | 207 fr (1.2 ms) | 190 fr (1.08 ms) | 485 fr (2.75 ms) |
| 192 kHz | 34 fr (0.2 ms) | 19 fr (0.10 ms) | 513 fr (2.67 ms) |

**What the numbers show**

- **The CA0189 boxes fit one form:** converters plus a time term.
  - The Tracker Pre is 70 samples + 0.68 ms in the 44.1 family and −0.27
    ms in the 48 family.
  - The 0404 is about 78-80 samples + 0.77 / −0.21 ms.
  - So they share a **~0.95 ms step between the two rate families** and
    differ only in converters.
- **The 0202 measures the Tracker Pre's figures** within a few frames.
- **The 0204 fits no form.** Its quad rates also vary per start: 176.4 kHz
  lands on the figure or 6.5 ms long.
- **The 1 ms alts add 2.0 ms at every rate**, against the 0.5 ms alts.
- **Queued capture URBs delay nothing.** They are empty buckets, so they
  belong in no latency figure. Queued playback URBs do delay audio.

**The vendor's latency table** (`emusba10.dat`) **R** covers only the
0202 and the 0404, at six rates, two rows each, in 100 ns units.

- **Each entry is whole milliseconds plus a sample count.** The 0404 is 1
  ms + 39-40 samples and 4 ms + 37-40 samples.
- **The sample terms are the converters, and they agree with our
  loopback.** The rows sum to 79 / 80 / 74 samples round trip.
- **The whole milliseconds are the vendor driver's own buffering.**
- **The vendor split the converters equally**, not by the datasheets.
- **It has no 44.1-family step.** The table took 44.1 kHz as 44 kHz.

---

## 11. Firmware

**Reading the version.** **C** It took a capture to find this, because
the recipient is *other*, not device or interface:

```
bmRequestType 0xC3   IN | vendor | other
bRequest      0x01
wValue 0, wIndex 0, wLength 32
```

| Bytes | Meaning |
|---|---|
| `[4..5]` | build date, LE u16, DOS-packed on a **2000** epoch: day = `v & 0x1F`, month = `(v >> 5) & 0x0F`, year = 2000 + `(v >> 9)` |
| `[6..7]` | version, LE u16: major in the high byte (`0x0804` = 8.04) |
| `[8]` | `0x01` |
| `[9..11]` | **not stable** between reads; not identity |
| rest | `00` on the CA0189 boxes; `FF` at `[12..27]` on the 0204 |

The epoch is pinned by two independent dates (`0x0F73` = 2007-11-19,
`0x1571` = 2010-11-17). The 0204's `0.00` is the box's real answer.

A second vendor read, `0xC3 / 0x2A`, 1 byte, answers `0x01`. Its purpose
is unknown; it may be a "ready" probe.

**Which boxes carry which firmware**

| Firmware | Boxes |
|---|---|
| **8.04** (2007-11-19) | the last image E-MU released for the 0202, 0404 and Tracker Pre; the 0404 and the Tracker Pre answer byte-identical blocks |
| **4.03** (2006-07-13) | what a 0202 and one 0404 shipped with; both were flashed to 8.04 |
| the 0204's 2010 image | exists nowhere: not in any vendor package, not on the 2006 install CDs (fully unpacked, the hidden Mac partition included) |

**The update image** **R** (`.pkg`) is a 64-bit block cipher in ECB mode.

- **It is 228,336 bytes**, 28,542 blocks, of which only 24,722 are
  distinct. One block repeats 287 times, including a padding run of 222.
- **The updater never decrypts it.** It sends the file as-is; the box's
  bootloader holds the key.
- **The updater targets the 0202, 0404 and Tracker Pre only.** It never
  writes a serial.

**The flashing protocol** **R C** was recovered from the binaries, then
confirmed on the wire flashing a 0404 from 8.04 to 8.04 and another from
4.03 to 8.04:

| Step | Request | Payload |
|---|---|---|
| Version | `0xC3 / 0x01` | 32-byte block |
| Start | `0xC3 / 0x04`, `wValue` = size >> 16, `wIndex` = size & 0xFFFF, `wLength` 8 | reply: u32 status (0 = ok), u32 part size (64) |
| Part × N | `0x43 / 0x05` | the image in order, ≤ part size; last part short (3,567 × 64 + 48) |
| Status after each part | `0xC3 / 0x00`, 4 bytes | u32, 0 = ok |
| Finish | `0xC3 / 0x06`, 4 bytes | reboots the box |

What to expect:

- **The first part takes about 0.9 s** (the box erasing). Every later part
  takes about 1.1 ms. The whole image goes in 5-6 s.
- **Finish reboots the box.** On 8.04 the request ends with a transfer
  error as the box leaves the bus; on 4.03 it completes. Both are normal.
  The box comes back as a new device about 0.3 s later.
- **A 0202 did not come back on its own** after its flash. It answered
  nothing until it was replugged.
- **Nothing else may talk to the box while it flashes.** That includes
  status polls.
- **The 0202's capture changed after the flash.** On 8.04 it starts with
  the family's all-zero packets, which 4.03 did not send.

---

## 12. Power, cables and operating systems

**Bus-powered boxes and bad cables.** **M** A 0204 with every LED
blinking together, and no software fault anywhere, turned out to be a
thin USB cable browning it out. When a bus-powered box (0202, 0204,
Tracker Pre) misbehaves for no software reason, swap the cable and the
port first.

**A 0202 that would not start.** **M** (2026-12-21) After a restart of the
computer its LED stayed off and every request timed out (`-110`), first with
the original ALSA driver, then with a patched one. It dropped off USB and came
back about every 138 s for more than an hour, on two ports, and unplugging it
for 12 minutes did not help. After it had run on another computer it worked
again here, on the same port and with both drivers. The cause is not known;
a bad contact or too little power fits best.

**Linux autosuspend hangs the firmware.** **M** With the kernel's audio
driver bound and nothing streaming, runtime PM suspended a Tracker Pre
after 2 s.

- **What happened on resume:** twice, the box never answered again
  (`-110` on every request, "device not accepting address", a reset loop
  that even a port power cycle did not break). Every LED stayed lit.
- **Only pulling the cable revived it.**
- **The fix:** a udev rule `ATTR{power/control}="on"` for the four
  product IDs, and holding the usbfs file open.

**PipeWire runs a node at the graph's rate.** **M** If a box's rate is
not in `clock.allowed-rates` (default `[ 48000 ]`), each cycle hands over
the graph's quantum. The box at 44.1 kHz then underruns and overruns about
a hundred packets a second, forever, with every wire counter healthy.
List all six rates.

**What plain ALSA gets wrong with these boxes.** **M** (December 2026, kernel
6.18.68, all four boxes through loopback cables, the original driver against
a patched one.) The patches are not in the kernel.

| | Boxes | Fault | Cure |
|---|---|---|---|
| 1 | 0202, Tracker Pre | after power-on the rate is never sent: the box stays at 44.1 kHz and every other rate is broken | set 44.1 kHz once when the driver binds |
| 2 | 0404 | 4-channel recording at 88.2 / 96 kHz is garbage: the 4-byte packet header is taken for sound | skip it by packet interval, not by rate |
| 3 | 0202, 0404, Tracker Pre | the desktop's volume slider does almost nothing ([§8](#8-the-control-surface)) | hide Feature Unit 4 |
| 4 | 0404, 0204 | the S/PDIF format switch writes the wrong selector; the 0204 shows digital controls it has no use for | a real switch for the 0404, none on the 0204 |
| 5 | all, seen on the Tracker Pre | the box can hang when it wakes from USB power saving | no autosuspend |
| 6 | 0202, Tracker Pre | audio starts less than 1 ms after a rate change and can turn into full-scale noise | wait 50 ms |
| 7 | 0204 | the rate is sent again when recording starts, and playback falls silent at 176.4 / 192 kHz ([§7](#7-isochronous-streaming)) | send it once for both directions |
| 8 | all | mixers show the sample rate as a volume slider | make it read-only |
| 9 | all | recording can open at another rate than the playback (next entry) | one rate for both directions |

Two faults stay with any driver, because the boxes cause them, both at 176.4
and 192 kHz only: the damage when the 0204 or 0404 plays and records at once,
and the 0202 or Tracker Pre falling silent when recording joins playback
([§7](#7-isochronous-streaming)).

**On plain ALSA, opening a desktop mixer can distort the music.** **M**
(2026-12-20) A box has one clock for both directions, but ALSA does not know
that and lets recording open at another rate than a running playback.

- **What happens:** the mixer's level meters start recording on every box.
  With all six rates allowed, PipeWire opened that at 44.1 kHz while 48 kHz
  was playing, and the box changed its clock under the music. Heard on a
  0404, and measured on it with the original driver (kernel 6.18.68): the
  1 kHz tone drops to 857 Hz with distortion only 3 dB below it. It stays
  like that after the recording ends. The 0202, 0204 and Tracker Pre change
  their rate the same way.
- **The cure** is in the driver: both directions of a box must run at one
  rate. With an ALSA patched that way, a 44.1 kHz request got 48 kHz on the
  0202, 0204 and Tracker Pre, and the 0404's sound stayed good.
- **Without the patch:** allow one rate only, or keep the mixer closed.

**Resets** **M**

| Action | Rate set before survives? | Firmware reinitialised? |
|---|---|---|
| Devnode remove + rescan | yes | no |
| USB port reset | yes | no |
| Physical replug (the 0404: its power switch) | no | **yes** |

- **There is no vendor reset request.**
- **A port reset only re-enumerates.** On the bus-powered boxes it makes
  the LEDs sweep, which looks like a reboot and is not.
- **Never call a port reset from the IOCTL handler.**
  `WdfUsbTargetDeviceResetPortSynchronously` with the device's own request
  outstanding bugchecks `0x10D WDF_VIOLATION`, and only sometimes, so a
  clean test run proves nothing.
- **A pipe-level reset is the safe cure** for a wedged iso stream (stop
  and restart the pipes).

**Kernel-side traps met on the way** **M**

- **`ExAllocatePool2(PagedPool, ...)` returns NULL.** The first parameter
  is a flags field; `PagedPool` (1) decodes as "use quota" only. A
  multi-interface device then fails to start with a misleading
  `INSUFFICIENT_RESOURCES`. Use `POOL_FLAG_PAGED`.
- **`ABORT_PIPE` on an endpoint the current alt does not configure** can
  pass a stale pipe handle into KMDF. Check that the pipe is valid first.

---

## 13. The vendor's software, taken apart

**Codenames.** **R** The INF names every model: 3F02 `EM8740 (MicroPod)`,
3F04 `EM8761 (HulaPod)`, 3F0A `EM8730 (MicroPre)`, and in the 2010 driver
only, 3F19 `EM8740A`, a MicroPod revision.

**The macOS control panel** (Qt; skins are XML, all four skins share one
string table) has one Objective-C mode class per family. **R** The 0404's
`HulaPodMode` matches its screenshot control for control: rate, sync
source, digital input status, output format, lock light and soft limit.
The panel supports eight models, four more than this project:

| Model | In this project |
|---|---|
| 0202, 0204, 0404, Tracker Pre | yes |
| 0406, 0808, 1214, Tracker Pre+ | no |

The Analog / S/PDIF / ADAT mode switches in the panel belong to the larger
models.

**The Windows driver has no hidden device commands.** **R** Its private KS
property set (`{F6D7C04D-C5C3-4181-9ED7-504ABE0CDDFF}`, declared on four
KS objects) was decompiled handler by handler:

| Ids | What they do |
|---|---|
| 0-6 | descriptor reads |
| 7 | a raw control request in either direction: the tunnel every device command goes through |
| `0x20` / `0x21` | claim and release |
| `0x10000`-`0x10002` | values stored in the driver's own context; nothing reaches the device |

The apps reach the driver only through that set and carry no protocol
knowledge of their own.

**The vendor's ASIO data file** has per-model options, and turns off its
resync request for two named host versions.

**The reference macOS driver** looks units up by `wExtensionCode`. Its
status-endpoint handler is `#if 0`'d out in favour of a 20 ms poll, and
its device reset is a stub. Most of its "HULA" API (phantom, pad, meters,
mixer) is FireWire code that was never implemented for USB.

---

## 14. Confirmed absent: stop looking

| Searched for | Result |
|---|---|
| A device-reset control request | none; re-enumeration is the only reset |
| Direct monitoring or metering units (`0xE305`, `0xE306`) | absent on every box; direct monitor is the front panel's |
| Programmable mixer crosspoints | `bmControls` all zero everywhere |
| Phantom power, pad, meters or mixer values over USB | not on this hardware (FireWire-era API) |
| A per-unit ID other than the serial | none; 448 vendor request shapes stall, every register is per-model |
| A way to read or set the S/PDIF input (coax / optical) | none; button only |
| Status interrupts on `0x83` | never fires |
| Firmware on the 2006 install CDs | none |
| Hidden commands in the vendor driver | none (decompiled) |

---

## 15. Still open

- **The 0204's EU 14 has eight selectors** (`0x01`..`0x08`) against the
  0404's five, on a box with no S/PDIF. Only `0x04` is understood.
- **EU 15 sel `0x01` on the 0404** is a constant `01` the vendor polls.
  Is it a capability flag or per-unit?
- **The 0204 at 192 kHz with Aux 3/4 selected** on the vendor's driver:
  do the phones carry silence or the line inputs? If the inputs, there is
  a hardware monitor path.
- **EP `0x83` on a 0404 S/PDIF lock change.** Every capture of it so far
  was a 0204.
- **The ~0.95 ms 44.1-family latency step.** It is the same under both
  poll modes, so not our packet pattern, but whether it is the box's or
  ours is not established.
- **A synced slave powered off and on during a session**, in the star
  wiring.
- **Why duplex at 176.4 / 192 kHz is damaged** on the 0204 and the 0404:
  firmware or hardware, and whether both boxes have the same cause.
  [§7](#7-isochronous-streaming)
- **Why the 0202 would not start** on 2026-12-21, LED off, until it had run on
  another computer. [§12](#12-power-cables-and-operating-systems)

---

## Rules this hardware taught us

1. **Judge a control only by an observable effect, tested both ways.** A
   `GET_CUR` round trip proves storage. An accepted `SET_CUR` proves
   nothing. Feature Unit 4 and EU 15 sel `0x01` both pass both checks and
   do nothing.
2. **When two states look identical, change the conditions until they
   must differ.** The sync source looked dead until the rates were
   mismatched.
3. **A STALL can mean the wrong length.** Sweep `wLength` 1 / 2 / 4
   before calling a control absent.
4. **Take values from the wire, names from the headers.** The AES byte is
   `03`, though the reference enum says `2`.
5. **When a register claims to mirror an LED, look at the LED.** That
   settled the lock bit in one A/B.
6. **Read the descriptor; never probe for a count.**
7. **A device-to-host request is not a safe request.** Never fuzz control
   transfers at real hardware, and keep bus-powered boxes away from
   kernel experiments.
8. **Vendor documentation describes the hardware, not the USB interface.**
   The 0204's block diagram promised headphone channels that only a
   captured command made audible.
9. **A/B against a reference in the same run.** One unanchored listen
   ("it was quiet") is not a measurement.

---

## Where the details live

| Topic | Document |
|---|---|
| Spec sheets, panels, jacks, manuals | [0202](Info%20-%20E-mu%200202%20USB.md), [0204](Info%20-%20E-mu%200204%20USB.md), [0404](Info%20-%20E-mu%200404%20USB.md), [Tracker Pre](Info%20-%20E-mu%20Tracker%20Pre%20USB.md) |
| Raw descriptor dumps | [0202](Dump%20-%20E-mu%200202%20USB.txt), [0204](Dump%20-%20E-mu%200204%20USB.txt), [0404](Dump%20-%20E-mu%200404%20USB.txt), [Tracker Pre](Dump%20-%20E-mu%20Tracker%20Pre%20USB.txt) |
| Topology diagrams | [0202](Topology%20-%20E-mu%200202%20USB.svg), [0204](Topology%20-%20E-mu%200204%20USB.svg), [0404](Topology%20-%20E-mu%200404%20USB.svg), [Tracker Pre](Topology%20-%20E-mu%20Tracker%20Pre%20USB.svg) |
| Every alt, every model | [all-device-alt-comparison.md](all-device-alt-comparison.md) |
| Units, selectors, captures, firmware, vendor packages | [emu-control-surface.md](emu-control-surface.md) |
| How ALSA drives these boxes (the April 2026 starting point; its own header lists what it got wrong) | [alsa-emu-usb-spec.md](alsa-emu-usb-spec.md) |
