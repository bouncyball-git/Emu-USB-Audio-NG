// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio.cpp — EmuAsioDriver implementation.
//
// Phase 3 (play-only first): bridges ASIO double-buffered output to the
// emusbk engine's per-packet callback. Capture support comes after.
//
// Threading model:
//   - Host (DAW) thread: calls IASIO methods, including createBuffers/start/
//     stop. Reads/writes ASIO buffers in its bufferSwitch callback (which
//     we invoke from the worker thread, synchronously).
//   - Worker thread: spawned by start(), runs EngineRun() forever. The
//     engine fires our per-packet callback (EngineOutCallback) which pulls
//     samples from the current ASIO output buffer, converts them to packed
//     24-bit, and fires bufferSwitch when a buffer's worth of frames has
//     been consumed.

#include "emusbk_asio.h"
#include "emusbk_spdif_watcher.h"
#include "../kernel/transport/emusbk_ioctl.h"

#include "emusbk_virtual.h"   // EmuFnv1aHashW - the hw_ key hash, one copy
#include <new>
#include <stdio.h>
#include <string.h>
#include <wchar.h>            // wmemcpy
#include <math.h>
#include "../../engine/emusbk_notice.h"   // EmuNoticePost: the panel's tray notice, one writer
#include "../../hub/emusbk_hub.h"
#include "../../engine/emusbk_boxctl.h"          // the vendor controls on the wire
#include "../panel/emusbk_hubd_ipc.h"            // EMUSBK_HUBD_WAKE_NAME: rule A wakes the service
#include "../../engine/emusbk_identity.h"        // EmuIdentityPid: the identity forms
#include "../../engine/emusbk_devname.h"         // what a box is called
#include "../../hub/emusbk_aggregate_cfg.h"      // EmuAggregateOwnerOf: a member's entry does not open
#include "../../engine/emusbk_box_hold.h"        // EmuBoxFwBusyHash: nothing opens a box being flashed
#include "emusbk_panel_request.h"                // controlPanel(): the page opens in the panel
#include "../../engine/emusbk_box_settings.h"   // a box's stored settings: one reader, one lookup

static void WakeHubService();   // rule A: the hub lets go / reclaims now (defined by init)

// CLSID_EmuAsioDriver is now an alias for slot 0's CLSID, defined in
// emusbk_asio_dll.cpp as part of the multi-device CLSID slot table.
// Slot 0 keeps the original {B7E4D5A1-...} value for backward-compat.

extern LONG       g_dll_object_count;
extern HINSTANCE  g_dll_hinstance;       // captured in DllMain (emusbk_asio_dll.cpp)

// Multi-device CLSID slot table — defined in emusbk_asio_dll.cpp.
// QueryInterface accepts ANY of the slot CLSIDs as a valid IASIO IID
// (per Steinberg's ASIO convention IID == driver CLSID).
extern "C" const GUID CLSID_EmuAsio_Slot[];

extern const int      kEmuAsioSlotCount;
extern "C" const GUID CLSID_EmuVirtualSlot[];
extern const int      kEmuVirtualSlotCount;
// Cross-instance / cross-DLL-load shared state used to be a single
// global pointer (m_shared) backed by a named file mapping created in
// DllMain. With multi-device support each EmuAsioDriver instance owns
// its own mapping bound to its physical device — see m_shared in the
// class definition.

// The box settings' defaults (engine/emusbk_box_settings.h) - shared with the
// panel's model, which fills a new box's key with the same values.
static const int kDefaultBufferFrames = EMU_BOXSET_DEFAULT_BUFFER_FRAMES;  // 8 ms at 48k
static const int kMaxBufferFrames     = EMUSBK_BUFFER_FRAMES_MAX;  // 64 ms at 192k = 192 * 64

// USB poll mode constants (microseconds).
static const int kPollUs05 = 500;     // 0.5 ms (HS-3 alts)
static const int kPollUs1  = 1000;    // 1 ms   (HS-4 alts)
static const int kDefaultPollUs = EMU_BOXSET_DEFAULT_POLL_US;   // 0.5 ms

static const int kDefaultUrbsInFlight = EMU_BOXSET_DEFAULT_URBS;

// (rate × channels) combinations where the firmware only exposes HS-3 alts
// (no HS-4 alternative). At these combos the poll mode is forced to 0.5 ms
// regardless of the user's preference.
//
// Underlying rule: HS-4 transactions occur every 1 ms, so the per-millisecond
// byte demand must fit a USB 2.0 HS iso microframe (1024-byte cap; this
// firmware doesn't use high-bandwidth multipliers).
//
//     bytes/ms = rate_kHz × channels × 3        (24-bit PCM)
//     HS-4 unsupported iff bytes/ms > 1024
//
// Worked examples:
//     2-ch / 96  kHz : 96  × 2 × 3 = 576  → HS-4 OK
//     2-ch / 176.4   : 176 × 2 × 3 = 1058 → HS-3 forced
//     4-ch / 96  kHz : 96  × 4 × 3 = 1152 → HS-3 forced  (was missed pre-fix)
//     4-ch / 88.2    : 88  × 4 × 3 = 1058 → HS-3 forced  (was missed pre-fix)
static bool ForcesHs3(int rate_hz, int channels) {
    return EmuForcesHs3(rate_hz, channels) != 0;   // the contract's rule
}

// The stored preference is only half the answer. The panel keeps the
// checkbox unticked and greyed outside the 44.1 family, but that is a UI
// affordance, not enforcement: a host can call setSampleRate without the
// panel ever opening. Deriving the effective value here means the mode
// cannot be active at a rate it does nothing for.
//
// Input ALWAYS runs through the FIFO. There used to be a "direct" path
// that wrote captured frames straight into the host's buffer half, gated
// by AsymActive() / BufferNeedsFifo(); the switch was hard-wired to true
// once the direct path measured worse everywhere (see emusbk_asio.h), so
// the path, the switch and the m_input_pos cursor it wrote were dead and
// were removed 2026-09-05 (audit, Phase 3). The FIFO costs a 2-URB
// preroll on input, which getLatencies reports.

// =====================================================================
// Per-model capability table.
//
// Channel mode is the master setting in our control panel — it drives
// what canSampleRate accepts, what getChannels reports, and what the
// panel's rate dropdown lists. Different devices in the E-mu USB family
// have different capabilities. Entries:
//   pid          — USB product ID
//   in_channels  — fixed input count (always 2 today; future devices may
//                  vary)
//   default_out  — output count to use as the persisted default
//   supports_4ch — true if user can pick 4-ch output mode in the panel
// =====================================================================
// THE TABLE IS THE CONTRACT'S (EMUSBK_DEVICE_CAPS in
// engine/emusbk_contract.h). It moved there 2026-09-15 because the Qt
// panel on Linux asks a model the same questions this driver does -
// which channel modes exist, whether there is a clock to select, which
// vendor controls the box actually has - and two tables would let one
// panel offer a control the hardware has not got. The local name is an
// alias so every `cap->` use below is unchanged.
typedef EmuDeviceCaps DeviceCapability;

static const DeviceCapability* DeviceCapabilityForPid(unsigned int pid) {
    return EmuDeviceCapsForPid(pid);
}

// Parse the USB PID out of THIS instance's device instance id, e.g.
// "USB\VID_041E&PID_3F04\6&3b910cba&1e&0000" -> 0x3F04.
//
// Capabilities MUST come from here, not from EngineDetectDevicePid(): that
// helper walks the interface list and breaks on the FIRST PID_ it finds, so
// it answers "some emusbk device on this machine", not "the device this
// instance is bound to". With more than one E-mu connected, every instance
// inherited the first device's capabilities — the 0204 offered 4-in, the
// Tracker Pre offered a 4-channel mode it does not have, and the clock-source
// dropdown appeared on devices with no S/PDIF. Returns 0 if unparseable.
// Defined further down next to the settings helpers; declared here because
// getDriverName names the device before them.
static const wchar_t* FamilyNameForPid(unsigned int pid);

// WHICH MODEL THIS INSTANCE IS. Not parsed here any more, and not parsed
// at the nine places that used to call a local PidFromInstanceId: it is
// m_pid, captured from enumeration in the constructor.
//
// The local parser looked for "PID_" in the instance id. That held while
// every identity was a Windows devnode; since the identity fallback
// (engine/emusbk_identity.h) two of the three boxes here are called
// "emu~model~3F19" and "emu~model~3F0A", the substring is absent, the
// parser returned 0, and ApplyDeviceCapabilities' "legacy unbound"
// fallback - EngineDetectDevicePid(), i.e. the FIRST E-mu on the machine -
// handed both of them the 0404's capabilities. The S/PDIF row on a box
// with no digital I/O was the visible half; the channel modes, the soft
// limiter and the headphone control were the rest.
//
// EmuIdentityPid() reads every identity form and is used only where no
// enumerated device is in reach.

// =====================================================================
// Construction / destruction
// =====================================================================

EmuAsioDriver::EmuAsioDriver(const wchar_t* instance_id)
    : m_refCount(1)
    , m_initialized(false)
    , m_sampleRate(48000.0)
    , m_buffer_size(0)
    , m_num_buffer_infos(0)
    , m_num_outputs(0)
    , m_num_inputs(0)
    , m_buffer_infos(nullptr)
    , m_input_infos(nullptr)
    , m_output_infos(nullptr)
    , m_in_info_cap(0)
    , m_out_info_cap(0)
    , m_out_frame_ch(0)
    , m_in_frame_ch(0)
    , m_threads_stuck(0)
    , m_buffers_created(false)
    , m_eng_out(nullptr)
    , m_eng_in(nullptr)
    , m_worker_thread_out(nullptr)
    , m_worker_thread_in(nullptr)
    , m_prefill_thread(nullptr)
    , m_prefill_event(nullptr)
    , m_stop_event(nullptr)
    , m_streaming(false)
    , m_buffer_idx(0)
    , m_buffer_pos(0)
    , m_sample_position(0)
    , m_dropout_baseline_out(0)
    , m_dropout_baseline_in(0)
    , m_use_time_info(false)
    , m_preferred_buffer_frames(kDefaultBufferFrames)
    , m_usb_poll_mode_us(kDefaultPollUs)
    , m_urbs_in_flight(kDefaultUrbsInFlight)
    , m_force_buffer_size(false)    // default OFF - see EnsureSettingsKey
    , m_shared(nullptr)
    , m_shared_mapping(NULL)
    , m_pid(0)
    , m_in_channels(2)
    , m_out_channels(2)
    , m_supports_4ch_out(false)
    , m_supports_4ch_in(false)
    , m_supports_multi_clock(false)
    , m_clock_source(0)              // default Internal
    , m_auto_sync_spdif(true)        // default ON — see LoadAutoSyncSpdif
    , m_spdif_watcher(nullptr)       // created later, only on multi-clock devices
    , m_supports_soft_limit(false)   // set from the bound instance's PID
    , m_soft_limit(false)            // matches the device's power-on state
    , m_supports_hp_source(false)    // 0204 only
    , m_hp_source(0)                 // device powers on at Main Out 1/2
    , m_supports_spdif_fmt(false)    // 0404 only
    , m_spdif_format(0)              // device powers on at S/PDIF
    , m_fifo_capacity(0)
    , m_fifo_channels(0)
    , m_fifo_write_idx(0)
    , m_fifo_read_idx(0)
    , m_fifo_margin(0)
    , m_fifo_window(0)
{
    for (int i = 0; i < 8; i++) m_fifo_buf[i] = nullptr;
    m_lastError[0] = '\0';
    memset(&m_callbacks, 0, sizeof(m_callbacks));
    m_device_path[0] = L'\0';
    m_instance_id[0] = L'\0';
    memset(&m_shared_fallback, 0, sizeof(m_shared_fallback));
    m_shared = &m_shared_fallback;

    // Bind this instance to a specific physical device. The instance_id
    // identifies which device — passed in by the COM class factory based
    // on which CLSID slot the host requested (multi-device build). If
    // it's empty (legacy / no slot binding available), fall back to the
    // first emusbk-bound device CM enumerates so single-device hosts
    // still work end-to-end.
    {
        EmusbkDeviceInfo devs[8];
        int n = (int)(sizeof(devs) / sizeof(devs[0]));
        int chosen = -1;
        int enum_rc = EngineEnumerateDevices(devs, &n);
        EMU_DBG_PRINTF(
            "[emusbk_asio] ctor: this=%p requested_instance='%ls' "
            "enum_rc=%d n_devs=%d\n",
            (void*)this,
            instance_id ? instance_id : L"(null)",
            enum_rc, n);
        if (enum_rc == 0 && n > 0) {
            for (int i = 0; i < n; i++) {
                EMU_DBG_PRINTF(
                    "[emusbk_asio] ctor:   dev[%d] pid=%04X family='%s' "
                    "instance='%ls'\n",
                    i, devs[i].pid, devs[i].family_name,
                    devs[i].instance_id);
            }
            if (instance_id && instance_id[0]) {
                // Look for the requested instance ID. _wcsicmp because
                // Windows registry sometimes case-folds USB instance IDs
                // and the SetupDi interface returns them as-stored.
                for (int i = 0; i < n; i++) {
                    if (_wcsicmp(devs[i].instance_id, instance_id) == 0) {
                        chosen = i;
                        break;
                    }
                }
            }
            // The first device ONLY when no instance was requested (legacy,
            // unbound). A REQUESTED box that is not present binds to
            // NOTHING: it used to take the first enumerated box - its path,
            // its identity, so its settings and shared state too - and the
            // 0204's ASIO entry opened the 0404 (2026-09-26). It keeps its
            // own identity below and reports itself not connected.
            if (chosen < 0 && !(instance_id && instance_id[0])) chosen = 0;
            EMU_DBG_PRINTF("[emusbk_asio] ctor: chosen=%d (%s)\n", chosen,
                           chosen < 0 ? "requested device NOT PRESENT"
                           : (instance_id && instance_id[0]) ? "matched" : "unbound: first device");

            if (chosen >= 0) {
                wcsncpy_s(m_device_path,
                          sizeof(m_device_path) / sizeof(wchar_t),
                          devs[chosen].interface_path, _TRUNCATE);
                wcsncpy_s(m_instance_id,
                          sizeof(m_instance_id) / sizeof(wchar_t),
                          devs[chosen].instance_id, _TRUNCATE);
                // THE MODEL, as enumeration reported it - a fact about the
                // device, not a guess from the spelling of its identity.
                m_pid = devs[chosen].pid;
            }
        }
        // Requested but not bound (absent, or nothing enumerated at all):
        // keep the REQUESTED identity, so the settings key, the shared
        // state and the name are this box's own. No device path - every
        // push already skips on that, and start() says it is not connected.
        if (!m_instance_id[0] && instance_id && instance_id[0]) {
            wcsncpy_s(m_instance_id, sizeof(m_instance_id) / sizeof(wchar_t),
                      instance_id, _TRUNCATE);
        }
    }
    // Nothing was enumerated (no device present at all). The identity
    // string is the only thing left, and for a box whose identity is its
    // serial it cannot answer - 0 then means "unknown", which is what
    // ApplyDeviceCapabilities' conservative 2/2 default is for.
    if (!m_pid) m_pid = EmuIdentityPid(m_instance_id);

    // Set up the per-device cross-process shared state mapping after
    // m_instance_id is known so the mapping name is device-specific.
    SetupSharedMapping();

    // Compute per-device settings subkey: HKCU\Software\emusbk\Devices\<sanitised-instance-id>.
    // Backslash, slash, colon are illegal in registry key names — replace
    // with underscore. Empty instance_id (no device bound) falls back to
    // the legacy flat subkey, preserving Phase 0/1 behaviour.
    m_settings_subkey[0] = L'\0';
    if (m_instance_id[0]) {
        // Sanitise instance_id into a registry-key-safe form (replace
        // path separators with underscores). CRITICAL: terminate at the
        // ACTUAL end of the copied string, not just at the array's last
        // slot — otherwise swprintf_s's "%s" reads past the data into
        // uninitialised stack memory, picking up a random tail of bytes
        // and writing it into m_settings_subkey. Different invocations
        // produce different garbage tails, so Load*() reads from one
        // path and Save*() writes to another, making settings appear
        // to vanish across panel sessions.
        //
        // Same logic as SanitiseInstanceIdForSubkey() further down; we
        // open-code it here because the helper is defined after this
        // constructor and adding a forward decl would be more churn
        // than the inline three-line loop.
        wchar_t safe[128];
        size_t  n = 0;
        for (; n < _countof(safe) - 1 && m_instance_id[n]; n++) {
            wchar_t c = m_instance_id[n];
            if (c == L'\\' || c == L'/' || c == L':') c = L'_';
            safe[n] = c;
        }
        safe[n] = L'\0';   // terminate AT the end of the data
        _snwprintf_s(m_settings_subkey, _countof(m_settings_subkey), _TRUNCATE,
                   EMUSBK_REG_DEVICES_W L"\\%s", safe);
    } else {
        // No device bound: use legacy flat layout (Software\emusbk).
        wcsncpy_s(m_settings_subkey, _countof(m_settings_subkey),
                  EMUSBK_REG_ROOT_W, _TRUNCATE);
    }

    LoadPreferredBufferFrames();
    LoadUsbPollModeUs();
    LoadUrbsInFlight();
    LoadSampleRate();
    LoadForceBufferSize();
    // ApplyDeviceCapabilities reads the connected device's PID, looks up
    // per-model channel capabilities, and applies the saved preference (or
    // the model's default) for output channel count.
    ApplyDeviceCapabilities();

    // Soft limiter: 0404 only. Derive it from THIS instance's own
    // instance_id ("USB\VID_041E&PID_3F04\...") rather than the
    // process-wide first-device PID lookup — with several devices
    // connected the latter would put the checkbox on every device's page.
    const unsigned int my_pid = m_pid;
    const EmuDeviceCaps* my_caps = EmuDeviceCapsForPid(my_pid);
    m_supports_soft_limit = my_caps && my_caps->supports_soft_limit != 0;
    m_supports_spdif_fmt  = my_caps && my_caps->supports_spdif_format != 0;
    m_supports_hp_source  = my_caps && my_caps->supports_hp_source != 0;
    // AN AGGREGATE MEMBER'S CONTROLS ARE THE HUB SERVICE'S (2026-11-20). init()
    // refuses a host on a member, but this constructor runs first - and it
    // pushed the box's stored settings, the SYNC SOURCE among them: a host
    // that kept retrying a member's entry (every ~2 s) wrote Internal onto a
    // hardware-synced slave each time, and at its startup, constructing every
    // box's entry, re-clocked every box at once - measured, the outputs of
    // all four stalled 8-80 ms over ~20 s, "iso chain behind" on each, the
    // aggregate's round trip moved. One control, one writer: for a member
    // the hub's box control writes these (and the sync rule the clock), so
    // the Push* functions below do nothing and no S/PDIF watcher starts.
    if (m_instance_id[0]) {
        wchar_t hk[32];
        _snwprintf_s(hk, _countof(hk), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                     EmuFnv1aHashW(m_instance_id));
        m_agg_member = EmuAggregateOwnerOf(hk, NULL, 0) != 0;
    }
    // These all reset to their power-on defaults when the device loses
    // power, so restore the user's choices as soon as we bind to it.
    if (m_supports_soft_limit) { LoadSoftLimit();       PushSoftLimit(); }
    if (m_supports_spdif_fmt)  { LoadSpdifFormat();     PushSpdifFormat(); }
    if (m_supports_hp_source)  { LoadHeadphoneSource(); PushHeadphoneSource(); }
    if (m_supports_multi_clock) PushClockSource();

    // Materialise the device key so all options + DeviceName always exist
    // alongside whatever the user has saved. Idempotent: existing values
    // are left untouched; only missing ones get defaults written.
    EnsureSettingsKey();

    // Bring up the S/PDIF watcher on devices that support multi-clock
    // (today only the 0404). The watcher polls EU 14 sel 0x01 (detected
    // rate) + EU 12 sel 0x03 byte[0] (the box's rate-id, from which lock
    // is derived) every 250 ms and may fire the auto-sync callback if
    // enabled. Started here unconditionally so the detected rate is live
    // before a host first selects S/PDIF as clock source.
    //
    // (The settings page constructed this class too until suite split 5b,
    // and skipped the watcher: the hub service watches every connected
    // box's input. Since 5b-3 only a host's instance exists.)
    if (m_supports_multi_clock && m_device_path[0] && !m_agg_member) {
        m_spdif_watcher = SpdifWatcher_Create(m_device_path);
        if (m_spdif_watcher) {
            SpdifWatcher_SetCallback(m_spdif_watcher, &OnSpdifAutoSync, this);
            SpdifWatcher_SetSignalLostCallback(m_spdif_watcher,
                                               &OnSpdifSignalLost, this);
            RefreshSpdifWatcherWiring();
            RefreshSpdifWatcherRunState();
        }
    }

    // THE RATE TO START AT, by who owns it (CLAUDE1.md "Who owns the rate").
    // The store holds the user's rate for INTERNAL; on External AND locked
    // the source owns it, and a host opening this box at the stored rate
    // would re-rate a slaved box off its lock. So a host that asks
    // getSampleRate before choosing gets what the box is really running.
    m_sampleRate = (ASIOSampleRate)EffectiveOpenRate((int)m_sampleRate);

    // If a previous IASIO instance in this session set a rate (via
    // setSampleRate) that's still recorded in m_shared->sample_rate,
    // prefer it over our registry default. This keeps successive
    // driver instances aligned: DAWs that respond to
    // kAsioResetRequest by destroying + recreating the IASIO would
    // otherwise revert to the user's panel-preferred rate, ignoring
    // the rate they themselves just requested. canSampleRate guard
    // protects us from a stale value that's incompatible with the
    // current channel mode (e.g. 192k while in 4-ch mode).
    //
    // ONE SOURCE OF TRUTH, chosen by whether a session is LIVE:
    //   - something running  -> the shared block, which is what the
    //     hardware is actually doing;
    //   - nothing running    -> the registry, which is what the user set.
    //
    // The block is only cleared when its last holder exits, and the panel
    // keeps a read view open, so a value can outlive the session that
    // wrote it by hours. Adopting it unconditionally let a dead session's
    // rate outrank the saved setting: measured on a 0204 with SampleRate
    // 96000 in the registry and a stale 44100 in the block, the Devices
    // tab said 96 kHz and this dialog said 44.1 kHz at the same moment.
    LONG live_rate  = EmuReadRate(InterlockedCompareExchange(&m_shared->sample_rate, 0, 0));
    LONG live_strm  = InterlockedCompareExchange(&m_shared->streaming, 0, 0);
    LONG live_bufs  = InterlockedCompareExchange(&m_shared->buffers_created, 0, 0);
    LONG live_owner = InterlockedCompareExchange(&m_shared->owner_pid, 0, 0);
    const bool session_live = (live_strm || live_bufs || live_owner);
    if (session_live && live_rate > 0 &&
        canSampleRate((ASIOSampleRate)live_rate) == ASE_OK) {
        m_sampleRate = (ASIOSampleRate)live_rate;
    }

    // THE SETTINGS THIS INSTANCE WAS LOADED WITH - the settings watch's
    // baseline (SettingsWatchStart). After EnsureSettingsKey, so a default
    // it writes is not a change.
    if (m_instance_id[0] && m_settings_subkey[0]) {
        ReadWatchedSettings(m_watch_snap);
        m_watch_armed = true;
    }

    InterlockedIncrement(&g_dll_object_count);
}

EmuAsioDriver::~EmuAsioDriver() {
    if (m_streaming) stop();
    if (m_buffers_created) disposeBuffers();
    // Rule A: the host lets go of the box. After the engines are closed,
    // so a hub woken now finds the box free; another instance may still
    // hold the signal, and the hub asks the signal, not us.
    if (m_held_event) {
        CloseHandle(m_held_event);
        m_held_event = nullptr;
        WakeHubService();
    }
    if (m_spdif_watcher) {
        // Unhook `this` BEFORE the destroy. If the worker's join times
        // out (a control transfer hung for its full timeout), Destroy
        // leaks the watcher rather than free it under the thread - but
        // this object is freed regardless, and a worker that wakes
        // later would call back into it. With the callbacks cleared
        // under the watcher's lock it finds nothing to call (audit A23).
        SpdifWatcher_SetCallback(m_spdif_watcher, nullptr, nullptr);
        SpdifWatcher_SetSignalLostCallback(m_spdif_watcher, nullptr, nullptr);
        SpdifWatcher_Destroy(m_spdif_watcher);
        m_spdif_watcher = nullptr;
    }
    TeardownSharedMapping();
    InterlockedDecrement(&g_dll_object_count);
}

// =====================================================================
// S/PDIF watcher integration
// =====================================================================
//
// OnSpdifAutoSync runs on the watcher's worker thread. It only fires
// when:
//   - auto-sync is currently enabled (the watcher checked before
//     calling),
//   - the new detected rate has been stable for ≥ 3 reads (~750 ms),
//   - the new rate-id differs from the one the watcher last "knows"
//     was committed.
// We update m_sampleRate - NOT the stored setting, which is the user's
// rate for Internal - and ask the host to reset if it holds the box.
// After the reset cycle, the host will call createBuffers
// again, the engine will re-open the device, and the engine itself
// issues SET_CUR(EU 12 sel 0x03) on open with the new rate. So we
// don't have to do that SET_CUR ourselves here — letting the engine's
// open path do it keeps the rate-id <-> alt setting consistent.
void EmuAsioDriver::OnSpdifAutoSync(void* user_data,
                                    int new_rate_id,
                                    uint32_t new_rate_hz) {
    EmuAsioDriver* self = (EmuAsioDriver*)user_data;
    if (!self) return;
    if (new_rate_id < 0) return;

    // Only honour auto-sync when clock source is actually S/PDIF.
    if (self->m_clock_source != 1) return;

    // canSampleRate also acts as a 4-ch-mode guard (rejects 176.4/192k
    // when in 4-ch mode). If the source rate isn't supportable in the
    // current channel configuration, ignore the request — better to
    // stay silent than to glitch the host with an impossible rate.
    if (self->canSampleRate((ASIOSampleRate)new_rate_hz) != ASE_OK) return;

    bool rate_changed = ((int)self->m_sampleRate != (int)new_rate_hz);

    // THE WIRE, NOT THE STORE. The driver follows the source - m_sampleRate
    // is what it runs at and tells its host - but the stored SampleRate is
    // the user's rate for Internal and is never overwritten with the
    // source's (owner's rule, 2026-09-22; CLAUDE1.md "Who owns the rate").
    if (rate_changed) {
        self->m_sampleRate = (ASIOSampleRate)new_rate_hz;
    }

    if ((self->m_streaming || self->m_buffers_created) && self->m_callbacks.asioMessage) {
        // Streaming: let the host's reset cycle re-open the engine,
        // which will SET_CUR rate-id as part of EngineOpenByPath. We
        // only fire the reset if the rate actually changed — re-firing
        // for an already-correct rate would just glitch audio.
        if (rate_changed) {
            self->m_callbacks.asioMessage(kAsioResetRequest, 0, NULL, NULL);
        }
    } else if (!self->BoxHeld()) {
        // Nothing holds the box: no engine to re-open, so the SET_CUR has
        // to be issued directly via the watcher's handle. This is what
        // makes the box lock even when no DAW is running. Idempotent — if
        // the box is already at this rate-id it just re-confirms.
        SpdifWatcher_SetDeviceRateId(self->m_spdif_watcher, new_rate_id);
    }
    // else: another process streams this box (the hub, another host). Its
    // rate is that stream's, and nothing re-rates a box under a stream it
    // does not own - the service applies the same rule (BoxIdle).
    EMU_DBG_PRINTF(
        "[emusbk_asio] auto-sync to S/PDIF: rate=%u Hz (rate-id=%d) "
        "streaming=%d rate_changed=%d\n",
        new_rate_hz, new_rate_id, self->m_streaming ? 1 : 0,
        rate_changed ? 1 : 0);
}

// The rate to open this box at: the stored setting, unless the source owns
// the rate (EmuEffectiveRateHz - External AND locked), asked of the box
// (EmuBoxEffectiveRateHz, once, at construction). (The settings page asked
// the hub service's reading instead; it is the control panel's since suite
// split 5b.) A rate the current channel mode cannot carry is not adopted.
int EmuAsioDriver::EffectiveOpenRate(int stored_hz) {
    if (!m_supports_multi_clock || !m_device_path[0]) return stored_hz;
    const int eff = EmuBoxEffectiveRateHz(m_device_path, stored_hz);
    if (eff != stored_hz && canSampleRate((ASIOSampleRate)eff) != ASE_OK) {
        return stored_hz;
    }
    return eff;
}

// Does ANYTHING hold this box - this instance, or another process (a host,
// the hub, a virtual's direct route)? A box something holds is running that
// holder's rate, so auto-sync may not re-rate it directly. This instance's
// mapping is read-write, so the Interlocked reads
// are safe here (the panel's own read-only views read plainly).
bool EmuAsioDriver::BoxHeld() const {
    if (m_streaming || m_buffers_created) return true;
    if (!m_shared) return false;
    return InterlockedCompareExchange(&m_shared->streaming, 0, 0) != 0 ||
           InterlockedCompareExchange(&m_shared->buffers_created, 0, 0) != 0 ||
           InterlockedCompareExchange(&m_shared->owner_pid, 0, 0) != 0 ||
           InterlockedCompareExchange(&m_shared->hub_claim, 0, 0) != 0;
}

// Push current m_clock_source / m_auto_sync_spdif state into the
// watcher's auto-sync flag. Called whenever the user toggles either,
// plus once during startup. The watcher itself keeps polling either
// way (so the status display is always live); this just controls
// whether it acts on detected rate changes.
void EmuAsioDriver::RefreshSpdifWatcherWiring() {
    if (!m_spdif_watcher) return;
    int auto_active = (m_clock_source == 1 && m_auto_sync_spdif) ? 1 : 0;
    SpdifWatcher_SetAutoSync(m_spdif_watcher, auto_active);
}

// The watcher used to run only in 4-channel mode, on the reasoning that
// 2-ch carries no S/PDIF audio so polling was wasted IOCTLs. Two things
// changed that. The detected-rate register is now the GATE on selecting
// External, so it must be live before the choice is offered rather than
// after; and External is legitimate in 2-channel mode - measured locking
// against an external converter - because a clock chain passes a clock
// without passing audio.
void EmuAsioDriver::RefreshSpdifWatcherRunState() {
    if (!m_spdif_watcher) return;
    if (m_supports_multi_clock) {
        SpdifWatcher_Start(m_spdif_watcher);
    } else {
        SpdifWatcher_Stop(m_spdif_watcher);
    }
}

// =====================================================================
// Per-device cross-process shared state
// =====================================================================
//
// Replaces the Phase-0/1 single global g_shared mapping. Each instance
// computes a device-specific mapping name from a hash of m_instance_id,
// so cross-process attaches (an ASIO host's panel-process + worker-process
// for the SAME physical device) match each other while attaches from
// different physical devices stay separated.
//
// "Local\" prefix scopes the mapping to the current logon session.

// FNV-1a over the wide string. MUST stay byte-identical to the other two
// implementations of this hash — EmuFnv1aHashW (asio/emusbk_virtual.cpp,
// also used by the hub) and InstanceIdHash (panel/emusbk_panel.c) — because
// all three name the SAME cross-process objects: the per-device shared state
// `Local\emusbk_asio_state_v2_<hash>` and the `hw_<hash>` routing keys.
//
// This one used to case-fold. That was invisible while the instance id came
// from the device-interface path (always lowercase), but device identity now
// comes from CM_Get_Device_IDW, which returns UPPERCASE. The fold then made
// this hash disagree with the other two, so the driver published its shared
// state under a name the panel never read — "In use by" went blank for any
// device opened through the ASIO DLL, while hub-held devices still worked
// because the hub uses the non-folding version.
//
// Do not "normalise" case here again without changing all three together,
// and note that changing the hash invalidates every stored hw_ routing key.
static unsigned int InstanceIdHash(const wchar_t* s) {
    return EmuFnv1aHashW(s);   // the contract's hash, engine/emusbk_contract.h
}

void EmuAsioDriver::SetupSharedMapping() {
    char map_name[80];
    if (m_instance_id[0]) {
        unsigned int h = InstanceIdHash(m_instance_id);
        snprintf(map_name, sizeof(map_name),
                 EMUSBK_DEVICE_STATE_MAP_FMT_A, h);
    } else {
        // No device bound — fall back to a process-wide name so existing
        // single-device behaviour is preserved when no physical device is
        // present (driver still loads, panel still opens with empty state).
        snprintf(map_name, sizeof(map_name), EMUSBK_DEVICE_STATE_MAP_NODEV_A);
    }
    m_shared_mapping = CreateFileMappingA(
        INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
        0, sizeof(EmuSharedState), map_name);
    DWORD le = GetLastError();
    if (m_shared_mapping) {
        EmuSharedState* mapped = (EmuSharedState*)MapViewOfFile(
            m_shared_mapping, FILE_MAP_ALL_ACCESS, 0, 0,
            sizeof(EmuSharedState));
        if (mapped) m_shared = mapped;
    }
    EMU_DBG_PRINTF(
        "[emusbk_asio] SetupSharedMapping: this=%p map='%s' handle=%p "
        "shared=%p err=%lu (%s)\n",
        (void*)this, map_name, (void*)m_shared_mapping, (void*)m_shared, le,
        le == ERROR_ALREADY_EXISTS ? "ALREADY_EXISTS (sharing)" : "first-create");
    (void)le;
}

void EmuAsioDriver::TeardownSharedMapping() {
    if (m_shared && m_shared != &m_shared_fallback) {
        UnmapViewOfFile(m_shared);
        m_shared = &m_shared_fallback;
    }
    if (m_shared_mapping) {
        CloseHandle(m_shared_mapping);
        m_shared_mapping = NULL;
    }
}

// =====================================================================
// IUnknown
// =====================================================================

HRESULT STDMETHODCALLTYPE EmuAsioDriver::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    // Per Steinberg's ASIO convention the host queries with IID == driver
    // CLSID. With multi-device CLSID slots we accept any of the 8 slot
    // CLSIDs as a valid IASIO IID — they all map to the same class
    // implementation; only the per-slot device binding (resolved in the
    // class factory before this object was constructed) differs.
    if (IsEqualIID(riid, IID_IUnknown)) {
        *ppv = static_cast<IASIO*>(this);
        AddRef();
        return S_OK;
    }
    for (int i = 0; i < kEmuAsioSlotCount; i++) {
        if (IsEqualIID(riid, CLSID_EmuAsio_Slot[i])) {
            *ppv = static_cast<IASIO*>(this);
            AddRef();
            return S_OK;
        }
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE EmuAsioDriver::AddRef() {
    return (ULONG)InterlockedIncrement(&m_refCount);
}

ULONG STDMETHODCALLTYPE EmuAsioDriver::Release() {
    LONG c = InterlockedDecrement(&m_refCount);
    if (c == 0) {
        // Stop BEFORE deciding to delete — a host that releases without
        // calling stop() first would otherwise reach stop() from inside
        // the destructor, discovering m_threads_stuck too late to stop
        // the delete.
        if (m_streaming) stop();
        // See m_threads_stuck: an engine worker that outlived its join is
        // still calling EngineOutCallback/EngineInCallback, both of which
        // dereference `this` and the ASIO buffers the destructor frees.
        if (m_threads_stuck) return 0;
        delete this;
    }
    return (ULONG)c;
}

// =====================================================================
// Helpers
// =====================================================================

// Pick the right alt setting + iface + rate-id for a given (rate, channels,
// recording-vs-playback). For recording we route to iface 2 (EP 0x82 IN);
// the alt numbering on iface 2 mirrors the iface 1 stereo layout (alts 1-10).
//
// USB poll mode (m_usb_poll_mode_us): 500 = HS-3 (0.5 ms iso), 1000 = HS-4
// (1 ms iso). For rates / channel counts where the device only exposes one
// poll mode, we fall back to whatever's available regardless of preference:
//   - 176.4 / 192 kHz stereo: HS-3 only (alts 9, 10)
//   - 88.2 / 96 kHz 4-channel: HS-3 only (alts 15, 16)
void EmuAsioDriver::PickAltForRate(ASIOSampleRate rate, int channels, int recording,
                                   unsigned char* iface, unsigned char* alt, int* rate_id) {
    int  r              = (int)rate;
    int  eff_channels   = (channels == 4) ? 4 : 2;
    // The stored preference, plus the contract's per-model rule: the 0204
    // at a fractional rate must not play on a 0.5 ms alt while it
    // captures (EmuHs3StallsCapture) - the poll-mode setting is the
    // user's latency choice, not permission to lose the inputs.
    // PLAYBACK ONLY, AND ONLY IN DUPLEX: a host that opened no inputs
    // keeps its poll mode - the stall needs the capture stream. The input
    // count is createBuffers' and start() is what calls this, so it is
    // known here.
    //
    // THE CAPTURE follows the user's mode except where the contract keeps it
    // on 0.5 ms (EmuCapturePrefer1ms): on the 0204 at a fractional rate a
    // 1 ms capture failed with either playback form (2026-09-14). It used to
    // follow the mode there too, so a 0204 set to 1 ms ran the measured-bad
    // pair (2026-10-27).
    const bool duplex   = (m_num_inputs > 0);
    const int  user_1ms = (m_usb_poll_mode_us == kPollUs1);
    bool prefer_1ms     = (recording ? EmuCapturePrefer1ms(m_pid, r, user_1ms)
                                     : EmuPlaybackPrefer1ms(m_pid, r, user_1ms, duplex)) != 0 &&
                          !ForcesHs3(r, eff_channels);

    *iface = recording ? 2 : 1;
    // Iface 1 (playback) and iface 2 (capture) share the same alt-numbering
    // structure on the 0404 (verified from the descriptor):
    //   alts 1..10  → 2-channel at all six rates (HS-4 odd, HS-3 even, then
    //                 HS-3-only at 176.4 / 192k).
    //   alts 11..16 → 4-channel at 44.1 / 48 / 88.2 / 96 kHz (HS-4 + HS-3
    //                 variants where bandwidth permits).
    // The 0204 / 0202 / Tracker Pre have only iface 1 (output) with 4-ch
    // alts; their iface 2 is 2-ch only — but PickAltForRate isn't called
    // with channels=4 for recording on those devices because m_in_channels
    // stays at 2 there (m_supports_4ch_in is false).
    // The table is the contract's (engine/emusbk_contract.h). A 4-channel
    // request above 96 kHz comes back stereo there; this driver never
    // makes one, because the 96 kHz ceiling is enforced before this is
    // called (m_supports_4ch_in / the output channel setting).
    EmuPickAlt(r, eff_channels, prefer_1ms, alt, rate_id);
}

void EmuAsioDriver::FireBufferSwitch() {
    // Defensive: zero the output buffer half we're about to ask the host
    // to fill. The ASIO contract says the host MUST write valid audio
    // here — but if the host's render thread is busy (e.g. in the middle
    // of a seek operation in an ASIO host), its bufferSwitch handler may
    // return without writing. Without this zero-fill, the half still
    // holds the previous cycle's audio and we play it — perceived as a
    // "buzz" lasting as long as the host stall.
    //
    // If the host follows the contract and writes valid audio in its
    // bufferSwitch handler, our zeros are immediately overwritten and
    // there's no audible effect.
    // Iterate the array's CAPACITY (advertised channels), not the opened
    // count — a host may open a sparse subset, so slot index != opened index.
    // Unopened channels are NULL entries and are skipped.
    if (m_output_infos && m_out_info_cap > 0 && m_buffer_size > 0) {
        const size_t per_ch_bytes = (size_t)m_buffer_size * sizeof(int32_t);
        for (long ch = 0; ch < m_out_info_cap; ch++) {
            void* p = m_output_infos[ch] ? m_output_infos[ch]->buffers[m_buffer_idx] : nullptr;
            if (p) memset(p, 0, per_ch_bytes);
        }
    }

    // Playback-only fallback: no capture engine, so nothing ever writes
    // the input half. Zero it — the halves are reused, so whatever was
    // there last would otherwise repeat as a loop for the whole session.
    if (!m_eng_in && m_input_infos && m_in_info_cap > 0 && m_buffer_size > 0) {
        const size_t per_ch_bytes = (size_t)m_buffer_size * sizeof(int32_t);
        for (long ch = 0; ch < m_in_info_cap; ch++) {
            void* p = m_input_infos[ch] ? m_input_infos[ch]->buffers[m_buffer_idx]
                                        : nullptr;
            if (p) memset(p, 0, per_ch_bytes);
        }
    }

    // Drain the FIFO into the input buffer half about to be read by the
    // host.
    if (m_eng_in && m_num_inputs > 0) {
        FifoDrainToAsioBuffer(m_buffer_size);
    }

    if (m_use_time_info && m_callbacks.bufferSwitchTimeInfo) {
        // Build the AsioTimeInfo payload DAWs expect. systemTime is
        // nanoseconds since some epoch (we use QPC); samplePosition is the
        // running OUT sample counter; sampleRate / speed describe the engine.
        ASIOTime t;
        memset(&t, 0, sizeof(t));
        LARGE_INTEGER pc, freq;
        QueryPerformanceCounter(&pc);
        QueryPerformanceFrequency(&freq);
        ULONG64 ns = (ULONG64)((double)pc.QuadPart * 1e9 / (double)freq.QuadPart);
        t.timeInfo.systemTime.lo     = (unsigned long)(ns & 0xFFFFFFFFu);
        t.timeInfo.systemTime.hi     = (unsigned long)((ns >> 32) & 0xFFFFFFFFu);
        LONG64 spos = m_sample_position;
        t.timeInfo.samplePosition.lo = (unsigned long)((ULONG64)spos & 0xFFFFFFFFu);
        t.timeInfo.samplePosition.hi = (unsigned long)(((ULONG64)spos >> 32) & 0xFFFFFFFFu);
        t.timeInfo.sampleRate        = m_sampleRate;
        t.timeInfo.speed             = 1.0;
        t.timeInfo.flags             = kSystemTimeValid | kSamplePositionValid
                                     | kSampleRateValid | kSpeedValid;
        m_callbacks.bufferSwitchTimeInfo(&t, m_buffer_idx, ASIOTrue);
    } else if (m_callbacks.bufferSwitch) {
        m_callbacks.bufferSwitch(m_buffer_idx, ASIOTrue);
    }

    // Roll any new URB errors into the cross-process dropout counter so
    // the panel reflects them while streaming. Cheap: two atomic reads
    // + at most an InterlockedAdd when there's a delta.
    AggregateDropouts();
}

// =====================================================================
// Per-packet engine callback (runs on worker thread)
//
// Pulls audio from the current ASIO output buffer for each output channel,
// interleaves and converts ASIOSTInt32LSB → packed 24-bit LE, writes into
// the URB packet buffer. When a buffer's worth of frames is consumed,
// fires bufferSwitch and swaps to the other ASIO buffer.
// =====================================================================

int EmuAsioDriver::EngineOutCallback(void* user, unsigned char* buf,
                                     unsigned long bytes, unsigned int frames) {
    EmuAsioDriver* self = (EmuAsioDriver*)user;

    // Fast stop check — return non-zero from here to break out of EngineRun.
    if (WaitForSingleObject(self->m_stop_event, 0) == WAIT_OBJECT_0) return 1;

    const long buf_size  = self->m_buffer_size;
    const long n_outs    = self->m_num_outputs;

    if (n_outs <= 0 || !self->m_buffer_infos || buf_size <= 0) {
        // Nothing wired up — output silence.
        memset(buf, 0, bytes);
        return 0;
    }

    unsigned int frames_remaining = frames;
    unsigned char* dst = buf;
    const unsigned int sample_bytes = 3;             // packed 24-bit
    // Stride by the ALT's channel count, not the host's — see m_out_frame_ch.
    const long frame_ch = (self->m_out_frame_ch > 0)
                            ? self->m_out_frame_ch
                            : ((self->m_out_channels == 4) ? 4 : 2);
    const unsigned int frame_bytes  = (unsigned int)frame_ch * sample_bytes;

    // `bytes` is the packet's real capacity and is the hard limit; `frames`
    // is only what the engine expects to fit.
    if (frames_remaining > bytes / frame_bytes) {
        unsigned int fit = (unsigned int)(bytes / frame_bytes);
        memset(buf + (size_t)fit * frame_bytes, 0,
               bytes - (size_t)fit * frame_bytes);
        frames_remaining = fit;
    }

    while (frames_remaining > 0) {
        long avail = buf_size - self->m_buffer_pos;
        if (avail <= 0) {
            // We've finished consuming buffer[m_buffer_idx]. Per the
            // canonical double-buffer pattern: tell the host to refill
            // THIS buffer (we'll need it again one buffer-period from
            // now), then swap to consume the OTHER buffer (already
            // pre-filled in start() or filled in the previous cycle).
            self->FireBufferSwitch();             // bufferSwitch(m_buffer_idx) — host refills the just-drained half
            // Write atomically — IN worker reads m_buffer_idx from a
            // different thread (cross-thread visibility). Same-thread
            // reads in this callback observe the new value via program
            // order; no atomic-read needed for those.
            InterlockedExchange(&self->m_buffer_idx, 1 - self->m_buffer_idx);
            self->m_buffer_pos = 0;
            avail = buf_size;
        }

        unsigned int take = (frames_remaining < (unsigned int)avail)
                          ? frames_remaining : (unsigned int)avail;

        // Copy `take` frames, interleaving channels and converting
        // ASIOSTInt32LSB (32-bit container, 24-bit data left-justified)
        // → packed 24-bit LE, 3 bytes per sample. Indirected via
        // m_output_infos[ch] so the host can pass ASIOBufferInfo[] in
        // any order in createBuffers.
        for (unsigned int f = 0; f < take; f++) {
            for (long ch = 0; ch < frame_ch; ch++) {
                // Channels the host didn't ask for go out as silence. Bound
                // by the lookup's CAPACITY, not the opened count — a sparse
                // open (channelNum 2,3 only) has n_outs == 2 but lives in
                // slots 2 and 3.
                ASIOBufferInfo* bi = (self->m_output_infos && ch < self->m_out_info_cap)
                                       ? self->m_output_infos[ch] : nullptr;
                int32_t* src_ch = bi ? (int32_t*)bi->buffers[self->m_buffer_idx] : nullptr;
                int32_t v = src_ch ? src_ch[self->m_buffer_pos + f] : 0;
                EmuPack24LE(dst + f * frame_bytes + ch * sample_bytes, (int)v);
            }
        }

        self->m_buffer_pos += (long)take;
        frames_remaining   -= take;
        dst                += (size_t)take * frame_bytes;
    }

    InterlockedAdd64(&self->m_sample_position, (LONG64)frames);
    return 0;
}

// =====================================================================
// Per-packet IN engine callback (runs on IN worker thread)
//
// Receives `frames` of captured audio (interleaved 24-bit packed LE) per
// IN URB packet. Deinterleaves and converts to ASIOSTInt32LSB
// (32-bit container, 24-bit data left-justified) and push them into the
// per-channel FIFO; FireBufferSwitch drains it into the host's buffer.
// =====================================================================

int EmuAsioDriver::EngineInCallback(void* user, unsigned char* buf,
                                    unsigned long bytes, unsigned int frames) {
    EmuAsioDriver* self = (EmuAsioDriver*)user;
    if (WaitForSingleObject(self->m_stop_event, 0) == WAIT_OBJECT_0) return 1;

    const long n_ins = self->m_num_inputs;
    if (n_ins <= 0 || !self->m_buffer_infos || self->m_buffer_size <= 0) {
        return 0;   // capture not active — discard
    }

    const unsigned int sample_bytes = 3;
    // Stride by the capture alt's channel count — see m_in_frame_ch. A host
    // that asked for fewer channels than the alt carries must still skip
    // the full frame, or every frame after the first is misaligned.
    const long frame_ch = (self->m_in_frame_ch > 0)
                            ? self->m_in_frame_ch
                            : ((self->m_in_channels == 4) ? 4 : 2);
    const unsigned int frame_bytes  = (unsigned int)frame_ch * sample_bytes;
    if (bytes < frames * frame_bytes) {
        // Truncated packet (device produced fewer frames than expected).
        // Trust `bytes`, derive frames from it.
        frames = bytes / frame_bytes;
    }

    // Deinterleave + convert into per-channel int32 and push to the FIFO
    // ring. Drain happens in FireBufferSwitch. Deinterleave every
    // HARDWARE channel in the frame, not just the count the host opened -
    // ASIO channel N is hardware channel N, and a host that opened only
    // channels 2,3 still needs 2,3 filled.
    int32_t per_ch[8] = {0};
    const long fifo_ch = (frame_ch < 8) ? frame_ch : 8;
    for (unsigned int f = 0; f < frames; f++) {
        unsigned char* fp = buf + (size_t)f * frame_bytes;
        for (long ch = 0; ch < fifo_ch; ch++) {
            unsigned char* src = fp + ch * sample_bytes;
            per_ch[ch] = ((int32_t)src[0] << 8)
                       | ((int32_t)src[1] << 16)
                       | ((int32_t)src[2] << 24);
        }
        self->FifoPushFrame(per_ch, fifo_ch);
    }
    return 0;
}

// =====================================================================
// Worker thread procs
//
// OUT thread opens iface 1 OUT engine; drives bufferSwitch and consumption.
// IN thread opens iface 2 IN engine; deinterleaves received audio into
// ASIO input buffers. Stop signaled via m_stop_event for both, polled
// per-packet inside the engine callbacks.
// =====================================================================

// Workers just drive the already-opened engine via EngineRun. Engine open
// happens in start() on the host thread for ordering safety; close is
// done in stop() after the workers have exited.
DWORD WINAPI EmuAsioDriver::PrefillThreadProc(LPVOID param) {
    ((EmuAsioDriver*)param)->PrefillThread();
    return 0;
}

void EmuAsioDriver::PrefillThread() {
    if (!m_prefill_event || !m_stop_event) return;
    if (WaitForSingleObject(m_prefill_event, INFINITE) != WAIT_OBJECT_0) return;
    if (WaitForSingleObject(m_stop_event, 0) == WAIT_OBJECT_0) return;

    // The gate is set immediately before start() returns. Give the host a
    // short head start to leave ASIOStart and arm its "running" callback
    // state, then deliver the first bufferSwitchTimeInfo asynchronously.
    // Audition 2020 discards callbacks made re-entrantly from inside
    // start(); its worker-driven first callback is otherwise too late for
    // the short start probe and it reports "device not started".
    LARGE_INTEGER f, t0, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    const LONGLONG ticks = f.QuadPart / 12000;  // about 83 microseconds
    do {
        YieldProcessor();
        if (WaitForSingleObject(m_stop_event, 0) == WAIT_OBJECT_0) return;
        QueryPerformanceCounter(&now);
    } while (now.QuadPart - t0.QuadPart < ticks);

    if (WaitForSingleObject(m_stop_event, 0) != WAIT_OBJECT_0) {
        FireBufferSwitch();
    }
}

void EmuAsioDriver::AggregateDropouts() {
    // Pull engine error counters and roll the delta since last call into
    // the cross-process dropout_count. Called frequently from the OUT
    // worker (via FireBufferSwitch) so the panel sees live updates,
    // and once more from stop() after workers have been joined to
    // capture the final batch. Single-threaded by construction:
    // OUT-worker-only during streaming; host-thread-only post-join.
    if (m_eng_out) {
        EmusbkEngineStats st;
        EngineGetStats(m_eng_out, &st);
        LONG cur   = (LONG)st.data_urbs_errored;
        LONG delta = cur - m_dropout_baseline_out;
        if (delta > 0) {
            InterlockedAdd(&m_shared->dropout_count, delta);
            m_dropout_baseline_out = cur;
        }
    }
    if (m_eng_in) {
        EmusbkEngineStats st;
        EngineGetStats(m_eng_in, &st);
        LONG cur   = (LONG)st.data_urbs_errored;
        LONG delta = cur - m_dropout_baseline_in;
        if (delta > 0) {
            InterlockedAdd(&m_shared->dropout_count, delta);
            m_dropout_baseline_in = cur;
        }
    }
}

void EmuAsioDriver::NotifyDeviceLost() {
    // Idempotent gate — first worker to detect wins; the second worker's
    // notify is a no-op so the host doesn't get two reset requests in a
    // row.
    //
    // Dropout aggregation is NOT done here — it's owned by the OUT worker
    // (FireBufferSwitch) and the post-join path in stop(). Doing it here
    // would race with FireBufferSwitch and double-count.
    if (InterlockedCompareExchange(&m_shared->device_lost, 1, 0) != 0) return;

    snprintf(m_lastError, 256, "Device disconnected during streaming");
    // After EngineRun has returned - the stream is over, this is no
    // audio thread - and once per loss (the gate above).
    NoticeHost(EMU_HOST_NOTICE_LOST);

    // Fire kAsioResetRequest from the worker thread. ASIO hosts handle this
    // by stopping, disposing buffers, and (typically) re-creating buffers
    // from scratch — at which point our start() will try EngineOpen again
    // and either succeed (device replugged) or fail (still gone, host
    // shows error). Some hosts only stop and require user action — also
    // fine; the user re-engages via Studio Setup.
    if (m_callbacks.asioMessage) {
        m_callbacks.asioMessage(kAsioResetRequest, 0, NULL, NULL);
    }
}

DWORD WINAPI EmuAsioDriver::WorkerThreadProcOut(LPVOID param) {
    EmuAsioDriver* self = (EmuAsioDriver*)param;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (self->m_eng_out) EngineRun(self->m_eng_out, EMUSBK_ENGINE_RUN_FOREVER);
    // EngineRun returns either when the user callback asks to stop (its
    // return value) or when the engine detected the device disappeared.
    // The second case is the one we care about: signal the host so it can
    // re-init. (It once had a 24 h horizon too, which stopped the stream
    // with nothing told to the host.)
    if (self->m_eng_out && EngineDeviceLost(self->m_eng_out)) {
        self->NotifyDeviceLost();
    }
    return 0;
}

DWORD WINAPI EmuAsioDriver::WorkerThreadProcIn(LPVOID param) {
    EmuAsioDriver* self = (EmuAsioDriver*)param;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (self->m_eng_in) EngineRun(self->m_eng_in, EMUSBK_ENGINE_RUN_FOREVER);
    if (self->m_eng_in && EngineDeviceLost(self->m_eng_in)) {
        self->NotifyDeviceLost();
    }
    return 0;
}

// =====================================================================
// IASIO methods
// =====================================================================

// What a host hit, left for the control panel's tray balloon (contract:
// EMUSBK_REG_HOST_NOTICE_VALUE). Called where the message is set, on the
// refusals and faults a person can act on - not on a host's own protocol
// slips (createBuffers twice, a bad channel number), which a balloon
// would only make noise about. Never on an audio thread.
void EmuHostNoticeW(wchar_t kind, const wchar_t* subject, const wchar_t* text) {
    wchar_t exe[MAX_PATH] = L"";
    const wchar_t* base = L"A program";
    if (GetModuleFileNameW(NULL, exe, _countof(exe))) {
        wchar_t* b = exe;
        for (wchar_t* p = exe; *p; p++) {
            if (*p == L'\\' || *p == L'/') b = p + 1;
        }
        const size_t bl = wcslen(b);
        if (bl > 4 && _wcsicmp(b + bl - 4, L".exe") == 0) b[bl - 4] = L'\0';
        if (b[0]) base = b;
    }
    // The one record writer (engine/emusbk_notice.h).
    EmuNoticePost(kind, subject, base, text);
}

void EmuHostNotice(wchar_t kind, const wchar_t* subject, const char* text) {
    wchar_t wtext[256] = L"";
    if (text && text[0] &&
        !MultiByteToWideChar(CP_ACP, 0, text, -1, wtext, _countof(wtext))) {
        wtext[0] = L'\0';
    }
    EmuHostNoticeW(kind, subject, wtext);
}

void EmuPidProgramName(DWORD pid, char* out, size_t cch) {
    if (!out || !cch) return;
    snprintf(out, cch, "%s", "another program");
    if (!pid) return;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return;
    wchar_t path[MAX_PATH] = L"";
    DWORD n = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(h, 0, path, &n);
    CloseHandle(h);
    if (!ok) return;
    wchar_t* b = path;
    for (wchar_t* p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/') b = p + 1;
    }
    const size_t bl = wcslen(b);
    if (bl > 4 && _wcsicmp(b + bl - 4, L".exe") == 0) b[bl - 4] = L'\0';
    char a[MAX_PATH];
    if (b[0] && WideCharToMultiByte(CP_ACP, 0, b, -1, a, (int)sizeof(a), NULL, NULL)) {
        snprintf(out, cch, "%s", a);
    }
}

// Run the hub service's supervisor now rather than on its next 500 ms tick
// (EMUSBK_HUBD_WAKE_NAME - the cross-process EmusbkHubNudge). Nothing when
// no service runs.
static void WakeHubService() {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, EMUSBK_HUBD_WAKE_NAME);
    if (!e) return;
    SetEvent(e);
    CloseHandle(e);
}

bool EmuAsioDriver::HubWillYield() const {
    if (!m_held_event) return false;
    HANDLE e = OpenEventA(SYNCHRONIZE, FALSE, EMUSBK_HUB_YIELDS_EVT_NAME_A);
    if (!e) return false;
    CloseHandle(e);
    return true;
}

void EmuAsioDriver::NoticeHost(wchar_t kind) {
    // A HOST's open only: Identify and the latency calibration build this
    // class inside the hub service and say their own failures their way.
    if (!m_host_opened) return;
    wchar_t subject[32] = L"";
    if (m_instance_id[0]) {
        _snwprintf_s(subject, _countof(subject), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                     EmuFnv1aHashW(m_instance_id));
    }
    EmuHostNotice(kind, subject, m_lastError);
}

ASIOBool EmuAsioDriver::init(void* /*sysHandle*/) {
    // A BOX IN AN AGGREGATE IS NOT ITS OWN DEVICE (owner, 2026-10-18).
    // The aggregate holds both its interfaces through the hub, and a host
    // on the member's own entry would fight it for them - so a host is
    // refused here, at open, whether or not the aggregate is in use: one
    // rule, said the moment the entry is chosen. Only a HOST (m_host_opened,
    // set by the class factory - the only opener since suite split 5b; the
    // latency calibration opens the entry through COM like any host, so it
    // is refused too, and Identify opens a box through the engine).
    m_member_refused = false;
    if (m_host_opened && m_instance_id[0]) {
        wchar_t hk[32], agg[80];
        _snwprintf_s(hk, _countof(hk), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                     EmuFnv1aHashW(m_instance_id));
        if (EmuAggregateOwnerOf(hk, agg, _countof(agg))) {
            wchar_t entry[128];
            EmuAggregateAsioNameW(agg, entry, _countof(entry));
            // ASIO hands getErrorMessage 124 bytes: the entry to open
            // instead comes early, so a long name cuts the tail, not it.
            snprintf(m_lastError, sizeof(m_lastError),
                     "It is a member of an aggregate: use \"%ls\" instead.",
                     entry);
            m_member_refused = true;
            m_initialized    = false;
            // Most hosts show that message nowhere (an ASIO host: "Could not
            // initialize the driver"): the panel says it in a balloon.
            NoticeHost(EMU_HOST_NOTICE_REFUSED);
            EMU_DBG_PRINTF("[emusbk_asio] init: '%ls' is in aggregate '%ls' - refused\n",
                           m_instance_id, agg);
            return ASIOFalse;
        }
    }
    // A BOX WHOSE FIRMWARE IS BEING UPDATED (the panel's "Update firmware...")
    // is nobody's until it is back: a stream opened now would send its alt
    // setting and rate to a box in its bootloader. A host is refused, and
    // told why in a balloon, exactly as a member is above.
    if (m_host_opened && m_instance_id[0] && EmuBoxFwBusyHash(EmuFnv1aHashW(m_instance_id))) {
        snprintf(m_lastError, sizeof(m_lastError),
                 "Its firmware is being updated - open it again when the update is done.");
        m_member_refused = true;
        m_initialized    = false;
        NoticeHost(EMU_HOST_NOTICE_REFUSED);
        return ASIOFalse;
    }
    // RULE A (CLAUDE2.md): a HOST has this box's own entry open from now
    // until this instance goes - the hub yields the box for that long. The
    // signal is the event's existence; a second instance (a DAW's settings
    // panel beside its engine) opens the same one. Then wake the hub, so
    // it lets go now rather than on its next tick.
    if (m_host_opened && m_instance_id[0] && !m_held_event) {
        char evt[80];
        EmuBoxHeldEventNameA(EmuFnv1aHashW(m_instance_id), evt, sizeof(evt));
        m_held_event = CreateEventA(NULL, TRUE, FALSE, evt);
        if (m_held_event) WakeHubService();
    }
    m_initialized   = true;
    // m_sampleRate already set by constructor (default 48000, may have been
    // overridden by LoadSampleRate from registry). Don't reset it here, or
    // we'd clobber the user's persisted preference every time the host
    // attaches to the driver.
    m_lastError[0]  = '\0';
    EMU_DBG_PRINTF(
        "[emusbk_asio] init: this=%p instance='%ls' rate=%ld in=%d out=%d "
        "supports_4ch=%d -> ASIOTrue\n",
        (void*)this, m_instance_id, (long)m_sampleRate,
        (int)m_in_channels, (int)m_out_channels,
        m_supports_4ch_out ? 1 : 0);
    return ASIOTrue;
}

// The model and number of the box with identity `inst`
// (engine/emusbk_devname.h): from the boxes connected now when it is one
// of them, else from its slot - a bound box that is switched off keeps
// its name. 0 when neither knows it.
static int DeviceModelNumber(const wchar_t* inst, const EmusbkDeviceInfo* devs,
                             int n_devs, unsigned* pid, int* number) {
    if (!inst || !inst[0]) return 0;
    for (int i = 0; devs && i < n_devs; i++) {
        if (_wcsicmp(devs[i].instance_id, inst) == 0) {
            *pid    = devs[i].pid;
            *number = EmuDeviceNumber(devs, n_devs, i);
            return 1;
        }
    }
    return EmuSlotNumberFor(inst, pid, number);
}

void EmuAsioDriver::getDriverName(char* name) {
    // Report the device this instance is bound to, by the name its ASIO
    // entry carries: "ASIO 0404 (2) (emusbk)". The buffer is the
    // ASIO-specified 32 bytes, and the longest such name is 25. A
    // hardcoded model here once made every 0404 and Tracker Pre announce
    // itself to the host as a 0204.
    if (name) {
        // Match OUR instance id - EngineDetectDeviceFamily reports
        // whichever device enumerates first, which is the wrong answer on
        // a multi-device system.
        EmusbkDeviceInfo devs[8];
        int n_devs = (int)(sizeof(devs) / sizeof(devs[0]));
        if (EngineEnumerateDevices(devs, &n_devs) != 0) n_devs = 0;
        unsigned pid = 0;
        int number = 0;
        wchar_t w[EMUSBK_DEV_NAME_CCH] = L"";
        if (DeviceModelNumber(m_instance_id, devs, n_devs, &pid, &number)) {
            EmuDeviceAsioNameW(pid, number, w, _countof(w));
        } else if (m_instance_id[0] && m_pid) {
            // Bound, absent, slot from before numbers: its OWN model.
            _snwprintf_s(w, _countof(w), _TRUNCATE, L"%s (emusbk)", FamilyNameForPid(m_pid));
        }
        if (w[0]) WideCharToMultiByte(CP_ACP, 0, w, -1, name, 32, NULL, NULL);
        else      strcpy_s(name, 32, "E-mu USB (emusbk)");
        name[31] = '\0';
    }
    EMU_DBG_PRINTF("[emusbk_asio] getDriverName: this=%p\n", (void*)this);
}

long EmuAsioDriver::getDriverVersion() {
    return 1;
}

void EmuAsioDriver::getErrorMessage(char* string) {
    // m_lastError is 256 bytes; ASIO's buffer is 124. strcpy_s does not
    // truncate on overflow — it calls the CRT invalid-parameter handler and
    // terminates the host. Today's messages all fit, but the sizes disagree,
    // so make the truncation explicit (matches VirtualEndpointDriver).
    if (string) snprintf(string, 124, "%s", m_lastError);
}

ASIOError EmuAsioDriver::start() {
    EMU_DBG("[emusbk_asio] start() called\n");
    if (m_member_refused) return ASE_NotPresent;   // init() said why
    if (m_threads_stuck) {
        // A previous stop() left engine workers running (see
        // m_threads_stuck); they still own the device and the buffers.
        strcpy_s(m_lastError, 256, "previous session's workers never exited");
        return ASE_NotPresent;
    }
    if (!m_initialized) {
        EMU_DBG("[emusbk_asio] start: not initialized -> ASE_NotPresent\n");
        return ASE_NotPresent;
    }
    if (m_streaming) {
        EMU_DBG("[emusbk_asio] start: already streaming -> ASE_OK\n");
        return ASE_OK;
    }
    // An update that began after init() (see init): refused the same way.
    if (m_host_opened && m_instance_id[0] && EmuBoxFwBusyHash(EmuFnv1aHashW(m_instance_id))) {
        snprintf(m_lastError, sizeof(m_lastError),
                 "Its firmware is being updated - start again when the update is done.");
        NoticeHost(EMU_HOST_NOTICE_REFUSED);
        return ASE_NotPresent;
    }
    if (!m_buffers_created) {
        EMU_DBG("[emusbk_asio] start: no buffers -> ASE_NotPresent\n");
        strcpy_s(m_lastError, 256, "start() called before createBuffers()");
        return ASE_NotPresent;
    }
    // Bound to a box that is not connected (the constructor no longer lends
    // it another one). Say so plainly: the open below would fail with an
    // error number that names nothing.
    if (!m_device_path[0]) {
        char nm[32] = "";
        getDriverName(nm);
        snprintf(m_lastError, 256, "%s is not connected.", nm[0] ? nm : "This device");
        EMU_DBG("[emusbk_asio] start: device not present -> ASE_NotPresent\n");
        NoticeHost(EMU_HOST_NOTICE_REFUSED);
        return ASE_NotPresent;
    }

    InterlockedExchange64(&m_sample_position, 0);
    InterlockedExchange(&m_buffer_idx, 0);
    m_buffer_pos        = 0;

    // Dropout baselines start at 0 for each fresh engine session — engines
    // are recreated below, so their internal error counters also start at
    // 0. AggregateDropouts's delta math relies on this.
    m_dropout_baseline_out = 0;
    m_dropout_baseline_in  = 0;

    // The capture alt's frame width for THIS start - driven by
    // m_in_channels, not by how many inputs the host opened. Decided
    // here, ahead of the FIFO reset, because the FIFO must carry that
    // many rings: createBuffers sized it from the PREVIOUS start's width
    // when the host kept its instance across a 2-to-4-channel switch,
    // and the push then dropped channels 3-4 on the floor (audit A18).
    m_in_frame_ch = (m_in_channels == 4) ? 4 : 2;
    if (m_num_inputs > 0 && m_fifo_capacity > 0 &&
        m_fifo_channels < m_in_frame_ch) {
        FifoAlloc(m_in_frame_ch, m_fifo_capacity);
    }

    // Reset FIFO ring + preroll silence so first FireBufferSwitch has data
    // to drain. Establishes the ~1 ASIO buffer of input delay we advertise.
    FifoReset();

    // Do not call the host back from inside start(). Audition 2020 probes a
    // new driver by calling start() and treating callbacks delivered before
    // start() returns as "not running"; it immediately calls stop() and
    // reports "device did not start". The worker's first completed buffer
    // supplies the prefill asynchronously after start() has returned. Both
    // output halves start zeroed, so the first engine packets are safe
    // silence until the host's first callback fills them.
    InterlockedExchange(&m_buffer_idx, 0);

    m_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!m_stop_event) return ASE_NotPresent;

    // Reset the capture-fallback flag BEFORE opening the engines, because
    // the branch that sets it is below this point. Clearing it after the
    // opens would erase the very state it is meant to publish.
    InterlockedExchange(&m_shared->capture_fallback, 0);

    // Open both engines synchronously on the host thread, in order, BEFORE
    // spawning workers. This serialises the SetAlt / SetRateID handshakes
    // (avoids two threads racing to configure the device's iso pipes).
    // Workers then just call EngineRun on the already-opened engine.
    EmusbkEngineCfg cfg_out = {};
    int rate_id_out = -1;
    // Drive the playback alt from the ADVERTISED channel mode, not from how
    // many channels the host opened — same rule the capture side below
    // already follows. A host opening a stereo subset of a 4-channel device
    // must not silently downgrade the device to the 2-channel alt.
    PickAltForRate(m_sampleRate, m_out_channels, /*recording=*/0,
                   &cfg_out.iface, &cfg_out.alt, &rate_id_out);
    // Must match PickAltForRate's eff_channels exactly — see m_out_frame_ch.
    m_out_frame_ch = (m_out_channels == 4) ? 4 : 2;
    cfg_out.rate_id        = rate_id_out;
    cfg_out.expect_channels = m_out_frame_ch;   // engine rejects a mismatch
    cfg_out.pkt_offset_adj = -1;   // engine auto-default (no skip on OUT)
    cfg_out.urbs_in_flight = m_urbs_in_flight;
    m_eng_out = EngineOpenByPath(&cfg_out, m_device_path,
                                  &EmuAsioDriver::EngineOutCallback, this);
    // RULE A (CLAUDE2.md): the box's kernel claim is held while this host
    // holds the box's held signal and the running hub yields. Every hub
    // route lets go of a held box - the hub's own engines (hub_claim set)
    // within a supervisor pass, a virtual's direct route (its own claim,
    // hub_claim clear) within its 500 ms route poll - so wait for it,
    // bounded, instead of failing. Not on hub_claim: that would refuse a
    // host at once against a Vasio route about to let go. The price: a box
    // another HOST holds on its own entry, which never lets go, is refused
    // after the wait rather than at once. One deadline for both interfaces
    // (the capture open below shares it): at most kHubYieldWaitMs.
    static const DWORD kHubYieldWaitMs = 1500, kHubYieldStepMs = 50;
    const ULONGLONG yield_deadline = GetTickCount64() + kHubYieldWaitMs;
    if (!m_eng_out && EngineLastOpenError() == ERROR_SHARING_VIOLATION &&
        HubWillYield()) {
        WakeHubService();
        while (!m_eng_out && GetTickCount64() < yield_deadline) {
            Sleep(kHubYieldStepMs);
            m_eng_out = EngineOpenByPath(&cfg_out, m_device_path,
                                          &EmuAsioDriver::EngineOutCallback, this);
            if (!m_eng_out && EngineLastOpenError() != ERROR_SHARING_VIOLATION) break;
        }
        EMU_DBG_PRINTF("[emusbk_asio] start: waited for the hub (playback) -> %s\n",
                       m_eng_out ? "released" : "still held");
    }
    if (!m_eng_out) {
        // Say WHY. ERROR_SHARING_VIOLATION is the kernel's per-interface
        // claim: someone else owns this device's playback pipe. Reporting a
        // generic failure here is what made "the mixer is holding the 0404"
        // look like a driver fault.
        int oe = EngineLastOpenError();
        const LONG hub_owns = m_shared
            ? InterlockedCompareExchange(&m_shared->hub_claim, 0, 0) : 0;
        if (oe == ERROR_SHARING_VIOLATION && hub_owns) {
            // Name the actual owner rather than offering both and letting
            // the user guess — hub_claim is the hub saying so itself.
            //
            // Under rule A (CLAUDE2.md) the hub lets go of a box a host
            // opens, and the wait above gave it time to; reaching this
            // means it did not (or it is a hub older than rule A). So the
            // advice is to retry / restart the service - unticking the
            // route is no longer the cure, and no longer needed.
            strcpy_s(m_lastError, 256,
                     "The emusbk routing hub did not let go of this device in "
                     "time. Try again; if it keeps happening, restart the "
                     "audio service (control panel, Status tab).");
        } else if (oe == ERROR_SHARING_VIOLATION) {
            strcpy_s(m_lastError, 256, "Device busy: another application owns this device's playback.");
        } else {
            snprintf(m_lastError, 256,
                     "Could not open this device for playback (iface 1, error %d).", oe);
        }
        CloseHandle(m_stop_event); m_stop_event = nullptr;
        NoticeHost(EMU_HOST_NOTICE_REFUSED);   // whichever of the three
        return ASE_NotPresent;
    }

    if (m_num_inputs > 0) {
        EmusbkEngineCfg cfg_in = {};
        int rate_id_in = -1;
        PickAltForRate(m_sampleRate, m_in_channels, /*recording=*/1,
                       &cfg_in.iface, &cfg_in.alt, &rate_id_in);
        // m_in_frame_ch was decided above, before the FIFO reset - the
        // capture alt's frame width, driven by m_in_channels and not by
        // how many the host asked for (see m_out_frame_ch).
        cfg_in.rate_id        = rate_id_in;
        cfg_in.expect_channels = m_in_frame_ch;   // engine rejects a mismatch
        cfg_in.pkt_offset_adj = -1;   // engine auto-default (skip 4 on HS-3 IN)
        cfg_in.urbs_in_flight = m_urbs_in_flight;
        m_eng_in = EngineOpenByPath(&cfg_in, m_device_path,
                                     &EmuAsioDriver::EngineInCallback, this);
        // Rule A, the capture half: the hub may let go of iface 2 a moment
        // after iface 1. Same test, same deadline.
        if (!m_eng_in && EngineLastOpenError() == ERROR_SHARING_VIOLATION &&
            HubWillYield()) {
            WakeHubService();
            while (!m_eng_in && GetTickCount64() < yield_deadline) {
                Sleep(kHubYieldStepMs);
                m_eng_in = EngineOpenByPath(&cfg_in, m_device_path,
                                             &EmuAsioDriver::EngineInCallback, this);
                if (!m_eng_in && EngineLastOpenError() != ERROR_SHARING_VIOLATION) break;
            }
            EMU_DBG_PRINTF("[emusbk_asio] start: waited for the hub (capture) -> %s\n",
                           m_eng_in ? "released" : "still held");
        }
        if (!m_eng_in) {
            const int oe2 = EngineLastOpenError();
            const LONG hub_owns = m_shared
                ? InterlockedCompareExchange(&m_shared->hub_claim, 0, 0) : 0;
            if (oe2 == ERROR_SHARING_VIOLATION && hub_owns) {
                // THE HUB STILL HOLDS THE CAPTURE SIDE — fail, do not
                // half-open.
                //
                // Under rule A (CLAUDE2.md) the hub lets go of a box a
                // host opens, and the wait above gave it time to; reaching
                // this means it did not, or it is a hub older than rule A.
                // Falling back to playback-only here would be the worst of
                // both worlds — the DAW opens, the meters move, and the
                // record-armed track captures silence. So the host is
                // refused and told to retry, the same words as playback.
                EngineClose(m_eng_out); m_eng_out = nullptr;
                CloseHandle(m_stop_event); m_stop_event = nullptr;
                strcpy_s(m_lastError, 256,
                         "The emusbk routing hub did not let go of this device "
                         "in time. Try again; if it keeps happening, restart "
                         "the audio service (control panel, Status tab).");
                EMU_DBG("[emusbk_asio] device owned by the hub - refusing\n");
                NoticeHost(EMU_HOST_NOTICE_REFUSED);
                return ASE_NotPresent;
            }
            if (oe2 == ERROR_SHARING_VIOLATION) {
                // PLAYBACK-ONLY FALLBACK.
                //
                // Reached only when the owner is ANOTHER HOST — the hub
                // case is handled above and refused outright.
                //
                // The claim is per INTERFACE: capture (iface 2) being
                // owned by another app says nothing about playback
                // (iface 1), which opened fine a moment ago. Throwing
                // that working engine away and failing the whole start()
                // meant a second application blocked every DAW from
                // PLAYING through the device — the one thing that was
                // still available.
                //
                // So keep playback and run with silent inputs. The host
                // keeps the input channels it already asked for in
                // createBuffers (getChannels ran long before this point,
                // so the count cannot be revised now); FireBufferSwitch
                // zeroes them, or stale audio would loop forever.
                // "Another program": the hub's capture is the branch above.
                strcpy_s(m_lastError, 256,
                         "Capture busy: another program owns this device's "
                         "record interface. Playing back only; inputs are "
                         "silent.");
                // Publish it. Without this the condition is INVISIBLE: we
                // return success from start(), so no host ever calls
                // getErrorMessage() and the text above is never read. The
                // panel polls this block every 250 ms and says so instead.
                InterlockedExchange(&m_shared->capture_fallback, 1);
                EMU_DBG("[emusbk_asio] capture busy - playback-only fallback\n");
                NoticeHost(EMU_HOST_NOTICE_LIMITED);   // and a balloon says it
            } else {
                EngineClose(m_eng_out); m_eng_out = nullptr;
                CloseHandle(m_stop_event); m_stop_event = nullptr;
                snprintf(m_lastError, 256,
                         "Could not open this device for recording (iface 2, error %d).", oe2);
                NoticeHost(EMU_HOST_NOTICE_REFUSED);
                return ASE_NotPresent;
            }
        }
    }

    DWORD tid_out = 0, tid_in = 0;
    m_worker_thread_out = CreateThread(NULL, 0, &EmuAsioDriver::WorkerThreadProcOut, this, 0, &tid_out);
    if (!m_worker_thread_out) {
        if (m_eng_in)  { EngineClose(m_eng_in);  m_eng_in  = nullptr; }
        if (m_eng_out) { EngineClose(m_eng_out); m_eng_out = nullptr; }
        CloseHandle(m_stop_event); m_stop_event = nullptr;
        return ASE_NotPresent;
    }
    if (m_eng_in) {
        m_worker_thread_in = CreateThread(NULL, 0, &EmuAsioDriver::WorkerThreadProcIn, this, 0, &tid_in);
        if (!m_worker_thread_in) {
            // The OUT worker is already running at this point, so unwinding
            // has the same hazard as stop(): its callback polls m_stop_event
            // and dereferences `this` every URB.
            SetEvent(m_stop_event);
            if (WaitForSingleObject(m_worker_thread_out, 5000) != WAIT_OBJECT_0) {
                InterlockedExchange(&m_threads_stuck, 1);
                m_worker_thread_out = nullptr;   // leaked; see m_threads_stuck
                m_eng_out = nullptr;
                m_eng_in  = nullptr;             // never started a worker for it,
                                                 // but the OUT worker's engine is
                                                 // the one still in use — leak both
                                                 // rather than free either.
                strcpy_s(m_lastError, 256, "IN worker spawn failed; OUT worker stuck");
                return ASE_NotPresent;
            }
            CloseHandle(m_worker_thread_out); m_worker_thread_out = nullptr;
            if (m_eng_in)  { EngineClose(m_eng_in);  m_eng_in  = nullptr; }
            if (m_eng_out) { EngineClose(m_eng_out); m_eng_out = nullptr; }
            CloseHandle(m_stop_event); m_stop_event = nullptr;
            return ASE_NotPresent;
        }
    }

    // A separate, time-critical prefill thread is gated by start() and
    // delivers the first callback just after ASIOStart has returned. This
    // is deliberately not one of the URB workers: their first completed
    // buffer is too late for Audition 2020's short start probe.
    m_prefill_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (m_prefill_event) {
        m_prefill_thread = CreateThread(NULL, 0, &EmuAsioDriver::PrefillThreadProc,
                                        this, CREATE_SUSPENDED, NULL);
        if (m_prefill_thread) {
            SetThreadPriority(m_prefill_thread, THREAD_PRIORITY_TIME_CRITICAL);
            ResumeThread(m_prefill_thread);
        } else {
            CloseHandle(m_prefill_event);
            m_prefill_event = nullptr;
        }
    }
    m_streaming = true;
    // Through the block's one claim protocol (audit H7), not by writing
    // the flags here: streaming, buffer_frames, sample_rate and our pid
    // as the owner, and device_lost cleared - a successful EngineOpen
    // means we recovered. The hub may hold this device's capture while
    // we play (an output-only host never opens it); the protocol is what
    // keeps our stop() from clearing the flags of its stream.
    HubDevHostClaim(m_shared, (int)m_sampleRate, (int)m_buffer_size);
    // NOTE: capture_fallback is NOT cleared here. The capture-busy branch
    // that sets it runs EARLIER in this same function, so clearing at this
    // point wiped it on every run and the panel never saw the state. It is
    // reset before the engines are opened instead.

    // Do not send kAsioLatenciesChanged from inside ASIOStart. Audition
    // treats control callbacks made before ASIOStart returns as a failed
    // start and immediately calls stop(). Latencies are already fresh in
    // the getLatencies() query it performs before every start.
    if (m_prefill_thread) SetEvent(m_prefill_event);

    EMU_DBG_PRINTF(
        "[emusbk_asio] start: SUCCESS this=%p m_shared=%p &streaming=%p value=%ld\n",
        (void*)this, (void*)m_shared, (void*)&m_shared->streaming,
        (long)m_shared->streaming);
    return ASE_OK;
}

ASIOError EmuAsioDriver::stop() {
    EMU_DBG("[emusbk_asio] stop() called\n");
    if (!m_streaming) {
        EMU_DBG("[emusbk_asio] stop: not streaming -> ASE_OK\n");
        return ASE_OK;
    }
    // Only what is still ours (audit H7): the pid if we own it, streaming
    // too unless the hub still holds the device.
    HubDevHostStop(m_shared);
    InterlockedExchange(&m_shared->capture_fallback, 0);
    EMU_DBG("[emusbk_asio] stop: cleared g_active_streaming\n");

    if (m_stop_event) SetEvent(m_stop_event);
    if (m_prefill_event) SetEvent(m_prefill_event);

    // Join both workers. With the engine bug fixed, both should exit
    // promptly (~1 URB after stop_event sets). 5-second timeout is a
    // safety net.
    HANDLE workers[3] = { m_worker_thread_out, m_worker_thread_in, m_prefill_thread };
    int n_workers = 0;
    if (m_worker_thread_out) workers[n_workers++] = m_worker_thread_out;
    if (m_worker_thread_in)  workers[n_workers++] = m_worker_thread_in;
    if (m_prefill_thread)    workers[n_workers++] = m_prefill_thread;
    bool workers_joined = true;
    if (n_workers > 0) {
        DWORD wr = WaitForMultipleObjects((DWORD)n_workers, workers, TRUE, 5000);
        // Do NOT TerminateThread here. These threads sit inside EngineRun
        // with overlapped I/O in flight; killing one leaves the CRT heap /
        // stdio locks held (the next malloc in the DAW deadlocks) and
        // leaves the kernel writing into URB buffers we are about to free.
        // A 5 s timeout means something is wedged below us, and terminating
        // cannot make that safe. Leak instead and keep the host alive.
        workers_joined = (wr != WAIT_TIMEOUT && wr != WAIT_FAILED);
    }
    if (workers_joined) {
        if (m_worker_thread_out) { CloseHandle(m_worker_thread_out); m_worker_thread_out = nullptr; }
        if (m_worker_thread_in)  { CloseHandle(m_worker_thread_in);  m_worker_thread_in  = nullptr; }
        if (m_prefill_thread)    { CloseHandle(m_prefill_thread);    m_prefill_thread    = nullptr; }
        if (m_prefill_event)     { CloseHandle(m_prefill_event);     m_prefill_event     = nullptr; }
    } else {
        EMU_DBG("[emusbk_asio] stop: workers did not exit; leaking session\n");
        InterlockedExchange(&m_threads_stuck, 1);
        m_worker_thread_out = nullptr;   // handles deliberately leaked
        m_worker_thread_in  = nullptr;
        m_prefill_thread = nullptr;
        m_prefill_event = nullptr;
        m_eng_out = nullptr;             // EngineClose would free live buffers
        m_eng_in  = nullptr;
        // m_stop_event stays OPEN and non-null: both engine callbacks poll
        // it every URB, and a closed handle can be recycled onto another
        // object under a live waiter. AggregateDropouts is skipped too —
        // it is documented single-threaded "post-join", which no longer
        // holds. The object itself is leaked by Release().
        m_streaming = false;
        return ASE_OK;
    }

    // Final dropout flush — workers are joined, engines still alive.
    // Captures any URB errors that landed between the last
    // FireBufferSwitch and worker exit. Single-threaded by construction
    // (workers gone).
    AggregateDropouts();

    // Now that workers have exited, close the engines we opened in start().
    if (m_eng_in)  { EngineClose(m_eng_in);  m_eng_in  = nullptr; }
    if (m_eng_out) { EngineClose(m_eng_out); m_eng_out = nullptr; }

    if (m_stop_event) {
        CloseHandle(m_stop_event);
        m_stop_event = nullptr;
    }
    m_streaming = false;
    return ASE_OK;
}

ASIOError EmuAsioDriver::getChannels(long* numInputChannels, long* numOutputChannels) {
    if (!numInputChannels || !numOutputChannels) return ASE_InvalidParameter;
    *numInputChannels  = m_in_channels;
    *numOutputChannels = m_out_channels;
    EMU_DBG_PRINTF(
        "[emusbk_asio] getChannels: this=%p in=%ld out=%ld\n",
        (void*)this, *numInputChannels, *numOutputChannels);
    return ASE_OK;
}

ASIOError EmuAsioDriver::getLatencies(long* inputLatency, long* outputLatency) {
    if (!inputLatency || !outputLatency) return ASE_InvalidParameter;
    // THE RULE IS THE CONTRACT'S (EmuHwLatencyFrames, measured by loopback):
    // output = buffer + the playback pipeline; input = buffer + the capture
    // FIFO's preroll + the box's residual. The capture pipeline is NOT in
    // it - queued IN URBs are empty and delay nothing; counting it made the
    // round trip 5-15 ms too long and recordings land early.
    //
    // The playback pipeline from the running engine when there is one, so
    // the figure is what is actually running; before start(), the
    // configured depth - which is what the settings page shows.
    // Before createBuffers, the size getBufferSize OFFERS as preferred - the
    // stored value snapped to whole URBs at this rate - not the raw store
    // (352 saved at 44.1k reported 352 at 48k while 384 was offered).
    long buf = m_buffer_size > 0
             ? m_buffer_size
             : EmuBufferPrefFrames((int)m_sampleRate, m_preferred_buffer_frames,
                                   kMaxBufferFrames);
    long pipeline_out = 0;
    if (m_eng_out) {
        EmusbkEngineInfo info;
        EngineGetInfo(m_eng_out, &info);
        pipeline_out = (long)info.pipeline_frames;
    }
    if (pipeline_out == 0) {
        pipeline_out = (long)m_urbs_in_flight * (long)(m_sampleRate / 1000.0);
    }
    // The 1 ms alts cost the box 2 ms more (the contract's residual). The
    // stored poll mode is what PickAltForRate opens both directions with.
    const int alts_1ms = EmuStreamsOn1msAlts(m_usb_poll_mode_us == kPollUs1,
                                             (int)m_sampleRate, (int)m_out_channels);
    EmuHwLatencyFrames(m_pid, (int)m_sampleRate, alts_1ms,
                       LoadLatencyCal((int)m_sampleRate, alts_1ms),
                       buf, pipeline_out, inputLatency, outputLatency);
    EMU_DBG_PRINTF(
        "[emusbk_asio] getLatencies: this=%p rate=%ld buf=%ld "
        "pipeline_out=%ld urbs_cfg=%d "
        "-> output=%ld (%.3fms) input=%ld (%.3fms)\n",
        (void*)this, (long)m_sampleRate, buf,
        pipeline_out,
        (int)m_urbs_in_flight,
        *outputLatency, (double)*outputLatency * 1000.0 / (double)m_sampleRate,
        *inputLatency,  (double)*inputLatency  * 1000.0 / (double)m_sampleRate);
    return ASE_OK;
}

ASIOError EmuAsioDriver::getBufferSize(long* minSize, long* maxSize,
                                       long* preferredSize, long* granularity) {
    if (!minSize || !maxSize || !preferredSize || !granularity) return ASE_InvalidParameter;
    // The smallest size is one URB (1 ms × rate, floor for fractional
    // rates); from there ANY size, in steps of one sample (since 1.0.2.126).
    // It used to be whole URBs only, for an IN side that wrapped mid-URB -
    // gone: capture always runs through the FIFO, which takes any size, and
    // the latency of a size that is not whole URBs is reported
    // (EmuCapturePhaseFrames). A host that wants multiples of its own block
    // (an ASIO host: 64/128/256 by speed) found ours only every 4 ms at the
    // 48 kHz family and every 16 ms at the 44.1 kHz family. Loopback-checked
    // at every rate. The settings page still offers whole-ms sizes, and
    // the preferred size stays one of them.
    const long urb_frames = EmuBufferGranFrames((int)m_sampleRate);

    // Sanitise m_preferred_buffer_frames first — clamp to valid range and
    // snap UP to a multiple of granularity. Persists across DLL loads
    // via the registry so it can carry a stale value from a previous
    // session at a different rate (44 frames at 44.1k -> still 44 here
    // at 96k where granularity is 96, which is invalid). Without this
    // we'd advertise an invalid preferred size. The contract's rule, which
    // the aggregate's entry offers by too.
    // The largest OFFERED is 32 ms, or the page's size when that is larger
    // (EmuBufferOfferMax) - so the preferred size is always inside the
    // offer, as ASIO requires, and a 64 ms page is offered as 64 ms.
    const long pref = EmuBufferPrefFrames((int)m_sampleRate, m_preferred_buffer_frames,
                                          kMaxBufferFrames);
    const long max_offer = EmuBufferOfferMax((int)m_sampleRate, pref);

    if (m_force_buffer_size) {
        // RME-style "user owns the buffer": expose ONLY the panel's
        // chosen value. Host has no choice — its audio prefs dropdown
        // shows one entry; createBuffers must pass exactly this size
        // (rejected with ASE_InvalidMode otherwise).
        *minSize       = pref;
        *maxSize       = pref;
        *preferredSize = pref;
        *granularity   = 1;             // min == max -> only one valid size
    } else {
        // Default mode: any size within [urb_frames, max_offer].
        *minSize       = urb_frames;
        *maxSize       = max_offer;
        *preferredSize = pref;
        *granularity   = 1;
    }

    EMU_DBG_PRINTF(
        "[emusbk_asio] getBufferSize: this=%p mode=%s min=%ld max=%ld "
        "preferred=%ld granularity=%ld (m_pref_in=%ld)\n",
        (void*)this, m_force_buffer_size ? "FORCED" : "free",
        *minSize, *maxSize, *preferredSize, *granularity,
        (long)m_preferred_buffer_frames);
    return ASE_OK;
}

ASIOError EmuAsioDriver::canSampleRate(ASIOSampleRate sampleRate) {
    long r = (long)sampleRate;
    bool valid = (EmuRateId((int)r) >= 0);
    if (!valid) return ASE_NoClock;
    // 4-channel output mode: 176.4 / 192 kHz are unavailable (the device
    // doesn't expose 4-ch alts at those rates — stereo 24-bit at 192k
    // already saturates the HS iso bandwidth budget; 4-ch wouldn't fit).
    // (An aggregate is not this class - AggregateEndpointDriver; its page,
    // which once bound this class to an aggregate, is the control panel's.)
    if (m_out_channels >= 4 && !EmuRateHasFourChannels((int)r)) {
        return ASE_NoClock;
    }
    return ASE_OK;
}

ASIOError EmuAsioDriver::getSampleRate(ASIOSampleRate* sampleRate) {
    if (!sampleRate) return ASE_InvalidParameter;
    *sampleRate = m_sampleRate;
    EMU_DBG_PRINTF(
        "[emusbk_asio] getSampleRate: this=%p returning=%ld\n",
        (void*)this, (long)m_sampleRate);
    return ASE_OK;
}

ASIOError EmuAsioDriver::setSampleRate(ASIOSampleRate sampleRate) {
    // Only reject if the rate is fundamentally unsupported on this
    // device / channel mode combo (canSampleRate handles 4-ch + 192k
    // etc.). Anything else MUST be accepted per ASIO contract — if the
    // engine is already running we ask the host for a reset cycle so
    // the next start() picks up the new rate. "Busy" is never a valid
    // rejection in ASIO; the driver renegotiates instead.
    if (canSampleRate(sampleRate) != ASE_OK) {
        EMU_DBG_PRINTF(
            "[emusbk_asio] setSampleRate: this=%p host_requested=%ld REJECTED "
            "(canSampleRate said no)\n",
            (void*)this, (long)sampleRate);
        return ASE_NoClock;
    }

    // Idempotent — same rate, nothing to do.
    if (m_sampleRate == sampleRate) {
        EMU_DBG_PRINTF(
            "[emusbk_asio] setSampleRate: this=%p host_requested=%ld no-op "
            "(already at requested rate)\n",
            (void*)this, (long)sampleRate);
        return ASE_OK;
    }

    long old_rate = (long)m_sampleRate;
    m_sampleRate = sampleRate;
    InterlockedExchange(&m_shared->sample_rate, (LONG)sampleRate);

    // Preserve the user's intended latency in milliseconds across rate
    // changes. Without this, a saved buffer like "352 frames" (= 8 ms
    // at 44.1k) would end up at "352 frames" at 96k, which is a
    // misaligned 3.7 ms. Convert via ms: target_ms = old_frames *
    // 1000 / old_rate, then new_frames = target_ms * new_rate / 1000,
    // snapped to the new rate's URB granularity. Result: 8 ms at
    // 44.1k (352) -> 8 ms at 96k (768).
    // (The contract's EmuBufferRescaleFrames - one copy, which the aggregate's
    // entry offers by too.)
    if (old_rate > 0 && m_preferred_buffer_frames > 0) {
        m_preferred_buffer_frames = (int)EmuBufferRescaleFrames(
            m_preferred_buffer_frames, (int)old_rate, (int)sampleRate, kMaxBufferFrames);
    }

    // Streaming: engine alts are bound at start() time, so we can't
    // apply the new rate without tearing down and rebuilding. Ask the
    // host to do a stop / disposeBuffers / createBuffers / start cycle
    // via kAsioResetRequest; on the way back through, getSampleRate
    // will return the new value and the engine reopens at it.
    bool requested_reset = false;
    if (m_streaming && m_callbacks.asioMessage) {
        m_callbacks.asioMessage(kAsioResetRequest, 0, NULL, NULL);
        requested_reset = true;
    }

    EMU_DBG_PRINTF(
        "[emusbk_asio] setSampleRate: this=%p host_requested=%ld accepted "
        "(was=%ld streaming=%d reset_requested=%d)\n",
        (void*)this, (long)sampleRate, old_rate,
        m_streaming ? 1 : 0, requested_reset ? 1 : 0);
    (void)old_rate;   // referenced only inside EMU_DBG_PRINTF
    return ASE_OK;
}

ASIOError EmuAsioDriver::getClockSources(ASIOClockSource* clocks, long* numSources) {
    if (!clocks || !numSources || *numSources < 1) return ASE_InvalidParameter;

    // Slot 0 is always "Internal" (device crystal). Slot 1 is "S/PDIF",
    // surfaced on any device with the clock-source register. It used to
    // be 4-ch-only, on the rule that S/PDIF input carries audio only in
    // that mode - true, and beside the point: slaving the CLOCK is
    // exactly what a chain of devices does in 2-channel mode, and the
    // hardware locks there (measured against an external converter).
    //
    // setClockSource is what refuses it when no signal is present.
    long n = 0;
    clocks[n].index             = 0;
    clocks[n].associatedChannel = -1;
    clocks[n].associatedGroup   = -1;
    clocks[n].isCurrentSource   = (m_clock_source == 0) ? ASIOTrue : ASIOFalse;
    strcpy_s(clocks[n].name, 32, "Internal");
    n++;

    if (m_supports_multi_clock && *numSources >= 2) {
        clocks[n].index             = 1;
        clocks[n].associatedChannel = -1;
        clocks[n].associatedGroup   = -1;
        clocks[n].isCurrentSource   = (m_clock_source == 1) ? ASIOTrue : ASIOFalse;
        strcpy_s(clocks[n].name, 32, "External");
        n++;
    }
    *numSources = n;
    return ASE_OK;
}

// Is a digital input signal present right now?
//
// Reads EU 14 sel 0x01 SYNCHRONOUSLY rather than asking the watcher for its
// cached value. The watcher's cache is empty until its first poll, and the
// worst moment to guess is the one this guards: a driver constructed with
// "External" persisted from a previous session, pushing the register before
// the watcher has ever read anything.
//
// sel 0x01 and sel 0x02 both report this rate - verified against an external
// converter at two rates - so either would do; sel 0x01 is what the rest of
// this driver already uses.
bool EmuAsioDriver::SpdifSignalPresent() const {
    if (!m_supports_multi_clock || !m_device_path[0]) return false;
    unsigned char b[4] = {0};
    if (EngineGetExtensionUnit(m_device_path, 14, 0x01, b, 4) != 0) return false;
    const uint32_t hz = (uint32_t)b[0]
                      | ((uint32_t)b[1] << 8)
                      | ((uint32_t)b[2] << 16)
                      | ((uint32_t)b[3] << 24);
    return hz != 0;
}

// The digital input went away while we were slaved to it. Get off it.
//
// Runs on the watcher's worker thread. Cheap and idempotent, so no
// marshalling to another thread. (The settings page, the control panel's
// since suite split 5b, learns of it from the store.)
void EmuAsioDriver::OnSpdifSignalLost(void* user_data) {
    EmuAsioDriver* self = (EmuAsioDriver*)user_data;
    if (!self) return;
    if (self->m_clock_source != 1) return;      // already Internal, nothing to do

    EMU_DBG("[emusbk_asio] S/PDIF signal lost - reverting clock to Internal\n");
    self->m_clock_source = 0;
    self->SaveClockSource(0);
    self->PushClockSource();
    self->RefreshSpdifWatcherWiring();
}

// Push the sync-source register to the device: SET_CUR(EU 13, sel 0x02),
// 1 byte, 0 = Internal / 1 = External.
//
// Captured from the native Creative driver 2026-08-17 by toggling its Sync
// Source dropdown. Our older notes claimed no clock-source register existed
// and that "external clock" was only a side-effect of matching the device
// rate to the incoming S/PDIF rate — that was wrong. The rate-matching
// behaviour is real and still needed for the PLL to lock, but this register
// is what actually selects the source.
// SELECTING EXTERNAL WITH NO INPUT IS A ONE-WAY DOOR, so the refusal lives
// here rather than only in the callers. The device stops its S/PDIF
// transmitter and keeps it stopped through 2-channel playback, 4-channel
// playback, idle, and writing Internal back to this very register - only a
// physical power cycle restores it. Measured twice, once badly enough that
// the device stopped enumerating over USB entirely.
//
// Every path that changes the clock source ends up here - setClockSource
// from a host, the panel combo, and start() re-pushing a value loaded from
// the registry - which is why the last-resort check is at the bottom of the
// funnel instead of at each mouth of it. The callers still check first, so
// they can explain the refusal; this one just makes sure it cannot happen.
void EmuAsioDriver::PushClockSource() {
    // An aggregate member's clock is the hub's sync rule's (m_agg_member).
    if (!m_supports_multi_clock || !m_device_path[0] || m_agg_member) return;
    if (m_clock_source == 1 && !SpdifSignalPresent()) {
        EMU_DBG("[emusbk_asio] REFUSING External clock: no S/PDIF signal "
                "detected - staying Internal\n");
        m_clock_source = 0;
        SaveClockSource(0);
    }
    const int v = (m_clock_source == 1) ? 1 : 0;
    (void)EmuBoxSetClockSource(m_device_path, v);
    EMU_DBG_PRINTF("[emusbk_asio] sync source -> %s\n",
                   v ? "External" : "Internal");
}

ASIOError EmuAsioDriver::setClockSource(long reference) {
    // Internal is always valid. External needs the device to have the
    // register AND a signal on the input to lock to.
    if (reference == 0) {
        if (m_clock_source != 0) {
            m_clock_source = 0;
            SaveClockSource(0);
            PushClockSource();
            RefreshSpdifWatcherWiring();
        }
        return ASE_OK;
    }
    // No 4-ch requirement: a clock chain slaves the clock in 2-channel mode
    // too. A SIGNAL requirement, though - see PushClockSource for what
    // selecting External without one costs.
    if (reference == 1 && m_supports_multi_clock && SpdifSignalPresent()) {
        if (m_clock_source != 1) {
            m_clock_source = 1;
            SaveClockSource(1);
            PushClockSource();
            RefreshSpdifWatcherWiring();
        }
        return ASE_OK;
    }
    return ASE_InvalidParameter;
}

ASIOError EmuAsioDriver::getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) {
    if (!sPos || !tStamp) return ASE_InvalidParameter;
    LONG64 spos = m_sample_position;
    sPos->hi = (unsigned long)((spos >> 32) & 0xFFFFFFFF);
    sPos->lo = (unsigned long)( spos        & 0xFFFFFFFF);
    // Timestamp in nanoseconds since some monotonic epoch — used by hosts
    // for jitter compensation and sync. QPC is the standard Windows source.
    LARGE_INTEGER pc, freq;
    QueryPerformanceCounter(&pc);
    QueryPerformanceFrequency(&freq);
    ULONG64 ns = (ULONG64)((double)pc.QuadPart * 1e9 / (double)freq.QuadPart);
    tStamp->hi = (unsigned long)((ns >> 32) & 0xFFFFFFFFu);
    tStamp->lo = (unsigned long)( ns        & 0xFFFFFFFFu);
    return ASE_OK;
}

// Per-model channel names advertised to ASIO hosts.
//
// These are the jack labels as printed on the hardware, not generic
// indices: a DAW's port picker is where a user decides which physical
// socket they are recording, and "In 3" tells them nothing while
// "Digital in L" does.
//
// Naming is purely by (pid, direction, index) and does NOT consult the
// current channel mode. The name of a socket does not change when the
// device is switched to 2-channel mode — the channel simply stops being
// advertised, and getChannels is what governs that. Making the name
// mode-dependent would only mean a host that asks about a channel it
// cannot open gets a different answer, for no benefit.
//
// An unlisted model falls through to the generic "In N" / "Out N":
// inventing jack labels for a device nobody has verified would be a guess
// dressed as a fact. (The 0202 was one until a unit arrived, 2026-10-31.)
//
// Returns false if there is no specific name, leaving the caller to
// apply the generic one.
static bool ChannelNameForPid(unsigned int pid, bool is_input, long ch,
                              char* out, size_t out_len) {
    if (ch < 0) return false;
    const bool left = (ch % 2 == 0);
    const char* lr  = left ? "L" : "R";
    const long  pair = ch / 2;          // 0 = channels 1-2, 1 = channels 3-4

    const char* base = NULL;
    switch (pid) {
    case 0x3F04:                        // E-mu 0404 USB — 4 in / 4 out
        if (is_input) base = (pair == 0) ? "Hi-Z/Line/Mic in" : "Digital in";
        else          base = (pair == 0) ? "Line out"         : "Digital out";
        if (pair > 1) base = NULL;
        break;
    case 0x3F19:                        // E-mu 0204 USB — 2 in / 4 out
        if (is_input) base = (pair == 0) ? "Line/Mic in" : NULL;
        else          base = (pair == 0) ? "Line out"    : (pair == 1 ? "Aux out" : NULL);
        break;
    case 0x3F0A:                        // E-mu Tracker Pre USB — 2 in / 2 out
        if (pair == 0) base = is_input ? "Hi-Z/Line/Mic in" : "Line out";
        break;
    case 0x3F02:                        // E-mu 0202 USB — 2 in / 2 out
        // The two inputs are not alike: L is the combo jack (XLR mic,
        // 1/4" Hi-Z/line) plus the 1/8" mic, R is a 1/4" Hi-Z/line jack
        // with no mic preamp - "L - Hi-Z / Line / Mic", "R - Hi-Z / Line"
        // on the rear panel. Order verified by loopback (2026-10-31).
        if (pair == 0) {
            if (is_input) base = left ? "Hi-Z/Line/Mic in" : "Hi-Z/Line in";
            else          base = "Line out";
        }
        break;
    default:
        break;
    }
    if (!base) return false;
    snprintf(out, out_len, "%s %s", base, lr);
    return true;
}

ASIOError EmuAsioDriver::getChannelInfo(ASIOChannelInfo* info) {
    if (!info) return ASE_InvalidParameter;
    info->isActive     = m_buffers_created ? ASIOTrue : ASIOFalse;
    info->channelGroup = 0;
    info->type         = ASIOSTInt32LSB;
    if (!ChannelNameForPid(m_pid,
                           info->isInput != ASIOFalse,
                           info->channel, info->name, 32)) {
        snprintf(info->name, 32, "%s %ld",
                 info->isInput ? "In" : "Out", info->channel + 1);
    }
    EMU_DBG_PRINTF(
        "[emusbk_asio] getChannelInfo: this=%p ch=%ld isInput=%d -> name='%s' type=%d\n",
        (void*)this, info->channel, (int)info->isInput, info->name,
        (int)info->type);
    return ASE_OK;
}

ASIOError EmuAsioDriver::createBuffers(ASIOBufferInfo* bufferInfos, long numChannels,
                                       long bufferSize, ASIOCallbacks* callbacks) {
    if (!bufferInfos || !callbacks || numChannels < 1 || bufferSize < 1) {
        return ASE_InvalidParameter;
    }
    // A host that carries on past a refused init(): nothing is created.
    if (m_member_refused) return ASE_NotPresent;
    // A previous session's workers never exited (m_threads_stuck): they
    // still own the device and the old buffers, which disposeBuffers left
    // to them (audit 2 A1). Refused as start() refuses, not as a misuse.
    if (m_threads_stuck) {
        strcpy_s(m_lastError, 256, "previous session's workers never exited");
        return ASE_NotPresent;
    }
    if (m_buffers_created) {
        strcpy_s(m_lastError, 256, "createBuffers called twice without disposeBuffers");
        return ASE_InvalidMode;
    }

    // Validate bufferSize against the current rate's URB granularity. The
    // IN-side callback walks the buffer in 1-URB steps; if the buffer size
    // isn't a whole multiple, the last URB of each cycle wraps mid-write
    // and produces audible clicks at the wrap point.
    //
    // Hosts that respect our getBufferSize granularity (most DAWs) won't
    // hit this. But if a host carries a stale buffer value
    // across a rate change (e.g. a DAW's project file remembers
    // bufferSize=44 from a 44.1k session and asks for it again at 96k
    // where granularity is 96), reject loudly instead of silently
    // running with a misaligned buffer.
    long urb_granularity = (long)m_sampleRate / 1000;
    if (urb_granularity < 1) urb_granularity = 1;
    if (bufferSize < urb_granularity || bufferSize > kMaxBufferFrames) {
        snprintf(m_lastError, 256,
                 "createBuffers: bufferSize=%ld out of range (%ld..%ld) "
                 "at rate %ld",
                 bufferSize, urb_granularity, (long)kMaxBufferFrames,
                 (long)m_sampleRate);
        EMU_DBG_PRINTF(
            "[emusbk_asio] createBuffers: REJECTED this=%p bufferSize=%ld "
            "rate=%ld min=%ld max=%ld -> ASE_InvalidMode\n",
            (void*)this, bufferSize, (long)m_sampleRate, urb_granularity,
            (long)kMaxBufferFrames);
        return ASE_InvalidMode;
    }
    // A size that is NOT a whole number of URBs is accepted, not refused:
    // input always runs through the FIFO, which decouples URB cadence from
    // buffer cadence. We still ADVERTISE urb_granularity in getBufferSize
    // as the preferred size; this branch exists for hosts that offer a
    // fixed power-of-two list and would otherwise be unable to open the
    // device at all, at any sample rate.

    // Force-buffer-size mode: reject anything other than the user's
    // panel-chosen value (sanitised to current rate's granularity).
    // The host's audio-prefs UI might let the user pick a different
    // size; rejecting forces them through our control panel.
    if (m_force_buffer_size) {
        // The very size getBufferSize offered.
        const long pref = EmuBufferPrefFrames((int)m_sampleRate, m_preferred_buffer_frames,
                                              kMaxBufferFrames);
        if (bufferSize != pref) {
            snprintf(m_lastError, 256,
                     "createBuffers: bufferSize=%ld rejected (Force is on; "
                     "use the panel's value %ld)",
                     bufferSize, pref);
            EMU_DBG_PRINTF(
                "[emusbk_asio] createBuffers: REJECTED FORCED this=%p "
                "bufferSize=%ld panel_pref=%ld -> ASE_InvalidMode\n",
                (void*)this, bufferSize, pref);
            // A setting the user made refused the host - theirs to undo.
            NoticeHost(EMU_HOST_NOTICE_REFUSED);
            return ASE_InvalidMode;
        }
    }

    // Save buffer info array (caller's array contents, not a pointer to it)
    m_buffer_infos = (ASIOBufferInfo*)calloc(numChannels, sizeof(ASIOBufferInfo));
    if (!m_buffer_infos) return ASE_NoMemory;
    memcpy(m_buffer_infos, bufferInfos, numChannels * sizeof(ASIOBufferInfo));
    m_num_buffer_infos = numChannels;
    m_buffer_size      = bufferSize;
    m_callbacks        = *callbacks;

    // Query host's preferred callback path. DAWs
    // all return 1 here and require us to fire bufferSwitchTimeInfo (carrying
    // sample position + system timestamp) so they can sample-accurately align
    // recorded audio. If we keep firing only the legacy bufferSwitch, the host
    // sees no expected timing callbacks and reports "ASIO driver is not
    // running" — even for playback in some hosts.
    m_use_time_info = false;
    if (m_callbacks.asioMessage && m_callbacks.bufferSwitchTimeInfo) {
        long supported = m_callbacks.asioMessage(kAsioSelectorSupported,
                                                  kAsioSupportsTimeInfo, NULL, NULL);
        if (supported == 1) {
            long acked = m_callbacks.asioMessage(kAsioSupportsTimeInfo, 0, NULL, NULL);
            if (acked == 1) m_use_time_info = true;
        }
    }

    long n_in = 0, n_out = 0;
    for (long i = 0; i < numChannels; i++) {
        if (bufferInfos[i].isInput) n_in++;
        else                        n_out++;
    }
    // Channel mode is the master setting — we don't let the DAW *exceed*
    // the count we advertised via getChannels. But hosts are allowed to
    // open fewer channels (e.g. playback-only apps open 0 inputs; a host
    // monitoring only one output side opens 1 of 2 outputs). Only refuse
    // if the host asks for MORE channels than we advertised.
    if (n_in > m_in_channels || n_out > m_out_channels) {
        snprintf(m_lastError, 256,
                 "createBuffers: requested %ld in / %ld out exceeds "
                 "advertised %d in / %d out",
                 n_in, n_out, m_in_channels, m_out_channels);
        free(m_buffer_infos); m_buffer_infos = nullptr;
        m_num_buffer_infos = 0;
        m_buffer_size      = 0;
        memset(&m_callbacks, 0, sizeof(m_callbacks));
        return ASE_InvalidMode;
    }
    m_num_inputs  = n_in;
    m_num_outputs = n_out;

    // Build channelNum-indexed lookups so callbacks find the right slot
    // regardless of the host's ordering in the bufferInfos array.
    //
    // Size by the count we ADVERTISED in getChannels, never by the count the
    // host opened. Hosts may open a sparse subset — a DAW with a stereo
    // input bus on S/PDIF L/R opens channelNum 2 and 3 of a 4-channel
    // device, so n_in == 2 while the highest channelNum is 3. Sizing by
    // n_in made the bounds check below drop both channels on the floor and
    // the DAW recorded silence, with the ports still showing as Active.
    m_in_info_cap  = m_in_channels  > 0 ? m_in_channels  : 0;
    m_out_info_cap = m_out_channels > 0 ? m_out_channels : 0;
    m_input_infos  = m_in_info_cap  > 0 ? (ASIOBufferInfo**)calloc((size_t)m_in_info_cap,  sizeof(ASIOBufferInfo*)) : nullptr;
    m_output_infos = m_out_info_cap > 0 ? (ASIOBufferInfo**)calloc((size_t)m_out_info_cap, sizeof(ASIOBufferInfo*)) : nullptr;
    if ((m_in_info_cap > 0 && !m_input_infos) || (m_out_info_cap > 0 && !m_output_infos)) {
        m_in_info_cap = m_out_info_cap = 0;
        free(m_input_infos);  m_input_infos  = nullptr;
        free(m_output_infos); m_output_infos = nullptr;
        free(m_buffer_infos); m_buffer_infos = nullptr;
        return ASE_NoMemory;
    }
    for (long i = 0; i < numChannels; i++) {
        long ch = bufferInfos[i].channelNum;
        if (bufferInfos[i].isInput) {
            if (ch >= 0 && ch < m_in_info_cap)  m_input_infos[ch]  = &m_buffer_infos[i];
        } else {
            if (ch >= 0 && ch < m_out_info_cap) m_output_infos[ch] = &m_buffer_infos[i];
        }
    }

    // Allocate buffer[0] and buffer[1] for each channel.
    // ASIOSTInt32LSB → 4 bytes per frame per channel.
    const size_t per_ch = (size_t)bufferSize * sizeof(int32_t);
    for (long i = 0; i < numChannels; i++) {
        for (int b = 0; b < 2; b++) {
            void* p = calloc(1, per_ch);
            if (!p) {
                // Roll back ALL state set above on failure: per-channel
                // buffers, the channelNum lookups, the cached bufferInfos,
                // and the host's mirrored buffer pointers. Otherwise a
                // retry would calloc on top of non-null pointers and the
                // next disposeBuffers might double-free.
                for (long j = 0; j <= i; j++) {
                    for (int k = 0; k < 2; k++) {
                        if (m_buffer_infos[j].buffers[k] && (j != i || k < b)) {
                            free(m_buffer_infos[j].buffers[k]);
                            m_buffer_infos[j].buffers[k] = nullptr;
                            // Caller's mirror is the same pointer — clear it too.
                            bufferInfos[j].buffers[k]   = nullptr;
                        }
                    }
                }
                free(m_buffer_infos);  m_buffer_infos = nullptr;
                free(m_input_infos);   m_input_infos  = nullptr;
                free(m_output_infos);  m_output_infos = nullptr;
                m_in_info_cap      = 0;
                m_out_info_cap     = 0;
                m_num_buffer_infos = 0;
                m_num_inputs       = 0;
                m_num_outputs      = 0;
                m_buffer_size      = 0;
                memset(&m_callbacks, 0, sizeof(m_callbacks));
                return ASE_NoMemory;
            }
            m_buffer_infos[i].buffers[b]       = p;
            // Mirror back into caller's array — host expects this.
            bufferInfos[i].buffers[b]          = p;
        }
        m_buffer_infos[i].isInput    = bufferInfos[i].isInput;
        m_buffer_infos[i].channelNum = bufferInfos[i].channelNum;
    }

    m_buffers_created = true;
    // "Open", unless another holder has the block (audit H7).
    HubDevHostBuffers(m_shared, (int)m_buffer_size);
    // Did the host actively override our preferred buffer size, or did it
    // just pass our suggestion back? Compare what arrived against what
    // we'd have offered as preferredSize. Mismatch = host actively chose
    // (a DAW with an explicit user setting); match = pass-through.
    // Against the size getBufferSize OFFERED - the stored one snapped to
    // whole URBs - not the stored one (audit 3 B1). Display only: the
    // settings page reads the flag; nothing in the audio path does.
    const long offered = EmuBufferPrefFrames((int)m_sampleRate, m_preferred_buffer_frames,
                                             kMaxBufferFrames);
    bool buf_overrode = (bufferSize != offered);
    InterlockedExchange(&m_shared->host_overrode_buffer, buf_overrode ? 1 : 0);
    EMU_DBG_PRINTF(
        "[emusbk_asio] createBuffers: this=%p host_picked=%ld our_offered=%ld "
        "n_in=%ld n_out=%ld -> host_overrode_buffer=%d\n",
        (void*)this, bufferSize, offered,
        n_in, n_out, buf_overrode ? 1 : 0);

    // Allocate the input FIFO. We allocate per channel; the ring has
    // fixed capacity (8192 frames).
    if (n_in > 0) {
        // Size by the capture frame width, not the opened count — the
        // producer pushes whole hardware frames into channel-indexed rings.
        //
        // Capacity must exceed the PERIOD, because the consumer drains a
        // whole buffer per swap: a ring smaller than the period can never
        // satisfy one drain and the tail is zero-filled, which is silence
        // rather than a glitch. Two periods plus a few URBs of slack covers
        // the drain, the 2-URB preroll, and scheduler jitter.
        const long urb = (long)m_sampleRate / 1000 > 0 ? (long)m_sampleRate / 1000 : 1;
        // From the CURRENT channel mode, not the width the last start()
        // used: the host may have kept this instance across a 2-to-4
        // channel switch. start() re-checks and grows the FIFO if the
        // mode changes again between here and there (audit A18).
        m_in_frame_ch = (m_in_channels == 4) ? 4 : 2;
        FifoAlloc(FifoChannelCount(), 2 * m_buffer_size + 4 * urb);
    }
    // An Apply in the panel reaches this session through the box's settings
    // key from here to disposeBuffers (SettingsWatchStart).
    SettingsWatchStart();
    return ASE_OK;
}

ASIOError EmuAsioDriver::disposeBuffers() {
    if (m_streaming) stop();
    if (!m_buffers_created) return ASE_OK;
    // First, and before the stuck check below: the watch only reads the
    // store and asks the host, and what changed is carried into this
    // instance here, on the host's thread, for its next createBuffers.
    SettingsWatchStop();
    SettingsReloadChanged();
    // A SESSION WHOSE WORKERS NEVER EXITED keeps its buffers (audit 2 A1).
    // stop() leaves them running when its join times out (m_threads_stuck),
    // and their engine callbacks still read and write the ASIO buffers, the
    // channel infos and the FIFO freed below - Release() already declines
    // to delete the object for exactly this reason, and this was the one
    // path that freed them anyway. Leaked with the instance; createBuffers
    // and start() refuse from here on.
    if (m_threads_stuck) {
        strcpy_s(m_lastError, 256, "previous session's workers never exited");
        return ASE_OK;
    }

    if (m_buffer_infos) {
        for (long i = 0; i < m_num_buffer_infos; i++) {
            for (int b = 0; b < 2; b++) {
                if (m_buffer_infos[i].buffers[b]) {
                    free(m_buffer_infos[i].buffers[b]);
                    m_buffer_infos[i].buffers[b] = nullptr;
                }
            }
        }
        free(m_buffer_infos);
        m_buffer_infos = nullptr;
    }
    if (m_input_infos)  { free(m_input_infos);  m_input_infos  = nullptr; }
    if (m_output_infos) { free(m_output_infos); m_output_infos = nullptr; }
    m_in_info_cap      = 0;
    m_out_info_cap     = 0;
    m_num_buffer_infos = 0;
    m_num_outputs      = 0;
    m_num_inputs       = 0;
    m_buffer_size      = 0;
    m_buffers_created  = false;
    // Cleared unless another holder has the block now - the hub that a
    // refused start() lost to, say (audit H7).
    HubDevHostBuffers(m_shared, 0);
    // sample_rate is deliberately NOT cleared here. It is a property of the
    // device/session, not of the buffers — and clearing it broke the one
    // mechanism that exists to survive a host's reset cycle.
    //
    // A DAW answers kAsioResetRequest by stop() -> disposeBuffers() ->
    // DESTROY the IASIO -> construct a new one. The constructor adopts
    // m_shared->sample_rate precisely so the rate the host just asked for
    // survives that. Zeroing it here meant the new instance read 0, skipped
    // the adoption, and fell back to the registry default — so a host that
    // requested 96 kHz was silently handed back 48 kHz and then reported
    // "the ASIO sample rate has not changed". Captured in full:
    //   setSampleRate host_requested=96000 accepted
    //   getSampleRate returning=96000
    //   stop() / disposeBuffers / ctor
    //   init: rate=48000
    InterlockedExchange(&m_shared->host_overrode_buffer, 0);
    FifoFree();
    memset(&m_callbacks, 0, sizeof(m_callbacks));
    return ASE_OK;
}

// A HOST'S SETTINGS BUTTON (suite split step 5): the page opens in the
// control panel, not in the DAW. The panel is asked - started if it is not
// running - and this returns at once. An Apply there reaches a session of
// this instance through the settings watch (SettingsWatchStart), which asks
// the host to reset.
ASIOError EmuAsioDriver::controlPanel() {
    EMU_DBG_PRINTF("[emusbk_asio] controlPanel: this=%p -> the control panel\n",
                   (void*)this);
    // A member's settings are the aggregate's (the panel greys the same
    // page, DevMemberOfAggregate); a refused host gets none either.
    if (m_member_refused || !m_instance_id[0]) return ASE_NotPresent;
    if (!EmuAskPanelToOpen(EMUSBK_PANEL_OPEN_BOX, m_instance_id)) {
        strcpy_s(m_lastError, 256,
                 "the control panel (emusbk_panel.exe) could not be started");
        return ASE_NotPresent;
    }
    return ASE_OK;
}

// Ask the panel to open a page, or start it with the request (see the
// declaration in emusbk_asio.h and windows/asio/emusbk_panel_request.h).
bool EmuAskPanelToOpen(unsigned long kind, const wchar_t* id) {
    EmusbkPanelOpenRequest rq;
    if (!EmusbkPanelRequestMake(&rq, kind, id, GetCurrentProcessId())) return false;

    // A panel is running: it takes the request (bounded - a hung panel
    // costs this thread, a DAW's UI thread, two seconds at most).
    HWND w = EmusbkPanelFindWindow();
    if (w) return EmusbkPanelRequestSend(w, &rq, 2000) != 0;

    // None: start it from this DLL's folder, where the installer puts both.
    if (!g_dll_hinstance) return false;
    wchar_t dir[MAX_PATH], exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(g_dll_hinstance, dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (!slash) return false;
    *slash = L'\0';
    if (_snwprintf_s(exe, _countof(exe), _TRUNCATE, L"%s\\%s",
                     dir, EMUSBK_PANEL_EXE_W) < 0) return false;
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return false;

    wchar_t cmd[MAX_PATH + 320];
    if (_snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\" --tray %s \"%s\" %s %lu",
                     exe, EmusbkPanelRequestSwitch(kind),
                     rq.id, EMUSBK_PANEL_ARG_ASKED_BY_W, rq.requester_pid) < 0) {
        return false;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    // OUT OF THE DAW'S JOB where it may be: the panel is the user's tray
    // program, and a host that runs in a kill-on-close job would take it
    // down on exit. A job that forbids breaking away refuses the flag, and
    // the panel then starts inside it.
    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE,
                             CREATE_BREAKAWAY_FROM_JOB, NULL, dir, &si, &pi);
    if (!ok) {
        ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi);
    }
    if (!ok) return false;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// =====================================================================
// Registry persistence for the per-device settings
// =====================================================================
//
//   HKCU\<the device's settings subkey>\<one value per setting below>,
//   REG_DWORD unless noted; read falls back to the flat pre-multi-device
//   layout directly under HKCU\Software\emusbk (kRegSubKeyLegacy).
//
// Failures are silently ignored — control panel just falls back to the
// in-memory default.

// The value names and the lookup are the box settings' one copy
// (engine/emusbk_box_settings.h), shared with the hub, the panel's model and
// the settings page.
static const wchar_t* kRegSubKeyLegacy = EMUSBK_REG_ROOT_W;   // pre-multi-device flat layout
static const wchar_t* kRegValueBufFrm  = EMU_BOXSET_BUFFER_FRAMES;
static const wchar_t* kRegValuePollUs  = EMU_BOXSET_POLL_US;
static const wchar_t* kRegValueUrbs    = EMU_BOXSET_URBS;
static const wchar_t* kRegValueRate    = EMU_BOXSET_RATE;
static const wchar_t* kRegValueForceBuf = EMU_BOXSET_FORCE_BUFFER;
static const wchar_t* kRegValueOutCh   = EMU_BOXSET_OUT_CHANNELS;
static const wchar_t* kRegValueClock   = EMU_BOXSET_CLOCK;       // 0=Internal, 1=S/PDIF
static const wchar_t* kRegValueAutoSync= EMU_BOXSET_AUTOSYNC;    // 0/1
static const wchar_t* kRegValueDeviceName = L"DeviceName";
static const wchar_t* kRegValueSoftLimit = EMU_BOXSET_SOFT_LIMIT;  // 0/1, 0404 only
static const wchar_t* kRegValueHpSource  = EMU_BOXSET_HP_SOURCE;   // 0=Main 1/2, 1=Aux 3/4 (0204)
static const wchar_t* kRegValueSpdifFmt  = EMU_BOXSET_SPDIF_FORMAT; // 0=S/PDIF, 1=AES PRO (0404)

static void SaveDwordEx(const wchar_t* subkey, const wchar_t* name, DWORD value) {
    EmuBoxSettingPut(subkey, name, value);
}

// Materialiser: write `default_value` to (subkey, name) IFF the value is
// not already present (or has the wrong type). Used to flesh out a
// device key with the full default schema on first sight, without
// clobbering whatever the user has saved.
static void EnsureDwordEx(const wchar_t* subkey, const wchar_t* name, DWORD default_value) {
    if (!subkey || !subkey[0]) subkey = kRegSubKeyLegacy;
    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey, 0, NULL, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &hKey, NULL)
            != ERROR_SUCCESS) {
        return;
    }
    DWORD type = 0;
    DWORD sz   = sizeof(DWORD);
    DWORD existing = 0;
    LSTATUS ls = RegQueryValueExW(hKey, name, NULL, &type, (LPBYTE)&existing, &sz);
    if (ls != ERROR_SUCCESS || type != REG_DWORD) {
        RegSetValueExW(hKey, name, 0, REG_DWORD,
                       (const BYTE*)&default_value, sizeof(default_value));
    }
    RegCloseKey(hKey);
}

// Always writes the string (overwrites whatever was there). Used for
// DeviceName, which is a derived label tracking the device family —
// not user-editable, so re-stamping it every materialisation pass is
// the desired behaviour.
static void WriteStringEx(const wchar_t* subkey, const wchar_t* name, const wchar_t* value) {
    if (!subkey || !subkey[0]) return;
    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey, 0, NULL, 0,
                        KEY_SET_VALUE, NULL, &hKey, NULL) != ERROR_SUCCESS) {
        return;
    }
    DWORD bytes = (DWORD)((wcslen(value) + 1) * sizeof(wchar_t));
    RegSetValueExW(hKey, name, 0, REG_SZ, (const BYTE*)value, bytes);
    RegCloseKey(hKey);
}

// Family-name string used for the DeviceName REG_SZ. Keep in lockstep
// with EMUSBK_DEVICE_CAPS (engine/emusbk_contract.h) so PIDs and labels
// match. (`EmuFamilyNameForPid` in the contract answers the same
// question for the other platforms; this one exists because the driver
// wants a wide string.)
static const wchar_t* FamilyNameForPid(unsigned int pid) {
    switch (pid) {
        case 0x3F02: return L"0202 USB";
        case 0x3F04: return L"0404 USB";
        case 0x3F0A: return L"Tracker Pre";
        case 0x3F19: return L"0204 USB";
        default:     return L"USB Audio";
    }
}

// The SaveXxx member functions write through SaveDwordEx to this instance's
// per-device subkey; the LoadXxx ones read through the box settings' readers.
#define SaveDword(name, value) \
    SaveDwordEx(this->m_settings_subkey, (name), (value))

// The readers below are the box settings' (engine/emusbk_box_settings.h):
// each keeps the member's current value when nothing valid is stored.
void EmuAsioDriver::LoadPreferredBufferFrames() {
    m_preferred_buffer_frames = EmuBoxSetBufferFrames(m_settings_subkey,
                                                      m_preferred_buffer_frames);
}

void EmuAsioDriver::LoadUsbPollModeUs() {
    m_usb_poll_mode_us = EmuBoxSetPollUs(m_settings_subkey, m_usb_poll_mode_us);
}

void EmuAsioDriver::CalOverridePoll(int poll_us) {
    if (poll_us == kPollUs05 || poll_us == kPollUs1) m_usb_poll_mode_us = poll_us;
}

long EmuAsioDriver::CalResidualInUse() const {
    // The same inputs getLatencies() uses.
    const int rate     = (int)m_sampleRate;
    const int alts_1ms = EmuStreamsOn1msAlts(m_usb_poll_mode_us == kPollUs1,
                                             rate, (int)m_out_channels);
    const long cal = LoadLatencyCal(rate, alts_1ms);
    return (cal != EMU_LATENCY_CAL_NONE) ? cal
                                         : EmuDeviceResidualFrames(m_pid, rate, alts_1ms);
}

// This unit's own latency calibration for (rate, poll form), or
// EMU_LATENCY_CAL_NONE. The device's own key only - never the legacy
// fallback LoadDwordEx reads, since a calibration belongs to one box.
long EmuAsioDriver::LoadLatencyCal(int rate_hz, int alts_1ms) const {
    return EmuBoxLatencyCal(m_settings_subkey, rate_hz, alts_1ms);
}

// (EmuDeviceLatencyInfo - a box's model and calibration by its hw_ key - is
// the shared library's since suite split 5b-1: windows/shared/
// emusbk_aggregate_cfg.cpp.)

void EmuAsioDriver::LoadUrbsInFlight() {
    m_urbs_in_flight = EmuBoxSetUrbs(m_settings_subkey, m_urbs_in_flight);
}

void EmuAsioDriver::LoadSampleRate() {
    // A rate from the table only - a stray value like 50000 would not be
    // accepted by the device and must not survive a registry edit.
    m_sampleRate = (ASIOSampleRate)EmuBoxSetRateHz(m_settings_subkey, (int)m_sampleRate);
}
// The stored SampleRate - the user's rate for Internal - read by the same
// reader as LoadSampleRate WITHOUT touching m_sampleRate, which on External
// may be the source's rate. 0 if nothing valid is stored.
int EmuAsioDriver::StoredSampleRateHz() const {
    return EmuBoxSetRateHz(m_settings_subkey, 0);
}


void EmuAsioDriver::LoadForceBufferSize() {
    m_force_buffer_size = EmuBoxSet01(m_settings_subkey, kRegValueForceBuf,
                                      m_force_buffer_size ? 1 : 0) != 0;
}

void EmuAsioDriver::LoadOutputChannels() {
    // 2 or 4, and 4 only where the model has it - a saved value from another
    // model's config is clamped to 2.
    m_out_channels = EmuBoxSetOutChannels(m_settings_subkey, m_out_channels,
                                          m_supports_4ch_out ? 1 : 0);
}

// ---------------------------------------------------------------------
// THE SETTINGS WATCH (see the members in emusbk_asio.h).
//
// The first six are what PanelOnOK answers with a host reset; the last two
// apply live. Order matters to SettingsReloadChanged (the channel mode
// before the rate, which it limits).
// ---------------------------------------------------------------------
enum {
    kWatchOutCh = 0, kWatchRate, kWatchBufFrm, kWatchPollUs, kWatchUrbs,
    kWatchForceBuf,
    kWatchResetCount,                    // the six above ask for a reset
    kWatchClock = kWatchResetCount, kWatchAutoSync
};

// The raw stored values, from this box's own key; 0xFFFFFFFF for one not
// there. Raw on purpose: this only asks whether a value CHANGED, and the
// loaders validate when one is taken.
void EmuAsioDriver::ReadWatchedSettings(DWORD out[kWatchCount]) const {
    const wchar_t* const names[kWatchCount] = {
        kRegValueOutCh, kRegValueRate, kRegValueBufFrm, kRegValuePollUs,
        kRegValueUrbs, kRegValueForceBuf, kRegValueClock, kRegValueAutoSync,
    };
    static_assert(kWatchAutoSync + 1 == kWatchCount, "names[] and the indices agree");
    for (int i = 0; i < kWatchCount; i++) {
        DWORD v = 0, sz = sizeof(v);
        out[i] = (RegGetValueW(HKEY_CURRENT_USER, m_settings_subkey, names[i],
                               RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS)
               ? v : 0xFFFFFFFFu;
    }
}

// Host thread, the end of a successful createBuffers. Only an instance a
// HOST opened (the class factory) on a bound box: a page's own instance in
// the panel has no session to reset.
//
// AGAINST THE SETTINGS THIS INSTANCE LAST LOADED (m_watch_snap: taken at
// construction, refreshed by each disposeBuffers' reload) - not a fresh
// read here. A host may hold the driver for a long time without buffers,
// and ASIO gives a driver no way to ask it anything until createBuffers
// hands over the callbacks; an Apply made in that time would otherwise
// never reach it. The thread checks once as it starts, so such a change
// asks for the reset at once, and the host comes back with it.
void EmuAsioDriver::SettingsWatchStart() {
    if (m_watch_thread || !m_host_opened) return;
    if (!m_instance_id[0] || !m_settings_subkey[0] || !m_callbacks.asioMessage) return;
    if (!m_watch_armed) {                 // no baseline from construction
        ReadWatchedSettings(m_watch_snap);
        m_watch_armed = true;
    }
    m_watch_cb    = m_callbacks;
    InterlockedExchange(&m_watch_fired, 0);
    m_watch_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!m_watch_stop) return;
    m_watch_thread = CreateThread(NULL, 0, &EmuAsioDriver::SettingsWatchProc,
                                  this, 0, &m_watch_tid);
    if (!m_watch_thread) {
        CloseHandle(m_watch_stop);
        m_watch_stop = NULL;
        m_watch_tid  = 0;
    }
}

// The watch thread.
//
// Until it asks for the reset it may use the driver: disposeBuffers joins
// it before anything is freed. Once it has asked (m_watch_fired), it
// touches NOTHING of the driver's - a host may answer the request inside
// the call, on this thread: stop, disposeBuffers, even release the driver
// and unload this DLL. So the thread holds its own reference on the DLL and
// leaves through FreeLibraryAndExitThread.
DWORD WINAPI EmuAsioDriver::SettingsWatchProc(LPVOID arg) {
    EmuAsioDriver* self = (EmuAsioDriver*)arg;
    HMODULE dll = NULL;
    (void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                             (LPCWSTR)&EmuAsioDriver::SettingsWatchProc, &dll);

    long (*ask)(long, long, void*, double*) = self->m_watch_cb.asioMessage;
    DWORD live[2] = { self->m_watch_snap[kWatchClock], self->m_watch_snap[kWatchAutoSync] };
    bool  fire = false;

    HKEY   key = NULL;
    HANDLE evt = CreateEventW(NULL, FALSE, FALSE, NULL);
    const DWORD notify = REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_NAME;
    if (evt && RegOpenKeyExW(HKEY_CURRENT_USER, self->m_settings_subkey, 0,
                             KEY_NOTIFY, &key) == ERROR_SUCCESS &&
        RegNotifyChangeKeyValue(key, FALSE, notify, evt, TRUE) == ERROR_SUCCESS) {
        // The FIRST pass reads without waiting: a change made while the host
        // held the driver without buffers (see SettingsWatchStart). Armed
        // before it, and re-armed before every later read, so no write
        // between a read and the wait is missed.
        for (bool first = true;; first = false) {
            if (!first) {
                HANDLE waits[2] = { self->m_watch_stop, evt };
                if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
                    break;               // disposeBuffers, or a failed wait
                }
                if (RegNotifyChangeKeyValue(key, FALSE, notify, evt, TRUE) != ERROR_SUCCESS) {
                    break;
                }
            }
            DWORD now[kWatchCount];
            self->ReadWatchedSettings(now);

            // LIVE: the clock source and auto-sync, as the page did inside
            // the DAW (setClockSource, PanelAutoSyncToggled) - this
            // instance's S/PDIF watcher follows the source again. The box
            // itself is sent the clock by the hub service's box thread,
            // from the same store; nothing is pushed from here.
            if (self->m_supports_multi_clock &&
                (now[kWatchClock] != live[0] || now[kWatchAutoSync] != live[1])) {
                if (now[kWatchClock] <= 1) self->m_clock_source = (int)now[kWatchClock];
                if (now[kWatchAutoSync] <= 1) self->m_auto_sync_spdif = now[kWatchAutoSync] != 0;
                self->RefreshSpdifWatcherWiring();
            }
            live[0] = now[kWatchClock];
            live[1] = now[kWatchAutoSync];

            for (int i = 0; i < kWatchResetCount; i++) {
                if (now[i] != self->m_watch_snap[i]) { fire = true; break; }
            }
            if (fire) {
                // From here on, nothing of the driver's.
                InterlockedExchange(&self->m_watch_fired, 1);
                break;
            }
        }
    }
    if (key) RegCloseKey(key);
    if (evt) CloseHandle(evt);
    if (fire && ask) {
        EMU_DBG("[emusbk_asio] settings changed under a session; asking the host to reset\n");
        ask(kAsioResetRequest, 0, NULL, NULL);
    }
    if (dll) FreeLibraryAndExitThread(dll, 0);
    return 0;
}

// Host thread (disposeBuffers). Bounded, and its result matters: a thread
// that has not asked yet may still read the driver, so a timeout there is
// a leak and the instance is never freed (m_threads_stuck, as for the
// stream's workers). One that has asked touches nothing of ours, and the
// host may even be stopping us from inside its call - on that very thread.
void EmuAsioDriver::SettingsWatchStop() {
    if (!m_watch_thread) return;
    if (m_watch_stop) SetEvent(m_watch_stop);
    // Not waited out once it has asked: the host may be answering on that
    // thread while this one - its UI thread, say - waits for the answer.
    bool exited = false;
    if (GetCurrentThreadId() != m_watch_tid) {
        for (int t = 0; t < 50 && !exited; t++) {
            if (InterlockedCompareExchange(&m_watch_fired, 0, 0) != 0) break;
            exited = WaitForSingleObject(m_watch_thread, 100) == WAIT_OBJECT_0;
        }
    }
    const bool fired = InterlockedCompareExchange(&m_watch_fired, 0, 0) != 0;
    if (exited || fired) {
        // It waits on m_watch_stop no more.
        if (m_watch_stop) CloseHandle(m_watch_stop);
    } else {
        InterlockedExchange(&m_threads_stuck, 1);
        EMU_DBG("[emusbk_asio] settings watch did not exit; leaking\n");
    }
    CloseHandle(m_watch_thread);
    m_watch_thread = NULL;
    m_watch_stop   = NULL;
    m_watch_tid    = 0;
}

// Host thread (disposeBuffers, after SettingsWatchStop). The settings the
// session's snapshot no longer matches, taken into this instance for the
// host's next createBuffers - a host that keeps the instance across the
// reset gets them as one that re-creates it does. Only what CHANGED: the
// host's own choices (a setSampleRate, its rescaled buffer) stand.
void EmuAsioDriver::SettingsReloadChanged() {
    if (!m_watch_armed) return;
    DWORD now[kWatchCount];
    ReadWatchedSettings(now);
    if (now[kWatchOutCh] != m_watch_snap[kWatchOutCh]) {
        LoadOutputChannels();
        m_in_channels = (m_supports_4ch_in && m_out_channels >= 4) ? 4 : 2;
    }
    if (now[kWatchBufFrm]   != m_watch_snap[kWatchBufFrm])   LoadPreferredBufferFrames();
    if (now[kWatchPollUs]   != m_watch_snap[kWatchPollUs])   LoadUsbPollModeUs();
    if (now[kWatchUrbs]     != m_watch_snap[kWatchUrbs])     LoadUrbsInFlight();
    if (now[kWatchForceBuf] != m_watch_snap[kWatchForceBuf]) LoadForceBufferSize();
    // The user's rate is the INTERNAL rate (CLAUDE1.md "Who owns the rate"):
    // on External the source owns it, and the stored value is not this
    // session's to take. Into the block too, as setSampleRate does, so a
    // host that re-creates the driver across the reset finds it there.
    if (now[kWatchRate] != m_watch_snap[kWatchRate] && m_clock_source != 1) {
        const int hz = StoredSampleRateHz();
        if (hz > 0 && hz != (int)m_sampleRate &&
            canSampleRate((ASIOSampleRate)hz) == ASE_OK) {
            m_sampleRate = (ASIOSampleRate)hz;
            InterlockedExchange(&m_shared->sample_rate, (LONG)hz);
        }
    }
    // The next session's baseline: what this instance holds from here on.
    // (A stored rate not taken on External is passed over for good, as it
    // was: the store holds the Internal rate, not this session's.)
    memcpy(m_watch_snap, now, sizeof(now));
}

// ---------------------------------------------------------------------
// Analog soft limiter (0404 only)
//
// SET_CUR(EU 15, sel 0x03), 1 byte, 0 = off / 1 = on, channel 0 (master).
// EU 15 is wExtensionCode 0xE304 "device options"; the 0404 is the only
// model in this family that declares it.
//
// Verified on hardware 2026-08-17: with the limiter on, driving a preamp
// to clipping lights the front-panel SL LED on BOTH inputs; with it off,
// SL stays dark at the same input level. See docs/emu-control-surface.md.
//
// Note this is analog hardware on the input stage — it has nothing to do
// with streaming, so there is no "apply at stream start" dance here. It
// is written the moment the user applies it.
// ---------------------------------------------------------------------
void EmuAsioDriver::LoadSoftLimit() {
    // Default off, matching power-on.
    m_soft_limit = EmuBoxSet01(m_settings_subkey, kRegValueSoftLimit, 0) != 0;
}

// ---------------------------------------------------------------------
// Headphone source (0204) — SET_CUR(EU 14, sel 0x04), TWO bytes.
//
// {01,01} = Main Out 1/2, {01,02} = Aux 3/4. Byte 0 is the headphone
// output index; byte 1 selects the source bus. Captured from the native
// Creative driver and verified by ear: with Aux 3/4 selected, a tone on
// ASIO channels 3-4 is audible in the headphones and channels 1-2 go to
// the line outs instead.
//
// The 2-byte length is not optional — reading or writing this selector
// with 1 byte STALLs, which is why our probe recorded it as "not
// supported" and we twice concluded the 0204's channels 3-4 were dead.
// ---------------------------------------------------------------------
void EmuAsioDriver::LoadHeadphoneSource() {
    // 0 = Main Out 1/2 (the device's default).
    m_hp_source = EmuBoxSet01(m_settings_subkey, kRegValueHpSource, 0);
}

void EmuAsioDriver::PushHeadphoneSource() {
    if (!m_supports_hp_source || !m_device_path[0] || m_agg_member) return;
    (void)EmuBoxSetHeadphoneSource(m_device_path, m_hp_source ? 1 : 0);
    EMU_DBG_PRINTF("[emusbk_asio] headphone source -> %s\n",
                   m_hp_source ? "Aux 3/4" : "Main Out 1/2");
}

// ---------------------------------------------------------------------
// S/PDIF output format (0404) — SET_CUR(EU 14, sel 0x05), 1 byte.
//
// Wire values are 0x01 = S/PDIF and 0x03 = AES PRO. AES is THREE, not two:
// the reference driver's `eDigitalFormat {notdefined, spdif, aes}` implies
// 2 and is wrong. Captured from the vendor driver.
// ---------------------------------------------------------------------
void EmuAsioDriver::LoadSpdifFormat() {
    // 0 = S/PDIF.
    m_spdif_format = EmuBoxSet01(m_settings_subkey, kRegValueSpdifFmt, 0);
}

void EmuAsioDriver::PushSpdifFormat() {
    if (!m_supports_spdif_fmt || !m_device_path[0] || m_agg_member) return;
    (void)EmuBoxSetSpdifFormat(m_device_path, m_spdif_format ? 1 : 0);   // AES PRO : S/PDIF
    EMU_DBG_PRINTF("[emusbk_asio] spdif format -> %s\n",
                   m_spdif_format ? "AES PRO" : "S/PDIF");
}

void EmuAsioDriver::PushSoftLimit() {
    if (!m_supports_soft_limit || !m_device_path[0] || m_agg_member) return;

    // The same SET_CUR(EU 15, sel 0x03, 1 byte, channel 0, interface 0) this
    // used to build by hand on its own handle, now through the one copy.
    const int rc = EmuBoxSetSoftLimit(m_device_path, m_soft_limit ? 1 : 0);
    EMU_DBG_PRINTF("[emusbk_asio] soft limit -> %d (%s)\n",
                   m_soft_limit ? 1 : 0, rc == 0 ? "ok" : "FAILED");
    (void)rc;   // referenced only inside EMU_DBG_PRINTF
}

// Clock-source persistence — only meaningful on devices where
// supports_multi_clock is true (today just the 0404). For other devices
// the value is forced to 0 (Internal) regardless of what's persisted.
void EmuAsioDriver::LoadClockSource() {
    m_clock_source = EmuBoxSetClock(m_settings_subkey, m_clock_source,
                                    m_supports_multi_clock ? 1 : 0);
}
void EmuAsioDriver::SaveClockSource(int v) {
    SaveDword(kRegValueClock, (DWORD)(v ? 1u : 0u));
}

// Auto-sync persistence — only effective when clock_source == S/PDIF and
// the device supports multi-clock; otherwise the watcher leaves the
// device alone.
// Defaults to ON. Following the incoming S/PDIF rate is what a user
// selecting an external clock almost always wants; leaving it off meant
// picking External and then silently staying on the internal crystal until
// the rates happened to match.
void EmuAsioDriver::LoadAutoSyncSpdif() {
    // The member seeds the default (on).
    m_auto_sync_spdif = EmuBoxSet01(m_settings_subkey, kRegValueAutoSync,
                                    m_auto_sync_spdif ? 1 : 0) != 0;
}
void EmuAsioDriver::EnsureSettingsKey() {
    // No subkey computed (legacy install) — bail; the legacy flat
    // layout is read-only-friendly and we don't want to materialise
    // values into it.
    if (!m_settings_subkey[0]) return;
    if (wcscmp(m_settings_subkey, kRegSubKeyLegacy) == 0) return;

    EnsureDwordEx(m_settings_subkey, kRegValueBufFrm,    (DWORD)kDefaultBufferFrames);
    EnsureDwordEx(m_settings_subkey, kRegValuePollUs,    (DWORD)kDefaultPollUs);
    EnsureDwordEx(m_settings_subkey, kRegValueUrbs,      (DWORD)kDefaultUrbsInFlight);
    EnsureDwordEx(m_settings_subkey, kRegValueRate,      (DWORD)EMU_BOXSET_DEFAULT_RATE);
    // Force OFF by default. It was briefly defaulted ON (the RME "device
    // owns the buffer" model) and that is the wrong default for us:
    //
    //  - It cancels out the misaligned-buffer support. We accept any size
    //    so that hosts offering a fixed 64/128/256/512/1024 list can open
    //    the device at all; Force then rejects everything except one value,
    //    and Force is checked second, so Force wins.
    //  - A host that cannot renegotiate reports "could not initialise ASIO
    //    driver" with nothing pointing at our panel.
    //  - The forced target is the PREFERRED size after setSampleRate has
    //    scaled it ms-preservingly, so it can differ from the number the
    //    panel shows (observed: 192 vs a stored 384 after a 96 kHz session
    //    left its rate in shared state).
    //
    // It remains valuable as an opt-in: pinning the size while chasing a
    // fault means the size running is provably the size you set.
    EnsureDwordEx(m_settings_subkey, kRegValueForceBuf,  0u);
    EnsureDwordEx(m_settings_subkey, kRegValueOutCh,     2u);
    EnsureDwordEx(m_settings_subkey, kRegValueClock,     0u);   // 0 = Internal default
    EnsureDwordEx(m_settings_subkey, kRegValueAutoSync,  1u);   // 1 = auto-sync on by default

    // DeviceName — derived from THIS instance's PID, rewritten every time so
    // the label tracks the family-name table even if we ship a new mapping.
    // Must be the per-instance PID: this key is per-device, so the global
    // lookup would stamp every device's key with the first device's name.
    // (An aggregate's key gets its own name from its settings page, the
    // control panel's: emusbk_settings_page.cpp.)
    unsigned int pid = m_pid;
    if (!pid) pid = EngineDetectDevicePid();      // legacy: nothing bound
    WriteStringEx(m_settings_subkey, kRegValueDeviceName, FamilyNameForPid(pid));
}

void EmuAsioDriver::ApplyDeviceCapabilities() {
    // Look up capabilities for THIS instance's device and apply the
    // persisted (or default) output-channel choice. If no device is bound at
    // construction time we conservatively default to stereo 2/2 — the user
    // can adjust via the panel after replug.
    //
    // Per-instance PID, with the process-wide detector only as a fallback
    // for the legacy unbound case. The global one answers "first E-mu on
    // the machine", which silently gives every device the first device's
    // channel modes and clock options - so m_pid, taken from enumeration,
    // must be right for every present box. It reached this fallback once,
    // in 2026-09-20's identity regression; see the note by m_pid.
    unsigned int pid = m_pid;
    if (!pid) pid = EngineDetectDevicePid();
    const DeviceCapability* cap = DeviceCapabilityForPid(pid);
    if (cap) {
        m_in_channels          = cap->in_channels;
        m_out_channels         = cap->default_out;
        m_supports_4ch_out     = cap->supports_4ch != 0;
        m_supports_4ch_in      = cap->supports_4ch_in != 0;
        m_supports_multi_clock = cap->supports_multi_clock != 0;
    } else {
        m_in_channels          = 2;
        m_out_channels         = 2;
        m_supports_4ch_out     = false;
        m_supports_4ch_in      = false;
        m_supports_multi_clock = false;
    }
    // Apply user's persisted preference (will be clamped to capability).
    LoadOutputChannels();   // updates m_out_channels
    // Derive m_in_channels from the (just-loaded) output mode + capability.
    // For the 0404 in 4-ch mode, input expands to 4 channels too. Other
    // devices keep input fixed at 2 regardless of output channel count.
    m_in_channels = (m_supports_4ch_in && m_out_channels >= 4) ? 4 : 2;
    LoadClockSource();
    LoadAutoSyncSpdif();
}

// =====================================================================
// FIFO ring helpers
//
// Per-channel int32 ring buffers. Producer is the IN URB worker thread
// (calls FifoPushFrame for every frame in a completing URB). Consumer is
// whichever thread calls FireBufferSwitch (drains aligned chunks into the
// ASIO input buffer half about to be read by the host).
//
// Lock-free SPSC: write_idx is only updated by the producer, read_idx only
// by the consumer. Volatile aligned 32-bit reads are atomic on x86/x64.
// =====================================================================

// Round up to a power of two, clamped to the ring's legal range. The wrap
// is a mask (`& (cap - 1)`), so a non-power-of-two capacity would corrupt
// every index — this is a correctness requirement, not an optimisation.
static long FifoRoundCapacity(long want, long lo, long hi) {
    if (want < lo) want = lo;
    if (want > hi) want = hi;
    long cap = 1;
    while (cap < want) cap <<= 1;
    if (cap > hi) cap = hi;
    return cap;
}

void EmuAsioDriver::FifoAlloc(long n_channels, long capacity_frames) {
    FifoFree();
    if (n_channels < 1 || n_channels > 8) return;
    const long cap = FifoRoundCapacity(capacity_frames,
                                       kFifoCapacityMin, kFifoCapacityMax);
    for (long c = 0; c < n_channels; c++) {
        m_fifo_buf[c] = (int32_t*)calloc((size_t)cap, sizeof(int32_t));
        if (!m_fifo_buf[c]) { FifoFree(); return; }   // FifoFree zeroes m_fifo_capacity
    }
    m_fifo_capacity  = cap;
    m_fifo_channels  = n_channels;
    m_fifo_write_idx = 0;
    m_fifo_read_idx  = 0;
    EMU_DBG_PRINTF("[emusbk_asio] FifoAlloc: %ld ch x %ld frames\n", n_channels, cap);
}

void EmuAsioDriver::FifoFree() {
    for (int c = 0; c < 8; c++) {
        if (m_fifo_buf[c]) { free(m_fifo_buf[c]); m_fifo_buf[c] = nullptr; }
    }
    m_fifo_capacity  = 0;
    m_fifo_channels  = 0;
    m_fifo_write_idx = 0;
    m_fifo_read_idx  = 0;
}

// Channels the FIFO carries: the capture alt's frame width, clamped to the
// fixed 8-slot ring. Deliberately NOT the host's opened count — the producer
// pushes whole hardware frames, so a host that opened a sparse subset (only
// S/PDIF, say) must still find its channels at their own indices.
long EmuAsioDriver::FifoChannelCount() const {
    long n = (m_in_frame_ch > 0) ? m_in_frame_ch
                                 : ((m_in_channels == 4) ? 4 : 2);
    return n > 8 ? 8 : n;
}

void EmuAsioDriver::FifoReset() {
    InterlockedExchange(&m_fifo_write_idx, 0);
    InterlockedExchange(&m_fifo_read_idx,  0);
    // Pre-fill ring with 2 URBs of silence — enough to absorb the floor/ceil
    // URB asymmetry at fractional rates (1-frame variance per ~50 ms) plus
    // typical USB scheduling jitter. This sets the steady-state ring depth
    // and therefore the added input latency: 2 URBs = 2 ms at any rate.
    long urb_frames = (long)m_sampleRate / 1000;
    if (urb_frames < 1) urb_frames = 1;
    long preroll = 2 * urb_frames;
    // The margin is built once capture is live - see FifoDrainToAsioBuffer.
    m_fifo_margin = EmuCaptureMarginFrames((int)m_sampleRate);
    m_fifo_window = -1;
    long w = 0;
    // Channel count is the capture alt's frame width (what the producer
    // pushes), NOT how many channels the host opened. m_fifo_buf is
    // fixed-size 8 — clamp defensively in case a bigger device appears.
    long n_ch = FifoChannelCount();
    for (long i = 0; i < preroll && i < m_fifo_capacity; i++) {
        for (long c = 0; c < n_ch; c++) {
            if (m_fifo_buf[c]) m_fifo_buf[c][i] = 0;
        }
        w = (w + 1) & (m_fifo_capacity - 1);
    }
    InterlockedExchange(&m_fifo_write_idx, w);
}

long EmuAsioDriver::FifoAvailable() const {
    // Standard SPSC ring caveat: this can't distinguish FULL from EMPTY
    // (both look like w == r mod capacity). In practice the producer
    // pushes ~rate/1000 frames per URB and the consumer drains every
    // ASIO buffer cycle, so 8192 frames headroom (~85 ms at 96 kHz, ~42 ms
    // at 192 kHz) is more than enough — the ring never gets close to full.
    // If the consumer ever stalls long enough to wrap, the producer will
    // silently overwrite unread frames (audible dropout, no crash).
    if (m_fifo_capacity <= 0) return 0;
    long w = InterlockedCompareExchange(
        const_cast<volatile LONG*>(&m_fifo_write_idx), 0, 0);
    long r = InterlockedCompareExchange(
        const_cast<volatile LONG*>(&m_fifo_read_idx),  0, 0);
    return (w - r) & (m_fifo_capacity - 1);
}

void EmuAsioDriver::FifoPushFrame(const int32_t* per_channel, long n_channels) {
    if (m_fifo_capacity <= 0) return;      // not allocated — mask would be -1
    long w = m_fifo_write_idx;     // only producer writes, no atomic needed
    for (long c = 0; c < n_channels && c < 8; c++) {
        if (m_fifo_buf[c]) m_fifo_buf[c][w] = per_channel[c];
    }
    long w_next = (w + 1) & (m_fifo_capacity - 1);
    InterlockedExchange(&m_fifo_write_idx, w_next);
}

void EmuAsioDriver::FifoDrainToAsioBuffer(long n_frames) {
    // Pop up to n_frames into m_input_infos[c]->buffers[m_buffer_idx] at
    // pos 0..n. If the ring has fewer than n_frames available, zero-fill
    // the tail (underrun — shouldn't happen in steady state).
    if (m_fifo_capacity <= 0) return;      // not allocated — nothing to drain
    long avail = FifoAvailable();
    // THE MARGIN (EmuCaptureMarginFrames - the measurement is in the
    // contract). A stream's playback starts before its capture packets
    // arrive, so its first drains pad, and that padding settles the FIFO at
    // exactly one buffer - no margin at all, whatever was seeded before
    // start. Then every frame the box's capture runs short pads again, and
    // each pad delays the recording for good. So for the first half second
    // of drains after capture data appears, keep `m_fifo_margin` frames
    // back: the stream is starting, the silence lands where there is
    // start-up silence anyway, and afterwards the FIFO's low point sits a
    // margin above one buffer. getLatencies reports the margin.
    long keep = 0;
    if (m_fifo_window != 0) {
        if (m_fifo_window < 0 && avail > 0) m_fifo_window = (long)m_sampleRate / 2;
        if (m_fifo_window > 0) {
            keep = m_fifo_margin;
            m_fifo_window -= n_frames;
            if (m_fifo_window < 0) m_fifo_window = 0;     // built: for good
        }
    }
    long usable = avail - keep;
    if (usable < 0) usable = 0;
    long take  = (usable < n_frames) ? usable : n_frames;
    long r = m_fifo_read_idx;     // only consumer writes, no atomic needed
    long idx = m_buffer_idx;
    // Drain every captured channel into its channelNum slot; unopened
    // channels are NULL entries and are skipped.
    long n_ch = FifoChannelCount();
    for (long i = 0; i < take; i++) {
        for (long c = 0; c < n_ch; c++) {
            int32_t sample = m_fifo_buf[c] ? m_fifo_buf[c][r] : 0;
            ASIOBufferInfo* bi = (m_input_infos && c < m_in_info_cap)
                                   ? m_input_infos[c] : nullptr;
            int32_t* dst = bi ? (int32_t*)bi->buffers[idx] : nullptr;
            if (dst) dst[i] = sample;
        }
        r = (r + 1) & (m_fifo_capacity - 1);
    }
    InterlockedExchange(&m_fifo_read_idx, r);
    // Zero-fill any tail beyond what we drained (underrun safety).
    for (long i = take; i < n_frames; i++) {
        for (long c = 0; c < n_ch; c++) {
            ASIOBufferInfo* bi = (m_input_infos && c < m_in_info_cap)
                                   ? m_input_infos[c] : nullptr;
            int32_t* dst = bi ? (int32_t*)bi->buffers[idx] : nullptr;
            if (dst) dst[i] = 0;
        }
    }
}

// This driver's private selectors (emusbk_iasio.h), for the panel's latency
// calibration, which opens this entry through COM as a host does. Everything
// else is not present, as before.
ASIOError EmuAsioDriver::future(long selector, void* opt) {
    long* v = (long*)opt;
    switch (selector) {
    case EMUSBK_ASIO_FUTURE_CAL_POLL:
        if (!v) return ASE_InvalidParameter;
        CalOverridePoll((int)*v);
        return ASE_SUCCESS;
    case EMUSBK_ASIO_FUTURE_CAL_RESIDUAL:
        if (!v) return ASE_InvalidParameter;
        *v = CalResidualInUse();
        return ASE_SUCCESS;
    case EMUSBK_ASIO_FUTURE_THREADS_STUCK:
        if (!v) return ASE_InvalidParameter;
        *v = ThreadsStuck() ? 1 : 0;
        return ASE_SUCCESS;
    default:
        return ASE_NotPresent;
    }
}

ASIOError EmuAsioDriver::outputReady() {
    // Hosts treat ASE_NotPresent as "driver is broken"; the conventional
    // answer is ASE_OK even if we don't (yet) use the optimisation.
    return ASE_OK;
}
