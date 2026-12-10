// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// DeviceSettings.swift - a box's settings: the Windows "Emusbk ASIO Settings"
// page (windows/panel/emusbk_settings_page.cpp / .rc) - its title, its two
// tabs (the box, About), its four groups in one column (I/O, Clock, USB
// engine, Info), each row's label, control and the checkbox beside it, and
// Apply / OK / Cancel. A control this model has not got stays, greyed, as
// on Windows.
//
// Mac differences: the Info latencies are Core Audio's (latency + safety
// offset + the device's buffer); "USB request" (UsbRequestMs, the Mac's
// CPU / latency trade) is one more row in USB engine; Dropouts are the
// daemon's engines' URB errors since the box was added. About describes the Core Audio plug-in, where
// Windows describes the ASIO DLL.

import SwiftUI
import AppKit
import Combine

final class DeviceFormUI: ObservableObject {
    let index: Int
    /// An AGGREGATE's page (Windows SettingsPage::BindAsAggregate): the same
    /// page bound to the aggregate's own settings, no box controls, OK fanning
    /// the values out to every member. nil = a box's.
    let agg: Int?
    @Published var dev: PanelDev
    @Published var dirty = false
    @Published var manual = false             // "Manual": pick the rate while the box streams
    @Published var tick = 0
    var opened: PanelDev                      // what Apply compares with (and Cancel leaves)

    init(_ i: Int, aggregate: Bool = false) {
        index = i
        agg = aggregate ? i : nil
        var d = PanelDev()
        if aggregate { _ = PanelAggSettingsGet(Int32(i), &d) } else { _ = PanelDevGet(Int32(i), &d) }
        dev = d
        opened = d
    }

    var live: PanelDev {
        _ = tick
        var d = PanelDev()
        if let a = agg { _ = PanelAggSettingsGet(Int32(a), &d) } else { _ = PanelDevGet(Int32(index), &d) }
        return d
    }

    /// A binding into the form that marks it changed (Apply lights up).
    func bind<T: Equatable>(_ kp: WritableKeyPath<PanelDev, T>) -> Binding<T> {
        Binding(get: { self.dev[keyPath: kp] },
                set: { v in
                    guard self.dev[keyPath: kp] != v else { return }
                    self.dev[keyPath: kp] = v
                    self.dirty = true
                })
    }

    func flag(_ kp: WritableKeyPath<PanelDev, Int32>) -> Binding<Bool> {
        Binding(get: { self.dev[keyPath: kp] != 0 },
                set: { v in
                    guard (self.dev[keyPath: kp] != 0) != v else { return }
                    self.dev[keyPath: kp] = v ? 1 : 0
                    self.dirty = true
                })
    }

    var bufferChoices: [Int] {
        var c = [Int32](repeating: 0, count: 8)
        let n = Int(PanelBufferChoices(dev.rate, &c, 8))
        var list = c.prefix(n).map { Int($0) }
        if !list.contains(Int(dev.buffer)) && dev.buffer > 0 { list.append(Int(dev.buffer)); list.sort() }
        return list
    }

    /// The rate changed: the buffer keeps its place in the list (the same
    /// milliseconds at the new rate), as the Windows page does.
    func rateChanged(from old: Int32) {
        var c = [Int32](repeating: 0, count: 8)
        let n = Int(PanelBufferChoices(old, &c, 8))
        guard let at = c.prefix(n).firstIndex(of: dev.buffer) else { return }
        var d = [Int32](repeating: 0, count: 8)
        let m = Int(PanelBufferChoices(dev.rate, &d, 8))
        if at < m { dev.buffer = d[at] }
    }

    /// Store the form; restart the box when an engine setting changed (the
    /// Mac's counterpart of the Windows host re-initialising). A message, or nil.
    func apply() -> String? {
        if let a = agg {
            // The aggregate's store, then every member's (the fan-out). The
            // hub rebuilds its members on the new URB depth or poll, hubd the
            // device on the new rate - no box restart from here.
            guard PanelAggSettingsApply(Int32(a), &dev) != 0 else { return "The settings could not be saved." }
            opened = dev
            dirty = false
            return nil
        }
        let restart = dev.rate != opened.rate || dev.buffer != opened.buffer || dev.urbs != opened.urbs
            || dev.poll_us != opened.poll_us || dev.channels != opened.channels || dev.request_ms != opened.request_ms
        guard PanelDevApply(Int32(index), &dev) != 0 else { return "The settings could not be saved." }
        opened = dev
        dirty = false
        if restart && live.running != 0 {
            let rc = PanelDevRestart(Int32(index))
            if rc == -2 { return "The box is busy: one of its directions is with the hub. It takes the new settings when that ends." }
        }
        return nil
    }
}

private let kUrbChoices: [(Int, String)] = [(2, "2 ms - low latency, risky"), (4, "4 ms - tight"),
                                            (8, "8 ms - balanced, default"), (16, "16 ms - safe"),
                                            (32, "32 ms - very safe")]

struct DeviceSettingsDialog: View {
    @EnvironmentObject var state: PanelState
    @StateObject var ui: DeviceFormUI
    private let timer = Timer.publish(every: 0.5, on: .main, in: .common).autoconnect()

    private let labelW: CGFloat = 112
    private let comboW: CGFloat = 178

    var body: some View {
        let live = ui.live
        VStack(spacing: 12) {
            TabView {
                page(live).tabItem { Text(tupleString(live.label)) }
                about(live).tabItem { Text("About") }
            }
            .frame(width: 430)
            HStack {
                Spacer()
                DialogButton("Apply", enabled: ui.dirty) { if let m = ui.apply() { winAlert(m) }; state.reload() }
                    .help(Tip.apply)
                DialogButton("OK", isDefault: true) {
                    if ui.dirty, let m = ui.apply() { winAlert(m) }
                    state.reload()
                    WinDialog.close()
                }
                .help(Tip.ok)
                DialogButton("Cancel") { WinDialog.close() }.help(Tip.cancel)
            }
        }
        .padding(14)
        .onReceive(timer) { _ in
            ui.tick &+= 1
            // "Manual" means something only while the box streams.
            if ui.manual && tupleString(ui.live.status) != "Streaming" { ui.manual = false }
        }
    }

    // ---- the box's tab ---------------------------------------------------

    private func label(_ t: String, _ on: Bool, _ tip: String = "") -> some View {
        Text(t).frame(width: labelW, alignment: .leading).foregroundStyle(on ? .primary : .secondary).help(tip)
    }

    private func page(_ live: PanelDev) -> some View {
        let d = ui.dev
        let streaming = tupleString(live.status) == "Streaming"
        let rateLocked = streaming && !ui.manual
        let fam = tupleString(d.name)
        let chTip = ui.agg != nil ? Tip.aggChannels : Tip.channels
        let clockTip = ui.agg != nil ? Tip.aggClock : Tip.clock
        return VStack(alignment: .leading, spacing: 10) {
            WinGroup(title: "I/O") {
                Grid(alignment: .leading, horizontalSpacing: 8, verticalSpacing: 8) {
                    GridRow {
                        label("Channels:", d.has_4ch != 0, chTip)
                        // An aggregate's channels are its membership, two per box - read-only.
                        WinCombo(items: ui.agg != nil
                                    ? [.init(value: d.channels, title: "\(d.channels) in / \(d.channels) out")]
                                    : [.init(value: Int32(2), title: "2 in / 2 out")]
                                      + (d.has_4ch != 0 || d.channels == 4
                                         ? [.init(value: Int32(4), title: "\(d.in_ch_4) in / 4 out", enabled: d.rate <= 96000)] : []),
                                 selection: ui.bind(\.channels), width: comboW)
                            .disabled(d.has_4ch == 0)
                            .help(chTip)
                        Toggle("Soft Limit", isOn: ui.flag(\.soft_limit)).disabled(d.has_limit == 0)
                            .help(Tip.softLimit(d.has_limit != 0, fam))
                    }
                    GridRow {
                        label("Buffer size:", true, Tip.bufferLabel)
                        WinCombo(items: ui.bufferChoices.map { f in
                                    .init(value: Int32(f), title: String(format: "%d (%.2f ms)", f, Double(f) * 1000 / Double(max(d.rate, 1)))) },
                                 selection: ui.bind(\.buffer), width: comboW)
                            .help(Tip.buffer)
                        // Windows' ASIO driver offers DAWs only this size. Core Audio
                        // sets every program's buffer itself - a driver has no say
                        // (the HAL owns the buffer-size range) - so on the Mac it is
                        // greyed, never a box that does nothing.
                        Toggle("Force", isOn: ui.flag(\.force_buffer)).disabled(true)
                            .help(Tip.force)
                    }
                    GridRow {
                        label("Headphones:", d.has_hp != 0 && d.channels == 4, Tip.headphones(d.has_hp != 0, fam))
                        WinCombo(items: [.init(value: Int32(0), title: "Main Out 1/2"), .init(value: Int32(1), title: "Aux 3/4")],
                                 selection: ui.bind(\.hp_source), width: comboW)
                            .disabled(d.has_hp == 0 || d.channels != 4)
                            .help(Tip.headphones(d.has_hp != 0, fam))
                    }
                }
            }
            WinGroup(title: "Clock") {
                Grid(alignment: .leading, horizontalSpacing: 8, verticalSpacing: 8) {
                    GridRow {
                        label("Sample rate:", !rateLocked, Tip.rate)
                        WinCombo(items: (0..<Int(PanelBusRateCount())).map { k -> WinCombo<Int32>.Item in
                                    let r = PanelBusRateAt(Int32(k)); return .init(value: r, title: "\(r) Hz") },
                                 selection: Binding(get: { rateLocked ? live.rate : ui.dev.rate }, set: { v in
                            let old = ui.dev.rate
                            guard v != old else { return }
                            ui.dev.rate = v
                            ui.rateChanged(from: old)
                            ui.dirty = true
                        }), width: comboW)
                            .disabled(rateLocked)
                            .help(Tip.rate)
                        Toggle("Manual", isOn: $ui.manual).disabled(!streaming)
                            .help(Tip.rateManual)
                    }
                    GridRow {
                        label("Clock source:", d.has_clock != 0, clockTip)
                        WinCombo(items: [.init(value: Int32(0), title: "Internal"), .init(value: Int32(1), title: "External")],
                                 selection: Binding(get: { ui.dev.clock_source }, set: { v in
                            // External needs a signal at the input: selecting it without
                            // one is a one-way door on this hardware.
                            if v == 1 && !(tupleString(live.spdif).first?.isNumber ?? false) {
                                winAlert("External needs a signal at the S/PDIF input, and there is none now.")
                                return
                            }
                            if v != ui.dev.clock_source { ui.dev.clock_source = v; ui.dirty = true }
                        }), width: comboW)
                            .disabled(d.has_clock == 0)
                            .help(clockTip)
                    }
                    GridRow {
                        Color.clear.frame(width: 1, height: 1)
                        Toggle("Auto-sync rate", isOn: ui.flag(\.auto_sync)).disabled(d.has_clock == 0)
                            .help(Tip.autoSync)
                            .gridCellAnchor(.leading)
                    }
                    GridRow {
                        label("S/PDIF format:", d.has_spdif != 0 && d.channels == 4, Tip.spdifFormat(d.has_spdif != 0, fam))
                        WinCombo(items: [.init(value: Int32(0), title: "S/PDIF"), .init(value: Int32(1), title: "AES PRO")],
                                 selection: ui.bind(\.spdif_format), width: comboW)
                            .disabled(d.has_spdif == 0 || d.channels != 4)
                            .help(Tip.spdifFormat(d.has_spdif != 0, fam))
                    }
                }
            }
            WinGroup(title: "USB engine") {
                Grid(alignment: .leading, horizontalSpacing: 8, verticalSpacing: 8) {
                    GridRow {
                        label("USB poll:", d.poll_forced == 0, Tip.poll)
                        Picker("", selection: ui.bind(\.poll_us)) {
                            Text("0.5 ms").tag(Int32(500))
                            Text("1 ms").tag(Int32(1000))
                        }
                        .pickerStyle(.radioGroup).horizontalRadioGroupLayout().labelsHidden()
                        .disabled(d.poll_forced != 0)
                        .help(d.poll_forced != 0 ? tupleString(d.poll_note) + "\n\n" + Tip.poll : Tip.poll)
                        .gridCellColumns(2).gridCellAnchor(.leading)
                    }
                    GridRow {
                        label("URB depth:", true, Tip.urbLabel)
                        WinCombo(items: kUrbChoices.map { .init(value: Int32($0.0), title: $0.1) }
                                 + (kUrbChoices.contains(where: { $0.0 == Int(d.urbs) }) ? [] : [.init(value: d.urbs, title: "\(d.urbs) ms")]),
                                 selection: ui.bind(\.urbs), width: 290)
                            .help(Tip.urb)
                            .gridCellColumns(2).gridCellAnchor(.leading)
                    }
                    GridRow {
                        label("USB request:", true, Tip.request)
                        WinCombo(items: [.init(value: Int32(1), title: "1 ms - lowest latency"),
                                         .init(value: Int32(2), title: "2 ms - a third less CPU"),
                                         .init(value: Int32(4), title: "4 ms - half the CPU")],
                                 selection: ui.bind(\.request_ms), width: 290)
                            .gridCellColumns(2).gridCellAnchor(.leading)
                        .help(Tip.request)
                    }
                }
            }
            WinGroup(title: "Info") {
                let f = CoreAudioLatency.frames(uid: tupleString(live.uid))
                Grid(alignment: .leading, horizontalSpacing: 8, verticalSpacing: 6) {
                    GridRow { label("Output latency:", true, Tip.outLatency); Text(f.out) }
                    GridRow { label("Input latency:", true, Tip.inLatency); Text(f.in) }
                    GridRow { label("Status:", true, Tip.status); Text(tupleString(live.status)) }
                    GridRow { label("Dropouts:", true, Tip.dropouts); Text(live.dropouts < 0 ? "-" : "\(live.dropouts)") }
                    GridRow { label("S/PDIF:", true, Tip.spdifStatus); Text(tupleString(live.spdif)).help(Tip.spdifStatus) }
                }
            }
        }
        .padding(10)
        .fixedSize(horizontal: false, vertical: true)
    }

    // ---- About (the Windows page's About tab, for the Mac's plug-in) ------

    private func about(_ live: PanelDev) -> some View {
        let bundle = "/Library/Audio/Plug-Ins/HAL/emusbk.driver"
        let plist = NSDictionary(contentsOfFile: bundle + "/Contents/Info.plist")
        let exe = bundle + "/Contents/MacOS/emusbk"
        let date: String = {
            guard let a = try? FileManager.default.attributesOfItem(atPath: exe),
                  let d = a[.modificationDate] as? Date else { return "-" }
            let f = DateFormatter(); f.dateFormat = "yyyy-MM-dd"
            return f.string(from: d)
        }()
        let fw = ui.agg != nil ? "-" : tupleString(live.firmware)
        return VStack(alignment: .leading, spacing: 14) {
            Grid(alignment: .topLeading, horizontalSpacing: 10, verticalSpacing: 8) {
                GridRow { Text("Driver:"); Text("Emusbk Core Audio") }
                GridRow { Text("Version:"); Text(plist?["CFBundleShortVersionString"] as? String ?? "(not installed)") }
                GridRow { Text("Date:"); Text(date) }
                GridRow { Text("Bundle ID:"); Text(plist?["CFBundleIdentifier"] as? String ?? "-") }
                GridRow { Text("Module:"); Text(bundle).fixedSize(horizontal: false, vertical: true) }
                GridRow { Text(" "); Text(" ") }
                // An aggregate is several boxes: no one family, no one firmware;
                // each member has its own About.
                GridRow { Text("Device:"); Text(ui.agg != nil ? "(aggregate)" : tupleString(live.name)) }
                GridRow { Text("Firmware:")
                    Text(fw.isEmpty ? (state.hubAnswers ? "(not read yet)" : "unknown - hub service not running") : fw) }
            }
            Text("Core Audio driver for the E-mu USB family (0202 / 0404 / 0204 / Tracker Pre USB).")
                .fixedSize(horizontal: false, vertical: true)
            Spacer()
        }
        .padding(16)
        .frame(maxWidth: .infinity, alignment: .leading)
    }
}

extension WinDialog {
    static func deviceSettings(_ i: Int, state: PanelState) {
        // A MEMBER'S SETTINGS ARE ITS AGGREGATE'S (Windows DevOpenSettings):
        // everything its page would edit is decided by the aggregate and
        // written to every member together.
        let a = Int(PanelDevAggregate(Int32(i)))
        if a >= 0 { aggregateSettings(a, state: state); return }
        run("Emusbk Settings", DeviceSettingsDialog(ui: DeviceFormUI(i)).environmentObject(state))
    }

    /// The aggregate's page: the device page bound to the aggregate.
    static func aggregateSettings(_ a: Int, state: PanelState) {
        run("Emusbk Settings", DeviceSettingsDialog(ui: DeviceFormUI(a, aggregate: true)).environmentObject(state))
    }
}
