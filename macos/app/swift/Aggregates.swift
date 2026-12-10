// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// Aggregates.swift - emusbk aggregates on the Devices tab: the Windows
// panel's create dialog (IDD_DLG_AGGREGATE, emusbk_panel_aggregates.c) and
// its actions, over panel_agg.h. Several boxes as one: on hardware sync
// (0404s sharing the master's clock over S/PDIF, nothing resampled) or on
// the software clock.

import SwiftUI
import AppKit

// =====================================================================
// Create
// =====================================================================

final class AggCreateUI: ObservableObject {
    @Published var name: String
    @Published var order: [Int]                  // device indices: the CHANNEL ORDER (▲/▼)
    @Published var selected: Int?                // a position in `order`
    @Published var masterDev: Int                // a device, so it stays with its row as rows move
    @Published var hardware: Bool
    let all0404: Bool

    init(devs: [Int]) {
        name = cString(160) { PanelAggSuggest($0, $1) }
        order = devs
        masterDev = devs.first ?? -1
        var d = devs.map { Int32($0) }
        all0404 = PanelAggAll0404(&d, Int32(d.count)) != 0
        hardware = all0404                      // hardware where it can be (the Windows default)
    }

    func move(_ delta: Int) {
        guard let s = selected, s + delta >= 0, s + delta < order.count else { return }
        order.swapAt(s, s + delta)
        selected = s + delta
    }

    var note: String {
        if !all0404 {
            return "Hardware sync needs every member to be a 0404, so this aggregate runs on the software clock: "
                 + "each box is resampled to a timer in the computer."
        }
        return hardware
            ? "Hardware sync: connect the master's S/PDIF OUT to the next box's S/PDIF IN (and on down a chain). "
              + "The others are set to External automatically and their S/PDIF ports carry only the clock. "
              + "A box without the master's clock is muted until it locks."
            : "Software clock: each box is resampled to a timer in the computer. Nothing is bit-transparent; "
              + "no S/PDIF cabling is needed."
    }
}

struct AggCreateDialog: View {
    @StateObject var ui: AggCreateUI
    let state: PanelState
    let made: () -> Void

    private func label(_ d: Int) -> String {
        var x = PanelDev()
        return PanelDevGet(Int32(d), &x) != 0 ? tupleString(x.label) : "?"
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("Name")
            SelectedField(text: $ui.name).frame(width: 440)
            Text("Members - their order is the channel order")
            HStack(alignment: .top, spacing: 8) {
                VStack(spacing: 0) {
                    HStack(spacing: 0) {
                        Text("Master Clock").frame(width: 100, alignment: .leading)
                        Text("Channels").frame(width: 72, alignment: .leading)
                        Text("Device").frame(maxWidth: .infinity, alignment: .leading)
                    }
                    .font(.callout).padding(.horizontal, 6).padding(.vertical, 4)
                    .background(Color.secondary.opacity(0.08))
                    Divider()
                    ForEach(Array(ui.order.enumerated()), id: \.offset) { k, d in
                        HStack(spacing: 0) {
                            // The Master Clock radio: a choice of its own, not
                            // a channel (owner, 2026-10-19); none on software.
                            Image(systemName: ui.hardware && ui.masterDev == d ? "largecircle.fill.circle" : "circle")
                                .foregroundStyle(ui.hardware ? Color.accentColor : Color.secondary.opacity(0.4))
                                .frame(width: 100, alignment: .leading)
                                .contentShape(Rectangle())
                                .onTapGesture { if ui.hardware { ui.masterDev = d } }
                            Text("\(k * 2 + 1)/\(k * 2 + 2)").frame(width: 72, alignment: .leading)
                            Text(label(d)).frame(maxWidth: .infinity, alignment: .leading)
                        }
                        .padding(.horizontal, 6).padding(.vertical, 4)
                        .background(ui.selected == k ? Color.accentColor.opacity(0.35) : Color.clear)
                        .contentShape(Rectangle())
                        .onTapGesture { ui.selected = k }
                    }
                    Spacer(minLength: 0)
                }
                // The table and the ▲/▼ column together are the field's
                // width (440): wider, and SwiftUI centred the overflow in
                // the window and clipped both edges.
                .frame(width: 340, height: 160)
                .overlay(Rectangle().stroke(Color.secondary.opacity(0.4), lineWidth: 1))
                VStack(alignment: .leading, spacing: 6) {
                    DialogButton("▲", enabled: (ui.selected ?? 0) > 0) { ui.move(-1) }
                    DialogButton("▼", enabled: ui.selected.map { $0 < ui.order.count - 1 } ?? false) { ui.move(1) }
                }
                .frame(width: 92, alignment: .leading)
            }
            Text("Clock")
            Picker("", selection: $ui.hardware) {
                Text("Hardware sync").tag(true)
                Text("Software clock").tag(false)
            }
            .pickerStyle(.radioGroup).labelsHidden()
            .disabled(!ui.all0404)
            Text(ui.note).font(.callout).foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true).frame(width: 440, alignment: .leading)
            HStack {
                Spacer()
                DialogButton("OK", isDefault: true) { create() }
                DialogButton("Cancel") { WinDialog.close() }
            }
        }
        .padding(20)
        .fixedSize()                                   // the window takes the content's size
    }

    private func create() {
        var d = ui.order.map { Int32($0) }
        let rc = PanelAggCreate(ui.name.trimmingCharacters(in: .whitespaces), &d, Int32(d.count),
                                ui.hardware && ui.all0404 ? Int32(ui.masterDev) : -1)
        switch rc {
        case 0:  made(); state.reload(); WinDialog.close()
        case -1: winAlert("No free endpoint slots.")
        case -2: winAlert("The aggregate could not be made: a device is gone or already in an aggregate.")
        default: winAlert(String(cString: PanelNameRefusal(rc)))
        }
    }
}

extension WinDialog {
    /// `made`: the aggregate exists - its members have moved in the device
    /// list (they sit past the others), so a selection by index is stale.
    static func createAggregate(_ devs: [Int], state: PanelState, made: @escaping () -> Void) {
        run("Aggregate devices", AggCreateDialog(ui: AggCreateUI(devs: devs), state: state, made: made))
    }

    static func renameAggregate(_ ai: Int, state: PanelState) {
        var a = PanelAgg()
        guard PanelAggGet(Int32(ai), &a) != 0 else { return }
        run("Rename aggregate", RenameDialog(
            fieldLabel: "Aggregate name",
            notes: ["Its membership, settings and routes follow the new name."],
            initial: tupleString(a.name)) { name in
                let rc = PanelAggRename(Int32(ai), name)
                if rc != 0 { winAlert(rc > 0 ? String(cString: PanelNameRefusal(rc)) : "The aggregate could not be renamed."); return false }
                state.reload()
                return true
            })
    }

    static func deleteAggregate(_ ai: Int, state: PanelState, done: () -> Void) {
        var a = PanelAgg()
        guard PanelAggGet(Int32(ai), &a) != 0 else { return }
        // DELETE, not "remove": "Remove from aggregate" takes one member out.
        if winConfirm("Delete the aggregate \"\(tupleString(a.name))\"?",
                      "Its devices become ordinary devices again, and its routes go with it.") {
            PanelAggDelete(Int32(ai))
            done()
            state.reload()
        }
    }
}

// --snapshot-agg: the create dialog in an off-screen window, as the window
// sizes it, written as a PNG. Nothing is created.
@MainActor func AggDialogSnapshot(_ path: String) -> Bool {
    _ = NSApplication.shared
    PanelInit()
    PanelReload()
    let devs = Array(0..<min(3, Int(PanelDevCount())))
    let host = NSHostingView(rootView: AggCreateDialog(ui: AggCreateUI(devs: devs), state: PanelState(), made: {}))
    let size = host.fittingSize
    let win = NSWindow(contentRect: NSRect(origin: .zero, size: size), styleMask: [.titled], backing: .buffered, defer: false)
    win.appearance = NSAppearance(named: .darkAqua)
    win.contentView = host
    host.layoutSubtreeIfNeeded()
    // SwiftUI's own renderer: the AppKit-backed controls (the text field,
    // the radio group) come out as placeholders, the layout as it is.
    let r = ImageRenderer(content: AggCreateDialog(ui: AggCreateUI(devs: devs), state: PanelState(), made: {})
        .background(Color(nsColor: .windowBackgroundColor)).environment(\.colorScheme, .dark))
    r.scale = 2
    guard let cg = r.cgImage else { return false }
    guard let png = NSBitmapImageRep(cgImage: cg).representation(using: .png, properties: [:]) else { return false }
    print("dialog \(Int(size.width)) x \(Int(size.height))")
    return (try? png.write(to: URL(fileURLWithPath: path))) != nil
}
