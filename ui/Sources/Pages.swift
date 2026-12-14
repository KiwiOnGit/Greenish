import SwiftUI
import UniformTypeIdentifiers

/// Greenish's settings: one navigation stack (Settings > Graphics, Settings > JIT). A sheet over the 3D stage or
/// the phone; full screen at launch only when the app has no 3D model.
struct StartNav: View {
    @EnvironmentObject var m: EmuModel
    var inSheet = false

    var body: some View {
        NavigationStack(path: $m.path) {
            SettingsPage()
                .navigationDestination(for: Route.self) { r in
                    switch r {
                    case .interface: InterfacePage()
                    case .graphics: GraphicsPage()
                    case .jit: JITPage()
                    case .storage: StoragePage()
                    }
                }
                .toolbar {
                    if inSheet {
                        ToolbarItem(placement: .confirmationAction) { Button("Done") { m.showSettings = false } }
                    }
                }
        }
    }
}

// MARK: Settings

struct SettingsPage: View {
    @EnvironmentObject var m: EmuModel

    static var versionText: String {
        let info = Bundle.main.infoDictionary
        return "Greenish \(info?["CFBundleShortVersionString"] as? String ?? "?")"
    }

    var body: some View {
        Form {
            DeviceStatusSection()

            DeviceOptionsSection()

            Section {
                if InterfacePage.shown {
                    NavigationLink(value: Route.interface) { Label("Interface", systemImage: "rectangle.3.group") }
                }
                NavigationLink(value: Route.graphics) { Label("Graphics", systemImage: "cube") }
                #if os(iOS)
                NavigationLink(value: Route.jit) { Label("JIT", systemImage: "bolt") }
                #endif
                NavigationLink(value: Route.storage) { Label("Storage", systemImage: "internaldrive") }
                ShareLink(item: RunLog(), preview: SharePreview("Greenish log", image: Image(systemName: "doc.text"))) {
                    Label("Share Log", systemImage: "doc.text")
                }
            }

            if m.perfLog && !m.status.isEmpty && m.phase != .failed {
                Section("Status") {
                    Text(m.status).font(.system(.caption, design: .monospaced)).foregroundStyle(.secondary).lineLimit(2)
                }
            }

            Section {
            } footer: {
                Text(Self.versionText)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .frame(maxWidth: .infinity, alignment: .center)
            }
        }
        .formStyle(.grouped)
        .navigationTitle("Settings")
    }
}

// MARK: Log

/// Device state and restore, for the full-screen Settings when the app has no 3D model (no picker panel).
struct DeviceStatusSection: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Section {
            LabeledContent {
                Text("iOS \(m.osVersion) · Full Screen")
            } label: {
                Label(m.deviceName, systemImage: "iphone")
            }
            if m.phase == .ready || m.phase == .off {
                Button { m.start(); m.showPhone = true; m.showSettings = false } label: { Label("Power On iOS \(m.osVersion)", systemImage: "power") }
            } else if m.phase == .running || m.phase == .booting {
                Button { m.showPhone = true; m.showSettings = false } label: { Label("Show iOS \(m.osVersion)", systemImage: "iphone") }
            }
            if m.phase == .needRootfs {
                Button { m.buildRootfs() } label: { Label("Download & Restore iOS \(m.osVersion)", systemImage: "arrow.down.circle") }
            }
            if m.phase == .installing || m.phase == .priming {
                ProgressView(value: m.rootfsProgress)
            }
            if let e = m.startupError {
                Label {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(e.title).fontWeight(.semibold)
                        Text(e.text).font(.footnote).foregroundStyle(.secondary)
                    }
                } icon: {
                    Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(.red)
                }
                if m.phase == .jit {
                    Button("Use StikDebug") { m.useStikDebug() }
                }
            }
        } header: {
            HStack(spacing: 6) {
                Text("Device")
                if m.startupBusy { ProgressView().controlSize(.small) }
            }
        } footer: {
            if let f = m.startupFooter { Text(f) }
        }
    }
}

/// run.log as a file to share. The copy is made when the share happens, so it holds everything up to then, with a
/// short header (app version, host model and OS) on top.
struct RunLog: Transferable {
    static let url = PlatformInfo.documentsURL.appendingPathComponent("run.log")

    static var transferRepresentation: some TransferRepresentation {
        FileRepresentation(exportedContentType: .plainText) { _ in SentTransferredFile(try snapshot()) }
    }

    static func snapshot() throws -> URL {
        let f = DateFormatter()
        f.dateFormat = "yyyyMMdd-HHmmss"
        f.locale = Locale(identifier: "en_US_POSIX")
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("logs", isDirectory: true)
        try? FileManager.default.removeItem(at: dir)   // only the newest copy is kept
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let out = dir.appendingPathComponent("Greenish-log-\(f.string(from: Date())).txt")
        let info = Bundle.main.infoDictionary
        let version = "\(info?["CFBundleShortVersionString"] as? String ?? "?") (\(info?["CFBundleVersion"] as? String ?? "?"))"
        var header = "Greenish \(version)\n"
        header += "Host: \(hostModel()), \(ProcessInfo.processInfo.operatingSystemVersionString)\n"
        header += "Saved: \(Date())\n\n"
        var data = Data(header.utf8)
        if let log = try? Data(contentsOf: url) { data.append(log) } else { data.append(Data("(no run.log yet)\n".utf8)) }
        // The run before this one (main.mm keeps it): the one that matters when iOS closed the app.
        if let prev = try? Data(contentsOf: url.deletingLastPathComponent().appendingPathComponent("run.prev.log")) {
            data.append(Data("\n\n===== previous run =====\n".utf8))
            data.append(prev)
        }
        try data.write(to: out)
        return out
    }

    /// hw.machine (iPhone12,5) on the iPhone, hw.model (Mac16,7) on the Mac.
    static func hostModel() -> String {
        let key = PlatformInfo.isMac ? "hw.model" : "hw.machine"
        var n = 0
        guard sysctlbyname(key, nil, &n, nil, 0) == 0, n > 0 else { return "?" }
        var b = [CChar](repeating: 0, count: n)
        guard sysctlbyname(key, &b, &n, nil, 0) == 0 else { return "?" }
        return String(cString: b)
    }
}

/// Startup state in words, for the device picker (Phone3D.swift) and the Devices list.
extension EmuModel {
    /// Startup still going on its own: the header spinner is all that shows.
    var startupBusy: Bool {
        switch phase {
        case .starting, .preparing, .booting, .priming, .installing: return true
        case .jit: return !jitNeedsChoice
        default: return false
        }
    }

    var startupFooter: String? {
        switch phase {
        case .needRootfs:
            return "Greenish builds iOS \(osVersion) from Apple's restore file. It downloads about \(osVersion.hasPrefix("7") ? "1.2 GB" : "940 MB") and needs 3 GB free. " + PlatformInfo.ipswHint
        case .installing: return "Getting iOS \(osVersion). Keep Greenish open."
        case .priming: return "iOS is setting itself up, like a new \(device.kind). This takes about two minutes, once."
        case .ready: return "Tap \(deviceName) to turn it on or change its options."
        case .off: return "\(deviceName) is turned off. Tap it to turn it on again."
        default: return nil
        }
    }

    /// Startup errors: the host failed (memory, package, boot), or JIT never came on.
    var startupError: (title: String, text: String)? {
        if phase == .failed {
            let s = status
            let title = s.hasPrefix("iOS stopped") ? "iOS Stopped"
                : s.localizedCaseInsensitiveContains("memory") ? "Could Not Prepare Memory" : "Could Not Start iOS"
            return (title, s.isEmpty ? "Quit Greenish and open it again." : s)
        }
        if jitNeedsChoice {
            return ("JIT Not Enabled", "Use StikDebug, or a pairing file in Settings > JIT.")
        }
        return nil
    }

}

// MARK: Device

/// Erase and Jailbreak, one section. Jailbreak: Cydia (iOS 6 bootstrap) unpacked into iOS's data; no kernel to patch.
struct DeviceOptionsSection: View {
    @EnvironmentObject var m: EmuModel
    @State private var confirmErase = false
    @State private var confirmWipe = false
    @State private var infoReset = false
    @State private var infoErase = false
    @State private var confirmJB = false
    @State private var confirmSafe = false
    @State private var infoSafe = false
    @State private var infoPrecompile = false
    @State private var infoFinger = false

    private var up: Bool { m.phase == .booting || m.phase == .running }
    private var wipeBusy: Bool { m.phase == .installing || m.phase == .priming || m.phase == .needRootfs }
    private var erased: Bool { m.eraseQueued || m.erased }
    private var jbBusy: Bool { m.jailbreak == .downloading || m.jailbreak == .installing }

    /// Jailbreak progress or failure only; nothing when idle.
    private var footer: String? {
        switch m.jailbreak {
        case .downloading: return String(format: "Downloading Cydia: %.0f%%", m.jailbreakProgress * 100)
        case .pending: return up ? "Restarting iOS to install Cydia…" : "Cydia is installed when iOS \(m.osVersion) starts."
        case .installing: return String(format: "Installing Cydia: %.0f%%", m.jailbreakProgress * 100)
        case .failed: return "Jailbreak failed: \(m.jailbreakError)"
        case .done where m.safeModeQueued:
            return up ? "Restarting iOS in Safe Mode…" : "SpringBoard starts without tweaks the next time iOS \(m.osVersion) starts."
        default: return nil
        }
    }

    var body: some View {
        Section {
#if os(macOS)
            macRows
#else
            Button(role: .destructive) { if !erased { confirmErase = true } } label: {
                HStack {
                    Label("Reset Device", systemImage: "arrow.counterclockwise").opacity(erased ? 0.4 : 1)
                    Spacer()
                    if erased { Image(systemName: "checkmark").foregroundStyle(.tint) }
                    Button { infoReset = true } label: { Image(systemName: "info.circle") }
                        .buttonStyle(.borderless)
                }
            }
            Button(role: .destructive) { if !wipeBusy { confirmWipe = true } } label: {
                HStack {
                    Label("Erase Device", systemImage: "trash").opacity(wipeBusy ? 0.4 : 1)
                    Spacer()
                    Button { infoErase = true } label: { Image(systemName: "info.circle") }
                        .buttonStyle(.borderless)
                }
            }
            Button { confirmJB = true } label: {
                HStack {
                    Label(m.jailbreak == .failed ? "Try Jailbreak Again" : "Jailbreak \(m.device.kind)", systemImage: "lock.open")
                    Spacer()
                    if jbBusy { ProgressView().controlSize(.small) }
                    if m.jailbreak == .done { Image(systemName: "checkmark").foregroundStyle(.tint) }
                }
            }
            .disabled(!(m.jailbreak == .none || m.jailbreak == .failed))
            if m.jailbreak == .done {
                Button { if !m.safeModeQueued { confirmSafe = true } } label: {
                    HStack {
                        Label("Restart in Safe Mode", systemImage: "shield.lefthalf.filled").opacity(m.safeModeQueued ? 0.4 : 1)
                        Spacer()
                        if m.safeModeQueued { Image(systemName: "checkmark").foregroundStyle(.tint) }
                        Button { infoSafe = true } label: { Image(systemName: "info.circle") }
                            .buttonStyle(.borderless)
                    }
                }
            }
            if m.touchID {
                Toggle(isOn: $m.fingerKnown) {
                    HStack {
                        Label("Enrolled Finger", systemImage: "touchid")
                        Spacer()
                        Button { infoFinger = true } label: { Image(systemName: "info.circle") }
                            .buttonStyle(.borderless)
                    }
                }
            }
            if m.precompileAvailable {
                Toggle(isOn: $m.precompile) {
                    HStack {
                        Label("Precompiled System Code", systemImage: "bolt")
                        Spacer()
                        Button { infoPrecompile = true } label: { Image(systemName: "info.circle") }
                            .buttonStyle(.borderless)
                    }
                }
            }
#endif
        } header: {
            Text(m.deviceName)
        } footer: {
            if let footer { Text(footer) }
        }
        .alert("Touch ID", isPresented: $infoFinger) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("Touching the Home button is a finger on the Touch ID sensor. While iOS learns a fingerprint each touch adds to it, and while it waits for one a touch matches; otherwise a touch presses Home. Turn this off to touch with a finger iOS does not know, so matches fail. To press Home without a finger, Option-click it on the Mac.")
        }
        .alert("Precompiled System Code", isPresented: $infoPrecompile) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("Keeps iOS \(m.osVersion)'s translated system code after the first start, so later starts use less CPU. It is made again after each Greenish update. This switch is for this device only; the default for all devices is in Settings > JIT. Applies the next time iOS starts. Its size is under Storage.")
        }
        .alert("Reset Device", isPresented: $infoReset) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("Deletes your settings, apps and data and starts iOS \(m.osVersion) fresh, like a new \(m.device.kind). iOS stays on this device.")
        }
        .alert("Erase Device", isPresented: $infoErase) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("Deletes the downloaded iOS itself, so it can be downloaded again. Frees space or fixes a broken download.")
        }
        .alert("Erase Device?", isPresented: $confirmWipe) {
            Button("Erase", role: .destructive) { m.eraseDevice() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(up ? "iOS \(m.osVersion) turns off, and it and all its settings and data are deleted. You can download iOS again afterwards."
                    : "iOS \(m.osVersion) and all its settings and data are deleted. You can download iOS again afterwards.")
        }
        .alert("Reset Device?", isPresented: $confirmErase) {
            Button("Reset", role: .destructive) { m.eraseIOS() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(up ? "iOS \(m.osVersion) turns off and all its settings and data are deleted."
                    : "All settings and data in iOS \(m.osVersion) are deleted.")
        }
        .alert("Safe Mode", isPresented: $infoSafe) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("Starts SpringBoard once with no tweaks (Substrate safe mode), like after a tweak crashes it. Open Cydia and remove the tweak that broke things, then tap Exit Safe Mode in the status bar, or restart iOS.")
        }
        .alert("Restart in Safe Mode?", isPresented: $confirmSafe) {
            Button("Restart") { m.restartInSafeMode() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(up ? "iOS \(m.osVersion) restarts with no tweaks loaded in SpringBoard." : "iOS \(m.osVersion) starts with no tweaks loaded in SpringBoard.")
        }
        .alert("Jailbreak \(m.device.kind)?", isPresented: $confirmJB) {
            Button("Jailbreak") { m.startJailbreak() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Greenish downloads Cydia (8 MB) and installs it in iOS \(m.osVersion)." + (up ? " iOS restarts to finish." : ""))
        }
    }
}

#if os(macOS)
extension DeviceOptionsSection {
    /// Mac: a title and a line of explanation on the left, the action on the right (no info buttons).
    @ViewBuilder var macRows: some View {
        LabeledContent {
            Button(erased ? "Resets at Next Start" : "Reset…", role: .destructive) { confirmErase = true }.disabled(erased)
        } label: {
            Text("Reset Device")
            Text("Deletes your settings, apps and data and starts iOS \(m.osVersion) fresh, like a new \(m.device.kind).")
        }
        LabeledContent {
            Button("Erase…", role: .destructive) { confirmWipe = true }.disabled(wipeBusy)
        } label: {
            Text("Erase Device")
            Text("Deletes the downloaded iOS itself, to free space or fix a broken download. It can be restored again.")
        }
        LabeledContent {
            if jbBusy { ProgressView().controlSize(.small) }
            else if m.jailbreak == .done { Text("Jailbroken").foregroundStyle(.secondary) }
            else { Button(m.jailbreak == .failed ? "Try Again…" : "Jailbreak…") { confirmJB = true }.disabled(m.jailbreak == .pending) }
        } label: {
            Text("Jailbreak")
            Text("Installs Cydia (8 MB download) in iOS \(m.osVersion).")
        }
        if m.jailbreak == .done {
            LabeledContent {
                Button(m.safeModeQueued ? "Queued" : "Restart…") { confirmSafe = true }.disabled(m.safeModeQueued)
            } label: {
                Text("Restart in Safe Mode")
                Text("SpringBoard starts once without tweaks, so a bad one can be removed in Cydia.")
            }
        }
        if m.touchID {
            Toggle(isOn: $m.fingerKnown) {
                Text("Enrolled Finger")
                Text("Clicking Home is a known finger on Touch ID. Off: an unknown finger. Option-click presses Home with no finger.")
            }
        }
        if m.precompileAvailable {
            Toggle(isOn: $m.precompile) {
                Text("Precompiled System Code")
                Text("Keeps translated system code after the first start, so later starts use less CPU. Applies at the next start.")
            }
        }
    }
}
#endif

/// IPA file types for the picker: the system's .ipa type when it has one, else any file named *.ipa.
let ipaTypes: [UTType] = [UTType("com.apple.itunes.ipa"), UTType(filenameExtension: "ipa")].compactMap { $0 }

// MARK: Storage

/// Settings > Storage: devices (with what their iOS versions take) > a device's iOS versions > one version: System (iOS
/// itself: rootfs and base files) and User (the overlay: settings, apps, data), then Reset User Data / Delete iOS.
/// The picked version goes through Reset Device / Erase Device (they power it off first); the others are not running.
@MainActor final class StorageModel: ObservableObject {
    struct Item: Identifiable, Hashable {
        let device: DeviceDef, firmware: FirmwareDef, dir: URL
        var id: String { firmware.profile }
    }
    struct Sizes { var system: Int64, user: Int64, precompiled: Int64; var total: Int64 { system + user + precompiled } }
    @Published var items: [Item] = []
    @Published var sizes: [String: Sizes] = [:]
    @Published var scanning = false
    private var scanned = false

    /// First visit only: coming back from a device page keeps the figures (pull to refresh measures again).
    func scanOnce(_ m: EmuModel) async { if !scanned { scanned = true; await scan(m) } }

    func items(of d: DeviceDef) -> [Item] { items.filter { $0.device.id == d.id } }
    var devices: [DeviceDef] {
        var seen = Set<String>()
        return items.compactMap { seen.insert($0.device.id).inserted ? $0.device : nil }
    }
    /// nil while any of them is still being measured.
    func total(_ list: [Item]) -> Int64? {
        var n: Int64 = 0
        for i in list { guard let v = sizes[i.id] else { return nil }; n += v.total }
        return n
    }

    /// Finds the installed packages, then sizes them one by one off the main thread (a rootfs is tens of thousands of files).
    func scan(_ m: EmuModel) async {
        guard !scanning else { return }
        scanning = true
        var list: [Item] = []
        var seen = Set<String>()
        let fm = FileManager.default
        for d in m.devices {
            for f in d.firmwares.sorted(by: { $0.os.compare($1.os, options: .numeric) == .orderedAscending }) {
                guard let u = m.backend.packageDir(f.profile), !seen.contains(u.path),
                      fm.fileExists(atPath: u.appendingPathComponent(".purplish-package").path)
                        || fm.fileExists(atPath: u.appendingPathComponent("rootfs").path) else { continue }
                seen.insert(u.path)
                list.append(Item(device: d, firmware: f, dir: u))
            }
        }
        items = list
        sizes = sizes.filter { k, _ in list.contains { $0.id == k } }   // keep old figures while measuring again
        for i in list { sizes[i.id] = await StorageModel.measure(i.dir) }
        scanning = false
    }

    /// One package again after an action: gone (Delete) or new sizes.
    func rescan(_ i: Item) async {
        if !FileManager.default.fileExists(atPath: i.dir.path) {
            items.removeAll { $0.id == i.id }
            sizes[i.id] = nil
            return
        }
        sizes[i.id] = nil
        sizes[i.id] = await StorageModel.measure(i.dir)
    }

    nonisolated static func measure(_ u: URL) async -> Sizes {
        await Task.detached(priority: .utility) {
            let total = bytes(u), user = bytes(u.appendingPathComponent("overlay"))
            let pc = precompiledFiles(u).reduce(Int64(0)) { $0 + bytes(file: $1) }
            return Sizes(system: max(0, total - user - pc), user: user, precompiled: pc)
        }.value
    }

    /// Precompiled system code (native/cpu/jit_pcache.cpp) in a package: the file and a recording in progress.
    nonisolated static func precompiledFiles(_ u: URL) -> [URL] {
        ["jit.pcache", "jit.pcache.tmp"].map { u.appendingPathComponent($0) }
    }
    nonisolated static func bytes(file f: URL) -> Int64 {
        let keys: Set<URLResourceKey> = [.totalFileAllocatedSizeKey, .fileAllocatedSizeKey]
        guard let v = try? f.resourceValues(forKeys: keys) else { return 0 }
        return Int64(v.totalFileAllocatedSize ?? v.fileAllocatedSize ?? 0)
    }

    /// Space a folder takes on disk (allocated, as iPhone Storage counts it). Symlinks are not followed.
    nonisolated static func bytes(_ u: URL) -> Int64 {
        let keys: [URLResourceKey] = [.totalFileAllocatedSizeKey, .fileAllocatedSizeKey, .isRegularFileKey]
        guard let e = FileManager.default.enumerator(at: u, includingPropertiesForKeys: keys, options: [], errorHandler: { _, _ in true })
        else { return 0 }
        var n: Int64 = 0
        for case let f as URL in e {
            guard let v = try? f.resourceValues(forKeys: Set(keys)), v.isRegularFile == true else { continue }
            n += Int64(v.totalFileAllocatedSize ?? v.fileAllocatedSize ?? 0)
        }
        return n
    }
}

/// A size, or a spinner while it is measured.
private struct SizeText: View {
    let bytes: Int64?
    var body: some View {
        if let bytes { Text(ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file)).monospacedDigit() }
        else { ProgressView().controlSize(.small) }
    }
}

struct StoragePage: View {
    @EnvironmentObject var m: EmuModel
    @StateObject private var st = StorageModel()

    var body: some View {
        Form {
            if st.items.isEmpty {
                Section {
                    if st.scanning { ProgressView() } else { Text("No iOS is installed.").foregroundStyle(.secondary) }
                }
            } else {
                Section {
                    ForEach(st.devices, id: \.id) { d in
                        NavigationLink {
                            StorageDevicePage(device: d).environmentObject(st)
                        } label: {
                            LabeledContent {
                                SizeText(bytes: st.total(st.items(of: d)))
                            } label: {
                                Label(d.name, systemImage: d.id == "p105ap" ? "ipad" : "iphone")
                            }
                        }
                    }
                } footer: {
                    HStack(spacing: 4) {
                        Text("Total")
                        if let t = st.total(st.items) { Text(ByteCountFormatter.string(fromByteCount: t, countStyle: .file)) }
                    }
                }
            }
        }
        .formStyle(.grouped)
        .navigationTitle("Storage")
        .task { await st.scanOnce(m) }
        .refreshable { await st.scan(m) }
    }
}

/// One device's installed iOS versions.
struct StorageDevicePage: View {
    @EnvironmentObject var m: EmuModel
    @EnvironmentObject var st: StorageModel
    let device: DeviceDef

    var body: some View {
        let list = st.items(of: device)
        Form {
            Section {
                ForEach(list) { i in
                    NavigationLink {
                        StorageVersionPage(item: i).environmentObject(st)
                    } label: {
                        LabeledContent {
                            SizeText(bytes: st.sizes[i.id]?.total)
                        } label: {
                            Text(i.firmware.title)
                        }
                    }
                }
            }
            if list.isEmpty { Section { Text("No iOS is installed.").foregroundStyle(.secondary) } }
        }
        .formStyle(.grouped)
        .navigationTitle(device.name)
    }
}

/// One iOS version: its System / User split, then Reset User Data and Delete iOS.
struct StorageVersionPage: View {
    @EnvironmentObject var m: EmuModel
    @EnvironmentObject var st: StorageModel
    @Environment(\.dismiss) private var dismiss
    let item: StorageModel.Item
    @State private var confirmReset = false
    @State private var confirmDelete = false
    @State private var confirmPrecompile = false
    @State private var refused = false

    private var picked: Bool { item.device.id == m.device.id && item.firmware.profile == m.profile }
    private var busy: Bool { picked && (m.phase == .installing || m.phase == .priming) }
    private var up: Bool { picked && (m.phase == .running || m.phase == .booting) }
    private var name: String { "\(item.device.name) \(item.firmware.title)" }

    var body: some View {
        Form {
            Section {
                LabeledContent("System") { SizeText(bytes: st.sizes[item.id]?.system) }
                LabeledContent("User") {
                    if picked && m.eraseQueued { Text("Resets at next start").foregroundStyle(.secondary) }
                    else { SizeText(bytes: st.sizes[item.id]?.user) }
                }
                if (st.sizes[item.id]?.precompiled ?? 0) > 0 {
                    LabeledContent("Precompiled Code") { SizeText(bytes: st.sizes[item.id]?.precompiled) }
                }
            } footer: {
                Text("System is iOS itself. User is your settings, apps and data in it."
                     + ((st.sizes[item.id]?.precompiled ?? 0) > 0 ? " Precompiled Code is translated system code kept so iOS starts faster." : ""))
            }
            Section {
                Button(role: .destructive) { confirmReset = true } label: { Label("Reset User Data", systemImage: "arrow.counterclockwise") }
                Button(role: .destructive) { confirmDelete = true } label: { Label("Delete iOS", systemImage: "trash") }
                if (st.sizes[item.id]?.precompiled ?? 0) > 0 {
                    Button(role: .destructive) { confirmPrecompile = true } label: {
                        Label("Delete Precompiled Code", systemImage: "bolt.slash")
                    }
                }
            } footer: {
                Text("Reset starts this iOS fresh, like new. Delete removes it; you can restore it again.")
            }
            .disabled(busy)
        }
        .formStyle(.grouped)
        .navigationTitle(item.firmware.title)
        .alert("Reset User Data?", isPresented: $confirmReset) {
            Button("Reset", role: .destructive) { act(userOnly: true) }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text((up ? "iOS turns off. " : "") + "All settings, apps and data in \(name) are deleted.")
        }
        .alert("Delete iOS?", isPresented: $confirmDelete) {
            Button("Delete", role: .destructive) { act(userOnly: false) }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text((up ? "iOS turns off. " : "") + "\(name) and all its settings, apps and data are deleted.")
        }
        .alert("Delete Precompiled Code?", isPresented: $confirmPrecompile) {
            Button("Delete", role: .destructive) { deletePrecompiled() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Deletes the precompiled system code for \(name). It is made again the next time this iOS starts\(m.precompile ? "" : " with it on").")
        }
        .alert("Not Deleted", isPresented: $refused) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("\(name) is in use, so Greenish did not delete it.")
        }
    }

    private func deletePrecompiled() {
        if picked { m.resetPrecompile() }   // stops a recording in progress too
        else { for f in StorageModel.precompiledFiles(item.dir) { try? FileManager.default.removeItem(at: f) } }
        let i = item
        Task { await st.rescan(i) }
    }

    private func act(userOnly: Bool) {
        if picked {
            if userOnly { m.eraseIOS() } else { m.eraseDevice() }
        } else if !m.backend.deletePackage(item.firmware.profile, userOnly: userOnly) {
            refused = true
            return
        }
        if !userOnly { dismiss() }
        // The picked one may wipe once iOS is off: look again now and a moment later.
        let i = item
        Task {
            await st.rescan(i)
            try? await Task.sleep(for: .seconds(2))
            await st.rescan(i)
        }
    }
}

// MARK: Graphics

struct InterfacePage: View {
    @EnvironmentObject var m: EmuModel
    /// Start In needs the 3D model; Hide Buttons is iPhone/iPad only. Mac without the model: nothing to show.
    static var shown: Bool { Phone3DController.available || !PlatformInfo.isMac }
    var body: some View {
        Form {
            if Phone3DController.available {
                Section {
                    Picker("Start In", selection: $m.startView) {
                        ForEach([DisplayMode.fit, .real, .adaptive], id: \.self) { Label($0.title, systemImage: $0.symbol).tag($0) }
                    }
                    .pickerStyle(.inline)
                    .labelsHidden()
                } header: {
                    Text("Start In")
                }
            }

            if !PlatformInfo.isMac {
                Section("Adaptive") {
                    Toggle("Hide Buttons", isOn: Binding(get: { m.hideButtons },
                                                         set: { v in withAnimation(.easeInOut(duration: 0.3)) { m.hideButtons = v } }))
                }
            }
        }
        .formStyle(.grouped)
        .navigationTitle("Interface")
    }
}

struct GraphicsPage: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Form {
            Section {
                Picker("Upscaling", selection: $m.upscaler) {
                    Text("Sharp (FSR)").tag(Upscaler.sharp)
                    Text("Smooth").tag(Upscaler.smooth)
                }
                .pickerStyle(.inline)
                .labelsHidden()
            } header: {
                Text("Upscaling")
            } footer: {
                Text(m.upscaler == .sharp
                     ? "Sharp uses AMD FSR to keep edges and text crisp when the screen is shown bigger than 640 x 960."
                     : "Smooth scales with simple filtering. Softer, but never adds sharpening.")
            }
            if m.upscaler == .sharp {
                Section("Sharpness") {
                    Picker("Sharpness", selection: $m.sharpness) {
                        ForEach(Sharpness.allCases, id: \.self) { Text($0.title).tag($0) }
                    }
                    .pickerStyle(.inline)
                    .labelsHidden()
                }
            }
            Section("Debug") {
                Toggle("Show FPS", isOn: $m.showFPS)
            }
            Section {
                Toggle("120Hz Refresh", isOn: $m.hz120)
                if m.hz120 {
                    Toggle(isOn: $m.hz120FrameGen) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Frame Generation")
                            Text("Games held to 60 Hz shown at 120 Hz").font(.caption).foregroundStyle(.secondary)
                        }
                    }
                }
            } header: {
                Text("Experimental")
            } footer: {
                Text("iOS 6 only")
            }
        }
        .formStyle(.grouped)
        .navigationTitle("Graphics")
    }
}

// MARK: JIT

/// JIT is not on by itself (no jailbreak, TrollStore or LiveContainer JIT): StikDebug, or a pairing file for the
/// built-in StikJIT (apprt/ios/BuiltInJIT.swift), and "always StikDebug".
struct JITChoiceView: View {
    @EnvironmentObject var m: EmuModel
    @State private var picking = false
    @State private var error: String?
    var body: some View {
        VStack(spacing: 14) {
            Image(systemName: "bolt.fill").font(.system(size: 40)).foregroundStyle(.secondary)
            Text("Enable JIT").font(.title2.bold())
            Text(error ?? (m.builtIn.failed ? "That didn't work. Check LocalDevVPN is on, then try again." : "Greenish needs JIT to run iOS."))
                .font(.callout).foregroundStyle(.secondary).multilineTextAlignment(.center).frame(maxWidth: 300)
            if m.builtIn.supported {
                VStack(spacing: 10) {
                    if m.builtIn.hasPairing {
                        Button { m.connectVPN() } label: { Text("Connect LocalDevVPN").fontWeight(.semibold).frame(maxWidth: 260) }
                            .primaryAction()
                        Button { error = nil; _ = m.usePairing() } label: { Text("Try Again").frame(maxWidth: 260) }
                            .secondaryAction()
                    } else {
                        Button { error = nil; picking = true } label: { Text("Choose Pairing File").fontWeight(.semibold).frame(maxWidth: 260) }
                            .primaryAction()
                    }
                }
            }
            group("StikDebug") {
                Button { m.useStikDebug() } label: { Text("Open StikDebug").frame(maxWidth: 260) }
                    .modifier(StikDebugButtonStyle(primary: !m.builtIn.supported))
                Toggle("Always use StikDebug", isOn: $m.jitUseStikDebug).frame(maxWidth: 260)
            }
        }
        .fileImporter(isPresented: $picking, allowedContentTypes: [.propertyList, .data], allowsMultipleSelection: false) { r in
            guard case .success(let urls) = r, let u = urls.first else { return }
            error = m.importPairing(u)
            if error == nil { _ = m.usePairing() }
        }
    }

    private func group<C: View>(_ title: String, @ViewBuilder _ content: () -> C) -> some View {
        VStack(spacing: 10) {
            Text(title).font(.footnote.weight(.semibold)).foregroundStyle(.secondary).padding(.top, 10)
            content()
        }
    }
}

/// StikDebug is the main action only where built-in StikJIT cannot run.
private struct StikDebugButtonStyle: ViewModifier {
    let primary: Bool
    func body(content: Content) -> some View {
        if primary { content.primaryAction() } else { content.secondaryAction() }
    }
}

/// Settings > JIT (iPhone): how JIT is enabled (StikDebug or the pairing file for built-in StikJIT) and the JIT cache.
struct JITPage: View {
    @EnvironmentObject var m: EmuModel
    @State private var picking = false
    @State private var result: String?
    @State private var restartNote = false
    var body: some View {
        Form {
        Section {
            Toggle("Always Use StikDebug", isOn: $m.jitUseStikDebug)
            if m.builtIn.supported {
                Button(m.builtIn.hasPairing ? "Replace Pairing File" : "Choose Pairing File") { picking = true }
            }
        } header: {
            Text("JIT")
        } footer: {
            if let result { Text(result) }
            else if m.builtIn.supported && m.builtIn.hasPairing && !m.jitUseStikDebug { Text("JIT turns on with your pairing file.") }
        }
        .fileImporter(isPresented: $picking, allowedContentTypes: [.propertyList, .data], allowsMultipleSelection: false) { r in
            guard case .success(let urls) = r, let u = urls.first else { return }
            result = m.importPairing(u) ?? "Pairing file saved."
        }
        #if os(iOS)
        Section {
            Picker("JIT Cache", selection: $m.jitCacheMB) {
                Text(verbatim: "Automatic (\(JitCache.auto) MB)").tag(0)   // verbatim: no "1,024"
                ForEach(JitCache.choices, id: \.self) { mb in
                    Text(verbatim: JitCache.risky(mb) ? "\(mb) MB (may not fit)" : "\(mb) MB").tag(mb)
                }
            }
        } header: {
            Text("Performance")
        } footer: {
            Text(m.settingsChanged ? "Saved. Quit Greenish and open it again to use it."
                 : "Memory for translated code. Bigger means fewer slowdowns in big games. Unused memory goes back to iOS.")
        }
        .onChange(of: m.jitCacheMB) { _ in restartNote = true }
        .alert("Restart Greenish", isPresented: $restartNote) {
            Button("OK", role: .cancel) {}
        } message: {
            Text("The new JIT cache size is used the next time Greenish opens. Quit Greenish and open it again.")
        }
        if m.precompileAvailable {
            Section {
                Toggle(isOn: $m.precompileDefault) { Label("Precompiled System Code", systemImage: "bolt") }
            } header: {
                Text("Default for All Devices")
            } footer: {
                Text("Keeps translated system code after the first start, so later starts use less CPU. Each device can override this.")
            }
        }
        #endif
        }
        .formStyle(.grouped)
        .navigationTitle("JIT")
    }
}
