# Info — E-mu 0202 USB

PID `0x3F02`. The simplest unit in the E-mu USB family — strict 2-in / 2-out
stereo, a single shared DAC, no digital I/O, no MIDI, no Kensington slot,
no phantom power. Released 2006; predecessor of the 2010 0204 USB redesign,
which kept the same chassis dimensions but added the dual-DAC headphone
architecture, a Kensington slot, +5 V plug-in power on the 1/8" mic input,
and the higher-grade AK4396 DAC.

Sourced from the official *0202 USB 2.0 Owner's Manual* (Revision A, ©2006
E-MU Systems) and published Creative / E-MU spec sheets. **A real 0202
arrived on 2026-10-31** (serial `E-MU-6A-3F02-07DA0C0D-07DDA-8740T2A`); its
descriptors were dumped with `windows/tools/dumper/dump.exe`
([`Dump - E-mu 0202 USB.txt`](Dump%20-%20E-mu%200202%20USB.txt)) and are
cross-checked under *Descriptor quirks* below. Everything else here is
still the manual's word until a verification says otherwise.

---

## Quick summary

- **2 analog inputs / 2 analog outputs** — true stereo, no Aux 3-4 routing,
  no headphone-as-extra-pair trick.
- **One shared CS4392 DAC** feeds both the line outputs *and* the headphone
  amplifier. Headphone is a buffered tap of the same stereo pair the line
  outs carry — no separate phones DAC.
- **One AK5385A ADC pair** for the two analog inputs.
- **Class-A headphone amplifier**, 60 dB gain range, 22 Ω output, 16 mW max.
- USB 2.0 Hi-Speed, **bus-powered** (500 mA from the host port; no DC adapter
  input).
- 24-bit @ up to 192 kHz, no sample-rate conversion.

## Front panel — controls only, no audio jacks except headphones

Going left → right across the front:

| # | Element | Type | Range / behaviour |
|---|---|---|---|
| 1 | Signal-level / clip LEDs (×2) | Green + red LED pair per input | Green = signal present (`-12 dB` indicator); red **latches at `-2.5 dBFS`** — more conservative than the 0204, which only lights its red LED at full-scale `0 dBFS` |
| 2 | L Gain knob | Pot | 0..+60 dB |
| 2 | R Gain knob | Pot | 0..+60 dB |
| 3 | Direct Monitor Level | Endless rotary encoder | **`-24 dB` to off** — manual specifies a defined attenuation range, vs the 0204's "unity to off" with no end-stops |
| 4 | Direct Monitor on/off + mono/stereo | Push-button + 2 LEDs | Stereo → mono → off cycle (same as 0204) |
| 5 | Headphone jack | 1/4" TRS | Stereo headphone output. Mirrors Main L/R from the shared DAC |
| 6 | Headphone Level / Power | Pot with integral switch | Off-detent doubles as power switch |

**No Kensington security slot.** The 0204's 2010 chassis update added one;
the 0202 doesn't have it.

## Rear panel — every jack, left to right

| # | Label silkscreen | Connector | Direction | Notes |
|---|---|---|---|---|
| 7 | `USB` | USB-B 2.0 | — | USB 2.0 Hi-Speed; primary (and only) power source. **No DC adapter input** — bus-powered only |
| 8 | `Outputs R / L / 1 Main` | 2× 1/4" TRS + 1× 1/8" stereo mini | Out | Main L/R unbalanced 1/4". The 1/8" stereo mini (silkscreened "1 Main") is a **parallel duplicate** of the 1/4" outs — meant for desktop-speaker connection. Same scheme as 0204 |
| 9 | `R - Hi-Z / Line` | 1/4" TRS | In | Channel R input. Balanced socket, accepts balanced or unbalanced. Hi-Z mode for guitar/bass; line otherwise. **No mic preamp on this side** |
| 10 | `L - Mic` (1/8") | 1/8" mono mini | In | Mic input. Manual: "connect microphones with 1/8" plugs to this jack." **The 0202 manual is silent on whether this provides plug-in power** — the 0204 explicitly upgrades this to provide +5 VDC for electret condensers. Treat the 0202's 1/8" jack as plain mic-level only unless verified on hardware |
| 11 | `L - Hi-Z / Line / Mic` | Neutrik combo XLR + 1/4" TRS | In | XLR shell = mic preamp / balanced line. 1/4" centre = Hi-Z guitar/bass / unbalanced line. **No phantom power** — explicitly confirmed by the spec sheet |

Bottom panel: two ground-lift slide switches, labeled `A-GND LIFT` and
`B-GND LIFT` (the 0204 relabels these `L-GND LIFT` / `R-GND LIFT` — same
function, different labels).

## Internal signal-path summary

```
                              ┌─ AK5385A ADC ─ USB record ch 1
   L combo (XLR/TRS)  ──┐     │
   L 1/8" mic         ──┴── L preamp ─ Gain ─ Meter ─┘

                              ┌─ AK5385A ADC ─ USB record ch 2
   R 1/4" (Hi-Z/Line) ── R preamp ─ Gain ─ Meter ─┘

   USB Playback ch 1 ──┐
                       ├── (CS4392 DAC, shared) ──┬── Main L (1/4")
   USB Playback ch 2 ──┘                          ├── Main L mirror (1/8" left)
                                                  ├── Phones L (front)
                                                  │
                                                  ├── Main R (1/4")
                                                  ├── Main R mirror (1/8" right)
                                                  └── Phones R (front)
```

This is the key architectural difference from the 0204: **a single CS4392
DAC chip** carries both the main outputs and the headphone amp, with the
headphone-level pot acting as an analog attenuator after the shared DAC.
The 0204 splits this into four independent AK4396 DACs (Main L/R + Phones
L/R) so software can drive a different mix to the headphones than to the
line outs.

## USB → physical channel mapping

| USB channel | Goes to | Physical connector |
|---|---|---|
| Out 1 | shared DAC (left half) | 1/4" L line out + 1/8" stereo mini (left) + headphone TIP |
| Out 2 | shared DAC (right half) | 1/4" R line out + 1/8" stereo mini (right) + headphone RING |
| In 1 | L ADC | XLR/TRS combo + 1/8" L mic input (mixed at the preamp) |
| In 2 | R ADC | R 1/4" TRS input |

The headphone jack is **always** a copy of Main Out 1-2 — there is no
software-selectable Aux 3/4 routing on the 0202 (unlike the 0204, which
exposes the Headphone-Source selector in the panel).

## What's NOT on the 0202

- **No 4-channel output mode.** Strictly 2-channel at the descriptor level —
  no headphone-as-extra-pair trick. The 0204 advertises 4 channels because
  its dual-DAC architecture lets the host send a different mix to the
  phones; the 0202's shared DAC physically can't.
- **No phantom +48 V** on the XLR. Only the Tracker Pre has it.
- **No `0x0602` digital-audio terminal** in the descriptor (measured
  2026-10-31: no S/PDIF terminal at all), and no physical S/PDIF jack on
  the chassis.
- **No MIDI I/O.** Only the 0404 has USB MIDIStreaming.
- **No DC adapter input.** Bus-powered only — the Tracker Pre is the only
  family member with an optional 5 V DC adapter port.
- **No insert send/return loops** between preamp and ADC — that's a
  Tracker-Pre-only feature.
- **No external word-clock sync.** Internal-clock master only.
- **No Kensington security slot** on the front panel.

## Descriptor quirks (measured 2026-10-31)

**The 0202's descriptors are the Tracker Pre's, byte for byte**, apart
from power. Every interface, alt setting, endpoint, terminal and unit
matches [`Dump - E-mu Tracker Pre USB.txt`](Dump%20-%20E-mu%20Tracker%20Pre%20USB.txt):

- **Power is the one difference.** `bMaxPower` is **450 mA**, where the
  Tracker Pre declares 500 mA and the manual says 500. Both declare
  `bmAttributes` `0x80`, bus-powered (the Tracker Pre's DC jack does not
  show in its descriptor). `GET_STATUS` reports self-powered = 0.
- **One EXTENSION_UNIT only** — entity 12 (`wExtensionCode=0xE301`), the
  sample-rate unit, 2 channels, selectors 0x01..0x03, as on the Tracker
  Pre. Selector 0x03 (the rate id) read 1 = 48 kHz at the dump.
- **FEATURE_UNIT 4** is declared as on the Tracker Pre; whether it does
  anything is verification topic 4 (on the Tracker Pre and the 0404 it
  does nothing).
- **11 alts per direction**: alts 1–10 the family's 2-channel 24-bit
  ladder (44.1 / 48 / 88.2 / 96 on both HS-4 and HS-3, 176.4 / 192 HS-3
  only), and **alt 11 a duplicate 48 kHz HS-4** — the Tracker Pre's
  firmware oddity, here too. `wMaxPacketSize` 274 / 142 / 298 / 154 /
  538 / 274 / 586 / 298 / 538 / 586 for alts 1–10, identical to the
  Tracker Pre and the 0404.
- **No 4-channel alts, no 16-bit alts, no S/PDIF terminal, no MIDI
  interface** (3 interfaces).
- The interrupt endpoint `0x83` (`mps=2`, `bInterval=10`) is declared, as
  on every family member.
- **The serial string is intact** — unlike the 0204's and the Tracker
  Pre's, which are erased — so Windows names the box by its serial and
  its identity does not move between USB ports.

## Firmware (measured 2026-10-31)

The vendor firmware block (`engine/emusbk_fwinfo.h`, request 0xC3/0x01)
reads **4.03, built 13.07.2006** — raw
`00 00 00 00 ED 0C 03 04 01 00 …` (the rest 00). The same version and date
the third 0404 shipped with before it was flashed to 8.04.

**Flashed to 8.04 the same day** with the panel's *Update firmware…*
(E-MU's image in [`firmware/`](../firmware/), which lists the 0202 among
its targets). It now reads **8.04, built 19.11.2007** - the same 32 bytes
as the 0404's and the Tracker Pre's 8.04. Its descriptors are unchanged;
on the 0.5 ms alts its capture now starts with two all-zero packets (the
family's documented startup form), which 4.03 did not send. **It did not
come back by itself after the flash**: it re-enumerated but answered no
request until it was unplugged and plugged in again. The updater's wait
is now bounded at 20 s and says so (`windows/panel/emusbk_fwflash.cpp`).
**The same on Linux (2026-12-23), twice:** Finish ends with -71 as the box
leaves the bus, it re-enumerates within the same second with its
descriptors and strings intact, and then its alt setting times out
(-110, then -71) until it is replugged - the re-enumeration's own bus
reset does not clear it. The 0404 and the Tracker Pre, flashed the same
way the same day, were back and running within the same second. The
Linux service asks a returning box for its firmware version first and,
if it does not answer, asks for the replug at once.
8.04's changelog, for this box: 176.4 / 192 kHz no longer stored across a
power cycle, and the unified version numbers (its S/PDIF fix does not
apply).

## Verified on the unit (2026-10-31)

Run with Line Out L/R cabled to Inputs L/R, gain knobs down (the loop
measures +0.5 dB end to end).

- **Streaming**, engine only (`windows/tools/smoke/emusbk_stream.exe`):
  alts 1-10 clean in both directions, valid feedback on every playback
  alt. The **HS-3 4-byte capture prefix is present** (4 bytes on every
  0.5 ms packet, every word checked), as on the rest of the family.
- **Duplex: no 0204 fault.** 0.5 ms playback against capture at 44.1 kHz
  for 3 minutes (the 0204's failing form) at 99.98 % of the expected
  frames, zero errors; clean at 88.2 kHz, on the reversed form, on the
  1 ms alts and at 176.4 / 192 kHz. Once only - the first 60 s run at
  176.4 kHz duplex - two capture packets had a prefix word other than
  their length; four later runs (6 minutes) had none.
- **The first capture URB after a rate change fails with error 31**, as on
  the Tracker Pre; the engine treats it as a start transient.
- **Feature Unit 4 is vestigial**: master mute and -40 dB on either
  channel were accepted and read back, and the looped-back level did not
  move by 0.01 dB. There is no clock-source unit.
- **Channel order** correct (L and R played 6 dB apart came back 6 dB
  apart on the same inputs).
- **Latency** (`asiohost --loopback --lb-separate`): the Tracker Pre's
  residual at every rate within a few frames, and the same +2 ms on the
  1 ms poll; the contract now gives the 0202 the Tracker Pre's rows
  (`EmuDeviceResidualFrames`, `EmuDeviceDacFrames`; ASIO 1.0.2.115), and
  the unreported share measures -4..+6 frames. Before, it reported none
  of the box's own delay and recordings landed 1-4 ms late.
- **Through the hub**: Mixer Out → the 0202 → cable → the hub's capture of
  it → a virtual's input arrived at the predicted level; a host opening
  the 0202's own entry takes it from the hub (rule A), and the hub's
  route returns when the host closes.

## Differences vs 0204 (its 2010 successor)

| Aspect | 0202 USB (2006) | 0204 USB (2010) |
|---|---|---|
| Output channel count | **2 out** | 4 out (2 line + 2 headphone via dual DAC) |
| DAC architecture | **One CS4392 shared** by line outs + headphone amp | **Four separate AK4396 DACs** (Main L, Main R, Phones L, Phones R) |
| Headphone routing | Always mirrors Main Out | Selectable: Main Out 1/2 or Aux 3/4 (via panel) |
| ADC chip | AK5385A | AK5385 |
| Clip LED threshold | `-2.5 dBFS` | `0 dBFS` |
| Direct Monitor Level | `-24 dB` to off (defined range) | unity to off (no end-stops) |
| 1/8" mic +5 V plug-in power | manual silent — not advertised | explicitly +5 VDC |
| Kensington security slot | — | yes |
| Ground-lift switch labels | `A` / `B` | `L` / `R` |
| Bus-power requirement | 500 mA by the manual; the descriptor declares 450 mA | 500 mA (same) |
| Form factor / weight | 165 × 50.8 × 140 mm, 0.43 kg | identical |

## Audio / electrical specs (from manual)

| Parameter | Value |
|---|---|
| Sample rates | 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz from internal crystal (no SRC) |
| Bit depth | 24-bit I/O, 32-bit internal processing |
| Channels | 2 in / 2 out |
| ADC | AKM AK5385A — 113 dB SNR, THD+N -103 dB (0.0007%) |
| DAC | Cirrus Logic CS4392, **shared between line out and headphone amp** |
| Line-out SNR (A-wtd) | 112 dB |
| Line-out THD+N (1 kHz @ -1 dBFS) | -98 dB (0.0013%) |
| Stereo crosstalk | < -110 dB |
| Combo input — input impedance | 2.5 kΩ (mic / line) ; 1 MΩ (Hi-Z mode) |
| Combo input — max level | +6.6 dBV (+8.8 dBu) |
| Combo input — EIN (150 Ω, unweighted) | -127 dBu |
| Combo input — gain range | 0..+60 dB |
| Hi-Z/Line input — max level | +12 dBV (14.2 dBu) |
| Hi-Z/Line input — SNR | 113 dB (A-wtd) |
| Headphone amp — type | Class-A power amplifier |
| Headphone amp — gain range | 60 dB |
| Headphone amp — max output power | 16 mW |
| Headphone amp — output impedance | 22 Ω |
| Headphone amp — SNR (A-wtd) | 108 dB |
| Headphone amp — dynamic range | 110 dB |
| Headphone amp — THD+N (1 kHz, max gain, 300 Ω load) | -98 dB (0.0013%) |
| Phantom power | **none** |
| Clock jitter | < 500 ps RMS in PLL mode |
| Drivers shipped | ASIO2 + WDM/MME (Windows XP / x64); **no Mac driver in 2006 manual** |
| Bus power draw | 500 mA from USB |
| Weight / size | 0.43 kg / 165 × 50.8 × 140 mm (same as 0204) |

## Headline takeaway

The 0202 is the family's entry-level box — **strict stereo, single shared
DAC, no Kensington slot, no phantom, no insert loops, no plug-in power on
the 1/8" mic input**. Engineering-wise it's the cleanest "just a 2/2 audio
interface" in the family: nothing fancy in the topology beyond the combo
input + ground-lift, all the way through to a single CS4392 D/A that drives
both the line outs and the headphone amp. The 0204 is its functional
successor with the **dual-DAC trick** (which is what bumps it from "2/2"
to "2/4"), the Kensington slot, the +5 V mic bias, and the higher-grade
AK4396 DAC. Topologically and electrically, **0202 and 0204 are not the
same circuit** — they share a chassis and a knob layout but differ in the
DAC chip, the headphone path architecture, and the front-panel meter
thresholds.

## Source

- *0202 USB 2.0 Owner's Manual*, Revision A © 2006 E-MU Systems —
  see [PDF mirror](https://www.strumentimusicali.net/manuali/EMU_0202USB_en.pdf).
  Pages cited: 5 (intro), 8 (connection diagram), 9 (front panel),
  10 (rear panel), 12 (direct monitoring), 31-32 (technical specifications).
- B&H Photo product listing —
  [E-MU 0202 USB 2.0](https://www.bhphotovideo.com/c/product/478838-REG/E_MU_24_56059_0202_USB_2_0_USB.html).
- Creative Worldwide Support listing —
  [E-MU 0202 USB](https://support.creative.com/Products/ProductDetails.aspx?prodID=15186&prodName=E-MU+0202+USB).
- ManualsLib mirror —
  [E-MU 202 (0202) Owner's Manual](https://www.manualslib.com/manual/739292/E-Mu-202.html).
- ixbtlabs review —
  [E-MU 0202 USB 2.0 Audio Interface](http://ixbtlabs.com/articles2/proaudio/emu-0202.html).
