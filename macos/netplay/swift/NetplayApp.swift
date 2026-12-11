// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// NetplayApp.swift - the Netplay's program on the Mac (owner, 2026-12-06;
// windows/netplayd/emusbk_netplayd_tray.c, ported): an item in the menu bar
// and its menu, the allowed computers, the port, "Start at login" and the
// log. The session side (macos/netplayd/emusbk_netplayd.c) runs on threads
// of its own; this is the main thread.
//
//   emusbk-netplayd [--port N] [--drop PERCENT]
//
// --port overrides the stored port for this run (tests); --drop throws
// away that share of the audio packets on arrival, the session's loss
// test switch - never a setting.
//
//   emusbk-netplayd --quit               every Netplay of this user quits
//   emusbk-netplayd --autostart on|off   this copy starts at login, or not
//
// The installer's: it leaves at once. Exit 0 = done. "off" removes the
// login item only where it starts this copy.
//
// A LEFT click opens the panel (NetplayPanel.swift): the state, each
// stream's format and device, stereo meters, the two strips.
// The menu (the RIGHT click, or Control-click):
//   <what it is doing>                  (greyed: a line of state)
//   Allow 192.168.1.20                  (an address refused in the last 10 min)
//   Allowed computers...
//   Port...
//   Start at login                      (checked while the login item exists)
//   Open log
//   Quit
// An address that is refused is told in a notification, once per 10
// minutes; clicking it opens Allowed computers with that address typed in.

import AppKit
import AVFoundation
import SwiftUI
import UserNotifications

let kTitle = "emusbk Netplay"

/// The session's refusal, from its thread: to the main queue.
private func OnRefused(_ ctx: UnsafeMutableRawPointer?, _ ip: EmuNetU32) {
    DispatchQueue.main.async { Netplay.shared.refused(ip) }
}

func ipText(_ ip: EmuNetU32) -> String {
    var b = [CChar](repeating: 0, count: 24)
    NpFormatIp(ip, &b, b.count)
    return String(cString: b)
}

func netText(_ n: NpNet) -> String {
    var e = n
    var b = [CChar](repeating: 0, count: 24)
    NpFormatNet(&e, &b, b.count)
    return String(cString: b)
}

func parseNet(_ s: String) -> NpNet? {
    var e = NpNet()
    return NpParseNet(s, &e) != 0 ? e : nil
}

func npLog(_ s: String) { NpLogLine(s) }

@main
final class Netplay: NSObject, NSApplicationDelegate, NSMenuDelegate, UNUserNotificationCenterDelegate {
    static let shared = Netplay()

    private(set) var port: UInt32 = UInt32(EMUNET_DEFAULT_PORT)
    private(set) var listening = false
    private var stuck = false                   // a thread would not stop: never listen again
    private var drop: UInt32 = 0
    private var portLock: Int32 = -1             // this port's lock (one Netplay per port)
    private(set) var logPath = ""
    private var item: NSStatusItem!
    private var timer: Timer?
    private var tip = ""
    private var menuIps: [EmuNetU32] = []
    /// The dialog that is open: the item brings it forward instead of a menu.
    var dialog: NSWindow?
    private var notificationsOk = false
    private var sigterm: DispatchSourceSignal?

    static func main() {
        let args = Array(CommandLine.arguments.dropFirst())
        // The installer's two jobs, done by the program so it stays the one
        // writer of its settings, and then it leaves (no item, no log).
        if args == ["--quit"] { exit(QuitOthers()) }
        if args.count == 2 && args[0] == "--autostart" && (args[1] == "on" || args[1] == "off") {
            let exe = Bundle.main.executablePath ?? CommandLine.arguments[0]
            if args[1] == "on" { exit(NpCfgSetRunAtLogon(1, exe) != 0 ? 0 : 1) }
            // Only where it starts THIS copy: an uninstall must not take away
            // one that starts another.
            exit(NpCfgRunAtLogonIs(exe) == 0 || NpCfgSetRunAtLogon(0, nil) != 0 ? 0 : 1)
        }
        // --snapshot=<panel|allowed|port>:<png>: the panel (with a stream
        // and levels made up) or a dialog, drawn off screen - its layout
        // checked with no click.
        if let a = args.first(where: { $0.hasPrefix("--snapshot=") }) {
            exit(NetplaySnapshot(String(a.dropFirst(11))) ? 0 : 1)
        }
        let app = NSApplication.shared
        app.delegate = shared
        app.setActivationPolicy(.accessory)
        app.run()
    }

    /// --quit: every other Netplay of this user is asked to quit, and waited
    /// for, 10 s at most. 0 = none is left running.
    private static func QuitOthers() -> Int32 {
        let me = ProcessInfo.processInfo.processIdentifier
        let others = NSRunningApplication.runningApplications(withBundleIdentifier: "com.emusbk.netplay")
            .filter { $0.processIdentifier != me }
        others.forEach { $0.terminate() }
        let until = Date().addingTimeInterval(10)
        while Date() < until && others.contains(where: { !$0.isTerminated }) {
            RunLoop.current.run(until: Date().addingTimeInterval(0.1))
        }
        return others.contains(where: { !$0.isTerminated }) ? 1 : 0
    }

    func applicationDidFinishLaunching(_ n: Notification) {
        var argPort: UInt32 = 0
        var args = Array(CommandLine.arguments.dropFirst())
        while !args.isEmpty {
            let a = args.removeFirst()
            if a == "--port", let v = args.first.flatMap({ UInt32($0) }) { argPort = v; args.removeFirst() }
            else if a == "--drop", let v = args.first.flatMap({ UInt32($0) }) { drop = v; args.removeFirst() }
            else if a.hasPrefix("-psn_") || a == "-NSDocumentRevisionsDebugMode" { continue }   // launchd's and Finder's
            else {
                alert("Usage: emusbk-netplayd [--port N] [--drop PERCENT]\n       emusbk-netplayd --quit | --autostart on|off")
                exit(2)
            }
        }
        port = argPort >= 1 && argPort <= 65535 ? argPort : UInt32(NpCfgPort())

        // One Netplay per port: a second start (by hand, beside Start at
        // login) says so and leaves.
        if NpPortLock(port, &portLock) == 0 {
            alert("The Netplay is already running: its item is in the menu bar.")
            exit(0)
        }

        LogStart()
        npLog("\(kTitle) \(EMUSBK_NETPLAYD_VERSION_STR)")
        NpInit()
        // The microphone asked for now, while someone is here to answer -
        // not first when a hub opens an input, hours later (an input is
        // refused until it is allowed: NpCaCaptureOpen).
        if AVCaptureDevice.authorizationStatus(for: .audio) == .notDetermined {
            AVCaptureDevice.requestAccess(for: .audio) { _ in }
        }
        var list = [NpNet](repeating: NpNet(), count: Int(NP_ALLOWED_MAX))
        let n = Int(NpCfgLoadAllowed(&list, NP_ALLOWED_MAX))
        allowedApply(Array(list.prefix(n)))      // read only: a start writes no setting
        for w in [NP_STRIP_OUT, NP_STRIP_IN] {   // the two strips, as they were left
            var c = NpStripCfg()
            NpCfgStrip(w, &c)
            NpStripSet(w, &c)
        }

        let un = UNUserNotificationCenter.current()
        un.delegate = self
        un.requestAuthorization(options: [.alert, .sound]) { ok, _ in
            DispatchQueue.main.async { self.notificationsOk = ok }
        }

        item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let b = item.button {
            b.image = NetplayIcon.menuBar(live: true)
            b.target = self
            b.action = #selector(clicked(_:))
            b.sendAction(on: [.leftMouseUp, .rightMouseUp])
        }

        // A moment's retry: a Netplay just quit may still be letting go of it.
        listening = NpServerStart(EmuNetU16(port), 3000, drop, OnRefused, nil) == 0
        tipUpdate()
        if !listening {
            notify("Port \(port) is in use - another program, or another Netplay, holds it. "
                   + "Choose another port from this item's menu.")
        }
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in self?.tipUpdate() }

        // SIGTERM (kill, a launchd stop) quits as the menu's Quit does: the
        // streams stopped, the port let go, the log's last line written.
        signal(SIGTERM, SIG_IGN)
        let term = DispatchSource.makeSignalSource(signal: SIGTERM, queue: .main)
        term.setEventHandler { NSApp.terminate(nil) }
        term.resume()
        sigterm = term
    }

    func applicationWillTerminate(_ n: Notification) {
        NetplayPanel.shared.close()
        // A thread that would not stop still uses the network: the process's
        // exit ends it.
        if !stuck && NpServerStop() != 0 { NpServerShutdown() }
        npLog("quit")
        NpPortUnlock(portLock)
    }

    // ---- the log ---------------------------------------------------------
    // ~/Library/Logs/emusbk Netplay/netplay.log, where Console finds it; past
    // 1 MB the old one is kept once, as netplay.old.log.
    private func LogStart() {
        let dir = NSHomeDirectory() + "/Library/Logs/emusbk Netplay"
        try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        logPath = dir + "/netplay.log"
        if let a = try? FileManager.default.attributesOfItem(atPath: logPath),
           let size = a[.size] as? NSNumber, size.intValue > 1024 * 1024 {
            _ = rename(logPath, dir + "/netplay.old.log")
        }
        NpLogOpen(logPath)
    }

    // ---- what it is doing -------------------------------------------------

    /// One line: the menu's first, the tooltip's second, the panel's first.
    func stateText() -> String {
        if !listening { return "Not listening: port \(port) is in use" }
        var s = NpState()
        NpStateGet(&s)
        if s.active == 0 { return "Listening on port \(port), idle" }
        let ip = ipText(s.peer)
        if s.out_on != 0 && s.in_on != 0 { return "Playing from \(ip), and sending to it" }
        if s.out_on != 0 { return "Playing from \(ip)" }
        if s.in_on != 0 { return "Sending to \(ip)" }
        return "Connected: \(ip)"
    }

    private func tipUpdate() {
        let t = "\(kTitle)\n\(stateText())"
        guard t != tip else { return }
        tip = t
        item?.button?.toolTip = t
        item?.button?.image = NetplayIcon.menuBar(live: listening)
    }

    // ---- messages ----------------------------------------------------------
    // Windows' balloons: a notification while macOS lets the app post them,
    // else an alert (a message the user must see, e.g. a port in use).

    func notify(_ text: String, allow ip: EmuNetU32 = 0) {
        guard notificationsOk else {
            if ip == 0 { alert(text) }          // a refusal is in the menu anyway
            return
        }
        let c = UNMutableNotificationContent()
        c.title = kTitle
        c.body = text
        if ip != 0 { c.userInfo = ["ip": Int(ip)] }
        UNUserNotificationCenter.current().add(UNNotificationRequest(identifier: UUID().uuidString, content: c, trigger: nil))
    }

    func alert(_ text: String) {
        NSApp.activate(ignoringOtherApps: true)
        let a = NSAlert()
        a.messageText = kTitle
        a.informativeText = text
        a.runModal()
    }

    func userNotificationCenter(_ c: UNUserNotificationCenter, willPresent n: UNNotification,
                                withCompletionHandler done: @escaping (UNNotificationPresentationOptions) -> Void) {
        done([.banner, .list])
    }

    /// A click on "<address> wants to connect": Allowed computers, the
    /// address typed in.
    func userNotificationCenter(_ c: UNUserNotificationCenter, didReceive r: UNNotificationResponse,
                                withCompletionHandler done: @escaping () -> Void) {
        let ip = (r.notification.request.content.userInfo["ip"] as? Int).map { EmuNetU32($0) } ?? 0
        DispatchQueue.main.async {
            if let d = self.dialog { self.front(d) } else if ip != 0 { self.openAllowed(prefill: ip) }
        }
        done()
    }

    func refused(_ ip: EmuNetU32) {
        notify("\(ipText(ip)) wants to connect, and is not on the allowed list. Click here, or use "
               + "this item's menu, to allow it.", allow: ip)
    }

    // ---- the allowed list ----------------------------------------------------

    /// Hand `list` to the session side, and log it.
    func allowedApply(_ list: [NpNet]) {
        var l = list
        NpAllowedSet(&l, Int32(l.count))
        if l.isEmpty { npLog("allowed: this computer only") }
        for e in l { npLog("allowed: \(netText(e))") }
    }

    /// A list the user changed: stored, then applied (applied even when it
    /// cannot be stored - it holds for this run). true = stored.
    @discardableResult
    func allowedCommit(_ list: [NpNet]) -> Bool {
        var l = list
        let saved = NpCfgSaveAllowed(&l, Int32(l.count)) != 0
        if !saved { notify("The allowed list could not be saved; it holds until the Netplay stops.") }
        allowedApply(list)
        return saved
    }

    func allowedNow() -> [NpNet] {
        var list = [NpNet](repeating: NpNet(), count: Int(NP_ALLOWED_MAX))
        let n = Int(NpAllowedGet(&list, NP_ALLOWED_MAX))
        return Array(list.prefix(n))
    }

    /// "Allow <address>" from the menu: added as it is, at once.
    private func allowOne(_ ip: EmuNetU32) {
        var list = allowedNow()
        if list.count >= Int(NP_ALLOWED_MAX) {
            notify("The allowed list is full (\(NP_ALLOWED_MAX) entries): remove one in Allowed computers first.")
            return
        }
        list.append(NpNet(ip: ip, mask: 0xFFFF_FFFF))
        if allowedCommit(list) {
            notify("\(ipText(ip)) may connect now. Its Vaux connects on its next try, within seconds.")
        }
    }

    // ---- the port ------------------------------------------------------------

    /// Move to `p` in place: the session ends, the threads stop and start
    /// again on it. A port another Netplay holds, or one that is in use,
    /// leaves the Netplay where it was. The same port again: a retry of a
    /// port that was in use. nil = listening on `p`; else why not.
    func listenOn(_ p: UInt32) -> String? {
        let stuckWhy = "The Netplay could not stop its streams: quit it and start it again."
        if stuck { return stuckWhy }
        var lock: Int32 = -1
        if p != port {                          // portLock already holds the same port's
            if NpPortLock(p, &lock) == 0 { return "Another Netplay listens on port \(p)." }
        }
        if NpServerStop() == 0 {
            // A thread that would not stop keeps its sockets: listening again
            // in this run could hand them to two threads.
            NpPortUnlock(lock)
            stuck = true
            listening = false
            tipUpdate()
            return stuckWhy
        }
        if NpServerStart(EmuNetU16(p), 0, drop, OnRefused, nil) == 0 {
            if lock >= 0 {
                NpPortUnlock(portLock)
                portLock = lock
            }
            port = p
            listening = true
            tipUpdate()
            return nil
        }
        NpPortUnlock(lock)
        listening = p != port && NpServerStart(EmuNetU16(port), 0, drop, OnRefused, nil) == 0
        tipUpdate()
        if p == port { return "Port \(p) is still in use: the Netplay is not listening." }
        if listening { return "Port \(p) is in use: the Netplay stays on port \(port)." }
        return "Port \(p) is in use, and so is \(port): the Netplay is not listening."
    }

    // ---- the item, the menu ---------------------------------------------------

    @objc private func clicked(_ sender: Any?) {
        let e = NSApp.currentEvent
        let right = e?.type == .rightMouseUp || e?.modifierFlags.contains(.control) == true
        // A dialog that is open keeps the user, for the menu and the panel alike.
        if let d = dialog { front(d); return }
        if right { showMenu() } else { NetplayPanel.shared.toggle(under: item) }
    }

    private func showMenu() {
        NetplayPanel.shared.close()
        let m = NSMenu()
        m.autoenablesItems = false
        m.delegate = self
        let state = NSMenuItem(title: stateText(), action: nil, keyEquivalent: "")
        state.isEnabled = false
        m.addItem(state)
        m.addItem(.separator())
        var ips = [EmuNetU32](repeating: 0, count: 4)
        let n = Int(NpRefusedGet(&ips, 4))
        menuIps = Array(ips.prefix(n))
        for (i, ip) in menuIps.enumerated() {
            let a = NSMenuItem(title: "Allow \(ipText(ip))", action: #selector(allowFromMenu(_:)), keyEquivalent: "")
            a.target = self
            a.tag = i
            m.addItem(a)
        }
        if n > 0 { m.addItem(.separator()) }
        add(m, "Allowed computers…", #selector(menuAllowed))
        add(m, "Port…", #selector(menuPort))
        add(m, "Start at login", #selector(menuAutostart)).state = NpCfgRunAtLogon() != 0 ? .on : .off
        add(m, "Open log", #selector(menuLog)).isEnabled = !logPath.isEmpty
        m.addItem(.separator())
        add(m, "Quit", #selector(menuQuit))
        // Shown from the item, as its own menu; taken off again once it
        // closes, so the next left click opens the panel.
        item.menu = m
        item.button?.performClick(nil)
    }

    func menuDidClose(_ menu: NSMenu) {
        item.menu = nil
    }

    @discardableResult
    private func add(_ m: NSMenu, _ title: String, _ sel: Selector) -> NSMenuItem {
        let i = NSMenuItem(title: title, action: sel, keyEquivalent: "")
        i.target = self
        m.addItem(i)
        return i
    }

    @objc private func allowFromMenu(_ s: NSMenuItem) {
        // Only an address the menu showed.
        if s.tag >= 0 && s.tag < menuIps.count { allowOne(menuIps[s.tag]) }
    }
    @objc private func menuAllowed() { openAllowed(prefill: 0) }
    @objc private func menuPort() { openPort() }
    @objc private func menuAutostart() {
        let on = NpCfgRunAtLogon() == 0
        let exe = Bundle.main.executablePath ?? CommandLine.arguments[0]
        if NpCfgSetRunAtLogon(on ? 1 : 0, exe) == 0 { notify("Start at login could not be changed.") }
    }
    @objc private func menuLog() { NSWorkspace.shared.open(URL(fileURLWithPath: logPath)) }
    @objc private func menuQuit() { NSApp.terminate(nil) }

    // ---- the dialogs ------------------------------------------------------------

    func front(_ w: NSWindow) {
        NSApp.activate(ignoringOtherApps: true)
        w.makeKeyAndOrderFront(nil)
    }

    func openAllowed(prefill: EmuNetU32) {
        if let d = dialog { front(d); return }
        show(AllowedDialog(ui: AllowedUI(prefill: prefill)), "Allowed computers")
    }

    func openPort() {
        if let d = dialog { front(d); return }
        show(PortDialog(ui: PortUI()), "Port")
    }

    private func show<V: View>(_ v: V, _ title: String) {
        let w = NSWindow(contentRect: .zero, styleMask: [.titled, .closable], backing: .buffered, defer: false)
        w.title = "\(kTitle) - \(title)"
        w.contentViewController = NSHostingController(rootView: v)
        w.isReleasedWhenClosed = false
        w.center()
        NotificationCenter.default.addObserver(forName: NSWindow.willCloseNotification, object: w, queue: .main) { [weak self] _ in
            if self?.dialog === w { self?.dialog = nil }
        }
        dialog = w
        front(w)
    }

    /// The open dialog closes (OK, Cancel).
    func closeDialog() { dialog?.close() }
}

/// The Netplay's icon: the project's (windows/panel/emusbk_icon.svg) in
/// AMBER (windows/netplayd/emusbk_netplayd_icon.svg, owner 2026-12-06), so
/// its item is told from the E-MU USB panel's at a glance - drawn in colour
/// as the Windows tray draws it, the square's gradient and the wave cut out.
/// Faded while it is not listening.
enum NetplayIcon {
    private static var cache: [Bool: NSImage] = [:]

    static func menuBar(live: Bool) -> NSImage {
        if let i = cache[live] { return i }
        let size = NSSize(width: 18, height: 16)
        let img = NSImage(size: size, flipped: true) { r in
            let sq = NSRect(x: (r.width - r.height) / 2, y: 0, width: r.height, height: r.height).insetBy(dx: 0.25, dy: 0.25)
            let box = NSBezierPath(roundedRect: sq, xRadius: 45.0 / 256 * sq.height, yRadius: 45.0 / 256 * sq.height)
            NSGraphicsContext.current?.saveGraphicsState()
            box.addClip()
            NSGradient(starting: NSColor(rgb: 0x7A3410), ending: NSColor(rgb: 0xD47A1E))?
                .draw(in: sq, angle: 45)
            NSGraphicsContext.current?.restoreGraphicsState()
            NSColor(rgb: 0xF2F5F7).setStroke()
            let w = wave(in: sq)
            w.lineWidth = 1.4
            w.lineCapStyle = .round
            w.lineJoinStyle = .round
            w.stroke()
            return true
        }
        let out: NSImage
        if live {
            out = img
        } else {
            out = NSImage(size: size, flipped: false) { r in
                img.draw(in: r, from: .zero, operation: .sourceOver, fraction: 0.4)
                return true
            }
        }
        cache[live] = out
        return out
    }

    /// emusbk_icon.svg's wave (one and a half periods, centred at 128.6,
    /// 128.9 of 256), scaled to `r`.
    static func wave(in r: NSRect) -> NSBezierPath {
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

    /// The icon for the panel's heading, 20 pt.
    static func heading() -> NSImage {
        NSImage(size: NSSize(width: 20, height: 20), flipped: true) { r in
            let box = NSBezierPath(roundedRect: r, xRadius: 45.0 / 256 * r.height, yRadius: 45.0 / 256 * r.height)
            NSGraphicsContext.current?.saveGraphicsState()
            box.addClip()
            NSGradient(starting: NSColor(rgb: 0x7A3410), ending: NSColor(rgb: 0xD47A1E))?.draw(in: r, angle: 45)
            NSGraphicsContext.current?.restoreGraphicsState()
            NSColor(rgb: 0xF2F5F7).setStroke()
            let w = wave(in: r)
            w.lineWidth = 1.6
            w.lineCapStyle = .round
            w.stroke()
            return true
        }
    }
}

extension NSColor {
    convenience init(rgb: UInt32) {
        self.init(srgbRed: CGFloat((rgb >> 16) & 255) / 255, green: CGFloat((rgb >> 8) & 255) / 255,
                  blue: CGFloat(rgb & 255) / 255, alpha: 1)
    }
}

extension Color {
    init(rgb: UInt32) { self.init(nsColor: NSColor(rgb: rgb)) }
}

@MainActor func NetplaySnapshot(_ arg: String) -> Bool {
    _ = NSApplication.shared
    NpInit()
    let parts = arg.split(separator: ":", maxSplits: 1).map(String.init)
    guard parts.count == 2 else { return false }
    let view: AnyView
    switch parts[0] {
    case "allowed":
        let ui = AllowedUI(prefill: 0xC0A80A0B)
        ui.list = ["192.168.1.20", "192.168.10.0/24"]
        view = AnyView(AllowedDialog(ui: ui))
    case "port":
        view = AnyView(PortDialog(ui: PortUI()))
    default:
        let m = PanelModel()
        m.load()
        m.line = "Playing from 192.168.10.1, and sending to it"
        m.st.active = 1
        m.st.out_on = 1; m.st.out_rate = 48000; m.st.out_bits = 24; m.st.out_dev_rate = 48000
        m.st.in_on = parts[0] != "panel-out" ? 1 : 0
        m.st.in_rate = 44100; m.st.in_bits = 16; m.st.in_dev_rate = 48000
        withUnsafeMutableBytes(of: &m.st.out_name) { b in
            let s = Array("Mac mini Speakers".utf8)
            for (i, c) in s.enumerated() where i < b.count - 1 { b[i] = c }
        }
        withUnsafeMutableBytes(of: &m.st.in_name) { b in
            let s = Array("Tracker Pre".utf8)
            for (i, c) in s.enumerated() where i < b.count - 1 { b[i] = c }
        }
        m.meters[0][0].display_db = -14; m.meters[0][0].hold_db = -9
        m.meters[0][1].display_db = -4; m.meters[0][1].hold_db = -2.5
        m.meters[1][0].display_db = -30; m.meters[1][0].hold_db = -24
        m.meters[1][1].display_db = 1; m.meters[1][1].hold_db = 1.5
        m.clipHold[1] = [0, 20]
        m.cfg[0].pan = 30
        m.cfg[1].gain_cdb = -2000; m.cfg[1].dim = 1; m.cfg[1].mono = 1; m.cfg[1].mono_src = Int(EMUSBK_MONO_LEFT)
        view = AnyView(PanelView(m: m))
    }
    let host = NSHostingView(rootView: view)
    let size = host.fittingSize
    let win = NSWindow(contentRect: NSRect(origin: .zero, size: size), styleMask: [.titled], backing: .buffered, defer: false)
    win.contentView = host
    win.setFrameOrigin(NSPoint(x: 40, y: 40))
    win.orderFrontRegardless()
    host.layoutSubtreeIfNeeded()
    RunLoop.main.run(until: Date().addingTimeInterval(0.6))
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
    print("\(parts[0]) \(Int(size.width)) x \(Int(size.height))")
    return (try? png.write(to: URL(fileURLWithPath: parts[1]))) != nil
}
