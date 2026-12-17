// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio.h — IASIO interface declaration and EmuAsioDriver class.
//
// EmuAsioDriver is the HARDWARE endpoint: one instance per physical
// device, running full duplex through emusbk_engine (see the virtual
// endpoints in emusbk_virtual.h for the routable software ones).

#pragma once

#include "emusbk_iasio.h"   // IASIO and the private future() selectors
#include "../../engine/emusbk_engine.h"
#include "../../engine/emusbk_version.h"
#include "../../engine/emusbk_contract.h"   // EmuSharedState, names, hash, alts

// =====================================================================
// Debug-print macros — compile only when EMU_DEBUG is defined.
//
// Debug logging is ON by default (build.cmd defines EMU_DEBUG=1);
// build.cmd --prod strips it.
//
// In release builds the macros expand to ((void)0), so the compiler
// removes the call site entirely — including any expression args
// (InterlockedCompareExchange reads, struct field accesses, etc.) so
// there is zero runtime cost.
//
// Usage:
//   EMU_DBG("[emusbk_asio] simple message\n");
//   EMU_DBG_PRINTF("rate=%ld this=%p\n", rate, (void*)this);
// =====================================================================
// (Defined in engine/emusbk_os.h since 2026-09-12, so the hub - shared
// code - has them without this header.)

// ---------- Cross-instance / cross-DLL-load shared state ----------
//
// Some hosts (an ASIO host, observed via DebugView) load this DLL TWICE in
// the same process: once for the streaming code path (foo_out_asio's own
// LoadLibrary) and once for the control-panel code path (CoCreateInstance,
// which may resolve a normalized but different path). When that happens,
// each DLL load has its own globals, so per-DLL `volatile LONG` flags can't
// communicate streaming state from the streaming instance to the panel
// instance.
//
// We side-step this by backing the cross-instance state with a named
// shared-memory section whose name includes the process ID. Any DLL load
// inside the same process attaches to the same backing store and sees the
// same flags. DllMain creates / maps this section in DLL_PROCESS_ATTACH;
// the destructor unmaps in DLL_PROCESS_DETACH.
//
// The layout is EmuSharedState in engine/emusbk_contract.h, where the
// panel and the harness read the same definition instead of mirrors.

// ---------- IASIO COM interface ----------
//
// In emusbk_iasio.h, with this driver's private future() selectors, so a
// host in this suite (the panel's calibration) can use it without the
// driver class.

// CLSID for the EmuAsio driver. Per-build for now; will be stable per release
// once we move past Phase 2 testing. Pinned in source so tools can re-derive
// it if registry entries get clobbered.
//
// {B7E4D5A1-2F3D-4A8B-9C1E-7D5A8C3F2E4B}
extern "C" const GUID CLSID_EmuAsioDriver;

// IID for IASIO. Steinberg defines this as a fixed CLSID — the same value
// every IASIO driver uses, so hosts can QueryInterface for it.
//
// {00000000-0000-0000-C000-000000000046} = IID_IUnknown — DO NOT use here;
// IASIO's IID is the same as its CLSID per Steinberg convention. We treat
// CLSID_EmuAsioDriver as both the CLSID and the IID for QueryInterface.

// Leave the control panel a notice of what a host hit (contract:
// EMUSBK_REG_HOST_NOTICE_VALUE): `kind` EMU_HOST_NOTICE_*, `subject` a
// box's hw_ key or an endpoint's name, `text` the message the host was
// given. For HOSTS only - callers check that the opener is one.
void EmuHostNotice(wchar_t kind, const wchar_t* subject, const char* text);
// The same with the text already wide - the words a host did not set itself,
// such as a route's silent pair (EmuSinkPairSilentNotice's wording).
void EmuHostNoticeW(wchar_t kind, const wchar_t* subject, const wchar_t* text);

// The program behind `pid` for a message - its exe's name - or "another
// program" when it cannot be named (gone, or out of reach).
void EmuPidProgramName(DWORD pid, char* out, size_t cch);

// (EmuDeviceLatencyInfo and an aggregate's latency, EmuAggregateLatency, are
// the shared library's: hub/emusbk_aggregate_cfg.h.)

// Driver class — implements IASIO + IUnknown.
class EmuAsioDriver : public IASIO {
public:
    // Construct bound to a specific physical device (multi-device build).
    // `instance_id` is the USB device instance ID looked up by the COM
    // class factory from the slot binding registry. Pass an empty string
    // (or NULL) to fall back to "first detected emusbk-bound device" —
    // useful for the legacy single-device path and for graceful operation
    // when no slot binding is available (e.g. registration was performed
    // when no devices were plugged in).
    //
    // The COM class factory is the only constructor since suite split 5b-3:
    // the settings page (which built this class to show and store a box's
    // settings) is the control panel's own (emusbk_settings_page.cpp).
    EmuAsioDriver(const wchar_t* instance_id = L"");
    virtual ~EmuAsioDriver();

    // Set by the COM class factory: a HOST (a DAW) opened this entry - the
    // only kind of opener left (Identify opens a box through the engine, and
    // the latency calibration through COM like any host). init() refuses a
    // host on a box that belongs to an aggregate (EmuAggregateOwnerOf), or
    // whose firmware is being updated (EmuBoxFwBusyHash); m_member_refused
    // then keeps createBuffers()/start() refusing too.
    bool m_host_opened = false;
    bool m_member_refused = false;
    // This instance's box belongs to an aggregate (EmuAggregateOwnerOf, read
    // in the constructor): its controls are the hub service's, so nothing
    // here writes them (the Push* functions) and no S/PDIF watcher runs.
    bool m_agg_member = false;
    // EmuHostNotice for this box with m_lastError - when a HOST opened it.
    void NoticeHost(wchar_t kind);

    // Did a stop() leave engine workers running (m_threads_stuck)? Those
    // workers still call the host's bufferSwitch, which reads the host's own
    // data, so that data must be leaked with the instance rather than freed
    // (audit 2 A5). A host in this suite asks through future()
    // (EMUSBK_ASIO_FUTURE_THREADS_STUCK), BEFORE Release().
    bool ThreadsStuck() const { return m_threads_stuck != 0; }

    // Rule A (CLAUDE2.md): while a HOST has this box's own entry open, this
    // instance holds the box's held signal (EMUSBK_BOX_HELD_EVT_FMT_A) -
    // created in init(), closed in the destructor - and the hub yields the
    // box. NULL for every other opener.
    HANDLE m_held_event = nullptr;
    // A start() refused by the HUB may wait for it to let go: only with
    // m_held_event, and only when the running hub yields
    // (EMUSBK_HUB_YIELDS_EVT_NAME_A).
    bool HubWillYield() const;

    // FOR THE LATENCY CALIBRATION (windows/panel/emusbk_latcal.cpp), which
    // opens this entry as a host does and reaches these two through future()
    // (EMUSBK_ASIO_FUTURE_CAL_*). Run the next start() on this poll form
    // without touching the stored setting (500 or 1000; anything else is
    // ignored).
    void  CalOverridePoll(int poll_us);
    // The residual getLatencies() uses at the current rate, poll form and
    // channel mode: this unit's calibration if it has one, else the model's
    // table. The calibration measures against it.
    long  CalResidualInUse() const;

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG   STDMETHODCALLTYPE AddRef() override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // IASIO — see asio_sdk.h for semantics. All Phase 2 stubs.
    ASIOBool  init(void* sysHandle) override;
    void      getDriverName(char* name) override;
    long      getDriverVersion() override;
    void      getErrorMessage(char* string) override;
    ASIOError start() override;
    ASIOError stop() override;
    ASIOError getChannels(long* numInputChannels, long* numOutputChannels) override;
    ASIOError getLatencies(long* inputLatency, long* outputLatency) override;
    ASIOError getBufferSize(long* minSize, long* maxSize, long* preferredSize, long* granularity) override;
    ASIOError canSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getSampleRate(ASIOSampleRate* sampleRate) override;
    ASIOError setSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getClockSources(ASIOClockSource* clocks, long* numSources) override;
    ASIOError setClockSource(long reference) override;
    ASIOError getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override;
    ASIOError getChannelInfo(ASIOChannelInfo* info) override;
    ASIOError createBuffers(ASIOBufferInfo* bufferInfos, long numChannels,
                            long bufferSize, ASIOCallbacks* callbacks) override;
    ASIOError disposeBuffers() override;
    ASIOError controlPanel() override;
    ASIOError future(long selector, void* opt) override;
    ASIOError outputReady() override;

private:
    // Worker thread procs + bridging callbacks called from the engine.
    static DWORD WINAPI WorkerThreadProcOut(LPVOID param);
    static DWORD WINAPI WorkerThreadProcIn(LPVOID param);
    static DWORD WINAPI PrefillThreadProc(LPVOID param);
    void PrefillThread();
    static int  EngineOutCallback(void* user, unsigned char* buf,
                                  unsigned long bytes, unsigned int frames);
    static int  EngineInCallback(void* user, unsigned char* buf,
                                 unsigned long bytes, unsigned int frames);
    void  PickAltForRate(ASIOSampleRate rate, int channels, int recording,
                         unsigned char* iface, unsigned char* alt, int* rate_id);
    void  FireBufferSwitch();
    // Called from the OUT/IN worker threads when the engine reports a
    // device-disappeared condition (unplug, hub power cycle). Fires
    // kAsioResetRequest at the host so it stops/disposes/recreates buffers,
    // and sets device_lost in the device's shared block, which the control
    // panel reads to display the "device lost" state.
    // Idempotent: only fires once per disconnect event.
    void  NotifyDeviceLost();

    // Persistence for m_preferred_buffer_frames. (The settings are READ
    // here; the settings page, the control panel's, writes them. Only the
    // clock source is saved by the driver too: a host's setClockSource and
    // the signal-lost guard.)
    void  LoadPreferredBufferFrames();

    // Persistence for m_usb_poll_mode_us.
    void  LoadUsbPollModeUs();

    // Persistence for m_urbs_in_flight.
    void  LoadUrbsInFlight();
    // This unit's latency calibration (the panel's "Calibrate latency"), or
    // EMU_LATENCY_CAL_NONE - see EmuHwLatencyFrames.
    long  LoadLatencyCal(int rate_hz, int alts_1ms) const;

    // Persistence for m_sampleRate.
    void  LoadSampleRate();

    // Persistence for m_force_buffer_size.
    void  LoadForceBufferSize();

    // Per-model capability lookup + persisted output-channel choice.
    void  ApplyDeviceCapabilities();   // called from constructor; reads PID
    void  LoadOutputChannels();        // reads HKCU\…\OutputChannels

    // Analog soft limiter — SET_CUR(EU 15, sel 0x03), 1 byte, 0/1, one
    // global switch across both inputs. 0404 only. Unlike the streaming
    // settings this touches analog hardware on the preamps and is
    // independent of whether anything is streaming, so it is pushed
    // immediately on Apply rather than deferred.
    void  LoadSoftLimit();             // reads HKCU\…\SoftLimit
    void  PushSoftLimit();             // writes it to the device

    // Sync source — SET_CUR(EU 13, sel 0x02), 1 byte, 0=Internal 1=External.
    // 0404 only (gated by m_supports_multi_clock).
    void  PushClockSource();

    // Headphone source — 0204 only. SET_CUR(EU 14, sel 0x04), TWO bytes:
    // {01,01} = Main Out 1/2, {01,02} = Aux 3/4. Byte 0 is the headphone
    // output index. Selects which internal bus feeds the headphone jack;
    // without it the 0204's channels 3-4 ("Aux 3/4") are inaudible.
    //
    // Deliberately NOT gated on channel mode or sample rate: the vendor
    // panel offers Aux 3/4 even at 192 kHz where no 4-channel alt exists,
    // because this switches an internal mixer bus, not USB channels.
    void  LoadHeadphoneSource();       // reads HKCU\…\HeadphoneSource
    void  PushHeadphoneSource();
    // S/PDIF output format — 0404 only. SET_CUR(EU 14, sel 0x05), 1 byte:
    // 0x01 = S/PDIF, 0x03 = AES PRO. Note AES is 3, NOT 2 — the reference
    // driver's enum ordering does not match the wire encoding.
    void  LoadSpdifFormat();           // reads HKCU\…\SpdifFormat
    void  PushSpdifFormat();

    // Persistence for m_clock_source (0=Internal, 1=S/PDIF) and
    // m_auto_sync_spdif (auto-track incoming S/PDIF rate). Only
    // meaningful on devices where supports_multi_clock is true (today
    // just the 0404).
    void  LoadClockSource();
    void  SaveClockSource(int v);
    void  LoadAutoSyncSpdif();

    // Materialise the per-device settings key so it always carries the
    // full default schema — fills any missing values with built-in
    // defaults and writes the DeviceName label. Called from the
    // constructor after all LoadXxx() so user-saved values are preserved
    // and only absent values get defaulted.
    void  EnsureSettingsKey();

    // S/PDIF watcher integration. The watcher runs on its own thread and
    // fires OnSpdifAutoSync when the detected rate is stable + valid +
    // differs from the rate-id we last committed. The static signature
    // matches SpdifAutoSyncCb; we pass `this` as the user pointer so
    // the static can re-enter member state.
    static void OnSpdifAutoSync(void* user_data, int new_rate_id, uint32_t new_rate_hz);

    // Fired by the watcher when the digital input has been absent for
    // ~750 ms. Drops the clock source back to Internal if External was
    // selected. See PushClockSource for why this is not optional.
    static void OnSpdifSignalLost(void* user_data);

    // Is a digital input signal present RIGHT NOW? Reads EU 14 sel 0x01
    // synchronously rather than trusting the watcher's cache, so it is
    // valid even before the watcher's first poll.
    bool  SpdifSignalPresent() const;

    // Does anything hold this box - this instance, or another process
    // (host, hub, direct route)? Then its rate belongs to that stream and
    // nothing re-rates it directly.
    bool  BoxHeld() const;

    // The rate to open this box at - the stored setting, or the detected rate
    // when the source owns it (External AND locked). See CLAUDE1.md "Who owns
    // the rate". Never writes anything.
    int   EffectiveOpenRate(int stored_hz);

    // The stored SampleRate (the user's Internal rate), m_sampleRate
    // untouched; 0 if none (the settings watch's reload).
    int   StoredSampleRateHz() const;

    // Wire the watcher to the driver's auto-sync state. Called whenever
    // m_clock_source / m_auto_sync_spdif change, plus once at startup.
    void  RefreshSpdifWatcherWiring();

    // Start or stop the watcher's polling thread. Runs on any device with
    // a clock-source register, in EVERY channel mode: the detected-rate
    // register is what gates External, so it has to be live before the
    // user can choose it - and in 2-channel mode too, since a clock chain
    // slaves the clock without carrying digital audio.
    void  RefreshSpdifWatcherRunState();

    // Input ALWAYS runs through the FIFO.
    //
    // It used to be a user setting ("asymmetric round trip") enabled only
    // at fractional rates, with a "direct" path writing captured frames
    // straight into the host's buffer half otherwise. Measured by analog
    // loopback on two devices, the direct path was worse everywhere:
    // correlation ~0.10-0.20 against the FIFO's ~0.75 at 44.1/88.2/176.4
    // kHz, and at integer rates it decayed as the period shortened (0.86
    // at 16 ms -> 0.55 at 4 ms) while the FIFO stayed flat. It wrote at
    // a cursor the OUT worker reset on the buffer-half swap with no
    // synchronisation between them - a race whose window is a fixed
    // duration, so a shorter period lost a larger fraction of it. The
    // switch was hard-wired to true, and the dead path, switch and cursor
    // were removed 2026-09-05.
    //
    // Cost of the FIFO: a 2-URB (2 ms) preroll on INPUT only, reported by
    // getLatencies. Output is untouched.

    // FIFO helpers.
    void  FifoAlloc(long n_channels, long capacity_frames);
    void  FifoFree();
    void  FifoReset();                           // empty the ring
    void  FifoPushFrame(const int32_t* per_channel, long n_channels);
    long  FifoAvailable() const;
    long  FifoChannelCount() const;              // capture alt frame width, clamped to 8
    void  FifoDrainToAsioBuffer(long n_frames);  // pop into m_input_infos[ch]

    LONG           m_refCount;
    bool           m_initialized;
    ASIOSampleRate m_sampleRate;
    char           m_lastError[256];

    // User-preferred buffer size in frames (samples). Loaded from / saved
    // to HKCU\Software\emusbk\PreferredBufferFrames. RME-style: the host
    // queries this via getBufferSize.preferred and uses it as the buffer
    // it asks for in createBuffers. Latency in ms then varies with sample
    // rate (smaller ms at higher rates) — the standard convention.
    int            m_preferred_buffer_frames;

    // USB poll mode in microseconds. 500 = 0.5 ms (HS-3 alts) — what Creative
    // uses; 1000 = 1 ms (HS-4 alts) — what ALSA prefers. Forced to 500 at
    // 176.4 / 192 kHz where the device only exposes HS-3 alts.
    // Persisted as HKCU\Software\emusbk\UsbPollModeUs.
    int            m_usb_poll_mode_us;
    // URB pipeline depth — how many iso URBs the engine keeps in flight.
    // Each URB carries 1 ms of audio; pipeline contributes
    // m_urbs_in_flight × 1 ms to one-way latency. Range [2..32], default 8.
    // Persisted as HKCU\Software\emusbk\UrbsInFlight.
    int            m_urbs_in_flight;

    // Force-buffer-size — when on, getBufferSize advertises only the user's
    // chosen buffer (min == max == preferred), and createBuffers rejects
    // any other size with ASE_InvalidMode. Mirrors RME's "user owns the
    // buffer" model: panel is the authoritative buffer-size UI, the host
    // has no choice. Persisted as HKCU\Software\emusbk\ForceBufferSize.
    bool           m_force_buffer_size;

    // Analog soft limiter on the mic/line preamps. Only the 0404 declares
    // the 0xE304 (device options) extension unit that carries it, so
    // m_supports_soft_limit gates the whole panel control — it is derived
    // from THIS instance's PID (parsed out of m_instance_id), not from the
    // process-wide "first device" lookup, or the checkbox would show up on
    // every device's page when several are connected.
    //
    // Verified working on hardware — it drives the front-panel SL LEDs.
    // Persisted as HKCU\…\SoftLimit; the device reads 00 at power-on and
    // does not remember it, so it is re-pushed whenever we can.
    bool           m_supports_soft_limit;
    bool           m_soft_limit;

    // Headphone source (0204 only): 0 = Main Out 1/2, 1 = Aux 3/4.
    // The device powers on at Main Out 1/2, so the saved choice is
    // re-pushed whenever the driver binds.
    bool           m_supports_hp_source;
    int            m_hp_source;

    // S/PDIF output format (0404 only): 0 = S/PDIF, 1 = AES PRO.
    // Stored as a 0/1 index; the WIRE values are 0x01 and 0x03.
    bool           m_supports_spdif_fmt;
    int            m_spdif_format;

    // Per-model channel capability — populated at construction by looking
    // up the connected device's PID in a static table.
    //   m_in_channels         — fixed input count (2 for entire family today)
    //   m_out_channels        — currently active output channel count (2 or 4)
    //   m_supports_4ch_out    — true if this model can switch to 4-ch
    // Persisted as HKCU\Software\emusbk\OutputChannels.
    int            m_in_channels;
    int            m_out_channels;
    bool           m_supports_4ch_out;
    bool           m_supports_4ch_in;        // capture also expands to 4 ch in
                                              // 4-ch mode (0404 only — input ch
                                              // 3/4 = S/PDIF L/R)
    bool           m_supports_multi_clock;   // true if clock-source dropdown
                                              // should be enabled (only on
                                              // devices with S/PDIF in)

    // Clock-source state (only meaningful when m_supports_multi_clock).
    //   m_clock_source       : 0 = Internal (use device crystal),
    //                          1 = S/PDIF  (slave to S/PDIF input)
    //   m_auto_sync_spdif    : when true and clock_source == S/PDIF,
    //                          a background watcher polls the detected
    //                          input rate and continuously SET_CURs the
    //                          device rate-id to match (so the device
    //                          tracks whatever's on the cable without
    //                          user action).
    // Persisted as HKCU\…\ClockSource and HKCU\…\AutoSyncSpdif.
    int            m_clock_source;
    bool           m_auto_sync_spdif;

    // Background S/PDIF watcher — opaque pointer because the type is
    // declared in emusbk_spdif_watcher.h and we don't want to pull that
    // into every translation unit that includes this header.
    struct SpdifWatcher* m_spdif_watcher;

    // FIFO state. Per-channel int32 ring buffers; producer is the IN URB
    // thread (writes ASIOSTInt32LSB samples), consumer is whichever thread
    // calls FireBufferSwitch (drains aligned chunks into m_input_infos).
    // Capacity must hold a full URB pipeline + a few URBs of slack so the
    // producer never overflows the consumer in normal operation.
    // Ring capacity in FRAMES. Sized from the ASIO buffer at createBuffers
    // time, not fixed: the consumer drains a whole period per swap, so a
    // ring smaller than the period can never fill one and the tail is
    // zero-filled — silence, not a glitch. The old fixed 8192 was smaller
    // than the largest buffer we offer (11264 frames at 176.4 kHz, where
    // asym is on by default), so that combination read mostly zeros.
    // Always a power of two: the wrap is a mask, not a modulo.
    static const long kFifoCapacityMin = 8192;      // floor = previous fixed size
    static const long kFifoCapacityMax = 65536;     // 8 ch x 256 KB worst case
    long           m_fifo_capacity;                 // power of 2, 0 = unallocated
    long           m_fifo_channels;                 // rings allocated (0..8)
    int32_t*       m_fifo_buf[8];                   // up to 8 channels (we use 2)
    volatile long  m_fifo_write_idx;                // frame index, modular
    volatile long  m_fifo_read_idx;                 // frame index, modular
    // The FIFO's margin (EmuCaptureMarginFrames in the contract): kept back
    // by the drain for the first half second after capture data first
    // appears, so the FIFO's low point settles a margin above one buffer.
    // Host (drain) thread only.
    long           m_fifo_margin;                   // frames to keep while building
    long           m_fifo_window;                   // host frames left: <0 waiting, 0 done

    // Buffer state — set in createBuffers, cleared in disposeBuffers.
    long              m_buffer_size;        // frames per ASIO buffer
    long              m_num_buffer_infos;   // total channels (in + out)
    long              m_num_outputs;
    long              m_num_inputs;
    ASIOBufferInfo*   m_buffer_infos;       // copied from caller's array
    // Channel-number → ASIOBufferInfo* lookup. Hosts pass ASIOBufferInfo[]
    // in arbitrary order in createBuffers; we MUST index by channelNum,
    // not by array position, to write/read the right buffer halves.
    ASIOBufferInfo**  m_input_infos;        // [m_in_info_cap]  by channelNum
    ASIOBufferInfo**  m_output_infos;       // [m_out_info_cap] by channelNum
    // Allocated capacity of the two lookups above. This is the channel count
    // we ADVERTISED via getChannels — NOT the number the host chose to open.
    //
    // Hosts are free to open a sparse subset: a DAW with a stereo input bus
    // mapped to S/PDIF L/R opens channelNum 2 and 3 only, so n_in == 2 while
    // the highest channelNum is 3. Sizing these arrays by the opened count
    // made the `ch < n_in` bounds check reject both channels, every entry
    // stayed NULL, and the DAW recorded silence with no error anywhere.
    // Index by channelNum, bound by capacity, and let unopened channels sit
    // as NULL entries — that is the only mapping consistent with ASIO.
    long              m_in_info_cap;
    long              m_out_info_cap;

    // Channels per iso FRAME on the wire. PickAltForRate only has 2-ch and
    // 4-ch alts, so a host that asks for 1 or 3 channels gets an alt whose
    // frame is a different width than m_num_*. The engine callbacks must
    // stride by the ALT's width (zero-filling / discarding the channels the
    // host didn't ask for), never by the host's count — striding by 3 into
    // a 2-channel packet walks off the end of the URB buffer.
    int               m_out_frame_ch;
    int               m_in_frame_ch;
    ASIOCallbacks     m_callbacks;
    bool              m_buffers_created;
    bool              m_use_time_info;       // host supports bufferSwitchTimeInfo
                                              // (DAWs strongly prefer it; if we don't
                                              // fire it the host considers the driver "not running")

    // Streaming state.
    EmusbkEngine*    m_eng_out;
    EmusbkEngine*    m_eng_in;
    HANDLE           m_worker_thread_out;
    HANDLE           m_worker_thread_in;
    HANDLE           m_prefill_thread;
    HANDLE           m_prefill_event;
    HANDLE           m_stop_event;
    bool             m_streaming;

    // Bridge state.
    // m_buffer_idx is the half the host is working on; the OUT worker
    // drives the swap. Captured audio reaches the host through the FIFO,
    // drained on the swap, so IN never touches the halves itself.
    volatile long    m_buffer_idx;         // 0 or 1
    long             m_buffer_pos;         // OUT: frames consumed from current buffer

    // Sample-position counter (atomic across threads via 64-bit aligned write).
    volatile LONG64  m_sample_position;

    // Per-session dropout-aggregation baselines. The engine reports a
    // monotonic urb-error count; we periodically compute the delta since
    // last sample and InterlockedAdd it into the cross-process counter
    // m_shared->dropout_count. Only ever written by a single thread —
    // OUT worker during streaming (via FireBufferSwitch), then host
    // thread during stop() after the workers have been joined — so no
    // atomicity is needed on the baselines themselves.
    LONG             m_dropout_baseline_out;
    LONG             m_dropout_baseline_in;
    void             AggregateDropouts();

    // Set when the OUT/IN engine workers failed to join inside stop()'s
    // timeout. Both engine callbacks poll m_stop_event and dereference
    // `this` on every URB, so once this is set: m_stop_event must NOT be
    // closed (a closed handle can be recycled under a live waiter),
    // Release() must NOT delete the object, and start() must refuse.
    // The instance is deliberately leaked for the life of the process —
    // cheaper than a use-after-free inside a DAW's audio thread.
    volatile LONG    m_threads_stuck;

    // Bound device. Multi-device support: each EmuAsioDriver instance
    // binds to a SPECIFIC physical device, identified by its
    // device-interface path. Constructor resolves this from the
    // instance_id passed to it (Phase 2 — slot-based) or falls back to
    // "first detected device" if instance_id is empty (legacy / Phase 1).
    wchar_t          m_device_path[256];
    wchar_t          m_instance_id[128];   // canonical USB instance ID
                                           // (used for mapping name + settings subkey)

    // WHICH MODEL, 0x3F02 / 0x3F04 / 0x3F0A / 0x3F19, taken from
    // enumeration in the constructor - NEVER re-parsed out of
    // m_instance_id. Everything model-specific hangs off this: the
    // channel modes, the clock-source combo, the soft limiter, the
    // headphone source, the S/PDIF rows.
    //
    // It used to be parsed, by looking for "PID_" in the instance id.
    // The identity fallback (engine/emusbk_identity.h) renamed two of the
    // three boxes here to "emu~model~3F19" and "emu~model~3F0A", the
    // substring vanished, the parse returned 0 and the legacy
    // "first E-mu on the machine" fallback gave both of them the 0404's
    // capabilities - a clock-source dropdown and an S/PDIF status row on
    // boxes with no digital I/O (2026-09-20). A device's model is a fact
    // enumeration already knows; do not re-derive it from a string.
    //
    // 0 only when NOTHING was enumerated and the identity string cannot
    // say either (a serial names no model). The capability lookup then
    // falls back to a conservative 2 in / 2 out.
    unsigned int     m_pid;
    wchar_t          m_settings_subkey[256]; // HKCU subkey path for THIS
                                           // device's persisted settings,
                                           // e.g. Software\emusbk\Devices\<sanitised-instance-id>.
                                           // Falls back to legacy flat
                                           // Software\emusbk on Load if
                                           // the device-specific value is missing.

    // Per-device cross-process shared state. Replaces the single global
    // g_shared mapping used in the Phase 0/1 single-device build. The
    // mapping name encodes a hash of m_instance_id, so two driver
    // instances bound to the same physical device (e.g. an ASIO host's
    // panel-process + worker-process) attach to the same backing store,
    // but instances for different physical devices get separate stores.
    // Each instance's m_shared either points at its mapped view or at
    // m_shared_fallback (graceful degradation if mapping creation fails).
    EmuSharedState   m_shared_fallback;
    EmuSharedState*  m_shared;
    HANDLE           m_shared_mapping;
    void             SetupSharedMapping();   // call after m_instance_id is set
    void             TeardownSharedMapping();

    // THE SETTINGS WATCH (suite split step 5). The settings page runs in the
    // panel now, so a DAW streaming this box learns of an Apply only from the
    // box's settings key. From createBuffers to disposeBuffers a thread
    // watches it; when one of the settings an Apply resets a host for changes
    // (the first kWatchResetCount watched values) it asks the host, ONCE per
    // session, to reset, and the
    // changed values are reloaded on the host's thread in disposeBuffers.
    // The clock source and S/PDIF auto-sync apply live, as the page did when
    // it ran inside the DAW. Against the STORE as this instance last loaded
    // it (m_watch_snap: at construction, then after each disposeBuffers'
    // reload) - not against what the host runs, which may be its own rate
    // or buffer. So an Apply made while a host held the driver WITHOUT
    // buffers (no callbacks to ask through) asks for the reset as soon as
    // the host next creates them.
    enum { kWatchCount = 8 };
    HANDLE           m_watch_thread = NULL;
    HANDLE           m_watch_stop   = NULL;
    DWORD            m_watch_tid    = 0;
    volatile LONG    m_watch_fired  = 0;   // the request is out; the thread
                                           // touches nothing of ours after
    DWORD            m_watch_snap[kWatchCount] = {};
    bool             m_watch_armed  = false;  // m_watch_snap is this session's
    ASIOCallbacks    m_watch_cb = {};      // the host's, copied at the start
    void             SettingsWatchStart();
    void             SettingsWatchStop();
    void             SettingsReloadChanged();
    void             ReadWatchedSettings(DWORD out[kWatchCount]) const;
    static DWORD WINAPI SettingsWatchProc(LPVOID arg);
};

// Ask the control panel to open a page - a box's (EMUSBK_PANEL_OPEN_BOX,
// its USB instance id) or an aggregate's (EMUSBK_PANEL_OPEN_AGG, its name) -
// starting the panel from this DLL's folder if none runs. Returns at once:
// true = the request reached a panel or one was started with it.
bool EmuAskPanelToOpen(unsigned long kind, const wchar_t* id);
