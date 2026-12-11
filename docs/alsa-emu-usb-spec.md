# E-mu USB — ALSA Reconnaissance & Windows Port Spec

> ## ⚠ HISTORICAL — early-exploration record, superseded in two major ways
>
> This document is the April-2026 reconnaissance write-up. Its ALSA analysis
> (§1–§5, §8 descriptor dump, §12 source map) is still accurate and useful.
> Two of its conclusions are **wrong** and were corrected against real
> hardware afterwards. Both are called out inline below, but read this first:
>
> 1. **The sample-rate selector is CS 3, not CS 1.** Every "CS 1 is the rate
>    selector, confirmed empirically" claim in here is wrong. It rested on a
>    GET_CUR round-trip, and these devices **accept and store bytes for the
>    wrong selector silently** — the round-trip proves nothing. Writing CS 1
>    left the device's actual rate untouched, which is what produced months of
>    "non-48 kHz distortion" that was mistakenly blamed on `usbxhci.sys`.
>    The shipping code sends `wValue = 0x0300` (CS 3, channel 0) — see
>    `engine/emusbk_engine.c` and `windows/asio/emusbk_spdif_watcher.cpp`. Fixed
>    2026-04-28; all rates clean since.
>
> 2. **The architecture is a custom KMDF driver, not WinUSB.** §7 below
>    proposes binding to `WinUSB.sys` with no kernel code. That was abandoned:
>    WinUSB/libusbK isochronous constraints forced a custom transport driver.
>    The suite today is `windows/kernel/transport/emusbk.sys` + `engine/` +
>    `windows/asio/emusbk_asio.dll` + `windows/panel/emusbk_panel.exe`.
>
> For anything about iso packets, URB structure, packet sizing or feedback,
> read `engine/emusbk_engine.c` — it is the corrected, hardware-validated
> transcription of ALSA's `endpoint.c`, with the ALSA line references kept
> in its comments.

Source: Linux kernel `sound/usb/` (mainline, fetched 2026-04-26).
Cached locally at `emu-usb\research\linux-alsa-usb\`.

## 1. Target devices

Creative VID `0x041e`. Four PIDs handled by the same code path:

| PID      | Model              |
|----------|--------------------|
| `0x3f02` | E-mu 0202 USB      |
| `0x3f04` | E-mu 0404 USB      |
| `0x3f0a` | E-mu Tracker Pre   |
| `0x3f19` | E-mu 0204 USB      |

Quirks-table entries (`quirks-table.h:147-153`) all use `USB_DEVICE_VENDOR_SPEC` — the macro just claims the device by VID/PID with a vendor-specific class and lets the rest of the snd-usb-audio core driver parse the device's own USB Audio Class descriptors at runtime. **There is no hardcoded interface/endpoint/altsetting layout in the kernel for these devices.** The device reports its own configuration over USB; the kernel handles it generically except for the quirks below.

> Implication for the Windows port: the interface map, endpoint addresses, alt-setting structure, max packet sizes, and supported formats per altsetting all come from the **device's own descriptors** at enumeration time. You don't need to extract them from the Linux source — you'll get them by reading the descriptors over WinUSB once the device enumerates. A descriptor-dump utility is therefore the first practical step on the Windows side.

## 2. What ALSA actually does for E-mu specifically

Aside from the standard USB Audio Class 1 (UAC1) parsing, the kernel applies **three** device-specific behaviors:

1. **Device-level sample-rate switching** via Extension Unit 12 — applies to all four devices.
2. **Capture-side 4-byte packet header strip at ≥176.4 kHz** — applies to all four devices.
3. **"Front Jack Channels" mixer control (1/2 ↔ 3/4)** — applies **only** to the 0204.

That's the entire E-mu-specific surface. Everything else (volume controls, clock source readout, normal isoc streaming, format negotiation) is handled by generic UAC1 code — meaning if you implement vanilla UAC1 plus these three quirks, you cover all four devices.

## 3. Sample-rate switching — the critical custom protocol

### 3.1 What it is

These devices do **not** accept the standard UAC1 `SET_SAMPLING_FREQ` request on their isoc endpoints. The sample rate is switched at the **device level** via an Extension Unit, regardless of which streaming interface is opening. Quote from the kernel comment (`quirks.c`, near line 1490):

> "For E-Mu 0404USB/0202USB/TrackerPre/0204 sample rate should be set for device, not for interface."

### 3.2 When it fires

In `snd_usb_set_format_quirk` (`quirks.c:1860`):
```c
case USB_ID(0x041e, 0x3f02): /* E-Mu 0202 USB */
case USB_ID(0x041e, 0x3f04): /* E-Mu 0404 USB */
case USB_ID(0x041e, 0x3f0a): /* E-Mu Tracker Pre */
case USB_ID(0x041e, 0x3f19): /* E-Mu 0204 USB */
    set_format_emu_quirk(subs, fmt);
    break;
```

Called once per stream-format setup (open / hw_params).

### 3.3 The mapping (`quirks.c:1722-1767`)

```c
enum {
    EMU_QUIRK_SR_44100HZ  = 0,
    EMU_QUIRK_SR_48000HZ  = 1,
    EMU_QUIRK_SR_88200HZ  = 2,
    EMU_QUIRK_SR_96000HZ  = 3,
    EMU_QUIRK_SR_176400HZ = 4,
    EMU_QUIRK_SR_192000HZ = 5,
};
```

Default (any unrecognized rate) is treated as 44.1 kHz.

A capture-active guard prevents playback from changing the rate while capture is running:
```c
if (subs->direction == SNDRV_PCM_STREAM_PLAYBACK)
    if (capture has cur_audiofmt) return;
```

### 3.4 The actual on-the-wire control transfer

Composed from `snd_emuusb_set_samplerate` (`mixer_quirks.c:1536`) + `snd_usb_mixer_set_ctl_value` (`mixer.c:454`):

| Field          | Value                                       |
|----------------|---------------------------------------------|
| `bmRequestType`| `0x21` (Host→Device, Class, Interface)      |
| `bRequest`     | `0x01` (SET_CUR)                            |
| `wValue`       | `(CS << 8) \| 0x00` — CS = the EU's control selector, read from the EU descriptor |
| `wIndex`       | `(0x0C << 8) \| AudioControl_iface_num` — unit ID 12 in the high byte |
| `wLength`      | `0x0001`                                    |
| Data (1 byte)  | `0..5` — the rate ID from the enum above    |

**Unknowns to resolve from the device's descriptors:**
- The Audio Control interface number (typically 0).
- The control-selector value `CS` of the Extension Unit's per-control descriptor. ALSA reads this generically from the EU's `bmControls` field via standard mixer parsing. On Windows we'll do the same — parse the AC interface, find the EU with `bUnitID == 12`, and pick its control selector.

### 3.5 Capture packet header at high rates (`quirks.c:1766`)

```c
subs->pkt_offset_adj = (emu_samplerate_id >= EMU_QUIRK_SR_176400HZ) ? 4 : 0;
```

Used in `retire_capture_urb` (`pcm.c:1334`):
```c
cp = (unsigned char *)urb->transfer_buffer
       + urb->iso_frame_desc[i].offset
       + subs->pkt_offset_adj;
```

**Effect:** at 176.4 kHz and 192 kHz, every received isochronous packet has a 4-byte prefix that is **not audio** — likely a timestamp, frame counter, or sync header. The driver skips it on the input side. Playback is unaffected.

> Windows implementation: when the IN-stream sample rate is ≥176.4 kHz, in our isoc completion handler advance the data pointer by 4 bytes per packet before copying frames. Discard those 4 bytes (or log them — they may be useful for sync diagnostics).

## 4. E-mu 0204-only — "Front Jack Channels" mixer (`mixer_quirks.c:466-522`)

Registered at probe time only for `0x3f19` from `snd_usb_mixer_apply_create_quirk` (`mixer_quirks.c:4363`).

```c
static int snd_emu0204_ch_switch_update(struct usb_mixer_interface *mixer, int value)
{
    unsigned char buf[2];
    buf[0] = 0x01;
    buf[1] = value ? 0x02 : 0x01;
    return snd_usb_ctl_msg(chip->dev, usb_sndctrlpipe(chip->dev, 0),
        UAC_SET_CUR,
        USB_RECIP_INTERFACE | USB_TYPE_CLASS | USB_DIR_OUT,
        0x0400, 0x0e00, buf, 2);
}
```

On the wire:

| Field          | Value                                       |
|----------------|---------------------------------------------|
| `bmRequestType`| `0x21`                                      |
| `bRequest`     | `0x01` (SET_CUR)                            |
| `wValue`       | `0x0400`                                    |
| `wIndex`       | `0x0E00` (note: only the high byte is set — the iface number in the low byte appears to be 0; **verify against the actual 0204 descriptor**) |
| `wLength`      | `0x0002`                                    |
| Data           | `[0x01, 0x01]` for "1/2" or `[0x01, 0x02]` for "3/4" |

Selects which channel pair the front jacks route to. Not needed for the 0202/0404/Tracker Pre.

## 5. Initialization / probe — what does NOT happen

I deliberately checked: **no vendor-specific INIT control transfers** are issued at probe time for any of these devices. The device is expected to come up streaming-ready after standard USB enumeration + UAC1 SET_INTERFACE on the desired alt-setting + the EU sample-rate poke before opening the stream.

That's a relief — it means the Windows side doesn't need a magic init blob.

## 6. Open questions — historical, all resolved

These four questions framed the descriptor-dumper investigation. **All resolved as of 2026-04-26 from `emu-usb\research\descriptors.txt`** — kept here for narrative continuity:

1. ✅ Configuration descriptor layout — see §8.2, §8.7, §8.8.
2. ⚠️ Sample-rate Extension Unit control selector — this said **CS 1** on Unit 12, "empirically confirmed". **That is wrong: it is CS 3.** The probe tools it cited have been deleted; see the banner at the top and §8.5.
3. ✅ Audio Control interface number = **0**.
4. ✅ The `wIndex=0x0E00` for "Front Jack Channels" decodes as `(unit 14 << 8) | iface 0`. See §8.6.

## 7. Windows port architecture (recap, pinned)

> ⚠️ **Superseded — this whole section describes the abandoned WinUSB plan.**
> Isochronous constraints in WinUSB/libusbK made it unworkable; the project
> uses a custom KMDF transport driver instead (`windows/kernel/transport/emusbk.sys`).
> Kept for the reasoning trail.

- **Kernel side:** none. Bind `VID_041E&PID_3F0[2,4,A,9]` to Microsoft's signed `WinUSB.sys` via a custom INF. No kernel code.
- **User side:** an ASIO COM DLL (x64 + x86 builds) that does:
  1. Enumerate device, open via `WinUSB_Initialize`.
  2. Parse descriptors (handled by descriptor-dumper code, reused).
  3. On `start`: SET_INTERFACE on the streaming interface to the desired altsetting, send the EU sample-rate SET_CUR, register isoch buffers via `WinUsb_RegisterIsochBuffer`, queue isoch URBs with `WinUsb_WriteIsochPipeAsap` / `WinUsb_ReadIsochPipeAsap`.
  4. In the IN completion path, when rate ≥ 176.4 kHz, skip 4 bytes per packet.
  5. For 0204 only: register a "Front Jack Channels" ASIO control mapped to the SET_CUR `0x0E00` request.

## 8. Descriptor dump from real 0204 (2026-04-26)

Dumped from the actual device after WinUSB binding. Full output at
`emu-usb\research\descriptors.txt`. Key facts now nailed down:

### 8.1 Identity
- VID `0x041E`, PID `0x3F19`, Serial `E-mu-6F-3F19-07DB0510-0C12C-8740AT2A`
- USB 2.0, IAD device class (`bDeviceClass=0xEF, sub=0x02, proto=0x01`)
- 1 configuration, 500 mA max, 3 interfaces

### 8.2 Interface map
- **Interface 0** = AudioControl (`bSubClass=0x01`)
- **Interface 1** = AudioStreaming OUT (`bSubClass=0x02`), 16 alt-settings + alt 0 zero-bandwidth
- **Interface 2** = AudioStreaming IN (`bSubClass=0x02`), 10 alt-settings + alt 0 zero-bandwidth

All three carry `bInterfaceClass=0xFF` (vendor), which is why Windows' built-in UAC driver doesn't bind.

### 8.3 Audio Control topology
```
InputTerminal 1 (USB streaming, 4ch, L+R+LS+RS) ─┐
                                                  ├─► MixerUnit 5 ─► EU 13 (0xE302) ─► EU 14 (0xE303) ─► EU 12 (0xE301) ─┬─► OutputTerminal 8  (Speaker, 0x0301)
InputTerminal 2 (Analog in,    2ch, L+R)       ─┘                                                                          ├─► OutputTerminal 7  (Headphones, 0x0302)
                                                                                                                            └─► OutputTerminal 9  (Line out,    0x0602)
InputTerminal 2 (Analog in)  ─────────────────────────────────────────────────────────────────────────────────────────────► OutputTerminal 10 (USB streaming back to host, 0x0101)
```

Key: the IN (record) path goes Terminal 2 → Terminal 10 directly, **bypassing all three Extension Units**. The OUT (playback) path goes through all three EUs.

### 8.4 Extension Units — all three confirmed

| Unit ID | wExtensionCode | bmControls | Confirmed role (see §11 for per-CS detail) |
|---|---|---|---|
| 12 (0x0C) | `0xE301` | `0x07` | **Clock / rate management** — CS 1 sets OUT data rate (ALSA), CS 2 reads supported-rates bitmask, CS 3 is `(clock_src<<5) \| rate` packed |
| 13 (0x0D) | `0xE302` | `0x03` | **Input section** (likely Mic/Line input-type select + Hi-Z toggle for the R input, or input mute) — both CS readable, returning 0; not yet exercised |
| 14 (0x0E) | `0xE303` | `0xFF` | **Output routing & Direct Monitor** — CS 4 is "Front Jack Channels" (1/2 ↔ 3/4) per ALSA; the other 7 controls likely cover Direct Monitor on/off, Stereo/Mono toggle (front-panel button), per-output mute. Most need wLength≠1 (CS 4 itself uses wLength=2). |

### 8.5 Sample-rate SET_CUR — concrete on-the-wire bytes (verified)

```
bmRequestType : 0x21      (host→device, class, recipient=interface)
bRequest      : 0x01      (SET_CUR)
wValue        : 0x0100    (CS=1, channel=0)
wIndex        : 0x0C00    (unit ID=12 << 8 | iface=0)
wLength       : 0x0001
data          : [N]       N ∈ {0..5} : 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz
```

> ⚠️ **This section is wrong.** It originally read: "Confirmed empirically
> (`tools\rate-test\rate-test.exe`, 2026-04-26): SET_CUR followed by GET_CUR
> roundtrips for all 6 rate IDs. CS 2 and CS 3 are separate functions, not
> alternatives for rate selection."
>
> The round-trip succeeded and the rate still did not change — the device
> stores bytes for the wrong selector and hands them back. **The real rate
> selector is CS 3**, so the correct request is `wValue = 0x0300`, `wIndex =
> 0x0C00`, `wLength = 1`, data = rate ID 0..5. CS 1 is not it.

### 8.6 0204 "Front Jack Channels" — refined

Reads from the descriptor: unit 14 (0x0E), bmControls=0xFF (CS 1-8 all available). ALSA uses CS 4. Earlier puzzle about wIndex `0x0E00` resolved: it's `(0x0E << 8) | 0` = unit 14 + interface 0. Confirmed:

```
bmRequestType : 0x21
bRequest      : 0x01      (SET_CUR)
wValue        : 0x0400    (CS=4, channel=0)
wIndex        : 0x0E00    (unit 14 << 8 | iface=0)
wLength       : 0x0002
data          : [0x01, 0x01]  for "1/2"     OR
                [0x01, 0x02]  for "3/4"
```

### 8.7 Streaming endpoints

**Interface 1 (OUT, host→device):**
- All alts use `bEndpointAddress=0x01` OUT, `Isochronous Asynchronous Data`
- Companion `bEndpointAddress=0x81` IN, `Isochronous NoSync Feedback`, 4-byte payload
- **Async iso OUT with explicit feedback** — the device reports its actual sample consumption rate via the feedback endpoint, host adjusts its packet sizes accordingly

**Interface 2 (IN, device→host):**
- All alts use `bEndpointAddress=0x82` IN, `Isochronous Asynchronous ImplicitFeedbackData`
- No separate feedback endpoint — the IN data stream itself paces the host
- This is why ALSA's 4-byte capture-side packet prefix at high rates is a thing: the device's free-running clock means the IN packet boundaries don't align cleanly to bytes-per-frame at 176.4/192 kHz, so it emits a small alignment header

### 8.8 Streaming alt-setting → format mapping

OUT (interface 1):

| Alt | Channels | Sample rate | bInterval | maxPacket | Notes |
|---|---|---|---|---|---|
| 0 | – | (zero-bandwidth) | – | – | streaming idle |
| 1 | 2 | 44100 | 4 (1.0 ms) | 270 | |
| 2 | 2 | 44100 | 3 (0.5 ms) | 142 | |
| 3 | 2 | 48000 | 4 | 294 | |
| 4 | 2 | 48000 | 3 | 154 | |
| 5 | 2 | 88200 | 4 | 534 | |
| 6 | 2 | 88200 | 3 | 274 | |
| 7 | 2 | 96000 | 4 | 582 | |
| 8 | 2 | 96000 | 3 | 298 | |
| 9 | 2 | 176400 | 3 | 538 | high-rate only at 0.5 ms interval |
| 10 | 2 | 192000 | 3 | 586 | high-rate only at 0.5 ms interval |
| 11 | 4 | 44100 | 4 | 540 | 4-channel from here |
| 12 | 4 | 44100 | 3 | 280 | |
| 13 | 4 | 48000 | 4 | 588 | |
| 14 | 4 | 48000 | 3 | 304 | |
| 15 | 4 | 88200 | 3 | 544 | |
| 16 | 4 | 96000 | 3 | 592 | no 4ch above 96 kHz |

IN (interface 2):

| Alt | Channels | Sample rate | bInterval | maxPacket |
|---|---|---|---|---|
| 0 | – | (zero-bandwidth) | – | – |
| 1 | 2 | 44100 | 4 | 270 |
| 2 | 2 | 44100 | 3 | 142 |
| 3 | 2 | 48000 | 4 | 294 |
| 4 | 2 | 48000 | 3 | 154 |
| 5 | 2 | 88200 | 4 | 534 |
| 6 | 2 | 88200 | 3 | 274 |
| 7 | 2 | 96000 | 4 | 582 |
| 8 | 2 | 96000 | 3 | 298 |
| 9 | 2 | 176400 | 3 | 538 |
| 10 | 2 | 192000 | 3 | 586 |

All formats are PCM Type-I, 24-bit (3 bytes per sample, packed channels).

## 9. Verified facts vs. open items — quick checklist

- [x] Device IDs and the four affected PIDs (this dump confirms 0204).
- [x] Sample-rate switching is device-level via Extension Unit 12, not standard UAC SET_SAMPLING_FREQ.
- [x] Six supported rates: 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz, encoded as IDs 0–5.
- [x] **On-the-wire SET_CUR for rate** — confirmed `wValue=0x0100, wIndex=0x0C00, wLength=1`. CS 1 is the most likely control selector.
- [x] Capture-only 4-byte packet prefix at ≥176.4 kHz; playback unaffected.
- [x] No probe-time vendor init blob.
- [x] 0204 "Front Jack Channels" — confirmed unit 14, CS 4, payload `[01, 01]` / `[01, 02]`.
- [x] **Configuration descriptor** — dumped, layout enumerated above.
- [x] **Sync mode** — OUT is Async w/ explicit feedback; IN is Async w/ implicit feedback.
- [x] **Audio Control interface number = 0** (matches our INF assumption).
- [x] **Extension Unit control selectors** — all bmControls bytes captured.
- [x] ~~**CS 1 on Unit 12 is the rate selector**~~ — **WRONG.** The
  SET_CUR/GET_CUR round-trip succeeds on CS 1 but changes nothing; the rate
  selector is **CS 3**. See the banner at the top of this document.
- [x] **CS 2 on Unit 12 is a read-only "supported rates" bitmask**, returns `0x3F` = bits 0..5 = all six rates supported. Useful as a self-describing capability check on other PIDs (0202/0404/Tracker Pre may have a subset).
- [x] **CS 3 on Unit 12 is the RATE SELECTOR** (this document originally
  filed it as a curiosity): `bits[6:5] = clock source (0..3)`,
  `bits[2:0] = rate ID (0..5)`. Only 24 byte values are accepted (4 sources × 6 rates); all others STALL. **On the 0204 only clock source 0 (internal) actually stores** — writes with sources 1/2/3 are ACK'd but the value isn't retained, almost certainly because the 0204 doesn't have the external clock inputs (S/PDIF, word clock) that the 0404 / Tracker Pre have. CS 3 is shared firmware across the E-mu USB family. ALSA does not use CS 3 today; we should expose it as an info-only "clock source" UI control for future-proofing across PIDs.
- [ ] Identify what EU 13 (0xE302) does — bmControls=0x03, both CS readable returning 0; might be clock-source select / digital input mute. Not blocking.
- [ ] Map the other 7 controls on EU 14 (`bmControls=0xFF`) — quick probe shows CS 1,3,6,7 readable; CS 4 known to be Front Jack Channels (ALSA uses it). Other CSs probably need different wLength to respond (CS 4 itself uses wLength=2). Not blocking.
- [ ] Whether high-rate output (192 kHz) needs any companion adjustment to the OUT path (no evidence in source).

## 10. Physical hardware (0204) — confirmed mapping

The 0204 has no controls, switches, jacks or LEDs anywhere except the front and back panels.

### 10.1 Front panel
| Control | Type | Maps to |
|---|---|---|
| L input gain (0..+60 dB) | Analog rotary knob | Analog domain only — gain stage in front of the L ADC |
| R input gain (0..+60 dB) | Analog rotary knob | Analog domain only — gain stage in front of the R ADC |
| L Clip / -12 dB LEDs | Status indicators | Driven by the device firmware; almost certainly reported via the **interrupt-IN endpoint 0x83** on iface 0 (not yet decoded) |
| R Clip / -12 dB LEDs | Status indicators | Same |
| Direct Monitor Level | Analog rotary knob | Analog VCA on the monitor mix path; not USB-controllable |
| Direct Monitor button | Push-button | **Toggles the Stereo/Mono LEDs** — likely a digital control on EU 14 (CS unknown), reported via the same interrupt EP |
| Stereo / Mono LEDs | Status indicators | Reflect Direct Monitor mix state |
| Headphone jack | 1/4" TRS | Output of T7 (0x0302 Headphones); channel pair selectable via ALSA "Front Jack Channels" (EU 14 CS 4) |
| Headphone Level | Analog rotary knob | Analog VCA on the HP amp |
| Power LED | Status | Always-on when bus-powered |

### 10.2 Back panel
| Connector | Type | Maps to |
|---|---|---|
| USB 2.0 | Type-B socket | Host link + bus power |
| Outputs R / L | 1/4" TRS pair | Channels 1+2 → OutputTerminal **T9** (0x0602 Line out) |
| Outputs Stereo | 3.5 mm stereo | Channels 3+4 → OutputTerminal **T8** (0x0301 Speaker) |
| R - Hi-Z / Line | 1/4" TRS | Right channel of InputTerminal **T2** |
| L - Mic | small jack | Alternate L input — sums into the L channel of T2 |
| L - Line / Mic | Neutrik combo XLR + 1/4" with Mic/Line slider | Primary L input of T2; XLR for mic, TRS for line |

**No external clock connectors**: no S/PDIF, no AES/EBU, no word clock. This is why **CS 3 on EU 12 only stores values for clock source 0** (internal) — the firmware advertises 4 sources because it's shared with the 0404 / Tracker Pre, but on the 0204 only the internal source is physically wired.

### 10.3 Channel routing summary
```
DAW 4-channel OUT:
   ch1, ch2 ──► back R / L (1/4" TRS)        T9, line out
   ch3, ch4 ──► back Stereo (3.5 mm)         T8, speaker
   front HP ──► picks {ch1+2}  or  {ch3+4}   T7, headphones; selected by EU 14 CS 4
                ↑
   "Front Jack Channels" — ALSA's only 0204-specific mixer control

DAW 2-channel IN (record):
   front L Mic / L Line-Mic combo  ──► L channel of T2 ──► T10 ──► USB host
   front R Hi-Z / Line             ──► R channel of T2 ──► T10 ──► USB host
   (Direct Monitor path also exists in parallel, summing T2 into the OUT mix)
```

## 11. EU control map (comprehensive)

Originally mapped with two throwaway probe tools (since deleted — use
`windows/tools/test-spdif-clock --snapshot | --getx | --apply`, which supersedes
both; its old `--probe` write sweep was removed). CS values not listed have not been probed or returned STALL with
`wLength=1`. **Note the CS 1 / CS 3 correction in the banner at the top.**

### EU 12 (0xE301) — clock / rate management
| CS | R/W | wLength | Encoding | Function |
|---|---|---|---|---|
| 1 | R/W | 1 | rate ID 0..5 | ⚠️ Originally recorded as "**OUT data rate**, confirmed roundtrip". **Wrong** — writes are stored and echoed but change nothing. The rate selector is CS 3. |
| 2 | R only | 1 | bitmask | **Supported rates capability.** Returns `0x3F` on 0204 (all 6 rates supported). On other PIDs the bitmask may be a subset. |
| 3 | R/W | 1 | `(clock_src<<5) \| rate_id` | **Clock source × rate selector.** Only 24 byte values accepted (4 sources × 6 rates). On 0204 only source 0 stores; sources 1-3 are silently ACK'd-and-discarded. |

### EU 13 (0xE302) — input section (untested, hypothesis only)
| CS | bmControls | Status |
|---|---|---|
| 1 | set | Readable, returned 0; function unconfirmed (likely L input source: Mic vs Line vs Hi-Z) |
| 2 | set | Readable, returned 0; function unconfirmed (likely R input source: Hi-Z vs Line) |

### EU 14 (0xE303) — output routing & direct monitor
| CS | bmControls | wLength | Function |
|---|---|---|---|
| 1 | set | unknown | Readable (returned 0); function unconfirmed |
| 3 | set | unknown | Readable (returned 0); function unconfirmed |
| **4** | set | **2** | **"Front Jack Channels"** — `[01,01]` → channels 1/2; `[01,02]` → channels 3/4. ALSA-confirmed. |
| 6 | set | unknown | Readable (returned 0); function unconfirmed |
| 7 | set | unknown | Readable (returned 0); function unconfirmed |
| 2, 5, 8 | set | – | STALL with wLength=1; probably need different wLength |

The unconfirmed CSs on EU 14 likely cover: Direct Monitor on/off, Stereo/Mono toggle (mirroring the front button), per-output mute. Decoding them isn't on the critical path — we can map them experimentally later by toggling the front-panel button while reading state.

## 12. WinUSB API quirks (lessons learned)

For future tool/driver code:

- **`WinUsb_ControlTransfer` for SETs (host→device) sometimes returns `TRUE` with `LengthTransferred = 0`** even when the SET succeeded. Don't validate SETs by checking `transferred == bytes_sent` — only check the BOOL return. GET (device→host) does report `LengthTransferred` correctly. Burned by this writing v2 of the CS 3 investigator.
- **Composite-device interface access:** the 0204 enumerates as a USB composite device (`bDeviceClass=0xEF`). The INF binds WinUSB to the audio function child (`MI_00`). After `WinUsb_Initialize` returns the handle for interface 0 (AudioControl), use `WinUsb_GetAssociatedInterface(h, 0, &h1)` for interface 1 (AS OUT) and `WinUsb_GetAssociatedInterface(h, 1, &h2)` for interface 2 (AS IN). Each interface has its own current-altsetting and pipe handles.
- **Test-signing alone is NOT sufficient** to install an unsigned INF on Win11. The INF must reference a `.cat` (CatalogFile= directive) and that catalog must be signed by *someone* — a self-signed cert that's been imported into LocalMachine `Root` + `TrustedPublisher` is enough. PowerShell's `New-FileCatalog` can produce the catalog without the WDK; SDK's `signtool` signs it. (The `research\sign-inf.ps1` helper this once pointed at went with the rest of the WinUSB/libusbK tooling; the driver builds now sign through `Invoke-EmuSign` in `Emu.psm1`.)
- **Repeated bad SET_CUR bursts can leave the device in a STALLed state** where all subsequent control transfers fail. Recovery: unplug + replug. Be conservative when sweeping wide value ranges; sleep between writes, and break early if you see a streak of STALLs.

## 13. References

All line numbers refer to mainline kernel as of 2026-04-26, cached in `emu-usb\research\linux-alsa-usb\`:

- `quirks-table.h:147-153` — device entries.
- `quirks.c:1722-1767` — `set_format_emu_quirk`, rate enum, capture offset.
- `quirks.c:1860-1867` — `snd_usb_set_format_quirk` dispatcher.
- `mixer_quirks.c:1536-1555` — `snd_emuusb_set_samplerate`.
- `mixer_quirks.c:466-522` — 0204 Front Jack Channels.
- `mixer_quirks.c:4363-4365` — 0204 mixer-quirk dispatcher.
- `mixer.c:454-500` — `snd_usb_mixer_set_ctl_value` (the SET_CUR wrapper, gives us wValue/wIndex/payload semantics).
- `pcm.c:1319-1380` — `retire_capture_urb` (use of `pkt_offset_adj`).
- `stream.c:95` — initial `pkt_offset_adj = 0`.

Project artifacts (all under `emu-usb\`):

- `inf\emuusb-winusb.inf` — WinUSB binding INF for VID `0x041E` + the 4 PIDs.
  **Removed from the tree** along with the rest of the WinUSB/libusbK
  tooling: the approach it belongs to was abandoned (see the banner at
  the top of this section). Recoverable from git history if ever needed.
- `tools\dumper\` — descriptor dumper that produced `research\descriptors.txt`.
- ~~`tools\rate-test\`~~, ~~`tools\cs3-investigate\`~~ — deleted. Both were
  one-shot probes whose conclusion (CS 1) was wrong, and both were built
  against libusbK, which the project no longer uses.
  `windows/tools/test-spdif-clock` does everything they did, over our own driver:
  `--snapshot` (read every selector), `--getx EU SEL LEN` (one read at an
  explicit length), `--apply EU SEL VAL` (targeted hypothesis test). Its
  old `--probe` SET_CUR sweep was removed: a write sweep is a fuzzer.
- `etc/research/nuke-scripts/cleanup-emu.ps1` — old-driver removal (kept for reference).
- `etc/research/nuke-scripts/nuke-creative*` — removes Creative's vendor driver,
  which must go before `emusbk.sys` can bind.
- The WinUSB/libusbK signing helpers (`sign-inf.ps1`,
  `install-cert-and-inf.ps1`) were removed with the rest of that
  tooling. Driver signing now lives in `Invoke-EmuSign` (`Emu.psm1`),
  with the key `Get-EmuSigningCert` picks (the README, *Signing*).
