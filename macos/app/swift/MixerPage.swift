// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// MixerPage.swift - the Mixer tab: the Windows panel's strips (emusbk_panel_
// mixer.c) and its bottom row (emusbk_panel_mixerpage.c). The fader law, the
// meter ballistics, the pan label and the mix colours are the shared model's
// (model/emusbk_mixer_view.h), so the two panels move and read alike.

import SwiftUI
import AppKit

// =====================================================================
// State: the hub's strips block at the Windows meter tick (50 ms)
// =====================================================================

final class MixerUI: ObservableObject {
    @Published var ready = false
    @Published var strips: [PanelStrip] = []
    @Published var master = PanelMaster()
    @Published var rec = PanelRec()
    @Published var meters: [Int: (PanelMeter, PanelMeter)] = [:]     // strip index, -1 = master
    @Published var clipUntil: [Int: (Date?, Date?)] = [:]            // held 2.5 s
    @Published var dragging: Int?                                    // whose fader/knob is held
    @Published var recSince: Date?                                    // the take's wall clock
    @Published var recBase: TimeInterval = 0
    var panStart: [Int: Int32] = [:]                                 // a knob drag's starting value
    var unityHeld = false                                            // a double-click's second press on a fader
    private var timer: Timer?
    private var wheelMonitor: Any?

    func start() {
        guard timer == nil else { return }
        poll()
        timer = Timer.scheduledTimer(withTimeInterval: Double(PANEL_METER_TICK_MS) / 1000, repeats: true) { [weak self] _ in self?.poll() }
        wheelMonitor = NSEvent.addLocalMonitorForEvents(matching: .scrollWheel) { [weak self] e in
            self?.wheel(e) == true ? nil : e
        }
    }
    func stop() {
        timer?.invalidate(); timer = nil
        if let m = wheelMonitor { NSEvent.removeMonitor(m); wheelMonitor = nil }
        WheelZones.shared.zones.removeAll()
    }

    // ---- the wheel (the Windows strips' WM_MOUSEWHEEL) -------------------------
    // Over a fader or its meter: 0.5 dB a notch (0.1 with Ctrl, as Windows -
    // or Option, the Mac's usual "finer"). Over the knob: 5 of the +-100 a notch (1),
    // up = right, as the drag. Over the Mix button: the next mix, wrapping,
    // up toward Mix0 (the list reads Mix0 first). Shift+wheel is the strips'
    // sideways scroll, so it is left alone, as is a wheel anywhere else.
    // High-resolution wheels and trackpads send fractions of a notch: kept
    // until they add up. A value moved by the wheel is stored once the wheel
    // rests (the drag stores at its end).
    private var wheelAccum: [String: Double] = [:]
    private var wheelStore: DispatchWorkItem?

    private func wheel(_ e: NSEvent) -> Bool {
        guard let w = e.window, let cv = w.contentView, !e.modifierFlags.contains(.shift) else { return false }
        let p0 = cv.convert(e.locationInWindow, from: nil)
        let p = CGPoint(x: p0.x, y: cv.isFlipped ? p0.y : cv.bounds.height - p0.y)
        guard let z = WheelZones.shared.zones.values.first(where: { $0.rect.contains(p) }) else { return false }
        // Physical direction: up is up whatever "natural scrolling" says.
        let dy = Double(e.isDirectionInvertedFromDevice ? -e.scrollingDeltaY : e.scrollingDeltaY)
        guard dy != 0 else { return true }
        let id = "\(z.kind)\(z.key)"
        let notches: Int
        if e.hasPreciseScrollingDeltas {
            // A trackpad or Magic Mouse: pixels, about 10 to a step, kept
            // until they add up (the Windows strips' wheel_accum).
            let acc = (wheelAccum[id] ?? 0) + dy / 10
            notches = Int(acc.rounded(.towardZero))
            wheelAccum[id] = acc - Double(notches)
        } else {
            // A wheel: one event is one detent, one step - whatever
            // acceleration macOS puts on its size (Windows: one WHEEL_DELTA).
            notches = dy > 0 ? 1 : -1
        }
        guard notches != 0 else { return true }
        let fine = e.modifierFlags.contains(.control) || e.modifierFlags.contains(.option)
        switch z.kind {
        case .gain:
            let cur = z.key < 0 ? master.gain_cdb : strips.first { Int($0.index) == z.key }?.gain_cdb ?? 0
            let v = Int(cur) + notches * (fine ? 10 : 50)
            PanelMixSet(Int32(z.key), Int32(PANEL_F_GAIN), Int32(max(Int(PANEL_GAIN_MIN), min(Int(PANEL_GAIN_MAX), v))), 0)
            storeLater(z.key, Int32(PANEL_F_GAIN))
        case .pan:
            let cur = z.key < 0 ? master.pan : strips.first { Int($0.index) == z.key }?.pan ?? 0
            let v = Int(cur) + notches * (fine ? 1 : 5)
            PanelMixSet(Int32(z.key), Int32(PANEL_F_PAN), Int32(max(-100, min(100, v))), 0)
            storeLater(z.key, Int32(PANEL_F_PAN))
        case .mix:
            let member = z.key >= 0
            let cur = Int(member ? strips.first { Int($0.index) == z.key }?.mix ?? 0 : master.mix)
            let span = Int(PANEL_MIX_COUNT) + (member ? 1 : 0)        // a member's list ends with All
            let next = ((cur - notches) % span + span) % span
            if next != cur {
                if member { PanelMixSet(Int32(z.key), Int32(PANEL_F_MIX), Int32(next), 1) } else { PanelMixSelect(Int32(next)) }
            }
        }
        poll()
        return true
    }

    private func storeLater(_ key: Int, _ field: Int32) {
        wheelStore?.cancel()
        let item = DispatchWorkItem { [weak self] in
            guard let self = self else { return }
            self.poll()
            let s = self.strips.first { Int($0.index) == key }
            let v = field == Int32(PANEL_F_GAIN) ? (key < 0 ? self.master.gain_cdb : s?.gain_cdb ?? 0)
                                                 : (key < 0 ? self.master.pan : s?.pan ?? 0)
            PanelMixSet(Int32(key), field, v, 1)
        }
        wheelStore = item
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.4, execute: item)
    }

    private func step(_ key: Int, _ l: Int32, _ r: Int32, _ cl: Int32, _ cr: Int32) {
        var m = meters[key] ?? (PanelMeter(display_db: -60, hold_db: -60, hold_ticks: 0), PanelMeter(display_db: -60, hold_db: -60, hold_ticks: 0))
        PanelMeterStep(&m.0, l)
        PanelMeterStep(&m.1, r)
        meters[key] = m
        var c = clipUntil[key] ?? (nil, nil)
        if cl != 0 { c.0 = Date().addingTimeInterval(2.5) }
        if cr != 0 { c.1 = Date().addingTimeInterval(2.5) }
        clipUntil[key] = c
    }

    func poll() {
        ready = PanelMixReady() != 0
        guard ready else { strips = []; return }
        var buf = [PanelStrip](repeating: PanelStrip(), count: 64)
        let n = Int(PanelMixStrips(&buf, Int32(buf.count)))
        strips = Array(buf.prefix(n))
        for s in strips { step(Int(s.index), s.peak_l, s.peak_r, s.clip_l, s.clip_r) }
        var m = PanelMaster()
        if PanelMixMaster(&m) != 0 { master = m; step(-1, m.peak_l, m.peak_r, m.clip_l, m.clip_r) }
        let before = rec.state
        var r = PanelRec()
        if PanelRecGet(&r) != 0 { rec = r } else { rec.state = -1 }
        // The time readout: wall clock while recording, held through pause,
        // 00.00.00 on arm, back to --.--.-- unarmed.
        if rec.state == 2 && before != 2 { recSince = Date() }
        if rec.state != 2, let s = recSince { recBase += Date().timeIntervalSince(s); recSince = nil }
        if rec.state <= 1 && before >= 2 { recBase = 0 }
    }

    var timeText: String {
        if rec.state <= 0 { return "--.--.--" }
        let t = Int(recBase + (recSince.map { Date().timeIntervalSince($0) } ?? 0))
        return String(format: "%02d.%02d.%02d", t / 3600, (t / 60) % 60, t % 60)
    }
}

/// Where each strip's wheel targets are on screen (the window's top-left
/// coordinates, SwiftUI's global space): the fader and its meter, the knob,
/// the Mix button. Not published - nothing is drawn from it.
final class WheelZones {
    enum Kind: String { case gain, pan, mix }
    struct Zone { let rect: CGRect; let key: Int; let kind: Kind }
    static let shared = WheelZones()
    var zones: [String: Zone] = [:]
}

private extension View {
    func wheelZone(_ key: Int, _ kind: WheelZones.Kind, _ part: String = "") -> some View {
        let id = "\(kind)\(key)\(part)"
        return background(GeometryReader { g in
            Color.clear
                .onAppear { WheelZones.shared.zones[id] = .init(rect: g.frame(in: .global), key: key, kind: kind) }
                .onChange(of: g.frame(in: .global)) { WheelZones.shared.zones[id] = .init(rect: $0, key: key, kind: kind) }
                .onDisappear { WheelZones.shared.zones[id] = nil }
        })
    }
}

// =====================================================================
// One strip: the Windows panel's strip, its parts drawn the Mac's way
// =====================================================================

private let kStripW: CGFloat = 58
private let kMeterW: CGFloat = 14
private let kFaderW: CGFloat = 22
private let kTravel: CGFloat = 282      // 300 before the taller Mac buttons and the larger knob: the strip's height is unchanged
private let kKnobW: CGFloat = 40, kKnobH: CGFloat = 38

/// The whole bar's colour at this level (Windows MixerDrawMeter): over 0 the
/// strip's clip colour, amber from -6, green below.
private func meterColor(_ db: Double, master: Bool) -> Color {
    db > 0 ? Color(rgb: master ? 0xD93A2B : 0xFF7456) : db >= -6 ? Color(rgb: 0xE0A12B) : Color(rgb: 0x35B55E)
}

/// A strip's toggle (M, S, D, Mono): a small rounded Mac button - its
/// colour when on, the control grey when off, darker while pressed.
private struct StripButton: View {
    let label: String
    let on: Bool
    let onColor: Color
    let width: CGFloat
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            Text(label).font(.system(size: 10, weight: .semibold))
                .frame(width: width, height: 16)
        }
        .buttonStyle(StripToggleStyle(on: on, onColor: onColor))
    }
}

private struct StripToggleStyle: ButtonStyle {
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

struct StripView: View {
    @ObservedObject var ui: MixerUI
    let key: Int                 // the strip's slot, -1 for the master
    let name: String
    let gain: Int32, pan: Int32, mute: Int32, solo: Int32, mono: Int32, monoSrc: Int32, mix: Int32, dim: Int32

    private var master: Bool { key < 0 }

    private func set(_ field: Int32, _ v: Int32, _ persist: Bool = true) {
        PanelMixSet(Int32(key), field, v, persist ? 1 : 0)
        ui.poll()
    }

    var body: some View {
        let m = ui.meters[key]
        let hold = max(m?.0.hold_db ?? -999, m?.1.hold_db ?? -999)
        let clip = ui.clipUntil[key] ?? (nil, nil)
        let now = Date()
        let monoOn = mono != 0
        VStack(spacing: 2) {
            Text(name).font(.callout).lineLimit(1).foregroundColor(master ? .winBlue : .winGreen)
                .frame(width: kStripW).help(name)
            Text(hold <= -60 ? "—" : (abs(hold) < 0.05 ? "0.0" : String(format: "%+.1f", hold)))
                .font(.system(size: 10).monospacedDigit()).foregroundColor(Color(rgb: 0x9A9A9A))
            // The clip band, as Windows places it: a row of its own directly
            // on top of the METER - exactly its width, a hairline above it,
            // one band per lane (one when mono), drawn only while latched (a
            // clean mix shows nothing). Members FF7456, the master C42B1C.
            // A click clears it.
            let lit = (clip.0.map { $0 > now } ?? false, clip.1.map { $0 > now } ?? false)
            let over = Color(rgb: master ? 0xC42B1C : 0xFF7456)
            HStack(spacing: 2) {
                HStack(spacing: 1) {
                    if monoOn {
                        Rectangle().fill(lit.0 || lit.1 ? over : Color.clear)
                    } else {
                        Rectangle().fill(lit.0 ? over : Color.clear)
                        Rectangle().fill(lit.1 ? over : Color.clear)
                    }
                }
                .frame(width: kMeterW)
                Color.clear.frame(width: kFaderW)
            }
            .frame(height: 7)
            .contentShape(Rectangle())
            .onTapGesture { PanelMixClearClips(); ui.clipUntil[key] = (nil, nil) }
            .padding(.bottom, -1)                                    // the hairline: VStack spacing 2 less 1
            HStack(alignment: .top, spacing: 2) {
                meter(m, monoOn)
                fader
            }
            .frame(height: kTravel)
            .wheelZone(key, .gain)
            Text(gain <= Int32(PANEL_GAIN_MIN) ? "-inf" : String(format: "%+.1f", Double(gain) / 100))
                .font(.system(size: 11).monospacedDigit())
            knob
            HStack(spacing: 4) {
                StripButton(label: "M", on: mute != 0, onColor: .winRed, width: 24) { set(Int32(PANEL_F_MUTE), mute != 0 ? 0 : 1) }
                if master {
                    StripButton(label: "D", on: dim != 0, onColor: .winBlue, width: 24) { set(Int32(PANEL_F_DIM), dim != 0 ? 0 : 1) }
                } else {
                    StripButton(label: "S", on: solo != 0, onColor: .winAmber, width: 24) { set(Int32(PANEL_F_SOLO), solo != 0 ? 0 : 1) }
                }
            }
            StripButton(label: monoSrc == 1 ? "Mono L" : monoSrc == 2 ? "Mono R" : "Mono", on: monoOn, onColor: .winBlue, width: 52) {
                set(Int32(PANEL_F_MONO), monoOn ? 0 : 1)
            }
            .contextMenu {
                Button("Fold") { set(Int32(PANEL_F_MONO_SRC), 0) }
                Button("Left") { set(Int32(PANEL_F_MONO_SRC), 1) }
                Button("Right") { set(Int32(PANEL_F_MONO_SRC), 2) }
            }
            mixButton
        }
        .frame(width: kStripW)
    }

    @Environment(\.colorScheme) private var scheme

    // The meter: dark, two lanes (one when mono), the shared ballistics, the
    // peak-hold mark, ticks at -6..-30 and the blue 0 dB line.
    private func meter(_ m: (PanelMeter, PanelMeter)?, _ monoOn: Bool) -> some View {
        Canvas { ctx, size in
            ctx.fill(Path(CGRect(origin: .zero, size: size)), with: .color(Color(rgb: 0x1C1C1C)))
            // The Windows meter (MixerDrawMeter): per lane ONE bar in ONE
            // colour, the level's severity - green below -6 dBFS, amber up to
            // full scale, and over 0 the strip's own clip colour (a member
            // FF7456, the master D93A2B: the bar agrees with its band). Mono:
            // one lane, the louder side. Then the 2 px peak hold.
            let lanes: [(Double, Double)] = {
                guard let m = m else { return [] }
                if monoOn { return [(max(m.0.display_db, m.1.display_db), max(m.0.hold_db, m.1.hold_db))] }
                return [(m.0.display_db, m.0.hold_db), (m.1.display_db, m.1.hold_db)]
            }()
            let w = lanes.count > 1 ? (size.width - 1) / 2 : size.width
            for (k, lane) in lanes.enumerated() {
                let x = CGFloat(k) * (w + 1)
                if lane.0 > -60 {
                    let f = CGFloat(PanelMeterFrac(lane.0))
                    ctx.fill(Path(CGRect(x: x, y: size.height * (1 - f), width: w, height: size.height * f)),
                             with: .color(meterColor(lane.0, master: master)))
                }
                if lane.1 > -60 {
                    let h = CGFloat(PanelMeterFrac(lane.1))
                    ctx.fill(Path(CGRect(x: x, y: size.height * (1 - h) - 1, width: w, height: 2)), with: .color(Color(rgb: 0xEEEEEE)))
                }
            }
            // The scale LAST, so a lit bar cannot hide it: white edge ticks at
            // -6..-30, the full-width blue 0 dBFS line below.
            for db in [-6.0, -12.0, -18.0, -24.0, -30.0] {
                let y = size.height * (1 - CGFloat(PanelMeterFrac(db)))
                ctx.fill(Path(CGRect(x: 0, y: y - 1, width: 3, height: 1)), with: .color(.white))
                ctx.fill(Path(CGRect(x: size.width - 3, y: y - 1, width: 3, height: 1)), with: .color(.white))
            }
            let y0 = size.height * (1 - CGFloat(PanelMeterFrac(0)))
            ctx.fill(Path(CGRect(x: 0, y: y0, width: size.width, height: 1)), with: .color(Color(rgb: 0x62A8F0)))
        }
        .frame(width: kMeterW)
        .clipShape(RoundedRectangle(cornerRadius: 3))
        .contentShape(Rectangle())
        .onTapGesture(count: 2) { set(Int32(PANEL_F_GAIN), 0) }       // double-click: unity
    }

    // The fader: the shared law (unity at 0.75 of the travel), drawn as a
    // Mac slider standing up - a rounded track filled with the accent colour
    // up to the level, faint ticks at 0 and -6..-30, a light cap with a
    // shadow and a centre line (ringed in the accent colour while held).
    // Jumps to the click; snaps to 0 within 0.6 dB and to -inf at the bottom;
    // a double-click is unity (Windows too, since 2026-12-08).
    private var fader: some View {
        GeometryReader { g in
            let h = g.size.height
            let pos = CGFloat(PanelFaderPos(gain))
            let held = ui.dragging == key
            let y = h * (1 - pos)
            let capW: CGFloat = 16, capH: CGFloat = 26
            ZStack(alignment: .topLeading) {
                ForEach([-6, -12, -18, -24, -30, 0], id: \.self) { db in
                    Rectangle().fill(Color.primary.opacity(db == 0 ? 0.45 : 0.2))
                        .frame(width: db == 0 ? kFaderW : kFaderW - 8, height: 1)
                        .offset(x: db == 0 ? 0 : 4, y: h * (1 - CGFloat(PanelFaderPos(Int32(db * 100)))))
                }
                Capsule().fill(Color.primary.opacity(0.14))
                    .frame(width: 4, height: h).offset(x: (kFaderW - 4) / 2)
                Capsule().fill(mute != 0 ? Color.secondary.opacity(0.5) : Color.accentColor)
                    .frame(width: 4, height: max(h - y, 0)).offset(x: (kFaderW - 4) / 2, y: y)
                RoundedRectangle(cornerRadius: 4)
                    .fill(LinearGradient(colors: scheme == .dark ? [Color(white: 0.86), Color(white: 0.70)]
                                                                 : [Color(white: 1.0), Color(white: 0.90)],
                                         startPoint: .top, endPoint: .bottom))
                    .overlay(Rectangle().fill(Color.black.opacity(0.45)).frame(height: 1))
                    .overlay(RoundedRectangle(cornerRadius: 4)
                        .stroke(held ? Color.accentColor : Color.black.opacity(0.25), lineWidth: held ? 1.5 : 0.5))
                    .shadow(color: .black.opacity(0.35), radius: 1.5, y: 1)
                    .frame(width: capW, height: capH)
                    .offset(x: (kFaderW - capW) / 2, y: y - capH / 2)
            }
            .contentShape(Rectangle())
            // A press jumps the fader to it; the second press of a double-click
            // is unity instead, and holds it until released (a tap gesture
            // beside the drag ends after it, and the drag's release wins).
            .gesture(DragGesture(minimumDistance: 0)
                .onChanged { v in
                    if ui.dragging != key {
                        ui.dragging = key
                        ui.unityHeld = (NSApp.currentEvent?.clickCount ?? 1) >= 2
                        if ui.unityHeld { set(Int32(PANEL_F_GAIN), 0) }
                    }
                    if !ui.unityHeld { set(Int32(PANEL_F_GAIN), cdb(v.location.y, h), false) }
                }
                .onEnded { v in
                    ui.dragging = nil
                    if !ui.unityHeld { set(Int32(PANEL_F_GAIN), cdb(v.location.y, h), true) }
                    ui.unityHeld = false
                })
        }
        .frame(width: kFaderW)
    }

    private func cdb(_ y: CGFloat, _ h: CGFloat) -> Int32 {
        let pos = min(max(1 - Double(y / h), 0), 1)
        var v = Int32(PanelFaderCdb(pos))
        if abs(v) <= 60 { v = 0 }                                   // within 0.6 dB: unity
        if pos < 0.01 { v = Int32(PANEL_GAIN_MIN) }                 // the bottom: -inf
        return v
    }

    // The pan knob, a Mac rotary: a shaded dial, the 270-degree throw as a
    // faint arc around it with the balance drawn from the top in the accent
    // colour, a pointer at pan/100 x 135 degrees. Turned by a vertical drag
    // (120 px = the whole range, +-5 snaps to centre) or the wheel, centred by
    // a double-click (Windows too); its label below: C, L40, R12.
    private var knob: some View {
        let held = ui.dragging == key - 1000
        return VStack(spacing: 0) {
            Canvas { ctx, size in
                let c = CGPoint(x: size.width / 2, y: size.height / 2)
                let ring = min(size.width, size.height) / 2 - 2
                let r = ring - 5
                let dark = scheme == .dark
                // The throw: -135..+135 around the top.
                var track = Path()
                track.addArc(center: c, radius: ring, startAngle: .degrees(-225), endAngle: .degrees(45), clockwise: false)
                ctx.stroke(track, with: .color(Color.primary.opacity(0.15)), style: StrokeStyle(lineWidth: 2.5, lineCap: .round))
                if pan != 0 {
                    var v = Path()
                    let end = -90 + Double(pan) / 100 * 135
                    v.addArc(center: c, radius: ring, startAngle: .degrees(-90), endAngle: .degrees(end), clockwise: pan < 0)
                    ctx.stroke(v, with: .color(.accentColor), style: StrokeStyle(lineWidth: 2.5, lineCap: .round))
                }
                let dial = Path(ellipseIn: CGRect(x: c.x - r, y: c.y - r, width: 2 * r, height: 2 * r))
                ctx.fill(dial, with: .linearGradient(Gradient(colors: dark ? [Color(white: 0.48), Color(white: 0.30)]
                                                                           : [Color(white: 1.0), Color(white: 0.86)]),
                                                     startPoint: CGPoint(x: c.x, y: c.y - r), endPoint: CGPoint(x: c.x, y: c.y + r)))
                ctx.stroke(dial, with: .color(held ? .accentColor : Color.black.opacity(dark ? 0.5 : 0.25)), lineWidth: held ? 1.5 : 0.5)
                let a = (Double(pan) / 100 * 135 - 90) * .pi / 180
                var p = Path()
                p.move(to: CGPoint(x: c.x + CGFloat(cos(a)) * r * 0.25, y: c.y + CGFloat(sin(a)) * r * 0.25))
                p.addLine(to: CGPoint(x: c.x + CGFloat(cos(a)) * r * 0.8, y: c.y + CGFloat(sin(a)) * r * 0.8))
                ctx.stroke(p, with: .color(dark ? .white : Color(white: 0.2)), style: StrokeStyle(lineWidth: 2.5, lineCap: .round))
            }
            .frame(width: kKnobW, height: kKnobH)
            .contentShape(Circle())
            .gesture(DragGesture(minimumDistance: 1)
                .onChanged { v in ui.dragging = key - 1000; set(Int32(PANEL_F_PAN), panFrom(v.translation.height), false) }
                .onEnded { v in ui.dragging = nil; set(Int32(PANEL_F_PAN), panFrom(v.translation.height), true); ui.panStart[key] = nil })
            .simultaneousGesture(TapGesture(count: 2).onEnded { set(Int32(PANEL_F_PAN), 0) })    // double-click: centre
            .wheelZone(key, .pan)
            Text(cString(16) { PanelPanLabel(pan, $0, $1) }).font(.system(size: 9)).foregroundStyle(.secondary)
        }
    }

    private func panFrom(_ dy: CGFloat) -> Int32 {
        if ui.panStart[key] == nil { ui.panStart[key] = pan }
        var v = Int(ui.panStart[key]!) - Int(dy * 200 / 120)
        v = max(-100, min(100, v))
        if abs(v) <= 5 { v = 0 }
        return Int32(v)
    }

    // The Mix button: its mix's colour (Mix0 grey), a menu of the mixes. A
    // member chooses which mix it FEEDS; the master which mix it SHOWS.
    private var mixButton: some View {
        let label = mix == Int32(PANEL_MIX_ALL) ? "All" : "Mix\(mix)"
        let col = Color.mix(Int(mix))
        // A Mac pop-up button in small: the mix's colour as a dot, its name,
        // the chevron.
        return Button(action: popMixMenu) {
            HStack(spacing: 3) {
                Circle().fill(col).frame(width: 7, height: 7)
                Text(label).font(.system(size: 10, weight: .medium))
                Image(systemName: "chevron.up.chevron.down").font(.system(size: 7, weight: .bold)).foregroundStyle(.secondary)
            }
            .frame(width: 52, height: 18)
        }
        .buttonStyle(StripToggleStyle(on: false, onColor: .clear))
        .contextMenu { Button("Mix0") { pick(0) } }           // right-click: Mix0 (the Windows rule)
        .wheelZone(key, .mix)
    }

    /// The mix list, popped under the pointer: Mix0..Mix3, and All for a member.
    private func popMixMenu() {
        var tags = Array(0..<Int(PANEL_MIX_COUNT))
        if !master { tags.append(Int(PANEL_MIX_ALL)) }
        DigitMenu.pop(tags.map { m in
            DigitMenuItem(title: m == Int(PANEL_MIX_ALL) ? "All" : "Mix\(m)", on: m == Int(mix), dot: .mix(m)) { pick(Int32(m)) }
        })
    }

    private func pick(_ m: Int32) {
        if master { PanelMixSelect(m) } else { set(Int32(PANEL_F_MIX), m) }
        ui.poll()
    }
}

// =====================================================================
// The page
// =====================================================================

struct MixerView: View {
    @EnvironmentObject var state: PanelState
    @StateObject private var ui = MixerUI()
    @StateObject private var opts = MixerOpts()

    private var visible: [PanelStrip] {
        // Filter by mix: the members feeding the mix on screen (or every mix).
        guard opts.filter else { return ui.strips }
        return ui.strips.filter { $0.mix == ui.master.mix || $0.mix == Int32(PANEL_MIX_ALL) }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(alignment: .top, spacing: 10) {
                WinGroup(title: "Channels") {
                    if !ui.ready {
                        Text("The routing hub is not running, so there are no mixer channels to show.")
                            .foregroundStyle(.secondary).frame(maxWidth: .infinity, maxHeight: .infinity)
                    } else if ui.strips.isEmpty {
                        Text("Tick any SRC in the Router tab's Mixer column to add it to the mix.")
                            .foregroundStyle(.secondary).frame(maxWidth: .infinity, maxHeight: .infinity)
                    } else if visible.isEmpty {
                        Text("No members on Mix\(ui.master.mix).").foregroundColor(Color(rgb: 0x62626A))
                            .frame(maxWidth: .infinity, maxHeight: .infinity)
                    } else {
                        ScrollView(.horizontal) {
                            HStack(alignment: .top, spacing: 4) {
                                ForEach(visible, id: \.index) { s in
                                    StripView(ui: ui, key: Int(s.index), name: tupleString(s.name), gain: s.gain_cdb, pan: s.pan,
                                              mute: s.mute, solo: s.solo, mono: s.mono, monoSrc: s.mono_src, mix: s.mix, dim: 0)
                                }
                            }
                        }
                    }
                }
                WinGroup(title: "Mix") {
                    if ui.ready {
                        let m = ui.master
                        StripView(ui: ui, key: -1, name: "Master", gain: m.gain_cdb, pan: m.pan, mute: m.mute, solo: 0,
                                  mono: m.mono, monoSrc: m.mono_src, mix: m.mix, dim: m.dim)
                    }
                }
                .frame(width: 84)
            }
            bottomRow
        }
        .onAppear { ui.start(); opts.load() }
        .onDisappear { ui.stop() }
    }

    private var bottomRow: some View {
        let followed = PanelBusRateFollowed() != 0
        return HStack(spacing: 8) {
            Text(followed ? "S/PDIF in rate:" : "Bus sample rate:").fixedSize().help(Tip.busRate)
            Picker("", selection: Binding(get: { Int(PanelBusRate()) }, set: { PanelBusRateSet(Int32($0)); state.reload() })) {
                ForEach(0..<Int(PanelBusRateCount()), id: \.self) { i in
                    Text("\(PanelBusRateAt(Int32(i))) Hz").tag(Int(PanelBusRateAt(Int32(i))))
                }
            }
            .labelsHidden().frame(width: 110).disabled(followed)
            .help(Tip.busRate)
            Text("Buffer targets:").fixedSize().help(Tip.cushion)
            Text("input").help(Tip.cushionIn)
            cushion(input: true).help(Tip.cushionIn)
            Text("output").help(Tip.cushionOut)
            cushion(input: false).help(Tip.cushionOut)
            Toggle(isOn: Binding(get: { opts.filter }, set: { opts.filter = $0; PanelSetShowMixOnly($0 ? 1 : 0) })) { Text("Filter by mix").fixedSize() }
                .help(Tip.showMix)
            Spacer()
            Text(ui.timeText).font(.system(.body).monospacedDigit()).foregroundStyle(.secondary)
            transport
        }
    }

    private func cushion(input: Bool) -> some View {
        Picker("", selection: Binding(get: { Int(PanelCushion(input ? 1 : 0)) },
                                      set: { PanelSetCushion(input ? 1 : 0, Int32($0)); opts.objectWillChange.send() })) {
            Text("Auto").tag(0)
            ForEach([256, 512, 768, 1024], id: \.self) { Text("\($0)").tag($0) }
        }
        .labelsHidden().frame(width: 76)
    }

    // The recorder: arm (a file), record, pause, stop - the Windows glyphs
    // and colours.
    private var transport: some View {
        let s = ui.rec.state
        let ok = s >= 0
        return HStack(spacing: 6) {
            glyphButton("record.circle", s >= 1 ? Color.winBlue : Color(rgb: 0x6EA3E0), ok) { arm() }.help(Tip.recArm)
            glyphButton("circle.fill", s == 2 ? Color.winRed : (s == 1 ? Color(rgb: 0xD46B5F) : Color(rgb: 0xE8B2AC)), s == 1) {
                if PanelRecStart() != 0 { winAlert("The recorder could not start: is the mix running?") }
                ui.poll()
            }
            .help(Tip.recRecord)
            glyphButton("pause.fill", s == 3 ? Color(rgb: 0xE0A020) : (s == 2 ? Color(rgb: 0xC99A4E) : Color(rgb: 0xE8D29E)), s >= 2) {
                PanelRecPause(s == 3 ? 0 : 1); ui.poll()
            }
            .help(Tip.recPause)
            glyphButton("stop.fill", s >= 2 ? Color(rgb: 0x4A5568) : Color(rgb: 0xB6BCC6), s >= 2) { PanelRecStop(); ui.poll() }.help(Tip.recStop)
        }
    }

    private func glyphButton(_ symbol: String, _ color: Color, _ enabled: Bool, _ action: @escaping () -> Void) -> some View {
        Button(action: action) { Image(systemName: symbol).foregroundColor(color).frame(width: 24, height: 20) }
            .disabled(!enabled)
    }

    private func arm() {
        if ui.rec.state >= 1 { PanelRecUnarm(); ui.poll(); return }
        let p = NSSavePanel()
        p.title = "Record the mix to…"
        p.nameFieldStringValue = "mix.wav"
        p.allowedContentTypes = [.wav]
        let fmt = NSPopUpButton()
        fmt.addItems(withTitles: ["24-bit WAV", "32-bit float WAV"])
        p.accessoryView = fmt
        guard p.runModal() == .OK, let url = p.url else { return }
        _ = PanelRecArm(url.path, Int32(fmt.indexOfSelectedItem))
        ui.poll()
    }
}


final class MixerOpts: ObservableObject {
    @Published var filter = false
    func load() { filter = PanelShowMixOnly() != 0 }
}
