import Foundation
import LavaForgeCore
import LavaUI

/// The viewport and its dockable scene and properties panels.
struct ForgeView: View {
    @Bindable var session: ForgeSession
    private let keyTarget = NodeID.generate()

    var body: some View {
        FocusManager.setDefault(
            keyTarget,
            onKey: { [session] event in handleKey(event, session: session) },
            onKeyRelease: { [session] event in handleKeyRelease(event, session: session) },
            onChar: { [session] character in
                guard session.isWalking, session.walkAim == 2 else { return false }
                session.walkType(String(character))
                return true
            }
        )

        return VStack(flexGrow: 1, spacing: 0) {
            if !session.fullscreen { Toolbar(session: session) }
            if !session.fullscreen, let notice = session.notice { noticeBar(notice) }
            // The engine refreshes these when bindings change.
            if !session.fullscreen, !session.scene.scriptProblems.isEmpty {
                ProblemsBar(problems: session.scene.scriptProblems)
            }
            // Collapsing the clip editor keeps the viewport and docks mounted.
            VSplitView(
                fraction: $session.clipSplit, minTop: 160, minBottom: 220,
                collapsesBottom: session.fullscreen || !session.showsClips || !session.lampSelected
            ) {
                DockWorkspace(
                    layout: $session.dockLayout,
                    hidesPanels: session.fullscreen, title: { $0.title }
                ) {
                    Viewport(session: session)
                } panel: { id in
                    switch id {
                    case .scene: SceneTree(session: session)
                    case .properties: PropertiesPanel(session: session)
                    }
                }
            } bottom: {
                ClipEditor(session: session)
            }
            .flexShrink(1)
            .frame(minHeight: 0)
            if !session.fullscreen, session.showsBuildLog, case .failed(let log) = session.build {
                BuildLog(log: log, onClose: { session.showsBuildLog = false })
            }
            if !session.fullscreen { StatusBar(session: session) }
        }
        .background(Theme.current.background)
        .onDrop(targeted: { session.dropTargeted = $0 }) { urls in
            session.acceptDrop(urls)
        }
        .overlayLayer {
            if session.dropTargeted {
                VStack(flexGrow: 1, alignment: .center) {
                    Spacer()
                    Text("Drop .glb, .gltf, .hdr, or cubemap folder", color: Theme.current.textPrimary)
                        .padding(EdgeInsets(top: 10, leading: 18, bottom: 10, trailing: 18))
                        .background(Theme.current.panel)
                        .cornerRadius(8)
                        .border(.accent, width: 1.5)
                    Spacer()
                }
                .border(.accent, width: 2)
            }
        }
    }

    /// Sculpt brush shapes by `sculptShape`, for the toolbar and the panel.
    static let shapeLabels = ["Sphere", "Box", "Stamp"]

    private func flyBit(for key: Int32) -> FlyKeys? {
        switch key {
        case KeyCode.w: return .forward
        case KeyCode.s: return .backward
        case KeyCode.a: return .left
        case KeyCode.d: return .right
        case KeyCode.x, KeyCode.space: return .up
        case KeyCode.z, KeyCode.c: return .down
        case KeyCode.leftShift, KeyCode.rightShift: return .boost
        case KeyCode.q: return .rollLeft
        case KeyCode.e: return .rollRight
        default: return nil
        }
    }

    private func handleKey(_ event: KeyEvent, session: ForgeSession) -> Bool {
        let plain = !event.control && !event.alt && !event.superKey
        if session.isWalking, event.key == KeyCode.escape {
            // One thing at a time: what is open, the touchscreen, the walk.
            if session.showsHMIBuilder {
                session.showsHMIBuilder = false
                return true
            }
            if session.showsLaptop {
                session.showsLaptop = false
                return true
            }
            if session.showsBuildCatalog {
                session.showsBuildCatalog = false
                return true
            }
            if session.walkAim == 2 {
                session.leaveWalkPanel()
                return true
            }
            session.setWalking(false)
            return true
        }
        if session.isWalking, plain, event.key == KeyCode.tab {
            session.setWalkPointerFree(session.walkPointerHeld)
            return true
        }
        if session.isWalking, plain, session.walkAim == 2 {
            // A map takes letters, which come as characters: nobody walks by them.
            if event.key == KeyCode.backspace { session.walkType("\u{8}") }
            if event.key == KeyCode.enter { session.walkType("\n") }
            return true
        }
        if session.isWalking, plain, event.key == KeyCode.n || event.key == KeyCode.m {
            session.walkHold(event.key == KeyCode.n ? 1 : 2)
            return true
        }
        if session.isFlying || session.isWalking, plain, let bit = flyBit(for: event.key) {
            session.setFlyKeyBit(bit, down: true)
            if event.shift { session.setFlyKeyBit(.boost, down: true) }
            return true
        }
        if session.isFlying {
            switch event.key {
            case KeyCode.equal, KeyCode.kpAdd:
                session.stepFlySpeed(1)
                return true
            case KeyCode.minus, KeyCode.kpSub:
                session.stepFlySpeed(-1)
                return true
            default:
                break
            }
        }
        if session.showsHMIBuilder {
            if event.key == KeyCode.escape {
                session.showsHMIBuilder = false
                return true
            }
            return false
        }
        if session.showsLaptop {
            if event.key == KeyCode.escape {
                session.showsLaptop = false
                return true
            }
            return false
        }
        if session.showsBuildCatalog && plain {
            switch event.key {
            case KeyCode.up:
                session.buildCatalogState.moveHighlight(delta: -1, catalog: .default, selectedPartId: session.buildPartId)
                return true
            case KeyCode.down:
                session.buildCatalogState.moveHighlight(delta: 1, catalog: .default, selectedPartId: session.buildPartId)
                return true
            case KeyCode.enter:
                if let part = session.buildCatalogState.resolvedHighlightedPart(
                    in: .default, selectedPartId: session.buildPartId
                ) {
                    session.setBuild(
                        mode: session.buildMode >= 3 ? 0 : nil,
                        category: part.category,
                        partId: part.id
                    )
                    session.showsBuildCatalog = false
                }
                return true
            case KeyCode.escape:
                session.showsBuildCatalog = false
                return true
            default:
                break
            }
        }
        // Here rather than as menu shortcuts, so a focused text field keeps
        // its own undo: this handler only hears keys nothing focused took.
        let ctrl = event.control && !event.alt && !event.superKey
        switch event.key {
        case KeyCode.z where ctrl && event.shift, KeyCode.y where ctrl:
            session.redo()
        case KeyCode.z where ctrl:
            session.undo()
        case KeyCode.f where plain:
            session.toggleFullscreen()
        case KeyCode.g where plain:
            session.frameSelected()
        case KeyCode.escape:
            if session.showsBuildCatalog {
                session.showsBuildCatalog = false
            } else {
                guard session.fullscreen else { return false }
                session.leaveFullscreen()
            }
        case KeyCode.l where plain:
            session.toggleLaptop()
        case KeyCode.b where plain:
            if !session.buildActive {
                session.setBuild(active: true)
                session.openBuildCatalog()
            } else {
                session.toggleBuildCatalog()
            }
        case KeyCode.tab where plain:
            guard session.buildActive && !session.showsBuildCatalog else { return false }
            session.setBuild(portIndex: session.buildPortIndex &+ 1)
        case KeyCode.m where plain:
            guard session.buildActive && !session.showsBuildCatalog,
                  PartCatalog.default[session.buildPartId]?.isGreedyMeshable == true
            else { return false }
            session.setBuild(material: session.buildMaterial.next)
        case KeyCode.w where plain:
            session.setGizmoMode(.move)
        case KeyCode.e where plain:
            session.setGizmoMode(.rotate)
        case KeyCode.r where plain:
            session.setGizmoMode(.scale)
        case KeyCode.space where plain:
            session.togglePaused()
        case KeyCode.delete where plain, KeyCode.backspace where plain:
            guard session.scene.selected >= 0 else { return false }
            session.deleteSelected()
        default:
            return false
        }
        return true
    }

    private func handleKeyRelease(_ event: KeyEvent, session: ForgeSession) {
        if let bit = flyBit(for: event.key) {
            session.setFlyKeyBit(bit, down: false)
        }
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

/// Top transport bar: Play/Pause, Reset, and Clips when a lamp is selected.
/// Debugging actions (Restart/Crash Engine) live in the Engine menu.
private struct Toolbar: View {
    let session: ForgeSession

    var body: some View {
        let style = ButtonStyle(
            background: Theme.current.panel, hover: Theme.current.hover,
            cornerRadius: 6, padding: 7
        )
        let activeStyle = ButtonStyle(
            background: Theme.current.selectionFill, hover: Theme.current.selectionFill,
            cornerRadius: 6, padding: 7
        )
        return HStack(height: .pt(40), padding: 6, alignment: .center, spacing: 8) {
            Spacer()
            Button(session.scene.paused ? "Play" : "Pause", style: style) {
                session.togglePaused()
            }
            .agentId("play-pause")
            Button("Reset", style: style) { session.resetScene() }
                .agentId("reset")
            if session.lampSelected {
                Button("Clips", style: session.showsClips ? activeStyle : style) {
                    session.showsClips.toggle()
                    if !session.showsClips { session.stopAudition() }
                }
                .agentId("clips")
            }
            Spacer()
        }
        .windowDrag()
        .overlay(alignment: .topLeading, insets: EdgeInsets(top: 10, leading: 14)) {
            if WindowBridge.drawsOwnChrome { WindowControls() }
        }
    }
}

/// Bottom status bar: scripts build/load status on the left, GPU and frame
/// rate / frame time on the right.
private struct StatusBar: View {
    let session: ForgeSession

    var body: some View {
        HStack(height: .pt(26), padding: 0, alignment: .center, spacing: 12) {
            if session.project != nil {
                Text(scriptsLine, color: scriptsColor, lineLimit: 1,
                     onClick: { session.showsBuildLog.toggle() })
                    .cursor(.pointer)
                    .agentId("scripts")
            }
            Spacer()
            Text(statusLine, color: Theme.current.textDim, lineLimit: 1)
                .agentId("status")
        }
        .padding(EdgeInsets(top: 0, leading: 12, bottom: 0, trailing: 12))
        .background(Theme.current.panel)
        .agentId("status-bar")
    }

    /// What the scripts are doing: a build, the version loaded, or why not.
    private var scriptsLine: String {
        switch session.build {
        case .building: return "Building scripts…"
        case .failed: return "Scripts: build failed (click for log)"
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
        case .starting: return "Starting engine…"
        case .running(let device) where session.scene.paused: return "\(device) · paused"
        case .running(let device):
            let fps = session.framesPerSecond
            if fps > 0 {
                let ms = 1000.0 / Float(fps)
                return String(format: "%@ · %d fps (%.1f ms)", device, fps, ms)
            }
            return "\(device) · 0 fps"
        case .stopped: return "Engine stopped"
        case .unsupported: return "No compositor"
        }
    }
}

/// The engine's scene, a row per node, indented by depth.
private struct SceneTree: View {
    let session: ForgeSession
    @State private var addMenuOpen = false

    var body: some View {
        let scene = session.scene
        let depths = scene.depths()
        // A volume's children are its blobs, not groups.
        let volumes = Set(scene.nodes.filter { $0.shape == .volume }.map(\.id))
        let btnStyle = ButtonStyle(
            background: Theme.current.background, hover: Theme.current.hover,
            cornerRadius: 5, padding: 5
        )
        return VStack(flexGrow: 1, spacing: 0) {
            HStack(alignment: .center, spacing: 4) {
                Button("+ Add ▾", style: btnStyle) {
                    addMenuOpen.toggle()
                }
                .agentId("add-node")
                .overlay(isPresented: $addMenuOpen, alignment: .below) {
                    VStack(width: .pt(164), padding: 4, spacing: 2) {
                        addMenuItem("Cube") { session.addNode(kind: 1) }
                        addMenuItem("Sphere") { session.addNode(kind: 2) }
                        addMenuItem("Plane") { session.addNode(kind: 3) }
                        addMenuItem("Crate") { session.addNode(kind: 8) }
                        addMenuItem("Ship") { session.addNode(kind: 10) }
                        addMenuItem("Group") { session.addNode(kind: 0) }
                        addMenuItem("Moon") { session.addNode(kind: 9) }
                        Divider()
                        addMenuItem("Fluid Volume") { session.addNode(kind: 4) }
                        addMenuItem("Voxel Object") { session.addNode(kind: 7) }
                        addMenuItem("Camera") { session.addNode(kind: 5) }
                        addMenuItem("Light") { session.addNode(kind: 6) }
                        Divider()
                        addMenuItem("Import Model…") { session.importModel() }
                    }
                    .background(Theme.current.panel)
                    .cornerRadius(6)
                }
                Spacer()
                if scene.selected >= 0 {
                    Button("Dup", style: btnStyle) { session.duplicateSelected() }
                        .agentId("duplicate-node")
                    Button("Del", style: btnStyle) { session.deleteSelected() }
                        .agentId("delete-node")
                }
            }
            .padding(EdgeInsets(top: 0, leading: 10, bottom: 6, trailing: 10))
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
        .agentId("scene-tree")
    }

    private func addMenuItem(_ title: String, action: @escaping () -> Void) -> some View {
        HStack(padding: 0, alignment: .center, spacing: 6, onClick: {
            addMenuOpen = false
            action()
        }) {
            Text(title, color: Theme.current.textPrimary, lineLimit: 1)
            Spacer()
        }
        .padding(EdgeInsets(top: 6, leading: 10, bottom: 6, trailing: 10))
        .hoverBackground(Theme.current.hover)
        .cornerRadius(4)
        .cursor(.pointer)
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
        case .camera: "◉"
        case .light: "✦"
        case .voxel: "▲"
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

    static let mono: UIFont? = {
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

private final class ViewportSizeBox: @unchecked Sendable {
    var w: Float = 1
    var h: Float = 1
}

/// The engine's frames.
/// - Left-drag: transform gizmo handle, or orbit camera (click picks).
/// - Right-drag to look, WASD and Z/X to move, Q/E to roll, Shift to boost.
/// - Middle-drag (or Shift + Left-drag): pan camera.
/// - Wheel: zoom.
private struct Viewport: View {
    let session: ForgeSession
    @State private var drag: (x: Float, y: Float, moved: Float, button: Int32, mods: Int32)?
    @State private var viewportSize = ViewportSizeBox()

    /// A stamp's name for the toolbar: model files are often named at length.
    static func short(_ name: String?) -> String? {
        guard let name else { return nil }
        return name.count <= 12 ? name : String(name.prefix(11)) + "…"
    }

    private enum ShadingMode: Hashable {
        case studio
        case lit
        case normals
        case wireframe
        case normalsWire
    }

    private var shadingSelection: Binding<ShadingMode> {
        Binding<ShadingMode>(
            get: {
                switch session.debugView {
                case 1: return .normals
                case 2: return .wireframe
                case 3: return .normalsWire
                default: return session.scene.studioLight ? .studio : .lit
                }
            },
            set: { mode in
                switch mode {
                case .studio: session.setShadingMode(studio: true, debug: 0)
                case .lit: session.setShadingMode(studio: false, debug: 0)
                case .normals: session.setShadingMode(studio: session.scene.studioLight, debug: 1)
                case .wireframe: session.setShadingMode(studio: session.scene.studioLight, debug: 2)
                case .normalsWire: session.setShadingMode(studio: session.scene.studioLight, debug: 3)
                }
            }
        )
    }

    var body: some View {
        let gizmoBtn = ButtonStyle(
            background: .clear, hover: Theme.current.hover,
            cornerRadius: 5, padding: 6
        )
        let gizmoActive = ButtonStyle(
            background: Theme.current.selectionFill, hover: Theme.current.selectionFill,
            cornerRadius: 5, padding: 6
        )
        let mode = session.scene.gizmoMode
        return Canvas(
            label: "viewport",
            flexGrow: 1,
            minHeight: 60,
            onGesture: { gesture in
                let w = max(gesture.frame.w, 1), h = max(gesture.frame.h, 1)
                let nx = gesture.localX / w, ny = gesture.localY / h
                let isShift = KeyMods.contains(gesture.mods, KeyMods.shift)
                let isAlt = KeyMods.contains(gesture.mods, KeyMods.alt)
                switch gesture.phase {
                case .began:
                    FocusManager.clear()
                    if session.isWalking, !session.walkPointerHeld, gesture.button == 0 {
                        drag = nil
                        return session.setWalkPointerFree(false)
                    }
                    drag = (gesture.localX, gesture.localY, 0, gesture.button, gesture.mods)
                    if gesture.button == 1 {
                        // On foot the keys walk with no button held.
                        if !session.isWalking { session.setFlyMode(true) }
                    } else if gesture.button == 0 && !isShift && !isAlt {
                        session.pointerDown(x: nx, y: ny)
                    }
                case .moved:
                    guard let last = drag else { return }
                    let dx = gesture.localX - last.x, dy = gesture.localY - last.y
                    drag = (gesture.localX, gesture.localY, last.moved + abs(dx) + abs(dy), last.button, last.mods)
                    let panMod = KeyMods.contains(last.mods, KeyMods.shift)
                    let orbitMod = KeyMods.contains(last.mods, KeyMods.alt)
                    if last.button == 1 {
                        session.look(dx: dx, dy: dy)
                    } else if last.button == 2 || (last.button == 0 && panMod) {
                        session.pan(dx: dx, dy: dy)
                    } else if last.button == 0 && orbitMod {
                        session.orbit(dx: dx, dy: dy)
                    } else if last.button == 0 {
                        session.pointerMove(x: nx, y: ny, dx: dx, dy: dy)
                    }
                case .ended:
                    if let last = drag {
                        let panMod = KeyMods.contains(last.mods, KeyMods.shift)
                        let orbitMod = KeyMods.contains(last.mods, KeyMods.alt)
                        if last.button == 1 {
                            if session.isFlying { session.setFlyMode(false) }
                        } else if last.button == 0 && !panMod && !orbitMod {
                            session.pointerUp(x: nx, y: ny, moved: last.moved)
                        }
                    }
                    drag = nil
                }
            },
            onWheel: { _, dy, _, _ in
                // While flying the orbit distance means nothing, so the wheel
                // picks the fly speed instead, as in most 3D editors.
                if session.isFlying {
                    session.flyWheel(dy)
                } else {
                    session.link.sendUnreliable { $0.zoom(notches: dy) }
                }
            },
            onPointerMove: { localX, localY in
                if drag == nil, viewportSize.w > 0, viewportSize.h > 0 {
                    session.hover(x: localX / viewportSize.w, y: localY / viewportSize.h)
                }
                return nil
            },
            paint: paint
        )
        .flexGrow(1)
        .agentId("viewport")
        .overlay(alignment: .topLeading, inset: 10) {
            if !session.fullscreen {
                // Sculpt controls get a row of their own: on one row with the
                // modes they ran under the shading menu at the viewport's
                // other corner, hiding Undo even before stamps added theirs.
                VStack(alignment: .start, spacing: 4) {
                    HStack(padding: 3, alignment: .center, spacing: 2) {
                        Button("Move", style: (!session.sculptActive && !session.buildActive && mode == .move) ? gizmoActive : gizmoBtn) {
                            if session.sculptActive { session.setSculpt(active: false) }
                            if session.buildActive { session.setBuild(active: false) }
                            session.setGizmoMode(.move)
                        }
                        .agentId("mode-move")
                        Button("Rotate", style: (!session.sculptActive && !session.buildActive && mode == .rotate) ? gizmoActive : gizmoBtn) {
                            if session.sculptActive { session.setSculpt(active: false) }
                            if session.buildActive { session.setBuild(active: false) }
                            session.setGizmoMode(.rotate)
                        }
                        .agentId("mode-rotate")
                        Button("Scale", style: (!session.sculptActive && !session.buildActive && mode == .scale) ? gizmoActive : gizmoBtn) {
                            if session.sculptActive { session.setSculpt(active: false) }
                            if session.buildActive { session.setBuild(active: false) }
                            session.setGizmoMode(.scale)
                        }
                        .agentId("mode-scale")
                        if session.voxelSelected {
                            Button("Sculpt", style: session.sculptActive ? gizmoActive : gizmoBtn) {
                                if !session.sculptActive && session.buildActive { session.setBuild(active: false) }
                                session.setSculpt(active: !session.sculptActive)
                            }
                            .agentId("mode-sculpt")
                        }
                        Button("Build", style: session.buildActive ? gizmoActive : gizmoBtn) {
                            session.setBuild(active: !session.buildActive)
                        }
                        .agentId("mode-build")
                        Button("Walk", style: session.isWalking ? gizmoActive : gizmoBtn) {
                            session.setWalking(!session.isWalking)
                        }
                        .agentId("mode-walk")
                        Button("Laptop", style: session.showsLaptop ? gizmoActive : gizmoBtn) {
                            session.toggleLaptop()
                        }
                        .agentId("mode-laptop")
                    }
                    .background(Theme.current.panel.opacity(0.88))
                    .cornerRadius(7)
                    if session.buildActive {
                        HStack(padding: 3, alignment: .center, spacing: 2) {
                            let modeLabels = ["Place", "Route", "Delete", "Operate", "Cable"]
                            let modeLabel = modeLabels[Int(session.buildMode) % 5]
                            Button(modeLabel, style: gizmoActive) {
                                session.setBuild(mode: (session.buildMode + 1) % 5)
                            }
                            .agentId("build-mode")
                            if session.buildMode >= 3 {
                                Text(session.buildMode == 3
                                        ? "Click a gate or turbine to open or shut it, drag a gate to set it"
                                        : "Click two power parts to tie a cable, or to take it away", color: Theme.current.textSecondary)
                                    .padding(EdgeInsets(top: 0, leading: 6, bottom: 0, trailing: 6))
                            } else {
                                let partDef = PartCatalog.default[session.buildPartId]
                                let partTitle = partDef?.displayName ?? session.buildPartId
                                let catalogLabel = (session.showsBuildCatalog ? "▾ " : "▸ ") + partTitle
                                Button(catalogLabel, style: session.showsBuildCatalog ? gizmoActive : gizmoBtn) {
                                    session.toggleBuildCatalog()
                                }
                                .agentId("build-catalog-toggle")
                                if partDef?.isGreedyMeshable == true {
                                    Button(session.buildMaterial.displayName, style: gizmoBtn) {
                                        session.setBuild(material: session.buildMaterial.next)
                                    }
                                    .agentId("build-material")
                                }
                                let snapOptions: [UInt8] = [1, 2, 4]
                                let snapIdx = snapOptions.firstIndex(of: session.buildSnapCells) ?? 0
                                let snapText = String(format: "%.2fm", Float(session.buildSnapCells) * kDefaultBuildCellSize)
                                Button(snapText, style: gizmoBtn) {
                                    session.setBuild(snapCells: snapOptions[(snapIdx + 1) % snapOptions.count])
                                }
                                .agentId("build-snap")
                                Button("↻ Yaw", style: gizmoBtn) {
                                    session.setBuild(rot: session.buildRot.rotatedYaw90())
                                }
                                .agentId("build-yaw")
                                Button("↻ Pitch", style: gizmoBtn) {
                                    session.setBuild(rot: session.buildRot.rotatedPitch90())
                                }
                                .agentId("build-pitch")
                                Button("Port", style: gizmoBtn) {
                                    session.setBuild(portIndex: session.buildPortIndex &+ 1)
                                }
                                .agentId("build-port")
                            }
                            Button("Undo", style: gizmoBtn) {
                                session.undo()
                            }
                            .agentId("build-undo")
                        }
                        .background(Theme.current.panel.opacity(0.88))
                        .cornerRadius(7)
                    }
                    if session.voxelSelected && session.sculptActive {
                        HStack(padding: 3, alignment: .center, spacing: 2) {
                            let opLabel = ForgeSession.sculptOpLabels[Int(session.sculptOp) % ForgeSession.sculptOpLabels.count]
                            let matLabels = ["Auto", "Rock", "Dirt", "Snow", "Ice"]
                            let matLabel = matLabels[Int(session.sculptMaterial) % matLabels.count]
                            Button(opLabel, style: gizmoActive) {
                                session.setSculpt(op: (session.sculptOp + 1) % ForgeSession.sculptOps)
                            }
                            if session.springBrush {
                                Button("−", style: gizmoBtn) {
                                    session.setSpringFlow(session.springFlow * 0.8)
                                }
                                Text(SpringSection.flowText(session.springFlow), color: Theme.current.textSecondary)
                                    .padding(EdgeInsets(top: 0, leading: 4, bottom: 0, trailing: 4))
                                Button("+", style: gizmoBtn) {
                                    session.setSpringFlow(session.springFlow * 1.25)
                                }
                                // Springs are the scene's: its undo, not the terrain's.
                                Button("Undo", style: gizmoBtn) {
                                    session.undo()
                                }
                            } else {
                                Button(matLabel, style: gizmoBtn) {
                                    session.setSculpt(material: (session.sculptMaterial + 1) % 5)
                                }
                                Button(ForgeView.shapeLabels[Int(session.sculptShape) % 3], style: gizmoBtn) {
                                    session.setSculpt(shape: (session.sculptShape + 1) % 3)
                                }
                                .agentId("sculpt-shape")
                                Button(session.sculptPlacement == 1 ? "Free" : "Surface",
                                       style: session.sculptPlacement == 1 ? gizmoActive : gizmoBtn) {
                                    session.setSculpt(placement: (session.sculptPlacement + 1) % 2)
                                }
                                .agentId("sculpt-placement")
                                if session.sculptShape == 2 {
                                    // Kept to two buttons: the toolbar shares the
                                    // viewport's top edge with the shading menu. The
                                    // panel has the yaw slider for anything finer.
                                    Button(session.stampLoading ? "Baking…" : Self.short(session.stampName) ?? "Load…",
                                           style: session.stampPath == nil ? gizmoActive : gizmoBtn,
                                           isEnabled: !session.stampLoading) {
                                        session.loadStampDialog()
                                    }
                                    .agentId("stamp-load")
                                    Button("↻ \(Int(session.sculptYaw.rounded()))°", style: gizmoBtn) {
                                        session.setSculpt(yaw: session.sculptYaw + 15)
                                    }
                                    .agentId("stamp-yaw")
                                }
                                Button("−", style: gizmoBtn) {
                                    session.setSculpt(radius: session.sculptRadius * 0.8)
                                }
                                Text(String(format: session.sculptRadius >= 100 ? "%.0f" : "%.1f", session.sculptRadius),
                                     color: Theme.current.textSecondary)
                                    .padding(EdgeInsets(top: 0, leading: 4, bottom: 0, trailing: 4))
                                Button("+", style: gizmoBtn) {
                                    session.setSculpt(radius: session.sculptRadius * 1.25)
                                }
                                Button("Undo", style: gizmoBtn) {
                                    session.sculptUndo()
                                }
                            }
                        }
                        .background(Theme.current.panel.opacity(0.88))
                        .cornerRadius(7)
                    }
                }
            }
        }
        .overlay(alignment: .bottomLeading, inset: 10) {
            if session.isWalking {
                VStack(spacing: 4) {
                    if let flight = flightLine {
                        Text(flight,
                         color: Theme.current.textSecondary, lineLimit: 1)
                        .padding(EdgeInsets(top: 4, leading: 8, bottom: 4, trailing: 8))
                        .background(Theme.current.panel.opacity(0.88))
                        .cornerRadius(6)
                        .agentId("walk-keys")
                    }
                    Text(walkHint,
                         color: Theme.current.textSecondary, lineLimit: 1)
                        .padding(EdgeInsets(top: 4, leading: 8, bottom: 4, trailing: 8))
                        .background(Theme.current.panel.opacity(0.88))
                        .cornerRadius(6)
                        .agentId("walk-keys")
                }
            } else if session.isFlying {
                let speed = session.flySpeed
                Text("Fly \(speed < 1 ? String(format: "%.1f", speed) : String(Int(speed))) u/s   Wheel or +/− speed   Z/X down/up   Q/E roll",
                     color: Theme.current.textSecondary, lineLimit: 1)
                    .padding(EdgeInsets(top: 4, leading: 8, bottom: 4, trailing: 8))
                    .background(Theme.current.panel.opacity(0.88))
                    .cornerRadius(6)
                    .agentId("fly-speed")
            }
        }
        .overlay(alignment: .topTrailing, inset: 10) {
            // Whoever walks has a compass for that. Tab brings it back.
            if !session.fullscreen && !session.walkPointerHeld {
                VStack(alignment: .end, spacing: 6) {
                    HStack(alignment: .center, spacing: 6) {
                        Button("Stats", style: session.showsPerfOverlay ? gizmoActive : gizmoBtn) {
                            session.showsPerfOverlay.toggle()
                        }
                        .agentId("toggle-perf-overlay")
                        ComboBox(
                            selection: shadingSelection,
                            items: [
                                ComboBoxItem("Studio", tag: .studio),
                                ComboBoxItem(session.scene.sky == nil ? "Lit" : "Sky", tag: .lit),
                                ComboBoxItem("Normals", tag: .normals),
                                ComboBoxItem("Wireframe", tag: .wireframe),
                                ComboBoxItem("Normals + Wire", tag: .normalsWire),
                            ],
                            width: .pt(136)
                        )
                        .agentId("shading-mode")
                    }
                    if session.showsPerfOverlay {
                        PerfOverlay(session: session)
                    }
                }
            }
        }
        .overlay(alignment: .topLeading, insets: EdgeInsets(top: 102, leading: 10)) {
            if !session.fullscreen && session.buildActive && session.showsBuildCatalog {
                BuildCatalogOverlay(
                    catalog: .default,
                    selectedPartId: session.buildPartId,
                    resources: session.resources,
                    modelSearchDirs: BuildCatalogState.defaultModelSearchDirs(scenePath: session.scenePath),
                    state: session.buildCatalogState,
                    onSelectPart: { part in
                        session.setBuild(
                            mode: session.buildMode >= 3 ? 0 : nil,
                            category: part.category,
                            partId: part.id
                        )
                        session.showsBuildCatalog = false
                    },
                    onClose: {
                        session.showsBuildCatalog = false
                    }
                )
            }
        }
        .overlay(alignment: .center) {
            // Where the walker aims. On a touchscreen its own cursor does.
            if session.walkPointerHeld, session.walkAim != 2, session.walkAim < 6 {
                let usable = [1, 4, 5].contains(session.walkAim)
                Canvas(label: "aim", width: .pt(18), height: .pt(18)) { list, frame in
                    let r: Float = usable ? 7 : 3, x = frame.x + frame.w / 2, y = frame.y + frame.h / 2
                    func disc(_ r: Float, _ color: Color) {
                        list.roundedRect(x: x - r, y: y - r, w: 2 * r, h: 2 * r, color: color, radius: r)
                    }
                    disc(r + 1.5, Color(r: 0, g: 0, b: 0, a: 0.45))
                    disc(r, Color(r: 1, g: 1, b: 1, a: usable ? 0.35 : 0.9))
                    if usable { disc(3, Color(r: 1, g: 1, b: 1)) }
                }
            }
        }
        .overlay(alignment: .center, inset: 10) {
            if !session.fullscreen && session.showsLaptop {
                LaptopOverlay(
                    state: session.laptopState,
                    onDeploy: { session.plcDeploy() },
                    onStop: { session.plcStop() },
                    onRefresh: { session.plcRefresh() },
                    onClearConsole: { session.plcClearConsole() },
                    onClose: { session.showsLaptop = false }
                )
            }
            if !session.fullscreen && session.showsHMIBuilder {
                HMIBuilderOverlay(
                    state: session.hmiBuilderState,
                    onSave: { session.saveHMILayout() },
                    onReset: { session.resetHMILayout() },
                    onClose: { session.showsHMIBuilder = false }
                )
            }
        }
    }

    private var flightLine: String? {
        guard session.walkAim >= 7, let s = session.shipStatus else { return nil }
        let height = s.height < 1000 ? "\(Int(s.height)) m" : String(format: "%.1f km", s.height / 1000)
        return "\(Int(s.speed.rounded())) m/s   \(height) over \(s.world)"
    }

    private var walkHint: String {
        if !session.walkPointerHeld { return "Click the view to look about   WASD walk   Esc stop" }
        if session.walkAim == 2 { return "Click to press or draw   Keys type   Right-click to step back" }
        if session.walkAim == 3 { return "Click to put it down   Right-click to throw it" }
        if session.walkAim == 4 { return "Click to pick it up   WASD walk   Tab pointer   Esc stop" }
        if session.walkAim == 5 { return "Click to take the helm   WASD walk   Tab pointer   Esc stop" }
        if session.walkAim == 6 { return "Space take off   Click to leave the helm   Wheel view   Esc stop" }
        if session.walkAim >= 7 {
            return session.walkAim == 8 ? "Landing by itself   WASD fly on"
                : "WASD Space C fly   Shift faster   Q E roll   Click to land"
        }
        return "WASD walk   Shift run   Space jump   C dive   Click use   N compass   M map   Tab pointer   Esc stop"
    }

    private func paint(_ list: DrawList, _ frame: CanvasFrame) {
        viewportSize.w = frame.w
        viewportSize.h = frame.h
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

/// Inspector showing the selected node's transform coordinates and,
/// for a fluid volume, its live physics knobs.
private struct PropertiesPanel: View {
    let session: ForgeSession

    var body: some View {
        VStack(flexGrow: 1, spacing: 0) {
            if let entry = session.selectedEntry {
                ScrollView(.vertical) {
                    VStack(padding: 12, spacing: 12) {
                        VStack(spacing: 4) {
                            NameField(name: entry.name, nodeID: entry.id) {
                                session.renameSelected($0)
                            }
                            Text(shapeLabel(entry), color: Theme.current.textDim, lineLimit: 1)
                        }
                        let t = session.scene.selectedTransform
                        let radToDeg: Float = 180 / .pi
                        let degToRad: Float = .pi / 180
                        let euler = t.eulerAngles

                        CollapsibleSection(title: "Transform") {
                            TransformSection(
                                title: "Position",
                                x: t.position.x, y: t.position.y, z: t.position.z,
                                nodeID: entry.id,
                                onChange: { x, y, z in
                                    var next = session.scene.selectedTransform
                                    next.position = Vec3(x, y, z)
                                    session.setTransform(next)
                                }
                            )
                            TransformSection(
                                title: "Rotation (°)",
                                x: euler.x * radToDeg,
                                y: euler.y * radToDeg,
                                z: euler.z * radToDeg,
                                nodeID: entry.id,
                                onChange: { x, y, z in
                                    var next = session.scene.selectedTransform
                                    next.eulerAngles = Vec3(x * degToRad, y * degToRad, z * degToRad)
                                    session.setTransform(next)
                                }
                            )
                            TransformSection(
                                title: "Scale",
                                x: t.scale.x, y: t.scale.y, z: t.scale.z,
                                nodeID: entry.id,
                                onChange: { x, y, z in
                                    var next = session.scene.selectedTransform
                                    next.scale = Vec3(max(x, 0.01), max(y, 0.01), max(z, 0.01))
                                    session.setTransform(next)
                                }
                            )
                        }
                        if entry.shape == .mesh || entry.shape == .volume || entry.shape == .voxel {
                            CollapsibleSection(title: "Material") {
                                MaterialSection(session: session)
                            }
                        }
                        if entry.shape == .mesh || entry.shape == .group {
                            CollapsibleSection(title: "Physics") {
                                LooseSection(session: session)
                            }
                        }
                        if entry.shape == .voxel {
                            CollapsibleSection(title: "Voxel & CSG") {
                                VoxelSection(session: session)
                            }
                        }
                        if entry.shape == .camera {
                            CollapsibleSection(title: "Camera") {
                                CameraSection(session: session, nodeID: entry.id)
                            }
                        }
                        if entry.shape == .light {
                            CollapsibleSection(title: "Light") {
                                LightSection(session: session)
                            }
                        }
                        if entry.shape == .volume {
                            CollapsibleSection(title: "Wax") {
                                WaxSection(session: session)
                            }
                            CollapsibleSection(title: "Lamp / Bulb") {
                                BulbSection(session: session)
                            }
                            CollapsibleSection(title: "Physics", initiallyExpanded: false) {
                                FluidPhysicsSection(session: session)
                            }
                        }
                        CollapsibleSection(title: "Script") {
                            ScriptSection(session: session, entry: entry)
                        }
                    }
                }
                .flexGrow(1)
            } else {
                VStack(padding: 12, spacing: 0) {
                    Text("Select an object to inspect or transform it.", color: Theme.current.textDim)
                    Spacer()
                }
                .flexGrow(1)
            }
        }
        .background(Theme.current.panel)
        .agentId("properties")
    }

    private func shapeLabel(_ entry: SceneSummary.Entry) -> String {
        let kind: String
        switch entry.shape {
        case .group: kind = "Group"
        case .mesh: kind = "Mesh"
        case .volume: kind = "Fluid Volume"
        case .camera: kind = "Camera"
        case .light: kind = "Light"
        case .voxel: kind = "Voxel"
        }
        return entry.script.isEmpty ? kind : "\(kind) · \(entry.script)"
    }
}

/// Whether the selected thing stays put, or falls and is pushed about.
private struct LooseSection: View {
    let session: ForgeSession

    var body: some View {
        let btn = ButtonStyle(background: Theme.current.background, hover: Theme.current.hover, cornerRadius: 6, padding: 6)
        let activeBtn = ButtonStyle(background: Theme.current.selectionFill, hover: Theme.current.selectionFill,
                                    cornerRadius: 6, padding: 6)
        let density = session.scene.selectedDensity
        return VStack(spacing: 8) {
            HStack(alignment: .center, spacing: 6) {
                Text(density <= 0 ? "Stays where it is" : density < 1000 ? "Falls, and floats" : "Falls, and sinks",
                     color: Theme.current.textSecondary)
                Spacer()
                Button("Fixed", style: density <= 0 ? activeBtn : btn) { session.setDensity(0) }
                    .agentId("loose-off")
                Button("Loose", style: density > 0 ? activeBtn : btn) {
                    if density <= 0 { session.setDensity(LooseBody().density) }
                }
                .agentId("loose-on")
            }
            if density > 0 {
                FluidSlider(label: "Density (kg/m³)", value: density, range: LooseBody.densities, decimals: 0, logarithmic: true) {
                    session.setDensity($0)
                }
            }
        }
    }
}

private struct CameraSection: View {
    let session: ForgeSession
    let nodeID: Int32

    var body: some View {
        let cam = session.scene.selectedCamera
        let style = ButtonStyle(
            background: Theme.current.background, hover: Theme.current.hover,
            cornerRadius: 6, padding: 6
        )
        let activeStyle = ButtonStyle(
            background: Theme.current.selectionFill, hover: Theme.current.selectionFill,
            cornerRadius: 6, padding: 6
        )
        return VStack(spacing: 8) {
            AxisField(axis: "W", accent: Theme.current.textSecondary, value: Float(cam.width), nodeID: nodeID) {
                var next = session.scene.selectedCamera
                next.width = UInt32(min(max($0.rounded(), 64), 3840))
                session.setCameraConfig(next)
            }
            AxisField(axis: "H", accent: Theme.current.textSecondary, value: Float(cam.height), nodeID: nodeID) {
                var next = session.scene.selectedCamera
                next.height = UInt32(min(max($0.rounded(), 64), 2160))
                session.setCameraConfig(next)
            }
            FluidSlider(label: "FOV (°)", value: cam.fovDegrees, range: 15...120, decimals: 0) {
                var next = session.scene.selectedCamera
                next.fovDegrees = $0
                session.setCameraConfig(next)
            }
            HStack(alignment: .center, spacing: 6) {
                Button(cam.transparent ? "Transparent BG: On" : "Transparent BG: Off",
                       style: cam.transparent ? activeStyle : style) {
                    var next = session.scene.selectedCamera
                    next.transparent.toggle()
                    session.setCameraConfig(next)
                }
            }
            Button(
                session.scene.previewCamera == nodeID ? "Previewing in Window" : "Open Camera Window",
                style: session.scene.previewCamera == nodeID ? activeStyle : style
            ) {
                session.openCameraPreview(for: nodeID)
            }
        }
    }
}

private struct LightSection: View {
    let session: ForgeSession

    var body: some View {
        let light = session.scene.selectedLight
        let style = ButtonStyle(
            background: Theme.current.background, hover: Theme.current.hover,
            cornerRadius: 6, padding: 6
        )
        let activeStyle = ButtonStyle(
            background: Theme.current.selectionFill, hover: Theme.current.selectionFill,
            cornerRadius: 6, padding: 6
        )
        let lightColor = Binding<Color>(
            get: {
                let c = session.scene.selectedLight.color
                return Color(r: c.x, g: c.y, b: c.z, a: 1)
            },
            set: { nextColor in
                var next = session.scene.selectedLight
                next.color = Vec3(nextColor.r, nextColor.g, nextColor.b)
                session.setLightConfig(next)
            }
        )
        return VStack(spacing: 8) {
            HStack(alignment: .center, spacing: 4) {
                Button("Point", style: light.kind == .point ? activeStyle : style) {
                    var next = session.scene.selectedLight
                    next.kind = .point
                    session.setLightConfig(next)
                }
                Button("Spot", style: light.kind == .spot ? activeStyle : style) {
                    var next = session.scene.selectedLight
                    next.kind = .spot
                    session.setLightConfig(next)
                }
                Button("Dir", style: light.kind == .directional ? activeStyle : style) {
                    var next = session.scene.selectedLight
                    next.kind = .directional
                    session.setLightConfig(next)
                }
            }
            FluidSlider(
                label: "Intensity", value: light.intensity, range: 0...10000,
                decimals: 1, logarithmic: true
            ) {
                var next = session.scene.selectedLight
                next.intensity = $0
                session.setLightConfig(next)
            }
            if light.kind != .directional {
                FluidSlider(
                    label: "Range", value: light.range, range: 0...3000,
                    decimals: 1, logarithmic: true
                ) {
                    var next = session.scene.selectedLight
                    next.range = $0
                    session.setLightConfig(next)
                }
                FluidSlider(label: "Radius", value: light.radius, range: 0.02...2.0, decimals: 2) {
                    var next = session.scene.selectedLight
                    next.radius = $0
                    session.setLightConfig(next)
                }
            }
            if light.kind == .spot {
                FluidSlider(label: "Inner (°)", value: light.innerAngleDegrees, range: 1...85, decimals: 0) {
                    var next = session.scene.selectedLight
                    next.innerAngleDegrees = $0
                    next.outerAngleDegrees = max(next.outerAngleDegrees, $0)
                    session.setLightConfig(next)
                }
                FluidSlider(label: "Outer (°)", value: light.outerAngleDegrees, range: 2...89, decimals: 0) {
                    var next = session.scene.selectedLight
                    next.outerAngleDegrees = max($0, next.innerAngleDegrees)
                    session.setLightConfig(next)
                }
            }
            ColorPicker(color: lightColor, showsAlpha: false, showsHex: true)
        }
    }
}

/// Separate client-decorated window displaying the live render target (target 1)
/// of a scene `Camera` node at its configured dimensions.
struct CameraPreviewView: View {
    @Bindable var session: ForgeSession
    let title: String

    var body: some View {
        let cam = session.scene.selectedCamera
        return VStack(flexGrow: 1, spacing: 0) {
            HStack(height: .pt(36), padding: 10, alignment: .center, spacing: 10) {
                WindowControls([.close, .minimize])
                Text(title, color: Theme.current.textSecondary, lineLimit: 1)
                Spacer()
                Text("\(cam.width)×\(cam.height)", color: Theme.current.textDim, lineLimit: 1)
            }
            .background(Theme.current.panel)
            .windowDrag(doubleClickMaximizes: false)
            Canvas(label: "camera-preview", flexGrow: 1, paint: paint)
                .flexGrow(1)
                .agentId("camera-preview")
        }
        .background(Color(r: 0.08, g: 0.09, b: 0.11))
    }

    private func paint(_ list: DrawList, _ frame: CanvasFrame) {
        // Subtle checkerboard background so transparent camera outputs read clearly.
        list.rect(x: frame.x, y: frame.y, w: frame.w, h: frame.h, color: Color(r: 0.14, g: 0.15, b: 0.17))
        let cell: Float = 16
        let cols = Int(ceil(frame.w / cell))
        let rows = Int(ceil(frame.h / cell))
        let alt = Color(r: 0.18, g: 0.19, b: 0.22)
        for r in 0..<min(rows, 160) {
            for c in 0..<min(cols, 160) where (r + c) & 1 == 0 {
                list.rect(x: frame.x + Float(c) * cell, y: frame.y + Float(r) * cell, w: cell, h: cell, color: alt)
            }
        }

        if let current = session.link.currentFrame(target: 1) {
            let w = Float(current.frame.width), h = Float(current.frame.height)
            let scale = min(frame.w / max(w, 1), frame.h / max(h, 1))
            let dw = w * scale, dh = h * scale
            list.image(
                textureId: current.frame.textureId,
                x: frame.x + (frame.w - dw) / 2, y: frame.y + (frame.h - dh) / 2,
                w: dw, h: dh
            )
            session.link.noteDrawn(target: 1, generation: current.generation)
        }
    }
}

private struct NameField: View {
    let name: String
    let nodeID: Int32
    let onCommit: (String) -> Void

    @State private var draft: String = ""
    @State private var editing = false
    @State private var lastNodeID: Int32 = -1

    var body: some View {
        let binding = Binding<String>(
            get: { editing && lastNodeID == nodeID ? draft : name },
            set: { newText in
                editing = true
                lastNodeID = nodeID
                draft = newText
            }
        )
        return TextField(
            text: binding,
            selectionOnFocus: .all,
            onCancel: { editing = false },
            onSubmit: {
                onCommit(draft)
                editing = false
            }
        )
        .frame(height: .pt(26))
    }
}

private struct CollapsibleSection<Content: View>: View {
    let title: String
    let content: Content
    @State private var expanded: Bool

    init(title: String, initiallyExpanded: Bool = true, @ViewBuilder content: () -> Content) {
        self.title = title
        self.content = content()
        self._expanded = State(wrappedValue: initiallyExpanded)
    }

    var body: some View {
        VStack(spacing: 6) {
            HStack(padding: 0, alignment: .center, spacing: 6, onClick: { expanded.toggle() }) {
                Text(expanded ? "▾" : "▸", color: Theme.current.textDim)
                Text(title.uppercased(), color: Theme.current.textDim)
                Spacer()
            }
            .padding(EdgeInsets(top: 4, leading: 2, bottom: 4, trailing: 2))
            .hoverBackground(Theme.current.hover)
            .cornerRadius(4)
            .cursor(.pointer)
            if expanded {
                VStack(spacing: 8) {
                    content
                }
                .padding(EdgeInsets(top: 2, leading: 2, bottom: 4, trailing: 2))
            }
        }
    }
}

private struct MaterialSection: View {
    let session: ForgeSession

    var body: some View {
        let em = session.scene.selectedEmissive
        let met = session.scene.selectedMetallic
        let rough = session.scene.selectedRoughness
        let colorBinding = Binding<Color>(
            get: {
                let c = session.scene.selectedColor
                return Color(r: c.x, g: c.y, b: c.z, a: c.w)
            },
            set: { nextColor in
                let next = Vec4(nextColor.r, nextColor.g, nextColor.b, max(nextColor.a, 0.05))
                session.setMaterial(
                    color: next, emissive: session.scene.selectedEmissive,
                    metallic: session.scene.selectedMetallic, roughness: session.scene.selectedRoughness
                )
            }
        )
        return VStack(spacing: 8) {
            ColorPicker(color: colorBinding, showsAlpha: true, showsHex: true)
            FluidSlider(label: "Emissive", value: em, range: 0...1, decimals: 2) {
                session.setMaterial(
                    color: session.scene.selectedColor, emissive: $0,
                    metallic: session.scene.selectedMetallic, roughness: session.scene.selectedRoughness
                )
            }
            FluidSlider(label: "Metallic", value: met, range: 0...1, decimals: 2) {
                session.setMaterial(
                    color: session.scene.selectedColor, emissive: session.scene.selectedEmissive,
                    metallic: $0, roughness: session.scene.selectedRoughness
                )
            }
            FluidSlider(label: "Roughness", value: rough, range: 0.04...1, decimals: 2) {
                session.setMaterial(
                    color: session.scene.selectedColor, emissive: session.scene.selectedEmissive,
                    metallic: session.scene.selectedMetallic, roughness: $0
                )
            }
        }
    }
}

/// Which script the selected node runs, and its parameters.
///
/// The choices are what the loaded library exports. A bound name the
/// library lacks stays listed, so the binding is visible and can be
/// removed. Changing the script clears the parameters, because one
/// script's are rarely another's: the new one starts from its defaults.
private struct ScriptSection: View {
    let session: ForgeSession
    let entry: SceneSummary.Entry

    @State private var draft = ""
    @State private var editing = false
    @State private var lastNodeID: Int32 = -1

    var body: some View {
        let names = session.scripts?.names ?? []
        var items = [ComboBoxItem("None", tag: "")]
        items += names.map { ComboBoxItem($0, tag: $0) }
        if !entry.script.isEmpty, !names.contains(entry.script) {
            items.append(ComboBoxItem(entry.script, tag: entry.script, detail: "not in library"))
        }
        let parameters = session.scene.selectedScriptParameters
        let text = Binding<String>(
            get: { editing && lastNodeID == entry.id ? draft : parameters },
            set: {
                editing = true
                lastNodeID = entry.id
                draft = $0
            }
        )
        let problem = session.scene.selectedScriptProblem
        let fields = session.fields(of: entry.script)
        return VStack(spacing: 8) {
            HStack(alignment: .center, spacing: 6) {
                Text("Script", color: Theme.current.textDim)
                Spacer()
                ComboBox(
                    selection: Binding<String>(
                        get: { entry.script },
                        set: { name in
                            guard name != entry.script else { return }
                            editing = false
                            session.setScript(name: name, parameters: "")
                        }
                    ),
                    items: items,
                    width: .pt(150)
                )
                .agentId("script-name")
            }
            if let fields, !fields.isEmpty {
                ForEach(fields, id: \.name) { field in
                    ScriptFieldControl(session: session, nodeID: entry.id, script: entry.script, field: field)
                }
            }
            // The text itself, for a script the library does not describe:
            // one it lacks, or none loaded.
            if !entry.script.isEmpty, fields == nil {
                TextField(
                    text: text,
                    placeholder: "name = value; …",
                    onCancel: { editing = false },
                    onSubmit: {
                        session.setScript(name: entry.script, parameters: draft)
                        editing = false
                    }
                )
                .frame(height: .pt(26))
                .agentId("script-parameters")
            }
            if !problem.isEmpty {
                Text(problem, color: ForgeColors.warning)
                    .agentId("script-problem")
            } else if session.scripts == nil {
                Text(session.canBuild ? "Scripts are not loaded yet." : "This project has no Scripts package.",
                     color: Theme.current.textDim)
            }
        }
    }
}

/// One `@Param` of the selected node's script, as the control its kind
/// calls for. Every change writes the whole parameter text back, leaving
/// out fields at their default.
private struct ScriptFieldControl: View {
    let session: ForgeSession
    let nodeID: Int32
    let script: String
    let field: ScriptField

    var body: some View {
        let parameters = ScriptParameters(parsing: session.scene.selectedScriptParameters)
        let value = parameters.value(of: field)
        let numbers = ScriptParameters.numbers(value) ?? ScriptParameters.numbers(field.default) ?? [0]
        return VStack(spacing: 4) {
            control(value: value, numbers: numbers)
            if let help = field.help {
                Text(help, color: Theme.current.textDim)
            }
        }
        .agentId("script-field-\(field.name)")
    }

    private func write(_ value: String) {
        var parameters = ScriptParameters(parsing: session.scene.selectedScriptParameters)
        parameters.set(field, value)
        session.setScript(name: script, parameters: parameters.text)
    }

    private func writeNumbers(_ values: [Float]) {
        write(values.map { ScriptParameters.format($0, integer: field.integer) }.joined(separator: " "))
    }

    @ViewBuilder
    private func control(value: String, numbers: [Float]) -> some View {
        switch field.kind {
        case .number:
            if let min = field.min, let max = field.max {
                FluidSlider(
                    label: field.label, value: numbers[0], range: Float(min)...Float(max),
                    step: field.integer && field.logarithmic != true ? 1 : nil,
                    decimals: field.integer ? 0 : (max - min <= 2 ? 3 : 2),
                    logarithmic: field.logarithmic == true
                ) { writeNumbers([field.integer ? $0.rounded() : $0]) }
            } else {
                VStack(spacing: 6) {
                    Text(field.label, color: Theme.current.textSecondary)
                    AxisField(axis: "", accent: Theme.current.textSecondary, value: numbers[0], nodeID: nodeID) {
                        writeNumbers([field.integer ? $0.rounded() : $0])
                    }
                }
            }
        case .vector:
            let v = numbers.count >= 3 ? numbers : Array(repeating: numbers[0], count: 3)
            TransformSection(title: field.label, x: v[0], y: v[1], z: v[2], nodeID: nodeID) { x, y, z in
                writeNumbers([x, y, z] + (field.components == 4 ? [numbers.count == 4 ? numbers[3] : 1] : []))
            }
        case .color:
            let alpha = field.components == 4
            VStack(spacing: 6) {
                Text(field.label, color: Theme.current.textSecondary)
                ColorPicker(
                    color: Binding<Color>(
                        get: {
                            let c = numbers.count >= 3 ? numbers : [1, 1, 1]
                            return Color(r: c[0], g: c[1], b: c[2], a: c.count >= 4 ? c[3] : 1)
                        },
                        set: { writeNumbers([$0.r, $0.g, $0.b] + (alpha ? [$0.a] : [])) }
                    ),
                    showsAlpha: alpha, showsHex: true
                )
            }
        case .bool:
            let on = value == "true"
            HStack(alignment: .center, spacing: 6) {
                Text(field.label, color: Theme.current.textSecondary)
                Spacer()
                Button(on ? "On" : "Off", style: ButtonStyle(
                    background: on ? Theme.current.selectionFill : Theme.current.background,
                    hover: on ? Theme.current.selectionFill : Theme.current.hover,
                    cornerRadius: 6, padding: 6
                )) { write(on ? "false" : "true") }
            }
        case .choice, .node:
            let names = field.kind == .node
                ? [""] + session.scene.nodes.map(\.name).filter { !$0.isEmpty }
                : field.options ?? []
            var seen = Set<String>()
            let items = names.filter { seen.insert($0).inserted }.map {
                ComboBoxItem($0.isEmpty ? "None" : $0, tag: $0)
            } + (names.contains(value) ? [] : [ComboBoxItem(value, tag: value, detail: "missing")])
            HStack(alignment: .center, spacing: 6) {
                Text(field.label, color: Theme.current.textSecondary)
                Spacer()
                ComboBox(selection: Binding<String>(get: { value }, set: { write($0) }),
                         items: items, width: .pt(150))
            }
        case .text:
            VStack(spacing: 6) {
                Text(field.label, color: Theme.current.textSecondary)
                ScriptTextField(value: value, key: "\(nodeID).\(field.name)") { write($0) }
            }
        }
    }
}

/// A text field that applies on Enter: a name half typed is not sent.
private struct ScriptTextField: View {
    let value: String
    let key: String
    let onCommit: (String) -> Void

    @State private var draft = ""
    @State private var editing = false
    @State private var lastKey = ""

    var body: some View {
        TextField(
            text: Binding<String>(
                get: { editing && lastKey == key ? draft : value },
                set: {
                    editing = true
                    lastKey = key
                    draft = $0
                }
            ),
            onCancel: { editing = false },
            onSubmit: {
                // `;` ends a parameter; the script could not read it back.
                onCommit(draft.replacingOccurrences(of: ";", with: ","))
                editing = false
            }
        )
        .frame(height: .pt(26))
    }
}

/// What makes a volume's wax move.
private struct WaxSection: View {
    let session: ForgeSession

    var body: some View {
        HStack(alignment: .center, spacing: 6) {
            Text("Simulation", color: Theme.current.textDim)
            Spacer()
            ComboBox(
                selection: Binding<VolumeModel>(
                    get: { session.scene.selectedModel ?? .fluid },
                    set: { session.setVolumeModel($0) }
                ),
                items: [
                    ComboBoxItem("Particles", tag: .fluid),
                    ComboBoxItem("Metaballs", tag: .lamp),
                ],
                width: .pt(136)
            )
            .agentId("wax-simulation")
        }
    }
}

/// The light under a volume's wax: it lights the room through the bottle,
/// and the wax glows with it.
private struct BulbSection: View {
    let session: ForgeSession

    var body: some View {
        VStack(spacing: 6) {
            FluidSlider(
                label: "Intensity", value: session.scene.selectedBulbIntensity,
                range: 0...10, decimals: 2
            ) {
                session.setBulbIntensity($0)
            }
        }
    }
}

private struct FluidPhysicsSection: View {
    let session: ForgeSession

    var body: some View {
        let f = session.scene.selectedFluid
        let style = ButtonStyle(
            background: Theme.current.background, hover: Theme.current.hover,
            cornerRadius: 6, padding: 6
        )
        return VStack(spacing: 8) {
            HStack(alignment: .center, spacing: 6) {
                Spacer()
                Button("Defaults", style: style) {
                    session.setFluidParams(FluidParams())
                }
            }
            FluidSlider(
                label: "Speed (steps/frame)", value: Float(f.steps),
                range: 1...8, step: 1, decimals: 0
            ) {
                var next = session.scene.selectedFluid
                next.steps = UInt32(max(1, min(8, $0.rounded())))
                session.setFluidParams(next)
            }
            FluidSlider(label: "Heater power", value: f.heaterPower, range: 0...2.5, decimals: 2) {
                var next = session.scene.selectedFluid
                next.heaterPower = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Glass cooling", value: f.glassCooling, range: 0...2.5, decimals: 2) {
                var next = session.scene.selectedFluid
                next.glassCooling = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Room temperature", value: f.roomTemp, range: 0...0.5, decimals: 2) {
                var next = session.scene.selectedFluid
                next.roomTemp = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Buoyancy (g·Δβ)", value: f.buoyancy, range: 0...8.0, decimals: 2) {
                var next = session.scene.selectedFluid
                next.buoyancy = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Crossover temp T*", value: f.crossoverTemp, range: 0.2...0.8, decimals: 2) {
                var next = session.scene.selectedFluid
                next.crossoverTemp = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Surface tension σ", value: f.surfaceTension, range: 0...1.5, decimals: 2) {
                var next = session.scene.selectedFluid
                next.surfaceTension = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Cohesion", value: f.cohesion, range: 0...1.5, decimals: 2) {
                var next = session.scene.selectedFluid
                next.cohesion = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Hot wax drag", value: f.hotWaxDrag, range: 0...3.0, decimals: 2) {
                var next = session.scene.selectedFluid
                next.hotWaxDrag = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Viscosity vs temp", value: f.viscositySensitivity, range: 0...5.0, decimals: 2) {
                var next = session.scene.selectedFluid
                next.viscositySensitivity = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Liquid drag", value: f.liquidDrag, range: 0...3.0, decimals: 2) {
                var next = session.scene.selectedFluid
                next.liquidDrag = $0
                session.setFluidParams(next)
            }
            FluidSlider(label: "Wax heat diffusion", value: f.waxHeatDiffusion, range: 0...1.0, decimals: 2) {
                var next = session.scene.selectedFluid
                next.waxHeatDiffusion = $0
                session.setFluidParams(next)
            }
        }
    }
}

private struct FluidSlider: View {
    let label: String
    let value: Float
    let range: ClosedRange<Float>
    var step: Float? = nil
    var decimals: Int = 2
    var logarithmic = false
    let onChange: (Float) -> Void

    var body: some View {
        let lower = range.lowerBound
        let upper = range.upperBound
        // From a positive lower end, equal travel per factor (log). From
        // zero, log1p, which keeps zero reachable (a light switched off).
        let ratio = logarithmic && lower > 0
        let sliderRange: ClosedRange<Float> = ratio ? log(lower)...log(upper)
            : logarithmic ? 0...log1p(upper - lower) : range
        let binding = Binding<Float>(
            get: {
                ratio ? log(min(max(value, lower), upper))
                    : logarithmic ? log1p(max(0, value - lower)) : value
            },
            set: { position in
                guard logarithmic else {
                    onChange(position)
                    return
                }
                if position >= sliderRange.upperBound {
                    onChange(upper)
                } else if position <= sliderRange.lowerBound {
                    onChange(lower)
                } else {
                    onChange(ratio ? exp(position) : lower + expm1(position))
                }
            }
        )
        let formatted = decimals == 0
            ? String(Int(value.rounded()))
            : String(format: "%.\(decimals)f", value)
        return VStack(spacing: 2) {
            HStack(alignment: .center, spacing: 4) {
                Text(label, color: Theme.current.textSecondary, lineLimit: 1)
                Spacer()
                Text(formatted, color: ForgeColors.warning, lineLimit: 1)
            }
            Slider(value: binding, in: sliderRange, step: logarithmic ? nil : step)
        }
    }
}

/// The Spring brush's controls: the flow, and the selected node's springs.
private struct SpringSection: View {
    let session: ForgeSession
    let btn: ButtonStyle
    let activeBtn: ButtonStyle

    static func flowText(_ flow: Float) -> String {
        String(format: flow < 10 ? "%.1f m³/s" : "%.0f m³/s", flow)
    }

    var body: some View {
        let springs = session.scene.selectedVoxel.springs
        let chosen = Int(session.scene.selectedSpring)
        VStack(spacing: 6) {
            FluidSlider(
                label: springs.indices.contains(chosen) ? "Flow of Spring \(chosen + 1), m³/s" : "Flow, m³/s",
                value: session.springFlow,
                range: WaterSpring.flowRange,
                decimals: 1,
                logarithmic: true
            ) { session.setSpringFlow($0) }
            .agentId("spring-flow")
            if springs.isEmpty {
                Text("Click the ground to place a spring", color: Theme.current.textDim)
            }
            ForEach(Array(springs.enumerated()), id: \.offset) { pair in
                let index = pair.offset
                HStack(alignment: .center, spacing: 6) {
                    Button("Spring \(index + 1)  \(Self.flowText(pair.element.flow))",
                           style: index == chosen ? activeBtn : btn) {
                        session.showSpring(index)
                    }
                    .agentId("spring-\(index)")
                    Spacer()
                    Button("Remove", style: btn) { session.removeSpring(index) }
                        .agentId("spring-remove-\(index)")
                }
            }
        }
    }
}

private struct TransformSection: View {
    let title: String
    let x: Float
    let y: Float
    let z: Float
    let nodeID: Int32
    let onChange: (Float, Float, Float) -> Void

    var body: some View {
        VStack(spacing: 6) {
            Text(title, color: Theme.current.textSecondary)
            AxisField(axis: "X", accent: ForgeColors.axisX, value: x, nodeID: nodeID) {
                onChange($0, y, z)
            }
            AxisField(axis: "Y", accent: ForgeColors.axisY, value: y, nodeID: nodeID) {
                onChange(x, $0, z)
            }
            AxisField(axis: "Z", accent: ForgeColors.axisZ, value: z, nodeID: nodeID) {
                onChange(x, y, $0)
            }
        }
    }
}

private struct AxisField: View {
    let axis: String
    let accent: Color
    let value: Float
    let nodeID: Int32
    let onCommit: (Float) -> Void

    @State private var draft: String = ""
    @State private var editing = false
    @State private var lastValue: Float = .nan
    @State private var lastNodeID: Int32 = -1

    var body: some View {
        let binding = Binding<String>(
            get: {
                if editing, lastNodeID == nodeID, abs(value - lastValue) < 1e-3 {
                    return draft
                }
                return formatCoordinate(value)
            },
            set: { newText in
                editing = true
                draft = newText
                lastNodeID = nodeID
                if let parsed = Float(newText.trimmingCharacters(in: .whitespaces)), parsed.isFinite {
                    lastValue = parsed
                    onCommit(parsed)
                } else {
                    lastValue = value
                }
            }
        )
        return HStack(alignment: .center, spacing: 6) {
            Text(axis, color: accent)
                .frame(width: .pt(14))
            TextField(
                text: binding,
                selectionOnFocus: .all,
                onCancel: { editing = false },
                onSubmit: {
                    if let parsed = Float(draft.trimmingCharacters(in: .whitespaces)), parsed.isFinite {
                        lastValue = parsed
                        onCommit(parsed)
                    }
                    editing = false
                }
            )
            .flexGrow(1)
            .frame(height: .pt(26))
        }
    }

    private func formatCoordinate(_ v: Float) -> String {
        let cleaned = abs(v) < 0.0005 ? 0 : v
        return String(format: "%.2f", cleaned)
    }
}

/// CMS Voxel & CSG sculpt inspector controls.
private struct VoxelSection: View {
    @Bindable var session: ForgeSession

    private var seedBinding: Binding<UInt32> {
        Binding(
            get: { session.voxelSeed },
            set: { session.applyVoxelConfig(seed: $0) }
        )
    }

    private var depthBinding: Binding<Int32> {
        Binding(
            get: { session.voxelDepth },
            set: { session.applyVoxelConfig(brickDepth: $0) }
        )
    }

    private var materialBinding: Binding<UInt8> {
        Binding(
            get: { session.sculptMaterial },
            set: { session.setSculpt(material: $0) }
        )
    }

    private var lodLevelBinding: Binding<Int32> {
        Binding(
            get: { session.voxelLodLevel },
            set: { session.applyVoxelLod(uniformLevel: $0) }
        )
    }

    var body: some View {
        let btn = ButtonStyle(
            background: Theme.current.background,
            hover: Theme.current.hover,
            foreground: Theme.current.textPrimary,
            cornerRadius: 5,
            padding: 6
        )
        let activeBtn = ButtonStyle(
            background: Theme.current.accent,
            hover: Theme.current.accent,
            foreground: Theme.current.textPrimary,
            cornerRadius: 5,
            padding: 6
        )
        VStack(spacing: 8) {
            HStack(alignment: .center, spacing: 6) {
                Text("Seed", color: Theme.current.textSecondary)
                Spacer()
                ComboBox(
                    selection: seedBinding,
                    items: [
                        ComboBoxItem("Planet", tag: VoxelConfig.planet.seed),
                        ComboBoxItem("Moon", tag: VoxelConfig.moon.seed),
                        ComboBoxItem("Terrain", tag: UInt32(7)),
                        ComboBoxItem("Spiky Mountains", tag: UInt32(8)),
                        ComboBoxItem("Box", tag: UInt32(0)),
                        ComboBoxItem("Sphere", tag: UInt32(1)),
                        ComboBoxItem("Torus", tag: UInt32(2)),
                        ComboBoxItem("Combo", tag: UInt32(3)),
                        ComboBoxItem("Smooth Union", tag: UInt32(4)),
                        ComboBoxItem("Saddle", tag: UInt32(5)),
                    ],
                    width: .pt(130)
                )
            }
            HStack(alignment: .center, spacing: 6) {
                Text("Resolution", color: Theme.current.textSecondary)
                Spacer()
                ComboBox(
                    selection: depthBinding,
                    items: session.planetSelected ? [
                        ComboBoxItem("8,192³", tag: Int32(10)),
                        ComboBoxItem("16,384³", tag: Int32(11)),
                        ComboBoxItem("32,768³", tag: Int32(12)),
                        ComboBoxItem("65,536³", tag: Int32(13)),
                        ComboBoxItem("131,072³", tag: Int32(14)),
                    ] : [
                        ComboBoxItem("32³ (Fast)", tag: Int32(2)),
                        ComboBoxItem("64³ (Medium)", tag: Int32(3)),
                        ComboBoxItem("128³ (High)", tag: Int32(4)),
                        ComboBoxItem("256³ (Ultra)", tag: Int32(5)),
                        ComboBoxItem("512³ (Max)", tag: Int32(6)),
                    ],
                    width: .pt(130)
                )
            }
            FluidSlider(
                label: "Extent",
                value: session.voxelExtent,
                range: session.planetSelected ? 1024.0...32_768.0 : 8.0...1024.0,
                decimals: 0
            ) { session.applyVoxelConfig(extent: $0) }
            if session.planetSelected {
                FluidSlider(label: "Gravity (m/s²)", value: session.voxelGravity, range: VoxelConfig.gravityRange,
                            decimals: 2, logarithmic: true) { session.applyVoxelGravity($0) }
                if !session.moonSelected { HStack(alignment: .center, spacing: 6) {
                    Text("Ocean", color: Theme.current.textSecondary)
                    Spacer()
                    Button("Off", style: session.voxelSeaLevel == nil ? activeBtn : btn) {
                        session.applyVoxelSeaLevel(nil)
                    }
                    Button("On", style: session.voxelSeaLevel != nil ? activeBtn : btn) {
                        session.applyVoxelSeaLevel(session.voxelSeaLevel ?? 0)
                    }
                } }
                if let level = session.voxelSeaLevel {
                    FluidSlider(
                        label: "Sea Level",
                        value: level,
                        range: -1000.0...1500.0,
                        decimals: 0
                    ) { session.applyVoxelSeaLevel($0) }
                }
                HStack(alignment: .center, spacing: 6) {
                    Text("Day and Night", color: Theme.current.textSecondary)
                    Spacer()
                    Button("Off", style: session.scene.sky == nil ? activeBtn : btn) { session.applySky(nil) }
                        .agentId("sky-off")
                    Button("On", style: session.scene.sky != nil ? activeBtn : btn) {
                        session.applySky(session.scene.sky ?? SkySettings())
                    }
                    .agentId("sky-on")
                }
                if let sky = session.scene.sky {
                    FluidSlider(label: "Hour", value: session.skyHour ?? 12, range: 0...24, decimals: 1) {
                        session.applySkyHour($0)
                    }
                    FluidSlider(label: "Day (minutes)", value: sky.dayMinutes, range: 1...1440, decimals: 0, logarithmic: true) {
                        var next = sky
                        next.dayMinutes = $0
                        session.applySky(next)
                    }
                    FluidSlider(label: "Axis Lean (°)", value: sky.tiltDegrees, range: 0...60, decimals: 0) {
                        var next = sky
                        next.tiltDegrees = $0
                        session.applySky(next)
                    }
                    FluidSlider(label: "Sky Speed", value: sky.speed, range: 0...200, decimals: 0, logarithmic: true) {
                        var next = sky
                        next.speed = $0
                        session.applySky(next)
                    }
                }
            }
            HStack(alignment: .center, spacing: 6) {
                Text("Mesher", color: Theme.current.textSecondary)
                Spacer()
                Button("CMS", style: !session.voxelDualContour ? activeBtn : btn) {
                    session.applyVoxelMesher(dualContour: false)
                }
                Button("DC", style: session.voxelDualContour ? activeBtn : btn) {
                    session.applyVoxelMesher(dualContour: true)
                }
                Button("CPU", style: !session.voxelUseGpu ? activeBtn : btn) {
                    session.applyVoxelMesher(useGpu: false)
                }
                Button("GPU", style: session.voxelUseGpu ? activeBtn : btn) {
                    session.applyVoxelMesher(useGpu: true)
                }
            }
            Divider()
            HStack(alignment: .center, spacing: 6) {
                Button(session.sculptActive ? "Sculpting" : "Sculpt",
                       style: session.sculptActive ? activeBtn : btn) {
                    session.setSculpt(active: !session.sculptActive)
                }
                Button(ForgeSession.sculptOpLabels[Int(session.sculptOp) % ForgeSession.sculptOpLabels.count], style: btn) {
                    session.setSculpt(op: (session.sculptOp + 1) % ForgeSession.sculptOps)
                }
                if !session.springBrush {
                    Button(ForgeView.shapeLabels[Int(session.sculptShape) % 3], style: btn) {
                        session.setSculpt(shape: (session.sculptShape + 1) % 3)
                    }
                }
            }
            if session.springBrush {
                SpringSection(session: session, btn: btn, activeBtn: activeBtn)
            } else {
                HStack(alignment: .center, spacing: 6) {
                    Text("Placement", color: Theme.current.textSecondary)
                    Spacer()
                    Button("Surface", style: session.sculptPlacement == 0 ? activeBtn : btn) {
                        session.setSculpt(placement: 0)
                    }
                    Button("Free", style: session.sculptPlacement == 1 ? activeBtn : btn) {
                        session.setSculpt(placement: 1)
                    }
                }
                if session.sculptShape == 2 {
                    HStack(alignment: .center, spacing: 6) {
                        Text("Stamp", color: Theme.current.textSecondary)
                        Spacer()
                        Button(session.stampLoading ? "Baking…" : (session.stampName ?? "Load…"),
                               style: btn, isEnabled: !session.stampLoading) {
                            session.loadStampDialog()
                        }
                    }
                }
                if session.sculptPlacement == 1 {
                    FluidSlider(
                        label: "Distance",
                        value: session.sculptDistance,
                        range: 1.0...max(4096.0, session.sculptRadius * 8.0),
                        decimals: 0
                    ) { session.setSculpt(distance: $0) }
                    FluidSlider(
                        label: "Yaw",
                        value: session.sculptYaw,
                        range: 0...360,
                        step: 5,
                        decimals: 0
                    ) { session.setSculpt(yaw: $0) }
                    FluidSlider(
                        label: "Pitch",
                        value: session.sculptPitch,
                        range: -180...180,
                        step: 5,
                        decimals: 0
                    ) { session.setSculpt(pitch: $0) }
                    FluidSlider(
                        label: "Roll",
                        value: session.sculptRoll,
                        range: -180...180,
                        step: 5,
                        decimals: 0
                    ) { session.setSculpt(roll: $0) }
                    HStack(alignment: .center, spacing: 6) {
                        Button("Reset Rotation", style: btn) {
                            session.setSculpt(yaw: 0, pitch: 0, roll: 0)
                        }
                        Spacer()
                    }
                } else {
                    let offsetRange = max(1.0, session.sculptRadius)
                    HStack(alignment: .center, spacing: 6) {
                        FluidSlider(
                            label: "Vertical Offset",
                            value: session.sculptVerticalOffset,
                            range: -offsetRange...offsetRange,
                            decimals: offsetRange >= 50 ? 0 : 1
                        ) { session.setSculpt(verticalOffset: $0) }
                        Button("0", style: btn) {
                            session.setSculpt(verticalOffset: 0)
                        }
                    }
                    if session.sculptShape == 1 || session.sculptShape == 2 {
                        FluidSlider(
                            label: session.sculptShape == 2 ? "Stamp Yaw" : "Box Yaw",
                            value: session.sculptYaw,
                            range: 0...360,
                            step: 5,
                            decimals: 0
                        ) { session.setSculpt(yaw: $0) }
                    }
                }
                HStack(alignment: .center, spacing: 6) {
                    Text("Material", color: Theme.current.textSecondary)
                    Spacer()
                    ComboBox(
                        selection: materialBinding,
                        items: [
                            ComboBoxItem("Auto", tag: UInt8(0)),
                            ComboBoxItem("Rock", tag: UInt8(1)),
                            ComboBoxItem("Dirt", tag: UInt8(2)),
                            ComboBoxItem("Snow", tag: UInt8(3)),
                            ComboBoxItem("Ice", tag: UInt8(4)),
                        ],
                        width: .pt(130)
                    )
                }
                FluidSlider(
                    label: session.sculptShape == 2 ? "Stamp Size" : "Brush Radius",
                    value: session.sculptRadius,
                    // Up to 4096 so large features (volcanoes, mountain ranges) can
                    // be stamped onto a planet.
                    range: session.sculptShape == 2
                        ? 1.0...4096.0
                        : (session.planetSelected ? 1.0...4096.0 : 0.5...64.0),
                    decimals: session.sculptShape == 2 || session.planetSelected ? 0 : 1
                ) { session.setSculpt(radius: $0) }
                HStack(alignment: .center, spacing: 6) {
                    Button("Undo Stroke", style: btn) { session.sculptUndo() }
                    Spacer()
                }
            }
            Divider()
            if session.planetSelected {
                Text("View LOD", color: Theme.current.textSecondary)
            } else {
                HStack(alignment: .center, spacing: 6) {
                    Text("LOD Level", color: Theme.current.textSecondary)
                    Spacer()
                    ComboBox(
                        selection: lodLevelBinding,
                        items: [
                            ComboBoxItem("Full detail", tag: Int32(-1)),
                            ComboBoxItem("Level 0", tag: Int32(0)),
                            ComboBoxItem("Level 1", tag: Int32(1)),
                            ComboBoxItem("Level 2", tag: Int32(2)),
                            ComboBoxItem("Level 3", tag: Int32(3)),
                            ComboBoxItem("Level 4", tag: Int32(4)),
                        ],
                        width: .pt(130)
                    )
                }
                HStack(alignment: .center, spacing: 6) {
                    // View LOD replaces the shape test in the cut (see
                    // BrickCut::coarseEnough), so Adaptive does nothing while it is
                    // on. Its setting is kept and applies again once View LOD is off.
                    Button("Adaptive 2:1",
                           style: session.voxelAdaptiveLod ? activeBtn : btn,
                           isEnabled: !session.voxelViewLod) {
                        session.applyVoxelLod(adaptive: !session.voxelAdaptiveLod)
                    }
                    Button("View LOD",
                           style: session.voxelViewLod ? activeBtn : btn) {
                        session.applyVoxelLod(viewLod: !session.voxelViewLod)
                    }
                }
            }
            if session.voxelViewLod {
                FluidSlider(
                    label: "Pixel Error",
                    value: session.voxelPixelError,
                    range: session.planetSelected ? 16.0...64.0 : 0.5...32.0,
                    decimals: 1
                ) { session.applyVoxelLod(pixelError: $0) }
            }
            Divider()
            Text("DEBUG OVERLAY", color: Theme.current.textDim)
            HStack(alignment: .center, spacing: 6) {
                Button("Bricks",
                       style: session.voxelShowBricks ? activeBtn : btn) {
                    session.applyVoxelDebug(showBricks: !session.voxelShowBricks)
                }
                Button("Octree",
                       style: session.voxelShowOctree ? activeBtn : btn) {
                    session.applyVoxelDebug(showOctree: !session.voxelShowOctree)
                }
                Button("Contours",
                       style: session.voxelShowContours ? activeBtn : btn) {
                    session.applyVoxelDebug(showContours: !session.voxelShowContours)
                }
                Button("Water",
                       style: session.voxelShowWater ? activeBtn : btn) {
                    session.applyVoxelDebug(showWater: !session.voxelShowWater)
                }
            }
            if session.voxelShowWater {
                VStack(spacing: 2) {
                    Text("■ Asleep", color: Color(r: 0.30, g: 0.55, b: 1.00))
                    Text("■ Awake", color: Color(r: 0.30, g: 0.95, b: 0.40))
                    Text("■ Costly: sets the tick's substeps", color: Color(r: 1.00, g: 0.25, b: 0.20))
                }
            }
            if let islands = session.waterIslands[session.scene.selected] {
                Divider()
                Text("WATER ISLANDS (\(islands.count))", color: Theme.current.textDim)
                // The largest; a pour's spray can leave hundreds of puddles.
                VStack(spacing: 2) {
                    ForEach(Array(islands.prefix(12).enumerated()), id: \.offset) { pair in
                        let k = pair.offset, island = pair.element
                        let state = island.costlyTiles > 0 ? " · \(island.costlyTiles) costly"
                            : island.awakeTiles == 0 ? " · asleep" : ""
                        Button(String(format: "#%d  %.0f m³ · %u tiles (%u awake)", k + 1, island.volumeM3,
                                      island.tiles, island.awakeTiles) + state, style: btn) {
                            session.focusWaterIsland(island)
                        }
                    }
                    if islands.count > 12 {
                        Text("+\(islands.count - 12) smaller", color: Theme.current.textDim)
                    }
                }
            }
            if session.voxelShowBricks {
                let counts = session.voxelStats[session.scene.selected]?.reasonCounts ?? []
                let cnt: (Int) -> UInt32 = { $0 < counts.count ? counts[$0] : 0 }
                VStack(spacing: 2) {
                    Text("■ Coarsest: \(cnt(0))", color: Color(r: 0.30, g: 0.90, b: 0.40))
                    Text("■ 2nd Crossing: \(cnt(1))", color: Color(r: 0.95, g: 0.25, b: 0.25))
                    Text("■ Normal Angle: \(cnt(2))", color: Color(r: 1.00, g: 0.60, b: 0.15))
                    Text("■ View Error: \(cnt(3))", color: Color(r: 0.95, g: 0.90, b: 0.25))
                    Text("■ 2:1 Balance: \(cnt(4))", color: Color(r: 0.80, g: 0.35, b: 0.95))
                    Text("■ Fixed: \(cnt(5))", color: Color(r: 0.35, g: 0.72, b: 0.95))
                }
            }
            if let st = session.voxelStats[session.scene.selected] {
                Divider()
                VStack(spacing: 2) {
                    Text("\(st.cellsPerSide)³ cells · cell \(String(format: "%.2f", st.cellSize))",
                         color: Theme.current.textDim)
                    Text("\(st.triangles) tris · \(st.cachedBricks) bricks (\(st.remeshedBricks) remeshed)",
                         color: Theme.current.textDim)
                    if st.usingGpu {
                        let tag = session.voxelDualContour ? "DC GPU" : "CMS GPU"
                        Text(String(format: "[\(tag)] stage %.2f ms · gpu %.2f ms · edits %u",
                                    st.remeshMs, st.gpuMs, st.edits),
                             color: Theme.current.textDim)
                    } else {
                        let tag = session.voxelDualContour ? "DC CPU" : "CMS CPU"
                        Text(String(format: "[\(tag)] remesh %.2f ms · asm %.2f ms · edits %u",
                                    st.remeshMs, st.assembleMs, st.edits),
                             color: Theme.current.textDim)
                    }
                    if st.openLoops > 0 {
                        Text("open loops: \(st.openLoops)", color: ForgeColors.warning)
                    }
                }
            }
        }
    }
}

/// The theme has no colour for trouble; these read on both of its panels.
enum ForgeColors {
    static let error = Color(r: 0.94, g: 0.42, b: 0.40)
    static let warning = Color(r: 0.92, g: 0.70, b: 0.32)
    static let axisX = Color(r: 0.95, g: 0.28, b: 0.26)
    static let axisY = Color(r: 0.28, g: 0.84, b: 0.38)
    static let axisZ = Color(r: 0.32, g: 0.58, b: 0.98)
}
