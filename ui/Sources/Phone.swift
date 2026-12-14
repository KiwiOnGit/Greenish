import SwiftUI
#if canImport(UIKit)
import UIKit
#endif

/// Root: the 2D phone (always alive, so the screen view stays bound; shown in Adaptive) under the 3D stage, which is
/// the device picker until iOS boots and then the phone itself (Real Size, Free). The settings pages come up as a
/// sheet. Without the 3D model in the bundle: the old startup list over the drawn phone.
struct RootView: View {
    @EnvironmentObject var m: EmuModel
    @Environment(\.clearStage) private var clearStage

    var body: some View {
        ZStack {
            // Mac device window: only the 3D phone; the 2D one under it (black backdrop, drawn body) stays out of sight.
            PhoneView().opacity(clearStage ? 0 : 1)
            if Phone3DController.available {
                // Always in the tree (hidden and paused under Adaptive): coming back needs no reload, so no black gap.
                let on = !m.showPhone || !m.adaptive
                Stage3DView(active: on)
                    .opacity(on ? 1 : 0)
                    .allowsHitTesting(on)
                    .accessibilityHidden(!on)
            } else if !m.showPhone {
                StartNav().transition(.move(edge: .leading))
            }
        }
        .overlay(alignment: .topLeading) {
            if m.showFPS && m.showPhone, let f = m.fps { FPSBadge(gl: f.gl, screen: f.screen) }
        }
        .phoneChrome(hidden: m.showPhone)
        // The 2D screen view is only drawn while it is seen (Adaptive, or no 3D model): under the 3D phone it is not.
        .onAppear { m.backend.setScreenShown(!Phone3DController.available || (m.showPhone && m.adaptive)) }
        .onChange(of: !Phone3DController.available || (m.showPhone && m.adaptive)) { on in   // 1-arg form: iOS 16
            m.backend.setScreenShown(on)
        }
        .sheet(isPresented: PlatformInfo.windowChrome ? .constant(false) : $m.showSettings) {   // Mac: a Settings window
            StartNav(inSheet: true).environmentObject(m).sheetFrame()
        }
    }
}

/// Settings > Graphics > Show FPS: guest GL and screen frames per second, top left over everything.
private struct FPSBadge: View {
    let gl: Int, screen: Int
    var body: some View {
        Text("GL \(gl)  Screen \(screen)")
            .font(.system(size: 12, weight: .semibold, design: .monospaced))
            .foregroundStyle(.white)
            .padding(.horizontal, 6).padding(.vertical, 3)
            .background(Color.black.opacity(0.6), in: RoundedRectangle(cornerRadius: 5))
            .padding(6)
            .allowsHitTesting(false)
            .accessibilityLabel("\(gl) GL frames per second, \(screen) screen frames per second")
    }
}

/// Phone sizes in mm, per device. The drawn phone (PhoneView) and the 3D stage (Phone3D) use `current`, which the
/// device picker sets (EmuModel.deviceIndex).
struct PhoneSpec: Hashable {
    let bodyW: CGFloat, bodyH: CGFloat, corner: CGFloat
    let screenW: CGFloat, screenH: CGFloat, screenTop: CGFloat
    let homeD: CGFloat, homeY: CGFloat                  // centre, from the body top
    let earY: CGFloat, earW: CGFloat, earH: CGFloat
    let camDX: CGFloat, camDY: CGFloat, camD: CGFloat   // front camera, from the earpiece centre
    let band: CGFloat                                   // steel band seen from the front
    let screenPx: CGSize                                // guest framebuffer
    let bodyUnits: CGFloat, bodyMidY: CGFloat           // 3D model: body height (units), body centre above the origin
    // top bezel cut allowed on short hosts, then chin cut (Home-button hosts). Mac: never cut, the window can grow.
    // iPad: never cut either (the 3D model can't be cut, and centred it would run off the top): it shrinks.
    var maxTrim: CGFloat { PlatformInfo.isMac || PlatformInfo.isPad ? 0 : 5.0 }
    var maxTrimChin: CGFloat { PlatformInfo.isMac || PlatformInfo.isPad ? 0 : 3.0 }

    /// iPhone 4 and 4S (same shell): Apple MFi drawing, as built in the 3d/iphone4_* / iphone4s_* models
    /// (3d/iphone4-4s/NOTES.md; 1 unit = 23.71 mm): body 58.55 x 115.15, corner R8.3, display 49.92 x 74.88 at 20.13 from
    /// the top, Home 11.0 (hole 11.20) at 104.79, receiver 9.70 x 1.30 at 10.35, front camera 2.7 at 10.0 left of it.
    /// band: steel 0.60 + rim seen from the front.
    static let iphone4 = PhoneSpec(bodyW: 58.55, bodyH: 115.15, corner: 8.3,
                                   screenW: 49.92, screenH: 74.88, screenTop: 20.13, homeD: 11.0, homeY: 104.79,
                                   earY: 10.35, earW: 9.70, earH: 1.30, camDX: -10.0, camDY: 0, camD: 2.7, band: 0.88,
                                   screenPx: CGSize(width: 640, height: 960), bodyUnits: 4.8566, bodyMidY: 0)
    /// iPhone 5 and 5s (same shell): measured on the 3d/iphone5_* / iphone5s_* models (3d/iphone5-5s/NOTES.md; 1 unit =
    /// 23.71 mm): body 58.57 x 123.83, display 49.87 x 88.52 at 17.655 from the top, Home 10.70 at 114.68, earpiece
    /// 10.80 x 2.30 at 10.75, front camera 2.1 above it. band: chamfer 0.63 + gasket 0.30 seen from the front.
    static let iphone5 = PhoneSpec(bodyW: 58.57, bodyH: 123.83, corner: 9.0,
                                   screenW: 49.87, screenH: 88.52, screenTop: 17.655, homeD: 10.70, homeY: 114.68,
                                   earY: 10.75, earW: 10.80, earH: 2.30, camDX: 0, camDY: -4.68, camD: 2.1, band: 0.93,
                                   screenPx: CGSize(width: 640, height: 1136), bodyUnits: 5.2226, bodyMidY: 0)
    /// iPhone 3GS: Apple spec (body 62.1 x 115.5, 3.5" 320x480); screen and Home measured on 3d/iphone3gs/iphone3gs.usdz:
    /// display 49.87 x 74.79 (320x480 at 163 ppi) centred (20.36 from the top), Home 11.2 at 104.2, receiver 11.2 wide at
    /// 11.3. No front camera.
    static let iphone3gs = PhoneSpec(bodyW: 62.1, bodyH: 115.5, corner: 10.0,
                                     screenW: 49.87, screenH: 74.79, screenTop: 20.36, homeD: 11.2, homeY: 104.2,
                                     earY: 11.3, earW: 11.2, earH: 2.0, camDX: 0, camDY: 0, camD: 0, band: 0.75,
                                     screenPx: CGSize(width: 320, height: 480), bodyUnits: 4.8734, bodyMidY: 0)
    /// iPhone 2G: Apple spec 115 x 61 x 11.6 (3.5" 320x480); all measured on 3d/iphone2g/iphone2g.usdz (1 unit = 23.70 mm,
    /// body 60.0 wide): display 49.87 x 74.79 (320x480 at 163 ppi) at 19.7 from the top, Home 10.5 at 104.2, receiver 11.0 x 1.7
    /// at 11.0. No front camera.
    static let iphone2g = PhoneSpec(bodyW: 60.0, bodyH: 115.0, corner: 9.0,
                                    screenW: 49.87, screenH: 74.79, screenTop: 19.69, homeD: 10.5, homeY: 104.2,
                                    earY: 11.0, earW: 11.0, earH: 1.7, camDX: 0, camDY: 0, camD: 0, band: 0.75,
                                    screenPx: CGSize(width: 320, height: 480), bodyUnits: 4.8523, bodyMidY: 0)
    /// iPad mini (1st gen, Wi-Fi): Apple dimensional drawing, as built in 3d/3d-gather/ipad-mini-1-wifi/model (NOTES.md;
    /// 1 unit = 23.71 mm): body 134.7 x 200.1, display window 121.3 x 161.2 at 19.5 from the top (the display quad),
    /// Home 10.0 at 190.5, no earpiece, front camera 2.4 at 10.7 from the top. band: 0.85 front chamfer.
    static let ipadmini = PhoneSpec(bodyW: 134.7, bodyH: 200.1, corner: 10.0,
                                    screenW: 121.3, screenH: 161.2, screenTop: 19.5, homeD: 10.0, homeY: 190.5,
                                    earY: 10.7, earW: 0, earH: 0, camDX: 0, camDY: 0, camD: 2.4, band: 0.85,
                                    screenPx: CGSize(width: 768, height: 1024), bodyUnits: 8.4395, bodyMidY: 0)
    static var current = PhoneSpec.iphone4
    /// iOS 7+ firmware picked: the flat Apple logo (ui/boot7.png) and the thin iOS 7 restore bar. Set with the profile.
    static var flatBoot = false
    static func setFirmware(_ profile: String) {   // "ios7.1.2:n41ap" -> 7
        flatBoot = (Int(profile.dropFirst(3).prefix { $0.isNumber }) ?? 0) >= 7
    }
}

/// Points per millimetre on this display, from its pixel density (native pixels per point).
/// Mac: from the physical size the display reports (EDID), for the screen the window is on, so Real Size is 1:1 with
/// a real iPhone held to the screen. A display that reports no size (some projectors, TVs): no cap, the phone fills
/// the window.
enum HostDisplay {
#if os(macOS)
    static var ptPerMM: CGFloat {
        guard let screen = NSApp.keyWindow?.screen ?? NSApp.mainWindow?.screen ?? NSScreen.main,
              let id = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? CGDirectDisplayID
        else { return .greatestFiniteMagnitude }
        let mm = CGDisplayScreenSize(id)   // the display's own size; the points span all of it at any scaled mode
        guard mm.width > 20 else { return .greatestFiniteMagnitude }
        let k = screen.frame.width / mm.width
        return k > 0.5 && k < 20 ? k : .greatestFiniteMagnitude
    }
#else
    static let ptPerMM: CGFloat = {
        var u = utsname(); uname(&u)
        var model = withUnsafeBytes(of: &u.machine) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) }
        if let sim = ProcessInfo.processInfo.environment["SIMULATOR_MODEL_IDENTIFIER"] { model = sim }
        let native = UIScreen.main.nativeScale
        let ppi: CGFloat
        switch model {
        case "iPhone13,1", "iPhone14,4": ppi = 476                                           // 12 mini, 13 mini
        case "iPhone10,3", "iPhone10,6", "iPhone11,2", "iPhone11,4", "iPhone11,6",
             "iPhone12,3", "iPhone12,5": ppi = 458                                           // X, XS, 11 Pro
        case "iPad4,4", "iPad4,5", "iPad4,6", "iPad4,7", "iPad4,8", "iPad4,9", "iPad5,1", "iPad5,2",
             "iPad11,1", "iPad11,2", "iPad14,1", "iPad14,2", "iPad16,1", "iPad16,2": ppi = 326   // iPad mini 2 and up
        default:
            if UIDevice.current.userInterfaceIdiom == .pad { ppi = 264 }
            else if native < 2.2 { ppi = 326 }                                               // 2x phones
            else if native < 2.9 { ppi = 401 }                                               // Plus (downsampled)
            else { ppi = 460 }                                                               // current 3x phones
        }
        return ppi / native / 25.4
    }()
#endif
}

/// iPhone 4 drawn at real size (1 mm on screen = 1 mm on an iPhone 4), resting just above the host's
/// home indicator; shrinks only when the host display is too small. Side buttons and the ring/silent
/// switch on the drawn phone work; the menu button (top right) has them too, plus settings.
struct PhoneView: View {
    @EnvironmentObject var m: EmuModel
    @Environment(\.clearStage) private var clearStage
    @State private var menuOpen = false

    /// Where things go, in full-screen points. One view tree for both modes, so the shared screen view is
    /// never re-hosted when Adaptive Screen flips: only frames move (and animate).
    struct Layout {
        var k: CGFloat = 0, trim: CGFloat = 0, top: CGFloat = 0, f: CGFloat = 1
        var bw: CGFloat = 0, bh: CGFloat = 0, bx: CGFloat = 0, by: CGFloat = 0
        var sw: CGFloat, sh: CGFloat, sy: CGFloat
        var home: CGFloat, hy: CGFloat
    }

    var body: some View {
        GeometryReader { g in
            // g respects the safe area; the drawing ignores it, so lay out in full-screen coordinates.
            let ins = g.safeAreaInsets
            let W = g.size.width + ins.leading + ins.trailing
            let H = g.size.height + ins.top + ins.bottom
            let column = PhoneView.sideColumn(ins)
            let place = PhoneView.place(m, column: column)
            let L = m.adaptive ? adaptiveLayout(W: W, H: H, ins: ins, bar: place == .top) : PhoneView.realLayout(width: g.size.width, W: W, H: H, ins: ins, fit: m.displayMode == .fit)
            let cx = ins.leading + g.size.width / 2   // the safe area's middle: closed iPhone Duo, left of its sensor column
            ZStack(alignment: .topLeading) {
                Color.black
                if !m.adaptive {
                    PhoneBody(k: L.k).frame(width: L.bw, height: L.bh).position(x: cx, y: L.by + L.bh / 2)
                    SideButtons(k: L.k, trim: L.trim, origin: CGPoint(x: L.bx, y: L.by))
                    Earpiece(width: PhoneSpec.current.earW * L.k, height: PhoneSpec.current.earH * L.k).position(x: cx, y: L.by + PhoneSpec.current.earY * L.f * L.k)
                    FrontCamera(size: PhoneSpec.current.camD * L.k).position(x: cx + PhoneSpec.current.camDX * L.k, y: L.by + (PhoneSpec.current.earY + PhoneSpec.current.camDY) * L.f * L.k)
                    RoundedRectangle(cornerRadius: 0.4 * L.k)
                        .fill(Color(white: 0.02))
                        .overlay(RoundedRectangle(cornerRadius: 0.4 * L.k).stroke(Color(white: 0.17), lineWidth: 0.5))
                        .frame(width: L.sw + 1.4 * L.k, height: L.sh + 1.4 * L.k)
                        .position(x: cx, y: L.sy)
                }
                ZStack {
                    ScreenHost(view: m.backend.screenView())
                    if m.phase != .running { bootOverlay }
                }
                .frame(width: L.sw, height: L.sh)
                .position(x: cx, y: L.sy)
                if place != .top {
                    homeRow(place: place, home: L.home)
                        .frame(width: g.size.width, height: max(L.home, 44))
                        .position(x: cx, y: L.hy)
                }
                HomeButton(size: L.home, animated: m.adaptive) { down, bare in m.backend.button(bare ? .homePress : .home, down: down) }
                    .position(x: cx, y: L.hy)
                if place == .top {
                (column ? AnyLayout(VStackLayout(spacing: 10)) : AnyLayout(HStackLayout(spacing: 10))) {
                    if m.adaptive && !column {
                        // no drawn side buttons in adaptive mode: volume on the left, Sleep/Wake on the right
                        HoldGlassButton(symbol: "minus", width: 22, label: "Volume Down") { m.backend.button(.volDown, down: $0) }
                        HoldGlassButton(symbol: "plus", width: 22, label: "Volume Up") { m.backend.button(.volUp, down: $0) }
                    }
                    if !column { Spacer(minLength: 0) }
                    if !PlatformInfo.windowChrome { CornerMenu(open: $menuOpen) }
                    if m.adaptive && !PlatformInfo.windowChrome {   // Mac: Sleep/Wake is in the toolbar
                        HoldGlassButton(symbol: "power", width: 22, label: "Sleep/Wake") { m.backend.button(.power, down: $0) }
                    }
                    if m.adaptive && column {
                        HoldGlassButton(symbol: "plus", width: 22, label: "Volume Up") { m.backend.button(.volUp, down: $0) }
                        HoldGlassButton(symbol: "minus", width: 22, label: "Volume Down") { m.backend.button(.volDown, down: $0) }
                    }
                }
                .padding(.horizontal, column ? 0 : 22)
                .padding(.top, column ? PhoneView.columnTop : PhoneView.barTop(ins, adaptive: m.adaptive))
                .frame(width: column ? ins.trailing : W, height: H, alignment: .top)
                .position(x: column ? W - ins.trailing / 2 : W / 2, y: H / 2)
                }
            }
            .frame(width: W, height: H)
            .ignoresSafeArea()
            .animation(.easeInOut(duration: 0.3), value: place)
        }
        .background((clearStage ? Color.clear : Color.black).ignoresSafeArea())
        .phoneScreenChrome()
    }

    /// Settings > Buttons, where it applies: Adaptive on an iPhone or iPad. The Mac window and a side-column host keep
    /// the buttons where they are (they cost no screen height there).
    static func place(_ m: EmuModel, column: Bool) -> ButtonPlace {
        m.adaptive && !column && !PlatformInfo.isMac ? (m.hideButtons ? .hidden : .home) : .top
    }

    /// Beside Home / Hidden: the row the Home button sits in. Volume on the left, menu and Sleep/Wake on the right.
    /// Hidden: only the menu shows; a tap or swipe up on the empty strip shows the keys until 4 s after the last press.
    @ViewBuilder private func homeRow(place: ButtonPlace, home: CGFloat) -> some View {
        let keys = place == .home || revealed
        HStack(spacing: 0) {
            HStack(spacing: 10) {
                if keys {
                    HoldGlassButton(symbol: "minus", width: 22, label: "Volume Down") { press(.volDown, $0) }
                    HoldGlassButton(symbol: "plus", width: 22, label: "Volume Up") { press(.volUp, $0) }
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            Color.clear.frame(width: home + 24, height: 1)   // the Home button
            HStack(spacing: 10) {
                if keys && !PlatformInfo.windowChrome {
                    HoldGlassButton(symbol: "power", width: 22, label: "Sleep/Wake") { press(.power, $0) }
                }
                if !PlatformInfo.windowChrome { CornerMenu(open: $menuOpen, keys: place == .hidden) }
            }
            .frame(maxWidth: .infinity, alignment: .trailing)
        }
        .padding(.horizontal, 22)
        .transition(.opacity)
        .background {
            if place == .hidden {
                Color.black.opacity(0.001)   // the strip takes the reveal touches
                    .contentShape(Rectangle())
                    .onTapGesture { revealed ? hideKeys() : showKeys() }
                    .gesture(DragGesture(minimumDistance: 12).onEnded { v in
                        if v.translation.height < -12 { showKeys() } else if v.translation.height > 12 { hideKeys() }
                    })
                    .accessibilityHidden(true)   // VoiceOver: the keys are in the menu
            }
        }
        .onChange(of: place) { _ in hideKeys() }
    }

    @State private var revealed = false
    @State private var hideTask: Task<Void, Never>?

    private func press(_ key: HWButton, _ down: Bool) {
        m.backend.button(key, down: down)
        guard m.hideButtons else { return }
        if down { hideTask?.cancel() } else { showKeys() }   // never hide mid-hold; count 4 s from release
    }
    private func showKeys() {
        withAnimation(.easeOut(duration: 0.2)) { revealed = true }
        hideTask?.cancel()
        hideTask = Task { @MainActor in
            try? await Task.sleep(nanoseconds: 4_000_000_000)
            if !Task.isCancelled { hideKeys() }
        }
    }
    private func hideKeys() {
        hideTask?.cancel(); hideTask = nil
        if revealed { withAnimation(.easeIn(duration: 0.2)) { revealed = false } }
    }

    /// Top of the top-bar buttons. Real Size: the corner menu alone, at the right, beside the notch. Adaptive: the
    /// row spans the width (volume, menu, Sleep/Wake), so on a notch or Dynamic Island phone it starts below it.
    /// A host with a sensor column down one side (closed iPhone Duo: camera hole top right, trailing inset 84 pt): the
    /// top-bar buttons stack in that column, below the camera hole (columnTop), and the phone sits left of it.
    static func sideColumn(_ ins: EdgeInsets) -> Bool { !PlatformInfo.isMac && ins.trailing > 40 && ins.leading < 1 }
    static let columnTop: CGFloat = 76

    static func barTop(_ ins: EdgeInsets, adaptive: Bool) -> CGFloat {
        PlatformInfo.isMac ? ins.top + 8 : ins.top > 40 ? (adaptive ? ins.top : 16) : ins.top + 8
    }

    /// Adaptive: the iOS screen (device aspect) takes the full width, the Home button centred below it. No drawn body
    /// or side buttons (top bar: volume and Sleep/Wake buttons). Short host: the screen shrinks to fit.
    private func adaptiveLayout(W: CGFloat, H: CGFloat, ins: EdgeInsets, bar: Bool) -> Layout {
        // Bottom-aligned: Home button just above the host's home indicator, screen just above it with a small gap.
        // below the top bar (volume, menu, Sleep/Wake: glass buttons ~36 pt tall), so it never covers the status bar
        // (side column host: the buttons are beside the screen, not above it; no top bar: they sit beside Home)
        let topGap = PlatformInfo.isMac ? ins.top + 18 : PhoneView.sideColumn(ins) || !bar ? max(ins.top, 8) + 8 : PhoneView.barTop(ins, adaptive: true) + 44
        // iPhone: the indicator is ~13 pt tall from the edge. iPad: the inset (20 pt) is the indicator itself.
        let bottomGap = PlatformInfo.isMac ? 10 : PlatformInfo.isPad ? max(ins.bottom, 8) + 2 : ins.bottom > 0 ? max(ins.bottom - 12, 8) : 8
        let gap: CGFloat = 12
        let home = min(64, max(44, W * 0.15))
        let hy = H - bottomGap - home / 2
        let px = PhoneSpec.current.screenPx
        let r = px.height / px.width                    // 1.5 iPhone 4, 1.775 iPhone 5
        let sw = min(W - ins.leading - ins.trailing, (hy - home / 2 - gap - topGap) / r)
        let sh = sw * r
        return Layout(sw: sw, sh: sh, sy: hy - home / 2 - gap - sh / 2, home: home, hy: hy)
    }

    /// iPhone 4 at real size.
    /// Also places the 3D phone in Real Size (Phone3D.swift). width: the safe-area width.
    /// fit (Best Fit): the whole body at the bottom, never trimmed: real size when it fits, else scaled down to fit.
    /// Mac device window: the window hugs the phone, so the stage leaves only a hair of margin (set while it is open;
    /// the main window's stage is not shown then).
    static var tight = false
    static let tightSide: CGFloat = 4, tightVert: CGFloat = 4   // total, both sides / top + bottom
    /// Mac window: the phone's scale (points per mm) for a device, set by the window. The phone is drawn at it in
    /// every mode, whatever the window's size right now: while the window animates between the picker and the phone
    /// (or resizes), the phone stays put instead of following the window's changing shape.
    static var tightScale: ((PhoneSpec) -> CGFloat)?
    /// Mac window: the 3D view runs under the bar (so a phone turning in the picker is never cut at the top); the
    /// phone starts this far down.
    static var tightTop: CGFloat = 0
    /// Mac window: how wide the window shows the stage (the stage can be wider: room for a landscape phone). The
    /// picker's phones fade out at this width's edges.
    static var tightVisibleWidth: (() -> CGFloat)?
    static func realLayout(width gw: CGFloat, W: CGFloat, H: CGFloat, ins: EdgeInsets, fit: Bool = false) -> Layout {
        // Host with a home indicator: the phone sits low, the Home button rests just above the
        // indicator and the chin runs off the bottom edge, so fit only needs body top to Home button
        // bottom. Host with a Home button (iPhone SE, no indicator): the whole body shows.
        // Width sets the size. If the phone (Sleep/Wake button included) then runs off a short host
        // (SE: 667 pt), the top bezel is trimmed up to maxTrim mm, then the chin up to maxTrimChin mm;
        // only past that does it shrink.
        // iPad, or a wide host with room for the whole body at full size (open iPhone Duo, 669 pt): the whole body,
        // centred in the window, like the Mac.
        let cap = fit && PlatformInfo.isMac ? .greatestFiniteMagnitude : HostDisplay.ptPerMM   // Mac Best Fit: fill the window
        let k0 = min(cap, (gw - (tight ? tightSide : PlatformInfo.isMac ? 40 : 8)) / (PhoneSpec.current.bodyW + 2))
        let padGaps = max(ins.bottom, 8) + 8 + max(ins.top, 8) + 48
        let pad = PlatformInfo.isPad || (!PlatformInfo.isMac && (fit || W >= 600 && (0.7 + PhoneSpec.current.bodyH) * k0 <= H - padGaps))
        let whole = ins.bottom == 0 || pad
        // Mac: room for the window buttons and the menu button above the phone, a margin below and at the sides.
        // Best Fit: as big as it can be, the body may run under the corner menu; just clear of the home bar.
        let bottomGap: CGFloat = tight ? tightVert / 2 : PlatformInfo.isMac ? 18 : fit ? max(ins.bottom - 12, 8) : pad ? max(ins.bottom, 8) + 8 : whole ? 6 : max(ins.bottom, 8) + 4
        // iPad: below the corner menu (glass button, ~40 pt from the top).
        // Side column host (closed iPhone Duo): the menu is beside the phone, not above it.
        let topGap = tight ? tightTop + tightVert / 2 : PlatformInfo.isMac ? ins.top + 18 : fit ? max(ins.top, 8) + 8 : pad ? max(ins.top, 8) + (sideColumn(ins) ? 8 : 48) : ins.top + 6
        let avail = H - bottomGap - topGap
        let shown = 0.7 + (whole ? PhoneSpec.current.bodyH : PhoneSpec.current.homeY + PhoneSpec.current.homeD / 2)   // 0.7: Sleep/Wake bump
        let over = max(0, shown - avail / k0)
        let trim = pad ? 0 : min(over, PhoneSpec.current.maxTrim)
        let trimChin = whole && !pad ? min(over - trim, PhoneSpec.current.maxTrimChin) : 0
        let kFit = min(k0, avail / (shown - trim - trimChin))
        let k: CGFloat = tight ? tightScale?(PhoneSpec.current) ?? CGFloat(kFit) : CGFloat(kFit)
        let top = PhoneSpec.current.screenTop - trim                             // body top to screen top, mm
        let chin = PhoneSpec.current.bodyH - PhoneSpec.current.screenTop - PhoneSpec.current.screenH // screen bottom to body bottom, mm
        let homeOff = (PhoneSpec.current.homeY - PhoneSpec.current.screenTop - PhoneSpec.current.screenH) * (chin - trimChin) / chin
        let bw = PhoneSpec.current.bodyW * k, bh = (PhoneSpec.current.bodyH - trim - trimChin) * k
        // Best Fit: scaled to fit but resting at the bottom, like Real Size (spare room goes above it). iPad and wide
        // hosts at real size: centred.
        let by = tight ? topGap + 0.7 * k   // Mac window: at the top, under the Sleep/Wake bump (the window grows below it for the picker panel)
               : pad ? topGap + max(0, avail - bh) * (fit ? 1 : 0.5)
               : whole ? H - bottomGap - bh
                       : H - bottomGap - PhoneSpec.current.homeD * k / 2 - (top + PhoneSpec.current.screenH + homeOff) * k
        let sh = PhoneSpec.current.screenH * k
        return Layout(k: k, trim: trim, top: top, f: top / PhoneSpec.current.screenTop,   // f: squeeze for parts in the top bezel
                      bw: bw, bh: bh, bx: ins.leading + (gw - bw) / 2, by: by,
                      sw: PhoneSpec.current.screenW * k, sh: sh, sy: by + top * k + sh / 2,
                      home: PhoneSpec.current.homeD * k, hy: by + (top + PhoneSpec.current.screenH + homeOff) * k)
    }

    /// Until the first frame: black while off, the Apple boot logo
    /// (ui/boot.jpeg, 640x960) while booting, a message on failure.
    @ViewBuilder private var bootOverlay: some View {
        Group {
            switch m.phase {
            case .booting:
                if let img = PhoneView.bootLogo() {
                    // The 3D stage's boot screen (Phone3DController.restoreImage): the 640x960 logo picture in the
                    // middle of the screen at its point size (iPhone 5: 88 px lower; iPad mini: much smaller).
                    ZStack { Color.black; Image(decorative: img, scale: 1).resizable().interpolation(.high).scaledToFit() }
                } else { Color.black }
            case .failed:
                ZStack {
                    Color.black
                    Text(m.status.hasPrefix("iOS stopped") ? "iOS stopped" : "Could not start").font(.subheadline.weight(.semibold)).foregroundColor(.white.opacity(0.8))
                }
            default:
                Color.black
            }
        }
        .allowsHitTesting(false)
    }

    /// boot.jpeg: the iOS 6-and-older logo. boot7.png: iOS 7's flat logo, cut from the frame iOS 7.1.2 draws itself
    /// (logo at x 256-384, y 364-521 of 640x960), so nothing moves when iOS takes over the screen.
    private static let bootOld: PlatformImage? = Bundle.main.path(forResource: "boot", ofType: "jpeg").flatMap(PlatformImage.init(contentsOfFile:))
    private static let bootFlat: PlatformImage? = Bundle.main.path(forResource: "boot7", ofType: "png").flatMap(PlatformImage.init(contentsOfFile:))
    static func bootImage(flat: Bool) -> PlatformImage? { flat ? bootFlat ?? bootOld : bootOld }
    /// The boot screen at the current device's size (cached per screen and logo).
    private static var logoCache: (key: String, img: CGImage)?
    static func bootLogo() -> CGImage? {
        let key = "\(PhoneSpec.current.screenPx) \(PhoneSpec.flatBoot)"
        if let c = logoCache, c.key == key { return c.img }
        guard let img = Phone3DController.restoreImage(nil) else { return nil }
        logoCache = (key, img)
        return img
    }
}

/// Black glass front inside the steel band.
private struct PhoneBody: View {
    let k: CGFloat
    var body: some View {
        let r = PhoneSpec.current.corner * k, b = PhoneSpec.current.band * k
        ZStack {
            RoundedRectangle(cornerRadius: r, style: .continuous)
                .fill(LinearGradient(stops: [
                    .init(color: Color(hex: 0xe6e6e6), location: 0),
                    .init(color: Color(hex: 0x9a9a9a), location: 0.3),
                    .init(color: Color(hex: 0xc8c8c8), location: 0.6),
                    .init(color: Color(hex: 0x777777), location: 1)],
                    startPoint: .top, endPoint: .bottom))
            RoundedRectangle(cornerRadius: r - b, style: .continuous)
                .fill(LinearGradient(colors: [Color(hex: 0x1c1c1c), Color(hex: 0x131313)], startPoint: .top, endPoint: .bottom))
                .padding(b)
            RoundedRectangle(cornerRadius: r - b, style: .continuous)
                .stroke(Color.black.opacity(0.85), lineWidth: 0.8)
                .padding(b)
        }
        .allowsHitTesting(false)
    }
}

/// Ring/silent switch and volume buttons on the left edge, Sleep/Wake on the top edge. Each works:
/// buttons hold while touched, the switch flips on tap. Touch areas reach well past the thin bumps.
private struct SideButtons: View {
    @EnvironmentObject var m: EmuModel
    let k: CGFloat
    let trim: CGFloat       // mm cut from the top bezel (PhoneView)
    let origin: CGPoint     // body top-left

    var body: some View {
        let out = 0.7 * k
        let f = (PhoneSpec.current.screenTop - trim) / PhoneSpec.current.screenTop   // the switch sits in the top bezel: squeeze
        let drop = 0.25 * trim                                   // trimmed: nudge down, off the top corner
        ZStack(alignment: .topLeading) {
            RingerSwitch(k: k, silent: m.silent) { m.toggleRinger() }
                .position(x: origin.x - out / 2, y: origin.y + (12.4 * f + drop) * k)
            EdgeButton(k: k, vertical: true, length: 4.1) { m.backend.button(.volUp, down: $0) }
                .position(x: origin.x - out / 2, y: origin.y + (24.65 - trim + drop) * k)
            EdgeButton(k: k, vertical: true, length: 4.1) { m.backend.button(.volDown, down: $0) }
                .position(x: origin.x - out / 2, y: origin.y + (34.95 - trim + drop) * k)
            EdgeButton(k: k, vertical: false, length: 9.5) { m.backend.button(.power, down: $0) }
                .position(x: origin.x + 43.95 * k, y: origin.y - out / 2)
        }
    }
}

private let steelV = LinearGradient(colors: [Color(hex: 0xe0e0e0), Color(hex: 0x8a8a8a)], startPoint: .leading, endPoint: .trailing)
private let steelH = LinearGradient(colors: [Color(hex: 0xe0e0e0), Color(hex: 0x8a8a8a)], startPoint: .top, endPoint: .bottom)

/// A side button: steel bump just outside the body edge; real down/up.
private struct EdgeButton: View {
    let k: CGFloat
    let vertical: Bool          // on the left edge (true) or the top edge
    let length: CGFloat         // mm
    let press: (Bool) -> Void
    @GestureState private var down = false

    var body: some View {
        let out = 0.7 * k, len = length * k
        let bump = RoundedRectangle(cornerRadius: out * 0.6)   // iOS 16: no UnevenRoundedRectangle
        ZStack {
            Color.clear   // touch area
            bump.fill(vertical ? steelV : steelH)
                .overlay(bump.fill(Color.black.opacity(down ? 0.3 : 0)))
                .frame(width: vertical ? out : len, height: vertical ? len : out)
                .offset(x: vertical && down ? out * 0.4 : 0, y: !vertical && down ? out * 0.4 : 0)
        }
        .frame(width: vertical ? 30 : len + 12, height: vertical ? len + 12 : 30)
        .contentShape(Rectangle())
        .gesture(DragGesture(minimumDistance: 0).updating($down) { _, s, _ in s = true })
        .onChange(of: down) { d in
            if d { Haptic.light() }
            press(d)
        }
        .onDisappear { if down { press(false) } }   // view gone mid-press: release, never leave the key held
        .accessibilityAddTraits(.isButton)
    }
}

/// Ring/silent switch: tap flips it. Silent shows the orange stripe, as on the device.
private struct RingerSwitch: View {
    let k: CGFloat
    let silent: Bool
    let toggle: () -> Void

    var body: some View {
        let out = 0.7 * k, len = 4.6 * k
        ZStack {
            Color.clear
            ZStack(alignment: .top) {
                RoundedRectangle(cornerRadius: out * 0.5).fill(Color(hex: 0x0d0d0d))      // slot
                    .frame(width: out, height: len)
                if silent {
                    Rectangle().fill(Color(hex: 0xff7a1a)).frame(width: out * 0.5, height: len * 0.5)
                        .offset(x: out * 0.25, y: len * 0.1)
                }
                RoundedRectangle(cornerRadius: out * 0.4).fill(steelV)                     // toggle
                    .frame(width: out, height: len * 0.45)
                    .offset(y: silent ? len * 0.55 : 0)
            }
            .frame(width: out, height: len)
        }
        .frame(width: 30, height: len + 12)
        .contentShape(Rectangle())
        .onTapGesture {
            Haptic.medium()
            withAnimation(.easeOut(duration: 0.12)) { toggle() }
        }
        .accessibilityLabel(silent ? "Ring/Silent switch: silent" : "Ring/Silent switch: ring")
        .accessibilityAddTraits(.isButton)
    }
}

private struct Earpiece: View {
    let width: CGFloat
    var height: CGFloat = 0
    var body: some View {
        let h = max(5, height > 0 ? height : width * 0.11)
        Capsule()
            .fill(Color(hex: 0x0b0b0b))
            .overlay(
                // mesh
                Canvas { ctx, size in
                    var y: CGFloat = 1
                    while y < size.height {
                        var x: CGFloat = (Int(y) % 2 == 0) ? 1 : 2
                        while x < size.width {
                            ctx.fill(Path(ellipseIn: CGRect(x: x, y: y, width: 1, height: 1)), with: .color(Color(white: 0.28)))
                            x += 2
                        }
                        y += 1.5
                    }
                }
                .clipShape(Capsule()))
            .overlay(Capsule().stroke(LinearGradient(colors: [Color(white: 0.05), Color(white: 0.38)], startPoint: .top, endPoint: .bottom), lineWidth: 1))
            .frame(width: width, height: h)
            .allowsHitTesting(false)
    }
}

private struct FrontCamera: View {
    let size: CGFloat
    var body: some View {
        ZStack {
            Circle().fill(Color(hex: 0x0a0a0a))
            Circle().inset(by: size * 0.22).fill(RadialGradient(colors: [Color(red: 0.25, green: 0.3, blue: 0.75), Color(hex: 0x05051a)],
                                                                center: .init(x: 0.4, y: 0.4), startRadius: 0, endRadius: size * 0.35))
            Circle().stroke(Color(white: 0.25), lineWidth: 0.6)
        }
        .frame(width: size, height: size)
        .allowsHitTesting(false)
    }
}

/// iPhone 4 Home button: dark disc shaded left to right, thin light rim at the lower left, grey
/// rounded-square glyph. Real down/up, so double-click (multitasking) and hold work as on the device.
struct HomeButton: View {
    let size: CGFloat
    var animated = false   // Adaptive: shrinks and darkens while pressed (the drawn phone's button stays still)
    let press: (_ down: Bool, _ bare: Bool) -> Void   // bare: a press with no finger on Touch ID (⌥-click on the Mac)
    @GestureState private var down = false   // resets on cancel too, so the guest never sees a stuck button
    @State private var bare = false
    // animated: the pressed look. In fast (80 ms), held at least 120 ms so a quick tap still shows it, springs back.
    @State private var pressed = false
    @State private var downAt = Date()

    var body: some View {
        ZStack {
            Circle().fill(LinearGradient(colors: [Color(hex: 0x272727), Color(hex: 0x1d1d1d), Color(hex: 0x0c0c0c)],
                                         startPoint: .leading, endPoint: .trailing))
            Circle().stroke(Color.black.opacity(0.55), lineWidth: 1)
            // light catching the lower-left edge
            Circle().inset(by: 0.75)
                .stroke(AngularGradient(stops: [
                    .init(color: .clear, location: 0),
                    .init(color: .white.opacity(0.42), location: 0.5),
                    .init(color: .clear, location: 1)],
                    center: .center, startAngle: .degrees(70), endAngle: .degrees(200)), lineWidth: 1)
            RoundedRectangle(cornerRadius: size * 0.085, style: .continuous)
                .stroke(Color(hex: 0x8e8e8e), lineWidth: max(1.5, size * 0.036))
                .frame(width: size * 0.355, height: size * 0.355)
            Circle().fill(Color.black.opacity(animated ? (pressed ? 0.4 : 0) : (down ? 0.3 : 0)))
        }
        .frame(width: size, height: size)
        .scaleEffect(animated && pressed ? 0.9 : 1)
        .contentShape(Circle())
        .gesture(DragGesture(minimumDistance: 0).updating($down) { _, s, _ in s = true })
        .onChange(of: down) { d in
            if animated {
                if d {
                    downAt = Date()
                    withAnimation(.easeOut(duration: 0.08)) { pressed = true }
                } else {
                    let wait = max(0, 0.12 - Date().timeIntervalSince(downAt))
                    DispatchQueue.main.asyncAfter(deadline: .now() + wait) {
                        withAnimation(.spring(response: 0.35, dampingFraction: 0.55)) { pressed = false }
                    }
                }
            }
            if d {
                Haptic.light()
#if os(macOS)
                bare = NSEvent.modifierFlags.contains(.option)
#endif
            }
            press(d, bare)
        }
        .onDisappear { if down { press(false, bare) } }   // view gone mid-press: release, never leave the key held
        .accessibilityLabel("Home")
        .accessibilityAddTraits(.isButton)
    }
}

/// Glass top-bar button that acts as a hardware key: down while the finger is on it, up on release, so a hold
/// works (hold Sleep/Wake for the power-off slider, hold volume to ramp). Same look and height as the corner menu.
struct HoldGlassButton: View {
    let symbol: String
    let width: CGFloat
    let label: String
    let press: (Bool) -> Void
    @GestureState private var down = false

    var body: some View {
        Button {} label: {
            Image(systemName: symbol)
                .font(.system(size: 15, weight: .semibold))
                .frame(width: width, height: 22)
        }
        .buttonBorderShape(.capsule)
        .glassAction()
        .tint(.white)
        .environment(\.colorScheme, .dark)
        .simultaneousGesture(DragGesture(minimumDistance: 0).updating($down) { _, s, _ in s = true })
        .onChange(of: down) { d in
            if d { Haptic.light() }
            press(d)
        }
        .onDisappear { if down { press(false) } }   // view gone mid-press: release, never leave the key held
        .accessibilityLabel(label)
    }
}

/// Small button in the top-right corner. Opens an iOS 6 style black HUD: Install App, Purplish Settings.
/// The side buttons and ring/silent switch live on the drawn phone only.
struct CornerMenu: View {
    @EnvironmentObject var m: EmuModel
    @Binding var open: Bool          // kept for callers; the system menu tracks its own state
    var keys = false                 // Buttons: Hidden: Sleep/Wake and volume as menu items (a tap, no hold)
    @State private var picking = false

    private func tap(_ b: HWButton) {
        m.backend.button(b, down: true)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.1) { m.backend.button(b, down: false) }
    }

    private var displayMode: Binding<DisplayMode> {
        Binding(get: { m.displayMode }, set: { v in withAnimation(.easeInOut(duration: 0.35)) { m.displayMode = v } })
    }

    var body: some View {
        Menu {
            // Screen modes. Free and Real Size need the 3D model.
            Picker("Display", selection: displayMode) {
                ForEach(DisplayMode.allCases.filter { $0 == .adaptive || Phone3DController.available }, id: \.self) { mode in
                    Label(mode.title, systemImage: mode.symbol).tag(mode)
                }
            }
            .pickerStyle(.inline)
            // Shut Down: iOS shuts down itself (no slider). Force Shut Down: the host ends it at once, like pulling the battery.
            if m.phase == .running {
                Section {
                    Button(role: .destructive) { _ = m.backend.shutDown(force: true) } label: {
                        Label("Force Shut Down", systemImage: "bolt.slash")
                    }
                    Button { _ = m.backend.shutDown(force: false) } label: { Label("Shut Down", systemImage: "power") }
                }
            }
            // Hardware keys: Buttons Hidden (Adaptive) has no others; the 3D model has no ring/silent switch to flip.
            Section {
                if keys {
                    Button { tap(.power) } label: { Label("Sleep/Wake", systemImage: "power.circle") }
                    Button { tap(.volUp) } label: { Label("Volume Up", systemImage: "speaker.plus") }
                    Button { tap(.volDown) } label: { Label("Volume Down", systemImage: "speaker.minus") }
                }
                if Phone3DController.available && !m.adaptive {
                    Button { m.toggleRinger() } label: {
                        Label(m.silent ? "Ring" : "Silent", systemImage: m.silent ? "bell" : "bell.slash")
                    }
                }
            }
            Section {
                Button { picking = true } label: {
                    Label(m.installBusy ? "Installing App…" : "Install App…", systemImage: "square.and.arrow.down")
                }
                .disabled(!m.canInstall)
                Button {
                    m.tab = .settings; m.path = []
                    m.showSettings = true
                } label: { Label("Settings", systemImage: "gearshape") }
            }
        } label: {
            Image(systemName: "ellipsis")
                .font(.system(size: 15, weight: .semibold))
                .frame(width: 22, height: 22)
        }
        .menuStyle(.button)
        .menuIndicator(.hidden)
        .menuOrder(.fixed)   // same order when it opens upward (beside Home) as from the top bar
        .circleAction()
        .tint(.white)
        .environment(\.colorScheme, .dark)
        .accessibilityLabel("Menu")
        .fileImporter(isPresented: $picking, allowedContentTypes: ipaTypes, allowsMultipleSelection: false) { r in
            if case .success(let urls) = r, let u = urls.first { m.installIPA(from: u) }
        }
        .alert("Install App", isPresented: Binding(get: { m.installError != nil && !m.showSettings },
                                                   set: { if !$0 { m.installError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(m.installError ?? "") }
    }
}
