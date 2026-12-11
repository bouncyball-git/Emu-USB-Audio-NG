// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// DevicesPage.swift - the Devices tab: the Windows panel's list (emusbk_panel_
// devtab.c) - its columns, its row tints, double-click to edit, right-click
// for more - and the device settings window it opens.

import SwiftUI
import AppKit
import CoreAudio

// =====================================================================
// The list
// =====================================================================

/// The selection, as the Windows list keeps it (a multi-select list view):
/// a click selects a row, Command-click adds or removes one (Windows:
/// Ctrl - on the Mac Ctrl-click is the right-click), Shift-click a range
/// from the last row clicked.
final class DevicesUI: ObservableObject {
    @Published var selected: Set<Int> = []
    @Published var aggSel: Int?                  // an AGGREGATE row selected (its index), alone
    @Published var listWidth: CGFloat = 920      // the list's width: "In use by" takes what the others leave
    var anchor: Int?

    func click(_ i: Int) {
        aggSel = nil
        let m = NSApp.currentEvent?.modifierFlags ?? NSEvent.modifierFlags   // the click's own
        if m.contains(.shift), let a = anchor {
            selected = Set(min(a, i)...max(a, i))
            return                                   // the anchor stays where the range started
        }
        if m.contains(.command) {
            if selected.contains(i) { selected.remove(i) } else { selected.insert(i) }
        } else {
            selected = [i]
        }
        anchor = i
    }
}

private let kCols = ["Device", "In use by", "Status", "Channels", "Rate", "Buffer", "URB", "Out latency", "In latency"]

// FIXED COLUMNS (owner, 2026-11-30), each a little wider than the Windows
// list's, and "In use by" the one that takes whatever width is left, so the
// last column ends at the list's right edge whatever the window's width. Its
// text is the longest ("Agg1 3/4 - no S/PDIF signal, muted"): a cell cut short
// shows the whole of it on hover.
private let kColW: [CGFloat] = [118, 0, 96, 64, 78, 54, 52, 80, 80]    // [1] "In use by": the rest
private let kCellPad: CGFloat = 6                                     // each cell's leading padding

// STATUS fits its longest text when that is more than its fixed width: an
// aggregate's "Idle - 1 of 4 absent" was cut at "ab..." (owner, 2026-11-30).
private func columnWidths(_ listWidth: CGFloat, statuses: [String]) -> [CGFloat] {
    var w = kColW
    let font = NSFont.monospacedDigitSystemFont(ofSize: NSFont.preferredFont(forTextStyle: .callout).pointSize, weight: .regular)
    for t in statuses {
        w[2] = max(w[2], ceil((t as NSString).size(withAttributes: [.font: font]).width) + 10)
    }
    let fixed = w.reduce(0, +) + kCellPad * CGFloat(w.count)
    w[1] = max(150, floor(listWidth - fixed - 2))
    return w
}

private func tintColor(_ t: Int32) -> Color {
    switch Int(t) {
    case Int(PANEL_TINT_RED):    return Color(rgb: 0xE04040, 0.18)     // FAE3E3 on white
    case Int(PANEL_TINT_GREEN):  return Color(rgb: 0x2EA043, 0.18)     // DCF0E2
    case Int(PANEL_TINT_YELLOW): return Color(rgb: 0xE0B020, 0.20)     // FCF4D9
    default:                              return .clear
    }
}

struct DevicesView: View {
    @EnvironmentObject var state: PanelState
    @StateObject private var ui = DevicesUI()

    private var devs: [(Int, PanelDev)] {
        _ = state.generation
        return (0..<Int(PanelDevCount())).compactMap { i in
            var d = PanelDev()
            return PanelDevGet(Int32(i), &d) != 0 ? (i, d) : nil
        }
    }

    private func cells(_ d: PanelDev) -> [String] {
        let present = d.present != 0
        let lat = present ? CoreAudioLatency.totals(uid: tupleString(d.uid)) : nil
        return [tupleString(d.label), tupleString(d.in_use), tupleString(d.status), tupleString(d.channels_text),
                "\(d.rate) Hz", "\(d.buffer)", "\(d.urbs) ms",
                lat.map { String(format: "%.1f ms", $0.out) } ?? "-",
                lat.map { String(format: "%.1f ms", $0.in) } ?? "-"]
    }

    /// One list row: an aggregate or a device (indented when a member), its cells.
    private struct Line { let item: Item; let cells: [String]; let agg: PanelAgg?; let dev: PanelDev? }

    private func lines(_ list: [(Int, PanelDev)]) -> [Line] {
        layout(list).compactMap { item in
            switch item {
            case .agg(let a):
                var g = PanelAgg()
                _ = PanelAggGet(Int32(a), &g)
                let ch = Int(g.n_members) * 2
                // AN AGGREGATE ROW READS LIKE A DEVICE ROW (Windows): the rate it
                // runs at or its saved one, its saved buffer, the URB depth the
                // hub opens every member with, its device's latencies.
                let lat = CoreAudioLatency.totals(uid: tupleString(g.uid))
                return Line(item: item, cells: [tupleString(g.name), tupleString(g.in_use), tupleString(g.status), "\(ch)/\(ch)",
                                               "\(g.show_rate) Hz", "\(g.buffer)", "\(g.urbs) ms",
                                               lat.map { String(format: "%.1f ms", $0.out) } ?? "-",
                                               lat.map { String(format: "%.1f ms", $0.in) } ?? "-"], agg: g, dev: nil)
            case .dev(let i, let member):
                guard let d = list.first(where: { $0.0 == i })?.1 else { return nil }
                var c = cells(d)
                if member {
                    c[0] = "      " + c[0]                    // indented under its aggregate
                    // AN AGGREGATED MEMBER HAS NO RATE OF ITS OWN (Windows): its
                    // row says its role, status and channels - every member runs
                    // stereo; the aggregate's row carries the rest.
                    c[3] = "2/2"
                    for k in 4...8 { c[k] = "-" }
                }
                return Line(item: item, cells: c, agg: nil, dev: d)
            }
        }
    }

    var body: some View {
        let list = devs
        let rows = lines(list)
        let widths = columnWidths(ui.listWidth, statuses: rows.map { $0.cells[2] })
        VStack(alignment: .leading, spacing: 10) {
            WinGroup(title: "Detected devices (double-click to edit, right-click for more)") {
                VStack(spacing: 0) {
                    HStack(spacing: 0) {
                        ForEach(kCols.indices, id: \.self) { c in
                            Text(kCols[c]).lineLimit(1).frame(width: widths[c], alignment: .leading).padding(.leading, 6)
                        }
                        Spacer(minLength: 0)
                    }
                    .font(.callout)
                    .padding(.vertical, 4)
                    .background(Color.secondary.opacity(0.08))
                    .background(GeometryReader { g in
                        Color.clear
                            .onAppear { ui.listWidth = g.size.width }
                            .onChange(of: g.size.width) { ui.listWidth = $0 }
                    })
                    Divider()
                    ScrollView {
                        VStack(spacing: 0) {
                            if list.isEmpty {
                                Text("(no emusbk devices detected)").foregroundStyle(.secondary)
                                    .frame(maxWidth: .infinity, alignment: .leading).padding(6)
                            }
                            // Each aggregate, ITS MEMBERS INDENTED UNDER IT in channel
                            // order, then every device in none (Windows DevListPopulate).
                            ForEach(rows.indices, id: \.self) { k in
                                let line = rows[k]
                                switch line.item {
                                case .agg(let a):
                                    aggRow(a, line.agg!, line.cells, widths)
                                case .dev(let i, _):
                                    row(i, line.dev!, line.cells, widths)
                                }
                                Divider().opacity(0.5)
                            }
                        }
                    }
                }
            }
            HStack {
                memberButtons
                Spacer()
                Toggle("Show original names", isOn: Binding(
                    get: { _ = state.generation; return PanelShowOriginalNames() != 0 },
                    set: { PanelSetShowOriginalNames($0 ? 1 : 0); state.reload() }))
                    .help(Tip.showOriginal)
            }
        }
        .onAppear {
            if let d = state.openDevice {
                ui.selected = [d]
                state.openDevice = nil
                DispatchQueue.main.async { WinDialog.deviceSettings(d, state: state) }
            }
        }
    }

    private enum Item: Hashable { case agg(Int), dev(Int, Bool) }

    private func aggName(_ a: Int) -> String {
        var g = PanelAgg()
        return PanelAggGet(Int32(a), &g) != 0 ? tupleString(g.name) : "?"
    }

    private func layout(_ list: [(Int, PanelDev)]) -> [Item] {
        var out: [Item] = []
        var placed = Set<Int>()
        for a in 0..<Int(PanelAggCount()) {
            out.append(.agg(a))
            var buf = [Int32](repeating: 0, count: 16)
            let n = Int(PanelAggMembers(Int32(a), &buf, 16))
            for d in buf.prefix(n) where !placed.contains(Int(d)) { out.append(.dev(Int(d), true)); placed.insert(Int(d)) }
        }
        for (i, _) in list where !placed.contains(i) { out.append(.dev(i, false)) }
        return out
    }

    // An aggregate's row: dashes where it has nothing of its own - the URB
    // depth and the latencies are each member's (Windows).
    private func aggRow(_ a: Int, _ g: PanelAgg, _ c: [String], _ widths: [CGFloat]) -> some View {
        HStack(spacing: 0) {
            ForEach(kCols.indices, id: \.self) { k in
                Text(c[k]).lineLimit(1).frame(width: widths[k], alignment: .leading).padding(.leading, 6)
                    .help((k == 1 || k == 2) && c[k] != "-" ? c[k] : "")   // In use and Status whole on hover
                    .fontWeight(k == 0 ? .semibold : .regular)
            }
            Spacer(minLength: 0)
        }
        .font(.callout)
        .padding(.vertical, 3)
        .background(ui.aggSel == a ? Color.accentColor.opacity(0.35) : tintColor(g.tint))
        .contentShape(Rectangle())
        .onTapGesture {
            ui.selected = []
            ui.aggSel = a
            // A double-click opens ITS page, as a device row's does.
            if (NSApp.currentEvent?.clickCount ?? 1) >= 2 {
                DispatchQueue.main.async { WinDialog.aggregateSettings(a, state: state) }
            }
        }
        .contextMenu { aggMenu(a, g) }
    }

    // The aggregate row's menu: Rename, which clock, Delete. Its settings
    // page is the aggregate's own Core Audio device - part 2.
    @ViewBuilder private func aggMenu(_ a: Int, _ g: PanelAgg) -> some View {
        Button("Edit settings") { open { WinDialog.aggregateSettings(a, state: state) } }
        Button("Rename...") { open { WinDialog.renameAggregate(a, state: state) } }
        Divider()
        Menu("Clock source") {
            Toggle("Software clock", isOn: Binding(get: { g.software != 0 || g.all_0404 == 0 },
                                                   set: { _ in PanelAggSetClock(Int32(a), 0); state.reload() }))
            Toggle(g.all_0404 == 0 ? "Hardware sync  -  needs every member to be a 0404"
                                   : (g.software != 0 ? "Hardware sync" : tupleString(g.clock)),
                   isOn: Binding(get: { g.software == 0 && g.all_0404 != 0 },
                                 set: { _ in PanelAggSetClock(Int32(a), 1); state.reload() }))
                .disabled(g.all_0404 == 0)
        }
        Button("Renumber boxes top to bottom...") {
            renumber(a, cString(400) { PanelAggRenumberPreview(Int32(a), $0, $1) })
        }
        .disabled(PanelAggRenumberPreview(Int32(a), nil, 0) <= 0)
        Button("Delete aggregate") { WinDialog.deleteAggregate(a, state: state) { ui.selected = []; ui.aggSel = nil } }
    }

    // MASTER, ▲, ▼ - for ONE selected member: each enabled only where it
    // does something; no Master on the software clock (no member makes it).
    /// The aggregate the selection is about: its own row, or one member's.
    private var selectedAggregate: Int? {
        if let a = ui.aggSel { return a }
        if ui.selected.count == 1, let i = ui.selected.first {
            let a = Int(PanelDevAggregate(Int32(i)))
            return a >= 0 ? a : nil
        }
        return nil
    }

    /// RENUMBER (owner, 2026-11-30): arrange the members with ▲/▼, then
    /// number the boxes 1, 2, 3... top to bottom. One model only.
    @ViewBuilder private func renumberButton(_ a: Int) -> some View {
        let plan = cString(400) { PanelAggRenumberPreview(Int32(a), $0, $1) }
        let rc = Int(PanelAggRenumberPreview(Int32(a), nil, 0))
        DialogButton("Renumber", enabled: rc > 0) { renumber(a, plan) }
            .help(rc == -2 ? Tip.renumberMixed : rc == 0 ? Tip.renumber + "\n\nThey are numbered in this order already."
                  : rc < 0 ? Tip.renumber + "\n\nA member has not been numbered by the hub service yet." : Tip.renumber)
    }

    private func renumber(_ a: Int, _ plan: String) {
        guard winConfirm("Renumber the boxes top to bottom?",
                         plan + "\nCore Audio, CoreMIDI and the mixer call them by the new numbers at once. "
                         + "A program that chose a box by its old name - a DAW's MIDI port, say - finds "
                         + "another box under it.") else { return }
        if PanelAggRenumber(Int32(a)) < 0 { winAlert("The boxes could not be renumbered.") }
        state.reload()
    }

    @ViewBuilder private var memberButtons: some View {
        if let a = selectedAggregate, ui.selected.isEmpty { renumberButton(a) }
        if ui.selected.count == 1, let i = ui.selected.first {
            let info: (pair: Int32, n: Int32, master: Int32, hw: Int32)? = {
                var p: Int32 = -1, n: Int32 = 0, m: Int32 = 0, h: Int32 = 0
                return PanelAggMemberInfo(Int32(i), &p, &n, &m, &h) != 0 ? (p, n, m, h) : nil
            }()
            if let f = info {
                HStack(spacing: 6) {
                    if f.hw != 0 {
                        DialogButton("Master", enabled: f.master == 0) { PanelAggMakeMaster(Int32(i)); state.reload() }
                            .help(Tip.makeMaster)
                    }
                    DialogButton("▲", enabled: f.pair > 0) { PanelAggMoveMember(Int32(i), -1); state.reload() }
                        .help(Tip.moveUp)
                    DialogButton("▼", enabled: f.pair < f.n - 1) { PanelAggMoveMember(Int32(i), 1); state.reload() }
                        .help(Tip.moveDown)
                    if let a = selectedAggregate { renumberButton(a) }
                }
            }
        }
    }

    private func row(_ i: Int, _ d: PanelDev, _ c: [String], _ widths: [CGFloat]) -> some View {
        HStack(spacing: 0) {
            ForEach(kCols.indices, id: \.self) { k in
                Text(c[k]).lineLimit(1).frame(width: widths[k], alignment: .leading).padding(.leading, 6)
                    .help((k == 1 || k == 2) && c[k] != "-" ? c[k] : "")   // In use and Status whole on hover
            }
            Spacer(minLength: 0)
        }
        .font(.callout)
        .padding(.vertical, 3)
        .background(ui.selected.contains(i) ? Color.accentColor.opacity(0.35) : tintColor(d.tint))
        .contentShape(Rectangle())
        // ONE tap handler, the click count read off the event: a first click
        // selects at once and the second of a double-click opens. A separate
        // double-tap gesture made SwiftUI hold EVERY click for the whole
        // double-click interval (0.5 s by default) to see if a second came.
        .onTapGesture {
            if (NSApp.currentEvent?.clickCount ?? 1) >= 2 {
                ui.selected = [i]
                ui.anchor = i
                if d.present != 0 { DispatchQueue.main.async { WinDialog.deviceSettings(i, state: state) } }
            } else {
                ui.click(i)
            }
        }
        .contextMenu { menu(i, d) }
    }

    /// What a right-click acts on: the selection when the row is in it,
    /// else that row alone (Windows selects a row right-clicked outside it).
    private func targets(_ i: Int) -> [Int] {
        ui.selected.contains(i) ? ui.selected.sorted() : [i]
    }

    /// Run `act` on each of these devices, found again by key just before it
    /// runs: a forget or a reset can renumber the list (Windows, audit P3).
    private func eachByKey(_ rows: [Int], _ act: (Int, PanelDev) -> Void) {
        let keys = rows.compactMap { r -> String? in
            var d = PanelDev()
            return PanelDevGet(Int32(r), &d) != 0 ? tupleString(d.key) : nil
        }
        for k in keys {
            for r in 0..<Int(PanelDevCount()) {
                var d = PanelDev()
                if PanelDevGet(Int32(r), &d) != 0 && tupleString(d.key) == k { act(r, d); break }
            }
        }
    }

    // The Windows panel's right-click menu (DevListContextMenu), in its order
    // and words, with its rules for a selection: the dialogs take ONE device,
    // Forget every disconnected one selected, Dump and Reset every connected
    // one. What the Mac has not got is there, greyed.
    @ViewBuilder private func menu(_ i: Int, _ d: PanelDev) -> some View {
        let rows = targets(i)
        let devs = rows.compactMap { r -> PanelDev? in var x = PanelDev(); return PanelDevGet(Int32(r), &x) != 0 ? x : nil }
        let one = rows.count == 1
        let present = one && d.present != 0
        let anyPresent = devs.contains { $0.present != 0 }
        let anyAbsent = devs.contains { $0.present == 0 }
        var sel = rows.map { Int32($0) }
        // A MEMBER has neither a settings page nor a calibration of its own.
        let member = PanelDevAggregate(Int32(i)) >= 0
        Button("Edit settings") { open { WinDialog.deviceSettings(i, state: state) } }.disabled(!present || member)
        Button("Calibrate latency...") { open { WinDialog.calibrate(i, state: state) } }.disabled(!present || member)
        Button("Identify (say its name)") { identify(i, d) }.disabled(!present)
        Button("Output delay...") { open { WinDialog.outputDelay(i, state: state) } }.disabled(!one)
        // One box of a model E-MU's firmware is for (never the 0204), connected
        // (the Windows menu's rule: DevFwBlocked's model and presence).
        // Greyed with the reason (Windows DevFwBlocked's words).
        let fw = one ? Int(PanelFwBlocked(Int32(i))) : 1
        Button(fw == 2 ? "Update firmware (not supported)" : fw == 3 ? "Update firmware (aggregate member)" : "Update firmware...") {
            open { WinDialog.firmware(i, state: state) }
        }
            .disabled(!present || fw == 2 || fw == 3)
        Button("Rename...") { open { WinDialog.renameDevice(i, state: state) } }.disabled(!present)
        Divider()
        Button(anyAbsent && devs.filter({ $0.present == 0 }).count > 1 ? "Forget devices" : "Forget device") {
            let gone = devs.filter { $0.present == 0 }
            let what = gone.count == 1 ? "\"\(tupleString(gone[0].label))\"" : "these \(gone.count) devices"
            if winConfirm("Forget \(what)?",
                          "Their routing names and saved settings are removed. If one is ever reconnected it "
                        + "will be treated as new hardware.") {
                eachByKey(rows) { r, x in if x.present == 0 { _ = PanelDevForget(Int32(r)) } }
                ui.selected = []
                state.reload()
            }
        }
        .disabled(!anyAbsent)
        Button("Dump descriptor") { eachByKey(rows) { r, x in if x.present != 0 { dump(r, probe: false) } } }.disabled(!anyPresent)
        Button("Dump descriptor + probe...") { eachByKey(rows) { r, x in if x.present != 0 { dump(r, probe: true) } } }
            .disabled(!anyPresent)
        Button("Reset device") {
            let on = devs.filter { $0.present != 0 }
            let what = on.count == 1 ? tupleString(on[0].label) : "these \(on.count) devices"
            if winConfirm("Reset \(what)?", "Their streams stop and start again with their stored settings.") {
                var busy = false
                eachByKey(rows) { r, x in if x.present != 0 && PanelDevRestart(Int32(r)) == -2 { busy = true } }
                if busy { winAlert("A box is busy: one of its directions is with the hub. It restarts when that ends.") }
                state.reload()
            }
        }
        .disabled(!anyPresent)
        Divider()
        // emusbk aggregates (Windows DevListContextMenu): offered exactly
        // where they would work. Two or more present boxes in none make one;
        // Add to lists only the aggregates the selection fits in; Delete is
        // the aggregate row's; Remove takes the selected members out.
        Button("Aggregate devices...") {
            let r = rows
            open { WinDialog.createAggregate(r, state: state) { ui.selected = []; ui.aggSel = nil } }
        }
            .disabled(PanelAggCanCreate(&sel, Int32(sel.count)) == 0)
        let fits = (0..<Int(PanelAggCount())).filter { PanelAggCanJoin(Int32($0), &sel, Int32(sel.count)) != 0 }
        Menu("Add to aggregate") {
            ForEach(fits, id: \.self) { a in
                Button(aggName(a)) {
                    var s2 = rows.map { Int32($0) }
                    PanelAggAddTo(Int32(a), &s2, Int32(s2.count)); ui.selected = []; state.reload()
                }
            }
        }
        .disabled(fits.isEmpty)
        Button("Delete aggregate") {}.disabled(true)
        Button("Remove from aggregate") {
            var s2 = rows.map { Int32($0) }
            PanelAggLeave(&s2, Int32(s2.count)); ui.selected = []; ui.aggSel = nil; state.reload()
        }
        .disabled(PanelAggAllMembers(&sel, Int32(sel.count)) == 0)
    }

    // The daemon reads the box (it holds it); the report opens in the text
    // editor, as Windows opens it in Notepad.
    private func dump(_ i: Int, probe: Bool) {
        let s = cString(1024) { PanelDevDumpDescriptor(Int32(i), probe ? 1 : 0, $0, $1) }
        if s.hasPrefix("/") { NSWorkspace.shared.open(URL(fileURLWithPath: s)) }
        else { winAlert("Could not dump the descriptor: \(s).") }
    }

    private func open(_ f: @escaping () -> Void) {
        ui.selected = []
        DispatchQueue.main.async(execute: f)
    }

    // Identify: the box says its name, through itself (the Windows hub speaks
    // it with Windows' voice; the Mac's own `say`, played on that device).
    /// Identify: by ear (its name out of its outputs 1/2) and by eye (its
    /// MIDI Out LED flashing) - Identify.swift.
    private func identify(_ i: Int, _ d: PanelDev) {
        let label = tupleString(d.label)
        let words = label.replacingOccurrences(of: "(", with: " ").replacingOccurrences(of: ")", with: " ")
        let hash = UInt32(tupleString(d.key).dropFirst(3), radix: 16) ?? 0
        // Its own device, or - a member, which has none - its pair of the aggregate's.
        var pair: Int32 = -1, n: Int32 = 0, m: Int32 = 0, hw: Int32 = 0
        let member = PanelAggMemberInfo(Int32(i), &pair, &n, &m, &hw) != 0
        var g = PanelAgg()
        let aggDev: AudioObjectID? = member && PanelAggGet(PanelDevAggregate(Int32(i)), &g) != 0
            ? CoreAudioLatency.device(uid: tupleString(g.uid)) : nil
        let own = CoreAudioLatency.device(uid: tupleString(d.uid))
        guard own != nil || aggDev != nil else {
            winAlert("The device could not say its name."); return
        }
        // One at a time, as Windows (EMUSBK_IDENTIFY_ALREADY): a second ran on
        // top of the first - two voices on one device, two LED loops - and
        // set up Identify's MIDI client from two threads at once.
        // Main thread only: set here, cleared on the main queue below.
        if Identify.running {
            winAlert("A device is already saying its name. Try again in a moment."); return
        }
        Identify.running = true
        DispatchQueue.global().async {
            defer { DispatchQueue.main.async { Identify.running = false } }
            var ok = false
            // The MIDI Out LED blinks exactly while the box speaks.
            let blink = Identify.blink(hash: hash)
            defer { blink?.stop() }
            if let dev = own {
                let p = Process()
                p.executableURL = URL(fileURLWithPath: "/usr/bin/say")
                p.arguments = ["-a", "\(dev)", words]
                ok = (try? p.run()) != nil
                if ok { p.waitUntilExit(); ok = p.terminationStatus == 0 }
            } else if let dev = aggDev {
                ok = Identify.say(words, device: dev, pair: Int(pair))
            }
            if !ok { DispatchQueue.main.async { winAlert("Identify \(label): the device could not say its name.") } }
        }
    }
}

struct EditTarget: Identifiable { let id: Int }

func winAlert(_ text: String) {
    let a = NSAlert()
    a.messageText = text
    a.runModal()
}

func winConfirm(_ text: String, _ info: String = "") -> Bool {
    let a = NSAlert()
    a.messageText = text
    a.informativeText = info
    a.addButton(withTitle: "Yes")
    a.addButton(withTitle: "No")
    return a.runModal() == .alertFirstButtonReturn
}

final class TextBox: ObservableObject {
    @Published var text: String
    init(_ t: String) { text = t }
}

/// What a Core Audio client is told about the box: latency plus safety
/// offset per direction, from the device itself (the plug-in's figures).
enum CoreAudioLatency {
    static func device(uid: String) -> AudioObjectID? {
        var addr = AudioObjectPropertyAddress(mSelector: kAudioHardwarePropertyTranslateUIDToDevice,
                                              mScope: kAudioObjectPropertyScopeGlobal,
                                              mElement: kAudioObjectPropertyElementMain)
        var cfuid: CFString = uid as CFString
        var dev = AudioObjectID(0)
        var size = UInt32(MemoryLayout<AudioObjectID>.size)
        let st = withUnsafeMutablePointer(to: &cfuid) { q in
            AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr,
                                       UInt32(MemoryLayout<CFString>.size), q, &size, &dev)
        }
        return st == noErr && dev != 0 ? dev : nil
    }

    static func u32(_ dev: AudioObjectID, _ sel: AudioObjectPropertySelector, _ scope: AudioObjectPropertyScope) -> UInt32 {
        var addr = AudioObjectPropertyAddress(mSelector: sel, mScope: scope, mElement: kAudioObjectPropertyElementMain)
        var v: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        return AudioObjectGetPropertyData(dev, &addr, 0, nil, &size, &v) == noErr ? v : 0
    }

    static func rate(_ dev: AudioObjectID) -> Double {
        var addr = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyNominalSampleRate,
                                              mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
        var r: Float64 = 0
        var size = UInt32(MemoryLayout<Float64>.size)
        return AudioObjectGetPropertyData(dev, &addr, 0, nil, &size, &r) == noErr ? r : 0
    }

    /// The Devices list's latency columns: device latency + safety offset +
    /// the device's current IO buffer, per direction, in ms - what a program
    /// on the box gets, the Mac's counterpart of the Windows ASIO figures.
    static func totals(uid: String) -> (in: Double, out: Double)? {
        guard !uid.isEmpty, let dev = device(uid: uid) else { return nil }
        let r = rate(dev)
        guard r > 0 else { return nil }
        // Summed as Doubles: a UInt32 sum of three readings traps on overflow.
        let buf = Double(u32(dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal))
        let inF  = Double(u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput))
                 + Double(u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput)) + buf
        let outF = Double(u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput))
                 + Double(u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput)) + buf
        return (inF * 1000 / r, outF * 1000 / r)
    }

    /// The settings window's Info rows: "780 frames (16.25 ms)" per direction.
    static func frames(uid: String) -> (in: String, out: String) {
        guard !uid.isEmpty, let dev = device(uid: uid) else { return ("-", "-") }
        let r = rate(dev)
        guard r > 0 else { return ("-", "-") }
        // &+: three readings summed as UInt32 trap on overflow (see totals).
        let buf = u32(dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal)
        let i = u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput)
              &+ u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput) &+ buf
        let o = u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput)
              &+ u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput) &+ buf
        return (String(format: "%u frames (%.2f ms)", i, Double(i) * 1000 / r),
                String(format: "%u frames (%.2f ms)", o, Double(o) * 1000 / r))
    }

    static func text(uid: String) -> String {
        guard let t = totals(uid: uid) else { return "–" }
        return String(format: "%.1f ms in / %.1f ms out, at the device's buffer", t.in, t.out)
    }
}

// --snapshot-devices: the page in the window's content width, off screen,
// written as a PNG - its layout checked with no click on the user's panel.
@MainActor func DevicesSnapshot(_ path: String) -> Bool {
    _ = NSApplication.shared
    let st = PanelState()
    st.reload()
    let r = ImageRenderer(content: DevicesView().environmentObject(st).padding(12).frame(width: 960, height: 420)
        .background(Color(nsColor: .windowBackgroundColor)).environment(\.colorScheme, .dark))
    r.scale = 2
    guard let cg = r.cgImage, let png = NSBitmapImageRep(cgImage: cg).representation(using: .png, properties: [:]) else { return false }
    return (try? png.write(to: URL(fileURLWithPath: path))) != nil
}
