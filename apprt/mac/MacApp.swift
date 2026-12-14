import AppKit
import SwiftUI
import Metal
import UniformTypeIdentifiers

// Purplish for Mac: the shared SwiftUI layer (ui/Sources) over the emulator host in host.mm.
// One window: the startup page (Devices / Settings), then the drawn iPhone 4 with the live screen.
// Mouse = finger (Option-drag pinch, Option+Shift-drag two-finger pan); the Device menu has the hardware buttons.

final class MacBackend: EmulatorBackend {
    private lazy var screen: NSView = purplish_make_screen_view()
    func screenView() -> NSView { screen }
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
    func touch(phase: Int, x: Int, y: Int) { purplish_touch(Int32(phase), Int32(x), Int32(y)) }
    func touches(_ t: [ScreenTouch]) {
        let c = t.map { PurplishTouch(id: $0.id, phase: Int32($0.phase), x: Int32($0.x), y: Int32($0.y)) }
        c.withUnsafeBufferPointer { purplish_touches($0.baseAddress, Int32($0.count)) }
    }
    func setUpscale(mode: Int, stops: Float) { purplish_set_upscale(Int32(mode), stops) }
    func openJITHelper() { purplish_open_jit_helper() }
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
    func jailbreak() { purplish_jailbreak() }
    func safeMode() { purplish_safe_mode() }
    func safeModePending() -> Bool { purplish_safe_mode_pending() }
    var hasPrecompile: Bool { true }
    func setPrecompile(_ on: Bool) { purplish_pcache_set_enabled(on) }
    func precompileInfo() -> (bytes: Int64, state: Int) {
        var st: Int32 = 0
        let b = purplish_pcache_info(&st)
        return (b, Int(st))
    }
    func resetPrecompile() { purplish_pcache_reset() }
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
        return (Int(ph), String(cString: buf), purplish_frame_lit() ? purplish_frames_presented() : 0)
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    static var model: EmuModel?
    private var pendingIPAs: [URL] = []

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    // .ipa opened from Finder (Info.plist CFBundleDocumentTypes) or dropped on the Dock icon.
    func application(_ application: NSApplication, open urls: [URL]) {
        let ipas = urls.filter { $0.pathExtension.lowercased() == "ipa" }
        // One at a time: the first one; installIPA explains a refusal (iOS not running, another app installing).
        guard let first = ipas.first else { return }
        if let m = AppDelegate.model { m.installIPA(from: first) } else { pendingIPAs = [first] }
    }

    func flushPending() {
        guard let m = AppDelegate.model else { return }
        if let u = pendingIPAs.first { m.installIPA(from: u) }
        pendingIPAs = []
    }
}

@main
struct PurplishMacApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var delegate
    @StateObject private var model: EmuModel

    init() {
        purplish_host_launch()
        let m = EmuModel(backend: MacBackend())
        AppDelegate.model = m
        _model = StateObject(wrappedValue: m)
    }

    var body: some Scene {
        Window("Purplish", id: "main") {
            RootView()
                .environmentObject(model)
                .frame(minWidth: 360, idealWidth: 440, minHeight: 640, idealHeight: 880)
                .background(Color.black)
                .onAppear { delegate.flushPending() }
        }
        .windowStyle(.hiddenTitleBar)
        .defaultSize(width: 440, height: 880)
        .commands { DeviceCommands(m: model) }
    }
}

struct DeviceCommands: Commands {
    @ObservedObject var m: EmuModel

    private var up: Bool { m.phase == .running || m.phase == .booting || m.phase == .priming }

    var body: some Commands {
        CommandGroup(replacing: .appSettings) {
            Button("Settings…") { m.tab = .settings; m.path = []; m.showSettings = true }
                .keyboardShortcut(",", modifiers: .command)
        }
        CommandGroup(replacing: .newItem) {
            Button("Install App…") { pickIPA() }.keyboardShortcut("o", modifiers: .command)
                .disabled(!m.canInstall)
        }
        CommandGroup(after: .saveItem) {
            Button("Save Screenshot") { screenshot() }.keyboardShortcut("s", modifiers: .command).disabled(!up)
            Divider()
            Button("Show Purplish Folder in Finder") {
                NSWorkspace.shared.open(URL(fileURLWithPath: String(cString: purplish_state_dir())))
            }
        }
        CommandGroup(before: .toolbar) {
            Picker("Display", selection: Binding(get: { m.displayMode },
                                                 set: { v in withAnimation(.easeInOut(duration: 0.25)) { m.displayMode = v } })) {
                ForEach(DisplayMode.allCases.filter { $0 == .adaptive || Phone3DController.available }, id: \.self) { d in
                    Text(d.title).tag(d)
                }
            }
            .pickerStyle(.inline)
            Divider()
        }
        CommandMenu("Device") {
            Button("Home") { tap(.home) }.keyboardShortcut("h", modifiers: [.command, .shift]).disabled(!up)
            Button("Sleep/Wake") { tap(.power) }.keyboardShortcut("l", modifiers: .command).disabled(!up)
            Divider()
            Button("Volume Up") { tap(.volUp) }.keyboardShortcut(.upArrow, modifiers: .command).disabled(!up)
            Button("Volume Down") { tap(.volDown) }.keyboardShortcut(.downArrow, modifiers: .command).disabled(!up)
            Button(m.silent ? "Ring" : "Silent") { m.toggleRinger() }.keyboardShortcut("m", modifiers: [.command, .shift]).disabled(!up)
            Divider()
            Button("Power On \(m.deviceName)") { m.start() }
                .keyboardShortcut("r", modifiers: .command)
                .disabled(!(m.phase == .ready || m.phase == .off))
        }
    }

    private func tap(_ b: HWButton) {
        m.backend.button(b, down: true)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) { m.backend.button(b, down: false) }
    }

    private func pickIPA() {
        let p = NSOpenPanel()
        p.allowsMultipleSelection = false
        p.canChooseDirectories = false
        p.allowedContentTypes = ipaTypes
        p.message = "Choose an iOS app (.ipa) to install"
        if p.runModal() == .OK, let u = p.urls.first { m.installIPA(from: u) }
    }

    private func screenshot() {
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd 'at' HH.mm.ss"
        let desk = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask)[0]
        let url = desk.appendingPathComponent("Purplish \(f.string(from: Date())).png")
        _ = purplish_save_png(url.path)
    }
}
