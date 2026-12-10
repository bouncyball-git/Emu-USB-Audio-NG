# ASIO contract reference notes

Canonical behavior and semantics from the Steinberg ASIO SDK and proven
open-source ASIO drivers. Use this as the authoritative reference when
deciding what our driver should do.

## Lifecycle methods

### `ASIOStart()`

From the Steinberg ASIO SDK header (kxproject mirror, `asio_sdk/asio.h`):

> Start input and output processing synchronously. This will reset the
> sample counter to zero and start the hardware (both input and output).

From `dechamps/ASIOUtil/BUFFERS.md`:

> The audio streaming starts after the ASIOStart() call. Prior to starting
> the hardware streaming the driver will issue one or more `bufferSwitch()`
> or `bufferSwitchTimeInfo()` callbacks to fill its first output buffer(s).
>
> The driver must pre-fill input buffers with silence before the first
> callback.

> In the very first bufferSwitch after ASIOStart(), the sample position
> should be zero, and the time stamp should refer to the very time where
> the stream was started.

**Driver responsibilities at start:**

1. Reset the sample-position counter to **0**
2. Pre-fill all input buffers with silence (so a host that reads-before-fill
   doesn't see garbage)
3. Issue at least one `bufferSwitch()` (or `bufferSwitchTimeInfo()`) so the
   host fills its first output buffer **before** any audio reaches the
   hardware
4. Start the iso/DMA streaming engine

### `ASIOStop()`

> Stops input and output processing altogether. Upon return, the driver
> must in no case call the host's bufferSwitch() routine.

**Driver responsibilities at stop:**

1. Wait for any in-flight `bufferSwitch` callbacks to return — by the time
   `ASIOStop` returns, **no further callback fires are allowed**.
2. Stop the hardware streaming.
3. The SDK does **not** require the driver to drain the hardware queue or
   substitute silence for in-flight buffers. Most drivers just stop
   submitting and let the device's tiny iso pipeline drain (a few ms of
   audio).

### `ASIOOutputReady()`

> Returns `ASE_OK` only when latency reduction is achievable; otherwise
> `ASE_NotPresent` should be returned.

`ASE_NotPresent` means "I do not support this optimisation". Hosts must
treat that as benign (it is **not** a malfunction signal). If the driver
returns `ASE_OK`, the host may call `outputReady()` after writing each
output buffer half, allowing the driver to start D/A conversion sooner.

### `init()`

Called once before any other method. Returns `ASIOTrue` on success,
`ASIOFalse` on failure (with `getErrorMessage` populated). Only called
once per driver instance.

### `init` → `createBuffers` → `start` → … → `stop` → `disposeBuffers`

The canonical order. Drivers typically reject out-of-order calls with
`ASE_InvalidMode`. The host can repeat `start`/`stop` cycles without
re-allocating buffers; `disposeBuffers` is final.

## `bufferSwitch` callback semantics

From the SDK header:

> `bufferSwitch` indicates that both input and output are to be processed.
> The current buffer half index (0 for A, 1 for B) determines the output
> buffer that the host should start to fill, and the input buffer that is
> now filled with incoming data.

**Reading:** `bufferSwitch(idx, directProcess)` is a *one-way notification
to the host*: the driver is telling the host "buffer half `idx` is now your
slot — write outputs into it, read inputs from it". After the host returns
from the callback, the driver is free to consume that output half and
overwrite that input half.

The `directProcess` argument is a hint:
- `ASIOTrue` — the host should process synchronously inside the callback
  (low-latency path)
- `ASIOFalse` — the host may defer to its own scheduling

Most modern hosts always use `directProcess=true`.

## Sample-format conventions

`ASIOSTInt32LSB` is the standard 24-bit-capable host format:
- 4-byte little-endian container per sample
- 24-bit data **left-justified** in the high 24 bits
- Low 8 bits are nominally zero

Conversion to/from packed 24-bit LE (3 bytes per sample):

```c
// ASIOSTInt32LSB → packed 24-bit LE (host audio → device)
out[0] = (in >> 8)  & 0xFF;
out[1] = (in >> 16) & 0xFF;
out[2] = (in >> 24) & 0xFF;     // sign byte (auto-sign-extended on the way back)

// packed 24-bit LE → ASIOSTInt32LSB (device → host audio)
out = (in[0] << 8) | (in[1] << 16) | (in[2] << 24);
```

Channels in ASIO are **split** (one buffer per channel); on the wire to a
USB audio device they are **interleaved**. The bridge is responsible for
the de-/interleave step.

## Seek / pause / fast-forward — NOT a driver concern

The ASIO SDK does **not** define seek semantics. The driver streams
buffers as the host fills them; whatever timeline operation the host
performs (seek, pause, fast-forward, gapless transition) is opaque to
the driver. Two host strategies are common:

1. **Keep the stream running.** Host continues to receive `bufferSwitch`
   callbacks at the steady-state cadence; on seek it simply renders new
   audio (from the new position) into the next half-buffer. This is the
   low-latency path.
2. **Stop and reconfigure.** Host calls `ASIOStop`, optionally
   `setSampleRate`/`disposeBuffers`/`createBuffers`, then `ASIOStart`.
   Used for major changes (rate switch, buffer-size change).

What canonical drivers do during a host
"data starvation" event (host fails to fill its output buffer in time):

- **Nothing special.** They trust the host. Whatever's in the output
  buffer half at the time the driver reads it is what gets played. If the
  host returned without filling, the driver replays stale data from the
  previous fill — which audibly **buzzes** at the buffer cadence.

This is a long-standing host-side concern — at least one popular ASIO
output component has shipped a fix for exactly it, described as glitching
when the host runs out of data to play at very low buffer sizes.

If a host's seek/pause logic stalls its render thread for longer than one
buffer's worth of time, the driver-side audible artifact is a function of
how long the stall lasts — exactly matching "buzz length scales with seek
distance". **The fix lives in the host**, not the driver.

A defensive driver may zero-fill buffers it suspects haven't been written
to (e.g., by detecting `outputReady` not being called, or by tracking
sample-position monotonicity). This is rare and not part of the canonical
contract.

## Threading model

- **Host thread**: calls `IASIO` methods (`init`, `createBuffers`, `start`,
  `stop`, `disposeBuffers`, `getSamplePosition` etc.). May call them from
  any thread but typically serialises them.
- **Driver worker thread**: spawned by `start()`, runs the I/O loop. Calls
  `bufferSwitch` callback synchronously from this thread. Should run at
  `THREAD_PRIORITY_TIME_CRITICAL`.
- **Buffer ownership** alternates between host and driver via `bufferSwitch`.
  Half `idx` is host's after `bufferSwitch(idx)` returns; driver's once it
  resumes consuming.

`stop()` must wait for any in-flight `bufferSwitch` to return before its
own return — see SDK quote above.

## Error codes (relevant subset)

| Code | Value | Meaning |
|------|-------|---------|
| `ASE_OK` | 0 | success |
| `ASE_SUCCESS` | `0x3f4847a0` | "yes I support this" — used by `outputReady` and some `asioMessage` replies |
| `ASE_NotPresent` | -1000 | hardware/feature not present (NOT a generic failure code) |
| `ASE_HWMalfunction` | -999 | hardware malfunction during streaming |
| `ASE_InvalidParameter` | -998 | bad arguments to a method |
| `ASE_InvalidMode` | -997 | method called in the wrong driver state (e.g. `setSampleRate` while running) |
| `ASE_SPNotAdvancing` | -996 | sample-position counter stuck |
| `ASE_NoClock` | -995 | unsupported sample rate |
| `ASE_NoMemory` | -994 | allocation failure |

Hosts that crash on `ASE_NotPresent` from `outputReady` are buggy — but
returning `ASE_OK` and treating `outputReady` as a no-op is also valid
and avoids the crash.

## `asioMessage` from driver to host

The host registers `asioMessage` in the `ASIOCallbacks` struct passed to
`createBuffers`. The driver calls it to send asynchronous notifications
to the host. Canonical messages:

| Selector | Meaning |
|----------|---------|
| `kAsioSelectorSupported` | "do you support selector X?" — driver query |
| `kAsioEngineVersion` | "what ASIO engine version do you implement?" |
| `kAsioResetRequest` | "please tear me down and re-create me; my hardware state is no longer consistent" |
| `kAsioBufferSizeChange` | "the optimal buffer size has changed; please re-do `createBuffers`" |
| `kAsioResyncRequest` | "I missed a buffer; please catch up" |
| `kAsioLatenciesChanged` | "re-query `getLatencies`" |
| `kAsioOverload` | "I'm overloaded — please increase buffer size" |

The driver may issue these from any thread. Hosts handle them by
scheduling reconfiguration on their UI thread (not synchronously in the
audio thread).

## Sources

- [ASIOUtil/BUFFERS.md (Etienne Dechamps)](https://github.com/dechamps/ASIOUtil/blob/master/BUFFERS.md) — canonical analysis of buffer semantics, threading, and host interaction
- [ASIO SDK header (kxproject mirror)](https://github.com/kxproject/kx-audio-driver/blob/master/asio_sdk/asio.h) — original Steinberg comments above each declaration
- Steinberg ASIO SDK 2.x documentation (covering ASIOStart, ASIOStop, bufferSwitch, outputReady semantics)
