import Foundation
import LavaForgeAPI
import LavaForgeCore
import LavaUI
import Observation

/// What the window shows about the engine. Written on the main thread only,
/// by `EngineLink`'s and `ScriptBuilder`'s callbacks.
@Observable
final class ForgeSession: @unchecked Sendable {
    enum Build: Equatable {
        case none
        case building
        case built
        case failed(log: String)
    }

    var status: EngineLink.Status = .starting
    var scene = SceneSummary(nodes: [], selected: -1, paused: false)
    var notice: String?
    var framesPerSecond = 0
    var fullscreen = false

    /// The project's folder; nil when LavaForge was started without one.
    let project: String?
    var build = Build.none
    /// What the engine last said it loaded; nil while it has none.
    var scripts: ForgeScripts?
    /// The build log is open below the viewport.
    var showsBuildLog = false
    /// The library the engine was running when it died. A restarted engine
    /// comes up without it, rather than loading it and dying again — until
    /// a build makes a new one.
    var heldBack: LibraryStamp?

    struct LibraryStamp: Equatable {
        var path: String
        var modified: Date?

        init(_ path: String) {
            self.path = path
            modified = (try? FileManager.default.attributesOfItem(atPath: path))?[.modificationDate] as? Date
        }
    }

    @ObservationIgnored let link: EngineLink
    @ObservationIgnored private let builder: ScriptBuilder?
    /// The newest library built.
    @ObservationIgnored private var library: String?
    /// The user pressed Crash: that stop is not the scripts' fault.
    @ObservationIgnored private var crashAsked = false
    /// What this engine was asked to load. Set when asking, not when it
    /// answers: a script that traps while being made never lets it answer.
    @ObservationIgnored private var loadAsked: LibraryStamp?

    init(host: any GPUResourceHost, project: String?) {
        self.project = project
        link = EngineLink(host: host)
        builder = project.map { ScriptBuilder(project: $0) }
        link.onStatus = { [unowned self] in statusChanged($0) }
        link.onScene = { [unowned self] in scene = $0 }
        link.onTransform = { [unowned self] node, transform in
            if scene.selected == node {
                scene.selectedTransform = transform
            }
        }
        link.onNotice = { [unowned self] in notice = $0 }
        link.onRate = { [unowned self] in framesPerSecond = $0 }
        builder?.onEvent = { [unowned self] in buildEvent($0) }
    }

    /// Main thread, from the first frame.
    func start() {
        link.start()
        guard let builder else { return }
        guard builder.exists else {
            notice = "No scripts package at \(builder.package) (it needs a Package.swift)."
            return
        }
        builder.start()
    }

    var isRunning: Bool {
        if case .running = status { return true }
        return false
    }

    var canBuild: Bool { builder?.exists ?? false }

    var selectedEntry: SceneSummary.Entry? {
        scene.nodes.first { $0.id == scene.selected }
    }

    func select(_ node: Int32) { link.send("Select") { try await $0.select(node: node) } }

    func setGizmoMode(_ mode: GizmoMode) {
        scene.gizmoMode = mode
        link.send("SetGizmoMode") { try await $0.setGizmoMode(mode: mode.rawValue) }
    }

    func setTransform(_ transform: Transform) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedTransform = transform
        let ft = ForgeTransform(transform)
        link.send("SetTransform") { try await $0.setTransform(node: id, transform: ft) }
    }

    func setFluidParams(_ params: FluidParams) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedFluid = params
        let fp = ForgeFluidParams(params)
        link.send("SetFluidParams") { try await $0.setFluidParams(node: id, params: fp) }
    }

    func hover(x: Float, y: Float) {
        link.sendUnreliable { $0.hover(x: x, y: y) }
    }

    func pointerDown(x: Float, y: Float) {
        link.send("PointerDown") { try await $0.pointerDown(x: x, y: y) }
    }

    func pointerMove(x: Float, y: Float, dx: Float, dy: Float) {
        link.sendUnreliable { $0.pointerMove(x: x, y: y, dx: dx, dy: dy) }
    }

    func pointerUp(x: Float, y: Float, moved: Float) {
        link.send("PointerUp") { try await $0.pointerUp(x: x, y: y, moved: moved) }
    }

    func togglePaused() {
        let paused = !scene.paused
        link.send("SetPaused") { try await $0.setPaused(paused: paused) }
    }

    func toggleFullscreen() {
        guard let set = WindowBridge.setFullscreen else {
            WindowBridge.toggleMaximize?()
            return
        }
        fullscreen.toggle()
        set(fullscreen)
    }

    func leaveFullscreen() {
        guard fullscreen else { return }
        toggleFullscreen()
    }

    func resetScene() { link.send("ResetScene") { try await $0.resetScene() } }

    func buildScripts() { builder?.buildNow() }

    /// Asks for a glTF file and adds it to the scene, selected.
    func importModel() {
        guard let url = FileDialog.openFile(
            title: "Import Model",
            filters: [FileDialog.Filter(name: "glTF models", extensions: ["glb", "gltf"])]
        ) else { return }
        importModel(url.path, select: true)
    }

    private func importModel(_ path: String, select: Bool) {
        link.send("ImportModel") { [self] engine in
            let report = try await engine.importModel(path: path)
            MainQueue.async { [self] in
                if !report.skipped.isEmpty {
                    let file = (path as NSString).lastPathComponent
                    notice = "\(file): skipped \(report.skipped.joined(separator: "; "))"
                }
                if select { self.select(report.root) }
            }
        }
    }

    /// Until scenes are saved in a project, its models are: every `.glb` and
    /// `.gltf` in `Assets/` is imported into each engine that starts, in
    /// name order.
    private func importAssets() {
        guard let project else { return }
        let folder = (project as NSString).appendingPathComponent("Assets")
        let files = (try? FileManager.default.contentsOfDirectory(atPath: folder)) ?? []
        for file in files.sorted() where ["glb", "gltf"].contains((file as NSString).pathExtension.lowercased()) {
            importModel((folder as NSString).appendingPathComponent(file), select: false)
        }
    }

    func crashEngine() {
        crashAsked = true
        link.sendUnreliable { $0.crash() }
    }

    func restartEngine() {
        notice = nil
        link.restart()
    }

    // MARK: - Engine and build events

    private func statusChanged(_ new: EngineLink.Status) {
        status = new
        switch new {
        case .running:
            crashAsked = false
            loadScripts()
            importAssets()
        case .stopped:
            if let loadAsked, !crashAsked {
                heldBack = loadAsked
                notice = "The engine stopped while running the scripts. They stay unloaded until they are "
                    + "rebuilt: fix them and save."
            }
            crashAsked = false
            loadAsked = nil
            scripts = nil
        case .starting, .unsupported:
            loadAsked = nil
            scripts = nil
        }
    }

    private func buildEvent(_ event: ScriptBuilder.Event) {
        switch event {
        case .building:
            build = .building
        case .built(let path):
            build = .built
            showsBuildLog = false
            library = path
            // A build with nothing to do leaves the same file, still held.
            guard heldBack == nil || heldBack != LibraryStamp(path) else { return }
            let wasHeld = heldBack != nil
            heldBack = nil
            // A rebuild after a crash brings the engine back with it.
            if wasHeld, case .stopped = status {
                restartEngine()
            } else {
                loadScripts()
            }
        case .failed(let log):
            build = .failed(log: log)
            showsBuildLog = true
        }
    }

    private func loadScripts() {
        guard isRunning, let library, heldBack == nil else { return }
        loadAsked = LibraryStamp(library)
        link.send("LoadScripts") { [self] engine in
            let report = try await engine.loadScripts(path: library)
            MainQueue.async { [self] in scripts = report }
        }
    }
}
