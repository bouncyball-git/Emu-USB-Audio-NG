// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// RouterPage.swift - the Router tab: the Windows panel's routing matrix
// (emusbk_panel_matrix.c) and its buttons (emusbk_panel_endpoints.c). Every
// rule is the model's; this draws its answers the way the Windows matrix does.

import SwiftUI
import AppKit

final class RouterUI: ObservableObject {
    @Published var rowSel: Set<Int> = []       // selected row headers
    @Published var lastRow: Int?
    @Published var adding = false
}

// The grid's separators (after the Mixer, between endpoint kinds, before the
// devices): the Mac's own blue (Windows: green 1E8E3E), owner 2026-11-30.
private let kSeparator = Color(nsColor: .systemBlue).opacity(0.85)   // only slightly translucent (owner)
private let kCell: CGFloat = 34            // the Windows matrix's 24, larger here (owner, 2026-11-30)

struct RouterView: View {
    @EnvironmentObject var state: PanelState
    @StateObject private var ui = RouterUI()

    private var selectedVirtuals: [Int] {
        ui.rowSel.sorted().compactMap { r in let v = Int(PanelMatrixRowVirt(Int32(r))); return v >= 0 ? v : nil }
    }

    var body: some View {
        _ = state.generation
        let sel = selectedVirtuals
        return VStack(alignment: .leading, spacing: 10) {
            WinGroup(title: "Routing matrix") {
                ScrollView([.horizontal, .vertical]) {
                    MatrixGrid(ui: ui).padding(2)
                }
            }
            HStack(spacing: 10) {
                Button("Add endpoint") {
                    DispatchQueue.main.async { WinDialog.run("Add endpoint", AddEndpointDialog().environmentObject(state)) }
                }
                Button(sel.count == 1 && PanelVirtIsVaux(Int32(sel[0])) != 0 ? "Edit Vaux" : "Rename endpoint") {
                    if let v = sel.first { DispatchQueue.main.async { WinDialog.renameEndpoint(v, state: state) } }
                }.disabled(sel.count != 1 || ui.rowSel.count != 1)
                Button("Delete endpoint") { delete(sel) }.disabled(sel.isEmpty)
                Button("Open settings") { openSettings() }.disabled(ui.rowSel.count != 1 || !rowHasSettings(ui.rowSel.first!))
                Toggle("Keep devices open", isOn: Binding(get: { PanelHoldDevices() != 0 },
                                                         set: { PanelSetHoldDevices($0 ? 1 : 0); state.reload() }))
                    .help("Keep routed devices open even while nothing is playing — OUTPUTS and INPUTS alike.")
                Spacer()
                Button("Reset routing") { reset() }
            }
        }
        .contentShape(Rectangle())
    }

    private func rowHasSettings(_ r: Int) -> Bool {
        let k = Int(PanelMatrixRowKind(Int32(r)))
        return k == Int(PANEL_ROW_ENDPOINT) || k == Int(PANEL_ROW_VAUX) || k == Int(PANEL_ROW_DEVICE)
            || k == Int(PANEL_ROW_AGGREGATE)
    }

    private func openSettings() {
        guard let r = ui.rowSel.first else { return }
        RouterView.openSettings(r, state: state)
    }

    /// The settings of whatever row (or column - the matrix is square) `r`
    /// names (Windows 1.0.3.128): a virtual endpoint's page, a Vaux's dialog,
    /// a box's or an aggregate's settings. The Mixer has none.
    static func openSettings(_ r: Int, state: PanelState) {
        let v = Int(PanelMatrixRowVirt(Int32(r)))
        if v >= 0 {
            if PanelVirtIsVaux(Int32(v)) != 0 {
                DispatchQueue.main.async { WinDialog.renameEndpoint(v, state: state) }   // its Edit Vaux
                return
            }
            let name = cString(160) { PanelVirtName(Int32(v), $0, $1) }
            DispatchQueue.main.async {
                WinDialog.run("Endpoint settings - \(name)", EndpointSettingsDialog(index: v), fixed: true)
                state.reload()
            }
            return
        }
        let d = Int(PanelMatrixRowDev(Int32(r)))
        if d >= 0 { DispatchQueue.main.async { WinDialog.deviceSettings(d, state: state) }; return }
        let a = Int(PanelMatrixRowAgg(Int32(r)))
        if a >= 0 { DispatchQueue.main.async { WinDialog.aggregateSettings(a, state: state) } }
    }

    private func delete(_ sel: [Int]) {
        let names = sel.map { i in cString(160) { PanelVirtName(Int32(i), $0, $1) } }
        let nets = sel.filter { PanelVirtIsVaux(Int32($0)) != 0 }
        // A Vaux: its settings and its routes, both ways; the Player is
        // not touched (Windows' VauxDeleteAction words).
        let info = nets.isEmpty ? "Every route through it is removed with it."
                 : "Every route through it - in either direction - is removed with it. A Vaux's far side, the device or the Netplay, is not touched."
        guard winConfirm("Delete endpoint:\n\n    " + names.joined(separator: "\n    "), info) else { return }
        for i in sel.sorted(by: >) {
            if PanelVirtIsVaux(Int32(i)) != 0 {
                PanelNetForget(cString(160) { PanelVirtName(Int32(i), $0, $1) })
            } else {
                PanelVirtRemove(Int32(i))
            }
        }
        ui.rowSel = []
        state.reload()
    }

    private func reset() {
        let rows = ui.rowSel.sorted()
        if rows.isEmpty {
            guard winConfirm("Clear every route in the matrix?", "Every tick in every row goes.") else { return }
            PanelRoutingReset(nil, 0)
        } else {
            let names = rows.map { r in cString(160) { PanelMatrixRowName(Int32(r), $0, $1) } }.joined(separator: ", ")
            guard winConfirm("Clear every route OUT OF \(names)?") else { return }
            var r32 = rows.map { Int32($0) }
            PanelRoutingReset(&r32, Int32(r32.count))
        }
        state.reload()
    }
}

/// The matrix: the corner, the column headers, then a row per source - each
/// row's header (selectable) and its cells.
struct MatrixGrid: View {
    @EnvironmentObject var state: PanelState
    @ObservedObject var ui: RouterUI

    var body: some View {
        _ = state.generation
        let rows = Int(PanelMatrixRows()), cols = Int(PanelMatrixCols())
        let rowNames = (0..<rows).map { r in cString(160) { PanelMatrixRowName(Int32(r), $0, $1) } }
        // Which mix each mixer input feeds (its strip's Mix, Mixer tab), by
        // the input's name: the Mixer column's dots take that mix's colour.
        let feeds: [String: Int] = {
            guard PanelMixReady() != 0 else { return [:] }
            var buf = [PanelStrip](repeating: PanelStrip(), count: 64)
            let n = Int(PanelMixStrips(&buf, Int32(buf.count)))
            return Dictionary(buf.prefix(n).map { (tupleString($0.name), Int($0.mix)) }, uniquingKeysWith: { a, _ in a })
        }()
        let colNames = (0..<cols).map { c in cString(160) { PanelMatrixColName(Int32(c), $0, $1) } }
        // The row header fits the widest label + 28 (84..400); a column fits
        // its header + 28, at least 84 (Windows: + 12, at least 56 - larger
        // here, room for "Mix0 3/4" beside the dot too).
        let rowW = min(max(CGFloat(rowNames.map { $0.count }.max() ?? 0) * 7.2 + 28, 84), 400)
        let colW = colNames.map { max(CGFloat($0.count) * 7.2 + 28, 84) }
        let kinds = (0..<max(rows, cols)).map { Int(PanelMatrixRowKind(Int32($0))) }
        // A separator after the Mixer, between endpoint kinds, and before the devices.
        func sepAfter(_ i: Int) -> Bool { i + 1 < kinds.count && sepKind(kinds[i]) != sepKind(kinds[i + 1]) }
        func rowLine(_ r: Int) -> some View {
            Rectangle().fill(sepAfter(r) ? kSeparator : Color.secondary.opacity(0.3)).frame(height: 1)
        }

        return VStack(alignment: .leading, spacing: 0) {
            HStack(spacing: 0) {
                Corner().frame(width: rowW, height: kCell)
                ForEach(0..<cols, id: \.self) { c in
                    Text(colNames[c]).font(.callout).lineLimit(1).frame(width: colW[c], height: kCell)
                        .background(ui.rowSel.contains(c) ? Color.accentColor.opacity(0.35) : Color.secondary.opacity(0.10))
                        .contentShape(Rectangle())
                        .onTapGesture { header(c) }
                        .help(headerTip(c))
                        .overlay(alignment: .trailing) { Rectangle().fill(sepAfter(c) ? kSeparator : Color.secondary.opacity(0.3)).frame(width: 1) }
                }
            }
            .overlay(alignment: .bottom) { Rectangle().fill(Color.secondary.opacity(0.3)).frame(height: 1) }
            ForEach(0..<rows, id: \.self) { r in
                HStack(spacing: 0) {
                    Text(rowNames[r]).font(.callout).lineLimit(1).padding(.leading, 8)
                        .frame(width: rowW, height: kCell, alignment: .leading)
                        .background(ui.rowSel.contains(r) ? Color.accentColor.opacity(0.35) : Color.secondary.opacity(0.10))
                        .contentShape(Rectangle())
                        .onTapGesture { header(r) }
                        .help(headerTip(r))
                        .overlay(alignment: .bottom) { rowLine(r) }
                    ForEach(0..<cols, id: \.self) { c in
                        MatrixCell(r: r, c: c, feeds: c == 0 ? feeds[rowNames[r]] : nil)
                            .frame(width: colW[c], height: kCell)
                            .overlay(alignment: .trailing) {
                                if !absent(r, c) || sepAfter(c) {
                                    Rectangle().fill(sepAfter(c) ? kSeparator : Color.secondary.opacity(0.3)).frame(width: 1)
                                }
                            }
                            // The line under a cell only where a cell is, above
                            // it or below: none across the boxes' own corner
                            // (a box to a box is no route).
                            .overlay(alignment: .bottom) {
                                if !absent(r, c) || (r + 1 < rows && !absent(r + 1, c)) { rowLine(r) }
                            }
                    }
                }
            }
        }
    }

    private func sepKind(_ k: Int) -> Int { k == Int(PANEL_ROW_AGGREGATE) ? Int(PANEL_ROW_DEVICE) : k }

    private func absent(_ r: Int, _ c: Int) -> Bool { PanelMatrixCell(Int32(r), Int32(c)) & Int32(PANEL_CELL_ABSENT) != 0 }

    /// ONLY AN ENDPOINT SELECTS (Windows 1.0.3.127): a virtual endpoint or a
    /// Vaux, by its row name or its column name alike (the matrix is
    /// square); the Mixer, a box and an aggregate select nothing. The
    /// selection lights the two names only, no band across the cells.
    /// A Vaux's name tells what it is, where, and its state (Windows'
    /// header tip); other names have none.
    private func headerTip(_ i: Int) -> String { cString(1600) { PanelMatrixHeaderTip(Int32(i), $0, $1) } }

    private func selectable(_ i: Int) -> Bool { PanelMatrixRowVirt(Int32(i)) >= 0 }
    private func isVaux(_ i: Int) -> Bool {
        let v = Int(PanelMatrixRowVirt(Int32(i)))
        return v >= 0 && PanelVirtIsVaux(Int32(v)) != 0
    }

    /// A click on a row or column name. One handler (a double-tap gesture
    /// beside it held every click for the double-click interval): the
    /// second click of a double-click opens the settings of ANY name
    /// (Windows 1.0.3.128) - the first already selected it, if it selects.
    private func header(_ i: Int) {
        if (NSApp.currentEvent?.clickCount ?? 1) >= 2 {
            if selectable(i) { ui.rowSel = [i]; ui.lastRow = i }
            RouterView.openSettings(i, state: state)
            return
        }
        if selectable(i) { select(i) }
    }

    // Click selects, Command toggles, Shift selects a range (the Windows rules
    // with the Mac's modifier). A Vaux is selected alone, and a range or a
    // toggle passes over it (Windows: these or a Vaux, not both).
    private func select(_ r: Int) {
        let mods = NSApp.currentEvent?.modifierFlags ?? NSEvent.modifierFlags   // the click's own
        if isVaux(r) {
            ui.rowSel = ui.rowSel == [r] ? [] : [r]
        } else if mods.contains(.command) {
            ui.rowSel = ui.rowSel.filter { !isVaux($0) }
            if ui.rowSel.contains(r) { ui.rowSel.remove(r) } else { ui.rowSel.insert(r) }
        } else if mods.contains(.shift), let last = ui.lastRow {
            ui.rowSel = ui.rowSel.filter { !isVaux($0) }
            ui.rowSel.formUnion((min(last, r)...max(last, r)).filter { selectable($0) && !isVaux($0) })
        } else {
            ui.rowSel = ui.rowSel == [r] ? [] : [r]
        }
        ui.lastRow = r
    }
}

/// The corner: a diagonal, DST above it in green, SRC below in red.
private struct Corner: View {
    var body: some View {
        Canvas { ctx, size in
            var p = Path()
            p.move(to: .zero)
            p.addLine(to: CGPoint(x: size.width, y: size.height))
            ctx.stroke(p, with: .color(Color(rgb: 0x909090)), lineWidth: 1)
            ctx.draw(Text("DST").font(.system(size: 9, weight: .bold)).foregroundColor(.winGreen),
                     at: CGPoint(x: size.width - 12, y: 4), anchor: .topTrailing)   // in from the corner (owner, 2026-11-30)
            ctx.draw(Text("SRC").font(.system(size: 9, weight: .bold)).foregroundColor(.winRed),
                     at: CGPoint(x: 12, y: size.height - 4), anchor: .bottomLeading)
        }
        .background(Color.secondary.opacity(0.10))
        .overlay(alignment: .trailing) { Rectangle().fill(Color.secondary.opacity(0.3)).frame(width: 1) }   // a grid line, not a separator
    }
}

/// One cell, painted in the Windows matrix's order: absent (nothing), barred
/// (grey: forbidden or a loop), carrying audio (green), ticked but not
/// carrying (red), and the route mark - a green dot, with the Mix selector
/// beside it on the Mixer row.
private struct MatrixCell: View {
    @EnvironmentObject var state: PanelState
    let r: Int, c: Int
    var feeds: Int? = nil          // a Mixer-column cell: the mix its input feeds (PANEL_MIX_ALL = all)

    var body: some View {
        let f = PanelMatrixCell(Int32(r), Int32(c))
        let has = { (bit: Int) in f & Int32(bit) != 0 }
        if has(Int(PANEL_CELL_ABSENT)) {
            Color.clear
        } else if has(Int(PANEL_CELL_FORBIDDEN)) || (has(Int(PANEL_CELL_CYCLE)) && !has(Int(PANEL_CELL_ROUTED))) {
            Color.secondary.opacity(0.14).help(tip)
        } else {
            let fill: Color = has(Int(PANEL_CELL_STALLED)) ? Color(rgb: 0xE04040, 0.22)
                            : has(Int(PANEL_CELL_FLOWING)) ? Color(rgb: 0x2EA043, 0.22) : .clear
            ZStack {
                fill
                if has(Int(PANEL_CELL_ROUTED)) {
                    let mix = Int(PanelMatrixCellMix(Int32(r), Int32(c)))
                    // A 4-channel box's pair, where the cell plays on or reads
                    // from one (the Windows matrix: "1/2", "Mix0 3/4").
                    let pairs = Int(PanelMatrixCellPairCount(Int32(r), Int32(c)))
                    let pair = Int(PanelMatrixCellPair(Int32(r), Int32(c)))
                    let mirrors = PanelMatrixCellMirrors(Int32(r), Int32(c)) != 0
                    let mask = PanelMatrixCellPairMask(Int32(r), Int32(c))
                    // "+": the mixer mirrors to more pairs than the lowest shown.
                    let more = mirrors && (mask & (mask &- 1)) != 0
                    let label = [mix >= 0 ? "Mix\(mix)" : nil,
                                 pairs > 1 ? "\(pair * 2 + 1)/\(pair * 2 + 2)\(more ? "+" : "")" : nil]
                        .compactMap { $0 }.joined(separator: " ")
                    HStack(spacing: 4) {
                        // A Mixer-row cell's dot is its mix's colour (the Mix
                        // buttons' too); any other route's is green.
                        // The mix's colour where a mix is in play - a Mixer-row
                        // cell's sink mix, a Mixer-column cell's input's (its
                        // strip's Mix); any other route's dot is green.
                        Circle().fill(has(Int(PANEL_CELL_HELD)) && mix >= 0 ? Color(rgb: 0x9A9A9A)
                                      : mix >= 0 ? Color.mix(mix) : feeds.map { Color.mix($0) } ?? Color.winGreen)
                            .frame(width: 11, height: 11)
                        if !label.isEmpty {
                            // ONE menu for whichever selectors the cell has (two
                            // buttons do not fit a cell): the mixes, then the pairs.
                            // Our own text (tabular digits, as everywhere) and the
                            // menu with them too - a SwiftUI Menu is AppKit's, and
                            // its proportional digits moved the cell's label.
                            Button {
                                var items: [DigitMenuItem?] = []
                                if mix >= 0 {
                                    for m in 0..<Int(PANEL_MIX_COUNT) {
                                        items.append(DigitMenuItem(title: "Mix\(m)", on: m == mix, dot: .mix(m)) {
                                            PanelMatrixSetCellMix(Int32(c), Int32(m)); state.reload()
                                        })
                                    }
                                }
                                if mix >= 0 && pairs > 1 { items.append(nil) }
                                if pairs > 1 {
                                    for p in 0..<pairs {
                                        // An aggregate's pair names its box (the
                                        // members' order is the channel order).
                                        let note = cString(120) { PanelMatrixPairNote(Int32(r), Int32(c), Int32(p), $0, $1) }
                                        let title = "\(p * 2 + 1)/\(p * 2 + 2)" + (note.isEmpty ? "" : "   " + note)
                                        if mirrors {
                                            // Mirroring: each item TOGGLES; the last tick stays.
                                            items.append(DigitMenuItem(title: title, on: mask & (1 << UInt32(p)) != 0) {
                                                PanelMatrixToggleCellPair(Int32(r), Int32(c), Int32(p)); state.reload()
                                            })
                                        } else {
                                            items.append(DigitMenuItem(title: title, on: p == pair) {
                                                PanelMatrixSetCellPair(Int32(r), Int32(c), Int32(p)); state.reload()
                                            })
                                        }
                                    }
                                }
                                DigitMenu.pop(items)
                            } label: {
                                Text(label).font(.callout)
                            }
                            .buttonStyle(.plain).fixedSize()
                        }
                    }
                }
            }
            .contentShape(Rectangle())
            .onTapGesture { PanelMatrixClick(Int32(r), Int32(c)); state.reload() }
            // Right-click ANYWHERE in the cell, its label too: back to
            // neutral - Mix0, pair 1/2 alone - at once, no menu; never the
            // route (Windows' WM_RBUTTONDOWN, PanelMatrixResetCell).
            .overlay(RightClick { if PanelMatrixResetCell(Int32(r), Int32(c)) != 0 { state.reload() } })
            .help(tip)
        }
    }

    private var tip: String { cString(1200) { PanelMatrixCellTip(Int32(r), Int32(c), $0, $1) } }
}

/// A right-click and nothing else: an AppKit view laid over a SwiftUI one
/// that claims the right button's press and lets every other event through -
/// the left click, the label's menu, the tooltip - as if it were not there.
/// (SwiftUI's own right-click is a context MENU; Windows' is an action.)
struct RightClick: NSViewRepresentable {
    let action: () -> Void

    final class View: NSView {
        var action: () -> Void = {}
        override func hitTest(_ point: NSPoint) -> NSView? {
            // Only while the event being routed is a right press (or a
            // control-click, the one-button mouse's right-click).
            guard let e = NSApp.currentEvent else { return nil }
            let right = e.type == .rightMouseDown ||
                        (e.type == .leftMouseDown && e.modifierFlags.contains(.control))
            return right ? super.hitTest(point) : nil
        }
        override func rightMouseDown(with event: NSEvent) { action() }
        override func mouseDown(with event: NSEvent) { action() }      // control-click
    }

    func makeNSView(context: Context) -> View { let v = View(); v.action = action; return v }
    func updateNSView(_ v: View, context: Context) { v.action = action }
}
