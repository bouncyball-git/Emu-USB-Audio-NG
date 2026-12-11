// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd.c — the Netplay for Windows (docs/
// vaux-plan.md), its session side: listens on one port, TCP for control
// and UDP for RTP audio, plays one client's stream to one of this
// machine's outputs and - protocol 2 - sends one of its inputs back, both
// in one session. The program around it - the tray icon, its menu, the
// configuration - is emusbk_netplayd_tray.c (owner, 2026-12-06).
//
// Only an address on the ALLOWED LIST (NpAllowedSet) is served; this
// computer always is. Any other is answered EMUNET_E_NOT_ALLOWED to its
// HELLO and closed - it learns nothing, not even the endpoint list - and
// the tray is told, so it can offer to allow it.
//
// Threads:
//   server   accepts the client and runs its control session
//   network  receives every UDP datagram, probes, audio and HERE alike
//   render   the output backend's own (emusbk_netplayd_wasapi.c), or for an
//            ASIO driver the pump of its helper (windows/asiohelper)
//   capture  the input backend's own (or that pump); packs and sends the
//            IN stream
//   lookup / refusal  one per extra connection, short-lived
//   ASIO list  asks the ASIO drivers for their pairs, now and then
//            (AsioListThread)
// One client streams at a time; another may meanwhile ask who the Player is
// and list its endpoints (a lookup, on its own thread), and is refused BUSY
// only when it would open a stream.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emusbk_netplayd_app.h"
#include "../asiohelper/emusbk_asio_client.h"
#include "../asiohelper/emusbk_asio_ipc.h"      // EMU_ASIO_ID_PREFIX
#include "../../net/emusbk_rtp.h"
#include "../../engine/emusbk_version.h"
#include "../../model/emusbk_strip_dsp.h"

// The cushion when the client asks for none.
#define NP_DEFAULT_LATENCY_MS   20
// Windows audio's endpoints (each in both modes) and the ASIO drivers' pairs.
#define NP_MAX_ENDPOINTS        160
#define NP_MAX_ASIO             96

// ---- a device: Windows audio or a third-party ASIO driver ------------------
//
// The id says which (NpAsioIsId): an ASIO driver runs in a helper process of
// its own (emusbk_asiohelper.exe beside this program; windows/asiohelper,
// docs/vaux-plan.md item 9), at the stream's rate - the source dictates it
// (owner, 2026-12-08). The same switch as the audio service's
// (hub/emusbk_hub_vaux.cpp, HubDev*). The handle is always freed; the
// backend's own object is what a stuck thread keeps.
typedef struct { NpOut* w; NpAsioStream* a; } NpDevOut;
typedef struct { NpIn*  w; NpAsioStream* a; } NpDevIn;

static NpDevOut* DevOutOpen(const char* id, EmuNetU32 rate, unsigned bytes, EmuNetRecv* r,
                            NpOpened* op, char* err, int errcap) {
    NpDevOut* d = (NpDevOut*)calloc(1, sizeof(*d));
    if (!d) { EmuNetStrCopy(err, errcap, "out of memory"); return NULL; }
    if (NpAsioIsId(id)) d->a = NpAsioOpen(id, rate, r, op, err, errcap);
    else                d->w = NpWasapiOpen(id, rate, bytes, r, op, err, errcap);
    if (!d->a && !d->w) { free(d); return NULL; }
    return d;
}
static int DevOutFailed(NpDevOut* d) {
    return d && (d->a ? NpAsioFailed(d->a) : NpWasapiFailed(d->w));
}
static int DevOutClose(NpDevOut* d) {
    int r;
    if (!d) return 1;
    r = d->a ? NpAsioClose(d->a) : NpWasapiClose(d->w);
    free(d);
    return r;
}
static NpDevIn* DevInOpen(const char* id, EmuNetU32 rate, unsigned bytes, NpCapSink sink,
                          void* user, NpOpened* op, char* err, int errcap) {
    NpDevIn* d = (NpDevIn*)calloc(1, sizeof(*d));
    if (!d) { EmuNetStrCopy(err, errcap, "out of memory"); return NULL; }
    if (NpAsioIsId(id)) d->a = NpAsioCaptureOpen(id, rate, sink, user, op, err, errcap);
    else                d->w = NpWasapiCaptureOpen(id, rate, bytes, sink, user, op, err, errcap);
    if (!d->a && !d->w) { free(d); return NULL; }
    return d;
}
static int DevInFailed(NpDevIn* d) {
    return d && (d->a ? NpAsioFailed(d->a) : NpWasapiCaptureFailed(d->w));
}
static unsigned long DevInGlitches(NpDevIn* d) {
    return !d ? 0 : d->a ? NpAsioGlitches(d->a) : NpWasapiCaptureGlitches(d->w);
}
static int DevInClose(NpDevIn* d) {
    int r;
    if (!d) return 1;
    r = d->a ? NpAsioClose(d->a) : NpWasapiCaptureClose(d->w);
    free(d);
    return r;
}

static const char* ModeWord(unsigned mode) {
    return mode == EMUNET_MODE_DRIVER ? "ASIO" : mode == EMUNET_MODE_EXCLUSIVE ? "exclusive" : "shared";
}

typedef struct {
    CRITICAL_SECTION lock;          // everything below, against the network thread
    CRITICAL_SECTION send_lock;     // writes to `ctl` (both threads send on it)
    int              active;
    EmuSock          ctl;
    EmuNetU32        peer_ip;
    EmuNetU32        token;
    // The stream, once OPEN succeeded.
    EmuNetRecv*      recv;
    NpDevOut*        out;
    unsigned         bytes;         // per sample
    unsigned         fpp;
    EmuNetU32        rate;
    EmuNetU32        latency_frames;
    EmuRtpSeq        seq;
    EmuNetI32*       scratch;       // one packet, unpacked
    unsigned         scratch_frames;
    unsigned         version;       // the session's protocol version (HELLO)
    // The IN stream (v2), once its OPEN succeeded. The capture thread
    // alone touches the packet state; the HERE address is the network
    // thread's to write, under `here_lock`.
    NpDevIn*         in;
    unsigned         in_bytes;
    unsigned         in_fpp;
    EmuNetU32        in_rate;
    EmuNetU16        in_seq;
    EmuNetU32        in_ts;
    int              in_first;
    EmuNetI32*       in_acc;        // one packet's frames, filling
    unsigned         in_acc_n;
    EmuNetU8*        in_pkt;        // one datagram
    volatile LONG    in_packets;
    volatile LONG    in_frames;
    CRITICAL_SECTION here_lock;
    int              here_known;
    EmuNetU32        here_ip;
    EmuNetU16        here_port;
    // What the tray's panel shows of each open stream (under `lock`).
    EmuNetU32        out_dev_rate;
    unsigned         out_mode;      // EMUNET_MODE_*
    int              out_paced;
    char             out_name[EMUNET_NAME_MAX];
    EmuNetU32        in_dev_rate;
    unsigned         in_mode;
    char             in_name[EMUNET_NAME_MAX];
} NpSession;

static NpSession       g_s;
static volatile LONG   g_quit;
// The two strips (owner, 2026-12-06: as the mixer's): OUT on what goes to
// the output device, IN on what the input device gives before it is sent.
// The controls are written by the tray's thread (NpStripSet) and read once
// a block by the audio thread; `cur_g*` and `primed` are the audio
// thread's own. The peaks (centi-dBFS, post-strip, as the mixer meters)
// and the clip latches are measured ONLY while the tray's panel is open
// (owner): `g_meters_on`, NpMetersEnable.
typedef struct {
    volatile LONG gain_cdb;
    volatile LONG pan;
    volatile LONG mute;
    volatile LONG mono;
    volatile LONG mono_src;
    volatile LONG peak[2];      // read-and-reset to EMUSBK_PEAK_SILENT
    volatile LONG clip[2];      // the int32 clamp was needed; read-and-clear
    double        cur_gl, cur_gr;
    int           primed;       // 0: the next block starts at the target, no ramp
} NpStripDsp;
static NpStripDsp      g_strip[2];          // NP_STRIP_OUT, NP_STRIP_IN
static volatile LONG   g_meters_on;
static unsigned        g_drop_pct;
static EmuSock         g_udp    = EMUNET_BAD_SOCK;
static EmuSock         g_listen = EMUNET_BAD_SOCK;
static HANDLE          g_net_thread;
static HANDLE          g_server_thread;
static int             g_net_up;        // EmuNetInit done, EmuNetShutdown owed
static HANDLE          g_log = INVALID_HANDLE_VALUE;
static HWND            g_notify_wnd;
static UINT            g_notify_msg;

// Who may connect, and who knocked without being on the list. Under
// `g_allow_lock`: the server and lookup threads read, the tray writes.
#define NP_REFUSED_MAX       8
#define NP_TELL_AGAIN_MS     (10u * 60u * 1000u)    // a refused address told again after
typedef struct {
    EmuNetU32 ip;               // 0 = a free slot
    EmuNetU32 seen_ms;          // its latest knock
    EmuNetU32 told_ms;          // when the log and the tray last heard of it
} NpRefusal;
static CRITICAL_SECTION g_allow_lock;
static NpNet           g_allow[NP_ALLOWED_MAX];
static int             g_n_allow;
static NpRefusal       g_refused[NP_REFUSED_MAX];

void NpLogOpen(const wchar_t* path) {
    if (!path || !path[0]) return;
    // Appended a line at a time, by WriteFile: the threads' lines never
    // interleave, and the file can be read while the Netplay runs.
    g_log = CreateFileW(path, FILE_APPEND_DATA,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

void NpLog(const char* fmt, ...) {
    // One printf per line: several threads log, and the CRT locks per call.
    char line[512];
    SYSTEMTIME t;
    va_list ap;
    int n;
    GetLocalTime(&t);
    n = _snprintf_s(line, sizeof(line) - 2, _TRUNCATE, "%02u:%02u:%02u.%03u  ",
                    t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    if (n < 0) n = 0;
    va_start(ap, fmt);
    _vsnprintf_s(line + n, sizeof(line) - 2 - (size_t)n, _TRUNCATE, fmt, ap);
    va_end(ap);
    // stdout: a console or a redirect when the Netplay was started with
    // one; nothing (and no harm) when it runs in the tray alone.
    printf("%s\n", line);
    fflush(stdout);
    if (g_log != INVALID_HANDLE_VALUE) {
        DWORD wrote;
        size_t len = strlen(line);          // at most sizeof(line) - 3: room for CR LF
        line[len++] = '\r';
        line[len++] = '\n';
        WriteFile(g_log, line, (DWORD)len, &wrote, NULL);
    }
}

// ---- control replies -----------------------------------------------------

static int Send(int type, const EmuNetW* w) {
    int r;
    EnterCriticalSection(&g_s.send_lock);
    r = EmuNetCtlSend(g_s.ctl, type, w);
    LeaveCriticalSection(&g_s.send_lock);
    return r;
}

static void SendError(EmuSock s, unsigned code, const char* msg) {
    EmuNetU8 buf[256];
    EmuNetW w;
    EmuNetError e;
    e.code = code;
    EmuNetStrCopy(e.message, (int)sizeof(e.message), msg);
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    EmuNetEncError(&w, &e);
    EmuNetCtlSend(s, EMUNET_MSG_ERROR, &w);
}

// Milliseconds on the shim's monotonic clock. Differences of it are
// wrap-safe as unsigned arithmetic; GetTickCount64 would be the usual
// choice, but Windows 98 has no such function and this file is the 98
// build's session code too.
static EmuNetU32 NowMs(void) {
    return (EmuNetU32)(EmuNetNowNs() / 1000000ull);
}

static EmuNetU32 NewToken(void) {
    unsigned long long n = EmuNetNowNs();
    EmuNetU32 t = (EmuNetU32)n ^ (EmuNetU32)(n >> 32) ^ (GetCurrentProcessId() << 16);
    // A token of 0 would read as "none"; any other value is fine.
    return t ? t : 1u;
}

// Who this Player is, for a HELLO_ACK at `version` with `token`.
static void FillHelloAck(EmuNetHelloAck* a, unsigned version, EmuNetU32 token) {
    DWORD cch;
    WCHAR wname[MAX_COMPUTERNAME_LENGTH + 1];
    memset(a, 0, sizeof(*a));
    a->version = version;
    cch = (DWORD)_countof(wname);
    if (!GetComputerNameW(wname, &cch) ||
        !WideCharToMultiByte(CP_UTF8, 0, wname, -1, a->name, (int)sizeof(a->name), NULL, NULL))
        EmuNetStrCopy(a->name, (int)sizeof(a->name), "Netplay");
    EmuNetOsString(a->os, (int)sizeof(a->os));   // the hub's words too (net/)
    a->token = token;
}

// ---- the ASIO drivers' pairs ----------------------------------------------
//
// Asking a driver for its channels loads it in a helper process: a few
// hundred milliseconds each, up to the client's PROBE_TIMEOUT_MS for one that
// hangs - longer than a client waits for a LIST (2 s). So they are asked on a
// thread of their own, at the start and again whenever a list finds them older
// than NP_ASIO_LIST_MS, and a list carries the latest answer at once. Only the
// first Find after the Netplay starts can come back without them.
#define NP_ASIO_LIST_MS  30000u

static CRITICAL_SECTION g_asio_lock;
static EmuNetEndpoint   g_asio_eps[NP_MAX_ASIO];
static int              g_asio_n;
static EmuNetU32        g_asio_ms;          // when they were asked; valid once g_asio_done
static int              g_asio_done;
static volatile LONG    g_asio_busy;        // a refresh is running

static DWORD WINAPI AsioListThread(LPVOID arg) {
    EmuNetEndpoint* eps = (EmuNetEndpoint*)malloc(NP_MAX_ASIO * sizeof(EmuNetEndpoint));
    (void)arg;
    if (eps) {
        const int n = NpAsioList(eps, NP_MAX_ASIO);
        EnterCriticalSection(&g_asio_lock);
        g_asio_n = n < 0 ? 0 : n;
        memcpy(g_asio_eps, eps, (size_t)g_asio_n * sizeof(EmuNetEndpoint));
        g_asio_ms   = NowMs();
        g_asio_done = 1;
        LeaveCriticalSection(&g_asio_lock);
        NpLog("ASIO: %d stereo pair(s) offered", g_asio_n);
        free(eps);
    }
    InterlockedExchange(&g_asio_busy, 0);
    return 0;
}

// A refresh, unless one is running.
static void AsioListRefresh(void) {
    HANDLE t;
    if (InterlockedCompareExchange(&g_asio_busy, 1, 0) != 0) return;
    t = CreateThread(NULL, 0, AsioListThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else   InterlockedExchange(&g_asio_busy, 0);
}

// Every endpoint into `eps` (room for NP_MAX_ENDPOINTS): Windows audio's,
// then the ASIO pairs as last asked (a stale answer starts a refresh).
static int ListAll(EmuNetEndpoint* eps) {
    int n = NpWasapiList(eps, NP_MAX_ENDPOINTS), stale, k;
    if (n < 0) n = 0;
    if (n > NP_MAX_ENDPOINTS) n = NP_MAX_ENDPOINTS;
    EnterCriticalSection(&g_asio_lock);
    stale = !g_asio_done || NowMs() - g_asio_ms > NP_ASIO_LIST_MS;
    k = g_asio_n;
    if (k > NP_MAX_ASIO) k = NP_MAX_ASIO;
    if (k > NP_MAX_ENDPOINTS - n) k = NP_MAX_ENDPOINTS - n;
    if (k > 0) memcpy(eps + n, g_asio_eps, (size_t)k * sizeof(EmuNetEndpoint));
    else       k = 0;
    LeaveCriticalSection(&g_asio_lock);
    if (stale) AsioListRefresh();
    return n + k;
}

// The endpoint list, encoded at `version` into `w`, with `eps` (room for
// NP_MAX_ENDPOINTS) as the work space. A v1 client knows outputs in shared
// mode only: it would take an input, an exclusive twin or an ASIO pair for
// another output. How many were sent.
static int EncodeList(EmuNetW* w, unsigned version, EmuNetEndpoint* eps) {
    const int n = ListAll(eps);
    int i, sent = 0;
    for (i = 0; i < n; i++) {
        if (version >= 2 ||
            (eps[i].direction == EMUNET_DIR_OUT && eps[i].mode == EMUNET_MODE_SHARED)) sent++;
    }
    EmuNetPutU16(w, (unsigned)sent);
    for (i = 0; i < n; i++) {
        if (version >= 2 ||
            (eps[i].direction == EMUNET_DIR_OUT && eps[i].mode == EMUNET_MODE_SHARED))
            EmuNetEncEndpoint(w, version, &eps[i]);
    }
    return sent;
}

// ---- a second client: who we are and what we offer ------------------------
//
// One client streams at a time. Another that connects meanwhile - the
// panel's Find, most often, while its own hub's Vaux is the client
// playing here - may still ask who the Player is and list its endpoints:
// that touches no stream. Anything that would (OPEN) is refused BUSY.
// Served on a thread of its own, so the playing session never waits on it.
#define NP_LOOKUP_MAX      4        // at once; more are refused BUSY outright
#define NP_LOOKUP_IDLE_MS  5000     // a lookup that says nothing is closed

static volatile LONG g_lookups;

typedef struct {
    EmuSock   s;
    EmuNetU32 ip;
} NpLookup;

static DWORD WINAPI LookupThread(LPVOID arg) {
    NpLookup* l = (NpLookup*)arg;
    EmuNetU8* buf = (EmuNetU8*)malloc(EMUNET_CTL_MAX_PAYLOAD);
    EmuNetU8* out = (EmuNetU8*)malloc(EMUNET_CTL_MAX_PAYLOAD);
    EmuNetEndpoint* eps = (EmuNetEndpoint*)malloc(NP_MAX_ENDPOINTS * sizeof(EmuNetEndpoint));
    unsigned version = 0;
    EmuNetU32 last = NowMs();
    char ipstr[32];
    EmuNetIpToStr(l->ip, ipstr, sizeof(ipstr));
    if (!buf || !out || !eps) goto done;
    while (!g_quit && NowMs() - last < NP_LOOKUP_IDLE_MS) {
        int type = 0, len = 0;
        EmuNetW w;
        EmuNetR rd;
        const int r = EmuNetCtlRecv(l->s, 200, &type, buf, EMUNET_CTL_MAX_PAYLOAD, &len);
        if (r < 0) break;
        if (r == 0) continue;
        last = NowMs();
        EmuNetRInit(&rd, buf, len);
        if (type == EMUNET_MSG_HELLO) {
            EmuNetHello h;
            EmuNetHelloAck a;
            EmuNetDecHello(&rd, &h);
            version = EmuNetSessionVersion(h.version);
            if (!version) {
                SendError(l->s, EMUNET_E_VERSION, "protocol version not supported");
                break;
            }
            // Token 0: this session carries no audio.
            FillHelloAck(&a, version, 0);
            EmuNetWInit(&w, out, EMUNET_CTL_MAX_PAYLOAD);
            EmuNetEncHelloAck(&w, &a);
            EmuNetCtlSend(l->s, EMUNET_MSG_HELLO_ACK, &w);
        } else if (type == EMUNET_MSG_LIST_REQ && version) {
            int sent;
            EmuNetWInit(&w, out, EMUNET_CTL_MAX_PAYLOAD);
            sent = EncodeList(&w, version, eps);
            EmuNetCtlSend(l->s, EMUNET_MSG_LIST, &w);
            NpLog("listed %d endpoint(s) for %s (while playing for another client)",
                  sent, ipstr);
        } else if (type == EMUNET_MSG_CLOSE) {
            break;
        } else if (type == EMUNET_MSG_STATUS_REQ) {
            // A keep-alive at most: nothing of ours to report.
        } else {
            // OPEN, or anything before HELLO.
            SendError(l->s, EMUNET_E_BUSY, "the Netplay is playing for another client");
            NpLog("refused %s: busy", ipstr);
            break;
        }
    }
done:
    free(eps);
    free(out);
    free(buf);
    EmuSockClose(l->s);
    free(l);
    InterlockedDecrement(&g_lookups);
    return 0;
}

// A connection that came while a session runs.
static void ServeLookup(EmuSock s, EmuNetU32 ip) {
    NpLookup* l = NULL;
    HANDLE th = NULL;
    if (InterlockedIncrement(&g_lookups) <= NP_LOOKUP_MAX) {
        l = (NpLookup*)malloc(sizeof(*l));
        if (l) {
            l->s  = s;
            l->ip = ip;
            th = CreateThread(NULL, 0, LookupThread, l, 0, NULL);
        }
    }
    if (th) {
        CloseHandle(th);                  // it ends by itself
        return;
    }
    free(l);
    InterlockedDecrement(&g_lookups);
    {
        char str[32];
        EmuNetIpToStr(ip, str, sizeof(str));
        SendError(s, EMUNET_E_BUSY, "the Netplay is playing for another client");
        EmuSockClose(s);
        NpLog("refused %s: busy", str);
    }
}

// ---- who may connect (owner, 2026-12-06) -----------------------------------

void NpAllowedSet(const NpNet* list, int n) {
    int i, k;
    if (n < 0) n = 0;
    if (n > NP_ALLOWED_MAX) n = NP_ALLOWED_MAX;
    EnterCriticalSection(&g_allow_lock);
    if (n) memcpy(g_allow, list, (size_t)n * sizeof(NpNet));
    g_n_allow = n;
    // An address allowed now is no longer one to offer.
    for (i = 0; i < NP_REFUSED_MAX; i++) {
        for (k = 0; g_refused[i].ip && k < n; k++) {
            if ((g_refused[i].ip & list[k].mask) == list[k].ip) {
                memset(&g_refused[i], 0, sizeof(g_refused[i]));
            }
        }
    }
    LeaveCriticalSection(&g_allow_lock);
}

int NpAllowedGet(NpNet* list, int max) {
    int n;
    EnterCriticalSection(&g_allow_lock);
    n = g_n_allow < max ? g_n_allow : max;
    if (n > 0) memcpy(list, g_allow, (size_t)n * sizeof(NpNet));
    LeaveCriticalSection(&g_allow_lock);
    return n > 0 ? n : 0;
}

static int NpIsAllowed(EmuNetU32 ip) {
    int ok;
    // This computer always (the shared rule, net/emusbk_netallow.h).
    EnterCriticalSection(&g_allow_lock);
    ok = EmuNetAllowMatch(g_allow, g_n_allow, ip);
    LeaveCriticalSection(&g_allow_lock);
    return ok;
}

// Note a knock from `ip`, not on the list. 1 = tell the log and the tray:
// its first, or the first for NP_TELL_AGAIN_MS - a client retries every few
// seconds until someone allows it, and that is not news each time.
static int NpRefusalNote(EmuNetU32 ip) {
    const EmuNetU32 now = NowMs();
    int i, slot = -1, tell;
    EnterCriticalSection(&g_allow_lock);
    for (i = 0; i < NP_REFUSED_MAX && slot < 0; i++) {
        if (g_refused[i].ip == ip) slot = i;
    }
    if (slot < 0) {
        // A free slot, else the one heard from longest ago.
        EmuNetU32 age = 0;
        for (i = 0; i < NP_REFUSED_MAX; i++) {
            if (!g_refused[i].ip) { slot = i; break; }
            if (slot < 0 || now - g_refused[i].seen_ms > age) {
                age  = now - g_refused[i].seen_ms;
                slot = i;
            }
        }
        g_refused[slot].ip      = ip;
        g_refused[slot].told_ms = now - NP_TELL_AGAIN_MS;    // never told
    }
    g_refused[slot].seen_ms = now;
    tell = now - g_refused[slot].told_ms >= NP_TELL_AGAIN_MS;
    if (tell) g_refused[slot].told_ms = now;
    LeaveCriticalSection(&g_allow_lock);
    return tell;
}

int NpRefusedGet(EmuNetU32* ips, int max) {
    const EmuNetU32 now = NowMs();
    NpRefusal r[NP_REFUSED_MAX];
    int i, k, n = 0;
    EnterCriticalSection(&g_allow_lock);
    for (i = 0; i < NP_REFUSED_MAX; i++) {
        if (g_refused[i].ip && now - g_refused[i].seen_ms < NP_TELL_AGAIN_MS) r[n++] = g_refused[i];
    }
    LeaveCriticalSection(&g_allow_lock);
    // Newest first (a handful: an insertion sort).
    for (i = 1; i < n; i++) {
        NpRefusal t = r[i];
        for (k = i; k > 0 && now - r[k - 1].seen_ms > now - t.seen_ms; k--) r[k] = r[k - 1];
        r[k] = t;
    }
    if (n > max) n = max;
    for (i = 0; i < n; i++) ips[i] = r[i].ip;
    return n;
}

// A connection from an address not on the list. Its HELLO is read first:
// an ERROR sent at once, and the socket closed while the client was still
// sending, would draw a reset - and a reset throws away what the client
// had not read yet, the ERROR with it. Then the client is let hang up.
#define NP_REFUSE_MAX  4            // at once; more are closed unanswered

static volatile LONG g_refusing;

static DWORD WINAPI RefuseThread(LPVOID arg) {
    NpLookup* l = (NpLookup*)arg;
    EmuNetU8 buf[512];
    char ipstr[32], msg[EMUNET_NAME_MAX];
    int type = 0, len = 0;
    EmuNetIpToStr(l->ip, ipstr, sizeof(ipstr));
    // Any first record will do: a stranger is told no, whatever it sent.
    if (EmuNetCtlRecv(l->s, 2000, &type, buf, (int)sizeof(buf), &len) == 1) {
        const EmuNetU32 t0 = NowMs();
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    "%s is not on this Netplay's allowed list: allow it from the Netplay's "
                    "tray icon", ipstr);
        SendError(l->s, EMUNET_E_NOT_ALLOWED, msg);
        while (!g_quit && NowMs() - t0 < 1000 &&
               EmuNetCtlRecv(l->s, 100, &type, buf, (int)sizeof(buf), &len) >= 0) {
        }
    }
    EmuSockClose(l->s);
    free(l);
    InterlockedDecrement(&g_refusing);
    return 0;
}

static void ServeRefused(EmuSock s, EmuNetU32 ip) {
    NpLookup* l = NULL;
    HANDLE th = NULL;
    if (NpRefusalNote(ip)) {
        char str[32];
        EmuNetIpToStr(ip, str, sizeof(str));
        NpLog("refused %s: not on the allowed list", str);
        if (g_notify_wnd) PostMessageW(g_notify_wnd, g_notify_msg, 0, (LPARAM)ip);
    }
    if (InterlockedIncrement(&g_refusing) <= NP_REFUSE_MAX) {
        l = (NpLookup*)malloc(sizeof(*l));
        if (l) {
            l->s  = s;
            l->ip = ip;
            th = CreateThread(NULL, 0, RefuseThread, l, 0, NULL);
        }
    }
    if (th) {
        CloseHandle(th);                  // it ends by itself
        return;
    }
    free(l);
    InterlockedDecrement(&g_refusing);
    EmuSockClose(s);
}

// Every connection that arrives: served as a lookup while a session runs,
// or refused - before anything else - when its address is not allowed.
static void ServeExtra(EmuSock s, EmuNetU32 ip) {
    if (NpIsAllowed(ip)) ServeLookup(s, ip);
    else                 ServeRefused(s, ip);
}

// ---- the stream ------------------------------------------------------------

// Caller holds no lock. Stops the output first (its thread reads `recv`),
// then frees what is left. The network thread no longer sees the stream
// once `recv` is NULL under the lock.
// ---- the strips ------------------------------------------------------------

static void PeakMax(volatile LONG* p, LONG v) {
    LONG cur = *p;
    while (v > cur) {
        const LONG was = InterlockedCompareExchange(p, v, cur);
        if (was == cur) break;
        cur = was;
    }
}

// One block through a strip, in place, on its audio thread: mono first,
// then the fader and the balance (model/emusbk_strip_dsp.h, the hub's
// rules), ramped across the block from the last block's gains so a move
// does not click; then the int32 clamp. At unity - 0 dB, centre, no mute,
// no mono - every gain is exactly 1.0 and the samples come back bit for
// bit. Peaks are taken before the clamp, as the mixer's master meters, so
// an over shows how far over it went.
static void StripRun(NpStripDsp* s, EmuNetI32* stereo, unsigned frames) {
    const long cdb  = s->gain_cdb;
    const long pan  = s->pan;
    const int  mute = s->mute != 0;
    const int  mono = s->mono != 0;
    const long src  = s->mono_src;
    const int  meter = g_meters_on != 0;
    double tgl, tgr, gl, gr, stepl, stepr, pk[2] = { 0.0, 0.0 };
    int clip[2] = { 0, 0 };
    unsigned f;

    if (frames == 0) return;
    EmuStripBalance(mute ? 0.0 : EmuStripGainLinear(cdb), pan, &tgl, &tgr);
    if (!s->primed) {
        s->cur_gl = tgl;
        s->cur_gr = tgr;
        s->primed = 1;
    }
    gl    = s->cur_gl;
    gr    = s->cur_gr;
    stepl = (tgl - gl) / (double)frames;
    stepr = (tgr - gr) / (double)frames;
    for (f = 0; f < frames; f++) {
        double v[2];
        int c;
        v[0] = (double)stereo[f * 2u];
        v[1] = (double)stereo[f * 2u + 1u];
        if (mono) EmuStripMono(src, &v[0], &v[1]);
        v[0] *= gl;
        v[1] *= gr;
        for (c = 0; c < 2; c++) {
            double x = v[c];
            if (meter) {
                const double a = x < 0.0 ? -x : x;
                if (a > pk[c]) pk[c] = a;
            }
            // The signed bounds: -2147483648 is a legal sample.
            if (x > 2147483647.0)  { x = 2147483647.0;  clip[c] = 1; }
            if (x < -2147483648.0) { x = -2147483648.0; clip[c] = 1; }
            stereo[f * 2u + (unsigned)c] = (EmuNetI32)(x >= 0.0 ? x + 0.5 : x - 0.5);
        }
        gl += stepl;
        gr += stepr;
    }
    s->cur_gl = tgl;
    s->cur_gr = tgr;
    if (meter) {
        PeakMax(&s->peak[0], (LONG)EmuPeakCentiDb(pk[0]));
        PeakMax(&s->peak[1], (LONG)EmuPeakCentiDb(pk[1]));
        if (clip[0]) InterlockedExchange(&s->clip[0], 1);
        if (clip[1]) InterlockedExchange(&s->clip[1], 1);
    }
}

void NpStripSet(int which, const NpStripCfg* c) {
    NpStripDsp* s;
    if (which != NP_STRIP_OUT && which != NP_STRIP_IN) return;
    s = &g_strip[which];
    InterlockedExchange(&s->gain_cdb, c->gain_cdb < EMUSBK_STRIP_GAIN_MIN ? EMUSBK_STRIP_GAIN_MIN
                                    : c->gain_cdb > EMUSBK_STRIP_GAIN_MAX ? EMUSBK_STRIP_GAIN_MAX
                                    : c->gain_cdb);
    InterlockedExchange(&s->pan, c->pan < EMUSBK_STRIP_PAN_MIN ? EMUSBK_STRIP_PAN_MIN
                               : c->pan > EMUSBK_STRIP_PAN_MAX ? EMUSBK_STRIP_PAN_MAX : c->pan);
    InterlockedExchange(&s->mute, c->mute ? 1 : 0);
    InterlockedExchange(&s->mono, c->mono ? 1 : 0);
    InterlockedExchange(&s->mono_src, c->mono_src == EMUSBK_MONO_LEFT || c->mono_src == EMUSBK_MONO_RIGHT
                                      ? c->mono_src : EMUSBK_MONO_FOLD);
}

void NpMetersEnable(int on) {
    int w, c;
    if (!on) {
        InterlockedExchange(&g_meters_on, 0);
        return;
    }
    // From nothing: no peak of an earlier opening is shown.
    for (w = 0; w < 2; w++) {
        for (c = 0; c < 2; c++) {
            InterlockedExchange(&g_strip[w].peak[c], EMUSBK_PEAK_SILENT);
            InterlockedExchange(&g_strip[w].clip[c], 0);
        }
    }
    InterlockedExchange(&g_meters_on, 1);
}

void NpPeaksTake(int which, long cdb[2], int clip[2]) {
    int c;
    if (which != NP_STRIP_OUT && which != NP_STRIP_IN) return;
    for (c = 0; c < 2; c++) {
        cdb[c]  = InterlockedExchange(&g_strip[which].peak[c], EMUSBK_PEAK_SILENT);
        clip[c] = InterlockedExchange(&g_strip[which].clip[c], 0) != 0;
    }
}

// The device's name, for the tray's panel: the endpoint with `id`, or the
// default one of its direction for "" (the default is listed shared). An
// ASIO pair the list does not have yet is called by its id, less the prefix
// ("ASIO Fireface USB|3").
static void EndpointName(const char* id, unsigned direction, char* out, size_t cap) {
    EmuNetEndpoint* eps = (EmuNetEndpoint*)malloc(NP_MAX_ENDPOINTS * sizeof(EmuNetEndpoint));
    int n, i;
    out[0] = '\0';
    if (NpAsioIsId(id)) strncpy_s(out, cap, id + sizeof(EMU_ASIO_ID_PREFIX) - 1, _TRUNCATE);
    if (!eps) return;
    n = ListAll(eps);
    for (i = 0; i < n; i++) {
        if (eps[i].direction != direction) continue;
        if (id[0] ? strcmp(eps[i].id, id) == 0
                  : (eps[i].flags & EMUNET_EPF_DEFAULT) && eps[i].mode == EMUNET_MODE_SHARED) {
            strncpy_s(out, cap, eps[i].name, _TRUNCATE);
            break;
        }
    }
    free(eps);
}

static void StreamCloseOut(void) {
    EmuNetRecv* recv;
    NpDevOut* out;
    EmuNetI32* scratch;
    EnterCriticalSection(&g_s.lock);
    recv    = g_s.recv;
    out     = g_s.out;
    scratch = g_s.scratch;
    g_s.recv = NULL;
    g_s.out  = NULL;
    g_s.scratch = NULL;
    LeaveCriticalSection(&g_s.lock);
    if (!recv && !out) return;
    if (!DevOutClose(out)) return;          // its thread still reads recv: leak both
    EmuNetRecvClose(recv);
    free(scratch);
    g_strip[NP_STRIP_OUT].primed = 0;       // the next stream starts at its level, no ramp
    NpLog("output stream closed");
}

// A capture thread that did not stop (audit 3 N2): it still writes the
// packet state in g_s (in_acc, in_acc_n, in_fpp, in_pkt), so no input may
// open over it until the Netplay restarts. The session thread's own.
static int g_in_stuck;

// The IN stream's end. The capture thread is the only one that touches
// its packet state, so it is stopped before anything is freed.
static void StreamCloseIn(void) {
    NpDevIn* in;
    EnterCriticalSection(&g_s.lock);
    in = g_s.in;
    g_s.in = NULL;
    LeaveCriticalSection(&g_s.lock);
    if (!in) return;
    if (!DevInClose(in)) {                  // its thread still writes the packet state: leak it
        g_in_stuck = 1;
        NpLog("input stream: its capture thread did not stop - no input opens until the "
              "Netplay restarts");
        return;
    }
    free(g_s.in_acc);
    free(g_s.in_pkt);
    g_s.in_acc = NULL;
    g_s.in_pkt = NULL;
    g_strip[NP_STRIP_IN].primed = 0;
    NpLog("input stream closed");
}

// Capture thread: frames into packets of `in_fpp`, each sent to the
// address the client's latest HERE came from. Until one has come there
// is nowhere to send, and the packet is dropped (its sequence number
// still counts, so the client sees the gap as loss, not as time).
static void OnCapture(void* user, const EmuNetI32* stereo, unsigned frames) {
    NpSession* s = (NpSession*)user;
    while (frames > 0) {
        unsigned k = s->in_fpp - s->in_acc_n;
        if (k > frames) k = frames;
        memcpy(s->in_acc + (size_t)s->in_acc_n * 2u, stereo, (size_t)k * 2u * sizeof(EmuNetI32));
        s->in_acc_n += k;
        stereo      += (size_t)k * 2u;
        frames      -= k;
        if (s->in_acc_n == s->in_fpp) {
            int n, known;
            EmuNetU32 ip;
            EmuNetU16 port;
            EnterCriticalSection(&s->here_lock);
            known = s->here_known;
            ip    = s->here_ip;
            port  = s->here_port;
            LeaveCriticalSection(&s->here_lock);
            // The IN strip on the whole packet, in its own buffer.
            StripRun(&g_strip[NP_STRIP_IN], s->in_acc, s->in_fpp);
            n = EmuRtpWriteHeader(s->in_pkt, s->in_bytes == 3 ? EMUNET_PT_L24 : EMUNET_PT_L16,
                                  s->in_first, s->in_seq, s->in_ts, s->token);
            EmuRtpPack(s->in_acc, (int)(s->in_fpp * 2u), (int)s->in_bytes, s->in_pkt + n);
            n += (int)(s->in_fpp * 2u * s->in_bytes);
            if (known) EmuUdpSendTo(g_udp, ip, port, s->in_pkt, n);
            s->in_first = 0;
            s->in_seq++;
            s->in_ts += s->in_fpp;
            s->in_acc_n = 0;
            InterlockedIncrement(&s->in_packets);
            InterlockedExchangeAdd(&s->in_frames, (LONG)s->in_fpp);
        }
    }
}

// The format checks both directions share. 0 = fine, else the reason.
static const char* FormatRefused(const EmuNetOpen* m, unsigned latency_ms) {
    if (m->channels != 2 || (m->bytes_per_sample != 2 && m->bytes_per_sample != 3) ||
        m->rate < 8000 || m->rate > 384000 || m->frames_per_packet == 0 ||
        m->frames_per_packet * m->channels * m->bytes_per_sample > EMUNET_AUDIO_MAX_JUMBO ||
        latency_ms > 2000) {
        return "stereo, L16 or L24, 8 to 384 kHz, latency up to 2000 ms";
    }
    return NULL;
}

static void OpenOut(const EmuNetOpen* m, EmuNetOpenAck* a) {
    EmuNetRecv* recv = NULL;
    NpDevOut* out = NULL;
    EmuNetI32* scratch = NULL;
    NpOpened op;
    const unsigned latency_ms = m->latency_ms ? m->latency_ms : NP_DEFAULT_LATENCY_MS;
    const char* why;
    unsigned cushion;
    char name[EMUNET_NAME_MAX];

    memset(&op, 0, sizeof(op));
    StreamCloseOut();                       // a second OPEN replaces the stream
    why = FormatRefused(m, latency_ms);
    if (why) {
        a->result = EMUNET_E_FORMAT;
        EmuNetStrCopy(a->message, (int)sizeof(a->message), why);
        goto done;
    }
    cushion = (unsigned)((unsigned long long)m->rate * latency_ms / 1000u);
    if (cushion < m->frames_per_packet * 2u) cushion = m->frames_per_packet * 2u;
    recv    = EmuNetRecvOpen(m->rate, m->frames_per_packet, cushion);
    scratch = (EmuNetI32*)malloc((size_t)m->frames_per_packet * 2u * sizeof(EmuNetI32));
    if (!recv || !scratch) {
        a->result = EMUNET_E_DEVICE;
        EmuNetStrCopy(a->message, (int)sizeof(a->message), "out of memory");
        goto done;
    }
    // PACED: the client follows this device's clock (by the backlog STATUS
    // reports), so the frames play as they come - no servo, no converter.
    if (m->flags & EMUNET_OPEN_PACED) EmuNetRecvSetPaced(recv, 1);
    out = DevOutOpen(m->id, m->rate, m->bytes_per_sample, recv, &op,
                     a->message, (int)sizeof(a->message));
    if (!out) {
        a->result = EMUNET_E_DEVICE;
        goto done;
    }
    EndpointName(m->id, EMUNET_DIR_OUT, name, sizeof(name));

    EnterCriticalSection(&g_s.lock);
    g_s.out_dev_rate   = op.device_rate;
    g_s.out_mode       = op.mode;
    g_s.out_paced      = (m->flags & EMUNET_OPEN_PACED) != 0;
    strncpy_s(g_s.out_name, sizeof(g_s.out_name), name, _TRUNCATE);
    g_s.recv           = recv;
    g_s.out            = out;
    g_s.scratch        = scratch;
    g_s.scratch_frames = m->frames_per_packet;
    g_s.bytes          = m->bytes_per_sample;
    g_s.fpp            = m->frames_per_packet;
    g_s.rate           = m->rate;
    g_s.latency_frames = cushion + op.device_frames;
    EmuRtpSeqReset(&g_s.seq);
    LeaveCriticalSection(&g_s.lock);
    recv = NULL;
    scratch = NULL;

    a->result         = EMUNET_OK;
    a->device_rate    = op.device_rate;
    a->latency_frames = g_s.latency_frames;
    a->mode           = op.mode;
    a->device_format  = op.format;
    a->flags          = m->flags & EMUNET_OPEN_PACED;
    NpLog("output open: %lu Hz, L%u, %u frames/packet, cushion %u ms, device %lu Hz, %s%s",
          (unsigned long)m->rate, m->bytes_per_sample * 8u, m->frames_per_packet,
          latency_ms, (unsigned long)op.device_rate, ModeWord(op.mode),
          (m->flags & EMUNET_OPEN_PACED) ? ", paced (the client follows this clock)" : "");
done:
    EmuNetRecvClose(recv);
    free(scratch);
}

static void OpenIn(const EmuNetOpen* m, EmuNetOpenAck* a) {
    NpOpened op;
    NpDevIn* in;
    char name[EMUNET_NAME_MAX];
    const char* why = FormatRefused(m, 0);
    memset(&op, 0, sizeof(op));
    StreamCloseIn();
    // Not over a capture thread that is still running (g_in_stuck): the
    // packet state below is the one it writes.
    if (g_in_stuck) {
        a->result = EMUNET_E_DEVICE;
        EmuNetStrCopy(a->message, (int)sizeof(a->message),
                      "the last input did not stop - restart the Netplay");
        return;
    }
    if (why) {
        a->result = EMUNET_E_FORMAT;
        EmuNetStrCopy(a->message, (int)sizeof(a->message), why);
        return;
    }
    // The packet state is the capture thread's from its start: set before.
    g_s.in_bytes = m->bytes_per_sample;
    g_s.in_fpp   = m->frames_per_packet;
    g_s.in_rate  = m->rate;
    g_s.in_seq   = (EmuNetU16)NowMs();
    g_s.in_ts    = NowMs() * 7u;
    g_s.in_first = 1;
    g_s.in_acc_n = 0;
    g_s.in_packets = 0;
    g_s.in_frames  = 0;
    g_s.in_acc = (EmuNetI32*)malloc((size_t)m->frames_per_packet * 2u * sizeof(EmuNetI32));
    g_s.in_pkt = (EmuNetU8*)malloc(EMUNET_UDP_MAX);
    if (!g_s.in_acc || !g_s.in_pkt) {
        free(g_s.in_acc); free(g_s.in_pkt);
        g_s.in_acc = NULL; g_s.in_pkt = NULL;
        a->result = EMUNET_E_DEVICE;
        EmuNetStrCopy(a->message, (int)sizeof(a->message), "out of memory");
        return;
    }
    in = DevInOpen(m->id, m->rate, m->bytes_per_sample, OnCapture, &g_s, &op,
                   a->message, (int)sizeof(a->message));
    if (!in) {
        free(g_s.in_acc); free(g_s.in_pkt);
        g_s.in_acc = NULL; g_s.in_pkt = NULL;
        a->result = EMUNET_E_DEVICE;
        return;
    }
    EndpointName(m->id, EMUNET_DIR_IN, name, sizeof(name));
    EnterCriticalSection(&g_s.lock);
    g_s.in_dev_rate = op.device_rate;
    g_s.in_mode     = op.mode;
    strncpy_s(g_s.in_name, sizeof(g_s.in_name), name, _TRUNCATE);
    g_s.in = in;
    LeaveCriticalSection(&g_s.lock);
    a->result         = EMUNET_OK;
    a->device_rate    = op.device_rate;
    a->latency_frames = op.device_frames + m->frames_per_packet;
    a->mode           = op.mode;
    a->device_format  = op.format;
    NpLog("input open: %lu Hz, L%u, %u frames/packet, %s",
          (unsigned long)m->rate, m->bytes_per_sample * 8u, m->frames_per_packet,
          ModeWord(op.mode));
}

static void HandleOpen(EmuNetR* r) {
    EmuNetOpen m;
    EmuNetOpenAck a;
    EmuNetU8 buf[512];
    EmuNetW w;
    EmuNetDecOpen(r, &m);
    memset(&a, 0, sizeof(a));
    a.direction = m.direction;
    if (m.direction == EMUNET_DIR_IN && g_s.version >= 2) {
        OpenIn(&m, &a);
    } else if (m.direction == EMUNET_DIR_OUT) {
        OpenOut(&m, &a);
    } else {
        a.result = EMUNET_E_PROTOCOL;
        EmuNetStrCopy(a.message, (int)sizeof(a.message), "no such direction");
    }
    if (a.result != EMUNET_OK) NpLog("open refused: %s", a.message);
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    EmuNetEncOpenAck(&w, &a);
    Send(EMUNET_MSG_OPEN_ACK, &w);
}

static void HandleStop(EmuNetR* r) {
    const unsigned dir = EmuNetGetU8(r);
    if (dir == EMUNET_DIR_OUT) StreamCloseOut();
    else if (dir == EMUNET_DIR_IN) StreamCloseIn();
}

static void HandleList(void) {
    // The session's thread only (lookups have their own buffers).
    static EmuNetEndpoint eps[NP_MAX_ENDPOINTS];
    static EmuNetU8 buf[EMUNET_CTL_MAX_PAYLOAD];
    EmuNetW w;
    int sent;
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    sent = EncodeList(&w, g_s.version, eps);
    Send(EMUNET_MSG_LIST, &w);
    NpLog("listed %d endpoint(s)", sent);
}

static void HandleStatus(void) {
    EmuNetStatus st;
    EmuNetRecvStats rs;
    EmuNetU8 buf[128];
    EmuNetW w;
    memset(&st, 0, sizeof(st));
    EnterCriticalSection(&g_s.lock);
    if (g_s.recv) {
        EmuNetRecvGetStats(g_s.recv, &rs);
        st.state          = rs.state;
        st.underruns      = rs.underruns;
        st.overruns       = rs.overruns;
        st.backlog_frames = rs.backlog_frames;
        st.servo_ppm      = rs.servo_ppm;
        st.packets        = g_s.seq.received;
        st.lost           = g_s.seq.lost;
        st.late           = g_s.seq.late;
        st.latency_frames = g_s.latency_frames;
        if (g_s.out && DevOutFailed(g_s.out)) st.state = EMUNET_ST_IDLE;
    }
    if (g_s.in) {
        int known;
        EnterCriticalSection(&g_s.here_lock);
        known = g_s.here_known;
        LeaveCriticalSection(&g_s.here_lock);
        // Playing once the client has said where to send it.
        st.in_state    = DevInFailed(g_s.in) ? EMUNET_ST_IDLE
                       : known ? EMUNET_ST_PLAYING : EMUNET_ST_BUFFERING;
        st.in_packets  = (EmuNetU32)g_s.in_packets;
        st.in_glitches = (EmuNetU32)DevInGlitches(g_s.in);
        st.in_frames   = (EmuNetU32)g_s.in_frames;
    }
    LeaveCriticalSection(&g_s.lock);
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    EmuNetEncStatus(&w, &st);
    Send(EMUNET_MSG_STATUS, &w);
}

// ---- the network thread --------------------------------------------------

static void OnProbe(const EmuRtpPacket* p, int datagram_bytes) {
    EmuNetU8 buf[16];
    EmuNetW w;
    EmuNetR r;
    EmuNetU32 id;
    EmuNetRInit(&r, p->payload, p->payload_bytes);
    id = EmuNetGetU32(&r);
    EmuNetWInit(&w, buf, (int)sizeof(buf));
    EmuNetPutU32(&w, id);
    EmuNetPutU16(&w, (unsigned)datagram_bytes);
    Send(EMUNET_MSG_PROBE_ACK, &w);
    NpLog("probe %lu: %d bytes arrived", (unsigned long)id, datagram_bytes);
}

static void OnAudio(const EmuRtpPacket* p) {
    unsigned frame_bytes = 2u * g_s.bytes;
    unsigned frames;
    EmuNetU32 fill;
    if ((p->pt == EMUNET_PT_L24) != (g_s.bytes == 3) ||
        p->payload_bytes <= 0 || (unsigned)p->payload_bytes % frame_bytes != 0)
        return;
    frames = (unsigned)p->payload_bytes / frame_bytes;
    if (frames > g_s.scratch_frames) return;
    if (g_drop_pct && (unsigned)(rand() % 100) < g_drop_pct) return;
    if (EmuRtpSeqCheck(&g_s.seq, p->seq, p->ts, (int)frames, &fill) < 0) return;
    EmuRtpUnpack(p->payload, (int)(frames * 2u), (int)g_s.bytes, g_s.scratch);
    StripRun(&g_strip[NP_STRIP_OUT], g_s.scratch, frames);
    EmuNetRecvWrite(g_s.recv, g_s.scratch, frames, fill, EmuNetNowNs());
}

static DWORD WINAPI NetThread(LPVOID arg) {
    static EmuNetU8 pkt[EMUNET_UDP_MAX + 64];
    (void)arg;
    while (!g_quit) {
        EmuNetU32 ip = 0;
        EmuNetU16 port = 0;
        EmuRtpPacket p;
        int n = EmuUdpRecvFrom(g_udp, pkt, (int)sizeof(pkt), 200, &ip, &port);
        if (n <= 0) continue;
        if (EmuRtpParse(pkt, n, &p) != 0) continue;
        EnterCriticalSection(&g_s.lock);
        // Only the session's own peer, with the session's token.
        if (g_s.active && ip == g_s.peer_ip && p.ssrc == g_s.token) {
            if (p.pt == EMUNET_PT_PROBE) {
                OnProbe(&p, n);
            } else if (p.pt == EMUNET_PT_HERE) {
                // Where the IN stream goes: the latest one wins (a client
                // whose socket moved says so with its next HERE).
                EnterCriticalSection(&g_s.here_lock);
                if (!g_s.here_known || g_s.here_port != port) {
                    char s[32];
                    EmuNetIpToStr(ip, s, sizeof(s));
                    NpLog("input stream goes to %s:%u", s, (unsigned)port);
                }
                g_s.here_known = 1;
                g_s.here_ip    = ip;
                g_s.here_port  = port;
                LeaveCriticalSection(&g_s.here_lock);
            } else if (g_s.recv) {
                OnAudio(&p);
            }
        }
        LeaveCriticalSection(&g_s.lock);
    }
    return 0;
}

// ---- the session -----------------------------------------------------------

static void SessionEnd(const char* why) {
    StreamCloseOut();
    StreamCloseIn();
    EnterCriticalSection(&g_s.lock);
    g_s.active = 0;
    LeaveCriticalSection(&g_s.lock);
    EnterCriticalSection(&g_s.here_lock);
    g_s.here_known = 0;
    LeaveCriticalSection(&g_s.here_lock);
    EnterCriticalSection(&g_s.send_lock);
    EmuSockClose(g_s.ctl);
    g_s.ctl = EMUNET_BAD_SOCK;
    LeaveCriticalSection(&g_s.send_lock);
    NpLog("session ended: %s", why);
}

static void RunSession(EmuSock c, EmuNetU32 ip) {
    static EmuNetU8 buf[EMUNET_CTL_MAX_PAYLOAD];
    char ipstr[32];
    int said_hello = 0;
    EmuNetU32 last = NowMs();
    EmuNetU32 last_report = NowMs();
    EmuNetIpToStr(ip, ipstr, sizeof(ipstr));

    EnterCriticalSection(&g_s.lock);
    g_s.ctl     = c;
    g_s.peer_ip = ip;
    g_s.token   = NewToken();
    g_s.active  = 1;
    LeaveCriticalSection(&g_s.lock);
    NpLog("session from %s", ipstr);

    while (!g_quit) {
        int type = 0, len = 0;
        int r = EmuNetCtlRecv(c, 200, &type, buf, (int)sizeof(buf), &len);
        EmuNetU32 extra_ip = 0;
        EmuSock extra = EmuTcpAccept(g_listen, 0, &extra_ip);

        // Anyone else allowed may look (who we are, what we offer), not play.
        if (extra != EMUNET_BAD_SOCK) ServeExtra(extra, extra_ip);

        if (r < 0) { SessionEnd("the client went away"); return; }

        // Taken off the allowed list (the tray) while it plays: it ends now,
        // and is told why.
        if (!NpIsAllowed(ip)) {
            EnterCriticalSection(&g_s.send_lock);
            SendError(c, EMUNET_E_NOT_ALLOWED, "this computer was taken off the Netplay's allowed list");
            LeaveCriticalSection(&g_s.send_lock);
            SessionEnd("no longer on the allowed list");
            return;
        }

        // While a stream plays, a line every 10 s: the log is how a run is
        // read when the sender (the hub) logs nothing in a prod build.
        if (NowMs() - last_report >= 10000) {
            last_report = NowMs();
            EnterCriticalSection(&g_s.lock);
            if (g_s.recv) {
                EmuNetRecvStats rs;
                EmuNetRecvGetStats(g_s.recv, &rs);
                NpLog("%s  packets %lu  lost %lu  late %lu  underruns %lu  overruns %lu  "
                      "backlog %lu/%lu  servo %+ld ppm%s",
                      rs.state == EMUNET_ST_PLAYING ? "playing" : "buffering",
                      (unsigned long)g_s.seq.received, (unsigned long)g_s.seq.lost,
                      (unsigned long)g_s.seq.late, (unsigned long)rs.underruns,
                      (unsigned long)rs.overruns, (unsigned long)rs.backlog_frames,
                      (unsigned long)rs.target_frames, (long)rs.servo_ppm,
                      rs.saturated ? " (rail)" : "");
            }
            if (g_s.in) {
                NpLog("input  packets %ld  frames %ld  glitches %lu",
                      (long)g_s.in_packets, (long)g_s.in_frames,
                      DevInGlitches(g_s.in));
            }
            LeaveCriticalSection(&g_s.lock);
        }

        if (r == 0) {
            if (NowMs() - last > EMUNET_SESSION_TIMEOUT_MS) {
                SessionEnd("the client went silent");
                return;
            }
            if (g_s.out && DevOutFailed(g_s.out)) {
                EnterCriticalSection(&g_s.send_lock);
                SendError(c, EMUNET_E_DEVICE, "the output device failed");
                LeaveCriticalSection(&g_s.send_lock);
                StreamCloseOut();
            }
            if (g_s.in && DevInFailed(g_s.in)) {
                EnterCriticalSection(&g_s.send_lock);
                SendError(c, EMUNET_E_DEVICE, "the input device failed");
                LeaveCriticalSection(&g_s.send_lock);
                StreamCloseIn();
            }
            continue;
        }
        last = NowMs();
        {
            EmuNetR rd;
            EmuNetRInit(&rd, buf, len);
            if (!said_hello && type != EMUNET_MSG_HELLO) {
                EnterCriticalSection(&g_s.send_lock);
                SendError(c, EMUNET_E_PROTOCOL, "HELLO first");
                LeaveCriticalSection(&g_s.send_lock);
                SessionEnd("no hello");
                return;
            }
            switch (type) {
            case EMUNET_MSG_HELLO: {
                EmuNetHello h;
                EmuNetHelloAck a;
                EmuNetU8 out[512];
                EmuNetW w;
                EmuNetDecHello(&rd, &h);
                // The session speaks the lower of the two versions.
                g_s.version = EmuNetSessionVersion(h.version);
                if (!g_s.version) {
                    EnterCriticalSection(&g_s.send_lock);
                    SendError(c, EMUNET_E_VERSION, "protocol version not supported");
                    LeaveCriticalSection(&g_s.send_lock);
                    SessionEnd("wrong protocol version");
                    return;
                }
                FillHelloAck(&a, g_s.version, g_s.token);
                EmuNetWInit(&w, out, (int)sizeof(out));
                EmuNetEncHelloAck(&w, &a);
                Send(EMUNET_MSG_HELLO_ACK, &w);
                said_hello = 1;
                NpLog("hello from \"%s\" (protocol %u)", h.name, g_s.version);
                break;
            }
            case EMUNET_MSG_LIST_REQ:   HandleList();   break;
            case EMUNET_MSG_OPEN:       HandleOpen(&rd); break;
            case EMUNET_MSG_STOP:       HandleStop(&rd); break;
            case EMUNET_MSG_STATUS_REQ: HandleStatus(); break;
            case EMUNET_MSG_CLOSE:      SessionEnd("closed by the client"); return;
            default: break;             // a newer client's message: skipped
            }
        }
    }
    SessionEnd("the Netplay is stopping");
}

// ---- the program's calls (emusbk_netplayd_app.h) ---------------------------

void NpStateGet(NpState* st) {
    memset(st, 0, sizeof(*st));
    EnterCriticalSection(&g_s.lock);
    st->active = g_s.active;
    st->peer   = g_s.peer_ip;
    st->out_on = g_s.out != NULL;
    st->in_on  = g_s.in != NULL;
    if (st->out_on) {
        st->out_rate      = g_s.rate;
        st->out_bits      = g_s.bytes * 8u;
        st->out_dev_rate  = g_s.out_dev_rate;
        st->out_mode      = g_s.out_mode;
        st->out_paced     = g_s.out_paced;
        strncpy_s(st->out_name, sizeof(st->out_name), g_s.out_name, _TRUNCATE);
    }
    if (st->in_on) {
        st->in_rate      = g_s.in_rate;
        st->in_bits      = g_s.in_bytes * 8u;
        st->in_dev_rate  = g_s.in_dev_rate;
        st->in_mode      = g_s.in_mode;
        strncpy_s(st->in_name, sizeof(st->in_name), g_s.in_name, _TRUNCATE);
    }
    LeaveCriticalSection(&g_s.lock);
}

void NpInit(void) {
    InitializeCriticalSection(&g_s.lock);
    InitializeCriticalSection(&g_s.send_lock);
    InitializeCriticalSection(&g_s.here_lock);
    InitializeCriticalSection(&g_allow_lock);
    InitializeCriticalSection(&g_asio_lock);
    g_s.ctl = EMUNET_BAD_SOCK;
    srand((unsigned)NowMs());
    {
        int w, c;
        for (w = 0; w < 2; w++) {
            for (c = 0; c < 2; c++) g_strip[w].peak[c] = EMUSBK_PEAK_SILENT;
        }
    }
}

// The accept loop: one session at a time, a refusal for an address that
// is not allowed.
static DWORD WINAPI ServerThread(LPVOID arg) {
    (void)arg;
    while (!g_quit) {
        EmuNetU32 ip = 0;
        EmuSock c = EmuTcpAccept(g_listen, 250, &ip);
        if (c == EMUNET_BAD_SOCK) continue;
        if (!NpIsAllowed(ip)) {
            ServeRefused(c, ip);
            continue;
        }
        RunSession(c, ip);
    }
    return 0;
}

int NpServerStart(EmuNetU16 port, unsigned wait_ms, unsigned drop_pct, HWND notify_wnd,
                  UINT notify_msg) {
    const EmuNetU32 t0 = NowMs();
    // Again after an NpServerStop (a new port from the tray): the threads
    // of the last run have been joined; what is left of it (a lookup or a
    // refusal finishing) ends by its own timeouts.
    InterlockedExchange(&g_quit, 0);
    g_drop_pct   = drop_pct > 100 ? 100 : drop_pct;
    g_notify_wnd = notify_wnd;
    g_notify_msg = notify_msg;
    if (!g_net_up) {
        if (EmuNetInit() != 0) {
            NpLog("Winsock failed to start");
            return -1;
        }
        g_net_up = 1;
    }
    // A Netplay starting while an earlier one is still letting go of the
    // port (`wait_ms`): retried a moment before the port is called taken.
    for (;;) {
        g_listen = EmuTcpListen(port);
        g_udp    = EmuUdpBind(port);
        if (g_listen != EMUNET_BAD_SOCK && g_udp != EMUNET_BAD_SOCK) break;
        EmuSockClose(g_listen);
        EmuSockClose(g_udp);
        g_listen = EMUNET_BAD_SOCK;
        g_udp    = EMUNET_BAD_SOCK;
        if (NowMs() - t0 >= wait_ms) {
            NpLog("port %u is in use or not allowed", (unsigned)port);
            return -1;                      // Winsock stays up: NpServerShutdown ends it
        }
        Sleep(250);
    }
    g_net_thread = CreateThread(NULL, 0, NetThread, NULL, 0, NULL);
    g_server_thread = g_net_thread ? CreateThread(NULL, 0, ServerThread, NULL, 0, NULL) : NULL;
    if (!g_server_thread) {
        NpLog("cannot start the network threads");
        NpServerStop();
        return -1;
    }
    NpLog("listening on port %u (TCP control, UDP audio)%s", (unsigned)port,
          g_drop_pct ? " - TEST: dropping packets" : "");
    if (g_drop_pct) NpLog("dropping %u%% of audio packets on arrival", g_drop_pct);
    AsioListRefresh();                      // ready before the first Find, most often
    return 0;
}

int NpServerStop(void) {
    int joined = 1;
    InterlockedExchange(&g_quit, 1);
    // The session ends within its 200 ms receive and its streams' bounded
    // closes; the network thread within its 200 ms receive. A thread that
    // does not stop keeps the sockets it reads: they are leaked, not closed
    // under it.
    if (g_server_thread) {
        if (WaitForSingleObject(g_server_thread, 8000) == WAIT_OBJECT_0) CloseHandle(g_server_thread);
        else joined = 0;
        g_server_thread = NULL;
    }
    if (g_net_thread) {
        if (WaitForSingleObject(g_net_thread, 2000) == WAIT_OBJECT_0) CloseHandle(g_net_thread);
        else joined = 0;
        g_net_thread = NULL;
    }
    if (!joined) {
        NpLog("stopping: a thread would not stop - its sockets are left open");
        return 0;
    }
    if (g_listen != EMUNET_BAD_SOCK || g_udp != EMUNET_BAD_SOCK) NpLog("stopping");
    EmuSockClose(g_udp);
    EmuSockClose(g_listen);
    g_udp    = EMUNET_BAD_SOCK;
    g_listen = EMUNET_BAD_SOCK;
    return 1;
}

void NpServerShutdown(void) {
    if (g_net_up) {
        g_net_up = 0;
        EmuNetShutdown();
    }
}
