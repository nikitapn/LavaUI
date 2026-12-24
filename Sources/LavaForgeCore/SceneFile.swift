import Foundation

/// Human-readable JSON scene format (`scene.json`).
///
/// Stores the scene hierarchy, transforms, materials, scripts, fluid volume
/// parameters, and camera state, while referencing meshes by `MeshSource`
/// (built-in primitives or relative `.glb`/`.gltf` asset paths) so geometry
/// stays binary and scene diffs stay clean.
public struct SceneDocument: Codable, Equatable, Sendable {
    public struct CameraRecord: Codable, Equatable, Sendable {
        public var target: [Double]
        public var yaw: Float
        public var pitch: Float
        /// Older scenes contain only yaw and pitch. Keep those readable by
        /// older editors, but restore the full quaternion when present.
        public var rotation: [Float]?
        public var distance: Float
        /// OrbitCamera.world
        public var world: Int32?

        public init(_ camera: OrbitCamera) {
            world = camera.world
            target = [camera.preciseTarget.x, camera.preciseTarget.y, camera.preciseTarget.z]
            yaw = camera.yaw
            pitch = camera.pitch
            let q = camera.orientation
            rotation = [q.x, q.y, q.z, q.w]
            distance = camera.distance
        }

        public var orbitCamera: OrbitCamera {
            var camera = OrbitCamera(yaw: yaw, pitch: pitch, distance: distance)
            if let r = rotation, r.count == 4 {
                let q = Quat(x: r[0], y: r[1], z: r[2], w: r[3])
                let norm = r.reduce(Float(0)) { $0 + $1 * $1 }
                if norm.isFinite && norm > 0 {
                    camera.orientation = abs(norm - 1) < 1e-6 ? q : q.normalized
                }
            }
            if target.count == 3 { camera.preciseTarget = SIMD3(target[0], target[1], target[2]) }
            camera.world = world
            return camera
        }
    }

    public struct GlassRecord: Codable, Equatable, Sendable {
        public var ior: Float
        public var thickness: Float

        public init(_ g: Glass) { ior = g.ior; thickness = g.thickness }
        public var glass: Glass { Glass(ior: ior, thickness: thickness) }
    }

    public struct ScriptRecord: Codable, Equatable, Sendable {
        public var name: String
        public var parameters: String

        public init(_ s: ScriptBinding) { name = s.name; parameters = s.parameters }
        public var binding: ScriptBinding { ScriptBinding(name, parameters) }
    }

    public struct FluidRecord: Codable, Equatable, Sendable {
        public var steps: UInt32
        public var heaterPower: Float
        public var glassCooling: Float
        public var roomTemp: Float
        public var buoyancy: Float
        public var crossoverTemp: Float
        public var surfaceTension: Float
        public var hotWaxDrag: Float
        public var viscositySensitivity: Float
        public var liquidDrag: Float
        public var waxHeatDiffusion: Float
        public var cohesion: Float

        public init(_ f: FluidParams) {
            steps = f.steps
            heaterPower = f.heaterPower
            glassCooling = f.glassCooling
            roomTemp = f.roomTemp
            buoyancy = f.buoyancy
            crossoverTemp = f.crossoverTemp
            surfaceTension = f.surfaceTension
            hotWaxDrag = f.hotWaxDrag
            viscositySensitivity = f.viscositySensitivity
            liquidDrag = f.liquidDrag
            waxHeatDiffusion = f.waxHeatDiffusion
            cohesion = f.cohesion
        }

        public var fluidParams: FluidParams {
            FluidParams(
                steps: steps, heaterPower: heaterPower, glassCooling: glassCooling,
                roomTemp: roomTemp, buoyancy: buoyancy, crossoverTemp: crossoverTemp,
                surfaceTension: surfaceTension, hotWaxDrag: hotWaxDrag,
                viscositySensitivity: viscositySensitivity, liquidDrag: liquidDrag,
                waxHeatDiffusion: waxHeatDiffusion, cohesion: cohesion
            )
        }
    }

    public struct VolumeRecord: Codable, Equatable, Sendable {
        public var boxMin: [Float]
        public var boxMax: [Float]
        public var resolution: [Int32]
        public var threshold: Float
        public var fluid: FluidRecord?
        /// "fluid" or "lamp" (`VolumeModel`); a file from before has none,
        /// and was the fluid.
        public var model: VolumeModel?
        public var clips: [LampClip]?
        /// The bulb's intensity; a file from before has none, and had 4.8.
        public var bulbIntensity: Float?

        public init(_ v: MetaballVolume) {
            boxMin = [v.box.min.x, v.box.min.y, v.box.min.z]
            boxMax = [v.box.max.x, v.box.max.y, v.box.max.z]
            resolution = [v.resolution.x, v.resolution.y, v.resolution.z]
            threshold = v.threshold
            fluid = FluidRecord(v.fluid)
            model = v.model
            clips = v.clips.isEmpty ? nil : v.clips
            bulbIntensity = v.bulbIntensity
        }

        public var volume: MetaballVolume {
            let lo = boxMin.count == 3 ? Vec3(boxMin[0], boxMin[1], boxMin[2]) : Vec3(-0.5, 0, -0.5)
            let hi = boxMax.count == 3 ? Vec3(boxMax[0], boxMax[1], boxMax[2]) : Vec3(0.5, 1, 0.5)
            let res = resolution.count == 3
                ? SIMD3<Int32>(resolution[0], resolution[1], resolution[2])
                : SIMD3<Int32>(32, 48, 32)
            return MetaballVolume(
                box: Box(min: lo, max: hi), resolution: res,
                threshold: threshold, fluid: fluid?.fluidParams ?? FluidParams(),
                model: model ?? .fluid, clips: clips ?? [],
                bulbIntensity: bulbIntensity ?? MetaballVolume.defaultBulbIntensity
            )
        }
    }

    public struct NodeRecord: Codable, Equatable, Sendable {
        public var id: Int32
        public var parent: Int32
        public var name: String
        public var position: [Float]
        public var rotation: [Float]
        public var scale: [Float]
        public var mesh: MeshSource?
        public var color: [Float]
        public var checker: Float?
        public var emissive: Float?
        public var metallic: Float?
        public var roughness: Float?
        public var script: ScriptRecord?
        public var glass: GlassRecord?
        public var volume: VolumeRecord?
        public var camera: CameraConfig?
        public var light: LightConfig?
        public var voxel: VoxelConfig?
        public var loose: LooseBody?
        /// Backwards-compatible alias for scenes saved before `voxel` rename.
        public var terrain: VoxelConfig?
    }

    /// A public parameter exposed by a scene to host apps embedding it via `BakedScene`.
    /// Maps a friendly name (e.g. `"heater"`) to an internal target path (e.g. `"fluid.heaterPower"`,
    /// `"Wax.color"`, `"Camera.fov"`).
    public struct ParameterRecord: Codable, Equatable, Sendable {
        public var name: String
        public var target: String
        public var min: Float?
        public var max: Float?

        public init(name: String, target: String, min: Float? = nil, max: Float? = nil) {
            self.name = name
            self.target = target
            self.min = min
            self.max = max
        }
    }

    public var version: Int = 1
    public var camera: CameraRecord?
    /// Optional equirectangular Radiance `.hdr` environment map path (relative
    /// to the scene file, or absolute).
    public var environment: String?
    public var parameters: [ParameterRecord]?
    public var nodes: [NodeRecord]
    public var constructs: [Construct]?
    public var cables: [PowerCable]?
    public var sky: SkySystem?

    public init(
        version: Int = 1,
        camera: CameraRecord? = nil,
        environment: String? = nil,
        parameters: [ParameterRecord]? = nil,
        nodes: [NodeRecord],
        constructs: [Construct]? = nil
    ) {
        self.version = version
        self.camera = camera
        self.environment = environment
        self.parameters = parameters
        self.nodes = nodes
        self.constructs = constructs?.isEmpty == false ? constructs : nil
    }

    public init(
        scene: Scene,
        meshes: MeshLibrary,
        camera: OrbitCamera? = nil,
        environment: String? = nil,
        parameters: [ParameterRecord]? = nil,
        baseDirectory: String? = nil
    ) {
        self.version = 1
        self.camera = camera.map(CameraRecord.init)
        self.environment = environment
        self.parameters = parameters
        self.constructs = scene.constructs.isEmpty ? nil : scene.constructs
        self.cables = scene.cables.isEmpty ? nil : scene.cables
        self.sky = scene.sky
        let prefix: String? = baseDirectory.map { $0.hasSuffix("/") ? $0 : $0 + "/" }
        self.nodes = scene.nodes.map { node in
            let source: MeshSource? = meshes.source(of: node.mesh).map { src in
                switch src {
                case .primitive: return src
                case .asset(let path, let index):
                    if let prefix, path.hasPrefix(prefix) {
                        return .asset(path: String(path.dropFirst(prefix.count)), index: index)
                    }
                    return src
                }
            }
            let t = node.transform
            var voxel = node.voxel
            if let prefix, let path = voxel?.planetFile, path.hasPrefix(prefix) {
                voxel?.planetFile = String(path.dropFirst(prefix.count))
            }
            if let prefix, let path = voxel?.procedural, path.hasPrefix(prefix) {
                voxel?.procedural = String(path.dropFirst(prefix.count))
            }
            return NodeRecord(
                id: node.id, parent: node.parent, name: node.name,
                position: [t.position.x, t.position.y, t.position.z],
                rotation: [t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w],
                scale: [t.scale.x, t.scale.y, t.scale.z],
                mesh: source,
                color: [node.color.x, node.color.y, node.color.z, node.color.w],
                checker: node.checker != 0 ? node.checker : nil,
                emissive: node.emissive != 0 ? node.emissive : nil,
                metallic: node.metallic != 0 ? node.metallic : nil,
                roughness: abs(node.roughness - 0.45) > 1e-4 ? node.roughness : nil,
                script: node.script.map(ScriptRecord.init),
                glass: node.glass.map(GlassRecord.init),
                volume: node.volume.map(VolumeRecord.init),
                camera: node.camera,
                light: node.light,
                voxel: voxel,
                loose: node.loose
            )
        }
    }

    public func encodeJSON() throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        return try encoder.encode(self)
    }

    public static func decodeJSON(_ data: Data) throws -> SceneDocument {
        try JSONDecoder().decode(SceneDocument.self, from: data)
    }

    /// Reconstructs a `Scene`, calling `resolveMesh` for each node's `MeshSource`.
    public func buildScene(resolveMesh: (MeshSource) throws -> Int32?) throws -> Scene {
        var scene = Scene()
        for record in nodes {
            let pos = record.position.count == 3
                ? Vec3(record.position[0], record.position[1], record.position[2]) : .zero
            let rot: Quat
            if record.rotation.count == 4 {
                rot = Quat(x: record.rotation[0], y: record.rotation[1],
                           z: record.rotation[2], w: record.rotation[3]).normalized
            } else if record.rotation.count == 3 {
                rot = .eulerZXY(Vec3(record.rotation[0], record.rotation[1], record.rotation[2]))
            } else {
                rot = .identity
            }
            let scl = record.scale.count == 3
                ? Vec3(record.scale[0], record.scale[1], record.scale[2]) : .one
            let col = record.color.count == 4
                ? Vec4(record.color[0], record.color[1], record.color[2], record.color[3])
                : Vec4(0.8, 0.8, 0.8, 1)
            let meshID = try record.mesh.flatMap { try resolveMesh($0) } ?? -1
            let node = SceneNode(
                id: record.id,
                name: record.name,
                parent: record.parent,
                transform: Transform(position: pos, rotation: rot, scale: scl),
                mesh: meshID,
                color: col,
                checker: record.checker ?? 0,
                emissive: record.emissive ?? 0,
                metallic: record.metallic ?? 0,
                roughness: record.roughness ?? 0.45,
                script: record.script?.binding,
                volume: record.volume?.volume,
                glass: record.glass?.glass,
                camera: record.camera,
                light: record.light,
                voxel: record.voxel ?? record.terrain,
                loose: record.loose
            )
            scene.adopt(node)
        }
        for construct in constructs ?? [] {
            scene.adoptConstruct(construct)
        }
        scene.cables = cables ?? []
        scene.pruneCables()
        scene.sky = sky
        return scene
    }
}
