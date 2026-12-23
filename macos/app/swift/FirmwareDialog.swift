// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// FirmwareDialog.swift - "Update firmware...": the Windows dialog (windows/
// panel/emusbk_panel_fwupdate.c) - its words, the file and its SHA-256
// verdict, the box's version, the progress, Update and Close - over the
// daemon's flasher (macos/hubd/fw_flash.c), which holds the box.

import SwiftUI
import AppKit
import Combine
import UniformTypeIdentifiers

final class FirmwareUI: ObservableObject {
    let index: Int
    let label: String
    @Published var path = ""
    @Published var verdict = "No file chosen."
    @Published var known = false
    @Published var current = ""
    @Published var message = ""
    @Published var running = false
    @Published var restarting = false           // awaiting the box back: Close stops nothing then
    @Published var done: Double = 0
    @Published var total: Double = 1
    @Published var busy = 0                     // PanelFwBlocked

    init(index: Int, label: String) {
        self.index = index
        self.label = label
        current = cString(200) { PanelFwCurrent(Int32(index), $0, $1) }
        busy = Int(PanelFwBlocked(Int32(index)))
        ready()
    }

    var intro: String { cString(400) { PanelFwIntro(Int32(index), $0, $1) } }

    /// The line under the bar before an update: why it cannot start, or what Update does.
    func ready() {
        if busy == 3 { message = "This box is a member of an aggregate - remove it from the aggregate to update it."; return }
        if busy == 4 { message = "This box is in use - close the program using it and stop audio routed to it."; return }
        if !known { message = ""; return }
        let v = Int(PanelFwFileVersion(path))
        if current.hasPrefix(String(format: "This box runs firmware %d.%02d ", v >> 8, v & 0xFF)) {
            message = "The box already runs this version: updating writes the same firmware again."
        } else {
            message = "Press Update to write it."
        }
    }

    func choose(_ p: String) {
        guard p != path else { return }
        path = p
        if p.trimmingCharacters(in: .whitespaces).isEmpty {
            verdict = "No file chosen."
            known = false
        } else {
            var ok: Int32 = 0
            verdict = cString(400) { ok = PanelFwCheckFile(p, $0, $1) }
            known = ok != 0
        }
        ready()
    }

    func browse() {
        let o = NSOpenPanel()
        o.title = "Choose the firmware file"
        o.allowsMultipleSelection = false
        o.canChooseDirectories = false
        if o.runModal() == .OK, let u = o.url { choose(u.path) }
    }

    var canUpdate: Bool { known && !running && busy == 0 }

    func update() {
        let v = Int(PanelFwFileVersion(path))
        let a = NSAlert()
        a.messageText = "Update firmware"
        a.informativeText = String(format: "Write firmware %d.%02d to %@?\n\n", v >> 8, v & 0xFF, label)
            + "- Close any program using this box, and stop audio routed to it.\n"
            + "- Do not disconnect or switch off the box until the update is done - about ten seconds. "
            + "Its firmware would be left incomplete.\n"
            + "- The box restarts at the end, and its settings are sent to it again."
        a.alertStyle = .warning
        a.addButton(withTitle: "Cancel")                 // the default: Windows' MB_DEFBUTTON2 on OK/Cancel
        a.addButton(withTitle: "OK")
        guard a.runModal() == .alertSecondButtonReturn else { return }
        let rc = Int(PanelFwStart(Int32(index), path))
        switch rc {
        case Int(HUBD_FW_START_OK):
            running = true
            WinDialog.refuseClose = true
            done = 0; total = 1
            message = "Preparing the box…"
        case Int(HUBD_FW_START_RUNNING):   message = "An update is already running."
        case Int(HUBD_FW_START_UNKNOWN):   message = "This firmware image is not one we know."
        case Int(HUBD_FW_START_MODEL):     message = "This firmware is not for this model."
        case Int(HUBD_FW_START_NOT_FOUND): message = "The box is not connected."
        case Int(HUBD_FW_START_IN_USE):    message = "This box is in use - close the program using it and stop audio routed to it, then try again."
        case Int(HUBD_FW_START_MEMBER):    message = "This box is a member of an aggregate - remove it from the aggregate to update it."
        case -1:                           message = "The audio service is not running (Status tab), and it is what writes the firmware."
        case -2:                           message = "The file could not be read."
        default:                           message = "Could not start the update (\(rc))."
        }
    }

    func tick() {
        if !running {
            let b = Int(PanelFwBlocked(Int32(index)))
            if b != busy { busy = b; ready() }
            return
        }
        var phase: Int32 = 0, d: UInt32 = 0, t: UInt32 = 0, intact: Int32 = 0, after: Int32 = -1
        let msg = cString(300) { buf, cap in _ = PanelFwStatusGet(&phase, &d, &t, &intact, &after, buf, cap) }
        if t > 0 { done = Double(d); total = Double(t) }
        restarting = phase == HUBD_FW_RESTARTING
        WinDialog.refuseClose = !restarting
        message = phase == HUBD_FW_WRITING && t > 0 ? "\(msg) (\(Int(100 * Double(d) / Double(t)))%)" : msg
        if phase == HUBD_FW_DONE || phase == HUBD_FW_FAILED {
            running = false
            restarting = false
            WinDialog.refuseClose = false
            if phase == HUBD_FW_DONE, after >= 0 {
                current = String(format: "This box runs firmware %d.%02d.", after >> 8, after & 0xFF)
                DispatchQueue.main.asyncAfter(deadline: .now() + 2) {
                    self.current = cString(200) { PanelFwCurrent(Int32(self.index), $0, $1) }
                }
            }
            if phase == HUBD_FW_FAILED && intact == 0 { NSSound.beep() }
            busy = Int(PanelFwBlocked(Int32(index)))
        }
    }
}

struct FirmwareDialog: View {
    @StateObject var ui: FirmwareUI
    private let timer = Timer.publish(every: 0.25, on: .main, in: .common).autoconnect()

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(ui.intro)
                .multilineTextAlignment(.center)
                .frame(maxWidth: .infinity)
                .fixedSize(horizontal: false, vertical: true)
                .textSelection(.enabled)
                .padding(.bottom, 30)
            Text("Firmware file:")
            HStack(spacing: 12) {
                TextField("", text: Binding(get: { ui.path }, set: { ui.choose($0) }))
                    .disabled(ui.running)
                DialogButton("Browse...", enabled: !ui.running) { ui.browse() }
            }
            Text(ui.verdict).fixedSize(horizontal: false, vertical: true).textSelection(.enabled)
                .frame(minHeight: 34, alignment: .topLeading)
            Text(ui.current)
            ProgressView(value: ui.done, total: max(ui.total, 1))
            Text(ui.message).fixedSize(horizontal: false, vertical: true).frame(minHeight: 34, alignment: .topLeading)
            HStack {
                DialogButton("Update", isDefault: ui.canUpdate, enabled: ui.canUpdate) { ui.update() }
                Spacer()
                DialogButton("Close", enabled: !ui.running || ui.restarting) { WinDialog.close() }
            }
        }
        .padding(20)
        .frame(width: 600)
        .onReceive(timer) { _ in ui.tick() }
    }
}

extension WinDialog {
    static func firmware(_ i: Int, state: PanelState) {
        var d = PanelDev()
        guard PanelDevGet(Int32(i), &d) != 0 else { return }
        run("Update firmware", FirmwareDialog(ui: FirmwareUI(index: i, label: tupleString(d.label))))
        state.reload()
    }
}
