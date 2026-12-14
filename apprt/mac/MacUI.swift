import AppKit
import SwiftUI
import UniformTypeIdentifiers

// Mac app: one see-through window holding the shared 3D stage (ui/Sources RootView: picker, restore on the phone,
// the running phone), like Simulator. A glass bar floats above the phone: the device menu and Settings while iOS is
// off (the picker panel under the phone has the iOS version, colours and Power On), the phone's buttons while it
// runs. The window hugs the phone at the stage's Mac layout (PhoneView.tight) and grows below it for the picker
// panel. The one stage stays up throughout, so power on/off is the stage's own animation.

enum MacActions {
    /// Rotate: portrait <-> turned a quarter right (its top to the right). iOS 4 and later: the guest needs the
    /// accelerometer to follow (native/main.cpp motion_sensors).
    static func canRotate(_ m: EmuModel) -> Bool {
        let up = m.showPhone && (m.phase == .running || m.phase == .booting)
        let os = Int(m.osVersion.split(separator: ".").first ?? "") ?? 0
        return up && os >= 4
    }
    static func rotate(_ m: EmuModel) {
        guard canRotate(m) else { return }
        m.rotation = m.rotation == 0 ? -1 : 0
    }
    static func tap(_ m: EmuModel, _ b: HWButton) {
        m.backend.button(b, down: true)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) { m.backend.button(b, down: false) }
    }

    static func pickIPA(_ m: EmuModel) {
        let p = NSOpenPanel()
        p.allowsMultipleSelection = false
        p.canChooseDirectories = false
        p.allowedContentTypes = ipaTypes
        p.message = "Choose an iOS app (.ipa) to install"
        if p.runModal() == .OK, let u = p.urls.first { m.installIPA(from: u) }
    }

    static func screenshot() {
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd 'at' HH.mm.ss"
        let desk = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask)[0]
        let url = desk.appendingPathComponent("Purplish \(f.string(from: Date())).png")
        _ = purplish_save_png(url.path)
    }
}

/// Settings sheet (⌘, or the bar's gear): Mac tabs over the same model the iPhone app's settings pages use.
struct MacSettingsView: View {
    @EnvironmentObject var m: EmuModel
    @State private var tab = Tab.device
    enum Tab: String, CaseIterable { case device = "Device", graphics = "Graphics", storage = "Storage", about = "About" }

    var body: some View {
        VStack(spacing: 0) {
            Picker("", selection: $tab) {
                ForEach(Tab.allCases, id: \.self) { Text($0.rawValue).tag($0) }
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .fixedSize()
            .padding(.top, 16)
            .padding(.bottom, 4)

            Group {
                switch tab {
                case .device: DeviceSettingsTab()
                case .graphics: GraphicsSettingsTab()
                case .storage: NavigationStack { StoragePage() }
                case .about: AboutSettingsTab()
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)

            Divider()
            HStack {
                Spacer()
                Button("Done") { m.showSettings = false }.keyboardShortcut(.defaultAction)
            }
            .padding(12)
        }
        .frame(maxWidth: 400, maxHeight: 540)   // a card in the phone's window: as big as the window allows
        .clipShape(RoundedRectangle(cornerRadius: 16, style: .continuous))
    }
}

private struct DeviceSettingsTab: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Form {
            DeviceOptionsSection()
        }
        .formStyle(.grouped)
    }
}

private struct GraphicsSettingsTab: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Form {
            Section {
                Picker("Upscaling", selection: $m.upscaler) {
                    Text("Sharp (FSR)").tag(Upscaler.sharp)
                    Text("Smooth").tag(Upscaler.smooth)
                }
                if m.upscaler == .sharp {
                    Picker("Sharpness", selection: $m.sharpness) {
                        ForEach(Sharpness.allCases, id: \.self) { Text($0.title).tag($0) }
                    }
                }
            } footer: {
                Text(m.upscaler == .sharp
                     ? "Sharp uses AMD FSR to keep edges and text crisp when the screen is shown bigger than its own size."
                     : "Smooth scales with simple filtering. Softer, but never adds sharpening.")
            }
            Section {
                Toggle("120 Hz Refresh", isOn: $m.hz120)
                Toggle(isOn: $m.hz120FrameGen) {
                    Text("Frame Generation")
                    Text("Games held to 60 Hz shown at 120 Hz")
                }
                .disabled(!m.hz120)
            } header: {
                Text("Experimental")
            } footer: {
                Text("iOS 6 only. Applies the next time iOS starts.")
            }
            Section("Debug") {
                Toggle("Show FPS", isOn: $m.showFPS)
            }
        }
        .formStyle(.grouped)
    }
}

private struct AboutSettingsTab: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Form {
            Section {
                VStack(spacing: 6) {
                    Image(nsImage: NSApp.applicationIconImage)   // the app icon (build.sh puts it in the bundle)
                        .resizable().interpolation(.high)
                        .frame(width: 96, height: 96)
                    Text("Purplish").font(.title2.bold())
                }
                .frame(maxWidth: .infinity)
                .padding(.vertical, 6)
            }
            Section {
                LabeledContent("Version") { Text(SettingsPage.versionText.replacingOccurrences(of: "Purplish ", with: "")) }
                if m.perfLog && !m.status.isEmpty {
                    LabeledContent("Status") { Text(m.status).font(.system(.caption, design: .monospaced)).lineLimit(2) }
                }
            }
            Section {
                LabeledContent("Log") {
                    ShareLink(item: RunLog(), preview: SharePreview("Purplish log", image: Image(systemName: "doc.text"))) {
                        Text("Share Log…")
                    }
                }
                LabeledContent("Data") {
                    Button("Show in Finder") {
                        NSWorkspace.shared.open(URL(fileURLWithPath: String(cString: purplish_state_dir())))
                    }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: Window

private extension View {
    /// Install App errors.
    func installAlert(_ m: EmuModel) -> some View {
        // The picker's cog shows its own (PickerCog) while the phone is not up.
        alert("Install App", isPresented: Binding(get: { m.installError != nil && m.showPhone }, set: { if !$0 { m.installError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(m.installError ?? "") }
    }
}

/// Borderless and see-through, but it can take the keyboard and be the main window (touch cursor, menus).
final class StageWindow: NSWindow {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
    /// Top/bottom edge drag: the width changes with the height, and AppKit keeps the left edge put, so the phone slid
    /// right. Held at this centre instead while the drag lasts.
    var lockMidX: CGFloat?
    override func setFrame(_ r: NSRect, display: Bool) {
        var r = r
        if let x = lockMidX, inLiveResize { r.origin.x = (x - r.width / 2).rounded() }
        super.setFrame(r, display: display)
    }
}

/// The app's window. Its size follows the phone: width = the phone's (its points per millimetre kept across device
/// switches), height = the phone, plus the panel area while the picker shows, plus the bar.
@MainActor final class StageWindowController: NSObject, NSWindowDelegate {
    static let shared = StageWindowController()
    static let barH: CGFloat = 52
    private static let sideM = PhoneView.tightSide, vertM = PhoneView.tightVert
    /// Picker: a wider stage than the phone (the carousel and the drop-in have room), this much space round the phone.
    private static let pickPad: CGFloat = 16, pickWide: CGFloat = 1.5   // sides (the picker's top is macPickTop)
    private static let pickMinW = Stage3DView.macPanelWidth + 40   // the panel, at its one fixed size
    private static let saveKey = "stageWindow3"   // top centre and phone scale

    private(set) var window: StageWindow?
    private var picker = true
    /// The glass bar over the phone: only while the phone is up (the picker has its own panel, cog included).
    private var bar = false
    /// The bar's slot is kept (empty, clicks pass through) in the picker too: the phone sits at the same place either way.
    private var top: CGFloat { Self.barH }
    /// The phone's scale (points per model unit): kept across device switches and power on/off. The window follows it.
    fileprivate(set) var k: CGFloat = 5 { didSet { if k != oldValue { publishStage() } } }

    /// The 3D view's size: always the picker window's, whatever the window's size now. Powering on or off then only
    /// changes how much of it the window shows; resizing the 3D view (its Metal drawable) flickered.
    let stage = StageSize()
    private func publishStage() {
        let p = pickerSize(k)
        // Wide enough for any running phone turned to landscape too (r caps every phone near the reference's height).
        let s = NSSize(width: max(p.width, (Self.ref.bodyH + 3) * k + Self.sideM), height: p.height)
        if stage.size != s { stage.size = s }
    }
    /// The running phone is turned to landscape (EmuModel.rotation).
    private var turned = false

    func open(_ m: EmuModel) {
        PhoneView.tight = true
        PhoneView.tightTop = Self.barH
        PhoneView.tightScale = { spec in MainActor.assumeIsolated { StageWindowController.shared.scale(spec) } }
        PhoneView.tightVisibleWidth = { MainActor.assumeIsolated { StageWindowController.shared.pickerSize(StageWindowController.shared.k).width } }
        let w = StageWindow(contentRect: NSRect(x: 0, y: 0, width: 360, height: 800),
                            styleMask: [.borderless, .resizable, .miniaturizable, .closable], backing: .buffered, defer: false)
        w.isOpaque = false
        w.backgroundColor = .clear
        w.hasShadow = false
        w.isMovableByWindowBackground = true
        w.isReleasedWhenClosed = false
        w.collectionBehavior = [.fullScreenNone]
        w.title = "Purplish"
        w.delegate = self
        let host = StageHostingView(rootView: StageWindowView().environmentObject(m).environmentObject(stage))
        host.sizingOptions = []   // the window sets the size (windowWillResize), not the content
        w.contentView = host
        window = w
        picker = !m.showPhone && !(m.phase == .installing || m.phase == .priming || m.restoreFull)
        bar = m.showPhone
        let screen = NSScreen.main
        k = physicalK(on: screen)
        var top = NSPoint(x: screen?.visibleFrame.midX ?? 600, y: (screen?.visibleFrame.maxY ?? 900) - 40)
        if let a = UserDefaults.standard.array(forKey: Self.saveKey) as? [Double], a.count == 3, a[2] > 0.5 {
            top = NSPoint(x: a[0], y: a[1]); k = a[2]
        }
        w.setFrame(clamp(frame(top: top), w.screen ?? screen), display: false)
        publishStage()
        remember(w)
        w.makeKeyAndOrderFront(nil)
        model = m
        startClickThrough()
        startKeys()
        WindowResize.drag = { [weak self] ph, e, d in MainActor.assumeIsolated { self?.panelResize(ph, e, d) } }
    }

    /// The picker panel's edges (WindowResize): the window grows or shrinks round its top centre, keeping its shape.
    /// The panel is centred, so a side edge moves by half the width change: the width changes by twice the drag.
    private var panelStart: (k: CGFloat, size: NSSize, top: NSPoint)?
    private func panelResize(_ ph: WindowResize.Phase, _ e: WindowResize.Edges, _ d: CGVector) {
        guard let w = window else { return }
        if ph == .began { anim?.link.invalidate(); anim = nil; panelStart = (k, w.frame.size, NSPoint(x: w.frame.midX, y: w.frame.maxY)); return }
        guard let s = panelStart else { return }
        let dw = (e.contains(.right) ? d.dx : 0) - (e.contains(.left) ? d.dx : 0)
        let kw = k(forWidth: s.size.width + 2 * dw), kh = k(forHeight: s.size.height - d.dy)
        var nk = s.k
        if e.contains(.bottom) && (e.contains(.left) || e.contains(.right)) {
            nk = abs(kw - s.k) > abs(kh - s.k) ? kw : kh
        } else if e.contains(.bottom) { nk = kh } else if !e.isEmpty { nk = kw }
        k = max(minK, nk)
        if let v = w.screen?.visibleFrame { k = min(k, max(minK, k(forHeight: s.top.y - v.minY))) }   // stays on screen
        w.setFrame(frame(top: s.top), display: true)
        if ph == .ended { panelStart = nil; remember(w) }
    }

    // Click-through: the window is mostly empty (the picker is wider than the phone), and clicks there go to the
    // windows behind. A see-through window only lets clicks through where nothing is drawn, and the stage is a Metal
    // view that covers it all, so the mouse is checked instead: the window takes it over the phone, the bar, the
    // picker panel and a thin band at the edges (resizing); elsewhere it ignores the mouse.
    private var hover: Timer?
    private var lastMouse = NSPoint(x: -1, y: -1)
    private func startClickThrough() {
        hover = Timer.scheduledTimer(withTimeInterval: 1.0 / 60, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.checkMouse() }
        }
        RunLoop.main.add(hover!, forMode: .common)
    }
    /// Gravity for the guest's accelerometer (device frame, g), from the phone's angle in the screen's plane: the
    /// quarter turn (rotate) plus the keyboard tilt (A/D). Sent while either is off upright, and for a moment after it
    /// is upright again so iOS follows. Never otherwise: an upright, still phone sends nothing, as before.
    private var roll = 0
    private var gravityTail = 0
    private var gravityTick = 0
    func gravity(_ r: Int) {
        roll = r
        if r == 0 { gravityTail = 120 }
    }
    private func feedGravity() {
        gravityTick += 1
        let a = Double(roll) * .pi / 2 + Double(tilt)   // + turns the top to the left: its right side (+x) goes up
        let still = roll == 0 && tilt == 0
        if still {
            guard gravityTail > 0 else { return }
            gravityTail -= 1
        }
        // 60 Hz while tilting (games read the accelerometer at up to 60 Hz); 20 Hz when only turned.
        guard tiltKeys != 0 || tilt != 0 || gravityTick % 3 == 0 else { return }
        purplish_motion(Float(-sin(a)), Float(-cos(a)), 0)
    }

    // Keyboard tilt (WASD; A/D for now): held, the phone leans to maxTilt over about a fifth of a second; let go, it
    // eases back upright. The 3D phone leans with it, and the guest's accelerometer reads it (feedGravity).
    private static let maxTilt: CGFloat = 0.45          // radians, about 26 degrees: well short of an orientation change
    private var tilt: CGFloat = 0
    private var tiltKeys = 0                             // -1 D held, +1 A held, 0 none or both
    private var keysDown = Set<String>()
    private var keyMonitor: Any?
    private weak var model: EmuModel?
    private func startKeys() {
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .keyUp]) { [weak self] e in
            MainActor.assumeIsolated { self?.key(e) == true ? nil : e }
        }
    }
    private func key(_ e: NSEvent) -> Bool {
        guard let m = model, e.window === window,
              e.modifierFlags.intersection([.command, .control, .option]).isEmpty,
              let c = e.charactersIgnoringModifiers?.lowercased(), c == "a" || c == "d" else { return false }
        if e.type == .keyUp { keysDown.remove(c) }
        else {
            guard !settingsOpen, MacActions.canRotate(m) else { return false }   // iOS 4+: it has an accelerometer
            keysDown.insert(c)
        }
        tiltKeys = (keysDown.contains("a") ? 1 : 0) - (keysDown.contains("d") ? 1 : 0)
        return true
    }
    private func stepTilt() {
        if let m = model, !m.showPhone || m.phase != .running { keysDown = []; tiltKeys = 0 }
        if window?.isKeyWindow != true { keysDown = []; tiltKeys = 0 }   // a key let go elsewhere never comes here
        let goal = CGFloat(tiltKeys) * Self.maxTilt
        guard tilt != goal else { return }
        var t = tilt + (goal - tilt) * 0.22                 // per 1/60 s: ~0.2 s to settle
        if abs(goal - t) < 0.002 { t = goal }
        tilt = t
        if t == 0 && roll == 0 { gravityTail = 120 }         // upright again: tell iOS for a moment
        Phone3DSCNView.stage?.ctl?.setTilt(t)
    }

    private func checkMouse() {
        stepTilt()
        feedGravity()
        guard let w = window, w.isVisible else { return }
        let m = NSEvent.mouseLocation
        // Held button (a drag, a resize, a swipe): keep what it started with.
        guard NSEvent.pressedMouseButtons == 0, !w.inLiveResize else { return }
        if m == lastMouse && anim == nil { return }
        lastMouse = m
        let take = takesMouse(at: m, w)
        if w.ignoresMouseEvents == take { w.ignoresMouseEvents = !take }
    }
    private func takesMouse(at screen: NSPoint, _ w: NSWindow) -> Bool {
        let f = w.frame
        guard f.contains(screen) else { return false }
        if w.attachedSheet != nil || settingsOpen { return true }
        let p = NSPoint(x: screen.x - f.minX, y: screen.y - f.minY)   // window coordinates, origin bottom left
        let band: CGFloat = 6
        if p.x < band || p.x > f.width - band || p.y < band || p.y > f.height - band { return true }
        if bar && p.y > f.height - Self.barH { return true }
        if picker, abs(p.x - f.width / 2) < Stage3DView.macPanelWidth / 2 + band,
           p.y < Stage3DView.macPanelArea - Stage3DView.macPanelGap + band { return true }   // the panel
        return Phone3DSCNView.stage?.phone(at: p) ?? true
    }

    /// k is the picker's scale, for a reference phone (iPhone 4): the picker window is the same size for every device,
    /// each fitting inside it (as on iPhone; resizing the window for iPad mini mid-swipe moved the carousel twice).
    /// The running phone keeps the size it had in the picker (scale r * k), so powering on never jumps.
    private static let ref = PhoneSpec.iphone4
    private func r(_ p: PhoneSpec = .current) -> CGFloat {
        min(Self.pickWide * (Self.ref.bodyW + 2) / (p.bodyW + 2), (Self.ref.bodyH + 0.7) / (p.bodyH + 0.7))
    }

    /// The running phone's room in mm (width, height): upright, or turned (Stage3DView.target's landscape centre).
    private func room(_ p: PhoneSpec) -> (w: CGFloat, h: CGFloat) {
        turned ? (p.bodyH + 2, p.bodyW + 2) : (p.bodyW + 2, p.bodyH + 0.7)
    }
    fileprivate func pickerSize(_ k: CGFloat) -> NSSize {
        let p = Self.ref
        return NSSize(width: max(Self.pickMinW, (p.bodyW + 2) * k * Self.pickWide + 2 * Self.pickPad),
                      height: (p.bodyH + 0.7) * k + Stage3DView.macPickTop + 10 + Stage3DView.macPanelArea + top)
    }
    /// Window size for a picker scale.
    private func size(_ k: CGFloat) -> NSSize {
        if picker { return pickerSize(k) }
        let p = PhoneSpec.current, kp = k * r(p), d = room(p)
        return NSSize(width: d.w * kp + Self.sideM, height: d.h * kp + Self.vertM + top)
    }
    private func k(forHeight h: CGFloat) -> CGFloat {
        if picker { return (h - Stage3DView.macPickTop - 10 - Stage3DView.macPanelArea - top) / (Self.ref.bodyH + 0.7) }
        let p = PhoneSpec.current
        return (h - Self.vertM - top) / room(p).h / r(p)
    }
    private func k(forWidth w: CGFloat) -> CGFloat {
        if picker { return (w - 2 * Self.pickPad) / ((Self.ref.bodyW + 2) * Self.pickWide) }
        let p = PhoneSpec.current
        return (w - Self.sideM) / room(p).w / r(p)
    }
    /// Points per mm the phone is drawn at (PhoneView.tightScale).
    func scale(_ spec: PhoneSpec) -> CGFloat { k * r(spec) }
    /// No smaller than this: the running phone at least 280 wide (the bar fits over it), the picker at its minimum.
    private var minK: CGFloat {
        picker ? (Self.pickMinW - 2 * Self.pickPad) / ((Self.ref.bodyW + 2) * Self.pickWide)
               : 280 / (PhoneSpec.current.bodyW + 2) / r()
    }

    private func frame(top: NSPoint) -> NSRect {
        let s = size(k)
        return NSRect(x: (top.x - s.width / 2).rounded(), y: (top.y - s.height).rounded(), width: s.width.rounded(), height: s.height.rounded())
    }

    private func physicalK(on screen: NSScreen?) -> CGFloat {
        if let screen, let id = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? CGDirectDisplayID {
            let mm = CGDisplayScreenSize(id)
            if mm.width > 20 { return screen.frame.width / mm.width }
        }
        return 5
    }

    /// Shrunk (lowering k) to fit the screen, then moved onto it.
    private func clamp(_ r: NSRect, _ screen: NSScreen?) -> NSRect {
        guard let v = screen?.visibleFrame else { return r }
        var r = r
        if r.height > v.height {
            k = max(minK, k(forHeight: v.height))
            let s = size(k)
            r = NSRect(x: r.midX - s.width / 2, y: r.maxY - s.height, width: s.width, height: s.height)
        }
        r.origin.y = min(max(r.minY, v.minY), v.maxY - r.height)
        r.origin.x = min(max(r.minX, v.minX), v.maxX - r.width)
        return r
    }

    private func remember(_ w: NSWindow) {
        let f = w.frame
        UserDefaults.standard.set([Double(f.midX), Double(f.maxY), Double(k)], forKey: Self.saveKey)
    }

    /// The picker shows or goes (iOS off / on), or the device changed: same top centre and phone scale, the window
    /// resized round it. Animated.
    ///
    /// Not animated: resizing the window resizes the 3D view, every frame of an animation, and the phone juddered.
    /// The phone sits at the same place on screen in both (top centre, one scale), and the window is see-through, so
    /// the size change itself can't be seen: growing happens at once, before the panel fades in; shrinking waits
    /// until the panel has faded out.
    private var pending: DispatchWorkItem?
    func refit(picker p: Bool, bar b: Bool, turned t: Bool) {
        picker = p; bar = b; turned = t && !p
        guard let w = window else { return }
        pending?.cancel(); pending = nil
        anim?.link.invalidate(); anim = nil
        let f = w.frame
        let to = clamp(frame(top: NSPoint(x: f.midX, y: f.maxY)), w.screen)
        guard to != f else { return }
        if to.width > f.width ? to.height < f.height : to.width < f.width && to.height > f.height {
            // Wider and shorter, or the reverse (a quarter turn): both now, at once, so the turning phone has room;
            // the final size once it has turned.
            let u = NSRect(x: min(f.minX, to.minX), y: min(f.minY, to.minY), width: max(f.width, to.width), height: max(f.height, to.height))
            Phone3DSCNView.stage?.holdForResize()
            w.setFrame(u, display: true)
            let job = DispatchWorkItem { [weak self] in
                guard let self, let w = self.window else { return }
                self.pending = nil
                Phone3DSCNView.stage?.holdForResize()
                w.setFrame(to, display: true)
                self.remember(w)
            }
            pending = job
            DispatchQueue.main.asyncAfter(deadline: .now() + EmuModel.rotateTime + 0.05, execute: job)
        } else if to.width <= f.width && to.height <= f.height {
            let job = DispatchWorkItem { [weak self] in
                guard let self, let w = self.window else { return }
                self.pending = nil
                Phone3DSCNView.stage?.holdForResize()
                w.setFrame(to, display: true)
                self.remember(w)
            }
            pending = job
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.45, execute: job)
        } else {
            Phone3DSCNView.stage?.holdForResize()
            w.setFrame(to, display: true)
            remember(w)
        }
    }

    /// Our own frame animation (ease in-out, every screen refresh): AppKit's animator steps a borderless window's
    /// frame coarsely, and the big iPhone <-> iPad mini change looked like a jump.
    private var anim: (from: NSRect, to: NSRect, t0: CFTimeInterval, link: CADisplayLink)?
    private static let animTime: CFTimeInterval = 0.45
    private func animate(_ w: NSWindow, to: NSRect) {
        anim?.link.invalidate()
        let from = w.frame
        guard from != to else { anim = nil; return }
        let link = w.displayLink(target: self, selector: #selector(step))
        link.add(to: .main, forMode: .common)
        anim = (from, to, CACurrentMediaTime(), link)
    }
    @objc private func step(_ l: CADisplayLink) {
        guard let a = anim, let w = window else { l.invalidate(); return }
        let t = min(1, (CACurrentMediaTime() - a.t0) / Self.animTime)
        let e = t < 0.5 ? 4 * t * t * t : 1 - pow(-2 * t + 2, 3) / 2   // ease in-out cubic
        func mix(_ x: CGFloat, _ y: CGFloat) -> CGFloat { x + (y - x) * e }
        let r = NSRect(x: mix(a.from.minX, a.to.minX), y: mix(a.from.minY, a.to.minY),
                       width: mix(a.from.width, a.to.width), height: mix(a.from.height, a.to.height)).integral
        w.setFrame(t >= 1 ? a.to : r, display: true)
        if t >= 1 { l.invalidate(); anim = nil; remember(w) }
    }

    /// Settings is up (StageWindowView draws it in the window): the whole window takes the mouse.
    var settingsOpen = false

    /// Dock icon clicked: bring the window back.
    func front() { window?.makeKeyAndOrderFront(nil) }

    // Resizing: the phone keeps its shape from any edge. Which edge is fixed when the drag starts (guessing it from
    // each step flipped between width-led and height-led in a corner drag, and the window jumped).
    private enum Edge { case side, topBottom, corner }
    private var edge = Edge.corner
    private var startSize = NSSize.zero

    func windowWillStartLiveResize(_ n: Notification) {
        guard let w = n.object as? StageWindow else { return }
        let p = NSEvent.mouseLocation, f = w.frame, grab: CGFloat = 12
        let nearX = abs(p.x - f.minX) < grab || abs(p.x - f.maxX) < grab
        let nearY = abs(p.y - f.minY) < grab || abs(p.y - f.maxY) < grab
        edge = nearX && nearY ? .corner : nearX ? .side : nearY ? .topBottom : .corner
        startSize = f.size
        w.lockMidX = edge == .topBottom ? f.midX : nil
    }

    func windowDidEndLiveResize(_ n: Notification) {
        edge = .corner
        (n.object as? StageWindow)?.lockMidX = nil
        if let w = n.object as? NSWindow { remember(w) }
    }

    func windowWillResize(_ sender: NSWindow, to frameSize: NSSize) -> NSSize {
        guard sender.inLiveResize else { return frameSize }   // our own setFrame (refit, physical size)
        var byHeight = false
        switch edge {
        case .side: byHeight = false
        case .topBottom: byHeight = true
        case .corner:
            let s = startSize.width > 0 ? startSize : sender.frame.size
            byHeight = abs(frameSize.height - s.height) / s.height > abs(frameSize.width - s.width) / s.width
        }
        k = max(minK, byHeight ? k(forHeight: frameSize.height) : k(forWidth: frameSize.width))
        return size(k)
    }

    func windowDidMove(_ n: Notification) { if let w = n.object as? NSWindow { remember(w) } }
}

/// The first click on the window while another app is active presses what it lands on (a bar button), instead of
/// only bringing the window forward: buttons needed two clicks.
final class StageHostingView<Content: View>: NSHostingView<Content> {
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
}

final class StageSize: ObservableObject {
    @Published var size = CGSize(width: 400, height: 800)
}

/// The window's content: the glass bar, then the shared stage with no backdrop.
struct StageWindowView: View {
    @EnvironmentObject var m: EmuModel

    private var up: Bool { m.phase == .running || m.phase == .booting || m.phase == .priming }
    private var restoring: Bool { m.phase == .installing || m.phase == .priming || m.restoreFull }
    /// The stage shows the picker, with its panel under the phone.
    private var picker: Bool { !m.showPhone && !restoring }
    private var barShown: Bool { m.showPhone }

    @EnvironmentObject var stage: StageSize

    var body: some View {
        // The stage fills the window, under the bar's slot too (PhoneView.tightTop): a phone turning in the picker
        // can reach up into it instead of being cut off at the stage's top edge.
        ZStack(alignment: .top) {
            // At the picker window's size, top centre: the running window shows the top of it (StageSize).
            // An overlay on a window-sized clear view: an overlay never sizes its parent, so the bigger stage stays
            // centred on the window. (A flexible frame grew to the stage's width and the stage then hung off the
            // window's left edge: the phone jumped right on power on.)
            Color.clear
                .overlay(alignment: .top) {
                    RootView()
                        .environment(\.clearStage, true)
                        .frame(width: stage.size.width, height: stage.size.height)
                }
            if m.showPhone && m.phase == .failed { failed.frame(maxHeight: .infinity) }
            ZStack {   // the slot stays in the picker (empty): the phone is at the same place with or without the bar
                if barShown {
                    bar.frame(maxWidth: .infinity, maxHeight: .infinity)
                        .background(WindowDragArea())   // the whole strip moves the window, not just the capsule
                        .transition(.opacity)
                }
            }
            .frame(height: StageWindowController.barH)
        }
        .ignoresSafeArea()
        // Settings: a card in the window, not a sheet (AppKit and SwiftUI sheets both grey the whole see-through
        // window; a separate panel lagged when dragged).
        .overlay(alignment: .bottom) {   // just above the picker panel (the window's bottom while iOS runs)
            if m.showSettings {
                MacSettingsView()
                    .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 16, style: .continuous))
                    .overlay(RoundedRectangle(cornerRadius: 16, style: .continuous).strokeBorder(.separator))
                    .shadow(color: .black.opacity(0.3), radius: 18, y: 8)
                    .padding(.horizontal, 8)
                    .padding(.top, StageWindowController.barH)
                    .padding(.bottom, picker ? Stage3DView.macPanelArea + 4 : 8)
                    .transition(.move(edge: .bottom).combined(with: .opacity))
                    .onExitCommand { m.showSettings = false }   // Escape
            }
        }
        .animation(.spring(response: 0.35, dampingFraction: 0.9), value: m.showSettings)
        .onChange(of: m.showSettings) { _, on in StageWindowController.shared.settingsOpen = on }
        .installAlert(m)
        .onDrop(of: [.fileURL], isTargeted: nil) { providers in   // .ipa dropped on the window
            guard let p = providers.first else { return false }
            _ = p.loadObject(ofClass: URL.self) { url, _ in
                guard let url, url.pathExtension.lowercased() == "ipa" else { return }
                DispatchQueue.main.async { m.installIPA(from: url) }
            }
            return true
        }
        .animation(.easeInOut(duration: 0.35), value: barShown)
        .onChange(of: picker) { _, p in StageWindowController.shared.refit(picker: p, bar: barShown, turned: m.rotation != 0) }
        .onChange(of: barShown) { _, b in StageWindowController.shared.refit(picker: picker, bar: b, turned: m.rotation != 0) }
        .onChange(of: m.device.id) { _, _ in StageWindowController.shared.refit(picker: picker, bar: barShown, turned: m.rotation != 0) }
        .onChange(of: m.rotation) { _, r in
            StageWindowController.shared.refit(picker: picker, bar: barShown, turned: r != 0)
            StageWindowController.shared.gravity(r)
        }
        // One layout on the Mac (the window is the size): Best Fit only. Real Size is the bar's Physical Size.
        .onChange(of: m.displayMode, initial: true) { _, d in if d != .fit { m.displayMode = .fit } }
    }

    /// iOS stopped or could not start, over the phone (the 2D phone that says so is not drawn here).
    private var failed: some View {
        VStack(spacing: 6) {
            Text(m.startupError?.title ?? (m.status.hasPrefix("iOS stopped") ? "iOS stopped" : "Could not start"))
                .font(.headline)
            if let t = m.startupError?.text { Text(t).font(.caption).foregroundStyle(.secondary).multilineTextAlignment(.center) }
            Button("Shut Down") { _ = m.backend.shutDown(force: true) }
                .buttonStyle(.bordered)
        }
        .padding(16)
        .frame(maxWidth: 260)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
        .environment(\.colorScheme, .dark)
    }

    private var bar: some View {
        // Every button stays while the bar is up, off (disabled) once iOS stops: at shut down iOS is off before the
        // phone goes, and dropping them shrank the capsule to the gear (it slid left) just as it faded.
        HStack(spacing: 2) {
            Group {
                // A plain button, not a Menu: a Menu's label draws monochrome (the red came out grey).
                // Force Shut Down: right-click.
                Button { _ = m.backend.shutDown(force: false) } label: { Image(systemName: "power") }
                    .contextMenu {
                        Button("Shut Down") { _ = m.backend.shutDown(force: false) }
                        Button("Force Shut Down") { _ = m.backend.shutDown(force: true) }
                    }
                    .accessibilityLabel("Shut Down")
                    .modifier(BarItem(tip: "Shut Down · right-click for Force Shut Down", color: .red))
                // Home and Sleep/Wake: on the phone itself (and the Device menu, ⇧⌘H / ⌘L).
                barButton("rotate.right", m.rotation == 0 ? "Rotate to Landscape (⌘→)" : "Rotate to Portrait (⌘→)") { MacActions.rotate(m) }
                    .disabled(!MacActions.canRotate(m))
                barButton("camera", "Save Screenshot to the Desktop (⌘S)") { MacActions.screenshot() }
                barButton("square.and.arrow.down", m.installBusy ? "Installing App…" : "Install App (⌘O)") { MacActions.pickIPA(m) }
                    .disabled(!m.canInstall)
            }
            .disabled(!up)
            barButton("gearshape", "Settings (⌘,)") { m.showSettings = true }
        }
        .padding(.horizontal, 6)
        .padding(.vertical, 4)
        .background(WindowDragArea())
        .background(.ultraThinMaterial, in: Capsule())
        .overlay(Capsule().strokeBorder(.white.opacity(0.15)))
        .environment(\.colorScheme, .dark)
        .fixedSize()
    }

    private func barButton(_ symbol: String, _ help: String, _ action: @escaping () -> Void) -> some View {
        Button(action: action) { Image(systemName: symbol) }
            .accessibilityLabel(help)
            .modifier(BarItem(tip: help))
    }

    /// A bar button: a highlight under the pointer, and its name in a tip under the bar after a moment (system
    /// tooltips did not show: the see-through window is often not the key window of an active app).
    private struct BarItem: ViewModifier {
        let tip: String
        var color: Color = .white
        @Environment(\.isEnabled) private var enabled
        @State private var hover = false
        @State private var showTip = false
        @State private var tipJob: DispatchWorkItem?
        func body(content: Content) -> some View {
            content
                .buttonStyle(.borderless)
                .font(.system(size: 14, weight: .medium))
                .foregroundStyle(color)
                .tint(color)
                .frame(width: 32, height: 30)
                .contentShape(Rectangle())
                .background(Capsule().fill(.white.opacity(hover && enabled ? 0.16 : 0)))
                .animation(.easeOut(duration: 0.12), value: hover)
                .overlay(alignment: .top) {
                    if showTip {
                        Text(tip)
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(.white)
                            .padding(.horizontal, 8).padding(.vertical, 4)
                            .background(.ultraThinMaterial, in: Capsule())
                            .overlay(Capsule().strokeBorder(.white.opacity(0.15)))
                            .fixedSize()
                            .offset(y: 40)
                            .allowsHitTesting(false)
                            .transition(.opacity)
                    }
                }
                .animation(.easeOut(duration: 0.15), value: showTip)
                .onHover { on in
                    hover = on
                    tipJob?.cancel(); tipJob = nil
                    if on {
                        let j = DispatchWorkItem { showTip = true }
                        tipJob = j
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.6, execute: j)
                    } else { showTip = false }
                }
        }
    }
}
