// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_panel_netscan.h — SCAN NETWORK's connects on Windows (2026-12-08,
// the Mac's PanelNetSweep's twin): which addresses of this computer's
// subnets accept a TCP connect on the scan's ports. The rules - which ports,
// which hosts - are net/emusbk_netscan.h's; what answers is asked by the
// Vaux dialog (emusbk_panel_vaux.c), the way Find asks one address.
#pragma once

#include <stddef.h>
#include <wchar.h>
#include "../../net/emusbk_netscan.h"

#define PANEL_SCAN_MAX_HITS 64

typedef struct {
    EmuNetU32 ip;                // host order
    unsigned  port;
    int       here;              // one of this computer's own addresses
} PanelScanHit;

typedef struct {
    int          n;                          // connects that were accepted
    PanelScanHit hit[PANEL_SCAN_MAX_HITS];
    int          scanned;                    // addresses asked (each on every port)
    int          n_ports;
    unsigned     ports[EMUNET_SCAN_MAX_PORTS];
    int          n_subnets;
    EmuNetU32    subnet_net[EMUNET_SCAN_MAX_SUBNETS];
    wchar_t      subnets[256];               // "192.168.1.0/24, ..." for the status line
} PanelScanHits;

// Every host of the network `only_net`/`only_bits` (typed in the dialog,
// EmuNetScanParseNet) - or, `only_bits` 0, of each subnet this computer is
// on (EmuNetScanRange) - on every port of EmuNetScanPorts(`extra`). THIS COMPUTER answers on each of its
// adapters' addresses: it is listed once per port, on the address of an
// adapter with a gateway (the real network, not a virtual machine's) when
// it has one, marked `here`. Blocks EMUNET_SCAN_CONNECT_MS per 1000
// connects (three /24s on three ports: 2.1 s measured): call it off the
// dialog's thread, with Winsock started. How many accepted; -1 = the
// interfaces could not be read; -2 = the network is not one a scan takes
// (EmuNetScanNetRange).
int PanelNetScanSweep(EmuNetU32 only_net, int only_bits, unsigned extra, PanelScanHits* out);

// "a.b.c.d" for a host-order address.
void PanelNetIpText(EmuNetU32 ip, wchar_t* out, size_t cch);
