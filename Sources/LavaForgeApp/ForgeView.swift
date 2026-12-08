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
                    if let problems = session.scripts?.problems, !problems.isEmpty {
                        ProblemsBar(problems: problems)
                    }
                    Viewport(session: session)
                    if session.showsBuildLog, case .failed(let log) = session.build {
                        BuildLog(log: log, onClose: { session.showsBuildLog = false })
                    }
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
            Button("Reset", style: style) { session.resetScene() }
                .agentId("reset")
            Button("Restart engine", style: style) { session.restartEngine() }
                .agentId("restart")
            Button("Crash engine", style: style) { session.crashEngine() }
                .agentId("crash")
            Spacer()
            if session.project != nil {
                Text(scriptsLine, color: scriptsColor, lineLimit: 1,
                     onClick: { session.showsBuildLog.toggle() })
                    .flexShrink(1)
                    .agentId("scripts")
            }
            Text(statusLine, color: Theme.current.textDim, lineLimit: 1)
                .flexShrink(1)
                .agentId("status")
        }
        .windowDrag()
    }

    /// What the scripts are doing: a build, the version loaded, or why not.
    private var scriptsLine: String {
        switch session.build {
        case .building: return "Building scripts…"
        case .failed: return "Scripts: build failed"
        case .none where !session.canBuild: return "No scripts package"
        case .none, .built:
            if session.heldBack != nil { return "Scripts held back" }
            guard let scripts = session.scripts else { return "Scripts not loaded" }
            let count = scripts.names.count
            return "Scripts v\(scripts.version) · \(count) script\(count == 1 ? "" : "s")"
        }
    }

    private var scriptsColor: Color {
        if case .failed = session.build { return ForgeColors.error }
        if session.heldBack != nil { return ForgeColors.warning }
        return Theme.current.textDim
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
        // A volume's children are its blobs, not groups.
        let volumes = Set(scene.nodes.filter { $0.shape == .volume }.map(\.id))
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
                            isBlob: volumes.contains(pair.element.parent),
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
    let isBlob: Bool
    let selected: Bool
    let onSelect: () -> Void

    private var icon: String {
        switch entry.shape {
        case .group: isBlob ? "○" : "▾"
        case .mesh: "■"
        case .volume: "●"
        }
    }

    var body: some View {
        HStack(padding: 0, alignment: .center, spacing: 8, onClick: onSelect) {
            Text(icon, color: entry.shape == .group ? Theme.current.textDim : Theme.current.textSecondary)
            Text(entry.name,
                 color: selected ? Theme.current.textPrimary : Theme.current.textSecondary)
            Spacer()
            if !entry.script.isEmpty {
                Text(entry.script, color: Theme.current.textDim, lineLimit: 1)
            }
        }
        .padding(EdgeInsets(top: 6, leading: 10 + Float(depth) * 16, bottom: 6, trailing: 10))
        .background(selected ? Theme.current.selectionFill : .clear)
        .hoverBackground(selected ? Theme.current.selectionFill : Theme.current.hover)
        .cornerRadius(6)
        .agentId("node-\(entry.name)")
    }
}

/// Bindings the loaded library did not take: a script it lacks, or
/// parameters it refused. Those nodes stand still.
private struct ProblemsBar: View {
    let problems: [String]

    var body: some View {
        VStack(padding: 8, spacing: 2) {
            ForEach(Array(problems.prefix(4).enumerated()), id: \.offset) { pair in
                Text(pair.element, color: ForgeColors.warning, lineLimit: 1)
            }
            if problems.count > 4 {
                Text("and \(problems.count - 4) more", color: Theme.current.textDim)
            }
        }
        .background(Theme.current.panel)
        .agentId("script-problems")
    }
}

/// The compiler's output for a build that failed, errors first.
private struct BuildLog: View {
    let log: String
    let onClose: () -> Void

    var body: some View {
        VStack(height: .pt(220), spacing: 0) {
            HStack(height: .pt(30), padding: 8, alignment: .center, spacing: 8) {
                Text("BUILD FAILED", color: ForgeColors.error)
                Spacer()
                Text("Close", color: .accent, onClick: onClose)
                    .padding(EdgeInsets(top: 4, leading: 8, bottom: 4, trailing: 8))
                    .cornerRadius(4)
                    .cursor(.pointer)
            }
            ScrollView(.vertical) {
                VStack(padding: 8, spacing: 0) {
                    ForEach(Array(log.split(separator: "\n", omittingEmptySubsequences: false)
                        .prefix(400).enumerated()), id: \.offset) { pair in
                        Text(String(pair.element), color: Theme.current.textSecondary, lineLimit: 1)
                    }
                }
            }
            .flexGrow(1)
            .font(BuildLog.mono ?? FontStore.default!)
        }
        .background(Theme.current.panel)
        .agentId("build-log")
    }

    nonisolated(unsafe) static let mono: UIFont? = {
        let candidates = [
            "/usr/share/fonts/TTF/JetBrainsMonoNerdFontMono-Regular.ttf",
            "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
            "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
        ]
        for path in candidates {
            if let font = UIFont(path: path, pixelSize: 12) { return font }
        }
        return nil
    }()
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
                    session.link.sendUnreliable { $0.orbit(dx: dx, dy: dy) }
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
            onWheel: { _, dy, _, _ in session.link.sendUnreliable { $0.zoom(notches: dy) } },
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

        let lines: [String]
        switch session.status {
        case .starting, .running: lines = ["Waiting for the engine…"]
        case .stopped(let how) where session.heldBack != nil:
            lines = [how, "Fix the scripts and save: the engine starts again with the new build."]
        case .stopped(let how): lines = [how, "Restart it from the toolbar."]
        case .unsupported(let why): lines = [why]
        }
        centred(list, frame, lines, Theme.current.textDim)
    }

    private func centred(_ list: DrawList, _ frame: CanvasFrame, _ lines: [String], _ color: Color) {
        guard let font = Environment.current.font ?? FontStore.default else { return }
        let step = font.lineHeight * 1.4
        var y = frame.y + (frame.h - step * Float(lines.count)) / 2
        for text in lines {
            let size = font.measure(text)
            list.text(
                text,
                x: frame.x + max(8, (frame.w - size.width) / 2 - 4), y: y,
                w: min(size.width + 8, frame.w - 16), h: font.lineHeight,
                color: color, font: font
            )
            y += step
        }
    }
}

/// The theme has no colour for trouble; these read on both of its panels.
enum ForgeColors {
    static let error = Color(r: 0.94, g: 0.42, b: 0.40)
    static let warning = Color(r: 0.92, g: 0.70, b: 0.32)
}
