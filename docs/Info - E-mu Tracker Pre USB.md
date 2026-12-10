# Info — E-mu Tracker Pre USB

PID `0x3F0A`. Family member designed for tracking (mics + outboard rack) — has
real +48 V phantom and insert points the 0202 / 0204 / 0404 don't expose the
same way. 2-in / 2-out stereo, no digital I/O, no MIDI.

Sourced from the official *Tracker Pre Reference Manual* + spec sheet,
cross-checked against a live USB descriptor dump (`windows/tools/dumper/dump.exe`).

---

## Quick summary

- **2 analog inputs / 2 analog outputs** (no Aux 3-4 — headphones always
  monitor Main Out).
- **One AKM AK5385 ADC pair** (stereo) feeding USB record channels 1-2 —
  same ADC chip as the 0204.
- **One Cirrus Logic CS4392 DAC** feeding the line outs *and* the headphone
  amp in parallel — same shared-DAC architecture as the 0202, no separate
  Phones DAC pair.
- **+48 V phantom power** on both XLRs (global on/off switch on the rear).
- **Insert send/return loops** post-preamp / pre-ADC on each channel — the
  family-defining feature for outboard-routing.
- **Optional 5 V DC adapter input** for power-starved USB hosts.
- USB 2.0 Hi-Speed, **bus-powered** (500 mA), 24-bit @ up to 192 kHz.

---

## Front panel — controls only, no audio jacks except headphones

Going left → right across the front:

| Element | Type | Range / behaviour |
|---|---|---|
| Signal-level / clip LEDs (×2) | Green/red LED pair per input | Green = signal present; red = clip at 0 dBFS. **Just two LEDs per channel** (`-12 dB` + clip) — no full level ladder. |
| L Gain knob | Pot | 0..+60 dB |
| R Gain knob | Pot | 0..+60 dB |
| Direct Monitor Level | **Endless rotary encoder** | Unity → off; no end-stops, may need >1 turn to traverse. |
| Direct Monitor on/off + mono/stereo | Push-button + 2 LEDs | First press: enable (stereo). Second press: sum L+R → mono. Third: off. |
| **Headphone jack** | 1/4" TRS | Stereo headphone output. Always mirrors Main L/R — no separate Aux 3-4 like the 0204. |
| Headphone Level / Power | Pot with integral switch | Off-detent doubles as power switch. |

---

## Rear panel — every jack, left to right

| Label silkscreen | Connector | Direction | Notes |
|---|---|---|---|
| `USB 2.0` | USB-B | — | USB 2.0 Hi-Speed; primary power source. |
| `5 VDC Power Adapter` | DC barrel | — | **Optional external 5 V supply** for situations where the USB host can't provide reliable 500 mA (battery rigs, unpowered hubs). Adapter not bundled. |
| `Phantom Power +48 V` | Slide switch | — | **Global +48 V on/off** for both XLR inputs. Apply only when condenser mics are connected; can damage some ribbon mics. |
| `1L Combo / 2R Combo` (×2) | Neutrik combo XLR + 1/4" TRS | In | XLR shell = mic preamp / balanced line (phantom-capable when switch is on). 1/4" centre = Hi-Z (guitar/bass) or unbalanced line. |
| `Stereo Mic` | 1/8" stereo mini | In | **Stereo** electret-condenser input with **+5 V plug-in power**. Designed for stereo X/Y or A/B field mics. (The 0204's equivalent is mono.) |
| `1L Insert / 2R Insert` (×2) | 1/4" TRS unbalanced | In/Out | **Send/return loop per channel**, **post-preamp / pre-ADC**. TIP = send (post-preamp), RING = return (to ADC). Patch in an outboard compressor or EQ to record through it. *No equivalent on the 0204 / 0404.* |
| `Outputs 1L / 2R` (×2) | 1/4" TRS | Out | Main L/R. Balanced socket, accepts balanced or unbalanced. |

Bottom panel: two ground-lift slide switches (one per channel) for breaking
ground loops on the 1/4" inputs.

---

## Internal signal-path summary

```
   1L combo (XLR/TRS)  ──┐                      ┌─ AK5385 ADC ─ USB rec 1
   1L electret (stereo) ─┴── L preamp ─ Gain ─┐ ┌┘
                                              ├─┤ Insert SEND (1L)
                                              │ └─ Insert RETURN (1L) ──┐
                                              │                          │
   2R combo (XLR/TRS) ──┐                     │ ┌─ AK5385 ADC ─ USB rec 2
   2R electret (stereo)─┴── R preamp ─ Gain ─┐│ │                        │
                                             ├┴┤ Insert SEND (2R)        │
                                             │ └─ Insert RETURN (2R) ────┤
                                                                          │
   USB Playback ch 1 ──┐                                                  │
                       ├── (CS4392 DAC, shared) ──┬─ Main L (1/4")        │
   USB Playback ch 2 ──┘                          ├─ Main L → Phones L    │
                                                  ├─ Main R (1/4")        │
                                                  └─ Main R → Phones R    │
```

(The exact insert-jack tip/ring polarity follows the standard "insert TRS"
convention: Tip = Send out of the preamp, Ring = Return into the ADC.)

Note that headphones are a **simple buffered tap of the shared CS4392 DAC**,
not a separate Phones DAC pair like the 0204 has — confirmed by the
descriptor showing only one `INPUT_TERMINAL ID 1` (USB Streaming) at
`bNrChannels = 2`. The headphone-level pot acts as an analog attenuator
after the DAC, the same scheme the 0202 uses (and unlike the 0204, where
the headphone-level knob attenuates a dedicated DAC pair).
At 176.4 / 192 kHz, like the rest of the family, mode is internally
constrained.

---

## USB → physical channel mapping

| USB channel | Goes to | Physical connector |
|---|---|---|
| Out 1 | Main L DAC | 1/4" L line out + headphone jack TIP |
| Out 2 | Main R DAC | 1/4" R line out + headphone jack RING |
| In 1 | L ADC | 1L Combo XLR/TRS + 1L electret-mic (stereo mini, left half) |
| In 2 | R ADC | 2R Combo XLR/TRS + 2R electret-mic (stereo mini, right half) |

When both the combo and the electret-mic input are plugged in on the same
channel, they sum at the preamp.

---

## What's NOT on the Tracker Pre

- **No 4-channel output mode.** Headphones always mirror Main Out (no Aux
  3-4 routing). USB Streaming terminal advertises `bNrChannels=2`.
- **No S/PDIF / Toslink** anywhere. No `0x0602` digital terminal in the
  descriptor either — the firmware doesn't even pretend to have it (unlike
  the 0204, which advertises a digital-out terminal that goes nowhere).
- **No MIDI I/O.** `bNumInterfaces=3` (AC + AS-OUT + AS-IN), no
  MIDIStreaming interface. The 0404 is the only family member with MIDI.
- **No 1/8" stereo mini "main-out duplicate"** like the 0204 has for
  desktop speakers. Tracker Pre drops that connector.
- **No external word-clock sync.** Internal clock master only.
  `kDeviceCapabilities.supports_multi_clock = false`.
- **No headphone-only volume**: the headphone level knob attenuates the
  shared DAC output that also feeds the line outs (in software it shows up
  as one stereo pair), but the front-panel knob controls the headphone-amp
  output stage independently.

---

## Descriptor quirks

The Tracker Pre's UAC1 descriptor is the *cleanest* of the four E-mu
USB units we deal with — no leftover terminals from shared firmware:

- **One EXTENSION_UNIT only** — entity 12 (`wExtensionCode=0xE301`), the
  ALSA-known sample-rate selector. The 0204 / 0404 carry additional
  vendor-specific EUs (13, 14, 15: clock source, digital I/O status,
  device options); the Tracker Pre's firmware ships only the rate-set unit.
- **FEATURE_UNIT (ID 4)** — Mute on master + Volume per-channel on the
  USB Streaming input terminal. **Vestigial**: a tone at unity and at
  −100 dB with mute on were equally loud (measured A/B). The 0204 has *no*
  FEATURE_UNIT at all.
- **AS interfaces have 11 active alts each** for OUT (iface 1) and IN
  (iface 2) — 22 streaming alts total — covering the 6-rate × HS-3/HS-4
  matrix.

---

## Audio / electrical specs (from manual)

| Parameter | Value |
|---|---|
| Sample rates | 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz (no SRC; internal crystal) |
| Bit depth | 24-bit I/O, 32-bit internal processing |
| Channels | 2 in / 2 out |
| ADC | AKM **AK5385** (stereo, same chip as the 0204) |
| DAC | Cirrus Logic **CS4392**, **shared between line out and headphone amp** (same chip as the 0202) |
| Mic-preamp EIN (150 Ω, unweighted) | -127 dBu |
| Mic-preamp gain | 0..+60 dB per channel |
| Combo input impedance | 1.5 kΩ (mic / line) ; 1 MΩ (Hi-Z mode) |
| Output SNR (A-wtd) | 112 dB |
| Phantom power | +48 V, both XLRs, global switch |
| Plug-in power on 1/8" stereo mic | +5 VDC |
| Bus power draw | 500 mA from USB ; optional 5 V DC adapter input |
| Insert-jack location | Post-preamp / pre-ADC (TRS unbalanced, send=tip / return=ring) |

---

## Headline takeaway

The Tracker Pre is the family's **tracking-rig** unit — built for taking
mics and an outboard rack on the road. What sets it apart isn't the
converter quality (it shares the AK5385 ADC with the 0204 and the CS4392
DAC with the 0202) but the **input chain**: real +48 V phantom on both
XLRs, **insert send/return loops post-preamp / pre-ADC** so you can patch
in a hardware compressor or EQ "into the recording path" without going
through the host, a stereo 1/8" electret-mic input for X/Y or A/B field
recording, and an optional 5 V DC adapter port for power-starved USB
hosts. From a driver/UI perspective the Tracker Pre is the **simplest
USB layout** in the family — strict 2-in / 2-out stereo, no Aux 3-4
routing, no digital I/O, no MIDI, just the cleanest UAC1 descriptor of
the four (one EXTENSION_UNIT, real FEATURE_UNIT, no phantom S/PDIF
terminals). Topologically it sits between the 0202 (entry-level) and
the 0404 (full studio) — same shared-DAC architecture as both, but with
preamp / phantom / insert hardware that neither of them expose.

---

## Sources

- *TRACKERpre Reference Manual* (Creative / E-MU Systems) — see
  [PDF mirror](https://c3.zzounds.com/media/tracker_manual-db89a627faa7ae8685bf21bc3f0c70f9.pdf).
- *E-Mu Tracker Pre USB 2.0 Audio Interface Technical Specifications* —
  [PDF datasheet](https://cdns3.gear4music.com/media/4/46369/download_46369.pdf).
- B&H Photo product listing —
  [E-MU Tracker Pre USB 2.0](https://www.bhphotovideo.com/c/product/589458-REG/E_MU_24_56084_Tracker_Pre_USB.html).
- Audiofanzine review (front-panel + insert behaviour quotes) —
  [E-MU's Tracker Pre - The Test](https://en.audiofanzine.com/usb-interface/e-mu/tracker-pre-usb-2-0/editorial/reviews/e-mu-tracker-pre-usb-2-0.html).
- Live descriptor dump from this repo's `windows/tools/dumper/dump.exe`
  (entity-12 EU, FEATURE_UNIT, 11 AS-alts each direction).
