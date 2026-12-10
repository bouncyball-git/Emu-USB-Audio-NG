// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// render-icon.swift - the project icon (windows/panel/emusbk_icon.svg, the
// icon's one source, also of emusbk_panel.ico) drawn to a PNG or an .icns -
// the Mac's counterpart of windows/panel/render-icon.ps1. AppKit draws the
// SVG itself at the size asked for, so no picture is scaled up from a bitmap.
//
//   render-icon --svg icon.svg --icns AppIcon.icns
//       the app icon: every size an .icns holds (16..1024, @1x and @2x),
//       the artwork on the macOS icon grid (824 of 1024, centred), as Apple's
//       own icons sit, so it is not bigger than every other icon in the Dock
//   render-icon --svg icon.svg --out pic.png --size S [--width W --height H]
//               [--left L] [--top T] [--background #RRGGBB] [--scale 2]
//       the icon at S points on a W x H canvas (default S x S): centred, or
//       at L / T from the left / top; transparent unless a background is
//       given. --scale 2 draws the pixels twice over and marks the PNG
//       144 dpi, so it shows at W x H points, sharp.

import AppKit

var args = Array(CommandLine.arguments.dropFirst())
func opt(_ name: String) -> String? {
    guard let i = args.firstIndex(of: name), i + 1 < args.count else { return nil }
    return args[i + 1]
}
func fail(_ s: String) -> Never { FileHandle.standardError.write((s + "\n").data(using: .utf8)!); exit(1) }

guard let svgPath = opt("--svg"), let svg = NSImage(contentsOfFile: svgPath) else { fail("render-icon: --svg <file> is needed and must load") }

/// One picture: `px` pixels square per point of the canvas.
func render(size: CGFloat, width: CGFloat, height: CGFloat, left: CGFloat?, top: CGFloat?,
            background: NSColor?, scale: CGFloat) -> Data {
    let pw = Int(width * scale), ph = Int(height * scale)
    guard let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: pw, pixelsHigh: ph, bitsPerSample: 8,
                                     samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                                     colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)
    else { fail("render-icon: no bitmap") }
    NSGraphicsContext.saveGraphicsState()
    let ctx = NSGraphicsContext(bitmapImageRep: rep)!
    NSGraphicsContext.current = ctx
    ctx.imageInterpolation = .high
    let canvas = NSRect(x: 0, y: 0, width: pw, height: ph)
    if let bg = background { bg.setFill(); canvas.fill() } else { NSColor.clear.setFill(); canvas.fill(using: .copy) }
    let s = size * scale
    let x = left.map { $0 * scale } ?? (CGFloat(pw) - s) / 2
    let yTop = top.map { $0 * scale } ?? (CGFloat(ph) - s) / 2
    svg.draw(in: NSRect(x: x, y: CGFloat(ph) - yTop - s, width: s, height: s), from: .zero, operation: .sourceOver, fraction: 1)
    NSGraphicsContext.restoreGraphicsState()
    rep.size = NSSize(width: width, height: height)       // 72 * scale dpi
    return rep.representation(using: .png, properties: [:])!
}

func color(_ hex: String?) -> NSColor? {
    guard let h = hex?.trimmingCharacters(in: CharacterSet(charactersIn: "#")), h.count == 6, let v = UInt32(h, radix: 16) else { return nil }
    return NSColor(srgbRed: CGFloat(v >> 16 & 0xFF) / 255, green: CGFloat(v >> 8 & 0xFF) / 255, blue: CGFloat(v & 0xFF) / 255, alpha: 1)
}

if let icns = opt("--icns") {
    let set = NSTemporaryDirectory() + "emusbk-\(getpid()).iconset"
    try? FileManager.default.removeItem(atPath: set)
    try! FileManager.default.createDirectory(atPath: set, withIntermediateDirectories: true)
    for pt in [16, 32, 128, 256, 512] {
        for sc in [1, 2] {
            let side = CGFloat(pt)
            let png = render(size: side * 824 / 1024, width: side, height: side, left: nil, top: nil,
                             background: nil, scale: CGFloat(sc))
            let name = sc == 1 ? "icon_\(pt)x\(pt).png" : "icon_\(pt)x\(pt)@2x.png"
            try! png.write(to: URL(fileURLWithPath: set + "/" + name))
        }
    }
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
    p.arguments = ["-c", "icns", set, "-o", icns]
    try! p.run(); p.waitUntilExit()
    try? FileManager.default.removeItem(atPath: set)
    exit(p.terminationStatus)
}

guard let out = opt("--out"), let size = opt("--size").flatMap(Double.init) else { fail("render-icon: --icns <file>, or --out <file> --size <points>") }
let w = opt("--width").flatMap(Double.init) ?? size, h = opt("--height").flatMap(Double.init) ?? size
let png = render(size: CGFloat(size), width: CGFloat(w), height: CGFloat(h),
                 left: opt("--left").flatMap(Double.init).map { CGFloat($0) },
                 top: opt("--top").flatMap(Double.init).map { CGFloat($0) },
                 background: color(opt("--background")), scale: CGFloat(opt("--scale").flatMap(Double.init) ?? 1))
do { try png.write(to: URL(fileURLWithPath: out)) } catch { fail("render-icon: \(error)") }
