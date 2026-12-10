// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// LatCalDialog.swift - "Calibrate latency": the Windows dialog (windows/panel/
// emusbk_panel_latcal.c) - its words, its table (Rate, USB poll, Measured,
// In use, Change, Result), Start / Continue / Start again, Save, Reset to
// model, Close - over the Mac's measurement (macos/app/latcal.c).

import SwiftUI
import AppKit
import Combine
import AVFoundation

final class LatCalUI: ObservableObject {
    let index: Int
    let family: String
    @Published var st = PanelLatCal()
    @Published var started = false
    @Published var saved = false
    @Published var note = ""                     // a message of the dialog's own (Save, Reset, a refusal)
    @Published var has = false                   // the box has measured figures
    var closed = false                           // the dialog is gone: start nothing more

    init(index: Int, family: String) {
        self.index = index
        self.family = family
        has = PanelLatCalAny(Int32(index)) != 0
        note = has ? "This box already has measured figures. Start to measure again."
                   : "This box reports the model's figures. Press Start to measure it."
    }

    var phase: Int { started ? Int(st.phase) : Int(PANEL_LATCAL_IDLE) }

    var rows: [PanelLatCalRow] {
        var s = st
        return withUnsafeBytes(of: &s.rows) { raw in
            Array(raw.bindMemory(to: PanelLatCalRow.self).prefix(Int(st.n_rows)))
        }
    }

    func tick() {
        guard started else { return }
        var s = PanelLatCal()
        PanelLatCalGet(&s)
        st = s
    }

    var level: String {
        guard started, phase == Int(PANEL_LATCAL_LEVEL) else { return "-" }
        let db = Double(st.level_db10) / 10
        let aim = Int(PANEL_LATCAL_LEVEL_AIM_DB)
        if st.level_db10 <= -1200 { return "no signal - check the cable and Input 1's setting" }
        if db < Double(PANEL_LATCAL_LEVEL_LO_DB) { return String(format: "%.1f dBFS - too low - turn Input 1's gain up to about %d dBFS", db, aim) }
        if db > Double(PANEL_LATCAL_LEVEL_HI_DB) { return String(format: "%.1f dBFS - too hot - turn Input 1's gain down to about %d dBFS", db, aim) }
        return String(format: "%.1f dBFS - good", db)
    }

    var levelOk: Bool {
        let db = Int(st.level_db10 / 10)
        return db >= Int(PANEL_LATCAL_LEVEL_LO_DB) && db <= Int(PANEL_LATCAL_LEVEL_HI_DB)
    }

    var message: String {
        if !note.isEmpty { return note }
        let msg = tupleString(st.message)
        switch phase {
        case Int(PANEL_LATCAL_LEVEL):
            return "Set Input 1's gain for about \(PANEL_LATCAL_LEVEL_AIM_DB) dBFS (\(PANEL_LATCAL_LEVEL_LO_DB) to "
                 + "\(PANEL_LATCAL_LEVEL_HI_DB) works), then press Continue."
        case Int(PANEL_LATCAL_MEASURING):
            let k = Int(st.cur_row)
            if k >= 0 && k < rows.count {
                return String(format: "Measuring %d of %d: %.1f kHz, %@ USB poll…", k + 1, rows.count,
                              Double(rows[k].rate_hz) / 1000, rows[k].alts_1ms != 0 ? "1 ms" : "0.5 ms")
            }
            return "Measuring…"
        case Int(PANEL_LATCAL_DONE):
            return saved ? msg : msg + " Press Save to use the measured figures."
        default:
            return msg
        }
    }

    var goTitle: String {
        phase == Int(PANEL_LATCAL_LEVEL) ? "Continue" : (started ? "Start again" : "Start")
    }

    var goEnabled: Bool {
        switch phase {
        case Int(PANEL_LATCAL_LEVEL): return levelOk
        case Int(PANEL_LATCAL_MEASURING): return false
        default: return true
        }
    }

    var saveEnabled: Bool {
        started && phase == Int(PANEL_LATCAL_DONE) && !saved && rows.contains { $0.state == PANEL_LATCAL_ROW_OK }
    }

    var resetEnabled: Bool {
        phase != Int(PANEL_LATCAL_LEVEL) && phase != Int(PANEL_LATCAL_MEASURING) && has
    }

    /// Recording Input 1 needs the user's consent (macOS gives an app that has
    /// not got it silence - "no signal" with the cable in). Asked once.
    func go() {
        switch AVCaptureDevice.authorizationStatus(for: .audio) {
        case .authorized:
            goAllowed()
        case .notDetermined:
            note = "Waiting for permission to record Input 1…"
            AVCaptureDevice.requestAccess(for: .audio) { ok in
                DispatchQueue.main.async {
                    guard !self.closed else { return }   // answered after the dialog closed
                    if ok { self.note = ""; self.goAllowed() } else { self.denied() }
                }
            }
        default:
            denied()
        }
    }

    private func denied() {
        note = "E-MU USB may not record audio, so it cannot hear Input 1. Allow it in System Settings, "
             + "Privacy & Security, Microphone, then start again."
        if let u = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Microphone") {
            NSWorkspace.shared.open(u)
        }
    }

    private func goAllowed() {
        if started && phase == Int(PANEL_LATCAL_LEVEL) {
            if PanelLatCalProceed() != 0 { note = "The measurement did not accept Continue - try again." }
            return
        }
        switch PanelLatCalStart(Int32(index)) {
        case 0:
            started = true
            saved = false
            note = ""
            st = PanelLatCal()
            tick()
        case -1: note = "A measurement is already running."
        case -4: note = "The mixer or a route is playing this box. Untick it in the Router, then start again."
        case let r: note = "Could not start the measurement (\(r))."
        }
    }

    func save() {
        let n = Int(PanelLatCalSave(Int32(index)))
        saved = true
        has = PanelLatCalAny(Int32(index)) != 0
        note = "Saved \(n) figure\(n == 1 ? "" : "s"). The latency this box reports now uses \(n == 1 ? "it" : "them")."
    }

    func reset() {
        let a = NSAlert()
        a.messageText = "Reset to model"
        a.informativeText = "Remove this box's measured latency figures?\n\nIt will report the model's figures again."
        a.addButton(withTitle: "Cancel")
        a.addButton(withTitle: "OK")
        guard a.runModal() == .alertSecondButtonReturn else { return }
        PanelLatCalReset(Int32(index))
        has = false
        note = "Removed. This box reports the model's figures again."
    }
}

private struct LcCol { let title: String; let width: CGFloat }
private let kLcCols = [LcCol(title: "Rate", width: 80), LcCol(title: "USB poll", width: 80), LcCol(title: "Measured", width: 130),
                       LcCol(title: "In use", width: 120), LcCol(title: "Change", width: 70), LcCol(title: "Result", width: 90)]

struct LatCalDialog: View {
    @StateObject var ui: LatCalUI
    private let timer = Timer.publish(every: 0.25, on: .main, in: .common).autoconnect()

    private func frames(_ f: Int, _ rate: Int32) -> String {
        rate > 0 ? String(format: "%ld fr (%.2f ms)", f, 1000 * Double(f) / Double(rate)) : "\(f) fr"
    }

    private func cells(_ r: PanelLatCalRow) -> [String] {
        let rate = String(format: "%.1f kHz", Double(r.rate_hz) / 1000)
        let poll = r.alts_1ms != 0 ? "1 ms" : "0.5 ms"
        if r.state == PANEL_LATCAL_ROW_OK {
            return [rate, poll, frames(r.residual, r.rate_hz), frames(r.residual_used, r.rate_hz),
                    String(format: "%+ld fr", r.residual - r.residual_used), "ok (±\(r.spread))"]
        }
        return [rate, poll, "", "", "",
                r.state == PANEL_LATCAL_ROW_RUNNING ? "measuring…" : r.state == PANEL_LATCAL_ROW_FAILED ? "failed" : ""]
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Connect a cable from Line Out 1 (left) of the \(ui.family) to its Input 1, set Input 1 to line level "
               + "with the gain low, and close any program using this box.\nThe measurement plays noise from Line Out 1, "
               + "measures every sample rate at both USB poll settings, and takes about two to three minutes. Nothing "
               + "changes until you press Save.")
                .fixedSize(horizontal: false, vertical: true)
            HStack(spacing: 24) {
                Text("Input 1 level:")
                Text(ui.level)
            }
            .padding(.top, 14)
            VStack(spacing: 0) {
                HStack(spacing: 0) {
                    ForEach(kLcCols.indices, id: \.self) { c in
                        Text(kLcCols[c].title).frame(width: kLcCols[c].width, alignment: .leading).padding(.leading, 6)
                    }
                    Spacer(minLength: 0)
                }
                .padding(.vertical, 4)
                .background(Color.secondary.opacity(0.08))
                Divider()
                ScrollView {
                    VStack(spacing: 0) {
                        ForEach(Array(ui.rows.enumerated()), id: \.offset) { _, r in
                            let c = cells(r)
                            HStack(spacing: 0) {
                                ForEach(kLcCols.indices, id: \.self) { k in
                                    Text(c[k]).lineLimit(1).frame(width: kLcCols[k].width, alignment: .leading).padding(.leading, 6)
                                }
                                Spacer(minLength: 0)
                            }
                            .padding(.vertical, 2)
                        }
                    }
                }
            }
            .frame(height: 330)
            .background(Color(nsColor: .textBackgroundColor))
            .overlay(Rectangle().stroke(Color.secondary.opacity(0.4), lineWidth: 1))
            Text(ui.message).fixedSize(horizontal: false, vertical: true).frame(minHeight: 18, alignment: .topLeading)
            HStack {
                // Return starts or continues; it does not start a finished
                // measurement over (two to three minutes of noise).
                DialogButton(ui.goTitle, isDefault: !ui.started || ui.phase == Int(PANEL_LATCAL_LEVEL),
                             enabled: ui.goEnabled) { ui.go() }
                DialogButton("Save", enabled: ui.saveEnabled) { ui.save() }
                DialogButton("Reset to model", enabled: ui.resetEnabled) { ui.reset() }
                Spacer()
                DialogButton("Close") { WinDialog.close() }
            }
        }
        .padding(20)
        .frame(width: 640)
        .onReceive(timer) { _ in ui.tick() }
    }
}

extension WinDialog {
    static func calibrate(_ i: Int, state: PanelState) {
        var d = PanelDev()
        guard PanelDevGet(Int32(i), &d) != 0 else { return }
        let ui = LatCalUI(index: i, family: tupleString(d.label))
        run("Calibrate latency", LatCalDialog(ui: ui))
        // However it was closed (Close, the close box): a run in progress ends
        // with it - its noise stops, the box is put back as it was. Left
        // running, the level phase plays noise until a Continue nobody can press.
        ui.closed = true
        PanelLatCalCancel()
        state.reload()
    }
}
