// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// StatusPage.swift - the Status tab: the Windows panel's "Live status"
// (emusbk_panel_status.c) - its sections, coloured by its per-line rules - and
// the row below it: the hub service, Show load, Notifications, pause.

import SwiftUI
import AppKit

final class StatusUI: ObservableObject {
    @Published var paused = false
    @Published var frozen = ""
    @Published var busy: String?               // "Starting" / "Stopping" / "Restarting"
}

struct StatusView: View {
    @EnvironmentObject var state: PanelState
    @StateObject private var ui = StatusUI()

    var body: some View {
        _ = state.statusGeneration
        let text = ui.paused ? ui.frozen : (ui.busy.map { "\($0)…\n" } ?? cString(32768) { PanelStatusText($0, $1) })
        return VStack(alignment: .leading, spacing: 10) {
            WinGroup(title: "Live status") {
                ScrollView {
                    Text(Self.colour(text))
                        .font(.system(size: 12, design: .monospaced))
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(4)
                }
            }
            HStack(spacing: 10) {
                Text("Hub service:").foregroundColor(state.hubAnswers ? .winTeal : Color(rgb: 0xD11C1C))
                    .help({ let p = PanelHubdPid(); return p > 0 ? "Running, pid \(p)" : (state.hubAnswers ? "Running" : "Stopped") }())
                Button("Start") { service("Starting", "launchctl bootstrap system /Library/LaunchDaemons/com.emusbk.hubd.plist") }
                    .disabled(state.hubAnswers)
                    .help(Tip.svcStart)
                Button("Restart") { service("Restarting", "launchctl kickstart -k system/com.emusbk.hubd") }
                    .disabled(!state.hubAnswers)
                    .help(Tip.svcRestart)
                Button("Stop") {
                    guard winConfirm("Stop the hub service?",
                                     "Every box and virtual device stops until it is started again.") else { return }
                    service("Stopping", "launchctl bootout system/com.emusbk.hubd")
                }
                .disabled(!state.hubAnswers)
                .help(Tip.svcStop)
                Toggle("Show load", isOn: Binding(get: { PanelShowLoad() != 0 }, set: { PanelSetShowLoad($0 ? 1 : 0); state.reload() }))
                    .help(Tip.load)
                Spacer()
                Button("Notifications...") { DispatchQueue.main.async { WinDialog.run("Notifications", NotificationsDialog()) } }
                    .help(Tip.notices)
                Button {
                    ui.paused.toggle()
                    if ui.paused { ui.frozen = text }
                } label: { Image(systemName: ui.paused ? "play.fill" : "pause.fill") }
                .help(Tip.pause(ui.paused))
            }
        }
    }

    // The service is the LaunchDaemon com.emusbk.hubd: starting and stopping it
    // needs an administrator, asked by macOS.
    private func service(_ verb: String, _ cmd: String) {
        ui.busy = verb
        DispatchQueue.global().async {
            let src = "do shell script \"\(cmd)\" with administrator privileges"
            var err: NSDictionary?
            NSAppleScript(source: src)?.executeAndReturnError(&err)
            DispatchQueue.main.asyncAfter(deadline: .now() + 2) {
                ui.busy = nil
                state.reload()
                if let e = err, (e[NSAppleScript.errorNumber] as? Int) != -128 {
                    winAlert("\(verb) the hub service failed: \(e[NSAppleScript.errorMessage] ?? "")")
                }
            }
        }
    }

    // The Windows pane's colours (StatusColorLine): titles blue, a problem
    // line bold red, labels teal, the rest grey.
    static func colour(_ text: String) -> AttributedString {
        var out = AttributedString()
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            let l = String(line)
            let indent = l.prefix(while: { $0 == " " }).count
            var a = AttributedString(l + "\n")
            if l.hasPrefix("Starting") || l.hasPrefix("Stopping") || l.hasPrefix("Restarting") {
                a.foregroundColor = Color(rgb: 0xD96C00)
            } else if ["PROBLEM", "AT LIMIT", "SILENT", "NOT rate-corrected", "NOT RESPONDING"].contains(where: { l.contains($0) }) {
                a.foregroundColor = Color(rgb: 0xD11C1C)
                a.font = .system(size: 12, weight: .bold, design: .monospaced)
            } else if indent == 0 && !l.isEmpty {
                a.foregroundColor = .winTitle
            } else if indent <= 3 && !l.trimmingCharacters(in: .whitespaces).isEmpty {
                let head = String(l.prefix(12)), rest = String(l.dropFirst(12))
                var h = AttributedString(head); h.foregroundColor = .winTeal
                var r = AttributedString(rest + "\n"); r.foregroundColor = .secondary
                a = h + r
            } else if indent <= 5 {
                a.foregroundColor = .winTeal
            } else {
                a.foregroundColor = .secondary
            }
            out += a
        }
        return out
    }
}
