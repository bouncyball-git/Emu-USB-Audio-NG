// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_engine.h
//
// Reusable streaming engine over emusbk_usb.sys. Encapsulates everything ALSA's
// snd_usb_endpoint + Creative's emusba10 USB-iso recipe needs:
//
//   - device interface lookup, file open
//   - alt deselect → target alt → EU 12 SET_CUR rate-set (correct order)
//   - URB pool with OVERLAPPED I/O, multiple URBs in flight
//   - synced_next_packet_size with floor/ceil alternation for fractional rates
//   - feedback EP 0x81 read with freqshift autodetect (HS Q16.16)
//   - implicit-feedback handling for iface 2 recording
//
// User-mode callers (the ASIO DLL, the routing hub, the control panel,
// and the smoke tools under etc/tools/) link this engine and only deal
// with the per-packet audio callback.
//
// References (all lines from etc/research/linux-alsa-usb/):
//   endpoint.c:89        get_usb_high_speed_rate
//   endpoint.c:163-180   synced_next_packet_size
//   endpoint.c:186-207   next_packet_size (non-feedback fallback)
//   endpoint.c:216-234   snd_usb_endpoint_next_packet_size (dispatch)
//   endpoint.c:912-945   endpoint_set_interface (retry-with-backoff)
//   endpoint.c:1361-1409 data_ep_set_params (init pps/packsize/freqn etc.)
//   endpoint.c:1749-1898 snd_usb_handle_sync_urb
//   pcm.c:670-699        snd_usb_pcm_prepare init order
//   quirks.c:1731-1767   set_format_emu_quirk (EU 12 SET_CUR)
//
// The hardware findings behind this (docs/findings.md):
//   §5 Sample rate          — the rate is set by EU 12 SET_CUR, selector 0x03
//   §7 Isochronous streaming — a Windows iso URB spans at least one USB
//                              frame; the vendor's HS-3 recipe is 2 packets
//                              per URB with chained StartFrame

#pragma once

#define WIN32_LEAN_AND_MEAN
#include "emusbk_transport.h"   // EmusbkDeviceInfo lives there; emusbk_os.h comes with it
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque engine handle.
typedef struct EmusbkEngine EmusbkEngine;

// Per-packet audio callback.
//
//   user      = whatever was passed to EngineOpen(..., user)
//   buf       = packet audio data, interleaved 24-bit packed LE
//   bytes     = packet length in bytes
//   frames    = bytes / bytes_per_frame (varies for fractional rates)
//
// For playback (OUT): callback fills `bytes` of audio into `buf`.
// For recording (IN): callback consumes `bytes` of audio from `buf`.
//
// Return 0 to continue streaming, non-zero to request EngineRun stops
// after the current URB completes.
//
// Called on the thread that calls EngineRun. Each engine instance is
// driven by exactly one such thread; a process may run several engines
// concurrently (the hub runs a pump plus one capture engine per device).
typedef int (*EmusbkPacketCb)(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames);

// Engine open-time configuration.
typedef struct {
    unsigned char iface;            // 1 = playback (EP 0x01 OUT), 2 = record (EP 0x82 IN)
    unsigned char alt;              // alt setting number; per ALT table inside engine
    // 0..5 (44.1/48/88.2/96/176.4/192k); -1 to skip the rate-set entirely.
    // NOTE the sentinel differs from expect_channels below: 0 here is a
    // real value (44.1k) that the open cross-checks against the alt row,
    // NOT "unspecified". A memset-zeroed cfg therefore asserts 44.1 kHz
    // and will refuse every other rate. Always set this explicitly.
    int           rate_id;
    int           packets_per_urb;  // 0 = auto (1 for HS-4 alts, 2 for HS-3 alts)
    int           no_sync;          // 1 = disable feedback-driven synced_next_packet_size
    int           uniform_urb;      // 1 = compute frames once per URB (same size all packets)
    int           urbs_in_flight;   // 0 = default (8); range [2..32]. Lower = less
                                    // latency but less margin for scheduling jitter
                                    // (more chance of crackling on weak controllers).
    // Per-packet offset adjustment for IN URBs: bytes to skip at the start of
    // each captured packet before passing to the user callback. ALSA's
    // quirks.c set_format_emu_quirk sets this to 4 at >=176.4kHz (the only
    // rates ALSA forces onto HS-3 alts). Empirically the 0204 prepends a
    // 4-byte header to *every* HS-3 IN packet — Linux just doesn't notice
    // because it picks HS-4 alts at lower rates.
    //   -1 = auto: 4 for HS-3 IN alts, 0 otherwise.
    //   any non-negative value overrides the auto default.
    int           pkt_offset_adj;

    // What the CALLER believes it asked for, cross-checked against the
    // alt table at open. 0 = do not check.
    //
    // The table is keyed by (iface, alt) with no device dimension, but
    // alt NUMBERING is device-specific: the Tracker Pre's alt 11 is
    // 2-channel/48k while the table calls alt 11 "4-channel/44.1k".
    // Nothing selects it today only because that device has
    // supports_4ch false — a capability flip, or a new device, would
    // silently produce wrong packet sizes, which is corrupted audio
    // rather than a clean failure.
    //
    // Stating the expectation makes the mismatch impossible to miss:
    // rate_id is already cross-checked, and this pins the channel count
    // too, so a row that means something else on this device is
    // rejected instead of used.
    int           expect_channels;  // 2 or 4; 0 = unchecked
} EmusbkEngineCfg;

// Read-only metadata about an opened engine.
typedef struct {
    unsigned char  iface;
    unsigned char  alt;
    unsigned char  channels;          // 2 or 4
    unsigned char  bytes_per_frame;   // = channels * 3
    unsigned int   rate_hz;
    int            is_in;             // 1 if recording (IN), 0 if playback (OUT)
    int            packets_per_urb;
    unsigned int   pps;               // packets per second (8000 >> datainterval)
    unsigned int   sample_rem;        // rate % pps (for fractional alternation)
    unsigned int   packsize_lo;       // floor frames per packet
    unsigned int   packsize_hi;       // ceil  frames per packet
    unsigned int   max_urb_bytes;     // worst-case URB allocation size
    unsigned int   urbs_in_flight;    // pipeline depth in URBs (1 ms each)
    unsigned int   pipeline_frames;   // urbs_in_flight × rate / 1000 — frames the
                                      // engine has buffered between user callback
                                      // and device. Used for ASIO getLatencies.
} EmusbkEngineInfo;

// Stats accumulated during EngineRun.
typedef struct {
    unsigned int      data_urbs_completed;
    unsigned int      data_urbs_errored;
    unsigned long long data_bytes_total;
    unsigned int      fb_urbs_completed;
    unsigned int      fb_urbs_errored;
    unsigned int      fb_packets_seen;
    unsigned int      fb_packets_invalid;
    unsigned int      fb_last_raw;
    unsigned int      freqn;          // nominal Q16.16 frames-per-microframe
    unsigned int      freqm;          // current freqm (tracks device crystal)
    int               freqshift;
    double            elapsed_s;
    // HS-3 IN packets carry a 4-byte length prefix that must equal the
    // packet length. Packets where it did not, and how many of those
    // the run could realign by finding the prefix a few bytes in - the
    // shape of a stale partial packet left in the device's IN FIFO by a
    // previous stream (reported on macOS; seen here 2026-10-31 after a
    // 1 ms capture, on the CA0189 boxes). bad - resync = packets DROPPED,
    // not delivered: their bytes were not this stream's audio.
    unsigned int      in_hdr_bad;
    unsigned int      in_hdr_resync;
    // Packets whose prefix word was all-zero: the startup form (the first
    // few packets of a stream, before the device writes). Counted so a
    // run can show the stream started clean; not a fault.
    unsigned int      in_hdr_zero;
    // The feedback word arrived as nominal with its fraction encoded
    // over 64000 instead of 65536 (the CA0189 boxes); the engine reads
    // it as nominal. See EpStateHandleFb.
    unsigned int      fb_enc64000;
    // Data URBs that errored BEFORE the run's first clean completion - the
    // start transient of a stream that has just opened (a restart at a new
    // rate fails its first capture URB). Kept out of data_urbs_errored, which
    // is what every "dropouts" / "USB err" readout shows: a deliberate
    // restart is not a dropout. See EngCountDataError.
    unsigned int      data_urbs_start_errored;
} EmusbkEngineStats;

// Open the engine for a given config. Performs:
//   1. CreateFile against the emusbk device interface
//   2. Park current alt (SetAlt 0)
//   3. Engage target alt (SetAlt cfg->alt with retry)
//   4. SET_CUR rate-id on EU 12 (selector 0x03) if cfg->rate_id >= 0 -
//      left out when the box's other direction streams at that rate already
//   5. Allocate URB pools (data + feedback if playback)
//   6. Init EpState (pps, packsize, freqn, freqm, freqshift autodetect)
//
// EngineOpen   — opens the FIRST emusbk-bound device interface returned
//                by CM_Get_Device_Interface_List. Convenient for legacy
//                single-device clients (smoke tests).
// EngineOpenByPath — opens a SPECIFIC device-interface path. Required
//                for multi-device support: the ASIO driver picks which
//                physical device each EmuAsioDriver instance binds to,
//                so it must specify the path explicitly rather than
//                "whichever Windows lists first."
//
// Returns NULL on failure (writes diagnostic to stderr).
EmusbkEngine* EngineOpen(const EmusbkEngineCfg* cfg, EmusbkPacketCb cb, void* user);
EmusbkEngine* EngineOpenByPath(const EmusbkEngineCfg* cfg,
                               const wchar_t* device_path,
                               EmusbkPacketCb cb, void* user);

// Tear down: cancel in-flight URBs, park alt 0, free all resources.
void EngineClose(EmusbkEngine* eng);

// Run the streaming loop for approximately `seconds`. Submits initial URB
// pool, services completions (calling user callback for each packet), and
// returns when the wall-clock time exceeds `seconds` or the user callback
// returns non-zero.
//
// A PRODUCT STREAM RUNS FOR EVER: pass EMUSBK_ENGINE_RUN_FOREVER. A finite
// horizon is for tools that stream for a measured while. The product
// sites passed 3600 s and 24 h once, and an expiry looks like a death to
// every caller - the hub took it for a lost device and went silent for
// seconds every hour, and a virtual's direct route froze its DAW after
// exactly one hour (audit 2026-10-24, R1). 1e9 s is ~31 years, and
// 1e9 x the QPC frequency stays inside a LONGLONG for any frequency
// below 9.2 GHz.
//
// Blocking: run it on a dedicated thread per engine (that is what the
// ASIO driver and the hub do).
// Make the CALLING thread an audio thread: TIME_CRITICAL plus MMCSS
// "Pro Audio" where available. Returns a task handle to pass to
// EmusbkAudioThreadLeave, or NULL if MMCSS was unavailable - the
// priority raise still happened either way, so NULL is not a failure.
//
// Any thread that must meet a hardware deadline should call this: the
// URB submit loop, and the bridge agent's render and capture pumps
// that keep requests pended against the driver's stream clock.
//
// PAIR THEM EXACTLY: one Leave with the Join's own return value on every
// exit path of the thread, NULL included. A NULL task is a refused join and
// its Leave is what takes it off the count below.
HANDLE EmusbkAudioThreadJoin(void);
void   EmusbkAudioThreadLeave(HANDLE task);

// Audio threads of THIS MODULE running now without real-time scheduling -
// the joins above that MMCSS refused (on Linux, SCHED_FIFO and rtkit; on the
// Mac, the time-constraint policy). 0 is the healthy reading.
int    EmusbkAudioThreadsNotRealtime(void);

#define EMUSBK_ENGINE_RUN_FOREVER 1e9
int EngineRun(EmusbkEngine* eng, double seconds);

// Ask a running EngineRun to return, from another thread.
//
// EngineRun otherwise learns to stop only through the PACKET CALLBACK's
// return value - and a stalled pipe delivers no packets, so the callback
// never runs and the loop sits out its whole duration. Its owner then
// hits a bounded join, gives up, and abandons the engine: the device
// stays claimed for the life of the process. That is not theoretical -
// it is the "capture worker did not exit; leaking capture" path, hit by
// tearing down a capture whose device had gone quiet.
//
// The loop re-checks this flag at least once a second (its wait has a
// 1 s timeout), so a caller should expect a return within about that,
// not instantly. Safe to call on an engine that is not running.
void EngineRequestStop(EmusbkEngine* eng);

// Read-only metadata.
void EngineGetInfo(const EmusbkEngine* eng, EmusbkEngineInfo* out);

// Stats (call after EngineRun completes).
void EngineGetStats(const EmusbkEngine* eng, EmusbkEngineStats* out);

// Raw feedback-decode state, for diagnosing what the playback feedback
// endpoint is reporting. seen counts every non-zero feedback packet; invalid
// counts those the validity window rejected. seen == invalid means the
// device is talking but nothing it says has been usable, and freqm is
// still sitting at its nominal initialisation. Any pointer may be NULL.
// Live feedback diagnostics (the stats snapshot is taken at run end).
// `enc64000` is 1 once the box has sent a nominal word in the CA0189's
// over-64000 fraction encoding; the engine reads it as nominal.
void EngineGetFeedbackDiag(const EmusbkEngine* eng, unsigned int* freqn,
                           unsigned int* freqm, unsigned int* seen,
                           unsigned int* invalid, unsigned int* last_raw,
                           unsigned int* enc64000);

// Detect the connected E-mu USB device's friendly family name by inspecting
// the registered device-interface path (no need to open the device).
//
// Returns one of:
//   "0202 USB" / "0404 USB" / "0204 USB" / "Tracker Pre"
//   "USB Audio (no device)"     when no emusbk-bound device is present
//   "USB Audio (unknown PID)"   when present but PID isn't in our table
//   "USB Audio (alloc failed)" / "(enum failed)" / "(PID parse failed)"
//                               on lookup errors
// Callers that switch on the result should treat any "USB Audio (...)"
// string as "unknown device".
//
// out_size must be ≥ 32 bytes.
void EngineDetectDeviceFamily(char* out, size_t out_size);

// Detect the connected E-mu USB device's USB PID by inspecting the registered
// device-interface path. Returns 0 if no emusbk-bound device is present or
// the PID couldn't be parsed. Useful for per-model capability lookup
// (channel counts, supported features) without opening the device.
unsigned int EngineDetectDevicePid(void);

// Enumerate every emusbk-bound device currently present on the system.
// Each entry is a single device (one physical 0202/0404/0204/Tracker Pre
// USB unit). Used by the multi-device ASIO driver to register one ASIO
// CLSID per device, and by the unified control panel to populate one
// tab per device.
//
// Fills out[0..*out_count - 1] with up to *out_count entries; on entry
// *out_count is the array capacity, on exit it's the number of devices
// actually found. Returns 0 on success (any number of devices found,
// including zero) or non-zero on a CM/SetupDi failure.
// (EmusbkDeviceInfo is defined in emusbk_transport.h.)
int EngineEnumerateDevices(EmusbkDeviceInfo* out, int* out_count);

// Returns nonzero if EngineRun bailed out because the underlying USB device
// disappeared (unplugged, hub power-cycled, etc.). The ASIO bridge uses this
// to fire kAsioResetRequest at the host so the DAW idles cleanly. Cleared
// on the next successful EngineOpen.
int EngineDeviceLost(const EmusbkEngine* eng);

// Why the LAST EngineOpen / EngineOpenByPath call on THIS thread returned
// NULL, as a Win32 error code (0 = none recorded). Thread-local.
//
// The value worth acting on is ERROR_SHARING_VIOLATION (32): the kernel's
// claim is per INTERFACE, so it means "another client already owns this
// device's streaming pipe" — e.g. the routing hub holding a device because
// Mixer Out is routed to it. Callers should turn that into a message that
// names the real cause instead of a generic "open failed".
int EngineLastOpenError(void);

// Reset the device the way a power cycle would — a USB PORT reset, issued
// by emusbk_usb.sys (only a driver can do this; no user-mode tool can).
//
// This exists because the obvious approach does NOT work. Measured
// 2026-08-17: `pnputil /remove-device` + `/scan-devices` rebuilds the
// Windows devnode but leaves the firmware untouched — set the 0404 to
// 192 kHz, remove and rescan, and it still reads back 192 kHz. Only the
// Tracker Pre appeared to reset, and that was just its LED sweep on
// re-enumeration, not a state reset.
//
// There is no vendor reset CONTROL REQUEST on this hardware (confirmed
// against ALSA, the descriptors, and the macOS driver). The bus-level port
// reset is the real thing.
//
// The driver stops every pipe, resets the port, and restarts the pipes.
// Anything streaming the device LOSES its I/O — warn the user first.
// Settings and routing are untouched; this resets hardware only.
//
// Returns 0 on success, non-zero on open/IOCTL failure.
int EngineResetDevice(const wchar_t* device_path);

// ---------------------------------------------------------------------
// Extension-unit controls (UAC1 SET_CUR / GET_CUR on interface 0)
//
// One path for every vendor control we drive, instead of hand-rolling the
// same setup packet at each call site:
//
//   bmRequestType = 0x21 (OUT) / 0xA1 (IN), class | interface
//   wValue        = (selector << 8) | 0        (channel 0 = master)
//   wIndex        = (entity   << 8) | 0        (interface 0)
//
// The unit/selector map lives in docs/emu-control-surface.md; the values
// there were captured from the native Creative driver, not guessed.
//
// **`len` is part of the address.** These devices STALL a request with the
// wrong wLength exactly as if the control did not exist — that is what hid
// the 0204's headphone-source control (needs 2 bytes) from us for the whole
// investigation. Pass the length the map states, never a convenient one.
//
// Opens the device for the single EP0 transfer and closes it, so it is safe
// while a DAW streams: the kernel's pipe claim covers iso pipes, not EP0.
// Returns 0 on success, non-zero on open/transfer failure (a STALL shows up
// as a failed transfer).
int EngineSetExtensionUnit(const wchar_t* device_path,
                           unsigned char entity, unsigned char selector,
                           const void* data, unsigned int len);

int EngineGetExtensionUnit(const wchar_t* device_path,
                           unsigned char entity, unsigned char selector,
                           void* out, unsigned int len);

// ---------------------------------------------------------------------
// int32 sample -> 24-bit wire value, ROUNDED to nearest.
//
// The E-mu alts are 24-bit (BIT_DEPTH_BYTES), so every sample sheds its
// low 8 bits on the way out. Doing that with a bare `v >> 8` truncates
// toward negative infinity: every sample loses up to one LSB in the
// SAME direction, which leaves a systematic DC offset of about half an
// LSB and — worse — an error correlated with the signal rather than a
// flat noise floor. That is what makes truncation audible as granular
// distortion on fade-outs and tails rather than as quiet hiss.
//
// Rounding costs one add and halves the error. Deliberately no dither:
// a 24-bit LSB is about -138 dBFS and the truncation error RMS lands
// near -149, roughly 30 dB BELOW these converters' own analogue noise
// floor (0404 line-out SNR is 112 dB A-wtd). Dither there would add
// noise to mask something already inaudible.
//
// The clamp matters: v + 128 overflows int32 near the top of the range,
// and an overflowed positive would wrap to full-scale NEGATIVE — the
// loudest possible sample turning into the opposite rail, which is a
// click, not a rounding error.
//
// Returns a value in [-2^23, 2^23-1]; the caller writes its low three
// bytes little-endian.
static __inline int EmuPack24Round(int v) {
    if (v >= 0x7FFFFF80) return 0x7FFFFF;   // rounds past the 24-bit max
    return (v + 128) >> 8;
}

// One MSB-aligned int32 sample to the three little-endian bytes the
// device takes, rounded as above. Every packer in the suite goes
// through this.
static __inline void EmuPack24LE(unsigned char* o, int v) {
    const int v24 = EmuPack24Round(v);
    o[0] = (unsigned char)( v24        & 0xFF);
    o[1] = (unsigned char)((v24 >> 8)  & 0xFF);
    o[2] = (unsigned char)((v24 >> 16) & 0xFF);
}

// A stereo frame: six bytes, left then right.
static __inline void EmuPack24Stereo(unsigned char* o, int l, int r) {
    EmuPack24LE(o,     l);
    EmuPack24LE(o + 3, r);
}

#ifdef __cplusplus
}
#endif
