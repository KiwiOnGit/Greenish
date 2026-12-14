import SwiftUI
import UIKit

// Simulator preview of the device UI (ui/build.sh). The device app (apprt/ios) hosts the same
// ui/Sources views from main.mm through apprt/ios/Bridge.swift instead.

@main
struct PurplishSimApp: App {
    @StateObject private var model = EmuModel(backend: MockBackend())
    var body: some Scene {
        WindowGroup {
            RootView()
                .environmentObject(model)
                
        }
    }
}

/// Fake startup: no iOS package until Download is tapped (4 s build; PURPLISH_SIM_HAVE_ROOTFS=1 skips it), then
/// JIT 2 s, memory 1 s, waits for the device to be picked, boot 2 s, then a placeholder screen.
/// PURPLISH_SIM_PHASE=<n> pins the phase (screenshots).
final class MockBackend: EmulatorBackend {
    private var t0: Date? = ProcessInfo.processInfo.environment["PURPLISH_SIM_HAVE_ROOTFS"] == "1" ? Date() : nil
    private var buildT: Date?
    private var tapped: Date?
    private lazy var screen: UIView = {
        let v = TouchLogView(frame: CGRect(x: 0, y: 0, width: 320, height: 480))
        v.isMultipleTouchEnabled = true
        let g = CAGradientLayer()
        g.colors = [UIColor(red: 0.10, green: 0.18, blue: 0.35, alpha: 1).cgColor, UIColor(red: 0.02, green: 0.04, blue: 0.10, alpha: 1).cgColor]
        g.frame = CGRect(x: 0, y: 0, width: 2000, height: 3000)
        v.layer.addSublayer(g)
        let l = UILabel()
        l.text = "iOS 6 screen"
        l.textColor = .white.withAlphaComponent(0.7)
        l.font = UIFont(name: "Helvetica-Bold", size: 22)
        l.translatesAutoresizingMaskIntoConstraints = false
        v.addSubview(l)
        NSLayoutConstraint.activate([l.centerXAnchor.constraint(equalTo: v.centerXAnchor), l.centerYAnchor.constraint(equalTo: v.centerYAnchor)])
        v.clipsToBounds = true
        return v
    }()
    func screenView() -> UIView { screen }
    func button(_ b: HWButton, down: Bool) { NSLog("button %@ %@", "\(b)", down ? "down" : "up") }
    func setUpscale(mode: Int, stops: Float) {}
    func touch(phase: Int, x: Int, y: Int) { NSLog("touch %d %d,%d", phase, x, y) }   // 3D phone screen
    func openJITHelper() { print("open StikDebug") }
    func start() { tapped = Date() }
    func buildRootfs() { buildT = Date() }
    func eraseIOS() -> Bool { print("erase iOS"); return true }
    func shutDown(force: Bool) -> Bool { NSLog("shut down%@", force ? " (force)" : ""); return true }
    func eraseDevice() -> Bool { print("erase device"); return true }
    // Fake installs: each queued IPA takes 6 s once "iOS" runs.
    private var ipaQueue: [String] = []
    private var ipaT: Date?
    private var ipaLast = ""
    func installIPA(path: String) -> Bool {
        ipaQueue.append((path as NSString).lastPathComponent)
        try? FileManager.default.removeItem(atPath: path)
        return true
    }
    func installPoll() -> (waiting: Int, status: String) {
        guard tapped != nil, let first = ipaQueue.first else { return (ipaQueue.count, ipaLast) }
        let t = Date().timeIntervalSince(ipaT ?? { ipaT = Date(); return ipaT! }())
        if t >= 6 {
            ipaQueue.removeFirst(); ipaT = nil
            ipaLast = "done\t100\t\(first)\tInstalled"
            return (ipaQueue.count, ipaLast)
        }
        return (ipaQueue.count - 1, "installing\t\(Int(t / 6 * 100))\t\(first)\t\(t < 2 ? "ExtractingPackage" : "InstallingApplication")")
    }
    // Fake jailbreak: 3 s download, then done.
    private var jbT: Date?
    func jailbreak() { jbT = Date() }
    private var smQueued = false
    func safeMode() { smQueued = true }
    func safeModePending() -> Bool { smQueued }
    func jailbreakPoll() -> (state: Int, progress: Double, message: String) {
        guard let jbT else { return (0, 0, "") }
        let t = Date().timeIntervalSince(jbT)
        return t < 3 ? (1, t / 3, "") : (4, 1, "")
    }
    private var primeP: Double?
    func rootfsProgress() -> Double { primeP ?? buildT.map { min(1, Date().timeIntervalSince($0) / 4) } ?? 0 }
    func poll() -> (phase: Int, status: String, frames: UInt64) {
        if let s = ProcessInfo.processInfo.environment["PURPLISH_SIM_PHASE"], let p = Int(s) {
            return (p, "[app 3.21] waiting for JIT debugger", p == 4 ? 1 : 0)
        }
        if t0 == nil, let b = buildT, Date().timeIntervalSince(b) >= 4 { t0 = Date() }
        guard let t0 else {
            if buildT != nil { return (7, String(format: "Downloading iOS 6.1.3: %.0f of 896 MB", rootfsProgress() * 896), 0) }
            return (6, "iOS 6.1.3 is not on this iPhone yet.", 0)
        }
        let t = Date().timeIntervalSince(t0)
        if t < 2 { return (1, "Waiting for JIT debugger: opening StikDebug", 0) }
        if t < 3 { return (2, "JIT pool late setup: on (384 MB)", 0) }
        if buildT != nil && t < 7 { primeP = (t - 3) / 4; return (8, String(format: "First boot: setting up iOS (%.0f s left)", 7 - t), 1) }
        if buildT != nil && tapped == nil { tapped = Date() }   // a new install boots on after its first boot
        guard let tapped else { return (5, "Ready: pick the device to start iOS", 0) }
        if Date().timeIntervalSince(tapped) < 2 { return (3, "ios_user_main ios-user --root …", 0) }
        return (4, "running", 1)
    }
}

/// Stands in for IUScreenView: logs touches so the sim shows they reach the screen through the SwiftUI layers.
final class TouchLogView: UIView {
    override func touchesBegan(_ t: Set<UITouch>, with e: UIEvent?) { log("began", t) }
    override func touchesEnded(_ t: Set<UITouch>, with e: UIEvent?) { log("ended", t) }
    override func touchesCancelled(_ t: Set<UITouch>, with e: UIEvent?) { log("cancelled", t) }
    private func log(_ ph: String, _ t: Set<UITouch>) {
        for x in t { let p = x.location(in: self); NSLog("screen touch %@ %.0f,%.0f", ph, p.x, p.y) }
    }
}
