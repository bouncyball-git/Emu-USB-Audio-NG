// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// NetplayPanel.swift - the panel a left click on the Netplay's menu bar item
// opens (owner, 2026-12-06; windows/netplayd/emusbk_netplayd_flyout.c,
// ported): under the item, as the Mac's own menu bar panels are. It closes
// when the user clicks elsewhere (Esc too). The right click keeps the menu.
//
// At the top, what the Netplay is doing. Below, one row per direction,
// PLAY (what this computer plays) and REC (what it records and sends) -
// named for what this end does, not "Out"/"In", which read as the far
// side's (owner): its name, the stream's rate and bit depth, the device's
// rate and mode, the device's name, and under that text its MIXER STRIP
// LYING HORIZONTAL (owner: "horizontal, but maintain the shape"). Each is
// the mixer master's strip turned on its side: the stereo meter (L over R)
// filling to the right with its clip band at the loud end, the fader under
// it, then the peak and gain figures, the balance knob, M and D side by
// side with Mono under them.
//   - The fader: the shared law (model/emusbk_mixer_view.h), -inf..+6 dB;
//     a press drags, the wheel trims 0.5 dB (Control or Option 0.1), a
//     double-click resets to 0 dB (the Mac mixer's; Windows' too since 2026-12-08).
//     Unity and the bottom snap.
//   - The knob: a vertical drag from where it was, the wheel steps 5 (1),
//     a double-click centres it.
//   - M mutes; D is the master's dim - it MOVES the fader to -20 dB and
//     back, and moving the fader by hand cancels it; Mono folds, and a
//     right click on it chooses Fold, Left or Right.
//   - The clip band lights when the int32 clamp was needed; a click clears
//     it.
// Every change reaches the audio at once (NpStripSet) and is saved when
// the gesture ends (NpCfgSetStrip). At 0 dB, centre and nothing pressed
// the samples pass bit for bit.
//
// The meters read the strips' peaks (NpPeaksTake) at the mixer's tick,
// with its ballistics (EmuMeterStep), measured only while the panel is
// open (NpMetersEnable): closed, nothing meters.

import SwiftUI
import AppKit

private let kPanelW: CGFloat = 380
private let kPad: CGFloat = 14
private let kMeterH: CGFloat = 14
private let kFaderH: CGFloat = 22
private let kClipW: CGFloat = 7
private let kFigW: CGFloat = 42
private let kKnob: CGFloat = 26
private let kKnobCol: CGFloat = 34
private let kBtnW: CGFloat = 22
private let kMarks: [Double] = [-6, -12, -18, -24, -30]
private let kClipHoldTicks = Int(EMU_CLIP_HOLD_MS) / Int(EMU_METER_TIMER_MS)

private let clrActive = Color(rgb: 0x2A7AD9)
private let clrMute = Color(rgb: 0xC42B1C)

final class PanelModel: ObservableObject {
    @Published var st = NpState()
    @Published var line = ""
    @Published var cfg = [NpStripCfg(), NpStripCfg()]          // NP_STRIP_OUT, NP_STRIP_IN
    @Published var meters = [[EmuMeterState]](repeating: [EmuMeterState](repeating: EmuMeterState(), count: 2), count: 2)
    @Published var clipHold = [[0, 0], [0, 0]]
    @Published var dragging: (Int, Int)?                         // (strip, 0 fader / 1 knob)
    var panStart: Int = 0
    var wheelAccum: Double = 0

    func load() {
        for w in 0..<2 { NpCfgStrip(Int32(w), &cfg[w]) }
        for w in 0..<2 { for c in 0..<2 { reset(&meters[w][c]) }; clipHold[w] = [0, 0] }
        tick()
    }

    private func reset(_ m: inout EmuMeterState) {
        m.display_db = EMU_METER_FLOOR_DB
        m.hold_db = EMU_METER_FLOOR_DB
        m.hold_ticks = 0
    }

    func on(_ w: Int) -> Bool { w == Int(NP_STRIP_OUT) ? st.out_on != 0 : st.in_on != 0 }

    /// One tick of the mixer's ballistics per channel, and the clip bands' hold.
    func tick() {
        var s = NpState()
        NpStateGet(&s)
        st = s
        line = Netplay.shared.stateText()
        for w in 0..<2 {
            var cdb = [0, 0]
            var clip: [Int32] = [0, 0]
            NpPeaksTake(Int32(w), &cdb, &clip)
            let live = on(w)
            for c in 0..<2 {
                if live { EmuMeterStep(&meters[w][c], EmuPeakToDb(cdb[c])) } else { reset(&meters[w][c]) }
                if live && clip[c] != 0 { clipHold[w][c] = kClipHoldTicks }
                else if clipHold[w][c] > 0 { clipHold[w][c] -= 1 }
            }
        }
    }

    // ---- changes: to the audio now, saved when the gesture ends ------------

    func apply(_ w: Int) { NpStripSet(Int32(w), &cfg[w]) }
    func commit(_ w: Int) { NpCfgSetStrip(Int32(w), &cfg[w]) }

    /// The fader to `cdb` by hand: a level decision, so it cancels dim
    /// rather than being undone by the dim's release (the master's rule).
    func gainSet(_ w: Int, _ cdb: Int) {
        cfg[w].dim = 0
        cfg[w].gain_cdb = max(Int(EMUSBK_STRIP_GAIN_MIN), min(Int(EMUSBK_STRIP_GAIN_MAX), cdb))
        apply(w)
    }

    func panSet(_ w: Int, _ v: Int) {
        cfg[w].pan = max(Int(EMUSBK_STRIP_PAN_MIN), min(Int(EMUSBK_STRIP_PAN_MAX), v))
        apply(w)
    }

    /// Dim: the fader goes to the dim level, and back to where it was on
    /// release, so the figure under it is always the level.
    func dimToggle(_ w: Int) {
        if cfg[w].dim != 0 {
            cfg[w].gain_cdb = cfg[w].dim_prev_cdb
            cfg[w].dim = 0
        } else {
            cfg[w].dim_prev_cdb = cfg[w].gain_cdb
            cfg[w].gain_cdb = Int(EMUSBK_MASTER_DIM_CDB)
            cfg[w].dim = 1
        }
        apply(w)
        commit(w)
    }

    func toggle(_ w: Int, _ kp: WritableKeyPath<NpStripCfg, Int>) {
        cfg[w][keyPath: kp] = cfg[w][keyPath: kp] != 0 ? 0 : 1
        apply(w)
        commit(w)
    }

    func monoSource(_ w: Int, _ src: Int) {
        guard cfg[w].mono_src != src else { return }
        cfg[w].mono_src = src
        apply(w)
        commit(w)
    }
}

final class NetplayPanel: NSObject, NSPopoverDelegate {
    static let shared = NetplayPanel()
    private var pop: NSPopover?
    private var host: NSView?
    private let model = PanelModel()
    private var timer: Timer?
    private var wheel: Any?
    private var closedAt = Date.distantPast
    /// Each strip's wheel targets, in the panel's coordinates (top-left).
    var zones: [String: (CGRect, Int, Int)] = [:]

    func toggle(under item: NSStatusItem) {
        if let p = pop, p.isShown { p.performClose(nil); return }
        // The click on the item that closed it (the popover closes on the
        // press) does not reopen it.
        if Date().timeIntervalSince(closedAt) < 0.4 { return }
        show(under: item)
    }

    private func show(under item: NSStatusItem) {
        guard let b = item.button else { return }
        model.load()
        let p = NSPopover()
        p.behavior = .transient
        p.animates = false
        p.delegate = self
        let hc = NSHostingController(rootView: PanelView(m: model))
        hc.sizingOptions = .preferredContentSize
        p.contentViewController = hc
        pop = p
        host = hc.view
        NpMetersEnable(1)                       // measured from now, until it closes
        timer = Timer.scheduledTimer(withTimeInterval: Double(EMU_METER_TIMER_MS) / 1000, repeats: true) { [weak self] _ in
            self?.model.tick()
        }
        wheel = NSEvent.addLocalMonitorForEvents(matching: .scrollWheel) { [weak self] e in
            self?.onWheel(e) == true ? nil : e
        }
        NSApp.activate(ignoringOtherApps: true)
        p.show(relativeTo: b.bounds, of: b, preferredEdge: .minY)
    }

    func close() { pop?.performClose(nil) }

    func popoverDidClose(_ n: Notification) {
        NpMetersEnable(0)                       // no metering while it is closed
        timer?.invalidate(); timer = nil
        if let w = wheel { NSEvent.removeMonitor(w); wheel = nil }
        zones.removeAll()
        pop = nil
        host = nil
        closedAt = Date()
    }

    /// The wheel over a fader (or its meter) or a knob: 0.5 dB a notch
    /// (0.1 with Control or Option), the knob 5 (1); up = louder, right.
    private func onWheel(_ e: NSEvent) -> Bool {
        guard let v = host, e.window === v.window else { return false }
        let p0 = v.convert(e.locationInWindow, from: nil)
        let p = CGPoint(x: p0.x, y: v.isFlipped ? p0.y : v.bounds.height - p0.y)
        guard let z = zones.values.first(where: { $0.0.contains(p) }) else { return false }
        let dy = Double(e.isDirectionInvertedFromDevice ? -e.scrollingDeltaY : e.scrollingDeltaY)
        guard dy != 0 else { return true }
        let notches: Int
        if e.hasPreciseScrollingDeltas {
            let acc = model.wheelAccum + dy / 10
            notches = Int(acc.rounded(.towardZero))
            model.wheelAccum = acc - Double(notches)
        } else {
            notches = dy > 0 ? 1 : -1
        }
        guard notches != 0 else { return true }
        let fine = e.modifierFlags.contains(.control) || e.modifierFlags.contains(.option)
        let s = z.1
        if z.2 == 0 { model.gainSet(s, model.cfg[s].gain_cdb + notches * (fine ? 10 : 50)) }
        else        { model.panSet(s, model.cfg[s].pan + notches * (fine ? 1 : 5)) }
        model.commit(s)
        return true
    }
}

// =====================================================================
// The view
// =====================================================================

private func rateText(_ r: UInt32) -> String {
    if r % 1000 == 0 { return "\(r / 1000) kHz" }
    if r % 100 == 0 { return "\(r / 1000).\(r % 1000 / 100) kHz" }
    return String(format: "%.2f kHz", Double(r) / 1000)
}

private func tupleString<T>(_ t: T) -> String {
    withUnsafeBytes(of: t) { raw in
        let b = raw.bindMemory(to: CChar.self)
        let n = b.firstIndex(of: 0) ?? b.count
        return String(decoding: raw.prefix(n), as: UTF8.self)
    }
}

struct PanelView: View {
    @ObservedObject var m: PanelModel

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            HStack(spacing: 8) {
                Image(nsImage: NetplayIcon.heading())
                Text(kTitle).font(.headline)
            }
            .padding(.bottom, 4)
            Text(m.line).lineLimit(1).truncationMode(.tail)
            Divider().padding(.vertical, 10)
            // Off: the hub opens a direction only while the Router uses it -
            // Play while something is routed to the Vaux's column, Rec while
            // the Vaux's row is routed somewhere.
            row(Int(NP_STRIP_OUT), "Play", m.st.out_on != 0, m.st.out_rate, m.st.out_bits, m.st.out_dev_rate,
                m.st.out_exclusive != 0, "\u{2192}", "nothing is routed to the Vaux", tupleString(m.st.out_name))
            Divider().opacity(0.5).padding(.vertical, 8)
            row(Int(NP_STRIP_IN), "Rec", m.st.in_on != 0, m.st.in_rate, m.st.in_bits, m.st.in_dev_rate,
                m.st.in_exclusive != 0, "\u{2190}", "the Vaux's input is routed nowhere", tupleString(m.st.in_name))
        }
        .padding(kPad)
        .frame(width: kPanelW, alignment: .leading)
        .coordinateSpace(name: "panel")
    }

    /// One direction's text over its strip: the name (blue while it runs,
    /// as a mixer strip's), "44.1 kHz, 24-bit  →  44.1 kHz, shared" (the
    /// stream, then the device's rate and mode; the arrow is the way the
    /// sound goes), the device's name in grey under it. Off: "off" and why.
    @ViewBuilder
    private func row(_ w: Int, _ label: String, _ on: Bool, _ rate: UInt32, _ bits: UInt32, _ devRate: UInt32,
                     _ exclusive: Bool, _ arrow: String, _ whyOff: String, _ name: String) -> some View {
        VStack(alignment: .leading, spacing: 2) {
            HStack(alignment: .firstTextBaseline, spacing: 0) {
                Text(label).bold().foregroundColor(on ? clrActive : .secondary).frame(width: 40, alignment: .leading)
                if on {
                    Text("\(rateText(rate)), \(bits)-bit  \(arrow)  \(rateText(devRate)), \(exclusive ? "exclusive" : "shared")")
                        .lineLimit(1)
                } else {
                    Text("off \u{2013} \(whyOff)").foregroundStyle(.secondary).lineLimit(1)
                }
            }
            HStack(spacing: 0) {
                Color.clear.frame(width: 40, height: 1)
                Text(on && !name.isEmpty ? name : " ").foregroundStyle(.secondary).lineLimit(1).truncationMode(.middle)
            }
            StripRow(m: m, w: w, on: on).padding(.top, 6)
        }
    }
}

/// The strip on its side: meter over fader (one travel), the clip band at
/// the meter's loud end, the figures, the knob with its readout, M D over
/// Mono.
private struct StripRow: View {
    @ObservedObject var m: PanelModel
    let w: Int
    let on: Bool
    @Environment(\.colorScheme) private var scheme

    private var c: NpStripCfg { m.cfg[w] }

    var body: some View {
        HStack(alignment: .top, spacing: 4) {
            VStack(spacing: 2) {
                HStack(spacing: 1) {
                    meter.frame(height: kMeterH)
                    clipBand.frame(width: kClipW, height: kMeterH)
                }
                HStack(spacing: 1) {
                    fader.frame(height: kFaderH)
                    Color.clear.frame(width: kClipW, height: kFaderH)
                }
            }
            .background(zone("g\(w)", 0))
            VStack(spacing: 2) {
                Text(peakText).foregroundColor(on ? Color(rgb: 0x9A9A9A) : .secondary)
                    .frame(width: kFigW, height: kMeterH)
                Text(c.gain_cdb <= Int(EMUSBK_STRIP_GAIN_MIN) ? "-inf" : String(format: "%+.1f", Double(c.gain_cdb) / 100))
                    .frame(width: kFigW, height: kFaderH)
            }
            .font(.system(size: 11).monospacedDigit())
            VStack(spacing: 1) {
                knob
                Text(panLabel).font(.system(size: 9)).foregroundStyle(.secondary)
            }
            .frame(width: kKnobCol)
            .background(zone("p\(w)", 1))
            VStack(spacing: 4) {
                HStack(spacing: 4) {
                    button("M", c.mute != 0, clrMute, kBtnW) { m.toggle(w, \.mute) }
                    button("D", c.dim != 0, clrActive, kBtnW) { m.dimToggle(w) }
                }
                button(c.mono_src == Int(EMUSBK_MONO_LEFT) ? "Mono L" : c.mono_src == Int(EMUSBK_MONO_RIGHT) ? "Mono R" : "Mono",
                       c.mono != 0, clrActive, 2 * kBtnW + 4) { m.toggle(w, \.mono) }
                    .contextMenu {
                        Button("Fold") { m.monoSource(w, Int(EMUSBK_MONO_FOLD)) }
                        Button("Left") { m.monoSource(w, Int(EMUSBK_MONO_LEFT)) }
                        Button("Right") { m.monoSource(w, Int(EMUSBK_MONO_RIGHT)) }
                    }
            }
        }
    }

    /// The panel's wheel targets, by the strip and the part.
    private func zone(_ id: String, _ part: Int) -> some View {
        GeometryReader { g in
            Color.clear
                .onAppear { NetplayPanel.shared.zones[id] = (g.frame(in: .named("panel")), w, part) }
                .onChange(of: g.frame(in: .named("panel"))) { NetplayPanel.shared.zones[id] = ($0, w, part) }
        }
    }

    /// The louder channel's held peak; a dash for nothing yet, "0.0" at
    /// exactly full scale, else signed.
    private var peakText: String {
        let db = max(m.meters[w][0].hold_db, m.meters[w][1].hold_db)
        if !on || db <= EMU_METER_FLOOR_DB { return "\u{2014}" }
        if db == 0 { return "0.0" }
        return String(format: "%+.1f", db)
    }

    private var panLabel: String {
        let p = c.pan
        return p == 0 ? "C" : p < 0 ? "L\(-p)" : "R\(p)"
    }

    /// The meter on its side: a dark well, two lanes (L over R) filling to
    /// the right, one when mono; the whole bar in the colour of its level
    /// (green, amber from -6 dBFS, red above 0), the held peak as a light
    /// mark, then the scale ticks and the blue 0 dB line, last so they read
    /// over a lit bar.
    private var meter: some View {
        let mt = m.meters[w]
        let mono = c.mono != 0
        let live = on
        return Canvas { ctx, size in
            ctx.fill(Path(CGRect(origin: .zero, size: size)), with: .color(Color(rgb: 0x1C1C1C)))
            let lanes: [(Double, Double)] = !live ? [] : mono
                ? [(max(mt[0].display_db, mt[1].display_db), max(mt[0].hold_db, mt[1].hold_db))]
                : [(mt[0].display_db, mt[0].hold_db), (mt[1].display_db, mt[1].hold_db)]
            let lh = lanes.count > 1 ? (size.height - 1) / 2 : size.height
            for (k, lane) in lanes.enumerated() {
                let y = CGFloat(k) * (lh + 1)
                if lane.0 > EMU_METER_FLOOR_DB {
                    let col = lane.0 > 0 ? Color(rgb: 0xD93A2B) : lane.0 >= -6 ? Color(rgb: 0xE0A12B) : Color(rgb: 0x35B55E)
                    ctx.fill(Path(CGRect(x: 0, y: y, width: size.width * CGFloat(EmuMeterFrac(lane.0)), height: lh)), with: .color(col))
                }
                if lane.1 > EMU_METER_FLOOR_DB {
                    let x = size.width * CGFloat(EmuMeterFrac(lane.1))
                    ctx.fill(Path(CGRect(x: x - 1, y: y, width: 2, height: lh)), with: .color(Color(rgb: 0xEEEEEE)))
                }
            }
            for db in kMarks {
                let x = size.width * CGFloat(EmuMeterFrac(db))
                ctx.fill(Path(CGRect(x: x, y: 0, width: 1, height: 3)), with: .color(.white))
                ctx.fill(Path(CGRect(x: x, y: size.height - 3, width: 1, height: 3)), with: .color(.white))
            }
            let x0 = size.width * CGFloat(EmuMeterFrac(0))
            ctx.fill(Path(CGRect(x: x0, y: 0, width: 1, height: size.height)), with: .color(Color(rgb: 0x62A8F0)))
        }
        .clipShape(RoundedRectangle(cornerRadius: 3))
    }

    /// The clip band, per lane (one across in mono). Red: the clamp is
    /// where audio is lost. A click clears it.
    private var clipBand: some View {
        let h = m.clipHold[w]
        return Canvas { ctx, size in
            if c.mono != 0 {
                if h[0] > 0 || h[1] > 0 { ctx.fill(Path(CGRect(origin: .zero, size: size)), with: .color(clrMute)) }
            } else {
                let lh = (size.height - 1) / 2
                for ch in 0..<2 where h[ch] > 0 {
                    ctx.fill(Path(CGRect(x: 0, y: CGFloat(ch) * (lh + 1), width: size.width, height: lh)), with: .color(clrMute))
                }
            }
        }
        .contentShape(Rectangle())
        .onTapGesture { m.clipHold[w] = [0, 0] }
    }

    /// The fader on its side: the Mac mixer's (MixerPage.swift) turned - a
    /// rounded track filled with the accent colour up to the level, faint
    /// ticks at 0 and -6..-30, a light cap with a centre line (ringed in the
    /// accent colour while held). Jumps to the click; unity and the bottom
    /// snap; a double-click is unity.
    private var fader: some View {
        GeometryReader { g in
            let len = g.size.width
            let x = len * CGFloat(EmuFaderPosFromDb(c.gain_cdb))
            let held = m.dragging.map { $0 == (w, 0) } ?? false
            let capW: CGFloat = 26, capH: CGFloat = 16
            ZStack(alignment: .topLeading) {
                ForEach([-6, -12, -18, -24, -30, 0], id: \.self) { db in
                    Rectangle().fill(Color.primary.opacity(db == 0 ? 0.45 : 0.2))
                        .frame(width: 1, height: db == 0 ? kFaderH : kFaderH - 8)
                        .offset(x: len * CGFloat(EmuFaderPosFromDb(db * 100)), y: db == 0 ? 0 : 4)
                }
                Capsule().fill(Color.primary.opacity(0.14))
                    .frame(width: len, height: 4).offset(y: (kFaderH - 4) / 2)
                Capsule().fill(c.mute != 0 ? Color.secondary.opacity(0.5) : Color.accentColor)
                    .frame(width: max(x, 0), height: 4).offset(y: (kFaderH - 4) / 2)
                RoundedRectangle(cornerRadius: 4)
                    .fill(LinearGradient(colors: scheme == .dark ? [Color(white: 0.86), Color(white: 0.70)]
                                                                 : [Color(white: 1.0), Color(white: 0.90)],
                                         startPoint: .top, endPoint: .bottom))
                    .overlay(Rectangle().fill(Color.black.opacity(0.45)).frame(width: 1))
                    .overlay(RoundedRectangle(cornerRadius: 4)
                        .stroke(held ? Color.accentColor : Color.black.opacity(0.25), lineWidth: held ? 1.5 : 0.5))
                    .shadow(color: .black.opacity(0.35), radius: 1.5, y: 1)
                    .frame(width: capH, height: capW * 0.8)
                    .offset(x: x - capH / 2, y: (kFaderH - capW * 0.8) / 2)
            }
            .contentShape(Rectangle())
            .gesture(DragGesture(minimumDistance: 0)
                .onChanged { v in
                    if m.dragging == nil || m.dragging! != (w, 0) {
                        m.dragging = (w, 0)
                        if (NSApp.currentEvent?.clickCount ?? 1) >= 2 { m.gainSet(w, 0); return }
                    }
                    m.gainSet(w, cdb(v.location.x, len))
                }
                .onEnded { _ in
                    m.dragging = nil
                    m.commit(w)
                })
        }
    }

    /// Along the travel, left = -inf, right = +6 dB; unity and the -inf end snap.
    private func cdb(_ x: CGFloat, _ len: CGFloat) -> Int {
        let t = min(max(Double(len > 0 ? x / len : 0), 0), 1)
        var v = Int(EmuFaderDbFromPos(t))
        if v > -60 && v < 60 { v = 0 }
        if v < Int(EMUSBK_STRIP_GAIN_MIN) + 60 { v = Int(EMUSBK_STRIP_GAIN_MIN) }
        return v
    }

    /// The balance knob, the Mac mixer's: a shaded dial, the 270-degree throw
    /// as a faint arc with the balance drawn from the top in the accent
    /// colour, the pointer. A vertical drag from where it was (120 pt = the
    /// whole range, up = right, a detent at the centre); a double-click
    /// centres it.
    private var knob: some View {
        let pan = c.pan
        let held = m.dragging.map { $0 == (w, 1) } ?? false
        return Canvas { ctx, size in
            let cc = CGPoint(x: size.width / 2, y: size.height / 2)
            let ring = min(size.width, size.height) / 2 - 2
            let r = ring - 4
            let dark = scheme == .dark
            var track = Path()
            track.addArc(center: cc, radius: ring, startAngle: .degrees(-225), endAngle: .degrees(45), clockwise: false)
            ctx.stroke(track, with: .color(Color.primary.opacity(0.15)), style: StrokeStyle(lineWidth: 2, lineCap: .round))
            if pan != 0 {
                var v = Path()
                v.addArc(center: cc, radius: ring, startAngle: .degrees(-90), endAngle: .degrees(-90 + Double(pan) / 100 * 135),
                         clockwise: pan < 0)
                ctx.stroke(v, with: .color(.accentColor), style: StrokeStyle(lineWidth: 2, lineCap: .round))
            }
            let dial = Path(ellipseIn: CGRect(x: cc.x - r, y: cc.y - r, width: 2 * r, height: 2 * r))
            ctx.fill(dial, with: .linearGradient(Gradient(colors: dark ? [Color(white: 0.48), Color(white: 0.30)]
                                                                       : [Color(white: 1.0), Color(white: 0.86)]),
                                                 startPoint: CGPoint(x: cc.x, y: cc.y - r), endPoint: CGPoint(x: cc.x, y: cc.y + r)))
            ctx.stroke(dial, with: .color(held ? .accentColor : Color.black.opacity(dark ? 0.5 : 0.25)), lineWidth: held ? 1.5 : 0.5)
            let a = (Double(pan) / 100 * 135 - 90) * .pi / 180
            var p = Path()
            p.move(to: CGPoint(x: cc.x + CGFloat(cos(a)) * r * 0.2, y: cc.y + CGFloat(sin(a)) * r * 0.2))
            p.addLine(to: CGPoint(x: cc.x + CGFloat(cos(a)) * r * 0.8, y: cc.y + CGFloat(sin(a)) * r * 0.8))
            ctx.stroke(p, with: .color(dark ? .white : Color(white: 0.2)), style: StrokeStyle(lineWidth: 2, lineCap: .round))
        }
        .frame(width: kKnob, height: kKnob)
        .contentShape(Circle())
        .gesture(DragGesture(minimumDistance: 1)
            .onChanged { v in
                if m.dragging == nil || m.dragging! != (w, 1) { m.dragging = (w, 1); m.panStart = c.pan }
                let span = Double(EMUSBK_STRIP_PAN_MAX - EMUSBK_STRIP_PAN_MIN)
                var p = m.panStart - Int(Double(v.translation.height) * span / 120)
                if p > -6 && p < 6 { p = 0 }                          // the centre detent
                m.panSet(w, p)
            }
            .onEnded { _ in m.dragging = nil; m.commit(w) })
        .simultaneousGesture(TapGesture(count: 2).onEnded { m.panSet(w, 0); m.commit(w) })
    }

    /// A strip's toggle: the Mac mixer's small rounded button - its colour
    /// when on, the control grey when off.
    private func button(_ label: String, _ isOn: Bool, _ col: Color, _ width: CGFloat, _ action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(label).font(.system(size: 10, weight: .semibold)).frame(width: width, height: 16)
        }
        .buttonStyle(ToggleStyle(on: isOn, onColor: col))
    }
}

private struct ToggleStyle: ButtonStyle {
    let on: Bool
    let onColor: Color
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .foregroundColor(on ? .white : Color.primary.opacity(0.85))
            .background(RoundedRectangle(cornerRadius: 4).fill(on ? onColor : Color.primary.opacity(0.10)))
            .overlay(RoundedRectangle(cornerRadius: 4).stroke(Color.primary.opacity(on ? 0 : 0.12), lineWidth: 0.5))
            .overlay(RoundedRectangle(cornerRadius: 4).fill(Color.black.opacity(configuration.isPressed ? 0.18 : 0)))
            .contentShape(RoundedRectangle(cornerRadius: 4))
    }
}
