// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// Vaux.swift — the Vaux dialog (Windows: emusbk_panel_vaux.c,
// IDD_DLG_VAUX): Add (after Add endpoint picks the type) and Edit. Its FAR
// SIDE is one of three (docs/vaux-plan.md, items 7 and 8):
//   - an audio device of this Mac - hubd plays it itself;
//   - a Netplay, or another computer's listening Vaux - Find endpoints asks
//     it for its outputs and inputs; Scan network (the Mac's, 2026-12-01)
//     lists every one on this computer's networks;
//   - listening: another computer's Vaux connects here, on the hub's one
//     port, from the hub's one allowed list ("Port and allowed computers",
//     VauxListenDialog below).
// Apply, OK and Cancel as every settings dialog (Windows 1.0.3.130). The C
// half is panel_net.c; the rules and the words are the Windows dialog's.
import SwiftUI

/// Back on the main thread, also while a dialog runs modally. WinDialog.run
/// is NSApp.runModal, whose run loop mode does not drain the main dispatch
/// queue: a Find's or a scan's answer sent with DispatchQueue.main.async
/// waited until the dialog closed - "stuck", the list never shown. Performed
/// in the common modes (which hold the modal panel's), as the panel's timers
/// are, and the loop woken.
func onMainLoop(_ f: @escaping () -> Void) {
    RunLoop.main.perform(inModes: [.common, .modalPanel, .default]) { f() }
    CFRunLoopWakeUp(CFRunLoopGetMain())
}

struct NpItem: Hashable {
    let id: String          // "" = the default (or "None")
    let name: String        // what is stored as EndpointName / InputName
}

/// One endpoint a far side offers, and whether it is its system default.
struct NpOffer: Hashable {
    let item: NpItem
    let isDefault: Bool
}

/// What one far side answered: who it is and what it offers (Find's
/// exchange, or this Mac's own devices).
struct NpAnswer {
    var rc = Int(PANEL_NETFIND_INIT)
    var player = "", os = "", message = ""
    var hub = false                     // a hub's listening Vauxes, not a Netplay
    var outs: [NpOffer] = [], ins: [NpOffer] = []
    var raw: PanelNetFound? = nil       // as the C side gave it: what OK stores

    /// HELLO and LIST at host:port - blocks up to a connect and two replies.
    static func ask(_ host: String, _ port: Int) -> NpAnswer {
        withFound { f in from(f, rc: Int(PanelNetFind(host, Int32(port), f))) }
    }

    /// This Mac's devices, the ids hubd opens.
    static func local() -> NpAnswer {
        withFound { f in PanelNetLocalList(f); return from(f, rc: Int(PANEL_NETFIND_OK)) }
    }

    /// What Find last listed for the Vaux `name`, kept with it; nil = none.
    static func stored(_ name: String) -> NpAnswer? {
        guard !name.isEmpty else { return nil }
        return withFound { f in PanelNetKnownGet(name, f) != 0 ? from(f, rc: Int(PANEL_NETFIND_OK)) : nil }
    }

    private static func withFound<T>(_ body: (UnsafeMutablePointer<PanelNetFound>) -> T) -> T {
        let f = UnsafeMutablePointer<PanelNetFound>.allocate(capacity: 1)
        f.initialize(to: PanelNetFound())
        defer { f.deinitialize(count: 1); f.deallocate() }
        return body(f)
    }

    private static func from(_ f: UnsafeMutablePointer<PanelNetFound>, rc: Int) -> NpAnswer {
        var a = NpAnswer()
        a.rc = rc
        for i in 0..<Int(f.pointee.n) {
            var id = [CChar](repeating: 0, count: 256), nm = [CChar](repeating: 0, count: 160)
            let fl = Int(PanelNetFoundEp(f, Int32(i), &id, 256, &nm, 160))
            let o = NpOffer(item: NpItem(id: String(cString: id), name: String(cString: nm)), isDefault: fl & 2 != 0)
            if fl & 1 != 0 { a.ins.append(o) } else { a.outs.append(o) }
        }
        a.player = tupleString(f.pointee.player)
        a.os = tupleString(f.pointee.os)
        a.message = tupleString(f.pointee.message)
        a.hub = f.pointee.hub != 0
        if rc == Int(PANEL_NETFIND_OK) { a.raw = f.pointee }
        return a
    }

    /// "hub, macOS 27.2 (64-bit)" / "Netplay, Windows 10.0.22631 (64-bit)".
    var who: String { cString(200) { PanelNetWhoText(os, $0, $1) } }

    var offers: String {
        "\(outs.count) output\(outs.count == 1 ? "" : "s") and \(ins.count) input\(ins.count == 1 ? "" : "s")"
    }
}

/// One combo and its items: the outputs, or the inputs (Windows' NpList).
struct NpList {
    let isInput: Bool
    var local = false        // this computer's devices, not a Netplay's
    var hub = false          // a hub's listening Vauxes, from the last list
    var offered = 0          // ...and how many it offered this way
    var items: [NpItem] = []
    var sel = 0
    /// The choice the last list did not offer, dropped (its name), or "" -
    /// nothing says it (owner, 2026-12-09); Apply turns on.
    var dropped = ""

    /// The choice, by the item's id, not its place: a hub's list has no
    /// default line first. ("", "") = the default, or none.
    var choice: NpItem {
        sel >= 0 && sel < items.count && !items[sel].id.isEmpty ? items[sel] : NpItem(id: "", name: "")
    }

    /// Item 0, the default - or none, for a hub that offers some.
    mutating func reset() {
        // A hub has no default device: the list is its listening Vauxes
        // alone (owner, 2026-12-07 - a "default" line beside them only
        // repeats one).
        if hub && offered > 0 { items = []; sel = 0; return }
        items = [NpItem(id: "", name:
            hub   ? "None: no listening ports on the host"
          : local ? (isInput ? "This computer's default input" : "This computer's default output")
                  : (isInput ? "The Netplay's default input" : "The Netplay's default output"))]
        sel = 0
    }

    mutating func select(_ id: String?) {
        sel = 0
        guard let id = id, !id.isEmpty else { return }
        if let k = items.firstIndex(where: { $0.id.caseInsensitiveCompare(id) == .orderedSame }) { sel = k }
    }

    /// A far side's endpoints of this direction: ONLY what it offers now
    /// (owner, 2026-12-09 - no stale Vauxes or devices kept in the list).
    /// The current choice stays where it is, by id, when offered; when not,
    /// the first item is selected - the default, or a hub's first listening
    /// Vaux - and `dropped` notes that it went (the base keeps the saved
    /// one, so Apply is on). How many were offered.
    @discardableResult
    mutating func take(_ a: NpAnswer) -> Int {
        let keep = choice
        let found = isInput ? a.ins : a.outs
        hub = a.hub
        offered = found.count
        reset()
        var kept = false
        for o in found {
            items.append(NpItem(id: o.item.id, name: o.isDefault ? "\(o.item.name) (system default)" : o.item.name))
            if !keep.id.isEmpty && keep.id.caseInsensitiveCompare(o.item.id) == .orderedSame { kept = true }
        }
        dropped = !keep.id.isEmpty && !kept ? keep.name : ""
        select(kept ? keep.id : nil)
        return found.count
    }
}

final class VauxUI: ObservableObject {
    /// The Vaux's name as stored, "" while it is not yet made; a new one,
    /// once Apply made it, is edited from then on.
    @Published var editName: String
    @Published var name: String
    @Published var mode: Int
    @Published var host: String
    @Published var port: String
    @Published var latency: String
    @Published var outs: NpList
    @Published var ins: NpList
    @Published var status = ""
    @Published var finding = false
    @Published var scanning = false
    @Published var saved = false
    /// What the far side offered - as stored with the Vaux, then as Find
    /// last listed it - kept with the settings on OK and Apply.
    private var known: NpAnswer?
    @Published private var knownNew = false
    /// The settings as stored, and the form as last saved (or as it opened).
    private var stored: PanelNetCfg
    @Published private var base: Form

    /// A Player Scan network found: its address and port, who it is, what it
    /// offers, and whether it is this Mac.
    struct Player: Identifiable {
        let ip: String
        let port: Int
        let here: Bool
        let answer: NpAnswer
        var id: String { "\(ip):\(port)" }
        /// Its line in the Found list, as the Windows dialog words it:
        /// "NAME — 192.168.1.20:47000 (Netplay, macOS ...)".
        var title: String {
            let at = here ? ", this computer" : ""
            if answer.rc == Int(PANEL_NETFIND_OK) {
                // "netplay" in this list, as "hub" (owner, 2026-12-09).
                var who = answer.who
                if who.hasPrefix("Netplay") { who = "n" + who.dropFirst() }
                return "\(answer.player.isEmpty ? ip : answer.player) \u{2014} \(id) (\(who)\(at))"
            }
            return "\(id) (refused\(at): \(answer.message.isEmpty ? "no reason given" : answer.message))"
        }
    }
    @Published var players: [Player] = []
    @Published var picked: String = ""        // the Found list's choice (its id), "" = none

    /// The far sides, as the Windows dialog offers them.
    static let sides: [(Int, String)] = [
        (Int(PANEL_VAUX_LOCAL), "An audio device of this computer"),
        (Int(PANEL_VAUX_NETWORK), "A Netplay or a listening Vaux on another computer"),
        (Int(PANEL_VAUX_LISTEN), "Another computer's Vaux connects here (listening)"),
    ]

    var isNetwork: Bool { mode == Int(PANEL_VAUX_NETWORK) }
    var isLocal: Bool { mode == Int(PANEL_VAUX_LOCAL) }
    var isListen: Bool { mode == Int(PANEL_VAUX_LISTEN) }

    init(edit: String, suggest: String) {
        editName = edit
        var cfg = PanelNetCfg()
        _ = PanelNetGet(edit, &cfg)          // none: a device of this computer
        stored  = cfg
        name    = edit.isEmpty ? suggest : edit
        mode    = Int(cfg.mode)
        host    = tupleString(cfg.host)
        port    = String(cfg.port > 0 ? cfg.port : 47000)
        latency = cfg.latency_ms > 0 ? String(cfg.latency_ms) : ""
        outs = NpList(isInput: false)
        ins  = NpList(isInput: true)
        base = Form()
        applyMode()
        base = form()
        // A saved choice the lists dropped (NpList.take) is still what is
        // saved: the base keeps it, so Apply is on and OK stores the new one.
        if !edit.isEmpty && !outs.dropped.isEmpty { base.out = tupleString(cfg.output) }
        if !edit.isEmpty && !ins.dropped.isEmpty { base.inp = tupleString(cfg.input) }
    }

    // ---- the far side ---------------------------------------------------

    /// The dialog for its far side (Windows' NpApplyMode): the address row
    /// is a Netplay's; the lists are this computer's devices, or what the
    /// far side last offered. The choice it opened with comes back with its
    /// far side; another far side starts both lists on the default - an id
    /// of one means nothing on the other.
    func applyMode() {
        let s: PanelNetCfg? = !editName.isEmpty && mode == Int(stored.mode) ? stored : nil
        outs.local = isLocal
        ins.local  = isLocal
        outs.hub = false; ins.hub = false
        outs.offered = 0; ins.offered = 0
        outs.dropped = ""; ins.dropped = ""
        outs.reset()
        ins.reset()
        if isListen {
            outs.items = [NpItem(id: "", name: "Where the connecting computer plays it")]
            ins.items  = [NpItem(id: "", name: "What the connecting computer sends")]
            listenStatus()
            return
        }
        // The stored choice stays listed until a list says otherwise - and a
        // list offers only what the far side has (NpList.take).
        if let s = s {
            let oid = tupleString(s.output), oname = tupleString(s.output_name)
            let iid = tupleString(s.input), iname = tupleString(s.input_name)
            if !oid.isEmpty { outs.items.append(NpItem(id: oid, name: oname.isEmpty ? oid : oname)) }
            if !iid.isEmpty { ins.items.append(NpItem(id: iid, name: iname.isEmpty ? iid : iname)) }
            outs.select(oid)
            ins.select(iid)
        }
        if isLocal {
            let a = NpAnswer.local()
            outs.take(a)
            ins.take(a)
            status = "\(a.offers) on this computer."
        } else {
            status = "An address or a computer name: Find endpoints lists what it offers. " +
                     "A network, as 192.168.1.0/24: Scan network finds the listening hosts."
            showKnown()
        }
    }

    func setMode(_ m: Int) {
        guard m != mode else { return }
        mode = m
        applyMode()
    }

    /// What Find last listed, kept with the Vaux (owner, 2026-12-01).
    private func showKnown() {
        guard let a = NpAnswer.stored(editName) else { return }
        known = a
        let no = outs.take(a), ni = ins.take(a)
        status = "As \(a.player.isEmpty ? "the Netplay" : a.player) (\(a.who)) last listed them: " +
                 "\(no) output\(no == 1 ? "" : "s") and \(ni) input\(ni == 1 ? "" : "s"). Find endpoints asks again."
    }

    /// A LISTENING Vaux's line: the hub's port, who is connected, and who
    /// may connect.
    func listenStatus() {
        status = cString(700) { PanelNetListenStatus(editName, Int32(isListen && stored.mode == Int32(PANEL_VAUX_LISTEN) ? 1 : 0), $0, $1) }
    }

    var note: String {
        isListen ? "Another computer's Vaux connects here and names this one: its column plays there, and what it sends arrives on this row. Its latency is that Vaux's."
        : isLocal ? "The audio service plays what its column sends on this device, and sends what the device records to its row."
        : "The Netplay on that computer (emusbk_netplayd) plays what its column sends, and sends its input back to its row."
    }

    private var portNumber: Int {
        let p = Int(port.trimmingCharacters(in: .whitespaces)) ?? 0
        return p > 0 && p <= 65535 ? p : 47000
    }

    // ---- Find endpoints and Scan network ----------------------------------

    /// An answer into the dialog: its outputs and inputs, the status line.
    private func show(_ a: NpAnswer, at addr: String) {
        switch a.rc {
        case Int(PANEL_NETFIND_OK):
            known = a
            knownNew = true
            let no = outs.take(a), ni = ins.take(a)
            status = "\(no) output\(no == 1 ? "" : "s") and \(ni) input\(ni == 1 ? "" : "s") on " +
                     "\(a.player.isEmpty ? addr : a.player) (\(a.who))."
        case Int(PANEL_NETFIND_RESOLVE):
            status = "\"\(addr)\" is not an address this computer can find."
        case Int(PANEL_NETFIND_CONNECT):
            // NOTHING LISTENS THERE NOW - a Netplay stopped, or a hub whose
            // listening Vauxes were all deleted. Each list is that one line
            // and nothing else (owner, 2026-12-07); OK stores the empty list.
            for k in 0..<2 {
                var l = k == 0 ? outs : ins
                l.offered = 0
                l.dropped = ""
                l.reset()
                l.items = [NpItem(id: "", name: "None: no listening ports on the host")]
                l.sel = 0
                if k == 0 { outs = l } else { ins = l }
            }
            var raw = known?.raw ?? PanelNetFound()
            raw.n = 0
            raw.result = Int32(PANEL_NETFIND_OK)
            var empty = known ?? NpAnswer()
            empty.outs = []; empty.ins = []
            empty.rc = Int(PANEL_NETFIND_OK)
            empty.raw = raw
            known = empty
            knownNew = true
            status = "Nothing answers at \(addr): no Netplay or listening Vaux there, or a firewall blocks the port."
        case Int(PANEL_NETFIND_NOREPLY):
            status = "Nothing answered at \(addr). Is a Netplay, or a listening Vaux, running there, and is the port open in its firewall?"
        case Int(PANEL_NETFIND_ERROR):
            status = "The Netplay at \(addr) says: \(a.message.isEmpty ? "(no reason given)" : a.message)"
        default:
            status = "The network could not be started."
        }
    }

    /// What the address field holds ("Address or Net/Mask", owner
    /// 2026-12-09): PANEL_ADDR_EMPTY, _NET (Scan network) or _HOST (Find
    /// endpoints) - panel_net.c, net/emusbk_netscan.h's rule.
    var addressKind: Int { Int(PanelNetAddressKind(host)) }
    var canFind: Bool { isNetwork && !finding && !scanning && addressKind == Int(PANEL_ADDR_HOST) }
    var canScan: Bool { isNetwork && !finding && !scanning && addressKind == Int(PANEL_ADDR_NET) }

    func find() {
        let h = host.trimmingCharacters(in: .whitespaces), p = portNumber
        guard canFind else { return }
        finding = true
        status = "Asking the Netplay at \(h):\(p) …"
        DispatchQueue.global(qos: .userInitiated).async {
            let a = NpAnswer.ask(h, p)
            onMainLoop {
                self.finding = false
                // Switched to another far side while it asked: not wanted.
                guard self.isNetwork else { return }
                self.picked = self.players.first { $0.ip == h && $0.port == p }?.id ?? ""
                self.show(a, at: "\(h):\(p)")
            }
        }
    }

    /// An entry of the Found list: its address and port into the form, and
    /// what it offers as the scan got it - no second question. `prefix`
    /// goes before its answer on the status line.
    func pick(_ pl: Player, prefix: String = "") {
        picked = pl.id
        host = pl.ip
        port = String(pl.port)
        show(pl.answer, at: pl.id)
        if !prefix.isEmpty { status = prefix + " " + status }
    }

    /// The Found list's line when nothing is picked: there is always one, so
    /// the combo keeps its place and the dialog its size (2026-12-08).
    var foundPrompt: String {
        scanning ? "Scanning \u{2026}"
            : players.isEmpty ? "Enter a network as the address, then Scan network"
            : "\(players.count) found: pick one"
    }

    /// Every Netplay and listening hub on the network typed as the address,
    /// on ports 47000-47002 - or the form's alone when it is another (owner,
    /// 2026-12-09) - (panel_net.c PanelNetSweep), each
    /// asked what it offers; all listed in the Found combo, the first one
    /// picked (owner, 2026-12-09, as on Windows) - its address replaces the
    /// network, which turns Find endpoints on. Nothing is saved until OK or
    /// Apply.
    func scan() {
        guard canScan else { return }
        let p = portNumber, typed = host.trimmingCharacters(in: .whitespaces)
        // The network as Windows names it: host bits cleared, a mask as its
        // length ("192.168.1.0/24"). One a scan does not take is said, and
        // nothing starts (Windows' NpStartScan).
        var nb = [CChar](repeating: 0, count: 48)
        let ok = PanelNetScanNet(typed, &nb, 48)
        let net = String(cString: nb)
        if ok == -2 {
            status = "\(net) is not a network Scan network takes: from /21 (2046 addresses) to /30."
            return
        }
        guard ok == 1 else { return }
        // The last scan's list stays, greyed, until this one answers (Windows
        // replaces it when the scan ends).
        scanning = true
        status = "Scanning \(net) for Netplays and listening Vauxes " +
                 (p >= 47000 && p <= 47002 ? "(ports 47000-47002)" : "on port \(p)") + " \u{2026}"
        DispatchQueue.global(qos: .userInitiated).async {
            let ps = UnsafeMutablePointer<PanelNetPlayers>.allocate(capacity: 1)
            ps.initialize(to: PanelNetPlayers())
            let n = Int(PanelNetSweep(net, Int32(p), ps))
            var hits: [(ip: String, port: Int, here: Bool)] = []
            for i in 0..<max(0, n) {
                var ip = [CChar](repeating: 0, count: 32)
                var pp: Int32 = 0, here: Int32 = 0
                if PanelNetPlayerAt(ps, Int32(i), &ip, 32, &pp, &here) != 0 {
                    hits.append((String(cString: ip), Int(pp), here != 0))
                }
            }
            let subnets = tupleString(ps.pointee.subnets), asked = Int(ps.pointee.scanned)
            let noRoute = Int(ps.pointee.no_route)
            ps.deinitialize(count: 1)
            ps.deallocate()
            // What each offers: the same question Find asks (Windows'
            // NpScanProc). Listed: what answered as a Netplay or a hub - with
            // its list, or with its refusal (not on its allowed list, busy).
            // Not: something else listening on the port.
            var found: [Player] = []
            for h in hits where found.count < 32 {          // EMUNET_SCAN_MAX_FOUND
                let a = NpAnswer.ask(h.ip, h.port)
                if a.rc == Int(PANEL_NETFIND_OK) || a.rc == Int(PANEL_NETFIND_ERROR) {
                    found.append(Player(ip: h.ip, port: h.port, here: h.here, answer: a))
                }
            }
            onMainLoop {
                self.scanning = false
                // The new answers replace the last scan's.
                self.players = found
                self.picked = ""
                guard self.isNetwork else { return }
                let on = subnets.isEmpty ? "this computer's networks" : subnets
                if n == -2 {
                    self.status = "\(net) is not a network Scan network takes: from /21 (2046 addresses) to /30."
                } else if n < 0 {
                    self.status = "Scan network could not start: the network could not be read."
                } else if found.isEmpty && asked > 0 && noRoute * 2 > asked {
                    self.status = "macOS is not letting this app reach your network (\(noRoute) of \(asked) addresses refused at once). " +
                                  "Turn on E-MU USB in System Settings > Privacy & Security > Local Network, then scan again."
                } else if found.isEmpty {
                    self.status = "No Netplay or listening Vaux answered on \(on) (\(asked) address\(asked == 1 ? "" : "es")). " +
                                  "A firewall there may block the port: enter its address and use Find endpoints."
                } else {
                    // The first listening host fills the combo itself (owner,
                    // 2026-12-09) - and the address, which turns Find on.
                    self.pick(found[0], prefix: "\(found.count) found.")
                }
            }
        }
    }

    // ---- the form, Apply, OK ------------------------------------------------

    /// The form as stored: the display names follow the ids (NpCfgSame).
    struct Form: Equatable {
        var name = "", mode = 0, host = "", port = "", latency = "", out = "", inp = ""
    }

    private func form() -> Form {
        Form(name: name.trimmingCharacters(in: .whitespaces), mode: mode,
             host: host.trimmingCharacters(in: .whitespaces), port: port.trimmingCharacters(in: .whitespaces),
             latency: latency.trimmingCharacters(in: .whitespaces), out: outs.choice.id, inp: ins.choice.id)
    }

    /// What is wrong with the form, or nil (the name is PanelNetNameCheck's).
    private func formError() -> String? {
        let f = form()
        if isNetwork && f.host.isEmpty { return "Enter the address of the computer running the Netplay." }
        if isNetwork && addressKind == Int(PANEL_ADDR_NET) {
            return "A network is for Scan network: pick one of the listening hosts it finds, or enter a computer's address."
        }
        if isNetwork && addressKind == Int(PANEL_ADDR_BAD) {
            return "The address is not an IP address (as 192.168.1.20), a computer or domain name, or a network (as 192.168.1.0/24)."
        }
        // A hub with several listening Vauxes refuses "" (HubListenHandOver).
        if isNetwork && ((outs.hub && outs.offered > 1 && f.out.isEmpty) || (ins.hub && ins.offered > 1 && f.inp.isEmpty)) {
            return "That computer has several listening Vauxes: pick one as the output and the input."
        }
        let p = f.port.isEmpty ? 0 : (Int(f.port) ?? -1)
        if isNetwork && (p < 0 || p > 65535) { return "The port is a number from 1 to 65535 (blank: 47000)." }
        let l = f.latency.isEmpty ? 0 : (Int(f.latency) ?? -1)
        // Greyed while listening (the connecting Vaux's counts): kept, not judged.
        if !isListen && (l < 0 || l > 2000) { return "The latency is 1 to 2000 ms, or blank for the default." }
        return nil
    }

    /// Apply: always on for a Vaux not yet made; else while the form differs
    /// from what was saved, is not valid (a press says why), or a Find
    /// listed the far side's endpoints again.
    var applyEnabled: Bool { editName.isEmpty || knownNew || form() != base || formError() != nil }

    /// OK and Apply. -1: the form is not valid - said, and the dialog stays;
    /// 0: it could not be saved; 1: saved, or nothing to save.
    func commit() -> Int {
        let f = form()
        let rc = PanelNetNameCheck(f.name, editName)
        if rc != 0 { winAlert(String(cString: PanelNameRefusal(rc))); return -1 }
        if let e = formError() { winAlert(e); return -1 }
        if !editName.isEmpty && !knownNew && f == base { return 1 }
        var p = f.port.isEmpty ? 0 : (Int(f.port) ?? 0)
        if p < 0 || p > 65535 { p = 0 }
        var l = f.latency.isEmpty ? 0 : (Int(f.latency) ?? -1)
        if l < 0 || l > 2000 { l = Int(stored.latency_ms) }
        let o = outs.choice, i = ins.choice
        switch PanelNetSaveFields(editName, f.name, Int32(mode), f.host, Int32(p), o.id, o.name, Int32(l), i.id, i.name) {
        case 0:
            // The endpoints with it, where its settings now are: the new
            // name, or the old spelling after a change of case only.
            let target = !editName.isEmpty && editName.caseInsensitiveCompare(f.name) == .orderedSame ? editName : f.name
            if var raw = known?.raw { _ = PanelNetKnownSet(target, &raw) }
            editName = target
            _ = PanelNetGet(target, &stored)
            saved = true
            knownNew = false
            base = form()
            WinDialog.retitle("Edit Vaux")
            if isListen { listenStatus() }
            return 1
        case -1:
            winAlert("The Vaux could not be renamed.")
            return 0
        default:
            winAlert("The Vaux's settings could not be saved.")
            return 0
        }
    }
}

struct VauxDialog: View {
    @EnvironmentObject var state: PanelState
    @StateObject private var ui: VauxUI

    init(edit: String = "", suggest: String = "") {
        _ui = StateObject(wrappedValue: VauxUI(edit: edit, suggest: suggest))
    }

    init(ui: VauxUI) {
        _ui = StateObject(wrappedValue: ui)
    }

    private var modeBinding: Binding<Int> {
        Binding(get: { ui.mode }, set: { ui.setMode($0) })
    }

    /// The Found combo: a pick is that entry's address, port and answer.
    private var foundBinding: Binding<String> {
        Binding(get: { ui.picked }, set: { id in
            if let pl = ui.players.first(where: { $0.id == id }) { ui.pick(pl) }
        })
    }

    /// The controls' column: wide enough for Windows' address row - the
    /// address, the port and both buttons on one line (2026-12-09).
    static let fieldW: CGFloat = 484
    /// The address field: an address or a network with its bits.
    static let addrW: CGFloat = 150
    /// The labels' column, the same in every far side: "Listening hosts
    /// found:" is the widest, and a mode without it must not move the
    /// controls (Windows' never move).
    static let labelW: CGFloat = 140

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Grid(alignment: .leading, horizontalSpacing: 10, verticalSpacing: 8) {
                GridRow {
                    Text("Endpoint name:").frame(width: VauxDialog.labelW, alignment: .leading)
                    if ui.editName.isEmpty { SelectedField(text: $ui.name).frame(width: VauxDialog.fieldW) }
                    else { TextField("", text: $ui.name).frame(width: VauxDialog.fieldW) }
                }
                GridRow {
                    Text("Far side:")
                    WinCombo(items: VauxUI.sides.map { .init(value: $0.0, title: $0.1) },
                             selection: modeBinding, width: VauxDialog.fieldW)
                }
                if ui.isListen {
                    GridRow {
                        Color.clear.frame(width: 1, height: 1)
                        Button("Port and allowed computers…") {
                            // Saved by its own OK, for every listening Vaux at once.
                            // Run AFTER this action returns: a modal loop
                            // started inside a SwiftUI button's action leaves
                            // the new window's SwiftUI frozen - its fields
                            // never update it and no button answers (2026-12-07).
                            // onMainLoop, not DispatchQueue.main: this dialog
                            // is modal, and its mode does not drain the queue.
                            onMainLoop {
                                WinDialog.run("Listening Vauxes - port and allowed computers", VauxListenDialog())
                                ui.listenStatus()
                            }
                        }
                    }
                } else {
                    // ONE ROW, as Windows' (IDD_DLG_VAUX): the address, the
                    // port, Find endpoints, then Scan network - the column's
                    // width (fieldW) is this row's, the drop-downs under it
                    // as wide. No spinner: the status line says what runs,
                    // and the row never changes width.
                    GridRow {
                        Text("Address or Net/Mask:")
                        HStack(spacing: 6) {
                            // Room for "192.168.100.100/24"; longer text scrolls,
                            // as Windows' field (ES_AUTOHSCROLL). No placeholder,
                            // as there: the label says what goes in.
                            TextField("", text: $ui.host)
                                .frame(width: VauxDialog.addrW)
                                .disabled(!ui.isNetwork)
                            Text("Port:")
                            TextField("", text: $ui.port).frame(width: 60)
                                .disabled(!ui.isNetwork)
                            Button("Find endpoints") { ui.find() }.disabled(!ui.canFind)
                                .help("Ask the Netplay or the hub at the address for its outputs and inputs.")
                            Button("Scan network") { ui.scan() }.disabled(!ui.canScan)
                                .help("Ask every computer of the network typed as the address (as 192.168.1.0/24) whether a Netplay or a listening Vaux answers on ports 47000-47002 - or on the port beside it alone, when it is another - and what each offers.")
                        }
                        .frame(width: VauxDialog.fieldW)
                    }
                    // WHAT SCAN NETWORK FOUND, in a drop-down as on Windows
                    // (2026-12-08): the dialog keeps its size however many
                    // answer. Its first line is never a pick: it says where
                    // the scan stands.
                    GridRow {
                        Text("Listening hosts found:")
                        WinCombo(items: [WinCombo<String>.Item(value: "", title: ui.foundPrompt, enabled: false)] +
                                        ui.players.map { .init(value: $0.id, title: $0.title) },
                                 selection: foundBinding, width: VauxDialog.fieldW)
                            .help("Netplays and listening Vauxes Scan network found.")
                            .disabled(ui.finding || ui.scanning || !ui.isNetwork)
                    }
                }
                GridRow {
                    Text("Output:")
                    WinCombo(items: ui.outs.items.enumerated().map { .init(value: $0.offset, title: $0.element.name) },
                             selection: $ui.outs.sel, width: VauxDialog.fieldW)
                        .help("What its column plays.")
                        .disabled(ui.isListen)
                }
                GridRow {
                    Text("Input:")
                    WinCombo(items: ui.ins.items.enumerated().map { .init(value: $0.offset, title: $0.element.name) },
                             selection: $ui.ins.sel, width: VauxDialog.fieldW)
                        .help("What its row receives.")
                        .disabled(ui.isListen)
                }
                GridRow {
                    Text("Latency (ms):")
                    HStack(spacing: 6) {
                        TextField("", text: $ui.latency).frame(width: 60)
                        Text("Blank: the default (20 ms).").foregroundStyle(.secondary)
                    }
                    .disabled(ui.isListen)
                }
            }
            Text(ui.status).fixedSize(horizontal: false, vertical: true).frame(width: VauxDialog.labelW + 10 + VauxDialog.fieldW, alignment: .leading)
                .padding(.top, 4)
            Text(ui.note)
                .foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true).frame(width: VauxDialog.labelW + 10 + VauxDialog.fieldW, alignment: .leading)
            HStack {
                Spacer()
                DialogButton("Apply", enabled: ui.applyEnabled) {
                    if ui.commit() >= 0 { state.reload() }
                }
                .help(Tip.apply)
                DialogButton("OK", isDefault: true) {
                    if ui.commit() >= 0 { state.reload(); WinDialog.close() }
                }
                .help(Tip.ok)
                DialogButton("Cancel") {
                    // What an Apply saved stays.
                    if ui.saved { state.reload() }
                    WinDialog.close()
                }
                .help(Tip.cancel)
            }
            .padding(.top, 10)
        }
        .padding(20)
        .fixedSize()                    // as wide as its column and its labels
    }
}

// =====================================================================
// THE HUB'S LISTENING (item 8, owner 2026-12-06): one port and one allowed
// list for every listening Vaux, from "Port and allowed computers…" in a
// listening Vaux's settings. The list works as the Netplay's own; the rules
// are net/emusbk_netallow.h's, the storage the model's (VauxListenGet/Set).
// Windows: VauxListenDialog, IDD_DLG_VAUX_LISTEN.
// =====================================================================

final class VauxListenUI: ObservableObject {
    @Published var port: String
    @Published var list: [String]
    @Published var sel: Int? = nil
    @Published var addr = ""
    @Published var note = ""
    private var storedPort = 0
    private var storedList: [String] = []
    let hint: String

    static let standing = "Other computers reach this port only if the macOS firewall lets the audio service (emusbk-hubd) in."

    init() {
        var c = PanelNetListen()
        PanelNetListenGet(&c)
        let l = Self.entries(c)
        port = c.port > 0 ? String(c.port) : ""
        list = l
        storedPort = Int(c.port)
        storedList = l
        // The default as it stands here (owner, 2026-12-07): a Netplay's
        // 47000, unless a Netplay holds it on this computer.
        let def = Int(PanelNetHubDefaultPort())
        hint = def == 47000 ? "blank: \(def)" : "blank: \(def) (the Netplay here has 47000)"
        note = Self.standing
    }

    private static func entries(_ c: PanelNetListen) -> [String] {
        var c = c
        return withUnsafeBytes(of: &c.allowed) { raw in
            (0..<Int(c.n)).map { i in
                String(cString: raw.baseAddress!.advanced(by: i * 24).assumingMemoryBound(to: CChar.self))
            }
        }
    }

    private var portValue: Int? {
        let t = port.trimmingCharacters(in: .whitespaces)
        if t.isEmpty { return 0 }
        guard let v = Int(t), v >= 1, v <= 65535 else { return nil }
        return v
    }

    /// On while the form differs from what is stored, or an address is
    /// typed and not yet added (Apply adds it).
    var applyEnabled: Bool {
        portValue == nil || !addr.trimmingCharacters(in: .whitespaces).isEmpty ||
            portValue != storedPort || list != storedList
    }

    /// The address typed in, into the list. True = added (or already there).
    @discardableResult
    func add() -> Bool {
        var out = [CChar](repeating: 0, count: 32)
        let rc = PanelNetAllowParse(addr, &out, 32)
        if rc == 0 {
            note = "Not an address: type one like 192.168.1.20, or a network like 192.168.1.0/24."
            return false
        }
        let e = String(cString: out)
        if let k = list.firstIndex(of: e) {
            sel = k
        } else {
            if list.count >= Int(PANEL_NET_ALLOWED_MAX) { note = "The list is full: remove an entry first."; return false }
            list.append(e)
            sel = list.count - 1
        }
        addr = ""
        note = rc == 2 ? "Added: 0.0.0.0/0 lets ANY computer connect." : Self.standing
        return true
    }

    func remove() {
        guard let s = sel, s < list.count else { return }
        list.remove(at: s)
        sel = nil
        note = Self.standing
    }

    /// Apply and OK: an address typed and not yet added first, then the port
    /// judged, then stored. True = done (or nothing to do).
    func commit() -> Bool {
        if !addr.trimmingCharacters(in: .whitespaces).isEmpty && !add() { return false }
        guard let p = portValue else {
            note = "The port is a number from 1 to 65535, or blank for the default."
            return false
        }
        var c = PanelNetListen()
        c.port = Int32(p)
        c.n = Int32(list.count)
        withUnsafeMutableBytes(of: &c.allowed) { raw in
            for (i, e) in list.enumerated() {
                let dst = raw.baseAddress!.advanced(by: i * 24).assumingMemoryBound(to: CChar.self)
                _ = e.withCString { strncpy(dst, $0, 23) }
            }
        }
        guard PanelNetListenSet(&c) != 0 else {
            winAlert("The listening settings could not be saved.")
            return false
        }
        storedPort = p
        storedList = list
        return true
    }
}

struct VauxListenDialog: View {
    @StateObject private var ui = VauxListenUI()

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("The port this computer's audio service listens on, TCP and UDP, for all its listening Vauxes. The other computer's Vaux sets the same port.")
                .fixedSize(horizontal: false, vertical: true)
            HStack(spacing: 8) {
                TextField("", text: $ui.port).frame(width: 70)
                Text(ui.hint).foregroundStyle(.secondary)
            }
            Text("Only these computers may connect. This computer always may.").padding(.top, 6)
            HStack(alignment: .top, spacing: 8) {
                List(selection: $ui.sel) {
                    ForEach(Array(ui.list.enumerated()), id: \.offset) { k, e in Text(e).tag(k) }
                }
                .listStyle(.bordered)
                .frame(width: 260, height: 130)
                DialogButton("Remove", enabled: ui.sel != nil) { ui.remove() }
            }
            Text("An address (192.168.1.20) or a network (192.168.1.0/24):").padding(.top, 4)
            HStack(spacing: 8) {
                TextField("", text: $ui.addr).frame(width: 260)
                    .onSubmit { ui.add() }               // Enter adds it and stays
                DialogButton("Add", enabled: !ui.addr.trimmingCharacters(in: .whitespaces).isEmpty) { ui.add() }
            }
            Text(ui.note).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                .frame(width: 360, alignment: .leading).frame(minHeight: 34, alignment: .topLeading)
            HStack {
                Spacer()
                DialogButton("Apply", enabled: ui.applyEnabled) { if ui.commit() { ui.note = "Applied." } }
                    .help(Tip.apply)
                DialogButton("OK", isDefault: true) { if ui.commit() { WinDialog.close() } }
                    .help(Tip.ok)
                DialogButton("Cancel") { WinDialog.close() }   // what an Apply stored stays
                    .help(Tip.cancel)
            }
        }
        .padding(20)
        .frame(width: 400)
    }
}

// ---- --snapshot-vaux=<mode>:<png>: the dialog drawn off screen --------------
// The Vaux dialog for a new Vaux on far side <mode> (local, network,
// listen; "listen-port" for the port dialog), AppKit's controls drawn as
// they are - its layout and words checked with no click.
@MainActor func VauxDialogSnapshot(_ arg: String) -> Bool {
    _ = NSApplication.shared
    PanelInit()
    PanelReload()
    let parts = arg.split(separator: ":", maxSplits: 1).map(String.init)
    guard parts.count == 2 else { return false }
    let view: AnyView
    if parts[0] == "listen-port" {
        view = AnyView(VauxListenDialog())
    } else {
        // edit=<name>: a saved Vaux, as Edit opens it.
        let edit = parts[0].hasPrefix("edit=") ? String(parts[0].dropFirst(5)) : ""
        let ui = VauxUI(edit: edit, suggest: cString(160) { PanelNetSuggest($0, $1) })
        if edit.isEmpty {
            ui.setMode(parts[0] == "network" ? Int(PANEL_VAUX_NETWORK) : parts[0] == "listen" ? Int(PANEL_VAUX_LISTEN)
                                                                       : Int(PANEL_VAUX_LOCAL))
        }
        view = AnyView(VauxDialog(ui: ui).environmentObject(PanelState()))
    }
    let host = NSHostingView(rootView: view.monospacedDigit())
    let size = host.fittingSize
    let win = NSWindow(contentRect: NSRect(origin: .zero, size: size), styleMask: [.titled], backing: .buffered, defer: false)
    win.contentView = host
    win.setFrameOrigin(NSPoint(x: 40, y: 40))
    win.orderFrontRegardless()
    host.layoutSubtreeIfNeeded()
    RunLoop.main.run(until: Date().addingTimeInterval(0.6))
    // The window's layers, SwiftUI's text and AppKit's controls alike.
    let scale: CGFloat = 2
    guard let layer = win.contentView?.superview?.layer ?? host.layer,
          let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(size.width * scale), pixelsHigh: Int(size.height * scale),
                                     bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                                     colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0),
          let ctx = NSGraphicsContext(bitmapImageRep: rep) else { return false }
    ctx.cgContext.scaleBy(x: scale, y: scale)
    ctx.cgContext.setFillColor(NSColor.windowBackgroundColor.cgColor)
    ctx.cgContext.fill(CGRect(origin: .zero, size: size))
    layer.render(in: ctx.cgContext)
    win.orderOut(nil)
    guard let png = rep.representation(using: .png, properties: [:]) else { return false }
    print("dialog \(Int(size.width)) x \(Int(size.height))")
    return (try? png.write(to: URL(fileURLWithPath: parts[1]))) != nil
}
