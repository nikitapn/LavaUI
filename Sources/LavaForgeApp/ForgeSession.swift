import Foundation
import LavaClient
import LavaForgeAPI
import LavaForgeCore
import LavaPaneCore
import LavaUI
import Observation

enum ForgePanel: String, Codable, CaseIterable {
    case scene, properties

    var title: String {
        switch self {
        case .scene: "Scene"
        case .properties: "Properties"
        }
    }
}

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
    private var noticeTask: Task<Void, Never>?
    var notice: String?
    var framesPerSecond = 0
    var fullscreen = false
    private static let dockLayoutSettingKey = "workspace.docks"
    var dockLayout: DockLayout<ForgePanel> {
        didSet {
            if dockLayout != oldValue {
                AppSettings.set(dockLayout, forKey: Self.dockLayoutSettingKey)
            }
        }
    }
    /// Top-right viewport performance HUD overlay (stats + live graphs).
    var showsPerfOverlay = true
    var perfStats: ForgePerfStats?
    var frameTimeHistory: [Float] = []
    var waterTickHistory: [Float] = []
    static let perfHistoryLimit = 96

    /// The project's folder; nil when LavaForge was started without one.
    let project: String?
    /// Active scene file path (`<project>/scene.json` when a project is open).
    var scenePath: String?
    var build = Build.none
    /// What the engine last said it loaded; nil while it has none.
    var scripts: ForgeScripts?
    /// Decoded `ForgeScripts.fields`, for the loaded library's version.
    @ObservationIgnored private var fieldCache: (version: UInt32, byName: [String: [ScriptField]]) = (0, [:])
    /// The build log is open below the viewport.
    var showsBuildLog = false
    /// The library the engine was running when it died. A restarted engine
    /// comes up without it, rather than loading it and dying again — until
    /// a build makes a new one.
    var heldBack: LibraryStamp?

    // MARK: Clip editor (a lamp volume's keyframed scenarios)

    /// The clip editor is open below the viewport.
    var showsClips = false
    /// The viewport's share of the height while the clip editor is open.
    var clipSplit: Float = 0.5
    /// Which of the selected lamp's clips is being edited.
    var clipIndex = 0
    /// The key selected on the timeline, if any.
    var keyIndex: Int?
    /// Where the editor is looking in the clip, in its seconds.
    var playhead: Float = 0
    /// How the engine is showing the clip: off, held at the playhead,
    /// playing once, or looping.
    var clipMode = ClipMode.off
    /// True while an OS file drag is hovering over the window.
    var dropTargeted = false
    /// Interactive CSG sculpt brush state for a selected Voxel node.
    var sculptActive = false
    /// Modular 3D Build mode state (`0.25 m` construct grids).
    var buildActive = false
    /// Whether the Build Catalog tree/search/preview overlay is open.
    var showsBuildCatalog = false { didSet { syncWalkPointer() } }
    /// Whether the Engineer's Laptop PLC IDE overlay is open.
    var showsLaptop = false { didSet { syncWalkPointer() } }
    /// Whether the 3D HMI Screen Builder overlay is open.
    var showsHMIBuilder = false { didSet { syncWalkPointer() } }
    /// 0 = Place, 1 = Route (Phase B3), 2 = Delete, 3 = Operate, 4 = Cable.
    var buildMode: UInt8 = 0
    var buildCategory: PartCategory = .pipe
    var buildPartId: String = "pipe.straight.4"
    /// Grid snap multiplier in 0.25 m cells (1 = 0.25 m, 2 = 0.5 m, 4 = 1.0 m).
    var buildSnapCells: UInt8 = 1
    var buildMaterial: BuildMaterial = .concrete
    var buildRot: Orientation24 = .identity
    var buildPortIndex: UInt8 = 0
    @ObservationIgnored let buildCatalogState = BuildCatalogState()
    @ObservationIgnored let laptopState = LaptopState()
    @ObservationIgnored let hmiBuilderState = HMIBuilderState()
    @ObservationIgnored private var lastPlcPollAt: Double = 0
    /// 0 = Carve, 1 = Add, 2 = Paint (material only).
    var sculptOp: UInt8 = 0
    /// Carve, Add, Paint, Water, which is poured where the brush lands, and
    /// Spring, which places a steady source.
    static let sculptOps: UInt8 = 5
    static let sculptOpLabels = ["Carve", "Add", "Paint", "Water", "Spring"]
    static let springOp: UInt8 = 4
    var springBrush: Bool { sculptOp == Self.springOp }
    /// The next spring's flow, m³/s; the engine's selected spring's while
    /// one is selected.
    var springFlow = WaterSpring.defaultFlow
    /// 0 = Sphere, 1 = Box, 2 = Stamp.
    var sculptShape: UInt8 = 0
    /// For a stamp, half its longest side once placed.
    var sculptRadius: Float = 3.0
    /// Brush rotation in degrees (Surface uses yaw about up/gravity; Free uses yaw/pitch/roll).
    var sculptYaw: Float = 0
    var sculptPitch: Float = 0
    var sculptRoll: Float = 0
    /// 0 = Surface (raycast + planet gravity alignment + vertical offset), 1 = Free (camera ray at distance).
    var sculptPlacement: UInt8 = 0
    /// Camera-to-brush distance in Free placement mode.
    var sculptDistance: Float = 20.0
    /// Offset along the local up/gravity axis in Surface placement mode (negative sinks into surface).
    var sculptVerticalOffset: Float = 0
    /// The model the stamp was baked from; re-sent if the engine restarts.
    var stampPath: String?
    /// True from asking for a stamp until the engine says it is baked.
    var stampLoading = false
    @ObservationIgnored private var stampResetsSize = false
    /// Samples along the model's longest side. 128 keeps a crater rim crisp
    /// at a few seconds' bake; the engine clamps it to 16...512.
    static let stampResolution: Int32 = 256
    var stampName: String? {
        stampPath.map { (($0 as NSString).lastPathComponent as NSString).deletingPathExtension }
    }
    /// 0 = Auto, 1 = Rock, 2 = Dirt, 3 = Snow, 4 = Ice.
    var sculptMaterial: UInt8 = 0
    var voxelSeed: UInt32 = 7
    var voxelExtent: Float = 32.0
    /// The selected planet's sea level above its datum radius; nil, no ocean.
    var voxelSeaLevel: Float?
    var voxelGravity = VoxelConfig.earthGravity
    var voxelDepth: Int32 = 3
    /// CMS LOD & debug overlay toggles for the selected Voxel node.
    var voxelLodLevel: Int32 = -1
    var voxelAdaptiveLod = false
    var voxelViewLod = false
    var voxelPixelError: Float = 2.0
    var voxelShowBricks = false
    var voxelShowOctree = false
    var voxelShowContours = false
    /// Boxes around the water's tiles (blue asleep, green awake, red costly).
    var voxelShowWater = false
    /// Each voxel node's bodies of water, largest first (WaterIslands).
    var waterIslands: [Int32: [ForgeWaterIsland]] = [:]
    var voxelUseGpu = false
    var voxelDualContour = false
    /// Live CMS mesher diagnostics per Voxel node ID.
    var voxelStats: [Int32: ForgeVoxelStats] = [:]

    enum ClipMode: UInt8 { case off = 0, hold = 1, play = 2, loop = 3 }

    struct GPUOption: Equatable, Identifiable {
        let id: String
        let label: String
    }

    static let gpuSettingKey = "engine.gpu"
    private static let rayTracingSettingKey = "engine.rayTracing"
    private static let samplesSettingKey = "engine.msaa"

    /// Discovered GPU choices (`auto` + each `/dev/dri/renderD*` node).
    let availableGPUs: [GPUOption]
    /// Active GPU preference (`"auto"` or a `/dev/dri/renderD*` path).
    var gpuPreference: String
    private(set) var rayTracingEnabled: Bool
    private(set) var isSwitchingRayTracing = false

    struct LibraryStamp: Equatable {
        var path: String
        var modified: Date?

        init(_ path: String) {
            self.path = path
            modified = (try? FileManager.default.attributesOfItem(atPath: path))?[.modificationDate] as? Date
        }
    }

    @ObservationIgnored let link: EngineLink
    @ObservationIgnored let resources: any GPUResourceHost
    @ObservationIgnored private let builder: ScriptBuilder?
    /// The newest library built.
    @ObservationIgnored private var library: String?
    /// Active fly-camera state: true while Right Mouse Button is held in the viewport.
    /// Observed (unlike the key mask) so the viewport can show the fly speed
    /// while the right button is held; it changes once per press and release.
    var isFlying = false
    /// Fly speeds in world units per second, a step per wheel notch or +/-.
    /// Roughly x2 per step, from inching around a lamp to crossing a
    /// 2048-unit terrain in a few seconds. Shift still multiplies by 2.8.
    static let flySpeeds: [Float] = [0.5, 1, 2, 5, 10, 25, 50, 100, 250, 500, 1000, 2500]
    /// Starts at 5, the speed fly mode always had.
    var flySpeedIndex = 3
    var flySpeed: Float { Self.flySpeeds[flySpeedIndex] }
    /// Wheel motion not yet worth a whole step: touchpads send fractions.
    @ObservationIgnored private var flyWheelCarry: Float = 0
    @ObservationIgnored private var flyMask: FlyKeys = []
    @ObservationIgnored private var previewWindow: WindowID?
    @ObservationIgnored private var crashAsked = false
    /// What this engine was asked to load. Set when asking, not when it
    /// answers: a script that traps while being made never lets it answer.
    @ObservationIgnored private var loadAsked: LibraryStamp?

    init(host: any GPUResourceHost, project: String?) {
        self.resources = host
        self.project = project
        self.scenePath = project.map { ($0 as NSString).appendingPathComponent("scene.json") }
        if let saved = AppSettings.value(forKey: Self.dockLayoutSettingKey, as: DockLayout<ForgePanel>.self),
           Set(saved.groups.values.flatMap(\.panels)) == Set(ForgePanel.allCases) {
            dockLayout = saved
        } else {
            dockLayout = DockLayout([.left: [.scene], .right: [.properties]])
        }
        let gpus = Self.discoverGPUs()
        self.availableGPUs = gpus
        let envGPU = ProcessInfo.processInfo.environment["LAVA_FORGE_GPU"]
        let savedGPU = AppSettings.string(forKey: Self.gpuSettingKey)
        let chosen = Self.resolveGPUPreference(envGPU ?? savedGPU ?? "auto", in: gpus)
        self.gpuPreference = chosen
        let rayTracingEnabled = AppSettings.bool(forKey: Self.rayTracingSettingKey)
            ?? (ProcessInfo.processInfo.environment["LAVA_FORGE_NO_RT"] != "1")
        self.rayTracingEnabled = rayTracingEnabled
        link = EngineLink(host: host)
        link.preferredRenderNode = (chosen == "auto") ? nil : chosen
        link.rayTracingEnabled = rayTracingEnabled
        link.samples = AppSettings.int(forKey: Self.samplesSettingKey).flatMap { UInt32(exactly: $0) }
        builder = project.map { ScriptBuilder(project: $0) }
        link.onStatus = { [unowned self] in statusChanged($0) }
        link.onScene = { [unowned self] next in
            let changed = scene.selected != next.selected || scene.selectedVoxel != next.selectedVoxel
            let walked = scene.walking
            scene = next
            if walked != next.walking {
                walkPointerFree = false
                syncWalkPointer()
            }
            // An agent can switch ray tracing in the engine (lava_forge_mcp's
            // set_ray_tracing). Adopt it as the setting, so the menu shows it
            // and a restarted engine keeps it. Not while our own switch is in
            // flight: its completion decides.
            if !isSwitchingRayTracing, next.rayTracing != self.rayTracingEnabled {
                self.rayTracingEnabled = next.rayTracing
                AppSettings.set(next.rayTracing, forKey: Self.rayTracingSettingKey)
                link.rayTracingEnabled = next.rayTracing
            }
            if changed && voxelSelected { reflectVoxel(next.selectedVoxel) }
            let springs = next.selectedVoxel.springs
            if springs.indices.contains(Int(next.selectedSpring)) {
                springFlow = springs[Int(next.selectedSpring)].flow
            }
        }
        link.onTransform = { [unowned self] node, transform in
            if scene.selected == node {
                scene.selectedTransform = transform
            }
        }
        link.onClipPlayback = { [unowned self] node, _, time in
            guard node == scene.selected else { return }
            if time < 0 {
                if clipMode == .play || clipMode == .loop { clipMode = .off }
            } else if clipMode != .hold {
                playhead = time
            }
        }
        link.onVoxelStats = { [unowned self] node, stats in
            voxelStats[node] = stats
        }
        link.onWaterIslands = { [unowned self] node, islands in
            waterIslands[node] = islands.isEmpty ? nil : islands
        }
        link.onPerfStats = { [unowned self] stats in
            perfStats = stats
            frameTimeHistory.append(stats.frameMs)
            if frameTimeHistory.count > Self.perfHistoryLimit {
                frameTimeHistory.removeFirst(frameTimeHistory.count - Self.perfHistoryLimit)
            }
            if stats.waterActive {
                waterTickHistory.append(stats.waterSleeping ? 0 : stats.waterTickMs)
                if waterTickHistory.count > Self.perfHistoryLimit {
                    waterTickHistory.removeFirst(waterTickHistory.count - Self.perfHistoryLimit)
                }
            }
            if showsLaptop && !laptopState.busy {
                let now = ProcessInfo.processInfo.systemUptime
                if now - lastPlcPollAt >= 0.45 {
                    lastPlcPollAt = now
                    plcRefresh(adoptSource: false)
                }
            }
        }
        link.onSculptStamp = { [unowned self] path, error, size in
            stampLoaded(path: path, error: error, size: size)
        }
        link.onOpenPlc = { [unowned self] controllerId in
            openLaptop(controllerId: controllerId)
        }
        link.onWalkAim = { [unowned self] in walkAim = $0 }
        link.onShipStatus = { [unowned self] in shipStatus = $0 }
        link.onOpenHmi = { [unowned self] panelId in
            openHMIBuilder(panelId: panelId)
        }
        link.onNotice = { [unowned self] in showNotice($0) }
        link.onRate = { [unowned self] in framesPerSecond = $0 }
        builder?.onEvent = { [unowned self] in buildEvent($0) }
    }
    
    func showNotice(_ newNotice: String, duration: Duration = .seconds(3)) {
        noticeTask?.cancel()
        notice = newNotice

        noticeTask = Task {
            try? await Task.sleep(for: duration)
            guard !Task.isCancelled else { return }
            notice = nil
        }
    }

    /// Main thread, from the first frame.
    func start() {
        link.start()
        guard let builder else { return }
        guard builder.exists else {
            showNotice("No scripts package at \(builder.package) (it needs a Package.swift).")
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

    func setBulbIntensity(_ intensity: Float) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedBulbIntensity = intensity
        link.send("SetBulbIntensity") { try await $0.setBulbIntensity(node: id, intensity: intensity) }
    }

    func setVolumeModel(_ model: VolumeModel) {
        let id = scene.selected
        guard id >= 0, scene.selectedModel != model else { return }
        scene.selectedModel = model
        let number: UInt8 = model == .lamp ? 2 : 1
        link.send("SetVolumeModel") { try await $0.setVolumeModel(node: id, model: number) }
    }

    func setCameraConfig(_ config: CameraConfig) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedCamera = config
        let fc = ForgeCameraConfig(config)
        link.send("SetCameraConfig") { try await $0.setCameraConfig(node: id, config: fc) }
    }

    func setLightConfig(_ config: LightConfig) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedLight = config
        let fl = ForgeLightConfig(config)
        link.send("SetLightConfig") { try await $0.setLightConfig(node: id, config: fl) }
    }

    /// 0 for fixed.
    func setDensity(_ density: Float) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedDensity = density
        link.send("SetLoose") { try await $0.setLoose(node: id, density: density) }
    }

    func toggleStudioLight() {
        let next = !scene.studioLight
        scene.studioLight = next
        link.send("SetStudioLight") { try await $0.setStudioLight(enabled: next) }
    }

    /// The viewport's debug view (`SetDebugView`): bit 0 normals, bit 1
    /// wireframe. The app's alone — a restarted engine starts lit.
    var debugView: UInt8 = 0

    func toggleDebugView(_ bit: UInt8) {
        let next = debugView ^ bit
        debugView = next
        link.send("SetDebugView") { try await $0.setDebugView(flags: next) }
    }

    func setShadingMode(studio: Bool, debug: UInt8) {
        if scene.studioLight != studio {
            scene.studioLight = studio
            link.send("SetStudioLight") { try await $0.setStudioLight(enabled: studio) }
        }
        if debugView != debug {
            debugView = debug
            link.send("SetDebugView") { try await $0.setDebugView(flags: debug) }
        }
    }

    func openCameraPreview(for nodeID: Int32) {
        let cam = scene.selectedCamera
        link.beginPreview()
        link.send("SetPreviewCamera") { try await $0.setPreviewCamera(node: nodeID) }
        guard previewWindow == nil else { return }
        let title = selectedEntry.map { "Camera — \($0.name)" } ?? "Camera Preview"
        previewWindow = LavaClient.openWindow(
            title: title,
            width: Float(max(cam.width, 160)),
            height: Float(max(cam.height, 160)) + 36,
            frame: .client,
            onClose: { [weak self] in self?.closeCameraPreview() },
            makeRoot: { [self] in CameraPreviewView(session: self, title: title) }
        )
    }

    func closeCameraPreview() {
        previewWindow = nil
        link.clearPreview()
        link.send("SetPreviewCamera") { try await $0.setPreviewCamera(node: -1) }
    }

    func setMaterial(color: Vec4, emissive: Float, metallic: Float, roughness: Float) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedColor = color
        scene.selectedEmissive = emissive
        scene.selectedMetallic = metallic
        scene.selectedRoughness = roughness
        let mat = ForgeMaterial(
            r: color.x, g: color.y, b: color.z, a: color.w,
            emissive: emissive, metallic: metallic, roughness: roughness
        )
        link.send("SetMaterial") { try await $0.setMaterial(node: id, material: mat) }
    }

    /// 0 group, 1 cube, 2 sphere, 3 plane, 4 fluid volume.
    func addNode(kind: UInt8) {
        let parent: Int32 = selectedEntry?.shape == .group ? scene.selected : -1
        link.send("AddNode") { _ = try await $0.addNode(kind: kind, parent: parent) }
    }

    func deleteSelected() {
        let id = scene.selected
        guard id >= 0 else { return }
        link.send("DeleteNode") { try await $0.deleteNode(node: id) }
    }

    func duplicateSelected() {
        let id = scene.selected
        guard id >= 0 else { return }
        link.send("DuplicateNode") { _ = try await $0.duplicateNode(node: id) }
    }

    /// The `@Param` fields script `name` declares, from the loaded library;
    /// nil when the library does not have it (or none is loaded).
    func fields(of name: String) -> [ScriptField]? {
        guard let scripts, let index = scripts.names.firstIndex(of: name),
              index < scripts.fields.count else { return nil }
        if fieldCache.version != scripts.version {
            fieldCache = (scripts.version, [:])
        }
        if let cached = fieldCache.byName[name] { return cached }
        let decoded = ScriptField.decode(scripts.fields[index])
        fieldCache.byName[name] = decoded
        return decoded
    }

    /// Binds the selected node to `name` with `parameters`; an empty name
    /// unbinds it.
    func setScript(name: String, parameters: String) {
        let id = scene.selected
        guard id >= 0 else { return }
        link.send("SetScript") { try await $0.setScript(node: id, name: name, parameters: parameters) }
    }

    func renameSelected(_ name: String) {
        let id = scene.selected
        guard id >= 0 else { return }
        link.send("RenameNode") { try await $0.renameNode(node: id, name: name) }
    }

    func newScene() {
        link.send("NewScene") { try await $0.newScene() }
    }

    func saveScene() {
        if let path = scenePath {
            saveScene(to: path)
        } else {
            saveSceneAsDialog()
        }
    }

    func saveSceneAsDialog() {
        guard let url = FileDialog.saveFile(
            title: "Save Scene",
            filters: [FileDialog.Filter(name: "LavaForge scene", extensions: ["json"])],
            defaultName: "scene.json"
        ) else { return }
        scenePath = url.path
        saveScene(to: url.path)
    }

    func openSceneDialog() {
        guard let url = FileDialog.openFile(
            title: "Open Scene",
            filters: [FileDialog.Filter(name: "LavaForge scene", extensions: ["json"])]
        ) else { return }
        scenePath = url.path
        loadScene(from: url.path)
    }

    private func saveScene(to path: String) {
        link.send("SaveScene") { [self] engine in
            try await engine.saveScene(path: path)
            MainQueue.async { [self] in
                showNotice("Saved \((path as NSString).lastPathComponent)")
            }
        }
    }

    private func loadScene(from path: String) {
        link.send("LoadScene") { [self] engine in
            try await engine.loadScene(path: path)
            MainQueue.async { [self] in notice = nil }
        }
    }

    var isWalking: Bool { scene.walking }

    func setWalking(_ active: Bool) {
        // Whatever was held to fly or walk is not held in the other.
        setFlyKeyBit(flyMask, down: false)
        link.send("SetWalking") { try await $0.setWalking(active: active) }
    }

    /// What the middle of the view is on (`WalkAim` in the IDL).
    private(set) var walkAim: UInt8 = 0
    /// Of the ship that is flown, while `walkAim` says one is.
    private(set) var shipStatus: ShipStatus?
    /// Whether the mouse looks about for the walker, with no pointer.
    private(set) var walkPointerHeld = false
    /// The pointer was asked for back (Tab), or another window took it: it
    /// stays free until a click in the view.
    @ObservationIgnored private var walkPointerFree = false

    func setWalkPointerFree(_ free: Bool) {
        walkPointerFree = free
        syncWalkPointer()
    }

    /// Takes something out, or puts it away: 1 the compass and receiver, 2 the map.
    func walkHold(_ item: UInt8) {
        link.send("WalkHold") { try await $0.walkHold(item: item) }
    }

    /// Typed on the map that is drawn on.
    func walkType(_ text: String) {
        link.send("WalkType") { try await $0.walkType(text: text) }
    }

    func leaveWalkPanel() {
        link.send("WalkButton") { try await $0.walkButton(button: 1, pressed: true) }
    }

    /// Holds the pointer while somebody walks and nothing is open to click.
    private func syncWalkPointer() {
        let want = isWalking && !walkPointerFree && !showsLaptop && !showsHMIBuilder && !showsBuildCatalog
        guard want != walkPointerHeld else { return }
        walkPointerHeld = want
        walkAim = 0
        link.send("SetWalkPointer") { try await $0.setWalkPointer(held: want) }
        guard want else { return PointerLock.release() }
        PointerLock.acquire(window: .main, PointerLock.Handler(
            onMotion: { [weak self] dx, dy in self?.look(dx: dx, dy: dy) },
            onButton: { [weak self] button, pressed in
                guard button < 2 else { return }
                self?.link.send("WalkButton") { try await $0.walkButton(button: UInt8(button), pressed: pressed) }
            },
            onWheel: { [weak self] _, dy in self?.link.sendUnreliable { $0.zoom(notches: dy) } },
            onLost: { [weak self] in self?.setWalkPointerFree(true) }
        ))
    }

    func setFlyMode(_ active: Bool) {
        isFlying = active
        if active {
            // Sent on every fly start rather than once: a relaunched engine
            // starts back at its default and would disagree with the label.
            flyWheelCarry = 0
            let speed = flySpeed
            link.send("SetFlySpeed") { try await $0.setFlySpeed(speed: speed) }
        }
        if !active { setFlyKeyBit(flyMask, down: false) }
    }

    /// Moves `steps` along the fly-speed ladder, clamped at its ends.
    func stepFlySpeed(_ steps: Int) {
        let next = max(0, min(flySpeedIndex + steps, Self.flySpeeds.count - 1))
        guard next != flySpeedIndex else { return }
        flySpeedIndex = next
        let speed = flySpeed
        link.send("SetFlySpeed") { try await $0.setFlySpeed(speed: speed) }
    }

    /// Wheel while flying: up is faster. Whole notches only, carrying the rest.
    func flyWheel(_ dy: Float) {
        flyWheelCarry += dy
        let steps = Int(flyWheelCarry.rounded(.towardZero))
        guard steps != 0 else { return }
        flyWheelCarry -= Float(steps)
        stepFlySpeed(steps)
    }

    func setFlyKeyBit(_ bit: FlyKeys, down: Bool) {
        let next = down ? flyMask.union(bit) : flyMask.subtracting(bit)
        guard next != flyMask else { return }
        flyMask = next
        link.sendUnreliable { $0.setFlyKeys(mask: next.rawValue) }
    }

    func orbit(dx: Float, dy: Float) { link.sendUnreliable { $0.orbit(dx: dx, dy: dy) } }
    func pan(dx: Float, dy: Float) { link.sendUnreliable { $0.pan(dx: dx, dy: dy) } }
    func look(dx: Float, dy: Float) { link.sendUnreliable { $0.look(dx: dx, dy: dy) } }
    func frameSelected() { link.send("FrameSelected") { try await $0.frameSelected() } }
    /// Takes the camera to a body of water from the list.
    func focusWaterIsland(_ island: ForgeWaterIsland) {
        link.send("FocusPoint") {
            try await $0.focusPoint(x: island.x, y: island.y, z: island.z, radius: island.radius)
        }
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

    func toggleWaterAging() {
        let enabled = !scene.waterAging
        link.send("SetWaterAging") { $0.setWaterAging(enabled: enabled) }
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

    /// Undo and redo are the engine's: it holds the authored scene and makes
    /// the edits a gizmo drag does. Its answer comes back as a scene update.
    func undo() { link.send("Undo") { try await $0.undo() } }
    func redo() { link.send("Redo") { try await $0.redo() } }

    func buildScripts() { builder?.buildNow() }

    /// Asks for a glTF file and adds it to the scene, selected.
    func importModel() {
        guard let url = FileDialog.openFile(
            title: "Import Model",
            filters: [FileDialog.Filter(name: "glTF models", extensions: ["glb", "gltf"])]
        ) else { return }
        importModel(url.path, select: true)
    }

    /// Imports `.glb` / `.gltf` files, or sets a skybox cubemap folder / `.hdr`
    /// environment dropped onto the window.
    func acceptDrop(_ urls: [URL]) {
        dropTargeted = false
        var handled = false
        var ignored: [URL] = []
        for url in urls {
            let ext = url.pathExtension.lowercased()
            var isDir: ObjCBool = false
            let exists = FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir)
            if ["glb", "gltf"].contains(ext) {
                importModel(url.path, select: true)
                handled = true
            } else if ext == "hdr" || (exists && isDir.boolValue) {
                setEnvironment(url.path)
                handled = true
            } else {
                ignored.append(url)
            }
        }
        if !handled, !ignored.isEmpty {
            let names = ignored.map(\.lastPathComponent).joined(separator: ", ")
            showNotice("Unsupported file: \(names) (drop .glb, .gltf, .hdr, or a cubemap folder)")
        }
    }

    func setEnvironment(_ path: String) {
        link.send("SetEnvironment") { engine in
            try await engine.setEnvironment(path: path)
        }
    }

    var voxelSelected: Bool {
        scene.nodes.first(where: { $0.id == scene.selected })?.shape == .voxel
    }

    func setSculpt(
        active: Bool? = nil,
        op: UInt8? = nil,
        shape: UInt8? = nil,
        radius: Float? = nil,
        material: UInt8? = nil,
        yaw: Float? = nil,
        pitch: Float? = nil,
        roll: Float? = nil,
        placement: UInt8? = nil,
        distance: Float? = nil,
        verticalOffset: Float? = nil
    ) {
        if let active { sculptActive = active }
        if let op { sculptOp = op % Self.sculptOps }
        if let shape { sculptShape = shape % 3 }
        if let radius { sculptRadius = max(0.25, min(radius, 4096.0)) }
        if let material { sculptMaterial = material % 5 }
        if let yaw {
            let wrapped = yaw.truncatingRemainder(dividingBy: 360)
            sculptYaw = wrapped < 0 ? wrapped + 360 : wrapped
        }
        if let pitch { sculptPitch = max(-180.0, min(pitch, 180.0)) }
        if let roll { sculptRoll = max(-180.0, min(roll, 180.0)) }
        if let placement {
            sculptPlacement = placement % 2
            if sculptPlacement == 1 && distance == nil {
                sculptDistance = max(sculptDistance, sculptRadius * 3.0)
            }
        }
        if let distance { sculptDistance = max(0.5, min(distance, 32768.0)) }
        if let verticalOffset { sculptVerticalOffset = max(-4096.0, min(verticalOffset, 4096.0)) }
        let a = sculptActive, o = sculptOp, sh = sculptShape, r = sculptRadius
        let m = sculptMaterial, y = sculptYaw, p = sculptPitch, rl = sculptRoll
        let pl = sculptPlacement, d = sculptDistance, vo = sculptVerticalOffset
        link.send("SetSculptBrush") { engine in
            try await engine.setSculptBrush(
                active: a, op: o, shape: sh, radius: r, material: m,
                yaw: y, pitch: p, roll: rl, placement: pl, distance: d, verticalOffset: vo
            )
        }
    }

    func setBuild(
        active: Bool? = nil,
        mode: UInt8? = nil,
        category: PartCategory? = nil,
        partId: String? = nil,
        snapCells: UInt8? = nil,
        material: BuildMaterial? = nil,
        rot: Orientation24? = nil,
        portIndex: UInt8? = nil
    ) {
        if let active {
            buildActive = active
            if !active {
                showsBuildCatalog = false
            }
            if active && sculptActive {
                setSculpt(active: false)
            }
        }
        if let mode { buildMode = min(mode, 4) }
        if let category {
            buildCategory = category
            let inCat = PartCatalog.default.parts(in: category)
            if let first = inCat.first, !inCat.contains(where: { $0.id == buildPartId }) {
                buildPartId = first.id
            }
        }
        if let partId, let part = PartCatalog.default[partId] {
            buildPartId = partId
            buildCategory = part.category
        }
        if let snapCells { buildSnapCells = max(1, min(snapCells, 8)) }
        if let material { buildMaterial = material }
        if let rot { buildRot = rot }
        if let portIndex { buildPortIndex = portIndex }
        let a = buildActive, m = buildMode, pid = buildPartId
        let sc: UInt8 = (buildSnapCells & 0x0F) | ((buildMaterial.rawValue & 0x0F) << 4)
        let r = buildRot.rawValue, pi = buildPortIndex
        link.send("SetBuildTool") { engine in
            try await engine.setBuildTool(
                active: a, mode: m, partId: pid, snapCells: sc, rot: r, portIndex: pi
            )
        }
    }

    func openBuildCatalog() {
        buildCatalogState.prepareForOpen(selectedPartId: buildPartId, catalog: .default)
        showsBuildCatalog = true
    }

    func toggleBuildCatalog() {
        if showsBuildCatalog {
            showsBuildCatalog = false
        } else {
            openBuildCatalog()
        }
    }

    func toggleLaptop() {
        if showsLaptop {
            showsLaptop = false
        } else {
            openLaptop()
        }
    }

    func openLaptop(controllerId: String? = nil) {
        if let controllerId { laptopState.activeControllerId = controllerId }
        showsLaptop = true
        plcRefresh(adoptSource: true)
    }

    func plcRefresh(adoptSource: Bool = false) {
        let cid = laptopState.activeControllerId
        link.plcAction(action: "status", controllerId: cid, source: "") { [weak self] json in
            guard let self, let json else { return }
            self.laptopState.applySnapshotJSON(json, adoptSource: adoptSource)
        }
    }

    func plcDeploy() {
        let cid = laptopState.activeControllerId
        let src = laptopState.source
        laptopState.busy = true
        link.plcAction(action: "deploy", controllerId: cid, source: src) { [weak self] json in
            guard let self else { return }
            self.laptopState.busy = false
            if let json {
                self.laptopState.applySnapshotJSON(json, adoptSource: false)
            } else {
                self.laptopState.lastError = "Engine did not respond to PLC deploy."
            }
        }
    }

    func plcStop() {
        let cid = laptopState.activeControllerId
        link.plcAction(action: "stop", controllerId: cid, source: "") { [weak self] json in
            guard let self, let json else { return }
            self.laptopState.applySnapshotJSON(json, adoptSource: false)
        }
    }

    func plcClearConsole() {
        let cid = laptopState.activeControllerId
        link.plcAction(action: "clear_console", controllerId: cid, source: "") { [weak self] json in
            guard let self, let json else { return }
            self.laptopState.applySnapshotJSON(json, adoptSource: false)
        }
    }

    func openHMIBuilder(panelId: String) {
        hmiBuilderState.panelId = panelId
        hmiBuilderState.statusMessage = nil
        showsHMIBuilder = true
        link.hmiAction(action: "get", panelId: panelId, payload: "") { [weak self] json in
            guard let self, let json else { return }
            self.hmiBuilderState.applyResponseJSON(json)
        }
    }

    func saveHMILayout() {
        let pid = hmiBuilderState.panelId
        let payload = hmiBuilderState.encodedLayoutJSON()
        link.hmiAction(action: "save", panelId: pid, payload: payload) { [weak self] json in
            guard let self, let json else { return }
            self.hmiBuilderState.applyResponseJSON(json)
            self.hmiBuilderState.statusMessage = "Saved to 3D panel!"
        }
    }

    func resetHMILayout() {
        let pid = hmiBuilderState.panelId
        link.hmiAction(action: "reset", panelId: pid, payload: "") { [weak self] json in
            guard let self, let json else { return }
            self.hmiBuilderState.applyResponseJSON(json)
            self.hmiBuilderState.statusMessage = "Reset to default dashboard."
        }
    }

    /// Asks for a glTF model and bakes it into the stamp brush.
    func loadStampDialog() {
        guard let url = FileDialog.openFile(
            title: "Load Sculpt Stamp",
            filters: [FileDialog.Filter(name: "glTF models", extensions: ["glb", "gltf"])]
        ) else { return }
        loadStamp(url.path, resetsSize: true)
    }

    /// `resetsSize`: a newly picked model starts at its modelled size; one
    /// re-sent to a restarted engine keeps the size the user chose.
    func loadStamp(_ path: String, resetsSize: Bool) {
        stampPath = path
        stampLoading = true
        stampResetsSize = resetsSize
        if sculptShape != 2 { setSculpt(shape: 2) }
        let res = Self.stampResolution
        link.send("LoadSculptStamp") { try await $0.loadSculptStamp(path: path, resolution: res) }
    }

    private func stampLoaded(path: String, error: String, size: Float) {
        // An older load finishing after a newer one was asked for.
        guard path == stampPath else { return }
        stampLoading = false
        if !error.isEmpty {
            stampPath = nil
            showNotice("Stamp: \(error)")
            return
        }
        // Start at the size it was modelled at, the one thing the file says.
        if stampResetsSize { setSculpt(radius: size) }
    }

    /// Sets the selected spring's flow, and that of the next one placed.
    func setSpringFlow(_ flow: Float) {
        springFlow = WaterSpring.clamped(flow)
        let flow = springFlow
        link.send("SetSpringFlow") { try await $0.setSpringFlow(flow: flow) }
    }

    /// Selects a spring and takes the camera to it.
    func showSpring(_ index: Int) {
        link.send("SelectSpring") {
            try await $0.selectSpring(index: Int32(index))
            try await $0.focusSpring(index: Int32(index))
        }
    }

    func removeSpring(_ index: Int) {
        link.send("RemoveSpring") { try await $0.removeSpring(index: Int32(index)) }
    }

    func sculptUndo() {
        let id = scene.selected
        guard id >= 0 else { return }
        link.send("SculptUndo") { engine in
            try await engine.sculptUndo(nodeId: id)
        }
    }

    var planetSelected: Bool { voxelSeed == VoxelConfig.planet.seed || moonSelected }
    var moonSelected: Bool { voxelSeed == VoxelConfig.moon.seed }

    private func reflectVoxel(_ config: VoxelConfig) {
        if config.isPlanet != planetSelected {
            voxelLodLevel = -1
            voxelAdaptiveLod = false
            voxelViewLod = config.isPlanet
            voxelPixelError = config.isPlanet ? VoxelConfig.planetPixelError : 2
        }
        voxelSeed = config.seed
        voxelExtent = config.extent
        voxelDepth = config.brickDepth
        voxelSeaLevel = config.seaLevel
        voxelGravity = config.surfaceGravity
    }

    /// Adds, moves or removes the selected planet's ocean. Drawing only: the
    /// engine keeps the generated volume.
    func applyVoxelSeaLevel(_ level: Float?) {
        let id = scene.selected
        guard id >= 0, planetSelected else { return }
        voxelSeaLevel = level
        link.send("SetVoxelSeaLevel") { engine in
            try await engine.setVoxelSeaLevel(nodeId: id, enabled: level != nil, seaLevel: level ?? 0)
        }
    }

    /// How hard the selected planet pulls, m/s².
    func applyVoxelGravity(_ gravity: Float) {
        let id = scene.selected
        guard id >= 0, planetSelected else { return }
        voxelGravity = gravity
        link.send("SetVoxelGravity") { engine in
            try await engine.setVoxelGravity(nodeId: id, gravity: gravity)
        }
    }

    /// The hour by the sun where the camera is, as last told; nil without a sky.
    var skyHour: Float? { perfStats.flatMap { $0.skyHour >= 0 ? $0.skyHour : nil } }

    func applySky(_ sky: SkySettings?) {
        scene.sky = sky
        let s = sky ?? SkySettings()
        let message = ForgeSky(enabled: sky != nil, dayMinutes: s.dayMinutes, tiltDegrees: s.tiltDegrees, speed: s.speed)
        link.send("SetSky") { try await $0.setSky(sky: message) }
    }

    func applySkyHour(_ hour: Float) {
        link.send("SetSkyHour") { try await $0.setSkyHour(hour: hour) }
    }

    func applyVoxelConfig(seed: UInt32? = nil, extent: Float? = nil, brickDepth: Int32? = nil) {
        let id = scene.selected
        guard id >= 0 else { return }
        if let seed {
            if seed == VoxelConfig.planet.seed { reflectVoxel(.planet) }
            else if seed == VoxelConfig.moon.seed { reflectVoxel(.moon) }
            else if planetSelected { reflectVoxel(VoxelConfig(seed: seed)) }
            else { voxelSeed = seed }
        }
        if let extent { voxelExtent = max(2, min(extent, planetSelected ? 32_768 : 1024)) }
        if let brickDepth { voxelDepth = max(1, min(brickDepth, planetSelected ? 14 : 6)) }
        let s = voxelSeed, e = voxelExtent, d = voxelDepth
        link.send("SetVoxelConfig") { engine in
            try await engine.setVoxelConfig(nodeId: id, seed: s, extent: e, brickDepth: d)
        }
    }

    func applyVoxelLod(
        uniformLevel: Int32? = nil,
        adaptive: Bool? = nil,
        viewLod: Bool? = nil,
        pixelError: Float? = nil
    ) {
        let id = scene.selected
        guard id >= 0 else { return }
        if let uniformLevel { voxelLodLevel = uniformLevel }
        if let adaptive { voxelAdaptiveLod = adaptive }
        if let viewLod { voxelViewLod = viewLod }
        if let pixelError { voxelPixelError = max(0.5, min(pixelError, 64.0)) }
        let lvl = voxelLodLevel, ad = voxelAdaptiveLod, vw = voxelViewLod, px = voxelPixelError
        link.send("SetVoxelLod") { engine in
            try await engine.setVoxelLod(
                nodeId: id, uniformLevel: lvl, adaptive: ad, viewLod: vw, pixelError: px
            )
        }
    }

    func applyVoxelDebug(
        showBricks: Bool? = nil,
        showOctree: Bool? = nil,
        showContours: Bool? = nil,
        showWater: Bool? = nil
    ) {
        let id = scene.selected
        guard id >= 0 else { return }
        if let showBricks { voxelShowBricks = showBricks }
        if let showOctree { voxelShowOctree = showOctree }
        if let showContours { voxelShowContours = showContours }
        if let showWater { voxelShowWater = showWater }
        let b = voxelShowBricks, o = voxelShowOctree, c = voxelShowContours, w = voxelShowWater
        link.send("SetVoxelDebug") { engine in
            try await engine.setVoxelDebug(
                nodeId: id, showBricks: b, showOctree: o, showContours: c, showWater: w
            )
        }
    }

    func applyVoxelMesher(useGpu: Bool? = nil, dualContour: Bool? = nil) {
        let id = scene.selected
        guard id >= 0 else { return }
        if let useGpu { voxelUseGpu = useGpu }
        if let dualContour { voxelDualContour = dualContour }
        let g = voxelUseGpu, dc = voxelDualContour
        link.send("SetVoxelMesher") { engine in
            try await engine.setVoxelMesher(nodeId: id, useGpu: g, dualContour: dc)
        }
    }

    private func importModel(_ path: String, select: Bool) {
        link.send("ImportModel") { [self] engine in
            let report = try await engine.importModel(path: path)
            MainQueue.async { [self] in
                if !report.skipped.isEmpty {
                    let file = (path as NSString).lastPathComponent
                    showNotice("\(file): skipped \(report.skipped.joined(separator: "; "))")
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
        debugView = 0
        link.restart()
    }

    func setGPUPreference(_ id: String) {
        let resolved = Self.resolveGPUPreference(id, in: availableGPUs)
        gpuPreference = resolved
        if resolved == "auto" {
            AppSettings.remove(Self.gpuSettingKey)
            link.preferredRenderNode = nil
        } else {
            AppSettings.set(resolved, forKey: Self.gpuSettingKey)
            link.preferredRenderNode = resolved
        }
        restartEngine()
    }

    /// How many samples a pixel may have (MSAA), and what the menu calls them.
    static let sampleChoices: [(count: UInt32, label: String)] = [
        (1, "Off"), (2, "2× MSAA"), (4, "4× MSAA"), (8, "8× MSAA"),
    ]

    /// Kept only once asked for here: until then the engine's own number is
    /// the setting, whatever that becomes.
    func setSamples(_ count: UInt32) {
        guard isRunning else { return }
        AppSettings.set(Int(count), forKey: Self.samplesSettingKey)
        link.samples = count
        link.send("SetSamples") { try await $0.setSamples(count: count) }
    }

    func toggleRayTracing() {
        guard isRunning, !isSwitchingRayTracing else { return }
        let enabled = !rayTracingEnabled
        isSwitchingRayTracing = true
        link.setRayTracing(enabled) { [weak self] failure in
            guard let self else { return }
            isSwitchingRayTracing = false
            if let failure {
                showNotice(failure, duration: .seconds(10))
                return
            }
            rayTracingEnabled = enabled
            AppSettings.set(enabled, forKey: Self.rayTracingSettingKey)
            link.rayTracingEnabled = enabled
        }
    }

    private static func discoverGPUs() -> [GPUOption] {
        var out = [GPUOption(id: "auto", label: "Auto (Compositor GPU)")]
        let fm = FileManager.default
        guard let entries = try? fm.contentsOfDirectory(atPath: "/dev/dri") else { return out }
        for name in entries.filter({ $0.hasPrefix("renderD") }).sorted() {
            let node = "/dev/dri/\(name)"
            let vendorPath = "/sys/class/drm/\(name)/device/vendor"
            let vendorRaw = (try? String(contentsOfFile: vendorPath, encoding: .utf8))?
                .trimmingCharacters(in: .whitespacesAndNewlines)
                .lowercased()
            let vendor: String
            switch vendorRaw {
            case "0x10de": vendor = "NVIDIA"
            case "0x1002": vendor = "AMD"
            case "0x8086": vendor = "Intel"
            default: vendor = "GPU"
            }
            out.append(GPUOption(id: node, label: "\(vendor) (\(name))"))
        }
        return out
    }

    private static func resolveGPUPreference(_ raw: String, in gpus: [GPUOption]) -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty || trimmed == "auto" { return "auto" }
        if trimmed == "discrete" {
            if let nvidia = gpus.first(where: { $0.label.hasPrefix("NVIDIA") }) { return nvidia.id }
            return "auto"
        }
        if gpus.contains(where: { $0.id == trimmed }) { return trimmed }
        return "auto"
    }

    // MARK: - Engine and build events

    private func statusChanged(_ new: EngineLink.Status) {
        status = new
        switch new {
        case .running:
            crashAsked = false
            loadScripts()
            // A new engine starts with no brush and no stamp; give it the
            // ones the toolbar shows.
            setSculpt()
            setSpringFlow(springFlow)
            if let stampPath { loadStamp(stampPath, resetsSize: false) }
            if let path = scenePath, FileManager.default.fileExists(atPath: path) {
                loadScene(from: path)
            } else {
                importAssets()
            }
        case .stopped:
            if let loadAsked, !crashAsked {
                heldBack = loadAsked
                showNotice("The engine stopped while running the scripts. They stay unloaded until they are "
                    + "rebuilt: fix them and save.")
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

// MARK: - Clip editor

extension ForgeSession {
    var lampSelected: Bool { scene.selectedModel == .lamp }

    var clips: [LampClip] { scene.selectedClips }

    var currentClip: LampClip? {
        clips.indices.contains(clipIndex) ? clips[clipIndex] : nil
    }

    /// Every edit ends here: the engine gets the whole list, and the clip
    /// held still at the playhead shows the edit at once.
    func setClips(_ next: [LampClip]) {
        let id = scene.selected
        guard id >= 0 else { return }
        scene.selectedClips = next
        let json = LampClip.json(next)
        link.send("SetLampClips") { try await $0.setLampClips(node: id, clips: json) }
    }

    func editClip(_ change: (inout LampClip) -> Void) {
        guard var clip = currentClip else { return }
        change(&clip)
        var all = clips
        all[clipIndex] = clip
        setClips(all)
        if clipMode == .hold || clipMode == .off { hold(at: playhead) }
    }

    func selectClip(_ index: Int) {
        clipIndex = index
        keyIndex = nil
        playhead = 0
        if clipMode != .off { hold(at: 0) }
    }

    func newClip() {
        var all = clips
        all.append(.starter(named: LampClip.unusedName("clip", among: all)))
        setClips(all)
        selectClip(all.count - 1)
        hold(at: 0)
    }

    func duplicateClip() {
        guard var copy = currentClip else { return }
        copy.name = LampClip.unusedName(copy.name, among: clips)
        var all = clips
        all.insert(copy, at: clipIndex + 1)
        setClips(all)
        selectClip(clipIndex + 1)
    }

    func deleteClip() {
        guard currentClip != nil else { return }
        stopAudition()
        var all = clips
        all.remove(at: clipIndex)
        setClips(all)
        selectClip(max(0, min(clipIndex, all.count - 1)))
    }

    /// Shows the clip standing still at `t`.
    func hold(at t: Float) {
        guard let clip = currentClip else { return }
        playhead = max(0, min(t, clip.length))
        clipMode = .hold
        audition(.hold, at: playhead)
    }

    func play(loop: Bool) {
        guard let clip = currentClip else { return }
        if playhead >= clip.length - 0.05 { playhead = 0 }
        clipMode = loop ? .loop : .play
        audition(clipMode, at: playhead)
    }

    /// Gives the choice of clip back to the lamp.
    func stopAudition() {
        clipMode = .off
        audition(.off, at: 0)
    }

    private func audition(_ mode: ClipMode, at t: Float) {
        let id = scene.selected
        guard id >= 0 else { return }
        let name = currentClip?.name ?? ""
        link.send("AuditionClip") {
            try await $0.auditionClip(node: id, clip: name, time: t, mode: mode.rawValue)
        }
    }

    func selectKey(_ index: Int?) {
        keyIndex = index
        if let index, let clip = currentClip, clip.keys.indices.contains(index) {
            hold(at: clip.keys[index].time)
        }
    }

    func addKeyAtPlayhead() {
        var index = 0
        editClip { index = $0.insertKey(at: playhead) }
        keyIndex = index
    }

    func deleteKey() {
        guard let k = keyIndex else { return }
        editClip { $0.removeKey(k) }
        keyIndex = nil
    }

    func setKeyTime(_ t: Float) {
        guard let k = keyIndex else { return }
        var index = k
        playhead = t
        editClip { index = $0.setKeyTime(k, t) }
        keyIndex = index
    }

    /// Changes bone `b` of the selected key.
    func editBone(_ b: Int, _ change: (inout LampClip.BonePose) -> Void) {
        guard let k = keyIndex else { return }
        editClip { clip in
            guard clip.keys.indices.contains(k), clip.keys[k].bones.indices.contains(b) else { return }
            change(&clip.keys[k].bones[b])
        }
    }

    func addBone(rod: Bool) {
        guard let k = keyIndex else { return }
        editClip { clip in
            guard clip.keys.indices.contains(k) else { return }
            var bone = LampClip.BonePose(
                name: clip.unusedBoneName(rod ? "stem" : "ball"), at: [0, 0.5, 0], radius: 0.2)
            if rod { bone.setRod(true) }
            clip.keys[k].bones.append(bone)
        }
    }

    func removeBone(_ b: Int) {
        guard let k = keyIndex else { return }
        editClip { clip in
            guard clip.keys.indices.contains(k), clip.keys[k].bones.indices.contains(b) else { return }
            clip.keys[k].bones.remove(at: b)
        }
    }
}
