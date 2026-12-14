import SwiftUI
import Metal
import UIKit

// Device backend for the SwiftUI layer (ui/Sources). main.mm's scene delegate calls purplish_make_root_vc().

final class DeviceBackend: EmulatorBackend {
    private lazy var screen: UIView = purplish_make_screen_view()
    func screenView() -> UIView { screen }
    func button(_ b: HWButton, down: Bool) { purplish_button(Int32(b.rawValue), down) }
    func setFingerKnown(_ known: Bool) { purplish_touch_id_known(known) }
    func frameImage() -> CGImage? { purplish_copy_frame_image() }
    func frameToTexture(_ tex: MTLTexture, serial: inout UInt64) -> Bool {
        purplish_frame_to_texture(Unmanaged.passUnretained(tex as AnyObject).toOpaque(), &serial)
    }
    func frameSize() -> CGSize? {
        var w: Int32 = 0, h: Int32 = 0
        return purplish_frame_size(&w, &h) ? CGSize(width: Int(w), height: Int(h)) : nil
    }
    func setScreenShown(_ on: Bool) { purplish_set_screen_shown(on) }
    func packageDir(_ profile: String) -> URL? {
        var buf = [CChar](repeating: 0, count: 1024)
        return purplish_package_dir(profile, &buf, Int32(buf.count)) ? URL(fileURLWithPath: String(cString: buf)) : nil
    }
    func deletePackage(_ profile: String, userOnly: Bool) -> Bool { purplish_delete_package(profile, userOnly) != 0 }
    func triggerControlCenter() { greenish_trigger_control_center() }
    func touch(phase: Int, x: Int, y: Int) { purplish_touch(Int32(phase), Int32(x), Int32(y)) }
    func touches(_ t: [ScreenTouch]) {
        let c = t.map { PurplishTouch(id: $0.id, phase: Int32($0.phase), x: Int32($0.x), y: Int32($0.y)) }
        c.withUnsafeBufferPointer { purplish_touches($0.baseAddress, Int32($0.count)) }
    }
    func setUpscale(mode: Int, stops: Float) { purplish_set_upscale(Int32(mode), stops) }
    func openJITHelper() { purplish_open_jit_helper() }
    func builtInJIT() -> BuiltInJITState {
        BuiltInJITState(supported: BuiltInJIT.supported, hasPairing: BuiltInJIT.foundPairing != nil,
                        running: BuiltInJIT.isRunning, failed: BuiltInJIT.lastFailed)
    }
    func startBuiltInJIT() -> Bool { BuiltInJIT.start(force: true) }
    /// LocalDevVPN turns itself on and comes back through purplish:// (Info.plist); not installed: its App Store page.
    func connectLocalDevVPN() {
        guard let u = URL(string: "localdevvpn://enable?scheme=purplish") else { return }
        UIApplication.shared.open(u, options: [:]) { ok in
            if !ok, let store = URL(string: "https://apps.apple.com/app/localdevvpn/id6755608044") {
                UIApplication.shared.open(store, options: [:], completionHandler: nil)
            }
        }
    }
    func importPairingFile(_ url: URL) -> String? { BuiltInJIT.importPairing(from: url) }
    func start() { purplish_start() }
    func setProfile(_ p: String) -> Bool { purplish_set_profile(p) }
    func buildRootfs() { purplish_rootfs_build() }
    func eraseIOS() -> Bool { purplish_erase_ios() != 0 }
    func shutDown(force: Bool) -> Bool { purplish_shut_down(force) != 0 }
    func eraseDevice() -> Bool { purplish_erase_device() != 0 }
    func rootfsProgress() -> Double { purplish_rootfs_progress() }
    func installIPA(path: String) -> Bool { purplish_install_ipa(path) }
    func installRefusal() -> String {
        var buf = [CChar](repeating: 0, count: 512)
        return purplish_install_refusal(&buf, buf.count) ? String(cString: buf) : ""
    }
    func installPoll() -> (waiting: Int, status: String) {
        var buf = [CChar](repeating: 0, count: 768)
        let n = purplish_install_poll(&buf, buf.count)
        return (Int(n), String(cString: buf))
    }
    var hasPrecompile: Bool { true }
    func setPrecompile(_ on: Bool) { purplish_pcache_set_enabled(on) }
    func precompileInfo() -> (bytes: Int64, state: Int) {
        var st: Int32 = 0
        let b = purplish_pcache_info(&st)
        return (b, Int(st))
    }
    func resetPrecompile() { purplish_pcache_reset() }
    func jailbreak() { purplish_jailbreak() }
    func safeMode() { purplish_safe_mode() }
    func safeModePending() -> Bool { purplish_safe_mode_pending() }
    func jailbreakPoll() -> (state: Int, progress: Double, message: String) {
        var buf = [CChar](repeating: 0, count: 512)
        var p = 0.0
        let s = purplish_jailbreak_poll(&p, &buf, buf.count)
        return (Int(s), p, String(cString: buf))
    }
    func frameCounts() -> (screen: UInt64, gl: UInt64) { (purplish_frames_presented(), purplish_gl_frames()) }
    func poll() -> (phase: Int, status: String, frames: UInt64) {
        var buf = [CChar](repeating: 0, count: 512)
        let ph = purplish_ui_poll(&buf, buf.count)
        // frames: 0 until the first non-black frame, so the boot logo stays over black guest frames.
        return (Int(ph), String(cString: buf), purplish_frame_lit() ? purplish_frames_presented() : 0)
    }
}

/// The host UI stays portrait on iPad too (Info.plist does the same): turning the host would turn the phone and its
/// screen with it. The guest still turns its own UI from the motion sensors.
/// Foldable host (iPhone Duo): portrait only when full screen. A portrait-only app opened while held landscape gets a
/// phone-sized letterbox that reports itself as portrait, so on a foldable landscape stays allowed: the scene gets the
/// whole screen, the app asks for portrait, and only once it is portrait does it lock (iOS 26 locks whatever orientation
/// is current, so locking any earlier, e.g. right after split view, would hold landscape). Opening the hinge or split
/// view unlocks again. In split view the pane follows the system: it is phone-shaped either way and lays out like the closed
/// screen.
final class PortraitHostingController: UIHostingController<AnyView> {
    override var supportedInterfaceOrientations: UIInterfaceOrientationMask { foldable ? .allButUpsideDown : .portrait }
    override var preferredInterfaceOrientationForPresentation: UIInterfaceOrientation { .portrait }
    // IMPORTANT: prefersHomeIndicatorAutoHidden MUST be false for UIKit to honor
    // preferredScreenEdgesDeferringSystemGestures (.all = require 2 swipes to exit or open host CC/NC).
    override var preferredScreenEdgesDeferringSystemGestures: UIRectEdge { .all }
    override var prefersHomeIndicatorAutoHidden: Bool { false }
    override var prefersStatusBarHidden: Bool { true }
    @available(iOS 26.0, *)
    override var prefersInterfaceOrientationLocked: Bool { !foldable || pinned }   // iPadOS 26+: lock while full screen

    override func viewDidAppear(_ animated: Bool) {
        super.viewDidAppear(animated)
        setNeedsUpdateOfScreenEdgesDeferringSystemGestures()
        setNeedsStatusBarAppearanceUpdate()
    }

    private var foldable = false
    private var hingeOpen = false
    private var pinned = false   // foldable, full screen and portrait: locked

    override func viewDidLoad() {
        super.viewDidLoad()
        if #available(iOS 27.1, *) {
            view.addInteraction(UIHingeInteraction { [weak self] _, update in
                guard let self, let hinge = update.hinge else { return }
                let open = hinge.status != .closed
                guard !self.foldable || open != self.hingeOpen else { return }
                let first = !self.foldable
                self.foldable = true
                self.hingeOpen = open
                if first { self.setNeedsUpdateOfSupportedInterfaceOrientations() }
                if open { self.setPinned(false) }   // opening: let the scene take the whole inner screen first
                self.view.setNeedsLayout()
            })
        }
    }
    private func setPinned(_ on: Bool) {
        guard on != pinned else { return }
        pinned = on
        if #available(iOS 26.0, *) { setNeedsUpdateOfPrefersInterfaceOrientationLocked() }
    }
    override func viewDidLayoutSubviews() {
        super.viewDidLayoutSubviews()
        guard foldable, let scene = view.window?.windowScene else { return }
        // Split view: open, but the window is not the whole inner screen (669x951 pt on the Duo). UIScreen can't tell:
        // in a pane it reports the pane's size.
        let w = view.window!.bounds.size
        let split = hingeOpen && max(w.width, w.height) < 900
        let io = scene.effectiveGeometry.interfaceOrientation
        if split {
            setPinned(false)
        } else if io == .portrait {
            if !pinned { DispatchQueue.main.async { [weak self] in self?.setPinned(true) } }
        } else {
            setPinned(false)
            scene.requestGeometryUpdate(.iOS(interfaceOrientations: .portrait)) { NSLog("[ui] portrait request failed: \($0)") }
        }
    }
}

@_cdecl("purplish_make_root_vc")
func purplish_make_root_vc() -> UnsafeMutableRawPointer {
    // Match the host iPhone's native screen resolution (e.g. iPhone 17: 1206x2622 @3x, 460 ppi).
    let nb = UIScreen.main.nativeBounds.size
    let w = UInt32(min(nb.width, nb.height).rounded()) & ~UInt32(1)
    let h = UInt32(max(nb.width, nb.height).rounded()) & ~UInt32(1)
    let sc = UInt32(max(1, min(4, UIScreen.main.nativeScale.rounded())))
    let ppi: UInt32 = sc >= 3 ? 460 : 326
    if w >= 320 && h >= 480 {
        greenish_set_screen(w, h, sc, ppi)
    }
    return MainActor.assumeIsolated {
        let m = EmuModel(backend: DeviceBackend())
        let vc = PortraitHostingController(rootView: AnyView(RootView().environmentObject(m)))
        vc.view.backgroundColor = .black
        return Unmanaged.passRetained(vc as UIViewController).toOpaque()
    }
}
