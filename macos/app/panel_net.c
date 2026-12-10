// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_net.c — VAUXES in the Mac panel (docs/vaux-plan.md): the C
// half of the Vaux dialog - its three far sides, Find endpoints, this Mac's
// devices, the hub's listening port and allowed list - Edit / Delete, and
// the notices for a Vaux that cannot reach its far side. The Windows panel's
// emusbk_panel_vaux.c, its rules and words, for the Swift dialog
// (swift/Vaux.swift).
//
// A Vaux is user settings and nothing else (Vaux\<name>): no slot,
// no registration. model/ reads and writes them (VauxGet / VauxSet
// / VauxRename / VauxForget); hubd's agent reads the same values
// (hub/emusbk_hub_vaux.cpp).
//
// FIND ENDPOINTS asks the Player itself (owner, 2026-11-02), as the hub's
// agent does - HELLO, then LIST_REQ, over net/'s control codec. It blocks
// up to a connect and two replies: Swift calls it off the main thread.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "panel_core.h"
#include "panel_internal.h"
#include "panel_net.h"
#include "../../model/emusbk_model.h"
#include "../../engine/emusbk_contract.h"
#include "../../model/emusbk_status_view.h"
#include "../../net/emusbk_netctl.h"
#include "../../net/emusbk_netplay_id.h"   // the listening port's default: 47000, or 47001 beside a Netplay
#include "../../net/emusbk_netscan.h"      // Scan network's ports and hosts (one copy with Windows)
#include "../netplayd/emusbk_netplayd.h"   // NpCaList: this Mac's devices (the list-only build)

#define NP_CONNECT_MS 2000
#define NP_REPLY_MS   2000
#define NP_OUTAGE_MS  10000ull   // the agent has not streamed for this long: say so

static void U8(const wchar_t* w, char* out, int cap) { EmuWideToUtf8(w ? w : L"", out, (size_t)cap); }

static void Cfg8(const EmuVauxCfg* c, PanelNetCfg* o) {
    memset(o, 0, sizeof(*o));
    o->mode       = (int)c->mode;
    U8(c->host, o->host, sizeof(o->host));
    o->port       = (int)c->port;
    U8(c->endpoint, o->output, sizeof(o->output));
    U8(c->endpoint_name, o->output_name, sizeof(o->output_name));
    o->latency_ms = (int)c->latency_ms;
    U8(c->input, o->input, sizeof(o->input));
    U8(c->input_name, o->input_name, sizeof(o->input_name));
}

static void CfgW(const PanelNetCfg* o, EmuVauxCfg* c) {
    memset(c, 0, sizeof(*c));
    c->mode       = o->mode == PANEL_VAUX_LOCAL  ? EMUSBK_VAUX_MODE_LOCAL
                  : o->mode == PANEL_VAUX_LISTEN ? EMUSBK_VAUX_MODE_LISTEN
                                                 : EMUSBK_VAUX_MODE_NETWORK;
    EmuUtf8ToWide(o->host, c->host, sizeof(c->host) / sizeof(c->host[0]));
    c->port       = o->port > 0 && o->port <= 65535 ? (DWORD)o->port : 0;
    EmuUtf8ToWide(o->output, c->endpoint, sizeof(c->endpoint) / sizeof(c->endpoint[0]));
    EmuUtf8ToWide(o->output_name, c->endpoint_name, sizeof(c->endpoint_name) / sizeof(c->endpoint_name[0]));
    c->latency_ms = o->latency_ms > 0 && o->latency_ms <= 2000 ? (DWORD)o->latency_ms : 0;
    EmuUtf8ToWide(o->input, c->input, sizeof(c->input) / sizeof(c->input[0]));
    EmuUtf8ToWide(o->input_name, c->input_name, sizeof(c->input_name) / sizeof(c->input_name[0]));
}

// ---- the endpoint list's Vauxes ------------------------------------

int PanelVirtIsVaux(int i) {
    EmuModel* m = PanelModel();
    return i >= 0 && i < m->n_virtuals && m->virtuals[i].kind == EMU_SLOT_VAUX;
}

void PanelNetSuggest(char* out, int cap) {
    wchar_t s[80] = L"";
    VauxSuggestName(PanelModel(), s, sizeof(s) / sizeof(s[0]));
    U8(s, out, cap);
}

int PanelNetGet(const char* name, PanelNetCfg* out) {
    wchar_t w[80];
    EmuVauxCfg c;
    EmuUtf8ToWide(name ? name : "", w, 80);
    if (!out || !VauxGet(w, &c)) {
        // A new Vaux starts on a device of this computer: nothing else to
        // install (Windows' VauxDlgProc).
        if (out) { memset(out, 0, sizeof(*out)); out->port = EMUNET_DEFAULT_PORT; out->mode = PANEL_VAUX_LOCAL; }
        return 0;
    }
    Cfg8(&c, out);
    if (!out->port) out->port = EMUNET_DEFAULT_PORT;
    return 1;
}

int PanelNetNameCheck(const char* name, const char* except) {
    wchar_t w[80], x[80];
    EmuUtf8ToWide(name ? name : "", w, 80);
    EmuUtf8ToWide(except ? except : "", x, 80);
    return VauxNameCheck(PanelModel(), w, except && except[0] ? x : NULL);
}

// Windows' VauxDialog after OK: a rename first (it moves the settings
// key and the routes), then the settings land on the moved key. A change of
// case only is no rename: the settings stay under the old spelling.
int PanelNetSave(const char* edit_name, const char* name, const PanelNetCfg* cfg) {
    EmuModel* m = PanelModel();
    wchar_t oldn[80], newn[80];
    const wchar_t* target = newn;
    EmuVauxCfg c;
    EmuUtf8ToWide(name ? name : "", newn, 80);
    EmuUtf8ToWide(edit_name ? edit_name : "", oldn, 80);
    if (oldn[0] && wcscmp(oldn, newn) != 0 && _wcsicmp(oldn, newn) != 0 &&
        !VauxRename(m, oldn, newn))
        return -1;                               // "could not be renamed"
    if (oldn[0] && _wcsicmp(oldn, newn) == 0) target = oldn;
    CfgW(cfg, &c);
    if (!VauxSet(m, target, &c)) return -2;  // "could not be saved"
    PanelReload();
    return 0;
}

void PanelNetForget(const char* name) {
    wchar_t w[80];
    EmuUtf8ToWide(name ? name : "", w, 80);
    VauxForget(PanelModel(), w);
    PanelReload();
}

// ---- Find endpoints ---------------------------------------------------

// One record of `want`, skipping others; a Player ERROR is kept in
// f->message and ends the wait.
static int Expect(PanelNetFound* f, EmuSock s, int want, EmuNetU8* buf, int* len) {
    unsigned waited = 0;
    while (waited < NP_REPLY_MS) {
        int type = 0;
        const int r = EmuNetCtlRecv(s, 100, &type, buf, EMUNET_CTL_MAX_PAYLOAD, len);
        if (r < 0) return 0;
        if (r == 0) { waited += 100; continue; }
        if (type == want) return 1;
        if (type == EMUNET_MSG_ERROR) {
            EmuNetR rd;
            EmuNetError e;
            EmuNetRInit(&rd, buf, *len);
            EmuNetDecError(&rd, &e);
            snprintf(f->message, sizeof(f->message), "%s", e.message);
            f->result = PANEL_NETFIND_ERROR;
            return 0;
        }
    }
    return 0;
}

// Did a hub answer (its HELLO_ACK's `os`), rather than a Netplay? To a
// hub, the default ("") is its ONLY listening Vaux - refused when it has
// several (hub/emusbk_hub_listen.cpp, HubListenHandOver).
int PanelNetIsHub(const char* os) {
    const size_t n = strlen(EMUNET_HUB_OS);
    return os && strncmp(os, EMUNET_HUB_OS, n) == 0 && (os[n] == 0 || os[n] == ',' || os[n] == ' ');
}

// What answered, then its OS, the same way for both (owner, 2026-12-07).
void PanelNetWhoText(const char* os, char* out, int cap) {
    const char* kind = "Netplay";
    if (!out || cap <= 0) return;
    if (!os) os = "";
    if (PanelNetIsHub(os)) {
        kind = "hub";
        os += strlen(EMUNET_HUB_OS);
        while (*os == ',' || *os == ' ') os++;        // ", " (or an older hub's " ")
    }
    if (os[0]) snprintf(out, (size_t)cap, "%s, %s", kind, os);
    else       snprintf(out, (size_t)cap, "%s", kind);
}

// One endpoint as the lists show it - a Netplay's or a hub's from its
// LIST, or this Mac's from NpCaList, the same record. 0 = not an endpoint
// ("" is the default, listed apart).
static int FoundFromEndpoint(PanelNetEndpoint* o, const EmuNetEndpoint* ep) {
    if (!ep->id[0]) return 0;
    o->is_input = ep->direction == EMUNET_DIR_IN;
    snprintf(o->id, sizeof(o->id), "%s", ep->id);
    snprintf(o->name, sizeof(o->name), "%s", ep->name[0] ? ep->name : ep->id);
    // The same device offered twice: say which one has it alone.
    if (ep->mode == EMUNET_MODE_EXCLUSIVE)
        strncat(o->name, " (exclusive)", sizeof(o->name) - strlen(o->name) - 1);
    // A listening Vaux of the audio service there, not a device (item 8).
    if (ep->api == EMUNET_API_VAUX)
        strncat(o->name, " (listening Vaux)", sizeof(o->name) - strlen(o->name) - 1);
    o->is_default = (ep->flags & EMUNET_EPF_DEFAULT) != 0;
    return 1;
}

void PanelNetLocalList(PanelNetFound* out) {
    EmuNetEndpoint* eps;
    int n, i;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->result = PANEL_NETFIND_OK;
    eps = (EmuNetEndpoint*)calloc(PANEL_NET_MAX_FOUND, sizeof(EmuNetEndpoint));
    if (!eps) return;
    n = NpCaList(eps, PANEL_NET_MAX_FOUND);
    for (i = 0; i < n && out->n < PANEL_NET_MAX_FOUND; i++)
        if (FoundFromEndpoint(&out->eps[out->n], &eps[i])) out->n++;
    free(eps);
}

int PanelNetFind(const char* host, int port, PanelNetFound* f) {
    EmuNetU8* buf;
    EmuSock s = EMUNET_BAD_SOCK;
    EmuNetU32 ip = 0;
    int len = 0;
    unsigned version = 1;
    if (!f) return PANEL_NETFIND_INIT;
    memset(f, 0, sizeof(*f));
    if (port <= 0 || port > 65535) port = EMUNET_DEFAULT_PORT;
    buf = (EmuNetU8*)malloc(EMUNET_CTL_MAX_PAYLOAD);
    f->result = PANEL_NETFIND_INIT;
    if (!buf || EmuNetInit() != 0) goto out;
    f->result = PANEL_NETFIND_RESOLVE;
    if (EmuNetResolve(host, &ip) != 0) goto out;
    f->result = PANEL_NETFIND_CONNECT;
    s = EmuTcpConnect(ip, (EmuNetU16)port, NP_CONNECT_MS);
    if (s == EMUNET_BAD_SOCK) goto out;
    f->result = PANEL_NETFIND_NOREPLY;
    {
        EmuNetU8 o[256];
        EmuNetW w;
        EmuNetHello h;
        EmuNetHelloAck a;
        EmuNetR rd;
        memset(&h, 0, sizeof(h));
        h.version = EMUNET_PROTO_VERSION;
        EmuNetStrCopy(h.name, (int)sizeof(h.name), "emusbk panel");
        EmuNetWInit(&w, o, (int)sizeof(o));
        EmuNetEncHello(&w, &h);
        if (EmuNetCtlSend(s, EMUNET_MSG_HELLO, &w) != 0 ||
            !Expect(f, s, EMUNET_MSG_HELLO_ACK, buf, &len))
            goto out;
        EmuNetRInit(&rd, buf, len);
        EmuNetDecHelloAck(&rd, &a);
        version = EmuNetSessionVersion(a.version);
        if (!version) goto out;
        snprintf(f->player, sizeof(f->player), "%s", a.name);
        snprintf(f->os, sizeof(f->os), "%s", a.os);
        f->hub = PanelNetIsHub(f->os);
    }
    if (EmuNetCtlSend(s, EMUNET_MSG_LIST_REQ, NULL) != 0 ||
        !Expect(f, s, EMUNET_MSG_LIST, buf, &len))
        goto out;
    {
        EmuNetR rd;
        unsigned count, i;
        EmuNetRInit(&rd, buf, len);
        count = EmuNetGetU16(&rd);
        for (i = 0; i < count && f->n < PANEL_NET_MAX_FOUND; i++) {
            EmuNetEndpoint ep;
            PanelNetEndpoint* o = &f->eps[f->n];
            memset(&ep, 0, sizeof(ep));
            EmuNetDecEndpoint(&rd, version, &ep);
            if (FoundFromEndpoint(o, &ep)) f->n++;
        }
    }
    f->result = PANEL_NETFIND_OK;
    EmuNetCtlSend(s, EMUNET_MSG_CLOSE, NULL);
out:
    if (s != EMUNET_BAD_SOCK) EmuSockClose(s);
    free(buf);
    return f->result;
}

// ---- the notice, once per outage (owner, 2026-11-02) --------------------
//
// An outage: a ROUTED Vaux whose agent has not streamed for
// NP_OUTAGE_MS (its row exists only while a route touches it). Told once;
// told again only after it has streamed in between. Windows'
// VauxOutageTick, on the panel's 2 s notice pass.

typedef struct {
    wchar_t            col[80];
    unsigned long long down_since;
    int                told;
} NpOutage;

// Was the far side an emusbk hub's listening Vaux when Find last listed it,
// rather than a Netplay? Its stored answer says (Windows' NpVauxFarIsHub).
static int NpVauxFarIsHub(const wchar_t* name) {
    EmuVauxKnown* k = (EmuVauxKnown*)malloc(sizeof(*k));   // ~50 KB: not on the stack
    int hub = 0;
    if (k && VauxKnownGet(name, k)) {
        const size_t n = wcslen(EMUNET_HUB_OS_W);
        hub = wcsncmp(k->os, EMUNET_HUB_OS_W, n) == 0 &&
              (k->os[n] == L'\0' || k->os[n] == L',' || k->os[n] == L' ');
    }
    free(k);
    return hub;
}

static unsigned long long NowMs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}

int PanelNetOutageTake(char* text, int cap) {
    static NpOutage s_out[EMUSBK_MAX_VAUX];
    static NpOutage s_rate[EMUSBK_MAX_VAUX];     // the rate notice's, below
    static unsigned long long s_last;
    EmuModel* m = PanelModel();
    const unsigned long long now = NowMs();
    NpOutage next[EMUSBK_MAX_VAUX];
    int n, i, said = 0;
    if (cap > 0) text[0] = 0;
    // A gap in the ticks (the service was down, the panel asleep): start
    // over rather than call a stale outage.
    if (!m->hub_valid || (s_last && now - s_last > 5000ull)) {
        memset(s_out, 0, sizeof(s_out));
        memset(s_rate, 0, sizeof(s_rate));
    }
    s_last = now;
    if (!m->hub_valid) return 0;
    memset(next, 0, sizeof(next));
    n = m->hub.n_net_info;
    if (n > EMUSBK_MAX_VAUX) n = EMUSBK_MAX_VAUX;
    for (i = 0; i < n; i++) {
        const EmusbkHubVauxInfo* r = &m->hub.net_info[i];
        NpOutage* o = &next[i];
        int k;
        wcsncpy_s(o->col, 80, r->col, _TRUNCATE);
        if (r->state == EMUSBK_HUB_NET_STREAMING) continue;     // up: nothing kept
        o->down_since = now;
        for (k = 0; k < EMUSBK_MAX_VAUX; k++) {
            if (s_out[k].col[0] && s_out[k].down_since && _wcsicmp(s_out[k].col, r->col) == 0) {
                o->down_since = s_out[k].down_since;
                o->told       = s_out[k].told;
                break;
            }
        }
        if (!said && !o->told && now - o->down_since >= NP_OUTAGE_MS) {
            const size_t pl = wcslen(EMUSBK_NET_COL_PREFIX_W);
            const wchar_t* name = _wcsnicmp(r->col, EMUSBK_NET_COL_PREFIX_W, pl) == 0 ? r->col + pl : r->col;
            EmuVauxCfg cfg;
            wchar_t msg[400];
            const int got = VauxGet(name, &cfg);
            o->told = 1;
            // Waiting for a computer is no outage (the port's is told below).
            if (got && cfg.mode == EMUSBK_VAUX_MODE_LISTEN) continue;
            if (got && cfg.mode == EMUSBK_VAUX_MODE_NETWORK && r->state == EMUSBK_HUB_NET_REFUSED &&
                NpVauxFarIsHub(name))
                _snwprintf_s(msg, 400, _TRUNCATE,
                             L"The listening Vaux at %ls:%lu refused %ls: this computer is not on that "
                             L"computer's allowed list. Add it with Port and allowed computers in that "
                             L"Vaux's settings there; the service keeps trying.", cfg.host,
                             (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT), name);
            else if (got && cfg.mode == EMUSBK_VAUX_MODE_NETWORK && r->state == EMUSBK_HUB_NET_REFUSED)
                _snwprintf_s(msg, 400, _TRUNCATE,
                             L"The Netplay at %ls:%lu refused %ls: this computer is not on its allowed "
                             L"list. Allow it from the Netplay's menu on that computer; the service "
                             L"keeps trying.", cfg.host,
                             (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT), name);
            else if (got && cfg.mode == EMUSBK_VAUX_MODE_LOCAL)
                _snwprintf_s(msg, 400, _TRUNCATE,
                             L"%ls cannot open its device here (%ls). It may be unplugged; the "
                             L"service keeps trying.", name, EmuStatusNetStateFor(r, 1));
            else if (got && cfg.host[0])
                _snwprintf_s(msg, 400, _TRUNCATE,
                             L"%ls cannot reach %ls at %ls:%lu (%ls). Nothing plays there "
                             L"or comes back; the service keeps trying.", name,
                             NpVauxFarIsHub(name) ? L"the listening Vaux" : L"its Netplay", cfg.host,
                             (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT),
                             EmuStatusNetState(r));
            else
                _snwprintf_s(msg, 400, _TRUNCATE, L"%ls cannot reach its Netplay (%ls).", name,
                             EmuStatusNetState(r));
            U8(msg, text, cap);
            said = 1;
        }
    }
    memcpy(s_out, next, sizeof(s_out));

    // THE LISTENING PORT (item 8), one for every listening Vaux: taken by
    // another program for NP_OUTAGE_MS, told once; again after it was had.
    {
        static unsigned long long s_busy_since;
        static int s_busy_told;
        if (m->hub.listen_state != EMUSBK_HUB_LISTEN_PORT_BUSY) {
            s_busy_since = 0;
            s_busy_told  = 0;
        } else if (!s_busy_since) {
            s_busy_since = now;
        } else if (!said && !s_busy_told && now - s_busy_since >= NP_OUTAGE_MS) {
            snprintf(text, (size_t)cap,
                     "The audio service cannot listen on port %d for its listening Vauxes: another "
                     "program uses it. Choose another port with Port and allowed computers in a "
                     "listening Vaux's settings; the service keeps trying.", m->hub.listen_port);
            s_busy_told = 1;
            said = 1;
        }
    }

    // A LISTENING Vaux whose column sends nothing because its source runs at
    // another rate than the session (EmuStatusListenRateOff; Windows'
    // NpRateOffTick, owner 2026-12-08): told once after NP_OUTAGE_MS; again
    // only after it matched, or the session ended, in between.
    {
        NpOutage rnext[EMUSBK_MAX_VAUX];
        memset(rnext, 0, sizeof(rnext));
        for (i = 0; i < n; i++) {
            const EmusbkHubVauxInfo* r = &m->hub.net_info[i];
            const int off = EmuStatusListenRateOff(&m->hub, r);
            NpOutage* o = &rnext[i];
            int k;
            if (!off) continue;                                 // fine: nothing kept
            wcsncpy_s(o->col, 80, r->col, _TRUNCATE);
            o->down_since = now;
            for (k = 0; k < EMUSBK_MAX_VAUX; k++) {
                if (s_rate[k].col[0] && _wcsicmp(s_rate[k].col, r->col) == 0) {
                    o->down_since = s_rate[k].down_since;
                    o->told       = s_rate[k].told;
                    break;
                }
            }
            if (!said && !o->told && now - o->down_since >= NP_OUTAGE_MS) {
                const EmusbkHubVauxListen* z = EmuStatusListenRow(&m->hub, r);
                const unsigned ip = z ? z->peer_ip : 0u;
                const size_t pl = wcslen(EMUSBK_NET_COL_PREFIX_W);
                const wchar_t* name = _wcsnicmp(r->col, EMUSBK_NET_COL_PREFIX_W, pl) == 0 ? r->col + pl : r->col;
                wchar_t msg[400];
                _snwprintf_s(msg, 400, _TRUNCATE,
                             L"%ls sends nothing to %u.%u.%u.%u: what is routed into it runs at %d Hz, "
                             L"and that computer opened the session at %d Hz. Nothing is resampled: "
                             L"set one of them to the other's rate.", name,
                             (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u,
                             off, r->rate);
                U8(msg, text, cap);
                o->told = 1;
                said = 1;
            }
        }
        memcpy(s_rate, rnext, sizeof(s_rate));
    }
    return said;
}

// ---- the Status page's rows -------------------------------------------

int PanelNetStatusCount(void) {
    EmuModel* m = PanelModel();
    return m->hub_valid ? (m->hub.n_net_info < EMUSBK_MAX_VAUX ? m->hub.n_net_info : EMUSBK_MAX_VAUX) : 0;
}

int PanelNetStatusRow(int i, PanelNetStatus* out) {
    EmuModel* m = PanelModel();
    const EmusbkHubVauxInfo* r;
    const EmusbkHubVauxIn* q;
    const size_t pl = wcslen(EMUSBK_NET_COL_PREFIX_W);
    if (!out || i < 0 || i >= PanelNetStatusCount()) return 0;
    r = &m->hub.net_info[i];
    q = &m->hub.net_in[i];
    memset(out, 0, sizeof(*out));
    U8(_wcsnicmp(r->col, EMUSBK_NET_COL_PREFIX_W, pl) == 0 ? r->col + pl : r->col, out->name, sizeof(out->name));
    U8(EmuStatusNetState(r), out->state, sizeof(out->state));
    out->rate             = r->rate;
    out->packets          = r->packets;
    out->remote_lost      = r->remote_lost;
    out->remote_underruns = r->remote_underruns;
    out->remote_ppm       = r->remote_ppm;
    out->in_on            = q->on;
    out->in_packets       = q->packets;
    out->in_lost          = q->lost;
    out->in_underruns     = q->underruns;
    out->in_ppm           = q->servo_ppm;
    return 1;
}

// ---- the hub's listening (item 8): one port, one allowed list ------------

void PanelNetListenGet(PanelNetListen* out) {
    EmuVauxListenCfg c;
    int i;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    VauxListenGet(&c);
    out->port = (int)c.port;
    for (i = 0; i < c.n_allowed && out->n < PANEL_NET_ALLOWED_MAX; i++) {
        wchar_t f[24];
        EmuNetAllowFormat(&c.allowed[i], f, 24);
        U8(f, out->allowed[out->n++], 24);
    }
}

int PanelNetListenSet(const PanelNetListen* in) {
    EmuVauxListenCfg c;
    int i;
    if (!in) return 0;
    memset(&c, 0, sizeof(c));
    c.port = in->port > 0 && in->port <= 65535 ? (DWORD)in->port : 0;
    for (i = 0; i < in->n && c.n_allowed < EMUNET_ALLOWED_MAX; i++) {
        wchar_t w[48];
        EmuUtf8ToWide(in->allowed[i], w, 48);
        if (EmuNetAllowParse(w, &c.allowed[c.n_allowed])) c.n_allowed++;
    }
    return VauxListenSet(PanelModel(), &c);
}

int PanelNetAllowParse(const char* s, char* out, int cap) {
    wchar_t w[64], f[24];
    EmuNetAllow e;
    if (cap > 0) out[0] = 0;
    EmuUtf8ToWide(s ? s : "", w, 64);
    if (!EmuNetAllowParse(w, &e)) return 0;
    EmuNetAllowFormat(&e, f, 24);
    U8(f, out, cap);
    return e.mask == 0 ? 2 : 1;
}

int PanelNetHubDefaultPort(void) { return (int)EmuNetHubDefaultPort(); }

// Windows' NpListenStatus: the hub's port, who is connected, and who may
// connect - from the hub's status and the stored settings.
void PanelNetListenStatus(const char* name, int stored_listen, char* out, int cap) {
    EmuModel* m = PanelModel();
    EmuVauxListenCfg lc;
    wchar_t where[200], note[200], who[160], msg[600];
    unsigned port;
    if (!out || cap <= 0) return;
    VauxListenGet(&lc);
    port = lc.port ? (unsigned)lc.port : EmuNetHubDefaultPort();
    if (lc.n_allowed)
        _snwprintf_s(who, 160, _TRUNCATE, L"%d allowed entr%ls besides this computer.", lc.n_allowed,
                     lc.n_allowed == 1 ? L"y" : L"ies");
    else
        wcsncpy_s(who, 160, L"Only this computer may connect: allow others with Port and allowed "
                  L"computers.", _TRUNCATE);
    note[0] = 0;
    if (!m->hub_valid) {
        wcsncpy_s(where, 200, L"The audio service is not running: nothing listens.", _TRUNCATE);
    } else {
        const EmusbkHubVauxInfo* r = NULL;
        if (name && name[0] && stored_listen) {
            wchar_t key[100], wn[80];
            EmuUtf8ToWide(name, wn, 80);
            _snwprintf_s(key, 100, _TRUNCATE, EMUSBK_NET_COL_PREFIX_W L"%ls", wn);
            r = EmuStatusNetRow(&m->hub, key);
        }
        if (r) {
            wchar_t w[160];
            EmuStatusListenText(&m->hub, r, w, 160, note, 200);
            _snwprintf_s(where, 200, _TRUNCATE, L"Now: %ls.", w);
        } else {
            _snwprintf_s(where, 200, _TRUNCATE, L"Once saved, it listens on port %u.", port);
        }
    }
    _snwprintf_s(msg, 600, _TRUNCATE, L"%ls%ls%ls %ls", where, note[0] ? L" " : L"", note, who);
    U8(msg, out, cap);
}

// ---- for Swift: the Find's entries, and a save from plain strings --------

int PanelNetFoundEp(const PanelNetFound* f, int i, char* id, int idcap, char* name, int ncap) {
    if (!f || i < 0 || i >= f->n) {
        if (idcap > 0) id[0] = 0;
        if (ncap > 0) name[0] = 0;
        return 0;
    }
    snprintf(id, (size_t)idcap, "%s", f->eps[i].id);
    snprintf(name, (size_t)ncap, "%s", f->eps[i].name);
    return (f->eps[i].is_input ? 1 : 0) | (f->eps[i].is_default ? 2 : 0);
}

// THE ENDPOINTS FIND LAST LISTED, kept with the Vaux (the model's
// VauxKnownGet/Set): as a Find's answer, so the dialog treats both alike.
int PanelNetKnownGet(const char* name, PanelNetFound* out) {
    wchar_t w[80];
    EmuVauxKnown* k;
    int i, ok;
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    k = (EmuVauxKnown*)calloc(1, sizeof(*k));
    if (!k) return 0;
    EmuUtf8ToWide(name ? name : "", w, 80);
    ok = VauxKnownGet(w, k);
    if (ok) {
        out->result = PANEL_NETFIND_OK;
        U8(k->player, out->player, (int)sizeof(out->player));
        U8(k->os, out->os, (int)sizeof(out->os));
        out->hub = PanelNetIsHub(out->os);
        for (i = 0; i < k->n && out->n < PANEL_NET_MAX_FOUND; i++) {
            PanelNetEndpoint* e = &out->eps[out->n++];
            U8(k->eps[i].id, e->id, (int)sizeof(e->id));
            U8(k->eps[i].name, e->name, (int)sizeof(e->name));
            e->is_input   = k->eps[i].is_input;
            e->is_default = k->eps[i].is_default;
        }
    }
    free(k);
    return ok;
}

int PanelNetKnownSet(const char* name, const PanelNetFound* f) {
    wchar_t w[80];
    EmuVauxKnown* k;
    int i, ok;
    if (!f || f->result != PANEL_NETFIND_OK) return 0;
    k = (EmuVauxKnown*)calloc(1, sizeof(*k));
    if (!k) return 0;
    EmuUtf8ToWide(name ? name : "", w, 80);
    EmuUtf8ToWide(f->player, k->player, sizeof(k->player) / sizeof(k->player[0]));
    EmuUtf8ToWide(f->os, k->os, sizeof(k->os) / sizeof(k->os[0]));
    for (i = 0; i < f->n && k->n < EMU_VAUX_KNOWN_MAX; i++) {
        EmuVauxKnownEp* e = &k->eps[k->n++];
        EmuUtf8ToWide(f->eps[i].id, e->id, sizeof(e->id) / sizeof(e->id[0]));
        EmuUtf8ToWide(f->eps[i].name, e->name, sizeof(e->name) / sizeof(e->name[0]));
        e->is_input   = f->eps[i].is_input;
        e->is_default = f->eps[i].is_default;
    }
    ok = VauxKnownSet(w, k);
    free(k);
    return ok;
}

int PanelNetSaveFields(const char* edit_name, const char* name, int mode, const char* host, int port,
                       const char* output, const char* output_name, int latency_ms,
                       const char* input, const char* input_name) {
    PanelNetCfg c;
    memset(&c, 0, sizeof(c));
    c.mode = mode;
    snprintf(c.host, sizeof(c.host), "%s", host ? host : "");
    c.port = port;
    snprintf(c.output, sizeof(c.output), "%s", output ? output : "");
    snprintf(c.output_name, sizeof(c.output_name), "%s", output_name ? output_name : "");
    c.latency_ms = latency_ms;
    snprintf(c.input, sizeof(c.input), "%s", input ? input : "");
    snprintf(c.input_name, sizeof(c.input_name), "%s", input_name ? input_name : "");
    return PanelNetSave(edit_name, name, &c);
}

// ---- Scan network: the Players on this Mac's subnets (2026-12-01) --------
//
// No discovery message exists in the protocol (docs/vaux-plan.md lists
// it as open), so the scan asks the network the way Find asks one address:
// a TCP connect to ports 47000-47002 - or the dialog's port alone, when it
// is another (net/emusbk_netscan.h, owner 2026-12-08/09) - on every host of
// the network typed as the address - up to 1,000 at once, non-blocking,
// NP_SWEEP_MS to answer - and the dialog asks each that accepted Find's own
// question (HELLO, then LIST), as Windows' (windows/panel/
// emusbk_panel_netscan.c, its twin). Nothing new on the wire. A subnet
// wider than /22 is scanned as the /24 around this Mac's address (a /16
// would be 65,000 connects).
#include <ifaddrs.h>
#include <net/if.h>
#include <net/route.h>
#include <sys/sysctl.h>
#include <sys/resource.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <errno.h>

#define NP_SWEEP_MS     EMUNET_SCAN_CONNECT_MS   // a LAN answers a connect in milliseconds
#define NP_SWEEP_BATCH  1000      // sockets open at once, as Windows' (SCAN_BATCH)
#define NP_SWEEP_MAXIPS EMUNET_SCAN_MAX_HOSTS

// Room for NP_SWEEP_BATCH sockets: an app launched from the Finder starts
// with a soft limit of 256 open files (the hard one is far higher). Raised
// once, for the panel's life. The batch it allows - NP_SWEEP_BATCH, or less
// when the hard limit is lower - keeping 64 for the rest of the panel.
static int SweepBatch(void) {
    struct rlimit rl;
    rlim_t want = NP_SWEEP_BATCH + 64;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return 128;
    if (rl.rlim_cur < want) {
        struct rlimit nl = rl;
        nl.rlim_cur = rl.rlim_max < want ? rl.rlim_max : want;
        if (setrlimit(RLIMIT_NOFILE, &nl) == 0) rl = nl;
    }
    return rl.rlim_cur >= want ? NP_SWEEP_BATCH : rl.rlim_cur > 128 + 64 ? (int)rl.rlim_cur - 64 : 128;
}

// The interfaces a route through a gateway leaves by - Windows' adapters
// with a gateway (GAA_FLAG_INCLUDE_GATEWAYS): their indexes into `idx`,
// how many. macOS keeps a scoped default route on every interface that has
// a router, so cable and Wi-Fi are both here when both have one.
static int GatewayIfs(unsigned short* idx, int cap) {
    int mib[6] = { CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_GATEWAY };
    size_t len = 0;
    char *buf, *q;
    int n = 0;
    if (sysctl(mib, 6, NULL, &len, NULL, 0) != 0 || len == 0) return 0;
    len += len / 4;                                   // routes added meanwhile
    buf = (char*)malloc(len);
    if (!buf) return 0;
    if (sysctl(mib, 6, buf, &len, NULL, 0) == 0) {
        for (q = buf; q + sizeof(struct rt_msghdr) <= buf + len; ) {
            const struct rt_msghdr* rtm = (const struct rt_msghdr*)q;
            int k, dup = 0;
            if (rtm->rtm_msglen == 0) break;
            for (k = 0; k < n; k++) if (idx[k] == rtm->rtm_index) dup = 1;
            if (!dup && n < cap) idx[n++] = rtm->rtm_index;
            q += rtm->rtm_msglen;
        }
    }
    free(buf);
    return n;
}

// Which of the `n` targets (ips[i] on ports[i]) accept a TCP connect,
// NP_SWEEP_BATCH at a time. `refused_route`: connects that failed "no route
// to host" / "not permitted" - every one of them, at once, is macOS's Local
// Network privacy refusing this app, not a network without Players.
static int ConnectSweep(const EmuNetU32* ips, const unsigned* ports, int n, unsigned char* open,
                        int* refused_route) {
    const int batch = SweepBatch();
    struct pollfd* pf = (struct pollfd*)malloc((size_t)batch * sizeof(struct pollfd));
    int* idx = (int*)malloc((size_t)batch * sizeof(int));
    int base, found = 0;
    if (!pf || !idx) { free(pf); free(idx); return 0; }
    for (base = 0; base < n; base += batch) {
        int k = 0, i, left;
        struct timespec t0, t1;
        for (i = base; i < n && i < base + batch; i++) {
            struct sockaddr_in sa;
            const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0) continue;
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            memset(&sa, 0, sizeof(sa));
            sa.sin_family      = AF_INET;
            sa.sin_port        = htons((unsigned short)ports[i]);
            sa.sin_addr.s_addr = htonl(ips[i]);
            if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) == 0) {
                open[i] = 1;
                found++;
                close(fd);
                continue;
            }
            if (errno != EINPROGRESS) {
                if (errno == EHOSTUNREACH || errno == ENETUNREACH || errno == EPERM || errno == EACCES)
                    (*refused_route)++;
                close(fd);
                continue;
            }
            pf[k].fd = fd;
            pf[k].events = POLLOUT;
            pf[k].revents = 0;
            idx[k++] = i;
        }
        clock_gettime(CLOCK_MONOTONIC, &t0);
        left = k;
        while (left > 0) {
            int ms, r, j;
            clock_gettime(CLOCK_MONOTONIC, &t1);
            ms = NP_SWEEP_MS - (int)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
            if (ms <= 0) break;
            r = poll(pf, (nfds_t)k, ms);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            for (j = 0; j < k; j++) {
                int err = 0;
                socklen_t el = sizeof(err);
                if (pf[j].fd < 0 || !pf[j].revents) continue;
                if (getsockopt(pf[j].fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) {
                    open[idx[j]] = 1;
                    found++;
                } else if (err == EHOSTUNREACH || err == ENETUNREACH || err == EPERM || err == EACCES) {
                    (*refused_route)++;
                }
                close(pf[j].fd);
                pf[j].fd = -1;           // poll skips a negative fd
                left--;
            }
        }
        for (i = 0; i < k; i++) if (pf[i].fd >= 0) close(pf[i].fd);
    }
    free(pf);
    free(idx);
    return found;
}

#define NP_SWEEP_MAXSELF 32       // this Mac's own addresses

int PanelNetAddressKind(const char* text) {
    return EmuNetAddrKind(text, NULL, NULL);          // PANEL_ADDR_* are EMUNET_ADDR_*
}

int PanelNetScanNet(const char* text, char* out, int cap) {
    EmuNetU32 net = 0, first, last;
    int bits = 0;
    char ip[32];
    if (out && cap > 0) out[0] = '\0';
    if (EmuNetAddrKind(text, &net, &bits) != EMUNET_ADDR_NET) return 0;
    EmuNetIpToStr(net, ip, sizeof(ip));
    if (out && cap > 0) snprintf(out, (size_t)cap, "%s/%d", ip, bits);
    return EmuNetScanNetRange(net, bits, &first, &last) ? 1 : -2;
}

int PanelNetSweep(const char* network, int port, PanelNetPlayers* out) {
    struct ifaddrs *ifa = NULL, *it;
    EmuNetU32* hosts;
    EmuNetU32* ips;
    unsigned* ports;
    unsigned char* open;
    unsigned scan_ports[EMUNET_SCAN_MAX_PORTS];
    EmuNetU32 self_ips[NP_SWEEP_MAXSELF];
    EmuNetU32 only_net = 0, only_first = 0, only_last = 0;
    int n_hosts = 0, n = 0, n_ports, n_self = 0, i, p, only_bits = 0, pass, n_gw;
    unsigned short gw[32];
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    // THE NETWORK TYPED in the address field (owner, 2026-12-09); NULL or ""
    // = this Mac's subnets.
    if (network && network[0]) {
        if (!EmuNetScanParseNet(network, &only_net, &only_bits) ||
            !EmuNetScanNetRange(only_net, only_bits, &only_first, &only_last)) {
            return -2;
        }
    }
    // 47000-47002, or the dialog's port alone when it is another (owner, 2026-12-09).
    n_ports = EmuNetScanPorts(port > 0 && port <= 65535 ? (unsigned)port : 0, scan_ports);
    if (EmuNetInit() != 0 || getifaddrs(&ifa) != 0) return -1;
    hosts = (EmuNetU32*)malloc(NP_SWEEP_MAXIPS * sizeof(EmuNetU32));
    ips   = (EmuNetU32*)malloc(NP_SWEEP_MAXIPS * EMUNET_SCAN_MAX_PORTS * sizeof(EmuNetU32));
    ports = (unsigned*)malloc(NP_SWEEP_MAXIPS * EMUNET_SCAN_MAX_PORTS * sizeof(unsigned));
    open  = (unsigned char*)calloc(NP_SWEEP_MAXIPS * EMUNET_SCAN_MAX_PORTS, 1);
    if (!hosts || !ips || !ports || !open) {
        free(hosts); free(ips); free(ports); free(open); freeifaddrs(ifa);
        return -1;
    }
    // The interfaces with a gateway first (pass 0), the rest after, as
    // Windows' adapters: this Mac is listed on the first of its addresses
    // that answers.
    n_gw = GatewayIfs(gw, (int)(sizeof(gw) / sizeof(gw[0])));
    for (pass = 0; pass < 2; pass++)
    for (it = ifa; it; it = it->ifa_next) {
        EmuNetU32 addr, mask, net, first, last, a;
        int bits = 0, dup = 0, k, has_gw = 0;
        char sub[48];
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !it->ifa_netmask) continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
        for (k = 0; k < n_gw; k++) if (gw[k] == if_nametoindex(it->ifa_name)) has_gw = 1;
        if (has_gw != (pass == 0)) continue;
        addr = ntohl(((struct sockaddr_in*)it->ifa_addr)->sin_addr.s_addr);
        mask = ntohl(((struct sockaddr_in*)it->ifa_netmask)->sin_addr.s_addr);
        if (n_self < NP_SWEEP_MAXSELF) self_ips[n_self++] = addr;
        if (only_bits) continue;                             // a typed network: its hosts below
        // 169.254 and point-to-point links skipped, a wide subnet as its /24.
        if (!EmuNetScanRange(addr, mask, &net, &first, &last, &bits)) continue;
        // The same subnet on two interfaces (Wi-Fi and Ethernet): once.
        for (k = 0; k < out->n_subnets; k++) if (out->subnet_net[k] == net) dup = 1;
        if (dup || out->n_subnets >= PANEL_NET_MAX_SUBNETS) continue;
        out->subnet_net[out->n_subnets++] = net;
        EmuNetIpToStr(net, sub, sizeof(sub));
        snprintf(out->subnets + strlen(out->subnets), sizeof(out->subnets) - strlen(out->subnets),
                 "%s%s/%d", out->subnets[0] ? ", " : "", sub, bits);
        for (a = first; a <= last && n_hosts < NP_SWEEP_MAXIPS; a++) hosts[n_hosts++] = a;
    }
    freeifaddrs(ifa);
    if (only_bits) {
        char sub[48];
        EmuNetU32 a;
        EmuNetIpToStr(only_first - 1, sub, sizeof(sub));
        snprintf(out->subnets, sizeof(out->subnets), "%s/%d", sub, only_bits);
        out->n_subnets     = 1;
        out->subnet_net[0] = only_first - 1;
        for (a = only_first; a <= only_last && n_hosts < NP_SWEEP_MAXIPS; a++) hosts[n_hosts++] = a;
    }
    // Every host on every port, host by host: the Players come out in address order.
    for (i = 0; i < n_hosts; i++) {
        for (p = 0; p < n_ports; p++) {
            ips[n]   = hosts[i];
            ports[n] = scan_ports[p];
            n++;
        }
    }
    ConnectSweep(ips, ports, n, open, &out->no_route);
    // Every connect that was accepted - the caller asks each Find's own
    // question, as Windows' (NpScanProc): what answers as a Netplay or a
    // hub, or refuses this Mac, is listed; anything else on the port is not.
    for (i = 0; i < n && out->n < PANEL_NET_MAX_PLAYERS; i++) {
        PanelNetPlayer* pl;
        int here = 0, seen = 0, k;
        if (!open[i]) continue;
        for (k = 0; k < n_self; k++) if (self_ips[k] == ips[i]) here = 1;
        // This Mac: once per port, on the first of its addresses that answered.
        for (k = 0; here && k < out->n; k++) {
            if (out->p[k].here && out->p[k].port == (int)ports[i]) seen = 1;
        }
        if (seen) continue;
        pl = &out->p[out->n];
        EmuNetIpToStr(ips[i], pl->ip, sizeof(pl->ip));
        pl->port = (int)ports[i];
        pl->here = here;
        out->n++;
    }
    out->scanned = n_hosts;
    free(hosts);
    free(ips);
    free(ports);
    free(open);
    return out->n;
}

int PanelNetPlayerAt(const PanelNetPlayers* ps, int i, char* ip, int ipcap, int* port, int* here) {
    if (!ps || i < 0 || i >= ps->n) return 0;
    snprintf(ip, (size_t)ipcap, "%s", ps->p[i].ip);
    if (port) *port = ps->p[i].port;
    if (here) *here = ps->p[i].here;
    return 1;
}
