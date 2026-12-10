// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_net.h — Vauxes for the Swift panel (panel_net.c): the dialog's
// settings and its three far sides (a device of this Mac, a Netplay or a
// hub elsewhere, a listening port), Find endpoints, the hub's listening
// port and allowed list, Edit / Delete, the notices and the Status page's
// rows. Strings are UTF-8.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// The far side (EMUSBK_VAUX_MODE_*): 0 a Netplay or a hub elsewhere, 1 a
// device of this Mac, 2 listening for another computer's Vaux.
enum { PANEL_VAUX_NETWORK = 0, PANEL_VAUX_LOCAL = 1, PANEL_VAUX_LISTEN = 2 };

typedef struct {
    int  mode;               // PANEL_VAUX_*
    char host[256];          // an IPv4 address or a name
    int  port;               // 1..65535 (the dialog shows 47000 for "default")
    char output[256];        // the Player's output id; "" = its default
    char output_name[128];   // that output's name, for display only
    int  latency_ms;         // 0 = the Player's default
    char input[256];         // the Player's input id; "" = its default
    char input_name[128];
} PanelNetCfg;

// virtuals[i] is a Vaux (no slot: Edit and Delete are the Vaux's).
int  PanelVirtIsVaux(int i);
void PanelNetSuggest(char* out, int cap);
// 1 = *out holds the stored settings; 0 = none (defaults filled).
int  PanelNetGet(const char* name, PanelNetCfg* out);
// EMU_NAME_* (PanelNameRefusal words it). `except` = the one being edited.
int  PanelNetNameCheck(const char* name, const char* except);
// Create (edit_name "") or update; a rename first. 0 = done, -1 = the
// rename failed, -2 = the settings could not be written.
int  PanelNetSave(const char* edit_name, const char* name, const PanelNetCfg* cfg);
void PanelNetForget(const char* name);

// ---- Find endpoints ----------------------------------------------------
enum {
    PANEL_NETFIND_OK = 0,
    PANEL_NETFIND_INIT,      // the network would not start
    PANEL_NETFIND_RESOLVE,   // the name did not resolve
    PANEL_NETFIND_CONNECT,   // nothing listens there
    PANEL_NETFIND_NOREPLY,   // connected, but no answer in time
    PANEL_NETFIND_ERROR      // the Player answered with an error (`message`)
};
#define PANEL_NET_MAX_FOUND 64
typedef struct {
    char id[256];
    char name[140];
    int  is_default;
    int  is_input;
} PanelNetEndpoint;
typedef struct {
    int  result;             // PANEL_NETFIND_*
    char player[128];
    char os[128];
    char message[128];
    int  hub;                // a hub's listening Vauxes answered, not a Netplay
    int  n;
    PanelNetEndpoint eps[PANEL_NET_MAX_FOUND];
} PanelNetFound;
// Blocks up to a connect and two replies (~6 s): call it off the main thread.
int  PanelNetFind(const char* host, int port, PanelNetFound* out);

// THIS MAC's devices, every output and input, as a Find's answer: the ids
// hubd opens (the Netplay's own Core Audio backend lists them). Quick: it
// asks Core Audio, it opens nothing.
void PanelNetLocalList(PanelNetFound* out);
// Did a hub answer (its HELLO_ACK `os`), rather than a Netplay?
int  PanelNetIsHub(const char* os);
// What answered, then its OS, alike for both: "hub, macOS 27.2" /
// "Netplay, Windows 10.0.22631 (64-bit)".
void PanelNetWhoText(const char* os, char* out, int cap);

// Entry i: id and name filled; bit 0 = an input, bit 1 = the Player's
// default for its direction.
int  PanelNetFoundEp(const PanelNetFound* f, int i, char* id, int idcap, char* name, int ncap);
// The endpoints Find last listed, kept with the Vaux `name`: read as a
// Find's answer (1 = a list is stored), and stored from one (OK's).
int  PanelNetKnownGet(const char* name, PanelNetFound* out);
int  PanelNetKnownSet(const char* name, const PanelNetFound* f);
// PanelNetSave from plain strings.
int  PanelNetSaveFields(const char* edit_name, const char* name, int mode, const char* host, int port,
                        const char* output, const char* output_name, int latency_ms,
                        const char* input, const char* input_name);

// ---- the hub's listening (item 8): one port, one allowed list ------------
#define PANEL_NET_ALLOWED_MAX 32
typedef struct {
    int  port;                               // 0 = the default (PanelNetHubDefaultPort)
    int  n;
    char allowed[PANEL_NET_ALLOWED_MAX][24]; // "a.b.c.d" or "a.b.c.d/bits"
} PanelNetListen;
void PanelNetListenGet(PanelNetListen* out);
// 1 = stored (the hub reads it at once).
int  PanelNetListenSet(const PanelNetListen* in);
// One entry as typed: 0 = not one; 1 = an entry, `out` its stored spelling;
// 2 = the same, and it is 0.0.0.0/0 (any computer).
int  PanelNetAllowParse(const char* s, char* out, int cap);
// The hub's port when none is set: 47000, or 47001 beside a Netplay.
int  PanelNetHubDefaultPort(void);
// A listening Vaux's line in its dialog: the port, who is connected, who
// may connect. `name` the Vaux ("" = not saved yet); `stored_listen` 1 when
// it is saved as listening.
void PanelNetListenStatus(const char* name, int stored_listen, char* out, int cap);

// ---- Scan network: the Players on a network ------------------------------
// THE ADDRESS FIELD SAYS WHICH (owner, 2026-12-09, "Address or Net/Mask"):
// a network ("192.168.1.0/24", "192.168.1.0/255.255.255.0") turns Scan
// network on, an IP or a computer / domain name Find endpoints, nothing or
// none of them neither (net/emusbk_netscan.h's checker, EmuNetAddrKind -
// the same numbers).
enum { PANEL_ADDR_EMPTY = 0, PANEL_ADDR_NET = 1, PANEL_ADDR_HOST = 2, PANEL_ADDR_BAD = 3 };
int  PanelNetAddressKind(const char* text);
// A network typed as the address, for Scan network: `out` its network as
// "a.b.c.d/bits" (host bits cleared, a dotted mask as its length - what
// Windows' status line names). 1 = one a scan takes (/21 to /30), -2 = a
// network it does not take, 0 = not a network.
int  PanelNetScanNet(const char* text, char* out, int cap);
// A TCP connect to ports 47000-47002 - or `port` alone when it is another
// (net/emusbk_netscan.h) - on
// every host of `network` (/21 to /30) - NULL or "": of each subnet of this
// Mac (a /24 around it for a wider one) - and every connect that was
// accepted, in address order (Windows' PanelNetScanSweep): the caller asks
// each Find's question. This Mac answers on each of its interfaces'
// addresses: listed once per port, marked `here` - on an interface with a
// gateway first. Up to 1,000 connects at once, 600 ms a round: a /24 on
// three ports is one round. Call it off the main thread. How many accepted,
// -1 = the interfaces could not be read, -2 = `network` is not one a scan
// takes.
#define PANEL_NET_MAX_PLAYERS 64                 // Windows' PANEL_SCAN_MAX_HITS
#define PANEL_NET_MAX_SUBNETS 8
typedef struct {
    char ip[32];
    int  port;                               // the one it answered on
    int  here;                               // one of this Mac's own addresses
} PanelNetPlayer;
typedef struct {
    int  n;                                  // connects accepted
    int  scanned;                            // addresses asked
    int  no_route;                           // of them, refused "no route" at once: macOS's
                                             // Local Network privacy when it is most of them
    char subnets[256];                       // "192.168.1.0/24, ..." for the status line
    int  n_subnets;
    unsigned subnet_net[PANEL_NET_MAX_SUBNETS];
    PanelNetPlayer p[PANEL_NET_MAX_PLAYERS];
} PanelNetPlayers;
int  PanelNetSweep(const char* network, int port, PanelNetPlayers* out);
// Hit i's address, port and whether it is this Mac (for Swift). 1 = filled.
int  PanelNetPlayerAt(const PanelNetPlayers* ps, int i, char* ip, int ipcap, int* port, int* here);

// ---- the notice, once per outage ----------------------------------------
// 1 = `text` holds one to show now.
int  PanelNetOutageTake(char* text, int cap);

// ---- the Status page --------------------------------------------------
typedef struct {
    char name[80];
    char state[64];
    int  rate;
    unsigned packets, remote_lost, remote_underruns;
    int  remote_ppm;
    int  in_on;
    unsigned in_packets, in_lost, in_underruns;
    int  in_ppm;
} PanelNetStatus;
int  PanelNetStatusCount(void);
int  PanelNetStatusRow(int i, PanelNetStatus* out);

#ifdef __cplusplus
}
#endif
