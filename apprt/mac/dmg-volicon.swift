// The release disk image's volume icon (apprt/mac/dmg.sh): the app icon in macOS's rounded shape. Finder rounds an
// app's icon itself, but shows a volume icon as it is, so the square iOS artwork is masked here.
//   xcrun swift apprt/mac/dmg-volicon.swift <icon-1024.png> <out.iconset>
// Shape after Apple's macOS icon grid: an 824 pt rounded square (corner radius 185) centred on a 1024 canvas.
import AppKit

let a = CommandLine.arguments
guard a.count == 3, let src = NSImage(contentsOfFile: a[1]) else {
    FileHandle.standardError.write("usage: dmg-volicon.swift icon-1024.png out.iconset\n".data(using: .utf8)!)
    exit(1)
}
try? FileManager.default.createDirectory(atPath: a[2], withIntermediateDirectories: true)

func render(_ px: Int) -> Data {
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px, bitsPerSample: 8,
                               samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                               bytesPerRow: 0, bitsPerPixel: 0)!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    NSGraphicsContext.current?.imageInterpolation = .high
    let k = CGFloat(px) / 1024
    let body = NSRect(x: 100 * k, y: 100 * k, width: 824 * k, height: 824 * k)
    let shape = NSBezierPath(roundedRect: body, xRadius: 185 * k, yRadius: 185 * k)
    // A soft shadow under it, as macOS draws app icons.
    let sh = NSShadow()
    sh.shadowColor = NSColor(white: 0, alpha: 0.3); sh.shadowOffset = NSSize(width: 0, height: -10 * k); sh.shadowBlurRadius = 20 * k
    NSGraphicsContext.saveGraphicsState(); sh.set(); NSColor.black.setFill(); shape.fill(); NSGraphicsContext.restoreGraphicsState()
    shape.addClip()
    src.draw(in: body, from: .zero, operation: .copy, fraction: 1)
    NSGraphicsContext.restoreGraphicsState()
    return rep.representation(using: .png, properties: [:])!
}

for s in [16, 32, 128, 256, 512] {
    try! render(s).write(to: URL(fileURLWithPath: "\(a[2])/icon_\(s)x\(s).png"))
    try! render(s * 2).write(to: URL(fileURLWithPath: "\(a[2])/icon_\(s)x\(s)@2x.png"))
}
