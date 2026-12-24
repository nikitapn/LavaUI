import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore

/// Ordered outbox for the headless `ScenePlayer` talking to a host app's `ScenePlayerViewport`.
final class PlayerOutbox: @unchecked Sendable {
    private let queue = DispatchQueue(label: "lava-scene-player-outbox")
    private let viewport: ScenePlayerViewport

    init(viewport: ScenePlayerViewport) {
        self.viewport = viewport
    }

    func send(
        _ what: String,
        _ call: @escaping @Sendable (ScenePlayerViewport) async throws -> Void,
        then: (@Sendable () -> Void)? = nil
    ) {
        let viewport = viewport
        queue.async {
            do {
                try forgeBlocking { try await call(viewport) }
            } catch {
                log("\(what) failed: \(error)")
            }
            then?()
        }
    }

    func sendAndWait(
        _ what: String,
        _ call: @escaping @Sendable (ScenePlayerViewport) async throws -> Void
    ) throws {
        let viewport = viewport
        try queue.sync {
            try forgeBlocking { try await call(viewport) }
        }
    }
}

/// Headless Vulkan scene runner for `BakedScene` (`LavaForgeEngine --play --viewport <ref>`).
///
/// Loads a `scene.json` (and its `.glb` assets), binds a named `Camera` node,
/// exposes realtime parameter updates & triggers via `SceneParameterBinder`,
/// and presents zero-copy fenced dma-buf frames to the host app.
final class PlayerEngine: @unchecked Sendable {
    let loop: EngineLoop
    var outbox: PlayerOutbox?

    private var renderer: OpaquePointer?
    private var scene = Scene()
    private var binder = SceneParameterBinder()
    private var meshes = MeshLibrary()
    private var meshHandles: [Int32: UInt32] = [:]
    private var assetMeshes: [String: [Int32?]] = [:]
    private let textures = TextureCache()
    private var volumeHandles: [Int32: (handle: UInt32, resolution: SIMD3<Int32>)] = [:]
    /// Each `lamp` volume's wax, by node; stepped once a frame.
    private var lampModels: [Int32: LavaLampModel] = [:]
    private let cubeMesh: Int32
    private let crateMesh: Int32
    private let shipMesh: Int32
    private let sphereMesh: Int32
    private let planeMesh: Int32

    private var cameraNodeId: Int32 = -1
    private var fallbackCamera = OrbitCamera()

    private var generation: UInt32 = 0
    private var width: UInt32 = 0
    private var height: UInt32 = 0
    private var free: Set<UInt32> = []
    private var lastDrawn: UInt32 = bufferCount - 1

    var paused = false
    var maxFps: UInt32 = 60
    private var pendingSimDt: Float = 0
    private var pendingVolumeReset = false
    private var dirty = true

    /// Temporary thermal flare pulse triggered by host events (e.g. wrong password).
    private var flareTimer: Float = 0

    init(loop: EngineLoop) {
        self.loop = loop
        cubeMesh = meshes.add("Cube", bounds: MeshData.cube.bounds!, source: .primitive(.cube))
        sphereMesh = meshes.add("Sphere", bounds: MeshData.sphere.bounds!, source: .primitive(.sphere))
        planeMesh = meshes.add("Plane", bounds: MeshData.plane.bounds!, source: .primitive(.plane))
        crateMesh = meshes.add("Crate", bounds: MeshData.crate.bounds!, source: .primitive(.crate))
        shipMesh = meshes.add("Ship", bounds: ShipModel.paint.bounds!, source: .primitive(.ship))
    }

    func start(
        renderNode node: String,
        modifiers: [UInt64],
        scenePath: String,
        cameraName: String,
        width requestedW: UInt32,
        height requestedH: UInt32
    ) throws {
        if renderer == nil {
            var error = [CChar](repeating: 0, count: 512)
            renderer = modifiers.withUnsafeBufferPointer { mods in
                lf_renderer_create(node, mods.baseAddress, mods.count, &error, error.count)
            }
            guard let renderer else {
                throw EngineFailure(message: "Could not start renderer: \(cText(error))")
            }
            loop.setExtraPollFd(lf_renderer_shader_watch_fd(renderer))
            try upload(MeshData.cube, as: cubeMesh, name: "Cube")
            try upload(MeshData.sphere, as: sphereMesh, name: "Sphere")
            try upload(MeshData.plane, as: planeMesh, name: "Plane")
            try upload(MeshData.crate, as: crateMesh, name: "Crate")
            try upload(ShipModel.paint, as: shipMesh, name: "Ship")
        }

        let url = URL(fileURLWithPath: scenePath).standardizedFileURL
        let baseDir = url.deletingLastPathComponent()
        let doc: SceneDocument
        do {
            let data = try Data(contentsOf: url)
            doc = try SceneDocument.decodeJSON(data)
        } catch {
            throw EngineFailure(message: "Could not load \(url.lastPathComponent): \(error)")
        }

        scene = try doc.buildScene { source in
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
                        if let bounds = mesh.data.bounds {
                            let id = meshes.add(mesh.name, bounds: bounds, source: .asset(path: key, index: i))
                            try upload(mesh.data, as: id, name: mesh.name)
                            uploaded.append(id)
                        } else {
                            uploaded.append(nil)
                        }
                    }
                    if let renderer {
                        textures.register(model: model, assetKey: key, meshIDs: uploaded,
                                          renderer: renderer, log: log)
                    }
                    assetMeshes[key] = uploaded
                    ids = uploaded
                }
                return index >= 0 && index < ids.count ? ids[index] : nil
            }
        }

        binder = SceneParameterBinder(parameters: doc.parameters ?? [])
        if let renderer {
            textures.setEnvironment(path: doc.environment, baseURL: url.deletingLastPathComponent(),
                                    renderer: renderer, log: log)
        }
        if let cam = doc.camera { fallbackCamera = cam.orbitCamera }

        if !cameraName.isEmpty,
           let matched = scene.nodes.first(where: { $0.camera != nil && $0.name == cameraName }) {
            cameraNodeId = matched.id
        } else if let firstCam = scene.nodes.first(where: { $0.camera != nil }) {
            cameraNodeId = firstCam.id
        } else {
            cameraNodeId = -1
        }

        let authoredCam = cameraNodeId >= 0 ? scene[cameraNodeId]?.camera : nil
        let targetW = requestedW > 0 ? requestedW : (authoredCam?.width ?? 420)
        let targetH = requestedH > 0 ? requestedH : (authoredCam?.height ?? 760)
        try resize(width: targetW, height: targetH)
        pendingVolumeReset = true
        dirty = true
    }

    func resize(width w: UInt32, height h: UInt32) throws {
        guard let renderer, let outbox else {
            throw EngineFailure(message: "Resize before Start")
        }
        let clampedW = min(max(w, 32), 3840)
        let clampedH = min(max(h, 32), 2160)
        if clampedW == width && clampedH == height && generation > 0 { return }

        var infos = [LFBufferInfo](repeating: LFBufferInfo(), count: Int(bufferCount))
        var error = [CChar](repeating: 0, count: 512)
        guard lf_renderer_allocate_target(renderer, 0, clampedW, clampedH, bufferCount, &infos, &error, error.count) == 0 else {
            throw EngineFailure(message: "Could not allocate \(clampedW)×\(clampedH) frames: \(cText(error))")
        }
        generation += 1
        width = clampedW
        height = clampedH
        free = Set(0..<bufferCount)
        lastDrawn = bufferCount - 1
        dirty = true

        let gen = generation
        let count = bufferCount
        defer { for info in infos { close(info.fd) } }
        for (slot, info) in infos.enumerated() {
            let layout = ForgeBufferLayout(
                width: info.width, height: info.height, fourcc: info.fourcc,
                modifier: info.modifier, planeOffset: info.offset, stride: info.stride
            )
            let fd = info.fd
            try outbox.sendAndWait("AttachBuffer") {
                try await $0.attachBuffer(
                    generation: gen, slot: UInt32(slot), count: count,
                    dmabuf: fd, layout: layout
                )
            }
        }
    }

    func setFloat(name: String, value: Float) {
        binder.setFloat(name, value: value, in: &scene)
        dirty = true
    }

    func setVec4(name: String, _ value: Vec4) {
        binder.setVec4(name, value, in: &scene)
        dirty = true
    }

    func setBool(name: String, _ value: Bool) {
        binder.setBool(name, value, in: &scene)
        dirty = true
    }

    func trigger(name: String) {
        switch name.lowercased() {
        case "flare", "pulse", "shake":
            flareTimer = 1.6
            dirty = true
        case "reset":
            pendingVolumeReset = true
            dirty = true
        default:
            break
        }
    }

    func setPaused(_ paused: Bool) {
        self.paused = paused
        if !paused { dirty = true }
    }

    func setMaxFps(_ fps: UInt32) {
        self.maxFps = fps == 0 ? 60 : min(fps, 120)
    }

    func pointer(x: Float, y: Float, kind: UInt8) {
        // Clicking/tapping the embedded scene gives a subtle pulse.
        if kind == 1 {
            flareTimer = max(flareTimer, 0.9)
            dirty = true
        }
    }

    func tick(delta: Double) {
        guard !paused, let renderer, outbox != nil, width > 0, height > 0 else { return }
        if lf_renderer_poll_shaders(renderer) > 0 {
            dirty = true
        }
        let dt = Float(delta)
        pendingSimDt = min(pendingSimDt + dt, 0.05)
        if flareTimer > 0 {
            flareTimer = max(0, flareTimer - dt)
        }
        let hasVolume = scene.nodes.contains { $0.volume != nil }
        if hasVolume || flareTimer > 0 { dirty = true }
        guard dirty, let slot = nextBuffer() else { return }
        draw(renderer, into: slot)
        dirty = false
    }

    private func nextBuffer() -> UInt32? {
        for step in 1...bufferCount {
            let candidate = (lastDrawn + step) % bufferCount
            if free.contains(candidate) { return candidate }
        }
        return nil
    }

    private func upload(_ data: MeshData, as id: Int32, name: String) throws {
        guard let renderer else { return }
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
                lf_renderer_create_mesh(
                    renderer, v.baseAddress, UInt32(v.count), i.baseAddress, UInt32(i.count),
                    &error, error.count
                )
            }
        }
        guard handle != 0 else {
            throw EngineFailure(message: "Mesh \(name) could not be uploaded: \(cText(error))")
        }
        meshHandles[id] = handle
    }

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

    private func draw(_ renderer: OpaquePointer, into slot: UInt32) {
        let worlds = scene.worldMatrices()
        var cam = LFCamera()
        let aspect = Float(width) / Float(max(height, 1))
        if cameraNodeId >= 0,
           let camIdx = scene.index(of: cameraNodeId),
           var camConfig = scene.nodes[camIdx].camera {
            camConfig.width = width
            camConfig.height = height
            let camWorld = worlds[camIdx]
            let vp = camConfig.projection * CameraConfig.viewMatrix(world: camWorld)
            copy(vp.floats, into: &cam.view_proj)
            if camConfig.transparent {
                copy([0.0, 0.0, 0.0, 0.0], into: &cam.clear)
            } else {
                copy([0.012, 0.012, 0.016, 1.0], into: &cam.clear)
            }
            copy([camWorld.c3.x, camWorld.c3.y, camWorld.c3.z, 0.04], into: &cam.eye)
        } else {
            let vp = fallbackCamera.projection(aspect: aspect) * fallbackCamera.view
            copy(vp.floats, into: &cam.view_proj)
            copy([0.0, 0.0, 0.0, 0.0], into: &cam.clear)
            let eye = fallbackCamera.eye
            copy([eye.x, eye.y, eye.z, 0.04], into: &cam.eye)
        }

        let flare = min(1.0, flareTimer / 1.6)
        let simDt = pendingSimDt
        let resetVolumes = pendingVolumeReset
        pendingSimDt = 0
        pendingVolumeReset = false

        var instances: [LFInstance] = []
        var volumes: [LFVolume] = []
        var blobs: [LFBlob] = []
        var blobRanges: [Range<Int>] = []
        for (node, world) in zip(scene.nodes, worlds) {
            if let volume = node.volume {
                guard let handle = volumeHandle(for: node.id, volume, renderer) else { continue }
                var v = LFVolume()
                v.volume = handle
                copy(world.floats, into: &v.model)
                let tintR = min(1.0, node.color.x + flare * 0.25)
                let tintG = max(0.0, node.color.y - flare * 0.18)
                let tintB = max(0.0, node.color.z - flare * 0.10)
                copy([tintR, tintG, tintB, node.color.w], into: &v.color)
                v.emissive = node.emissive + flare * 0.45
                v.selected = 0
                copy([volume.box.min.x, volume.box.min.y, volume.box.min.z], into: &v.box_min)
                copy([volume.box.max.x, volume.box.max.y, volume.box.max.z], into: &v.box_max)
                v.threshold = volume.threshold
                v.dt = simDt
                v.reset = resetVolumes ? 1 : 0
                let f = volume.fluid
                v.fluid = LFFluidParams(
                    steps: f.steps,
                    heater_power: f.heaterPower + flare * 0.22,
                    glass_cooling: f.glassCooling,
                    room_temp: f.roomTemp,
                    buoyancy: f.buoyancy + flare * 0.25,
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
                    if lamp == nil || lamp!.box != volume.box || lamp!.clips != volume.clips {
                        lamp = LavaLampModel(box: volume.box, crossover: f.crossoverTemp, clips: volume.clips)
                    }
                    var stepped = f
                    stepped.heaterPower += flare * 0.6
                    lamp!.step(simDt, stepped)
                    lampModels[node.id] = lamp
                    blobs += lamp!.bones.prefix(Int(LF_MAX_BLOBS)).map { LFBlob(volume, $0) }
                }
                blobRanges.append(first..<blobs.count)
                volumes.append(v)
                continue
            }
            guard node.mesh >= 0, let handle = meshHandles[node.mesh] else { continue }
            var instance = LFInstance()
            copy(world.floats, into: &instance.model)
            copy([node.color.x, node.color.y, node.color.z, node.color.w], into: &instance.color)
            instance.mesh = handle
            instance.checker = node.checker
            instance.selected = 0
            instance.cube_edges = 0
            instance.emissive = node.emissive
            instance.metallic = node.metallic
            instance.roughness = node.roughness
            if let glass = node.glass {
                instance.glass = 1
                instance.ior = glass.ior
                instance.thickness = glass.thickness
            }
            instance.material = textures.materialHandle(for: node, renderer: renderer)
            instances.append(instance)
        }

        let lights = collectSceneLights(scene: scene, worlds: worlds, studioLight: false)
        lights.withUnsafeBufferPointer { buf in
            lf_renderer_set_lights(renderer, buf.baseAddress, UInt32(buf.count))
        }
        let fence = blobs.withUnsafeBufferPointer { blobBuffer in
            for (i, range) in blobRanges.enumerated() where !range.isEmpty {
                volumes[i].blobs = blobBuffer.baseAddress.map { UnsafePointer($0 + range.lowerBound) }
                volumes[i].blob_count = UInt32(range.count)
            }
            return instances.withUnsafeBufferPointer { inst in
                volumes.withUnsafeBufferPointer { vols in
                    lf_renderer_draw_target(
                        renderer, 0, slot, &cam, inst.baseAddress, UInt32(inst.count),
                        vols.baseAddress, UInt32(vols.count), 1,
                        nil, 0, 0, nil, 0
                    )
                }
            }
        }
        guard fence != -2, let outbox else {
            log("player frame could not be drawn")
            return
        }
        lastDrawn = slot
        free.remove(slot)
        let gen = generation
        let released: @Sendable () -> Void = { [loop] in
            loop.post { [self] in
                if gen == self.generation { free.insert(slot) }
            }
        }
        if fence >= 0 {
            outbox.send("Present", { try await $0.present(generation: gen, slot: slot, done: fence) },
                        then: { close(fence); released() })
        } else {
            outbox.send("PresentFinished", { try await $0.presentFinished(generation: gen, slot: slot) },
                        then: released)
        }
    }
}
