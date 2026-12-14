// The release disk image's window background (apprt/mac/dmg.sh): a soft light backdrop and an arrow from the app
// to the Applications shortcut. Drawn here so no picture needs to live in git.
//   xcrun swift apprt/mac/dmg-background.swift <out.png> <scale> <width> <height> <appX> <appsX> <iconY>
// Points are the Finder window's content coordinates (origin top left); scale 2 draws the Retina picture.
import AppKit

let a = CommandLine.arguments
guard a.count == 8, let s = Double(a[2]), let w = Double(a[3]), let h = Double(a[4]),
      let x0 = Double(a[5]), let x1 = Double(a[6]), let y = Double(a[7]) else {
    FileHandle.standardError.write("usage: dmg-background.swift out.png scale width height appX appsX iconY\n".data(using: .utf8)!)
    exit(1)
}
let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(w * s), pixelsHigh: Int(h * s), bitsPerSample: 8,
                           samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                           bytesPerRow: 0, bitsPerPixel: 0)!
rep.size = NSSize(width: w, height: h)
NSGraphicsContext.saveGraphicsState()
NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
let flip = NSAffineTransform(); flip.translateX(by: 0, yBy: h); flip.scaleX(by: 1, yBy: -1); flip.concat()   // top-left origin

// Backdrop: dark grey, a touch darker at the bottom.
NSGradient(starting: NSColor(white: 0.22, alpha: 1), ending: NSColor(white: 0.16, alpha: 1))!
    .draw(in: NSRect(x: 0, y: 0, width: w, height: h), angle: 90)

// Arrow between the icons (they are 112 pt wide): a shaft and an open head, rounded, white.
let gap = 112 / 2 + 46.0
let from = x0 + gap, to = x1 - gap, head = 14.0
let p = NSBezierPath()
p.move(to: NSPoint(x: from, y: y)); p.line(to: NSPoint(x: to, y: y))
p.move(to: NSPoint(x: to - head, y: y - head)); p.line(to: NSPoint(x: to, y: y)); p.line(to: NSPoint(x: to - head, y: y + head))
p.lineWidth = 6; p.lineCapStyle = .round; p.lineJoinStyle = .round
NSColor(white: 1, alpha: 0.9).setStroke()
p.stroke()

NSGraphicsContext.restoreGraphicsState()
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: a[1]))
