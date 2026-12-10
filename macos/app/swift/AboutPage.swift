// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// AboutPage.swift - the About tab: the Windows panel's (the project, the
// suite's version and its parts, the third-party code), with the Mac's parts.

import SwiftUI
import AppKit

struct AboutView: View {
    private struct Part: Identifiable {
        let id = UUID()
        let role: String, file: String, path: String, version: () -> String
    }

    private static func plistVersion(_ bundle: String) -> String {
        (NSDictionary(contentsOfFile: bundle + "/Contents/Info.plist")?["CFBundleShortVersionString"] as? String)
            ?? (NSDictionary(contentsOfFile: bundle + "/Contents/Info.plist")?["CFBundleVersion"] as? String) ?? "not installed"
    }

    private let parts = [
        Part(role: "Control panel:", file: "E-MU USB.app", path: "/Applications/E-MU USB.app/Contents/MacOS/emusbk-panel",
             version: { (Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String) ?? "–" }),
        Part(role: "Hub service:", file: "emusbk-hubd", path: "/Library/Application Support/emusbk/emusbk-hubd",
             version: { let v = cString(32) { PanelVersion($0, $1) }; return v.isEmpty ? "not running" : v }),
        Part(role: "HAL plug-in:", file: "emusbk.driver", path: "/Library/Audio/Plug-Ins/HAL/emusbk.driver/Contents/MacOS/emusbk",
             version: { AboutView.plistVersion("/Library/Audio/Plug-Ins/HAL/emusbk.driver") }),
        Part(role: "MIDI driver:", file: "emusbk.plugin", path: "/Library/Audio/MIDI Drivers/emusbk.plugin/Contents/MacOS/emusbk_midi",
             version: { AboutView.plistVersion("/Library/Audio/MIDI Drivers/emusbk.plugin") }),
        Part(role: "Netplay:", file: "emusbk Netplay.app", path: "/Applications/emusbk Netplay.app/Contents/MacOS/emusbk-netplayd",
             version: { AboutView.plistVersion("/Applications/emusbk Netplay.app") }),
    ]

    /// The installed suite's number - the package's receipt, as Windows
    /// reads its uninstall key's DisplayVersion: never compiled in, since a
    /// panel unchanged across releases keeps its own number. The hidden
    /// part's receipt first (installed whatever was chosen), then Routing's
    /// (a package from before 2026-12-09). nil: not installed from it.
    private static func suiteVersion() -> String? {
        for id in ["com.emusbk.common.pkg", "com.emusbk.pkg"] {
            if let v = NSDictionary(contentsOfFile: "/var/db/receipts/\(id).plist")?["PackageVersion"] as? String { return v }
        }
        return nil
    }

    private func size(_ p: String) -> String {
        guard let n = (try? FileManager.default.attributesOfItem(atPath: p))?[.size] as? Int else { return "–" }
        return n >= 1_000_000 ? String(format: "%.1f MB", Double(n) / 1e6) : "\(n / 1000) KB"
    }

    private func date(_ p: String) -> String {
        guard let d = (try? FileManager.default.attributesOfItem(atPath: p))?[.modificationDate] as? Date else { return "–" }
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd"
        return f.string(from: d)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            // The project icon (emusbk_icon.svg), beside the project's lines.
            HStack(alignment: .center, spacing: 14) {
                if let icon = PanelIcon.svg {
                    Image(nsImage: icon).resizable().interpolation(.high).frame(width: 64, height: 64)
                }
                Grid(alignment: .leading, horizontalSpacing: 8, verticalSpacing: 6) {
                    GridRow { Text("Project:").bold(); Text("Emu USB Audio NG (GPLv3), © 2026 Bouncyball.") }
                    GridRow {
                        Text("Github:").bold()
                        Link("https://github.com/bouncyball-git/Emu-USB-Audio-NG", destination: URL(string: "https://github.com/bouncyball-git/Emu-USB-Audio-NG")!)
                    }
                }
            }
            Text(AboutView.suiteVersion().map { "Emusbk Suite for macOS v\($0)" }
                 ?? "Emusbk Suite for macOS (development install, not from the package)").bold()
            Grid(alignment: .leading, horizontalSpacing: 24, verticalSpacing: 6) {
                GridRow { Text(""); Text("Filename").foregroundStyle(.secondary); Text("Size").foregroundStyle(.secondary)
                          Text("Date").foregroundStyle(.secondary); Text("Version").foregroundStyle(.secondary) }
                ForEach(parts) { p in
                    GridRow {
                        Text(p.role).foregroundStyle(.secondary).gridColumnAlignment(.trailing)
                        Text(p.file)
                        Text(size(p.path)).gridColumnAlignment(.trailing)
                        Text(date(p.path))
                        Text(p.version())
                    }
                }
            }
            .padding(.leading, 30)
            Text("Third-party code:").bold()
            VStack(alignment: .leading, spacing: 6) {
                Text("r8brain-free-src (c) Aleksey Vaneev - sample-rate conversion in the mixer. MIT.")
                Text("The Mac driver's design draws on emu-apple-silicon's findings (FINDINGS.md).")
            }
            .padding(.leading, 30)
            Spacer()
            HStack {
                Spacer()
                Button("Help") {
                    NSWorkspace.shared.open(URL(string: "https://github.com/bouncyball-git/Emu-USB-Audio-NG")!)
                }
            }
        }
        .padding(16)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .background(RoundedRectangle(cornerRadius: 8).fill(Color.secondary.opacity(0.05)))
    }
}
