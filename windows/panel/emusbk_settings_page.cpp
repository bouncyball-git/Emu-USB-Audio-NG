// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_settings_page.cpp - a box's (or an aggregate's) settings page, in the
// control panel. See emusbk_settings_page.h for what it is and why it is here.
//
// THE CODE BELOW THE CLASS MOVED FROM windows/asio/emusbk_asio.cpp AS IT WAS
// (suite split 5b-2): the same functions on SettingsPage instead of
// EmuAsioDriver, with only the driver-only branches taken out - the page
// never sends the box anything and runs no S/PDIF watcher (the hub service
// does both, from the store), never holds a host's driver open, shows no
// read-only tabs of other boxes (nothing asked for them), and asks no host to
// reset (a DAW playing the box hears of an Apply from its driver's settings
// watch). Comments that speak of "the driver" or "the DLL" are about where a
// rule was born; the rules themselves are unchanged.

#include <windows.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include <new>

#include "emusbk_settings_page.h"
#include "emusbk_settings_page_resource.h"
#include "../asio/emusbk_iasio.h"                  // ASIOSampleRate, ASIOError, ASE_*
#include "../../engine/emusbk_engine.h"           // EngineEnumerateDevices
#include "../../engine/emusbk_version.h"          // the About tab
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_os.h"               // EMU_DBG_PRINTF
#include "../../engine/emusbk_devname.h"          // what a box is called
#include "../../engine/emusbk_identity.h"         // EmuIdentityPid
#include "../../engine/emusbk_box_settings.h"     // a box's stored settings
#include "../../hub/emusbk_box_status_block.h"    // the service's reading of the box, and its firmware
#include "../../hub/emusbk_hub_status_block.h"    // is the hub playing this box, in duplex?
#include "../../hub/emusbk_aggregate_cfg.h"       // members, the clock master, the latency
#include "emusbk_hubd_ipc.h"                      // the one-shot request to the service
#include "emusbk_asio_locate.h"                   // About: the registered driver's file
#include "emusbk_panel_tip.h"                     // how long a tooltip waits
#include "emusbk_l10n.h"                          // Simplified Chinese display wrappers

#pragma comment(lib, "comctl32.lib")              // the tab control, the tooltips
#pragma comment(lib, "uxtheme.lib")               // EnableThemeDialogTexture

// The page's state - what the driver object used to carry for it.
class SettingsPage {
public:
    explicit SettingsPage(const wchar_t* instance_id);
    ~SettingsPage();

    wchar_t m_display_name[80];            // the first tab's caption, when set
    void BindAsAggregate(const wchar_t* agg_name, const wchar_t* members_csv, int n_pairs);
    int  m_is_aggregate;
    int  m_agg_pairs;
    wchar_t m_agg_members[512];
    void AggregateFanOutSettings();
    void AggregateRefreshLiveState();

    HWND m_panel_parent_hint;              // the dialog's owner
    int  RunSettingsDialog();              // 0 = shown and closed, else could not

private:
    static INT_PTR CALLBACK PanelDlgProc     (HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
    static INT_PTR CALLBACK PageDeviceDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
    static INT_PTR CALLBACK PageAboutDlgProc (HWND hDlg, UINT msg, WPARAM wp, LPARAM lp);
    void  PanelInit(HWND hDlg);
    void  PanelOnOK(HWND hDevicePage);
    void  PanelRateChanged(HWND hDevicePage);
    void  PanelRefreshLatency(HWND hDevicePage);
    void  PanelRefreshDynamic(HWND hDevicePage);
    void  PanelUpdateDeviceControlEnables(HWND hDevicePage);
    void  PanelPopulateClockCombo(HWND hDevicePage);
    int   PanelPopulateBufferCombo(HWND hDevicePage, int rate);
    void  PanelPopulateRateCombo(HWND hDevicePage, int intended_out, int preferred_rate);
    void  PanelChannelModeChanged(HWND hDevicePage);
    void  PanelClockSourceChanged(HWND hDevicePage);
    void  PanelAutoSyncToggled(HWND hDevicePage);
    int   PanelSpdifReading(unsigned* hz, int* locked) const;
    void  PanelRefreshSpdifStatus(HWND hDevicePage);
    int   PanelSelectedChannels(HWND hDevicePage);
    void  PanelSendOneShot(int hz);
    void  PanelSnapshotForRollback();
    void  PanelRollbackToSnapshot();
    void  AddTooltip(HWND hDlg, int control_id, const char* text);
    void  SetTooltipText(HWND hDlg, int control_id, const char* text);
    int   ClockManagedBy(wchar_t* agg, size_t cch) const;

    // The driver's rules the page asks.
    ASIOError canSampleRate(ASIOSampleRate sampleRate);
    ASIOError setClockSource(long reference);
    bool  SpdifSignalPresent() const;
    int   ServiceSpdifReading(unsigned* rate_hz, int* locked) const;
    int   EffectiveOpenRate(int stored_hz);
    int   StoredSampleRateHz() const;
    long  LoadLatencyCal(int rate_hz, int alts_1ms) const;
    void  PushClockSource();               // the "External needs a signal" refusal only

    // Persistence.
    void  LoadPreferredBufferFrames();   void SavePreferredBufferFrames(int value);
    void  LoadUsbPollModeUs();           void SaveUsbPollModeUs(int value);
    void  LoadUrbsInFlight();            void SaveUrbsInFlight(int value);
    void  LoadSampleRate();              void SaveSampleRate(int rate_hz);
    void  LoadForceBufferSize();         void SaveForceBufferSize(bool value);
    void  LoadOutputChannels();          void SaveOutputChannels(int n);
    void  LoadSoftLimit();               void SaveSoftLimit(bool value);
    void  LoadHeadphoneSource();         void SaveHeadphoneSource(int v);
    void  LoadSpdifFormat();             void SaveSpdifFormat(int v);
    void  LoadClockSource();             void SaveClockSource(int v);
    void  LoadAutoSyncSpdif();           void SaveAutoSyncSpdif(bool v);
    void  EnsureSettingsKey();
    void  ApplyDeviceCapabilities();
    void  SetupSharedMapping();
    void  TeardownSharedMapping();

    // The dialog.
    HWND  m_panel_tab_hwnd;
    HWND  m_panel_page_device_hwnd;
    HWND  m_panel_page_about_hwnd;
    HWND  m_tooltip_hwnd;
    bool  m_panel_dirty;
    bool  m_rate_picked;
    int   m_combo_open_ctrl;
    int   m_combo_open_sel;
    int   m_clock_managed_shown;
    bool  m_poll_override_shown;
    int   m_panel_snap_clock_source;
    bool  m_panel_snap_auto_sync_spdif;

    // The box's settings, as the page holds them.
    ASIOSampleRate m_sampleRate;
    int   m_preferred_buffer_frames;
    int   m_usb_poll_mode_us;
    int   m_urbs_in_flight;
    bool  m_force_buffer_size;
    int   m_in_channels;
    int   m_out_channels;
    int   m_clock_source;
    bool  m_auto_sync_spdif;
    bool  m_soft_limit;
    int   m_hp_source;
    int   m_spdif_format;

    // The box.
    wchar_t       m_device_path[256];
    wchar_t       m_instance_id[128];
    wchar_t       m_settings_subkey[256];
    unsigned int  m_pid;
    bool  m_supports_4ch_out;
    bool  m_supports_4ch_in;
    bool  m_supports_multi_clock;
    bool  m_supports_soft_limit;
    bool  m_supports_hp_source;
    bool  m_supports_spdif_fmt;

    // Its live state: the device's shared block (an aggregate's own, named
    // after "AGG:<name>", which its endpoint's state is read into).
    EmuSharedState   m_shared_fallback;
    EmuSharedState*  m_shared;
    HANDLE           m_shared_mapping;
};

// What the driver's constructor did for a page opened from the panel (its
// "service applies" path): bind to the box by instance id, map its shared
// state, load its settings and its model's capabilities, and work out the
// rate the box would open at. It sent the box nothing and started no
// watcher, and neither does this.
SettingsPage::SettingsPage(const wchar_t* instance_id)
    : m_is_aggregate(0)
    , m_agg_pairs(0)
    , m_panel_parent_hint(nullptr)
    , m_panel_tab_hwnd(nullptr)
    , m_panel_page_device_hwnd(nullptr)
    , m_panel_page_about_hwnd(nullptr)
    , m_tooltip_hwnd(nullptr)
    , m_panel_dirty(false)
    , m_rate_picked(false)
    , m_combo_open_ctrl(0)
    , m_combo_open_sel(-1)
    , m_clock_managed_shown(-1)
    , m_poll_override_shown(false)
    , m_panel_snap_clock_source(0)
    , m_panel_snap_auto_sync_spdif(false)
    , m_sampleRate(48000.0)
    , m_preferred_buffer_frames(EMU_BOXSET_DEFAULT_BUFFER_FRAMES)
    , m_usb_poll_mode_us(EMU_BOXSET_DEFAULT_POLL_US)
    , m_urbs_in_flight(EMU_BOXSET_DEFAULT_URBS)
    , m_force_buffer_size(false)
    , m_in_channels(2)
    , m_out_channels(2)
    , m_clock_source(0)
    , m_auto_sync_spdif(true)          // default ON - see LoadAutoSyncSpdif
    , m_soft_limit(false)
    , m_hp_source(0)
    , m_spdif_format(0)
    , m_pid(0)
    , m_supports_4ch_out(false)
    , m_supports_4ch_in(false)
    , m_supports_multi_clock(false)
    , m_supports_soft_limit(false)
    , m_supports_hp_source(false)
    , m_supports_spdif_fmt(false)
    , m_shared(nullptr)
    , m_shared_mapping(NULL)
{
    m_display_name[0]    = L'\0';
    m_agg_members[0]     = L'\0';
    m_device_path[0]     = L'\0';
    m_instance_id[0]     = L'\0';
    m_settings_subkey[0] = L'\0';
    memset(&m_shared_fallback, 0, sizeof(m_shared_fallback));
    m_shared = &m_shared_fallback;

    // Bind to the box: its path and its model from enumeration; a box that
    // is not present keeps the REQUESTED identity (its own key, its own
    // shared state, its own name) and no path.
    if (instance_id && instance_id[0]) {
        EmusbkDeviceInfo devs[8];
        int n = (int)(sizeof(devs) / sizeof(devs[0]));
        if (EngineEnumerateDevices(devs, &n) == 0) {
            for (int i = 0; i < n; i++) {
                if (_wcsicmp(devs[i].instance_id, instance_id) != 0) continue;
                wcsncpy_s(m_device_path, _countof(m_device_path), devs[i].interface_path, _TRUNCATE);
                wcsncpy_s(m_instance_id, _countof(m_instance_id), devs[i].instance_id, _TRUNCATE);
                m_pid = devs[i].pid;       // the struct's fact, never re-parsed
                break;
            }
        }
        if (!m_instance_id[0]) {
            wcsncpy_s(m_instance_id, _countof(m_instance_id), instance_id, _TRUNCATE);
        }
    }
    if (!m_pid && m_instance_id[0]) m_pid = EmuIdentityPid(m_instance_id);

    SetupSharedMapping();

    // The box's settings key (an unbound page: the root key, as before).
    if (m_instance_id[0]) {
        EmuDeviceSettingsKeyW(m_instance_id, m_settings_subkey, _countof(m_settings_subkey));
    } else {
        wcsncpy_s(m_settings_subkey, _countof(m_settings_subkey), EMUSBK_REG_ROOT_W, _TRUNCATE);
    }

    LoadPreferredBufferFrames();
    LoadUsbPollModeUs();
    LoadUrbsInFlight();
    LoadSampleRate();
    LoadForceBufferSize();
    ApplyDeviceCapabilities();             // the model's modes; channels, clock, auto-sync

    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(m_pid);
    m_supports_soft_limit = caps && caps->supports_soft_limit != 0;
    m_supports_spdif_fmt  = caps && caps->supports_spdif_format != 0;
    m_supports_hp_source  = caps && caps->supports_hp_source != 0;
    if (m_supports_soft_limit) LoadSoftLimit();
    if (m_supports_spdif_fmt)  LoadSpdifFormat();
    if (m_supports_hp_source)  LoadHeadphoneSource();
    // "External needs a signal": a stored External with no fresh reading
    // from the service is put back to Internal, as the driver's constructor
    // did for its page (PushClockSource's refusal; it sends nothing).
    if (m_supports_multi_clock) PushClockSource();

    // Every option present in the box's key, defaults where missing.
    EnsureSettingsKey();

    // The rate to start at, by who owns it (CLAUDE1.md "Who owns the rate"):
    // on External and locked, the source's.
    m_sampleRate = (ASIOSampleRate)EffectiveOpenRate((int)m_sampleRate);

    // ONE SOURCE OF TRUTH, chosen by whether a session is LIVE: something
    // running -> the shared block (what the hardware does); nothing -> the
    // store (what the user set).
    const LONG live_rate  = EmuReadRate(InterlockedCompareExchange(&m_shared->sample_rate, 0, 0));
    const LONG live_strm  = InterlockedCompareExchange(&m_shared->streaming, 0, 0);
    const LONG live_bufs  = InterlockedCompareExchange(&m_shared->buffers_created, 0, 0);
    const LONG live_owner = InterlockedCompareExchange(&m_shared->owner_pid, 0, 0);
    if ((live_strm || live_bufs || live_owner) && live_rate > 0 &&
        canSampleRate((ASIOSampleRate)live_rate) == ASE_OK) {
        m_sampleRate = (ASIOSampleRate)live_rate;
    }
}

SettingsPage::~SettingsPage() {
    TeardownSharedMapping();
}

// ---- emusbk_asio.cpp lines 88-189 ----

// Buffer-size dropdown options, in samples (frames), per rate. Each entry is
// a multiple of the URB granularity (= rate / 1000 floor) so the IN-side
// callback never wraps mid-URB — the bug that produced subtle clicks at
// non-aligned buffer sizes (e.g. 256@48k).
//
// At fractional rates (44.1/88.2/176.4k), the URB count alternates between
// floor and ceil per ALSA's next_packet_size math, so multiples of floor()
// are mostly-clean rather than perfectly clean: about 1 frame discontinuity
// every ~10 buffer cycles. Subjectively below audible threshold for the
// short buffer durations involved.
//
// Index 3 of every list is ~8 ms equivalent — used as the per-rate default
// (matches the comfortable feel of our original 8 ms default).
struct RateChoices {
    int rate;
    int choices[8];   // 0-terminated
};
// All rates expose exactly 7 ms-aligned positions: 1, 2, 4, 8, 16, 32,
// 64 ms (snapped to the rate's URB granularity). This makes index N
// mean the same thing across rates, so the panel's "preserve combo
// position" logic across rate changes also preserves the user's
// chosen latency in ms — e.g. 8 ms at 44.1k -> 8 ms at 96k, even
// though the underlying frame count differs (352 -> 768).
static const RateChoices kRateBufferChoices[] = {
    { 44100,  {  44,  88, 176,  352,  704, 1408,  2816, 0 } },
    { 48000,  {  48,  96, 192,  384,  768, 1536,  3072, 0 } },
    { 88200,  {  88, 176, 352,  704, 1408, 2816,  5632, 0 } },
    { 96000,  {  96, 192, 384,  768, 1536, 3072,  6144, 0 } },
    { 176400, { 176, 352, 704, 1408, 2816, 5632, 11264, 0 } },
    { 192000, { 192, 384, 768, 1536, 3072, 6144, 12288, 0 } },
};
static const int kRateChoicesCount =
    (int)(sizeof(kRateBufferChoices) / sizeof(kRateBufferChoices[0]));

// Returns pointer to a 0-terminated array of buffer choices for `rate_hz`.
// Returns NULL if rate is unknown (caller should fall back to a default).
static const int* BufferChoicesForRate(int rate_hz) {
    for (int i = 0; i < kRateChoicesCount; i++) {
        if (kRateBufferChoices[i].rate == rate_hz) return kRateBufferChoices[i].choices;
    }
    return NULL;
}

// Default buffer-frame count for a rate — index 3 of the choice list, which
// is approximately the 8 ms-equivalent at every rate (matches our prior
// 8-ms-buffer default).
static int DefaultBufferFramesForRate(int rate_hz) {
    const int* c = BufferChoicesForRate(rate_hz);
    if (!c) return 384;
    for (int i = 0; i < 8 && c[i] != 0; i++) {
        if (i == 3) return c[i];
    }
    // List shorter than 4 entries — return the last one.
    int last = 0;
    for (int i = 0; i < 8 && c[i] != 0; i++) last = c[i];
    return last ? last : 384;
}

// The box settings' defaults (engine/emusbk_box_settings.h) - shared with the
// panel's model, which fills a new box's key with the same values.
static const int kDefaultBufferFrames = EMU_BOXSET_DEFAULT_BUFFER_FRAMES;  // 8 ms at 48k
static const int kMinBufferFrames     = EMUSBK_BUFFER_FRAMES_MIN;  // absolute floor; actual rate-dependent
static const int kMaxBufferFrames     = EMUSBK_BUFFER_FRAMES_MAX;  // 64 ms at 192k = 192 * 64

// USB poll mode constants (microseconds).
static const int kPollUs05 = 500;     // 0.5 ms (HS-3 alts)
static const int kPollUs1  = 1000;    // 1 ms   (HS-4 alts)
static const int kDefaultPollUs = EMU_BOXSET_DEFAULT_POLL_US;   // 0.5 ms

// URB depth dropdown options. Engine accepts [2..32]; we expose a small
// curated list with friendly labels.
struct UrbChoice { int n; const char* label; };
static const UrbChoice kUrbChoices[] = {
    { 2,  "2 ms - low latency, risky"  },
    { 4,  "4 ms - tight"               },
    { 8,  "8 ms - balanced, default"   },
    { 16, "16 ms - safe"               },
    { 32, "32 ms - very safe"          },
};
static const int kUrbChoicesCount = (int)(sizeof(kUrbChoices)/sizeof(kUrbChoices[0]));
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
// ---- emusbk_asio.cpp lines 205-249 ----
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
// the panel tooltips name the device when explaining why a control is greyed.
static const wchar_t* FamilyNameForPid(unsigned int pid);

// WHICH MODEL THIS INSTANCE IS. Not parsed here any more, and not parsed
// at the nine places that used to call a local PidFromInstanceId: it is
// m_pid, captured from enumeration in the constructor.
//
// The local parser looked for "PID_" in the instance id. That held while
// ---- emusbk_asio.cpp lines 262-291 ----

// Output-channel choices we surface in the panel dropdown for devices that
// support a switch. Order matters: matches the dropdown order shown to user.
// NOTE: `label` is DEAD - nothing reads it. The channels combo builds its
// own string ("%d in / %d out") because the input count depends on the
// device, not just on the choice. Only `n` matters here.
struct ChChoice { int n; const char* label; };
static const ChChoice kChannelChoices[] = {
    { 2, "2 ch (stereo)"            },
    { 4, "4 ch (4 analog outputs)"  },
};
static const int kChannelChoicesCount =
    (int)(sizeof(kChannelChoices)/sizeof(kChannelChoices[0]));

// The clock source's tooltip. File scope: the page puts it back when a box
// stops being clocked by an aggregate (PanelRefreshDynamic).
static const char kTipClock[] =
    "Clock source.\r\n"
    "What the device's audio clock is locked to. 'Internal' uses "
    "the device's own crystal oscillator; 'External' slaves it to "
    "the S/PDIF input, which is how several devices are run from "
    "one clock. Only the 0404 has the choice.\r\n\r\n"
    "External can only be selected while a signal is actually "
    "detected on the digital input, and the driver drops back to "
    "Internal if that signal disappears. This is not caution for "
    "its own sake: with no valid input the device stops its S/PDIF "
    "OUTPUT and will not restart it until it is physically power "
    "cycled - no software setting recovers it.\r\n\r\n"
    "Works in 2-channel mode as well as 4, since a clock chain "
    "passes a clock without passing audio.";
// ---- emusbk_asio.cpp lines 1557-1573 ----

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
// ---- emusbk_asio.cpp lines 855-927 ----

// =====================================================================
// Per-device cross-process shared state
// =====================================================================
//
// The page maps the SAME per-device block the box's driver instances and
// the hub use: its name is a hash of m_instance_id, so every process that
// opens the same physical device meets in one block, and different devices
// stay separated.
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

void SettingsPage::SetupSharedMapping() {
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

void SettingsPage::TeardownSharedMapping() {
    if (m_shared && m_shared != &m_shared_fallback) {
        UnmapViewOfFile(m_shared);
        m_shared = &m_shared_fallback;
    }
    if (m_shared_mapping) {
        CloseHandle(m_shared_mapping);
        m_shared_mapping = NULL;
    }
}
// ---- emusbk_asio.cpp lines 703-765 ----

// The rate to open this box at: the stored setting, unless the source owns
// the rate (EmuEffectiveRateHz - External AND locked), by the hub service's
// reading - never the wire. A rate the current channel mode cannot carry is
// not adopted.
int SettingsPage::EffectiveOpenRate(int stored_hz) {
    if (!m_supports_multi_clock || !m_device_path[0]) return stored_hz;
    int eff = stored_hz;
    EmusbkBoxStatusRow row;
    if (m_instance_id[0] &&
        EmusbkBoxStatusRead(EmuFnv1aHashW(m_instance_id), &row) && row.spdif_read) {
        eff = EmuEffectiveRateHz(stored_hz, row.clock_sent == 1,
                                 row.spdif_locked != 0, (unsigned)row.spdif_rate_hz);
    }
    if (eff != stored_hz && canSampleRate((ASIOSampleRate)eff) != ASE_OK) {
        return stored_hz;
    }
    return eff;
}

// Apply on External, not locked: ONE attempt to win lock at `hz` (CLAUDE1.md
// "Who owns the rate"). Never the store, never retried.
//
// The page never touches the box: it asks the hub service, whose box thread
// sends it if the box is idle and on External (and says in the tray when it
// is not - "Rate not tried"). The page learns the outcome the way it learns
// everything about the input: lock (or not) on the S/PDIF row.
void SettingsPage::PanelSendOneShot(int hz) {
    const int rid = EmuRateId(hz);
    if (rid < 0) return;
    // Only a service that is publishing is asked - one that is not would
    // not answer the pipe either, and the UI thread would sit out the
    // pipe's full wait to find that out (the panel's own rule).
    EmusbkBoxStatusRow row;
    if (!m_instance_id[0] ||
        !EmusbkBoxStatusRead(EmuFnv1aHashW(m_instance_id), &row)) return;
    EmusbkHubdRequest rq;
    EmusbkHubdReply   rp;
    memset(&rq, 0, sizeof(rq));
    memset(&rp, 0, sizeof(rp));
    rq.magic = EMUSBK_HUBD_PIPE_MAGIC;
    rq.size  = sizeof(rq);
    rq.op    = EMUSBK_HUBD_OP_BOX_RATE_ONESHOT;
    rq.arg   = hz;
    wcsncpy_s(rq.path, _countof(rq.path), m_instance_id, _TRUNCATE);
    (void)EmusbkHubdTransact(&rq, &rp);
    EMU_DBG_PRINTF("[emusbk_panel] one-shot %d Hz -> service (result %ld)\n",
                   hz, (long)rp.result);
}
// ---- emusbk_asio.cpp lines 780-854 ----
// (RefreshSpdifWatcherWiring / RunState - the page's own S/PDIF watcher in a
// DAW - did not move: the service watches every box's input.)

// Snapshot the current driver state so Cancel can restore it. Called
// from PanelInit (when the dialog opens) and from PanelOnOK (after a
// successful Apply, so subsequent Cancel only undoes changes made
// since the last commit, not changes that were already applied).
void SettingsPage::PanelSnapshotForRollback() {
    m_panel_snap_clock_source    = m_clock_source;
    m_panel_snap_auto_sync_spdif = m_auto_sync_spdif;
}

// Restore the snapshot taken at panel-open / last-Apply. Reverts:
//   - in-memory m_clock_source / m_auto_sync_spdif
//   - registry (SaveClockSource / SaveAutoSyncSpdif) - which the hub
//     service's box thread then sends the box, as for any other change
//
// NOT THE RATE. It used to be restored here, store and box both, to undo a
// live "Sync now". That button is gone (CLAUDE1.md "Who owns the rate"):
// the user's rate changes only on Apply, so there is nothing of theirs to
// undo, and the one live change left is auto-sync following the source -
// which Cancel must not undo. Worse, the snapshot of m_sampleRate may BE
// the source's rate on a slaved box, and restoring it wrote that into the
// stored setting, which holds the user's Internal rate.
//
// This is the cancellation path for the clock-source/auto-sync feature
// — fully restoring panel-session live commits to the state at panel
// open (or last successful Apply, whichever is later).
void SettingsPage::PanelRollbackToSnapshot() {
    bool clock_changed = (m_clock_source != m_panel_snap_clock_source);
    bool auto_changed  = (m_auto_sync_spdif != m_panel_snap_auto_sync_spdif);

    if (clock_changed) {
        m_clock_source = m_panel_snap_clock_source;
        SaveClockSource(m_clock_source);
    }
    if (auto_changed) {
        m_auto_sync_spdif = m_panel_snap_auto_sync_spdif;
        SaveAutoSyncSpdif(m_auto_sync_spdif);
    }
}
// ---- emusbk_asio.cpp lines 2122-2141 ----

ASIOError SettingsPage::canSampleRate(ASIOSampleRate sampleRate) {
    long r = (long)sampleRate;
    bool valid = (EmuRateId((int)r) >= 0);
    if (!valid) return ASE_NoClock;
    // 4-channel output mode: 176.4 / 192 kHz are unavailable (the device
    // doesn't expose 4-ch alts at those rates — stereo 24-bit at 192k
    // already saturates the HS iso bandwidth budget; 4-ch wouldn't fit).
    //
    // NOT AN AGGREGATE, whose channel count is two per MEMBER rather
    // than a mode. Every member opens as an ordinary stereo device, so
    // the alts that are missing here exist there; the bandwidth argument
    // is about one interface carrying four channels, and no interface in
    // an aggregate ever does.
    if (!m_is_aggregate &&
        m_out_channels >= 4 && !EmuRateHasFourChannels((int)r)) {
        return ASE_NoClock;
    }
    return ASE_OK;
}
// ---- emusbk_asio.cpp lines 2244-2284 ----

// Is a digital input signal present right now? The hub service's reading,
// at most EMUSBK_BOX_STATUS_STALE_MS old. None - the service is not running
// - is no signal: this is the gate on a one-way door (PushClockSource), and
// it only ever opens on a fresh sighting.
bool SettingsPage::SpdifSignalPresent() const {
    if (!m_supports_multi_clock || !m_device_path[0]) return false;
    unsigned hz = 0;
    int lk = 0;
    return ServiceSpdifReading(&hz, &lk) && hz != 0;
}

int SettingsPage::ServiceSpdifReading(unsigned* rate_hz, int* locked) const {
    *rate_hz = 0;
    *locked  = 0;
    if (!m_instance_id[0]) return 0;
    EmusbkBoxStatusRow row;
    if (!EmusbkBoxStatusRead(EmuFnv1aHashW(m_instance_id), &row) || !row.spdif_read) return 0;
    *rate_hz = (unsigned)row.spdif_rate_hz;
    *locked  = row.spdif_locked ? 1 : 0;
    return 1;
}
// ---- emusbk_asio.cpp lines 2305-2369 ----

// SELECTING EXTERNAL WITH NO INPUT IS A ONE-WAY DOOR: the 0404 stops its
// S/PDIF transmitter and keeps it stopped through every mode and through
// writing Internal back - only a power cycle restores it (measured twice).
// So the STORE never says External without a signal: the hub service sends
// the box the clock from the store, and refuses again on its own reading.
// The page sends the box nothing.
void SettingsPage::PushClockSource() {
    if (!m_supports_multi_clock || !m_device_path[0]) return;
    if (m_clock_source == 1 && !SpdifSignalPresent()) {
        EMU_DBG("[emusbk_panel] REFUSING External clock: no S/PDIF signal "
                "detected - staying Internal\n");
        m_clock_source = 0;
        SaveClockSource(0);
    }
}

ASIOError SettingsPage::setClockSource(long reference) {
    // Internal is always valid. External needs the device to have the
    // register AND a signal on the input to lock to.
    if (reference == 0) {
        if (m_clock_source != 0) {
            m_clock_source = 0;
            SaveClockSource(0);
            PushClockSource();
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
        }
        return ASE_OK;
    }
    return ASE_InvalidParameter;
}
// ---- emusbk_asio.cpp lines 5206-5396 ----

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
void SettingsPage::LoadPreferredBufferFrames() {
    m_preferred_buffer_frames = EmuBoxSetBufferFrames(m_settings_subkey,
                                                      m_preferred_buffer_frames);
}
void SettingsPage::SavePreferredBufferFrames(int value) {
    SaveDword(kRegValueBufFrm, (DWORD)value);
}

void SettingsPage::LoadUsbPollModeUs() {
    m_usb_poll_mode_us = EmuBoxSetPollUs(m_settings_subkey, m_usb_poll_mode_us);
}
void SettingsPage::SaveUsbPollModeUs(int value) { SaveDword(kRegValuePollUs, (DWORD)value); }

// This unit's own latency calibration for (rate, poll form), or
// EMU_LATENCY_CAL_NONE. The device's own key only - never the legacy
// fallback LoadDwordEx reads, since a calibration belongs to one box.
long SettingsPage::LoadLatencyCal(int rate_hz, int alts_1ms) const {
    return EmuBoxLatencyCal(m_settings_subkey, rate_hz, alts_1ms);
}

// (EmuDeviceLatencyInfo - a box's model and calibration by its hw_ key - is
// the shared library's since suite split 5b-1: windows/shared/
// emusbk_aggregate_cfg.cpp.)

void SettingsPage::LoadUrbsInFlight() {
    m_urbs_in_flight = EmuBoxSetUrbs(m_settings_subkey, m_urbs_in_flight);
}
void SettingsPage::SaveUrbsInFlight(int value) { SaveDword(kRegValueUrbs, (DWORD)value); }

void SettingsPage::LoadSampleRate() {
    // A rate from the table only - a stray value like 50000 would not be
    // accepted by the device and must not survive a registry edit.
    m_sampleRate = (ASIOSampleRate)EmuBoxSetRateHz(m_settings_subkey, (int)m_sampleRate);
}
// The stored SampleRate - the user's rate for Internal - read by the same
// reader as LoadSampleRate WITHOUT touching m_sampleRate, which on External
// may be the source's rate. 0 if nothing valid is stored.
int SettingsPage::StoredSampleRateHz() const {
    return EmuBoxSetRateHz(m_settings_subkey, 0);
}

void SettingsPage::SaveSampleRate(int rate_hz) { SaveDword(kRegValueRate, (DWORD)rate_hz); }


void SettingsPage::LoadForceBufferSize() {
    m_force_buffer_size = EmuBoxSet01(m_settings_subkey, kRegValueForceBuf,
                                      m_force_buffer_size ? 1 : 0) != 0;
}
void SettingsPage::SaveForceBufferSize(bool value) {
    SaveDword(kRegValueForceBuf, value ? 1u : 0u);
}

void SettingsPage::LoadOutputChannels() {
    // 2 or 4, and 4 only where the model has it - a saved value from another
    // model's config is clamped to 2.
    m_out_channels = EmuBoxSetOutChannels(m_settings_subkey, m_out_channels,
                                          m_supports_4ch_out ? 1 : 0);
}
void SettingsPage::SaveOutputChannels(int n) {
    SaveDword(kRegValueOutCh, (DWORD)n);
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
// ---- emusbk_asio.cpp lines 5586-5902 ----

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
void SettingsPage::LoadSoftLimit() {
    // Default off, matching power-on.
    m_soft_limit = EmuBoxSet01(m_settings_subkey, kRegValueSoftLimit, 0) != 0;
}

void SettingsPage::SaveSoftLimit(bool value) {
    SaveDword(kRegValueSoftLimit, value ? 1u : 0u);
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
void SettingsPage::LoadHeadphoneSource() {
    // 0 = Main Out 1/2 (the device's default).
    m_hp_source = EmuBoxSet01(m_settings_subkey, kRegValueHpSource, 0);
}

void SettingsPage::SaveHeadphoneSource(int v) {
    SaveDword(kRegValueHpSource, (DWORD)(v ? 1 : 0));
}

// ---------------------------------------------------------------------
// S/PDIF output format (0404) — SET_CUR(EU 14, sel 0x05), 1 byte.
//
// Wire values are 0x01 = S/PDIF and 0x03 = AES PRO. AES is THREE, not two:
// the reference driver's `eDigitalFormat {notdefined, spdif, aes}` implies
// 2 and is wrong. Captured from the vendor driver.
// ---------------------------------------------------------------------
void SettingsPage::LoadSpdifFormat() {
    // 0 = S/PDIF.
    m_spdif_format = EmuBoxSet01(m_settings_subkey, kRegValueSpdifFmt, 0);
}

void SettingsPage::SaveSpdifFormat(int v) {
    SaveDword(kRegValueSpdifFmt, (DWORD)(v ? 1 : 0));
}

// (The pushes of the soft limiter, the headphone source and the S/PDIF format
// did not move: the hub service sends the box its controls from the store,
// within a quarter of a second of an Apply.)

// Clock-source persistence — only meaningful on devices where
// supports_multi_clock is true (today just the 0404). For other devices
// the value is forced to 0 (Internal) regardless of what's persisted.
void SettingsPage::LoadClockSource() {
    m_clock_source = EmuBoxSetClock(m_settings_subkey, m_clock_source,
                                    m_supports_multi_clock ? 1 : 0);
}
void SettingsPage::SaveClockSource(int v) {
    SaveDword(kRegValueClock, (DWORD)(v ? 1u : 0u));
}

// Auto-sync persistence — only effective when clock_source == S/PDIF and
// the device supports multi-clock; otherwise the watcher leaves the
// device alone.
// Defaults to ON. Following the incoming S/PDIF rate is what a user
// selecting an external clock almost always wants; leaving it off meant
// picking External and then silently staying on the internal crystal until
// the rates happened to match.
void SettingsPage::LoadAutoSyncSpdif() {
    // The member seeds the default (on).
    m_auto_sync_spdif = EmuBoxSet01(m_settings_subkey, kRegValueAutoSync,
                                    m_auto_sync_spdif ? 1 : 0) != 0;
}
void SettingsPage::SaveAutoSyncSpdif(bool v) {
    SaveDword(kRegValueAutoSync, v ? 1u : 0u);
}

// See the header. Re-points the settings subkey at the aggregate's own
// store and RE-READS everything the constructor read, because the
// constructor read the master device's values on the way in.
void SettingsPage::BindAsAggregate(const wchar_t* agg_name,
                                    const wchar_t* members_csv,
                                    int n_pairs) {
    if (!agg_name || !agg_name[0]) return;

    wcsncpy_s(m_display_name, _countof(m_display_name), agg_name, _TRUNCATE);
    m_is_aggregate = 1;
    m_agg_pairs    = (n_pairs > 0) ? n_pairs : 0;
    m_agg_members[0] = L'\0';
    if (members_csv) {
        wcsncpy_s(m_agg_members, _countof(m_agg_members), members_csv,
                  _TRUNCATE);
    }

    // AN IDENTITY OF ITS OWN.
    //
    // An aggregate has no device instance id, but it is not nothing
    // either - it is the endpoint a DAW selects, with its own name, its
    // own settings and its own live state. Leaving m_instance_id empty
    // made it the LEGACY UNBOUND case, and that path asks
    // EngineDetectDevicePid() for capabilities: "the first E-mu on the
    // machine". So the aggregate silently inherited some member's
    // channel modes and clock options - which is how a 6 in / 6 out
    // combo ended up editable.
    //
    // Naming it after the aggregate also gives it a distinct shared
    // mapping instead of sharing the process-wide "nodev" one with
    // anything else unbound.
    _snwprintf_s(m_instance_id, _countof(m_instance_id), _TRUNCATE, L"AGG:%s", agg_name);
    // Through the one teardown that knows the fallback (audit 2 A2). This
    // unmapped m_shared whatever it pointed at and left it NULL, and
    // SetupSharedMapping assigns it only on success: a mapping that failed
    // left NULL for the page's refresh to dereference (in the driver, for
    // start(), stop() and the hub's claim too) - and when the FIRST mapping
    // had failed, it
    // "unmapped" &m_shared_fallback. Teardown returns to the fallback, so
    // m_shared is never NULL.
    TeardownSharedMapping();
    SetupSharedMapping();

    // NO DEVICE CAPABILITIES. Clock source, auto-sync and the S/PDIF
    // format are one box's controls; an aggregate is not a box,
    // and every one of them greys off the back of these three flags.
    m_supports_4ch_out     = false;
    m_supports_4ch_in      = false;
    m_supports_multi_clock = false;
    m_supports_soft_limit  = false;
    m_supports_spdif_fmt   = false;
    m_supports_hp_source   = false;

    // What the page ADVERTISES. Two per member, and read-only: the
    // aggregate's channel count is its membership, not a mode.
    if (m_agg_pairs > 0) {
        m_out_channels = m_agg_pairs * 2;
        m_in_channels  = m_agg_pairs * 2;
    }

    // Same sanitising rule the device path uses: backslash, slash and
    // colon are illegal in a key name. An aggregate name cannot contain
    // them today, but the rule belongs with the format, not with an
    // assumption about the validator. The contract's one copy, which the
    // hub reads the members' URB depth and poll through too
    // (engine/emusbk_engine_settings.h).
    EmuAggregateSettingsKeyW(agg_name, m_settings_subkey, _countof(m_settings_subkey));
    EnsureSettingsKey();

    // RE-READ. The constructor already loaded the master device's
    // settings into these members; leaving them would show the master's
    // rate on the aggregate's page and write it back on OK.
    LoadPreferredBufferFrames();
    LoadUsbPollModeUs();
    LoadUrbsInFlight();
    LoadSampleRate();
    LoadForceBufferSize();
}

// Push this page's engine settings into every member's own settings key.
//
// THE CHANNEL COUNT IS NOT AMONG THEM. The page advertises 6 in / 6 out
// for a three-box aggregate because that is what a host sees, but every
// member is opened at 2 in / 2 out - an aggregate is N stereo rings, not
// one N-channel device, which is the whole reason it was cheap to build.
// Writing 6 into a member's OutputChannels would be writing a mode no
// device has.
//
// Straight to each member's key rather than through a driver instance
// per member: constructing one would open its shared mapping and re-read
// its capabilities to write four values, and the members may not all be
// connected.
void SettingsPage::AggregateFanOutSettings() {
    if (!m_is_aggregate || !m_agg_members[0]) return;

    // The values this page just committed to the aggregate's own store.
    const int rate   = (int)m_sampleRate;
    const int frames = m_preferred_buffer_frames;
    const int urbs   = m_urbs_in_flight;
    const int poll   = m_usb_poll_mode_us;

    EmusbkDeviceInfo devs[16];
    int n_devs = (int)_countof(devs);
    if (EngineEnumerateDevices(devs, &n_devs) != 0) n_devs = 0;

    const wchar_t* p = m_agg_members;
    while (*p) {
        wchar_t key[64];
        const wchar_t* e = wcschr(p, L',');
        const size_t len = e ? (size_t)(e - p) : wcslen(p);
        if (len > 0 && len < _countof(key)) {
            wmemcpy(key, p, len);
            key[len] = L'\0';

            // hw_<hash> -> the device whose instance id hashes to it.
            for (int d = 0; d < n_devs; d++) {
                wchar_t hk[32];
                _snwprintf_s(hk, _countof(hk), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                           EmuFnv1aHashW(devs[d].instance_id));
                if (_wcsicmp(hk, key) != 0) continue;

                wchar_t safe[128], sub[192];
                size_t n = 0;
                for (; n < _countof(safe) - 1 && devs[d].instance_id[n]; n++) {
                    wchar_t c = devs[d].instance_id[n];
                    if (c == L'\\' || c == L'/' || c == L':') c = L'_';
                    safe[n] = c;
                }
                safe[n] = L'\0';
                _snwprintf_s(sub, _countof(sub), _TRUNCATE,
                           EMUSBK_REG_DEVICES_W L"\\%s",
                           safe);

                HKEY h = NULL;
                if (RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, NULL, 0,
                                    KEY_SET_VALUE, NULL, &h, NULL)
                    == ERROR_SUCCESS) {
                    DWORD v;
                    v = (DWORD)rate;
                    RegSetValueExW(h, L"SampleRate", 0, REG_DWORD,
                                   (const BYTE*)&v, sizeof(v));
                    v = (DWORD)frames;
                    RegSetValueExW(h, L"PreferredBufferFrames", 0, REG_DWORD,
                                   (const BYTE*)&v, sizeof(v));
                    v = (DWORD)urbs;
                    RegSetValueExW(h, L"UrbsInFlight", 0, REG_DWORD,
                                   (const BYTE*)&v, sizeof(v));
                    v = (DWORD)poll;
                    RegSetValueExW(h, L"UsbPollModeUs", 0, REG_DWORD,
                                   (const BYTE*)&v, sizeof(v));
                    // Every member runs stereo. See above.
                    v = 2;
                    RegSetValueExW(h, L"OutputChannels", 0, REG_DWORD,
                                   (const BYTE*)&v, sizeof(v));
                    RegCloseKey(h);
                }
                break;
            }
        }
        if (!e) break;
        p = e + 1;
    }
}

// See the header. The aggregate ENDPOINT publishes an
// EmuVirtualSharedState per pair ring; this page reads an
// EmuSharedState, because it is the device page. Rather than teach the
// page a second shape, the few fields it actually shows are copied
// across on every refresh.
//
// Pair 0, because that is where the endpoint's stream claim lives - one
// thread publishes every pair in one call, so no pair can disagree.
void SettingsPage::AggregateRefreshLiveState() {
    if (!m_is_aggregate || !m_shared || !m_display_name[0]) return;

    wchar_t ring[100];
    _snwprintf_s(ring, _countof(ring), _TRUNCATE, L"%s#0", m_display_name);
    char map_name[80];
    EmuVirtualStateMapNameA(ring, map_name, sizeof(map_name));

    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
    if (!h) {
        // Nothing has ever opened the endpoint: idle, and honestly so.
        InterlockedExchange(&m_shared->streaming, 0);
        return;
    }
    const volatile LONG* p = (const volatile LONG*)MapViewOfFile(
        h, FILE_MAP_READ, 0, 0, sizeof(LONG) * 8);
    if (p) {
        // Layout as published by the virtual/aggregate endpoint:
        // sample_rate, streaming, buffer_frames, owner_pid, ...
        const LONG rate = p[0], live = p[1], bufr = p[2];
        InterlockedExchange(&m_shared->streaming, live ? 1 : 0);
        if (rate > 0) InterlockedExchange(&m_shared->sample_rate, rate);
        if (bufr > 0) InterlockedExchange(&m_shared->buffer_frames, bufr);
        InterlockedExchange(&m_shared->buffers_created, live ? 1 : 0);
        UnmapViewOfFile((LPCVOID)p);
    }
    CloseHandle(h);
}
// ---- emusbk_asio.cpp lines 5903-5992 ----

void SettingsPage::EnsureSettingsKey() {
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
    if (m_is_aggregate) {
        // ITS OWN NAME. The PID lookup below has a fallback to
        // EngineDetectDevicePid() - "the first E-mu on the machine" -
        // and an aggregate has no PID at all, so it was being stamped
        // with some member's family name. A key that says
        // DeviceName="0204 USB" beside Members= three devices reads as a
        // contradiction, and it is: the aggregate is not any of them.
        WriteStringEx(m_settings_subkey, kRegValueDeviceName,
                      m_display_name);
        return;
    }
    unsigned int pid = m_pid;
    if (!pid) pid = EngineDetectDevicePid();      // legacy: nothing bound
    WriteStringEx(m_settings_subkey, kRegValueDeviceName, FamilyNameForPid(pid));
}

void SettingsPage::ApplyDeviceCapabilities() {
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
// ---- emusbk_asio.cpp lines 2834-3388 ----

// The settings dialog, modal on m_panel_parent_hint. 0 = shown and closed.
int SettingsPage::RunSettingsDialog() {
    EMU_DBG_PRINTF("[emusbk_panel] settings page: this=%p box='%ls'\n",
                   (void*)this, m_instance_id);

    // Switch this thread to per-monitor v2 DPI awareness for the lifetime
    // of the dialog so Windows renders our controls at native pixels
    // instead of bitmap-stretching them. The host's process-wide DPI mode
    // (typically system-aware for DAWs / ASIO hosts) would otherwise
    // softens every glyph on hi-DPI monitors. SetThreadDpiAwarenessContext
    // is Win10 1607+; we GetProcAddress it so the DLL still loads on
    // older systems (and just looks blurry there).
    typedef DPI_AWARENESS_CONTEXT (WINAPI *PFN_SetThreadDpi)(DPI_AWARENESS_CONTEXT);
    HMODULE hUser = GetModuleHandleW(L"user32.dll");
    PFN_SetThreadDpi pSetThreadDpi = hUser
        ? (PFN_SetThreadDpi)GetProcAddress(hUser, "SetThreadDpiAwarenessContext")
        : NULL;
    DPI_AWARENESS_CONTEXT prev_ctx = NULL;
    if (pSetThreadDpi) {
        prev_ctx = pSetThreadDpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }

    // (No reference holding any more: the page is the panel's own object, and
    // no host can release it under the dialog, as a DAW could.)
    INT_PTR rc = DialogBoxParamW(GetModuleHandleW(NULL),
                                 MAKEINTRESOURCEW(IDD_SETPAGE),
                                 m_panel_parent_hint,
                                 &SettingsPage::PanelDlgProc,
                                 (LPARAM)this);

    // Restore the thread's DPI context as we found it.
    if (pSetThreadDpi && prev_ctx) {
        pSetThreadDpi(prev_ctx);
    }
    if (rc == -1) {
        EMU_DBG_PRINTF("[emusbk_panel] settings page: DialogBoxParamW failed (err=%lu)\n",
                       GetLastError());
        return 3;
    }
    return 0;
}

// =====================================================================
// Control panel dialog procedures
//
// Layout: a main dialog (IDD_SETPAGE) hosts a tab control + OK/Cancel.
// Each tab page is its own child dialog, embedded into the tab control's
// content area at WM_INITDIALOG time. Page 0 = device settings (driven
// by PanelInit / PanelOnOK), page 1 = about info.
// =====================================================================

INT_PTR CALLBACK SettingsPage::PanelDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(hDlg, DWLP_USER, (LONG_PTR)lp);
        SettingsPage* self = (SettingsPage*)lp;
        if (!self) return TRUE;

        // Initialise common controls (tab + tooltip share comctl32).
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES | ICC_TAB_CLASSES };
        InitCommonControlsEx(&icc);

        self->m_panel_tab_hwnd = GetDlgItem(hDlg, IDC_SETPAGE_TAB);

        // Two tabs: the box (or aggregate) - the editable page - and About.
        // (The read-only tabs of OTHER devices did not move: nothing ever
        // asked for them.) Enumerate devices for the box's name.
        EmusbkDeviceInfo devs[8];
        int n_devs = (int)(sizeof(devs) / sizeof(devs[0]));
        EngineEnumerateDevices(devs, &n_devs);

        // Insert the primary tab - labelled with this instance's box by
        // its name ("0404 (2)"), present or bound-but-off alike, or the
        // detected model when unbound.
        WCHAR family_w[64] = {0};
        {
            unsigned pid = 0;
            int number = 0;
            if (DeviceModelNumber(self->m_instance_id, devs, n_devs, &pid, &number)) {
                EmuDeviceNameW(pid, number, family_w, _countof(family_w));
            }
        }
        // Bound, absent, and its slot from before numbers existed: its OWN
        // model, never the first enumerated box's - that once named an
        // absent 0204 "0404 USB".
        if (!family_w[0] && self->m_instance_id[0] && self->m_pid) {
            wcsncpy_s(family_w, _countof(family_w), FamilyNameForPid(self->m_pid), _TRUNCATE);
        }
        if (!family_w[0]) {
            char family_a[64] = {0};
            EngineDetectDeviceFamily(family_a, sizeof(family_a));
            if (!MultiByteToWideChar(CP_ACP, 0, family_a, -1, family_w, 64))
                family_w[0] = L'\0';
        }
        // Caller-supplied label wins - see m_display_name.
        WCHAR tab0[80];
        if (self->m_display_name[0]) {
            wcsncpy_s(tab0, _countof(tab0), self->m_display_name, _TRUNCATE);
        } else {
            wcsncpy_s(tab0, _countof(tab0), family_w, _TRUNCATE);
        }

        TCITEMW item = {0};
        item.mask = TCIF_TEXT;
        item.pszText = tab0;
        int next_tab = 0;
        SendMessageW(self->m_panel_tab_hwnd, TCM_INSERTITEMW, next_tab++, (LPARAM)&item);

        // Last tab: About.
        item.pszText = (LPWSTR)L"About";
        SendMessageW(self->m_panel_tab_hwnd, TCM_INSERTITEMW, next_tab++, (LPARAM)&item);

        // Compute the tab control's content area in main-dialog coords.
        RECT rcContent;
        GetWindowRect(self->m_panel_tab_hwnd, &rcContent);
        MapWindowPoints(NULL, hDlg, (POINT*)&rcContent, 2);
        SendMessageW(self->m_panel_tab_hwnd, TCM_ADJUSTRECT, FALSE, (LPARAM)&rcContent);

        // Create child dialogs (one per tab) as siblings under the main
        // dialog, `self` in lParam.
        const HINSTANCE hinst = GetModuleHandleW(NULL);
        self->m_panel_page_device_hwnd = CreateDialogParamW(hinst,
            MAKEINTRESOURCEW(IDD_PAGE_DEVICE), hDlg,
            &SettingsPage::PageDeviceDlgProc, (LPARAM)self);
        self->m_panel_page_about_hwnd = CreateDialogParamW(hinst,
            MAKEINTRESOURCEW(IDD_SETPAGE_ABOUT), hDlg,
            &SettingsPage::PageAboutDlgProc, (LPARAM)self);

        const int x = rcContent.left, y = rcContent.top;
        const int w = rcContent.right - rcContent.left;
        const int h = rcContent.bottom - rcContent.top;
        if (self->m_panel_page_device_hwnd) {
            SetWindowPos(self->m_panel_page_device_hwnd, HWND_TOP, x, y, w, h, SWP_SHOWWINDOW);
        }
        if (self->m_panel_page_about_hwnd) {
            SetWindowPos(self->m_panel_page_about_hwnd, HWND_TOP, x, y, w, h, SWP_HIDEWINDOW);
        }

        // To the front - a NORMAL window, not always-on-top (owner,
        // 2026-11-01): a DAW's settings button brings it back when it falls
        // behind.
        SetWindowPos(hDlg, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hDlg);
        return TRUE;
    }

    case WM_NOTIFY: {
        LPNMHDR n = (LPNMHDR)lp;
        SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, DWLP_USER);
        if (self && n && n->hwndFrom == self->m_panel_tab_hwnd && n->code == TCN_SELCHANGE) {
            int sel = (int)SendMessageW(self->m_panel_tab_hwnd, TCM_GETCURSEL, 0, 0);
            // Tab indices: 0 = the box's page, 1 = About.
            ShowWindow(self->m_panel_page_device_hwnd, sel == 0 ? SW_SHOW : SW_HIDE);
            ShowWindow(self->m_panel_page_about_hwnd,  sel == 1 ? SW_SHOW : SW_HIDE);
        }
        return FALSE;
    }

    case WM_COMMAND: {
        WORD id = LOWORD(wp);
        if (id == IDOK) {
            // OK closes. If the panel has unapplied changes, commit them
            // first (same as Apply). If it's clean, just close —
            // identical to Cancel. Cancel always closes without
            // committing, regardless of dirty state.
            SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, DWLP_USER);
            if (self && self->m_panel_dirty && self->m_panel_page_device_hwnd) {
                self->PanelOnOK(self->m_panel_page_device_hwnd);
                self->m_panel_dirty = false;
            }
            EndDialog(hDlg, IDOK);
            return TRUE;
        }
        if (id == IDC_APPLY) {
            // Apply commits the pending changes but leaves the dialog
            // open. After committing, the panel is clean and the Apply
            // button disables itself again (PanelRefreshDynamic timer
            // tick re-evaluates m_panel_dirty).
            SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, DWLP_USER);
            if (self && self->m_panel_page_device_hwnd) {
                self->PanelOnOK(self->m_panel_page_device_hwnd);
                self->m_panel_dirty = false;
            }
            return TRUE;
        }
        if (id == IDCANCEL) {
            // Roll back any live commits to the clock-source / auto-sync
            // state that happened during this panel session (since the last
            // Apply, or panel-open if no Apply happened) - in the store, from
            // which the hub service sends the box its clock.
            SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, DWLP_USER);
            if (self) self->PanelRollbackToSnapshot();
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        return FALSE;
    }

    case WM_CLOSE: {
        // Same rollback as IDCANCEL — closing the dialog via the title-
        // bar X is semantically equivalent to clicking Cancel.
        SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, DWLP_USER);
        if (self) self->PanelRollbackToSnapshot();
        EndDialog(hDlg, IDCANCEL);
        return TRUE;
    }

    case WM_DESTROY: {
        // Modeless child dialogs created with CreateDialogParam are NOT
        // auto-destroyed when the modal parent's EndDialog runs. Clean
        // them up here so each panel-open doesn't leak HWNDs (and the
        // tooltip parented on the device page along with them).
        SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, DWLP_USER);
        if (self) {
            if (self->m_tooltip_hwnd) {
                DestroyWindow(self->m_tooltip_hwnd);
                self->m_tooltip_hwnd = nullptr;
            }
            if (self->m_panel_page_device_hwnd) {
                DestroyWindow(self->m_panel_page_device_hwnd);
                self->m_panel_page_device_hwnd = nullptr;
            }
            if (self->m_panel_page_about_hwnd) {
                DestroyWindow(self->m_panel_page_about_hwnd);
                self->m_panel_page_about_hwnd = nullptr;
            }
            self->m_panel_tab_hwnd = nullptr;
        }
        return FALSE;
    }
    }
    return FALSE;
}

INT_PTR CALLBACK SettingsPage::PageDeviceDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    // Timer that drives live refresh of status / dropouts / lockout while
    // the panel is open. Bound to hDlg, so it only fires while the dialog
    // exists; KillTimer in WM_DESTROY (Windows also reaps it automatically
    // when the HWND dies, so this is belt-and-braces).
    static const UINT_PTR kRefreshTimerId = 1;
    static const UINT     kRefreshPeriodMs = 250;

    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)lp);
        // Ask the theme engine to paint our background with the same brush
        // the tab control uses for its body, so the page doesn't render as
        // a darker COLOR_BTNFACE rectangle inside the lighter tab body.
        EnableThemeDialogTexture(hDlg, ETDT_ENABLETAB);
        SettingsPage* self = (SettingsPage*)lp;
        if (self) self->PanelInit(hDlg);
        SetTimer(hDlg, kRefreshTimerId, kRefreshPeriodMs, NULL);
        return TRUE;
    }
    if (msg == WM_TIMER && wp == kRefreshTimerId) {
        SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
        if (self) self->PanelRefreshDynamic(hDlg);
        return TRUE;
    }
    // Relay mouse messages from the parent dialog to the tooltip control.
    // Needed for tooltips over DISABLED child controls — e.g. the Clock
    // source combo on devices that don't expose multiple clock sources is
    // greyed via EnableWindow(FALSE), and disabled controls don't deliver
    // WM_MOUSEMOVE to their TTF_SUBCLASS handler. With this relay the
    // tooltip looks up which registered tool's rectangle the cursor is
    // over and shows the appropriate balloon regardless of enabled state.
    if (msg == WM_MOUSEMOVE  || msg == WM_LBUTTONDOWN ||
        msg == WM_LBUTTONUP  || msg == WM_RBUTTONDOWN ||
        msg == WM_RBUTTONUP  || msg == WM_MBUTTONDOWN ||
        msg == WM_MBUTTONUP) {
        SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
        if (self && self->m_tooltip_hwnd) {
            MSG mm = { 0 };
            mm.hwnd    = hDlg;
            mm.message = msg;
            mm.wParam  = wp;
            mm.lParam  = lp;
            SendMessageW(self->m_tooltip_hwnd, TTM_RELAYEVENT, 0, (LPARAM)&mm);
        }
        // Fall through to default proc.
    }
    if (msg == WM_DESTROY) {
        KillTimer(hDlg, kRefreshTimerId);
        // Clear the browse-freeze. A dropdown still open when the dialog
        // closes gets no CBN_CLOSEUP, and the flag lives on the driver
        // instance, not the dialog - left latched, PanelRefreshDynamic
        // would return immediately for every future panel this instance
        // ever shows.
        SettingsPage* self_d =
            (SettingsPage*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
        if (self_d) self_d->m_combo_open_ctrl = 0;
        return FALSE;
    }
    if (msg == WM_COMMAND) {
        SettingsPage* self = (SettingsPage*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
        if (!self) return FALSE;
        WORD ctrl = LOWORD(wp);
        WORD code = HIWORD(wp);

        // A combo whose list is dropped open sends CBN_SELCHANGE as the
        // highlight moves from item to item, before the user has chosen
        // anything. Acting on that meant merely browsing the rate list
        // rebuilt the buffer choices, re-ticked and greyed the asymmetric
        // round-trip box, and on the clock combo went and talked to the
        // device. Remember which list is open and what was selected when
        // it opened, swallow the browse-time notifications, and apply
        // once on CBN_CLOSEUP - and only if the selection actually moved.
        //
        // Arrow-keying a CLOSED combo still applies immediately: no list
        // is open, so nothing is swallowed, and that IS a commit.
        if (code == CBN_DROPDOWN) {
            self->m_combo_open_ctrl = ctrl;
            self->m_combo_open_sel  =
                (int)SendMessageA(GetDlgItem(hDlg, ctrl), CB_GETCURSEL, 0, 0);
            return TRUE;
        }
        bool combo_commit = (code == CBN_SELCHANGE &&
                             self->m_combo_open_ctrl != ctrl);
        if (code == CBN_CLOSEUP) {
            int opened_with = self->m_combo_open_sel;
            self->m_combo_open_ctrl = 0;
            // Esc / click-away reverts the selection before this arrives,
            // so comparing against the opening index covers cancel too,
            // as well as re-picking the item that was already selected.
            int now_sel =
                (int)SendMessageA(GetDlgItem(hDlg, ctrl), CB_GETCURSEL, 0, 0);
            if (now_sel == opened_with) return TRUE;
            combo_commit = true;
        } else if (code == CBN_SELCHANGE && !combo_commit) {
            return TRUE;                    // browsing an open list
        }

        // Mark the panel dirty on any user change to a settings control.
        // The Apply button watches this flag (via PanelRefreshDynamic on
        // the 250 ms timer) and OK uses it to decide whether to call
        // PanelOnOK. Covers every editable control in the device page.
        bool is_settings_change =
            (combo_commit    && (ctrl == IDC_CHMODE_COMBO   ||
                                 ctrl == IDC_RATE_COMBO     ||
                                 ctrl == IDC_BUFFER_COMBO   ||
                                 ctrl == IDC_CLOCK_COMBO    ||
                                 ctrl == IDC_HPSRC_COMBO    ||
                                 ctrl == IDC_SPDIFFMT_COMBO ||
                                 ctrl == IDC_URB_COMBO))
         || (code == BN_CLICKED   && (
                                      ctrl == IDC_BUFFER_FORCE   ||
                                      ctrl == IDC_POLL_05MS      ||
                                      ctrl == IDC_POLL_1MS       ||
                                      ctrl == IDC_SOFTLIMIT      ||
                                      ctrl == IDC_AUTOSYNC_CHECK));
        if (is_settings_change) {
            self->m_panel_dirty = true;
        }

        // Sample-rate change rebuilds the buffer combo (ms suffixes change)
        // plus refreshes latency. Buffer-size and URB-depth changes just
        // refresh latency. Checkbox click also affects input-side latency.
        if (combo_commit) {
            if (ctrl == IDC_CHMODE_COMBO) { self->PanelChannelModeChanged(hDlg); return TRUE; }
            if (ctrl == IDC_RATE_COMBO)   {
                self->m_rate_picked = true;   // the user's pick: no snap under it
                self->PanelRateChanged(hDlg);
                return TRUE;
            }
            if (ctrl == IDC_BUFFER_COMBO) { self->PanelRefreshLatency(hDlg);     return TRUE; }
            if (ctrl == IDC_URB_COMBO)    { self->PanelRefreshLatency(hDlg);     return TRUE; }
            if (ctrl == IDC_CLOCK_COMBO)  { self->PanelClockSourceChanged(hDlg); return TRUE; }
        }
        if (code == BN_CLICKED) {
            if (ctrl == IDC_AUTOSYNC_CHECK)  { self->PanelAutoSyncToggled(hDlg);    return TRUE; }
            // The poll mode moves the box's residual (1 ms alts: +2 ms).
            if (ctrl == IDC_POLL_05MS || ctrl == IDC_POLL_1MS) {
                self->PanelRefreshLatency(hDlg);
                return TRUE;
            }
        }
        return FALSE;
    }
    return FALSE;
}

INT_PTR CALLBACK SettingsPage::PageAboutDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    (void)wp;
    if (msg != WM_INITDIALOG) return FALSE;

    SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)lp);
    // Match the tab body's themed background (see PageDeviceDlgProc).
    EnableThemeDialogTexture(hDlg, ETDT_ENABLETAB);

    // Driver name — generic family label, not per-PID. The tab caption
    // already shows the connected device's specific family ("0204 USB"
    // etc.); this About line identifies the driver as a whole.
    SetDlgItemTextA(hDlg, IDC_ABOUT_NAME, "Emusbk ASIO");

    // THE DRIVER THAT IS REGISTERED - the one every DAW loads: its path, and
    // its version and version date from its own version resource. (When the
    // page ran inside the DLL it named itself; in the panel it reads the
    // file.)
    SetDlgItemTextA(hDlg, IDC_ABOUT_CLSID,
        "{B7E4D5A1-2F3D-4A8B-9C1E-7D5A8C3F2E4B}");
    {
        wchar_t pathW[MAX_PATH] = L"";
        char ver[48] = "(unknown)", date[32] = "-", pathA[MAX_PATH] = "(not registered)";
        if (ResolveRegisteredAsioDllPath(pathW, _countof(pathW))) {
            WideCharToMultiByte(CP_ACP, 0, pathW, -1, pathA, MAX_PATH, NULL, NULL);
            DWORD dummy = 0;
            const DWORD cb = GetFileVersionInfoSizeW(pathW, &dummy);
            void* vi = cb ? malloc(cb) : NULL;
            if (vi && GetFileVersionInfoW(pathW, 0, cb, vi)) {
                VS_FIXEDFILEINFO* ffi = NULL;
                UINT len = 0;
                if (VerQueryValueW(vi, L"\\", (void**)&ffi, &len) && ffi) {
                    snprintf(ver, sizeof(ver), "%u.%u.%u.%u",
                             HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                             HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
                }
                wchar_t* d = NULL;
                if (VerQueryValueW(vi, L"\\StringFileInfo\\040904b0\\VersionDate",
                                   (void**)&d, &len) && d && len) {
                    WideCharToMultiByte(CP_ACP, 0, d, -1, date, sizeof(date), NULL, NULL);
                }
            }
            free(vi);
        }
        SetDlgItemTextA(hDlg, IDC_SETPAGE_ABOUT_VERSION, ver);
        SetDlgItemTextA(hDlg, IDC_ABOUT_DATE, date);
        SetDlgItemTextA(hDlg, IDC_ABOUT_PATH, pathA);
    }

    // ---- the BOX, under everything that describes the DLL -------------
    // Both lines are static: the family name comes from the model, and the
    // firmware from the hub service, which reads it once per connection and
    // publishes it in the box status block (suite split 5c) - the page never
    // talks to a box. Neither can change while the box is plugged in, so
    // neither is polled.
    SettingsPage* self = (SettingsPage*)lp;
    if (!self) {
        SetDlgItemTextA(hDlg, IDC_ABOUT_DEVICE,   "(unknown)");
        SetDlgItemTextA(hDlg, IDC_FIRMWARE_VALUE, "-");
        return TRUE;
    }

    if (self->m_is_aggregate) {
        // An aggregate is several boxes; it has no one family and no one
        // firmware, and its members each have their own About page.
        SetDlgItemTextA(hDlg, IDC_ABOUT_DEVICE,   "(aggregate)");
        SetDlgItemTextA(hDlg, IDC_FIRMWARE_VALUE, "(see each member)");
        return TRUE;
    }

    char famA[64] = "(unknown)";
    WideCharToMultiByte(CP_ACP, 0,
                        FamilyNameForPid(self->m_pid),
                        -1, famA, sizeof(famA), NULL, NULL);
    SetDlgItemTextA(hDlg, IDC_ABOUT_DEVICE, famA);

    char fwtext[96];
    EmuFirmwareInfo fw;
    EmusbkBoxStatusRow row;
    memset(&row, 0, sizeof(row));
    const bool have_row = self->m_instance_id[0] &&
        EmusbkBoxStatusRead(EmuFnv1aHashW(self->m_instance_id), &row);
    if (!have_row) {
        // Not "not readable": nobody could ask - the same distinction the
        // S/PDIF row makes.
        snprintf(fwtext, sizeof(fwtext), "unknown - hub service not running");
    } else if (row.fw_state == EMU_BOX_FW_NOT_YET) {
        snprintf(fwtext, sizeof(fwtext), "(not read yet)");
    } else if (!EmusbkBoxFirmware(&row, &fw)) {
        snprintf(fwtext, sizeof(fwtext), "(not readable)");
    } else if (fw.date_raw) {
        // 0.00 is a REAL answer on the 0204 - print what the box said
        // rather than dressing it up as unknown.
        snprintf(fwtext, sizeof(fwtext), "%d.%02d  (built %02d.%02d.%02d)",
                 fw.major, fw.minor, fw.day, fw.month, fw.year % 100);
    } else {
        snprintf(fwtext, sizeof(fwtext), "%d.%02d", fw.major, fw.minor);
    }
    SetDlgItemTextA(hDlg, IDC_FIRMWARE_VALUE, fwtext);
    return TRUE;
}
// ---- emusbk_asio.cpp lines 3572-5205 ----

void SettingsPage::PanelInit(HWND hDlg) {

    // Panel just opened — clear the "dirty" flag so Apply starts disabled
    // until the user actually changes something.
    m_panel_dirty = false;
    m_rate_picked = false;

    // Capture panel-open state for Cancel rollback. Live commits during
    // the session (clock source, auto-sync, rate) are reverted to this
    // snapshot if the user clicks Cancel; PanelOnOK re-snapshots so a
    // later Cancel only undoes changes since the most recent Apply.
    PanelSnapshotForRollback();

    // Channel mode dropdown — master setting. Determines getChannels output
    // and gates which sample rates appear below. For models that don't
    // support multi-mode (0202, Tracker Pre), greyed out at the device's
    // fixed value.
    HWND ch_combo = GetDlgItem(hDlg, IDC_CHMODE_COMBO);
    SendMessageA(ch_combo, CB_RESETCONTENT, 0, 0);
    int ch_select_idx = 0;
    if (m_is_aggregate) {
        // AN AGGREGATE'S CHANNEL COUNT IS ITS MEMBERSHIP, not a mode -
        // two per member, and the way to change it is to add or remove a
        // device. One entry, selected, and disabled below.
        //
        // What each member is actually opened at is 2 in / 2 out
        // regardless: an aggregate is N stereo rings, not one N-channel
        // device. See AggregateFanOutSettings.
        char lab[64];
        const int n = (m_agg_pairs > 0 ? m_agg_pairs : 1) * 2;
        snprintf(lab, sizeof(lab), "%d in / %d out", n, n);
        int idx0 = (int)SendMessageA(ch_combo, CB_ADDSTRING, 0,
                                     (LPARAM)EmuLoc_A(lab));
        SendMessageA(ch_combo, CB_SETITEMDATA, idx0, (LPARAM)n);
        SendMessageA(ch_combo, CB_SETCURSEL, idx0, 0);
        EnableWindow(ch_combo, FALSE);
    } else {
        for (int i = 0; i < kChannelChoicesCount; i++) {
            // Skip 4-ch entry on devices that don't support it.
            if (kChannelChoices[i].n == 4 && !m_supports_4ch_out) continue;
            // Label format depends on whether the device's input expands
            // alongside output. 0404: "2 in / 2 out" / "4 in / 4 out".
            // 0204 (4-ch out, fixed 2-ch in): "2 in / 2 out" / "2 in / 4 out".
            char ch_label[64];
            int  in_for_this_choice = (kChannelChoices[i].n == 4 && m_supports_4ch_in) ? 4 : 2;
            snprintf(ch_label, sizeof(ch_label), "%d in / %d out",
                     in_for_this_choice, kChannelChoices[i].n);
            int idx = (int)SendMessageA(ch_combo, CB_ADDSTRING, 0,
                                        (LPARAM)EmuLoc_A(ch_label));
            SendMessageA(ch_combo, CB_SETITEMDATA, idx, (LPARAM)kChannelChoices[i].n);
            if (kChannelChoices[i].n == m_out_channels) ch_select_idx = idx;
        }
    }
    SendMessageA(ch_combo, CB_SETCURSEL, ch_select_idx, 0);
    // Disable the combo entirely on single-mode devices — visual cue that
    // the channel count is fixed.
    EnableWindow(ch_combo, m_supports_4ch_out ? TRUE : FALSE);

    // Sample rate dropdown — populate rates compatible with the current
    // channel mode. 4-ch hides 176.4 / 192 kHz entirely (the device has no
    // 4-ch alts at those rates). On OK the choice is saved; a DAW playing
    // the box resets through its driver's settings watch.
    PanelPopulateRateCombo(hDlg, m_out_channels, (int)m_sampleRate);

    // Clock source dropdown — enabled only on devices that support multiple
    // clock sources (e.g. 0404 with S/PDIF in). For 0202 / Tracker Pre /
    // 0204 this is greyed out at "Internal" since they have no digital
    // input to lock to. Population comes from getClockSources.
    // Contents + selection + enable all live in one helper — see
    // PanelPopulateClockCombo. Deliberately NOT driven from
    // getClockSources(): that is the ASIO API a host reads and it must stay
    // honest, reporting External only on a device that really has it. The
    // panel is allowed to show-and-grey where the API must simply not offer.
    PanelPopulateClockCombo(hDlg);

    // S/PDIF auto-sync extras — checkbox + live status label. Only
    // meaningful on multi-clock devices with clock_source == External;
    // PanelRefreshSpdifStatus handles the enable/visibility logic (and
    // shows the box unticked on Internal, where there is nothing to sync).
    CheckDlgButton(hDlg, IDC_AUTOSYNC_CHECK,
                   m_auto_sync_spdif ? BST_CHECKED : BST_UNCHECKED);
    PanelRefreshSpdifStatus(hDlg);

    // USB poll mode radios. Greyed out (forced 0.5 ms) when the
    // (rate × channels) combo exceeds the HS-4 microframe budget — that's
    // 176.4/192 kHz at 2-ch, plus 88.2/96 kHz at 4-ch. The greyed
    // appearance + the radio tooltip cover the "forced" explanation;
    // we used to also show an inline hint label but removed it to
    // tighten the vertical layout of the USB engine group.
    bool forced = ForcesHs3((int)m_sampleRate, PanelSelectedChannels(hDlg));
    int  active_us = forced ? kPollUs05 : m_usb_poll_mode_us;
    CheckRadioButton(hDlg, IDC_POLL_05MS, IDC_POLL_1MS,
                     active_us == kPollUs1 ? IDC_POLL_1MS : IDC_POLL_05MS);
    EnableWindow(GetDlgItem(hDlg, IDC_POLL_05MS), forced ? FALSE : TRUE);
    EnableWindow(GetDlgItem(hDlg, IDC_POLL_1MS),  forced ? FALSE : TRUE);

    // URB depth dropdown.
    HWND urb_combo = GetDlgItem(hDlg, IDC_URB_COMBO);
    int urb_select_idx = 0;
    for (int i = 0; i < kUrbChoicesCount; i++) {
        int idx = (int)SendMessageA(urb_combo, CB_ADDSTRING, 0,
                                    (LPARAM)EmuLoc_A(kUrbChoices[i].label));
        SendMessageA(urb_combo, CB_SETITEMDATA, idx, (LPARAM)kUrbChoices[i].n);
        if (kUrbChoices[i].n == m_urbs_in_flight) urb_select_idx = idx;
    }
    SendMessageA(urb_combo, CB_SETCURSEL, urb_select_idx, 0);

    // Force-buffer-size checkbox (right of the buffer combo).
    CheckDlgButton(hDlg, IDC_BUFFER_FORCE,
                   m_force_buffer_size ? BST_CHECKED : BST_UNCHECKED);

    // Device-specific hardware controls.
    //
    // These stay VISIBLE on every model and are enabled only where the
    // hardware has them, with the tooltip explaining why a greyed one is
    // greyed. Hiding them would be tidier but tells the user nothing — a
    // disabled control that explains itself teaches you what your device
    // can and cannot do; a missing one just leaves a hole.
    {
        // Soft limiter — 0404 only (it is the only model with a 0xE304
        // device-options extension unit).
        HWND sl = GetDlgItem(hDlg, IDC_SOFTLIMIT);
        if (sl) EnableWindow(sl, m_supports_soft_limit ? TRUE : FALSE);
        CheckDlgButton(hDlg, IDC_SOFTLIMIT,
                       (m_supports_soft_limit && m_soft_limit) ? BST_CHECKED
                                                               : BST_UNCHECKED);

        // Headphone source — 0204 only. Populated on every model so the
        // greyed control still shows what the choice would have been.
        HWND hp_cb = GetDlgItem(hDlg, IDC_HPSRC_COMBO);
        if (hp_cb) {
            SendMessageA(hp_cb, CB_RESETCONTENT, 0, 0);
            SendMessageA(hp_cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_A("Main Out 1/2"));
            SendMessageA(hp_cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_A("Aux 3/4"));
            SendMessageA(hp_cb, CB_SETCURSEL,
                         (m_supports_hp_source && m_hp_source) ? 1 : 0, 0);
        }
        // Enable state also depends on the selected channel mode, so it is
        // computed in one place that the channel-mode handler re-runs.
        PanelUpdateDeviceControlEnables(hDlg);

        // S/PDIF output format — 0404 only.
        HWND sf_lbl = GetDlgItem(hDlg, IDC_SPDIFFMT_LABEL);
        HWND sf_cb  = GetDlgItem(hDlg, IDC_SPDIFFMT_COMBO);
        if (sf_lbl) EnableWindow(sf_lbl, m_supports_spdif_fmt ? TRUE : FALSE);
        if (sf_cb) {
            EnableWindow(sf_cb, m_supports_spdif_fmt ? TRUE : FALSE);
            SendMessageA(sf_cb, CB_RESETCONTENT, 0, 0);
            SendMessageA(sf_cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_A("S/PDIF"));
            SendMessageA(sf_cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_A("AES PRO"));
            SendMessageA(sf_cb, CB_SETCURSEL,
                         (m_supports_spdif_fmt && m_spdif_format) ? 1 : 0, 0);
        }
    }

    // Buffer size dropdown — populate URB-aligned choices for the current
    // rate. If the user's saved preference doesn't appear in this rate's
    // list, fall back to the rate's default (index 3 = ~8ms equivalent).
    HWND combo = GetDlgItem(hDlg, IDC_BUFFER_COMBO);
    const int n_buf = PanelPopulateBufferCombo(hDlg, (int)m_sampleRate);
    // Selection policy HERE: the user's saved frame count, falling back to
    // this rate's default. (PanelRateChanged uses a different, equally
    // deliberate policy — see PanelPopulateBufferCombo.)
    int select_idx = -1;
    for (int i = 0; i < n_buf; i++) {
        if ((int)SendMessageA(combo, CB_GETITEMDATA, i, 0) == m_preferred_buffer_frames) {
            select_idx = i; break;
        }
    }
    if (select_idx < 0) {
        const int def = DefaultBufferFramesForRate((int)m_sampleRate);
        for (int i = 0; i < n_buf; i++) {
            if ((int)SendMessageA(combo, CB_GETITEMDATA, i, 0) == def) {
                select_idx = i; break;
            }
        }
    }
    if (select_idx < 0) select_idx = 0;
    SendMessageA(combo, CB_SETCURSEL, select_idx, 0);

    // Latency display — single source of truth: PanelRefreshLatency reads
    // the same combo / checkbox state we've just populated, and computes
    // identically to the live updates fired on combo CBN_SELCHANGE / asym
    // BN_CLICKED. Avoids the panel showing different numbers at open vs
    // after the first click.
    PanelRefreshLatency(hDlg);

    // Status / dropouts / rate+buffer lockout — anything that can change
    // while the panel is open lives in PanelRefreshDynamic so the same code
    // path runs on init and on the WM_TIMER tick.
    PanelRefreshDynamic(hDlg);

    // Tooltips. Create a tooltip control owned by the dialog so it gets
    // destroyed automatically when the dialog closes. Defensive: if a stale
    // m_tooltip_hwnd survives from a previous panel-open (shouldn't happen
    // given WM_DESTROY cleanup, but cheap insurance), destroy it first so
    // we don't orphan an HWND.
    if (m_tooltip_hwnd) {
        DestroyWindow(m_tooltip_hwnd);
        m_tooltip_hwnd = nullptr;
    }
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);
    m_tooltip_hwnd = CreateWindowExW(
        0, TOOLTIPS_CLASSW, NULL,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        hDlg, NULL, GetModuleHandleW(NULL), NULL);
    if (m_tooltip_hwnd) {
        // Allow tooltips to be wider than the default ~250 px so multi-line
        // hints don't truncate.
        SendMessageW(m_tooltip_hwnd, TTM_SETMAXTIPWIDTH, 0, 360);
        // Override the default auto-hide timer (5 s) to 30 s so long
        // explanatory tooltips don't disappear mid-paragraph.
        SendMessageW(m_tooltip_hwnd, TTM_SETDELAYTIME, TTDT_AUTOPOP, 30000);
        PanelTipDelays(m_tooltip_hwnd);                // 1 s still, then 100 ms

        const char* tip_rate =
            "Sample rate.\r\n"
            "How many audio samples per second flow between the device and "
            "your DAW. Pick a rate here to set the device's default; the "
            "DAW will use it after re-init. Note: hosts with a loaded "
            "project may override this with their project sample rate - "
            "in that case match the two so they don't fight.\r\n\r\n"
            "On External clock (0404) the digital input decides: once the "
            "device is locked this shows the input's rate, greyed. Until "
            "then, pick the input's rate and press Apply to lock to it - "
            "that never changes the rate saved here for Internal.";
        AddTooltip(hDlg, IDC_RATE_LABEL, tip_rate);
        AddTooltip(hDlg, IDC_RATE_COMBO, tip_rate);
        AddTooltip(hDlg, IDC_RATE_MANUAL,
            "Change the sample rate while the device is streaming.\r\n\r\n"
            "The rate is normally greyed once something is using the "
            "device, and follows whatever the engine is running at. Tick "
            "this to take it back and pick a rate yourself, then Apply.\r\n\r\n"
            "The host is asked to re-initialise at the new rate. Most "
            "re-open silently; some prompt; a project at a different rate "
            "will say so.\r\n\r\n"
            "Only available while the rate is locked, and cleared "
            "automatically when streaming stops.");

        const char* tip_chmode =
            "Channel mode (master setting).\r\n"
            "Selects how many audio channels the driver advertises to your "
            "DAW.\r\n"
            "Important: 4-ch mode is unavailable at 176.4 / 192 kHz - "
            "those rates won't appear in the sample rate dropdown when "
            "4-ch is selected. To use 192 kHz, switch to 2 ch first.";
        AddTooltip(hDlg, IDC_CHMODE_LABEL, tip_chmode);
        AddTooltip(hDlg, IDC_CHMODE_COMBO, tip_chmode);

        AddTooltip(hDlg, IDC_CLOCK_LABEL, kTipClock);
        AddTooltip(hDlg, IDC_CLOCK_COMBO, kTipClock);

        // Device-specific hardware controls. Each stays visible on every
        // model and is greyed where the hardware lacks it, so the tooltip
        // has to explain the greying — otherwise a disabled control is just
        // a dead end. `unavail` is appended only when this device cannot do
        // it, and names the actual device so the message is concrete.
        {
            char unavail[256];
            wchar_t fam[64] = L"";
            wcsncpy_s(fam, _countof(fam),
                      FamilyNameForPid(m_pid),
                      _TRUNCATE);
            char famA[64] = "this device";
            WideCharToMultiByte(CP_ACP, 0, fam, -1, famA, sizeof(famA), NULL, NULL);

            char tip_sl[1200];
            snprintf(unavail, sizeof(unavail),
                     "\r\n\r\nNOT AVAILABLE on the %s. Only the 0404 has the "
                     "analog soft limiter - it is the one model with a "
                     "device-options extension unit, and the others have no "
                     "such hardware to switch.", famA);
            snprintf(tip_sl, sizeof(tip_sl),
                "Analog soft limiter (0404 only).\r\n"
                "Engages a limiter on the two mic/line preamps to stop hot "
                "sources clipping the A/D. One switch covers BOTH inputs - "
                "the hardware has no per-channel setting.\r\n\r\n"
                "It works on the analog input stage, so it affects what you "
                "record and has no effect on playback. When it is catching "
                "peaks the SL lamp on the top panel lights.\r\n\r\n"
                "The device forgets this when it loses power, so the driver "
                "re-applies your choice each time it binds.%s",
                m_supports_soft_limit ? "" : unavail);
            AddTooltip(hDlg, IDC_SOFTLIMIT, tip_sl);
        }

        {
            wchar_t fam[64] = L"";
            wcsncpy_s(fam, _countof(fam),
                      FamilyNameForPid(m_pid),
                      _TRUNCATE);
            char famA[64] = "this device";
            WideCharToMultiByte(CP_ACP, 0, fam, -1, famA, sizeof(famA), NULL, NULL);
            char unavail[256], tip[1400];

            snprintf(unavail, sizeof(unavail),
                     "\r\n\r\nNOT AVAILABLE on the %s. Only the 0204 has a "
                     "switchable headphone source; on the other models the "
                     "headphone output always follows the main outputs.",
                     famA);
            snprintf(tip, sizeof(tip),
                "Headphone source (0204 only).\r\n"
                "Chooses which pair the headphone jack listens to.\r\n\r\n"
                "'Main Out 1/2' mirrors the line outputs - the device's own "
                "default. 'Aux 3/4' switches the phones to channels 3 and 4, "
                "which is the ONLY way to hear those channels: with Main Out "
                "selected they reach no physical output at all.\r\n\r\n"
                "Requires 4-channel mode: with only two channels streaming "
                "nothing feeds the Aux pair, so the combo greys out and "
                "snaps back to Main Out 1/2.%s",
                m_supports_hp_source ? "" : unavail);
            AddTooltip(hDlg, IDC_HPSRC_LABEL, tip);
            AddTooltip(hDlg, IDC_HPSRC_COMBO, tip);

            snprintf(unavail, sizeof(unavail),
                     "\r\n\r\nNOT AVAILABLE on the %s - it has no S/PDIF "
                     "output. Only the 0404 carries a digital output.", famA);
            snprintf(tip, sizeof(tip),
                "S/PDIF output format (0404 only).\r\n"
                "Selects the channel-status bits sent on the digital output: "
                "consumer S/PDIF or professional AES/EBU.\r\n\r\n"
                "The audio itself is identical - this only changes how the "
                "receiving device is told to interpret the stream. Try AES "
                "PRO if a professional digital input refuses to lock to "
                "S/PDIF.%s",
                m_supports_spdif_fmt ? "" : unavail);
            AddTooltip(hDlg, IDC_SPDIFFMT_LABEL, tip);
            AddTooltip(hDlg, IDC_SPDIFFMT_COMBO, tip);
        }

        AddTooltip(hDlg, IDC_AUTOSYNC_CHECK,
            "Auto-sync rate to S/PDIF (0404, External clock only).\r\n"
            "Watches the incoming digital signal and follows its sample "
            "rate automatically whenever it changes.\r\n\r\n"
            "This matters because the device only locks when its own rate "
            "already MATCHES the incoming one. Without auto-sync you can "
            "select External, get no lock, and keep running on the internal "
            "crystal until you pick the matching rate yourself - choose it "
            "in Sample rate and press Apply.\r\n\r\n"
            "Following the source never changes your saved sample rate: "
            "that is the rate for Internal, and it comes back when you "
            "switch to Internal.\r\n\r\n"
            "On by default. Greyed on Internal, where there is nothing to "
            "sync to.");

        // Both halves of the Info-group row get the tooltip — the user may
        // hover either the "S/PDIF:" label or the value beside it.
        static const char* kSpdifStatusTip =
            "Digital input status.\r\n"
            "Shows the sample rate detected on the S/PDIF input and, on "
            "External clock, whether the device is locked to it. Polled "
            "about four times a second.\r\n\r\n"
            "\"not locked\" means the input runs at a different rate than "
            "the device: pick the input's rate in Sample rate and press "
            "Apply, or turn on Auto-sync.\r\n\r\n"
            "On Internal the device runs on its own crystal and is never "
            "locked to the input; the row says only whether the two rates "
            "match.";
        AddTooltip(hDlg, IDC_SPDIF_STATUS,       kSpdifStatusTip);
        AddTooltip(hDlg, IDC_SPDIF_STATUS_LABEL, kSpdifStatusTip);

        AddTooltip(hDlg, IDC_POLL_LABEL,
            "USB poll interval.\r\n"
            "USB 2.0 high-speed transactions happen on a fixed schedule. "
            "This is how often the host PC sends or receives an audio "
            "packet to/from the device. Smaller interval = more, smaller "
            "packets per second; larger = fewer, bigger packets.");
        AddTooltip(hDlg, IDC_POLL_05MS,
            "Poll every 0.5 ms (2000 packets/sec, half-size each).\r\n"
            "The only mode the device offers at 176.4 / 192 kHz, where 1-ms"
            "packets would exceed the USB high-speed per-micro frame size limit. "
            "Slightly tighter feedback tracking at the cost of more CPU wakeups.");
        AddTooltip(hDlg, IDC_POLL_1MS,
            "Poll every 1 ms (1000 packets/sec, full-size each).\r\n"
            "Matches the standard USB 2.0 frame rate; Lower CPU overhead. "
            "Measured on the 0404: the round trip is 2 ms longer than at "
            "0.5 ms (the latency shown below includes it). "
            "Not available at 176.4 / 192 kHz - those rates require 0.5 ms.");

        AddTooltip(hDlg, IDC_URB_LABEL,
            "USB Request Block pipeline depth.\r\n"
            "A USB Request Block is one chunk of audio handed to Windows' "
            "USB stack. Each USB Request Block carries 1 ms of audio. The "
            "driver keeps several USB Request Blocks queued so the device "
            "never runs out of data while the next one is being prepared.");
        AddTooltip(hDlg, IDC_URB_COMBO,
            "How many 1 ms USB Request Blocks to keep queued.\r\n"
            "Pipeline depth = N USB Request Blocks * 1 ms. With 8 queued, "
            "audio is 8 ms 'in flight' between your DAW and the device.\r\n"
            "Lower N = less latency, but the system has less time to "
            "recover from scheduling hiccups, so crackling becomes more "
            "likely. Higher N = safer but more latency.");

        AddTooltip(hDlg, IDC_BUFFER_LABEL,
            "ASIO buffer size, in samples (frames).\r\n"
            "How many audio frames your DAW writes (or reads) per host "
            "callback. ASIO uses double-buffering: while the DAW fills "
            "buffer A, the device consumes buffer B; then they swap.\r\n"
            "Choices are URB-aligned to the current rate (multiples of "
            "rate / 1000) so the engine pipeline divides cleanly into "
            "the buffer - non-aligned values can produce subtle clicks.");
        AddTooltip(hDlg, IDC_BUFFER_COMBO,
            "Frames per callback.\r\n"
            "Smaller buffer = the DAW is called more often (lower "
            "latency, more CPU per second). Bigger buffer = called less "
            "often (more headroom for plug-in work, higher latency).\r\n"
            "This setting drives the DAW's buffer size. After you click "
            "OK the driver tells the DAW to re-initialize with the new "
            "value (industry-standard ASIO behavior).");
        AddTooltip(hDlg, IDC_BUFFER_FORCE,
            "Force the DAW to use exactly this buffer size.\r\n"
            "OFF (default): the driver advertises the full ms-aligned "
            "range (1, 2, 4, ... ms) and the DAW picks whatever its "
            "audio prefs say. This panel's choice is just a hint.\r\n"
            "ON: the driver advertises ONLY this buffer size as valid "
            "and rejects every other createBuffers request. The DAW "
            "has no choice - this panel becomes the single source of "
            "truth for buffer size. Useful when you want consistent "
            "latency across all hosts.");

        // Info section: tooltips on labels only. The value LTEXTs share
        // the row visually but don't carry a tooltip — keeps the hover
        // experience predictable (one balloon per row, not two).
        AddTooltip(hDlg, IDC_OUT_LATENCY_LABEL,
            "Output latency.\r\n"
            "Total one-way time from when your DAW writes a sample until "
            "it leaves the device. = URB pipeline depth + ASIO buffer. "
            "Reported to the DAW so it can correctly align playback with "
            "any external monitoring.");
        AddTooltip(hDlg, IDC_IN_LATENCY_LABEL,
            "Input latency.\r\n"
            "Total one-way time from when sound enters the device's "
            "mic/line input until your DAW receives that sample. "
            "= URB pipeline depth + ASIO buffer. Reported to the DAW so "
            "it can correctly align recordings.");
        AddTooltip(hDlg, IDC_STATUS_LABEL,
            "Driver state.\r\n"
            "What stage of the ASIO lifecycle the driver is currently in:\r\n"
            "Streaming - host called start(); audio is flowing.\r\n"
            "Stopped - buffers created but start() not yet called.\r\n"
            "Idle - no ASIO buffers allocated.\r\n"
            "Device disconnected - the USB device disappeared mid-stream "
            "(unplug, hub power cycle); replug it and restart the host.");
        AddTooltip(hDlg, IDC_DROPOUT_LABEL,
            "Total USB errors.\r\n"
            "Number of URB-level errors observed since the driver was "
            "loaded. A USB error usually means the USB host couldn't "
            "service an iso packet on time - audible as a click or "
            "dropout. Steady increases indicate a busy CPU, weak USB "
            "controller, or a too-small buffer / pipeline. Cumulative "
            "across this driver session; resets only when the DLL "
            "unloads (typically when no DAW is using it).");

        AddTooltip(hDlg, IDOK,
            "Save changes and close.\r\n"
            "If you changed any setting and the host is currently "
            "streaming, the host will be asked to re-initialize so the "
            "new settings take effect. Saved values persist in the "
            "registry across reboots.");
        AddTooltip(hDlg, IDCANCEL,
            "Close without saving.\r\n"
            "Any changes you made in this dialog are discarded.");
    }
}

void SettingsPage::PanelRateChanged(HWND hDlg) {
    // Read the rate the user has currently selected in IDC_RATE_COMBO.
    HWND rate_combo = GetDlgItem(hDlg, IDC_RATE_COMBO);
    int rate_idx = (int)SendMessageA(rate_combo, CB_GETCURSEL, 0, 0);
    if (rate_idx == CB_ERR) return;
    int new_rate = (int)SendMessageA(rate_combo, CB_GETITEMDATA, rate_idx, 0);
    if (new_rate <= 0) return;

    // ----- Rebuild buffer combo for the new rate -----
    // Each rate has its own URB-aligned choice list. Preserve the user's
    // INDEX in the list (not the frame-count value): a 44.1k → 96k jump
    // means 3rd entry is 352 → 384 frames, but the user's intent
    // ("third option = ~8ms equivalent") carries cleanly. If the new
    // list is shorter than the old index, clamp to the new list's last
    // valid index. Falls back to 0 if the combo had no prior selection.
    HWND buf_combo = GetDlgItem(hDlg, IDC_BUFFER_COMBO);
    int  buf_idx_old = (int)SendMessageA(buf_combo, CB_GETCURSEL, 0, 0);
    const int new_count = PanelPopulateBufferCombo(hDlg, new_rate);
    int buf_select_idx = (buf_idx_old == CB_ERR) ? 0 : buf_idx_old;
    if (new_count > 0 && buf_select_idx >= new_count) {
        buf_select_idx = new_count - 1;   // clamp to last entry
    }
    if (buf_select_idx < 0) buf_select_idx = 0;
    SendMessageA(buf_combo, CB_SETCURSEL, buf_select_idx, 0);

    // ----- Re-evaluate USB-poll forced-greying -----
    bool forced = ForcesHs3(new_rate, PanelSelectedChannels(hDlg));
    EnableWindow(GetDlgItem(hDlg, IDC_POLL_05MS), forced ? FALSE : TRUE);
    EnableWindow(GetDlgItem(hDlg, IDC_POLL_1MS),  forced ? FALSE : TRUE);
    // When forced, lock to 0.5 ms. When un-forced (e.g. user moved from
    // 192k back down to 48k), restore the user's persisted preference
    // rather than leaving the radio stuck at 0.5 ms.
    int restore_us = forced ? kPollUs05 : m_usb_poll_mode_us;
    CheckRadioButton(hDlg, IDC_POLL_05MS, IDC_POLL_1MS,
                     restore_us == kPollUs1 ? IDC_POLL_1MS : IDC_POLL_05MS);

    // Latency depends on rate AND buffer AND URB depth — refresh from the
    // shared helper so all three change-events get consistent math.
    PanelRefreshLatency(hDlg);
}

int SettingsPage::PanelSelectedChannels(HWND hDlg) {
    HWND ch_combo = GetDlgItem(hDlg, IDC_CHMODE_COMBO);
    if (ch_combo) {
        int idx = (int)SendMessageA(ch_combo, CB_GETCURSEL, 0, 0);
        if (idx != CB_ERR) {
            int n = (int)SendMessageA(ch_combo, CB_GETITEMDATA, idx, 0);
            if (n == 2 || n == 4) return n;
        }
    }
    return m_out_channels;
}

// SINGLE builder for the buffer-size combo's CONTENTS. Returns the number
// of entries added.
//
// Selection is deliberately left to the caller: the two call sites want
// different policies and both are correct. PanelInit selects by saved FRAME
// COUNT (the user's stored preference); PanelRateChanged preserves the
// user's INDEX in the list, so "third entry ~= 8 ms" carries across a rate
// change even though the frame counts differ. What must NOT differ is the
// list itself and the label format — those used to be written out twice,
// and the format string genuinely had to be edited in both places.
int SettingsPage::PanelPopulateBufferCombo(HWND hDlg, int rate) {
    HWND cb = GetDlgItem(hDlg, IDC_BUFFER_COMBO);
    if (!cb) return 0;
    SendMessageA(cb, CB_RESETCONTENT, 0, 0);
    const int* choices = BufferChoicesForRate(rate);
    int count = 0;
    if (choices && rate > 0) {
        for (int i = 0; i < 8 && choices[i] != 0; i++) {
            int frames = choices[i];
            double ms  = (double)frames * 1000.0 / (double)rate;
            char label[64];
            snprintf(label, sizeof(label), "%d (%.2f ms)", frames, ms);
            int idx = (int)SendMessageA(cb, CB_ADDSTRING, 0,
                                        (LPARAM)EmuLoc_A(label));
            SendMessageA(cb, CB_SETITEMDATA, idx, (LPARAM)frames);
            count = idx + 1;
        }
    }
    return count;
}

// SINGLE builder for the sample-rate combo — contents AND selection.
//
// 4-channel mode hides 176.4 / 192 kHz because the devices have no 4-channel
// alt at those rates. `preferred_rate` is selected when still available;
// otherwise we fall back to the HIGHEST rate remaining, not to the first.
// PanelInit used to fall back to index 0, so a saved 192 kHz opening in
// 4-ch mode silently became 44.1 kHz instead of 96 kHz.
void SettingsPage::PanelPopulateRateCombo(HWND hDlg, int intended_out,
                                           int preferred_rate) {
    HWND cb = GetDlgItem(hDlg, IDC_RATE_COMBO);
    if (!cb) return;

    SendMessageA(cb, CB_RESETCONTENT, 0, 0);
    int sel_idx = -1, last_idx = -1;
    for (int i = 0; i < EMUSBK_RATE_COUNT; i++) {
        const int r = EMUSBK_RATES[i];
        // 176.4 and 192 are absent in 4-CHANNEL mode because the device
        // has no 4-channel alt setting at those rates: the per-microframe
        // payload would exceed the USB high-speed 1024-byte limit.
        //
        // AN AGGREGATE IS NOT IN 4-CHANNEL MODE. Its channel count is
        // two per MEMBER, and every member is opened as an ordinary
        // stereo device, where those alts exist (9 and 10). Reading "6
        // channels" as "4-channel mode" capped a three-box aggregate at
        // 96 kHz for a reason that belongs to one box's S/PDIF pair.
        if (!m_is_aggregate &&
            intended_out >= 4 && !EmuRateHasFourChannels(r)) continue;
        char label[32];
        snprintf(label, sizeof(label), "%d Hz", r);
        int idx = (int)SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_A(label));
        SendMessageA(cb, CB_SETITEMDATA, idx, (LPARAM)r);
        last_idx = idx;
        if (r == preferred_rate) sel_idx = idx;
    }
    if (sel_idx < 0) sel_idx = last_idx;   // highest still available
    if (sel_idx < 0) sel_idx = 0;
    SendMessageA(cb, CB_SETCURSEL, sel_idx, 0);
}

// SINGLE source of truth for the clock-source combo.
//
// This used to be built in two places — PanelInit and PanelChannelModeChanged
// — with slightly different contents, and the second silently overwrote the
// first: renaming the entry in one left the other showing the old wording.
// Both callers now go through here. If you need to change what the combo
// contains, there is exactly one place to change it.
//
// It used to take the channel count the UI was heading for, because
// External was offered only in 4-ch mode and the combo had to react to a
// pending selection before Apply. The clock source no longer depends on the
// channel mode at all, so the argument went with the rule.
void SettingsPage::PanelPopulateClockCombo(HWND hDlg) {
    HWND cb = GetDlgItem(hDlg, IDC_CLOCK_COMBO);
    if (!cb) return;

    // External is offered on any device that has the register, in either
    // channel mode - a clock chain slaves the clock without carrying
    // digital audio, so the old 4-ch requirement was stricter than the
    // hardware. Whether it can be SELECTED depends on a signal being
    // present, which PanelClockSourceChanged enforces at the moment of
    // choosing; leaving the combo live keeps that a one-click retry once
    // the cable is in, rather than a control that greys itself out.
    const bool ext_ok = m_supports_multi_clock;

    SendMessageA(cb, CB_RESETCONTENT, 0, 0);
    int idx_int = (int)SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_A("Internal"));
    SendMessageA(cb, CB_SETITEMDATA, idx_int, (LPARAM)0);
    int idx_ext = (int)SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)EmuLoc_A("External"));
    SendMessageA(cb, CB_SETITEMDATA, idx_ext, (LPARAM)1);

    // Both entries are always listed; the enable state does the gating, so a
    // greyed combo still shows what the choice would have been. Selection
    // falls back to Internal when External is not meaningful, so the combo
    // never displays a source the device will not be using.
    SendMessageA(cb, CB_SETCURSEL,
                 (ext_ok && m_clock_source == 1) ? idx_ext : idx_int, 0);
    EnableWindow(cb, ext_ok ? TRUE : FALSE);
}

// SINGLE place that computes the enable state of the device-specific
// controls, so a third scattered copy cannot drift out of step.
//
// Both depend on the SELECTED channel mode, not the committed one, so the UI
// reacts before Apply:
//
//   Headphones (0204)   - "Aux 3/4" needs four channels streaming; with two,
//                         nothing feeds the Aux bus and choosing it is
//                         guaranteed silence.
//   S/PDIF format (0404) - the S/PDIF output only carries audio in 4-channel
//                         mode (channels 3-4 ARE the S/PDIF pair), so the
//                         format is moot otherwise.
//
// Where a control is disabled its selection is snapped back to the safe
// entry, so a greyed combo never displays something the device will not do.
void SettingsPage::PanelUpdateDeviceControlEnables(HWND hDlg) {
    // The "only in four-channel mode" halves of these two rules are the
    // contract's (EmuHpSourceApplies / EmuSpdifFormatApplies), so the Qt
    // panel greys the same controls at the same moments. The capability
    // half is this instance's own, resolved at bind time.
    const int channels = PanelSelectedChannels(hDlg);
    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(m_pid);

    HWND hp_cb  = GetDlgItem(hDlg, IDC_HPSRC_COMBO);
    HWND hp_lbl = GetDlgItem(hDlg, IDC_HPSRC_LABEL);
    if (hp_cb) {
        const BOOL on = EmuHpSourceApplies(caps, channels) ? TRUE : FALSE;
        if (!on) SendMessageA(hp_cb, CB_SETCURSEL, 0, 0);   // Main Out 1/2
        EnableWindow(hp_cb, on);
        if (hp_lbl) EnableWindow(hp_lbl, on);
    }

    HWND sf_cb  = GetDlgItem(hDlg, IDC_SPDIFFMT_COMBO);
    HWND sf_lbl = GetDlgItem(hDlg, IDC_SPDIFFMT_LABEL);
    if (sf_cb) {
        const BOOL on = EmuSpdifFormatApplies(caps, channels) ? TRUE : FALSE;
        if (!on) SendMessageA(sf_cb, CB_SETCURSEL, 0, 0);   // S/PDIF
        EnableWindow(sf_cb, on);
        if (sf_lbl) EnableWindow(sf_lbl, on);
    }
}

void SettingsPage::PanelChannelModeChanged(HWND hDlg) {
    // Aux 3/4 is only meaningful with four channels streaming — re-gate the
    // Headphones combo first, so switching 4->2 snaps it back to Main Out
    // 1/2 even if we bail out of this function early below.
    PanelUpdateDeviceControlEnables(hDlg);

    // Read selected channel mode from combo.
    HWND ch_combo = GetDlgItem(hDlg, IDC_CHMODE_COMBO);
    int  ch_idx   = (int)SendMessageA(ch_combo, CB_GETCURSEL, 0, 0);
    if (ch_idx == CB_ERR) return;
    int new_n_out = (int)SendMessageA(ch_combo, CB_GETITEMDATA, ch_idx, 0);
    if (new_n_out != 2 && new_n_out != 4) return;

    // Don't commit to m_out_channels yet (PanelOnOK does that). But for
    // UI purposes we need to know the *intended* mode so we can rebuild
    // the rate dropdown to match. Use a local rather than touching the
    // member, so Cancel still leaves m_out_channels alone.
    int intended_out = new_n_out;

    // Rebuild the rate dropdown for the intended mode, preserving what the
    // combo currently shows (not the committed m_sampleRate — the user may
    // have changed it without applying yet).
    HWND rate_combo   = GetDlgItem(hDlg, IDC_RATE_COMBO);
    int  cur_rate_idx = (int)SendMessageA(rate_combo, CB_GETCURSEL, 0, 0);
    int  cur_rate     = (cur_rate_idx != CB_ERR)
                      ? (int)SendMessageA(rate_combo, CB_GETITEMDATA, cur_rate_idx, 0)
                      : (int)m_sampleRate;
    PanelPopulateRateCombo(hDlg, intended_out, cur_rate);

    // Cascade: rate may have changed, so buffer combo and latency display
    // both need refreshing. PanelRateChanged covers both + USB-poll greying.
    PanelRateChanged(hDlg);

    // Live UI reaction: rebuild through the shared helper so the pending
    // channel mode is reflected before Apply.
    PanelPopulateClockCombo(hDlg);

    // S/PDIF status row enable rules also change with the live channel mode.
    PanelRefreshSpdifStatus(hDlg);
}

void SettingsPage::PanelRefreshLatency(HWND hDlg) {
    // Read all four contributors directly from the panel state so this
    // helper works for any change-event source (rate / buffer / URB depth /
    // asymmetric checkbox).
    HWND rate_combo = GetDlgItem(hDlg, IDC_RATE_COMBO);
    HWND buf_combo  = GetDlgItem(hDlg, IDC_BUFFER_COMBO);
    HWND urb_combo  = GetDlgItem(hDlg, IDC_URB_COMBO);

    int rate_idx = (int)SendMessageA(rate_combo, CB_GETCURSEL, 0, 0);
    int buf_idx  = (int)SendMessageA(buf_combo,  CB_GETCURSEL, 0, 0);
    int urb_idx  = (int)SendMessageA(urb_combo,  CB_GETCURSEL, 0, 0);
    if (rate_idx == CB_ERR || buf_idx == CB_ERR || urb_idx == CB_ERR) return;

    int rate         = (int)SendMessageA(rate_combo, CB_GETITEMDATA, rate_idx, 0);
    int buf_frames   = (int)SendMessageA(buf_combo,  CB_GETITEMDATA, buf_idx,  0);
    int urbs         = (int)SendMessageA(urb_combo,  CB_GETITEMDATA, urb_idx,  0);
    if (rate <= 0 || buf_frames <= 0 || urbs <= 0) return;

    // Pipeline depth: each URB carries 1 ms of audio, so pipeline frames =
    // urbs × rate / 1000. The figures themselves are the contract's
    // (EmuHwLatencyFrames) - the SAME function getLatencies() uses, so the
    // page cannot show a host something the driver does not report.
    long pipeline_frames = (long)urbs * rate / 1000;
    long out_frames      = 0;
    long in_frames       = 0;
    // The poll radio as shown: PanelRateChanged has already forced it to
    // 0.5 ms where the rate and channels leave no 1 ms alt.
    const int alts_1ms = EmuStreamsOn1msAlts(
        IsDlgButtonChecked(hDlg, IDC_POLL_1MS) == BST_CHECKED,
        rate, PanelSelectedChannels(hDlg));
    EmuHwLatencyFrames(m_pid, rate, alts_1ms, LoadLatencyCal(rate, alts_1ms),
                       (long)buf_frames, pipeline_frames, &in_frames, &out_frames);

    // AN AGGREGATE shows what its endpoint reports to a host
    // (EmuAggregateLatency, the shared library's - the Devices row's rule
    // too) at the values on this page - the URB depth and the poll included,
    // which the hub opens every member with. This used to keep its own copy
    // of the pre-2026-10-22 rule (3 / 4 buffers + pipe) and disagreed with
    // the Devices row and with getLatencies by several milliseconds. The
    // members are found by enumerating the boxes (NULL lookup).
    if (m_is_aggregate) {
        EmuAggregateLatency(m_display_name, rate, (long)buf_frames, urbs,
                            EmuStreamsOn1msAlts(
                                IsDlgButtonChecked(hDlg, IDC_POLL_1MS) == BST_CHECKED,
                                rate, 2),
                            NULL, NULL, &in_frames, &out_frames);
    }

    char buf[64];
    snprintf(buf, sizeof(buf), "%ld frames (%.2f ms)",
             out_frames, (double)out_frames * 1000.0 / rate);
    SetDlgItemTextA(hDlg, IDC_OUT_LATENCY_VALUE, buf);
    snprintf(buf, sizeof(buf), "%ld frames (%.2f ms)",
             in_frames, (double)in_frames * 1000.0 / rate);
    SetDlgItemTextA(hDlg, IDC_IN_LATENCY_VALUE,  buf);
}

void SettingsPage::PanelRefreshDynamic(HWND hDlg) {
    HWND rate_combo = GetDlgItem(hDlg, IDC_RATE_COMBO);
    HWND buf_combo  = GetDlgItem(hDlg, IDC_BUFFER_COMBO);
    if (!rate_combo || !buf_combo) return;

    // Status - from the device's shared block, which every process that
    // streams the box publishes to (the page itself streams nothing).
    LONG g_streaming = InterlockedCompareExchange(&m_shared->streaming, 0, 0);
    LONG g_bufs      = InterlockedCompareExchange(&m_shared->buffers_created, 0, 0);
    LONG g_lost      = InterlockedCompareExchange(&m_shared->device_lost, 0, 0);
    LONG g_capfb     = InterlockedCompareExchange(&m_shared->capture_fallback, 0, 0);
    bool any_streaming = (g_streaming != 0);
    bool any_bufs      = (g_bufs != 0);
    // device_lost is only cleared by a successful start(), so after a replug
    // it stays set until something opens a stream — and the panel maps this
    // block READ-ONLY, so it cannot clear it either. Rather than keep
    // asserting the device is gone when it is plainly back, say what is
    // actually true: it went away, and it needs reopening to resume.
    //
    // Presence must be checked for THIS device, not "any E-mu on the
    // machine" — EngineDetectDevicePid() answers the latter and would call
    // an unplugged Tracker Pre "present" because a 0204 is attached. Only
    // enumerate when device_lost is set, which is rare, so the 250 ms tick
    // stays cheap.
    bool present = false;
    if (g_lost) {
        EmusbkDeviceInfo devs[16];
        int n = (int)_countof(devs);
        if (EngineEnumerateDevices(devs, &n) == 0) {
            for (int i = 0; i < n; i++) {
                if (_wcsicmp(devs[i].instance_id, m_instance_id) == 0) { present = true; break; }
            }
        }
    }
    const char* status = (g_lost && !present) ? "Device disconnected (replug + restart host)"
                       :  g_lost              ? "Was disconnected - reopen in your host to resume"
                       : (any_streaming && g_capfb)
                                               ? "Playing only - capture held by another app"
                       :  any_streaming        ? "Streaming"
                       :  any_bufs             ? "Stopped (buffers created)"
                       :                         "Idle";
    // Avoid setting text when it hasn't changed — SetDlgItemText always
    // invalidates the control and triggers a repaint even for no-op
    // updates, which is visible as flicker on static controls being
    // refreshed on every 250 ms tick.
    char cur_text[96];
    GetDlgItemTextA(hDlg, IDC_STATUS_VALUE, cur_text, (int)sizeof(cur_text));
    if (strcmp(cur_text, status) != 0) {
        SetDlgItemTextA(hDlg, IDC_STATUS_VALUE, status);
    }

    // Dropout counter — total URB errors observed across this driver session.
    LONG dropouts = InterlockedCompareExchange(&m_shared->dropout_count, 0, 0);
    char gbuf[32];
    snprintf(gbuf, sizeof(gbuf), "%ld", (long)dropouts);
    GetDlgItemTextA(hDlg, IDC_DROPOUT_VALUE, cur_text, (int)sizeof(cur_text));
    if (strcmp(cur_text, gbuf) != 0) {
        SetDlgItemTextA(hDlg, IDC_DROPOUT_VALUE, gbuf);
    }

    // Lock only the controls that the host has explicitly committed to
    // via ASIO API calls. Everything else is panel-only and stays
    // editable per its capability gate.
    //
    //   Rate combo   - host calls setSampleRate; m_sampleRate / live
    //                  shared rate becomes authoritative as soon as
    //                  start() runs. Lock + snap when streaming.
    //   Buffer combo - host picks via createBuffers; locked + snapped
    //                  the moment buffers exist (createBuffers
    //                  precedes start, so this is a superset of
    //                  streaming).
    //   Others       - channels, clock source, USB poll, URB depth:
    //                  always editable (an Apply reaches a DAW playing
    //                  the box through its driver's settings watch).
    LONG live_rate    = EmuReadRate(InterlockedCompareExchange(&m_shared->sample_rate, 0, 0));
    LONG live_frames  = EmuReadBufferFrames(InterlockedCompareExchange(&m_shared->buffer_frames, 0, 0));
    LONG g_buf_ovr    = InterlockedCompareExchange(&m_shared->host_overrode_buffer, 0, 0);
    bool rate_locked  = any_streaming;
    // Buffer is locked only when the host actively overrode our preferred
    // size (passed something different to createBuffers) AND the user
    // hasn't enabled Force. Read the Force state from the LIVE checkbox
    // (not m_force_buffer_size) so the user sees the dropdown un-grey
    // immediately when they tick the box, before clicking OK.
    bool force_live   = (IsDlgButtonChecked(hDlg, IDC_BUFFER_FORCE) == BST_CHECKED);
    bool buf_locked   = (g_buf_ovr != 0) && !force_live;

    // Everything below is frozen while the user has a dropdown open.
    //
    // This is the half of the browse problem the WM_COMMAND guard does
    // not cover. The block below both READS live combo state - and while
    // a list is dropped, CB_GETCURSEL returns the item under the cursor,
    // not the committed one - and WRITES it back via CB_SETCURSEL to
    // snap. Left running on the 250 ms tick, merely moving through the
    // rate list re-derived the buffer choices, the asymmetric-RT tick and
    // greying, the USB-poll radios and the clock combo four times a
    // second, and the snap could pull the highlight out from under the
    // user mid-browse. CBN_CLOSEUP applies it all once, on commit.
    if (m_combo_open_ctrl != 0) return;

    // Rate combo — THE ONE WRITER of what it shows, by who owns the rate
    // (CLAUDE1.md, "Who owns the rate"). Asked afresh every tick from the
    // owner's own source of truth, so nothing is cached to go stale:
    //
    //   streaming          -> the engine: the live rate (unless "Manual")
    //   External, locked   -> the source: the detected rate
    //   External, unlocked -> NOBODY. The box still runs what it was last
    //                         sent, and that is what the combo shows; the
    //                         store is the user's Internal rate and must
    //                         not be dragged in here
    //   Internal           -> the user: the STORE - unless they are picking
    //                         one right now (m_rate_picked)
    //
    // NOT m_sampleRate: the page runs no watcher, so it sits at whatever
    // the page opened with, for ever. The one S/PDIF
    // reading (PanelSpdifReading) is the same one the status row shows.
    //
    // If the snap actually changes the selection, the buffer combo is now
    // stale (its entries are URB-aligned for the OLD rate; e.g. moving
    // 44100 -> 48000 changes the per-rate choice list from {44,88,176,
    // 352,...} to {48,96,192,384,...}). Rebuild it for the new rate via
    // PanelRateChanged so the subsequent buffer-snap can find the live
    // frame count.
    // "Manual" (right of the rate combo) is the deliberate override for the
    // streaming lock, the same shape as the buffer group's "Force". While
    // it is ticked the live snap below must NOT run: it would drag the
    // selection back to the engine's rate every 250 ms, under the user's
    // cursor, which is the one thing the override exists to prevent.
    const bool rate_manual =
        (IsDlgButtonChecked(hDlg, IDC_RATE_MANUAL) == BST_CHECKED);

    bool rate_changed   = false;
    int  snap_target_hz = 0;
    if (rate_locked) {
        if (!rate_manual && live_rate > 0) snap_target_hz = (int)live_rate;
    } else if (m_supports_multi_clock && m_clock_source == 1) {
        unsigned sp_hz = 0;
        int      sp_lk = 0;
        if (PanelSpdifReading(&sp_hz, &sp_lk) && sp_lk && sp_hz != 0) {
            snap_target_hz = (int)sp_hz;
        }
    } else if (!m_rate_picked) {
        snap_target_hz = StoredSampleRateHz();
    }
    if (snap_target_hz > 0) {
        int n_items = (int)SendMessageA(rate_combo, CB_GETCOUNT, 0, 0);
        for (int i = 0; i < n_items; i++) {
            if ((int)SendMessageA(rate_combo, CB_GETITEMDATA, i, 0) == snap_target_hz) {
                if ((int)SendMessageA(rate_combo, CB_GETCURSEL, 0, 0) != i) {
                    SendMessageA(rate_combo, CB_SETCURSEL, i, 0);
                    rate_changed = true;
                }
                break;
            }
        }
    }
    // The checkbox is only meaningful while the engine owns the rate, so it
    // is enabled exactly when the combo would otherwise be greyed. It is
    // also cleared as soon as streaming stops: leaving it ticked would
    // carry an override into a state that has nothing to override, and the
    // next stream would start already unlocked without the user asking.
    HWND rate_manual_chk = GetDlgItem(hDlg, IDC_RATE_MANUAL);
    if (rate_manual_chk) {
        EnableWindow(rate_manual_chk, rate_locked ? TRUE : FALSE);
        if (!rate_locked && rate_manual) {
            CheckDlgButton(hDlg, IDC_RATE_MANUAL, BST_UNCHECKED);
        }
    }
    EnableWindow(rate_combo, (rate_locked && !rate_manual) ? FALSE : TRUE);
    if (rate_changed) {
        // Rebuilds buffer combo for new rate, fixes USB-poll greying,
        // refreshes latency display.
        PanelRateChanged(hDlg);
    }

    // Buffer combo — snap to host's chosen buffer size while buffers exist.
    bool buf_changed = false;
    if (buf_locked && live_frames > 0) {
        int n_items = (int)SendMessageA(buf_combo, CB_GETCOUNT, 0, 0);
        for (int i = 0; i < n_items; i++) {
            if ((int)SendMessageA(buf_combo, CB_GETITEMDATA, i, 0) == (int)live_frames) {
                if ((int)SendMessageA(buf_combo, CB_GETCURSEL, 0, 0) != i) {
                    SendMessageA(buf_combo, CB_SETCURSEL, i, 0);
                    buf_changed = true;
                }
                break;
            }
        }
    }
    EnableWindow(buf_combo, buf_locked ? FALSE : TRUE);
    if (buf_changed) {
        // Snap moved buffer combo to a different selection than what
        // PanelRateChanged left it at (or panel-init defaulted to). The
        // displayed latency is computed from the combo state, so refresh
        // it now to keep the panel agreeing with what getLatencies()
        // returns to the host.
        PanelRefreshLatency(hDlg);
    }

    // An aggregate's live state comes from its endpoint, not a device.
    if (m_is_aggregate) AggregateRefreshLiveState();

    // Channel mode — capability-gated by m_supports_4ch_out only.
    HWND ch_combo = GetDlgItem(hDlg, IDC_CHMODE_COMBO);
    if (ch_combo) EnableWindow(ch_combo, m_supports_4ch_out ? TRUE : FALSE);

    // Clock source — gated on the device having the register, and nothing
    // else. The 4-ch requirement is gone: External is about the CLOCK, and
    // a device slaved in 2-channel mode is exactly how a chain works.
    //
    // ...and on no aggregate clocking it (hardware sync, owner 2026-10-20):
    // then the hub sets it, the combo SHOWS what was sent, and the tooltip
    // says whose it is. One control, one writer.
    HWND clock_combo = GetDlgItem(hDlg, IDC_CLOCK_COMBO);
    wchar_t managed_by[80];
    const int clock_managed = ClockManagedBy(managed_by, _countof(managed_by));
    bool clock_combo_enabled = m_supports_multi_clock && !clock_managed;
    if (clock_combo) EnableWindow(clock_combo, clock_combo_enabled ? TRUE : FALSE);
    if (clock_managed != m_clock_managed_shown) {
        m_clock_managed_shown = clock_managed;
        if (clock_managed) {
            char tip[400];
            snprintf(tip, sizeof(tip),
                     "Set by the aggregate \"%ls\" (hardware sync).\r\n\r\n"
                     "Its master stays on Internal - it is the clock - and every other "
                     "0404 in it goes to External once the master's signal is on its "
                     "S/PDIF input. This box gets its own setting back when it leaves "
                     "the aggregate or the aggregate is set to the software clock.",
                     managed_by);
            SetTooltipText(hDlg, IDC_CLOCK_LABEL, tip);
            SetTooltipText(hDlg, IDC_CLOCK_COMBO, tip);
        } else {
            SetTooltipText(hDlg, IDC_CLOCK_LABEL, kTipClock);
            SetTooltipText(hDlg, IDC_CLOCK_COMBO, kTipClock);
        }
    }

    // ...and SNAP its selection to the clock the box is actually on.
    //
    // The clock source can change without the user touching this combo:
    // the hub service's signal-lost guard puts the STORE back to Internal
    // when the digital input disappears (and refuses a stored External with
    // no signal), from its own process, with no UI involved. So the page
    // adopts the stored value every tick. Without it the combo went on
    // displaying "External" while the device ran on its crystal - exactly
    // what PanelPopulateClockCombo promises never happens ("the combo never
    // displays a source the device will not be using"). In the DLL a
    // watcher in the same process updated m_clock_source; the page has
    // none (fixed 2026-11-02, panel 1.0.3.113).
    //
    // It cannot fight the user: a pick in the combo is saved to the store
    // at once (PanelClockSourceChanged), so the two agree; and everything
    // from the m_combo_open_ctrl guard above only runs while no list is
    // dropped. Cancel's snapshot moves with it - the service's correction is
    // not the user's change, and Cancel must not write External back.
    //
    // A box an aggregate clocks shows what the HUB sent it, not the
    // stored choice, which is not in force.
    if (clock_combo && !clock_managed && m_supports_multi_clock) {
        const int stored = EmuBoxSetClock(m_settings_subkey, m_clock_source, 1);
        if (stored != m_clock_source) {
            m_clock_source            = stored;
            m_panel_snap_clock_source = stored;
            // A NEW OWNER for the rate, as when the user changes the combo
            // (PanelClockSourceChanged): the rate combo shows the new
            // owner's rate from here, and the source's rate it may have been
            // showing is never saved as the user's.
            m_rate_picked             = false;
        }
    }
    if (clock_combo) {
        int shown = m_clock_source;
        if (clock_managed) {
            EmusbkBoxStatusRow row;
            if (EmusbkBoxStatusRead(EmuFnv1aHashW(m_instance_id), &row) &&
                (row.clock_sent == 0 || row.clock_sent == 1)) {
                shown = row.clock_sent;
            }
        }
        int want = -1;
        int n = (int)SendMessageA(clock_combo, CB_GETCOUNT, 0, 0);
        for (int i = 0; i < n; i++) {
            if ((int)SendMessageA(clock_combo, CB_GETITEMDATA, i, 0) == shown) {
                want = i;
                break;
            }
        }
        if (want >= 0 &&
            (int)SendMessageA(clock_combo, CB_GETCURSEL, 0, 0) != want) {
            SendMessageA(clock_combo, CB_SETCURSEL, want, 0);
        }
    }
    // Same tick, same rule, one helper — keeps Headphones and S/PDIF format
    // in step with the live channel selection however it got changed.
    PanelUpdateDeviceControlEnables(hDlg);

    // Live-update the S/PDIF status label + the auto-sync checkbox and the
    // rate combo's lock greying every tick. Cheap (a read of the hub
    // service's box status block, no IOCTL) and lets the user see lock
    // state change without closing/reopening the panel.
    PanelRefreshSpdifStatus(hDlg);

    // USB poll radios — capability-gated by !ForcesHs3 of the (rate ×
    // channels) combo currently selected. Stay editable while streaming
    // (changing them just triggers a reset).
    int   shown_rate_idx = (int)SendMessageA(rate_combo, CB_GETCURSEL, 0, 0);
    int   shown_rate     = shown_rate_idx != CB_ERR
                         ? (int)SendMessageA(rate_combo, CB_GETITEMDATA, shown_rate_idx, 0)
                         : (int)m_sampleRate;
    bool  hs3_forced     = ForcesHs3(shown_rate, PanelSelectedChannels(hDlg));
    HWND  poll_05        = GetDlgItem(hDlg, IDC_POLL_05MS);
    HWND  poll_1         = GetDlgItem(hDlg, IDC_POLL_1MS);

    // THE DUPLEX OVERRIDE, SHOWN AS IT RUNS. The contract's rule plays
    // the 0204 on the 1 ms alt at a fractional rate while the box also
    // captures, whatever the stored mode says (EmuPlaybackPrefer1ms).
    // While that is live - the hub's pump on this box with a capture row
    // wanted on it - the radios show 1 ms and are greyed. The stored setting is untouched
    // (PanelOnOK skips the radios meanwhile) and comes back the moment
    // duplex ends. Any other device, rate or state: the radios are the
    // setting, as before.
    // (The page streams nothing itself, so only the hub's pump can be
    // running that duplex.)
    int live_override = 0;
    if (EmuHs3StallsCapture(m_pid, shown_rate)) {
        {
            // ON THE HEAP, not the stack. EmusbkHubStatus is some ten
            // kilobytes (the per-destination rows), and this function is
            // the dialog's 250 ms tick: one local took its frame over the
            // analyser's 16 KB line (C6262, found 2026-09-15). A branch
            // that is only reached on one model at a fractional rate can
            // afford an allocation; every tick cannot afford the frame.
            wchar_t hk[32];
            _snwprintf_s(hk, _countof(hk), _TRUNCATE, EMUSBK_HW_KEY_FMT_W,
                         EmuFnv1aHashW(m_instance_id));
            //
            // FROM THE HUB'S STATUS BLOCK, not EmusbkHubGetStatus: this page
            // runs in the panel's process, never the hub's, and GetStatus
            // answers for the calling process - an empty status, so the
            // override never showed (2026-10-31). Whether a capture
            // is wanted on the box is the hub's answer too (duplex_keys):
            // the question needs the hub's device list.
            EmusbkHubStatus* hs = (EmusbkHubStatus*)calloc(1, sizeof(*hs));
            if (hs) {
                hs->struct_size = sizeof(*hs);
                if (EmusbkHubStatusBlockRead(hs, NULL, NULL)) {
                    const int hub_plays_it = hs->running && hs->pump_running &&
                                             (_wcsicmp(hs->dest_hw_key, hk) == 0 ||
                                              wcsstr(hs->dest_all_keys, hk) != NULL);
                    if (hub_plays_it && wcsstr(hs->duplex_keys, hk) != NULL) live_override = 1;
                }
                free(hs);
            }
        }
    }
    if (live_override) {
        CheckRadioButton(hDlg, IDC_POLL_05MS, IDC_POLL_1MS, IDC_POLL_1MS);
        if (poll_05) EnableWindow(poll_05, FALSE);
        if (poll_1)  EnableWindow(poll_1,  FALSE);
        m_poll_override_shown = true;
    } else {
        if (m_poll_override_shown) {
            // Back to the setting, once - not every tick, which would
            // undo a click the user has not applied yet.
            CheckRadioButton(hDlg, IDC_POLL_05MS, IDC_POLL_1MS,
                             m_usb_poll_mode_us == kPollUs1 ? IDC_POLL_1MS : IDC_POLL_05MS);
            m_poll_override_shown = false;
        }
        if (poll_05) EnableWindow(poll_05, hs3_forced ? FALSE : TRUE);
        if (poll_1)  EnableWindow(poll_1,  hs3_forced ? FALSE : TRUE);
    }

    // URB depth — always editable. Asymmetric RT — only at the 44.1 kHz
    // family, where the fractional frames-per-microframe makes iso packet
    // sizes alternate; at 48 / 96 / 192 there is nothing for it to do, so
    // it is unticked (PanelRateChanged) and greyed here rather than left
    // clickable with no effect.
    HWND urb_combo = GetDlgItem(hDlg, IDC_URB_COMBO);
    if (urb_combo) EnableWindow(urb_combo, TRUE);

    // Apply button enable state — lives on the MAIN dialog (the parent of
    // this device-page child), not on this page. GetParent(hDlg) gets us
    // the main IDD_SETPAGE hwnd. Apply is enabled iff the panel is dirty.
    HWND main_dlg = GetParent(hDlg);
    if (main_dlg) {
        HWND apply_btn = GetDlgItem(main_dlg, IDC_APPLY);
        if (apply_btn) EnableWindow(apply_btn, m_panel_dirty ? TRUE : FALSE);
    }
}

void SettingsPage::AddTooltip(HWND hDlg, int control_id, const char* text) {
    if (!m_tooltip_hwnd) return;
    HWND control = GetDlgItem(hDlg, control_id);
    if (!control) return;

    // Register BOTH forms, always.
    //
    // A disabled control never sees the mouse, so a TTF_IDISHWND tool on it
    // is silent — exactly backwards, since a greyed control is the one a
    // user most needs explained. A RECT tool on the dialog covers that case,
    // because the dialog is enabled and does get the mouse.
    //
    // Adding both is not redundant, it removes a whole class of bug: only
    // one can ever fire (an enabled child swallows the mouse; a disabled one
    // passes it to the parent), and it means this helper does not care about
    // the control's state at call time NOR about controls that toggle
    // enabled at runtime — the Headphones combo does exactly that when the
    // channel mode changes.
    //
    // The rect is in dialog CLIENT coordinates, captured once. Fine here
    // because this page's layout is static; a control that moved at runtime
    // would leave its tip behind.
    TOOLINFOA ti = { 0 };
    ti.cbSize   = sizeof(TOOLINFOA);
    ti.uFlags   = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd     = hDlg;
    ti.uId      = (UINT_PTR)control;
    ti.lpszText = (LPSTR)text;
    SendMessageA(m_tooltip_hwnd, TTM_ADDTOOLA, 0, (LPARAM)&ti);

    RECT rc;
    GetWindowRect(control, &rc);
    MapWindowPoints(NULL, hDlg, (LPPOINT)&rc, 2);
    TOOLINFOA tr = { 0 };
    tr.cbSize   = sizeof(TOOLINFOA);
    tr.uFlags   = TTF_SUBCLASS;              // NOT TTF_IDISHWND — rect tool
    tr.hwnd     = hDlg;
    tr.uId      = (UINT_PTR)control_id;      // unique per control on this page
    tr.rect     = rc;
    tr.lpszText = (LPSTR)text;
    SendMessageA(m_tooltip_hwnd, TTM_ADDTOOLA, 0, (LPARAM)&tr);
}

void SettingsPage::SetTooltipText(HWND hDlg, int control_id, const char* text) {
    if (!m_tooltip_hwnd) return;
    HWND control = GetDlgItem(hDlg, control_id);
    if (!control) return;
    TOOLINFOA ti = { 0 };
    ti.cbSize   = sizeof(TOOLINFOA);
    ti.hwnd     = hDlg;
    ti.uId      = (UINT_PTR)control;
    ti.lpszText = (LPSTR)text;
    SendMessageA(m_tooltip_hwnd, TTM_UPDATETIPTEXTA, 0, (LPARAM)&ti);
    ti.uId      = (UINT_PTR)control_id;
    SendMessageA(m_tooltip_hwnd, TTM_UPDATETIPTEXTA, 0, (LPARAM)&ti);
}

int SettingsPage::ClockManagedBy(wchar_t* agg, size_t cch) const {
    if (agg && cch) agg[0] = L'\0';
    if (!m_supports_multi_clock || !m_instance_id[0]) return 0;
    wchar_t key[40];
    swprintf(key, _countof(key), EMUSBK_HW_KEY_FMT_W, EmuFnv1aHashW(m_instance_id));
    return EmuAggregateClockManaged(key, agg, cch);
}

void SettingsPage::PanelOnOK(HWND hDlg) {
    bool need_reset = false;

    // Channel mode (master setting). Apply BEFORE rate so that if the user
    // switched 4-ch→2-ch and the rate dropdown then offered 192k, accepting
    // both choices works in order. m_out_channels gates canSampleRate.
    HWND ch_combo = GetDlgItem(hDlg, IDC_CHMODE_COMBO);
    int ch_idx = m_is_aggregate ? CB_ERR
                                : (int)SendMessageA(ch_combo, CB_GETCURSEL, 0, 0);
    if (ch_idx != CB_ERR) {
        int new_n_out = (int)SendMessageA(ch_combo, CB_GETITEMDATA, ch_idx, 0);
        if ((new_n_out == 2 || new_n_out == 4) && new_n_out != m_out_channels) {
            // Validate against device capability — defensive, since the
            // dropdown should already only contain valid options for the
            // detected device.
            if (new_n_out == 4 && !m_supports_4ch_out) new_n_out = 2;
            m_out_channels = new_n_out;
            // Input count tracks output count on devices where capture
            // also exposes 4 channels (the 0404). Other devices keep
            // their input pinned at 2 regardless of output mode.
            m_in_channels = (m_supports_4ch_in && m_out_channels >= 4) ? 4 : 2;
            SaveOutputChannels(new_n_out);
            need_reset  = true;
        }
    }

    // Sample rate. Changing this while a DAW streams the box needs the host
    // to stop+restart: the page saves it, and the DAW's driver asks its
    // host to reset through its settings watch - disposeBuffers, re-query
    // getSampleRate, re-create buffers at the new rate. Some hosts (a DAW
    // with a project loaded) will then call setSampleRate(project_rate)
    // back to override.
    //
    // WHO OWNS THE RATE decides what Apply does with it (CLAUDE1.md, "Who
    // owns the rate"), judged by the clock the user is leaving the page on:
    //   Internal - the store is the user's rate: save it. The service
    //              applies it to an idle box; a stream re-opens at it.
    //   External - the store is NOT touched (it is the Internal rate). While
    //              not locked the combo is editable, and Apply is ONE
    //              attempt to win lock at the chosen rate (sent below, after
    //              the clock itself is committed). Locked, the combo is
    //              greyed and there is nothing to apply.
    HWND rate_combo = GetDlgItem(hDlg, IDC_RATE_COMBO);
    const bool rate_editable = IsWindowEnabled(rate_combo) != FALSE;
    // m_clock_source IS the page's selection: the clock combo commits live
    // (PanelClockSourceChanged), and the refresh snaps it back to this.
    const bool leaving_external = m_supports_multi_clock && m_clock_source == 1;
    int oneshot_hz = 0;
    int rate_idx = (int)SendMessageA(rate_combo, CB_GETCURSEL, 0, 0);
    if (rate_idx != CB_ERR) {
        int new_rate = (int)SendMessageA(rate_combo, CB_GETITEMDATA, rate_idx, 0);
        // ONLY WHILE THE COMBO IS THE USER'S (enabled). Greyed, it shows
        // someone else's rate - a stream's, or the source's - and an Apply
        // made for another setting must not save that as the user's rate.
        if (new_rate > 0 && !leaving_external && rate_editable) {
            // Against the STORE, not m_sampleRate: on a page opened while
            // slaved, m_sampleRate is the source's rate, and picking that
            // same value for Internal must still be saved.
            if (new_rate != StoredSampleRateHz()) SaveSampleRate(new_rate);
            if (new_rate != (int)m_sampleRate) {
                m_sampleRate = (ASIOSampleRate)new_rate;
                need_reset   = true;
            }
        } else if (new_rate > 0 && rate_editable) {
            if (new_rate != (int)m_sampleRate) {
                m_sampleRate = (ASIOSampleRate)new_rate;
                need_reset   = true;
            }
            oneshot_hz = new_rate;
        }
    }
    m_rate_picked = false;               // committed: the owner's display resumes

    // Buffer size (in frames).
    HWND combo = GetDlgItem(hDlg, IDC_BUFFER_COMBO);
    int idx    = (int)SendMessageA(combo, CB_GETCURSEL, 0, 0);
    if (idx != CB_ERR) {
        int frames = (int)SendMessageA(combo, CB_GETITEMDATA, idx, 0);
        if (frames >= kMinBufferFrames && frames <= kMaxBufferFrames
            && frames != m_preferred_buffer_frames) {
            m_preferred_buffer_frames = frames;
            SavePreferredBufferFrames(frames);
            need_reset = true;
        }
    }

    // USB poll mode (only writable when not forced by rate × channels,
    // and not while the radios show the duplex override rather than the
    // setting - see PanelRefreshDynamic).
    if (!ForcesHs3((int)m_sampleRate, m_out_channels) && !m_poll_override_shown) {
        int new_us = (IsDlgButtonChecked(hDlg, IDC_POLL_1MS) == BST_CHECKED)
                   ? kPollUs1 : kPollUs05;
        if (new_us != m_usb_poll_mode_us) {
            m_usb_poll_mode_us = new_us;
            SaveUsbPollModeUs(new_us);
            need_reset = true;
        }
    }

    // URB depth.
    HWND urb_combo = GetDlgItem(hDlg, IDC_URB_COMBO);
    int urb_idx = (int)SendMessageA(urb_combo, CB_GETCURSEL, 0, 0);
    if (urb_idx != CB_ERR) {
        int n = (int)SendMessageA(urb_combo, CB_GETITEMDATA, urb_idx, 0);
        if (n >= 2 && n <= 32 && n != m_urbs_in_flight) {
            m_urbs_in_flight = n;
            SaveUrbsInFlight(n);
            need_reset = true;
        }
    }

    // Asymmetric round trip checkbox.
    // Force-buffer-size checkbox.
    bool new_force = (IsDlgButtonChecked(hDlg, IDC_BUFFER_FORCE) == BST_CHECKED);
    if (new_force != m_force_buffer_size) {
        m_force_buffer_size = new_force;
        SaveForceBufferSize(new_force);
        need_reset = true;
    }

    // Clock source. setClockSource() rejects S/PDIF on devices/modes
    // where it isn't allowed and is a no-op when the source already
    // matches m_clock_source — safe to call regardless.
    //
    // NOT for a box an aggregate clocks (hardware sync): the combo shows the
    // aggregate's choice, and storing it would make it the user's.
    HWND clock_combo = GetDlgItem(hDlg, IDC_CLOCK_COMBO);
    int clock_idx = (int)SendMessageA(clock_combo, CB_GETCURSEL, 0, 0);
    if (clock_idx != CB_ERR && !ClockManagedBy(NULL, 0)) {
        int src = (int)SendMessageA(clock_combo, CB_GETITEMDATA, clock_idx, 0);
        (void)setClockSource((long)src);
    }

    // S/PDIF auto-sync checkbox. Only meaningful when the device
    // supports multi-clock; otherwise the value is preserved in
    // registry but nothing acts on it.
    //
    // ONLY WHILE ENABLED. On Internal the box is greyed and shown unticked
    // (there is nothing to sync), but the stored value is the user's choice
    // FOR External and must survive a trip through Internal - reading the
    // displayed tick back would switch it off on every Apply.
    bool new_auto = (IsDlgButtonChecked(hDlg, IDC_AUTOSYNC_CHECK) == BST_CHECKED);
    if (IsWindowEnabled(GetDlgItem(hDlg, IDC_AUTOSYNC_CHECK)) &&
        new_auto != m_auto_sync_spdif) {
        m_auto_sync_spdif = new_auto;
        SaveAutoSyncSpdif(new_auto);
    }

    // THE BOX CONTROLS below are saved only: the hub service's box thread
    // sends the box each one within a quarter of a second of the change,
    // whatever plays it.

    // Analog soft limiter (0404). Independent of streaming — it gates the
    // preamps, not the data path — so it takes effect immediately rather
    // than waiting for a stream restart like the rate/buffer settings.
    if (m_supports_soft_limit) {
        bool new_sl = (IsDlgButtonChecked(hDlg, IDC_SOFTLIMIT) == BST_CHECKED);
        if (new_sl != m_soft_limit) {
            m_soft_limit = new_sl;
            SaveSoftLimit(new_sl);
        }
    }

    // Headphone source (0204) — routes the headphone jack to Main Out 1/2
    // or Aux 3/4. Applies immediately: it switches an internal mixer bus,
    // nothing to do with the stream, so there is no reason to defer it.
    if (m_supports_hp_source) {
        int sel = (int)SendMessageA(GetDlgItem(hDlg, IDC_HPSRC_COMBO),
                                    CB_GETCURSEL, 0, 0);
        // m_out_channels is already committed above, so this reflects the
        // mode the user is actually leaving the dialog in. Aux 3/4 with two
        // channels streaming would be silence, so force Main Out 1/2 — the
        // combo has already snapped back visually, this keeps the stored and
        // pushed value in step with it.
        if (m_out_channels < 4) sel = 0;
        if (sel != CB_ERR && sel != m_hp_source) {
            m_hp_source = sel;
            SaveHeadphoneSource(sel);
        }
    }

    // S/PDIF output format (0404).
    if (m_supports_spdif_fmt) {
        int sel = (int)SendMessageA(GetDlgItem(hDlg, IDC_SPDIFFMT_COMBO),
                                    CB_GETCURSEL, 0, 0);
        if (sel != CB_ERR && sel != m_spdif_format) {
            m_spdif_format = sel;
            SaveSpdifFormat(sel);
        }
    }

    // THE ONE-SHOT: Apply on External, not locked - one attempt to win lock
    // at the chosen rate. After the clock commit above, so a refused External
    // (no signal) has already put m_clock_source back to Internal and this
    // does nothing. Never the store; nothing retries; the S/PDIF row shows
    // whether it locked.
    if (oneshot_hz > 0 && m_clock_source == 1) PanelSendOneShot(oneshot_hz);

    // A DAW playing the box hears of a change that needs a reset through its
    // own driver's settings watch, which asks it to reset (suite split 5a):
    // the page has no host to ask.
    (void)need_reset;

    // Re-snapshot for the next Cancel-rollback boundary. Anything the
    // user changes after this Apply is what Cancel will roll back; the
    // changes we just committed are now the "saved" baseline.
    PanelSnapshotForRollback();
    // EVERY MEMBER GETS WHAT THIS PAGE JUST DECIDED. The aggregate's own
    // store is the master copy - this is the copy the members read when
    // the hub opens them.
    if (m_is_aggregate) AggregateFanOutSettings();

}

// =====================================================================
// Clock-source / S/PDIF panel handlers
// =====================================================================

// Called from WM_COMMAND when IDC_CLOCK_COMBO selection changes. We
// LIVE-commit m_clock_source to the store so the hub service's box thread
// (and a DAW's driver, through its settings watch) acts on it immediately -
// without this, switching to S/PDIF in the combo would visually grey/ungrey
// the auto-sync row but auto-sync would stay in "internal mode" until the
// user clicked Apply, and silently do nothing. Live commit matches the
// user's "no Apply needed for clock-source UI changes" expectation.
void SettingsPage::PanelClockSourceChanged(HWND hDlg) {
    HWND clock_combo = GetDlgItem(hDlg, IDC_CLOCK_COMBO);
    if (clock_combo) {
        int idx = (int)SendMessageA(clock_combo, CB_GETCURSEL, 0, 0);
        if (idx != CB_ERR) {
            int src = (int)SendMessageA(clock_combo, CB_GETITEMDATA, idx, 0);
            // Refuse External with no input: snap the selection straight
            // back, so the combo never shows a source the device is not on
            // and the S/PDIF row beside it already reads "no signal".
            //
            // DELIBERATELY SILENT. This first beeped, copying Sync-now's
            // idiom - but a beep is the one feedback this product cannot
            // rely on. MessageBeep goes to the Windows DEFAULT device,
            // which here may well be one of our own bridge endpoints, and
            // an endpoint that is not routed anywhere plays it to nothing.
            // Feedback that can be silent by construction is not feedback.
            //
            // PushClockSource would catch this case anyway, but silently
            // and one write later; refusing here keeps the registry and
            // the device register from taking a value they must not hold.
            if (src == 1 && !SpdifSignalPresent()) {
                for (int i = 0; i < 2; i++) {
                    if ((int)SendMessageA(clock_combo, CB_GETITEMDATA, i, 0) == 0) {
                        SendMessageA(clock_combo, CB_SETCURSEL, i, 0);
                        break;
                    }
                }
                PanelRefreshSpdifStatus(hDlg);
                return;
            }
            if (src != m_clock_source) {
                m_clock_source = src;
                // A NEW OWNER for the rate (CLAUDE1.md "Who owns the rate"):
                // the combo shows the new owner's rate from the next tick.
                // Without this, a rate showing the source's value when
                // leaving External would stay up on Internal and the next
                // Apply would save it as the user's Internal rate.
                m_rate_picked = false;
                SaveClockSource(src);
                // The device gets it from the hub service, which sends the
                // stored clock; PushClockSource keeps the store from ever
                // saying External without a signal.
                PushClockSource();
            }
        }
    }
    PanelRefreshSpdifStatus(hDlg);
    PanelRefreshLatency(hDlg);
}

// Called from WM_COMMAND when IDC_AUTOSYNC_CHECK toggles. Live-commits
// the new state to m_auto_sync_spdif + persists it, and the hub service's
// box thread follows from the store, so toggling the box has immediate
// effect (no Apply needed). The user
// expects "I check this and the device starts following S/PDIF" — and
// since the actual auto-sync action is idempotent (re-issues the same
// SET_CUR if device is already locked at the right rate), there's no
// scary state to roll back if they Cancel later.
void SettingsPage::PanelAutoSyncToggled(HWND hDlg) {
    bool new_auto = (IsDlgButtonChecked(hDlg, IDC_AUTOSYNC_CHECK) == BST_CHECKED);
    if (new_auto != m_auto_sync_spdif) {
        m_auto_sync_spdif = new_auto;
        SaveAutoSyncSpdif(new_auto);
    }
    PanelRefreshSpdifStatus(hDlg);
}

// This page's reading of the S/PDIF input: the hub service's. ONE reading
// for everything on the page that depends on it - the status row and the
// rate combo - so the two can never describe different moments. 1 = *hz /
// *locked hold it; 0 = no reading at all.
//
// `locked` is DERIVED (EmuSpdifLocked): a signal, and the box's rate-id
// matching it. It says the RATES agree whichever clock is selected; only on
// External does that make the box slaved to the input.
int SettingsPage::PanelSpdifReading(unsigned* hz, int* locked) const {
    *hz     = 0;
    *locked = 0;
    return ServiceSpdifReading(hz, locked);
}

// The S/PDIF row in the Info group, the auto-sync checkbox, and the rate
// combo's S/PDIF greying - CLAUDE1.md, "Who owns the rate". Driven by the
// panel's 250 ms timer (PanelRefreshDynamic) and called immediately when the
// user changes a related control.
//
// There is no "Sync now" button any more: Apply on External, while not
// locked, is the one attempt at lock (PanelOnOK -> PanelSendOneShot).
void SettingsPage::PanelRefreshSpdifStatus(HWND hDlg) {
    HWND status_lbl = GetDlgItem(hDlg, IDC_SPDIF_STATUS);
    HWND auto_chk   = GetDlgItem(hDlg, IDC_AUTOSYNC_CHECK);
    HWND rate_combo = GetDlgItem(hDlg, IDC_RATE_COMBO);
    if (!status_lbl || !auto_chk || !rate_combo) return;

    const bool feature_active = m_supports_multi_clock;
    // m_clock_source IS the selection: the clock combo commits live
    // (PanelClockSourceChanged) and the refresh snaps it back to this.
    const bool external = feature_active && m_clock_source == 1;

    unsigned hz = 0;
    int      lk = 0;
    const int have = feature_active ? PanelSpdifReading(&hz, &lk) : 0;

    // VALUE ONLY — no "S/PDIF: " prefix. This is the right-hand half of an
    // Info-group row and the prefix is the static label next to it
    // (IDC_SPDIF_STATUS_LABEL). Re-adding it here would print it twice.
    char status_text[96];
    if (!feature_active) {
        snprintf(status_text, sizeof(status_text), "absent on this device");
    } else if (!have) {
        // Not "no signal": nobody could look, which is a different fact.
        // WHICH one matters: a fresh row that says "not read" means the
        // service is fine and the BOX is not answering (the hub backs such
        // a box off); no row at all means no service is publishing.
        EmusbkBoxStatusRow row;
        const bool row_live = m_instance_id[0] &&
            EmusbkBoxStatusRead(EmuFnv1aHashW(m_instance_id), &row);
        snprintf(status_text, sizeof(status_text), row_live
                 ? "unknown - the device is not answering"
                 : "unknown - hub service not running");
    } else if (hz == 0) {
        snprintf(status_text, sizeof(status_text), "no signal");
    } else if (external) {
        // Slaved: lock is a real statement about this box and the source
        // sharing one clock.
        snprintf(status_text, sizeof(status_text), "%u Hz (%s)", hz,
                 lk ? "locked" : "not locked");
    } else {
        // "LOCKED" IS RESERVED FOR EXTERNAL (owner, 2026-09-22). On its own
        // crystal this box is never synchronised to the input however
        // tidy the rates look - two crystals at one nominal rate drift by
        // parts per million, and a digital recording made here slips. So
        // on Internal the row says only whether the RATES agree. The Ext
        // LED goes steady on a match here too; it reports the receiver
        // recovering the bitstream, not which clock the box runs on.
        snprintf(status_text, sizeof(status_text), "%u Hz (Internal, rates %s)", hz,
                 lk ? "match" : "differ");
    }
    char prev[96];
    GetDlgItemTextA(hDlg, IDC_SPDIF_STATUS, prev, (int)sizeof(prev));
    if (strcmp(prev, status_text) != 0) {
        SetDlgItemTextA(hDlg, IDC_SPDIF_STATUS, status_text);
    }

    // AUTO-SYNC: only on External. On Internal there is nothing to sync, so
    // the box does not sit there ticked - greyed-but-ticked reads as "active,
    // you just cannot change it", which is the opposite of the truth.
    //
    // DISPLAY ONLY. The stored value is the user's preference FOR External
    // and survives a trip through Internal untouched; PanelOnOK refuses to
    // read this control back while it is disabled.
    EnableWindow(auto_chk, external ? TRUE : FALSE);
    const UINT want_tick = (external && m_auto_sync_spdif) ? BST_CHECKED : BST_UNCHECKED;
    if (IsDlgButtonChecked(hDlg, IDC_AUTOSYNC_CHECK) != want_tick) {
        CheckDlgButton(hDlg, IDC_AUTOSYNC_CHECK, want_tick);
    }

    // RATE COMBO: greyed while the SOURCE owns the rate - External AND
    // LOCKED, not External alone. Until the box locks it still runs the
    // rate it was last sent, and the usual reason it has not locked is that
    // that rate disagrees with the cable; greying the combo there would take
    // away the control that fixes it (pick the input's rate, Apply). What it
    // SHOWS in each state is PanelRefreshDynamic's snap - one writer.
    // (Streaming-lock disable from PanelRefreshDynamic still applies on top
    // — we only force toward FALSE here, never toward TRUE.)
    if (external && have && lk) {
        EnableWindow(rate_combo, FALSE);
    }
}
// ---- emusbk_asio.cpp lines 6190-6360: the exports, now the panel's entry points ----

// A box's page. The box must be enumerated now (the exports said "no device"
// and "no match" for one that is not); the tab carries `shown_name`, the
// name the panel shows for it (a rename), or its own when NULL / empty.
extern "C" int SettingsPageOpenBox(HWND parent, const wchar_t* instance_id,
                                   const wchar_t* shown_name) {
    if (!instance_id || !instance_id[0]) return 1;
    EmusbkDeviceInfo devs[16];
    int n_devs = (int)_countof(devs);
    if (EngineEnumerateDevices(devs, &n_devs) != 0) n_devs = 0;
    int found = 0;
    for (int i = 0; i < n_devs && !found; i++) {
        found = _wcsicmp(devs[i].instance_id, instance_id) == 0;
    }
    if (!found) return 1;

    SettingsPage* pg = new (std::nothrow) SettingsPage(instance_id);
    if (!pg) return 3;
    // The tab's label only: m_display_name means more than that solely on
    // an aggregate (m_is_aggregate), which this page is not.
    if (shown_name && shown_name[0]) {
        wcsncpy_s(pg->m_display_name, _countof(pg->m_display_name), shown_name, _TRUNCATE);
    }
    pg->m_panel_parent_hint = parent;
    const int rc = pg->RunSettingsDialog();
    delete pg;
    return rc;
}

// An AGGREGATE's page - the same page. NO DEVICE: constructed with no
// instance id, so nothing is bound to a member - no capability flags, no
// device path. That is what greys the hardware half (clock source, auto-sync,
// the S/PDIF format): those are one box's controls, and an aggregate is not
// a box. (An earlier attempt bound it to the clock master and edited that
// member's key instead of the aggregate's.)
extern "C" int SettingsPageOpenAggregate(HWND parent, const wchar_t* agg_name,
                                         const wchar_t* members_csv, unsigned int n_pairs) {
    if (!agg_name || !agg_name[0]) return 2;
    SettingsPage* pg = new (std::nothrow) SettingsPage(L"");
    if (!pg) return 3;
    pg->BindAsAggregate(agg_name, members_csv, (int)n_pairs);
    pg->m_panel_parent_hint = parent;
    const int rc = pg->RunSettingsDialog();
    delete pg;
    return rc;
}
