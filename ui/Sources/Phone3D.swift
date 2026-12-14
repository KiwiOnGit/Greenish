import SwiftUI
import SceneKit
import Metal
import CoreImage
import UniformTypeIdentifiers
#if os(macOS)
import AppKit
#else
import UIKit
#endif

// The 3D stage: the device as a 3D model (3d/<model>/<model>.usdz, exported from 3d/<model>/<model>.blend) for the startup picker and
// for the running phone in Real Size and Free (Adaptive is the 2D PhoneView). At launch the model drops in, centred over
// the picker panel; when iOS boots it glides to its place: Real Size rests it at the bottom at real size (where the
// drawn phone sat, PhoneView.realLayout), Free floats it in the middle to turn and zoom.
// The live iOS screen is a texture on the model's display: drags on it are touches, the Home, Sleep/Wake and volume
// buttons press (and move). Off the screen: drag turns the model (picker: springs back; Free: stays), scroll/pinch
// zooms (Free), double-click / double-tap resets (Free). PhoneView stays in the tree underneath (RootView), so the
// shared screen view stays bound.

/// A carousel neighbour in the picker: device `offset` (-1 left, +1 right) and where its own layout puts it.
struct Phone3DNeighbor: Equatable {
    let offset: Int
    let model: String
    let bodyUnits: CGFloat, bodyMidY: CGFloat
    let target: CGRect
}

/// Where the stage puts the model.
/// restore: iOS is being restored (built from the IPSW, then its first boot's set-up): the phone floats in the
/// middle (as Free) showing the Apple logo and a progress bar.
enum StageMode: Equatable { case picker, restore, real, free }

struct Stage3DView: View {
    @EnvironmentObject var m: EmuModel
    @Environment(\.clearStage) private var clearStage
    /// false while Adaptive shows the 2D phone: the stage stays alive (model loaded, shaders compiled) but hidden and
    /// paused, so leaving Adaptive fades in a ready phone instead of a blank view that is still loading.
    var active = true
    @State private var menuOpen = false
    @State private var dropToken = 0          // bump = play the intro
    @State private var panelIn = true         // picker panel up; down (off the bottom) while the intro plays

    private var restoring: Bool { m.phase == .installing || m.phase == .priming || m.restoreFull }
    private var mode: StageMode { !m.showPhone ? (restoring ? .restore : .picker) : m.displayMode == .free ? .free : .real }
    /// Mac: the running phone's quarter turns (the picker and restore stay upright).
    private var roll: Int { PhoneView.tight && mode == .real ? m.rotation : 0 }

    /// Before anything 3D: wait for JIT (StikDebug on iPhone). The scene, and so the drop-in, only exist after it.
    private var waitingJIT: Bool { m.phase == .starting || m.phase == .jit || m.phase == .preparing }

    var body: some View {
        ZStack {
            if waitingJIT { JITWaitView().transition(.opacity) } else { stage.transition(.opacity) }
        }
        .animation(.easeInOut(duration: 0.35), value: waitingJIT)
        .background((clearStage ? Color.clear : Color.black).ignoresSafeArea())
    }

    private var stage: some View {
        GeometryReader { g in
            // Lay out in full-screen coordinates (as PhoneView): the stage ignores the safe area.
            let ins = g.safeAreaInsets
            let W = g.size.width + ins.leading + ins.trailing
            let H = g.size.height + ins.top + ins.bottom
            let target = Stage3DView.target(mode, safeWidth: g.size.width, W: W, H: H, ins: ins, fit: m.displayMode == .fit,
                                            landscape: roll != 0)
            ZStack(alignment: .topLeading) {
                Phone3DScene(phase: m.phase, backend: m.backend, mode: mode, target: target,
                             size: CGSize(width: W, height: H), model: m.model(for: m.device), device: m.device.id, dropToken: dropToken,
                             introDone: { withAnimation(.spring(response: 0.55, dampingFraction: 0.8)) { panelIn = true } },
                             heading: { m.headDevice(by: $0) },
                             restore: restoring ? m.rootfsProgress : nil,
                             swipe: mode == .picker && m.canSwitchDevice ? { m.switchDevice(by: $0) } : nil,
                             neighbors: neighbors(safeWidth: g.size.width, W: W, H: H, ins: ins),
                             preload: mode == .picker ? preloadModels : [],
                             active: active, silent: m.silent, clear: clearStage, roll: roll)
                    .frame(width: W, height: H)
                if mode == .picker {
                    VStack {
                        Spacer()
                        DevicePickerPanel()
                            .frame(maxWidth: PhoneView.tight ? Stage3DView.macPanelWidth : 420)
                            .windowResizeHandles()   // Mac window: its edges resize the window
                            .padding(.horizontal, PhoneView.tight ? 0 : 16)
                            .padding(.bottom, PhoneView.tight ? Stage3DView.macPanelGap : Stage3DView.bottomGap(ins))
                            .offset(y: panelIn ? 0 : Stage3DView.panelHeight + Stage3DView.bottomGap(ins) + 60)
                    }
                    .frame(width: W, height: H)
                    // Mac: centred under the phone (the stage also runs under the device list).
                    .offset(x: PlatformInfo.isMac ? target.midX - W / 2 : 0)
                    .transition(.opacity)
                } else if mode != .restore {
                    if mode == .free {
                        Text(PlatformInfo.isMac ? "Drag to turn · Scroll to zoom · Double-click to reset"
                                                : "Drag to turn · Pinch to zoom · Double-tap to reset")
                            .font(.caption).foregroundStyle(.white.opacity(0.4))
                            .frame(width: W, height: H - max(ins.bottom, 10), alignment: .bottom)
                            .offset(x: PlatformInfo.isMac ? target.midX - W / 2 : 0)
                            .allowsHitTesting(false)
                    }
                    let column = PhoneView.sideColumn(ins)
                    (column ? AnyLayout(VStackLayout(spacing: 10)) : AnyLayout(HStackLayout(spacing: 10))) {
                        if !PlatformInfo.windowChrome { CornerMenu(open: $menuOpen) }
                        // Short host (iPhone SE): Real Size runs the top edge, and its Sleep/Wake button, off the screen.
                        if mode == .real && !PlatformInfo.windowChrome && PhoneView.realLayout(width: g.size.width, W: W, H: H, ins: ins, fit: m.displayMode == .fit).trim > 0 {
                            HoldGlassButton(symbol: "power", width: 22, label: "Sleep/Wake") { m.backend.button(.power, down: $0) }
                        }
                    }
                        .padding(.trailing, column ? 0 : 22)
                        .padding(.top, column ? PhoneView.columnTop : PlatformInfo.isMac ? ins.top + 8 : ins.top > 40 ? 16 : ins.top + 8)
                        .frame(width: column ? ins.trailing : W, height: H, alignment: column ? .top : .topTrailing)
                        .position(x: column ? W - ins.trailing / 2 : W / 2, y: H / 2)
                }
            }
            .frame(width: W, height: H)
            .ignoresSafeArea()
        }
        .onAppear { if !m.showPhone { intro() } }
        .onChange(of: active) { on in if on && !m.showPhone { intro() } }   // back to the picker from Adaptive
    }

    /// Plays the phone's intro; the panel waits off the bottom and slides up halfway through it (introDone). If the
    /// intro never reports (no model), the panel comes up anyway.
    private func intro() {
        panelIn = false
        dropToken += 1
        DispatchQueue.main.asyncAfter(deadline: .now() + 4) {
            if !panelIn { withAnimation(.spring(response: 0.55, dampingFraction: 0.8)) { panelIn = true } }
        }
    }

    /// Background loads for the picker: every device's picked colourway (swipes), then the current device's other
    /// colourways (colour picks swap at once).
    private var preloadModels: [String] {
        var names = m.devices.map { m.model(for: $0) }
        for c in m.device.colors where !names.contains(c.model) { names.append(c.model) }
        return names
    }

    /// Picker carousel: the devices either side (the list wraps), each with its own picker placement.
    private func neighbors(safeWidth: CGFloat, W: CGFloat, H: CGFloat, ins: EdgeInsets) -> [Phone3DNeighbor] {
        let n = m.devices.count
        guard mode == .picker, m.canSwitchDevice, n > 1 else { return [] }
        return [-1, 1].map { k in
            let d = m.devices[(m.deviceIndex + k + n) % n]
            return Phone3DNeighbor(offset: k, model: m.model(for: d), bodyUnits: d.spec.bodyUnits, bodyMidY: d.spec.bodyMidY,
                                   target: Stage3DView.target(.picker, safeWidth: safeWidth, W: W, H: H, ins: ins, spec: d.spec))
        }
    }

    static let panelHeight: CGFloat = 165
    /// Mac window (PhoneView.tight): room under the phone for the picker panel, a gap above it included.
    static let macPanelArea: CGFloat = 150   // the panel is ~135 tall here, 12 under it; a taller one grows up into the gap
    static let macPanelGap: CGFloat = 12
    static let macPanelWidth: CGFloat = 360
    /// Mac picker: space above the phone (no bar there; the strip moves the window).
    static let macPickTop: CGFloat = PhoneView.tightVert / 2   // under the (empty) bar slot, where the running phone sits   // the same for every device
    /// Panel sits low: it may reach a little into the home indicator area.
    /// Clear of the home indicator: a swipe up from the bottom edge must not start on the panel's button.
    static func bottomGap(_ ins: EdgeInsets) -> CGFloat { PlatformInfo.isMac ? 12 : max(ins.bottom + 6, 10) }

    /// The model's body rect in full-screen points for each mode.
    static func target(_ mode: StageMode, safeWidth: CGFloat, W: CGFloat, H: CGFloat, ins: EdgeInsets,
                       fit: Bool = false, spec: PhoneSpec = .current, landscape: Bool = false) -> CGRect {
        let aspect = spec.bodyH / spec.bodyW
        if PhoneView.tight {
            // Mac window: the window is sized to the phone, so the phone sits at the top at the window's width in
            // every mode (it does not move when the window grows or shrinks below it for the picker panel). The picker
            // and the restore phone sway and turn a little: a touch smaller, so they stay inside.
            // The picker's window is wider than the phone (room for the carousel) and the phone sits in the middle of
            // the space above the panel.
            if mode == .picker {
                let area = H - macPanelArea, top = macPickTop, bottom: CGFloat = 10
                let k = PhoneView.tightScale?(spec)
                    ?? min((safeWidth - 2 * top) / (spec.bodyW + 2), (area - top - bottom) / (spec.bodyH + 0.7))
                let bw = spec.bodyW * k, bh = spec.bodyH * k
                return CGRect(x: ins.leading + (safeWidth - bw) / 2, y: PhoneView.tightTop + top + 0.7 * k, width: bw, height: bh)
            }
            let k = PhoneView.tightScale?(spec) ?? min((safeWidth - PhoneView.tightSide) / (spec.bodyW + 2),
                                                       (H - PhoneView.tightVert) / (spec.bodyH + 0.7))
            var r = CGRect(x: ins.leading + (safeWidth - spec.bodyW * k) / 2, y: PhoneView.tightTop + PhoneView.tightVert / 2 + 0.7 * k,
                           width: spec.bodyW * k, height: spec.bodyH * k)
            if mode == .restore { r = r.insetBy(dx: r.width * 0.04, dy: r.height * 0.04) }
            // Landscape (Mac rotate): the phone turns about its centre, so the rect stays upright (its height sets the
            // scale) and only its centre moves: up to the middle of the turned phone's height, (bodyW + 2) mm.
            if landscape { r.origin.y = PhoneView.tightTop + PhoneView.tightVert / 2 + (spec.bodyW + 2) * k / 2 - r.height / 2 }
            return r
        }
        switch mode {
        case .picker:
            let top = PlatformInfo.isMac ? ins.top + 16 : ins.top + 12
            let bottom = H - bottomGap(ins) - panelHeight
            let bh = max(120, min((bottom - top) * 0.92, (safeWidth - 72) * aspect))
            return CGRect(x: ins.leading + (safeWidth - bh / aspect) / 2, y: (top + bottom - bh) / 2, width: bh / aspect, height: bh)
        case .real:
            // Same place and size as the drawn phone: screen where PhoneView puts it, the body around it. The top
            // bezel is never trimmed here (a model can't be cut); on a short host it just runs off the top.
            let L = PhoneView.realLayout(width: safeWidth, W: W, H: H, ins: ins, fit: fit)
            let bodyTop = L.sy - L.sh / 2 - PhoneSpec.current.screenTop * L.k
            let bw = PhoneSpec.current.bodyW * L.k, bh = PhoneSpec.current.bodyH * L.k
            return CGRect(x: L.bx, y: bodyTop, width: bw, height: bh)
        case .free, .restore:
            let top = PlatformInfo.isMac ? ins.top + 30 : ins.top + 50, bottom = H - max(ins.bottom, 10) - 30
            let bh = max(120, min((bottom - top) * 0.88, (safeWidth - 80) * aspect))
            return CGRect(x: ins.leading + (safeWidth - bh / aspect) / 2, y: (top + bottom - bh) / 2, width: bh / aspect, height: bh)
        }
    }
}

/// First screen on launch, before the 3D stage: JIT is being enabled, or (jitNeedsChoice) the JIT choice.
private struct JITWaitView: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Group {
            if m.jitNeedsChoice {
                JITChoiceView()
            } else {
                VStack(spacing: 14) {
                    ProgressView().controlSize(.large)
                    Text(m.phase == .jit ? "Enabling JIT…" : "Starting…").font(.headline).foregroundStyle(.secondary)
                }
            }
        }
        .padding(24)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .environment(\.colorScheme, .dark)
    }
}

/// Under the model at startup, on glass: the device's name and state, the one thing to do next (download iOS,
/// power on, enable JIT, show the running phone). Options, Install App and Settings live in the cog (PickerCog).
struct DevicePickerPanel: View {
    @EnvironmentObject var m: EmuModel
    /// Bumped when the app leaves or comes back: rebuilds the button, so a press the system took over (swipe up from
    /// the bottom edge to Home) does not stay highlighted.
    @State private var pressReset = 0

    /// Note under the name: only what the user needs to know before acting.
    private var note: String? {
        switch m.phase {
        case .installing, .priming: return m.startupFooter
        default: return nil   // no log lines here: the panel stays clean
        }
    }

    var body: some View {
        VStack(spacing: 0) {
            // Top row: iOS version on the left, cog on the right (one line, so the name never sits under them).
            HStack(spacing: 8) {
                VersionChip()
                Spacer()
                PickerCog()
            }
            .overlay { ColorDots() }   // colourways, centred over the name (only devices with more than one)
            .padding(.horizontal, -8).padding(.top, -4)
            // Mac: midway between the top row and the button (the button's frame has room above its glass).
            Text(m.panelDevice.name).font(.title2.bold()).padding(.top, PlatformInfo.isMac ? 11 : 2)
                .contentTransition(.opacity).animation(.easeOut(duration: 0.15), value: m.panelDevice.id)
            if let e = m.startupError {
                VStack(spacing: 3) {
                    Label(e.title, systemImage: "exclamationmark.triangle.fill").font(.subheadline.bold()).foregroundStyle(.red)
                    Text(e.text).font(.footnote).foregroundStyle(.secondary).multilineTextAlignment(.center).lineLimit(3)
                }
                .padding(.top, 8)
            } else if let n = note {
                Text(n).font(.footnote).foregroundStyle(.secondary).multilineTextAlignment(.center).lineLimit(3)
                    .fixedSize(horizontal: false, vertical: true)
                    .padding(.top, 8)
            }
            action.id(pressReset).frame(minHeight: 50).padding(.top, PlatformInfo.isMac ? 2 : 12)
                .onReceive(NotificationCenter.default.publisher(for: PlatformInfo.willResignActive)) { _ in pressReset += 1 }
                .onReceive(NotificationCenter.default.publisher(for: PlatformInfo.didBecomeActive)) { _ in pressReset += 1 }
        }
        .padding(.horizontal, 18)
        .padding(.top, 14)
        .padding(.bottom, PlatformInfo.isMac ? 6 : 14)   // Mac: the button's 50 pt frame already leaves room under it
        .frame(maxWidth: .infinity)
        .windowDrag()
        .glassPanel()
        .environment(\.colorScheme, .dark)
    }

    private func wide(_ title: String) -> some View { Text(title).fontWeight(.semibold).frame(maxWidth: .infinity) }

    @ViewBuilder private var action: some View {
        switch m.phase {
        case .needRootfs:
            Button { m.buildRootfs() } label: { wide("Restore iOS \(m.osVersion)") }.primaryAction()
        case .installing, .priming:
            ProgressView(value: m.rootfsProgress).padding(.horizontal, 12)
        case .ready, .off:
            Button { m.start() } label: { wide("Power On") }.primaryAction()
        case .booting, .running:
            // The phone shows itself once iOS starts: this only shows for a moment as the panel fades out.
            Button {} label: { wide("Power On") }.primaryAction().disabled(true)
        case .jit where m.jitNeedsChoice:
            Button { m.useStikDebug() } label: { wide("Use StikDebug") }.primaryAction()
        case .failed:
            EmptyView()
        default:
            HStack(spacing: 8) {
                ProgressView().controlSize(.small)
                Text("Starting…").font(.subheadline).foregroundStyle(.secondary)
            }
        }
    }
}

/// Top left of the panel, level with the cog: the picked iOS version. Tap for a sheet listing the device's firmwares.
private struct VersionChip: View {
    @EnvironmentObject var m: EmuModel
    @State private var show = false
    var body: some View {
#if os(macOS)
        // Mac: a pop-up menu of the device's versions (oldest first) instead of the sheet.
        let fws = m.device.firmwares
        let order = fws.indices.sorted { fws[$0].os.compare(fws[$1].os, options: .numeric) == .orderedAscending }
        Menu {
            ForEach(order, id: \.self) { i in
                Toggle(fws[i].title, isOn: Binding(get: { i == m.firmwareIndex }, set: { if $0 { m.selectFirmware(i) } }))
                    .disabled(!m.canSwitchDevice && i != m.firmwareIndex)
            }
        } label: {
            Text("iOS \(m.panelFirmware.os)").font(.subheadline.weight(.semibold)).lineLimit(1)   // "(beta)" only in the menu
        }
        .menuStyle(.button)
        .buttonStyle(.bordered).buttonBorderShape(.capsule)
        .modifier(GlassCapsule())
        .fixedSize()
        .tint(.white)
        .environment(\.colorScheme, .dark)
        .help(m.canSwitchDevice || fws.count < 2 ? "iOS version" : "Turn off iOS to switch version")
        .accessibilityLabel("iOS version, \(m.firmware.title)")
#else
        Button { show = true } label: {
            HStack(spacing: 4) {
                Text(m.panelFirmware.os).lineLimit(1)   // just the number; the sheet shows the full title
                    .contentTransition(.opacity).animation(.easeOut(duration: 0.15), value: m.panelFirmware)
                Image(systemName: "chevron.down").font(.caption2.weight(.bold))
            }
            .font(.subheadline.weight(.semibold))
            .frame(height: 22)
        }
        .buttonStyle(.bordered).buttonBorderShape(.capsule)
        .modifier(GlassCapsule())
        .tint(.white)
        .environment(\.colorScheme, .dark)
        .accessibilityLabel("iOS version, \(m.firmware.title)")
        .sheet(isPresented: $show) { FirmwareSheet(show: $show).environmentObject(m).sheetFrame() }
#endif
    }
}

/// Top centre of the panel: the device's colourways as small swatches (body metal, front glass as the inner dot).
/// Tap swaps the 3D model at once. Only while iOS is off (canSwitchDevice), like the device and version; hidden
/// mid-swipe and for devices with one look.
private struct ColorDots: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        let d = m.device
        if d.colors.count > 1 && m.headingOffset == 0 {
            let cur = m.colorIndex(d)
            HStack(spacing: 10) {
                ForEach(d.colors.indices, id: \.self) { i in
                    let c = d.colors[i]
                    Button { withAnimation(.easeOut(duration: 0.15)) { m.selectColor(i, of: d) } } label: {
                        ZStack {
                            Circle().fill(Color(hex: c.swatch))
                            Circle().fill(Color(hex: c.front)).padding(5.5)
                            Circle().strokeBorder(.white.opacity(0.25), lineWidth: 0.5)
                        }
                        .frame(width: 18, height: 18)
                        .padding(3)
                        .overlay(Circle().strokeBorder(.white.opacity(i == cur ? 0.9 : 0), lineWidth: 1.5))
                        .contentShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel(c.name)
                    .accessibilityAddTraits(i == cur ? .isSelected : [])
                }
            }
            .opacity(m.canSwitchDevice ? 1 : 0.4)
            .disabled(!m.canSwitchDevice)
            .help(d.colors[cur].name)
            .transition(.opacity)
        }
    }
}

private struct GlassCapsule: ViewModifier {
    func body(content: Content) -> some View {
        if #available(iOS 26, macOS 26, *) { content.buttonStyle(.glass).buttonBorderShape(.capsule) } else { content }
    }
}

/// The device's iOS versions; picking one switches to it (only while iOS is not running: canSwitchDevice).
private struct FirmwareSheet: View {
    @EnvironmentObject var m: EmuModel
    @Binding var show: Bool
    var body: some View {
        let fws = m.device.firmwares
        // Oldest to newest by version number (6.1.3 before 10.0); indices stay those of device.firmwares.
        let order = fws.indices.sorted { fws[$0].os.compare(fws[$1].os, options: .numeric) == .orderedAscending }
        NavigationStack {
            List {
                Section {
                    ForEach(order, id: \.self) { i in
                        Button {
                            m.selectFirmware(i)
                            show = false
                        } label: {
                            HStack {
                                Text(fws[i].title).foregroundStyle(.primary)
                                Spacer()
                                if i == m.firmwareIndex { Image(systemName: "checkmark").foregroundStyle(.tint) }
                            }
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)
                        .disabled(!m.canSwitchDevice && i != m.firmwareIndex)
                    }
                } footer: {
                    if !m.canSwitchDevice && fws.count > 1 { Text("Turn off iOS to switch version.") }
                }
            }
            .navigationTitle(m.device.name)
            #if os(iOS)
            .navigationBarTitleDisplayMode(.inline)
            #endif
            .toolbar { ToolbarItem(placement: .confirmationAction) { Button("Done") { show = false } } }
            .modifier(GlassSheetList())
        }
        .modifier(PartSheet(rows: fws.count))
    }
}

/// iOS 26+: list on clear so the partial sheet's Liquid Glass shows through.
private struct GlassSheetList: ViewModifier {
    func body(content: Content) -> some View {
        #if os(iOS)
        if #available(iOS 26, *) { content.scrollContentBackground(.hidden) } else { content }
        #else
        content
        #endif
    }
}

/// iOS 26+: a partial-height sheet (glass, not full screen), sized to the rows; drag up for more.
private struct PartSheet: ViewModifier {
    let rows: Int
    func body(content: Content) -> some View {
        #if os(iOS)
        if #available(iOS 26, *) {
            content.presentationDetents([.height(CGFloat(min(rows, 6)) * 52 + 150), .large])
                .presentationDragIndicator(.visible)
        } else { content }
        #else
        content
        #endif
    }
}

/// Cog in the picker panel's corner: opens Settings (device, apps, erase, jailbreak, graphics) as one sheet.
private struct PickerCog: View {
    @EnvironmentObject var m: EmuModel
    var body: some View {
        Button { m.tab = .settings; m.path = []; m.showSettings = true } label: {
            Image(systemName: "gearshape")
                .font(.system(size: 15, weight: .semibold))
                .frame(width: 22, height: 22)
        }
        .circleAction()
        .tint(.white)
        .environment(\.colorScheme, .dark)
        .accessibilityLabel("Settings")
        .alert("Install App", isPresented: Binding(get: { m.installError != nil && !m.showSettings && !m.showPhone },
                                                   set: { if !$0 { m.installError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(m.installError ?? "") }
    }
}

/// Scene, placement, animation, live screen and input. Input arrives from Phone3DSCNView in the view's own coordinates.
final class Phone3DController: NSObject, SCNSceneRendererDelegate {
    /// The model ships in the app bundle (apprt/mac/build.sh, apprt/ios/CMakeLists.txt, ui/build.sh).
    static let available = Bundle.main.url(forResource: "iphone4_black", withExtension: "usdz") != nil

    let scene = SCNScene()
    let backend: EmulatorBackend
    let cameraNode = SCNNode()
    private let place = SCNNode()     // where the mode puts the model (layout)
    private let orient = SCNNode()    // Mac: quarter turns to landscape, about the body's centre (layout)
    private let tiltN = SCNNode()     // Mac: keyboard tilt (A/D), a lean about the screen's vertical through the body's centre
    private let orientIn = SCNNode()  // puts the model's origin back under orient (its pivot is the body centre)
    private let drop = SCNNode()      // drop-in animation
    private let slide = SCNNode()     // picker: the carousel row, moved by the swipe
    private let cur = SCNNode()       // picker: the current phone's carousel tilt/recede (renderer)
    private let idle = SCNNode()      // picker: slow sway
    private let turn = SCNNode()      // user rotation (drag)
    private var phone: SCNNode?
    private var display: SCNMaterial?
    /// Model buttons that move when pressed: node, rest position, pressed position (node's parent space).
    private var keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)] = [:]
    /// Loaded models by name: switching back is instant, and carousel neighbours clone them.
    private var loaded: [String: (node: SCNNode, display: SCNMaterial?, keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)])] = [:]
    private(set) var modelName = ""
    /// The device shown (DeviceDef.id). Swaps key on this, not the model (two devices may share one model).
    var deviceID = ""
    var dropToken = 0

    // Placement (main thread).
    private static let fov: CGFloat = 30                 // vertical, degrees
    private(set) var mode: StageMode?
    private var target = CGRect.zero, size = CGSize.zero
    private var zoomF: CGFloat = 1

    // Screen content, set from SwiftUI (main) and read on the render thread.
    private let lock = NSLock()
    private var _live = false, _boot = false
    private var _restore: Double?
    private var shownBoot: Bool?
    /// Renders left to put the off/boot picture on again after a new display material. Set once on a model that was
    /// just loaded, it did not show (a stage made while iOS boots: the Mac device window, a fresh main window): the
    /// Apple logo never appeared.
    private var reshow = 0
    private var shownRestore = -1.0
    private var frameW = Int(PhoneSpec.current.screenPx.width), frameH = Int(PhoneSpec.current.screenPx.height)

    // Input state (main thread).
    private enum Grab { case none, turn, swipe, screen, button(HWButton) }
    /// Picker: a sideways swipe picks the next (+1) or previous (-1) device. nil = switching not possible now.
    /// Returns false when the switch was refused (the row then rolls back).
    var onSwipe: ((Int) -> Bool)?
    private var swipeX: CGFloat = 0
    private var slideStart: CGFloat = 0           // slide.x when the finger went down (a grab can catch it mid-move)
    private var swipeV: CGFloat = 0               // finger speed, points/s
    private var lastT: TimeInterval = 0
    /// Switch sent (on release): when update() swaps the device in, re-base the row by k slots instead of zeroing
    /// it, so the phones stay where they are on screen; then the glide to the new centre plays (or the finger holds it).
    private var rebaseK = 0
    // Carousel neighbours (picker): slot = base place, fx = tilt/recede set per frame. Read on the render thread.
    private var neighbors: [(slot: SCNNode, fx: SCNNode, baseX: CGFloat, w: CGFloat)] = []
    private var neighborKey: [Phone3DNeighbor] = []
    private var pitchUnits: CGFloat = 1           // slot spacing (average of the two sides), model units
    private var viewUnits: CGFloat = 1            // the view's width, model units (fade)
    private var grab = Grab.none
    private var last = CGPoint.zero
    private var yaw: CGFloat = 0, pitch: CGFloat = 0

    init(backend: EmulatorBackend) {
        self.backend = backend
        super.init()
        cameraNode.camera = SCNCamera()
        cameraNode.camera!.fieldOfView = Phone3DController.fov
        cameraNode.camera!.zNear = 0.1
        cameraNode.camera!.zFar = 400
        cameraNode.camera!.wantsHDR = false
        scene.rootNode.addChildNode(cameraNode)      // at the origin, looking down -Z
        scene.rootNode.addChildNode(place)
        place.addChildNode(tiltN)
        tiltN.addChildNode(orient)
        orient.addChildNode(orientIn)
        orientIn.addChildNode(drop)
        drop.addChildNode(slide)
        slide.addChildNode(cur)
        cur.addChildNode(idle)
        idle.addChildNode(turn)
        place.position = SCNVector3(0, 0, -12)
        drop.position = SCNVector3(0, 9, 0)          // out of sight until the drop-in
        lights()
    }

    /// Loads Resources/<name>.usdz (once per name).
    /// Loads Resources/<name>.usdz (once per name; kept in `loaded`).
    func setModel(_ name: String) {
        guard name != modelName else { return }
        modelName = name
        phone?.removeFromParentNode()
        phone = nil; display = nil; displayNode = nil; keys = [:]
        shownBoot = nil; shownRestore = -1; frameSerial = 0   // new display material: show the live frame again
        reshow = 30
        guard let m = loaded[name] ?? load(name) else { return }
        loaded[name] = m
        turn.addChildNode(m.node)
        phone = m.node; display = m.display; keys = m.keys
        displayNode = geometryNode(m.node, "display")
        mute = muteSwitch(name, m.node)
        mute.map { $0.node.position = silent ? $0.silent : $0.rest }
    }

    /// Ring/silent switch (models with a `mute_switch` node: the iPhone 4 / 4S / 5 / 5s colourways, drawn at ring). Silent
    /// slides it toward the back (model +Y) by its real throw, 0.97 mm on the 4 / 4S / 5, 0.82 mm on the 5s, uncovering the
    /// orange mark. Shows the guest's state only; it is flipped from the menu / Device menu, as before.
    private var mute: (node: SCNNode, rest: SCNVector3, silent: SCNVector3)?
    private var mutes: [String: (node: SCNNode, rest: SCNVector3, silent: SCNVector3)] = [:]
    private var silent = false
    private func muteSwitch(_ name: String, _ phone: SCNNode) -> (node: SCNNode, rest: SCNVector3, silent: SCNVector3)? {
        if let k = mutes[name] { return k }
        guard let n = geometryNode(phone, "mute_switch"), let parent = n.parent else { return nil }
        // iPad mini: the side switch slides down the edge (model -Z), 2.2 mm (3.3 mm knob in a 5.5 mm slot).
        let ipad = name.hasPrefix("ipadmini")
        let mm: CGFloat = ipad ? 2.2 : name.hasPrefix("iphone5s") ? 0.82 : 0.97
        let v = PlatformFloat(mm / 23.71)
        let off = parent.convertVector(ipad ? SCNVector3(0, 0, -v) : SCNVector3(0, v, 0), from: phone)
        let r = n.position
        let k = (n, r, SCNVector3(r.x + off.x, r.y + off.y, r.z + off.z))
        mutes[name] = k
        return k
    }
    func setSilent(_ s: Bool) {
        guard s != silent else { return }
        silent = s
        guard let k = mute else { return }
        k.node.removeAction(forKey: "mute")
        let a = SCNAction.move(to: s ? k.silent : k.rest, duration: 0.12)
        a.timingMode = .easeInEaseOut
        k.node.runAction(a, forKey: "mute")
    }

    /// Moves and lifts on the screen only test the display mesh, not the whole model (main thread, every touch event).
#if os(macOS)
    /// The pointer is over the phone's screen and it takes touches (Real Size / Free, the phone shown).
    var touching: Bool { if case .screen = grab { return true }; return false }
    var untouched: Bool { if case .none = grab { return true }; return false }   // nothing took the click   // a finger is down on the screen (pressed cursor)
    var swiping: Bool { if case .swipe = grab { return true }; return false }
    /// Over a button that presses (Home, Sleep/Wake, volume) while the phone is up.
    func overButton(_ view: SCNView, _ p: CGPoint) -> Bool {
        guard mode == .real || mode == .free else { return false }
        if let h = view.hitTest(p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue, .categoryBitMask: 1]).first,
           ["home_button", "lock_button", "volume_up", "volume_down"].contains(h.node.name ?? "") { return true }
        return nearKey(view, p) != nil
    }
    /// On the phone's body, where a drag moves it (picker swipe) or the window: not the lit screen, not a button.
    func grabbable(_ view: SCNView, _ p: CGPoint) -> Bool {
        guard let h = view.hitTest(p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue, .categoryBitMask: 1]).first
        else { return false }
        let up = mode == .real || mode == .free
        if up, ["display", "home_button", "lock_button", "volume_up", "volume_down"].contains(h.node.name ?? "") { return false }
        return mode != .free   // Free: a drag turns it
    }
    func overScreen(_ view: SCNView, _ p: CGPoint) -> Bool {
        guard mode == .real || mode == .free else { return false }
        return view.hitTest(p, options: screenHitOptions).contains { $0.node.name == "display" }
    }
#endif
    private var screenHitOptions: [SCNHitTestOption: Any] {
        var o: [SCNHitTestOption: Any] = [.searchMode: SCNHitTestSearchMode.closest.rawValue, .categoryBitMask: 1]
        if let d = displayNode { o[.rootNode] = d }
        return o
    }
    private var displayNode: SCNNode?

    private func load(_ name: String) -> (node: SCNNode, display: SCNMaterial?, keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)])? {
        guard let url = Bundle.main.url(forResource: name, withExtension: "usdz"),
              let model = try? SCNScene(url: url) else { return nil }
        // Model is Z-up with the front facing -Y (Blender); turn it so it stands up (+Y) facing the camera (+Z).
        let phone = SCNNode()
        phone.eulerAngles.x = -.pi / 2
        for c in model.rootNode.childNodes { phone.addChildNode(c) }

        // Button travel, in model space (Z-up, front -Y): Home sinks into the face, Sleep/Wake into the top
        // edge, volume into the left edge. ~0.3 mm (1 unit = 24 mm); the Home hole has a black surround (in 3d/iphone4/iphone4.blend).
        let travel: [(HWButton, String, SCNVector3)] = [
            (.home, "home_button", SCNVector3(0, 0.012, 0)),
            (.power, "lock_button", SCNVector3(0, 0, -0.015)),
            (.volUp, "volume_up", SCNVector3(0.015, 0, 0)),
            (.volDown, "volume_down", SCNVector3(0.015, 0, 0)),
        ]
        var keys: [HWButton: (node: SCNNode, rest: SCNVector3, down: SCNVector3)] = [:]
        for (b, name, d0) in travel {
            guard let n = geometryNode(phone, name), let parent = n.parent else { continue }
            // Volume on the right edge (iPad mini: +X) goes in toward -X.
            let d = d0.x != 0 && phone.convertPosition(SCNVector3Zero, from: n).x > 0 ? SCNVector3(-d0.x, d0.y, d0.z) : d0
            let off = parent.convertVector(d, from: phone)
            let r = n.position
            keys[b] = (n, r, SCNVector3(r.x + off.x, r.y + off.y, r.z + off.z))
        }

        var display: SCNMaterial?
        if let d = geometryNode(phone, "display")?.geometry?.firstMaterial {
            d.lightingModel = .constant
            d.diffuse.contents = PlatformColor.black
            d.emission.contents = PlatformColor.black   // a lit-LCD emissive from the model would tint the screen
            d.diffuse.magnificationFilter = .linear
            d.diffuse.minificationFilter = .linear
            d.diffuse.mipFilter = .linear
            // The screen image goes to the LCD shader's own texture (Phone3DController.show), not diffuse.
            d.shaderModifiers = [.geometry: Phone3DController.lcdGeometry, .surface: Phone3DController.lcdSurface]
            d.setValue(SCNMaterialProperty(contents: Phone3DController.blackImage(PhoneSpec.current.screenPx) as Any), forKey: "lcdTex")
            display = d
        }
        // Screen glass. The USD material comes in with transparent = 0 (from the glass's transmission), so it never
        // draws; replace it. Black, mirror-smooth and additive: the live screen shows through and the glass adds
        // the studio reflections on top.
        if let g = geometryNode(phone, "screen_glass"), let geo = g.geometry {
            g.categoryBitMask = 2     // not hit-tested: clicks go through to the display
            g.renderingOrder = 10     // after the display it covers
            let m = SCNMaterial()
            m.lightingModel = .physicallyBased
            m.diffuse.contents = PlatformColor.black
            m.metalness.contents = 0.0
            m.roughness.contents = 0.0
            m.blendMode = .add
            m.writesToDepthBuffer = false
            m.isDoubleSided = false   // the 3GS glass is a slab: both faces would add the reflection twice
            geo.materials = [m]
        }
        // Black front glass around the screen: one look on every model. Black paint under clear glass: diffuse black
        // (a 4/5 texture stays, it carries the camera and sensor details), and a smooth plain dielectric on top, so the
        // only light is the glass's own Fresnel reflection (~4% face-on, rising at grazing angles). The USD materials'
        // roughness/metalness (maps or values) made the reflection a broad grey haze; reset them so it stays sharp and
        // the black stays black. Copied per node: the 5's material is shared with its body and home button.
        // White fronts (iPhone 4 / 4S / 5 white, 5s silver/gold: front_panel_white) keep their own white material; they only get
        // the flat-glass normals.
        let frontGlass: Set<String> = ["FrontGlass_Black", "FrontPanel", "LCD_Mask", "front_glass", "black_front_002", "front"]
        let whiteFront: Set<String> = ["front_panel_white"]
        phone.enumerateHierarchy { n, _ in
            guard let name = n.name, frontGlass.contains(name) || whiteFront.contains(name), n.geometry != nil else { return }
            n.geometry = MeshFix3D.flatFront(n, in: phone)   // flat glass: no smoothed-in edge normals (2G streaks)
            guard !whiteFront.contains(name), let geo = n.geometry else { return }
            geo.materials = geo.materials.map { m in
                let c = m.copy() as! SCNMaterial
                c.lightingModel = .physicallyBased
                if c.diffuse.contents is PlatformColor || c.diffuse.contents == nil { c.diffuse.contents = PlatformColor.black }
                c.metalness.contents = 0.0
                c.roughness.contents = 0.06
                c.ambientOcclusion.contents = nil
                c.selfIllumination.contents = nil
                c.emission.contents = PlatformColor.black
                return c
            }
        }
        // 5 / 5s black print under the glass round the screen (material mat_black_mask: display_border, and the window
        // wall of front_glass / front_panel_white). Lit, it showed as a grey frame with a bright, dashed hairline where
        // the 0.15 mm window wall meets the glass. Plain unlit black; the glass reflection on top comes from screen_glass.
        phone.enumerateHierarchy { n, _ in
            guard let geo = n.geometry, geo.materials.contains(where: { $0.name == "mat_black_mask" }) else { return }
            geo.materials = geo.materials.map { m in
                guard m.name == "mat_black_mask" else { return m }
                let c = m.copy() as! SCNMaterial
                c.lightingModel = .constant
                c.diffuse.contents = PlatformColor.black
                c.emission.contents = PlatformColor.black
                return c
            }
        }
        // One Home button on the older models: flush rim, shallow dish, glyph at real size (HomeButton3D.swift). Models
        // without a fit (iPhone 4 / 4S / 5 / 5s colourways) keep their own detailed button (4 / 5: dish + glyph, 5s: Touch ID ring).
        if let fit = HomeButton3D.fits[name], let hb = geometryNode(phone, "home_button") {
            HomeButton3D.apply(fit, to: hb, in: phone)
        }
        // Meshes whose imported normals bend round boolean cuts (MeshFix3D.autoSmooth): the 2G's aluminium back
        // showed light nicks at the side button cut-outs.
        let smooth: [String: Set<String>] = ["iphone2g": ["Body_Back"]]
        phone.enumerateHierarchy { n, _ in
            if let nm = n.name, smooth[name]?.contains(nm) == true, n.geometry != nil { n.geometry = MeshFix3D.autoSmooth(n) }
        }
        Light3D.dither(phone)   // no banding in the glass's gradients (Light3D.swift); last, so it covers every material
        return (phone, display, keys)
    }

    private func lights() {
        // Soft studio environment for the steel band and glass reflections: bright top, dark floor.
        scene.lightingEnvironment.contents = Light3D.studio()
        scene.lightingEnvironment.intensity = 1.4
        let key = SCNNode()
        key.light = SCNLight()
        key.light!.type = .directional
        key.light!.intensity = 900
        key.eulerAngles = SCNVector3(-0.6, 0.5, 0)
        scene.rootNode.addChildNode(key)
        let fill = SCNNode()
        fill.light = SCNLight()
        fill.light!.type = .ambient
        fill.light!.intensity = 120
        scene.rootNode.addChildNode(fill)
    }

    private func geometryNode(_ root: SCNNode, _ name: String) -> SCNNode? {
        var found: SCNNode?
        root.enumerateHierarchy { n, stop in
            if n.name == name && n.geometry != nil { found = n; stop.pointee = true }
        }
        return found
    }

    // MARK: placement

    /// Puts the model's body on `target` (full-screen points) in a view of `size`: the camera sits at the origin, so
    /// the body goes at the depth where it projects to target.height, then across to target's centre. Mode changes
    /// glide there; resizes and zoom jump.
    func layout(mode newMode: StageMode, target t: CGRect, size s: CGSize, roll: Int = 0) {
        guard s.width > 0, s.height > 0, t.height > 0 else { return }
        let turned = roll != self.roll && mode != nil
        self.roll = roll
        let changed = mode != nil && newMode != mode
        let first = mode == nil
        if newMode != mode {
            // Only Free keeps a pose (turn, zoom). Every other mode starts square-on, whatever came before.
            if newMode != .free { zoomF = 1 }
            if case .turn = grab { grab = .none }
            if newMode != .picker {
                // A swipe cut short (Power On mid-move) must not leave the row offset or the phone tilted.
                if case .swipe = grab { grab = .none }
                slide.removeAllActions()
                let a = SCNAction.move(to: SCNVector3Zero, duration: 0.4); a.timingMode = .easeInEaseOut
                slide.runAction(a)
            }
            switch newMode {
            case .picker: straighten(0.7); startIdle()
            case .real, .restore: stopIdle(); straighten(0.7)
            case .free: stopIdle()
            }
        }
        mode = newMode; target = t; size = s
        bodyUnits = PhoneSpec.current.bodyUnits
        let mid = PlatformFloat(PhoneSpec.current.bodyMidY)
        if tiltN.position.y != mid { tiltN.position.y = mid; orientIn.position.y = -mid }
        let pos = position()
        let angle = PlatformFloat(CGFloat(roll) * .pi / 2)
        if !turned && orient.eulerAngles.z != angle { orient.eulerAngles.z = angle }   // a stage made while turned
        if turned {
            // A quarter turn (Mac rotate): the phone turns about its centre while it glides to the new centre.
            SCNTransaction.begin()
            SCNTransaction.animationDuration = EmuModel.rotateTime
            SCNTransaction.animationTimingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            orient.eulerAngles.z = angle
            place.position = pos
            SCNTransaction.commit()
        } else if changed {
            SCNTransaction.begin()
            SCNTransaction.animationDuration = 0.75
            SCNTransaction.animationTimingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            place.position = pos
            SCNTransaction.commit()
        } else if first || place.position.x != pos.x || place.position.y != pos.y || place.position.z != pos.z {
            place.position = pos
        }
    }

    private var roll = 0
    /// Mac keyboard tilt: radians, + tilts to the left (the left edge leans away, the right edge comes forward), about
    /// the screen's vertical, whichever way the phone is turned. Set every frame by the window's key handling, which
    /// eases it.
    func setTilt(_ a: CGFloat) {
        let y = PlatformFloat(-a)
        guard tiltN.eulerAngles.y != y else { return }
        SCNTransaction.begin()
        SCNTransaction.disableActions = true
        tiltN.eulerAngles.y = y
        SCNTransaction.commit()
    }
    private func position() -> SCNVector3 {
        let ppu = target.height / PhoneSpec.current.bodyUnits                   // points per model unit at the body
        let d = size.height / (2 * tan(Phone3DController.fov / 2 * .pi / 180) * ppu) * zoomF
        let x = (target.midX - size.width / 2) / ppu * zoomF
        let y = (size.height / 2 - target.midY) / ppu * zoomF - PhoneSpec.current.bodyMidY
        return SCNVector3(x, y, -d)
    }

    private func startIdle() {
        idle.removeAllActions()
        let a = SCNAction.rotateTo(x: 0, y: 0.28, z: 0, duration: 3.5, usesShortestUnitArc: true); a.timingMode = .easeInEaseOut
        let b = SCNAction.rotateTo(x: 0, y: -0.28, z: 0, duration: 3.5, usesShortestUnitArc: true); b.timingMode = .easeInEaseOut
        idle.runAction(.sequence([.wait(duration: 1.2), .repeatForever(.sequence([a, b]))]))
    }

    private func stopIdle(_ t: TimeInterval = 0.6) {
        idle.removeAllActions()
        let a = SCNAction.rotateTo(x: 0, y: 0, z: 0, duration: t, usesShortestUnitArc: true); a.timingMode = .easeInEaseOut
        idle.runAction(a)
    }

    private func straighten(_ t: TimeInterval) {
        yaw = 0; pitch = 0
        turn.removeAllActions()
        let a = SCNAction.rotateTo(x: 0, y: 0, z: 0, duration: t, usesShortestUnitArc: true); a.timingMode = .easeInEaseOut
        turn.runAction(a)
    }

    // MARK: swipe

    /// Model units per view point at the body (as position()).
    private var unitsPerPoint: CGFloat { target.height > 0 ? bodyUnits / target.height * zoomF : 0.01 }
    /// The laid-out device's body height in model units. Not PhoneSpec.current: that is already the new device when a
    /// swap's update() reads the old scale (swipeScale), and iPad mini (8.4 units against ~5) then landed far off and
    /// glided in a second time.
    private var bodyUnits = PhoneSpec.current.bodyUnits

    /// Moves the row to x (model units), easing out from the finger's speed; then `done` on the main thread.
    private func slideTo(_ x: CGFloat, done: (() -> Void)? = nil) {
        slide.removeAllActions()
        let from = CGFloat(slide.position.x)
        let left = min(1, abs(x - from) / max(pitchUnits, 0.001))
        let a = SCNAction.move(to: SCNVector3(PlatformFloat(x), 0, 0), duration: 0.64 + 0.2 * Double(left))
        // Spring: eases off the finger, a small overshoot (~7%) and settle; exactly 1 at the end.
        a.timingFunction = { t in
            guard t < 1 else { return 1 }
            let w: Float = 11, z: Float = 0.62, wd = w * (1 - z * z).squareRoot(), u = t
            return 1 - exp(-z * w * u) * (cos(wd * u) + z * w / wd * sin(wd * u))
        }
        slide.runAction(a) { if let done { DispatchQueue.main.async(execute: done) } }
    }

    /// The devices either side of the current one, set from SwiftUI each update (empty outside the picker). Each
    /// slot is scaled and offset so that, at the centre, its phone sits exactly where that device's own layout will
    /// put it: the swap at the end of a swipe (update()) is then invisible.
    func setNeighbors(_ list: [Phone3DNeighbor]) {
        let key = list.isEmpty || target.height <= 0 ? [] : list
        // Mac window resize: everything scales together (one points-per-mm for all), so in model units nothing moves
        // but the view's edges: no rebuild. Rebuilding (new clones) at every step of a drag made resizing crawl.
        if PhoneView.tight, !key.isEmpty, key.count == neighborKey.count,
           zip(key, neighborKey).allSatisfy({ $0.offset == $1.offset && $0.model == $1.model }) {
            viewUnits = (PhoneView.tightVisibleWidth?() ?? size.width) * unitsPerPoint
            return
        }
        guard key != neighborKey || (key.isEmpty == false && viewUnits != (PhoneView.tightVisibleWidth?() ?? size.width) * unitsPerPoint) else { return }
        neighborKey = key
        lock.lock(); let old = neighbors; neighbors = []; lock.unlock()
        // Under the scene lock: the render thread may be inside a filter pass on these (carouselFX's fade).
        SCNTransaction.lock()
        old.forEach { $0.fx.filters = nil; $0.slot.removeFromParentNode() }
        SCNTransaction.unlock()
        guard !key.isEmpty else { return }
        viewUnits = (PhoneView.tightVisibleWidth?() ?? size.width) * unitsPerPoint
        curW = target.width * unitsPerPoint
        // Side by side, a small gap between: as one phone fades out at the view's edge the next is already fading in.
        // Each side spaced by the two phones' own widths, so a pair is the same distance apart whichever is current
        // (a swap then moves nothing, iPad mini included).
        let gap = 0.1 * curW
        var spans: [CGFloat] = []
        let unitsA = PhoneSpec.current.bodyUnits, ppu = target.height / unitsA
        var built: [(slot: SCNNode, fx: SCNNode, baseX: CGFloat, w: CGFloat)] = []
        for n in key {
            guard let m = loaded[n.model] ?? load(n.model) else { continue }
            loaded[n.model] = m
            let k = n.target.height * unitsA / (target.height * n.bodyUnits)
            let ox = (n.target.midX - target.midX) / ppu
            let oy = (target.midY - n.target.midY) / ppu + PhoneSpec.current.bodyMidY - k * n.bodyMidY
            let slot = SCNNode(), fx = SCNNode()
            let w = n.target.width * unitsPerPoint
            let baseX = CGFloat(n.offset) * ((curW + w) / 2 + gap)
            spans.append(abs(baseX))
            slot.position = SCNVector3(PlatformFloat(baseX + ox), PlatformFloat(oy), 0)
            slot.scale = SCNVector3(PlatformFloat(k), PlatformFloat(k), PlatformFloat(k))
            slot.isHidden = true
            let c = m.node.clone()
            c.enumerateHierarchy { node, _ in node.categoryBitMask = 4 }   // never hit-tested
            fx.addChildNode(c)
            slot.addChildNode(fx)
            slide.addChildNode(slot)
            built.append((slot, fx, baseX, w))   // its width, in this stage's units
        }
        pitchUnits = spans.isEmpty ? viewUnits : spans.reduce(0, +) / CGFloat(spans.count)
        lock.lock(); neighbors = built; lock.unlock()
    }

    /// Model units per point, read before a swap re-places the stage (recentre converts the row with it).
    var swipeScale: CGFloat { unitsPerPoint }

    private var preloading = Set<String>()
    /// Loads models off the main thread, so a new carousel neighbour (setNeighbors) is already in `loaded`.
    func preload(_ names: [String]) {
        lastPreload = names
        guard !introBusy else { return }   // after the intro (playIntro): loads would stall its first frames
        for n in names where loaded[n] == nil && !preloading.contains(n) {
            preloading.insert(n)
            DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                guard let self else { return }
                let r = self.load(n)
                DispatchQueue.main.async {
                    self.preloading.remove(n)
                    if self.loaded[n] == nil, let r { self.loaded[n] = r }
                }
            }
        }
    }

    /// After a swap: row back at 0, the new phone untilted; sway starts again. A swap sent from a grab (rebaseK) keeps
    /// the row under the finger instead: shifted by k slots and converted from the old device's units (oldUPP).
    func recentre(oldUPP: CGFloat) {
        heading = 0
        if rebaseK != 0 {
            let r = oldUPP > 0 ? unitsPerPoint / oldUPP : 1
            // The slot it came from (the neighbours are still the old device's here).
            let shift = neighbors.first(where: { ($0.baseX > 0 ? 1 : -1) == rebaseK })?.baseX ?? CGFloat(rebaseK) * pitchUnits
            // A wheel step sets the row and swaps in one go: nothing drawn yet, so the presentation is still the old place.
            let at = slide.hasActions ? slide.presentation.position.x : slide.position.x
            let x = (CGFloat(at) + shift) * r
            slide.removeAllActions()
            slide.position.x = PlatformFloat(x)
            slideStart = (slideStart + shift) * r
            rebaseK = 0
            if case .swipe = grab { return }               // caught again: the finger holds the row
            if mode == .picker { slideTo(0) { [weak self] in self?.startIdle() } }
            else { slide.position = SCNVector3Zero }
            return
        }
        rebaseK = 0
        slide.removeAllActions()
        slide.position = SCNVector3Zero
        cur.eulerAngles = SCNVector3Zero; cur.position = SCNVector3Zero; cur.scale = SCNVector3(1, 1, 1)
        if mode == .picker { startIdle() }
    }

    /// Per frame from the row's live offset: phones slide side by side and fade at the view's edges.
    /// The current phone's width in stage units (setNeighbors): where it starts to leave the view (fade).
    private var curW: CGFloat = 0
    private static let fadeMatrix = "CIColorMatrix"
    private func carouselFX() {
        lock.lock(); let nb = neighbors, p = max(viewUnits, 0.001), cw = curW; lock.unlock()
        let sx = CGFloat(slide.presentation.position.x)
        /// A phone leaving the view fades out instead of being cut off at its edge: fully there while all of it is in
        /// view, gone soon after its edge reaches the view's (u: its centre's offset in view widths, w: its width / view).
        /// Alpha through a filter on its image, not node opacity (that draws every part of the model see-through).
        func fade(_ n: SCNNode, _ u: CGFloat, _ w: CGFloat) {
            // Starts just before its edge reaches the view's edge; gone once about a quarter of it would be past.
            let edge = max(0, (1 - w) / 2), u0 = max(0, edge - 0.1 * w), u1 = edge + 0.25 * w
            let t = max(0, min(1, (abs(u) - u0) / max(u1 - u0, 0.001)))
            let a = 1 - t * t * (3 - 2 * t)
            // Never leave a filter on a node that is not drawn: SceneKit's filter pass then reads geometry that was
            // culled and crashed (C3DCullingContextForcePushGeometryRenderableElementsToVisible). All gone: hidden.
            let gone = a <= 0.001
            if n.isHidden != gone { n.isHidden = gone }
            if a >= 0.999 || gone {
                if n.filters?.isEmpty == false { n.filters = nil }
                return
            }
            let f: CIFilter
            if let g = n.filters?.first(where: { $0.name == Phone3DController.fadeMatrix }) { f = g }
            else { guard let g = CIFilter(name: "CIColorMatrix") else { return }; g.name = Phone3DController.fadeMatrix; n.filters = [g]; f = g }
            f.setValue(CIVector(x: 0, y: 0, z: 0, w: a), forKey: "inputAVector")
        }
        fade(cur, sx / p, cw / p)   // slide is 0 outside the picker (layout): fully there
        for n in nb {
            let u = (n.baseX + sx) / p
            let hide = abs(u) > 0.5 + n.w / p / 2 + 0.02   // all of it outside the view
            if hide {
                if n.fx.filters?.isEmpty == false { n.fx.filters = nil }   // see fade
            } else { fade(n.fx, u, n.w / p) }
            if n.slot.isHidden != hide { n.slot.isHidden = hide }
        }
    }

    // MARK: drop-in

    /// First show: the phone starts small, faint and blurred, then springs up to size (a little overshoot and
    /// settle) as it comes into focus. The motion starts only once the phone has been drawn a few times: the first
    /// frames wait on the model load and shader compiles, and an animation started at once would be over by then.
    func dropIn() {
        drop.removeAllActions()
        straighten(0.01)
        drop.position = SCNVector3Zero
        drop.eulerAngles = SCNVector3Zero
        // Fade and blur act on the phone's finished image (node filters): node opacity would draw every part
        // see-through, showing the inside of the model.
        let blur = CIFilter(name: "CIGaussianBlur")
        blur?.setValue(Phone3DController.introBlur, forKey: kCIInputRadiusKey)
        let fade = CIFilter(name: "CIColorMatrix")
        fade?.setValue(CIVector(x: 0, y: 0, z: 0, w: 0), forKey: "inputAVector")
        drop.filters = [blur, fade].compactMap { $0 }
        let s0 = PlatformFloat(Phone3DController.introScale)
        drop.scale = SCNVector3(s0, s0, s0)
        drop.opacity = 1
        introBusy = true
        lock.lock(); introFrames = 4; lock.unlock()
    }
    private static let introScale: CGFloat = 0.42, introBlur: CGFloat = 22
    private var introFrames = 0          // rendered frames still to wait before the intro moves (render thread, lock)
    private var introBusy = false        // intro set up or playing: background preloads wait (main)
    private var lastPreload: [String] = []
    /// Carousel: the slot (-1/0/+1) the row is heading to, as soon as it changes (drag past half, throw, roll back).
    var onHeading: ((Int) -> Void)?
    private var heading = 0
    private func setHeading(_ k: Int) {
        guard k != heading else { return }
        heading = k
        onHeading?(k)
    }
    /// Called on the main thread when the intro has played (Stage3DView slides the picker panel up then).
    var onIntroDone: (() -> Void)?

    private func playIntro() {
        let s0 = Phone3DController.introScale, dur: CGFloat = 1.7
        let zoom = SCNAction.customAction(duration: TimeInterval(dur)) { n, t in
            // Underdamped spring from s0 to 1: ~9% overshoot, a small second dip, settled by the end.
            let w: CGFloat = 8.5, z: CGFloat = 0.5, wd = w * sqrt(1 - z * z)
            let k = t >= dur ? 1 : 1 - (1 - s0) * exp(-z * w * t) * (cos(wd * t) + z * w / wd * sin(wd * t))
            n.scale = SCNVector3(PlatformFloat(k), PlatformFloat(k), PlatformFloat(k))
            // Fade in over 0.45 s, focus over 0.9 s; then the filters go (no cost once sharp).
            let a = min(1, t / 0.45)
            let f = min(1, t / 0.9), r = Phone3DController.introBlur * pow(1 - f, 2)
            guard let fl = n.filters, !fl.isEmpty else { return }
            if r > 0.05 || a < 1 {
                for c in fl {
                    if c.name == "CIGaussianBlur" { c.setValue(r, forKey: kCIInputRadiusKey) }
                    else { c.setValue(CIVector(x: 0, y: 0, z: 0, w: a), forKey: "inputAVector") }
                }
            } else { n.filters = nil }
        }
        drop.runAction(zoom) { [weak self] in
            DispatchQueue.main.async {
                guard let self else { return }
                self.settle()
                self.introBusy = false
                self.preload(self.lastPreload)
            }
        }
        // The picker panel slides up halfway through, while the phone is still settling.
        DispatchQueue.main.asyncAfter(deadline: .now() + TimeInterval(dur) / 2) { [weak self] in self?.onIntroDone?() }
    }

    /// Shown without the intro (the stage came back while the phone runs, e.g. from Adaptive).
    func settle() {
        drop.removeAllActions()
        drop.position = SCNVector3Zero
        drop.eulerAngles = SCNVector3Zero
        drop.scale = SCNVector3(1, 1, 1)
        drop.opacity = 1
        drop.filters = nil
        lock.lock(); introFrames = 0; lock.unlock()
        introBusy = false
    }

    /// Free: face front at the default size.
    func reset() {
        guard mode == .free || mode == .restore else { return }
        straighten(0.45)
        zoomF = 1
        SCNTransaction.begin()
        SCNTransaction.animationDuration = 0.45
        place.position = position()
        SCNTransaction.commit()
    }

    // MARK: screen

    /// Puts an image (or colour) on the display: the LCD shader's texture.
    private func show(_ contents: Any) {
        guard let display else { return }
        let px = PhoneSpec.current.screenPx
#if os(macOS)
        display.setValue(NSValue(point: CGPoint(x: px.width, y: px.height)), forKey: "lcdPx")
#else
        display.setValue(NSValue(cgPoint: CGPoint(x: px.width, y: px.height)), forKey: "lcdPx")
#endif
        // Always an image: a colour here binds as a 1x1 texture, and the off screen showed one giant "pixel".
        var c = contents
        if !(c is CGImage) && !(c is MTLTexture) { c = Phone3DController.blackImage(px) as Any }
        (display.value(forKey: "lcdTex") as? SCNMaterialProperty)?.contents = c
    }
    private static var black: CGImage?
    private static func blackImage(_ px: CGSize) -> CGImage? {
        if let b = black, b.width == Int(px.width), b.height == Int(px.height) { return b }
        let ctx = CGContext(data: nil, width: Int(px.width), height: Int(px.height), bitsPerComponent: 8, bytesPerRow: 0,
                            space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
        // Fill it: an untouched context's image can fail to upload as a texture on iOS (lcdTex unbound -> white).
        ctx?.setFillColor(CGColor(colorSpace: CGColorSpaceCreateDeviceRGB(), components: [0, 0, 0, 1])!)
        ctx?.fill(CGRect(origin: .zero, size: px))
        black = ctx?.makeImage()
        return black
    }

    // LCD shader on the display: crisp pixels (box-filtered nearest), the panel's RGB vertical-stripe subpixels and the
    // black matrix between pixel rows, box-filtered over each screen pixel. The rows fade in once an LCD pixel spans
    // ~2 screen pixels (real size on a phone), the stripes once a subpixel does (zoomed in); smaller, the image is plain.
    // Subpixel grid = the device's screen (lcdPx); pixel snapping = the texture's (the restore art is drawn at 640 wide).
    static let lcdGeometry = """
#pragma varyings
float2 lcdUV;
#pragma body
out.lcdUV = _geometry.texcoords[0];
"""
    static let lcdSurface = """
#pragma arguments
texture2d<float, access::sample> lcdTex;
float2 lcdPx;
#pragma body
constexpr sampler lcdSmp(coord::normalized, filter::linear, address::clamp_to_edge);
float2 ts = max(float2(lcdTex.get_width(), lcdTex.get_height()), float2(1.0));
float2 t = in.lcdUV * ts;
float2 tw = max(fwidth(t), float2(1e-4));
float2 q = floor(t) + 0.5 + clamp((fract(t) - 0.5) / tw, -0.5, 0.5);
// Unbound lcdTex reads as SceneKit's tiny white placeholder: never a real frame (>= 320 px), so the screen stays off (black).
float3 c = ts.x >= 64.0 ? lcdTex.sample(lcdSmp, q / ts).rgb : float3(0.0);
float2 p = in.lcdUV * lcdPx;
float2 w = max(fwidth(p), float2(1e-4));
float x0 = p.x - w.x * 0.5, x1 = p.x + w.x * 0.5, y0 = p.y - w.y * 0.5, y1 = p.y + w.y * 0.5;
const float gx = 0.03, gy = 0.08, L = 1.0 / 3.0 - 2.0 * gx;
float3 m;
for (int i = 0; i < 3; i++) {
    float a = i / 3.0 + gx, b = a + L;
    float c1 = floor(x1) * L + clamp(fract(x1), a, b) - a;
    float c0 = floor(x0) * L + clamp(fract(x0), a, b) - a;
    m[i] = min((c1 - c0) / (w.x * L), 1.5);
}
float r1 = floor(y1) * (1.0 - 2.0 * gy) + clamp(fract(y1), gy, 1.0 - gy) - gy;
float r0 = floor(y0) * (1.0 - 2.0 * gy) + clamp(fract(y0), gy, 1.0 - gy) - gy;
float mv = (r1 - r0) / (w.y * (1.0 - 2.0 * gy));
// Fade in what the screen can show: the black-matrix rows once a pixel spans > ~2 screen pixels, the RGB stripes once a
// subpixel does (finer, they only alias into moire).
float ks = 1.0 - smoothstep(0.12, 0.22, w.x), kr = 1.0 - smoothstep(0.3, 0.55, w.y);
_surface.diffuse = float4(saturate(c * mix(float3(1.0), m, ks) * mix(1.0, mv, kr)), 1.0);   // saturate: NaN -> 0, min(NaN, 1) = 1
"""

    func setScreen(live: Bool, boot: Bool, restore: Double?) {
        lock.lock(); _live = live; _boot = boot; _restore = restore; lock.unlock()
    }

    // PURPLISH_3D_STATS=1 (purplish.env): 3D frame pacing in run.log every 5 s.
    private static let stats = ProcessInfo.processInfo.environment["PURPLISH_3D_STATS"] == "1"
    private var stLast = 0.0, stStart = 0.0, stN = 0, stSlow = 0, stWorst = 0.0, stCPU = 0.0
    var stUpdates = 0   // updateUIView calls (main thread; read racily for the stats line only)
    func renderer(_ renderer: SCNSceneRenderer, willRenderScene scene: SCNScene, atTime time: TimeInterval) {
        if Self.stats { stCPUStart = CACurrentMediaTime() }
    }
    private var stCPUStart = 0.0
    func renderer(_ renderer: SCNSceneRenderer, didRenderScene scene: SCNScene, atTime time: TimeInterval) {
        guard Self.stats else { return }
        let now = CACurrentMediaTime()
        stCPU += now - stCPUStart
        if stLast > 0 {
            let d = now - stLast
            stN += 1; stWorst = max(stWorst, d); if d > 0.025 { stSlow += 1 }
        } else { stStart = now }
        stLast = now
        if now - stStart >= 5, stN > 0 {
            let line = String(format: "[3d] %.1f fps, %d/%d frames > 25 ms, worst %.1f ms, encode %.2f ms/frame, %d SwiftUI updates\n",
                              Double(stN) / (now - stStart), stSlow, stN, stWorst * 1000, stCPU * 1000 / Double(stN), stUpdates)
            stUpdates = 0
            FileHandle.standardError.write(line.data(using: .utf8)!)
            stStart = now; stN = 0; stSlow = 0; stWorst = 0; stCPU = 0
        }
    }

    func renderer(_ renderer: SCNSceneRenderer, updateAtTime time: TimeInterval) {
        carouselFX()
        lock.lock()
        let go = introFrames == 1
        if introFrames > 0 { introFrames -= 1 }
        lock.unlock()
        if go { DispatchQueue.main.async { [weak self] in self?.playIntro() } }
        guard let display else { return }
        lock.lock(); let live = _live, boot = _boot, restore = _restore; lock.unlock()
        if let p = restore {
            let q = (max(0, min(1, p)) * 400).rounded() / 400          // redraw in 0.25% steps
            if q != shownRestore, let img = Phone3DController.restoreImage(q) {
                show(img)
                shownRestore = q
                shownBoot = nil
            }
            return
        }
        shownRestore = -1
        if !live && wasLive { blankRing() }   // iOS went off: no material may keep showing its last frame
        wasLive = live
        if live, liveTexture(renderer.device) {
            shownBoot = nil
        } else if live, let img = backend.frameImage() {
            frameW = img.width; frameH = img.height
            show(img)
            shownBoot = nil
        } else if !live, shownBoot != boot || reshow > 0 {
            if shownBoot == boot { reshow -= 1 }
            show(boot ? Phone3DController.restoreImage(nil) ?? PlatformColor.black : PlatformColor.black)
            shownBoot = boot
            frameSerial = 0
        }
    }

    // Live screen, low latency: the guest frame is copied straight into one of three Metal textures on the render
    // thread, just before the frame that shows it, and only when a new one was presented. The CGImage path copied
    // the whole frame twice and had SceneKit upload a new texture on every rendered frame. Three, so the copy never
    // writes a texture the GPU may still be reading.
    private var ring: [MTLTexture] = []
    private var ringI = 0
    private var frameSerial: UInt64 = 0      // frame counter of the last copy (0: copy the next one whatever it is)
    private var ringFailed = false
    private var wasLive = false

    /// iOS stopped (off, restarting): the ring textures are cleared, so any display material still bound to one (a
    /// cached model, a carousel clone sharing its material) shows black, not the last frame (the power-off spinner);
    /// the current display gets the off screen again.
    private func blankRing() {
        if let t = ring.first {
            let zero = [UInt8](repeating: 0, count: t.width * t.height * 4)
            for r in ring {
                r.replace(region: MTLRegionMake2D(0, 0, r.width, r.height), mipmapLevel: 0, withBytes: zero, bytesPerRow: r.width * 4)
            }
        }
        frameSerial = 0
        shownBoot = nil
    }

    /// true when the live screen is on the texture path (shown, or unchanged since the last copy).
    private func liveTexture(_ dev: MTLDevice?) -> Bool {
        guard !ringFailed, let dev, let sz = backend.frameSize() else { return false }
        let w = Int(sz.width), h = Int(sz.height)
        if ring.first?.width != w || ring.first?.height != h {
            // sRGB, as the CGImage path (sRGB colour space): the shader then reads the same linear values.
            let d = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm_srgb, width: w, height: h, mipmapped: false)
            d.usage = .shaderRead
#if os(macOS)
            d.storageMode = dev.hasUnifiedMemory ? .shared : .managed
#else
            d.storageMode = .shared
#endif
            ring = (0..<3).compactMap { _ in dev.makeTexture(descriptor: d) }
            frameSerial = 0
            if ring.count < 3 { ring = []; ringFailed = true; return false }
        }
        let next = (ringI + 1) % ring.count
        if backend.frameToTexture(ring[next], serial: &frameSerial) {
            ringI = next
            frameW = w; frameH = h
            show(ring[next])
        }
        return frameSerial != 0
    }

    /// The restore screen as iOS draws it: the Apple logo (boot image) and under it a rounded bar, an outline that
    /// fills from the left. 640 x 960; bar 352 x 26, its top 97 px under the logo (y = 580; measured on a real restore).
    /// Taller screens (iPhone 5, 640 x 1136): the same, centred. p nil = the boot logo alone.
    /// iOS 7+ (PhoneSpec.flatBoot): the flat logo and iOS 7's bar, a 378 x 6 dark grey track at y 592 with a white
    /// fill, round ends (measured on the frame iOS 7.1.2 draws itself: 1136 tall it sits 88 px lower, i.e. centred).
    private static let bootCG: CGImage? = PhoneView.bootImage(flat: false).flatMap(cg)
    private static let bootFlatCG: CGImage? = PhoneView.bootImage(flat: true).flatMap(cg)
    static func restoreImage(_ p: Double?) -> CGImage? {
        let flat = PhoneSpec.flatBoot
        // Drawn at 2 px per point, the 640x960 picture (320x480 pt) in the middle: a 320x480 screen (iPhone 3GS) gets
        // it at 640x960, scaled down when shown; the iPad mini (768x1024 at scale 1) gets 1536x2048 with the logo and bar
        // at the same point size as on a phone, as iOS draws them there.
        let px = PhoneSpec.current.screenPx
        let k: CGFloat = px.width == 640 ? 1 : 2
        let w = Int(px.width * k), h = Int(px.height * k)
        let dx = CGFloat(w - 640) / 2, dy = CGFloat(h - 960) / 2
        guard let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0,
                                  space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
        ctx.setFillColor(CGColor(gray: 0, alpha: 1))
        ctx.fill(CGRect(x: 0, y: 0, width: w, height: h))
        if let b = flat ? bootFlatCG ?? bootCG : bootCG { ctx.draw(b, in: CGRect(x: dx, y: dy, width: 640, height: 960)) }
        guard let p else { return ctx.makeImage() }
        if flat {
            // CG is y-up: top 592 from the top is 960 - 592 - 6 from the bottom.
            let bar = CGRect(x: dx + 131, y: CGFloat(h) - dy - 592 - 6, width: 378, height: 6)
            let round = CGPath(roundedRect: bar, cornerWidth: 3, cornerHeight: 3, transform: nil)
            ctx.addPath(round)
            // Device RGB values, as iOS writes them (a gray CGColor is colour-matched: 77 came out 96).
            let rgb = ctx.colorSpace ?? CGColorSpaceCreateDeviceRGB()
            ctx.setFillColor(CGColor(colorSpace: rgb, components: [77.0 / 255, 77.0 / 255, 77.0 / 255, 1])!)
            ctx.fillPath()
            if p > 0 {
                // The fill is a rounded bar of its own, never narrower than its height (iOS shows a dot at 0%+).
                let fw = max(bar.height, bar.width * CGFloat(min(p, 1)))
                ctx.addPath(CGPath(roundedRect: CGRect(x: bar.minX, y: bar.minY, width: fw, height: bar.height),
                                   cornerWidth: 3, cornerHeight: 3, transform: nil))
                ctx.setFillColor(CGColor(colorSpace: rgb, components: [1, 1, 1, 1])!)
                ctx.fillPath()
            }
            return ctx.makeImage()
        }
        // CG is y-up: the bar's top at 580 from the top is 960 - 580 - 26 from the bottom.
        // iPad mini: the same bar, 72 pt in from each side (measured on its restore screen: x 72-695 of 768).
        let pad = px.width == 768
        let bar = CGRect(x: pad ? 144 : dx + 144, y: CGFloat(h) - dy - 580 - 26, width: pad ? CGFloat(w) - 288 : 352, height: 26)
        let grey = CGColor(gray: 0.71, alpha: 1)
        let lw: CGFloat = 3.5
        let outline = bar.insetBy(dx: lw / 2, dy: lw / 2)
        ctx.setStrokeColor(grey)
        ctx.setLineWidth(lw)
        ctx.addPath(CGPath(roundedRect: outline, cornerWidth: outline.height / 2, cornerHeight: outline.height / 2, transform: nil))
        ctx.strokePath()
        if p > 0 {
            // The fill runs the whole bar, caps included, clipped to the bar's shape: it fills into the left curve
            // at the start and follows the right curve at the end; full at 100%.
            let fill = CGRect(x: bar.minX, y: bar.minY, width: bar.width * CGFloat(min(p, 1)), height: bar.height)
            ctx.saveGState()
            ctx.addPath(CGPath(roundedRect: bar, cornerWidth: bar.height / 2, cornerHeight: bar.height / 2, transform: nil))
            ctx.clip()
            ctx.setFillColor(grey)
            ctx.fill(fill)
            ctx.restoreGState()
        }
        return ctx.makeImage()
    }

    private static func cg(_ i: PlatformImage) -> CGImage? {
#if os(macOS)
        return i.cgImage(forProposedRect: nil, context: nil, hints: nil)
#else
        return i.cgImage
#endif
    }

    // MARK: input (view points; y grows downward in `q` for both platforms, see Phone3DSCNView)

    private var turnable: Bool { mode == .free || (mode == .restore && !PhoneView.tight) }   // Mac window: no room to turn

    /// taps: click/tap count. A double tap resets the view only off the screen and buttons, so Home double-presses
    /// (app switcher) and quick screen taps still reach iOS.
    /// id: the guest finger for a screen touch (UITouch pointer on iOS, 0 for the mouse).
    func down(_ view: SCNView, hit p: CGPoint, at q: CGPoint, taps: Int = 1, id: UInt64 = 0) {
        last = q
        let hits = view.hitTest(p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue,
                                             .categoryBitMask: 1, .ignoreHiddenNodes: true])
        let name = hits.first?.node.name ?? ""
        let up = mode == .real || mode == .free      // the phone only works once it is shown
        switch name {
        case "display" where up:
            grab = .screen
#if os(macOS)
            // Option-drag: two fingers, mirrored around the centre (pinch); Option+Shift-drag: side by side (pan), as
            // the 2D screen view (native/host/display_macapp.mm).
            let mods = NSEvent.modifierFlags
            second = mods.contains(.option) ? (pan: mods.contains(.shift), dx: 0) : nil
#endif
            touch(0, hits[0], id: id)
        case "home_button" where up: press(.home)
        case "lock_button" where up: press(.power)
        case "volume_up" where up: press(.volUp)
        case "volume_down" where up: press(.volDown)
        default:
            if up, let t = edgeTouch(view, p, phase: 0, id: id, band: true) {
                grab = .screen                      // just above/below the screen: an edge swipe (Control Center)
                sendScreen([t])
            }
            else if up, let b = nearKey(view, p) { press(b) }
            else if taps == 2 && (mode == .free || mode == .restore) { reset(); grab = .none }
            else if mode == .picker && onSwipe != nil { beginSwipe(at: q.x) }
            else if turnable { grab = .turn; turn.removeAllActions() }
            else { grab = .none }
        }
    }

    func moved(_ view: SCNView, hit p: CGPoint, at q: CGPoint, id: UInt64 = 0) {
        switch grab {
        case .turn where turnable:
            yaw += (q.x - last.x) * 0.01
            pitch = max(-1.3, min(1.3, pitch + (q.y - last.y) * 0.01))
            turn.eulerAngles = SCNVector3(pitch, yaw, 0)
        case .swipe:
            let x = slideStart + (q.x - swipeX) * unitsPerPoint
            slide.position.x = PlatformFloat(max(-1.15 * pitchUnits, min(1.15 * pitchUnits, x)))
            if rebaseK == 0 { setHeading(max(-1, min(1, Int((-x / max(pitchUnits, 0.001)).rounded())))) }
            let now = CACurrentMediaTime(), dt = now - lastT
            if dt > 0 { swipeV = swipeV * 0.4 + (q.x - last.x) / CGFloat(dt) * 0.6 }
            lastT = now
        case .screen:
            if let h = view.hitTest(p, options: screenHitOptions)
                .first(where: { $0.node.name == "display" }) { touch(1, h, id: id) }
            else if let t = edgeTouch(view, p, phase: 1, id: id, band: false) { sendScreen([t]) }
        default: break
        }
        last = q
    }

    func up(_ view: SCNView, hit p: CGPoint, id: UInt64 = 0) {
        switch grab {
        case .screen:
            if let h = view.hitTest(p, options: screenHitOptions)
                .first(where: { $0.node.name == "display" }) { touch(2, h, id: id) }
            else { let l = lastTouch[id] ?? (0, 0); sendScreen([ScreenTouch(id: id, phase: 2, x: l.x, y: l.y)]) }
            lastTouch[id] = nil
        case .button(let b):
            backend.button(b, down: false)
            move(b, down: false)
        case .swipe:
            // Throw: where the row would coast to decides the slot (-1 / 0 / +1 device).
            let x = CGFloat(slide.position.x) + (CACurrentMediaTime() - lastT < 0.1 ? swipeV * 0.18 * unitsPerPoint : 0)
            let k = max(-1, min(1, Int((-x / max(pitchUnits, 0.001)).rounded())))
            if k != 0, let go = onSwipe, !neighbors.isEmpty, rebaseK == 0 {
                // Pick the device now, on release, not when the glide ends: a tap on Start right after a quick swipe
                // must already boot the new one. update() swaps the model in and recentre() re-bases the row and
                // plays the glide from where it is.
                setHeading(k)
                rebaseK = k
                if !go(k) {   // refused: roll back
                    rebaseK = 0
                    setHeading(0)
                    slideTo(0) { [weak self] in self?.startIdle() }
                }
            } else {
                if rebaseK == 0 { setHeading(0) }
                slideTo(0) { [weak self] in self?.startIdle() }
            }
        default: break
        }
        grab = .none
    }

    /// Picker: a sideways drag of the carousel starts (mouse on the model, or two fingers on a trackpad).
    private func beginSwipe(at x: CGFloat) {
        grab = .swipe; swipeX = x; swipeV = 0; lastT = CACurrentMediaTime()
        last = CGPoint(x: x, y: 0)
        slideStart = CGFloat(slide.presentation.position.x)
        slide.removeAllActions()
        slide.position.x = PlatformFloat(slideStart)
        stopIdle(0.2)   // neighbours have no sway: the centre phone must be straight before a swap
    }

#if os(macOS)
    // Picker on a trackpad: a two-finger sideways scroll moves the carousel like a drag (the fingers' way, whatever
    // the scroll direction setting); a mouse wheel notch steps one device. Elsewhere it zooms Free.
    private var scrollX: CGFloat = 0
    private var scrollState = 0   // 0 deciding, 1 swiping, 2 not ours (vertical)
    private var wheelT: CFTimeInterval = 0
    func scroll(_ view: SCNView, _ e: NSEvent) {
        guard mode == .picker, onSwipe != nil else {
            if mode == .free { zoom(1 - e.scrollingDeltaY * (e.hasPreciseScrollingDeltas ? 0.004 : 0.04)) }
            return
        }
        if !e.momentumPhase.isEmpty { return }   // the coast after lifting: the throw is already decided
        if e.hasPreciseScrollingDeltas && !(e.phase.isEmpty && e.momentumPhase.isEmpty) {   // no phases: a step, as a wheel
            let dx = e.isDirectionInvertedFromDevice ? e.scrollingDeltaX : -e.scrollingDeltaX, dy = e.scrollingDeltaY
            if e.phase == .began { scrollState = 0; scrollX = 0 }
            if e.phase == .changed || e.phase == .began {
                if scrollState == 0 {
                    if abs(dx) > abs(dy) && abs(dx) > 0.5 { beginSwipe(at: 0); scrollState = 1 }
                    else if abs(dy) > abs(dx) { scrollState = 2 }
                }
                if scrollState == 1, case .swipe = grab {
                    scrollX += dx
                    moved(view, hit: .zero, at: CGPoint(x: scrollX, y: 0))
                }
            }
            if e.phase == .ended || e.phase == .cancelled {
                if scrollState == 1, case .swipe = grab { up(view, hit: .zero) }
                scrollState = 0
            }
        } else {
            let d = e.scrollingDeltaX != 0 ? -e.scrollingDeltaX : -e.scrollingDeltaY
            let now = CACurrentMediaTime()
            guard d != 0, now - wheelT > 0.35, unitsPerPoint > 0 else { return }
            wheelT = now
            // Past half a slot and let go: the glide to the next device.
            beginSwipe(at: 0)
            moved(view, hit: .zero, at: CGPoint(x: (d > 0 ? 0.6 : -0.6) * pitchUnits / unitsPerPoint, y: 0))
            lastT = 0   // no throw
            up(view, hit: .zero)
        }
    }
#endif

    func zoom(_ by: CGFloat) {
        guard mode == .free || mode == .restore else { return }
        zoomF = max(0.45, min(2.5, zoomF * by))
        place.position = position()
    }

    /// The display is grabbed: the first finger went down on it (iOS: more fingers then join through screen()).
    var onScreen: Bool { if case .screen = grab { return true }; return false }
    /// The first finger lifted inside screen(), which already sent its end.
    func screenDone() { grab = .none }

    /// Fingers on the display (iOS multitouch): phase 0 began, 1 moved, 2 ended, all of one UIKit event in one guest
    /// frame. A finger off the display keeps its last point (ended) or is skipped (moved).
    func screen(_ view: SCNView, _ fs: [(id: UInt64, p: CGPoint, phase: Int)]) {
        var out: [ScreenTouch] = []
        for f in fs {
            if let h = view.hitTest(f.p, options: [.searchMode: SCNHitTestSearchMode.closest.rawValue, .categoryBitMask: 1])
                .first(where: { $0.node.name == "display" }) {
                out.append(screenTouch(f.phase, h, id: f.id))
            } else if f.phase == 1, let t = edgeTouch(view, f.p, phase: 1, id: f.id, band: false) {
                out.append(t)
            } else if f.phase == 2, let l = lastTouch[f.id] {
                out.append(ScreenTouch(id: f.id, phase: 2, x: l.x, y: l.y))
            }
            if f.phase == 2 { lastTouch[f.id] = nil }
        }
        if !out.isEmpty { backend.touches(out) }
    }

    private var lastTouch: [UInt64: (x: Int, y: Int)] = [:]
    private func touch(_ phase: Int, _ h: SCNHitTestResult, id: UInt64) {
        sendScreen([screenTouch(phase, h, id: id)])
    }
#if os(macOS)
    /// Option-drag on the display: the second finger (id 1) follows the mouse finger (id 0). dx: pan offset, fixed at
    /// the press (a quarter screen to the side, the other side near the right edge).
    private var second: (pan: Bool, dx: Int)?
#endif
    private func sendScreen(_ ts: [ScreenTouch]) {
#if os(macOS)
        if var s = second, frameW > 0, frameH > 0 {
            var out = ts
            for t in ts where t.id == 0 {
                if t.phase == 0 { s.dx = max(1, frameW / 4) * (t.x + frameW / 4 >= frameW ? -1 : 1); second = s }
                let x1 = s.pan ? t.x + s.dx : frameW - 1 - t.x, y1 = s.pan ? t.y : frameH - 1 - t.y
                out.append(ScreenTouch(id: 1, phase: t.phase, x: max(0, min(frameW - 1, x1)), y: max(0, min(frameH - 1, y1))))
                if t.phase == 2 { second = nil }
            }
            backend.touches(out)
            return
        }
#endif
        backend.touches(ts)
    }
    private func screenTouch(_ phase: Int, _ h: SCNHitTestResult, id: UInt64) -> ScreenTouch {
        let uv = h.textureCoordinates(withMappingChannel: 0)
        let x = max(0, min(frameW - 1, Int(uv.x * CGFloat(frameW))))
        let y = max(0, min(frameH - 1, Int(uv.y * CGFloat(frameH))))
        lastTouch[id] = (x, y)
        return ScreenTouch(id: id, phase: phase, x: x, y: y)
    }

    /// Edge swipes: iOS opens Control Center (bottom) and Notification Center (top) only for a touch that starts at the
    /// screen's edge, which a finger can hardly hit on the glass. A touch that starts in a band just above or below
    /// the display (band: true; 6% of the screen height, at most 32 pt, short of the home button) goes down at the
    /// nearest edge pixel. While the display is held, a finger off it (band: false) keeps moving, clamped to the edge.
    /// Mapped through the display's projected box: exact face-on (Real Size), close enough when turned.
    private func edgeTouch(_ view: SCNView, _ p: CGPoint, phase: Int, id: UInt64, band: Bool) -> ScreenTouch? {
        guard frameW > 0, frameH > 0, let ph = phone, let d = geometryNode(ph, "display") else { return nil }
        let n = d.presentation
        let (a, c) = n.boundingBox
        var lo = CGPoint(x: CGFloat.infinity, y: .infinity), hi = CGPoint(x: -CGFloat.infinity, y: -.infinity)
        for i in 0..<8 {
            let l = SCNVector3(i & 1 == 0 ? a.x : c.x, i & 2 == 0 ? a.y : c.y, i & 4 == 0 ? a.z : c.z)
            let s = view.projectPoint(n.convertPosition(l, to: nil))
            lo.x = min(lo.x, CGFloat(s.x)); lo.y = min(lo.y, CGFloat(s.y))
            hi.x = max(hi.x, CGFloat(s.x)); hi.y = max(hi.y, CGFloat(s.y))
        }
        let r = CGRect(x: lo.x, y: lo.y, width: hi.x - lo.x, height: hi.y - lo.y)
        guard r.width > 1, r.height > 1 else { return nil }
        if band {
            let pad = min(32, r.height * 0.06)
            let above = p.y < r.minY && p.y >= r.minY - pad, below = p.y > r.maxY && p.y <= r.maxY + pad
            guard (above || below), p.x >= r.minX, p.x <= r.maxX else { return nil }
        }
        // Projected y grows downward on iOS like the touch point; macOS views are y-up, so flip there.
#if os(macOS)
        let fy = (r.maxY - p.y) / r.height
#else
        let fy = (p.y - r.minY) / r.height
#endif
        let x = max(0, min(frameW - 1, Int((p.x - r.minX) / r.width * CGFloat(frameW))))
        let y = max(0, min(frameH - 1, Int(fy * CGFloat(frameH))))
        lastTouch[id] = (x, y)
        return ScreenTouch(id: id, phase: phase, x: x, y: y)
    }

    /// Buttons are a few mm at real size (side keys show as a sliver edge-on): a touch that misses every part but lands
    /// within `keyPad` points of a button's on-screen box presses it. Nearest box wins. The display is hit first, so
    /// screen touches never get here.
    private static let keyPad: CGFloat = 18
    private func nearKey(_ view: SCNView, _ p: CGPoint) -> HWButton? {
        var best: (b: HWButton, d: CGFloat)?
        for (b, k) in keys {
            let n = k.node.presentation
            let (a, c) = n.boundingBox
            var lo = CGPoint(x: CGFloat.infinity, y: .infinity), hi = CGPoint(x: -CGFloat.infinity, y: -.infinity)
            for i in 0..<8 {
                let l = SCNVector3(i & 1 == 0 ? a.x : c.x, i & 2 == 0 ? a.y : c.y, i & 4 == 0 ? a.z : c.z)
                let s = view.projectPoint(n.convertPosition(l, to: nil))
                lo.x = min(lo.x, CGFloat(s.x)); lo.y = min(lo.y, CGFloat(s.y))
                hi.x = max(hi.x, CGFloat(s.x)); hi.y = max(hi.y, CGFloat(s.y))
            }
            let dx = max(lo.x - p.x, 0, p.x - hi.x), dy = max(lo.y - p.y, 0, p.y - hi.y)
            let d = (dx * dx + dy * dy).squareRoot()
            // The home button faces the user and is big enough to hit: only a little slop, or it eats the bezel.
            if d <= (b == .home ? 3 : Self.keyPad), d < (best?.d ?? .infinity) { best = (b, d) }
        }
        return best?.b
    }

    private func press(_ b: HWButton) {
        var b = b
#if os(macOS)
        if b == .home && NSEvent.modifierFlags.contains(.option) { b = .homePress }   // a press with no finger (Touch ID)
#endif
        grab = .button(b)
        Haptic.light()
        backend.button(b, down: true)
        move(b, down: true)
    }

    private func move(_ b: HWButton, down: Bool) {
        guard let k = keys[b == .homePress ? .home : b] else { return }
        k.node.removeAction(forKey: "key")
        let a = SCNAction.move(to: down ? k.down : k.rest, duration: down ? 0.05 : 0.12)
        a.timingMode = down ? .easeIn : .easeOut
        k.node.runAction(a, forKey: "key")
    }
}

#if os(macOS)
typealias PlatformColor = NSColor
typealias PlatformFloat = CGFloat   // SCNVector3 component

final class Phone3DSCNView: SCNView {
    var active = true   // setActive: false while hidden under Adaptive
    /// Mac device window: no backdrop. The layer is made late, so it is set again once the view is in a window.
    var clear = false { didSet { seeThrough() } }
    private func seeThrough() {
        guard clear else { return }
        backgroundColor = .clear
        wantsLayer = true
        layer?.isOpaque = false
        layer?.backgroundColor = .clear
    }
    /// The window is about to change size at once around a phone that stays put (top centre, picker <-> running):
    /// until the next frame is drawn, keep the last one where it was instead of stretching it. Only then: in a live
    /// resize the stretched old frame is what scales the phone with the window until SceneKit draws the next.
    func holdForResize() {
        layerContentsPlacement = .top
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.2) { [weak self] in self?.layerContentsPlacement = .scaleAxesIndependently }
    }
    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow(); seeThrough()
        if clear, window != nil { Phone3DSCNView.stage = self }
    }
    /// The see-through window's stage (apprt/mac StageWindowController: clicks pass through where no phone is).
    static weak var stage: Phone3DSCNView?
    /// Window point (AppKit, window coordinates) on the shown phone.
    func phone(at windowPoint: CGPoint) -> Bool {
        let p = convert(windowPoint, from: nil)
        guard bounds.contains(p) else { return false }
        return !hitTest(p, options: [.categoryBitMask: 1, .searchMode: SCNHitTestSearchMode.any.rawValue]).isEmpty
    }
    weak var ctl: Phone3DController?
    override var acceptsFirstResponder: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    /// View point (AppKit, y up) for hit tests, and the same flipped (y down) for drag deltas.
    private func pts(_ e: NSEvent) -> (CGPoint, CGPoint) {
        let p = convert(e.locationInWindow, from: nil)
        return (p, CGPoint(x: p.x, y: bounds.height - p.y))
    }
    override func mouseDown(with e: NSEvent) {
        let (p, q) = pts(e)
        ctl?.down(self, hit: p, at: q, taps: e.clickCount)
        if ctl?.touching == true { TouchCursor.press(true) }
        else if ctl?.swiping == true { NSCursor.closedHand.set() }
        else if ctl?.untouched == true, window?.isMovableByWindowBackground == true {
            if ctl?.grabbable(self, p) == true { NSCursor.closedHand.set() }
            window?.performDrag(with: e)   // returns on release
            pointer(e)
        }
    }
    // Over the lit screen: a fingertip-sized circle cursor instead of the arrow.
    private var tracking: NSTrackingArea?
    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let t = tracking { removeTrackingArea(t) }
        let t = NSTrackingArea(rect: .zero, options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
                               owner: self, userInfo: nil)
        addTrackingArea(t)
        tracking = t
    }
    override func mouseMoved(with e: NSEvent) { pointer(e) }
    override func mouseExited(with e: NSEvent) { NSCursor.arrow.set() }
    private func pointer(_ e: NSEvent) {
        // Over the lit screen: the touch circle. On the body, where a drag moves the phone or the window: an open hand.
        let p = convert(e.locationInWindow, from: nil)
        // Something over the phone here (Settings card, bar): its cursor, not the phone's. Tracking areas still send
        // this view the moves under it.
        if let top = window?.contentView?.hitTest(e.locationInWindow), top !== self, !top.isDescendant(of: self) {
            // A resize edge keeps its own cursor (setting the arrow here on every move flashed it away).
            if !(top is OwnsCursor) { NSCursor.arrow.set() }
            return
        }
        (ctl?.overScreen(self, p) == true ? TouchCursor.current
            : ctl?.overButton(self, p) == true ? NSCursor.pointingHand
            : ctl.map { $0.grabbable(self, p) && window?.isMovableByWindowBackground == true } == true ? NSCursor.openHand
            : NSCursor.arrow).set()
    }
    override func mouseDragged(with e: NSEvent) {
        let (p, q) = pts(e); ctl?.moved(self, hit: p, at: q)
        if ctl?.touching == true { TouchCursor.current.set() } else if ctl?.swiping == true { NSCursor.closedHand.set() }
    }
    override func mouseUp(with e: NSEvent) {
        let was = ctl?.touching == true
        ctl?.up(self, hit: pts(e).0)
        if was { TouchCursor.press(false, over: ctl?.overScreen(self, pts(e).0) == true) } else { pointer(e) }
    }
    override func scrollWheel(with e: NSEvent) { ctl?.scroll(self, e) }
    override func magnify(with e: NSEvent) { ctl?.zoom(1 - e.magnification) }
}

struct Phone3DScene: NSViewRepresentable {
    let phase: Phase
    let backend: EmulatorBackend
    let mode: StageMode
    let target: CGRect
    let size: CGSize
    let model: String
    let device: String      // DeviceDef.id: two devices can share one model
    let dropToken: Int
    var introDone: (() -> Void)? = nil
    var heading: ((Int) -> Void)? = nil
    let restore: Double?
    let swipe: ((Int) -> Bool)?
    let neighbors: [Phone3DNeighbor]
    var preload: [String] = []   // every device's model: loaded in the background so a swipe never waits on disk
    var active = true            // false: hidden under Adaptive (Stage3DView.active), rendering paused
    var silent = false           // ring/silent switch: models with a mute_switch node show it (iPhone 5 / 5s)
    var clear = false            // Mac device window: no backdrop, the window shows through around the model
    var roll = 0                 // Mac: quarter turns (EmuModel.rotation)
    func makeCoordinator() -> Phone3DController { Phone3DController(backend: backend) }
    func makeNSView(context: Context) -> SCNView {
        let v = Phone3DSCNView(frame: .zero, options: nil)
        configure(v, context.coordinator)
        v.clear = clear
        return v
    }
    func updateNSView(_ v: SCNView, context: Context) { update(context.coordinator, self); setActive(v, active); setRate(v, mode) }
}
#else
typealias PlatformColor = UIColor
typealias PlatformFloat = Float

final class Phone3DSCNView: SCNView, UIGestureRecognizerDelegate {
    var active = true   // setActive: false while hidden under Adaptive
    weak var ctl: Phone3DController?
    private var finger: UITouch?               // first finger: turn, swipe, buttons or the display (Phone3DController.down)
    private var onDisplay = Set<UITouch>()     // every finger on the display, the first included: guest multitouch
    override init(frame: CGRect, options: [String: Any]? = nil) {
        super.init(frame: frame, options: options)
        isMultipleTouchEnabled = true
        let pinch = UIPinchGestureRecognizer(target: self, action: #selector(pinch(_:)))
        pinch.delaysTouchesEnded = false   // else every release (Home double-press) arrives late
        pinch.delegate = self   // gestureRecognizerShouldBegin: never while a finger is on the display
        addGestureRecognizer(pinch)
    }
    required init?(coder: NSCoder) { fatalError() }
    @objc private func pinch(_ g: UIPinchGestureRecognizer) {
        ctl?.zoom(1 / g.scale)
        g.scale = 1
    }
    /// A pinch on the display is iOS's (Maps, Photos): the model only zooms from pinches off it.
    override func gestureRecognizerShouldBegin(_ g: UIGestureRecognizer) -> Bool { onDisplay.isEmpty }
    private static func id(_ f: UITouch) -> UInt64 { UInt64(UInt(bitPattern: Unmanaged.passUnretained(f).toOpaque())) }
    override func touchesBegan(_ t: Set<UITouch>, with e: UIEvent?) {
        var more: [(id: UInt64, p: CGPoint, phase: Int)] = []
        for f in t {
            let p = f.location(in: self)
            if finger == nil && onDisplay.isEmpty {
                finger = f
                ctl?.down(self, hit: p, at: p, taps: f.tapCount, id: Self.id(f))
                if ctl?.onScreen == true { onDisplay.insert(f) }
            } else if !onDisplay.isEmpty {   // another finger while the display is held: one more guest finger
                onDisplay.insert(f)
                more.append((Self.id(f), p, 0))
            }
        }
        if !more.isEmpty { ctl?.screen(self, more) }
    }
    override func touchesMoved(_ t: Set<UITouch>, with e: UIEvent?) {
        let s = t.filter { onDisplay.contains($0) }
        if !s.isEmpty { ctl?.screen(self, s.map { (Self.id($0), $0.location(in: self), 1) }) }
        guard let f = finger, t.contains(f), !onDisplay.contains(f) else { return }
        let p = f.location(in: self)
        ctl?.moved(self, hit: p, at: p)
    }
    override func touchesEnded(_ t: Set<UITouch>, with e: UIEvent?) {
        let s = t.filter { onDisplay.contains($0) }
        if !s.isEmpty {
            ctl?.screen(self, s.map { (Self.id($0), $0.location(in: self), 2) })
            onDisplay.subtract(s)
        }
        guard let f = finger, t.contains(f) else { return }
        if s.contains(f) { ctl?.screenDone() } else { ctl?.up(self, hit: f.location(in: self)) }
        finger = nil
    }
    override func touchesCancelled(_ t: Set<UITouch>, with e: UIEvent?) { touchesEnded(t, with: e) }
}

struct Phone3DScene: UIViewRepresentable {
    let phase: Phase
    let backend: EmulatorBackend
    let mode: StageMode
    let target: CGRect
    let size: CGSize
    let model: String
    let device: String      // DeviceDef.id: two devices can share one model
    let dropToken: Int
    var introDone: (() -> Void)? = nil
    var heading: ((Int) -> Void)? = nil
    let restore: Double?
    let swipe: ((Int) -> Bool)?
    let neighbors: [Phone3DNeighbor]
    var preload: [String] = []   // every device's model: loaded in the background so a swipe never waits on disk
    var active = true            // false: hidden under Adaptive (Stage3DView.active), rendering paused
    var silent = false           // ring/silent switch: models with a mute_switch node show it (iPhone 5 / 5s)
    var clear = false            // Mac device window only
    var roll = 0                 // Mac only (the iPhone host turns itself)
    func makeCoordinator() -> Phone3DController { Phone3DController(backend: backend) }
    func makeUIView(context: Context) -> SCNView {
        let v = Phone3DSCNView(frame: .zero, options: nil)
        configure(v, context.coordinator)
        return v
    }
    func updateUIView(_ v: SCNView, context: Context) {
        context.coordinator.stUpdates += 1   // PURPLISH_3D_STATS: SwiftUI updates per 5 s
        update(context.coordinator, self); setActive(v, active); setRate(v, mode)
        v.isUserInteractionEnabled = active
    }
}
#endif

/// Real Size: the model holds still, so 60 Hz shows every frame of a 60 fps guest at half the SceneKit work. Free and
/// the picker move the model (turn, zoom, sway, carousel) and keep the display's full rate (120 Hz on ProMotion).
private func setRate(_ v: SCNView, _ m: StageMode) {
#if os(iOS)
    let full = UIScreen.main.maximumFramesPerSecond >= 120 ? 120 : 60
#else
    let full = 120
#endif
    // Experimental 120 Hz guest (PURPLISH_VSYNC_HZ): Real Size keeps up with it.
    let guest = getenv("PURPLISH_VSYNC_HZ").flatMap { Int(String(cString: $0)) } ?? 60
    let want = m == .real ? min(full, max(60, guest)) : full
    if v.preferredFramesPerSecond != want { v.preferredFramesPerSecond = want }
}

/// Hidden under Adaptive: stop drawing once the fade-out is over; drawing again at once when it comes back, so the
/// first frame of the fade-in already has the live screen.
private func setActive(_ v: SCNView, _ on: Bool) {
    if on {
        if !v.rendersContinuously { v.rendersContinuously = true; v.isPlaying = true }
    } else if v.rendersContinuously {
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [weak v] in
            guard let v, let p = v as? Phone3DSCNView, !p.active else { return }
            v.rendersContinuously = false; v.isPlaying = false
        }
    }
    (v as? Phone3DSCNView)?.active = on
}

private func configure(_ v: Phone3DSCNView, _ c: Phone3DController) {
    v.ctl = c
    // Before the scene: iOS 16 sets up its render targets when the scene is set and ignored a later change (no AA).
    // 2x MSAA: on high-DPI screens it smooths the edges about as well as 4x, at less GPU work (heat).
    v.antialiasingMode = .multisampling2X
    // A/B switches (purplish.env): PURPLISH_3D_AA=0/2/4, PURPLISH_3D_SCALE=<pixels per point>.
    let env = ProcessInfo.processInfo.environment
    if let a = env["PURPLISH_3D_AA"] { v.antialiasingMode = a == "4" ? .multisampling4X : a == "2" ? .multisampling2X : .none }
#if os(iOS)
    if let sc = env["PURPLISH_3D_SCALE"], let f = Double(sc) { v.contentScaleFactor = CGFloat(f) }
#endif
    v.scene = c.scene
    v.delegate = c
    v.backgroundColor = .black
    v.rendersContinuously = true
#if os(iOS)
    // ProMotion: render at 120 Hz (Info.plist CADisableMinimumFrameDurationOnPhone). A guest frame then waits at most
    // ~8 ms for the next 3D frame instead of ~17, and touches on the model are answered sooner.
    v.preferredFramesPerSecond = UIScreen.main.maximumFramesPerSecond >= 120 ? 120 : 60
#else
    v.preferredFramesPerSecond = 120   // capped by the display
#endif
    v.allowsCameraControl = false
    v.pointOfView = c.cameraNode
}

private func update(_ c: Phone3DController, _ s: Phone3DScene) {
    let fresh = c.modelName.isEmpty
    let switched = !fresh && c.deviceID != s.device   // another device picked in the pager (may share the model)
    c.deviceID = s.device
    if switched {
        // The carousel brought the new device to the centre: swap it in, re-base the row and re-place the stage in
        // one transaction, so nothing on screen moves.
        let oldUPP = c.swipeScale
        SCNTransaction.begin()
        SCNTransaction.disableActions = true
        c.setModel(s.model)
        c.layout(mode: s.mode, target: s.target, size: s.size, roll: s.roll)
        c.recentre(oldUPP: oldUPP)
        c.setNeighbors(s.neighbors)
        SCNTransaction.commit()
    } else {
        c.setModel(s.model)
        c.layout(mode: s.mode, target: s.target, size: s.size, roll: s.roll)
        c.setNeighbors(s.neighbors)
    }
    c.setScreen(live: s.phase == .running, boot: s.phase == .booting, restore: s.restore)
    c.setSilent(s.silent)
    c.onSwipe = s.swipe
    c.preload(s.preload)
    c.onIntroDone = s.introDone
    c.onHeading = s.heading
    if s.dropToken != c.dropToken {          // first sight in the picker: drop in
        c.dropToken = s.dropToken
        c.dropIn()
    } else if fresh && s.mode != .picker {   // came back over a running phone: just be there
        c.settle()
    }
}
