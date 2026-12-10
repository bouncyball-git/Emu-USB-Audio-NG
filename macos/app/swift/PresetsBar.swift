// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// PresetsBar.swift - the Windows panel's presets, at the top right of every
// page (emusbk_panel_presets.c): "Presets:", an EDITABLE combo ("Select..."
// until a name is in it; picking a name only fills the box), and three
// buttons - Load, Save, Delete - acting on the box's text, so a typed name
// saves a new preset. The files are the model's (.emuset, the Windows
// format), in ~/Library/Application Support/emusbk/Presets/.

import SwiftUI
import AppKit

final class PresetsUI: ObservableObject {
    @Published var names: [String] = []
    @Published var text = ""

    func reload() {
        let s = cString(16384) { PanelPresetList($0, $1) }
        names = s.isEmpty ? [] : s.components(separatedBy: "\n")
    }
}

/// NSComboBox: editable, with the list below - what Windows' combo is.
struct ComboBox: NSViewRepresentable {
    @Binding var text: String
    let items: [String]
    let placeholder: String

    func makeNSView(context: Context) -> NSComboBox {
        let c = NoFocusOnOpenCombo()
        c.usesDataSource = false
        c.completes = true
        c.delegate = context.coordinator
        c.placeholderString = placeholder
        c.focusRingType = .none                  // no blue ring round it (owner)
        return c
    }

    /// The combo, minus one thing: it does not take the keyboard when the
    /// window opens (it was the first key view, so it opened focused, ringed
    /// and with a caret). A click into it still edits it.
    final class NoFocusOnOpenCombo: NSComboBox {
        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            guard let w = window else { return }
            DispatchQueue.main.async { [weak self] in
                guard let self = self, let fr = w.firstResponder as? NSText, fr.delegate === self else { return }
                w.makeFirstResponder(nil)
            }
        }
    }

    func updateNSView(_ c: NSComboBox, context: Context) {
        let list = items.isEmpty ? ["No presets"] : items
        if (c.objectValues as? [String]) != list {
            c.removeAllItems()
            c.addItems(withObjectValues: list)
        }
        if c.stringValue != text { c.stringValue = text }
    }

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    final class Coordinator: NSObject, NSComboBoxDelegate {
        let parent: ComboBox
        init(_ p: ComboBox) { parent = p }

        func comboBoxSelectionDidChange(_ n: Notification) {
            guard let c = n.object as? NSComboBox, c.indexOfSelectedItem >= 0 else { return }
            let v = c.itemObjectValue(at: c.indexOfSelectedItem) as? String ?? ""
            // "No presets" cannot be picked: the placeholder comes back.
            DispatchQueue.main.async { self.parent.text = (v == "No presets" && self.parent.items.isEmpty) ? "" : v }
        }

        func controlTextDidChange(_ n: Notification) {
            guard let c = n.object as? NSComboBox else { return }
            parent.text = c.stringValue
        }
    }
}

struct PresetsBar: View {
    @EnvironmentObject var state: PanelState
    @StateObject private var ui = PresetsUI()

    private var name: String { ui.text.trimmingCharacters(in: .whitespaces) }

    var body: some View {
        HStack(spacing: 6) {
            Text("Presets:")
            ComboBox(text: $ui.text, items: ui.names, placeholder: "Select...")
                .frame(width: 150)
            Button { load() } label: { Image(systemName: "arrow.up.to.line") }
            Button { save() } label: { Image(systemName: "arrow.down.to.line") }
            Button { delete() } label: { Image(systemName: "trash") }
        }
        .onAppear { ui.reload() }
    }

    private func load() {
        guard !name.isEmpty else { NSSound.beep(); return }
        // The model's loader asks before it changes the rack (adds or removes
        // virtuals; No is the default for a destructive change) and reports.
        let ok = PanelPresetLoad(name, { text, destructive in
            let a = NSAlert()
            a.messageText = "Preset"
            a.informativeText = text.map { String(cString: $0) } ?? ""
            a.alertStyle = destructive != 0 ? .warning : .informational
            if destructive != 0 { a.addButton(withTitle: "No"); a.addButton(withTitle: "Yes") }
            else { a.addButton(withTitle: "Yes"); a.addButton(withTitle: "No") }
            let r = a.runModal()
            return destructive != 0 ? (r == .alertSecondButtonReturn ? 1 : 0) : (r == .alertFirstButtonReturn ? 1 : 0)
        }, { text, _ in
            let a = NSAlert()
            a.messageText = "Preset"
            a.informativeText = text.map { String(cString: $0) } ?? ""
            a.runModal()
        })
        if ok == 0 && !ui.names.contains(name) { winAlert("No preset of that name.") }
        state.reload()
    }

    private func save() {
        guard !name.isEmpty else { NSSound.beep(); return }
        if PanelPresetSave(name) == 0 { winAlert("Could not write the preset file.") }
        ui.reload()
    }

    private func delete() {
        guard !name.isEmpty, ui.names.contains(name) else { NSSound.beep(); return }
        guard winConfirm("Delete the preset \"\(name)\"?") else { return }
        let at = ui.names.firstIndex(of: name) ?? 0
        _ = PanelPresetDelete(name)
        ui.reload()
        // Whichever item falls into its place.
        ui.text = ui.names.isEmpty ? "" : ui.names[min(at, ui.names.count - 1)]
    }
}
