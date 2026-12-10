// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// WinLook.swift - what every page shares with the Windows panel's look
// (docs/macos-plan.md, step 5): its colours, and its titled group box. The
// Windows panel is the reference for the Mac's and the Linux app's layout;
// the Mac draws it with its own controls.

import SwiftUI
import AppKit

extension Color {
    /// 0xRRGGBB, as the Windows panel's code writes its colours.
    init(rgb: UInt32, _ alpha: Double = 1) {
        self.init(.sRGB, red: Double((rgb >> 16) & 0xFF) / 255, green: Double((rgb >> 8) & 0xFF) / 255,
                  blue: Double(rgb & 0xFF) / 255, opacity: alpha)
    }
    static let winGreen = Color(rgb: 0x1E8E3E)      // routes, member names, DST
    static let winRed   = Color(rgb: 0xC42B1C)      // SRC, mute, record
    static let winBlue  = Color(rgb: 0x2A7AD9)      // master, on-states
    static let winAmber = Color(rgb: 0xE0A12B)      // solo, -6 dB
    static let winTeal  = Color(rgb: 0x00946E)      // status labels
    static let winTitle = Color(rgb: 0x005AD1)      // status titles, links

    /// A mix's colour - the Mixer's Mix buttons and the Router's mix dots
    /// alike. Every mix has one, from the system palette so it reads in
    /// light and dark (owner, 2026-11-30); Windows draws the same hues
    /// since 2026-12-07 (EmuMixColorRgb, their light values).
    static func mix(_ m: Int) -> Color { Color(nsColor: NSColor.mix(m)) }
}

extension NSColor {
    /// A mix's colour (Color.mix), for AppKit: the mix menus' circles.
    static func mix(_ m: Int) -> NSColor {
        switch m {
        case 0:  return .systemGreen
        case 1:  return .systemPurple
        case 2:  return .systemOrange
        case 3:  return .systemTeal
        default: return .systemPink     // All
        }
    }
}

/// The Windows panel's titled frame (" Detected devices ... ", " Routing
/// matrix ", " Channels "...): the caption above, the content inside a
/// light border - on the main window's pages over a slightly brighter grey
/// than the window (winGroupFill), the dialogs' plain.
struct WinGroup<Content: View>: View {
    let title: String
    @ViewBuilder var content: Content
    @Environment(\.winGroupFill) private var fill

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            Text(title).font(.callout).foregroundStyle(.secondary)
            content
                .padding(8)
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
                .background(RoundedRectangle(cornerRadius: 4).fill(fill ? Color.white.opacity(0.045) : Color.clear))
                .overlay(RoundedRectangle(cornerRadius: 4).stroke(Color.secondary.opacity(0.35), lineWidth: 1))
        }
    }
}

private struct WinGroupFillKey: EnvironmentKey { static let defaultValue = false }
extension EnvironmentValues {
    /// The group boxes' brighter inside (the main window's pages).
    var winGroupFill: Bool {
        get { self[WinGroupFillKey.self] }
        set { self[WinGroupFillKey.self] = newValue }
    }
}

/// A menu of numbered items - the mixes, the pairs - popped at the pointer,
/// in the menu font with TABULAR digits (AppKit's menus take no SwiftUI
/// environment, and with proportional ones "Mix1" and "Mix2" were not the
/// same width) and the menu's own checkmarks. nil is a separator.
struct DigitMenuItem {
    let title: String
    let on: Bool
    var dot: NSColor? = nil         // a mix's colour: a circle before the title
    let action: () -> Void
}

enum DigitMenu {
    private final class Target: NSObject {
        var acts: [() -> Void] = []
        @objc func run(_ i: NSMenuItem) { if i.tag >= 0 && i.tag < acts.count { acts[i.tag]() } }
    }

    static func pop(_ items: [DigitMenuItem?]) {
        let menu = NSMenu()
        let t = Target()
        let font = NSFont.monospacedDigitSystemFont(ofSize: NSFont.menuFont(ofSize: 0).pointSize, weight: .regular)
        for item in items {
            guard let item = item else { menu.addItem(.separator()); continue }
            let m = NSMenuItem(title: item.title, action: #selector(Target.run(_:)), keyEquivalent: "")
            // A mix's circle is a coloured "●" in the title, on every mix -
            // the ticked one too (owner): this macOS draws no item images in
            // these menus (measured: none, with or without the state column).
            let t2 = NSMutableAttributedString()
            if let c = item.dot {
                t2.append(NSAttributedString(string: "●", attributes: [.font: font, .foregroundColor: c]))
                t2.append(NSAttributedString(string: "  ", attributes: [.font: font]))
            }
            t2.append(NSAttributedString(string: item.title, attributes: [.font: font]))
            m.attributedTitle = t2
            m.state = item.on ? .on : .off
            m.tag = t.acts.count
            m.target = t
            t.acts.append(item.action)
            menu.addItem(m)
        }
        withExtendedLifetime(t) { _ = menu.popUp(positioning: nil, at: NSEvent.mouseLocation, in: nil) }
    }
}

/// The Windows dialogs' drop-down list: a popup of a FIXED width (SwiftUI's
/// Picker hugs its text), its items each with a value and, as Windows greys
/// a combo item, whether it can be chosen.
struct WinCombo<T: Hashable>: NSViewRepresentable {
    struct Item { let value: T; let title: String; var enabled = true }
    let items: [Item]
    @Binding var selection: T
    var width: CGFloat

    func makeNSView(context: Context) -> NSPopUpButton {
        let b = NSPopUpButton(frame: .zero, pullsDown: false)
        b.autoenablesItems = false
        b.target = context.coordinator
        b.action = #selector(Coordinator.picked(_:))
        return b
    }

    func updateNSView(_ b: NSPopUpButton, context: Context) {
        context.coordinator.parent = self
        // ONE MENU ITEM PER ITEM, duplicate titles included (2026-12-01).
        // addItems(withTitles:) merges equal titles, so a list holding two
        // endpoints of one name (a Netplay's outputs) left the menu
        // shorter than `items`, and item(at:) past its end raised - the
        // panel crashed. Built item by item, the menu is always as long.
        if b.numberOfItems != items.count || b.itemTitles != items.map(\.title) {
            b.removeAllItems()
            for it in items {
                let mi = NSMenuItem(title: it.title, action: nil, keyEquivalent: "")
                b.menu?.addItem(mi)
            }
        }
        for (k, it) in items.enumerated() where k < b.numberOfItems { b.item(at: k)?.isEnabled = it.enabled }
        if let k = items.firstIndex(where: { $0.value == selection }), k < b.numberOfItems, b.indexOfSelectedItem != k {
            b.selectItem(at: k)
        }
        b.isEnabled = context.environment.isEnabled
    }

    func sizeThatFits(_ proposal: ProposedViewSize, nsView: NSPopUpButton, context: Context) -> CGSize? {
        CGSize(width: width, height: nsView.intrinsicContentSize.height)
    }

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    final class Coordinator: NSObject {
        var parent: WinCombo
        init(_ p: WinCombo) { parent = p }
        @objc func picked(_ b: NSPopUpButton) {
            let k = b.indexOfSelectedItem
            guard k >= 0, k < parent.items.count else { return }
            parent.selection = parent.items[k].value
            // A refused pick (the binding said no) puts the old one back.
            onMainLoop { [weak b] in
                guard let b = b, let i = self.parent.items.firstIndex(where: { $0.value == self.parent.selection }),
                      i < b.numberOfItems else { return }
                if b.indexOfSelectedItem != i { b.selectItem(at: i) }
            }
        }
    }
}
