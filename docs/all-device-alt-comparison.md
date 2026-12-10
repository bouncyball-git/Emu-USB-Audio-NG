# AS-alt comparison across the E-mu USB family

Cross-device analysis of every AudioStreaming alt setting exposed by the
0204, Tracker Pre, 0404 and 0202 USB descriptors. Source data: the live USB
descriptor dumps in this folder (`Dump - E-mu 0204 USB.txt`,
`Dump - E-mu Tracker Pre USB.txt`, `Dump - E-mu 0404 USB.txt`,
`Dump - E-mu 0202 USB.txt`). The 0202 was dumped on 2026-10-31, when one
arrived: its alt set is the Tracker Pre's exactly (see that section).

The point of this exercise is to figure out **which (rate × channel-count
× HS-mode) combinations are physically supported by the firmware on each
device**, and from that derive **what the ASIO control panel's rate /
channel / poll-mode dropdowns should expose per PID**. Today the panel's
behavior is mostly inferred from the engine's `kDeviceCapabilities` table;
this document is the firmware-of-record version of those rules.

---

## Per-device alt inventory

### E-mu 0204 USB

`bNumInterfaces=3`. AS-OUT (iface 1) has 16 active alts, AS-IN (iface 2)
has 10 active alts. Both directions speak only 24-bit PCM.

| Iface | Alt | ch | bits | rate (kHz) | HS-mode | `wMaxPacketSize` |
|---|---|---|---|---|---|---|
| 1 (OUT) | 1 | 2 | 24 | 44.1 | HS-4 | 270 |
| 1 (OUT) | 2 | 2 | 24 | 44.1 | HS-3 | 142 |
| 1 (OUT) | 3 | 2 | 24 | 48 | HS-4 | 294 |
| 1 (OUT) | 4 | 2 | 24 | 48 | HS-3 | 154 |
| 1 (OUT) | 5 | 2 | 24 | 88.2 | HS-4 | 534 |
| 1 (OUT) | 6 | 2 | 24 | 88.2 | HS-3 | 274 |
| 1 (OUT) | 7 | 2 | 24 | 96 | HS-4 | 582 |
| 1 (OUT) | 8 | 2 | 24 | 96 | HS-3 | 298 |
| 1 (OUT) | 9 | 2 | 24 | 176.4 | HS-3 | 538 |
| 1 (OUT) | 10 | 2 | 24 | 192 | HS-3 | 586 |
| 1 (OUT) | 11 | **4** | 24 | 44.1 | HS-4 | 540 |
| 1 (OUT) | 12 | **4** | 24 | 44.1 | HS-3 | 280 |
| 1 (OUT) | 13 | **4** | 24 | 48 | HS-4 | 588 |
| 1 (OUT) | 14 | **4** | 24 | 48 | HS-3 | 304 |
| 1 (OUT) | 15 | **4** | 24 | 88.2 | HS-3 | 544 |
| 1 (OUT) | 16 | **4** | 24 | 96 | HS-3 | 592 |
| 2 (IN) | 1-10 | 2 | 24 | (mirrors OUT alts 1-10) | | |

Notes:
- 4-channel mode is **OUT-only**. AS-IN has no 4-ch alts.
- 4-ch alts only go up to 96 kHz (no 4-ch at 176.4 or 192).
- HS-4 (1 ms polling) is available at 44.1/48/88.2/96 kHz in 2-ch, but
  only at 44.1/48 in 4-ch.
- 176.4/192 kHz is HS-3 (0.5 ms polling) only — packets too large for HS-4.

### E-mu Tracker Pre USB

`bNumInterfaces=3`. AS-OUT and AS-IN each have 11 active alts. Strictly
2-channel, 24-bit, no 4-ch mode.

| Iface | Alts | ch | bits | rates × HS-modes |
|---|---|---|---|---|
| 1 (OUT) | 1-10 | 2 | 24 | full 6-rate ladder, HS-4 + HS-3 where rate allows |
| 1 (OUT) | 11 | 2 | 24 | **48 kHz HS-4** — duplicate of alt 3 (firmware quirk; identical `mps=298 bInterval=4`) |
| 2 (IN) | 1-10 | 2 | 24 | mirrors OUT |
| 2 (IN) | 11 | 2 | 24 | duplicate of alt 3 again |

Notes:
- Tracker Pre is the simplest of the three at the firmware level — no 4-ch,
  no 16-bit, no special-case alts.
- The duplicate alt 11 is a firmware oddity. Functionally redundant with
  alt 3; probably intended as a "default" or "legacy" alt for a specific
  host. The driver can ignore it (alts 1-10 cover every meaningful case).

### E-mu 0202 USB (dumped 2026-10-31)

**Identical to the Tracker Pre**: `bNumInterfaces=3`, 11 alts per
direction, alts 1-10 the 2-channel 24-bit ladder with the same
`wMaxPacketSize` values, and the same duplicate 48 kHz HS-4 alt 11 on both
interfaces. The whole descriptor matches the Tracker Pre's except the
configuration's `bMaxPower` (450 mA; the Tracker Pre declares 500 mA).
Both are `bmAttributes` `0x80`, bus-powered.

### E-mu 0404 USB

`bNumInterfaces=4` (the extra interface is MIDIStreaming, not relevant
here). AS-OUT (iface 1) has 18 active alts, AS-IN (iface 2) has 16.

| Iface | Alts | ch | bits | rates × HS-modes |
|---|---|---|---|---|
| 1 (OUT) | 1-10 | 2 | 24 | full 6-rate ladder (identical `mps` to the Tracker Pre and 0202 at matching rates; the 0204's HS-4 alts are 4 bytes smaller - see below) |
| 1 (OUT) | 11-16 | **4** | 24 | 44.1/48 with HS-3+HS-4; 88.2/96 HS-3-only — same pattern as 0204 OUT alts 11-16 |
| 1 (OUT) | 17 | 2 | **16** | 44.1 kHz HS-4 (`mps=184`) — **unique to 0404** |
| 1 (OUT) | 18 | 2 | **16** | 48 kHz HS-4 (`mps=200`) — **unique to 0404** |
| 2 (IN) | 1-10 | 2 | 24 | full 6-rate ladder |
| 2 (IN) | 11-16 | **4** | 24 | 44.1/48 HS-3+HS-4, 88.2/96 HS-3-only |

Notes:
- 4-channel mode is **bidirectional** on the 0404 (unlike the 0204, which
  is 4-out-only). USB channels 3-4 in 4-ch mode go to S/PDIF.
- The two **16-bit** OUT alts (17, 18) at 44.1/48 kHz HS-4 are almost
  certainly for **AC-3 / DTS passthrough** — AC-3 bitstreams are 16-bit
  linear PCM by spec. The driver should auto-select these only when the
  host signals an AC-3 stream; user-mode shouldn't expose "16-bit
  recording mode" anywhere.

---

## Common-across-the-family baseline

The following 10 profiles are present on **every device in both
directions** (the 0202's column is the Tracker Pre's). The firmware shares
its 2-ch 24-bit AS template across the family, with one exception found
when the 0202 was compared (2026-10-31): the **0204's four HS-4 OUT alts
are 4 bytes smaller** - `wMaxPacketSize` 270 / 294 / 534 / 582 at 44.1 /
48 / 88.2 / 96 kHz, where the Tracker Pre, the 0404 and the 0202 all
declare 274 / 298 / 538 / 586. The HS-3 alts are the same on all four.
(This section used to call the values byte-identical across the family;
the 0204 table above always said otherwise.)

| Profile | 0204 | Tracker Pre | 0404 |
|---|---|---|---|
| 2 ch / 24 bit / 44.1 kHz / HS-4 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / 44.1 kHz / HS-3 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / 48 kHz / HS-4 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / 48 kHz / HS-3 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / 88.2 kHz / HS-4 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / 88.2 kHz / HS-3 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / 96 kHz / HS-4 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / 96 kHz / HS-3 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / **176.4 kHz** / HS-3 | ✓ ✓ | ✓ ✓ | ✓ ✓ |
| 2 ch / 24 bit / **192 kHz** / HS-3 | ✓ ✓ | ✓ ✓ | ✓ ✓ |

`✓ ✓` = present in both AS-OUT and AS-IN. HS-4 is unavailable at
176.4 / 192 kHz on **every** device — packet sizes too large to fit in a
1 ms USB frame. That's a USB bandwidth limit, not a device limit, and
applies family-wide.

## Differences worth knowing

| Profile | 0204 | Tracker Pre | 0404 |
|---|---|---|---|
| **4 ch** / 24 bit / 44.1 kHz / HS-4 | OUT-only | — | OUT + IN |
| 4 ch / 24 bit / 44.1 kHz / HS-3 | OUT-only | — | OUT + IN |
| 4 ch / 24 bit / 48 kHz / HS-4 | OUT-only | — | OUT + IN |
| 4 ch / 24 bit / 48 kHz / HS-3 | OUT-only | — | OUT + IN |
| 4 ch / 24 bit / 88.2 kHz / HS-3 | OUT-only | — | OUT + IN |
| 4 ch / 24 bit / 96 kHz / HS-3 | OUT-only | — | OUT + IN |
| **2 ch / 16 bit** / 44.1 kHz / HS-4 | — | — | OUT only |
| 2 ch / 16 bit / 48 kHz / HS-4 | — | — | OUT only |

Three family differences fall out of this:

1. **4-channel mode** is a **0204 OUT-only / 0404 both-direction** feature.
   Tracker Pre is strictly 2-channel.
2. **16-bit alts** are unique to the **0404 OUT** at 44.1/48 only — most
   likely for AC-3 / DTS passthrough.
3. **Tracker Pre's duplicate alt 11** (extra 48 kHz HS-4) is a firmware
   oddity, redundant with alt 3. The 0202 has it too.

---

## ASIO panel policy per device

Translating the firmware reality above into the rate / channel /
poll-mode dropdowns the panel should expose, with the right grey-out
rules so the user can't pick a combination that has no backing alt.

### 0204 USB

| Panel control | Behaviour |
|---|---|
| **Channels (I/O)** | `2 in / 2 out (stereo)` — default. `2 in / 4 out (use phones as Aux 3/4)` — selectable. **Greyed out at 176.4 / 192 kHz** because no 4-ch alts exist there |
| **Sample rate** | 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz |
| **USB poll mode** | `0.5 ms (HS-3)` always available. `1 ms (HS-4)` available at **2-ch all rates ≤ 96 kHz** and **4-ch 44.1/48 only**. Greyed elsewhere |
| **Bit depth** | Fixed 24-bit (no 16-bit alts in firmware) |

This already matches what the engine's `kDeviceCapabilities` row encodes
(`supports_4ch=true`, `supports_multi_clock=false`). The "4-ch greyed at
176.4/192 kHz" rule is the only piece worth double-checking is wired.

### Tracker Pre USB

| Panel control | Behaviour |
|---|---|
| **Channels (I/O)** | Fixed `2 in / 2 out` — no channel selector at all. The dropdown should be hidden / read-only |
| **Sample rate** | 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz |
| **USB poll mode** | `0.5 ms (HS-3)` always available. `1 ms (HS-4)` at **all rates ≤ 96 kHz**. Greyed at 176.4 / 192 |
| **Bit depth** | Fixed 24-bit |

Simplest panel of the three. The duplicate alt 11 is an internal driver
concern — just don't pick it.

### 0404 USB

| Panel control | Behaviour |
|---|---|
| **Channels (I/O)** | `2 in / 2 out` — default. `4 in / 4 out` — selectable (channels 3-4 → S/PDIF; both directions support 4-ch unlike the 0204 which is 4-out-only). **Greyed at 176.4 / 192 kHz** |
| **Sample rate** | 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz |
| **USB poll mode** | `0.5 ms (HS-3)` always available. `1 ms (HS-4)` at **2-ch ≤ 96 kHz** and **4-ch 44.1/48 only**. Greyed at 176.4/192 in either channel mode and at 88.2/96 in 4-ch |
| **Bit depth** | Fixed 24-bit (panel hides the 16-bit alts; driver auto-selects them only for AC-3 / DTS pass-through) |
| **Clock source** | `Internal` / `External S/PDIF`. Not derived from AS alts but from `kDeviceCapabilities.supports_multi_clock=true`. S/PDIF lock state comes from the device's status interrupt EP (`0x83 mps=2 bInterval=10`), not from the AS alt set |

### Cross-device summary of what changes per PID

| Panel control | 0202 (descriptors = Tracker Pre's) | 0204 | Tracker Pre | 0404 |
|---|---|---|---|---|
| Sample rate dropdown (six rates) | same 6 rates | same 6 rates | same 6 rates | same 6 rates |
| Channel-mode toggle | hidden (fixed 2/2) | 2/2 ↔ 2/4 | hidden (fixed 2/2) | 2/2 ↔ 4/4 |
| 4-ch direction asymmetry | n/a | OUT-only | n/a | both directions |
| HS-3 / HS-4 toggle | yes (Tracker Pre's rules) | yes (with grey rules) | yes (simpler grey rules) | yes (more grey rules) |
| 16-bit support | n/a | n/a | n/a | hidden / AC-3 only |
| External clock source | n/a | n/a | n/a | yes (S/PDIF) |

---

## Implementation notes

The engine's existing `kDeviceCapabilities` table captures `default_out`,
`supports_4ch`, and `supports_multi_clock` per PID. What's **missing** to
implement the panel rules above cleanly:

- A **per-rate × per-channel × per-direction "HS-4 available" flag**.
  Today the engine tries HS-4 and falls back to HS-3 reactively, which
  works at runtime but is invisible at panel-paint time. The panel should
  grey out unsupported combos *before* the user picks them.
- A **`external_clock_via_spdif` capability flag**, separate from
  `supports_multi_clock` (the latter is currently just a boolean used for
  hint-text purposes; the new flag drives an actual UI element).
- A **`supports_4ch_in` flag distinct from `supports_4ch_out`**. Today the
  single `supports_4ch` flag is direction-agnostic — fine for the 0404
  (both directions support 4-ch) but wrong for the 0204 (only OUT does).
- An **HS-mode auto-pick rule** that handles "176.4/192 forces HS-3" /
  "4-ch 88.2/96 forces HS-3" without the user having to know.

These could go into an extended `kDeviceCapabilities` row, or into a
small per-PID `AltMatrix` struct keyed by `(direction, rate, channels)
→ {hs3_alt, hs4_alt}` with `0xFF` meaning "no alt available". The
matrix-form is more verbose but lets the panel render grey-out state
without any conditional logic — just look up and check for `0xFF`.

## Open items

- ~~**Capture a 0202 dump and update this document.**~~ **Done
  2026-10-31**: `docs/Dump - E-mu 0202 USB.txt`; the 0202's alts are the
  Tracker Pre's exactly, alt 11 included.
- **Validate the Tracker Pre alt 11 oddity.** Does the device actually
  prefer alt 11 over alt 3 in any host configuration, or is alt 11 dead
  weight? Worth checking against the ALSA driver source to see whether
  it's marked specially.
- ~~**Confirm the 0404's 16-bit alts are AC-3 only.**~~ **Resolved 2026-05-06.**
  Test utility `windows/tools/test-16bit/test-16bit.exe` streamed a 1 kHz
  16-bit linear-PCM sine wave on alt 18 (and alt 17 at 44.1 kHz). URBs
  were accepted (no submission errors), but both analog and S/PDIF
  outputs were silent **and** the device's front-panel `Direct Monitor`
  + `S/PDIF` LEDs went dark for the duration of the test. Per the 0404
  manual page 47: "When the 0404 USB 2.0 is receiving AC-3, the Direct
  Monitor and S/PDIF LEDs will NOT be lit." The firmware automatically
  switches into AC-3 passthrough mode when streaming starts on alts
  17/18 and routes everything to a silent sink unless the bytes are
  properly IEC-61937-framed AC-3 / DTS. Conclusion: **alts 17/18 are
  strictly AC-3 passthrough — not usable as a 16-bit linear PCM playback
  mode**. The panel should not expose them.

## References

- `Dump - E-mu 0204 USB.txt`, `Dump - E-mu Tracker Pre USB.txt`,
  `Dump - E-mu 0404 USB.txt` — the raw descriptor dumps this analysis
  is built on.
- `Info - E-mu 0204 USB.md`, `Info - E-mu Tracker Pre USB.md`,
  `Info - E-mu 0404 USB.md` — the per-device specification documents
  this analysis informs.
- `ASIO-plan.md` — the broader ASIO driver implementation plan that
  the panel rate/channel logic plugs into.
- Engine: `kDeviceCapabilities[]` in `windows/asio/emusbk_asio.cpp:152-159` —
  the existing per-PID capability table that needs extending.
