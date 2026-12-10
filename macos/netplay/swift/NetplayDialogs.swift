// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// NetplayDialogs.swift - the menu's two dialogs (windows/netplayd/
// emusbk_netplayd_tray.c and .rc, ported): Allowed computers and Port.
// Apply, as on the panel's settings (owner, 2026-12-06): greyed until the
// form differs from what is in force; what an Apply committed stays when
// Cancel closes the dialog.

import SwiftUI
import AppKit

// =====================================================================
// Allowed computers
// =====================================================================

final class AllowedUI: ObservableObject {
    @Published var list: [String]
    @Published var sel: String?
    @Published var addr: String
    @Published var note = ""

    init(prefill: EmuNetU32) {
        list = Netplay.shared.allowedNow().map(netText)
        addr = prefill != 0 ? ipText(prefill) : ""
    }

    /// The list, as entries.
    var form: [NpNet] { list.compactMap(parseNet) }

    /// An address typed and not yet added is a change too: Apply adds it.
    var differs: Bool {
        let now = Netplay.shared.allowedNow()
        let f = form
        if !addr.trimmingCharacters(in: .whitespaces).isEmpty || f.count != now.count { return true }
        return zip(f, now).contains { $0.ip != $1.ip || $0.mask != $1.mask }
    }

    /// The address typed in, into the list. true = added (or already there).
    @discardableResult
    func add() -> Bool {
        guard let e = parseNet(addr) else {
            note = "Not an address: type one like 192.168.1.20, or a network like 192.168.1.0/24."
            return false
        }
        let f = netText(e)
        if !list.contains(f) {
            if list.count >= Int(NP_ALLOWED_MAX) {
                note = "The list is full: remove an entry first."
                return false
            }
            list.append(f)
        }
        sel = f
        addr = ""
        note = e.mask == 0 ? "Added: 0.0.0.0/0 lets ANY computer connect." : ""
        return true
    }

    func remove() {
        guard let s = sel, let i = list.firstIndex(of: s) else { return }
        list.remove(at: i)
        sel = nil
        note = ""
    }

    /// Apply and OK: an address typed and not yet added first (an invalid
    /// one stops here, the dialog open), then the list stored and in force.
    func commit() -> Bool {
        if !addr.trimmingCharacters(in: .whitespaces).isEmpty && !add() { return false }
        Netplay.shared.allowedCommit(form)
        objectWillChange.send()
        return true
    }
}

struct AllowedDialog: View {
    @ObservedObject var ui: AllowedUI

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("Only these computers may connect to this Netplay. This computer always may.")
                .fixedSize(horizontal: false, vertical: true)
            HStack(alignment: .top, spacing: 10) {
                List(ui.list, id: \.self, selection: $ui.sel) { Text($0).font(.body.monospacedDigit()) }
                    .listStyle(.bordered)
                    .frame(width: 260, height: 150)
                Button("Remove") { ui.remove() }
                    .frame(width: 80)
                    .disabled(ui.sel == nil)
            }
            Text("An address (192.168.1.20) or a network (192.168.1.0/24):")
            HStack(spacing: 10) {
                TextField("", text: $ui.addr)
                    .frame(width: 260)
                    // Return in the address box adds it and stays.
                    .onSubmit { ui.add() }
                    .onChange(of: ui.addr) { _ in ui.note = "" }
                Button("Add") { ui.add() }
                    .frame(width: 80)
                    .disabled(ui.addr.trimmingCharacters(in: .whitespaces).isEmpty)
            }
            Text(ui.note.isEmpty ? " " : ui.note)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
            HStack {
                Spacer()
                Button("Apply") { if ui.commit() { ui.note = "Applied." } }
                    .disabled(!ui.differs)
                Button("Cancel") { Netplay.shared.closeDialog() }
                    .keyboardShortcut(.cancelAction)
                Button("OK") { if ui.commit() { Netplay.shared.closeDialog() } }
                    .keyboardShortcut(.defaultAction)
            }
        }
        .padding(16)
        .frame(width: 400)
    }
}

// =====================================================================
// Port
// =====================================================================

final class PortUI: ObservableObject {
    @Published var text: String
    @Published var note = ""

    init() {
        let stored = UInt32(NpCfgPort())
        text = stored != UInt32(EMUNET_DEFAULT_PORT) ? "\(stored)" : ""
        let np = Netplay.shared
        if !np.listening {
            note = "Not listening: the port is in use. Apply tries again."
        } else if stored != np.port {
            // Started with --port: this run is not on the stored port.
            note = "This run listens on the port it was started with; Apply moves it here."
        }
    }

    /// The box's port: blank = the default. nil = not a valid port.
    var value: UInt32? {
        let t = text.trimmingCharacters(in: .whitespaces)
        if t.isEmpty { return UInt32(EMUNET_DEFAULT_PORT) }
        guard let v = UInt32(t), v >= 1, v <= 65535 else { return nil }
        return v
    }

    /// Apply is on while the box differs from the port in force or the
    /// stored one, while the Netplay is not listening (Apply tries again),
    /// or while the box holds no valid port (pressing it says what is wrong).
    var applyOn: Bool {
        guard let v = value else { return true }
        let np = Netplay.shared
        return v != np.port || v != UInt32(NpCfgPort()) || !np.listening
    }

    /// Apply and OK: listen there, then store it.
    func commit() -> Bool {
        guard let v = value else {
            note = "A port is a number from 1 to 65535."
            return false
        }
        let np = Netplay.shared
        if v != np.port || !np.listening, let why = np.listenOn(v) {
            note = why
            return false
        }
        if v != UInt32(NpCfgPort()) && NpCfgSetPort(v) == 0 {
            note = "Listening on port \(v), but it could not be saved for the next start."
            return false
        }
        objectWillChange.send()
        return true
    }
}

struct PortDialog: View {
    @ObservedObject var ui: PortUI

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("The port this Netplay listens on, TCP and UDP. A Vaux that plays here sets the same port in its settings.")
                .fixedSize(horizontal: false, vertical: true)
            HStack(spacing: 8) {
                TextField("", text: $ui.text)
                    .frame(width: 80)
                    .onChange(of: ui.text) { _ in ui.note = "" }
                Text(verbatim: "blank: \(EMUNET_DEFAULT_PORT)").foregroundStyle(.secondary)
            }
            Text(ui.note.isEmpty ? " " : ui.note)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
            HStack {
                Spacer()
                Button("Apply") { if ui.commit() { ui.note = "Listening on port \(Netplay.shared.port)." } }
                    .disabled(!ui.applyOn)
                Button("Cancel") { Netplay.shared.closeDialog() }
                    .keyboardShortcut(.cancelAction)
                Button("OK") { if ui.commit() { Netplay.shared.closeDialog() } }
                    .keyboardShortcut(.defaultAction)
            }
        }
        .padding(16)
        .frame(width: 360)
    }
}
