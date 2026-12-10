# Info — E-mu 0404 USB

PID `0x3F04` (model `EM8761`). Released 2006 — the family's "studio
reference" unit. The only member with **real digital I/O** (S/PDIF in/out,
both coaxial and optical), **USB MIDI**, **+48 V phantom** on both XLR
inputs, **balanced line outputs**, **switchable analog soft-limiter**, a
**direct-monitor S/PDIF route**, and **AC-3 / DTS passthrough**. Also the
only family member that's **not bus-powered** — it ships with a 5 VDC
adapter and won't run without one.

Sourced from the official *0404 USB 2.0 Owner's Manual* (Revision D,
©2006 E-MU Systems), cross-checked against a live USB descriptor dump
(`docs/Dump - E-mu 0404 USB.txt`).

---

## Quick summary

- **2 analog inputs / 2 analog outputs + S/PDIF stereo in/out** — total 4 in
  and 4 out at the USB level (analog 1-2 + S/PDIF 3-4 in each direction).
  Drops to 2 in / 2 out at 176.4 / 192 kHz.
- **Two AKM AK5385A ADCs** (one per analog input) feeding USB record 1-2.
- **One AKM AK4396 DAC** (stereo, shared between line outs and the
  headphone amp) — same shared-DAC scheme as the 0202 / Tracker Pre, but
  using AK4396 (the chip the 0204 uses four of). USB channels 3-4 are
  routed to **S/PDIF**, not to a separate analog DAC.
- **Strict orthogonal channel routing — verified experimentally:**
  in 4-ch mode, USB ch 1-2 → analog only and ch 3-4 → S/PDIF only,
  with no cross-mirroring. In 2-ch mode, S/PDIF is silent entirely
  (no host-audio mirror). To send host audio to S/PDIF you **must**
  use 4-ch mode.
- **Class-A headphone amplifier**, mirrors Main L/R via shared DAC.
- **+48 V phantom power** on both XLR inputs (global front-panel switch).
- **Switchable analog soft-limiter** at -12 dBFS (5 dB max compression).
- **USB MIDI** (1 in / 1 out via 5-pin DIN, MIDIStreaming class). MIDI
  is disabled at 176.4 / 192 kHz.
- USB 2.0 Hi-Speed, **self-powered** via supplied 5 VDC adapter — no
  bus-power option.
- 24-bit @ up to 192 kHz, no sample-rate conversion.
- AC-3 / DTS passthrough via S/PDIF for 5.1 surround DVD playback —
  uses dedicated 16-bit OUT alts (17, 18) that are **strictly
  passthrough-only** (verified: linear PCM on those alts produces
  silence + the top-panel "AC-3 mode" LED indicator).

## Top panel — controls + indicators (no audio jacks)

The 0404's controls and indicators all live on the **top** of the chassis
(the surface facing the user when the unit sits on a desk), not on the
front face. The only thing on the front face is the headphone jack
(see Rear panel section). The manual labels twelve numbered control
areas on the top:

| # | Element | Type | Range / behaviour |
|---|---|---|---|
| 1 | MIDI In/Out activity LEDs | 2× LED | Light when MIDI data flows |
| 2 | Direct Monitor Level | Endless rotary encoder | Full level → off |
| 3 | Direct Monitor Output switch + LEDs | Push-button + 3 LEDs | Cycles **Main → S/PDIF → Off**. Sends the input mix to either the analog Main outputs *or* the S/PDIF outputs — unique in the family (others can only direct-monitor to Main) |
| 4 | Mono switch (Direct Monitor) | Push-button + LED | Sums L+R direct monitor channels to mono |
| 5 | Main Output Level | Pot | Attenuates the analog Main outs |
| 6 | Sync Status indicators | Int / Ext LEDs | Shows current clock source. Ext LED **flashes** when external sync is configured but no valid signal is present |
| 7 | Soft Limit LEDs | 2× LED (one per channel) | Light when the analog soft limiter (front-end, software-enabled) is actively reducing gain on a channel |
| 8 | Signal-level / clip indicators | **4-LED ladder per channel** (`-18 / -12 / -6 / -3 dB` + Clip) | Fuller meter than the 0202 / 0204 / Tracker Pre, which have only 2 LEDs per channel |
| 9 | Input Gain knobs (×2) | Pot | **0..+65 dB** per channel (the 0202 / 0204 / Tracker Pre go to +60 dB) |
| 10 | 48V On switch + LED | Push-button + LED | **Global +48 V phantom power** to both XLR inputs |
| 11 | S/PDIF Mode button | Push-button + Coax/Optical LEDs | Selects whether the **S/PDIF input** comes from coax or optical. **Both outputs are always active simultaneously** |
| 12 | Headphone Level | Pot | Attenuates the headphone amp output (analog post-DAC, like the 0202) |

Plus a **Power On** LED (green) on the top panel and the **Headphone jack**
(1/4" TRS) on the front face of the chassis.

**Sync LED behaviour (verified 2026-05-07):** with no S/PDIF input plugged
in, `Int` is steady red (internal clock active) and `Ext` blinks slowly
(no external lock). `Int` shows the selected source and `Ext` shows lock;
they are independent. No register mirrors the `Ext` LED: lock is derived
from the detected input rate and the box's own rate (see *S/PDIF and
clocking* in [findings.md](findings.md)).

**No Kensington security slot** on the 0404 (the 0204 added one in 2010).

## Rear panel — every jack, going across

The 0404's rear panel has **two distinct halves** — analog/digital I/O on
the left, MIDI/power/USB on the right. Going left → right:

| Label silkscreen | Connector | Direction | Notes |
|---|---|---|---|
| `A - Hi-Z / Line / Mic` | Neutrik combo XLR + 1/4" TRS | In | XLR shell = mic preamp / balanced line (phantom-capable). 1/4" centre = Hi-Z guitar/bass / unbalanced line |
| `B - Hi-Z / Line / Mic` | Neutrik combo XLR + 1/4" TRS | In | Same as A — **both channels have full mic preamps** (unlike the 0204, which only has a mic preamp on the L combo) |
| `S/PDIF In` | RCA coaxial | In | Stereo 2-ch digital. Selectable in pair with the optical input via the front-panel S/PDIF Mode button |
| `S/PDIF Out` | RCA coaxial | Out | Stereo 2-ch digital. **Always active simultaneously with the optical out** |
| `S/PDIF In` | Toslink optical | In | Same data as the coax in — front panel selects which one is used as the input |
| `S/PDIF Out` | Toslink optical | Out | Always active in parallel with coax out |
| Headphone | 1/4" TRS (front panel — listed for completeness) | Out | Stereo, controlled by headphone-level knob |
| `Outputs L / R / 1 Main` | 2× 1/4" TRS + 1× 1/8" stereo mini | Out | **Balanced 1/4" outputs** (auto-detect: pro +12 dBV balanced / consumer +6 dBV unbalanced). 1/8" mini is a parallel duplicate for desktop speakers |
| `MIDI In / MIDI Out` | 2× 5-pin DIN | In/Out | Standard 31.25 kbaud MIDI. Disabled at 176.4 / 192 kHz |
| `Power Off / On` | Slide switch | — | Hardware power switch (the 0202 / 0204 / Tracker Pre put power on the headphone-level pot's off-detent instead) |
| `USB 2.0` | USB-B | — | USB 2.0 Hi-Speed. Does **not** power the unit |
| `5 VDC` | DC barrel jack | — | **Required external power input.** Universal adapter shipped with the unit. The 0404 will not run without it (the Tracker Pre's DC jack is optional; the 0202 and 0204 don't have one at all) |

Bottom panel: two ground-lift slide switches labeled `A-GND LIFT` /
`B-GND LIFT` (same convention as the 0202 — the 0204 uses `L` / `R`).

## Internal signal-path summary

```
   A combo (XLR/TRS) ── A preamp ─ Gain ─ Soft Limit ─ Meter ─ AK5385A ADC ── USB rec ch 1
   B combo (XLR/TRS) ── B preamp ─ Gain ─ Soft Limit ─ Meter ─ AK5385A ADC ── USB rec ch 2

   S/PDIF in (coax)  ──┐
                       ├── (front-panel selector) ──────────── USB rec ch 3 / 4
   S/PDIF in (optical)─┘

   USB Playback ch 1 ──┐
                       ├── AK4396 DAC (stereo, shared) ──┬── Main L (1/4" balanced)
   USB Playback ch 2 ──┘                                  ├── Main L mirror (1/8" mini left)
                                                          ├── Headphone L (front panel)
                                                          │
                                                          ├── Main R (1/4" balanced)
                                                          ├── Main R mirror (1/8" mini right)
                                                          └── Headphone R (front panel)

   USB Playback ch 3 ──┬── S/PDIF out coax    (always active in parallel)
                       └── S/PDIF out optical (always active in parallel)
   USB Playback ch 4 ──┘  Active only in 4-channel streaming mode.
                          In 2-channel mode the firmware feeds null
                          subframes to the S/PDIF transmitter, so
                          S/PDIF output is silent regardless of what
                          channels 1-2 are doing.

   Direct Monitor (front-panel button, "S/PDIF" mode):
       analog inputs A/B ── (preamps) ──── S/PDIF out  (hardware passthrough)
   Independent of USB streaming. Routes input directly to S/PDIF without
   going through the host. Useful as an analog→digital live converter.
```

The **shared AK4396** carries both Main L/R and the headphone amp — the
same scheme as the 0202 (which uses CS4392) and the Tracker Pre (also
CS4392). Only the 0204 splits the headphone path into its own dedicated
DAC pair. The 0404's "4-out" claim comes from S/PDIF being two more USB
channels (3 and 4), not from a second analog DAC pair.

## USB → physical channel mapping

| USB channel | Goes to | Physical connector |
|---|---|---|
| Out 1 | shared DAC (left half) | 1/4" L line out + 1/8" stereo mini (left) + headphone TIP |
| Out 2 | shared DAC (right half) | 1/4" R line out + 1/8" stereo mini (right) + headphone RING |
| Out 3 | S/PDIF (left subframe) — **only when streaming in 4-ch mode** | Coax S/PDIF Out **and** optical S/PDIF Out (always parallel) |
| Out 4 | S/PDIF (right subframe) — **only when streaming in 4-ch mode** | Same — both digital outputs always active |
| In 1 | A ADC | A combo XLR/TRS (mic / line / Hi-Z) |
| In 2 | B ADC | B combo XLR/TRS (mic / line / Hi-Z) |
| In 3 | S/PDIF (left subframe) | Coax **or** optical S/PDIF In (selected by front-panel S/PDIF Mode button) |
| In 4 | S/PDIF (right subframe) | Same — input is one or the other, not both |

In **2-channel streaming mode** (alts 1-10 on iface 1), USB channels 3-4
don't exist on the wire and S/PDIF receives null subframes — silent.
The firmware does **not** mirror channels 1-2 to S/PDIF as a fallback.

At 176.4 / 192 kHz the device drops to **2 in / 2 out** (analog only).
S/PDIF output is therefore silent at those rates regardless of channel
mode (no 4-ch alts exist above 96 kHz). Direct monitoring and MIDI are
also disabled at 176.4 / 192 kHz.

### Verified routing behaviour (experimental)

Confirmed 2026-05-06 with `windows/tools/test-routing/test-routing.exe`,
which streams a different sine frequency on each USB channel (1 kHz,
2 kHz, 3 kHz, 4 kHz) and we capture the S/PDIF output into an RME
interface for spectral analysis:

| Mode (alt) | analog Main L | analog Main R | S/PDIF L | S/PDIF R |
|---|---|---|---|---|
| 2-ch (alt 3) | 1 kHz (USB ch 1) | 2 kHz (USB ch 2) | **silent** | **silent** |
| 4-ch (alt 13) | 1 kHz (USB ch 1) | 2 kHz (USB ch 2) | **3 kHz (USB ch 3)** | **4 kHz (USB ch 4)** |

The 4-ch mode capture showed a clean 3 kHz peak on S/PDIF L and a clean
4 kHz peak on S/PDIF R, with **no detectable bleed** of 1 kHz or 2 kHz
into the digital output (noise floor below -120 dB across the spectrum).
So the EU 15 stage that feeds the AC topology's three audio output
terminals (Speaker / Headphones / S/PDIF) splits the 4-channel input
strictly: ch 1-2 to the analog terminals (8/7) and ch 3-4 to the
digital terminal (9), with no cross-mirroring in either direction.

## What's NOT on the 0404

- **No bus-power option.** The 5 VDC adapter is required — there's no
  fallback to USB power. The 0202, 0204, and Tracker Pre all run on bus
  power (Tracker Pre has an *optional* DC adapter port).
- **No Kensington security slot.** The 0204 (2010) added this; the 0404
  predates that revision.
- **No headphone Aux 3-4 routing.** The headphones always mirror Main
  L/R via the shared DAC — there's no "drive a different mix to phones"
  Aux mode like the 0204 has, because there's no dedicated phones DAC.
- **No 1/8" stereo mic input** (no electret-condenser mini jack like
  the 0202 / 0204 / Tracker Pre). The 0404 is XLR / TRS only.
- **No insert send/return loops** between preamp and ADC — only the
  Tracker Pre has those.
- **No external word-clock sync via dedicated BNC** — sample-rate sync to
  external gear goes through S/PDIF only (44.1 / 48 / 88.2 / 96 kHz; the
  digital input is unavailable at 176.4 / 192 kHz).

## Descriptor quirks

- **Four `EXTENSION_UNIT` entities** chained at the AC level — IDs 14
  (`0xE303`), 12 (`0xE301` — ALSA-known sample-rate selector), 13
  (`0xE302`), 15 (`0xE304`). Decoded:
  - **Entity 12, selector 0x03** — rate-ID set (the same protocol
    family-wide). Selectors 0x01 / 0x02 accept and store the byte
    *without changing the clock*, which cost this project months.
  - **Entity 14** — the S/PDIF input status: `GET_CUR` selector **0x01**
    (and 0x02) returns the detected incoming rate as a uint32 LE in Hz,
    whether or not the box is locked. Selector **0x03** reads `01` in
    every state; it is **not** a lock bit. Lock is derived: a detected
    rate that matches the box's own rate.
  - **Entity 13, selector 0x02** — the sync source: `00` Internal, `01`
    External (captured from the vendor's driver).
  - **Entity 15** — device options: selector 0x03 is the soft limiter.
    It is the terminal-facing unit (sources Output Terminals 8 / 7 / 9).

  Everything about these units, measured and captured, is in
  [findings.md](findings.md) and [emu-control-surface.md](emu-control-surface.md).
- **Two unique 16-bit OUT alts** — alt 17 (16-bit / 44.1 kHz / HS-4)
  and alt 18 (16-bit / 48 kHz / HS-4). Verified 2026-05-06 with
  `windows/tools/test-16bit/test-16bit.exe` to be **strictly AC-3 / DTS
  passthrough** — sending linear PCM produces silence on both analog
  and S/PDIF outputs, and the front-panel `Direct Monitor` and
  `S/PDIF` LEDs both go dark (per the manual page 47, that's the
  firmware's "AC-3 mode active, no valid bitstream detected"
  indicator). The panel UI must **not** expose these alts as a 16-bit
  playback option. They're only useful when the host ships properly
  IEC-61937-framed AC-3 / DTS bitstreams.
- **Real `0x0602` digital terminals — both directions, both physical.**
  Input Terminal ID 3 (`0x0602`, 2-ch) is S/PDIF IN; Output Terminal ID
  9 (`0x0602`, fed from EU 15) is S/PDIF OUT. Unlike the 0204, where
  the `0x0602` output terminal is firmware-only with no jack, the 0404's
  digital terminals are wired to actual coax+optical connectors — the
  panel UI **should** surface S/PDIF as a real I/O option for this unit.
- **`FEATURE_UNIT` (ID 4)** — Mute master + Volume per-channel ×4
  (one for each USB Streaming input channel). **Vestigial**: it accepts and
  reads back every value and changes nothing (measured A/B). The Tracker
  Pre also has one (2 channels); the 0204 has none.
- **Two `MIXER_UNIT` entities** (IDs 11 and 5) — more complex internal
  routing than the rest of the family. Mixer 11 sums the FEATURE_UNIT
  output (4) with EU 14 (mic/line preamp output); Mixer 5 sums the
  same plus Input Terminal 2 (analog inputs).
- **Four interfaces total** (`bNumInterfaces=4`):
  - Iface 0: AudioControl (interrupt EP for status/feedback)
  - Iface 1: AudioStreaming OUT — **18 active alts** (highest count in
    the family)
  - Iface 2: AudioStreaming IN — **16 active alts**
  - Iface 3: **MIDIStreaming** (subclass `0x03`, bulk EPs `0x05` OUT and
    `0x85` IN). The 0404 is the **only** family member with USB MIDI.
- **Self-powered**: descriptor `bmAttributes=0xC0`, `bMaxPower=1` (= 2 mA
  token), and `GET_STATUS` returns `0x0001` (self-powered bit set). The
  0202 / 0204 / Tracker Pre report bus-powered (`bmAttributes=0x80`), with
  `bMaxPower=250` (500 mA; the 0202 declares 225, 450 mA).

## Audio / electrical specs (from manual)

| Parameter | Value |
|---|---|
| Sample rates | 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz from internal crystal (no SRC) |
| Bit depth | 24-bit I/O, 32-bit internal processing |
| Channels | **4 in / 4 out** (44.1-96 kHz); 2 in / 2 out (176.4-192 kHz) |
| ADC | AKM **AK5385A** — same chip as the 0202 / Tracker Pre |
| DAC | AKM **AK4396** stereo, **shared between line out and headphone amp** — same chip family as the 0204 (which uses four of them independently) |
| Line-out type | **Balanced**, AC-coupled, 2-pole low-pass differential filter |
| Line-out level (auto-detect) | Pro: +12 dBV max balanced ; Consumer: +6 dBV max unbalanced |
| Line-out SNR (A-wtd) | 117 dB |
| Line-out THD+N (1 kHz @ -1 dBFS) | -100 dB (0.001%) |
| Line-out stereo crosstalk | -114.5 dB |
| Mic-preamp EIN (150 Ω, unweighted) | -127 dBu |
| Mic-preamp gain | **0..+65 dB** per channel (5 dB more than the rest of the family) |
| Mic-preamp input impedance | 1.5 kΩ |
| Mic-preamp max level | +6 dBV (+8.2 dBu) |
| Hi-Z input impedance | 1 MΩ |
| Hi-Z max level | +12 dBV (14.2 dBu) |
| Hi-Z SNR | 113 dB (A-wtd) |
| **Phantom power** | **+48 V** on both XLRs, global switch |
| **Soft limiter** | 5 dB max compression at -12 dBFS, software-enabled per channel |
| Headphone amp — type | Class-A power amplifier |
| Headphone amp — gain range | 60 dB |
| Headphone amp — max output power | 20 mW (slightly higher than 0202 / 0204 / Tracker Pre at 16 mW) |
| Headphone amp — output impedance | 22 Ω |
| Headphone amp — SNR (A-wtd) | 114 dB |
| Headphone amp — THD+N (1 kHz, max gain, 600 Ω) | -95.5 dB (0.0018%) |
| **Digital I/O** | S/PDIF: 2-ch coaxial (transformer-coupled) **+** 2-ch optical, parallel outputs ; AES/EBU or S/PDIF format (software-selectable status bit) |
| **MIDI** | 1 in / 1 out, 5-pin DIN (USB MIDIStreaming class) |
| External sync | Via S/PDIF (coax or optical), 44.1-96 kHz only |
| Clock jitter | < 500 ps RMS in PLL mode (48 kHz, coaxial S/PDIF sync) |
| AC-3 / DTS passthrough | Yes, via S/PDIF outputs |
| Drivers shipped | ASIO2 + WDM/MME (Windows), Apple CoreAudio + CoreMIDI (Mac, up to 96 kHz) |
| Power | **External 5 VDC adapter required** (universal supply included) — not bus-powered |
| Weight / size | **0.764 kg** / 184 × 50.8 × 177.8 mm — bigger and heavier than 0202 / 0204 / Tracker Pre (0.43 kg / 165 × 50.8 × 140 mm) |

## Headline takeaway

The 0404 is the family's **fully-featured studio interface** — the only
member with real digital I/O (coax + optical S/PDIF in/out, simultaneously
active on output), proper +48 V phantom on both XLR inputs, balanced
analog outputs, switchable soft-limiting, USB MIDI (1×1 via 5-pin DIN),
and AC-3 / DTS passthrough. It's also the only member you **must** plug
into a wall socket — there's no bus-power fallback. Architecturally it
shares the simple "single-stereo-DAC-tapped-for-phones" topology of the
0202 and Tracker Pre (using AK4396, the same chip the 0204 employs four
of). The "4 out" claim is real because S/PDIF carries USB channels 3-4 to
two physical jacks (coax + optical, always parallel), not because the
analog stage doubles up. The 0404's UI / driver should expose: 2 mic
channels with phantom + soft-limit + 65 dB gain, 2 line outs, headphone,
S/PDIF in (coax-or-optical selectable), S/PDIF out (always both active),
direct-monitor-to-S/PDIF routing, MIDI in/out, and external clock sync
via S/PDIF — none of which exist on the other three units.

## Sources

- *0404 USB 2.0 Owner's Manual*, Revision D © 2006 E-MU Systems —
  see [PDF mirror](https://files.creative.com/manualdn/Manuals/TSD/11592/0x8166DF7E/0404-USB-EN.pdf).
  Pages cited: 5 (intro + features), 12-13 (connection diagrams),
  14-15 (main panel controls 1-12), 16-17 (rear panel inputs/outputs
  1-8), 19 (S/PDIF behaviour), 20 (sync indicators), 21 (direct
  monitoring), 47 (AC-3 passthrough), 51-52 (technical specifications).
- B&H Photo product listing —
  [E-MU 0404 USB 2.0](https://www.bhphotovideo.com/c/product/638900-REG/E_MU_24_56095_0404_USB_2_0.html).
- Creative Worldwide Support listing —
  [E-MU 0404 USB](https://support.creative.com/Products/ProductDetails.aspx?prodID=15167&prodName=E-MU+0404+USB).
- ManualsLib mirror —
  [E-MU 404 Owner's Manual](https://www.manualslib.com/manual/451709/E-Mu-404.html).
- Audio interfaces and their AD/DA chips listed (Gearspace) — confirms
  AK5385A ADC + AK4396 DAC.
- Live descriptor dump: `docs/Dump - E-mu 0404 USB.txt`
  (4 EXTENSION_UNITs, real S/PDIF terminals both directions,
  FEATURE_UNIT with 4-channel volume, MIDIStreaming iface 3,
  18/16 AS-alts, self-powered).
- Channel-routing experimental verification:
  `windows/tools/test-routing/` (RME-captured spectrum analysis confirmed
  strict orthogonal split: ch 1-2 → analog only, ch 3-4 → S/PDIF only,
  S/PDIF silent in 2-ch mode).
- 16-bit alts experimental verification: `windows/tools/test-16bit/`
  (linear PCM produces silence + AC-3-mode LED indicator → confirmed
  AC-3 passthrough only).
