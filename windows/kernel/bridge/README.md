# kernel/bridge

A **second kernel driver**: a system-audio bridge, so ordinary Windows
applications — browsers, media players, conferencing, games — can reach the
E-mu hardware through the same mixer and router the DAWs use.

This started as the design, settled 2026-08-21 before any code existed,
and the architecture below is still what ships. Read it as that design
record: where a section says "today", "becomes" or "not decided yet", it
was written before the code, and the code has since settled it (the
Router tab's endpoint buttons, root-enumerated device nodes rather than
`SwDeviceCreate`, test signing like the transport driver). The driver is
built and installed: `kernel/bridge/build.ps1` produces and signs
`emusbk_bridge.sys`, the suite installer stages it (`install.ps1 -Bridge`,
and by default), and it has passed an armed Driver Verifier soak.

---

## Contents

- [What changed since the first ACX design](#what-changed-since-the-first-acx-design)
- [Architecture](#architecture)
- [Why the kernel driver stays off the ring](#why-the-kernel-driver-stays-off-the-ring)
- [Why it must be a kernel driver at all](#why-it-must-be-a-kernel-driver-at-all)
- [The bridge is a first-class matrix endpoint](#the-bridge-is-a-first-class-matrix-endpoint)
- [Sample rate: the bridge does not follow](#sample-rate-the-bridge-does-not-follow)
- [Several bridges](#several-bridges)
- [One slot pool, `Kind` as a property](#one-slot-pool-kind-as-a-property)
- [Naming](#naming)
- [Panel UI changes](#panel-ui-changes)
- [Constraints inherited from the ring format](#constraints-inherited-from-the-ring-format)
- [The loopback source WAS a scaffold - and it is gone](#the-loopback-source-was-a-scaffold---and-it-is-gone)
- [What is deliberately NOT decided yet](#what-is-deliberately-not-decided-yet)

---

## What changed since the first ACX design

An earlier design note settled **ACX itself** — framework choice, WaveRT,
the stream state machine, endpoint registration, and the effort table —
and those still stand.

Its *architecture* is superseded. It was written before the routing hub,
the mixer and the virtual endpoints existed, and it assumed
`emusbk_audio.sys` would talk to `emusbk_usb.sys` in kernel mode and drive the
iso pipes itself: alt selection, EU 12 rate-set, URB pools, format
negotiation, USB power management.

Today that would be **a second claimant on the device**, competing with the
hub for the same single claim and the same crystal — the exact conflict
this project spent a long time arbitrating in user mode. Windows Sound
Settings asking for 48 kHz while the mixer bus runs at 96 kHz, a kernel
driver on one side and the hub on the other, and no node allowed to convert
between them.

So the bridge **never touches the hardware**. It is a virtual endpoint with
nothing behind it, and the hub remains the only thing that clocks a device.

That deletes most of the middle of the old effort table: no alt selection,
no rate-set, no URB pools, no iso state machine, no 4-channel switching, no
USB power management, no in-kernel IOCTL bridge to `emusbk_usb.sys`. What
remains is the part that was always the real work — ACX scaffolding, WaveRT
buffer management, the stream state machine, endpoint registration — plus
moving bytes between the WaveRT buffer and a shared ring.

---

## Architecture

```
Windows applications
      |  WaveRT
emusbk_bridge.sys          ACX, no hardware, no ring, no registry
      |  IOCTL (audio buffers in / out)
bridge agent               INSIDE emusbk_hubd.exe (the hub service), beside the hub
      |  Local\emusbk_virtual_state_v3_<hash>      (the EXISTING ring format)
hub / mixer / matrix       unchanged
```

Three layers, and the middle one is the point:

- **`emusbk_bridge.sys`** does one job — WaveRT buffer to IOCTL and back.
  It has no hardware, no knowledge of E-mu devices, and no relationship to
  `emusbk_usb.sys`.
- **The bridge agent** lives in the hub service, `emusbk_hubd.exe`,
  alongside the hub (`panel/emusbk_bridge_agent.c`; it lived in
  `emusbk_panel.exe` until 2026-09-17, the hub-service plan's step 5).
  It owns a ring per endpoint in the existing virtual format, publishing
  render audio into it and consuming its routed source for the capture pin,
  and publishes its readouts for the panel's Status pane
  (`panel/emusbk_bridge_status.h`).
- **Everything above** — hub, mixer, routing matrix, status pane — needs
  almost no change, because the agent is indistinguishable from a virtual
  endpoint.

The agent must be running for a bridge to carry audio. That is the same
"the hub service must be running" rule the mixer has, and it is why the
endpoints are tied to the service's lifetime (below).

---

## Why the kernel driver stays off the ring

The ring lives in a `Local\`-namespaced section — session-relative,
resolving to `\Sessions\<n>\BaseNamedObjects`. A kernel driver has no
session context, so it would need the `\Sessions\...` path, its own
security descriptors, and careful handling of a section whose creator has
died.

That is precisely the class of cross-boundary state that has already cost
this project real time in USER mode — stale claims, shared blocks
outliving their writer. Doing it across the kernel boundary as well, for no
gain, is not a trade worth making. The agent is a normal user-mode process
and the ring contract stays exactly as it is.

---

## Why it must be a kernel driver at all

There is no supported way to create a Windows audio endpoint from user
mode.

- **APO** (Audio Processing Object) is user-mode, but it *processes* audio
  for an endpoint that already exists. It cannot create one, and it is
  installed by a driver anyway.
- **UMDF** does not support audio. ACX is KMDF-based; PortCls is kernel.
- **WASAPI loopback** is the one useful user-mode trick and it covers half
  the requirement with zero install: it can capture whatever the current
  default device is playing and feed that in as a source. But it captures an
  *existing* endpoint, so something else must be the default device —
  typically the onboard chip — and its clock and latency come with it. It
  offers nothing in the other direction: Windows applications still could
  not record FROM the mixer.

Both directions are required, so: kernel.

---

## The bridge is a first-class matrix endpoint

Not merely a mixer member. It gets a row and a column like a Vasio, and can
bind directly to a virtual or to hardware:

| Cell | Meaning |
|---|---|
| `Bridge1 -> Mixer` | Windows audio joins the mix |
| `Bridge1 -> Vasio2` | Windows audio straight into a DAW |
| `Bridge1 -> 0204` | Windows audio straight to hardware, no mixer |
| `Mixer -> Bridge1` | Windows applications record the mix |
| `Vasio1 -> Bridge1` | a DAW's output into Windows applications |
| `0204 in -> Bridge1` | a device's inputs into Windows applications |

Every existing routing rule applies unchanged: direct routes never resample
and obey the source's rate, the mixer is the one conversion node, each
destination column takes a single source, and no loop is expressible.

---

## Sample rate: the bridge does not follow

This is the only place a bridge is not just another Vasio, and it is a
deliberate decision rather than a limitation to fix later.

A Vasio's rate comes from its DAW, and when a source imposes a different
rate the DAW is told: `canSampleRate` refuses everything else and
`kAsioResetRequest` fires. Hosts comply — measured across three of them,
which prompted, warned and re-initialised silently respectively.

A bridge's "host" is the Windows audio engine, and its rate is whatever the
endpoint is set to in Sound Settings. An endpoint's format CAN be changed
from the driver, but Windows handles that by tearing down every stream on
it: an audible glitch, and some applications do not come back cleanly.

**So the bridge behaves like a DAW that refuses to follow.** A direct route
to or from it works when the rates agree; when they do not, route through
the Mixer, which converts. That is the same rule already documented for a
source that will not follow the bus — deliberate silence rather than
accidental resampling, and the panel says so.

Windows shared mode is typically 48 kHz whatever the bus is doing, so in
practice the mixer path is the normal one, and it is exactly what r8brain
and the input drift servo exist for.

---

## Several bridges

Supported, and the reason is **per-application routing**: Windows has
per-app output/input selection in Sound Settings, so several endpoints let
the browser go into the mix while conferencing goes straight to a headphone
device and a game goes into a DAW. A single endpoint cannot do that — by
the time the audio reaches us the Windows mixer has already summed it.

**One device node per bridge**, capped at **8**. BUILT AS root-enumerated
PnP nodes created with SetupDi by an elevated helper
(`panel/emusbk_bridgedev.exe`), not with `SwDeviceCreate` as first planned:
`SwDeviceCreate` needs elevation AND a creator that stays alive, and the
panel is neither, so the node had to be persistent anyway. "The agent is
not running" is expressed through jack presence instead (below).

Two mechanisms, and they mean different things rather than duplicating:

- **Existence** — the user created this bridge in the panel. It is in Sound
  Settings and applications can select it.
- **Jack presence** — is it actually carrying audio right now: agent
  running, route assigned. When it is not, the driver reports the jack
  disconnected, Windows shows *"Not plugged in"* and hides it by default,
  and applications stop choosing it instead of playing into a dead endpoint.

That is the same distinction the matrix already draws between a route being
ticked and a route flowing — the dot versus the green background — which is
a pleasing accident rather than a designed symmetry, but worth keeping.

**One INF, one driver binary, N device nodes.** The INF declares a single
hardware ID; every instance created with `SwDeviceCreate` presents it, so
PnP loads the same driver. Instances are distinguished by instance ID, not
by package. Stage the driver package once; create and destroy instances at
runtime without touching it again. Creating them needs elevation; using
them does not — the same shape as `Add virtual...` today.

**Lifetime is the agent's** - the hub service's since step 5 of
the hub-service plan, the panel's before it. `SwDeviceCreate` can
persist a device beyond its creator, but a bridge cannot carry audio
without the agent, so an endpoint that outlived it would sit in Sound
Settings as a permanent dead end.

---

## One slot pool, `Kind` as a property

Virtual endpoints and bridges share **one pool of 32 slots**. A slot is an
ENDPOINT, and what kind it is is a property of it:

```
HKLM\SOFTWARE\emusbk\VirtualSlots\<i>\Name = "Bridge1"
                                  \Kind = virtual | bridge
```

This falls out of how the code already works: everything downstream is keyed
by the bare NAME — the ring hash, the routing keys, the matrix row and
column labels, the mixer member list. The CLSID is only a *consequence* of
being a slot, and only for virtuals.

The payoff is that no array changes.
`routing[1 + MAX_VIRT_SLOTS + MAX_DEVS]`, `matrix_row_sel[]`,
`matrix_col_w96[]`, `virtuals[]` are all already sized for 32 endpoints and
stay exactly as they are. No parallel arrays, no second index space to keep
in step, and no chance of the two drifting.

Two sub-caps rather than two pools:

- **32 total** endpoints — the CLSID table's size, and the matrix's width
- **8 of them** may be bridges — limited by device instances, not by the panel

> **`DllRegisterServer` MUST skip bridge slots.** It currently emits an ASIO
> entry for every bound slot. A bridge slot getting one would appear in DAW
> dropdowns as an ASIO driver that cannot stream. `Kind` is what prevents
> that, and it is also what tells the merge logic not to renumber or reclaim
> those slots.

---

## Naming

Default names are `Bridge1`...`Bridge8`, the same shape as `Vasio1`...,
continuing from the highest existing number of that kind.

The Windows endpoint reads **`Speakers (Emusbk Audio Bridge1)`** /
**`Microphone (Emusbk Audio Bridge1)`**. The prefix is presentation only:
the matrix, the ring hash and the routing keys all use the bare name,
exactly as virtuals do.

The friendly name set at `SwDeviceCreate` time becomes the endpoint name in
Sound Settings, the matrix label AND the ring's hash — one string, three
roles. So renaming a bridge is a rename of its ring, exactly like renaming
a virtual is today, and the same cleanup applies.

---

## Panel UI changes

The Router tab's buttons become endpoint-generic:

| Today | Becomes |
|---|---|
| `Add virtual...` | `Add endpoint...` |
| `Rename virtual` | `Rename endpoint` |
| `Delete virtual` | `Delete endpoint` |

The Add dialog gains a **type switcher**: Virtual ASIO or Bridge.

> **The "of N available" line must follow the type selection.**
>
> `CountFreeVirtualSlots()` is currently a global fact — it walks the 32
> slots and nothing else — and the dialog leans on it in four places:
> `WM_INITDIALOG` (writes the label ONCE), the preview builder's clamp, the
> Count field's `EN_KILLFOCUS` clamp, and `IDOK`'s final validation.
>
> With a switcher that number becomes a property of the SELECTED TYPE, so it
> must be recomputed when the switcher moves and all four sites must ask the
> same per-type function.
>
> Missing one fails quietly, which is why it is written down here: the label
> is set once, so switching type after the dialog opens leaves it reading
> "of 27 available" while bridges are capped at 8 — a wrong number with
> nothing to signal it. And a stale clamp lets IDOK truncate silently after
> the user has committed. The existing code already worries about exactly
> this: there is a comment explaining that the preview clamps BEFORE
> describing, because "a preview that promised 40 endpoints would be
> describing something that cannot happen." A stale availability count is
> the same bug wearing a different hat.

Name validation is per-pool AND across pools: `ValidateVirtualName` rejects
a name already used by another slot, and that must stay true across kinds —
a `Bridge1` and a `Vasio1` sharing a name would collide in the routing keys
and the ring hash, which are keyed by bare name.

---

## Constraints inherited from the ring format

Reusing `EmuVirtualSharedState` is the whole reason the rest of the system
needs no changes. Three of its properties bind the bridge:

- **Stereo, compile-time.** `EMU_VRING_CHANNELS` is 2. Windows shared mode
  is stereo, so this is fine — but a bridge can never carry 5.1 without the
  multi-channel-virtuals work.
- **int32 interleaved.** The driver should advertise a format that maps
  straight across rather than converting twice.
- **The shared struct has NO room left.** `open_pid` consumed the last
  reserved word, and the next field added must grow the struct AND bump the
  mapping name — a stale consumer would otherwise map the wrong size and the
  ring reads as absent. If the bridge needs a new shared field it goes in a
  SEPARATE block, exactly as `EmuVirtualStats` did for this reason.

One capacity note, not an objection: the mixer's member limit is **16
total**, shared with everything else. Eight bridges all ticked into `Mixer`
would take half of it before a single Vasio or hardware capture row. In
practice nobody routes all eight to the mix — the point of having several is
per-app separation — and the failure is the truncation message rather than
silence.

---

## The loopback source WAS a scaffold - and it is gone

Before the driver existed, `panel/emusbk_panel_bridge.c` captured the
default render endpoint in WASAPI loopback mode. That is how the whole
user-mode half was built and proven with no kernel code at all, and it
worked: a bridge reached the mixer, another virtual, and hardware
directly, all on real audio.

It was never a feature, and it was REMOVED when the driver landed rather
than kept as an option. The agent now reads the driver
(`IOCTL_EMUBRIDGE_READ_RENDER`); the replacement was as contained as
predicted, because the agent already owned the ring, the lifetime, the
matrix integration and the direct-hardware route, so only the SOURCE
changed.

Kept here because each reason it had to go is a property of taps in
general, and someone will eventually propose one again:

- it tapped whatever the DEFAULT device was, so the audio played out of
  that device AND appeared in the mixer. A bridge is meant to be a
  destination; that is a tap.
- it inherited that device's clock and latency, which is why the direct
  Bridge —> hardware route needed a cushion it would not otherwise want.
- it could not carry the capture direction at all, so half the matrix
  was unimplementable while it was the source.
- an app in WASAPI EXCLUSIVE mode bypasses the Windows mixer, so a
  loopback tap saw NOTHING - which reads as a bug to anyone who does not
  know the tap is there.

> **That last point is the one to be careful quoting.** It describes the
> TAP, not this driver. A bridge endpoint is a real endpoint, so an
> exclusive client opens it directly and is carried at its own rate:
> confirmed on hardware with a player (exclusive) at 44.1 kHz on a
> `Bridge1 -> 0204` direct route while the mixer bus sat idle at 48 kHz.
> Exclusive mode is in fact the BEST case here - it bypasses the Windows
> engine's mixing and rate conversion, and nothing in the direct route
> resamples, so the app's samples reach the wire unchanged.

---

## What is deliberately NOT decided yet

- **Signing.** A virtual audio driver still needs attestation signing to
  install on a normal machine. That is the same gate as `emusbk_usb.sys`,
  so it is one process rather than a new class of problem
  — but the bridge cannot ship before signing is solved.
- **The IOCTL contract** between `emusbk_bridge.sys` and the agent: buffer
  sizes, how the WaveRT position is reported, how the agent is told a stream
  started or stopped.
- **Format list.** Which rates and formats each endpoint advertises to
  Windows. Short and fixed is the intent, since the mixer resamples.
- **Latency.** Windows shared mode adds ~10 ms before we see a sample.
  Irrelevant for browsers and conferencing, which is the entire point of the
  feature; worth measuring rather than assuming for the direct-to-hardware
  routes.
