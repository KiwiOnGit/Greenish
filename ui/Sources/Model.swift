import SwiftUI
import Metal
#if os(iOS)
import os
#endif

enum Route: Hashable { case interface, graphics, jit, storage }

/// How the running phone is shown. fit (default): real size when the whole body fits, else scaled down to fit, centred;
/// real: the 3D model at real size, resting at the bottom (as the drawn phone was), bezels trimmed on a short host;
/// free: the 3D model centred, turned and zoomed by hand; adaptive: the screen fills the width (2D, no model).
enum DisplayMode: String, CaseIterable {
    case fit, real, free, adaptive
    var title: String { ["Best Fit", "Real Size", "Free", "Adaptive"][Self.allCases.firstIndex(of: self)!] }
    var symbol: String { ["arrow.down.right.and.arrow.up.left", "iphone", "rotate.3d", "arrow.up.left.and.arrow.down.right"][Self.allCases.firstIndex(of: self)!] }
}

/// Where the volume and Sleep/Wake buttons go. Adaptive on an iPhone or iPad: beside the Home button, or hidden
/// (Settings > Interface > Hide Buttons). top: a bar above the screen, kept only where it costs no screen height
/// (Mac window, side-column host) and for the corner menu alone in the 3D views.
enum ButtonPlace { case top, home, hidden }

/// A device the startup picker shows (as its 3D model). The host boots the selected one (its --profile), each with
/// its own iOS package (App Support/.../ios6-ipsw[-<board>]).
struct DeviceDef: Identifiable, Hashable {
    let id: String          // board, e.g. n90ap
    let name: String
    let os: String          // default firmware (firmwares[0])
    let model: String       // Resources/<model>.usdz (3d/<model>/<model>.usdz)
    let profile: String     // native/profile: ios-user --profile (default firmware)
    let spec: PhoneSpec     // sizes (ui/Sources/Phone.swift)
    /// "iPhone" or "iPad", for text about the emulated device.
    var kind: String { name.hasPrefix("iPad") ? "iPad" : "iPhone" }
    var extraFirmwares: [FirmwareDef] = []
    var beta = false        // the default firmware is in bring-up too (shown as beta)
    /// Colourways (3D model per colour; the first is the default). Empty: one look, `model`. Picked per device
    /// (EmuModel.model(for:), UserDefaults "color.<id>").
    var colors: [DeviceColor] = []
    /// Firmwares the device can run; the first is the default. Each has its own iOS package (main.mm ipsw_pkg_dir).
    var firmwares: [FirmwareDef] { [FirmwareDef(os: os, profile: profile, beta: beta)] + extraFirmwares }
}
/// One colourway of a device: its name, 3D model (Resources/<model>.usdz) and the swatch the picker shows.
struct DeviceColor: Hashable {
    let name: String
    let model: String
    let swatch: UInt32      // 0xRRGGBB (body metal, the colour you see first)
    var front: UInt32 = 0   // 0xRRGGBB, front glass: drawn as the swatch's inner dot
}
/// One iOS build for a device: its version and ios-user --profile. beta: bring-up, shown as such in the picker.
struct FirmwareDef: Hashable {
    let os: String
    let profile: String
    var beta = false
    var title: String { "iOS \(os)" + (beta ? " (beta)" : "") }
}
enum Tab: Hashable { case devices, settings }

/// IPA installs (guest installd, apprt/ios/guest/appinstalld.c): what the Install App row shows.
struct InstallState: Equatable {
    enum Kind { case none, waiting, installing, done, failed }
    var kind: Kind = .none
    var waiting = 0          // IPAs not started yet (queued until iOS runs, or behind the current one)
    var percent = 0
    var file = ""
    var detail = ""
}

/// Startup phase, as reported by the host app (apprt/ios/main.mm purplish_ui_poll).
/// ready = JIT done, waiting for the device to be picked in the startup list (raw 5; `order` gives the startup order).
/// needRootfs = no iOS package yet, waiting for buildRootfs(); installing = building it from the IPSW (after JIT).
/// priming = a new install's first boot, hidden behind the startup page; then booting/running at Setup.app.
/// off = iOS was powered off; picking the device boots it again (no app restart: the JIT stays set up).
enum Phase: Int {
    case failed = -1, starting = 0, jit = 1, preparing = 2, booting = 3, running = 4, ready = 5, needRootfs = 6, installing = 7, priming = 8, off = 9
    var order: Int {
        switch self {
        case .failed: return -1
        case .needRootfs: return 0
        case .installing: return 1
        case .starting: return 2
        case .jit: return 3
        case .preparing: return 4
        case .priming: return 5
        case .ready, .off: return 6
        case .booting: return 7
        case .running: return 8
        }
    }
}

/// Hardware buttons (native/host/display_ios.mm purplish_button ids).
// ringer: down = ring, up = silent. home is a touch on the button: on Touch ID phones the core decides from the guest's
// sensor state whether it is a finger on the sensor or a press (native/bio/mesa.h home_touch); homePress is a press
// with no finger (⌥-click on the Mac).
enum HWButton: Int { case home = 0, power = 1, volUp = 2, volDown = 3, ringer = 4, homePress = 5 }

/// The seam to the emulator. iPhone: apprt/ios/Bridge.swift. Mac: apprt/mac/MacApp.swift. Simulator: ui/Sim/SimApp.swift (mock).
protocol EmulatorBackend: AnyObject {
    func screenView() -> PlatformView
    func button(_ b: HWButton, down: Bool)
    func openJITHelper()
    func builtInJIT() -> BuiltInJITState      // built-in StikJIT (apprt/ios/BuiltInJIT.swift)
    func startBuiltInJIT() -> Bool           // start the built-in JIT helper; false = could not
    func connectLocalDevVPN()                // open LocalDevVPN to turn it on (it comes back to Purplish)
    func importPairingFile(_ url: URL) -> String?   // copy a picked pairing file for built-in JIT; nil = done, else why not
    func start()        // boot iOS (phase .ready waits for it)
    func setProfile(_ p: String) -> Bool   // device picked (--profile, e.g. ios6.1.3:n41ap), before boot only; false = refused
    func buildRootfs()  // get iOS from Apple's IPSW (phase .needRootfs waits for it)
    func rootfsProgress() -> Double   // 0...1 while .installing
    func eraseDevice() -> Bool   // deletes the downloaded iOS (phase goes .needRootfs); true = iOS was running and powers off first
    func shutDown(force: Bool) -> Bool   // iOS running: shut down (iOS does it) or force (host ends it); true = asked
    func eraseIOS() -> Bool   // fresh iOS install (Setup.app at the next start), never boots; true = iOS was running and powers off
    func installIPA(path: String) -> Bool   // hand an IPA to the running iOS (the file at path is moved); false = refused
    func installRefusal() -> String   // why the last installIPA said no ("" = no reason given), e.g. MinimumOSVersion too high
    func installPoll() -> (waiting: Int, status: String)   // status: "<state>\t<percent>\t<file>\t<detail>" or ""
    func poll() -> (phase: Int, status: String, frames: UInt64)
    func jailbreak()    // Cydia bootstrap into iOS's data (download, then iOS restarts for it if it runs)
    func jailbreakPoll() -> (state: Int, progress: Double, message: String)   // state: JailbreakState raw value
    func safeMode()     // Substrate safe mode at the next SpringBoard start (iOS restarts for it if it runs)
    func safeModePending() -> Bool   // queued, iOS not started since
    func setUpscale(mode: Int, stops: Float)   // native/host/upscale.mm: 0 smooth, 1 FSR; stops 0 = sharpest
    /// Precompiled system code (native/cpu/jit_pcache.cpp): iPhone and Mac apps.
    var hasPrecompile: Bool { get }
    func setPrecompile(_ on: Bool)             // from the next iOS start
    func precompileInfo() -> (bytes: Int64, state: Int)   // state: 0 none, 1 ready, 2 recording now
    func resetPrecompile()                     // deletes it; the next start records it again
    func frameImage() -> CGImage?   // latest guest frame (3D phone)
    func touch(phase: Int, x: Int, y: Int)   // one finger in guest screen pixels: 0 began, 1 moved, 2 ended
    func touches(_ t: [ScreenTouch])          // multitouch: the fingers that changed in one host event (3D phone)
    // Declared here (not only in the extension below) so calls through `any EmulatorBackend` reach the backend's own
    // versions; the extension gives the defaults for backends without them (the Simulator mock).
    func frameToTexture(_ tex: MTLTexture, serial: inout UInt64) -> Bool
    func frameSize() -> CGSize?
    func setScreenShown(_ on: Bool)
    func frameCounts() -> (screen: UInt64, gl: UInt64)
    func packageDir(_ profile: String) -> URL?
    func deletePackage(_ profile: String, userOnly: Bool) -> Bool
}
extension EmulatorBackend {
    /// 3D phone: latest frame into `tex` (BGRA8, frameSize) if newer than `serial`. false: use frameImage().
    func frameToTexture(_ tex: MTLTexture, serial: inout UInt64) -> Bool { false }
    func frameSize() -> CGSize? { nil }
    /// false while the 3D phone covers the 2D screen view: it is not drawn then.
    func setScreenShown(_ on: Bool) {}
    /// Show FPS: frames presented to the screen and guest GL frames presented, since start.
    func frameCounts() -> (screen: UInt64, gl: UInt64) { (0, 0) }
    /// Settings > Storage: a profile's iOS package dir (may not exist); nil = unknown or not available.
    func packageDir(_ profile: String) -> URL? { nil }
    /// Another (not picked) iOS: deletes its user data (userOnly) or the whole package. false = refused.
    func deletePackage(_ profile: String, userOnly: Bool) -> Bool { false }
    /// Touch ID: whether the finger on the Home button is an enrolled one (false: every match fails).
    func setFingerKnown(_ known: Bool) {}
}

/// One guest finger in screen pixels; id stays the same while the finger is down (UITouch pointer, 0 for the mouse).
struct ScreenTouch { let id: UInt64; let phase: Int; let x: Int; let y: Int }

/// Settings > Graphics > Upscaling. Sharp = AMD FSR1 when the screen is drawn bigger than 640x960.
enum Upscaler: Int, CaseIterable { case smooth = 0, sharp = 1 }
/// FSR sharpen strength, as RCAS stops (0 = sharpest).
enum Sharpness: Int, CaseIterable {
    case low = 0, medium = 1, high = 2
    var stops: Float { [1.0, 0.2, 0.0][rawValue] }
    var title: String { ["Low", "Medium", "High"][rawValue] }
}

/// 3D phone (ui/Sources/Phone3D.swift): the live frame for the model's display, and touches from it. Defaults keep
/// other backends (the Simulator mock) building.
extension EmulatorBackend {
    func frameImage() -> CGImage? { nil }
    func touch(phase: Int, x: Int, y: Int) {}
    /// Backends without multitouch (macOS mouse, Simulator mock): the first finger only.
    func touches(_ t: [ScreenTouch]) { if let f = t.first { touch(phase: f.phase, x: f.x, y: f.y) } }
    func setProfile(_ p: String) -> Bool { true }
    var hasPrecompile: Bool { false }
    func setPrecompile(_ on: Bool) {}
    func precompileInfo() -> (bytes: Int64, state: Int) { (0, 0) }
    func resetPrecompile() {}
    func installRefusal() -> String { "" }
    func builtInJIT() -> BuiltInJITState { BuiltInJITState() }
    func startBuiltInJIT() -> Bool { false }
    func connectLocalDevVPN() {}
    func importPairingFile(_ url: URL) -> String? { "Pairing files are for iPhone only." }
}

/// Built-in StikJIT: supported = this iPhone can use it (iOS 17.4+, not LiveContainer); hasPairing = a pairing file
/// is imported; running = the helper is attaching; failed = the last try did not enable JIT.
struct BuiltInJITState: Equatable { var supported = false, hasPairing = false, running = false, failed = false }

/// Settings > Jailbreak (apprt/ios/main.mm purplish_jailbreak_poll). done = Cydia is in iOS's data (Erase removes it).
enum JailbreakState: Int { case failed = -1, none = 0, downloading = 1, pending = 2, installing = 3, done = 4 }

final class EmuModel: ObservableObject {
    let backend: EmulatorBackend
    var deviceName: String { device.name }
    var osVersion: String { firmware.os }

    @Published var phase: Phase = .starting
    @Published var status = ""
    /// Phone screen vs startup page. Showing the phone lands in the Start In view (the 3D model glides down from the
    /// picker); the others are picked afterwards from the corner menu.
    /// Mac only: the phone turned a quarter left (1, its top to the left), right (-1) or upright (0). The guest is told
    /// by the accelerometer (StageWindowController); on iPhone the host itself turns.
    @Published var rotation = 0
    static let rotateTime: TimeInterval = 0.45
    @Published var showPhone = false {
        didSet { if showPhone && !oldValue && Phone3DController.available { displayMode = startView } }
    }
    /// The view a booted phone opens in (Settings > Graphics > Start In), for every device: Best Fit (default), Real
    /// Size or Adaptive.
    @Published var startView: DisplayMode = {
        let v = DisplayMode(rawValue: UserDefaults.standard.string(forKey: "startView") ?? "") ?? .fit
        return v == .free ? .fit : v
    }() {
        didSet { UserDefaults.standard.set(startView.rawValue, forKey: "startView") }
    }
    @Published var showSettings = false    // startup page as a sheet over the phone
    @Published var path: [Route] = []
    @Published var tab: Tab = .devices { didSet { if tab != oldValue { path = [] } } }
    /// The host waits for the JIT debugger forever (main.mm); after this long in the foreground the UI calls it an error.
    @Published var jitStuck = false
    /// Always use the StikDebug app, never the pairing file (BuiltInJIT.useStikDebugKey).
    @Published var jitUseStikDebug = UserDefaults.standard.bool(forKey: "jitUseStikDebug") {
        didSet { UserDefaults.standard.set(jitUseStikDebug, forKey: "jitUseStikDebug") }
    }
    @Published var builtIn = BuiltInJITState()
    /// JIT is not on and nothing is enabling it: ask (Use StikDebug / Use Pairing File).
    var jitNeedsChoice: Bool {
        phase == .jit && !builtIn.running
            && (jitStuck || builtIn.failed || (!jitUseStikDebug && !(builtIn.supported && builtIn.hasPairing)))
    }
    func useStikDebug() { jitWait = 0; jitStuck = false; backend.openJITHelper() }
    /// Connect LocalDevVPN, then try the pairing file again once Purplish is back in front.
    private var vpnPending = false
    func connectVPN() { vpnPending = true; backend.connectLocalDevVPN() }
    /// Pairing file there: start the built-in helper. false = no pairing file yet (pick one).
    func usePairing() -> Bool {
        guard builtIn.hasPairing, backend.startBuiltInJIT() else { return false }
        jitWait = 0; jitStuck = false
        builtIn = backend.builtInJIT()
        return true
    }
    /// Pairing file picked; nil = imported, else why not.
    func importPairing(_ url: URL) -> String? {
        let e = backend.importPairingFile(url)
        builtIn = backend.builtInJIT()
        return e
    }
    private var jitWait = 0.0

    // Saved to Documents/purplish.env, read by the app at launch (main.mm): apply next start.
    @Published var perfLog: Bool { didSet { setEnv("PURPLISH_PERF", perfLog ? "1" : nil) } }
    /// Settings > Graphics > Experimental > 120 Hz: guest panel and host display link at 120 Hz
    /// (PURPLISH_VSYNC_HZ, native/gfx/surface.cpp). Set in this process too, so it applies from the next iOS start.
    @Published var hz120: Bool {
        didSet {
            writeEnv("PURPLISH_VSYNC_HZ", hz120 ? "120" : nil)
            if hz120 { setenv("PURPLISH_VSYNC_HZ", "120", 1) } else { unsetenv("PURPLISH_VSYNC_HZ") }
        }
    }
    /// 120 Hz > Frame Generation (experimental, off): VideoToolbox makes a frame between each two frames of a game
    /// held to 60 Hz (PURPLISH_FRAMEGEN, native/host/framegen.mm). Applies within a second.
    @Published var hz120FrameGen: Bool {
        didSet {
            writeEnv("PURPLISH_FRAMEGEN", hz120FrameGen ? "1" : nil)
            if hz120FrameGen { setenv("PURPLISH_FRAMEGEN", "1", 1) } else { unsetenv("PURPLISH_FRAMEGEN") }
        }
    }
    /// Settings > Graphics > Show FPS (debug, off by default): GL and screen frame rates over the phone. Saved in
    /// UserDefaults, applies at once.
    @Published var hideButtons: Bool = UserDefaults.standard.bool(forKey: "hideButtons") {
        didSet { UserDefaults.standard.set(hideButtons, forKey: "hideButtons") }
    }
    @Published var showFPS: Bool = UserDefaults.standard.bool(forKey: "showFPS") {
        didSet { UserDefaults.standard.set(showFPS, forKey: "showFPS"); fps = nil; fpsLast = nil }
    }
    /// Last whole second: guest GL frames and frames presented to the screen. nil while off or before a second.
    @Published private(set) var fps: (gl: Int, screen: Int)?
    private var fpsLast: (t: Double, screen: UInt64, gl: UInt64)?
    /// JIT cache (code pool) in MB, 0 = Automatic (JitCache.auto). iPhone only: the Mac has no pool.
    @Published var jitCacheMB: Int { didSet { setEnv("PURPLISH_POOL_MB", jitCacheMB > 0 ? String(jitCacheMB) : nil) } }
    /// Precompiled system code (native/cpu/jit_pcache.cpp). Settings > JIT holds the default (off unless turned on);
    /// the device section in Settings overrides it per device and iOS version (profile). Both live in UserDefaults; the
    /// value for the picked profile goes to purplish.env (PURPLISH_PCACHE=1) and the host, used from the next iOS start.
    /// Touch ID phones: the finger touching the Home button is an enrolled one. Off tests failed matches. Not saved.
    @Published var fingerKnown = true { didSet { backend.setFingerKnown(fingerKnown) } }
    var touchID: Bool { profile.hasSuffix(":n51ap") }
    @Published var precompileDefault: Bool {
        didSet { UserDefaults.standard.set(precompileDefault, forKey: "pcacheDefault"); applyPrecompile() }
    }
    @Published private var precompileOverride: [String: Bool]
    var precompile: Bool {
        get { precompileOverride[profile] ?? precompileDefault }
        set {
            precompileOverride[profile] = newValue == precompileDefault ? nil : newValue   // same as the default: follow it
            UserDefaults.standard.set(precompileOverride, forKey: "pcacheOverride")
            applyPrecompile()
        }
    }
    private func applyPrecompile() { writeEnv("PURPLISH_PCACHE", precompile ? "1" : nil); backend.setPrecompile(precompile) }
    @Published var precompileBytes: Int64 = 0
    @Published var precompileState = 0   // 0 none, 1 ready, 2 recording now
    var precompileAvailable: Bool { backend.hasPrecompile }
    func refreshPrecompile() {
        let i = backend.precompileInfo()
        if i.bytes != precompileBytes { precompileBytes = i.bytes }
        if i.state != precompileState { precompileState = i.state }
    }
    func resetPrecompile() { backend.resetPrecompile(); refreshPrecompile() }
    @Published var rootfsProgress = 0.0
    @Published var eraseQueued = false
    /// Erase iPhone: never starts iOS. Running = it powers off and is erased (the page shows it off); off = erased now;
    /// not started yet = erased when it starts. Either way the next start shows Setup.
    @Published var erased = false
    func eraseIOS() {
        let wasUp = phase == .running || phase == .booting || phase == .off
        _ = backend.eraseIOS()
        if wasUp { erased = true } else { eraseQueued = true }
    }
    /// Erase Device: deletes the downloaded iOS. Running = it powers off first; the page then asks to download iOS again.
    func eraseDevice() {
        _ = backend.eraseDevice()
        eraseQueued = false
        erased = false
        jailbreak = .none
    }
    @Published var jailbreak = JailbreakState.none
    @Published var jailbreakProgress = 0.0
    @Published var jailbreakError = ""
    func startJailbreak() {
        backend.jailbreak()
        tick()
    }
    /// Settings > Restart in Safe Mode (jailbroken): SpringBoard starts once without tweaks, to remove a bad one in Cydia.
    @Published var safeModeQueued = false
    func restartInSafeMode() {
        backend.safeMode()
        tick()
    }
    @Published var settingsChanged = false
    /// Adaptive screen: the iOS screen fills the width, only the Home button below; off = iPhone 4 drawn at real size.
    /// A UI choice, applies at once (UserDefaults, not purplish.env).
    @Published var displayMode: DisplayMode = EmuModel.savedDisplayMode() {
        didSet { UserDefaults.standard.set(displayMode.rawValue, forKey: "displayMode") }
    }
    /// The 2D adaptive layout (PhoneView). Also when the 3D model is missing from the bundle: then PhoneView draws
    /// the phone for Real Size and Free too.
    var adaptive: Bool {
        get { displayMode == .adaptive }
        set { displayMode = newValue ? .adaptive : .fit }
    }
    private static func savedDisplayMode() -> DisplayMode {
        let d = UserDefaults.standard
        if let s = d.string(forKey: "displayMode"), let m = DisplayMode(rawValue: s) { return m }
        return d.bool(forKey: "adaptiveScreen") ? .adaptive : d.bool(forKey: "phone3D") ? .free : .fit   // older settings
    }
    /// Release order (picker left to right). The default device is `defaultProfile` (iPhone 4), not devices[0].
    let devices = [
        // iPhone (2007, a.k.a. iPhone 2G): iOS 1.0 and 3.0 (bring-up).
        DeviceDef(id: "m68ap", name: "iPhone", os: "1.0", model: "iphone2g", profile: "ios1.0:m68ap", spec: .iphone2g,
                  extraFirmwares: [FirmwareDef(os: "3.0", profile: "ios3.0:m68ap", beta: true)]),
        // iPhone 3G: iOS 2.0, 2.2.1 and 3.0 (bring-up). Same shell as the 3GS: own model (3d/iphone3g, grey back print), 3GS sizes.
        DeviceDef(id: "n82ap", name: "iPhone 3G", os: "2.0", model: "iphone3g", profile: "ios2.0:n82ap", spec: .iphone3gs,
                  extraFirmwares: [FirmwareDef(os: "2.2.1", profile: "ios2.2.1:n82ap", beta: true),
                                   FirmwareDef(os: "3.0", profile: "ios3.0:n82ap", beta: true)]),
        // iPhone 3GS: iOS 3.0, 3.1.3, 4.3.5, 5.1.1, 6.1.3 and 6.1.6 (bring-up).
        DeviceDef(id: "n88ap", name: "iPhone 3GS", os: "3.1.3", model: "iphone3gs", profile: "ios3.1.3:n88ap", spec: .iphone3gs,
                  extraFirmwares: [FirmwareDef(os: "3.0", profile: "ios3.0:n88ap", beta: true),
                                   FirmwareDef(os: "4.3.5", profile: "ios4.3.5:n88ap", beta: true),
                                   FirmwareDef(os: "5.1.1", profile: "ios5.1.1:n88ap", beta: true),
                                   FirmwareDef(os: "6.1.3", profile: "ios6.1.3:n88ap", beta: true),
                                   FirmwareDef(os: "6.1.6", profile: "ios6.1.6:n88ap", beta: true)]),
        // iPhone 4 (GSM shell): black and white (3d/iphone4_black, 3d/iphone4_white; built from 3d/iphone4-4s/iphone4.blend).
        DeviceDef(id: "n90ap", name: "iPhone 4", os: "6.1.3", model: "iphone4_black", profile: "ios6.1.3", spec: .iphone4,
                  extraFirmwares: [FirmwareDef(os: "7.1.2", profile: "ios7.1.2", beta: true),
                                   FirmwareDef(os: "4.0", profile: "ios4.0:n90ap", beta: true),
                                   FirmwareDef(os: "4.2.1", profile: "ios4.2.1", beta: true),
                                   FirmwareDef(os: "4.3.5", profile: "ios4.3.5:n90ap", beta: true),
                                   FirmwareDef(os: "5.0", profile: "ios5.0", beta: true),
                                   FirmwareDef(os: "5.1.1", profile: "ios5.1.1:n90ap", beta: true)],
                  colors: [DeviceColor(name: "Black", model: "iphone4_black", swatch: 0x1a1a1a, front: 0x0a0a0a),
                           DeviceColor(name: "White", model: "iphone4_white", swatch: 0xe6e6e6, front: 0xf4f4f4)]),
        // iPhone 4S: iOS 5.0, 5.1.1 and 6.1.3 (bring-up). Own models (3d/iphone4s_*, from 3d/iphone4-4s/iphone4s.blend: band gaps,
        // mute, screws differ), same sizes as the 4.
        DeviceDef(id: "n94ap", name: "iPhone 4S", os: "5.1.1", model: "iphone4s_black", profile: "ios5.1.1:n94ap", spec: .iphone4,
                  extraFirmwares: [FirmwareDef(os: "5.0", profile: "ios5.0:n94ap"),
                                   FirmwareDef(os: "6.1.3", profile: "ios6.1.3:n94ap", beta: true)],
                  colors: [DeviceColor(name: "Black", model: "iphone4s_black", swatch: 0x1a1a1a, front: 0x0a0a0a),
                           DeviceColor(name: "White", model: "iphone4s_white", swatch: 0xe6e6e6, front: 0xf4f4f4)]),
        // iPhone 5: two colourways (3d/iphone5_slate, 3d/iphone5_white; built from 3d/iphone5-5s/iphone5.blend).
        DeviceDef(id: "n41ap", name: "iPhone 5", os: "6.1.3", model: "iphone5_slate", profile: "ios6.1.3:n41ap", spec: .iphone5,
                  extraFirmwares: [FirmwareDef(os: "6.1.4", profile: "ios6.1.4:n41ap"),
                                   FirmwareDef(os: "7.1.2", profile: "ios7.1.2:n41ap", beta: true)],
                  colors: [DeviceColor(name: "Black & Slate", model: "iphone5_slate", swatch: 0x3a3f45, front: 0x0a0a0a),
                           DeviceColor(name: "White & Silver", model: "iphone5_white", swatch: 0xd6d8d9, front: 0xf4f4f5)]),
        // iPhone 5s: iOS 7.1.2 and 7.0.1 (A7 / arm64 bring-up). Own models (3d/iphone5s_*, from 3d/iphone5-5s/iphone5s.blend),
        // same sizes as the 5.
        DeviceDef(id: "n51ap", name: "iPhone 5s", os: "7.1.2", model: "iphone5s_spacegray", profile: "ios7.1.2:n51ap", spec: .iphone5,
                  extraFirmwares: [FirmwareDef(os: "7.0.1", profile: "ios7.0.1:n51ap", beta: true),
                                   FirmwareDef(os: "8.0", profile: "ios8.0:n51ap", beta: true)], beta: true,
                  colors: [DeviceColor(name: "Space Gray", model: "iphone5s_spacegray", swatch: 0x86878b, front: 0x0a0a0a),
                           DeviceColor(name: "Silver", model: "iphone5s_silver", swatch: 0xd8d9d8, front: 0xf4f4f5),
                           DeviceColor(name: "Gold", model: "iphone5s_gold", swatch: 0xdcc6aa, front: 0xf4f4f5)]),
        // iPad mini (1st gen, Wi-Fi): iOS 6.1.3 (bring-up). Two colourways (3d/3d-gather/ipad-mini-1-wifi/model/ipadmini1_*.usdz).
        DeviceDef(id: "p105ap", name: "iPad mini", os: "6.1.3", model: "ipadmini1_slate", profile: "ios6.1.3:p105ap", spec: .ipadmini,
                  beta: true,
                  colors: [DeviceColor(name: "Black & Slate", model: "ipadmini1_slate", swatch: 0x3a3f45, front: 0x0a0a0a),
                           DeviceColor(name: "White & Silver", model: "ipadmini1_white", swatch: 0xd6d8d9, front: 0xf4f4f5)]),
    ]
    let defaultProfile = "ios6.1.3"
    /// The picked device. Switching works while iOS is not running (canSwitchDevice: before the first boot or powered
    /// off; the host then starts a fresh run for it). The host checks that device's iOS package (phase .ready or .needRootfs). Saved in purplish.env (PURPLISH_PROFILE) for the next launch.
    @Published var deviceIndex = 0 {
        didSet {
            headingOffset = 0
            guard deviceIndex != oldValue else { return }
            let fw = firmwareIndex
            // Keep the version the old device ran: one picked at launch from purplish.env was never saved, so
            // swiping away and back fell to its first version (another iOS, another overlay).
            UserDefaults.standard.set(fw, forKey: "firmware." + devices[oldValue].id)
            firmwareIndex = min(EmuModel.savedFirmware(device.id), device.firmwares.count - 1)
            if !backend.setProfile(profile) { deviceIndex = oldValue; firmwareIndex = fw; return }
            PhoneSpec.current = device.spec
            PhoneSpec.setFirmware(profile)
            saveProfile()
            applyPrecompile()
        }
    }
    var device: DeviceDef { devices[deviceIndex] }
    /// Carousel: the device the row is heading to (offset from deviceIndex), set while it still moves, so the picker
    /// panel's name and version follow the swipe at once instead of after the glide (Phone3DController.onHeading).
    @Published var headingOffset = 0
    func headDevice(by k: Int) { let v = canSwitchDevice ? k : 0; if v != headingOffset { headingOffset = v } }
    var panelDevice: DeviceDef { devices[(deviceIndex + headingOffset % devices.count + devices.count) % devices.count] }
    /// The panel device's version: the picked one, or that device's saved choice while heading to it.
    var panelFirmware: FirmwareDef {
        guard headingOffset != 0 else { return firmware }
        let d = panelDevice
        return d.firmwares[min(max(EmuModel.savedFirmware(d.id), 0), d.firmwares.count - 1)]
    }
    /// The picked firmware of the picked device (index into device.firmwares), switched like the device (canSwitchDevice).
    /// Remembered per device (UserDefaults) and, for the current one, in purplish.env (PURPLISH_PROFILE).
    @Published private(set) var firmwareIndex = 0
    var firmware: FirmwareDef { device.firmwares[min(firmwareIndex, device.firmwares.count - 1)] }
    var profile: String { firmware.profile }
    func selectFirmware(_ i: Int) {
        guard i != firmwareIndex, i >= 0, i < device.firmwares.count, canSwitchDevice else { return }
        let old = firmwareIndex
        firmwareIndex = i
        if !backend.setProfile(profile) { firmwareIndex = old; return }
        PhoneSpec.setFirmware(profile)
        UserDefaults.standard.set(i, forKey: "firmware." + device.id)
        saveProfile()
        applyPrecompile()
    }
    /// The version `d` boots: the picked one for the current device, else its saved choice (Mac device list).
    func firmware(of d: DeviceDef) -> FirmwareDef {
        d.id == device.id ? firmware : d.firmwares[min(max(EmuModel.savedFirmware(d.id), 0), d.firmwares.count - 1)]
    }
    private static func savedFirmware(_ id: String) -> Int { UserDefaults.standard.integer(forKey: "firmware." + id) }
    /// Picked colourway per device (index into DeviceDef.colors), saved in UserDefaults "color.<id>". Only looks:
    /// switching swaps the 3D model live, nothing else changes.
    @Published private(set) var colorChoice: [String: Int] = [:]
    func colorIndex(_ d: DeviceDef) -> Int {
        guard !d.colors.isEmpty else { return 0 }
        return min(max(colorChoice[d.id] ?? UserDefaults.standard.integer(forKey: "color." + d.id), 0), d.colors.count - 1)
    }
    func selectColor(_ i: Int, of d: DeviceDef) {
        guard i >= 0, i < d.colors.count, i != colorIndex(d) else { return }
        colorChoice[d.id] = i
        UserDefaults.standard.set(i, forKey: "color." + d.id)
    }
    /// The 3D model to show for `d`: its picked colourway, else its one model.
    func model(for d: DeviceDef) -> String { d.colors.isEmpty ? d.model : d.colors[colorIndex(d)].model }
    private func saveProfile() { writeEnv("PURPLISH_PROFILE", profile == defaultProfile ? nil : profile) }
    /// Picker swipe: next (+1) or previous (-1) device, wrapping. false = not switched (refused or not possible now).
    @discardableResult func switchDevice(by d: Int) -> Bool {
        guard canSwitchDevice else { return false }
        let was = deviceIndex
        withAnimation { deviceIndex = (deviceIndex + d + devices.count) % devices.count }
        return deviceIndex != was
    }
    var canSwitchDevice: Bool { devices.count > 1 && (phase == .ready || phase == .needRootfs || phase == .off) }
    /// Screen upscaling: UI choice, applies at once (UserDefaults).
    @Published var upscaler = Upscaler(rawValue: UserDefaults.standard.object(forKey: "upscaler") as? Int ?? 1) ?? .sharp {
        didSet { UserDefaults.standard.set(upscaler.rawValue, forKey: "upscaler"); applyUpscale() }
    }
    @Published var sharpness = Sharpness(rawValue: UserDefaults.standard.object(forKey: "sharpness") as? Int ?? 1) ?? .medium {
        didSet { UserDefaults.standard.set(sharpness.rawValue, forKey: "sharpness"); applyUpscale() }
    }
    func applyUpscale() { backend.setUpscale(mode: upscaler.rawValue, stops: sharpness.stops) }
    @Published var silent = false   // ring/silent switch (the guest boots with ring)
    @Published var install = InstallState()
    @Published var installError: String?

    /// An IPA is being copied in, handed to iOS, or installing: Install App is off until it is done or failed.
    @Published private(set) var installAdding = false
    var installBusy: Bool { installAdding || install.kind == .installing || install.kind == .waiting }
    /// One app at a time, and only while iOS runs (nothing queues).
    var canInstall: Bool { phase == .running && !installBusy }

    /// File picked in Files: copy it into the app (off the main thread: IPAs can be large), then hand it to iOS.
    func installIPA(from url: URL) {
        guard canInstall else {
            installError = phase != .running ? "Start iOS first, then install \(url.lastPathComponent)."
                : "Another app is installing. Try \(url.lastPathComponent) again when it is done."
            return
        }
        installAdding = true
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let scoped = url.startAccessingSecurityScopedResource()
            defer { if scoped { url.stopAccessingSecurityScopedResource() } }
            let tmp = FileManager.default.temporaryDirectory.appendingPathComponent(url.lastPathComponent)
            try? FileManager.default.removeItem(at: tmp)
            var err: String?
            do { try FileManager.default.copyItem(at: url, to: tmp) } catch {
                err = "Could not read \(url.lastPathComponent): \(error.localizedDescription)"
            }
            DispatchQueue.main.async {
                guard let self else { return }
                if err == nil && !self.backend.installIPA(path: tmp.path) {
                    let why = self.backend.installRefusal()
                    err = why.isEmpty ? "Could not install \(url.lastPathComponent): iOS is not running or another app is installing."
                                      : "Could not install \(url.lastPathComponent). \(why)"
                }
                if err != nil { try? FileManager.default.removeItem(at: tmp) }
                if let err { self.installError = err }
                self.tick()
                self.installAdding = false
            }
        }
    }

    func toggleRinger() {
        silent.toggle()
        backend.button(.ringer, down: !silent)
    }

    private var timer: Timer?
    private var autoShown = false
    private var restoring = false     // a restore ran: its first boot shows the phone at once (Real Size)
    /// The restore just finished: its screen stays up a moment with the bar full (the last poll saw ~98%).
    @Published private(set) var restoreFull = false
    private var restoreHeld = false
    private let envURL: URL

    init(backend: EmulatorBackend) {
        self.backend = backend
        envURL = PlatformInfo.documentsURL.appendingPathComponent("purplish.env")
        let env = EmuModel.readEnv(envURL)
        perfLog = (Int(env["PURPLISH_PERF"] ?? "0") ?? 0) != 0
        hz120 = env["PURPLISH_VSYNC_HZ"] == "120"
        hz120FrameGen = env["PURPLISH_FRAMEGEN"] == "1"
        jitCacheMB = Int(env["PURPLISH_POOL_MB"] ?? "") ?? 0
        precompileDefault = UserDefaults.standard.bool(forKey: "pcacheDefault")
        precompileOverride = UserDefaults.standard.dictionary(forKey: "pcacheOverride") as? [String: Bool] ?? [:]
        // The device the host boots: launch env (tests) wins over purplish.env, as in the host.
        let prof = ProcessInfo.processInfo.environment["PURPLISH_PROFILE"] ?? env["PURPLISH_PROFILE"] ?? defaultProfile
        let known = devices.contains { $0.firmwares.contains { $0.profile == prof } }
        let want = known ? prof : defaultProfile   // unknown saved profile: the default device, not devices[0]
        if let i = devices.firstIndex(where: { $0.firmwares.contains { $0.profile == want } }) {
            _deviceIndex = Published(initialValue: i)
            _firmwareIndex = Published(initialValue: devices[i].firmwares.firstIndex { $0.profile == want } ?? 0)
            PhoneSpec.current = devices[i].spec
            PhoneSpec.setFirmware(want)
        }
        applyUpscale()   // didSet does not run for the saved values
        applyPrecompile()
        // The Graphics (GPU) switch is gone (GL always on): drop a saved PURPLISH_GL=off. Launch env (run.sh) still works.
        if env["PURPLISH_GL"] != nil { writeEnv("PURPLISH_GL", nil) }
        // The Pushed Package switch is gone: drop a saved PURPLISH_ROOTFS so the app boots the IPSW build again.
        // (Testing with the pushed package: launch env from apprt/ios/run.sh, which purplish.env does not touch.)
        if env["PURPLISH_ROOTFS"] != nil, let s = try? String(contentsOf: envURL, encoding: .utf8) {
            let lines = s.split(whereSeparator: \.isNewline).filter { !$0.hasPrefix("PURPLISH_ROOTFS=") }
            try? (lines.joined(separator: "\n") + (lines.isEmpty ? "" : "\n")).write(to: envURL, atomically: true, encoding: .utf8)
        }
        // StikDebug sends the app to the background: count JIT wait from the app coming back, not from the start.
        NotificationCenter.default.addObserver(forName: PlatformInfo.didBecomeActive, object: nil, queue: .main) { [weak self] _ in
            self?.jitWait = 0
            self?.jitStuck = false
            if let m = self { m.builtIn = m.backend.builtInJIT() }   // a pairing file dropped in with Files
            if let m = self, m.vpnPending {   // back from LocalDevVPN: give the tunnel a moment, then try again
                m.vpnPending = false
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) { if m.phase == .jit { _ = m.usePairing() } }
            }
        }
        timer = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [weak self] _ in self?.tick() }
        tick()
    }

    /// Show FPS: frame-count deltas over about one second (tick runs every 0.25 s).
    private func sampleFPS() {
        let c = backend.frameCounts(), t = ProcessInfo.processInfo.systemUptime
        guard let l = fpsLast, c.screen >= l.screen, c.gl >= l.gl else { fpsLast = (t, c.screen, c.gl); return }
        let dt = t - l.t
        guard dt >= 0.95 else { return }
        fps = (Int((Double(c.gl - l.gl) / dt).rounded()), Int((Double(c.screen - l.screen) / dt).rounded()))
        fpsLast = (t, c.screen, c.gl)
    }

    private func tick() {
        let p = backend.poll()
        var ph = Phase(rawValue: p.phase) ?? .starting
        if p.frames > 0 && ph == .booting { ph = .running }   // only a boot in progress (no stale frames on the startup page)
        if showFPS { sampleFPS() }
        if ph == .off && phase != .off {   // powered off: back to the startup page; the next boot shows the phone again
            autoShown = false
            showSettings = false
            path = []
            if rotation != 0 {
                // Mac: turned to landscape. Back to portrait first, then to the picker (it shows portrait phones).
                rotation = 0
                DispatchQueue.main.asyncAfter(deadline: .now() + Self.rotateTime + 0.05) { [weak self] in
                    guard let self, self.phase == .off else { return }
                    withAnimation(.easeInOut(duration: 0.4)) { self.showPhone = false }
                }
            } else {
                withAnimation(.easeInOut(duration: 0.4)) { showPhone = false }
            }
        }
        if ph != phase && (ph == .booting || ph == .failed) { rotation = 0 }   // every boot starts portrait
        if ph != phase { phase = ph }
        if ph == .installing || ph == .priming { restoring = true; restoreHeld = false }
        else if restoring && !restoreHeld && ph != .needRootfs && ph != .failed {
            // Done: show 100% before the phone comes up.
            restoreHeld = true
            rootfsProgress = 1
            restoreFull = true
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.9) { [weak self] in self?.restoreFull = false }
        }
        if restoreFull {
            // holding the full bar: the phone comes up on a later tick
        } else if restoring && (ph == .booting || ph == .running) {
            restoring = false
            autoShown = true
            withAnimation(.easeInOut(duration: 0.4)) { showPhone = true }
        } else if ph == .needRootfs || ph == .failed { restoring = false }
        if p.status != status { status = p.status }
        if ph == .jit {
            if PlatformInfo.isActive { jitWait += 0.25 }
        } else { jitWait = 0 }
        // Built-in helper still working (first use downloads the Developer Disk Image): not stuck yet.
        if ph == .jit { let b = backend.builtInJIT(); if b != builtIn { builtIn = b } }
        let stuck = jitWait >= 10
        if stuck != jitStuck { jitStuck = stuck }
        if ph == .installing || ph == .priming {
            let r = backend.rootfsProgress()
            if abs(r - rootfsProgress) >= 0.001 { rootfsProgress = r }
        }
        let ip = backend.installPoll()
        var st = InstallState(waiting: ip.waiting)
        let f = ip.status.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
        if f.count >= 4 {
            st.percent = Int(f[1]) ?? 0
            st.file = f[2]
            st.detail = f[3]
            switch f[0] {
            case "installing": st.kind = .installing
            case "done": st.kind = .done
            case "failed": st.kind = .failed
            default: break
            }
        }
        if st.kind == .none && st.waiting > 0 { st.kind = .waiting }
        // installd refused it: say so once (success needs no word, the icon shows up on the Home screen).
        if st.kind == .failed && (install.kind != .failed || install.file != st.file) {
            installError = "\(st.file) did not install: \(st.detail)."
        }
        if st != install { install = st }
        let jb = backend.jailbreakPoll()
        let js = JailbreakState(rawValue: jb.state) ?? .none
        if js != jailbreak { jailbreak = js }
        if abs(jb.progress - jailbreakProgress) >= 0.01 || (jb.progress == 0) != (jailbreakProgress == 0) { jailbreakProgress = jb.progress }
        if jb.message != jailbreakError { jailbreakError = jb.message }
        let sm = backend.safeModePending()
        if sm != safeModeQueued { safeModeQueued = sm }
        // iOS is on (booting or running): the phone is shown once per boot; after that Show iPhone brings it back.
        if (ph == .booting || ph == .running) && !autoShown {
            autoShown = true
            withAnimation(.easeInOut(duration: 0.4)) { showPhone = true }
        }
    }

    /// Device picked in the startup list while .ready: boot iOS and show the phone (boot logo).
    func start() {
        guard phase == .ready || phase == .off else { return }
        phase = .booting
        eraseQueued = false   // a queued erase happens in this boot
        erased = false
        backend.start()
        openPhone()
    }

    /// Restore tapped while .needRootfs.
    func buildRootfs() {
        guard phase == .needRootfs else { return }
        showSettings = false      // the restore plays on the 3D phone
        rootfsProgress = 0
        phase = .installing
        backend.buildRootfs()
    }

    func push(_ r: Route) { withAnimation(.easeInOut(duration: 0.3)) { path.append(r) } }
    func pop() { withAnimation(.easeInOut(duration: 0.3)) { _ = path.popLast() } }

    func openPhone() {
        showSettings = false
        withAnimation(.easeInOut(duration: 0.35)) { showPhone = true }
    }

    // MARK: purplish.env (KEY=VALUE lines; other keys kept as they are)

    static func readEnv(_ url: URL) -> [String: String] {
        guard let s = try? String(contentsOf: url, encoding: .utf8) else { return [:] }
        var d: [String: String] = [:]
        for line in s.split(whereSeparator: \.isNewline) {
            guard !line.hasPrefix("#"), let eq = line.firstIndex(of: "="), eq != line.startIndex else { continue }
            d[String(line[..<eq])] = String(line[line.index(after: eq)...])
        }
        return d
    }

    /// value nil = remove the key (use the app default).
    private func setEnv(_ key: String, _ value: String?) {
        writeEnv(key, value)
        settingsChanged = true
    }

    /// Saves without the "quit and open again" note (the host already uses the value).
    private func writeEnv(_ key: String, _ value: String?) {
        let old = (try? String(contentsOf: envURL, encoding: .utf8)) ?? ""
        var lines = old.split(whereSeparator: \.isNewline).map(String.init).filter { !$0.hasPrefix(key + "=") }
        if let value { lines.append("\(key)=\(value)") }
        try? (lines.joined(separator: "\n") + (lines.isEmpty ? "" : "\n")).write(to: envURL, atomically: true, encoding: .utf8)
    }
}

/// JIT cache sizes for Settings. Automatic matches auto_pool_mb() in apprt/ios/main.mm: tier by RAM
/// (7 GB+ 768 (8 GB phones report ~7.4), 6 GB 512, 3-4 GB 256, less 128; 64-bit guests more). The size is a
/// reservation: unused pages are given back to iOS, and the JIT memory governor keeps what is resident under
/// the memory iOS lets the app use (os_proc_available_memory).
enum JitCache {
    static let choices = [128, 192, 256, 384, 512, 768, 1024]
    static var ramGB: Int { Int((ProcessInfo.processInfo.physicalMemory + (512 << 20)) >> 30) }
    static var availableMB: Int {
        #if os(iOS)
        return Int(os_proc_available_memory() >> 20)
        #else
        return 0
        #endif
    }
    static var auto: Int { ramGB >= 7 ? 768 : ramGB >= 6 ? 512 : ramGB >= 3 ? 256 : 128 }
    /// A fixed size whose reservation may not fit the address space (more than twice Automatic).
    static func risky(_ mb: Int) -> Bool { mb > 2 * auto }
}
