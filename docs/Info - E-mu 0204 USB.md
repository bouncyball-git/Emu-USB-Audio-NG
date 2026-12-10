# Info — E-mu 0204 USB

PID `0x3F19` (model `EM8740A`). Released 2010 — the "advanced" successor to
the 2006 0202 USB. Same chassis dimensions and knob layout as the 0202, but
inside it's a different circuit: four independent AK4396 DACs, a separately-
addressable headphone path (Aux 3/4 routing), +5 V plug-in mic-bias on the
1/8" jack, and a Kensington security slot. Still 2-in but **2/4 out** because
of the dual-DAC headphone trick — channels 3-4 of the USB stream go to the
headphone amp's own dedicated DAC pair, not just a volume-attenuated mirror
of the line outs.

Sourced from the official *0204 USB Owner's Manual* (Revision A, ©2010 E-MU
Systems), cross-checked against a live USB descriptor dump
(`docs/Dump - E-mu 0204 USB.txt`).

---

## Quick summary

- **2 analog inputs / 4 analog outputs** (no digital I/O on the chassis).
- **Four separate AK4396 DACs** — Main L, Main R, Phones L, Phones R. The
  "4 out" claim is real: channels 3-4 are routed through their own physical
  DAC pair into the headphone amp.
- **Two AK5385 ADCs** (Left, Right) feeding USB record channels 1-2.
- **Class-A headphone amplifier**, independent of main outs, addressable as
  Aux 3-4 from the host (via the Headphone-Source panel control).
- **+5 VDC plug-in power** on the 1/8" mic jack for electret condensers.
- USB 2.0 Hi-Speed, **bus-powered** (500 mA from the host port; no DC
  adapter input).
- 24-bit @ up to 192 kHz, no sample-rate conversion.

## Front panel — controls only, no audio jacks except headphones

Going left → right across the front:

| # | Element | Type | Range / behaviour |
|---|---|---|---|
| 1 | Signal-level / clip LEDs (×2) | Green + red LED pair per input | Green = signal present; both off = too low; both on = clipping. Red latches at `0 dBFS` (the 0202 latches at the more conservative `-2.5 dBFS`) |
| 2 | L Gain knob | Pot | 0..+60 dB |
| 2 | R Gain knob | Pot | 0..+60 dB |
| 3 | Direct Monitor Level | **Endless rotary encoder** | Unity → off; **no end-stops**, may need >1 turn to traverse (the 0202 specifies a defined `-24 dB` to off range instead) |
| 4 | Direct Monitor on/off + mono/stereo | Push-button + 2 LEDs | First press: enable (stereo). Second press: sum L+R → mono. Third: off |
| 5 | Headphone jack | 1/4" TRS | Stereo headphone output. With a 2× 1/4" splitter cable, addressable as Aux 3/4 line outs (per manual page 23) |
| 6 | Headphone Level / Power | Pot with integral switch | Off-detent doubles as power switch |
| 7 | **Kensington security slot** | — | Added in the 2010 chassis update (the 0202 doesn't have one) |

## Rear panel — every jack, left to right

| # | Label silkscreen | Connector | Direction | Notes |
|---|---|---|---|---|
| 8 | `USB 2.0` | USB-B | — | USB 2.0 Hi-Speed; primary (and only) power source. **No DC adapter input** — bus-powered only |
| 9 | `Outputs R / L / Stereo` | 2× 1/4" TRS + 1× 1/8" stereo mini | Out | Main L/R unbalanced 1/4". The 1/8" stereo mini (silkscreened "Stereo") is a **parallel duplicate** of the 1/4" outs — meant for desktop-speaker connection. Same scheme as the 0202 |
| 10 | `R - Hi-Z / Line` | 1/4" TRS | In | Channel R input. Balanced socket, accepts balanced or unbalanced. Hi-Z mode for guitar/bass; line otherwise. **No mic preamp on this side** |
| 11 | `L - 1/8" Mic` | 1/8" mono mini | In | Electret-condenser mic input. **Provides +5 VDC plug-in power** (manual is explicit — the 0202's equivalent jack does not). Sums in parallel with the L combo (12) — connecting both at once mixes the two |
| 12 | `L - Hi-Z / Line / Mic` | Neutrik combo XLR + 1/4" TRS | In | XLR shell = mic preamp / balanced line. 1/4" centre = Hi-Z guitar/bass / unbalanced line. **No phantom power** |

Bottom panel: two ground-lift slide switches labeled `L-GND LIFT` /
`R-GND LIFT` (the 0202 labels these `A` / `B` — same function, different
labels).

## Internal signal-path summary

From the manual's Block Diagram (page 26):

```
                            ┌── AK5385 ADC ── USB record ch 1
   L combo (XLR/TRS)  ──┐   │
   L 1/8" electret mic ─┴── L preamp ─ Gain ─ Meter ─┘

                            ┌── AK5385 ADC ── USB record ch 2
   R 1/4" (Hi-Z/Line) ── R preamp ─ Gain ─ Meter ─┘

   USB Playback ch 1 ── AK4396 DAC ── Main L  (1/4" + 1/8" mirror)
   USB Playback ch 2 ── AK4396 DAC ── Main R  (1/4" + 1/8" mirror)

   USB Playback ch 3 ── AK4396 DAC ── Phones L  ┐
                                                 ├── Phones jack (front)
   USB Playback ch 4 ── AK4396 DAC ── Phones R  ┘   [Class-A amp, 60 dB,
                                                     22 Ω, 16 mW max]

   Headphone Source switch (panel control):
     Main Out 1/2  →  phones DACs receive a copy of channels 1/2
     Aux 3/4       →  phones DACs receive channels 3/4 separately
```

The four DACs are **physically distinct chips**, not pairs of a shared
converter. Channels 3-4 are routed through their own DAC pair (not just a
volume-attenuated mirror of 1-2), which is why software can run a different
mix to the headphones than to the line outs. **This is the 0204's defining
architectural feature** — the 0202 has a single shared CS4392 DAC, and the
Tracker Pre also uses a single shared CS4392, both tapped for line+phones.
Only the 0204 uses four independent DACs.

## USB → physical channel mapping

| USB channel | Goes to | Physical connector |
|---|---|---|
| Out 1 | Main L DAC | 1/4" L line out + 1/8" stereo mini (left half) |
| Out 2 | Main R DAC | 1/4" R line out + 1/8" stereo mini (right half) |
| Out 3 | Phones L DAC | Headphone jack TIP (when Headphone Source = Aux 3/4) |
| Out 4 | Phones R DAC | Headphone jack RING (when Headphone Source = Aux 3/4) |
| In 1 | L ADC | XLR/TRS combo + 1/8" electret-mic input (mixed at preamp) |
| In 2 | R ADC | R 1/4" TRS input |

When the Headphone Source panel control is on **Main Out 1/2** (default),
USB channels 3-4 don't go anywhere audible — the phones just monitor 1-2.
At 176.4 / 192 kHz the device drops to a 2-channel mode: USB out 3-4 are
disabled and the headphones always mirror Main Out (USB-bandwidth
limitation, not a topology one).

## What's NOT on the 0204

- **No +48 V phantom power** on the XLR. Only +5 V plug-in power on the
  1/8" mini. Large-diaphragm condenser mics need an external phantom supply
  or a different interface (the Tracker Pre is the only family member with
  real phantom).
- **No physical S/PDIF / Toslink** — neither on the rear nor as a hidden
  function inside the line-out jack. The 1/8" stereo mini next to the line
  outs is a **plain analog parallel duplicate** of the 1/4" outs, not an
  optical mini-Toslink.
- **No MIDI I/O.** The 0404 is the only family member with USB MIDIStreaming.
- **No external word-clock sync.** Internal-clock master only — matches
  `kDeviceCapabilities[].supports_multi_clock = false` in the engine.
- **No combo-jack switching** between mic / line / instrument signals. The L
  combo just splits the connector physically; both XLR and 1/4" go through
  the same mic/line preamp with the gain knob.
- **No DC adapter input** — bus-powered only (the Tracker Pre is the only
  family member with a 5 V DC adapter port).
- **No insert send/return loops** between preamp and ADC — that's a
  Tracker-Pre-only feature.

## Descriptor quirks

The 0204's UAC1 descriptor contains things the chassis doesn't actually
expose — likely leftovers from shared firmware ROM with the 0404:

- **Output Terminal ID 9, `wTerminalType = 0x0602`** ("Digital audio
  interface" — typically S/PDIF). There's **no physical jack for it** —
  audio routed to terminal 9 disappears into a void. **Do not surface
  S/PDIF as a destination in the panel UI for the 0204.**
  - The dump-tool's SVG topology diagram **will** show T9 with an arrow
    fed from EU 12 (it renders descriptor truth, not hardware truth).
    That's the firmware lying through the descriptor — same as how
    Windows Sound applet historically lists "S/PDIF Out" on a 0204.
    No tooling has the on-PCB knowledge to filter it; only this Info
    doc carries that fact.
  - Verified against rear panel (no coax, no TOSLINK on the 0204
    chassis) and the official manual block diagram (page 26 — only
    Main L / Main R / Phones L / Phones R analog DAC paths shown,
    nothing labelled S/PDIF).
  - Cause is almost certainly shared-firmware reuse with the 0404,
    which *does* have S/PDIF in/out jacks fed by the same EU 12 chain.
    E-MU stripped the physical transmitter from the 0204 PCB but
    didn't bother editing T9 out of the descriptor.
- **Three `EXTENSION_UNIT` entities** (IDs 12, 13, 14) chained together.
  Entity 12 selector 0x03 sets the sample rate, and entity 14 selector
  0x04 (2 bytes) is the Headphone Source switch — see
  [findings.md](findings.md). Entities 13 and 14 read back
  stable values but their selectors STALL on every standard request
  except a couple of GET_CUR readbacks; their function is not currently
  decoded.
- **Input Terminal ID 2 has `wTerminalType = 0x0601`** ("Analog
  connector" per UAC1) — not the more specific "Microphone" code
  (`0x0201`). This is consistent with the combo jack handling mic /
  line / instrument all through the same preamp.
- **No `FEATURE_UNIT` at all** — mute and volume are entirely software-
  side. The Tracker Pre, 0202 and 0404 declare one, but it does nothing
  (measured: it stores mute and volume and ignores both).
- AS interfaces: 16 active alts on the OUT side (iface 1) and 10 active
  alts on the IN side (iface 2), spanning the 6-rate × HS-3/HS-4 matrix.

## Audio / electrical specs (from manual)

| Parameter | Value |
|---|---|
| Sample rates | 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz from internal crystal (no SRC) |
| Bit depth | 24-bit I/O, 32-bit internal processing |
| Channels | 2 in / 4 out |
| ADC | AKM AK5385 — 113 dB SNR, THD+N -101.9 dB (0.0008%) |
| DAC (main + phones) | AKM AK4396, **four independent chips** — 117 dB SNR, THD+N -101.9 dB |
| Line-out frequency response | 0.00 / -0.01 dB (20 Hz–20 kHz) |
| Line-out stereo crosstalk | -111 dB |
| Combo input — input impedance | 1.5 kΩ (mic / line) ; 1 MΩ (Hi-Z mode) |
| Combo input — max level | +6.5 dBV (+8.7 dBu) |
| Combo input — EIN (150 Ω, unweighted) | -127 dBu |
| Combo input — gain range | 0..+60 dB |
| Headphone amp — type | Class-A power amplifier |
| Headphone amp — gain range | 60 dB |
| Headphone amp — max output power | 16 mW |
| Headphone amp — output impedance | 22 Ω |
| Headphone amp — SNR (A-wtd) | 117 dB |
| Headphone amp — THD+N (1 kHz, max gain, 300 Ω load) | -101.9 dB (0.0008%) |
| Phantom power | **none** |
| Plug-in power on 1/8" mic | **+5 VDC** |
| Clock jitter | < 100 ps RMS |
| Drivers shipped | ASIO2 + WDM (Windows), Apple CoreAudio (Mac up to 96 kHz) |
| Bus power draw | 500 mA from USB |
| Weight / size | 0.43 kg / 165 × 50.8 × 140 mm (same chassis as 0202) |

## Headline takeaway

The 0204 is the family's **dual-DAC unit** — what makes its "2/4" output
count real (rather than marketing) is that the headphone path has its own
pair of AK4396 DACs and its own routing selector in the panel, not a
shared converter or a tap of Main Out. That's the single most important
fact about the 0204 from a driver/UI perspective: channels 3-4 must be
exposed as a separately-addressable output pair. Beyond that, the 0204 is
a step up from the 0202 across the board — same chassis, but better DAC
chip (AK4396 vs CS4392), explicit +5 V mic bias, Kensington slot, and
proper L/R ground-lift labeling. Topologically and electrically, **0202
and 0204 are not the same circuit**. The descriptor's leftover S/PDIF
terminal (ID 9, `0x0602`) and its three chained EXTENSION_UNITs are
firmware-shared with the 0404 and should be ignored when building the
0204's UI surface.

## Sources

- *0204 USB Owner's Manual*, Revision A © 2010 E-MU Systems —
  see [PDF mirror](https://imagescdn.juno.co.uk/manual/414485-01U.pdf).
  Pages cited: 5 (intro + features), 12 (connection diagram),
  13 (front panel), 14 (rear panel), 16 (headphone source),
  21-22 (technical specifications), 26 (block diagram).
- B&H Photo product listing —
  [E-MU 0204 USB 2.0](https://www.bhphotovideo.com/c/product/751848-REG/E_MU_0204_USB_0204_USB_2_0.html).
- E-Mu 0204 USB Audio Interface Technical Specifications —
  [PDF datasheet](https://d1aeri3ty3izns.cloudfront.net/media/4/46363/download_46363.pdf).
- Head-Fi review (independent DAC architecture confirmation) —
  [E-MU 0204 USB: Damn, They've Done it Again!](https://www.head-fi.org/threads/e-mu-0204-usb-damn-theyve-done-it-again-and-for-129.532704/).
- Live descriptor dump: `docs/Dump - E-mu 0204 USB.txt`
  (entity-12 EU sample-rate readback, three EXTENSION_UNITs, no
  FEATURE_UNIT, 16/10 AS-alts).
