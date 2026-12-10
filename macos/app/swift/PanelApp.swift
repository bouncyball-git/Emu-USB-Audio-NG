// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// PanelApp.swift - emusbk-panel, the Mac control app (docs/macos-plan.md,
// step 5): a menu bar item and one window with the Linux app's three pages -
// Devices, Router, Status. It owns no hardware and no audio (emusbk-hubd
// does); it draws the shared model (panel_core.h) and writes settings back.

import SwiftUI
import AppKit
import UserNotifications

@main
struct PanelApp: App {
    @StateObject private var state = PanelState()

    init() {
        // TOOLTIPS AS SOON AS WINDOWS SHOWS THEM: half a second (Windows'
        // initial delay is the double-click time, 500 ms); AppKit's own is
        // well over a second, which read as tooltips that never come. This
        // app's defaults only - registered, so a value the user set stays.
        UserDefaults.standard.register(defaults: ["NSInitialToolTipDelay": 500])
        // --dump: everything the app would draw, as text, and exit - the
        // Linux app's probe: what a user can paste into a report, and the
        // model's answers checked with no screen (linux/app/main.cpp).
        if CommandLine.arguments.contains("--dump") { PanelDump(); exit(0) }
        if CommandLine.arguments.contains("--selftest") { exit(PanelSelfTest() ? 0 : 1) }
        // --snapshot-agg=<png>: the Aggregate devices dialog for the first
        // three devices, drawn off screen - its layout checked with no click.
        if let a = CommandLine.arguments.first(where: { $0.hasPrefix("--snapshot-agg=") }) {
            exit(AggDialogSnapshot(String(a.dropFirst(15))) ? 0 : 1)
        }
        // --snapshot-devices=<png>: the Devices page as it draws now, off screen.
        if let a = CommandLine.arguments.first(where: { $0.hasPrefix("--snapshot-devices=") }) {
            exit(DevicesSnapshot(String(a.dropFirst(19))) ? 0 : 1)
        }
        // --snapshot-vaux=<local|network|listen|listen-port|edit=NAME>:<png>:
        // the Vaux dialog - new, or a saved one as Edit opens it - (or its
        // port dialog) as it draws, off screen.
        if let a = CommandLine.arguments.first(where: { $0.hasPrefix("--snapshot-vaux=") }) {
            exit(VauxDialogSnapshot(String(a.dropFirst(16))) ? 0 : 1)
        }
        // --latcal=<device>: "Calibrate latency" without the dialog - the level
        // checked, then every row measured and printed; nothing saved.
        if let a = CommandLine.arguments.first(where: { $0.hasPrefix("--latcal=") }) {
            exit(LatCalCLI(Int(a.dropFirst(9)) ?? 0))
        }
    }

    var body: some Scene {
        // The Windows panel's window: its title, its shape (1120 x 730 at
        // 100 %), smaller - the text at its own size, only the window less
        // wide and less tall (PanelWindow).
        Window("Emusbk Control Panel", id: "main") {
            MainView()
                .environmentObject(state)
                .frame(minWidth: PanelWindow.size.width, minHeight: PanelWindow.size.height)
                .background(PanelWindow())
        }
        .defaultSize(PanelWindow.size)

        MenuBarExtra {
            MenuContent().environmentObject(state)
        } label: {
            // The Windows tray's icon (emusbk_icon.svg, in colour); faded while
            // the hub service does not answer.
            Image(nsImage: PanelIcon.menuBar(live: state.hubAnswers))
        }
        .menuBarExtraStyle(.menu)
    }
}

struct MenuContent: View {
    @EnvironmentObject var state: PanelState
    @Environment(\.openWindow) private var openWindow

    var body: some View {
        Text(state.summary)
        Divider()
        Button("Open E-MU USB…") {
            openWindow(id: "main")
            NSApp.activate(ignoringOtherApps: true)
        }
        .keyboardShortcut("o")
        Divider()
        Button("Quit") { NSApp.terminate(nil) }
            .keyboardShortcut("q")
    }
}

/// The Windows panel's frame (windows/panel/emusbk_panel.c, .rc): the five
/// tabs at the top left, the Presets combo and its three buttons at the top
/// right on every page, the page below. The Linux app follows the same
/// layout; the Mac draws it with its own controls.
struct MainView: View {
    @EnvironmentObject var state: PanelState

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(alignment: .center) {
                Picker("", selection: $state.tab) {
                    Text("Devices").tag(0)
                    Text("Router").tag(1)
                    Text("Mixer").tag(2)
                    Text("Status").tag(3)
                    Text("About").tag(4)
                }
                .pickerStyle(.segmented)
                .labelsHidden()
                .fixedSize()
                Spacer()
                PresetsBar()
            }
            Group {
                switch state.tab {
                case 1:  RouterView()
                case 2:  MixerView()
                case 3:  StatusView()
                case 4:  AboutView()
                default: DevicesView()
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .environment(\.winGroupFill, true)
        }
        .padding(14)
        // TABULAR DIGITS everywhere: the system font's digits are
        // proportional (a 1 narrower than a 2), so every changing number -
        // gains, peaks, latencies, the record time - moved what stood beside
        // it. Same font, same letters; every digit one width.
        .monospacedDigit()
    }
}

/// The main window's size, and its least: 960 wide - what the Mixer's bottom
/// row needs at the system font - and as tall as the Mixer's strips (their
/// fixed 300 pt fader travel and the controls under it) need, no more. A
/// window saved at another size comes back at this once.
struct PanelWindow: NSViewRepresentable {
    static let size = CGSize(width: 960, height: 582)

    func makeNSView(context: Context) -> NSView { Probe() }
    func updateNSView(_ v: NSView, context: Context) {}

    /// --tray (the login LaunchAgent's, usable by hand too): come up with
    /// only the menu bar item, as the Windows panel's --tray (its autostart
    /// Run entry) comes up with only the tray icon. SwiftUI opens a Window
    /// scene at launch whatever the app says; the first window is closed
    /// before it is drawn, and "Open E-MU USB…" makes it again.
    static var startHidden = CommandLine.arguments.contains("--tray")

    private final class Probe: NSView {
        private static let key = "PanelWindowSize3"
        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            if let w = window, PanelWindow.startHidden {
                PanelWindow.startHidden = false
                w.alphaValue = 0                    // never seen, even for the one pass
                DispatchQueue.main.async { w.close(); w.alphaValue = 1 }
                return
            }
            guard let w = window, !UserDefaults.standard.bool(forKey: Self.key) else { return }
            UserDefaults.standard.set(true, forKey: Self.key)
            DispatchQueue.main.async { w.setContentSize(PanelWindow.size) }
        }
    }
}

// ---- the app's state: the C model, refreshed --------------------------------

/// A C function that writes a UTF-8 string into a buffer, as a String.
func cString(_ cap: Int = 512, _ fill: (UnsafeMutablePointer<CChar>, Int32) -> Void) -> String {
    var buf = [CChar](repeating: 0, count: cap)
    buf.withUnsafeMutableBufferPointer { fill($0.baseAddress!, Int32(cap)) }
    return String(cString: buf)
}

/// A fixed char array inside an imported C struct (a tuple in Swift), as a String.
func tupleString<T>(_ t: T) -> String {
    var copy = t
    return withUnsafeBytes(of: &copy) { raw in
        String(cString: raw.bindMemory(to: CChar.self).baseAddress!)
    }
}

final class PanelState: ObservableObject {
    /// Bumped whenever the C model changed: views redraw from it.
    @Published var generation = 0
    /// The Status page's own counter: its text is live readings (PanelStatusSig).
    @Published var statusGeneration = 0
    private var shownSig: UInt32 = 0, statusSig: UInt32 = 0
    @Published var hubAnswers = false
    @Published var summary = "emusbk-hubd is not running"
    /// The page shown: --tab=devices|router|status at launch opens on it.
    @Published var tab = 0
    /// A device whose settings window should open (Router's "Open settings" on a box).
    @Published var openDevice: Int?

    private var statusTimer: Timer?
    private var rackTimer: Timer?
    // A MENU OPEN FREEZES THE PAGES (owner, 2026-12-01): every refresh redraws
    // the page under it, which rebuilds an open right-click menu - and AppKit
    // then closes and reopens its submenu twice a second ("Add to aggregate"
    // flapping). So nothing is republished while a menu tracks; what was
    // skipped is done once as it closes.
    private var menuOpen = false
    private var missedTick = false, missedReload = false

    init() {
        for a in CommandLine.arguments where a.hasPrefix("--tab=") {
            tab = ["devices": 0, "router": 1, "mixer": 2, "status": 3, "about": 4][String(a.dropFirst(6))] ?? 0
        }
        PanelInit()
        hubAnswers = PanelHubTick() != 0
        summary = cString(256) { PanelSummary($0, $1) }
        // The daemon pushes "changed" when a box or a virtual comes or goes.
        let me = Unmanaged.passUnretained(self).toOpaque()
        PanelOnChanged(DispatchQueue.main, { ctx in
            guard let ctx = ctx else { return }
            Unmanaged<PanelState>.fromOpaque(ctx).takeUnretainedValue().reload()
        }, me)
        // The status every 750 ms as on Windows (was the Linux app's 500), the rack every 2 s
        // (another app - or the settings file - may have changed it).
        // Common modes: a dialog (WinDialog, modal like the Windows panel's)
        // keeps the pages and its own live rows moving.
        NotificationCenter.default.addObserver(forName: NSMenu.didBeginTrackingNotification, object: nil,
                                               queue: .main) { [weak self] _ in self?.menuOpen = true }
        NotificationCenter.default.addObserver(forName: NSMenu.didEndTrackingNotification, object: nil,
                                               queue: .main) { [weak self] _ in
            guard let self = self else { return }
            self.menuOpen = false
            // After the menu's own action (which may change what is shown) has run.
            DispatchQueue.main.async {
                if self.missedReload { self.missedReload = false; self.missedTick = false; self.reload() }
                else if self.missedTick { self.missedTick = false; self.tick() }
            }
        }
        // 750 ms: the Windows panel's refresh (PANEL_REFRESH_PERIOD_MS).
        let st = Timer(timeInterval: 0.75, repeats: true) { [weak self] _ in self?.tick() }
        let rk = Timer(timeInterval: 2.0, repeats: true) { [weak self] _ in self?.reload(force: false); self?.notices() }
        RunLoop.main.add(st, forMode: .common)
        RunLoop.main.add(rk, forMode: .common)
        statusTimer = st
        rackTimer = rk
        // --dialog=settings|delay|rename|add|notices: open one of the Windows
        // panel's dialogs at launch (on the first device), for checking its look.
        // endpoint|vaux (with --virtual=<slot>): a virtual endpoint's settings,
        // or a Vaux's Edit Vaux - what a double-click on its name opens.
        for a in CommandLine.arguments where a.hasPrefix("--dialog=") {
            let which = String(a.dropFirst(9))
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
                guard let self = self else { return }
                switch which {
                case "settings": WinDialog.deviceSettings(0, state: self)
                case "delay":    WinDialog.outputDelay(0, state: self)
                case "rename":   WinDialog.renameDevice(0, state: self)
                case "add":      WinDialog.run("Add endpoint", AddEndpointDialog().environmentObject(self))
                case "notices":  WinDialog.run("Notifications", NotificationsDialog())
                case "endpoint", "vaux":
                    let v = CommandLine.arguments.first { $0.hasPrefix("--virtual=") }.flatMap { Int($0.dropFirst(10)) } ?? 0
                    if which == "vaux" { WinDialog.renameEndpoint(v, state: self) }
                    else { WinDialog.run("Endpoint settings", EndpointSettingsDialog(index: v), fixed: true) }
                case "firmware": WinDialog.firmware(Int(CommandLine.arguments.first { $0.hasPrefix("--device=") }
                                                         .flatMap { Int($0.dropFirst(9)) } ?? 0), state: self)
                case "calibrate": WinDialog.calibrate(Int(CommandLine.arguments.first { $0.hasPrefix("--device=") }
                                                          .flatMap { Int($0.dropFirst(9)) } ?? 0), state: self)
                default: break
                }
            }
        }
    }

    /// Poll every 750 ms (Windows'); REDRAW ONLY WHAT CHANGED (owner, 2026-12-01).
    /// The pages are drawn from the model and the hub's readings, which this
    /// reads cheaply; the redraw - every row, every Router cell, an open
    /// menu rebuilt - happens only when what they show moved. Windows does
    /// the same by rewriting only the list cells whose text changed.
    func tick(force: Bool = false) {
        if menuOpen { missedTick = true; return }
        let answers = PanelHubTick() != 0
        if answers != hubAnswers { hubAnswers = answers }
        let sum = cString(256) { PanelSummary($0, $1) }
        if sum != summary { summary = sum }
        // ...and what Core Audio says of each device: the latency columns, a
        // device appearing there after its row did.
        var sig = PanelShownSig()
        for i in 0..<Int(PanelDevCount()) {
            var d = PanelDev()
            guard PanelDevGet(Int32(i), &d) != 0, d.present != 0,
                  let t = CoreAudioLatency.totals(uid: tupleString(d.uid)) else { continue }
            sig = (sig ^ UInt32(truncatingIfNeeded: Int(t.in * 10) &* 31 &+ Int(t.out * 10))) &* 16777619
        }
        if force || sig != shownSig { shownSig = sig; generation &+= 1 }
        if tab == 3 {
            let ss = PanelStatusSig()
            if force || ss != statusSig { statusSig = ss; statusGeneration &+= 1 }
        }
    }

    /// The model read again (a change the panel made, or another app's).
    /// Always redraws: an action's result shows at once.
    func reload(force: Bool = true) {
        if menuOpen { missedReload = true; return }
        PanelReload()
        tick(force: force)
    }

    // ---- notices: the Windows tray's balloons, as macOS notifications -------
    // What the hub leaves (a host refused, a route's silent pair, an aggregate's
    // clock...) and what the model did (capture routes dropped): taken every
    // 2 s, as the Windows panel looks, kept in Notifications... and shown.
    func notices() {
        var title = [CChar](repeating: 0, count: 128), text = [CChar](repeating: 0, count: 1024)
        while PanelNoticeTake(&title, 128, &text, 1024) != 0 {
            Notify.show(String(cString: title), String(cString: text))
        }
        // A Vaux that cannot reach its Player: once per outage (Windows'
        // VauxOutageTick, on the same pass).
        if PanelNetOutageTake(&text, 1024) != 0 {
            PanelNoticeRecord("Vaux", text)
            Notify.show("Vaux", String(cString: text))
        }
    }
}

enum Notify {
    private final class Front: NSObject, UNUserNotificationCenterDelegate {
        // Shown even while the panel is the front app, as a balloon is.
        func userNotificationCenter(_ c: UNUserNotificationCenter, willPresent n: UNNotification,
                                    withCompletionHandler done: @escaping (UNNotificationPresentationOptions) -> Void) {
            done([.banner, .list])
        }
    }
    private static let front = Front()
    private static var asked = false

    static func show(_ title: String, _ text: String) {
        let c = UNUserNotificationCenter.current()
        if !asked {
            asked = true
            c.delegate = front
            c.requestAuthorization(options: [.alert]) { _, _ in }
        }
        let n = UNMutableNotificationContent()
        n.title = title
        n.body = text
        c.add(UNNotificationRequest(identifier: UUID().uuidString, content: n, trigger: nil))
    }
}

func PanelDump() {
    PanelInit()
    _ = PanelHubTick()                      // the daemon's boxes: running, client, dropouts
    PanelReload()
    print(cString(256) { PanelSummary($0, $1) })
    print("devices (\(PanelDevCount()))")
    for i in 0..<Int(PanelDevCount()) {
        var d = PanelDev()
        guard PanelDevGet(Int32(i), &d) != 0 else { continue }
        print("  \(tupleString(d.name))  \(tupleString(d.key))  \(tupleString(d.state))  \(d.rate) Hz  "
            + "\(d.buffer) frames  \(d.channels) ch  \(d.urbs) URBs  \(d.request_ms) ms requests  "
            + "poll \(d.poll_us) us\(d.poll_forced != 0 ? " (forced)" : "")  firmware \(tupleString(d.firmware))  "
            + "controls hp=\(d.has_hp) clock=\(d.has_clock) spdif=\(d.has_spdif) limit=\(d.has_limit) 4ch=\(d.has_4ch)")
        print("    Core Audio: \(CoreAudioLatency.text(uid: tupleString(d.uid)))")
        print("    status \(tupleString(d.status)), in use by \(tupleString(d.in_use)), dropouts \(d.dropouts)")
    }
    print("virtuals (\(PanelVirtCount())): " + (0..<Int(PanelVirtCount())).map { i in cString(160) { PanelVirtName(Int32(i), $0, $1) } }.joined(separator: ", "))
    print("suggested next: \(cString(160) { PanelVirtSuggest($0, $1) })   bus rate \(PanelBusRate()) Hz")
    let rows = Int(PanelMatrixRows()), cols = Int(PanelMatrixCols())
    print("matrix \(rows) x \(cols), routed cells:")
    for r in 0..<rows {
        for c in 0..<cols {
            let f = PanelMatrixCell(Int32(r), Int32(c))
            guard f & Int32(PANEL_CELL_ROUTED) != 0 else { continue }
            print("  \(cString(160) { PanelMatrixRowName(Int32(r), $0, $1) }) -> "
                + "\(cString(160) { PanelMatrixColName(Int32(c), $0, $1) })"
                + (f & Int32(PANEL_CELL_HELD) != 0 ? "  (held: rate clash)" : ""))
        }
    }
    var counts = [0, 0, 0, 0]
    for r in 0..<rows { for c in 0..<cols {
        let f = PanelMatrixCell(Int32(r), Int32(c))
        if f & Int32(PANEL_CELL_ABSENT) != 0 { counts[0] += 1 } else if f & Int32(PANEL_CELL_FORBIDDEN) != 0 { counts[1] += 1 }
        else if f & Int32(PANEL_CELL_CYCLE) != 0 { counts[2] += 1 } else { counts[3] += 1 }
    } }
    print("cells: \(counts[3]) open, \(counts[1]) forbidden, \(counts[2]) would loop, \(counts[0]) absent")
    print("")
    print(cString(16384) { PanelStatusText($0, $1) })
}

/// --selftest: what the buttons do, through the same calls, checked against
/// the model and the daemon - add a virtual, route it into the mixer by a
/// matrix click, unroute, remove it, move the bus rate and back. Leaves the
/// store as it found it. The window's own wiring (clicks to cells) is not
/// in it: that needs a person.
func PanelSelfTest() -> Bool {
    var ok = true
    func check(_ c: Bool, _ what: String) { print((c ? "  ok    " : "  FAIL  ") + what); if !c { ok = false } }
    func names() -> [String] { (0..<Int(PanelVirtCount())).map { i in cString(160) { PanelVirtName(Int32(i), $0, $1) } } }
    func rowIndex(_ n: String) -> Int? { (0..<Int(PanelMatrixRows())).first { r in cString(160) { PanelMatrixRowName(Int32(r), $0, $1) } == n } }
    func colIndex(_ n: String) -> Int? { (0..<Int(PanelMatrixCols())).first { c in cString(160) { PanelMatrixColName(Int32(c), $0, $1) } == n } }
    func caDevice(_ uid: String) -> Bool { CoreAudioLatency.device(uid: uid) != nil }
    func waitFor(_ secs: Double, _ cond: () -> Bool) -> Bool {
        let end = Date().addingTimeInterval(secs)
        while Date() < end { if cond() { return true }; Thread.sleep(forTimeInterval: 0.2) }
        return cond()
    }

    PanelInit()
    check(PanelHubTick() != 0, "the daemon answers")
    // Output delay: the shared model's store, read back and cleared (a box
    // that had one keeps it).
    if PanelDevCount() > 0 {
        var l: Int32 = 0, u = 0, m = 0
        if PanelDelayGet(0, &l, &u, &m) == 0 {
            PanelDelaySet(0, 0, 12_500, 0)
            var l2: Int32 = 0, u2 = 0, m2 = 0, d = PanelDev()
            _ = PanelDelayGet(0, &l2, &u2, &m2)
            _ = PanelDevGet(0, &d)
            check(l2 == 0 && u2 == 12_500 && d.out_delay_us == 12_500, "output delay 12.5 ms stored and applied")
            PanelDelaySet(0, 0, 0, 0)
            check(PanelDelayGet(0, &l2, &u2, &m2) == 0, "output delay 0 = no setting")
        }
        let mm = PanelDelayMmForUs(10_000, 200)
        check(abs(mm - 3434) <= 2, "10 ms is \(mm) mm of sound at 20 C")
    }
    // Notifications: a notice recorded is listed first, worded as given.
    do {
        let before = cString(20 * 400 * 3) { PanelNotices($0, $1) }
        PanelNoticeRecord("Self-test", "a notice from the panel's self-test")
        let after = cString(20 * 400 * 3) { PanelNotices($0, $1) }
        let first = after.split(separator: "\n").first.map(String.init) ?? ""
        check(first.hasSuffix("\tSelf-test\ta notice from the panel's self-test"), "a notice is recorded (\(first.prefix(60)))")
        if before.isEmpty { PanelNoticesClear() }
    }
    let name = "PanelSelfTest"
    let refused = PanelVirtAdd("Mixer" + "Out")
    check(refused > 0, "a reserved name is refused (\(String(cString: PanelNameRefusal(refused))))")
    check(PanelVirtAdd(name) == 0, "add \(name)")
    check(names().contains(name), "it is in the model's list")
    check(waitFor(5) { caDevice("emusbk~virtual~" + name) }, "Core Audio has the device")

    if let r = rowIndex(name), let c = colIndex("Mixer") {
        PanelMatrixClick(Int32(r), Int32(c))
        PanelReload()
        check(PanelMatrixCell(Int32(r), Int32(c)) & Int32(PANEL_CELL_ROUTED) != 0, "a click routes \(name) -> Mixer")
        PanelMatrixClick(Int32(r), Int32(c))
        PanelReload()
        check(PanelMatrixCell(Int32(r), Int32(c)) & Int32(PANEL_CELL_ROUTED) == 0, "a second click unroutes it")
    } else {
        check(false, "\(name) has a row and the mixer a column")
    }

    let rate = Int(PanelBusRate())
    let other = rate == 96000 ? 48000 : 96000
    PanelBusRateSet(Int32(other))
    check(Int(PanelBusRate()) == other, "bus rate set to \(other) Hz")
    check(waitFor(5) { PanelHubTick() != 0 && hubBusRate() == other }, "the hub runs the bus at \(other) Hz")
    PanelBusRateSet(Int32(rate))
    check(Int(PanelBusRate()) == rate, "bus rate back to \(rate) Hz")

    // The Devices page: Apply with the settings as they are (nothing moves),
    // then Restart - the box comes back on what it had.
    if PanelDevCount() > 0 {
        var d = PanelDev()
        _ = PanelDevGet(0, &d)
        check(PanelDevApply(0, &d) != 0, "apply \(tupleString(d.name))'s settings unchanged")
        _ = PanelHubTick()
        var after = PanelDev()
        _ = PanelDevGet(0, &after)
        check(after.rate == d.rate && after.buffer == d.buffer && after.urbs == d.urbs
              && after.request_ms == d.request_ms && after.settings_stale == 0, "nothing changed, nothing stale")
        if after.running != 0 && after.idle == 0 {
            check(PanelDevRestart(0) == 0, "restart \(tupleString(d.name))")
        } else {
            check(PanelDevRestart(0) == 0, "restart \(tupleString(d.name)) (idle: its settings reloaded)")
        }
    }

    // The Mixer page: a strip's fader and the master, through the block and
    // the store, then put back.
    check(PanelMixReady() != 0, "the hub's mixer block is mapped")
    var strips = [PanelStrip](repeating: PanelStrip(), count: 64)
    let ns = Int(PanelMixStrips(&strips, 64))
    if ns > 0 {
        let s = strips[0], was = s.gain_cdb
        PanelMixSet(s.index, Int32(PANEL_F_GAIN), -1234, 1)
        var again = [PanelStrip](repeating: PanelStrip(), count: 64)
        _ = PanelMixStrips(&again, 64)
        check(again.first { $0.index == s.index }?.gain_cdb == -1234, "\(tupleString(s.name)): fader to -12.34 dB in the block")
        check(settingsHas("[Mixer/Strips/\(tupleString(s.name))]", "GainCentiDb = \(UInt32(bitPattern: -1234))"), "...and in the store")
        PanelMixSet(s.index, Int32(PANEL_F_GAIN), was, 1)
    } else {
        print("  --    no mixer members (route something into Mixer to test a strip)")
    }
    var m = PanelMaster()
    _ = PanelMixMaster(&m)
    let mg = m.gain_cdb, msel = PanelMixSelected()
    PanelMixSet(-1, Int32(PANEL_F_DIM), 1, 1)
    _ = PanelMixMaster(&m)
    check(m.dim == 1 && m.gain_cdb == -2000, "master dim: fader parked at -20 dB")
    PanelMixSet(-1, Int32(PANEL_F_DIM), 0, 1)
    _ = PanelMixMaster(&m)
    check(m.dim == 0 && m.gain_cdb == mg, "undim: back to \(mg) cdB")
    PanelMixSelect(msel == 0 ? 1 : 0)
    check(PanelMixSelected() == (msel == 0 ? 1 : 0), "the master shown switches mix")
    PanelMixSelect(msel)

    // The recorder: a second of the mix to a file. It records the bus, so
    // only a running bus has anything to give it.
    _ = PanelHubTick()
    let busRuns = PanelBusRunning() != 0
    let base = NSTemporaryDirectory() + "panel-selftest.wav"
    check(PanelRecArm(base, 0) == 0, "recorder armed")
    check(PanelRecStart() == 0, "recording")
    Thread.sleep(forTimeInterval: 1.2)
    var r = PanelRec()
    _ = PanelRecGet(&r)
    check(r.state == 2, "the recorder is recording")
    PanelRecStop()
    let file = tupleString(r.path)
    let size = (try? FileManager.default.attributesOfItem(atPath: file)[.size] as? Int) ?? 0
    if busRuns {
        check(r.frames > 0 && size > 1000, "it wrote the mix: \(r.frames) frames, \(size) bytes")
    } else {
        print("  --    the mix is not running (no destination), so the take is empty (\(size) bytes, the header)")
    }
    PanelRecUnarm()
    try? FileManager.default.removeItem(atPath: file)

    // Presets: save, list, load, delete.
    let pname = "Panel selftest"
    check(PanelPresetSave(pname) != 0, "preset saved")
    check(cString(16384) { PanelPresetList($0, $1) }.components(separatedBy: "\n").contains(pname), "it is listed")
    let loaded = PanelPresetLoad(pname, { t, _ in print("        (the loader asks: \(t.map { String(cString: $0) } ?? "")) -> yes"); return 1 },
                                         { t, w in print("        (the loader says\(w != 0 ? " WARNING" : ""): \(t.map { String(cString: $0) } ?? ""))") })
    check(loaded != 0, "it loads back")
    check(PanelPresetDelete(pname) != 0, "deleted")

    if let i = names().firstIndex(of: name) { PanelVirtRemove(Int32(i)) }
    check(!names().contains(name), "remove \(name)")
    check(waitFor(5) { !caDevice("emusbk~virtual~" + name) }, "Core Audio no longer has it")
    print(ok ? "selftest passed" : "selftest FAILED")
    return ok
}

/// The bus rate the daemon reports (its status), for the selftest.
func hubBusRate() -> Int {
    let s = cString(16384) { PanelStatusText($0, $1) }
    for line in s.split(separator: "\n") where line.trimmingCharacters(in: .whitespaces).hasPrefix("Rate ") {
        return Int(line.split(separator: " ").compactMap { Int($0) }.first ?? 0)
    }
    return 0
}

/// A line under a section of the settings file, for the selftest.
func settingsHas(_ section: String, _ line: String) -> Bool {
    let path = NSHomeDirectory() + "/Library/Application Support/emusbk/settings.ini"
    guard let text = try? String(contentsOfFile: path, encoding: .utf8) else { return false }
    var inside = false
    for l in text.components(separatedBy: "\n") {
        if l.hasPrefix("[") { inside = (l == section) ; continue }
        if inside && l.trimmingCharacters(in: .whitespaces) == line { return true }
    }
    return false
}

/// The project icon - the Windows panel's (windows/panel/emusbk_icon.svg),
/// carried in the bundle as the SVG and drawn at whatever size is asked.
enum PanelIcon {
    static let svg: NSImage? = Bundle.main.url(forResource: "emusbk_icon", withExtension: "svg")
        .flatMap { NSImage(contentsOf: $0) }
    private static var cache: [Bool: NSImage] = [:]

    /// The menu bar item: the icon in black and white like every other one
    /// there - a TEMPLATE image, which macOS tints for the light or dark bar
    /// and for the highlight. The rounded square solid, the wave cut out of
    /// it: the SVG's own wave (its six Beziers, emusbk_icon.svg), drawn as
    /// vectors so it is sharp at any scale - a little wider than the square
    /// icon (20 x 16 pt, the wave stretched with it) and with a heavier line
    /// than the SVG's, which at 16 pt is under a point and reads thin in the
    /// bar. Faded while the hub service does not answer.
    static let barSize = NSSize(width: 20, height: 16)
    static let barLine: CGFloat = 1.4          // the SVG's 14/256 at 16 pt is 0.875

    static func menuBar(live: Bool) -> NSImage {
        if let i = cache[live] { return i }
        let img = NSImage(size: barSize, flipped: true) { r in
            let box = NSBezierPath(roundedRect: r.insetBy(dx: 0.25, dy: 0.25),
                                   xRadius: 45.0 / 256 * r.height, yRadius: 45.0 / 256 * r.height)
            NSColor.black.withAlphaComponent(live ? 1 : 0.4).setFill()
            box.fill()
            NSGraphicsContext.current?.compositingOperation = .clear
            let w = wave(in: r)
            w.lineWidth = barLine
            w.lineCapStyle = .round
            w.lineJoinStyle = .round
            w.stroke()
            return true
        }
        img.isTemplate = true
        cache[live] = img
        return img
    }

    /// emusbk_icon.svg's wave (one and a half periods, centred at 128.6,
    /// 128.9 of 256), scaled to `r`: its width with r's width, its height
    /// with r's height.
    private static func wave(in r: NSRect) -> NSBezierPath {
        let sx = r.width / 256, sy = r.height / 256
        func pt(_ x: CGFloat, _ y: CGFloat) -> NSPoint {
            NSPoint(x: r.midX + (x - 128.6) * sx, y: r.midY + (y - 128.9) * sy)
        }
        let segs: [[CGFloat]] = [
            [52.4, 144.114, 65.204, 174.858, 73.887, 174.858], [82.57, 174.858, 95.374, 144.114, 101.265, 128.919],
            [107.156, 113.724, 119.96, 82.98, 128.643, 82.98], [137.326, 82.98, 150.13, 113.724, 156.021, 128.919],
            [161.912, 144.114, 174.716, 174.858, 183.399, 174.858], [192.082, 174.858, 204.886, 144.114, 210.777, 128.919],
        ]
        let p = NSBezierPath()
        p.move(to: pt(46.509, 128.919))
        for c in segs { p.curve(to: pt(c[4], c[5]), controlPoint1: pt(c[0], c[1]), controlPoint2: pt(c[2], c[3])) }
        return p
    }
}

func LatCalCLI(_ dev: Int) -> Int32 {
    PanelInit()
    _ = PanelHubTick()
    PanelReload()
    let rc = PanelLatCalStart(Int32(dev))
    guard rc == 0 else { print("could not start: \(rc)"); return 1 }
    var s = PanelLatCal()
    var levelSeen = 0
    var last = ""
    while true {
        Thread.sleep(forTimeInterval: 0.5)
        PanelLatCalGet(&s)
        let msg = tupleString(s.message)
        switch Int(s.phase) {
        case Int(PANEL_LATCAL_LEVEL):
            let db = Double(s.level_db10) / 10
            print(String(format: "level: Input 1 %.1f dBFS", db))
            levelSeen += 1
            if levelSeen >= 4 {
                if db >= Double(PANEL_LATCAL_LEVEL_LO_DB) && db <= Double(PANEL_LATCAL_LEVEL_HI_DB) { _ = PanelLatCalProceed() }
                else { print("level out of range: cancelled"); PanelLatCalCancel() }
            }
        case Int(PANEL_LATCAL_MEASURING):
            let line = "measuring row \(s.cur_row + 1) of \(s.n_rows)"
            if line != last { print(line); last = line }
        default:
            print(msg)
            let rows = withUnsafeBytes(of: &s.rows) { Array($0.bindMemory(to: PanelLatCalRow.self).prefix(Int(s.n_rows))) }
            for r in rows {
                print(String(format: "  %6.1f kHz  %@ poll  %@  measured %4ld fr  in use %4ld fr  change %+ld  corr %.3f  spread %ld  lags %ld %ld %ld",
                             Double(r.rate_hz) / 1000, r.alts_1ms != 0 ? "1 ms  " : "0.5 ms",
                             r.state == PANEL_LATCAL_ROW_OK ? "ok    " : "FAILED", r.residual, r.residual_used,
                             r.residual - r.residual_used, Double(r.corr_milli) / 1000, r.spread, r.lags.0, r.lags.1, r.lags.2))
            }
            // The worker puts the box's rate and poll back after it reports.
            Thread.sleep(forTimeInterval: 3)
            return s.phase == PANEL_LATCAL_DONE ? 0 : 1
        }
    }
}
