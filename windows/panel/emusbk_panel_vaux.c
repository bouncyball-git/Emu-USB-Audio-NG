// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_vaux.c — VAUXES in the panel (docs/vaux-plan.md):
// the dialog that creates one (after "Add endpoint" picks the type) and
// edits one (Edit endpoint on its row or column), Delete, and the tray
// notice for a Vaux that cannot reach its Player. Since the redesign's
// step 2 a Vaux is an endpoint both ways: an output and an input.
//
// One of the control panel's translation units; the shared declarations
// and the map of the others are in emusbk_panel_internal.h.
//
// A Vaux is HKCU settings and nothing else (Vaux\<name>): no ASIO
// slot, no registration, no elevation. model/ reads and writes them
// (VauxGet / VauxSet / VauxRename / VauxForget); the hub's
// agent reads the same values (hub/emusbk_hub_vaux.cpp, HubVauxWanted).
//
// FIND ENDPOINTS asks the Player itself (owner, 2026-11-02), the way the
// hub's sender does - HELLO, then LIST_REQ, over net/'s control codec - on
// a worker thread, because a machine that does not answer costs the whole
// connect timeout. A Player that is playing for another client (this
// machine's hub included) refuses with BUSY, and the dialog says so.
//
// SCAN NETWORK (2026-12-08, the Mac's twin) asks every host of the network
// typed in the address field ("Address or Net/Mask", owner 2026-12-09: a
// network turns Scan network on, an address Find endpoints) on ports
// 47000-47002 - or the dialog's port alone, when it is another -
// (emusbk_panel_netscan.c, the rules net/emusbk_netscan.h's), then Find's
// own question to each that accepts. What answered goes in a drop-down, so
// the dialog keeps its size; picking one fills the address and the lists.

#include "emusbk_panel_internal.h"
#include "../../net/emusbk_netctl.h"
#include "../../net/emusbk_netplay_id.h"   // the listening port's default: 47000, or 47001 beside a Netplay
#include "../netplayd/emusbk_netplayd.h"   // NpWasapiList: this computer's devices (emusbk_panel_devlist.c)
#include "../asiohelper/emusbk_asio_client.h" // NpAsioList: its ASIO drivers' pairs (emusbk_panel_asiolist.c)
#include "emusbk_panel_netscan.h"          // Scan network's connects

#define NP_CONNECT_MS   2000
#define NP_REPLY_MS     2000
// Outputs and inputs together: each Windows device twice (shared, exclusive)
// and every stereo pair of every ASIO driver each way.
#define NP_MAX_OUTPUTS  160
#define WMAPP_NP_FOUND  (WM_APP + 0x4E50)
#define WMAPP_NP_SCANNED (WM_APP + 0x4E51)
// An outage the tray mentions: the sender has not streamed for this long.
#define NP_OUTAGE_MS    10000

// ---------------------------------------------------------------------
// Find endpoints: the worker.
// ---------------------------------------------------------------------

enum {
    NP_FIND_OK = 0,
    NP_FIND_INIT,        // Winsock would not start
    NP_FIND_RESOLVE,     // the name did not resolve
    NP_FIND_CONNECT,     // nothing listens there
    NP_FIND_NOREPLY,     // connected, but no answer in time
    NP_FIND_ERROR        // the Player answered with an error (`message`)
};

typedef struct {
    wchar_t id[EMUNET_ID_MAX];
    wchar_t name[EMUNET_NAME_MAX];
    int     is_default;
    int     is_input;            // EMUNET_DIR_IN; else an output
} NpOutput;

// ONE Find, shared by the worker and the dialog. Whichever lets go last
// frees it (`refs`), so a dialog closed while a Find runs neither waits
// for it nor leaks it.
typedef struct {
    volatile LONG refs;
    HWND     dlg;
    char     host[256];          // UTF-8, as the wire wants it
    unsigned port;
    // Written by the worker before it posts WMAPP_NP_FOUND.
    int      result;             // NP_FIND_*
    wchar_t  player[EMUNET_NAME_MAX];
    wchar_t  os[EMUNET_NAME_MAX];
    wchar_t  message[EMUNET_NAME_MAX];
    int      hub;                // an emusbk hub's listening Vauxes, not a Netplay (NpIsHub)
    int      n;
    NpOutput out[NP_MAX_OUTPUTS];
} NpFind;

// Did a hub answer (its HELLO_ACK's `os`), rather than a Netplay? To a
// hub, the default ("") is its ONLY listening Vaux - refused when it has
// several (hub/emusbk_hub_listen.cpp, HubListenHandOver).
static int NpIsHub(const wchar_t* os) {
    const size_t n = wcslen(EMUNET_HUB_OS_W);
    return os && wcsncmp(os, EMUNET_HUB_OS_W, n) == 0 &&
           (os[n] == L'\0' || os[n] == L',' || os[n] == L' ');
}

// What answered, then its OS, the same way for both (owner, 2026-12-07):
// "hub, Windows 10.0.22631 (64-bit)" / "Netplay, Windows 10.0.22631 (64-bit)".
static void NpWhoText(const wchar_t* os, wchar_t* out, size_t cch) {
    const wchar_t* kind = L"Netplay";
    if (!os) os = L"";
    if (NpIsHub(os)) {
        kind = L"hub";
        os += wcslen(EMUNET_HUB_OS_W);
        while (*os == L',' || *os == L' ') os++;        // ", " (or an older hub's " ")
    }
    if (os[0]) _snwprintf_s(out, cch, _TRUNCATE, L"%s, %s", kind, os);
    else       wcsncpy_s(out, cch, kind, _TRUNCATE);
}

static void NpFindRelease(NpFind* f) {
    if (f && InterlockedDecrement(&f->refs) == 0) free(f);
}

// One endpoint as the lists show it - a Netplay's from its LIST, or this
// computer's from NpWasapiList, the same record. 0 = not an endpoint ("" is
// the default, listed apart).
static int NpOutputFromEndpoint(NpOutput* o, const EmuNetEndpoint* ep) {
    if (!ep->id[0]) return 0;
    // Both directions: a Vaux plays to an output and receives from an input
    // (docs/vaux-plan.md, the redesign's step 2).
    o->is_input = ep->direction == EMUNET_DIR_IN;
    EmuUtf8ToWide(ep->id, o->id, _countof(o->id));
    EmuUtf8ToWide(ep->name, o->name, _countof(o->name));
    if (!o->name[0]) wcsncpy_s(o->name, _countof(o->name), o->id, _TRUNCATE);
    // The same device offered twice: say which one has it alone.
    if (ep->mode == EMUNET_MODE_EXCLUSIVE) {
        wcsncat_s(o->name, _countof(o->name), L" (exclusive)", _TRUNCATE);
    }
    // A listening Vaux of the audio service there, not a device (item 8).
    if (ep->api == EMUNET_API_VAUX) {
        wcsncat_s(o->name, _countof(o->name), L" (listening Vaux)", _TRUNCATE);
    }
    // A pair of a third-party ASIO driver here (item 9): its helper runs it.
    if (ep->api == EMUNET_API_ASIO) {
        wcsncat_s(o->name, _countof(o->name), L" (ASIO)", _TRUNCATE);
    }
    o->is_default = (ep->flags & EMUNET_EPF_DEFAULT) != 0;
    return 1;
}

// THIS COMPUTER's devices (a Vaux whose far side is here, item 7), into a
// Find's record so the lists take them the one way: the Netplay's own
// backend lists them (emusbk_panel_devlist.c), the ids the hub opens; then
// the third-party ASIO drivers' pairs (item 9, emusbk_panel_asiolist.c).
// Synchronous: it asks Windows, and each ASIO driver through a helper
// process given a few seconds; it opens no stream.
static void NpLocalList(NpFind* f) {
    EmuNetEndpoint* eps = (EmuNetEndpoint*)calloc(NP_MAX_OUTPUTS, sizeof(EmuNetEndpoint));
    f->n      = 0;
    f->result = NP_FIND_OK;
    if (!eps) return;
    HCURSOR was = SetCursor(LoadCursorW(NULL, IDC_WAIT));
    int n = NpWasapiList(eps, NP_MAX_OUTPUTS);
    if (n < 0) n = 0;
    n += NpAsioList(eps + n, NP_MAX_OUTPUTS - n);
    SetCursor(was);
    for (int i = 0; i < n && f->n < NP_MAX_OUTPUTS; i++) {
        if (NpOutputFromEndpoint(&f->out[f->n], &eps[i])) f->n++;
    }
    free(eps);
}

// One record of `want`, skipping others. A Player ERROR is kept in
// f->message and ends the wait.
static int NpExpect(NpFind* f, EmuSock s, int want, EmuNetU8* buf, int* len) {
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
            EmuUtf8ToWide(e.message, f->message, _countof(f->message));
            f->result = NP_FIND_ERROR;
            return 0;
        }
    }
    return 0;
}

// Find's question to f->host:f->port - HELLO, then LIST_REQ - its answer in
// `f`. Blocking: a worker's (Find's, and Scan network's for each address that
// accepted).
static void NpFindAsk(NpFind* f) {
    EmuNetU8* buf = (EmuNetU8*)malloc(EMUNET_CTL_MAX_PAYLOAD);
    EmuSock s = EMUNET_BAD_SOCK;
    EmuNetU32 ip = 0;
    int len = 0, net_up = 0;
    unsigned version = 1;              // the session's, from HELLO_ACK

    f->result = NP_FIND_INIT;
    if (!buf || EmuNetInit() != 0) goto out;
    net_up = 1;
    f->result = NP_FIND_RESOLVE;
    if (EmuNetResolve(f->host, &ip) != 0) goto out;
    f->result = NP_FIND_CONNECT;
    s = EmuTcpConnect(ip, (EmuNetU16)f->port, NP_CONNECT_MS);
    if (s == EMUNET_BAD_SOCK) goto out;
    f->result = NP_FIND_NOREPLY;
    {
        EmuNetU8 out[256];
        EmuNetW w;
        EmuNetHello h;
        EmuNetHelloAck a;
        EmuNetR rd;
        memset(&h, 0, sizeof(h));
        h.version = EMUNET_PROTO_VERSION;
        EmuNetStrCopy(h.name, (int)sizeof(h.name), "emusbk panel");
        EmuNetWInit(&w, out, (int)sizeof(out));
        EmuNetEncHello(&w, &h);
        if (EmuNetCtlSend(s, EMUNET_MSG_HELLO, &w) != 0 ||
            !NpExpect(f, s, EMUNET_MSG_HELLO_ACK, buf, &len)) {
            goto out;
        }
        EmuNetRInit(&rd, buf, len);
        EmuNetDecHelloAck(&rd, &a);
        version = EmuNetSessionVersion(a.version);
        if (!version) goto out;
        EmuUtf8ToWide(a.name, f->player, _countof(f->player));
        EmuUtf8ToWide(a.os, f->os, _countof(f->os));
        f->hub = NpIsHub(f->os);
    }
    if (EmuNetCtlSend(s, EMUNET_MSG_LIST_REQ, NULL) != 0 ||
        !NpExpect(f, s, EMUNET_MSG_LIST, buf, &len)) {
        goto out;
    }
    {
        EmuNetR rd;
        unsigned count, i;
        EmuNetRInit(&rd, buf, len);
        count = EmuNetGetU16(&rd);
        for (i = 0; i < count && f->n < NP_MAX_OUTPUTS; i++) {
            EmuNetEndpoint ep;
            memset(&ep, 0, sizeof(ep));
            EmuNetDecEndpoint(&rd, version, &ep);
            if (NpOutputFromEndpoint(&f->out[f->n], &ep)) f->n++;
        }
    }
    f->result = NP_FIND_OK;
    EmuNetCtlSend(s, EMUNET_MSG_CLOSE, NULL);

out:
    if (s != EMUNET_BAD_SOCK) EmuSockClose(s);
    if (net_up) EmuNetShutdown();
    free(buf);
}

static DWORD WINAPI NpFindProc(LPVOID arg) {
    NpFind* f = (NpFind*)arg;
    NpFindAsk(f);
    PostMessageW(f->dlg, WMAPP_NP_FOUND, 0, 0);
    NpFindRelease(f);
    return 0;
}

// ---------------------------------------------------------------------
// Scan network (2026-12-08, as the Mac's): the worker.
// ---------------------------------------------------------------------
//
// Every address of this computer's subnets that accepts a connect on the
// scan's ports (emusbk_panel_netscan.c, the rules net/emusbk_netscan.h's),
// then Find's own question to each: what answered and what it offers. The
// dialog lists them in a drop-down; picking one is a Find that has already
// answered. Shared like a Find (`refs`).
typedef struct {
    volatile LONG refs;
    HWND     dlg;
    unsigned extra_port;         // the dialog's port: another than 47000-47002 is asked alone
    EmuNetU32 net;               // the network typed in the address field
    int      bits;
    // Written by the worker before it posts WMAPP_NP_SCANNED.
    int      result;             // how many answered; -1 = the network could not be used
    int      scanned;            // addresses asked
    int      n_ports;
    unsigned ports[EMUNET_SCAN_MAX_PORTS];
    wchar_t  subnets[256];
    int      n;
    NpFind*  found[EMUNET_SCAN_MAX_FOUND];   // each its own (refs 1)
    int      here[EMUNET_SCAN_MAX_FOUND];    // ...on this computer
} NpScan;

static void NpScanRelease(NpScan* sc) {
    if (!sc || InterlockedDecrement(&sc->refs) != 0) return;
    for (int i = 0; i < sc->n; i++) free(sc->found[i]);
    free(sc);
}

static DWORD WINAPI NpScanProc(LPVOID arg) {
    NpScan* sc = (NpScan*)arg;
    PanelScanHits* hits = (PanelScanHits*)calloc(1, sizeof(PanelScanHits));
    sc->result = -1;
    if (hits && EmuNetInit() == 0) {
        const int n = PanelNetScanSweep(sc->net, sc->bits, sc->extra_port, hits);
        EmuNetShutdown();
        sc->scanned = hits->scanned;
        sc->n_ports = hits->n_ports;
        memcpy(sc->ports, hits->ports, sizeof(sc->ports));
        wcsncpy_s(sc->subnets, _countof(sc->subnets), hits->subnets, _TRUNCATE);
        if (n >= 0) {
            sc->result = 0;
            for (int i = 0; i < hits->n && sc->n < EMUNET_SCAN_MAX_FOUND; i++) {
                NpFind* f = (NpFind*)calloc(1, sizeof(NpFind));
                wchar_t ip[32];
                if (!f) break;
                f->refs = 1;
                f->port = hits->hit[i].port;
                PanelNetIpText(hits->hit[i].ip, ip, _countof(ip));
                EmuWideToUtf8(ip, f->host, sizeof(f->host));
                NpFindAsk(f);
                // Listed: what answered as a Netplay or a hub - with its list,
                // or with its refusal (not on its allowed list, busy). Not:
                // something else listening on the port.
                if (f->result == NP_FIND_OK || f->result == NP_FIND_ERROR) {
                    sc->here[sc->n]    = hits->hit[i].here;
                    sc->found[sc->n++] = f;
                } else {
                    free(f);
                }
            }
            sc->result = sc->n;
        } else {
            sc->result = n;
        }
    }
    free(hits);
    PostMessageW(sc->dlg, WMAPP_NP_SCANNED, 0, 0);
    NpScanRelease(sc);
    return 0;
}

// ---------------------------------------------------------------------
// The dialog.
// ---------------------------------------------------------------------

// A combo's items: [0] is always the Player's default for that direction.
typedef struct {
    wchar_t id[EMUNET_ID_MAX];       // "" = the Player's default
    wchar_t name[EMUNET_NAME_MAX];   // what is stored as EndpointName / InputName
} NpItem;

// One combo and its items: the outputs, or the inputs.
typedef struct {
    int     ctl;                     // IDC_NP_OUTPUT / IDC_NP_INPUT
    int     is_input;
    int     local;                   // this computer's devices, not a Netplay's
    int     hub;                     // a hub's listening Vauxes (NpIsHub), from the last list
    int     offered;                 // ...and how many it offered this way
    NpItem* items;                   // NP_MAX_OUTPUTS + 2
    int     n_items;
    wchar_t dropped[EMUNET_NAME_MAX]; // the choice the last list did not offer, or ""
} NpList;

typedef struct {
    PanelState* st;
    const wchar_t* edit_name;        // NULL = create; else `cur`
    wchar_t     cur[80];             // the Vaux's name as stored (after an Apply too)
    wchar_t     suggest[80];
    NpFind*     find;                // the running Find, or NULL
    NpScan*     scan;                // the running Scan network, or NULL
    NpScan*     found;               // the last scan's answers, the Found list's
    NpList      outs, ins;
    int         saved;               // OK or Apply saved something
    // The form as last saved (or as it opened): Apply is on while the form
    // differs from it, or a Find has listed again since (known_new).
    wchar_t     base_name[120];
    EmuVauxCfg base;
    int         known_new;
    // The far side the dialog shows (EMUSBK_VAUX_MODE_*), and the settings
    // it opened with: switching back to that far side shows its choice again.
    DWORD          mode;
    EmuVauxCfg stored;
    // What the Player offered - as stored with the Vaux, then as Find
    // last listed it - kept with the settings on OK (VauxKnownSet).
    EmuVauxKnown* known;
    int         known_ok;
} NpDlgCtx;

static void NpNetButtons(HWND hDlg, NpDlgCtx* ctx);

static void NpTrim(wchar_t* s) {
    size_t n = wcslen(s), a = 0;
    while (n > 0 && (s[n - 1] == L' ' || s[n - 1] == L'\t')) s[--n] = L'\0';
    while (s[a] == L' ' || s[a] == L'\t') a++;
    if (a) memmove(s, s + a, (wcslen(s + a) + 1) * sizeof(wchar_t));
}

// The combo from its list, selecting the item whose id is `sel_id`.
static void NpFillList(HWND hDlg, const NpList* l, const wchar_t* sel_id) {
    HWND cb = GetDlgItem(hDlg, l->ctl);
    int sel = 0;
    if (!cb) return;
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < l->n_items; i++) {
        SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)l->items[i].name);
        if (sel_id && _wcsicmp(l->items[i].id, sel_id) == 0) sel = i;
    }
    SendMessageW(cb, CB_SETCURSEL, sel, 0);
}

// Item 0, "the Netplay's default output" (or input) - or this computer's.
static void NpItemsReset(NpList* l) {
    // A hub has no default device: the list is its listening Vauxes alone
    // (owner, 2026-12-07 - a "default" line beside them only repeats one).
    if (l->hub && l->offered > 0) {
        l->n_items = 0;
        return;
    }
    l->n_items = 1;
    l->items[0].id[0] = L'\0';
    wcsncpy_s(l->items[0].name, _countof(l->items[0].name),
              l->hub   ? L"None: no listening ports on the host"
            : l->local ? (l->is_input ? L"This computer's default input"
                                      : L"This computer's default output")
                       : (l->is_input ? L"The Netplay's default input"
                                      : L"The Netplay's default output"),
              _TRUNCATE);
}

static void NpItemAdd(NpList* l, const wchar_t* id, const wchar_t* name) {
    if (l->n_items >= NP_MAX_OUTPUTS + 2) return;
    NpItem* it = &l->items[l->n_items++];
    wcsncpy_s(it->id, _countof(it->id), id, _TRUNCATE);
    wcsncpy_s(it->name, _countof(it->name), name, _TRUNCATE);
}

// The combo's choice, into `id` / `name` ("" for the Player's default). By
// the item's id, not its place: a hub's list has no default line first.
static void NpListChoice(HWND hDlg, const NpList* l, wchar_t* id, size_t id_cch,
                         wchar_t* name, size_t name_cch) {
    const int sel = (int)SendDlgItemMessageW(hDlg, l->ctl, CB_GETCURSEL, 0, 0);
    id[0] = name[0] = L'\0';
    if (sel >= 0 && sel < l->n_items && l->items[sel].id[0]) {
        wcsncpy_s(id, id_cch, l->items[sel].id, _TRUNCATE);
        wcsncpy_s(name, name_cch, l->items[sel].name, _TRUNCATE);
    }
}

// A Find's endpoints of one direction into a list: ONLY what the far side
// offers now (owner, 2026-12-09 - no stale Vauxes or devices kept in the
// list). The current choice stays where it is, by id, when offered; when
// not, the first item is selected - the default, or a hub's first
// listening Vaux - and `dropped` notes that it went: nothing says it
// (owner, 2026-12-09); the base keeps the saved one, so Apply is on. How
// many were offered.
static int NpListFromFind(HWND hDlg, NpList* l, const NpFind* f);

// The name for an output as the list shows it and the settings keep it:
// its own, marked when it is the Player's system default.
static void NpOutputLabel(const NpOutput* o, wchar_t* out, size_t cch) {
    if (o->is_default) _snwprintf_s(out, cch, _TRUNCATE, L"%s (system default)", o->name);
    else               wcsncpy_s(out, cch, o->name, _TRUNCATE);
}

static int NpListFromFind(HWND hDlg, NpList* l, const NpFind* f) {
    wchar_t keep_id[EMUNET_ID_MAX], keep_name[EMUNET_NAME_MAX];
    int kept = 0, offered = 0;
    NpListChoice(hDlg, l, keep_id, _countof(keep_id), keep_name, _countof(keep_name));
    // Item 0's words depend on who answered and how many it offers.
    l->hub     = f->hub;
    l->offered = 0;
    for (int i = 0; i < f->n; i++) l->offered += f->out[i].is_input == l->is_input;
    NpItemsReset(l);
    for (int i = 0; i < f->n; i++) {
        wchar_t label[EMUNET_NAME_MAX];
        if (f->out[i].is_input != l->is_input) continue;
        NpOutputLabel(&f->out[i], label, _countof(label));
        NpItemAdd(l, f->out[i].id, label);
        offered++;
        if (keep_id[0] && _wcsicmp(keep_id, f->out[i].id) == 0) kept = 1;
    }
    l->dropped[0] = L'\0';
    if (keep_id[0] && !kept) wcsncpy_s(l->dropped, _countof(l->dropped), keep_name, _TRUNCATE);
    NpFillList(hDlg, l, kept ? keep_id : NULL);
    return offered;
}

// WHAT THE ADDRESS FIELD HOLDS ("Address or Net/Mask", owner 2026-12-09):
// nothing, a network for Scan network (`net`/`bits`), an IP or a computer /
// domain name for Find endpoints, or none of them (both off; OK refuses
// it). The checker is net/emusbk_netscan.h's EmuNetAddrKind.
enum { NP_ADDR_EMPTY = EMUNET_ADDR_EMPTY, NP_ADDR_NET = EMUNET_ADDR_NET,
       NP_ADDR_HOST = EMUNET_ADDR_HOST, NP_ADDR_BAD = EMUNET_ADDR_BAD };

static int NpAddressKind(HWND hDlg, EmuNetU32* net, int* bits) {
    wchar_t host[300];
    char host8[1024];
    GetDlgItemTextW(hDlg, IDC_NP_HOST, host, _countof(host));
    if (!EmuWideToUtf8(host, host8, sizeof(host8)) && host[0]) return NP_ADDR_BAD;
    return EmuNetAddrKind(host8, net, bits);
}

static void NpStartFind(HWND hDlg, NpDlgCtx* ctx) {
    wchar_t host[256], port_s[16];
    if (ctx->find || ctx->scan) return;          // one at a time
    if (NpAddressKind(hDlg, NULL, NULL) != NP_ADDR_HOST) return;   // the button is off
    GetDlgItemTextW(hDlg, IDC_NP_HOST, host, _countof(host));
    NpTrim(host);
    GetDlgItemTextW(hDlg, IDC_NP_PORT, port_s, _countof(port_s));
    unsigned long port = wcstoul(port_s, NULL, 10);
    if (port == 0 || port > 65535) port = EMUNET_DEFAULT_PORT;

    NpFind* f = (NpFind*)calloc(1, sizeof(NpFind));
    if (!f) return;
    f->refs = 2;                                 // the dialog's and the worker's
    f->dlg  = hDlg;
    f->port = (unsigned)port;
    EmuWideToUtf8(host, f->host, sizeof(f->host));
    HANDLE th = CreateThread(NULL, 0, NpFindProc, f, 0, NULL);
    if (!th) { free(f); return; }
    CloseHandle(th);                             // it ends by itself
    ctx->find = f;
    NpNetButtons(hDlg, ctx);
    wchar_t msg[340];
    _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"Asking the Netplay at %s:%lu \x2026",
                 host, port);
    SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
}

// THE ENDPOINTS FIND LAST LISTED, kept with the Vaux (owner, 2026-12-01:
// "this list must be retained", updated by Find endpoints, saved with the
// Vaux's settings, deleted with it). Between the stored form and a
// Find's, so the dialog lists both one way (NpListFromFind).
static void NpKnownFromFind(EmuVauxKnown* k, const NpFind* f) {
    memset(k, 0, sizeof(*k));
    wcsncpy_s(k->player, _countof(k->player), f->player, _TRUNCATE);
    wcsncpy_s(k->os, _countof(k->os), f->os, _TRUNCATE);
    for (int i = 0; i < f->n && k->n < EMU_VAUX_KNOWN_MAX; i++) {
        EmuVauxKnownEp* e = &k->eps[k->n++];
        wcsncpy_s(e->id, _countof(e->id), f->out[i].id, _TRUNCATE);
        wcsncpy_s(e->name, _countof(e->name), f->out[i].name, _TRUNCATE);
        e->is_input   = f->out[i].is_input;
        e->is_default = f->out[i].is_default;
    }
}

static void NpFindFromKnown(NpFind* f, const EmuVauxKnown* k) {
    wcsncpy_s(f->player, _countof(f->player), k->player, _TRUNCATE);
    wcsncpy_s(f->os, _countof(f->os), k->os, _TRUNCATE);
    f->hub = NpIsHub(f->os);
    f->n = 0;
    for (int i = 0; i < k->n && f->n < NP_MAX_OUTPUTS; i++) {
        NpOutput* o = &f->out[f->n++];
        wcsncpy_s(o->id, _countof(o->id), k->eps[i].id, _TRUNCATE);
        wcsncpy_s(o->name, _countof(o->name), k->eps[i].name, _TRUNCATE);
        o->is_input   = k->eps[i].is_input;
        o->is_default = k->eps[i].is_default;
    }
    f->result = NP_FIND_OK;
}

// At open: the stored list into the combos, the stored choice selected.
static void NpShowKnown(HWND hDlg, NpDlgCtx* ctx) {
    if (!ctx->edit_name || !ctx->known || !VauxKnownGet(ctx->edit_name, ctx->known)) return;
    NpFind* f = (NpFind*)calloc(1, sizeof(NpFind));
    if (!f) return;
    NpFindFromKnown(f, ctx->known);
    const int n_out = NpListFromFind(hDlg, &ctx->outs, f);
    const int n_in  = NpListFromFind(hDlg, &ctx->ins, f);
    ctx->known_ok = 1;
    wchar_t msg[400], who[EMUNET_NAME_MAX + 16];
    NpWhoText(f->os, who, _countof(who));
    _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                 L"As %s (%s) last listed them: %d output%s and %d input%s. "
                 L"Find endpoints asks again.",
                 f->player[0] ? f->player : L"the Netplay", who,
                 n_out, n_out == 1 ? L"" : L"s", n_in, n_in == 1 ? L"" : L"s");
    SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
    free(f);
}

// The dialog for its far side (ctx->mode, item 7): the address row is the
// Netplay's alone; the lists are this computer's devices, or what the
// Netplay last offered. The choice it opened with comes back with its far
// side; another far side starts both lists on the default - an id of one
// means nothing on the other.
// A LISTENING Vaux's line (item 8): the hub's port, who is connected, and
// who may connect - from the hub's status and the stored settings.
static void NpListenStatus(HWND hDlg, NpDlgCtx* ctx) {
    PanelState* st = ctx->st;
    EmuVauxListenCfg lc;
    wchar_t where[200], note[200], who[160], msg[600];
    VauxListenGet(&lc);
    const unsigned port = lc.port ? (unsigned)lc.port : EmuNetHubDefaultPort();
    if (lc.n_allowed) {
        _snwprintf_s(who, _countof(who), _TRUNCATE, L"%d allowed entr%s besides this computer.",
                     lc.n_allowed, lc.n_allowed == 1 ? L"y" : L"ies");
    } else {
        wcsncpy_s(who, _countof(who), L"Only this computer may connect: allow others with "
                  L"Port and allowed computers.", _TRUNCATE);
    }
    note[0] = L'\0';
    if (!st->m.hub_valid) {
        wcsncpy_s(where, _countof(where), L"The audio service is not running: nothing listens.",
                  _TRUNCATE);
    } else {
        const EmusbkHubVauxInfo* r = NULL;
        if (ctx->edit_name && ctx->stored.mode == EMUSBK_VAUX_MODE_LISTEN) {
            wchar_t key[100];
            _snwprintf_s(key, _countof(key), _TRUNCATE, EMUSBK_NET_COL_PREFIX_W L"%s", ctx->cur);
            r = EmuStatusNetRow(&st->m.hub, key);
        }
        if (r) {
            wchar_t w[160];
            EmuStatusListenText(&st->m.hub, r, w, _countof(w), note, _countof(note));
            _snwprintf_s(where, _countof(where), _TRUNCATE, L"Now: %s.", w);
        } else {
            _snwprintf_s(where, _countof(where), _TRUNCATE,
                         L"Once saved, it listens on port %u.", port);
        }
    }
    _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"%s%s%s %s", where, note[0] ? L" " : L"",
                 note, who);
    SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
}

// Find and Scan network run one at a time, and only for a Netplay; the Found
// list waits for them too (a pick is an answer, and theirs comes next). The
// address field says which button (owner, 2026-12-09): a network turns on
// Scan network, an address or a name Find endpoints, nothing neither.
static void NpNetButtons(HWND hDlg, NpDlgCtx* ctx) {
    const int idle = ctx->mode == EMUSBK_VAUX_MODE_NETWORK && !ctx->find && !ctx->scan;
    const int kind = NpAddressKind(hDlg, NULL, NULL);
    EnableWindow(GetDlgItem(hDlg, IDC_NP_FIND), idle && kind == NP_ADDR_HOST);
    EnableWindow(GetDlgItem(hDlg, IDC_NP_SCAN), idle && kind == NP_ADDR_NET);
    EnableWindow(GetDlgItem(hDlg, IDC_NP_FOUND), idle);
}

static void NpApplyMode(HWND hDlg, NpDlgCtx* ctx) {
    const int local  = ctx->mode == EMUSBK_VAUX_MODE_LOCAL;
    const int listen = ctx->mode == EMUSBK_VAUX_MODE_LISTEN;
    const int net    = !local && !listen;
    const EmuVauxCfg* s = (ctx->edit_name && ctx->mode == ctx->stored.mode) ? &ctx->stored : NULL;
    // The address row is a Netplay's; a listening Vaux has the hub's port
    // and allowed list in its place. Hidden, the address and port keep
    // what they hold, so a switch back finds them.
    static const int addr_row[] = { IDC_NP_HOST_LBL, IDC_NP_PORT_LBL, IDC_NP_HOST,
                                    IDC_NP_PORT, IDC_NP_FIND, IDC_NP_FOUND_LBL,
                                    IDC_NP_FOUND, IDC_NP_SCAN };
    for (int i = 0; i < (int)_countof(addr_row); i++) {
        ShowWindow(GetDlgItem(hDlg, addr_row[i]), listen ? SW_HIDE : SW_SHOW);
    }
    ShowWindow(GetDlgItem(hDlg, IDC_NP_LISTEN), listen ? SW_SHOW : SW_HIDE);
    EnableWindow(GetDlgItem(hDlg, IDC_NP_HOST), net);
    EnableWindow(GetDlgItem(hDlg, IDC_NP_PORT), net);
    NpNetButtons(hDlg, ctx);                     // Find, Scan network and the Found list
    // The connecting hub opens its own choice and asks its own cushion.
    EnableWindow(GetDlgItem(hDlg, IDC_NP_OUTPUT), !listen);
    EnableWindow(GetDlgItem(hDlg, IDC_NP_INPUT), !listen);
    EnableWindow(GetDlgItem(hDlg, IDC_NP_LATENCY), !listen);
    ctx->outs.local = local;
    ctx->ins.local  = local;
    // Who answered is a list's to say again (NpListFromFind).
    ctx->outs.hub = ctx->ins.hub = 0;
    ctx->outs.offered = ctx->ins.offered = 0;
    ctx->outs.dropped[0] = ctx->ins.dropped[0] = L'\0';
    NpItemsReset(&ctx->outs);
    NpItemsReset(&ctx->ins);
    if (listen) {
        wcsncpy_s(ctx->outs.items[0].name, _countof(ctx->outs.items[0].name),
                  L"Where the connecting computer plays it", _TRUNCATE);
        wcsncpy_s(ctx->ins.items[0].name, _countof(ctx->ins.items[0].name),
                  L"What the connecting computer sends", _TRUNCATE);
        NpFillList(hDlg, &ctx->outs, NULL);
        NpFillList(hDlg, &ctx->ins, NULL);
        SetDlgItemTextW(hDlg, IDC_NP_NOTE,
            L"Another computer's Vaux connects here and names this one: its column "
            L"plays there, and what it sends arrives on this row. Its latency is that "
            L"Vaux's.");
        NpListenStatus(hDlg, ctx);
        return;
    }
    // The stored choice stays listed until a list says otherwise.
    if (s && s->endpoint[0]) {
        NpItemAdd(&ctx->outs, s->endpoint, s->endpoint_name[0] ? s->endpoint_name : s->endpoint);
    }
    if (s && s->input[0]) {
        NpItemAdd(&ctx->ins, s->input, s->input_name[0] ? s->input_name : s->input);
    }
    NpFillList(hDlg, &ctx->outs, s ? s->endpoint : NULL);
    NpFillList(hDlg, &ctx->ins, s ? s->input : NULL);
    SetDlgItemTextW(hDlg, IDC_NP_NOTE, local
        ? L"The audio service plays what its column sends on this device, and sends "
          L"what the device records to its row."
        : L"The Netplay on that computer (emusbk_netplayd) plays what its column "
          L"sends, and sends its input back to its row.");
    if (local) {
        NpFind* f = (NpFind*)calloc(1, sizeof(NpFind));
        if (!f) return;
        NpLocalList(f);
        const int n_out = NpListFromFind(hDlg, &ctx->outs, f);
        const int n_in  = NpListFromFind(hDlg, &ctx->ins, f);
        wchar_t msg[300];
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"%d output%s and %d input%s on this computer. An exclusive one "
                     L"is this Vaux's alone while it plays.",
                     n_out, n_out == 1 ? L"" : L"s", n_in, n_in == 1 ? L"" : L"s");
        SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
        free(f);
    } else {
        SetDlgItemTextW(hDlg, IDC_NP_STATUS,
                        L"An address or a computer name: Find endpoints lists what it offers. "
                        L"A network, as 192.168.1.0/24: Scan network finds the listening hosts.");
        NpShowKnown(hDlg, ctx);              // what Find last listed, if kept
    }
}

// A Find's answer - asked now, or by Scan network for the picked entry -
// into the lists, and what it says into `msg`.
static void NpShowAnswer(HWND hDlg, NpDlgCtx* ctx, NpFind* f, wchar_t* msg, size_t msg_cch);

static void NpFindDone(HWND hDlg, NpDlgCtx* ctx) {
    NpFind* f = ctx->find;
    if (!f) return;
    ctx->find = NULL;
    NpNetButtons(hDlg, ctx);
    if (ctx->mode != EMUSBK_VAUX_MODE_NETWORK) {
        // Switched to another far side while it asked: the answer is not wanted.
        NpFindRelease(f);
        return;
    }
    wchar_t msg[400];
    NpShowAnswer(hDlg, ctx, f, msg, _countof(msg));
    // The Found list's entry for this address, when it has one (else none).
    if (ctx->found) {
        int pick = -1;
        for (int i = 0; i < ctx->found->n; i++) {
            const NpFind* g = ctx->found->found[i];
            if (g->port == f->port && _stricmp(g->host, f->host) == 0) pick = i;
        }
        SendDlgItemMessageW(hDlg, IDC_NP_FOUND, CB_SETCURSEL, (WPARAM)pick, 0);
    }
    SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
    NpFindRelease(f);
}

static void NpShowAnswer(HWND hDlg, NpDlgCtx* ctx, NpFind* f, wchar_t* msg, size_t msg_cch) {
    wchar_t addr[300];
    wchar_t host_w[256];
    EmuUtf8ToWide(f->host, host_w, _countof(host_w));
    _snwprintf_s(addr, _countof(addr), _TRUNCATE, L"%s:%u", host_w, f->port);
    switch (f->result) {
    case NP_FIND_OK: {
        const int n_out = NpListFromFind(hDlg, &ctx->outs, f);
        const int n_in  = NpListFromFind(hDlg, &ctx->ins, f);
        if (ctx->known) {                    // what OK and Apply store
            NpKnownFromFind(ctx->known, f);
            ctx->known_ok  = 1;
            ctx->known_new = 1;
        }
        wchar_t who[EMUNET_NAME_MAX + 16];
        NpWhoText(f->os, who, _countof(who));
        _snwprintf_s(msg, msg_cch, _TRUNCATE,
                     L"%d output%s and %d input%s on %s (%s).",
                     n_out, n_out == 1 ? L"" : L"s", n_in, n_in == 1 ? L"" : L"s",
                     f->player[0] ? f->player : addr, who);
        break;
    }
    case NP_FIND_RESOLVE:
        _snwprintf_s(msg, msg_cch, _TRUNCATE,
                     L"\"%s\" is not an address this computer can find.", host_w);
        break;
    case NP_FIND_CONNECT: {
        // NOTHING LISTENS THERE NOW - a Netplay stopped, or an audio service
        // whose listening Vauxes were all deleted (it closes its port). Each
        // list is that one line and nothing else (owner, 2026-12-07): no
        // old choice kept beside it. OK stores the empty list.
        NpList* lists[2] = { &ctx->outs, &ctx->ins };
        for (int k = 0; k < 2; k++) {
            lists[k]->offered = 0;
            lists[k]->dropped[0] = L'\0';
            NpItemsReset(lists[k]);
            wcsncpy_s(lists[k]->items[0].name, _countof(lists[k]->items[0].name),
                      L"None: no listening ports on the host", _TRUNCATE);
            NpFillList(hDlg, lists[k], NULL);
        }
        if (ctx->known) {
            f->n = 0;
            wcsncpy_s(f->player, _countof(f->player), ctx->known->player, _TRUNCATE);
            wcsncpy_s(f->os, _countof(f->os), ctx->known->os, _TRUNCATE);
            NpKnownFromFind(ctx->known, f);
            ctx->known_ok  = 1;
            ctx->known_new = 1;
        }
        _snwprintf_s(msg, msg_cch, _TRUNCATE,
                     L"Nothing answers at %s: no Netplay or listening Vaux there, or a "
                     L"firewall blocks the port.", addr);
        break;
    }
    case NP_FIND_NOREPLY:
        _snwprintf_s(msg, msg_cch, _TRUNCATE,
                     L"Nothing answered at %s. Is a Netplay, or a listening Vaux, "
                     L"running there, and is the port open in its firewall?", addr);
        break;
    case NP_FIND_ERROR:
        _snwprintf_s(msg, msg_cch, _TRUNCATE, L"The Netplay at %s says: %s", addr,
                     f->message[0] ? f->message : L"(no reason given)");
        break;
    default:
        wcsncpy_s(msg, msg_cch, L"The network could not be started.", _TRUNCATE);
        break;
    }
}

// ---------------------------------------------------------------------
// Scan network: the dialog's side.
// ---------------------------------------------------------------------

static void NpStartScan(HWND hDlg, NpDlgCtx* ctx) {
    wchar_t port_s[16], msg[300], net_w[32];
    EmuNetU32 net = 0, first, last;
    int bits = 0;
    if (ctx->find || ctx->scan) return;          // one at a time
    if (NpAddressKind(hDlg, &net, &bits) != NP_ADDR_NET) return;    // the button is off
    PanelNetIpText(net, net_w, _countof(net_w));
    if (!EmuNetScanNetRange(net, bits, &first, &last)) {
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"%s/%d is not a network Scan network takes: from /%d (%d addresses) to "
                     L"/%d.", net_w, bits, EMUNET_SCAN_MIN_BITS,
                     (1 << (32 - EMUNET_SCAN_MIN_BITS)) - 2, EMUNET_SCAN_MAX_BITS);
        SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
        return;
    }
    GetDlgItemTextW(hDlg, IDC_NP_PORT, port_s, _countof(port_s));
    const unsigned long port = wcstoul(port_s, NULL, 10);
    NpScan* sc = (NpScan*)calloc(1, sizeof(NpScan));
    if (!sc) return;
    sc->refs = 2;                                // the dialog's and the worker's
    sc->dlg  = hDlg;
    sc->net  = net;
    sc->bits = bits;
    sc->extra_port = (port > 0 && port <= 65535) ? (unsigned)port : 0;
    HANDLE th = CreateThread(NULL, 0, NpScanProc, sc, 0, NULL);
    if (!th) { free(sc); return; }
    CloseHandle(th);                             // it ends by itself
    ctx->scan = sc;
    NpNetButtons(hDlg, ctx);
    // A port of its own is asked alone (EmuNetScanPorts).
    if (sc->extra_port && !EmuNetScanStdPort(sc->extra_port)) {
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"Scanning %s/%d for Netplays and listening Vauxes on port %u \x2026",
                     net_w, bits, sc->extra_port);
    } else {
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"Scanning %s/%d for Netplays and listening Vauxes (ports %u-%u) \x2026",
                     net_w, bits, EMUNET_SCAN_PORT_FIRST,
                     EMUNET_SCAN_PORT_FIRST + EMUNET_SCAN_PORT_COUNT - 1);
    }
    SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
}

// One Found entry: "NAME - 192.168.1.20:47000 (Netplay, Windows ...)", and
// "this computer" for its own.
static void NpFoundLabel(const NpFind* f, int this_computer, wchar_t* out, size_t cch) {
    wchar_t host_w[256], who[EMUNET_NAME_MAX + 16];
    const wchar_t* here = this_computer ? L", this computer" : L"";
    EmuUtf8ToWide(f->host, host_w, _countof(host_w));
    if (f->result == NP_FIND_OK) {
        NpWhoText(f->os, who, _countof(who));
        // "netplay" in this list, as "hub" (owner, 2026-12-09).
        if (wcsncmp(who, L"Netplay", 7) == 0) who[0] = L'n';
        _snwprintf_s(out, cch, _TRUNCATE, L"%s \x2014 %s:%u (%s%s)",
                     f->player[0] ? f->player : host_w, host_w, f->port, who, here);
    } else {
        _snwprintf_s(out, cch, _TRUNCATE, L"%s:%u (refused%s: %s)", host_w, f->port, here,
                     f->message[0] ? f->message : L"no reason given");
    }
}

// A Found entry picked: its address into the form, its answer into the lists
// and the status line (after `prefix`, when given).
static void NpPickFound(HWND hDlg, NpDlgCtx* ctx, int i, const wchar_t* prefix) {
    wchar_t host_w[256], msg[400], line[800];
    if (!ctx->found || i < 0 || i >= ctx->found->n || ctx->find || ctx->scan ||
        ctx->mode != EMUSBK_VAUX_MODE_NETWORK) {
        return;
    }
    NpFind* f = ctx->found->found[i];
    EmuUtf8ToWide(f->host, host_w, _countof(host_w));
    SetDlgItemTextW(hDlg, IDC_NP_HOST, host_w);
    SetDlgItemInt(hDlg, IDC_NP_PORT, f->port, FALSE);
    NpShowAnswer(hDlg, ctx, f, msg, _countof(msg));
    _snwprintf_s(line, _countof(line), _TRUNCATE, L"%s%s%s", prefix ? prefix : L"",
                 prefix ? L" " : L"", msg);
    SetDlgItemTextW(hDlg, IDC_NP_STATUS, line);
}

static void NpScanDone(HWND hDlg, NpDlgCtx* ctx) {
    NpScan* sc = ctx->scan;
    HWND cb = GetDlgItem(hDlg, IDC_NP_FOUND);
    wchar_t msg[400];
    if (!sc) return;
    ctx->scan = NULL;
    NpNetButtons(hDlg, ctx);
    // The new answers replace the last scan's, whatever the far side now.
    if (ctx->found) NpScanRelease(ctx->found);
    ctx->found = sc;
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < sc->n; i++) {
        wchar_t label[EMUNET_NAME_MAX * 2 + 300];
        NpFoundLabel(sc->found[i], sc->here[i], label, _countof(label));
        SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)label);
    }
    if (sc->result < 0) {
        wcsncpy_s(msg, _countof(msg), L"Scan network could not start: the network could not "
                  L"be read.", _TRUNCATE);
    } else if (sc->n == 0) {
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"No Netplay or listening Vaux answered on %s (%d address%s). A firewall "
                     L"there may block the port: enter its address and use Find endpoints.",
                     sc->subnets, sc->scanned, sc->scanned == 1 ? L"" : L"es");
    } else {
        // Short: the picked one's answer follows it on two lines.
        _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"%d found.", sc->n);
    }
    SetDlgItemTextW(hDlg, IDC_NP_STATUS, msg);
    if (sc->n > 0 && ctx->mode == EMUSBK_VAUX_MODE_NETWORK) {
        // The first listening host fills the combo itself (owner,
        // 2026-12-09) - and the address, which turns Find endpoints on.
        // Nothing is saved until OK or Apply.
        SendMessageW(cb, CB_SETCURSEL, 0, 0);
        NpPickFound(hDlg, ctx, 0, msg);
    }
}

// Wording of VauxNameCheck's verdict.
static int NpNameOk(HWND hDlg, NpDlgCtx* ctx, const wchar_t* name) {
    const wchar_t* msg;
    switch (VauxNameCheck(&ctx->st->m, name, ctx->edit_name)) {
    case EMU_NAME_OK:       return 1;
    case EMU_NAME_EMPTY:    msg = L"Name cannot be empty."; break;
    case EMU_NAME_TOO_LONG: msg = L"Name too long (max 64 characters)."; break;
    case EMU_NAME_BAD_CHAR: msg = L"Name contains an invalid character.\n\n"
                                  L"Not allowed: \\ / : \" & | ^ < > % ! or control "
                                  L"characters."; break;
    case EMU_NAME_RESERVED: msg = L"This name is reserved: MixerOut, MixerIn, hw_*, "
                                  L"agg_*, net_*, the devices' names such as "
                                  L"\"0404 (1)\", and names ending in \"(emusbk)\"."; break;
    default:                msg = L"An endpoint, aggregate or Vaux with this name "
                                  L"already exists."; break;
    }
    MessageBoxW(hDlg, msg, L"Vaux", MB_OK | MB_ICONWARNING);
    return 0;
}

// A number field: blank = 0; otherwise lo..hi, or -1.
static long NpReadNumber(HWND hDlg, int id, long lo, long hi) {
    wchar_t t[16];
    GetDlgItemTextW(hDlg, id, t, _countof(t));
    NpTrim(t);
    if (!t[0]) return 0;
    wchar_t* end = NULL;
    const long v = wcstol(t, &end, 10);
    if (!end || *end || v < lo || v > hi) return -1;
    return v;
}

// The form: its name (trimmed) and settings. NULL, or what is wrong with
// them - the name is NpNameOk's to judge.
static const wchar_t* NpReadForm(HWND hDlg, NpDlgCtx* ctx, wchar_t* name, size_t name_cch,
                                 EmuVauxCfg* cfg) {
    GetDlgItemTextW(hDlg, IDC_NP_NAME, name, (int)name_cch);
    NpTrim(name);
    memset(cfg, 0, sizeof(*cfg));
    const int net = ctx->mode == EMUSBK_VAUX_MODE_NETWORK;
    // The address and port are kept whatever the far side, so a switch
    // back to the Netplay finds them; only a Netplay needs them.
    GetDlgItemTextW(hDlg, IDC_NP_HOST, cfg->host, _countof(cfg->host));
    NpTrim(cfg->host);
    cfg->mode = ctx->mode;
    NpListChoice(hDlg, &ctx->outs, cfg->endpoint, _countof(cfg->endpoint),
                 cfg->endpoint_name, _countof(cfg->endpoint_name));
    NpListChoice(hDlg, &ctx->ins, cfg->input, _countof(cfg->input),
                 cfg->input_name, _countof(cfg->input_name));
    if (net && !cfg->host[0]) {
        return L"Enter the address of the computer running the Netplay.";
    }
    if (net && NpAddressKind(hDlg, NULL, NULL) == NP_ADDR_NET) {
        return L"A network is for Scan network: pick one of the listening hosts it finds, "
               L"or enter a computer's address.";
    }
    if (net && NpAddressKind(hDlg, NULL, NULL) == NP_ADDR_BAD) {
        return L"The address is not an IP address (as 192.168.1.20), a computer or domain "
               L"name, or a network (as 192.168.1.0/24).";
    }
    // A hub with several listening Vauxes refuses "" (HubListenHandOver).
    if (net && ((ctx->outs.hub && ctx->outs.offered > 1 && !cfg->endpoint[0]) ||
                (ctx->ins.hub && ctx->ins.offered > 1 && !cfg->input[0]))) {
        return L"That computer has several listening Vauxes: pick one as the output "
               L"and the input.";
    }
    long port = NpReadNumber(hDlg, IDC_NP_PORT, 1, 65535);
    if (port < 0 && net) return L"The port is a number from 1 to 65535 (blank: 47000).";
    if (port < 0) port = 0;
    long lat = NpReadNumber(hDlg, IDC_NP_LATENCY, 1, 2000);
    // Greyed while listening (the connecting Vaux's counts): kept, not judged.
    if (lat < 0 && ctx->mode == EMUSBK_VAUX_MODE_LISTEN) lat = (long)ctx->stored.latency_ms;
    if (lat < 0) return L"The latency is 1 to 2000 ms, or blank for the default.";
    cfg->port       = (DWORD)port;
    cfg->latency_ms = (DWORD)lat;
    return NULL;
}

// The same settings, as stored: the display names follow the ids.
static int NpCfgSame(const EmuVauxCfg* a, const EmuVauxCfg* b) {
    return wcscmp(a->host, b->host) == 0 && a->port == b->port &&
           wcscmp(a->endpoint, b->endpoint) == 0 && a->latency_ms == b->latency_ms &&
           wcscmp(a->input, b->input) == 0 && a->mode == b->mode;
}

// Apply: always on for a Vaux not yet made; else while the form differs
// from what was saved, is not valid (a press says why), or a Find listed
// the Player's endpoints again.
static void NpApplySync(HWND hDlg, NpDlgCtx* ctx) {
    wchar_t name[120];
    EmuVauxCfg cfg;
    const wchar_t* err = NpReadForm(hDlg, ctx, name, _countof(name), &cfg);
    DlgApplyEnable(hDlg, !ctx->edit_name || err || ctx->known_new ||
                         wcscmp(name, ctx->base_name) != 0 || !NpCfgSame(&cfg, &ctx->base));
}

// The form as it now stands is what was saved.
static void NpTakeBase(HWND hDlg, NpDlgCtx* ctx) {
    NpReadForm(hDlg, ctx, ctx->base_name, _countof(ctx->base_name), &ctx->base);
    ctx->known_new = 0;
}

// OK and Apply. -1: the form is not valid - said, and the dialog stays;
// 0: it could not be saved (the tray says so); 1: saved, or nothing to save.
// A new Vaux, once saved, is edited from then on.
static int NpCommit(HWND hDlg, NpDlgCtx* ctx) {
    wchar_t name[120];
    EmuVauxCfg cfg;
    const wchar_t* err = NpReadForm(hDlg, ctx, name, _countof(name), &cfg);
    if (!NpNameOk(hDlg, ctx, name)) return -1;
    if (err) {
        MessageBoxW(hDlg, err, L"Vaux", MB_OK | MB_ICONWARNING);
        return -1;
    }
    PanelState* st = ctx->st;
    const int was_edit = ctx->edit_name != NULL;
    if (was_edit && !ctx->known_new && wcscmp(name, ctx->base_name) == 0 &&
        NpCfgSame(&cfg, &ctx->base)) {
        return 1;
    }
    // A rename first: it moves the settings key and the routes, then the
    // new settings land on the moved key.
    if (was_edit && wcscmp(ctx->edit_name, name) != 0 &&
        !VauxRename(&st->m, ctx->edit_name, name)) {
        TrayNotify(st, L"Vaux", L"The Vaux could not be renamed.");
        return 0;
    }
    // A change of case only is no rename (VauxRename): the settings
    // stay under the old spelling.
    if (!was_edit || _wcsicmp(ctx->edit_name, name) != 0) {
        wcsncpy_s(ctx->cur, _countof(ctx->cur), name, _TRUNCATE);
    }
    if (!VauxSet(&st->m, ctx->cur, &cfg)) {
        // A rename that went through is kept: the dialog edits the new name.
        if (was_edit) {
            OnVirtualsChanged(st);
            ctx->saved = 1;
        }
        TrayNotify(st, L"Vaux", L"The Vaux's settings could not be saved.");
        return 0;
    }
    // The Player's endpoints with them, as the dialog last had them.
    if (ctx->known_ok) VauxKnownSet(ctx->cur, ctx->known);
    ctx->edit_name = ctx->cur;
    ctx->stored    = cfg;
    ctx->saved     = 1;
    SetWindowTextW(hDlg, L"Edit Vaux");

    OnVirtualsChanged(st);
    // Still selected after an edit: the next Edit or Delete is one click.
    if (was_edit) {
        wcsncpy_s(st->matrix_sel_net, _countof(st->matrix_sel_net), ctx->cur, _TRUNCATE);
        MatrixEndpointButtonsSync(st);
        if (st->hwnd_matrix) InvalidateRect(st->hwnd_matrix, NULL, FALSE);
    }
    NpTakeBase(hDlg, ctx);
    NpApplySync(hDlg, ctx);
    return 1;
}

// ---------------------------------------------------------------------
// THE HUB'S LISTENING (item 8, owner 2026-12-06): one port and one
// allowed list for every listening Vaux, from "Port and allowed
// computers..." in a listening Vaux's settings. The list works as the
// Netplay's own (its tray's Allowed computers); the rules are
// net/emusbk_netallow.h's, the storage the model's (VauxListenGet/Set).
// ---------------------------------------------------------------------

// The note under the list: `text`, or (NULL or "") the standing one.
static void VxlNote(HWND d, const wchar_t* text) {
    SetDlgItemTextW(d, IDC_VXL_NOTE, text && text[0] ? text
        : L"Other computers reach this port only if Windows Firewall lets the audio "
          L"service (emusbk_hubd.exe) in.");
}

// The list box, as entries. How many.
static int VxlListForm(HWND d, EmuNetAllow* list) {
    wchar_t t[64];
    const int count = (int)SendDlgItemMessageW(d, IDC_VXL_LIST, LB_GETCOUNT, 0, 0);
    int n = 0;
    for (int i = 0; i < count && n < EMUNET_ALLOWED_MAX; i++) {
        if (SendDlgItemMessageW(d, IDC_VXL_LIST, LB_GETTEXTLEN, (WPARAM)i, 0) <
            (LRESULT)_countof(t)) {
            SendDlgItemMessageW(d, IDC_VXL_LIST, LB_GETTEXT, (WPARAM)i, (LPARAM)t);
            if (EmuNetAllowParse(t, &list[n])) n++;
        }
    }
    return n;
}

// The form: the port (blank = 0) and the list. 0 = the port is not one.
static int VxlForm(HWND d, EmuVauxListenCfg* c) {
    memset(c, 0, sizeof(*c));
    const long port = NpReadNumber(d, IDC_VXL_PORT, 1, 65535);
    c->n_allowed = VxlListForm(d, c->allowed);
    if (port < 0) return 0;
    c->port = (DWORD)port;
    return 1;
}

// Add, Remove, and Apply - on while the form differs from what is stored,
// or an address is typed and not yet added (Apply adds it).
static void VxlButtons(HWND d) {
    EmuVauxListenCfg form, now;
    wchar_t t[64];
    GetDlgItemTextW(d, IDC_VXL_ADDR, t, _countof(t));
    NpTrim(t);
    EnableWindow(GetDlgItem(d, IDC_VXL_ADD), t[0] != L'\0');
    EnableWindow(GetDlgItem(d, IDC_VXL_REMOVE),
                 SendDlgItemMessageW(d, IDC_VXL_LIST, LB_GETCURSEL, 0, 0) != LB_ERR);
    const int port_ok = VxlForm(d, &form);
    VauxListenGet(&now);
    int differs = !port_ok || t[0] != L'\0' || form.port != now.port ||
                  form.n_allowed != now.n_allowed;
    for (int i = 0; !differs && i < form.n_allowed; i++) {
        differs = form.allowed[i].ip != now.allowed[i].ip ||
                  form.allowed[i].mask != now.allowed[i].mask;
    }
    DlgApplyEnable(d, differs);
}

// The address typed in, into the list. 1 = added (or already there).
static int VxlAdd(HWND d) {
    wchar_t t[64], f[24];
    EmuNetAllow e;
    LRESULT at;
    GetDlgItemTextW(d, IDC_VXL_ADDR, t, _countof(t));
    if (!EmuNetAllowParse(t, &e)) {
        VxlNote(d, L"Not an address: type one like 192.168.1.20, or a network like "
                   L"192.168.1.0/24.");
        SetFocus(GetDlgItem(d, IDC_VXL_ADDR));
        return 0;
    }
    EmuNetAllowFormat(&e, f, _countof(f));
    at = SendDlgItemMessageW(d, IDC_VXL_LIST, LB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)f);
    if (at == LB_ERR) {
        if (SendDlgItemMessageW(d, IDC_VXL_LIST, LB_GETCOUNT, 0, 0) >= EMUNET_ALLOWED_MAX) {
            VxlNote(d, L"The list is full: remove an entry first.");
            return 0;
        }
        at = SendDlgItemMessageW(d, IDC_VXL_LIST, LB_ADDSTRING, 0, (LPARAM)f);
    }
    SendDlgItemMessageW(d, IDC_VXL_LIST, LB_SETCURSEL, (WPARAM)at, 0);
    SetDlgItemTextW(d, IDC_VXL_ADDR, L"");
    VxlNote(d, e.mask == 0 ? L"Added: 0.0.0.0/0 lets ANY computer connect." : L"");
    VxlButtons(d);
    return 1;
}

// Apply and OK: an address typed and not yet added first, then the port
// judged, then stored. 1 = done (or nothing to do); 0 = said why, stays.
static int VxlCommit(HWND d, PanelState* st) {
    EmuVauxListenCfg c;
    wchar_t t[64];
    GetDlgItemTextW(d, IDC_VXL_ADDR, t, _countof(t));
    NpTrim(t);
    if (t[0] && !VxlAdd(d)) return 0;
    if (!VxlForm(d, &c)) {
        VxlNote(d, L"The port is a number from 1 to 65535, or blank for the default.");
        SetFocus(GetDlgItem(d, IDC_VXL_PORT));
        return 0;
    }
    if (!VauxListenSet(&st->m, &c)) {
        TrayNotify(st, L"Vaux", L"The listening settings could not be saved.");
        return 0;
    }
    VxlButtons(d);
    return 1;
}

static INT_PTR CALLBACK VauxListenDlgProc(HWND d, UINT msg, WPARAM wp, LPARAM lp) {
    PanelState* st = (PanelState*)GetWindowLongPtrW(d, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        EmuVauxListenCfg c;
        wchar_t f[24];
        SetWindowLongPtrW(d, GWLP_USERDATA, (LONG_PTR)lp);
        VauxListenGet(&c);
        SendDlgItemMessageW(d, IDC_VXL_PORT, EM_SETLIMITTEXT, 5, 0);
        SendDlgItemMessageW(d, IDC_VXL_ADDR, EM_SETLIMITTEXT, 40, 0);
        if (c.port) SetDlgItemInt(d, IDC_VXL_PORT, c.port, FALSE);
        {
            // The default as it stands here (owner, 2026-12-07): a Netplay's
            // 47000, unless a Netplay holds it on this computer.
            wchar_t hint[120];
            const unsigned def = EmuNetHubDefaultPort();
            if (def == EMUNET_DEFAULT_PORT) {
                _snwprintf_s(hint, _countof(hint), _TRUNCATE, L"blank: %u", def);
            } else {
                _snwprintf_s(hint, _countof(hint), _TRUNCATE,
                             L"blank: %u (the Netplay here has %u)", def,
                             (unsigned)EMUNET_DEFAULT_PORT);
            }
            SetDlgItemTextW(d, IDC_VXL_PORT_HINT, hint);
        }
        for (int i = 0; i < c.n_allowed; i++) {
            EmuNetAllowFormat(&c.allowed[i], f, _countof(f));
            SendDlgItemMessageW(d, IDC_VXL_LIST, LB_ADDSTRING, 0, (LPARAM)f);
        }
        VxlNote(d, NULL);
        VxlButtons(d);
        SetFocus(GetDlgItem(d, IDC_VXL_ADDR));
        return FALSE;                           // the focus is set
    }
    case WM_COMMAND:
        if (!st) return FALSE;
        switch (LOWORD(wp)) {
        case IDC_VXL_ADD:
            VxlAdd(d);
            return TRUE;
        case IDC_VXL_REMOVE: {
            const LRESULT sel = SendDlgItemMessageW(d, IDC_VXL_LIST, LB_GETCURSEL, 0, 0);
            if (sel != LB_ERR) SendDlgItemMessageW(d, IDC_VXL_LIST, LB_DELETESTRING, (WPARAM)sel, 0);
            VxlNote(d, NULL);
            VxlButtons(d);
            return TRUE;
        }
        case IDC_VXL_LIST:
            if (HIWORD(wp) == LBN_SELCHANGE) VxlButtons(d);
            return TRUE;
        case IDC_VXL_ADDR:
        case IDC_VXL_PORT:
            if (HIWORD(wp) == EN_CHANGE) {
                VxlNote(d, NULL);
                VxlButtons(d);
            }
            return TRUE;
        case IDC_DLG_APPLY:
            if (VxlCommit(d, st)) VxlNote(d, L"Applied.");
            return TRUE;
        case IDOK: {
            wchar_t t[64];
            // Enter in the address box adds it and stays.
            GetDlgItemTextW(d, IDC_VXL_ADDR, t, _countof(t));
            NpTrim(t);
            if (t[0] && GetFocus() == GetDlgItem(d, IDC_VXL_ADDR)) {
                VxlAdd(d);
                return TRUE;
            }
            if (VxlCommit(d, st)) EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            // What an Apply stored stays.
            EndDialog(d, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

void VauxListenDialog(HWND parent, PanelState* st) {
    if (!st) return;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(parent, GWLP_HINSTANCE);
    DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_VAUX_LISTEN), parent, VauxListenDlgProc,
                    (LPARAM)st);
}

static INT_PTR CALLBACK VauxDlgProc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    NpDlgCtx* ctx = (NpDlgCtx*)GetWindowLongPtrW(hDlg, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG: {
        ctx = (NpDlgCtx*)lp;
        SetWindowLongPtrW(hDlg, GWLP_USERDATA, (LONG_PTR)ctx);
        SetWindowTextW(hDlg, ctx->edit_name ? L"Edit Vaux" : L"Add Vaux");
        SendDlgItemMessageW(hDlg, IDC_NP_NAME, EM_SETLIMITTEXT, EMU_ENDPOINT_NAME_MAX, 0);
        SendDlgItemMessageW(hDlg, IDC_NP_HOST, EM_SETLIMITTEXT, 255, 0);
        SendDlgItemMessageW(hDlg, IDC_NP_PORT, EM_SETLIMITTEXT, 5, 0);
        SendDlgItemMessageW(hDlg, IDC_NP_LATENCY, EM_SETLIMITTEXT, 4, 0);

        EmuVauxCfg cfg;
        memset(&cfg, 0, sizeof(cfg));
        // A new Vaux starts on a device of this computer: nothing else to
        // install. An existing one on the far side it has.
        cfg.mode = EMUSBK_VAUX_MODE_LOCAL;
        if (ctx->edit_name) VauxGet(ctx->edit_name, &cfg);
        ctx->stored = cfg;
        ctx->mode   = cfg.mode;
        SetDlgItemTextW(hDlg, IDC_NP_NAME, ctx->edit_name ? ctx->edit_name : ctx->suggest);
        SetDlgItemTextW(hDlg, IDC_NP_HOST, cfg.host);
        SetDlgItemInt(hDlg, IDC_NP_PORT, cfg.port ? cfg.port : EMUNET_DEFAULT_PORT, FALSE);
        if (cfg.latency_ms) SetDlgItemInt(hDlg, IDC_NP_LATENCY, cfg.latency_ms, FALSE);
        {
            static const struct { const wchar_t* text; DWORD mode; } sides[] = {
                { L"An audio device of this computer",                 EMUSBK_VAUX_MODE_LOCAL },
                { L"A Netplay or a listening Vaux on another computer", EMUSBK_VAUX_MODE_NETWORK },
                { L"Another computer's Vaux connects here (listening)", EMUSBK_VAUX_MODE_LISTEN },
            };
            HWND cb = GetDlgItem(hDlg, IDC_NP_MODE);
            for (int k = 0; k < (int)_countof(sides); k++) {
                const int i = (int)SendMessageW(cb, CB_ADDSTRING, 0,
                                                (LPARAM)EmuLoc_W(sides[k].text));
                SendMessageW(cb, CB_SETITEMDATA, i, sides[k].mode);
                if (sides[k].mode == ctx->mode) SendMessageW(cb, CB_SETCURSEL, i, 0);
            }
        }
        NpApplyMode(hDlg, ctx);

        // An edit starts on the address (a Netplay's), the output (a device
        // here) or the listening button, a new one on its name.
        const int focus = !ctx->edit_name                       ? IDC_NP_NAME
                        : ctx->mode == EMUSBK_VAUX_MODE_LOCAL   ? IDC_NP_OUTPUT
                        : ctx->mode == EMUSBK_VAUX_MODE_LISTEN  ? IDC_NP_LISTEN
                                                                : IDC_NP_HOST;
        if (focus == IDC_NP_NAME || focus == IDC_NP_HOST) {
            SendDlgItemMessageW(hDlg, focus, EM_SETSEL, 0, -1);
        }
        SetFocus(GetDlgItem(hDlg, focus));
        NpTakeBase(hDlg, ctx);
        // A saved choice the lists dropped (NpListFromFind) is still what is
        // saved: the base keeps it, so Apply is on and OK stores the new one.
        if (ctx->edit_name && ctx->outs.dropped[0]) {
            wcsncpy_s(ctx->base.endpoint, _countof(ctx->base.endpoint), ctx->stored.endpoint, _TRUNCATE);
        }
        if (ctx->edit_name && ctx->ins.dropped[0]) {
            wcsncpy_s(ctx->base.input, _countof(ctx->base.input), ctx->stored.input, _TRUNCATE);
        }
        NpApplySync(hDlg, ctx);
        return FALSE;
    }

    case WMAPP_NP_FOUND:
        if (ctx) {
            NpFindDone(hDlg, ctx);
            NpApplySync(hDlg, ctx);
        }
        return TRUE;

    case WMAPP_NP_SCANNED:
        if (ctx) {
            NpScanDone(hDlg, ctx);
            NpApplySync(hDlg, ctx);
        }
        return TRUE;

    case WM_DESTROY:
        // A Find or a scan still running keeps its own reference and frees the job.
        if (ctx && ctx->find) {
            NpFindRelease(ctx->find);
            ctx->find = NULL;
        }
        if (ctx && ctx->scan) {
            NpScanRelease(ctx->scan);
            ctx->scan = NULL;
        }
        if (ctx && ctx->found) {
            NpScanRelease(ctx->found);
            ctx->found = NULL;
        }
        return FALSE;

    case WM_COMMAND:
        if (!ctx) return FALSE;
        if (LOWORD(wp) == IDC_NP_FIND && HIWORD(wp) == BN_CLICKED) {
            NpStartFind(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_NP_SCAN && HIWORD(wp) == BN_CLICKED) {
            NpStartScan(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_NP_FOUND && HIWORD(wp) == CBN_SELCHANGE) {
            NpPickFound(hDlg, ctx,
                        (int)SendDlgItemMessageW(hDlg, IDC_NP_FOUND, CB_GETCURSEL, 0, 0), NULL);
            NpApplySync(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_NP_LISTEN && HIWORD(wp) == BN_CLICKED) {
            // Saved by its own OK, for every listening Vaux at once.
            VauxListenDialog(hDlg, ctx->st);
            if (ctx->mode == EMUSBK_VAUX_MODE_LISTEN) NpListenStatus(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_NP_MODE && HIWORD(wp) == CBN_SELCHANGE) {
            const int sel = (int)SendDlgItemMessageW(hDlg, IDC_NP_MODE, CB_GETCURSEL, 0, 0);
            const DWORD m = sel >= 0
                ? (DWORD)SendDlgItemMessageW(hDlg, IDC_NP_MODE, CB_GETITEMDATA, sel, 0)
                : EMUSBK_VAUX_MODE_NETWORK;
            if (m != ctx->mode) {
                ctx->mode = m;
                NpApplyMode(hDlg, ctx);
                NpApplySync(hDlg, ctx);
            }
            return TRUE;
        }
        if ((LOWORD(wp) == IDC_NP_NAME || LOWORD(wp) == IDC_NP_HOST ||
             LOWORD(wp) == IDC_NP_PORT || LOWORD(wp) == IDC_NP_LATENCY) &&
            HIWORD(wp) == EN_CHANGE) {
            if (LOWORD(wp) == IDC_NP_HOST) NpNetButtons(hDlg, ctx);   // which button
            NpApplySync(hDlg, ctx);
            return TRUE;
        }
        if ((LOWORD(wp) == IDC_NP_OUTPUT || LOWORD(wp) == IDC_NP_INPUT) &&
            HIWORD(wp) == CBN_SELCHANGE) {
            NpApplySync(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_DLG_APPLY) {
            NpCommit(hDlg, ctx);
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            if (NpCommit(hDlg, ctx) >= 0) EndDialog(hDlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}

int VauxDialog(HWND parent, PanelState* st, const wchar_t* name,
                   const wchar_t* suggest) {
    if (!st) return 0;
    NpDlgCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.st = st;
    if (name && name[0]) {
        wcsncpy_s(ctx.cur, _countof(ctx.cur), name, _TRUNCATE);
        ctx.edit_name = ctx.cur;
    }
    if (suggest) wcsncpy_s(ctx.suggest, _countof(ctx.suggest), suggest, _TRUNCATE);
    ctx.outs.ctl      = IDC_NP_OUTPUT;
    ctx.ins.ctl       = IDC_NP_INPUT;
    ctx.ins.is_input  = 1;
    ctx.outs.items = (NpItem*)calloc(NP_MAX_OUTPUTS + 2, sizeof(NpItem));
    ctx.ins.items  = (NpItem*)calloc(NP_MAX_OUTPUTS + 2, sizeof(NpItem));
    ctx.known      = (EmuVauxKnown*)calloc(1, sizeof(EmuVauxKnown));
    if (!ctx.outs.items || !ctx.ins.items || !ctx.known) {
        free(ctx.outs.items);
        free(ctx.ins.items);
        free(ctx.known);
        return 0;
    }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtrW(parent, GWLP_HINSTANCE);
    // OK and Apply save in the dialog (NpCommit); Cancel keeps what an
    // Apply saved.
    DialogBoxParamW(hInst, MAKEINTRESOURCEW(IDD_DLG_VAUX),
                    parent, VauxDlgProc, (LPARAM)&ctx);
    free(ctx.outs.items);
    free(ctx.ins.items);
    free(ctx.known);
    return ctx.saved;
}

// The selected Vaux's name, copied, or "" (MatrixSelNetCol).
static int NpSelectedName(PanelState* st, wchar_t* out, size_t cch) {
    const int c = MatrixSelNetCol(st);
    if (c < 0) { out[0] = L'\0'; return 0; }
    wcsncpy_s(out, cch, st->m.vaux[c - MatrixNetColFirst(&st->m)], _TRUNCATE);
    return 1;
}

void VauxEditAction(HWND page, PanelState* st) {
    wchar_t name[80];
    if (!NpSelectedName(st, name, _countof(name))) return;
    VauxDialog(page, st, name, NULL);
}

void VauxDeleteAction(HWND page, PanelState* st) {
    wchar_t name[80], prompt[300];
    if (!NpSelectedName(st, name, _countof(name))) return;
    _snwprintf_s(prompt, _countof(prompt), _TRUNCATE,
                 L"Delete Vaux %s?\n\nIts settings and every route that uses it "
                 L"\x2014 in either direction \x2014 are removed. Its far side, the "
                 L"device or the Netplay, is not touched.", name);
    if (MessageBoxW(page, prompt, L"Delete endpoint", MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }
    VauxForget(&st->m, name);
    OnVirtualsChanged(st);
}

// ---------------------------------------------------------------------
// The tray, once per outage (owner, 2026-11-02).
//
// An outage: a ROUTED Vaux whose agent has not streamed for
// NP_OUTAGE_MS. Its row exists only while a route touches it, so an
// unrouted Vaux is not an outage. Told once; told again only after it
// has streamed in between. Called from the hub status tick.
// ---------------------------------------------------------------------
typedef struct {
    wchar_t   col[80];
    ULONGLONG down_since;
    int       told;
} NpOutage;

// The Vaux's own name from its agent's id (net_<name>).
static const wchar_t* NpVauxNameOf(const wchar_t* col) {
    const size_t pl = wcslen(EMUSBK_NET_COL_PREFIX_W);
    return _wcsnicmp(col, EMUSBK_NET_COL_PREFIX_W, pl) == 0 ? col + pl : col;
}

// Was the far side an emusbk hub's listening Vaux when Find last listed it,
// rather than a Netplay? Its stored answer says (NpIsHub). 0 = a Netplay,
// or nothing stored.
static int NpVauxFarIsHub(const wchar_t* name) {
    EmuVauxKnown* k = (EmuVauxKnown*)malloc(sizeof(*k));   // ~50 KB: not on the stack
    int hub = 0;
    if (k && VauxKnownGet(name, k)) hub = NpIsHub(k->os);
    free(k);
    return hub;
}

// A LISTENING Vaux whose column sends nothing because its source runs at
// another rate than the session (EmuStatusListenRateOff) - the owner found
// it only by asking (2026-12-08): told once after NP_OUTAGE_MS; again only
// after it matched, or the session ended, in between.
static void NpRateOffTick(PanelState* st, int reset) {
    static NpOutage s_rate[EMUSBK_MAX_VAUX];
    const ULONGLONG now = GetTickCount64();
    if (reset) memset(s_rate, 0, sizeof(s_rate));
    if (!st || !st->m.hub_valid) return;

    NpOutage next[EMUSBK_MAX_VAUX];
    memset(next, 0, sizeof(next));
    int n = st->m.hub.n_net_info;
    if (n > EMUSBK_MAX_VAUX) n = EMUSBK_MAX_VAUX;
    for (int i = 0; i < n; i++) {
        const EmusbkHubVauxInfo* r = &st->m.hub.net_info[i];
        const int off = EmuStatusListenRateOff(&st->m.hub, r);
        if (!off) continue;                                 // fine: nothing kept
        NpOutage* o = &next[i];
        wcsncpy_s(o->col, _countof(o->col), r->col, _TRUNCATE);
        o->down_since = now;
        for (int k = 0; k < EMUSBK_MAX_VAUX; k++) {
            if (s_rate[k].col[0] && _wcsicmp(s_rate[k].col, r->col) == 0) {
                o->down_since = s_rate[k].down_since;
                o->told       = s_rate[k].told;
                break;
            }
        }
        if (!o->told && now - o->down_since >= NP_OUTAGE_MS) {
            const EmusbkHubVauxListen* z = EmuStatusListenRow(&st->m.hub, r);
            const unsigned ip = z ? z->peer_ip : 0u;
            wchar_t msg[400];
            _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                         L"%s sends nothing to %u.%u.%u.%u: what is routed into it runs at "
                         L"%d Hz, and that computer opened the session at %d Hz. Nothing is "
                         L"resampled: set one of them to the other's rate.",
                         NpVauxNameOf(r->col), (ip >> 24) & 255u, (ip >> 16) & 255u,
                         (ip >> 8) & 255u, ip & 255u, off, r->rate);
            TrayNotify(st, L"Vaux", msg);
            o->told = 1;
        }
    }
    memcpy(s_rate, next, sizeof(s_rate));
}

void VauxOutageTick(PanelState* st) {
    static NpOutage s_out[EMUSBK_MAX_VAUX];
    static ULONGLONG s_last;
    const ULONGLONG now = GetTickCount64();
    // A gap in the ticks (the service was down, the panel busy): start over
    // rather than call a stale outage ten seconds old.
    const int gap = !st || !st->m.hub_valid || (s_last && now - s_last > 2000);
    if (gap) {
        memset(s_out, 0, sizeof(s_out));
    }
    NpRateOffTick(st, gap);
    s_last = now;
    if (!st || !st->m.hub_valid) return;

    NpOutage next[EMUSBK_MAX_VAUX];
    memset(next, 0, sizeof(next));
    int n = st->m.hub.n_net_info;
    if (n > EMUSBK_MAX_VAUX) n = EMUSBK_MAX_VAUX;
    for (int i = 0; i < n; i++) {
        const EmusbkHubVauxInfo* r = &st->m.hub.net_info[i];
        NpOutage* o = &next[i];
        wcsncpy_s(o->col, _countof(o->col), r->col, _TRUNCATE);
        if (r->state == EMUSBK_HUB_NET_STREAMING) continue;     // up: nothing kept
        // Down: carry its start and whether it was told.
        o->down_since = now;
        for (int k = 0; k < EMUSBK_MAX_VAUX; k++) {
            if (s_out[k].col[0] && s_out[k].down_since &&
                _wcsicmp(s_out[k].col, r->col) == 0) {
                o->down_since = s_out[k].down_since;
                o->told       = s_out[k].told;
                break;
            }
        }
        if (!o->told && now - o->down_since >= NP_OUTAGE_MS) {
            const wchar_t* name = NpVauxNameOf(r->col);
            EmuVauxCfg cfg;
            wchar_t msg[480], drv[128];
            const int got = VauxGet(name, &cfg);
            o->told = 1;
            // Waiting for a computer is no outage (the port's is told below).
            if (got && cfg.mode == EMUSBK_VAUX_MODE_LISTEN) continue;
            if (got && cfg.mode == EMUSBK_VAUX_MODE_NETWORK &&
                r->state == EMUSBK_HUB_NET_REFUSED && NpVauxFarIsHub(name)) {
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"The listening Vaux at %s:%lu refused %s: this computer is not "
                             L"on that computer's allowed list. Add it with Port and allowed "
                             L"computers in that Vaux's settings there; the service keeps trying.",
                             cfg.host,
                             (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT), name);
            } else if (got && cfg.mode == EMUSBK_VAUX_MODE_NETWORK &&
                       r->state == EMUSBK_HUB_NET_REFUSED) {
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"The Netplay at %s:%lu refused %s: this computer is not on "
                             L"its allowed list. Allow it from the Netplay's tray icon on "
                             L"that computer; the service keeps trying.",
                             cfg.host,
                             (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT), name);
            } else if (got && cfg.mode == EMUSBK_VAUX_MODE_LOCAL &&
                       (NpAsioDriverOf(cfg.endpoint, drv, _countof(drv)) ||
                        NpAsioDriverOf(cfg.input, drv, _countof(drv)))) {
                // A third-party ASIO driver (item 9): the session's rate is
                // the source's, never the driver's (owner, 2026-12-08).
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"%s cannot run the ASIO driver %s (%s). The driver must run at "
                             L"the rate of what plays into %s; its device may be off, set to "
                             L"an external clock, or in use by another program, or the driver "
                             L"is no longer installed. The service keeps trying.",
                             name, drv, EmuStatusNetStateFor(r, 1), name);
            } else if (got && cfg.mode == EMUSBK_VAUX_MODE_LOCAL) {
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"%s cannot open its device here (%s). Another program may "
                             L"hold it in exclusive mode, or it is unplugged; the service "
                             L"keeps trying.",
                             name, EmuStatusNetStateFor(r, 1));
            } else if (got && cfg.host[0]) {
                // A hub's listening Vaux is no Netplay: its firewall, its
                // allowed list or its service is what to look at there.
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"%s cannot reach %s at %s:%lu (%s). Nothing "
                             L"plays there or comes back; the service keeps trying.",
                             name,
                             NpVauxFarIsHub(name) ? L"the listening Vaux" : L"its Netplay",
                             cfg.host,
                             (unsigned long)(cfg.port ? cfg.port : EMUNET_DEFAULT_PORT),
                             EmuStatusNetState(r));
            } else {
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"%s cannot reach its Netplay (%s).", name,
                             EmuStatusNetState(r));
            }
            TrayNotify(st, L"Vaux", msg);
            o->told = 1;
        }
    }
    memcpy(s_out, next, sizeof(s_out));

    // THE LISTENING PORT (item 8), one for every listening Vaux: taken by
    // another program for NP_OUTAGE_MS, told once; again after it was had.
    static ULONGLONG s_busy_since;
    static int       s_busy_told;
    if (st->m.hub.listen_state != EMUSBK_HUB_LISTEN_PORT_BUSY) {
        s_busy_since = 0;
        s_busy_told  = 0;
    } else if (!s_busy_since) {
        s_busy_since = now;
    } else if (!s_busy_told && now - s_busy_since >= NP_OUTAGE_MS) {
        wchar_t msg[400];
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"The audio service cannot listen on port %d for its listening Vauxes: "
                     L"another program uses it. Choose another port with Port and allowed "
                     L"computers in a listening Vaux's settings; the service keeps trying.",
                     st->m.hub.listen_port);
        TrayNotify(st, L"Vaux", msg);
        s_busy_told = 1;
    }
}
