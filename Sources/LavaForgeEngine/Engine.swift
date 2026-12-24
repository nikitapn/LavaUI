import CLavaForgeCMS
import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore

let bufferCount: UInt32 = 3

final class Engine: @unchecked Sendable {
    let loop: EngineLoop

    var renderer: OpaquePointer?
    var scene: Scene
    /// The scene as it was made, imports included: what `ResetScene` returns
    /// to, and each script's `Node.authored`.
    var authored: Scene
    let scripts = ScriptHost()

    /// CPU mesh data survives Vulkan device replacement, including imported assets.
    var meshes = MeshLibrary()
    var meshHandles: [Int32: UInt32] = [:]
    /// Those uploaded with simpler versions for far away, to do so again on
    /// another device.
    private var meshesWithLevels: Set<Int32> = []
    private(set) var meshData: [Int32: MeshData] = [:]
    let cubeMesh: Int32
    let crateMesh: Int32
    let shipMesh: Int32
    let sphereMesh: Int32
    let planeMesh: Int32
    /// Cached asset mesh IDs by standardized file path, so loading a scene
    /// that references the same `.glb` across many nodes parses it once.
    private var assetMeshes: [String: [Int32?]] = [:]
    private var texturedAssets: [(model: GLTFModel, key: String, ids: [Int32?])] = []
    var textures = TextureCache()
    private var rendererConfig: (node: String, modifiers: [UInt64])?
    private(set) var rayTracingEnabled = ProcessInfo.processInfo.environment["LAVA_FORGE_NO_RT"] != "1"
    var environmentPath: String?
    private var agentServer: ForgeAgentServer?
    /// The renderer's volume for each metaball node, made the first time it
    /// is drawn and again when its resolution changes.
    var volumeHandles: [Int32: (handle: UInt32, resolution: SIMD3<Int32>)] = [:]
    struct CmsMesh {
        let handle: UInt32
        let origin: Vec3
        let bytes: Int
    }

    final class CmsUpload {
        let ids: [UInt32]
        var staged: [UInt32: CmsMesh] = [:]
        var offset = 0
        let stats: LFCmsStats
        init(_ ids: [UInt32], stats: LFCmsStats) {
            self.ids = ids
            self.stats = stats
        }
    }

    /// Live CMS voxel objects & their uploaded per-chunk GPU mesh/BLAS handles, by node id.
    struct CmsEntry {
        var vol: OpaquePointer
        var chunkMeshes: [UInt32: CmsMesh] = [:]
        var upload: CmsUpload?
        var replaceAll = true
        /// Stats captured when the last cut was published. lf_cms_stats
        /// waits for a cut in flight, so per-frame readers (the HUD) use
        /// these instead of asking: a remesh takes hundreds of milliseconds.
        var publishedStats: LFCmsStats?
        var config: VoxelConfig
        var useGpu: Bool = false
        var dualContour: Bool = false
        var uniformLevel: Int32 = -1
        var adaptiveLod: Bool = false
        var viewLod: Bool = false
        var pixelError: Float = 2.0
        // A projected-cell cut grows roughly quadratically with focal
        // length / error. Spend more of that budget on the silhouette
        // from orbit, where there are no fine surface patches to stream.
        func lodFocal(_ focal: Float, eye: Vec3) -> Float {
            guard config.isPlanet else { return focal }
            let orbit = min(1, max(0, eye.length / config.extent - 1))
            // Farther than from orbit it keeps the cut it had there: one any
            // coarser shows as bumps on its edge.
            return min(focal, pixelError * 28) * (1 + 2 * orbit) * max(1, eye.length / (2 * config.extent))
        }
        var showBricks: Bool = false
        var showOctree: Bool = false
        var showContours: Bool = false
        /// Boxes around the flood's tiles, coloured by what they cost.
        var showWater: Bool = false
        /// The edits could not be attached. Never save this volume over them.
        var loadFailed = false
    }
    var cmsVolumes: [Int32: CmsEntry] = [:]
    /// Pixels wide each picture of another world is (WorldPictures.swift).
    private var pictureSizes: [Int: UInt32] = [:]
    var detailEyes: [Int32: SIMD3<Double>] = [:]
    /// Sendable because a PlanetAsset answers reads from any thread (its
    /// tile cache locks), as generation's workers already rely on.
    private final class Planet: @unchecked Sendable {
        let handle: OpaquePointer
        init(path: String) throws {
            var error = [CChar](repeating: 0, count: 512)
            guard let handle = lf_cms_planet_load(path, &error, error.count) else {
                throw EngineFailure(message: "\(path): \(cText(error))")
            }
            self.handle = handle
        }

        deinit { lf_cms_planet_destroy(handle) }
    }
    private var planets: [String: Planet] = [:]

    /// Where a planet with an ocean holds water (lf_cms_ground_water), by
    /// node: the map's texture and the lakes' mesh. Built off the loop thread
    /// whenever the planet, its sea level or its ground changes; until the
    /// new map lands, the old one keeps drawing.
    private struct WaterMapKey: Equatable {
        var generation: UUID
        var planet: String
        var seaLevel: Float
        /// How many times edits have changed the node's ground.
        var edits: Int
    }
    /// The ground each ocean node's water stands on (lf_cms_planet_ground),
    /// built off the loop thread once per planet, then kept up to date with
    /// the node's volume on the loop thread, which edits it.
    private final class Ground: @unchecked Sendable {
        let handle: OpaquePointer
        init(_ handle: OpaquePointer) { self.handle = handle }
        deinit { lf_cms_ground_destroy(handle) }
    }
    private struct NodeGround {
        let generation = UUID()
        // Keep accepted volumes across renderer replacement. Loading a
        // scene creates a new ground even for the same path and node ID.
        var previous: BuiltWater?
        // Reuse the immutable terrain between batches. The loop only
        // mutates ground, and invalidates this copy when an edit lands.
        var flowGround: Ground?
        var pendingFlowTime = 0.0
        var planet: String
        var ground: Ground?
        var edits = 0
    }
    private var grounds: [Int32: NodeGround] = [:]
    private final class WaterCheckpoint {
        let handle: OpaquePointer
        init(_ handle: OpaquePointer) { self.handle = handle }
        deinit { lf_cms_checkpoint_destroy(handle) }
    }
    private var checkpoints: [Int32: WaterCheckpoint] = [:]
    private static let filmLifetime: Double = {
        let v = ProcessInfo.processInfo.environment["LAVA_FORGE_FILM_SECONDS"].flatMap(Double.init) ?? 3
        return v.isFinite && v >= 0 ? v : 3
    }()
    private(set) var waterAging = Engine.filmLifetime > 0

    func setWaterAging(_ enabled: Bool) {
        guard waterAging != enabled else { return }
        waterAging = enabled
        for flood in floods.values { lf_cms_flood_set_aging(flood.handle, enabled ? 1 : 0) }
        sendScene()
    }

    private struct WaterMap {
        var key: WaterMapKey
        var texture: Int32
        var cells: UInt32
        var layers: UInt32
        var lakes: UInt32 // 0 without lakes
        /// When the change began (systemUptime) and how long it takes.
        var started: Double
        var seconds: Float
        /// When a rebuild started from what this map showed (systemUptime):
        /// the change holds still there until the new map replaces it. The
        /// new map starts from that moment's levels, and a change still
        /// moving on while the job ran would jump back when it arrived, so
        /// a hole filling from a lake drained and refilled on every rebuild.
        var frozenAt: Double?

        /// How far the change has gone, eased out: water runs out of a
        /// breach fastest at first, while the head above it is highest.
        func progress(at now: Double) -> Float {
            guard seconds > 0 else { return 1 }
            let now = frozenAt.map { min(now, $0) } ?? now
            let t = Float(min(1, max(0, (now - started) / Double(seconds))))
            return 1 - (1 - t) * (1 - t)
        }
    }
    private var waterMaps: [Int32: WaterMap] = [:]
    /// What lf_cms_ground_water returned, destroyed with the box.
    private final class BuiltWater: @unchecked Sendable {
        let handle: OpaquePointer
        init(_ handle: OpaquePointer) { self.handle = handle }
        deinit { lf_cms_water_destroy(handle) }
    }
    /// The map each node wants, and the nodes with one being built: one
    /// build at a time per node, so a dragged slider costs the last value.
    private var wantedWaterMaps: [Int32: WaterMapKey] = [:]
    private var buildingWaterMaps: Set<Int32> = []
    /// 64 << 4 cells per face edge: about 15 m on a 10 km planet, built in
    /// about a second.
    private static let waterMapLevel: UInt32 = 4
    /// How far, in metres, the flood's trades must move a lake's level
    /// before the lakes are solved again (lf_cms_water_drift).
    private static let lakeDriftToSolve: Float = 0.02
    private static let surfaceFlow = ProcessInfo.processInfo.environment["LAVA_FORGE_SURFACE_FLOW"] == "1"
    /// LAVA_FORGE_HYBRID_WATER=1: Forge Planetary Water v2 (2.5D Multi-Layer
    /// SWE + Bounded GPU MLS-MPM splashes, docs/forge-water-v2.md).
    static let hybridWater = ProcessInfo.processInfo.environment["LAVA_FORGE_HYBRID_WATER"] == "1"
    /// LAVA_FORGE_VOLUME_FLOW=1: the sculpt brush's fourth op pours water
    /// into the volumetric solver, the only way 3D water appears until the
    /// lakes can hand theirs over (docs/forge-water.md, W5).
    static let volumeFlow = ProcessInfo.processInfo.environment["LAVA_FORGE_VOLUME_FLOW"] == "1" || hybridWater
    private static let floodTick = 0.05 // the solver's tick (lf_cms_flood_step)
    /// Cell spacing for volumetric water in metres (default 1.0 m: 8× fewer
    /// cells and 2× larger CFL steps than 0.5 m; set
    /// LAVA_FORGE_VOLUME_FLOW_SPACING=0.5 for fine caves).
    private static let floodSpacing: Double = {
        let v = ProcessInfo.processInfo.environment["LAVA_FORGE_VOLUME_FLOW_SPACING"].flatMap(Double.init) ?? 1.0
        return v.isFinite ? min(4.0, max(0.25, v)) : 1.0
    }()
    /// LAVA_FORGE_VOLUME_FLOW_LEVELS=N (1...3): full, settled water coarsens
    /// up to level N, 2^N times the spacing (docs/forge-water.md, adaptive
    /// volumetric grid). Off by default.
    private static let floodLevels: UInt32 = {
        let v = UInt32(ProcessInfo.processInfo.environment["LAVA_FORGE_VOLUME_FLOW_LEVELS"] ?? "") ?? 0
        return min(v, 3)
    }()
    /// LAVA_FORGE_VOLUME_FLOW_BRICK_BUDGET=N: past N bricks, with levels on,
    /// coarsen as far as grading allows. Surface and wall bricks stay fine.
    private static let floodBrickBudget =
        UInt32(ProcessInfo.processInfo.environment["LAVA_FORGE_VOLUME_FLOW_BRICK_BUDGET"] ?? "") ?? 0
    /// LAVA_FORGE_VOLUME_FLOW_CPU=1: the reference solver instead of the GPU's.
    private static let floodOnCpu = ProcessInfo.processInfo.environment["LAVA_FORGE_VOLUME_FLOW_CPU"] == "1"
    /// LAVA_FORGE_VOLUME_FLOW_CUBES=1: draw solver water cells as inset cubes
    /// (=2 also draws reservoir boundary cells).
    private static let floodCubes = Int32(ProcessInfo.processInfo.environment["LAVA_FORGE_VOLUME_FLOW_CUBES"] ?? "") ?? 0
    /// A volume's 3D water and what its last finished step left on the GPU.
    struct Flood {
        let handle: OpaquePointer
        /// The volume it reads: a re-created volume drops it.
        let vol: OpaquePointer
        var mesh: UInt32 = 0
        var grid: Int32 = -1
        var info = LFCmsFloodGrid()
        /// Simulated time owed. Capped, so a step slower than real time
        /// shows as lag instead of a backlog that never clears.
        var owed: Double = 0
        var steps = 0
        /// Water traded with the lakes (lf_cms_flood_exchange) not yet handed
        /// to their snapshot: a solve in flight reads it. By map cell, m³.
        var queued: [UInt32: Double] = [:]
        /// The flood's own water in the lakes' depth (lf_cms_flood_held), by
        /// map cell, as last measured: the lakes' solve and drift count it.
        var heldCells: [UInt32] = []
        var heldVolumes: [Double] = []
        /// m³ handed over since the lakes were last solved, and when that was.
        var moved: Double = 0
        var solved: Double = 0
        /// m³ the flood traded where no water could stand: it shows in
        /// neither balance, so it is logged.
        var lost: Double = 0
        /// What the solver was told its planet pulls with, nil for not yet.
        var gravity: Float?
        /// What the solver last got (lf_cms_flood_set_springs).
        var springs: [WaterSpring] = []
        var restoreFrame = false
        var waitingForLakes = false
        var rest = FloodRest()
        var sleeping = false
        /// Sleeping with rivers running through it, so its water is still
        /// in the solver, and where the eye was when it was last meshed.
        var steadyEye: Vec3?
        /// A step failed (lf_cms_flood_poll): out of VRAM, say. Stepping
        /// would fail the same way every tick, so it waits for a pour.
        var failed = false
        var lastStepSeconds: Float = 0
        /// Cached snapshot from the last completed step (`lf_cms_flood_stats`
        /// returns zeroes while the background worker is busy).
        var lastStats = LFCmsFloodStats()
        /// True when the pending water-map rebuild was triggered by this
        /// flood's own exchange (so its completion need not re-wake a settled flood).
        var ownWaterRebuild = false
        /// The last step's tile boxes (lf_cms_flood_debug_lines), copied
        /// because the flood's own are borrowed only until its next step.
        var tileLines: [LFCmsDebugLine] = []
        /// When the editor last got this flood's islands, and how many.
        var islandsSentAt: Double = -1
        var islandsSent = 0
    }
    var floods: [Int32: Flood] = [:]
    // Periodic HUD telemetry sampler (sent unreliable at ~12.5 Hz).
    private var lastPerfFrameTime: Double = 0
    private var lastPerfSendTime: Double = 0
    private var perfPeakFrameMs: Float = 0
    private var perfSmoothedFps: Float = 0
    private var lastCpuUsageSeconds: Double = 0
    private var lastCpuSampleWall: Double = 0
    private var cachedCpuPercent: Float = 0
    private var cachedRamMb: Float = 0
    // Speed up the clock without increasing the solver step or asking
    // the renderer to publish a full atlas more than once per batch.
    private static let flowSpeed: Double = {
        let value = ProcessInfo.processInfo.environment["LAVA_FORGE_FLOW_SPEED"].flatMap(Double.init) ?? 8
        return value.isFinite ? min(32, max(0.25, value)) : 8
    }()
    private static let flowTick = 0.05 / flowSpeed

    private func buildGround(node id: Int32, planet path: String) {
        guard let planet = planets[path], let generation = grounds[id]?.generation else { return }
        // `planet` stays alive while the closure holds it.
        DispatchQueue.global(qos: .utility).async { [self] in
            var error = [CChar](repeating: 0, count: 256)
            let built = lf_cms_planet_ground(planet.handle, Self.waterMapLevel, &error, error.count)
                .map { Ground($0) }
            let message = built == nil ? cText(error) : ""
            loop.post { [self] in
                guard grounds[id]?.generation == generation else { return }
                guard let built else {
                    log("water ground: \(message)")
                    return
                }
                grounds[id]?.ground = built
                dirty = true
            }
        }
    }

    /// `held`: the flood's measurement (lf_cms_flood_held) when the caller
    /// holds a newer one than `floods[id]`, as stepFloods does before it
    /// writes its copy back.
    private func requestWaterMap(node id: Int32, key: WaterMapKey,
                                 held: (cells: [UInt32], volumes: [Double])? = nil) {
        wantedWaterMaps[id] = key
        guard !buildingWaterMaps.contains(id), let ground = grounds[id]?.ground,
              grounds[id]?.planet == key.planet else { return }
        // The job floods a copy: the loop thread keeps following edits.
        guard let copy = grounds[id]?.flowGround
                ?? traceZone("Engine: ground copy", { lf_cms_ground_copy(ground.handle).map({ Ground($0) }) })
        else { return }
        if Self.surfaceFlow { grounds[id]?.flowGround = copy }
        // Bound a job's work. Debit only accepted ticks so a stale result
        // discarded after sculpting cannot lose simulation time.
        let ticks = UInt32(min(128, (grounds[id]?.pendingFlowTime ?? 0) / Self.flowTick))
        // An edit changes the water from what is on screen, over time; a new
        // planet or sea level replaces it at once.
        let shown = waterMaps[id].flatMap {
            $0.key.planet == key.planet && $0.key.seaLevel == key.seaLevel ? $0 : nil
        }
        let previous = grounds[id]?.previous
        let now = ProcessInfo.processInfo.systemUptime
        let progress = shown?.progress(at: now) ?? 1
        if shown != nil, waterMaps[id]?.frozenAt == nil { waterMaps[id]?.frozenAt = now }
        // With a flood, newly wet cells are already full in its simulation,
        // as lake water it leaves the lakes to draw: rising from the bed
        // drew them emptier than they were for seconds.
        let flags: UInt32 = floods[id] != nil ? UInt32(LF_CMS_WATER_WET_AT_ONCE) : 0
        // The flood's own water in the lakes' depth: a pit it filled from a
        // lake is not paid for again by the lake's level.
        let heldCells = held?.cells ?? floods[id]?.heldCells ?? []
        let heldVolumes = held?.volumes ?? floods[id]?.heldVolumes ?? []
        buildingWaterMaps.insert(id)
        DispatchQueue.global(qos: .utility).async { [self] in
            var error = [CChar](repeating: 0, count: 256)
            // `previous` stays alive, and is only read, while the closure holds it.
            let handle = Self.surfaceFlow
                ? lf_cms_ground_flow(copy.handle, Double(key.seaLevel), previous?.handle, ticks, &error, error.count)
                : lf_cms_ground_water(copy.handle, Double(key.seaLevel), previous?.handle, progress, flags,
                                      heldCells, heldVolumes, UInt32(heldCells.count), &error, error.count)
            let built = handle.map { BuiltWater($0) }
            let message = built == nil ? cText(error) : ""
            loop.post { [self] in
                buildingWaterMaps.remove(id)
                guard let wanted = wantedWaterMaps[id], grounds[id]?.generation == wanted.generation else {
                    waterMaps[id]?.frozenAt = nil
                    return
                }
                // Still frozen: the newer request starts where this one did.
                if wanted != key {
                    requestWaterMap(node: id, key: wanted)
                    return
                }
                // Below, either the new map replaces the shown one or none
                // comes, and the one shown moves on again.
                waterMaps[id]?.frozenAt = nil
                guard let built, let renderer else {
                    if !message.isEmpty { log("water map: \(message)") }
                    return
                }
                var uploadError = [CChar](repeating: 0, count: 256)
                var cells: UInt32 = 0
                var layers: UInt32 = 0
                guard let atlas = lf_cms_water_atlas(built.handle, &cells, &layers) else { return }
                let texture = lf_renderer_create_texture_rgba8(renderer, atlas, 6 * cells, layers * cells, 0,
                                                               &uploadError, uploadError.count)
                guard texture >= 0 else {
                    log("water map upload: \(cText(uploadError))")
                    return
                }
                var vertices: UnsafePointer<LFCmsVertex>?
                var indices: UnsafePointer<UInt32>?
                var vertexCount: UInt32 = 0
                var indexCount: UInt32 = 0
                lf_cms_water_lakes(built.handle, &vertices, &vertexCount, &indices, &indexCount)
                var lakes: UInt32 = 0
                if let vertices, let indices, indexCount > 0 {
                    // LFCmsVertex is LFVertex byte for byte. Submit asynchronously
                    // without building a BLAS (lakes are raster-only).
                    lf_renderer_begin_mesh_batch(renderer)
                    lakes = vertices.withMemoryRebound(to: LFVertex.self, capacity: Int(vertexCount)) {
                        lf_renderer_create_raster_mesh(renderer, $0, vertexCount, indices, indexCount,
                                                       &uploadError, uploadError.count)
                    }
                    if lf_renderer_submit_mesh_batch(renderer) == 0 { lakes = 0 }
                    if lakes == 0 { log("lake upload: \(cText(uploadError))") }
                }
                lf_cms_water_trim(built.handle)
                if let old = waterMaps[id] { destroyWaterMap(old) }
                if Self.surfaceFlow, let pending = grounds[id]?.pendingFlowTime {
                    grounds[id]?.pendingFlowTime = lf_cms_water_moving(built.handle) != 0
                        ? max(0, pending - Double(ticks) * Self.flowTick) : 0
                }
                grounds[id]?.previous = built
                // The flood trades with the lakes as they now stand.
                if var flood = floods[id] {
                    lf_cms_flood_set_water(flood.handle, built.handle)
                    flood.waitingForLakes = false
                    if !flood.ownWaterRebuild {
                        flood.sleeping = false
                        flood.rest = FloodRest()
                        flood.steadyEye = nil
                        if let network = rivers[id]?.network { lf_cms_rivers_wake(network.handle) }
                    }
                    flood.ownWaterRebuild = false
                    floods[id] = flood
                }
                waterMaps[id] = WaterMap(key: key, texture: texture, cells: cells, layers: layers, lakes: lakes,
                                         started: ProcessInfo.processInfo.systemUptime,
                                         seconds: lf_cms_water_seconds(built.handle))
                dirty = true
            }
        }
    }

    /// Destroy before the volume: a step in flight reads its field.
    private func dropFlood(_ id: Int32) {
        guard let flood = floods.removeValue(forKey: id) else { return }
        lf_cms_flood_destroy(flood.handle)
        if let renderer {
            if flood.mesh != 0 { lf_renderer_destroy_mesh(renderer, flood.mesh) }
            if flood.grid >= 0 { lf_renderer_destroy_texture(renderer, flood.grid) }
        }
    }

    /// Host bricks and GPU buffers over the wet cells they serve: what the
    /// adaptive grid saves (0 with nothing wet).
    private static func kibPerCell(_ st: LFCmsFloodStats) -> Double {
        st.liquid > 0 ? Double(st.host_bytes + st.device_bytes) / 1024 / Double(st.liquid) : 0
    }

    /// The node's flood, made on first use with the lakes it trades with.
    func ensureFlood(_ nodeID: Int32) -> OpaquePointer? {
        guard let entry = cmsVolumes[nodeID] else { return nil }
        if let flood = floods[nodeID], flood.vol != entry.vol { dropFlood(nodeID) }
        if let flood = floods[nodeID] { return flood.handle }
        guard let handle = lf_cms_flood_create(entry.vol, Self.floodSpacing, Self.floodOnCpu ? 0 : 1) else { return nil }
        lf_cms_flood_set_lifetime(handle, Self.filmLifetime)
        lf_cms_flood_set_aging(handle, waterAging ? 1 : 0)
        if Self.floodLevels > 0 { lf_cms_flood_set_levels(handle, Self.floodLevels, Self.floodBrickBudget) }
        if Self.floodCubes > 0 { lf_cms_flood_set_debug_cubes(handle, Self.floodCubes) }
        lf_cms_flood_set_debug_tiles(handle, entry.showWater ? 1 : 0)
        if let renderer {
            var context = LFRenderVulkanContext()
            lf_renderer_get_vulkan_context(renderer, &context)
            lf_cms_flood_bind_graphics(handle, context.graphics_family)
        }
        floods[nodeID] = Flood(handle: handle, vol: entry.vol)
        if let water = grounds[nodeID]?.previous { lf_cms_flood_set_water(handle, water.handle) }
        return handle
    }

    /// After a terrain edit: wake the flood only when the edit reaches its
    /// water. Waking a sleeping flood restores and uploads all of it, and
    /// it then pages out again: an edit anywhere in the world froze the
    /// editor for that. A flood woken later samples the terrain afresh.
    func wakeFloodForEdit(_ id: Int32) {
        terrainEdits += 1
        guard let flood = floods[id] else { return }
        if lf_cms_flood_edits_reach_water(flood.handle) != 0 { wakeFlood(id) }
    }

    func wakeFlood(_ id: Int32) {
        floods[id]?.sleeping = false
        floods[id]?.failed = false
        floods[id]?.rest = FloodRest()
        floods[id]?.steadyEye = nil
        if let network = rivers[id]?.network { lf_cms_rivers_wake(network.handle) }
    }

    /// Where the terrain of a planet with rivers was edited at one, its
    /// flood takes over that stretch (lf_cms_rivers_run, in stepFloods).
    private func followRivers() {
        guard Self.hybridWater else { return }
        for (id, state) in rivers {
            guard let network = state.network, let entry = cmsVolumes[id], !entry.loadFailed,
                  lf_cms_rivers_follow(network.handle, entry.vol) == 1, ensureFlood(id) != nil else { continue }
            wakeFlood(id)
            dirty = true
        }
    }

    /// Moves the waves running down the rivers below dams.
    private func advanceRivers(_ delta: Double) {
        for (id, state) in rivers {
            guard let network = state.network else { continue }
            let change = lf_cms_rivers_advance(network.handle, delta)
            if change & UInt32(LF_CMS_RIVERS_REDRAW) != 0 {
                rivers[id]?.stale = true
                dirty = true
            }
            if change & UInt32(LF_CMS_RIVERS_WAVES) != 0 {
                rivers[id]?.wavesStale = true
                dirty = true
            }
            if change & UInt32(LF_CMS_RIVERS_WAKE) != 0 { wakeFlood(id) }
        }
    }

    /// Gives each voxel node's flood the springs its scene has now, making
    /// the flood when a node first gets one. Compared every tick rather than
    /// sent by each edit: undo, a loaded scene and a rebuilt volume all
    /// change them too.
    private func syncSprings() {
        guard Self.hybridWater else { return }
        for node in scene.nodes {
            guard let springs = node.voxel?.springs, springs != floods[node.id]?.springs ?? [],
                  cmsVolumes[node.id]?.loadFailed == false, let handle = ensureFlood(node.id) else { continue }
            let list = springs.map { LFCmsSpring(x: $0.x, y: $0.y, z: $0.z, flow: $0.flow) }
            _ = lf_cms_flood_set_springs(handle, list, UInt32(list.count))
            floods[node.id]?.springs = springs
            wakeFlood(node.id)
            dirty = true
        }
    }

    private func pour(nodeID: Int32, at point: Vec3, radius: Float) {
        guard let handle = ensureFlood(nodeID) else { return }
        lf_cms_flood_pour(handle, point.x, point.y, point.z, radius)
        wakeFlood(nodeID)
        dirty = true
    }

    /// After a cut or fill reaching `extent` from `point`: where water stands
    /// over it, the flood simulates the space around it, so a lake bed
    /// opened from below drains through the new hole (W5).
    private func activateFlood(nodeID: Int32, at point: Vec3, extent: Float) {
        guard Self.volumeFlow, cmsVolumes[nodeID]?.config.isPlanet == true,
              grounds[nodeID]?.previous != nil, let handle = ensureFlood(nodeID) else { return }
        var lo = [point.x - extent, point.y - extent, point.z - extent]
        var hi = [point.x + extent, point.y + extent, point.z + extent]
        if lf_cms_flood_activate(handle, &lo, &hi) != 0 {
            wakeFlood(nodeID)
            dirty = true
        }
    }

    /// Publish what each finished step left, then start the next with the
    /// time owed since; `delta` 0 while paused only publishes.
    private func stepFloods(delta: Double) {
        traceZone("Engine: step floods") {
            for id in Array(floods.keys) {
                guard var flood = floods[id] else { continue }
                guard cmsVolumes[id]?.vol == flood.vol else {
                    dropFlood(id)
                    continue
                }
                let gravity = scene[id]?.voxel?.surfaceGravity ?? VoxelConfig.earthGravity
                if flood.gravity != gravity {
                    lf_cms_flood_set_gravity(flood.handle, Double(gravity))
                    // Steady under another pull, its streams are not any more.
                    if flood.gravity != nil {
                        wakeFlood(id)
                        flood = floods[id] ?? flood
                    }
                    flood.gravity = gravity
                }
                var error = [CChar](repeating: 0, count: 256)
                switch lf_cms_flood_poll(flood.handle, &error, error.count) {
                case 1:
                    publishFlood(&flood)
                    reportWaterIslands(id, &flood)
                    var cells: UnsafePointer<UInt32>?
                    var volumes: UnsafePointer<Double>?
                    let count = Int(lf_cms_flood_exchange(flood.handle, &cells, &volumes))
                    if let cells, let volumes {
                        for k in 0..<count { flood.queued[cells[k], default: 0] += volumes[k] }
                    }
                    var heldCells: UnsafePointer<UInt32>?
                    var heldVolumes: UnsafePointer<Double>?
                    let held = Int(lf_cms_flood_held(flood.handle, &heldCells, &heldVolumes))
                    if held >= 0 {
                        flood.heldCells = heldCells.map { Array(UnsafeBufferPointer(start: $0, count: held)) } ?? []
                        flood.heldVolumes = heldVolumes.map { Array(UnsafeBufferPointer(start: $0, count: held)) } ?? []
                    }
                    let st = lf_cms_flood_stats(flood.handle)
                    flood.lastStats = st
                    flood.lastStepSeconds = st.seconds
                    if flood.rest.observe(peak: Double(st.max_speed), rms: Double(st.rms_speed),
                                          stored: st.stored, exchanged: st.exchanged,
                                          pending: st.pending, dispersed: st.dispersed) {
                        let result = lf_cms_flood_sleep(flood.handle, &error, error.count)
                        if result < 0 { log("flood sleep: \(cText(error))") }
                        if result != 0 {
                            flood.sleeping = true
                            flood.owed = 0
                            flood.lastStats.bricks = 0
                            log(String(format: "flood: settled (%.2f m³ held, %.2f m/s max, %.2f m/s rms), sleeping",
                                       st.stored, st.max_speed, st.rms_speed))
                        }
                    }
                case -1:
                    log("flood: \(cText(error)); stopped until the next pour")
                    flood.failed = true
                    flood.owed = 0
                default: break
                }
                traceZone("Engine: trade with lakes") { tradeWithLakes(id, &flood) }
                let eye = worldMatrix(of: id)?.inverse?.transformPoint(camera.eye) ?? Vec3(0, 0, 0)
                if delta > 0, !flood.sleeping, !flood.waitingForLakes, let network = rivers[id]?.network {
                    let state = lf_cms_rivers_run(network.handle, flood.handle)
                    if state & UInt32(LF_CMS_RIVERS_REDRAW) != 0 {
                        rivers[id]?.stale = true
                        dirty = true
                    }
                    if state & UInt32(LF_CMS_RIVERS_STEADY) != 0 {
                        flood.sleeping = true
                        flood.steadyEye = eye
                        flood.owed = 0
                        log("flood: its rivers run steadily, resting")
                    }
                }
                // At rest it is still drawn finer near the eye.
                if let last = flood.steadyEye, (eye - last).length > 40,
                   lf_cms_flood_step(flood.handle, 0, eye.x, eye.y, eye.z) == 1 {
                    flood.steadyEye = eye
                }
                if !flood.sleeping && !flood.failed && !flood.waitingForLakes {
                    flood.owed = min(flood.owed + delta, 2 * Self.floodTick)
                    var ticks = UInt32(flood.owed / Self.floodTick + 1e-6)
                    if Double(flood.lastStepSeconds) > Self.floodTick {
                        ticks = min(ticks, 1)
                    }
                    // The grid of widespread water is sent around the eye.
                    if flood.restoreFrame { ticks = 0 }
                    if ticks > 0 || flood.restoreFrame, lf_cms_flood_step(flood.handle, ticks, eye.x, eye.y, eye.z) == 1 {
                        flood.restoreFrame = false
                        flood.owed = max(0, flood.owed - Double(ticks) * Self.floodTick)
                    }
                }
                floods[id] = flood
            }
        }
    }

    /// How far the water's surface is above a point of the world, and how the
    /// water runs there: the flood's where it has ground, else the lakes, the
    /// sea and the resting rivers. Nil in the dry. The floods answer
    /// near the points they were told to watch (watchWater).
    func water(at p: SIMD3<Double>, _ volumes: [VolumeFrame]) -> (depth: Float, flow: Vec3)? {
        var deepest: (depth: Float, flow: Vec3)?
        for volume in volumes {
            let id = volume.id, world = volume.world, radius = volume.radius
            let local = volume.inverse.transformPoint(Vec3(p)), at = [local.x, local.y, local.z]
            let elevation = radius > 0 ? Double(local.length) - Double(radius) : Double(local.y)
            func take(_ w: LFCmsWaterAt) {
                let depth = Float(Double(w.surface) - elevation) * world.transformDirection(Vec3(1, 0, 0)).length
                guard depth > max(deepest?.depth ?? 0, 0) else { return }
                deepest = (depth, world.transformDirection(Vec3(w.velocity.0, w.velocity.1, w.velocity.2)))
            }
            var found = LFCmsWaterAt()
            var floods = false
            if let flood = self.floods[id], flood.vol == volume.vol {
                let state = lf_cms_flood_water_at(flood.handle, at, &found)
                if state == 1 { take(found) }
                floods = state >= 0
            }
            guard radius > 0, let sea = scene[id]?.voxel?.seaLevel else { continue }
            if !floods {
                if let lakes = grounds[id]?.previous {
                    if lf_cms_water_at(lakes.handle, at, &found) == 1 { take(found) }
                } else if scene[id]?.voxel?.planetFile == nil, elevation < Double(sea) {
                    // An ocean with no map covers whatever is lower.
                    take(LFCmsWaterAt(surface: sea, floor: -Float.greatestFiniteMagnitude, velocity: (0, 0, 0)))
                }
            }
            if let network = rivers[id]?.network, lf_cms_rivers_water_at(network.handle, at, &found) == 1 { take(found) }
        }
        return deepest
    }

    func forgetWatchedWater() {
        for flood in floods.values { lf_cms_flood_watch(flood.handle, nil, 0) }
    }

    /// Hand the flood's trade to the lakes' snapshot, unless a solve is
    /// reading it, and solve again once it has moved them: the flood then
    /// sees the new levels (lf_cms_flood_set_water on publication).
    private func tradeWithLakes(_ id: Int32, _ flood: inout Flood) {
        guard !buildingWaterMaps.contains(id), let water = grounds[id]?.previous else { return }
        // Surface flow makes cells on dry ground from the ground its next
        // job reads; the job is not running, so reading it here is safe.
        let ground = grounds[id]?.flowGround ?? grounds[id]?.ground
        for (cell, volume) in flood.queued {
            if lf_cms_water_exchange(water.handle, ground?.handle, cell, volume) == 0 {
                flood.lost += volume
            }
            flood.moved += abs(volume)
        }
        flood.queued.removeAll()
        let now = ProcessInfo.processInfo.systemUptime
        // Solve the lakes again only once the trades have visibly moved a
        // lake's level. A flood lapping at a shore trades in and out every
        // step: counted by the cubic metre, that re-solved the whole map
        // every two seconds for as long as the flood was awake. Surface
        // flow has no pools to measure, and keeps the volume rule.
        // Within two seconds of the last solve nothing is asked for, so the
        // drift (a scan of each changed pool) is not worth finding.
        guard now - flood.solved > 2, let key = wantedWaterMaps[id] else { return }
        let drift = lf_cms_water_drift(water.handle, flood.heldCells, flood.heldVolumes,
                                       UInt32(flood.heldCells.count))
        let visible = drift >= 0 ? drift >= Self.lakeDriftToSolve : flood.moved >= 1.0
        if visible {
            flood.moved = 0
            flood.solved = now
            flood.ownWaterRebuild = true
            // This step's measurement: `floods[id]` still holds the last one
            // until stepFloods writes its copy back.
            requestWaterMap(node: id, key: key, held: (flood.heldCells, flood.heldVolumes))
        }
    }

    private func publishFlood(_ flood: inout Flood) {
        traceZone("Engine: publish flood") {
            guard let renderer else { return }
            // A still hybrid flood is not meshed again: keep what is drawn.
            // With nothing drawn, rebinding makes its next step publish.
            if lf_cms_flood_republished(flood.handle) == 0 {
                if flood.mesh == 0 {
                    var context = LFRenderVulkanContext()
                    lf_renderer_get_vulkan_context(renderer, &context)
                    lf_cms_flood_bind_graphics(flood.handle, context.graphics_family)
                }
                return
            }
            var error = [CChar](repeating: 0, count: 256)
            var mesh: UInt32 = 0
            var info = LFCmsFloodGrid()
            var grid: Int32 = -1
            var draw = LFCmsFloodDraw()
            let indirect = lf_cms_flood_take_draw(flood.handle, &draw) != 0
            if indirect {
                info = draw.grid
                mesh = lf_renderer_import_flood(renderer, draw.owner, lf_cms_flood_release_draw,
                                                draw.buffer, draw.ready, draw.index_offset, draw.grid_offset,
                                                info.width, info.height, &grid, &error, error.count)
                if mesh == 0 {
                    log("flood GPU publication: \(cText(error))")
                    return
                }
            } else {
                var vertices: UnsafePointer<LFCmsVertex>?
                var indices: UnsafePointer<UInt32>?
                var vertexCount: UInt32 = 0
                var indexCount: UInt32 = 0
                lf_cms_flood_mesh(flood.handle, &vertices, &vertexCount, &indices, &indexCount)
                if let vertices, let indices, indexCount > 0 {
                    // LFCmsVertex is LFVertex byte for byte. Submit asynchronously
                    // without building a BLAS (water is raster-only).
                    lf_renderer_begin_mesh_batch(renderer)
                    mesh = vertices.withMemoryRebound(to: LFVertex.self, capacity: Int(vertexCount)) {
                        lf_renderer_create_raster_mesh(renderer, $0, vertexCount, indices, indexCount, &error, error.count)
                    }
                    if lf_renderer_submit_mesh_batch(renderer) == 0 { mesh = 0 }
                    if mesh == 0 { log("flood mesh upload: \(cText(error))") }
                }
                if let bytes = lf_cms_flood_grid(flood.handle, &info) {
                    grid = lf_renderer_create_texture_rgba8(renderer, bytes, info.width, info.height, 0,
                                                            &error, error.count)
                    if grid < 0 { log("flood grid upload: \(cText(error))") }
                }
            }
            if flood.mesh != 0 { lf_renderer_destroy_mesh(renderer, flood.mesh) }
            if flood.grid >= 0 { lf_renderer_destroy_texture(renderer, flood.grid) }
            flood.mesh = mesh
            flood.grid = grid
            flood.info = info
            flood.steps += 1
            // About every five seconds of simulation: the balance and the cost.
            if flood.steps % 25 == 1 {
                let st = lf_cms_flood_stats(flood.handle)
                let levels = st.level_bricks
                log(String(format: "flood (%@): %.3f m³ poured, %.3f from lakes and rivers, %.3f held, %.3f pending, %.3f dispersed, error %.2e, %.3f traded where no water stands; %u bricks (%u/%u/%u/%u by level, %u asleep in %u islands), %u substeps, residual %.1e, %.2f m/s peak at (%.0f %.0f %.0f), %u faces at the speed limit, %.3f m/s rms, step %.1f ms, %.1f KiB per wet cell",
                           indirect ? "GPU, indirect" : (st.gpu != 0 ? "GPU" : "CPU"), st.added, st.exchanged, st.stored, st.pending, st.dispersed, st.error,
                           flood.lost, st.bricks, levels.0, levels.1, levels.2, levels.3,
                           st.sleeping_bricks, st.islands, st.substeps, st.residual, st.max_speed, st.fastest_at.0, st.fastest_at.1, st.fastest_at.2, st.limited, st.rms_speed, Double(st.seconds) * 1000,
                           Self.kibPerCell(st)))
            }
            dirty = true
        }
    }

    private func destroyWaterMap(_ map: WaterMap) {
        guard let renderer else { return }
        lf_renderer_destroy_texture(renderer, map.texture)
        if map.lakes != 0 { lf_renderer_destroy_mesh(renderer, map.lakes) }
    }

    /// A planet's rivers at rest (lf_cms_planet_rivers) and the mesh of
    /// those near the eye. Both are built off the loop thread, one job at a
    /// time: the mesh is the network's until the next job.
    private final class Rivers: @unchecked Sendable {
        let handle: OpaquePointer
        init(_ handle: OpaquePointer) { self.handle = handle }
        deinit { lf_cms_rivers_destroy(handle) }
    }
    private struct NodeRivers {
        let generation = UUID()
        var planet: String
        var seaLevel: Float
        var network: Rivers?
        var busy = false
        var mesh: UInt32 = 0 // 0 without rivers near
        /// The rivers a wave runs down, made again as it moves.
        var waves: UInt32 = 0
        var wavesStale = false
        /// The eye the mesh was built around, in planet space.
        var center: Vec3?
        /// A stretch went live or back to rest, or carries less water, since.
        var stale = false
    }
    private var rivers: [Int32: NodeRivers] = [:]
    /// LAVA_FORGE_RIVERS=0 draws none.
    private static let drawsRivers = ProcessInfo.processInfo.environment["LAVA_FORGE_RIVERS"] != "0"
    /// How far from the eye rivers are drawn, metres: the widest is about
    /// two pixels there. The mesh reaches further, so that it can be reused
    /// until the eye has moved by the difference.
    private static let riverReach: Float = 6000
    private static let riverSlack: Float = 1000

    private func destroyRivers(_ id: Int32) {
        guard let old = rivers.removeValue(forKey: id), let renderer else { return }
        for mesh in [old.mesh, old.waves] where mesh != 0 { lf_renderer_destroy_mesh(renderer, mesh) }
    }

    /// The meshes of the node's rivers near `eye` (planet space), 0 until
    /// there are any. Asks for the network and for new meshes as needed.
    private func riverMeshes(for node: SceneNode, seaLevel: Float, eye: Vec3) -> (rest: UInt32, waves: UInt32) {
        guard Self.drawsRivers, let path = node.voxel?.planetFile, let planet = planets[path] else { return (0, 0) }
        let id = node.id
        if let old = rivers[id], old.planet != path || old.seaLevel != seaLevel { destroyRivers(id) }
        let state = rivers[id] ?? NodeRivers(planet: path, seaLevel: seaLevel)
        rivers[id] = state
        let current = (rest: state.mesh, waves: state.waves)
        guard !state.busy else { return current }
        let generation = state.generation
        if let network = state.network {
            var center = eye
            var parts: [Int32] = [0, 1]
            if !state.stale, let last = state.center, (last - eye).length < Self.riverSlack {
                guard state.wavesStale else { return current }
                (center, parts) = (last, [1])
            }
            rivers[id]?.busy = true
            rivers[id]?.stale = false
            rivers[id]?.wavesStale = false
            DispatchQueue.global(qos: .utility).async { [self, center, parts] in
                // Borrowed from `network`, which no other job touches while
                // this one is `busy`.
                var made: [(UnsafePointer<LFCmsVertex>?, UInt32, UnsafePointer<UInt32>?, UInt32)] = []
                for part in parts {
                    var vertices: UnsafePointer<LFCmsVertex>?
                    var indices: UnsafePointer<UInt32>?
                    var vertexCount: UInt32 = 0
                    var indexCount: UInt32 = 0
                    lf_cms_rivers_mesh(network.handle, [center.x, center.y, center.z], Self.riverReach + Self.riverSlack,
                                       part, &vertices, &vertexCount, &indices, &indexCount)
                    made.append((vertices, vertexCount, indices, indexCount))
                }
                nonisolated(unsafe) let meshes = made
                loop.post { [self] in
                    guard rivers[id]?.generation == generation else { return }
                    rivers[id]?.busy = false
                    guard let renderer else { return }
                    for (part, (vertices, vertexCount, indices, indexCount)) in zip(parts, meshes) {
                        var mesh: UInt32 = 0
                        if let vertices, let indices, indexCount > 0 {
                            var error = [CChar](repeating: 0, count: 256)
                            lf_renderer_begin_mesh_batch(renderer)
                            mesh = vertices.withMemoryRebound(to: LFVertex.self, capacity: Int(vertexCount)) {
                                lf_renderer_create_raster_mesh(renderer, $0, vertexCount, indices, indexCount, &error, error.count)
                            }
                            if lf_renderer_submit_mesh_batch(renderer) == 0 { mesh = 0 }
                            if mesh == 0 { log("river upload: \(cText(error))") }
                        }
                        let field = part == 0 ? \NodeRivers.mesh : \NodeRivers.waves
                        if let old = rivers[id]?[keyPath: field], old != 0 { lf_renderer_destroy_mesh(renderer, old) }
                        rivers[id]?[keyPath: field] = mesh
                    }
                    _ = network
                    rivers[id]?.center = center
                    dirty = true
                }
            }
        } else {
            rivers[id]?.busy = true
            // `planet` stays alive while the closure holds it.
            DispatchQueue.global(qos: .utility).async { [self] in
                var error = [CChar](repeating: 0, count: 256)
                let built = lf_cms_planet_rivers(planet.handle, Double(seaLevel), &error, error.count)
                    .map { Rivers($0) }
                let message = built == nil ? cText(error) : ""
                loop.post { [self] in
                    guard rivers[id]?.generation == generation else { return }
                    guard let built else {
                        log("rivers: \(message)") // stays busy: no use asking again
                        return
                    }
                    rivers[id]?.busy = false
                    rivers[id]?.network = built
                    dirty = true
                }
            }
        }
        return current
    }

    /// The node's water map for this frame: follows the volume's edits, asks
    /// for a new map when the planet, sea level or ground changed, and draws
    /// with whatever map it has.
    private func waterMap(for node: SceneNode, seaLevel: Float, volume: OpaquePointer?) -> WaterMap? {
        guard let path = node.voxel?.planetFile else { return nil }
        if grounds[node.id]?.planet != path {
            grounds[node.id] = NodeGround(planet: path)
            buildGround(node: node.id, planet: path)
        }
        if let generation = grounds[node.id]?.generation, let ground = grounds[node.id]?.ground {
            // -1 while the volume generates or cuts: the next frame retries.
            switch volume.map({ v in traceZone("Engine: ground follow") { lf_cms_ground_follow(ground.handle, v) } }) {
            case 1:
                grounds[node.id]?.edits += 1
                grounds[node.id]?.flowGround = nil
            case -1:
                pollGroundFollow = true
            default:
                break
            }
            let key = WaterMapKey(generation: generation, planet: path, seaLevel: seaLevel,
                                  edits: grounds[node.id]?.edits ?? 0)
            if wantedWaterMaps[node.id] != key { requestWaterMap(node: node.id, key: key) }
        }
        return waterMaps[node.id].flatMap { $0.key.planet == path ? $0 : nil }
    }
    private final class Recipe {
        let handle: OpaquePointer

        init(path: String) throws {
            var error = [CChar](repeating: 0, count: 512)
            guard let handle = lf_cms_recipe_load(path, &error, error.count) else {
                throw EngineFailure(message: "\(path): \(cText(error))")
            }
            self.handle = handle
        }

        deinit { lf_cms_recipe_destroy(handle) }
    }
    private var recipes: [String: Recipe] = [:]
    /// A ground follow (lf_cms_ground_follow) answered -1 while drawing:
    /// its job is measuring columns, so the next frame must poll it.
    private var pollGroundFollow = false
    /// Volumes a scene load made out of date: same node and config as before,
    /// but their sculpting belongs to the scene that was replaced. The next
    /// draw rebuilds them from the new scene's `.cms` file or seed.
    private var staleCmsVolumes: Set<Int32> = []
    var sceneBaseDir: URL?
    /// Interactive CSG sculpt brush state for the selected Voxel node.
    var sculptActive = false
    /// 0 = Carve, 1 = Add, 2 = Paint (material only).
    var sculptOp: UInt8 = 0
    /// SetSculptBrush's `op` that places springs.
    static let springOp: UInt8 = 4
    /// The flow of the next spring placed, m³/s.
    private(set) var springFlow = WaterSpring.defaultFlow
    /// Which of the selected node's springs the flow slider sets, or -1.
    private(set) var selectedSpring = -1
    /// The node `selectedSpring` is of.
    private var springNode: Int32 = -1
    /// 0 = Sphere, 1 = Box, 2 = Stamp.
    var sculptShape: UInt8 = 0
    var sculptRadius: Float = 3.0
    /// 0 = Auto, 1 = Rock, 2 = Dirt, 3 = Snow, 4 = Ice.
    var sculptMaterial: UInt8 = 0
    /// Brush rotation in degrees (Surface uses yaw about up/gravity; Free uses yaw/pitch/roll).
    var sculptYaw: Float = 0
    var sculptPitch: Float = 0
    var sculptRoll: Float = 0
    /// 0 = Surface (raycast + planet gravity alignment + verticalOffset), 1 = Free (camera ray at distance).
    var sculptPlacement: UInt8 = 0
    /// Camera-to-brush distance in Free placement mode.
    var sculptDistance: Float = 20.0
    /// Offset along the local up/gravity vector in Surface placement mode (negative sinks into surface).
    var sculptVerticalOffset: Float = 0
    var sculptDragging = false
    var sculptHitWorld: Vec3?
    /// The same hit in the node's own space, where strokes are applied; the
    /// stamp preview is drawn from it so it shows the node's rotation too.
    var sculptHitLocal: Vec3?
    /// Un-offset surface hit in Surface mode, so adjusting verticalOffset updates the preview live.
    var sculptBaseLocal: Vec3?
    /// Last viewport cursor (0...1) seen during sculpt hover/drag, so Free mode sliders update live.
    var lastSculptCursor: (Float, Float)?
    var lastSculptLocal: Vec3?
    /// Modular 3D Build mode state (`0.25 m` construct grids).
    let buildCatalog = PartCatalog.default
    private var deviceIndex = DeviceIndex()
    /// The touchscreens, PLCs, gates and turbines in the scene as it is now.
    var devices: DeviceIndex {
        deviceIndex.update(scene.constructs, catalog: buildCatalog)
        return deviceIndex
    }
    /// What each volume's water knows to be built on it (followStructures).
    var structuresTold: [Int32: (vol: OpaquePointer, constructs: [Construct], gates: GateOpenings)] = [:]
    /// Where the gates' panels are, by construct and part, on their way to
    /// where the scene sets them (moveGates).
    typealias GateOpenings = [UInt32: [UInt32: Float]]
    var gatesAt: GateOpenings = [:]
    var gatesMoving = false
    var gatesOf: [Construct] = []
    /// The gate under the cursor in Operate mode, and the one being dragged.
    var buildGateHover: ConstructPartHit?
    var gateDrag: (hit: ConstructPartHit, opening: Float, height: Double, before: Authoring)?
    var buildPartPieces: [String: [PartPiece]] = [:]
    let placedParts = PlacedParts()
    let partFinder = PartFinder()
    /// Somebody on foot (WalkController), and what they look like.
    /// Everybody in the world, by id (Players.swift), what they asked for since
    /// the last tick, and how the one here sees it.
    var players: [Walk] = []
    var asked: [(player: Int32, action: PlayerAction)] = []
    var walkView = WalkView()
    var walkFigure: WalkFigure?
    /// What moves by itself goes by its ticks.
    var clock = SimClock()
    /// Counts edits of any terrain, for what is made from it.
    var terrainEdits = 0
    /// While somebody walks, or something is loose.
    var solid: SolidWorld?
    /// Those that fly or have flown (ShipController).
    var ships: [Int32: Ship] = [:]
    var shipPieces: [ShipModel.Piece: Int32] = [:]
    var shipToldAt = 0.0
    var pipesTold: (volumes: [Int32: OpaquePointer], constructs: [Construct]) = ([:], [])
    /// The electricity (PowerController), and the turbines' rotors: how far
    /// round each is, and how fast it turns, in radians.
    var power = PowerState()
    /// It has to be worked out anew at once, not at its next tick.
    var powerDue = true
    let plc = PLCManager()
    let hmi = HMIManager()
    var turbines: [PartRef: (flow: Double, head: Double, gravity: Double)] = [:]
    var rotorAt: [PartRef: (angle: Double, speed: Double)] = [:]
    /// The Cable mode: the part a cable starts at, and the one it would go to.
    var cableFrom: TerminalRef?
    var cableHover: TerminalRef?
    var cableMesh: Int32?
    var buildActive = false
    /// 0 = Place, 1 = Route, 2 = Delete, 3 = Operate, 4 = Cable.
    var buildMode: UInt8 = 0
    var buildPartId: String = "pipe.straight.4"
    var buildSnapCells: UInt8 = 1
    var buildMaterial: BuildMaterial = .concrete
    var buildRot: Orientation24 = .identity
    var buildPortIndex: UInt8 = 0
    var buildPreview: BuildCandidate?
    var buildBulkDrag: BuildBulkDrag?
    var buildDeleteHover: ConstructPartHit?
    var buildRouteStart: (constructId: UInt32, startCell: Cell3, startDir: CardinalDir, upgrade: JunctionUpgrade?)?
    var buildRoutePlan: PipeRoutePlan?
    var lastBuildCursor: (Float, Float)?
    /// The baked stamp brush, its source, and the model's bounds in its own
    /// units (what the preview outlines).
    var sculptStamp: SculptStamp?
    /// Bumped by every LoadSculptStamp, so a bake that finishes after a newer
    /// one was asked for is dropped instead of replacing it.
    var stampGeneration = 0
    /// Each `lamp` volume's wax, by node; stepped once a frame.
    var lampModels: [Int32: LavaLampModel] = [:]
    /// The lamp whose clip the app is auditioning, and when its playhead
    /// was last sent.
    var auditioned: Int32?
    var playbackSent = ContinuousClock.now
    var camera = OrbitCamera()
    var selected: Int32 = -1
    /// `LAVA_FORGE_START_PAUSED` starts it paused: the lamp at its seeded
    /// first state, so two builds render the same frame and can be compared
    /// pixel for pixel (the renderer's refactors were checked this way).
    var paused = ProcessInfo.processInfo.environment["LAVA_FORGE_START_PAUSED"] != nil
    /// Whether the editor's auxiliary studio light and ambient IBL are on.
    var studioLight = true
    /// Seconds on the sky's clock (SkySystem.time is where it starts).
    var skyTime = 0.0
    var gizmoMode: GizmoMode = .move
    var hoveredHandle: GizmoHandle?
    var activeDrag: GizmoDrag?
    /// Last transform sent to the app for `selected`, to avoid redundant updates
    /// when a playing scene has a stationary selected node.
    private var lastSentTransform: Transform?
    private var lastTransformSentAt: Double = 0
    /// Accumulated simulation time step for GPU fluid volumes; 0 while paused.
    private var pendingSimDt: Float = 0
    /// Reinitializes fluid volumes on the next draw (after Reset Scene).
    private var pendingVolumeReset = false
    var flyKeys: FlyKeys = []
    /// Base fly speed, world units per second; the app picks it from a ladder.
    private var flySpeed: Float = 5.0

    /// The authored scene as an undo step. The selection rides along, so
    /// undoing an edit selects what it changed, but is not itself an edit:
    /// equality is the scene's alone.
    struct Authoring: Equatable {
        var scene: Scene
        var selected: Int32
        static func == (a: Self, b: Self) -> Bool { a.scene == b.scene }
    }
    var history = EditHistory<Authoring>()
    /// The authored scene when the gizmo drag in progress began; the drag is
    /// one step, recorded when it ends.
    private var dragBefore: Authoring?
    /// Inside `edit`, scene updates wait for the edit's end, which sends one
    /// with the new undo label.
    private var editDepth = 0
    private var sceneSendPending = false
    private var sentLabels = ("", "")

    var generation: UInt32 = 0
    var width: UInt32 = 0
    var height: UInt32 = 0
    /// Buffers of the current set the app has given back.
    var free: Set<UInt32> = []
    /// Secondary render target (target 1): separate Camera Preview window.
    var previewCamera: Int32 = -1
    var previewGeneration: UInt32 = 0
    var previewWidth: UInt32 = 0
    var previewHeight: UInt32 = 0
    var previewFree: Set<UInt32> = []
    var previewLastDrawn: UInt32 = bufferCount - 1
    var frameNumber: UInt64 = 0
    var time: Double = 0
    /// Something on screen would change: the scripts are running, or the
    /// camera or the selection moved. A still scene draws nothing.
    var dirty = true

    /// Set once `ForgeViewport` answers; nothing is drawn before.
    var outbox: Outbox?

    init(loop: EngineLoop) {
        self.loop = loop
        cubeMesh = meshes.add("Cube", bounds: MeshData.cube.bounds!, source: .primitive(.cube))
        meshData[cubeMesh] = MeshData.cube
        sphereMesh = meshes.add("Sphere", bounds: MeshData.sphere.bounds!, source: .primitive(.sphere))
        meshData[sphereMesh] = MeshData.sphere
        planeMesh = meshes.add("Plane", bounds: MeshData.plane.bounds!, source: .primitive(.plane))
        meshData[planeMesh] = MeshData.plane
        crateMesh = meshes.add("Crate", bounds: MeshData.crate.bounds!, source: .primitive(.crate))
        shipMesh = meshes.add("Ship", bounds: ShipModel.paint.bounds!, source: .primitive(.ship))
        meshData[crateMesh] = MeshData.crate
        meshData[shipMesh] = ShipModel.paint
        authored = DemoScene.make(cube: cubeMesh)
        scene = authored
        let envPort = ProcessInfo.processInfo.environment["LAVA_FORGE_AGENT_PORT"]
        if envPort != "0" {
            let port = envPort.flatMap(UInt16.init) ?? 9877
            agentServer = ForgeAgentServer(port: port, engine: self, loop: loop)
            if agentServer != nil {
                log("agent MCP TCP server listening on 127.0.0.1:\(port)")
            }
        }
    }

    // MARK: - What the app asks (ForgeEngine, on the loop thread)

    func start(renderNode node: String, modifiers: [UInt64]) throws -> String {
        if let renderer { return String(cString: lf_renderer_device_name(renderer)) }
        let fresh = try makeRenderer(node: node, modifiers: modifiers, rayTracing: rayTracingEnabled)
        do {
            meshHandles = try uploadMeshes(to: fresh)
        } catch {
            lf_renderer_destroy(fresh)
            throw error
        }
        renderer = fresh
        scripts.renderer = fresh
        rendererConfig = (node, modifiers)
        loop.setExtraPollFd(lf_renderer_shader_watch_fd(fresh))
        let name = String(cString: lf_renderer_device_name(fresh))
        log("rendering on \(name) (\(node))")
        sendScene()
        return name
    }

    func setRayTracing(_ enabled: Bool) throws {
        guard enabled != rayTracingEnabled else { return }
        guard let old = renderer, let config = rendererConfig, let outbox else {
            throw EngineFailure(message: "Ray tracing can be changed once the renderer has started.")
        }

        let fresh = try makeRenderer(node: config.node, modifiers: config.modifiers, rayTracing: enabled)
        var committed = false
        defer { lf_renderer_destroy(committed ? old : fresh) }

        let handles = try uploadMeshes(to: fresh)
        let newTextures = TextureCache()
        for asset in texturedAssets {
            newTextures.register(model: asset.model, assetKey: asset.key, meshIDs: asset.ids,
                                 renderer: fresh, log: log)
        }
        try textures.validateReplacement(newTextures)
        try textures.copyEnvironment(to: newTextures, renderer: fresh, log: log)
        let scriptTextures = try scripts.textures.upload(to: fresh)
        var chunkMeshes: [Int32: [UInt32: CmsMesh]] = [:]
        for (id, entry) in cmsVolumes {
            var chunks: [UInt32: CmsMesh] = [:]
            var ids: UnsafePointer<UInt32>?
            var count: UInt32 = 0
            lf_cms_chunk_ids(entry.vol, &ids, &count)
            for chunk in UnsafeBufferPointer(start: ids, count: Int(count)) {
                if let handle = try uploadCmsChunk(chunk, from: entry.vol, to: fresh) {
                    chunks[chunk] = handle
                }
            }
            chunkMeshes[id] = chunks
        }

        var newVolumeHandles = volumeHandles
        for (id, volume) in volumeHandles where volume.handle != 0 {
            var error = [CChar](repeating: 0, count: 256)
            let handle = lf_renderer_clone_volume(fresh, old, volume.handle, &error, error.count)
            guard handle != 0 else {
                throw EngineFailure(message: "Could not restore the fluid volume: \(cText(error))")
            }
            newVolumeHandles[id] = (handle, volume.resolution)
        }

        let targets: [(id: UInt32, width: UInt32, height: UInt32, generation: UInt32)] = [
            (0, width, height, generation + 1),
            (1, previewWidth, previewHeight, previewGeneration + 1)
        ].filter { $0.1 > 0 && $0.2 > 0 }
        do {
            for target in targets {
                try attachTarget(target.id, width: target.width, height: target.height,
                                 generation: target.generation, renderer: fresh, outbox: outbox, staged: true)
            }
        } catch {
            for target in targets {
                try? outbox.sendAndWait("DiscardStagedBuffers") {
                    try await $0.discardStagedBuffers(target: target.id, generation: target.generation)
                }
            }
            throw error
        }

        renderer = fresh
        textures = newTextures
        // Textures do not survive the old renderer: build the maps again.
        waterMaps = [:]
        wantedWaterMaps = [:]
        for id in rivers.keys {
            rivers[id]?.mesh = 0
            rivers[id]?.waves = 0
            rivers[id]?.center = nil
        }
        scripts.renderer = fresh
        scripts.textures.adopt(scriptTextures)
        meshHandles = handles
        rayTracingEnabled = enabled
        loop.setExtraPollFd(lf_renderer_shader_watch_fd(fresh))
        volumeHandles = newVolumeHandles
        for (id, chunks) in chunkMeshes {
            guard var entry = cmsVolumes[id] else { continue }
            entry.chunkMeshes = chunks
            entry.upload = nil // any staged handles belong to the old renderer
            entry.replaceAll = false
            lf_cms_clear_dirty_chunks(entry.vol)
            bindCmsDevice(entry.vol, renderer: fresh)
            if var flood = floods[id] {
                var context = LFRenderVulkanContext()
                lf_renderer_get_vulkan_context(fresh, &context)
                lf_cms_flood_bind_graphics(flood.handle, context.graphics_family)
                flood.mesh = 0
                flood.grid = -1
                flood.sleeping = false
                floods[id] = flood
            }
            cmsVolumes[id] = entry
        }
        for target in targets {
            activateTarget(target.id, width: target.width, height: target.height, generation: target.generation)
        }
        dirty = true
        committed = true
        // The app learns the switch from the scene, which matters when an
        // agent made it rather than the app's menu.
        sendScene()
    }

    private func makeRenderer(node: String, modifiers: [UInt64], rayTracing: Bool) throws -> OpaquePointer {
        var error = [CChar](repeating: 0, count: 512)
        let renderer = modifiers.withUnsafeBufferPointer { mods in
            lf_renderer_create_with_ray_tracing(node, mods.baseAddress, mods.count,
                                                rayTracing ? 1 : 0, &error, error.count)
        }
        guard let renderer else {
            throw EngineFailure(message: "The engine could not start its renderer: \(cText(error))")
        }
        lf_renderer_set_debug_view(renderer, debugView)
        return renderer
    }

    private func uploadMeshes(to renderer: OpaquePointer) throws -> [Int32: UInt32] {
        var handles: [Int32: UInt32] = [:]
        lf_renderer_begin_mesh_batch(renderer)
        do {
            for (id, data) in meshData.sorted(by: { $0.key < $1.key }) {
                handles[id] = try upload(data, to: renderer, name: meshes.entries[Int(id)].name,
                                             simplerFarAway: meshesWithLevels.contains(id))
            }
        } catch {
            _ = lf_renderer_end_mesh_batch(renderer)
            throw error
        }
        guard lf_renderer_end_mesh_batch(renderer) != 0 else {
            throw EngineFailure(message: "The renderer could not upload scene meshes.")
        }
        return handles
    }

    func select(_ node: Int32) {
        selected = node
        hoveredHandle = nil
        activeDrag = nil
        dirty = true
        sendScene()
    }

    func pick(x: Float, y: Float) {
        let aspect = Float(width) / Float(max(height, 1))
        guard let ray = camera.ray(x: x, y: y, aspect: aspect) else { return }
        selected = scene.pick(ray, bounds: meshes.bounds(of:)) ?? -1
        hoveredHandle = nil
        activeDrag = nil
        dirty = true
        sendScene()
    }

    private var lastOrbitAt: Double = 0
    var orbitUp: Vec3?

    func orbit(dx: Float, dy: Float) {
        if walk != nil { return turnWalk(dx: dx, dy: dy) }
        let now = ProcessInfo.processInfo.systemUptime
        if now - lastOrbitAt > 0.25 {
            reanchorOrbitPivot()
        }
        lastOrbitAt = now
        if let up = orbitUp {
            camera.orbit(dx: dx, dy: dy, worldUp: up)
        } else {
            camera.orbit(dx: dx, dy: dy)
        }
        dirty = true
    }

    /// Re-anchors the orbit pivot onto whatever surface (built part, voxel
    /// terrain, or mesh) sits at the center of the viewport so orbiting on a
    /// planet surface pivots locally instead of around `(0, 0, 0)`.
    private func reanchorOrbitPivot() {
        orbitUp = nil
        var bestDist: Float = .greatestFiniteMagnitude
        var bestPlanetNode: Int32?
        var bestLocalHit: Vec3?

        if let ray = viewportRay(x: 0.5, y: 0.5) {
            let eye = camera.preciseEye
            let dir = SIMD3<Double>(Double(ray.direction.x), Double(ray.direction.y), Double(ray.direction.z))
            let worldRay = (origin: eye, dir: dir)

            // 1. Placed build parts
            for (hostId, group) in Dictionary(grouping: constructs(along: worldRay), by: \.hostNodeId) {
                let r = rayInHostSpace(worldRay: worldRay, hostNodeId: hostId)
                if let hit = BuildSnapper.raycastParts(rayOrigin: r.origin, rayDir: r.dir, constructs: group, catalog: buildCatalog) {
                    let d = Float(hit.distance)
                    if d > 0.2 && d < bestDist {
                        bestDist = d
                        if hostId >= 0, let entry = cmsVolumes[hostId], lf_cms_planet_radius(entry.vol) > 0 {
                            bestPlanetNode = hostId
                            let pt = r.origin + r.dir * Double(hit.distance)
                            bestLocalHit = Vec3(Float(pt.x), Float(pt.y), Float(pt.z))
                        }
                    }
                }
            }

            // 2. Voxel / planet terrain
            for node in scene.nodes where node.voxel != nil {
                if let hit = raycastVoxel(nodeID: node.id, x: 0.5, y: 0.5) {
                    let d = (hit.world - camera.eye).length
                    if d > 0.2 && d < bestDist {
                        bestDist = d
                        if let entry = cmsVolumes[node.id], lf_cms_planet_radius(entry.vol) > 0 {
                            bestPlanetNode = node.id
                            bestLocalHit = hit.local
                        } else {
                            bestPlanetNode = nil
                            bestLocalHit = nil
                        }
                    }
                }
            }

            // 3. Regular scene meshes
            if let hit = scene.pick(ray, bounds: meshes.bounds(of:)),
               let world = worldMatrix(of: hit) {
                let d = (world.transformPoint(.zero) - camera.eye).length
                if d > 0.2 && d < bestDist {
                    bestDist = d
                    bestPlanetNode = nil
                    bestLocalHit = nil
                }
            }
        }

        if bestDist < .greatestFiniteMagnitude {
            camera.reanchor(distance: bestDist)
        }
        if let planetId = bestPlanetNode, let localHit = bestLocalHit,
           let world = worldMatrix(of: planetId), localHit.length > 1e-4 {
            let up = world.transformDirection(localHit.normalized).normalized
            if up.length > 0.5 { orbitUp = up }
        }
    }

    func pan(dx: Float, dy: Float) {
        guard walk == nil else { return }
        camera.pan(dx: dx, dy: dy)
        dirty = true
    }

    func look(dx: Float, dy: Float) {
        if walk != nil { return turnWalk(dx: dx, dy: dy) }
        camera.look(dx: dx, dy: dy)
        dirty = true
    }

    func setFlyKeys(_ mask: UInt16) {
        flyKeys = FlyKeys(rawValue: mask)
        pressWalk()
    }

    func setFlySpeed(_ speed: Float) {
        flySpeed = max(0.01, min(speed, 10_000))
    }

    private var hasPlanet: Bool { scene.nodes.contains { $0.voxel?.isPlanet == true } }

    private func framePlanet(_ id: Int32) {
        guard let cfg = scene[id]?.voxel, cfg.isPlanet, let world = worldMatrix(of: id) else { return }
        camera.target = world.transformPoint(.zero)
        let scale = max(world.transformDirection(Vec3(1, 0, 0)).length,
                        world.transformDirection(Vec3(0, 1, 0)).length,
                        world.transformDirection(Vec3(0, 0, 1)).length)
        camera.distance = max(1.5, 2.1 * cfg.extent * scale)
    }

    func frameSelected() {
        stopWalking()
        if selected >= 0, let world = worldMatrix(of: selected) {
            camera.target = world.transformPoint(.zero)
            framePlanet(selected)
        } else {
            camera.target = .zero
        }
        dirty = true
    }

    /// Looks at a world point from far enough to see `radius` around it:
    /// the editor's water island list.
    func focusPoint(_ point: Vec3, radius: Float) {
        stopWalking()
        camera.target = point
        camera.distance = max(4, 2.5 * radius)
        dirty = true
    }

    /// A hybrid flood's bodies of water, to the editor about twice a second
    /// (and once more when the last goes), and its tile boxes while shown.
    private func reportWaterIslands(_ id: Int32, _ flood: inout Flood) {
        if cmsVolumes[id]?.showWater == true {
            var lines: UnsafePointer<LFCmsDebugLine>?
            let count = Int(lf_cms_flood_debug_lines(flood.handle, &lines))
            flood.tileLines = lines.map { Array(UnsafeBufferPointer(start: $0, count: count)) } ?? []
        }
        let now = ProcessInfo.processInfo.systemUptime
        guard now - flood.islandsSentAt >= 0.5, let world = worldMatrix(of: id) else { return }
        var raw: UnsafePointer<LFCmsWaterIsland>?
        let count = Int(lf_cms_flood_islands(flood.handle, &raw))
        guard count > 0 || flood.islandsSent > 0 else { return }
        var list: [ForgeWaterIsland] = []
        if let raw {
            for k in 0..<count {
                let w = raw[k]
                let c = world.transformPoint(Vec3(w.centre.0, w.centre.1, w.centre.2))
                let lo = world.transformPoint(Vec3(w.lo.0, w.lo.1, w.lo.2))
                let hi = world.transformPoint(Vec3(w.hi.0, w.hi.1, w.hi.2))
                list.append(ForgeWaterIsland(x: c.x, y: c.y, z: c.z, radius: 0.5 * (hi - lo).length,
                                             volumeM3: Float(w.volume), tiles: w.tiles,
                                             awakeTiles: w.awake, costlyTiles: w.costly))
            }
        }
        flood.islandsSentAt = now
        flood.islandsSent = list.count
        let islands = list
        outbox?.sendUnreliable { $0.waterIslands(node: id, islands: islands) }
    }

    func zoom(_ notches: Float) {
        if walk != nil { return zoomWalk(notches) }
        camera.zoom(notches, maximum: hasPlanet ? 131_072 : 2500)
        dirty = true
    }

    func setGizmoMode(_ raw: UInt8) {
        let next = GizmoMode(rawValue: raw) ?? .move
        guard next != gizmoMode else { return }
        gizmoMode = next
        hoveredHandle = nil
        activeDrag = nil
        dirty = true
        sendScene()
    }

    func setTransform(node id: Int32, _ transform: Transform) {
        guard scene[id] != nil else { return }
        edit("Transform \(name(of: id))", key: "transform \(id)") {
            scene.update(id) { $0.transform = transform }
            authored.update(id) { $0.transform = transform }
        }
        dirty = true
        if id == selected { sendTransform(id, transform) }
    }

    func setFluidParams(node id: Int32, _ params: FluidParams) {
        guard scene[id]?.volume != nil else { return }
        edit("Fluid Settings", key: "fluid \(id)") {
            scene.update(id) { $0.volume?.fluid = params }
            authored.update(id) { $0.volume?.fluid = params }
        }
        dirty = true
    }

    func setBulbIntensity(node id: Int32, _ intensity: Float) {
        guard scene[id]?.volume != nil else { return }
        let value = max(intensity, 0)
        edit("Bulb Intensity", key: "bulb \(id)") {
            scene.update(id) { $0.volume?.bulbIntensity = value }
            authored.update(id) { $0.volume?.bulbIntensity = value }
        }
        dirty = true
    }

    func setVolumeModel(node id: Int32, _ model: VolumeModel) {
        guard let current = scene[id]?.volume, current.model != model else { return }
        edit("Wax Simulation") {
            scene.update(id) { $0.volume?.model = model }
            authored.update(id) { $0.volume?.model = model }
        }
        // Start the chosen one over, not from where it was left last time.
        lampModels[id] = nil
        if auditioned == id { auditioned = nil }
        if let renderer, let known = volumeHandles[id], known.handle != 0 {
            lf_renderer_destroy_volume(renderer, known.handle)
            volumeHandles[id] = nil
        }
        dirty = true
        sendScene()
    }

    func setLampClips(node id: Int32, _ clips: [LampClip]) {
        guard scene[id]?.volume != nil else { return }
        edit("Edit Clips", key: "clips \(id)") {
            scene.update(id) { $0.volume?.clips = clips }
            authored.update(id) { $0.volume?.clips = clips }
        }
        lampModels[id]?.setClips(clips)
        dirty = true
    }

    /// `mode`: 0 off, 1 hold, 2 play once, 3 loop (`AuditionClip`).
    func auditionClip(node id: Int32, clip: String, time: Float, mode: UInt8) {
        guard var lamp = lampModels[id] else { return }
        switch mode {
        case 1: lamp.setAudition(.hold(clip: clip, time: time))
        case 2, 3: lamp.setAudition(.play(clip: clip, from: time, loop: mode == 3))
        default: lamp.setAudition(.off)
        }
        lampModels[id] = lamp
        auditioned = lamp.audition == .off ? nil : id
        dirty = true
    }

    /// Where an auditioned clip is, to the app, at most fifteen times a
    /// second; once more when it stops.
    func reportPlayback() {
        guard let id = auditioned else { return }
        let lamp = lampModels[id]
        let now = ContinuousClock.now
        if lamp == nil || lamp!.audition == .off {
            auditioned = nil
            outbox?.sendUnreliable { $0.clipPlayback(node: id, clip: "", time: -1) }
            return
        }
        guard now - playbackSent > .milliseconds(66), let p = lamp!.playback else { return }
        playbackSent = now
        outbox?.sendUnreliable { $0.clipPlayback(node: id, clip: p.clip, time: p.time) }
    }

    func setCameraConfig(node id: Int32, _ raw: CameraConfig) {
        guard scene[id]?.camera != nil else { return }
        var config = raw
        config.width = min(max(config.width, 64), 3840)
        config.height = min(max(config.height, 64), 2160)
        config.fovDegrees = min(max(config.fovDegrees, 10), 140)
        edit("Camera Settings", key: "camera \(id)") {
            scene.update(id) { $0.camera = config }
            authored.update(id) { $0.camera = config }
        }
        if id == previewCamera,
           config.width != previewWidth || config.height != previewHeight {
            try? allocateTarget(1, width: config.width, height: config.height)
        }
        dirty = true
        if id == selected { sendScene() }
    }

    func setLightConfig(node id: Int32, _ raw: LightConfig) {
        guard scene[id]?.light != nil else { return }
        var config = raw
        config.intensity = max(0, config.intensity)
        config.range = max(0, config.range)
        config.radius = max(0.01, config.radius)
        config.innerAngleDegrees = max(1, min(config.innerAngleDegrees, 89))
        config.outerAngleDegrees = max(config.innerAngleDegrees, min(config.outerAngleDegrees, 90))
        edit("Light Settings", key: "light \(id)") {
            scene.update(id) { $0.light = config }
            authored.update(id) { $0.light = config }
        }
        dirty = true
        if id == selected { sendScene() }
    }

    func setStudioLight(_ enabled: Bool) {
        guard studioLight != enabled else { return }
        studioLight = enabled
        dirty = true
        sendScene()
    }

    /// LF_DEBUG_* flags: normals, wireframe. The renderer's, applied here
    /// rather than kept, so a renderer made later starts with them too.
    var debugView: UInt32 = 0

    func setDebugView(_ flags: UInt8) {
        guard debugView != UInt32(flags) else { return }
        debugView = UInt32(flags)
        if let renderer { lf_renderer_set_debug_view(renderer, debugView) }
        dirty = true
    }

    func setPreviewCamera(_ id: Int32) throws {
        if id < 0 {
            releasePreview()
            sendScene()
            return
        }
        guard let config = scene[id]?.camera else {
            throw EngineFailure(message: "Selected node is not a camera")
        }
        previewCamera = id
        if config.width != previewWidth || config.height != previewHeight || previewFree.isEmpty {
            try allocateTarget(1, width: config.width, height: config.height)
        }
        dirty = true
        sendScene()
    }

    func addNode(kind: UInt8, parent: Int32) -> Int32 {
        edit("Add \(Self.kindName(kind))") { addNodeUnrecorded(kind: kind, parent: parent) }
    }

    private static func kindName(_ kind: UInt8) -> String {
        switch kind {
        case 1: return "Cube"
        case 2: return "Sphere"
        case 3: return "Plane"
        case 4: return "Fluid Volume"
        case 5: return "Camera"
        case 6: return "Light"
        case 8: return "Crate"
        case 9: return "Moon"
        default: return "Group"
        }
    }

    /// Where in the scene there is room for another planet: apart from the
    /// others, as far as floats hold to some millimetres.
    private func placeForPlanet() -> Vec3 {
        let taken = authored.nodes.filter { $0.voxel?.isPlanet == true }.map(\.transform.position.x).max() ?? -60_000
        return Vec3(max(0, taken + 60_000), 0, 0)
    }

    private func settleNewPlanets() {
        guard var sky = scene.sky else { return }
        settleMoons(&sky)
        scene.sky = sky
        authored.sky = sky
    }

    private func addNodeUnrecorded(kind: UInt8, parent: Int32) -> Int32 {
        let validParent = parent >= 0 && authored.index(of: parent) != nil ? parent : -1
        let id: Int32
        switch kind {
        case 1: // Cube
            id = authored.add(
                uniqueName("Cube"), parent: validParent,
                transform: Transform(position: Vec3(0, 0.5, 0)),
                mesh: cubeMesh, color: Vec4(0.75, 0.78, 0.82, 1)
            )
        case 2: // Sphere
            id = authored.add(
                uniqueName("Sphere"), parent: validParent,
                transform: Transform(position: Vec3(0, 0.5, 0)),
                mesh: sphereMesh, color: Vec4(0.85, 0.55, 0.35, 1)
            )
        case 3: // Plane
            id = authored.add(
                uniqueName("Plane"), parent: validParent,
                transform: Transform(position: Vec3(0, 0.01, 0), scale: Vec3(4, 1, 4)),
                mesh: planeMesh, color: Vec4(0.65, 0.68, 0.72, 1)
            )
        case 4: // Fluid Volume
            let vol = MetaballVolume(
                box: Box(min: Vec3(-0.58, 0, -0.58), max: Vec3(0.58, 2.16, 0.58)),
                resolution: SIMD3(40, 72, 40), threshold: 0.25
            )
            id = authored.add(
                uniqueName("Fluid Volume"), parent: validParent,
                transform: Transform(position: Vec3(0, 0.05, 0)),
                color: Vec4(1.0, 0.55, 0.12, 1.0), emissive: 0.75, volume: vol
            )
        case 5: // Camera
            id = authored.add(
                uniqueName("Camera"), parent: validParent,
                transform: Transform(position: Vec3(0, 1.5, 4.2)),
                camera: CameraConfig()
            )
        case 6: // Light
            id = authored.add(
                uniqueName("Light"), parent: validParent,
                transform: Transform(position: Vec3(0, 2.2, 1.5)),
                light: LightConfig()
            )
        case 7: // Voxel Object (CMS voxel + CSG)
            id = authored.add(
                uniqueName("Voxel"), parent: validParent,
                transform: Transform(position: Vec3(0, -4.0, 0)),
                color: Vec4(1.0, 1.0, 1.0, 1.0), roughness: 0.88,
                voxel: VoxelConfig(seed: 7, extent: 32.0, brickDepth: 3)
            )
        case 8: // Crate
            id = authored.add(
                uniqueName("Crate"), transform: dropPlace(tall: 0.6),
                mesh: crateMesh, color: Vec4(0.64, 0.47, 0.30, 1), roughness: 0.8
            )
            authored.update(id) { $0.loose = LooseBody() }
        case 10: // Ship
            id = authored.add(
                uniqueName("Ship"), transform: dropPlace(tall: 3.4),
                mesh: shipMesh, color: Vec4(0.86, 0.87, 0.88, 1), metallic: 0.2, roughness: 0.35
            )
            authored.update(id) { $0.loose = LooseBody() }
        case 9: // Moon
            id = authored.add(
                uniqueName("Moon"), transform: Transform(position: placeForPlanet()),
                color: Vec4(1, 1, 1, 1), roughness: 0.88, voxel: .moon
            )
        default: // Group
            id = authored.add(uniqueName("Group"), parent: validParent)
        }
        if let created = authored[id] {
            scene.adopt(created)
        }
        if kind == 9 { settleNewPlanets() }
        selected = id
        hoveredHandle = nil
        activeDrag = nil
        dirty = true
        sendScene()
        return id
    }

    func deleteNode(_ id: Int32) {
        guard authored[id] != nil else { return }
        let label = "Delete \(name(of: id))"
        edit(label) {
            let removed = authored.remove(id)
            scene.remove(id)
            if removed.contains(selected) {
                selected = -1
                hoveredHandle = nil
                activeDrag = nil
            }
            if removed.contains(previewCamera) { releasePreview() }
            pruneVolumes()
            scripts.bind(scene)
            dirty = true
            sendScene()
        }
    }

    /// Stops the Camera Preview target, whose camera is gone.
    private func releasePreview() {
        previewCamera = -1
        previewWidth = 0
        previewHeight = 0
        previewFree = []
        if let renderer { lf_renderer_release_target(renderer, 1) }
    }

    /// Frees the renderer's volumes, and forgets the lamps, of nodes that
    /// no longer have a volume. Ids come back with undo, so a stale handle
    /// would otherwise be picked up by an unrelated node.
    private func pruneVolumes() {
        for (id, known) in volumeHandles where authored[id]?.volume == nil {
            if let renderer, known.handle != 0 { lf_renderer_destroy_volume(renderer, known.handle) }
            volumeHandles[id] = nil
        }
        lampModels = lampModels.filter { authored[$0.key]?.volume != nil }
        if let id = auditioned, lampModels[id] == nil { auditioned = nil }
    }

    func duplicateNode(_ id: Int32) -> Int32 {
        guard authored[id] != nil else { return -1 }
        return edit("Duplicate \(name(of: id))") { duplicateNodeUnrecorded(id) }
    }

    private func duplicateNodeUnrecorded(_ id: Int32) -> Int32 {
        let room = placeForPlanet()
        guard let cloneID = authored.duplicate(id) else { return -1 }
        let isPlanet = scene[id]?.voxel?.isPlanet == true
        if isPlanet { authored.update(cloneID) { $0.transform.position = room } }
        if let node = scene[id], node.loose != nil {
            // On top of where the first one lies now.
            let size = meshes.bounds(of: node.mesh).map { ($0.max - $0.min) * node.transform.scale }
            let up = up(at: worldMatrix(of: id)?.position ?? .zero, volumeFrames())
            let inverse = worldMatrix(of: node.parent)?.inverse ?? .identity
            authored.update(cloneID) {
                $0.transform = node.transform
                $0.transform.position += inverse.transformDirection(up * ((size?.length ?? 1) * 0.6 + 0.05))
            }
        }
        // Mirror the newly created nodes into the playing scene with matching IDs.
        for node in authored.nodes where scene.index(of: node.id) == nil {
            scene.adopt(node)
        }
        if isPlanet { settleNewPlanets() }
        selected = cloneID
        hoveredHandle = nil
        activeDrag = nil
        scripts.bind(scene)
        dirty = true
        sendScene()
        return cloneID
    }

    func renameNode(_ id: Int32, name: String) {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, authored[id] != nil else { return }
        let old = self.name(of: id)
        edit("Rename \(old)") {
            authored.update(id) { $0.name = trimmed }
            scene.update(id) { $0.name = trimmed }
            sendScene()
        }
    }

    func setMaterial(_ id: Int32, color: Vec4, emissive: Float, metallic: Float, roughness: Float) {
        guard scene[id] != nil else { return }
        let em = min(max(emissive, 0), 1)
        let met = min(max(metallic, 0), 1)
        let rough = min(max(roughness, 0.04), 1)
        edit("Material", key: "material \(id)") {
            for target in [\Engine.scene, \Engine.authored] {
                self[keyPath: target].update(id) {
                    $0.color = color
                    $0.emissive = em
                    $0.metallic = met
                    $0.roughness = rough
                }
            }
        }
        dirty = true
    }

    func newScene() {
        forgetPlayers()
        solid = nil
        var fresh = Scene()
        fresh.add(
            "Ground",
            transform: Transform(position: Vec3(0, -0.1, 0), scale: Vec3(12, 0.2, 12)),
            mesh: cubeMesh, color: Vec4(0.32, 0.34, 0.38, 1), checker: 12
        )
        authored = fresh
        scene = fresh
        history.clear()
        pruneVolumes()
        pruneCmsVolumes()
        sceneBaseDir = nil
        checkpoints.removeAll()
        grounds.removeAll()
        planets.removeAll()
        recipes.removeAll()
        selected = -1
        hoveredHandle = nil
        activeDrag = nil
        time = 0
        pendingVolumeReset = true
        scripts.bind(scene)
        dirty = true
        sendScene()
    }

    func saveScene(_ path: String) throws {
        let url = URL(fileURLWithPath: path).standardizedFileURL
        let baseDir = url.deletingLastPathComponent()
        var saved = authored
        saved.sky?.time = skyTime
        for node in scene.nodes where node.loose != nil { saved.update(node.id) { $0.transform = node.transform } }
        var updates: [(Int32, VoxelConfig)] = []
        for node in authored.nodes {
            let id = node.id
            guard var voxel = node.voxel, let entry = cmsVolumes[id],
                  entry.config.sameVolume(as: voxel), !entry.loadFailed,
                  !staleCmsVolumes.contains(id) else { continue }
            let flood = floods[id]
            let lakes = voxel.seaLevel == nil ? nil : grounds[id]?.previous
            let paired = flood != nil || lakes != nil
            var st = LFCmsStats()
            lf_cms_stats(entry.vol, &st)
            guard paired || st.edit_count > 0 else { continue }
            let name = node.name.replacingOccurrences(of: "/", with: "_")
            let stem = "\(name)_\(id)"
            // Never append terrain edits to a file named by an older pair.
            // The scene rename below is the only publication point.
            let generation = UUID().uuidString
            let rel = paired || voxel.waterFile != nil ? "\(stem)-\(generation).cms" : voxel.file ?? "\(stem).cms"
            let edits = URL(fileURLWithPath: rel, relativeTo: baseDir).standardizedFileURL.path
            var error = [CChar](repeating: 0, count: 512)
            guard lf_cms_save(entry.vol, edits, &error, error.count) == 0 else {
                throw EngineFailure(message: "\(name) terrain save: \(cText(error))")
            }
            voxel.file = rel
            if paired {
                let reuse = sceneBaseDir?.standardizedFileURL.path == baseDir.path && voxel.waterFile != nil
                let water = reuse ? voxel.waterFile! : "\(stem)-\(generation).water"
                let file = URL(fileURLWithPath: water, relativeTo: baseDir).standardizedFileURL.path
                let queue = flood?.queued.map { ($0.key, $0.value) } ?? []
                let end = lf_cms_checkpoint_save(file, reuse ? voxel.waterEnd ?? 0 : 0, edits,
                    lakes?.handle, flood?.handle, queue.map { $0.0 }, queue.map { $0.1 },
                    UInt32(queue.count), &error, error.count)
                guard end != 0 else { throw EngineFailure(message: "\(name) water save: \(cText(error))") }
                voxel.waterFile = water
                voxel.waterEnd = end
            } else {
                voxel.waterFile = nil
                voxel.waterEnd = nil
            }
            let updated = voxel
            saved.update(id) { $0.voxel = updated }
            updates.append((id, updated))
        }
        let doc = SceneDocument(scene: saved, meshes: meshes, camera: camera,
                                environment: environmentPath, baseDirectory: baseDir.path)
        do {
            let data = try doc.encodeJSON()
            try data.write(to: url, options: .atomic)
            sceneBaseDir = baseDir
            authored = saved
            for (id, config) in updates {
                scene.update(id) { $0.voxel = config }
                cmsVolumes[id]?.config = config
            }
            log("saved scene to \(url.path) (\(authored.nodes.count) node(s))")
        } catch {
            throw EngineFailure(message: "Could not save \(url.lastPathComponent): \(error)")
        }
    }

    func loadScene(_ path: String) throws {
        let url = URL(fileURLWithPath: path).standardizedFileURL
        let baseDir = url.deletingLastPathComponent()
        let doc: SceneDocument
        do {
            let data = try Data(contentsOf: url)
            doc = try SceneDocument.decodeJSON(data)
        } catch {
            throw EngineFailure(message: "Could not read \(url.lastPathComponent): \(error)")
        }

        var loaded = try doc.buildScene { source in
            switch source {
            case .primitive(let kind):
                switch kind {
                case .cube: return cubeMesh
                case .sphere: return sphereMesh
                case .plane: return planeMesh
                case .crate: return crateMesh
                case .ship: return shipMesh
                }
            case .asset(let rawPath, let index):
                let resolvedURL = rawPath.hasPrefix("/")
                    ? URL(fileURLWithPath: rawPath).standardizedFileURL
                    : baseDir.appendingPathComponent(rawPath).standardizedFileURL
                let key = resolvedURL.path
                let ids: [Int32?]
                if let cached = assetMeshes[key] {
                    ids = cached
                } else {
                    let model: GLTFModel
                    do {
                        model = try GLTFModel.load(contentsOf: resolvedURL)
                    } catch {
                        throw EngineFailure(message: "\(resolvedURL.lastPathComponent): \(error)")
                    }
                    var uploaded: [Int32?] = []
                    for (i, mesh) in model.meshes.enumerated() {
                        uploaded.append(try addMesh(mesh.name, mesh.data, source: .asset(path: key, index: i)))
                    }
                    if let renderer {
                        textures.register(model: model, assetKey: key, meshIDs: uploaded,
                                          renderer: renderer, log: log)
                    }
                    texturedAssets.append((model, key, uploaded))
                    assetMeshes[key] = uploaded
                    ids = uploaded
                }
                return index >= 0 && index < ids.count ? ids[index] : nil
            }
        }

        // Validate every reference before replacing the active scene, including
        // hidden nodes. Reloading the same scene picks up changed recipe bytes.
        var restored: [Int32: WaterCheckpoint] = [:]
        var newPlanets: [String: Planet] = [:]
        var newRecipes: [String: Recipe] = [:]
        func resolve(_ path: String) -> String {
            URL(fileURLWithPath: path, relativeTo: baseDir).standardizedFileURL.path
        }
        for i in loaded.nodes.indices {
            guard var config = loaded.nodes[i].voxel else { continue }
            var terrain: OpaquePointer?
            var recipe: OpaquePointer?
            if config.hasExternalSource {
                config.planetFile = config.planetFile.map(resolve)
                config.procedural = config.procedural.map(resolve)
                if let path = config.planetFile, newPlanets[path] == nil {
                    newPlanets[path] = try Planet(path: path)
                }
                if let path = config.procedural, newRecipes[path] == nil {
                    newRecipes[path] = try Recipe(path: path)
                }
                terrain = config.planetFile.flatMap { newPlanets[$0]?.handle }
                recipe = config.procedural.flatMap { newRecipes[$0]?.handle }
                var error = [CChar](repeating: 0, count: 512)
                guard lf_cms_validate_sources(terrain, recipe, config.extent, &error, error.count) == 0 else {
                    throw EngineFailure(message: "\(loaded.nodes[i].name): \(cText(error))")
                }
                loaded.update(at: i) { $0.voxel = config }
            }
            // Edits bind to their sources. Refuse a missing, older or
            // mismatched file now, before it could be regenerated or saved over.
            if let rel = config.file, !rel.isEmpty {
                var error = [CChar](repeating: 0, count: 512)
                guard lf_cms_check_edits(resolve(rel), LFCmsScene(rawValue: config.seed), terrain, recipe,
                                         config.extent, config.brickDepth, &error, error.count) == 0 else {
                    throw EngineFailure(message: "\(loaded.nodes[i].name): \(rel): \(cText(error))")
                }
                if let water = config.waterFile, let end = config.waterEnd {
                    guard let save = lf_cms_checkpoint_open(resolve(water), end, resolve(rel), terrain,
                        Double(config.seaLevel ?? .nan), Self.surfaceFlow ? 1 : 0, Self.floodSpacing,
                        Self.filmLifetime, Self.floodOnCpu ? 0 : 1, &error, error.count) else {
                        throw EngineFailure(message: "\(loaded.nodes[i].name): \(water): \(cText(error))")
                    }
                    restored[loaded.nodes[i].id] = WaterCheckpoint(save)
                }
            }
        }
        for map in waterMaps.values { destroyWaterMap(map) }
        waterMaps.removeAll()
        wantedWaterMaps.removeAll()
        for id in Array(rivers.keys) { destroyRivers(id) }
        grounds.removeAll()
        checkpoints = restored
        for id in Array(floods.keys) { dropFlood(id) }
        planets = newPlanets
        recipes = newRecipes
        let hadSky = authored.sky != nil
        authored = loaded
        forgetPlayers()
        solid = nil
        scene = loaded
        history.clear()
        pruneVolumes()
        pruneCmsVolumes()
        // Matching ids and configs are no reason to keep a volume: it holds
        // the old scene's strokes, and Load Scene is how unsaved sculpting is
        // thrown away.
        staleCmsVolumes = Set(cmsVolumes.keys)
        sceneBaseDir = baseDir
        environmentPath = doc.environment
        if let renderer {
            textures.setEnvironment(path: doc.environment, baseURL: url.deletingLastPathComponent(),
                                    renderer: renderer, log: log)
        }
        if let cam = doc.camera {
            camera = cam.orbitCamera
        } else if let planet = scene.nodes.first(where: { $0.voxel?.isPlanet == true }) {
            framePlanet(planet.id)
        }
        selected = -1
        hoveredHandle = nil
        activeDrag = nil
        time = 0
        pendingVolumeReset = true
        scripts.bind(scene)
        dirty = true
        skyTime = loaded.sky?.time ?? 0
        // Lit by its sky; after one with a sky, one without would be dark.
        if loaded.sky != nil { studioLight = false } else if hadSky { studioLight = true }
        sendScene()
        log("loaded scene from \(url.path) (\(authored.nodes.count) node(s))")
    }

    private func uniqueName(_ base: String) -> String {
        let existing = Set(authored.nodes.map(\.name))
        if !existing.contains(base) { return base }
        var n = 2
        while existing.contains("\(base) \(n)") { n += 1 }
        return "\(base) \(n)"
    }

    func hover(x: Float, y: Float) {
        guard activeDrag == nil else { return }
        if buildActive {
            updateBuildHover(x: x, y: y)
            return
        }
        if sculptActive, selected >= 0, scene[selected]?.voxel != nil {
            lastSculptCursor = (x, y)
            let hit = sculptTarget(nodeID: selected, x: x, y: y)
            if hit?.world != sculptHitWorld {
                sculptHitWorld = hit?.world
                sculptHitLocal = hit?.local
                sculptBaseLocal = hit?.baseLocal
                dirty = true
            }
            return
        }
        let hit = hitTestGizmo(x: x, y: y)
        if hit != hoveredHandle {
            hoveredHandle = hit
            dirty = true
        }
    }

    func pointerDown(x: Float, y: Float) {
        activeDrag = nil
        gateDrag = nil
        buildBulkDrag = nil
        sculptDragging = false
        lastSculptLocal = nil
        if buildActive {
            buildClick(x: x, y: y)
            return
        }
        if sculptActive, selected >= 0, scene[selected]?.voxel != nil {
            lastSculptCursor = (x, y)
            if let hit = sculptTarget(nodeID: selected, x: x, y: y) {
                sculptDragging = true
                sculptHitWorld = hit.world
                sculptHitLocal = hit.local
                sculptBaseLocal = hit.baseLocal
                applySculptStroke(nodeID: selected, localPoint: hit.local)
                lastSculptLocal = hit.local
                return
            }
            return
        }
        guard selected >= 0, let node = scene[selected],
              let frame = selectedGizmoFrame(),
              let ray = viewportRay(x: x, y: y),
              let handle = Gizmo.hitTest(ray: ray, frame: frame, mode: gizmoMode)
        else { return }
        let parentWorld = worldMatrix(of: node.parent) ?? .identity
        dragBefore = Authoring(scene: authored, selected: selected)
        activeDrag = GizmoDrag.begin(
            nodeID: selected, mode: gizmoMode, handle: handle,
            frame: frame, startTransform: node.transform,
            parentWorld: parentWorld, ray: ray
        )
        hoveredHandle = handle
        dirty = true
    }

    func pointerMove(x: Float, y: Float, dx: Float, dy: Float) {
        if gateDrag != nil {
            dragGate(x: x, y: y)
            return
        }
        if buildBulkDrag != nil {
            updateBuildBulkDrag(x: x, y: y)
            return
        }
        if sculptDragging, selected >= 0, scene[selected]?.voxel != nil {
            lastSculptCursor = (x, y)
            if let hit = sculptTarget(nodeID: selected, x: x, y: y) {
                sculptHitWorld = hit.world
                sculptHitLocal = hit.local
                sculptBaseLocal = hit.baseLocal
                // One spring a click, as with a stamp below.
                if sculptOp == Self.springOp {
                    dirty = true
                    return
                }
                // A stamp is a whole model: dragging one would smear copies of
                // it along the path, so it lands once per click.
                if sculptShape == 2 {
                    dirty = true
                    return
                }
                let step = max(sculptRadius * 0.45, 0.25)
                if let prev = lastSculptLocal {
                    if (hit.local - prev).length >= step {
                        applySculptStroke(nodeID: selected, localPoint: hit.local)
                        lastSculptLocal = hit.local
                    } else {
                        dirty = true
                    }
                } else {
                    applySculptStroke(nodeID: selected, localPoint: hit.local)
                    lastSculptLocal = hit.local
                }
            }
            return
        }
        if var drag = activeDrag {
            guard let ray = viewportRay(x: x, y: y) else { return }
            let updated = drag.updatedTransform(for: ray)
            activeDrag = drag
            scene.update(drag.nodeID) { $0.transform = updated }
            authored.update(drag.nodeID) { $0.transform = updated }
            dirty = true
            sendTransform(drag.nodeID, updated)
        }
        // Bare LMB drag never orbits the camera (Unreal/Godot style): Alt+LMB
        // orbits around the surface under the view center, RMB flies/looks,
        // and MMB / Shift+LMB pans.
    }

    func pointerUp(x: Float, y: Float, moved: Float) {
        if gateDrag != nil {
            releaseGate(clicked: moved < 4)
            return
        }
        if buildBulkDrag != nil {
            commitBuildBulkDrag()
            return
        }
        if sculptDragging {
            sculptDragging = false
            lastSculptLocal = nil
            dirty = true
            return
        }
        if let drag = activeDrag {
            finishDrag()
            if let transform = scene[drag.nodeID]?.transform {
                sendTransform(drag.nodeID, transform)
            }
            hoveredHandle = hitTestGizmo(x: x, y: y)
            dirty = true
            return
        }
        if moved < 4 {
            pick(x: x, y: y)
        }
    }

    func viewportRay(x: Float, y: Float) -> Ray? {
        let aspect = Float(width) / Float(max(height, 1))
        return camera.ray(x: x, y: y, aspect: aspect)
    }

    func worldMatrix(of id: Int32) -> Mat4? {
        guard id >= 0, let idx = scene.index(of: id) else { return nil }
        return scene.worldMatrices()[idx]
    }

    private func selectedGizmoFrame() -> GizmoFrame? {
        guard walk == nil, selected >= 0, let world = worldMatrix(of: selected) else { return nil }
        // On another planet it is not where the scene has it (skyMark).
        guard selectedElsewhere == nil else { return nil }
        return GizmoFrame.forNode(world: world, cameraEye: camera.eye, mode: gizmoMode)
    }

    private func hitTestGizmo(x: Float, y: Float) -> GizmoHandle? {
        guard let frame = selectedGizmoFrame(), let ray = viewportRay(x: x, y: y) else { return nil }
        return Gizmo.hitTest(ray: ray, frame: frame, mode: gizmoMode)
    }

    private func sendTransform(_ id: Int32, _ transform: Transform) {
        lastSentTransform = transform
        let ft = ForgeTransform(transform)
        outbox?.sendUnreliable { $0.transformChanged(node: id, transform: ft) }
    }

    func setPaused(_ value: Bool) {
        paused = value
        dirty = true
        sendScene()
    }

    func loadScripts(_ path: String) throws -> ForgeScripts {
        do {
            let report = try scripts.load(path, binding: scene)
            log("scripts v\(report.version): \(report.names.joined(separator: ", "))"
                + (report.problems.isEmpty ? "" : "; \(report.problems.count) problem(s)"))
            dirty = true
            sendScene() // the problems it carries changed
            return ForgeScripts(version: report.version, names: report.names, problems: report.problems,
                                fields: report.fields)
        } catch {
            log("scripts not loaded: \(error)")
            throw EngineFailure(message: "Scripts not loaded: \(error)")
        }
    }

    /// Binds `id` to `name` with `parameters`, or unbinds it for an empty
    /// name: an edit of the authored scene, so Save keeps it and Undo takes
    /// it back.
    func setScript(_ id: Int32, name: String, parameters: String) throws {
        guard let node = authored[id] else { throw EngineFailure(message: "No node \(id)") }
        let name = name.trimmingCharacters(in: .whitespacesAndNewlines)
        let binding = name.isEmpty ? nil : ScriptBinding(name, parameters.trimmingCharacters(in: .whitespacesAndNewlines))
        guard binding != node.script else { return }
        let label = binding == nil ? "Remove Script from \(node.name)" : "Set Script on \(node.name)"
        // A slider drags through many values: one step, while the script
        // stays the same and the changes come close together.
        let key = binding?.name == node.script?.name ? "script-parameters-\(id)" : nil
        edit(label, key: key) {
            authored.update(id) { $0.script = binding }
            scene.update(id) { $0.script = binding }
            scripts.rebind(id, in: scene)
            dirty = true
            sendScene()
        }
    }

    func resetScene() {
        scene = authored
        time = 0
        skyTime = authored.sky?.time ?? 0
        scripts.bind(scene)
        activeDrag = nil
        pendingVolumeReset = true
        pendingSimDt = 0
        dirty = true
        sendScene()
    }

    // MARK: - Undo

    /// Runs `change`, an edit to the authored scene, as one undo step named
    /// `label` (evaluated after the change). Edits with the same `key` less
    /// than a second apart join one step: see `EditHistory.record`.
    @discardableResult
    func edit<T>(_ label: @autoclosure () -> String, key: String? = nil,
                 _ change: () throws -> T) rethrows -> T {
        let before = Authoring(scene: authored, selected: selected)
        editDepth += 1
        defer {
            editDepth -= 1
            // An edit made of others (an agent's add-and-name) is one step:
            // only the outermost records, from before any of it.
            if editDepth == 0 {
                history.record(before: before, after: Authoring(scene: authored, selected: selected),
                               label: label(), key: key, now: ProcessInfo.processInfo.systemUptime)
                announceEdit()
            }
        }
        return try change()
    }

    /// The scene update an edit held back, or one with the new undo label.
    private func announceEdit() {
        let labels = (history.undoLabel ?? "", history.redoLabel ?? "")
        if sceneSendPending || labels != sentLabels {
            sceneSendPending = false
            sendScene()
        }
    }

    private func name(of id: Int32) -> String { authored[id]?.name ?? "Node" }

    /// Ends a gizmo drag as one undo step.
    private func finishDrag() {
        guard let drag = activeDrag else { return }
        activeDrag = nil
        guard let before = dragBefore else { return }
        dragBefore = nil
        let verb = switch drag.mode {
        case .move: "Move"
        case .rotate: "Rotate"
        case .scale: "Scale"
        }
        history.record(before: before, after: Authoring(scene: authored, selected: selected),
                       label: "\(verb) \(name(of: drag.nodeID))",
                       now: ProcessInfo.processInfo.systemUptime)
        announceEdit()
    }

    func undo() {
        finishDrag()
        if let target = history.undo(from: Authoring(scene: authored, selected: selected)) {
            restore(target)
        }
    }

    func redo() {
        finishDrag()
        if let target = history.redo(from: Authoring(scene: authored, selected: selected)) {
            restore(target)
        }
    }

    /// Makes `target` the authored scene. The playing scene keeps what is
    /// playing on every node the step did not change — a spinning cube
    /// keeps its angle, a lamp its wax — and takes the authored node where
    /// it did. Scripts start over only if which nodes have which script
    /// changed, as they do for any edit that changes that.
    private func restore(_ target: Authoring) {
        let wasAuthored = authored
        let wasPlaying = scene
        authored = target.scene
        var playing = Scene()
        for node in authored.nodes {
            if wasAuthored[node.id] == node, let live = wasPlaying[node.id] {
                playing.adopt(live)
            } else if node.loose != nil, let live = wasPlaying[node.id], wasAuthored[node.id]?.transform == node.transform {
                // It lies where it fell, whatever else about it changed.
                var kept = node
                kept.transform = live.transform
                playing.adopt(kept)
            } else {
                playing.adopt(node)
            }
        }
        playing.constructs = authored.constructs
        playing.cables = authored.cables
        playing.sky = authored.sky
        scene = playing
        syncConstructPipesToFloods()
        func bindings(_ s: Scene) -> [Int32: ScriptBinding] {
            Dictionary(uniqueKeysWithValues: s.nodes.compactMap { n in n.script.map { (n.id, $0) } })
        }
        if bindings(wasPlaying) != bindings(scene) { scripts.bind(scene) }
        if previewCamera >= 0, authored[previewCamera]?.camera == nil { releasePreview() }
        pruneVolumes()
        selected = authored[target.selected] != nil ? target.selected : -1
        hoveredHandle = nil
        dirty = true
        sendScene()
    }

    // MARK: - Meshes and models

    /// Adds `data` to the library — uploaded now if there is a renderer,
    /// when there is one otherwise. Nil for a mesh with nothing in it.
    /// `simplerFarAway`: for models without textures there may be many of.
    func addMesh(_ name: String, _ data: MeshData, source: MeshSource? = nil,
                 simplerFarAway: Bool = false) throws -> Int32? {
        guard data.isValid, let bounds = data.bounds else { return nil }
        let id = meshes.add(name, bounds: bounds, source: source)
        if simplerFarAway { meshesWithLevels.insert(id) }
        if let renderer {
            meshHandles[id] = try upload(data, to: renderer, name: name, simplerFarAway: simplerFarAway)
        }
        meshData[id] = data
        return id
    }

    private func upload(_ data: MeshData, to renderer: OpaquePointer, name: String,
                        simplerFarAway: Bool) throws -> UInt32 {
        var vertices = [LFVertex](repeating: LFVertex(), count: data.positions.count)
        for i in vertices.indices {
            let p = data.positions[i], n = data.normals[i], uv = data.uvs[i]
            vertices[i].position = (p.x, p.y, p.z)
            vertices[i].normal = (n.x, n.y, n.z)
            vertices[i].uv = (uv.x, uv.y)
        }
        var error = [CChar](repeating: 0, count: 256)
        let handle = vertices.withUnsafeBufferPointer { v in
            data.indices.withUnsafeBufferPointer { i in
                let mesh = lf_renderer_create_mesh(
                    renderer, v.baseAddress, UInt32(v.count), i.baseAddress, UInt32(i.count),
                    &error, error.count
                )
                if mesh != 0, simplerFarAway {
                    lf_renderer_add_mesh_levels(
                        renderer, mesh, v.baseAddress, UInt32(v.count), i.baseAddress, UInt32(i.count))
                }
                return mesh
            }
        }
        guard handle != 0 else {
            throw EngineFailure(message: "Mesh \(name) could not be uploaded: \(cText(error))")
        }
        return handle
    }

    /// Reads a glTF model and adds it to the scene under a group named for
    /// the file, at the root. Part of the authored scene from then on, so
    /// Reset keeps it.
    func importModel(_ path: String) throws -> ForgeImport {
        let file = ((path as NSString).lastPathComponent as NSString).deletingPathExtension
        return try edit("Import \(file)") { try importModelUnrecorded(path) }
    }

    /// A relative `path` is the scene's, as a loaded or saved scene file
    /// keeps it; the working directory only before any scene has a folder.
    func setEnvironment(_ path: String) throws {
        let baseURL = sceneBaseDir ?? URL(fileURLWithPath: FileManager.default.currentDirectoryPath)
        if !path.isEmpty {
            let url = path.hasPrefix("/") ? URL(fileURLWithPath: path) : baseURL.appendingPathComponent(path)
            guard FileManager.default.fileExists(atPath: url.path) else {
                throw EngineFailure(message: "No environment at \(url.path)")
            }
        }
        environmentPath = path.isEmpty ? nil : path
        if let renderer {
            textures.setEnvironment(path: environmentPath, baseURL: baseURL,
                                    renderer: renderer, log: log)
        }
        dirty = true
    }

    // MARK: - CMS Voxel Objects & CSG Sculpting

    func setSculptBrush(active: Bool, op: UInt8, shape: UInt8, radius: Float, material: UInt8,
                        yaw: Float, pitch: Float, roll: Float, placement: UInt8,
                        distance: Float, verticalOffset: Float) {
        sculptActive = active
        sculptOp = op
        sculptShape = min(shape, 2)
        // Up to 4096 so large features (volcanoes, mountain ranges) can be stamped onto a planet.
        sculptRadius = max(0.25, min(radius, 4096.0))
        sculptMaterial = material
        sculptYaw = yaw
        sculptPitch = pitch
        sculptRoll = roll
        sculptPlacement = min(placement, 1)
        sculptDistance = max(0.5, min(distance, 32768.0))
        sculptVerticalOffset = max(-4096.0, min(verticalOffset, 4096.0))
        if !active {
            sculptDragging = false
            sculptHitWorld = nil
            sculptHitLocal = nil
            sculptBaseLocal = nil
            lastSculptLocal = nil
        } else if selected >= 0, scene[selected]?.voxel != nil {
            if sculptPlacement == 1 {
                let cursor = lastSculptCursor ?? (0.5, 0.5)
                if let hit = sculptTarget(nodeID: selected, x: cursor.0, y: cursor.1) {
                    sculptHitWorld = hit.world
                    sculptHitLocal = hit.local
                    sculptBaseLocal = hit.baseLocal
                }
            } else if let base = sculptBaseLocal, let world = worldMatrix(of: selected) {
                let up = sculptUpVector(nodeID: selected, localPoint: base)
                let localPt = base + up * sculptVerticalOffset
                sculptHitLocal = localPt
                sculptHitWorld = world.transformPoint(localPt)
            }
        }
        dirty = true
    }

    /// Loads a glTF model, flattens it (every mesh under its node's world
    /// transform, in the model's units) and bakes it into the stamp brush.
    /// The load and the bake run off the render loop: a detailed model at
    /// high resolution takes seconds. The result is installed on the loop
    /// thread, where every other brush read happens.
    func loadSculptStamp(path: String, resolution: Int32) {
        stampGeneration += 1
        let generation = stampGeneration
        let res = max(16, min(resolution, 512))
        DispatchQueue.global(qos: .userInitiated).async { [self] in
            let result = Result { try SculptStamp.bake(path: path, resolution: res) }
            loop.post { [self] in
                let name = (path as NSString).lastPathComponent
                // A newer load was asked for meanwhile; this one's stamp is
                // freed when `result` goes.
                guard generation == stampGeneration else { return }
                switch result {
                case .success(let stamp):
                    sculptStamp = stamp
                    dirty = true
                    log("stamp \(name): \(stamp.triangles) triangles at resolution \(res)")
                    outbox?.send("SculptStampLoaded") {
                        try await $0.sculptStampLoaded(path: path, error: "", size: stamp.halfSize)
                    }
                case .failure(let error):
                    let message = "\(name): \(error)"
                    log("stamp failed: \(message)")
                    outbox?.send("SculptStampLoaded") {
                        try await $0.sculptStampLoaded(path: path, error: message, size: 0)
                    }
                }
            }
        }
    }

    func sculptUndo(nodeID: Int32) {
        guard let renderer, let entry = cmsVolumes[nodeID] else { return }
        // Even an empty undo can publish a pending view, invalidating
        // the chunk snapshot used by a partial upload.
        invalidateCmsUploads(nodeID: nodeID, renderer: renderer)
        if lf_cms_undo(entry.vol) != 0 {
            wakeFloodForEdit(nodeID)
            dirty = true
        }
    }

    func setVoxelConfig(nodeID: Int32, seed: UInt32, extent: Float, brickDepth: Int32) {
        let planet = VoxelConfig(seed: seed).isPlanet, moon = VoxelConfig(seed: seed).isMoon
        let wasPlanet = scene[nodeID]?.voxel?.isPlanet == true
        let clampedDepth = max(1, min(brickDepth, planet ? 14 : 6))
        let terrain = planet && !moon ? scene[nodeID]?.voxel?.planetFile : nil
        var clampedExtent = max(2.0, min(extent, planet ? 32_768 : 1024))
        if let terrain, let asset = planets[terrain] {
            // A baked radius is absolute. Shrinking the volume cannot rescale the surface.
            clampedExtent = max(clampedExtent, Float(lf_cms_planet_outer_radius(asset.handle)).nextUp)
        }
        // Springs stand on the ground they were placed on: other terrain,
        // or another scale of it, drops them. More depth keeps them.
        let before = scene[nodeID]?.voxel
        let springs = before?.seed == seed && before?.extent == clampedExtent ? before?.springs ?? [] : []
        let cfg = VoxelConfig(seed: seed, extent: clampedExtent, brickDepth: clampedDepth,
                              planetFile: terrain, procedural: planet && !moon ? scene[nodeID]?.voxel?.procedural : nil,
                              seaLevel: planet && !moon ? scene[nodeID]?.voxel?.seaLevel : nil,
                              gravity: before?.seed == seed ? before?.gravity : moon ? VoxelConfig.moon.gravity : nil,
                              springs: springs)
        authored.update(nodeID) { $0.voxel = cfg }
        scene.update(nodeID) { $0.voxel = cfg }
        if planet { matchSkyBody(nodeID) }
        if planet && !wasPlanet { framePlanet(nodeID) }
        if wasPlanet && !planet {
            camera.distance = 2.5 * cfg.extent
            if let world = worldMatrix(of: nodeID) { camera.target = world.transformPoint(.zero) }
        }
        if nodeID == selected { sendScene() }
        // The old volume stays until the next draw: ensureCmsChunks sees the
        // config differ, replaces it, and carries its LOD and mesher settings
        // over. Destroying it here would leave nothing to carry them from.
        dirty = true
    }

    /// Only drawing reads the sea level (VoxelConfig.sameVolume), so this
    /// never regenerates the planet. Slider drags merge into one undo step.
    func setVoxelSeaLevel(nodeID: Int32, enabled: Bool, seaLevel: Float) {
        guard let voxel = scene[nodeID]?.voxel, voxel.isPlanet, seaLevel.isFinite else { return }
        let level: Float? = enabled ? min(max(seaLevel, -voxel.extent), voxel.extent) : nil
        edit(enabled ? "Sea Level" : "Remove Ocean", key: "sea \(nodeID)") {
            scene.update(nodeID) { $0.voxel?.seaLevel = level }
            authored.update(nodeID) { $0.voxel?.seaLevel = level }
        }
        dirty = true
        if nodeID == selected { sendScene() }
    }

    /// How hard a planet pulls: walkers, crates, water, turbines and waves on
    /// it, and its moons. The ground stays as it is.
    func setVoxelGravity(nodeID: Int32, gravity: Float) {
        guard let voxel = scene[nodeID]?.voxel, voxel.isPlanet, gravity.isFinite else { return }
        let range = VoxelConfig.gravityRange
        let pulls = min(max(gravity, range.lowerBound), range.upperBound)
        let saved = abs(pulls - VoxelConfig.earthGravity) < 0.005 ? nil : pulls
        edit("Gravity", key: "gravity \(nodeID)") {
            scene.update(nodeID) { $0.voxel?.gravity = saved }
            authored.update(nodeID) { $0.voxel?.gravity = saved }
            matchSkyBody(nodeID)
        }
        dirty = true
        if nodeID == selected { sendScene() }
    }

    // MARK: - Springs

    /// `selectedSpring` if it still names a spring of the selected node:
    /// undo, a deletion or another selection can take it away.
    private var currentSpring: Int? {
        guard springNode == selected, let springs = scene[selected]?.voxel?.springs,
              springs.indices.contains(selectedSpring) else { return nil }
        return selectedSpring
    }

    private func changeSprings(_ label: String, key: String? = nil, _ change: (inout [WaterSpring]) -> Void) {
        guard var springs = scene[selected]?.voxel?.springs else { return }
        change(&springs)
        let node = selected
        edit(label, key: key) {
            scene.update(node) { $0.voxel?.springs = springs }
            authored.update(node) { $0.voxel?.springs = springs }
        }
        dirty = true
        sendScene()
    }

    /// How large a spring is drawn: its pool, but never too small to see
    /// or click from where the camera is.
    private func springMarkerRadius(_ spring: WaterSpring, world: Mat4) -> Float {
        let eye = world.inverse?.transformPoint(camera.eye) ?? Vec3(0, 0, 0)
        let away = (Vec3(spring.x, spring.y, spring.z) - eye).length
        return max(lf_cms_spring_radius(spring.flow), 0.5, away * 0.015)
    }

    /// A click of the Spring brush: selects the spring it lands on, or
    /// places a new one.
    private func placeSpring(nodeID: Int32, at point: Vec3) {
        guard Self.hybridWater, let springs = scene[nodeID]?.voxel?.springs,
              let world = worldMatrix(of: nodeID) else { return }
        let near = springs.indices
            .map { (index: $0, distance: (Vec3(springs[$0].x, springs[$0].y, springs[$0].z) - point).length) }
            .filter { $0.distance <= springMarkerRadius(springs[$0.index], world: world) }
            .min { $0.distance < $1.distance }
        springNode = nodeID
        if let near {
            selectSpring(near.index)
            return
        }
        selectedSpring = springs.count
        changeSprings("Add Spring") {
            $0.append(WaterSpring(x: point.x, y: point.y, z: point.z, flow: springFlow))
        }
    }

    func selectSpring(_ index: Int) {
        springNode = selected
        selectedSpring = index
        if let current = currentSpring, let spring = scene[selected]?.voxel?.springs[current] {
            springFlow = spring.flow
        } else {
            selectedSpring = -1
        }
        dirty = true
        sendScene()
    }

    func setSpringFlow(_ flow: Float) {
        springFlow = WaterSpring.clamped(flow)
        guard let index = currentSpring else { return }
        changeSprings("Spring Flow", key: "spring \(selected) \(index)") { $0[index].flow = springFlow }
    }

    func removeSpring(_ index: Int) {
        guard scene[selected]?.voxel?.springs.indices.contains(index) == true else { return }
        if springNode == selected {
            if selectedSpring == index { selectedSpring = -1 }
            if selectedSpring > index { selectedSpring -= 1 }
        }
        changeSprings("Remove Spring") { $0.remove(at: index) }
    }

    func focusSpring(_ index: Int) {
        guard let springs = scene[selected]?.voxel?.springs, springs.indices.contains(index),
              let world = worldMatrix(of: selected) else { return }
        let p = world.transformPoint(Vec3(springs[index].x, springs[index].y, springs[index].z))
        focusPoint(p, radius: max(10, 4 * lf_cms_spring_radius(springs[index].flow)))
    }

    /// Each spring as a ring around its pool with an arrow welling up.
    private func appendSpringOverlay(nodeID: Int32, nodeWorld: Mat4, into lines: inout [LFOverlayVertex]) {
        guard let springs = scene[nodeID]?.voxel?.springs else { return }
        for (index, spring) in springs.enumerated() {
            let chosen = index == currentSpring
            let col: (Float, Float, Float, Float) = chosen ? (1.0, 0.85, 0.25, 1) : (0.25, 0.75, 1.0, 0.95)
            let centre = Vec3(spring.x, spring.y, spring.z)
            let up = sculptUpVector(nodeID: nodeID, localPoint: centre)
            let ref = abs(up.z) < 0.99 ? Vec3(0, 0, 1) : Vec3(0, 1, 0)
            let a = up.cross(ref).normalized
            let b = up.cross(a)
            let r = springMarkerRadius(spring, world: nodeWorld)
            func seg(_ p: Vec3, _ q: Vec3) {
                for v in [p, q] {
                    let w = nodeWorld.transformPoint(v)
                    lines.append(LFOverlayVertex(position: (w.x, w.y, w.z), color: col))
                }
            }
            // Raised off the ground, which would hide half of the ring.
            let base = centre + up * (0.25 * r)
            let steps = 24
            for i in 0..<steps {
                let t0 = Float(i) * 2 * .pi / Float(steps), t1 = Float(i + 1) * 2 * .pi / Float(steps)
                seg(base + a * (cos(t0) * r) + b * (sin(t0) * r), base + a * (cos(t1) * r) + b * (sin(t1) * r))
            }
            let tip = centre + up * (3 * r)
            seg(centre, tip)
            for side in [a, a * -1, b, b * -1] { seg(tip, tip - up * (0.7 * r) + side * (0.45 * r)) }
        }
    }

    func setVoxelLod(nodeID: Int32, uniformLevel: Int32, adaptive: Bool,
                     viewLod: Bool, pixelError: Float) {
        guard let renderer, var entry = cmsVolumes[nodeID] else { return }
        if entry.config.isPlanet {
            // A full-depth cut would materialise the entire planet. The
            // per-frame refresh can apply error changes asynchronously.
            entry.pixelError = max(16, min(pixelError, 64))
            cmsVolumes[nodeID] = entry
            dirty = true
            return
        }
        entry.uniformLevel = uniformLevel
        entry.adaptiveLod = adaptive
        entry.viewLod = viewLod
        entry.pixelError = max(0.5, min(pixelError, 64.0))
        cmsVolumes[nodeID] = entry
        lf_cms_set_lod(entry.vol, uniformLevel, adaptive ? 1 : 0, 70.0,
                       viewLod ? 1 : 0, entry.pixelError)
        invalidateCmsUploads(nodeID: nodeID, renderer: renderer)
        dirty = true
    }

    func setVoxelDebug(nodeID: Int32, showBricks: Bool, showOctree: Bool, showContours: Bool, showWater: Bool) {
        guard let renderer, var entry = cmsVolumes[nodeID] else { return }
        let contoursChanged = entry.showContours != showContours
        entry.showBricks = showBricks
        entry.showOctree = showOctree
        entry.showContours = showContours
        entry.showWater = showWater
        cmsVolumes[nodeID] = entry
        if var flood = floods[nodeID] {
            lf_cms_flood_set_debug_tiles(flood.handle, showWater ? 1 : 0)
            if !showWater { flood.tileLines = [] }
            floods[nodeID] = flood
        }
        dirty = true
        if contoursChanged {
            lf_cms_set_collect_contours(entry.vol, showContours ? 1 : 0)
            invalidateCmsUploads(nodeID: nodeID, renderer: renderer)
        }
        dirty = true
    }

    func setVoxelMesher(nodeID: Int32, useGpu: Bool, dualContour: Bool) {
        guard let renderer, var entry = cmsVolumes[nodeID] else { return }
        entry.useGpu = useGpu
        entry.dualContour = dualContour
        cmsVolumes[nodeID] = entry
        lf_cms_set_dual_contour(entry.vol, dualContour ? 1 : 0)
        lf_cms_set_use_gpu(entry.vol, useGpu ? 1 : 0)
        invalidateCmsUploads(nodeID: nodeID, renderer: renderer)
        dirty = true
    }

    private func pruneCmsVolumes() {
        for (id, entry) in cmsVolumes where scene[id]?.voxel == nil {
            if let renderer {
                invalidateCmsUploads(nodeID: id, renderer: renderer)
                for mesh in entry.chunkMeshes.values {
                    lf_renderer_destroy_mesh(renderer, mesh.handle)
                }
            }
            dropFlood(id)
            lf_cms_destroy(entry.vol)
            cmsVolumes.removeValue(forKey: id)
        }
    }

    private func reportPerfStats(now: Double, drawCpuMs: Float, outbox: Outbox) {
        let frameMs: Float
        if lastPerfFrameTime > 0 {
            frameMs = Float(min(1000.0, max(0.0, (now - lastPerfFrameTime) * 1000.0)))
            let instFps = frameMs > 0.01 ? 1000.0 / frameMs : 0
            perfSmoothedFps = perfSmoothedFps > 0 ? perfSmoothedFps * 0.85 + instFps * 0.15 : instFps
        } else {
            frameMs = drawCpuMs
        }
        lastPerfFrameTime = now
        perfPeakFrameMs = max(perfPeakFrameMs, frameMs)

        guard now - lastPerfSendTime >= 0.08 else { return }
        lastPerfSendTime = now
        let reportedFrameMs = perfPeakFrameMs
        perfPeakFrameMs = 0

        // Sample process CPU% via getrusage and RSS via /proc/self/statm (~2 Hz).
        if now - lastCpuSampleWall >= 0.5 || lastCpuSampleWall == 0 {
            var ru = rusage()
            if getrusage(Int32(RUSAGE_SELF.rawValue), &ru) == 0 {
                let cpuSec = Double(ru.ru_utime.tv_sec) + Double(ru.ru_utime.tv_usec) * 1e-6 +
                             Double(ru.ru_stime.tv_sec) + Double(ru.ru_stime.tv_usec) * 1e-6
                if lastCpuSampleWall > 0 {
                    let dt = now - lastCpuSampleWall
                    if dt > 0.01 {
                        cachedCpuPercent = Float(max(0.0, (cpuSec - lastCpuUsageSeconds) / dt * 100.0))
                    }
                }
                lastCpuUsageSeconds = cpuSec
                lastCpuSampleWall = now
            }
            if let text = try? String(contentsOfFile: "/proc/self/statm", encoding: .ascii) {
                let parts = text.split(separator: " ")
                if parts.count >= 2, let pages = UInt64(parts[1]) {
                    let pageSize = UInt64(max(1, sysconf(Int32(_SC_PAGESIZE))))
                    cachedRamMb = Float(Double(pages * pageSize) / (1024.0 * 1024.0))
                }
            }
        }

        var rStats = LFRendererStats()
        lf_renderer_stats(renderer, &rStats)

        // Pick the selected voxel node if any, otherwise the first active voxel node.
        let voxelID: Int32? = (selected >= 0 && cmsVolumes[selected] != nil)
            ? selected
            : cmsVolumes.keys.sorted().first
        var hasVoxel = false
        var cmsRemeshMs: Float = 0
        var cmsAssembleMs: Float = 0
        var cmsGpuMs: Float = 0
        var cmsUsingGpu = false
        var cmsDualContour = false
        var cmsTriangles: UInt32 = 0
        var cmsLiveBricks: UInt32 = 0
        var cmsCachedBricks: UInt32 = 0
        if let vid = voxelID, let entry = cmsVolumes[vid], let st = entry.publishedStats {
            hasVoxel = true
            cmsRemeshMs = st.last_remesh_ms
            cmsAssembleMs = st.last_assemble_ms
            cmsGpuMs = st.last_gpu_ms
            cmsUsingGpu = st.using_gpu != 0
            cmsDualContour = entry.dualContour
            cmsTriangles = st.triangles
            cmsLiveBricks = st.live_bricks
            cmsCachedBricks = st.cached_bricks
        }

        let floodEntry: Flood? = (voxelID.flatMap { floods[$0] }) ?? floods.values.first
        var waterActive = false
        var waterSleeping = false
        var waterTickMs: Float = 0
        var waterBricks: UInt32 = 0
        var waterWetCells: UInt32 = 0
        var waterStoredM3: Float = 0
        var waterMaxSpeed: Float = 0
        var waterCoarseBricks: UInt32 = 0
        var waterKibPerCell: Float = 0
        if let flood = floodEntry {
            let st = flood.lastStats
            waterActive = true
            waterSleeping = flood.sleeping
            waterTickMs = flood.lastStepSeconds * 1000.0
            waterBricks = st.bricks
            waterWetCells = st.liquid
            waterStoredM3 = Float(st.stored)
            waterMaxSpeed = Float(st.max_speed)
            waterCoarseBricks = st.level_bricks.1 + st.level_bricks.2 + st.level_bricks.3
            waterKibPerCell = Float(Self.kibPerCell(st))
        }

        let msg = ForgePerfStats(
            frameMs: reportedFrameMs,
            drawCpuMs: drawCpuMs,
            fps: perfSmoothedFps,
            cpuPercent: cachedCpuPercent,
            ramMb: cachedRamMb,
            vramUsedMb: rStats.vram_used_mb,
            vramBudgetMb: rStats.vram_budget_mb,
            triangles: rStats.triangles,
            drawCalls: rStats.draw_calls,
            viewportW: rStats.width,
            viewportH: rStats.height,
            rayTracing: rStats.ray_tracing != 0,
            hasVoxel: hasVoxel,
            cmsRemeshMs: cmsRemeshMs,
            cmsAssembleMs: cmsAssembleMs,
            cmsGpuMs: cmsGpuMs,
            cmsUsingGpu: cmsUsingGpu,
            cmsDualContour: cmsDualContour,
            cmsTriangles: cmsTriangles,
            cmsLiveBricks: cmsLiveBricks,
            cmsCachedBricks: cmsCachedBricks,
            waterActive: waterActive,
            waterSleeping: waterSleeping,
            waterTickMs: waterTickMs,
            waterBudgetMs: Float(Self.floodTick * 1000.0),
            waterBricks: waterBricks,
            waterWetCells: waterWetCells,
            waterStoredM3: waterStoredM3,
            waterMaxSpeed: waterMaxSpeed,
            waterCoarseBricks: waterCoarseBricks,
            waterKibPerCell: waterKibPerCell,
            powerActive: !turbines.isEmpty,
            powerMadeKw: power.madeWatts / 1000,
            powerUsedKw: power.usedWatts / 1000,
            turbineFlow: Float(turbines.values.reduce(0) { $0 + $1.flow }),
            skyHour: Float(skyHour ?? -1),
            looseCount: UInt32(solid?.loose.count ?? 0),
            looseAwake: UInt32(solid?.loose.values.reduce(0) { $0 + ($1.awake ? 1 : 0) } ?? 0)
        )
        outbox.sendUnreliable { $0.perfStats(stats: msg) }
    }

    private func reportVoxelStats(nodeID: Int32, _ st: LFCmsStats) {
        cmsVolumes[nodeID]?.publishedStats = st
        let reasons: [UInt32] = [
            st.reason_counts.0, st.reason_counts.1, st.reason_counts.2,
            st.reason_counts.3, st.reason_counts.4, st.reason_counts.5,
        ]
        let msg = ForgeVoxelStats(
            cellsPerSide: st.cells_per_side,
            cellSize: st.cell_size,
            liveBricks: st.live_bricks,
            cachedBricks: st.cached_bricks,
            remeshedBricks: st.remeshed_bricks,
            triangles: st.triangles,
            openLoops: st.open_loops,
            edits: st.edit_count,
            remeshMs: st.last_remesh_ms,
            assembleMs: st.last_assemble_ms,
            gpuMs: st.last_gpu_ms,
            usingGpu: st.using_gpu != 0,
            reasonCounts: reasons
        )
        outbox?.sendUnreliable { $0.voxelStats(node: nodeID, stats: msg) }
    }

    // An edit or configuration change supersedes a partially uploaded cut.
    // Keep the displayed meshes and leave the dirty IDs unacknowledged.
    private func invalidateCmsUploads(nodeID: Int32, renderer: OpaquePointer) {
        guard let upload = cmsVolumes[nodeID]?.upload else { return }
        for mesh in upload.staged.values { lf_renderer_destroy_mesh(renderer, mesh.handle) }
        cmsVolumes[nodeID]?.upload = nil
    }

    /// Poll even while paused. Limit the total upload work per tick, then
    /// switch every split/merge together so no frame can see half a cut.
    private func advanceCmsChunks(renderer: OpaquePointer) {
        var remaining = 4 * 1024 * 1024
        for id in Array(cmsVolumes.keys) {
            guard var entry = cmsVolumes[id] else { continue }
            if entry.upload == nil {
                let status = traceZone("Engine: CMS poll") { lf_cms_poll(entry.vol) }
                if status == -1 { continue }
                if status == -2 {
                    log("CMS remesh failed for node \(id)")
                    continue
                }
                var ids: UnsafePointer<UInt32>?
                var count: UInt32 = 0
                lf_cms_dirty_chunks(entry.vol, &ids, &count)
                guard status == 1 || count > 0 else { continue }
                // Stats read the mutable field and can wait for its worker.
                // Capture them at publication, before starting another cut.
                var stats = LFCmsStats()
                lf_cms_stats(entry.vol, &stats)
                // Re-submit the latest eye even if motion stopped while
                // this cut was being built and the viewport is paused.
                dirty = true
                guard count > 0 || entry.replaceAll else {
                    reportVoxelStats(nodeID: id, stats)
                    continue
                }
                entry.upload = CmsUpload(Array(UnsafeBufferPointer(start: ids, count: Int(count))),
                                         stats: stats)
                cmsVolumes[id] = entry
            }
            guard let upload = entry.upload, remaining > 0,
                  lf_renderer_try_begin_mesh_upload(renderer) != 0 else { continue }
            var failed = false
            traceZone("Engine: sync CMS chunks", value: UInt64(upload.ids.count - upload.offset)) {
                while upload.offset < upload.ids.count && remaining > 0 {
                    let cid = upload.ids[upload.offset]
                    do {
                        if let mesh = try uploadCmsChunk(cid, from: entry.vol, to: renderer) {
                            upload.staged[cid] = mesh
                            remaining -= mesh.bytes
                        }
                    } catch {
                        log("CMS chunk \(cid) upload failed: \(error)")
                        failed = true
                        break
                    }
                    upload.offset += 1
                }
                if lf_renderer_submit_mesh_batch(renderer) == 0 {
                    log("CMS chunk submission failed")
                    failed = true
                }
            }
            if failed {
                invalidateCmsUploads(nodeID: id, renderer: renderer)
                continue
            }
            if upload.offset < upload.ids.count { continue }
            if entry.replaceAll {
                for mesh in entry.chunkMeshes.values { lf_renderer_destroy_mesh(renderer, mesh.handle) }
                entry.chunkMeshes.removeAll()
                entry.replaceAll = false
            }
            for cid in upload.ids {
                if let old = entry.chunkMeshes.removeValue(forKey: cid) {
                    lf_renderer_destroy_mesh(renderer, old.handle)
                }
                entry.chunkMeshes[cid] = upload.staged[cid]
            }
            entry.upload = nil
            cmsVolumes[id] = entry
            lf_cms_clear_dirty_chunks(entry.vol)
            reportVoxelStats(nodeID: id, upload.stats)
            dirty = true
        }
    }

    private func uploadCmsChunk(_ id: UInt32, from volume: OpaquePointer,
                                to renderer: OpaquePointer) throws -> CmsMesh? {
        var vertices: UnsafePointer<LFCmsVertex>?
        var vertexCount: UInt32 = 0
        var indices: UnsafePointer<UInt32>?
        var indexCount: UInt32 = 0
        lf_cms_chunk_mesh_data(volume, id, &vertices, &vertexCount, &indices, &indexCount)
        guard let vertices, let indices, vertexCount > 0, indexCount > 0 else { return nil }
        var error = [CChar](repeating: 0, count: 256)
        let handle = vertices.withMemoryRebound(to: LFVertex.self, capacity: Int(vertexCount)) {
            lf_renderer_create_mesh(renderer, $0, vertexCount, indices, indexCount, &error, error.count)
        }
        guard handle != 0 else {
            throw EngineFailure(message: "CMS chunk \(id) upload failed: \(cText(error))")
        }
        var origin = [Float](repeating: 0, count: 3)
        lf_cms_chunk_origin(volume, id, &origin)
        return CmsMesh(handle: handle, origin: Vec3(origin[0], origin[1], origin[2]),
                       bytes: Int(vertexCount) * MemoryLayout<LFVertex>.stride + Int(indexCount) * 4)
    }

    private func bindCmsDevice(_ volume: OpaquePointer, renderer: OpaquePointer) {
        var context = LFRenderVulkanContext()
        lf_renderer_get_vulkan_context(renderer, &context)
        _ = lf_cms_set_shared_gpu_context(volume, context.physical_device, context.device,
                                          context.queue, context.queue_family, context.queue_mutex,
                                          context.allocator)
    }

    private func ensureCmsChunks(for node: SceneNode, renderer: OpaquePointer) -> [CmsMesh] {
        guard let cfg = node.voxel else { return [] }
        if let existing = cmsVolumes[node.id], existing.config.sameVolume(as: cfg),
           !staleCmsVolumes.contains(node.id) {
            return Array(existing.chunkMeshes.values)
        }
        let terrain = cfg.planetFile.flatMap { planets[$0] }
        if let path = cfg.planetFile, terrain == nil {
            log("Missing planet \(path)")
            return []
        }
        let recipe = cfg.procedural.flatMap { recipes[$0] }
        if let path = cfg.procedural, recipe == nil {
            log("Missing compiled recipe \(path)")
            return []
        }
        staleCmsVolumes.remove(node.id)
        // A config change (seed, extent, depth) re-creates the volume. The LOD,
        // mesher and debug choices belong to the node, not to one bake: carry
        // them over, or the app's toggles keep showing settings the new volume
        // silently dropped.
        guard let vol = lf_cms_create() else { return [] }
        invalidateCmsUploads(nodeID: node.id, renderer: renderer)
        let previous = cmsVolumes.removeValue(forKey: node.id)
        if let old = previous {
            dropFlood(node.id)
            lf_cms_destroy(old.vol)
        }
        bindCmsDevice(vol, renderer: renderer)
        var entry = CmsEntry(vol: vol, config: cfg)
        if let old = previous {
            entry.chunkMeshes = old.chunkMeshes
            entry.useGpu = old.useGpu
            entry.dualContour = old.dualContour
            if old.config.isPlanet == cfg.isPlanet {
                entry.uniformLevel = old.uniformLevel
                entry.adaptiveLod = old.adaptiveLod
                entry.viewLod = old.viewLod
                entry.pixelError = old.pixelError
            }
            entry.showBricks = old.showBricks
            entry.showOctree = old.showOctree
            entry.showContours = old.showContours
            entry.showWater = old.showWater
        }
        if cfg.isPlanet {
            entry.uniformLevel = -1
            entry.viewLod = true
            if previous?.config.isPlanet != true { entry.pixelError = VoxelConfig.planetPixelError }
        }
        // Applied while the field is still empty, so none of these meshes
        // anything. The C volume's own defaults (adaptive on) differ from
        // CmsEntry's, and the entry is what the app reflects and what the
        // per-frame view refresh reads.
        lf_cms_set_lod(vol, entry.uniformLevel, entry.adaptiveLod ? 1 : 0, 70.0,
                       entry.viewLod ? 1 : 0, entry.pixelError)
        lf_cms_set_dual_contour(vol, entry.dualContour ? 1 : 0)
        lf_cms_set_use_gpu(vol, entry.useGpu ? 1 : 0)
        lf_cms_set_collect_contours(vol, entry.showContours ? 1 : 0)
        lf_cms_set_async(vol, 1)
        // Always generate: a built-in scene or external sources plus the
        // optional sparse edits bound to them. Without view LOD, no focal
        // length keeps the uniform or full-detail cut set above.
        let editsPath = cfg.file.flatMap { rel -> String? in
            guard !rel.isEmpty else { return nil }
            return rel.hasPrefix("/")
                ? rel
                : (sceneBaseDir ?? URL(fileURLWithPath: FileManager.default.currentDirectoryPath))
                    .appendingPathComponent(rel).path
        }
        var eye = Vec3(0, 0, 2 * cfg.extent)
        var focal: Float = 0
        if entry.viewLod, entry.uniformLevel < 0 {
            // Even a temporarily singular transform must stay sparse.
            eye = worldMatrix(of: node.id)?.relative(to: camera.preciseEye).inverse?.transformPoint(.zero) ?? eye
            let focalPx = Float(height) / (2.0 * tan(0.5 * camera.fovY))
            focal = entry.lodFocal(focalPx, eye: eye)
        }
        var error = [CChar](repeating: 0, count: 512)
        let status: Int32
        if cfg.hasExternalSource {
            status = lf_cms_generate_sources(vol, terrain?.handle, recipe?.handle, cfg.extent, cfg.brickDepth,
                                             eye.x, eye.y, eye.z, focal, entry.pixelError, editsPath,
                                             &error, error.count)
        } else {
            status = lf_cms_generate(vol, LFCmsScene(rawValue: cfg.seed), cfg.extent, cfg.brickDepth,
                                     eye.x, eye.y, eye.z, focal, entry.pixelError, editsPath,
                                     &error, error.count)
        }
        if status != 0 {
            // Leave the volume empty rather than show an unedited base that
            // a later save would write over the user's edits.
            log("CMS voxel \(node.name) failed: \(cText(error))")
            entry.loadFailed = true
        } else if let rel = cfg.file {
            log("loaded CMS voxel \(rel)")
        }
        cmsVolumes[node.id] = entry
        // Before saved water comes back: it stands against them.
        if status == 0 { tellStructures(node.id, vol) }
        if status == 0, let save = checkpoints.removeValue(forKey: node.id) {
            if let water = lf_cms_checkpoint_take_water(save.handle), let path = cfg.planetFile {
                grounds[node.id] = NodeGround(previous: BuiltWater(water), planet: path)
                buildGround(node: node.id, planet: path)
            }
            if lf_cms_checkpoint_has_flood(save.handle) != 0, let handle = ensureFlood(node.id) {
                lf_cms_checkpoint_attach(save.handle, handle)
                floods[node.id]?.restoreFrame = true
                floods[node.id]?.waitingForLakes = grounds[node.id]?.previous != nil
            }
        }
        return Array(entry.chunkMeshes.values)
    }

    func raycastVoxel(nodeID: Int32, x: Float, y: Float) -> (local: Vec3, world: Vec3)? {
        guard let entry = cmsVolumes[nodeID], !isElsewhere(nodeID, from: skyOver),
              let world = worldMatrix(of: nodeID),
              let inv = world.inverse,
              let ray = viewportRay(x: x, y: y)
        else { return nil }
        let lo = inv.transformPoint(ray.origin)
        let ld = inv.transformDirection(ray.direction).normalized
        var hit = [Float](repeating: 0, count: 3)
        let reach = max(2048, lo.length + 2 * entry.config.extent)
        guard lf_cms_raycast(entry.vol, lo.x, lo.y, lo.z, ld.x, ld.y, ld.z, reach, &hit) != 0 else {
            return nil
        }
        let localPt = Vec3(hit[0], hit[1], hit[2])
        let worldPt = world.transformPoint(localPt)
        return (localPt, worldPt)
    }

    private func sculptUpVector(nodeID: Int32, localPoint: Vec3) -> Vec3 {
        if let entry = cmsVolumes[nodeID], entry.config.isPlanet, localPoint.length > 1e-4 {
            return localPoint.normalized
        }
        return Vec3(0, 1, 0)
    }

    private func sculptTarget(nodeID: Int32, x: Float, y: Float) -> (local: Vec3, world: Vec3, baseLocal: Vec3)? {
        guard let world = worldMatrix(of: nodeID),
              let inv = world.inverse
        else { return nil }
        if sculptPlacement == 1 {
            guard let ray = viewportRay(x: x, y: y) else { return nil }
            let worldPt = ray.origin + ray.direction * sculptDistance
            let localPt = inv.transformPoint(worldPt)
            return (localPt, worldPt, localPt)
        }
        guard let hit = raycastVoxel(nodeID: nodeID, x: x, y: y) else { return nil }
        let up = sculptUpVector(nodeID: nodeID, localPoint: hit.local)
        let localPt = hit.local + up * sculptVerticalOffset
        let worldPt = world.transformPoint(localPt)
        return (localPt, worldPt, hit.local)
    }

    private func applySculptStroke(nodeID: Int32, localPoint: Vec3) {
        traceZone("Engine: sculpt stroke") {
            guard let renderer, let entry = cmsVolumes[nodeID] else { return }
            let r = sculptRadius
            if sculptOp == 3 {
                if Self.volumeFlow { pour(nodeID: nodeID, at: localPoint, radius: r) }
                return
            }
            if sculptOp == Self.springOp {
                placeSpring(nodeID: nodeID, at: localPoint)
                return
            }
            let addFlag: Int32 = sculptOp == 1 ? 1 : 0
            let paintOnly: Int32 = sculptOp == 2 ? 1 : 0
            if sculptShape == 2 {
                guard let stamp = sculptStamp else { return }
                var rot = brushRotation(nodeID: nodeID, localPoint: localPoint)
                lf_cms_apply_stamp(entry.vol, stamp.handle, localPoint.x, localPoint.y, localPoint.z,
                                   &rot, r / stamp.halfSize, addFlag, sculptMaterial, paintOnly)
            } else if sculptShape == 1 {
                var rot = brushRotation(nodeID: nodeID, localPoint: localPoint)
                lf_cms_apply_box(entry.vol, localPoint.x, localPoint.y, localPoint.z,
                                 r, r, r, &rot, addFlag, sculptMaterial, paintOnly)
            } else {
                lf_cms_apply_sphere(entry.vol, localPoint.x, localPoint.y, localPoint.z,
                                    r, addFlag, sculptMaterial, paintOnly)
            }
            invalidateCmsUploads(nodeID: nodeID, renderer: renderer)
            if sculptOp < 2 {
                wakeFloodForEdit(nodeID)
                // A box or stamp reaches its corners, √3 times its half size.
                activateFlood(nodeID: nodeID, at: localPoint, extent: sculptShape == 0 ? r : r * 1.7321)
            }
            dirty = true
        }
    }

    /// Brush orientation as a column-major 3×3 matrix (local -> node), as
    /// lf_cms_apply_stamp and lf_cms_apply_box expect: columns are the brush's
    /// x, y and z axes in node-local space.
    /// - Surface mode: aligns +Y with the planet's outward radial vector
    ///   (orthogonal to gravity) or +Y on flat terrain, then spins by `sculptYaw`.
    /// - Free mode: full ZXY Euler rotation (`sculptPitch`, `sculptYaw`, `sculptRoll`).
    private func brushRotation(nodeID: Int32, localPoint: Vec3) -> [Float] {
        let deg2rad: Float = .pi / 180
        if sculptPlacement == 1 {
            let m = Quat.eulerZXY(Vec3(
                sculptPitch * deg2rad,
                sculptYaw * deg2rad,
                sculptRoll * deg2rad
            )).matrix
            return [
                m.c0.x, m.c0.y, m.c0.z,
                m.c1.x, m.c1.y, m.c1.z,
                m.c2.x, m.c2.y, m.c2.z,
            ]
        }
        let up = sculptUpVector(nodeID: nodeID, localPoint: localPoint)
        let ref = abs(up.z) < 0.99 ? Vec3(0, 0, 1) : Vec3(0, 1, 0)
        let baseRight = up.cross(ref).normalized
        let baseForward = baseRight.cross(up).normalized
        let a = sculptYaw * deg2rad
        let c = cos(a), s = sin(a)
        let xAxis = baseRight * c - baseForward * s
        let zAxis = baseRight * s + baseForward * c
        return [
            xAxis.x, xAxis.y, xAxis.z,
            up.x, up.y, up.z,
            zAxis.x, zAxis.y, zAxis.z,
        ]
    }

    /// The stamp's model bounds as placed by a click at `hitLocal`, drawn
    /// through the node's world matrix, and a cross at the pivot: the model's
    /// origin, which is where the click lands.
    private func appendStampOverlay(nodeID: Int32, nodeWorld: Mat4, hitLocal: Vec3, stamp: SculptStamp, op: UInt8,
                                    into lines: inout [LFOverlayVertex]) {
        let col: (Float, Float, Float, Float)
        switch op {
        case 1: col = (0.25, 0.95, 0.45, 0.95)
        case 2: col = (0.30, 0.80, 1.00, 0.95)
        case 3: col = (0.20, 0.35, 1.00, 0.95)
        default: col = (1.0, 0.40, 0.25, 0.95)
        }
        let scale = sculptRadius / stamp.halfSize
        let rot = brushRotation(nodeID: nodeID, localPoint: hitLocal)
        func place(_ p: Vec3) -> Vec3 {
            let q = p * scale
            let local = hitLocal + Vec3(rot[0], rot[1], rot[2]) * q.x
                + Vec3(rot[3], rot[4], rot[5]) * q.y + Vec3(rot[6], rot[7], rot[8]) * q.z
            return nodeWorld.transformPoint(local)
        }
        func seg(_ a: Vec3, _ b: Vec3) {
            lines.append(LFOverlayVertex(position: (a.x, a.y, a.z), color: col))
            lines.append(LFOverlayVertex(position: (b.x, b.y, b.z), color: col))
        }
        let lo = stamp.lo, hi = stamp.hi
        let c = (0..<8).map { k in
            place(Vec3(k & 1 != 0 ? hi.x : lo.x, k & 2 != 0 ? hi.y : lo.y, k & 4 != 0 ? hi.z : lo.z))
        }
        for (i, j) in [(0,1),(2,3),(4,5),(6,7),(0,2),(1,3),(4,6),(5,7),(0,4),(1,5),(2,6),(3,7)] {
            seg(c[i], c[j])
        }
        let arm = max(hi.x - lo.x, hi.y - lo.y, hi.z - lo.z) * 0.08
        seg(place(Vec3(-arm, 0, 0)), place(Vec3(arm, 0, 0)))
        seg(place(Vec3(0, -arm, 0)), place(Vec3(0, arm, 0)))
        seg(place(Vec3(0, 0, -arm)), place(Vec3(0, 0, arm)))
    }

    private func appendSculptBrushOverlay(nodeID: Int32, nodeWorld: Mat4, localCenter: Vec3,
                                          worldCenter: Vec3, radius: Float, isBox: Bool, op: UInt8,
                                          into lines: inout [LFOverlayVertex]) {
        let col: (Float, Float, Float, Float)
        switch op {
        case 1: col = (0.25, 0.95, 0.45, 0.95) // Add: green
        case 2: col = (0.30, 0.80, 1.00, 0.95) // Paint: cyan
        case 3: col = (0.20, 0.35, 1.00, 0.95) // Water: blue
        default: col = (1.0, 0.40, 0.25, 0.95) // Carve: orange-red
        }
        func seg(_ a: Vec3, _ b: Vec3) {
            lines.append(LFOverlayVertex(position: (a.x, a.y, a.z), color: col))
            lines.append(LFOverlayVertex(position: (b.x, b.y, b.z), color: col))
        }
        if isBox {
            let rot = brushRotation(nodeID: nodeID, localPoint: localCenter)
            let ax = Vec3(rot[0], rot[1], rot[2]) * sculptRadius
            let ay = Vec3(rot[3], rot[4], rot[5]) * sculptRadius
            let az = Vec3(rot[6], rot[7], rot[8]) * sculptRadius
            func corner(_ sx: Float, _ sy: Float, _ sz: Float) -> Vec3 {
                nodeWorld.transformPoint(localCenter + ax * sx + ay * sy + az * sz)
            }
            let c = [
                corner(-1, -1, -1), corner( 1, -1, -1),
                corner( 1,  1, -1), corner(-1,  1, -1),
                corner(-1, -1,  1), corner( 1, -1,  1),
                corner( 1,  1,  1), corner(-1,  1,  1),
            ]
            let edges = [(0,1),(1,2),(2,3),(3,0),(4,5),(5,6),(6,7),(7,4),(0,4),(1,5),(2,6),(3,7)]
            for (i, j) in edges { seg(c[i], c[j]) }
        } else {
            let center = worldCenter
            let steps = 28
            for i in 0..<steps {
                let a0 = Float(i) * (2.0 * .pi / Float(steps))
                let a1 = Float(i + 1) * (2.0 * .pi / Float(steps))
                let c0 = cos(a0) * radius, s0 = sin(a0) * radius
                let c1 = cos(a1) * radius, s1 = sin(a1) * radius
                seg(center + Vec3(c0, 0, s0), center + Vec3(c1, 0, s1))
                seg(center + Vec3(c0, s0, 0), center + Vec3(c1, s1, 0))
                seg(center + Vec3(0, c0, s0), center + Vec3(0, c1, s1))
            }
        }
    }

    private func importModelUnrecorded(_ path: String) throws -> ForgeImport {
        let model: GLTFModel
        do {
            model = try GLTFModel.load(contentsOf: URL(fileURLWithPath: path))
        } catch {
            throw EngineFailure(message: "\((path as NSString).lastPathComponent): \(error)")
        }
        let standardizedPath = URL(fileURLWithPath: path).standardizedFileURL.path
        var meshIDs: [Int32?] = []
        for (i, mesh) in model.meshes.enumerated() {
            meshIDs.append(try addMesh(mesh.name, mesh.data, source: .asset(path: standardizedPath, index: i)))
        }
        if let renderer {
            textures.register(model: model, assetKey: standardizedPath, meshIDs: meshIDs,
                              renderer: renderer, log: log)
        }
        texturedAssets.append((model, standardizedPath, meshIDs))
        assetMeshes[standardizedPath] = meshIDs

        let root = ((path as NSString).lastPathComponent as NSString).deletingPathExtension
        let rootID = authored.add(root)
        var ids: [Int32] = []
        for node in model.nodes {
            let parent = node.parent >= 0 ? ids[node.parent] : rootID
            let mesh = node.mesh.flatMap { meshIDs[$0] } ?? -1
            let color = node.color ?? node.mesh.map { model.meshes[$0].color } ?? Vec4(0.8, 0.8, 0.8, 1)
            let emissive = node.volume != nil ? node.emissive : node.mesh.map { model.meshes[$0].emissive } ?? 0
            let metallic = node.mesh.map { model.meshes[$0].metallic } ?? 0
            let roughness = node.mesh.map { model.meshes[$0].roughness } ?? 0.45
            ids.append(authored.add(
                node.name, parent: parent, transform: node.transform, mesh: mesh,
                color: color, emissive: emissive, metallic: metallic, roughness: roughness,
                script: node.script, volume: node.volume,
                glass: node.mesh.flatMap { model.meshes[$0].glass },
                camera: node.camera, light: node.light
            ))
        }
        // The playing scene gains the same nodes, as authored: ids agree
        // because both were made by the same sequence of `add`s.
        var playing = scene
        for node in authored.nodes where playing.index(of: node.id) == nil {
            playing.adopt(node)
        }
        playing.constructs = authored.constructs
        playing.cables = authored.cables
        playing.sky = authored.sky
        scene = playing
        syncConstructPipesToFloods()
        scripts.bind(scene)
        dirty = true
        sendScene()
        log("imported \(root): \(model.meshes.count) mesh(es), \(model.nodes.count) node(s)"
            + (model.skipped.isEmpty ? "" : "; skipped \(model.skipped.joined(separator: "; "))"))
        return ForgeImport(root: rootID, meshes: UInt32(model.meshes.count), skipped: model.skipped)
    }

    func sendScene() {
        if editDepth > 0 {
            sceneSendPending = true
            return
        }
        lastSentTransform = scene[selected]?.transform
        sentLabels = (history.undoLabel ?? "", history.redoLabel ?? "")
        let scene = ForgeScene(SceneSummary(
            scene, selected: selected, paused: paused,
            gizmoMode: gizmoMode, previewCamera: previewCamera,
            studioLight: studioLight, rayTracing: rayTracingEnabled, waterAging: waterAging,
            walking: walk != nil,
            scriptProblems: scripts.report.problems,
            selectedScriptProblem: scripts.problem(for: selected) ?? "",
            selectedSpring: Int32(currentSpring ?? -1),
            undoLabel: sentLabels.0, redoLabel: sentLabels.1
        ))
        outbox?.send("SceneChanged") { try await $0.sceneChanged(scene: scene) }
    }

    func resize(width w: UInt32, height h: UInt32) throws {
        try allocateTarget(0, width: w, height: h)
    }

    private func allocateTarget(_ target: UInt32, width w: UInt32, height h: UInt32) throws {
        guard let renderer, let outbox else {
            throw EngineFailure(message: "Resize before Start")
        }
        let nextGeneration = (target == 1 ? previewGeneration : generation) + 1
        try attachTarget(target, width: w, height: h, generation: nextGeneration,
                         renderer: renderer, outbox: outbox)
        activateTarget(target, width: w, height: h, generation: nextGeneration)
    }

    private func activateTarget(_ target: UInt32, width w: UInt32, height h: UInt32, generation: UInt32) {
        if target == 1 {
            previewGeneration = generation
            previewWidth = w
            previewHeight = h
            previewFree = Set(0..<bufferCount)
            previewLastDrawn = bufferCount - 1
        } else {
            self.generation = generation
            width = w
            height = h
            free = Set(0..<bufferCount)
            lastDrawn = bufferCount - 1
        }
        dirty = true
    }

    private func attachTarget(_ target: UInt32, width w: UInt32, height h: UInt32,
                              generation: UInt32, renderer: OpaquePointer, outbox: Outbox,
                              staged: Bool = false) throws {
        var infos = [LFBufferInfo](repeating: LFBufferInfo(), count: Int(bufferCount))
        var error = [CChar](repeating: 0, count: 512)
        guard lf_renderer_allocate_target(renderer, target, w, h, bufferCount, &infos, &error, error.count) == 0 else {
            throw EngineFailure(message: "Could not make \(w)×\(h) frames: \(cText(error))")
        }
        let count = bufferCount
        defer { for info in infos { close(info.fd) } }
        for (slot, info) in infos.enumerated() {
            let layout = ForgeBufferLayout(
                width: info.width, height: info.height, fourcc: info.fourcc,
                modifier: info.modifier, planeOffset: info.offset, stride: info.stride
            )
            let fd = info.fd
            try outbox.sendAndWait("AttachBuffer") {
                let accepted = try await $0.attachBuffer(
                    target: target, generation: generation, slot: UInt32(slot),
                    count: count, dmabuf: fd, layout: layout, staged: staged
                )
                if staged && !accepted {
                    throw EngineFailure(message: "The viewport could not accept replacement renderer buffers.")
                }
            }
        }
    }

    func plcAction(action: String, controllerId: String, source: String) -> String {
        plc.handleAction(engine: self, action: action, controllerId: controllerId, source: source)
    }

    func hmiAction(action: String, panelId: String, payload: String) -> String {
        hmi.handleAction(engine: self, action: action, panelId: panelId, payload: payload)
    }

    func tick(delta: Double) {
        traceZone("Engine: tick") { tickTraced(delta: delta) }
    }

    private func tickTraced(delta: Double) {
        if let renderer, !cmsVolumes.isEmpty {
            traceZone("Engine: advance CMS chunks") { advanceCmsChunks(renderer: renderer) }
        }
        if let renderer, lf_renderer_poll_shaders(renderer) > 0 {
            dirty = true
        }
        if walk == nil, !flyKeys.isEmpty {
            camera.fly(keys: flyKeys, speed: flySpeed, delta: Float(delta))
            dirty = true
        }
        // The world goes by whole ticks; what is only seen, by the frame.
        let ticks = clock.advance(by: delta), passed = Double(ticks.count) * SimClock.step
        syncSprings()
        moveGates(paused ? 0 : passed)
        advancePhysics(ticks, frame: delta)
        followStructures()
        followRivers()
        if !paused { advanceRivers(passed) }
        if !floods.isEmpty {
            stepFloods(delta: paused ? 0 : passed)
            if floods.values.contains(where: { !$0.sleeping }) { dirty = true }
        }
        if !paused { advancePower(ticks) }
        if !paused { advanceSky(passed) }
        followCamera()
        if !paused { plc.advance(engine: self, ticks) }
        hmi.advance(engine: self, delta: paused ? 0 : delta)
        if !paused {
            time += delta
            // Drive flow even if the camera is in orbit. Publish at most
            // five full atlases per second while this path is experimental.
            if Self.surfaceFlow {
                traceZone("Engine: surface flow") {
                    for (id, key) in wantedWaterMaps {
                        guard let previous = grounds[id]?.previous, lf_cms_water_moving(previous.handle) != 0 else { continue }
                        grounds[id]?.pendingFlowTime += delta
                        if (grounds[id]?.pendingFlowTime ?? 0) >= max(0.2, Self.flowTick) && !buildingWaterMaps.contains(id) {
                            requestWaterMap(node: id, key: key)
                        }
                    }
                }
            }
            pendingSimDt = min(pendingSimDt + Float(delta), 0.05)
            scripts.run(&scene, authored: authored, time: time, delta: delta)
            dirty = true
            // Keep the properties panel live when a script moves the selected node
            // (~20 Hz so the UI isn't flooded on every frame).
            if activeDrag == nil, selected >= 0, let transform = scene[selected]?.transform,
               transform != lastSentTransform, time - lastTransformSentAt >= 0.05 {
                lastTransformSentAt = time
                sendTransform(selected, transform)
            }
        }
        // Drawing is what polls a ground follow (waterMap), and it clears
        // `dirty` once it returns: ask for the next frame here.
        if pollGroundFollow {
            pollGroundFollow = false
            dirty = true
        }
        guard dirty, let renderer, outbox != nil, let index = nextBuffer() else { return }
        traceZone("Engine: draw") { draw(renderer, into: index) }
        dirty = false
    }

    /// The renderer's volume for node `id`, made or remade to `volume`'s
    /// resolution. Nil, said once, when the renderer cannot make it.
    private func volumeHandle(for id: Int32, _ volume: MetaballVolume, _ renderer: OpaquePointer) -> UInt32? {
        if let known = volumeHandles[id] {
            if known.resolution == volume.resolution { return known.handle == 0 ? nil : known.handle }
            lf_renderer_destroy_volume(renderer, known.handle)
            volumeHandles[id] = nil
        }
        let r = volume.resolution
        var error = [CChar](repeating: 0, count: 256)
        let handle = lf_renderer_create_volume(renderer, UInt32(r.x), UInt32(r.y), UInt32(r.z), &error, error.count)
        guard handle != 0 else {
            log("volume \(id): \(cText(error))")
            volumeHandles[id] = (0, volume.resolution)
            return nil
        }
        volumeHandles[id] = (handle, volume.resolution)
        return handle
    }

    /// The buffer after the last one drawn, in turn — never simply the
    /// lowest free one. A buffer comes back as soon as the compositor has
    /// copied it, so "lowest free" is buffer 0 every frame, and the
    /// compositor's texture for buffer 0 is then always the one the window
    /// is still sampling: it replaces it with a new one instead of writing
    /// into it, and the id changes every frame. (That used to blank the
    /// viewport for a frame each time; the compositor now keeps the old
    /// texture while a draw list names it, but a new texture per frame is
    /// still an allocation per frame.) Taking turns leaves each texture two
    /// frames to go quiet, which is what LavaPlayer's three buffers do too.
    private(set) var lastDrawn: UInt32 = bufferCount - 1

    private func nextBuffer() -> UInt32? {
        for step in 1...bufferCount {
            let candidate = (lastDrawn + step) % bufferCount
            if free.contains(candidate) { return candidate }
        }
        return nil
    }

    private func nextPreviewBuffer() -> UInt32? {
        for step in 1...bufferCount {
            let candidate = (previewLastDrawn + step) % bufferCount
            if previewFree.contains(candidate) { return candidate }
        }
        return nil
    }

    /// The sea, lakes, rivers and floods of a planet whose place from the eye
    /// at `eye` is `world`, or a flat volume's flood.
    private func oceanFrame(for node: SceneNode, world w: Mat4, eye: Vec3, planetRadius: Float, seaLevel: Float?) -> LFOcean {
        let scale = Vec3(w.c0.x, w.c0.y, w.c0.z).length
        var o = LFOcean()
        copy([w.c3.x, w.c3.y, w.c3.z], into: &o.center)
        o.radius = (planetRadius + (seaLevel ?? 0)) * scale
        o.no_sea = seaLevel == nil ? 1 : 0
        o.flat = planetRadius > 0 ? 0 : 1
        copy([0.02, 0.085, 0.11], into: &o.color)
        o.clarity = 1
        o.sea_level = seaLevel ?? 0
        o.scale = scale
        o.gravity = node.voxel?.surfaceGravity ?? VoxelConfig.earthGravity
        // Rows of the world-to-planet rotation: the world
        // matrix's columns, unscaled.
        let axes = [Vec3(w.c0.x, w.c0.y, w.c0.z), Vec3(w.c1.x, w.c1.y, w.c1.z),
                    Vec3(w.c2.x, w.c2.y, w.c2.z)].map { $0.normalized }
        copy(axes.flatMap { [$0.x, $0.y, $0.z] }, into: &o.to_local)
        if let flood = floods[node.id] {
            o.flood = flood.mesh
            if flood.grid >= 0 {
                o.flood_grid = flood.grid
                o.flood_origin = flood.info.origin
                o.flood_cells = flood.info.cells
                o.flood_tiles = flood.info.tiles
                o.flood_spacing = flood.info.spacing
            }
        }
        if let seaLevel, let map = waterMap(for: node, seaLevel: seaLevel, volume: cmsVolumes[node.id]?.vol) {
            o.water_map = map.texture
            o.water_map_cells = map.cells
            o.water_layers = map.layers
            o.lakes = map.lakes
            o.water_progress = map.progress(at: ProcessInfo.processInfo.systemUptime)
            if o.water_progress < 1 { dirty = true }
        }
        // None show from farther than they are drawn.
        if let seaLevel, let localEye = w.inverse?.transformPoint(eye), localEye.length < planetRadius + 3 * Self.riverReach {
            let meshes = riverMeshes(for: node, seaLevel: seaLevel, eye: localEye)
            o.rivers = meshes.rest
            o.river_waves = meshes.waves
            o.river_reach = Self.riverReach * scale
        }
        o.time = Float(ProcessInfo.processInfo.systemUptime.truncatingRemainder(dividingBy: 3600))
        return o
    }

    /// Its chunks to draw. `model` is where one is by its origin: the absolute
    /// node and chunk translations combined in double before rounding.
    private func groundInstances(of node: SceneNode, chunks: [CmsMesh], material: UInt32, planetRadius: Float,
                                 seaLevel: Float?, selected: Bool, model: (Vec3) -> Mat4) -> [LFInstance] {
        chunks.map { chunk in
            var instance = LFInstance()
            copy(model(chunk.origin).floats, into: &instance.model)
            copy([node.color.x, node.color.y, node.color.z, node.color.w], into: &instance.color)
            copy([chunk.origin.x, chunk.origin.y, chunk.origin.z], into: &instance.voxel_origin)
            instance.voxel_planet_radius = planetRadius
            instance.voxel_airless = node.voxel?.isMoon == true ? 1 : 0
            if let seaLevel {
                instance.voxel_ocean = 1
                instance.voxel_sea_level = seaLevel
            }
            instance.mesh = chunk.handle
            instance.checker = node.checker
            instance.selected = selected ? 1 : 0
            instance.emissive = node.emissive
            instance.metallic = node.metallic
            instance.roughness = node.roughness
            instance.material = material
            return instance
        }
    }

    /// Draws a world the camera is not at, as it is from the eye, for the sky
    /// to show: the same ground, water, light and air as when the camera is
    /// there. Returns how the sky finds the picture, or nil without one.
    /// Leaves the renderer with that world's sky, ocean and lights.
    private func drawPicture(_ index: Int, of view: WorldView, world: Mat4, chunks: [CmsMesh], renderer: OpaquePointer) -> WorldPicture? {
        let node = view.node
        guard !chunks.isEmpty, let entry = cmsVolumes[node.id] else { return nil }
        var error = [CChar](repeating: 0, count: 256)
        let size = view.pictureSize(was: pictureSizes[index] ?? 0, pixel: pixelAngle)
        let texture = lf_renderer_allocate_picture(renderer, UInt32(index), size, &error, error.count)
        guard texture >= 0 else {
            if pictureSizes[index] != 0 { log("no picture of a world in the sky: \(cText(error))") }
            pictureSizes[index] = 0
            return nil
        }
        pictureSizes[index] = size
        let radius = Float(lf_cms_planet_radius(entry.vol)), place = world.relative(to: view.eye)
        guard let look = skyLook(over: node, world: place, from: view.place) else { return nil }
        var sky = look.sky
        sky.only_air = 1
        sky.sun_shown = look.sunShown
        lf_renderer_set_sky(renderer, &sky)
        look.lights.withUnsafeBufferPointer { lf_renderer_set_lights(renderer, $0.baseAddress, UInt32($0.count)) }
        let seaLevel = node.voxel?.seaLevel
        if seaLevel != nil || floods[node.id] != nil {
            var ocean = oceanFrame(for: node, world: place, eye: .zero, planetRadius: radius, seaLevel: seaLevel)
            lf_renderer_set_ocean(renderer, &ocean)
        } else {
            lf_renderer_set_ocean(renderer, nil)
        }
        // What is built on it is where the scene has it, as its ground is.
        lf_renderer_set_frame_origin(renderer, [view.eye.x, view.eye.y, view.eye.z])
        var cam = LFCamera()
        copy(view.projection.floats, into: &cam.view_proj)
        copy([0, 0, 0, 0], into: &cam.clear)
        copy([0, 0, 0, 1], into: &cam.eye)
        let material = textures.materialHandle(for: node, renderer: renderer, overrides: scripts.textures.overrides(for: node.id))
        let ground = groundInstances(of: node, chunks: chunks, material: material, planetRadius: radius,
                                     seaLevel: seaLevel ?? (floods[node.id] == nil ? nil : 0), selected: false) {
            world.relative(to: view.eye, localOrigin: $0)
        }
        let buffer = UInt32(frameNumber % UInt64(LF_PICTURE_BUFFERS))
        guard lf_renderer_draw_target(renderer, LF_TARGET_PICTURES + UInt32(index), buffer, &cam, ground, UInt32(ground.count),
                                      nil, 0, 0, nil, 0, 0, nil, 0) != -2 else { return nil }
        return WorldPicture(texture: UInt32(texture) + 1, right: view.right, half: view.half)
    }

    private func draw(_ renderer: OpaquePointer, into index: UInt32) {
        let aspect = Float(width) / Float(max(height, 1))
        let relative = hasPlanet
        let origin = relative ? camera.preciseEye : .zero
        let worlds = scene.worldMatrices()
        var renderWorlds = relative ? worlds.map { $0.relative(to: origin) } : worlds
        if let solid, !solid.loose.isEmpty {
            // From doubles: a float is millimetres coarse at the other worlds,
            // which shakes a cabin one looks out of.
            var hung: [Int32: Mat4] = [:]
            for (i, node) in scene.nodes.enumerated() {
                if let on = hung[node.parent] {
                    renderWorlds[i] = on * node.transform.matrix
                } else if node.parent < 0, let thing = solid.loose[node.id], !thing.lost, thing.written == node.transform {
                    renderWorlds[i] = Mat4.translation(Vec3(thing.shown - origin)) * thing.turn.matrix * Mat4.scale(node.transform.scale)
                } else {
                    continue
                }
                hung[node.id] = renderWorlds[i]
            }
        }
        let viewProj = camera.projection(aspect: aspect, far: relative ? 262_144 : 5000)
            * (relative ? camera.relativeView : camera.view)
        var cam = LFCamera()
        copy(viewProj.floats, into: &cam.view_proj)
        // Studio mode uses neutral dark gray + full IBL; Scene mode drops to
        // near-black so only real scene lights and the lamp bulb illuminate.
        if studioLight {
            copy([0.11, 0.12, 0.14, 1], into: &cam.clear)
        } else {
            copy([0.012, 0.012, 0.016, 1], into: &cam.clear)
        }

        let eye = relative ? Vec3.zero : camera.eye
        var look = skyLook(renderWorlds: renderWorlds)
        let skyLights = look?.lights
        let ambientScale: Float = studioLight || skyLights != nil ? 1.0 : 0.04
        copy([eye.x, eye.y, eye.z, ambientScale], into: &cam.eye)

        // A selected group shows as everything under it. Parents come first,
        // so one pass knows each node's answer from its parent's.
        var lit = Set<Int32>()
        var instances: [LFInstance] = []
        var volumes: [LFVolume] = []
        // Every volume's blobs end to end; each volume points into it once
        // the array can no longer move.
        var blobs: [LFBlob] = []
        var blobRanges: [Range<Int>] = []

        let simDt = paused ? Float(0) : pendingSimDt
        let resetVolumes = pendingVolumeReset
        pendingSimDt = 0
        pendingVolumeReset = false

        var cmsDebugLines: [LFOverlayVertex] = []
        var ocean: LFOcean?
        var oceanNode: Int32?
        // The planet the camera is at has the ocean. Others that are bodies of
        // the sky are drawn as that and not where the scene has them.
        let skyOver = skyLights == nil ? nil : skyHost?.id
        let here = skyOver ?? world(at: camera.preciseEye, volumeFrames())?.volume.id
        let views = skyOver == nil ? [:] : worldViews(worlds: worlds)
        var elsewhere: [(view: WorldView, world: Mat4, chunks: [CmsMesh])] = []
        for (i, node) in scene.nodes.enumerated() {
            let world = renderWorlds[i]
            if node.id == selected || lit.contains(node.parent) { lit.insert(node.id) }
            if let volume = node.volume {
                guard let handle = volumeHandle(for: node.id, volume, renderer) else { continue }
                var v = LFVolume()
                v.volume = handle
                copy(world.floats, into: &v.model)
                copy([node.color.x, node.color.y, node.color.z, node.color.w], into: &v.color)
                v.emissive = node.emissive
                v.bulb = volume.bulbIntensity
                v.selected = lit.contains(node.id) ? 1 : 0
                copy([volume.box.min.x, volume.box.min.y, volume.box.min.z], into: &v.box_min)
                copy([volume.box.max.x, volume.box.max.y, volume.box.max.z], into: &v.box_max)
                v.threshold = volume.threshold
                v.dt = simDt
                v.reset = resetVolumes ? 1 : 0
                let f = volume.fluid
                v.fluid = LFFluidParams(
                    steps: f.steps,
                    heater_power: f.heaterPower,
                    glass_cooling: f.glassCooling,
                    room_temp: f.roomTemp,
                    buoyancy: f.buoyancy,
                    crossover_temp: f.crossoverTemp,
                    surface_tension: f.surfaceTension,
                    hot_wax_drag: f.hotWaxDrag,
                    viscosity_sensitivity: f.viscositySensitivity,
                    liquid_drag: f.liquidDrag,
                    wax_heat_diffusion: f.waxHeatDiffusion,
                    cohesion: f.cohesion
                )
                let first = blobs.count
                if volume.model == .lamp {
                    var lamp = resetVolumes ? nil : lampModels[node.id]
                    if lamp == nil || lamp!.box != volume.box {
                        lamp = LavaLampModel(box: volume.box, crossover: f.crossoverTemp, clips: volume.clips)
                    } else if lamp!.clips != volume.clips {
                        lamp!.setClips(volume.clips)
                    }
                    lamp!.step(simDt, f)
                    lampModels[node.id] = lamp
                    if auditioned == node.id { reportPlayback() }
                    blobs += lamp!.bones.prefix(Int(LF_MAX_BLOBS)).map { LFBlob(volume, $0) }
                }
                blobRanges.append(first..<blobs.count)
                volumes.append(v)
                continue
            }
            if node.voxel != nil {
                let chunkHandles = ensureCmsChunks(for: node, renderer: renderer)
                // Collect debug lines before lf_cms_refresh_view starts the next
                // async worker, so moving the camera doesn't leave debugLines stale
                // behind vol->pending. `world` is already camera-relative (`renderWorlds[i]`).
                if let entry = cmsVolumes[node.id], entry.showWater, let lines = floods[node.id]?.tileLines {
                    cmsDebugLines.reserveCapacity(cmsDebugLines.count + lines.count * 2)
                    for seg in lines {
                        let a = world.transformPoint(Vec3(seg.a.0, seg.a.1, seg.a.2))
                        let b = world.transformPoint(Vec3(seg.b.0, seg.b.1, seg.b.2))
                        let col = (seg.color.0, seg.color.1, seg.color.2, seg.color.3)
                        cmsDebugLines.append(LFOverlayVertex(position: (a.x, a.y, a.z), color: col))
                        cmsDebugLines.append(LFOverlayVertex(position: (b.x, b.y, b.z), color: col))
                    }
                }
                if let entry = cmsVolumes[node.id],
                   entry.showBricks || entry.showOctree || entry.showContours {
                    var linesPtr: UnsafePointer<LFCmsDebugLine>?
                    var lineCount: UInt32 = 0
                    lf_cms_debug_lines(
                        entry.vol,
                        entry.showBricks ? 1 : 0,
                        entry.showOctree ? 1 : 0,
                        entry.showContours ? 1 : 0,
                        &linesPtr, &lineCount
                    )
                    if let linesPtr, lineCount > 0 {
                        cmsDebugLines.reserveCapacity(cmsDebugLines.count + Int(lineCount) * 2)
                        for k in 0..<Int(lineCount) {
                            let seg = linesPtr[k]
                            let a = world.transformPoint(Vec3(seg.a.0, seg.a.1, seg.a.2))
                            let b = world.transformPoint(Vec3(seg.b.0, seg.b.1, seg.b.2))
                            let col = (seg.color.0, seg.color.1, seg.color.2, seg.color.3)
                            cmsDebugLines.append(LFOverlayVertex(position: (a.x, a.y, a.z), color: col))
                            cmsDebugLines.append(LFOverlayVertex(position: (b.x, b.y, b.z), color: col))
                        }
                    }
                }
                if let entry = cmsVolumes[node.id], entry.viewLod, entry.uniformLevel < 0,
                   let inv = world.inverse {
                    // Another world is seen from where the camera is in its sky.
                    let localEye = views[node.id].map { detailEye(for: node.id, at: $0) } ?? inv.transformPoint(eye)
                    let focalPx = Float(height) / (2.0 * tan(0.5 * camera.fovY))
                    // Mesh the next view while staging the published one.
                    // The worker cannot replace those buffers until we poll,
                    // which advanceCmsChunks defers until the upload finishes.
                    traceZone("Engine: CMS view LOD") {
                        _ = lf_cms_refresh_view(entry.vol, localEye.x, localEye.y, localEye.z,
                                                entry.lodFocal(focalPx, eye: localEye), entry.pixelError)
                    }
                }
                if let view = views[node.id] { elsewhere.append((view, worlds[i], chunkHandles)) }
                guard !chunkHandles.isEmpty, !isElsewhere(node.id, from: skyOver) else { continue }
                let matHandle = textures.materialHandle(for: node, renderer: renderer,
                                                   overrides: scripts.textures.overrides(for: node.id))
                // Rock beds wrap a planet at constant height (voxel_body.glsl).
                let planetRadius = cmsVolumes[node.id].map { Float(lf_cms_planet_radius($0.vol)) } ?? 0
                // The planet here gets the ocean if it has a sea level; its centre
                // is the node's origin in this frame's (eye-relative) space.
                // A planet with volumetric water and no sea gets its frame
                // only, for that water; so does a flat volume's flood, whose
                // up is the frame's +y (LFOcean.flat).
                let seaLevel = planetRadius > 0 ? node.voxel?.seaLevel : nil
                if ocean == nil, planetRadius <= 0 || here == nil || node.id == here, (planetRadius > 0 && seaLevel != nil) || floods[node.id] != nil {
                    ocean = oceanFrame(for: node, world: world, eye: eye, planetRadius: planetRadius, seaLevel: seaLevel)
                    oceanNode = node.id
                }
                instances += groundInstances(
                    of: node, chunks: chunkHandles, material: matHandle, planetRadius: planetRadius,
                    // The planet whose frame the ocean carries, sea or not:
                    // its ground can stand in volumetric water.
                    seaLevel: seaLevel ?? (oceanNode == node.id ? 0 : nil), selected: lit.contains(node.id)
                ) { relative ? worlds[i].relative(to: origin, localOrigin: $0) : world * Mat4.translation($0) }
                continue
            }
            guard node.mesh >= 0, let handle = meshHandles[node.mesh] else { continue }
            var instance = LFInstance()
            copy(world.floats, into: &instance.model)
            copy([node.color.x, node.color.y, node.color.z, node.color.w], into: &instance.color)
            instance.mesh = handle
            instance.checker = node.checker
            instance.selected = lit.contains(node.id) ? 1 : 0
            instance.cube_edges = node.mesh == cubeMesh && node.checker == 0 ? 1 : 0
            instance.emissive = node.emissive
            instance.metallic = node.metallic
            instance.roughness = node.roughness
            if let glass = node.glass {
                instance.glass = 1
                instance.ior = glass.ior
                instance.thickness = glass.thickness
            }
            instance.material = textures.materialHandle(for: node, renderer: renderer,
                                                   overrides: scripts.textures.overrides(for: node.id))
            instances.append(instance)
        }
        traceZone("Engine: sync parts") { syncParts(renderer) }
        // The widest have pictures of their own; the rest are painted.
        let shown = elsewhere.filter { previewCamera >= 0 || $0.view.isSeen(by: camera, aspect: aspect) }
            .sorted { $0.view.half > $1.view.half }.prefix(Int(LF_MAX_PICTURES))
        for (k, other) in shown.enumerated() {
            traceZone("Engine: picture of a world") {
                if let picture = drawPicture(k, of: other.view, world: other.world, chunks: other.chunks, renderer: renderer) {
                    look?.show(picture, of: other.view.body)
                }
            }
        }
        if var sky = look?.sky { lf_renderer_set_sky(renderer, &sky) } else { lf_renderer_set_sky(renderer, nil) }
        lf_renderer_set_frame_origin(renderer, [origin.x, origin.y, origin.z])
        appendConstructInstances(relative: relative, origin: origin, into: &instances)
        appendPlayers(eye: origin, into: &instances)
        appendShips(renderWorlds, eye: eye, into: &instances)
        var depthLines: [LFOverlayVertex] = []
        var topLines: [LFOverlayVertex] = []
        var overlayTris: [LFOverlayVertex] = []
        for (node, world) in zip(scene.nodes, worlds) {
            if let camCfg = node.camera {
                for v in Gizmo.buildCameraFrustum(world: world, config: camCfg, selected: node.id == selected) {
                    depthLines.append(LFOverlayVertex(
                        position: (v.position.x, v.position.y, v.position.z),
                        color: (v.color.x, v.color.y, v.color.z, v.color.w)
                    ))
                }
            }
            if let lightCfg = node.light {
                for v in Gizmo.buildLightIndicator(world: world, config: lightCfg, selected: node.id == selected) {
                    depthLines.append(LFOverlayVertex(
                        position: (v.position.x, v.position.y, v.position.z),
                        color: (v.color.x, v.color.y, v.color.z, v.color.w)
                    ))
                }
            }
        }
        if buildActive {
            appendBuildOverlay(into: &depthLines)
        } else if sculptActive, selected >= 0, scene[selected]?.voxel != nil {
            if sculptOp == Self.springOp {
                if let world = worldMatrix(of: selected) {
                    appendSpringOverlay(nodeID: selected, nodeWorld: world, into: &depthLines)
                    if let hit = sculptHitWorld, let local = sculptHitLocal {
                        let next = WaterSpring(x: local.x, y: local.y, z: local.z, flow: springFlow)
                        let scale = abs(scene[selected]?.transform.scale.x ?? 1)
                        appendSculptBrushOverlay(
                            nodeID: selected, nodeWorld: world, localCenter: local, worldCenter: hit,
                            radius: springMarkerRadius(next, world: world) * scale, isBox: false, op: 3,
                            into: &depthLines)
                    }
                }
            } else if sculptShape == 2 {
                if let local = sculptHitLocal, let stamp = sculptStamp,
                   let world = worldMatrix(of: selected) {
                    appendStampOverlay(nodeID: selected, nodeWorld: world, hitLocal: local, stamp: stamp,
                                       op: sculptOp, into: &depthLines)
                }
            } else if let hit = sculptHitWorld, let local = sculptHitLocal,
                      let world = worldMatrix(of: selected) {
                let worldScale = scene[selected]?.transform.scale.x ?? 1.0
                appendSculptBrushOverlay(
                    nodeID: selected, nodeWorld: world, localCenter: local,
                    worldCenter: hit, radius: sculptRadius * abs(worldScale),
                    isBox: sculptShape == 1, op: sculptOp, into: &depthLines
                )
            }
        } else if let frame = selectedGizmoFrame() {
            let geo = Gizmo.buildGeometry(
                frame: frame, mode: gizmoMode, hovered: hoveredHandle, active: activeDrag?.handle
            )
            topLines.append(contentsOf: geo.lines.map { v in
                LFOverlayVertex(
                    position: (v.position.x, v.position.y, v.position.z),
                    color: (v.color.x, v.color.y, v.color.z, v.color.w)
                )
            })
            overlayTris = geo.triangles.map { v in
                LFOverlayVertex(
                    position: (v.position.x, v.position.y, v.position.z),
                    color: (v.color.x, v.color.y, v.color.z, v.color.w)
                )
            }
        }
        appendBallisticStreamOverlay(into: &depthLines)
        if relative {
            // Gizmo picking and sculpt commands use absolute scene coordinates.
            func rebase(_ vertices: inout [LFOverlayVertex]) {
                for i in vertices.indices {
                    let p = vertices[i].position
                    let q = Vec3(SIMD3<Double>(Vec3(p.0, p.1, p.2)) - origin)
                    vertices[i].position = (q.x, q.y, q.z)
                }
            }
            rebase(&depthLines)
            rebase(&topLines)
            rebase(&overlayTris)
        }
        if relative { appendSkyMark(into: &topLines) }
        if !cmsDebugLines.isEmpty {
            depthLines.append(contentsOf: cmsDebugLines)
        }
        let depthLineCount = UInt32(depthLines.count)
        var overlayLines = depthLines
        if !topLines.isEmpty {
            overlayLines.append(contentsOf: topLines)
        }
        // Only a planet with a sea keeps its water map; a map is tens of MB.
        // Also while the camera is at another: its lakes are in there.
        func isDry(_ id: Int32) -> Bool { id != oceanNode && (here == nil || id == here || scene[id]?.voxel?.seaLevel == nil) }
        for (id, map) in waterMaps where isDry(id) {
            destroyWaterMap(map)
            waterMaps[id] = nil
        }
        for id in wantedWaterMaps.keys where isDry(id) { wantedWaterMaps[id] = nil }
        for id in grounds.keys where isDry(id) { grounds[id] = nil }
        for id in Array(rivers.keys) where isDry(id) { destroyRivers(id) }
        if var ocean {
            lf_renderer_set_ocean(renderer, &ocean)
        } else {
            lf_renderer_set_ocean(renderer, nil)
        }
        var lights = collectSceneLights(scene: scene, worlds: renderWorlds, studioLight: studioLight)
        // First: the denoised shadows are the first few lights'.
        lights.insert(contentsOf: skyLights ?? [], at: 0)
        appendShipLights(renderWorlds, eye: eye, into: &lights)
        appendLampLights(eye: camera.preciseEye, origin: origin, into: &lights)
        lights.withUnsafeBufferPointer { buf in
            lf_renderer_set_lights(renderer, buf.baseAddress, UInt32(buf.count))
        }
        let drawStart = ProcessInfo.processInfo.systemUptime
        let fence = blobs.withUnsafeBufferPointer { blobBuffer in
            for (i, range) in blobRanges.enumerated() {
                volumes[i].blobs = blobBuffer.baseAddress.map { UnsafePointer($0 + range.lowerBound) }
                volumes[i].blob_count = UInt32(range.count)
            }
            return instances.withUnsafeBufferPointer { inst in
                volumes.withUnsafeBufferPointer { vols in
                    overlayLines.withUnsafeBufferPointer { lines in
                        overlayTris.withUnsafeBufferPointer { tris in
                            lf_renderer_draw_target(
                                renderer, 0, index, &cam, inst.baseAddress, UInt32(inst.count),
                                vols.baseAddress, UInt32(vols.count), 1,
                                lines.baseAddress, UInt32(lines.count), depthLineCount,
                                tris.baseAddress, UInt32(tris.count)
                            )
                        }
                    }
                }
            }
        }
        let drawEnd = ProcessInfo.processInfo.systemUptime
        let drawCpuMs = Float((drawEnd - drawStart) * 1000.0)
        guard fence != -2, let outbox else {
            log("a frame could not be drawn")
            return
        }
        frameNumber += 1
        lastDrawn = index
        free.remove(index)
        reportPerfStats(now: drawEnd, drawCpuMs: drawCpuMs, outbox: outbox)
        let generation = generation
        let released: @Sendable () -> Void = { [loop] in
            loop.post { [self] in
                if generation == self.generation { free.insert(index) }
            }
        }
        if fence >= 0 {
            outbox.send("Present", { try await $0.present(target: 0, generation: generation, slot: index, done: fence) },
                        then: { close(fence); released() })
        } else {
            outbox.send("PresentFinished", { try await $0.presentFinished(target: 0, generation: generation, slot: index) },
                        then: released)
        }

        // Secondary target (target 1): render the Camera Preview window from
        // `previewCamera`'s pose and dimensions (reusing already-stepped volumes,
        // no gizmo overlays).
        if previewCamera >= 0,
           let camIdx = scene.index(of: previewCamera),
           let camConfig = scene.nodes[camIdx].camera,
           let previewSlot = nextPreviewBuffer() {
            let camWorld = renderWorlds[camIdx]
            let previewVP = camConfig.projection * CameraConfig.viewMatrix(world: camWorld)
            var pCam = LFCamera()
            copy(previewVP.floats, into: &pCam.view_proj)
            if camConfig.transparent {
                copy([0.0, 0.0, 0.0, 0.0], into: &pCam.clear)
            } else if studioLight {
                copy([0.11, 0.12, 0.14, 1.0], into: &pCam.clear)
            } else {
                copy([0.012, 0.012, 0.016, 1.0], into: &pCam.clear)
            }
            copy([camWorld.c3.x, camWorld.c3.y, camWorld.c3.z, ambientScale], into: &pCam.eye)

            // Clear selection highlight on the camera preview output.
            var previewInstances = instances
            for i in previewInstances.indices { previewInstances[i].selected = 0 }
            var previewVolumes = volumes
            for i in previewVolumes.indices { previewVolumes[i].selected = 0 }

            let pFence = blobs.withUnsafeBufferPointer { blobBuffer in
                for (i, range) in blobRanges.enumerated() {
                    previewVolumes[i].blobs = blobBuffer.baseAddress.map { UnsafePointer($0 + range.lowerBound) }
                    previewVolumes[i].blob_count = UInt32(range.count)
                }
                return previewInstances.withUnsafeBufferPointer { inst in
                    previewVolumes.withUnsafeBufferPointer { vols in
                        lf_renderer_draw_target(
                            renderer, 1, previewSlot, &pCam, inst.baseAddress, UInt32(inst.count),
                            vols.baseAddress, UInt32(vols.count), 0,
                            nil, 0, 0, nil, 0
                        )
                    }
                }
            }
            if pFence != -2 {
                previewLastDrawn = previewSlot
                previewFree.remove(previewSlot)
                let pGen = previewGeneration
                let pReleased: @Sendable () -> Void = { [loop] in
                    loop.post { [self] in
                        if pGen == self.previewGeneration { previewFree.insert(previewSlot) }
                    }
                }
                if pFence >= 0 {
                    outbox.send("Present", { try await $0.present(target: 1, generation: pGen, slot: previewSlot, done: pFence) },
                                then: { close(pFence); pReleased() })
                } else {
                    outbox.send("PresentFinished", { try await $0.presentFinished(target: 1, generation: pGen, slot: previewSlot) },
                                then: pReleased)
                }
            }
        }
    }
}

/// A NUL-terminated message a C call wrote into `buffer`.
func cText(_ buffer: [CChar]) -> String {
    String(decoding: buffer.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
}

/// C arrays import as tuples; this fills one from an array of the same length.
func copy<T>(_ values: [Float], into tuple: inout T) {
    withUnsafeMutableBytes(of: &tuple) { raw in
        values.withUnsafeBytes { src in
            raw.copyMemory(from: UnsafeRawBufferPointer(rebasing: src.prefix(raw.count)))
        }
    }
}


extension LFBlob {
    /// A bone as the renderer draws it: its surface radii turned into its
    /// field's reach at `volume`'s threshold.
    init(_ volume: MetaballVolume, _ bone: Bone) {
        self.init()
        start = (bone.start.x, bone.start.y, bone.start.z)
        end = (bone.end.x, bone.end.y, bone.end.z)
        reach = volume.reach(ofRadius: bone.radius)
        reach_end = volume.reach(ofRadius: bone.endRadius)
        reach_middle = (volume.reach(ofRadius: bone.middleRadii.x), volume.reach(ofRadius: bone.middleRadii.y))
        squash = bone.squash
        temperature = bone.temperature
    }
}

/// Builds the active `LFLight` list for the PBR & HDR renderer:
/// - Any explicit `node.light` components in the scene.
/// - A warm bulb point light at the base of every `volume` (lava lamp) node so
///   the lamp physically illuminates the wax underside, glass, base, and floor.
/// - A soft studio directional key light so non-lamp geometry stays legible.
func collectSceneLights(scene: Scene, worlds: [Mat4], studioLight: Bool) -> [LFLight] {
    var out: [LFLight] = []
    var hasLampBulb = false
    var hasExplicitDirectional = false

    for (node, world) in zip(scene.nodes, worlds) {
        if let cfg = node.light {
            var light = LFLight()
            light.kind = cfg.kind.rawValue
            let pos = Vec3(world.c3.x, world.c3.y, world.c3.z)
            let dir = (-Vec3(world.c2.x, world.c2.y, world.c2.z)).normalized
            light.position = (pos.x, pos.y, pos.z)
            light.direction = (dir.x, dir.y, dir.z)
            light.range = cfg.range
            light.color = (cfg.color.x, cfg.color.y, cfg.color.z)
            light.intensity = cfg.intensity
            light.inner_cos = cosf(cfg.innerAngleDegrees * .pi / 180)
            light.outer_cos = cosf(cfg.outerAngleDegrees * .pi / 180)
            light.radius = cfg.radius
            out.append(light)
            if cfg.kind == .directional { hasExplicitDirectional = true }
        }
        if let volume = node.volume {
            hasLampBulb = true
            let localBulb = Vec3(
                (volume.box.min.x + volume.box.max.x) * 0.5,
                volume.box.min.y + 0.08,
                (volume.box.min.z + volume.box.max.z) * 0.5
            )
            let worldBulb = world * Vec4(localBulb.x, localBulb.y, localBulb.z, 1)
            // Warm incandescent bulb subtly tinted by the wax's own colour.
            let r = 0.72 * 1.0 + 0.28 * node.color.x
            let g = 0.72 * 0.72 + 0.28 * node.color.y
            let b = 0.72 * 0.34 + 0.28 * node.color.z
            var bulb = LFLight()
            bulb.kind = LF_LIGHT_POINT
            bulb.position = (worldBulb.x, worldBulb.y, worldBulb.z)
            bulb.direction = (0, 1, 0)
            bulb.range = 7.0
            bulb.color = (r, g, b)
            bulb.intensity = volume.bulbIntensity
            bulb.radius = 0.18
            out.append(bulb)
        }
    }

    if studioLight && !hasExplicitDirectional {
        var key = LFLight()
        key.kind = LF_LIGHT_DIRECTIONAL
        let dir = Vec3(-0.45, -0.85, -0.35).normalized
        key.direction = (dir.x, dir.y, dir.z)
        key.color = (1.0, 0.98, 0.95)
        key.intensity = hasLampBulb ? 1.65 : 2.35
        key.radius = 0.12
        out.append(key)
    }

    // Never pass an empty list in dark Scene mode, or the renderer falls back
    // to its built-in studio directional light.
    if out.isEmpty {
        var zero = LFLight()
        zero.kind = LF_LIGHT_DIRECTIONAL
        zero.direction = (0, -1, 0)
        zero.intensity = 0
        out.append(zero)
    }

    return out
}
