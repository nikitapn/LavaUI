import LavaForgeCore
import LavaUI

/// The window: the scene tree on the left, the viewport on the right.
struct ForgeView: View {
    @Bindable var session: ForgeSession

    var body: some View {
        VStack(flexGrow: 1, spacing: 0) {
            HStack(flexGrow: 1, spacing: 0) {
                SceneTree(session: session)
                VStack(flexGrow: 1, spacing: 0) {
                    Toolbar(session: session)
                    if let notice = session.notice { noticeBar(notice) }
                    Viewport(session: session)
                }
            }
        }
        .background(Theme.current.background)
    }

    private func noticeBar(_ message: String) -> some View {
        HStack(height: .pt(32), padding: 8, alignment: .center, spacing: 8) {
            Text(message, color: Theme.current.textPrimary, lineLimit: 1)
                .flexShrink(1)
                .agentId("notice")
            Spacer()
            Text("Dismiss", color: .accent, onClick: { session.notice = nil })
                .padding(EdgeInsets(top: 6, leading: 8, bottom: 6, trailing: 8))
                .cornerRadius(4)
                .cursor(.pointer)
        }
        .background(Theme.current.panel)
    }
}

private struct Toolbar: View {
    let session: ForgeSession

    var body: some View {
        let style = ButtonStyle(
            background: Theme.current.panel, hover: Theme.current.hover,
            cornerRadius: 6, padding: 7
        )
        return HStack(height: .pt(44), padding: 8, alignment: .center, spacing: 8) {
            Button(session.scene.paused ? "Play" : "Pause", style: style) {
                session.togglePaused()
            }
            .agentId("play-pause")
            Button("Restart engine", style: style) { session.restartEngine() }
                .agentId("restart")
            Button("Crash engine", style: style) { session.crashEngine() }
                .agentId("crash")
            Spacer()
            Text(statusLine, color: Theme.current.textDim, lineLimit: 1)
                .flexShrink(1)
                .agentId("status")
        }
        .windowDrag()
    }

    private var statusLine: String {
        switch session.status {
        case .starting: "Starting engine…"
        // A paused engine sends no frames, so the last rate would stand
        // there unchanged; say paused instead.
        case .running(let device) where session.scene.paused: "\(device) · paused"
        case .running(let device): "\(device) · \(session.framesPerSecond) fps"
        case .stopped: "Engine stopped"
        case .unsupported: "No compositor"
        }
    }
}

/// The engine's scene, a row per node, indented by depth.
private struct SceneTree: View {
    let session: ForgeSession

    var body: some View {
        let scene = session.scene
        let depths = scene.depths()
        return VStack(width: .pt(220), spacing: 0) {
            // The window's buttons sit at its top-left, over the sidebar, as
            // LavaDebug's and Settings' do.
            HStack(height: .pt(44), padding: 14, alignment: .center, spacing: 0) {
                if WindowBridge.drawsOwnChrome { WindowControls() }
                Spacer()
            }
            .windowDrag()
            HStack(alignment: .center, spacing: 0) {
                Text("SCENE", color: Theme.current.textDim)
                Spacer()
            }
            .padding(EdgeInsets(top: 0, leading: 16, bottom: 6, trailing: 12))
            ScrollView(.vertical) {
                VStack(padding: 6, spacing: 1) {
                    ForEach(Array(scene.nodes.enumerated()), id: \.element.id) { pair in
                        SceneRow(
                            entry: pair.element, depth: depths[pair.offset],
                            selected: pair.element.id == scene.selected,
                            onSelect: { session.select(pair.element.id) }
                        )
                    }
                }
            }
            .flexGrow(1)
        }
        .background(Theme.current.panel)
    }
}

private struct SceneRow: View {
    let entry: SceneSummary.Entry
    let depth: Int
    let selected: Bool
    let onSelect: () -> Void

    var body: some View {
        HStack(padding: 0, alignment: .center, spacing: 8, onClick: onSelect) {
            Text(entry.shape == .group ? "▾" : "■",
                 color: entry.shape == .group ? Theme.current.textDim : Theme.current.textSecondary)
            Text(entry.name,
                 color: selected ? Theme.current.textPrimary : Theme.current.textSecondary)
            Spacer()
        }
        .padding(EdgeInsets(top: 6, leading: 10 + Float(depth) * 16, bottom: 6, trailing: 10))
        .background(selected ? Theme.current.selectionFill : .clear)
        .hoverBackground(selected ? Theme.current.selectionFill : Theme.current.hover)
        .cornerRadius(6)
        .agentId("node-\(entry.name)")
    }
}

/// The engine's frames. A drag orbits the camera, a click picks, the wheel
/// zooms — all of it sent to the engine, which owns the camera.
private struct Viewport: View {
    let session: ForgeSession
    @State private var drag: (x: Float, y: Float, moved: Float)?

    var body: some View {
        Canvas(
            label: "viewport",
            flexGrow: 1,
            minHeight: 60,
            onGesture: { gesture in
                switch gesture.phase {
                case .began:
                    drag = (gesture.localX, gesture.localY, 0)
                case .moved:
                    guard let last = drag else { return }
                    let dx = gesture.localX - last.x, dy = gesture.localY - last.y
                    drag = (gesture.localX, gesture.localY, last.moved + abs(dx) + abs(dy))
                    session.link.send("Orbit") { await $0.orbit(dx: dx, dy: dy) }
                case .ended:
                    // A press that barely moved is a click: pick under it.
                    if let last = drag, last.moved < 4,
                       gesture.frame.w > 0, gesture.frame.h > 0 {
                        let x = gesture.localX / gesture.frame.w
                        let y = gesture.localY / gesture.frame.h
                        session.link.send("Pick") { try await $0.pick(x: x, y: y) }
                    }
                    drag = nil
                }
            },
            onWheel: { _, dy, _, _ in session.link.send("Zoom") { await $0.zoom(notches: dy) } },
            paint: paint
        )
        .flexGrow(1)
        .agentId("viewport")
    }

    private func paint(_ list: DrawList, _ frame: CanvasFrame) {
        session.link.setSize(width: frame.w, height: frame.h)
        list.rect(x: frame.x, y: frame.y, w: frame.w, h: frame.h, color: Color(r: 0.11, g: 0.12, b: 0.14))

        if let current = session.link.currentFrame() {
            // The engine renders at the box's size. Mid-resize the frame on
            // hand was drawn for the previous box: fit it rather than stretch.
            let w = Float(current.frame.width), h = Float(current.frame.height)
            let scale = min(frame.w / max(w, 1), frame.h / max(h, 1))
            let dw = w * scale, dh = h * scale
            list.image(
                textureId: current.frame.textureId,
                x: frame.x + (frame.w - dw) / 2, y: frame.y + (frame.h - dh) / 2,
                w: dw, h: dh
            )
            session.link.noteDrawn(generation: current.generation)
            return
        }

        let message: String
        switch session.status {
        case .starting, .running: message = "Waiting for the engine…"
        case .stopped(let how): message = "\(how) Restart it from the toolbar."
        case .unsupported(let why): message = why
        }
        centred(list, frame, message, Theme.current.textDim)
    }

    private func centred(_ list: DrawList, _ frame: CanvasFrame, _ text: String, _ color: Color) {
        guard let font = Environment.current.font ?? FontStore.default, !text.isEmpty else { return }
        let size = font.measure(text)
        list.text(
            text,
            x: frame.x + (frame.w - size.width) / 2 - 4,
            y: frame.y + (frame.h - font.lineHeight) / 2,
            w: size.width + 8, h: font.lineHeight,
            color: color, font: font
        )
    }
}
