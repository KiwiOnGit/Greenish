import SwiftUI

// The few things the shared views need that differ between the iPhone app (UIKit) and the Mac app (AppKit,
// apprt/mac). Everything else in ui/Sources is plain SwiftUI and builds for both.

#if os(macOS)
/// Bar background: drags the window (SwiftUI content takes the mouse, so the window's own background drag never
/// sees it).
struct WindowDragArea: NSViewRepresentable {
    final class V: NSView {
        override var mouseDownCanMoveWindow: Bool { true }
        override func mouseDown(with e: NSEvent) { window?.performDrag(with: e) }
    }
    /// Barely there, not clear: a see-through window lets clicks on clear pixels through to the window behind.
    func makeNSView(context: Context) -> V {
        let v = V()
        v.wantsLayer = true
        v.layer?.backgroundColor = NSColor(white: 0, alpha: 0.02).cgColor
        return v
    }
    func updateNSView(_ v: V, context: Context) {}
}

extension View {
    /// Mac window: dragging this view's background moves the window (the picker panel, the bar).
    func windowDrag() -> some View { background(WindowDragArea()) }
}

/// Mac window: the edges of a view (the picker panel) resize the window, as its own edges would. The window's owner
/// (apprt/mac StageWindowController) sets `drag`; it gets the dragged edges and the mouse's move since the press.
enum WindowResize {
    struct Edges: OptionSet { let rawValue: Int; static let left = Edges(rawValue: 1), right = Edges(rawValue: 2), bottom = Edges(rawValue: 4) }
    enum Phase { case began, changed, ended }
    static var drag: ((Phase, Edges, CGVector) -> Void)?
}

/// A view that sets its own cursor (cursor rects): views under it leave the cursor alone.
protocol OwnsCursor: NSView {}

private struct ResizeHandles: NSViewRepresentable {
    final class V: NSView, OwnsCursor {
        private let band: CGFloat = 10   // easier to find: the panel is the only visible edge in the picker
        private var edges: WindowResize.Edges = []
        private var start = NSPoint.zero
        override var isFlipped: Bool { true }
        private func edges(at p: NSPoint) -> WindowResize.Edges {
            var e: WindowResize.Edges = []
            if p.x < band { e.insert(.left) }
            if p.x > bounds.width - band { e.insert(.right) }
            if p.y > bounds.height - band { e.insert(.bottom) }
            return e
        }
        // Only the edge band is ours: the panel's buttons get every other click.
        override func hitTest(_ p: NSPoint) -> NSView? {
            guard let sv = superview else { return nil }
            return edges(at: convert(p, from: sv)).isEmpty ? nil : self
        }
        override func resetCursorRects() {
            let w = bounds.width, h = bounds.height
            let lr = NSCursor.resizeLeftRight, ud = NSCursor.resizeUpDown
            addCursorRect(NSRect(x: 0, y: 0, width: band, height: h - band), cursor: lr)
            addCursorRect(NSRect(x: w - band, y: 0, width: band, height: h - band), cursor: lr)
            addCursorRect(NSRect(x: band, y: h - band, width: w - 2 * band, height: band), cursor: ud)
            let diag: NSCursor
            if #available(macOS 15, *) { diag = .frameResize(position: .bottomRight, directions: .all) } else { diag = .crosshair }
            let diagL: NSCursor
            if #available(macOS 15, *) { diagL = .frameResize(position: .bottomLeft, directions: .all) } else { diagL = .crosshair }
            addCursorRect(NSRect(x: 0, y: h - band, width: band, height: band), cursor: diagL)
            addCursorRect(NSRect(x: w - band, y: h - band, width: band, height: band), cursor: diag)
        }
        override func mouseDown(with e: NSEvent) {
            edges = edges(at: convert(e.locationInWindow, from: nil))
            start = NSEvent.mouseLocation
            WindowResize.drag?(.began, edges, .zero)
        }
        override func mouseDragged(with e: NSEvent) {
            let m = NSEvent.mouseLocation
            WindowResize.drag?(.changed, edges, CGVector(dx: m.x - start.x, dy: m.y - start.y))
        }
        override func mouseUp(with e: NSEvent) {
            let m = NSEvent.mouseLocation
            WindowResize.drag?(.ended, edges, CGVector(dx: m.x - start.x, dy: m.y - start.y))
        }
    }
    func makeNSView(context: Context) -> V { V() }
    func updateNSView(_ v: V, context: Context) {}
}

extension View {
    func windowResizeHandles() -> some View { overlay(ResizeHandles()) }
}

import AppKit
typealias PlatformView = NSView

/// Mac pointer over a touch screen: a fingertip-sized circle (soft fill, light ring with a dark edge so it shows on
/// light and dark screens), centred on the touch point. Same look as the 2D screen view's (display_macapp.mm).
/// While pressed (a finger down) it shrinks a little and fills in, with a short linear transition both ways.
enum TouchCursor {
    private static let steps = 8, duration = 0.12
    private static let frames = (0...steps).map { make(Double($0) / Double(steps)) }
    private static var level = 0.0, target = 0.0   // 0 up, 1 pressed
    private static var timer: Timer?
    static var current: NSCursor { frames[Int((level * Double(steps)).rounded())] }

    /// Finger down / up. Up with the pointer off the screen: the arrow at once.
    static func press(_ down: Bool, over: Bool = true) {
        target = down ? 1 : 0
        guard over else { level = 0; timer?.invalidate(); timer = nil; NSCursor.arrow.set(); return }
        current.set()
        guard timer == nil else { return }
        let dt = 1.0 / 120
        let t = Timer(timeInterval: dt, repeats: true) { t in
            let step = dt / duration
            level = target > level ? min(target, level + step) : max(target, level - step)
            current.set()
            if level == target { t.invalidate(); timer = nil }
        }
        RunLoop.main.add(t, forMode: .common)   // keeps running while the mouse is held (event tracking)
        timer = t
    }

    private static func make(_ k: Double) -> NSCursor {
        let d: CGFloat = 30, inset = 2 + 3 * k   // same image size: the hot spot stays centred
        let img = NSImage(size: NSSize(width: d, height: d), flipped: false) { r in
            let c = NSBezierPath(ovalIn: r.insetBy(dx: inset, dy: inset))
            NSColor(white: 1, alpha: 0.22 + 0.33 * k).setFill(); c.fill()
            NSColor(white: 0, alpha: 0.45).setStroke(); c.lineWidth = 3; c.stroke()
            NSColor(white: 1, alpha: 0.95).setStroke(); c.lineWidth = 1.5; c.stroke()
            return true
        }
        return NSCursor(image: img, hotSpot: NSPoint(x: d / 2, y: d / 2))
    }
}

typealias PlatformImage = NSImage

/// The emulator's screen view. Nothing above it takes clicks, so every drag reaches the guest.
struct ScreenHost: NSViewRepresentable {
    let view: NSView
    func makeNSView(context: Context) -> NSView { view }
    func updateNSView(_ v: NSView, context: Context) {}
}

extension Image {
    init(platformImage: NSImage) { self.init(nsImage: platformImage) }
}

enum Haptic {
    static func light() {}
    static func medium() {}
}

enum PlatformInfo {
    static let isMac = true
    static let isPad = false
    /// The window's toolbar and menu bar carry the phone's controls (apprt/mac/MacUI.swift): no corner menu on the
    /// stage, and Settings is its own window instead of a sheet.
    static let windowChrome = true
    /// Where an IPSW can be dropped in to skip the download (apprt/mac/host.mm ipsw_source).
    static let ipswHint = "An .ipsw in Downloads or in Purplish's Application Support folder is used instead, if there is one."
    static let hostName = "this Mac"
    static let documentsURL: URL = {
        let u = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0].appendingPathComponent("Purplish")
        try? FileManager.default.createDirectory(at: u, withIntermediateDirectories: true)
        return u
    }()
    /// The app is in front (the JIT wait only counts then; the Mac never waits for JIT).
    static var isActive: Bool { NSApplication.shared.isActive }
    static let didBecomeActive = NSApplication.didBecomeActiveNotification
    static let willResignActive = NSApplication.willResignActiveNotification
}

extension View {
    /// Full-screen phone chrome on the iPhone; nothing on the Mac.
    func phoneChrome(hidden: Bool) -> some View { self }
    func phoneScreenChrome() -> some View { self }
    /// Sheets need a size on the Mac.
    func sheetFrame() -> some View { frame(width: 420, height: 680) }
}

#else
extension View {
    func windowDrag() -> some View { self }
    func windowResizeHandles() -> some View { self }
}
import UIKit
typealias PlatformView = UIView
typealias PlatformImage = UIImage

/// The emulator's screen view. Nothing above it takes touches, so every finger reaches the guest.
struct ScreenHost: UIViewRepresentable {
    let view: UIView
    func makeUIView(context: Context) -> UIView { view }
    func updateUIView(_ v: UIView, context: Context) {}
}

extension Image {
    init(platformImage: UIImage) { self.init(uiImage: platformImage) }
}

enum Haptic {
    // Button presses: medium at full strength (light felt too faint on the Home button).
    static func light() { UIImpactFeedbackGenerator(style: .medium).impactOccurred(intensity: 1.0) }
    static func medium() { UIImpactFeedbackGenerator(style: .heavy).impactOccurred() }   // ring switch: a step above buttons
}

enum PlatformInfo {
    static let isMac = false
    static let windowChrome = false
    /// iPad host: the window can be any size (Split View, Stage Manager) and turn to landscape; there is room for the
    /// whole phone at real size.
    static let isPad = UIDevice.current.userInterfaceIdiom == .pad
    static let ipswHint = "An .ipsw in Purplish's Documents folder (Files app) is used instead, if there is one."
    static let hostName = isPad ? "this iPad" : "this iPhone"
    static let documentsURL = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
    static var isActive: Bool { UIApplication.shared.applicationState == .active }
    static let didBecomeActive = UIApplication.didBecomeActiveNotification
    static let willResignActive = UIApplication.willResignActiveNotification
}

extension View {
    func phoneChrome(hidden: Bool) -> some View { statusBarHidden(hidden) }
    func phoneScreenChrome() -> some View { persistentSystemOverlays(.hidden).defersSystemGestures(on: .vertical) }   // edge swipes reach iOS first (Control Center, Notification Center)
    func sheetFrame() -> some View { self }
}
#endif

/// Mac device window: the stage draws no black backdrop, so the window shows through around the phone.
private struct ClearStageKey: EnvironmentKey { static let defaultValue = false }
extension EnvironmentValues {
    var clearStage: Bool {
        get { self[ClearStageKey.self] }
        set { self[ClearStageKey.self] = newValue }
    }
}
