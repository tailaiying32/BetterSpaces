// Draws the BetterSpaces app icon and writes icon/BetterSpaces.icns.
// Run from the project folder:  swift icon/make-icon.swift
//
// The picture: a strip of three desktops seen through the icon's window. The middle one is
// in focus and its neighbours run off the edges.
import AppKit

let outDir = URL(fileURLWithPath: CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "icon")
let iconset = outDir.appendingPathComponent("BetterSpaces.iconset")
try? FileManager.default.removeItem(at: iconset)
try FileManager.default.createDirectory(at: iconset, withIntermediateDirectories: true)

func color(_ hex: UInt32, _ alpha: CGFloat = 1) -> CGColor {
    CGColor(red: CGFloat((hex >> 16) & 0xFF) / 255, green: CGFloat((hex >> 8) & 0xFF) / 255,
            blue: CGFloat(hex & 0xFF) / 255, alpha: alpha)
}

// Everything is laid out on a 1024 canvas and scaled, following Apple's macOS icon grid:
// an 824pt rounded square centred on the canvas.
func draw(_ ctx: CGContext, size: CGFloat) {
    ctx.scaleBy(x: size / 1024, y: size / 1024)
    let rgb = CGColorSpaceCreateDeviceRGB()
    let body = CGRect(x: 100, y: 100, width: 824, height: 824)
    let bodyPath = CGPath(roundedRect: body, cornerWidth: 185, cornerHeight: 185, transform: nil)

    // Soft shadow under the body
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -10), blur: 24, color: color(0x000000, 0.30))
    ctx.addPath(bodyPath)
    ctx.setFillColor(color(0x2F56C8))
    ctx.fillPath()
    ctx.restoreGState()

    ctx.saveGState()
    ctx.addPath(bodyPath)
    ctx.clip()

    // Background
    let bg = CGGradient(colorsSpace: rgb, colors: [color(0x6AA0FF), color(0x2B4FC4)] as CFArray,
                        locations: [0, 1])!
    ctx.drawLinearGradient(bg, start: CGPoint(x: 512, y: 924), end: CGPoint(x: 512, y: 100), options: [])

    // Three desktops in a row; the outer two are cut off by the icon's edge
    let w: CGFloat = 430, h: CGFloat = 290, gap: CGFloat = 46
    let y: CGFloat = 512 - h / 2
    for i in -1...1 {
        let x = 512 - w / 2 + CGFloat(i) * (w + gap)
        let rect = CGRect(x: x, y: y, width: w, height: h)
        let path = CGPath(roundedRect: rect, cornerWidth: 44, cornerHeight: 44, transform: nil)
        ctx.saveGState()
        if i == 0 {
            ctx.setShadow(offset: CGSize(width: 0, height: -14), blur: 36, color: color(0x10235F, 0.45))
            ctx.addPath(path)
            ctx.setFillColor(color(0xFFFFFF))
            ctx.fillPath()
        } else {
            ctx.addPath(path)
            ctx.setFillColor(color(0xFFFFFF, 0.38))
            ctx.fillPath()
        }
        ctx.restoreGState()
    }

    ctx.restoreGState()
}

func png(_ pixels: Int) -> Data {
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: pixels, pixelsHigh: pixels,
                               bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                               colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    let gc = NSGraphicsContext(bitmapImageRep: rep)!
    draw(gc.cgContext, size: CGFloat(pixels))
    gc.flushGraphics()
    return rep.representation(using: .png, properties: [:])!
}

for (points, scale) in [(16, 1), (16, 2), (32, 1), (32, 2), (128, 1), (128, 2), (256, 1), (256, 2), (512, 1), (512, 2)] {
    let name = scale == 1 ? "icon_\(points)x\(points).png" : "icon_\(points)x\(points)@2x.png"
    try png(points * scale).write(to: iconset.appendingPathComponent(name))
}

let task = Process()
task.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
task.arguments = ["-c", "icns", iconset.path, "-o", outDir.appendingPathComponent("BetterSpaces.icns").path]
try task.run()
task.waitUntilExit()
try? FileManager.default.removeItem(at: iconset)
print(task.terminationStatus == 0 ? "Wrote \(outDir.path)/BetterSpaces.icns" : "iconutil failed")
