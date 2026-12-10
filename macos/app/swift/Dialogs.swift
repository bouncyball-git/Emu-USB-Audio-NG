// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// Dialogs.swift - the Windows panel's dialogs, drawn with the Mac's controls
// (docs/panel-layout.md, "Dialogs"): each is a titled window, modal over the
// panel as on Windows, with the same title, wording, fields and buttons.
//
//   Rename device      (emusbk_panel_devtab.c, RenameDevDlgProc)
//   Rename endpoint    (the same shape)
//   Add endpoint       (emusbk_panel_endpoints.c)
//   Endpoint settings
//   Output delay       (emusbk_panel_delay.c)
//   Notifications      (emusbk_panel_tray.c, NoticesDialog)

import SwiftUI
import AppKit

// =====================================================================
// The runner: a titled, closable window, modal over the panel
// =====================================================================

enum WinDialog {
    private final class Closer: NSObject, NSWindowDelegate {
        func windowShouldClose(_ w: NSWindow) -> Bool { !WinDialog.refuseClose }
        func windowWillClose(_ n: Notification) { NSApp.stopModal() }
    }
    /// While set, the top dialog's close box does nothing: a firmware flash
    /// that must not be left (the Windows dialog greys its Close).
    static var refuseClose = false
    private static var closers: [Closer] = []
    private static var windows: [NSWindow] = []

    /// Show `view` in a window titled `title` and wait until it closes.
    /// The window follows its content's size as it changes - unless
    /// `fixed`: sized once, from the content, before it shows. For a dialog
    /// whose size never changes, and that AppKit cannot settle otherwise:
    /// Endpoint settings, a handful of views, aborted the panel on every
    /// open (2026-12-08) - the window's frame and the hosting view's size
    /// went back and forth on the first display, and AppKit allows a window
    /// only as many layout passes as it has views ("more Update Constraints
    /// in Window passes than there are views in the window").
    static func run<V: View>(_ title: String, _ view: V, fixed: Bool = false) {
        let host = NSHostingController(rootView: view.monospacedDigit())   // tabular digits, as the main window
        host.sizingOptions = fixed ? [] : [.preferredContentSize]
        let w = NSWindow(contentViewController: host)
        w.title = title
        w.styleMask = [.titled, .closable]
        w.isReleasedWhenClosed = false
        if fixed { w.setContentSize(host.sizeThatFits(in: CGSize(width: 10_000, height: 10_000))) }
        let closer = Closer()
        w.delegate = closer
        closers.append(closer)
        windows.append(w)
        w.layoutIfNeeded()
        if let parent = NSApp.mainWindow ?? NSApp.windows.first(where: { $0.isVisible && !$0.isSheet }) {
            let f = parent.frame, s = w.frame.size
            w.setFrameOrigin(NSPoint(x: f.midX - s.width / 2, y: f.midY - s.height / 2 + f.height / 8))
        } else {
            w.center()
        }
        NSApp.runModal(for: w)
        w.orderOut(nil)
        windows.removeLast()
        closers.removeLast()
    }

    /// OK / Cancel / Close: ends the dialog that is on top.
    static func close() {
        windows.last?.close()
    }

    /// The front dialog's title changed in place: a new Vaux, once Apply
    /// made it, is "Edit Vaux" (Windows' SetWindowTextW).
    static func retitle(_ title: String) {
        windows.last?.title = title
    }
}

/// A text field that comes up focused with its text selected - what every
/// Windows dialog's name field does (EM_SETSEL 0, -1).
struct SelectedField: NSViewRepresentable {
    @Binding var text: String
    var width: CGFloat = 0
    var align: NSTextAlignment = .left

    func makeNSView(context: Context) -> NSTextField {
        let f = NSTextField(string: text)
        f.delegate = context.coordinator
        f.alignment = align
        f.lineBreakMode = .byClipping
        f.cell?.isScrollable = true
        DispatchQueue.main.async {
            f.window?.makeFirstResponder(f)
            f.selectText(nil)
        }
        return f
    }

    func updateNSView(_ f: NSTextField, context: Context) {
        if f.stringValue != text { f.stringValue = text }
    }

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    final class Coordinator: NSObject, NSTextFieldDelegate {
        let parent: SelectedField
        init(_ p: SelectedField) { parent = p }
        func controlTextDidChange(_ n: Notification) {
            guard let f = n.object as? NSTextField else { return }
            parent.text = f.stringValue
        }
    }
}

/// The buttons along a Windows dialog's bottom: optional ones at the left,
/// OK and Cancel (or Close) at the right, each the Windows width.
struct DialogButton: View {
    let title: String
    var isDefault = false
    var enabled = true
    let action: () -> Void

    init(_ title: String, isDefault: Bool = false, enabled: Bool = true, action: @escaping () -> Void) {
        self.title = title
        self.isDefault = isDefault
        self.enabled = enabled
        self.action = action
    }

    var body: some View {
        let b = Button(action: action) { Text(title).frame(minWidth: 72) }.disabled(!enabled)
        if isDefault { b.keyboardShortcut(.defaultAction) } else { b }
    }
}

// =====================================================================
// Rename device / Rename endpoint
// =====================================================================

struct RenameDialog: View {
    let fieldLabel: String
    let notes: [String]
    @StateObject private var box: TextBox
    let done: (String) -> Bool              // true = accepted, the dialog closes

    init(fieldLabel: String, notes: [String], initial: String, done: @escaping (String) -> Bool) {
        self.fieldLabel = fieldLabel
        self.notes = notes
        self.done = done
        _box = StateObject(wrappedValue: TextBox(initial))
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(fieldLabel)
            SelectedField(text: $box.text).frame(width: 420)
            ForEach(notes, id: \.self) { Text($0).fixedSize(horizontal: false, vertical: true).frame(width: 420, alignment: .leading) }
            HStack {
                Spacer()
                DialogButton("OK", isDefault: true) {
                    if done(box.text.trimmingCharacters(in: .whitespaces)) { WinDialog.close() }
                }
                DialogButton("Cancel") { WinDialog.close() }
            }
            .padding(.top, 8)
        }
        .padding(20)
    }
}

extension WinDialog {
    /// "Rename device": the panel's own name for the box (the Windows wording,
    /// with the Mac where it says Windows). Empty goes back to the box's name.
    static func renameDevice(_ i: Int, state: PanelState) {
        var d = PanelDev()
        guard PanelDevGet(Int32(i), &d) != 0 else { return }
        let own = tupleString(d.name)
        run("Rename device", RenameDialog(
            fieldLabel: "Name in this panel",
            notes: ["Shown only in this panel. The audio service, programs and macOS keep calling it \"\(own)\".",
                    "Leave it empty to go back to that name."],
            initial: tupleString(d.label)) { name in
                let rc = PanelDevRename(Int32(i), name)
                if rc != 0 { winAlert(String(cString: PanelNameRefusal(rc))); return false }
                state.reload()
                return true
            })
    }

    static func renameEndpoint(_ v: Int, state: PanelState) {
        // A Vaux is edited, not renamed: its dialog holds the name with
        // the Player (Windows: Edit endpoint on a Vaux's row or column).
        if PanelVirtIsVaux(Int32(v)) != 0 {
            let name = cString(160) { PanelVirtName(Int32(v), $0, $1) }
            run("Edit Vaux", VauxDialog(edit: name).environmentObject(state))
            return
        }
        run("Rename endpoint", RenameDialog(
            fieldLabel: "Endpoint name",
            notes: ["Routing and mixer settings follow the new name.",
                    "A program that chose this endpoint by its old name has to choose it again."],
            initial: cString(160) { PanelVirtName(Int32(v), $0, $1) }) { name in
                let rc = PanelVirtRename(Int32(v), name)
                if rc != 0 { winAlert(String(cString: PanelNameRefusal(rc))); return false }
                state.reload()
                return true
            })
    }
}

// =====================================================================
// Add endpoint
// =====================================================================

final class AddEndpointUI: ObservableObject {
    @Published var name: String
    @Published var count = "1"
    /// 0 = a virtual audio endpoint, 1 = a Vaux (Windows' ADD_KIND_VAUX).
    @Published var kind = 0 {
        didSet {
            guard kind != oldValue else { return }
            // A suggested name follows the type; a typed one stays.
            let was = oldValue == 1 ? cString(160) { PanelNetSuggest($0, $1) } : cString(160) { PanelVirtSuggest($0, $1) }
            if name == was { name = kind == 1 ? cString(160) { PanelNetSuggest($0, $1) } : cString(160) { PanelVirtSuggest($0, $1) } }
        }
    }
    init() { name = cString(160) { PanelVirtSuggest($0, $1) } }
}

/// The Windows "Add endpoint": Type, Endpoint name, Count "of N slots", what
/// the type is, and the names it will create. Two types on the Mac: a
/// virtual audio endpoint, and a Vaux - whose Player and endpoints come
/// next, in its own dialog (Windows: AddVirtualAction -> VauxDialog).
struct AddEndpointDialog: View {
    @EnvironmentObject var state: PanelState
    @StateObject private var ui = AddEndpointUI()

    private var count: Int { max(1, min(Int(ui.count) ?? 1, max(1, Int(PanelVirtFreeSlots())))) }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("Type")
            WinCombo(items: [.init(value: 0, title: "Virtual audio endpoint"),
                             .init(value: 1, title: "Vaux (outside audio)")], selection: $ui.kind, width: 260)
                .padding(.bottom, 10)
            HStack(alignment: .bottom, spacing: 12) {
                VStack(alignment: .leading, spacing: 6) {
                    Text("Endpoint name")
                    SelectedField(text: $ui.name).frame(width: 260)
                }
                if ui.kind == 0 {
                    VStack(alignment: .leading, spacing: 6) {
                        Text("Count")
                        HStack(spacing: 6) {
                            TextField("", text: $ui.count).frame(width: 50)
                            Text("of \(PanelVirtFreeSlots()) slots")
                        }
                    }
                }
            }
            if ui.kind == 0 {
                Text("Virtual audio: appears in every program's audio device list.").padding(.top, 6)
                Text(cString(400) { PanelVirtBatchPreview(ui.name, Int32(count), $0, $1) })
            } else {
                Text("Vaux: audio outside the suite - a device of this computer, a Netplay on another, or another computer's Vaux connecting here - both ways. Its far side is set next.")
                    .fixedSize(horizontal: false, vertical: true).padding(.top, 6)
            }
            HStack {
                Spacer()
                DialogButton("OK", isDefault: true) {
                    if ui.kind == 1 {
                        let n = ui.name.trimmingCharacters(in: .whitespaces)
                        let rc = PanelNetNameCheck(n, "")
                        if rc != 0 { winAlert(String(cString: PanelNameRefusal(rc))); return }
                        WinDialog.close()
                        DispatchQueue.main.async {
                            WinDialog.run("Add Vaux", VauxDialog(suggest: n).environmentObject(state))
                        }
                        return
                    }
                    let rc = PanelVirtAddBatch(ui.name.trimmingCharacters(in: .whitespaces), Int32(count))
                    if rc != 0 { winAlert(String(cString: PanelNameRefusal(rc))); return }
                    state.reload()
                    WinDialog.close()
                }
                DialogButton("Cancel") { WinDialog.close() }
            }
            .padding(.top, 14)
        }
        .padding(20)
        .frame(width: 460)
    }
}

// =====================================================================
// Endpoint settings
// =====================================================================

final class EndpointBox: ObservableObject {
    @Published var ms = 0
    @Published var force = false
}

struct EndpointSettingsDialog: View {
    let index: Int
    @StateObject private var box = EndpointBox()

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Grid(alignment: .leading, horizontalSpacing: 10, verticalSpacing: 10) {
                GridRow {
                    Text("Buffer size:")
                    WinCombo(items: [.init(value: 0, title: "Default")] + [1, 2, 4, 8, 16, 32, 64].map { .init(value: $0, title: "\($0) ms") },
                             selection: $box.ms, width: 180)
                }
                GridRow {
                    Color.clear.frame(width: 1, height: 1)
                    Toggle("Offer only this size to programs", isOn: $box.force).disabled(box.ms == 0)
                }
            }
            HStack {
                Spacer()
                DialogButton("OK", isDefault: true) {
                    PanelEndpointSettingsSet(Int32(index), Int32(box.ms), box.force ? 1 : 0)
                    WinDialog.close()
                }
                DialogButton("Cancel") { WinDialog.close() }
            }
            .padding(.top, 8)
        }
        .padding(20)
        .frame(width: 380)
        .onAppear {
            var ms: Int32 = 0, f: Int32 = 0
            PanelEndpointSettingsGet(Int32(index), &ms, &f)
            box.ms = Int(ms); box.force = f != 0
        }
    }
}

// =====================================================================
// Output delay (emusbk_panel_delay.c: the same figures, rules and words)
// =====================================================================

final class DelayUI: ObservableObject {
    let index: Int
    let label: String
    @Published var listener = false
    @Published var imperial = false
    @Published var delayText = ""
    @Published var distText = ""
    @Published var tempText = ""
    var us = 0, mm = 0, tempC10 = 200, tempOpen = 200
    var valueOk = true, tempOk = true

    init(index: Int, label: String) {
        self.index = index
        self.label = label
        var l: Int32 = 0, u = 0, m = 0
        _ = PanelDelayGet(Int32(index), &l, &u, &m)
        listener = l != 0; us = u; mm = m
        imperial = PanelDelayImperial() != 0
        tempC10 = Int(PanelDelayTempC10()); tempOpen = tempC10
        showAll()
    }

    private static let mmPerFt = 304.8
    var distUnit: String { imperial ? "ft" : "m" }
    var tempUnit: String { imperial ? "°F" : "°C" }
    var shownUs: Int { listener ? PanelDelayUsForMm(mm, Int32(tempC10)) : us }
    var shownMm: Int { listener ? mm : PanelDelayMmForUs(us, Int32(tempC10)) }
    var tempShown: Double { imperial ? Double(tempC10) / 10 * 9 / 5 + 32 : Double(tempC10) / 10 }

    func distNum(_ mm: Int) -> String {
        String(format: "%.2f", imperial ? Double(mm) / Self.mmPerFt : Double(mm) / 1000)
    }

    func showDelay() { delayText = String(format: "%.2f", Double(shownUs) / 1000) }
    func showDist()  { distText = distNum(shownMm) }
    func showTemp()  { tempText = String(format: "%.1f", tempShown); tempOk = true }
    func showAll()   { showTemp(); showDelay(); showDist(); valueOk = true }

    /// A field's number, or nil while it is unfinished ("", "-", ".").
    private func number(_ s: String) -> Double? {
        let t = s.trimmingCharacters(in: .whitespaces).replacingOccurrences(of: ",", with: ".")
        return Double(t)
    }

    func delayEdited(_ s: String) {
        delayText = s
        guard let v = number(s) else { valueOk = false; return }
        valueOk = true
        let ms = min(max(v, 0), Double(PanelDelayMaxUs()) / 1000)
        let u = Int(ms * 1000 + 0.5)
        if listener { mm = PanelDelayMmForUs(u, Int32(tempC10)) } else { us = u }
        showDist()
    }

    func distEdited(_ s: String) {
        distText = s
        guard let v = number(s) else { valueOk = false; return }
        valueOk = true
        let unit = imperial ? Self.mmPerFt : 1000
        let maxMm = Double(PanelDelayMmForUs(PanelDelayMaxUs(), Int32(tempC10)))
        let m = Int(min(max(v, 0) * unit, maxMm) + 0.5)
        if listener { mm = m } else { us = PanelDelayUsForMm(m, Int32(tempC10)) }
        showDelay()
    }

    func tempEdited(_ s: String) {
        tempText = s
        guard var v = number(s) else { tempOk = false; return }
        tempOk = true
        if imperial { v = (v - 32) * 5 / 9 }
        tempC10 = min(max(Int((v * 10).rounded()), -300), 500)
        // The canonical figure stays; the field derived from it moves.
        if valueOk { if listener { showDelay() } else { showDist() } }
    }

    func modeChanged(_ to: Bool) {
        // The numbers on screen stay; only their meaning changes.
        if to != listener && valueOk { if to { mm = shownMm } else { us = shownUs } }
        listener = to
    }

    func unitsChanged(_ imp: Bool) {
        imperial = imp
        if valueOk { showDist() }
        if tempOk { showTemp() }
    }

    func reset() {
        listener = false; us = 0; mm = 0; tempC10 = 200
        showAll()
    }

    var result: String {
        if !listener {
            return String(format: "The mixer's audio reaches this box %.2f ms later.", Double(us) / 1000)
        }
        var far: Int = 0
        let farName = cString(80) { buf, cap in
            var f = 0
            let n = PanelDelayFarthest(Int32(index), &f, buf, cap)
            far = n > 0 ? f : -1
        }
        let what = "Distance: from this box's speaker to the listener."
        if far < 0 {
            return what + " No other box is time-aligned yet: give each box its speaker's distance. "
                 + "The farthest plays without delay and the nearer ones wait for it."
        }
        if far <= mm {
            return what + " This is the farthest speaker: no delay. The nearer ones wait for it."
        }
        let wait = Double(PanelDelayUsForMm(far - mm, Int32(tempC10))) / 1000
        return what + " Farthest: \(farName) at \(distNum(far)) \(distUnit). This box, at \(distNum(mm)) \(distUnit), "
             + String(format: "waits %.2f ms (at %.1f %@).", wait, tempShown, tempUnit)
    }

    func store() -> Bool {
        guard valueOk, tempOk else { NSSound.beep(); return false }
        PanelDelaySetImperial(imperial ? 1 : 0)
        if tempC10 != tempOpen { PanelDelaySetTempC10(Int32(tempC10)) }
        PanelDelaySet(Int32(index), listener ? 1 : 0, us, mm)
        return true
    }
}

struct OutputDelayDialog: View {
    @EnvironmentObject var state: PanelState
    @StateObject var ui: DelayUI

    private func field(_ text: String, _ edit: @escaping (String) -> Void) -> some View {
        TextField("", text: Binding(get: { text }, set: edit))
            .multilineTextAlignment(.leading)
            .frame(width: 110)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Holds back the mixer's audio to \(ui.label) - for speakers at different distances or in other rooms.")
                .fixedSize(horizontal: false, vertical: true)
            Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 12) {
                GridRow {
                    radio("Time", !ui.listener) { ui.modeChanged(false) }
                    Text("Delay:")
                    field(ui.delayText) { ui.delayEdited($0) }
                    Text("ms")
                }
                GridRow {
                    radio("Time-align speakers", ui.listener) { ui.modeChanged(true) }
                    Text("Distance:")
                    field(ui.distText) { ui.distEdited($0) }
                    Text(ui.distUnit)
                }
            }
            Text(ui.result).fixedSize(horizontal: false, vertical: true).frame(minHeight: 34, alignment: .topLeading)
            WinGroup(title: "For every box") {
                HStack(spacing: 10) {
                    Text("Units:")
                    WinCombo(items: [.init(value: false, title: "Metric (m, °C)"), .init(value: true, title: "Imperial (ft, °F)")],
                             selection: Binding(get: { ui.imperial }, set: { ui.unitsChanged($0) }), width: 150)
                    Text("Room temperature:").padding(.leading, 12)
                    TextField("", text: Binding(get: { ui.tempText }, set: { ui.tempEdited($0) })).frame(width: 70)
                    Text(ui.tempUnit)
                    Spacer(minLength: 0)
                }
                .padding(.vertical, 6)
            }
            .frame(height: 70)
            HStack {
                DialogButton("Reset") { ui.reset() }
                Spacer()
                DialogButton("OK", isDefault: true) {
                    if ui.store() { state.reload(); WinDialog.close() }
                }
                DialogButton("Cancel") { WinDialog.close() }
            }
        }
        .padding(20)
        .frame(width: 560)
    }

    private func radio(_ title: String, _ on: Bool, _ pick: @escaping () -> Void) -> some View {
        Button(action: pick) {
            HStack(spacing: 6) {
                Image(systemName: on ? "largecircle.fill.circle" : "circle")
                    .foregroundStyle(on ? Color.accentColor : Color.secondary)
                Text(title)
            }
        }
        .buttonStyle(.plain)
        .frame(width: 190, alignment: .leading)
    }
}

extension WinDialog {
    static func outputDelay(_ i: Int, state: PanelState) {
        var d = PanelDev()
        guard PanelDevGet(Int32(i), &d) != 0 else { return }
        run("Output delay", OutputDelayDialog(ui: DelayUI(index: i, label: tupleString(d.label))).environmentObject(state))
    }
}

// =====================================================================
// Notifications (the Status tab's "Notifications...")
// =====================================================================

final class NoticesUI: ObservableObject {
    @Published var text = AttributedString()
    @Published var empty = true

    init() { load() }

    func load() {
        let raw = cString(20 * 400 * 3) { PanelNotices($0, $1) }
        let lines = raw.split(separator: "\n").map(String.init)
        empty = lines.isEmpty
        if empty {
            text = AttributedString("No notifications yet.\n\nEvery notification this panel shows is listed here, "
                                  + "newest first, and kept when the panel restarts.")
            return
        }
        let cal = Calendar.current
        let today = DateFormatter(), other = DateFormatter()
        today.dateFormat = "HH:mm:ss"
        other.dateFormat = "MMM d, HH:mm:ss"
        var out = AttributedString()
        for l in lines {
            let f = l.split(separator: "\t", maxSplits: 2, omittingEmptySubsequences: false).map(String.init)
            guard f.count == 3, let t = TimeInterval(f[0]) else { continue }
            let when = Date(timeIntervalSince1970: t)
            let stamp = cal.isDateInToday(when) ? today.string(from: when) : other.string(from: when)
            out += AttributedString("\(stamp)    \(f[1])\n\(f[2])\n\n")
        }
        text = out
    }
}

struct NotificationsDialog: View {
    @StateObject private var ui = NoticesUI()

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            ScrollView {
                Text(ui.text)
                    .textSelection(.enabled)
                    .frame(maxWidth: .infinity, alignment: .topLeading)
                    .padding(6)
            }
            .frame(height: 470)
            .background(Color(nsColor: .textBackgroundColor))
            .overlay(Rectangle().stroke(Color.secondary.opacity(0.4), lineWidth: 1))
            HStack {
                DialogButton("Clear", enabled: !ui.empty) { PanelNoticesClear(); ui.load() }
                Spacer()
                DialogButton("Close", isDefault: true) { WinDialog.close() }
            }
        }
        .padding(16)
        .frame(width: 720)
    }
}
