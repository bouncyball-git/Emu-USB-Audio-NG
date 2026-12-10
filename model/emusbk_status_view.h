// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_status_view.h - the Status report's VOCABULARY, shared.
//
// The Status pane is a report: its content IS the logic, so two panels
// that compose it separately say different things about the same state.
// This holds the part where the meaning lives - the column headers, the
// row formats, the wording of a missing value, and the rule for
// shortening a name that will not fit - so a row means the same thing
// whichever panel drew it. Carved out of
// windows/panel/emusbk_panel_status.c 2026-09-15.
//
// What is NOT here is the assembly: which sections appear, in what
// order, and the platform's own colouring. That stays with each panel
// for now; the atoms below are what a reader actually reads.
//
// Plain C and wide strings, like the rest of the model.

#ifndef EMUSBK_STATUS_VIEW_H
#define EMUSBK_STATUS_VIEW_H

#include "../engine/emusbk_os.h"
#include "../hub/emusbk_strips.h"     // EMUSBK_MIX_ALL
#include "../hub/emusbk_hub.h"        // EMUSBK_HUB_PUMP_*
#include "../net/emusbk_net_proto.h"  // EMUNET_ST_*: a Vaux's Player

#ifdef __cplusplus
extern "C" {
#endif

// A value that does not apply. A DASH, not a blank: every row carries
// every column, so an empty cell reads as a rendering fault rather than
// as "this one has no such number".
#define EMU_STATUS_NA        L"\x2014"
// The name COLUMN's width, and the widest a name may be drawn in it.
//
// The field (`%-*s` with this width) is a MINIMUM with no separator of its
// own, so the padding IS the gap between this column and the next. Eliding
// to the full field left nothing to pad and the name ran straight into
// `Mix0`. One character of headroom is the whole fix.
//
// 25, so a name of 24 fits whole (owner, 2026-10-24). At 13 an aggregate's
// rows elided to exactly the part that tells them apart: "SuperAudio 1/2"
// and "SuperAudio 3/4 (clock)" read "SuperAu... 1/2" and "SuperAu...ock)".
// The pane has the room. Change it HERE: every row format takes its width
// from this, and the two headers below are spaced for it.
#define EMU_STATUS_NAME_FIELD 25
#define EMU_STATUS_NAME_CCH   (EMU_STATUS_NAME_FIELD - 1)

// The two column headers. A Virtual block and a Physical block line up
// when they sit above one another: Host takes the Buffer / target slot,
// Rate takes Correction, Dropouts is literally the same column in both,
// and State begins where USB err does. They were laid out independently
// once and no column agreed with its neighbour. "Mix" sits at column
// 6 + EMU_STATUS_NAME_FIELD, where the rows put it.
//
// A Physical row's State is its note (EmuStatusFmtPhys's last argument),
// which leads with three spaces - hence three before "State". It had no
// header once, and a streaming row left it blank (owner, 2026-10-24).
#define EMU_STATUS_PHYS_HDR \
    L"    Physical                   Mix  Buffer / target  Correction  Dropouts  USB err   State\n"
#define EMU_STATUS_VIRT_HDR \
    L"    Virtual                    Mix             Host        Rate  Dropouts  State\n"

// Shorten a name that will not fit, keeping what identifies it.
//
// The TAIL is what survives. A name may carry a channel-pair suffix -
// `0606 USB 1/2` - and that suffix is the discriminator: two rows of one
// aggregate differ only there, so eliding it would merge them on screen.
// Cut out of the middle instead, which is also where a long name carries
// least: the start identifies the box, the end says which pair.
//
// Returns `name` itself when it fits, so the caller's buffer is only
// used when it is needed.
static __inline const wchar_t* EmuStatusElide(const wchar_t* name,
                                              wchar_t* out, size_t cch) {
    size_t n, tail, head;
    const wchar_t* sp;
    if (!name) return L"";
    n = wcslen(name);
    if (n <= EMU_STATUS_NAME_CCH || cch < EMU_STATUS_NAME_CCH + 1) return name;
    sp   = wcsrchr(name, L' ');
    tail = (sp && wcschr(sp, L'/')) ? wcslen(sp) : 4;
    if (tail > EMU_STATUS_NAME_CCH - 3) tail = EMU_STATUS_NAME_CCH - 3;
    head = EMU_STATUS_NAME_CCH - 1 - tail;      /* 1 for the ellipsis */
    wmemcpy(out, name, head);
    out[head] = 0x2026;                         /* … */
    wmemcpy(out + head + 1, name + n - tail, tail);
    out[head + 1 + tail] = L'\0';
    return out;
}

// AUDIO THREADS WITHOUT REAL-TIME SCHEDULING, as a report says it.
//
// `n` is the audio service's total: the hub's module and, on Windows, the
// bridge agents' too (the service publishes the two separately - they are
// two engine copies in one process). A healthy 0 writes nothing and
// returns 0, and a panel prints no line for it: the reading only earns
// space when it is a fault (docs/windows-hubd-plan.md, step 7). Returns 1
// when `out` holds the text.
#ifdef _WIN32
// "task limit", not "table full": measured 2026-09-17, MMCSS registers 32
// tasks per process and refuses the rest, long before any system table fills.
#  define EMU_STATUS_NOT_RT_WHAT L"MMCSS Pro Audio \x2014 the Multimedia Class " \
                                 L"Scheduler service is off, or its task limit is reached"
#elif defined(__APPLE__)
#  define EMU_STATUS_NOT_RT_WHAT L"real-time scheduling \x2014 the time-constraint " \
                                 L"policy was refused"
#else
#  define EMU_STATUS_NOT_RT_WHAT L"real-time scheduling \x2014 no SCHED_FIFO right, " \
                                 L"and rtkit refused"
#endif
static __inline int EmuStatusNotRealtimeText(int n, wchar_t* out, size_t cch) {
    if (!out || cch == 0) return 0;
    out[0] = L'\0';
    if (n <= 0) return 0;
    swprintf(out, cch, L"%d audio thread%ls running without %ls",
             n, n == 1 ? L"" : L"s", EMU_STATUS_NOT_RT_WHAT);
    return 1;
}

// The 0/1/2 liveness the hub publishes for a member, in one word.
//
// "no host" rather than "not running": nothing is broken, the endpoint
// simply has no application behind it. "idle" means an app HAS it open
// and just is not pushing samples.
#define EMU_MEMBER_NO_HOST   0
#define EMU_MEMBER_IDLE      1
#define EMU_MEMBER_STREAMING 2
static __inline const wchar_t* EmuStatusLivenessWord(int live) {
    return live == EMU_MEMBER_STREAMING ? L"streaming"
         : live == EMU_MEMBER_IDLE      ? L"idle"
                                        : L"no host";
}

// A CUMULATIVE COUNTER IS SHOWN WHATEVER THE MEMBER IS DOING NOW.
//
// It is tempting to dash a stopped member's starve count, since a
// number on an `idle` row reads as a live fault. Do not: these counters
// run for the session and the block's header is their SUM, so hiding
// one leaves a header that no row accounts for - which is how a Sources
// header once read 233 over rows adding up to 3. The row says what has
// happened; the State column says what is happening.

// WHY a destination is not running, in the words the row uses.
//
// "Routed but not running" was one sentence for three unrelated
// situations - the box is unplugged, another application has taken it,
// or the hub released it because nothing is feeding the mixer. Only the
// last is routine, and reporting the other two as `routed, idle` is how
// a genuinely broken rig looked healthy. Leading spaces because this is
// a NOTE appended after the row's last column.
static __inline const wchar_t* EmuStatusDestNote(int pump_state) {
    switch (pump_state) {
    case EMUSBK_HUB_PUMP_DEV_ABSENT:  return L"   NOT CONNECTED";
    case EMUSBK_HUB_PUMP_DEV_BUSY:    return L"   ANOTHER APP OWNS IT";
    case EMUSBK_HUB_PUMP_OPEN_FAILED: return L"   CANNOT OPEN \x2014 retrying";
    case EMUSBK_HUB_PUMP_DEV_LOST:    return L"   DEVICE LOST \x2014 retrying";
    // Rule A (CLAUDE2.md): a host has the box's own entry open and the hub
    // yields it - expected, so lower case like released below.
    case EMUSBK_HUB_PUMP_DEV_HELD:    return L"   paused, a program has it";
    // Released is the normal, configured behaviour of "Keep the device
    // open when idle" being off, so it stays lower case: it is a state,
    // not a fault, and shouting it trains the eye to ignore the ones
    // above.
    default:                          return L"   routed, idle";
    }
}

// A RUNNING destination's State, into `out` (returned). `saturated`: the
// servo's trim is on its rail. `state` is the row's dest_state: RUNNING,
// or - on an aggregate's one row - the state of a member that is NOT
// streaming while the member that plays is (the hub's HubFoldAggRows).
static __inline const wchar_t* EmuStatusDestLiveNote(wchar_t* out, size_t cch,
                                                     int saturated, int state) {
    const wchar_t* member =
        state == EMUSBK_HUB_PUMP_RUNNING || state == 0 ? NULL
      : state == EMUSBK_HUB_PUMP_DEV_ABSENT ? L"one member not connected"
      : state == EMUSBK_HUB_PUMP_DEV_BUSY   ? L"one member taken by another app"
      : state == EMUSBK_HUB_PUMP_DEV_HELD   ? L"one member held by a program"
                                            : L"one member retrying";
    swprintf(out, cch, L"   streaming%ls%ls%ls",
             saturated ? L", AT LIMIT" : L"",
             member ? L", " : L"", member ? member : L"");
    return out;
}

// The same fault as a SENTENCE, for a PROBLEM line: what is wrong and
// what to do about it. EmuStatusDestNote above is the short form that
// fits a row's note column. One wording for both, because the single-
// and multi-destination paths had their own and a rig that gained a
// second box started describing the same fault differently.
static __inline const wchar_t* EmuStatusDestFaultText(int pump_state) {
    switch (pump_state) {
    case EMUSBK_HUB_PUMP_DEV_ABSENT:
        return L"not connected \x2014 unplugged, or on a different USB "
               L"port (re-check it in the Router tab)";
    case EMUSBK_HUB_PUMP_DEV_BUSY:
        return L"the mix is NOT reaching it \x2014 another app owns it; "
               L"close it, or untick Mixer out \x2192 that device";
    case EMUSBK_HUB_PUMP_OPEN_FAILED:
        return L"cannot open it \x2014 retrying";
    case EMUSBK_HUB_PUMP_DEV_LOST:
        return L"device lost \x2014 retrying";
    default:
        return L"";
    }
}

// Is that state a FAULT - something the user can act on - rather than a
// routine idle? Drives whether the pane raises a PROBLEM line for it.
//
// EMUSBK_HUB_PUMP_DEV_RELEASED is deliberately NOT one. It is the
// normal, configured behaviour of "Keep the device open when idle"
// being off - the hub letting go of a device nothing is feeding -
// and giving a routine state the weight of a fault told the user
// nothing they could act on.
static __inline int EmuStatusDestFaulted(int pump_state) {
    return pump_state == EMUSBK_HUB_PUMP_DEV_ABSENT  ||
           pump_state == EMUSBK_HUB_PUMP_DEV_BUSY    ||
           pump_state == EMUSBK_HUB_PUMP_OPEN_FAILED ||
           pump_state == EMUSBK_HUB_PUMP_DEV_LOST;
}

// The mix column, shared by both row formats. "All" for a member that
// feeds every mix; the sink side never produces that value, so one
// spelling serves both.
static __inline void EmuStatusMixCell(int mix, wchar_t* out, size_t cch) {
    if (mix == EMUSBK_MIX_ALL)  wcsncpy_s(out, cch, L"All", _TRUNCATE);
    else if (mix >= 0)          swprintf(out, cch, L"Mix%d", mix);
    else                        wcsncpy_s(out, cch, EMU_STATUS_NA, _TRUNCATE);
}

// A hardware row. -1 for drops or usb means "does not apply";
// `ppm_valid` is separate from `ppm` because 0 ppm is a real and common
// reading, not a missing one. `mix` is -1 on a row where the column does
// not exist. ONE formatter for sinks and sources: the columns after the
// mix move by exactly the field width, and a second formatter is how two
// blocks stop agreeing on where a column is.
static __inline void EmuStatusFmtPhys(wchar_t* out, size_t cch,
                                      const wchar_t* name, int mix,
                                      int backlog, int target,
                                      int ppm, int ppm_valid,
                                      long drops, long usb,
                                      const wchar_t* note) {
    wchar_t bt[24], c[16], d[12], u[12], mx[12], nm[EMU_STATUS_NAME_CCH + 2];
    if (target > 0) swprintf(bt, _countof(bt), L"%d / %d", backlog, target);
    else            wcsncpy_s(bt, _countof(bt), EMU_STATUS_NA, _TRUNCATE);
    if (ppm_valid)  swprintf(c, _countof(c), L"%+d ppm", ppm);
    else            wcsncpy_s(c, _countof(c), EMU_STATUS_NA, _TRUNCATE);
    if (drops >= 0) swprintf(d, _countof(d), L"%ld", drops);
    else            wcsncpy_s(d, _countof(d), EMU_STATUS_NA, _TRUNCATE);
    if (usb >= 0)   swprintf(u, _countof(u), L"%ld", usb);
    else            wcsncpy_s(u, _countof(u), EMU_STATUS_NA, _TRUNCATE);
    EmuStatusMixCell(mix, mx, _countof(mx));
    // %ls, not %s: a wide string on every platform (audit 2 SV1 - glibc and
    // Apple read %s in swprintf as a narrow one).
    swprintf(out, cch, L"      %-*ls%-6ls%14ls %11ls %9ls %8ls%ls\n",
             EMU_STATUS_NAME_FIELD, EmuStatusElide(name, nm, _countof(nm)),
             mx, bt, c, d, u, note ? note : L"");
}

// An endpoint row. `drops` of -1 is a virtual SINK: the hub writes the
// MixerOut ring and never consumes it, so it has no starve count of its
// own. A virtual SOURCE very much does - it is a mixer member like any
// other, and omitting that number is what let a Sources header read 233
// while its rows added up to 3.
static __inline void EmuStatusFmtVirt(wchar_t* out, size_t cch,
                                      const wchar_t* name, int mix,
                                      const wchar_t* host, int rate,
                                      long drops, const wchar_t* state) {
    wchar_t r[16], d[16], mx[12], nm[EMU_STATUS_NAME_CCH + 2];
    if (rate > 0)   swprintf(r, _countof(r), L"%d", rate);
    else            wcsncpy_s(r, _countof(r), EMU_STATUS_NA, _TRUNCATE);
    if (drops >= 0) swprintf(d, _countof(d), L"%ld", drops);
    else            wcsncpy_s(d, _countof(d), EMU_STATUS_NA, _TRUNCATE);
    EmuStatusMixCell(mix, mx, _countof(mx));
    swprintf(out, cch, L"      %-*ls%-6ls%14ls %11ls %9ls  %ls\n",      // %ls: see above
             EMU_STATUS_NAME_FIELD, EmuStatusElide(name, nm, _countof(nm)),
             mx, host && host[0] ? host : EMU_STATUS_NA, r, d,
             state ? state : L"");
}

// A VAUX's state (docs/vaux-plan.md), as the Router, the Status pane
// and the tray say it. `r` is the hub's row for it; NULL when the hub runs
// no agent - no route touches it, or it has no Player address. While it
// streams: the Player's output state when something is sent, else
// "receiving" (only its input runs).
// `mode`: the Vaux's far side, EMUSBK_VAUX_MODE_* from its settings (the
// hub's row does not say); 1 = a device of this computer, 0 = a Netplay, so
// a caller's "is it local" flag is the mode too.
static __inline const wchar_t* EmuStatusNetStateFor(const EmusbkHubVauxInfo* r, int mode) {
    const int local = mode == 1;                       // EMUSBK_VAUX_MODE_LOCAL
    if (!r) return L"not routed";
    if (mode == 2) {                                   // EMUSBK_VAUX_MODE_LISTEN
        // A listening Vaux's agent runs routed or not: idle = waiting.
        // Connected: its column sent once the other hub said where to.
        if (r->state != EMUSBK_HUB_NET_STREAMING) return L"listening - no computer connected";
        return r->remote_state == EMUNET_ST_PLAYING   ? L"connected - sending"
             : r->remote_state == EMUNET_ST_BUFFERING ? L"connected - starting to send"
                                                      : L"connected";
    }
    switch (r->state) {
    case EMUSBK_HUB_NET_STREAMING:
        return r->remote_state == EMUNET_ST_PLAYING   ? L"playing"
             : r->remote_state == EMUNET_ST_BUFFERING ? L"buffering"
             : r->remote_state == EMUNET_ST_UNHEARD   ? L"sent - nothing listens there"
                                                      : L"receiving";
    // A network far side is a Netplay OR another hub's listening Vaux, and
    // the hub's row does not say which: words that fit both (2026-12-08).
    case EMUSBK_HUB_NET_CONNECTING:
        return local ? L"opening the device" : L"connecting";
    case EMUSBK_HUB_NET_FAILED:
        return local ? L"the device cannot be opened - retrying"
                     : L"not answering - retrying";
    case EMUSBK_HUB_NET_REFUSED:
        return L"refused: this computer is not on the allowed list there";
    default:                        return L"starting";
    }
}

static __inline const wchar_t* EmuStatusNetState(const EmusbkHubVauxInfo* r) {
    return EmuStatusNetStateFor(r, 0);
}

// Does the mix reach the Player's output? The Router's green. A listening
// hub says EMUNET_ST_UNHEARD while its Vaux row goes nowhere: not green.
static __inline int EmuStatusNetPlaying(const EmusbkHubVauxInfo* r) {
    return r && r->state == EMUSBK_HUB_NET_STREAMING &&
           r->remote_state == EMUNET_ST_PLAYING;
}

// Does audio ARRIVE on a Vaux's row? Its input runs and the receiver plays:
// packets keep its cushion filled. A far side that stopped sending (its
// source closed) reads "buffering" once the cushion runs dry, while the
// session - and a box playing the row - carry on, on silence (owner,
// 2026-12-08: every player closed, the Vaux row -> box cell stayed green).
// The Router's green for every cell of the row.
static __inline int EmuStatusNetInPlaying(const EmusbkHubStatus* h, const EmusbkHubVauxInfo* r) {
    const EmusbkHubVauxIn* q;
    if (!h || !r || r < h->net_info || r >= h->net_info + EMUSBK_MAX_VAUX) return 0;
    q = &h->net_in[r - h->net_info];
    return q->on && q->state == EMUNET_ST_PLAYING;
}

// The hub's agent row for id `col` (net_<name>), or NULL.
static __inline const EmusbkHubVauxInfo* EmuStatusNetRow(const EmusbkHubStatus* h,
                                                        const wchar_t* col) {
    int i, n;
    if (!h || !col || !col[0]) return NULL;
    n = h->n_net_info;
    if (n > EMUSBK_MAX_VAUX) n = EMUSBK_MAX_VAUX;
    for (i = 0; i < n; i++) {
        if (_wcsicmp(h->net_info[i].col, col) == 0) return &h->net_info[i];
    }
    return NULL;
}

// A LISTENING Vaux's listening row for `r` (its row in `h`), or NULL.
static __inline const EmusbkHubVauxListen* EmuStatusListenRow(const EmusbkHubStatus* h,
                                                              const EmusbkHubVauxInfo* r) {
    if (h && r && r >= h->net_info && r < h->net_info + EMUSBK_MAX_VAUX) {
        return &h->net_listen[r - h->net_info];
    }
    return NULL;
}

// A LISTENING Vaux whose column's source runs at another rate than the
// session (the connecting computer's): nothing is resampled, so nothing
// goes back. The source's rate, or 0 - all is well, nobody is connected,
// or not a listening Vaux. The Status tab's note, the tray's notice and
// the Router's green all ask this.
static __inline int EmuStatusListenRateOff(const EmusbkHubStatus* h,
                                           const EmusbkHubVauxInfo* r) {
    const EmusbkHubVauxListen* z = EmuStatusListenRow(h, r);
    if (!z || !z->connected || z->src_rate <= 0 || z->src_rate == r->rate) return 0;
    return z->src_rate;
}

// A LISTENING Vaux's side of things (item 8): `r` its row in `h` (or
// NULL), into `where` - the hub's port, or who connected - and `note`, ""
// or why its column sends nothing.
static __inline void EmuStatusListenText(const EmusbkHubStatus* h, const EmusbkHubVauxInfo* r,
                                         wchar_t* where, size_t wcch,
                                         wchar_t* note, size_t ncch) {
    const EmusbkHubVauxListen* z = EmuStatusListenRow(h, r);
    const unsigned port = h && h->listen_port > 0 ? (unsigned)h->listen_port : 0u;
    if (note && ncch) note[0] = L'\0';
    if (!where || !wcch) return;
    if (z && z->connected) {
        const unsigned ip = z->peer_ip;
        const int off = EmuStatusListenRateOff(h, r);
        swprintf(where, wcch, L"connected from %u.%u.%u.%u", (ip >> 24) & 255u,
                 (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
        if (note && ncch && off) {
            swprintf(note, ncch, L"its column's source runs at %d Hz, the session at %d Hz: "
                     L"nothing is sent", off, r->rate);
        }
    } else if (h && h->listen_state == EMUSBK_HUB_LISTEN_PORT_BUSY) {
        swprintf(where, wcch, L"port %u is in use by another program - retrying", port);
    } else if (port) {
        swprintf(where, wcch, L"listening on port %u", port);
    } else {
        swprintf(where, wcch, L"listening");
    }
}

#ifdef __cplusplus
}
#endif

#endif /* EMUSBK_STATUS_VIEW_H */
