import SwiftUI

/// iOS 11 / iPhone X-style home indicator bar and edge gesture engine for Greenish.
///
/// - Bottom edge swipe up: Home button press (returns to Home Screen / unlocks Lock Screen).
/// - Bottom edge swipe up and hold (~0.22s): App Switcher (double-Home press).
/// - Bottom edge swipe left/right: Quick-switch / App Switcher.
/// - Top-right edge swipe down: Control Center (replaces iOS 8's bottom-up Control Center).
/// - Top-center (Dynamic Island) double-tap: Opens Greenish Settings sheet on iPhone.
struct GestureBarOverlay: View {
    @EnvironmentObject var m: EmuModel
    var safeTop: CGFloat
    var safeBottom: CGFloat

    @State private var dragOffset: CGSize = .zero
    @State private var isDraggingHome = false
    @State private var holdTriggered = false
    @State private var holdTask: DispatchWorkItem?
    @State private var lastDragPos: CGPoint = .zero
    @State private var ccTriggered = false

    private let homeZoneHeight: CGFloat = 38
    private let ccZoneHeight: CGFloat = 64

    var body: some View {
        GeometryReader { g in
            let W = g.size.width
            let H = g.size.height
            let pillW = min(max(W * 0.34, 112), 148)
            let pillH: CGFloat = 5
            let pillBottom: CGFloat = max(8, safeBottom > 0 ? 8 : 8)

            ZStack {
                // 1. Top-right Control Center swipe-down zone (mirrors iOS 11+ on iPhone X / iPhone 17).
                Color.clear
                    .contentShape(Rectangle())
                    .frame(width: W * 0.36, height: max(ccZoneHeight, safeTop))
                    .position(x: W - (W * 0.18), y: max(ccZoneHeight, safeTop) / 2)
                    .gesture(
                        DragGesture(minimumDistance: 12, coordinateSpace: .local)
                            .onChanged { v in
                                if !ccTriggered && v.translation.height > 32 && abs(v.translation.width) < 60 {
                                    ccTriggered = true
                                    Haptic.light()
                                    m.triggerControlCenter()
                                }
                            }
                            .onEnded { _ in
                                ccTriggered = false
                            }
                    )

                // 2. Top-center Dynamic Island area: double-tap opens Greenish Settings (iPhone full-screen).
                #if os(iOS)
                Color.clear
                    .contentShape(Rectangle())
                    .frame(width: min(W * 0.36, 140), height: max(48, safeTop))
                    .position(x: W / 2, y: max(48, safeTop) / 2)
                    .onTapGesture(count: 2) {
                        Haptic.light()
                        m.showSettings = true
                    }
                #endif

                // 3. Bottom Home Indicator gesture zone + visual pill.
                ZStack(alignment: .bottom) {
                    Color.clear
                        .contentShape(Rectangle())
                        .frame(width: W, height: homeZoneHeight)
                        .gesture(
                            DragGesture(minimumDistance: 6, coordinateSpace: .global)
                                .onChanged { v in
                                    if !isDraggingHome {
                                        isDraggingHome = true
                                        holdTriggered = false
                                        lastDragPos = v.location
                                    }
                                    dragOffset = v.translation
                                    let dy = v.translation.height
                                    let dx = v.translation.width
                                    let moved = hypot(v.location.x - lastDragPos.x, v.location.y - lastDragPos.y)
                                    lastDragPos = v.location

                                    // Swipe up and hold -> App Switcher (double-click Home)
                                    if !holdTriggered && dy < -40 && abs(dx) < 55 {
                                        if moved > 5 || holdTask == nil {
                                            holdTask?.cancel()
                                            let task = DispatchWorkItem {
                                                guard isDraggingHome, !holdTriggered else { return }
                                                holdTriggered = true
                                                Haptic.medium()
                                                m.triggerAppSwitcher()
                                            }
                                            holdTask = task
                                            DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: task)
                                        }
                                    } else {
                                        holdTask?.cancel()
                                        holdTask = nil
                                    }
                                }
                                .onEnded { v in
                                    holdTask?.cancel()
                                    holdTask = nil
                                    let dy = v.translation.height
                                    let dx = v.translation.width
                                    let predictedDy = v.predictedEndTranslation.height

                                    if !holdTriggered {
                                        if dy < -34 || predictedDy < -90 {
                                            // Quick swipe up -> Home button press
                                            Haptic.light()
                                            m.triggerHome()
                                        } else if abs(dx) > 54 && abs(dy) < 42 {
                                            // Horizontal swipe along the home bar -> App Switcher / Quick Switch
                                            Haptic.light()
                                            m.triggerAppSwitcher()
                                        }
                                    }

                                    withAnimation(.spring(response: 0.28, dampingFraction: 0.72)) {
                                        dragOffset = .zero
                                        isDraggingHome = false
                                        holdTriggered = false
                                    }
                                }
                        )

                    // The visual iOS 11 / iPhone X Home Indicator pill
                    Capsule()
                        .fill(Color.white.opacity(isDraggingHome ? 0.96 : 0.82))
                        .overlay(
                            Capsule()
                                .strokeBorder(Color.black.opacity(0.20), lineWidth: 0.5)
                        )
                        .shadow(color: Color.black.opacity(0.45), radius: 2.5, x: 0, y: 0.5)
                        .frame(
                            width: pillW * (isDraggingHome ? (holdTriggered ? 1.12 : 1.05) : 1.0),
                            height: pillH
                        )
                        .offset(
                            x: max(-28, min(28, dragOffset.width * 0.28)),
                            y: max(-22, min(4, dragOffset.height * 0.25))
                        )
                        .padding(.bottom, pillBottom)
                        .allowsHitTesting(false)
                        .animation(.interactiveSpring(response: 0.22, dampingFraction: 0.75), value: dragOffset)
                        .animation(.easeOut(duration: 0.16), value: holdTriggered)
                }
                .frame(width: W, height: homeZoneHeight)
                .position(x: W / 2, y: H - homeZoneHeight / 2)
            }
            .frame(width: W, height: H)
        }
        .ignoresSafeArea()
    }
}
