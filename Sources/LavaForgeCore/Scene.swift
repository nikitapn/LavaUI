#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

@_exported import LavaForgeMath

/// What a node is, as the scene tree shows it.
public enum Shape: UInt8, Sendable {
    /// Draws nothing; holds children.
    case group = 0
    /// Draws a mesh.
    case mesh = 1
    /// Draws the surface its children make together: a `MetaballVolume`.
    case volume = 2
    /// A scene camera with configurable render dimensions and FOV.
    case camera = 3
    /// A scene light (directional, point, or spot).
    case light = 4
    /// A Cubical Marching Squares (CMS) voxel / CSG object.
    case voxel = 5
}

/// Configurable CMS voxel / CSG shape attached to a `SceneNode`.
/// A point on a voxel node that gives a steady flow of water: where a river
/// starts. Needs hybrid water (docs/forge-water-v2.md).
public struct WaterSpring: Equatable, Codable, Sendable {
    /// m³/s.
    public static let flowRange: ClosedRange<Float> = 0.1...200
    public static let defaultFlow: Float = 2

    /// In the node's space.
    public var x: Float
    public var y: Float
    public var z: Float
    public var flow: Float

    public init(x: Float, y: Float, z: Float, flow: Float) {
        self.x = x
        self.y = y
        self.z = z
        self.flow = Self.clamped(flow)
    }

    public static func clamped(_ flow: Float) -> Float {
        flow.isFinite ? min(max(flow, flowRange.lowerBound), flowRange.upperBound) : defaultFlow
    }

    var isFinite: Bool { x.isFinite && y.isFinite && z.isFinite && flow.isFinite }
}

public struct VoxelConfig: Equatable, Codable, Sendable {
    /// Seed 9 is LF_CMS_SCENE_PLANET. Its mean radius is 10 km at this extent.
    public static let planet = VoxelConfig(seed: 9, extent: 16_384, brickDepth: 13)
    /// Seed 10, LF_CMS_SCENE_MOON: a small round world of craters and dust.
    public static let moon = VoxelConfig(seed: 10, extent: 2560, brickDepth: 10, gravity: 1.62)
    public var isMoon: Bool { seed == Self.moon.seed }
    /// Round, and to be walked on all around: a moon as well.
    public var isPlanet: Bool { seed == Self.planet.seed || isMoon }
    /// What one made from its seed measures, m; a baked one has its own.
    public var seedRadius: Double { Double(extent) * 0.6103515625 }

    public static let planetPixelError: Float = 32

    /// Seed shape (LFCmsScene).
    public var seed: UInt32
    /// Half-size of the cubic voxel domain in local units.
    public var extent: Float
    /// Octree brick depth (`8 << brickDepth` cells/side: 2 = 32³ … 5 = 256³, 6 = 512³).
    public var brickDepth: Int32
    /// Optional `.cms` edit overlay (relative to `scene.json`) preserving
    /// sculpted CSG edits across saves. It is bound to the seed or external
    /// sources, extent and depth, and fails to load against any others.
    public var file: String?
    /// The committed water directory ends at this byte in the append-only file.
    public var waterFile: String?
    public var waterEnd: UInt64?
    /// Streamed elevation pyramid. Kept independent of the optional recipe.
    public var planetFile: String?
    /// Immutable planet recipe. Paths in scene files are relative to scene.json.
    public var procedural: String?
    /// A planet's ocean: the sea surface's height above the planet's datum
    /// radius, or nil for no ocean. Only drawing reads it, so changing it
    /// never regenerates the volume (see `sameVolume`).
    public var seaLevel: Float?
    /// How hard the planet pulls at its surface, m/s², or nil for Earth's.
    /// Nothing about the ground hangs on it.
    public var gravity: Float?
    public static let earthGravity: Float = 9.81
    public static let gravityRange: ClosedRange<Float> = 0.5...30
    public var surfaceGravity: Float { gravity ?? Self.earthGravity }
    /// Its springs, in the order they were placed. Like the sea level, they
    /// never regenerate the volume. Saved only when there are any.
    public var springs: [WaterSpring] {
        get { springList ?? [] }
        set { springList = newValue.isEmpty ? nil : newValue }
    }
    private var springList: [WaterSpring]?

    /// Whether two configurations generate the same volume: everything but
    /// what is only drawn over it or flows on it.
    public func sameVolume(as other: VoxelConfig) -> Bool {
        var a = self, b = other
        a.seaLevel = nil
        b.seaLevel = nil
        a.gravity = nil
        b.gravity = nil
        a.springs = []
        b.springs = []
        return a == b
    }

    public var hasExternalSource: Bool { planetFile != nil || procedural != nil }

    private enum CodingKeys: String, CodingKey {
        case seed, extent, brickDepth, file, procedural, seaLevel, gravity, waterFile, waterEnd
        case planetFile = "planet"
        case springList = "springs"
    }

    public init(
        seed: UInt32 = 7,
        extent: Float = 32.0,
        brickDepth: Int32 = 3,
        file: String? = nil,
        planetFile: String? = nil,
        procedural: String? = nil,
        seaLevel: Float? = nil,
        gravity: Float? = nil,
        springs: [WaterSpring] = []
    ) {
        self.seed = planetFile == nil && procedural == nil ? seed : Self.planet.seed
        self.extent = extent
        self.brickDepth = brickDepth
        self.file = file
        self.planetFile = planetFile
        self.procedural = procedural
        self.seaLevel = seaLevel
        self.gravity = gravity
        self.springs = springs
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        extent = try c.decode(Float.self, forKey: .extent)
        brickDepth = try c.decode(Int32.self, forKey: .brickDepth)
        file = try c.decodeIfPresent(String.self, forKey: .file)
        waterFile = try c.decodeIfPresent(String.self, forKey: .waterFile)
        waterEnd = try c.decodeIfPresent(UInt64.self, forKey: .waterEnd)
        if waterFile != nil || waterEnd != nil {
            guard let waterFile, !waterFile.isEmpty, !waterFile.utf8.contains(0),
                  let waterEnd, waterEnd > 0, let file, !file.isEmpty, !file.utf8.contains(0) else {
                throw DecodingError.dataCorruptedError(forKey: .waterFile, in: c,
                    debugDescription: "Water requires an edit snapshot, water file and committed offset")
            }
        }
        procedural = try c.decodeIfPresent(String.self, forKey: .procedural)
        planetFile = try c.decodeIfPresent(String.self, forKey: .planetFile)
        seaLevel = try c.decodeIfPresent(Float.self, forKey: .seaLevel)
        if let seaLevel, !seaLevel.isFinite {
            throw DecodingError.dataCorruptedError(forKey: .seaLevel, in: c,
                debugDescription: "Sea level must be finite")
        }
        gravity = try c.decodeIfPresent(Float.self, forKey: .gravity)
        if let gravity, !Self.gravityRange.contains(gravity) {
            throw DecodingError.dataCorruptedError(forKey: .gravity, in: c,
                debugDescription: "A planet's gravity must be within \(Self.gravityRange) m/s²")
        }
        let saved = try c.decodeIfPresent([WaterSpring].self, forKey: .springList) ?? []
        springList = saved.isEmpty ? nil : saved
        guard saved.allSatisfy(\.isFinite) else {
            throw DecodingError.dataCorruptedError(forKey: .springList, in: c,
                debugDescription: "Springs must be finite")
        }
        if planetFile != nil || procedural != nil {
            // External sources use the planet camera, gravity and sparse cut.
            seed = try c.decodeIfPresent(UInt32.self, forKey: .seed) ?? Self.planet.seed
            let paths = [planetFile, procedural].compactMap { $0 }
            guard seed == Self.planet.seed, paths.allSatisfy({ !$0.isEmpty && !$0.utf8.contains(0) }),
                  extent > 0, extent.isFinite, (0...59).contains(brickDepth) else {
                throw DecodingError.dataCorruptedError(forKey: planetFile == nil ? .procedural : .planetFile, in: c,
                    debugDescription: "Invalid planet path, seed or domain")
            }
        } else {
            seed = try c.decode(UInt32.self, forKey: .seed)
        }
    }
}

/// Configurable camera attached to a `SceneNode`: defines its own render
/// target dimensions, vertical FOV, clip planes, and optional transparent
/// background (for embedding into overlays or a lock screen).
public struct CameraConfig: Equatable, Codable, Sendable {
    public var fovDegrees: Float
    public var near: Float
    public var far: Float
    public var width: UInt32
    public var height: UInt32
    public var transparent: Bool

    public init(
        fovDegrees: Float = 45, near: Float = 0.1, far: Float = 200,
        width: UInt32 = 420, height: UInt32 = 760, transparent: Bool = false
    ) {
        self.fovDegrees = fovDegrees
        self.near = near
        self.far = far
        self.width = width
        self.height = height
        self.transparent = transparent
    }

    public var aspect: Float { Float(max(width, 1)) / Float(max(height, 1)) }

    public var projection: Mat4 {
        Mat4.perspective(
            fovY: min(max(fovDegrees, 10), 140) * .pi / 180,
            aspect: max(aspect, 0.01),
            near: max(near, 0.01),
            far: max(far, near + 0.1)
        )
    }

    /// View matrix for a camera node at `world`: sits at `world.c3`, looks
    /// down local `-Z`, with local `+Y` as up.
    public static func viewMatrix(world: Mat4) -> Mat4 {
        let eye = Vec3(world.c3.x, world.c3.y, world.c3.z)
        let forward = (-Vec3(world.c2.x, world.c2.y, world.c2.z)).normalized
        let up = Vec3(world.c1.x, world.c1.y, world.c1.z).normalized
        return Mat4.lookAt(eye: .zero, target: forward, up: up) * Mat4.translation(-eye)
    }
}

/// A scene light component attached to a `SceneNode`.
public struct LightConfig: Equatable, Codable, Sendable {
    public enum Kind: UInt32, Codable, Sendable {
        case directional = 0
        case point = 1
        case spot = 2
    }

    public var kind: Kind
    /// sRGB colour.
    public var color: Vec3
    /// Linear HDR intensity multiplier.
    public var intensity: Float
    /// Falloff range in world units (0 = infinite inverse-square).
    public var range: Float
    /// Emitter radius in world units (softens specular highlights & near-field).
    public var radius: Float
    /// Spot cone inner/outer half-angles in degrees.
    public var innerAngleDegrees: Float
    public var outerAngleDegrees: Float

    public init(
        kind: Kind = .point,
        color: Vec3 = Vec3(1.0, 0.82, 0.55),
        intensity: Float = 4.0,
        range: Float = 8.0,
        radius: Float = 0.15,
        innerAngleDegrees: Float = 20,
        outerAngleDegrees: Float = 35
    ) {
        self.kind = kind
        self.color = color
        self.intensity = intensity
        self.range = range
        self.radius = radius
        self.innerAngleDegrees = innerAngleDegrees
        self.outerAngleDegrees = outerAngleDegrees
    }
}

/// A see-through, refracting material: what is behind it is seen bent and
/// tinted by the node's colour, with a reflection at grazing angles.
public struct Glass: Equatable, Sendable {
    /// Index of refraction: 1.33 water, 1.5 glass.
    public var ior: Float
    /// How far, in the node's own units, light travels through it before it
    /// comes out: how strongly it bends what is behind.
    public var thickness: Float

    public init(ior: Float = 1.5, thickness: Float = 0.5) {
        self.ior = ior
        self.thickness = thickness
    }
}

/// A surface made on the GPU, every frame, from the node's children.
///
/// Each child is a blob: its position is the centre, half its x scale the
/// radius — the unit-diameter convention the cube has — both in this node's
/// space. Their fields add, and the surface is where the sum crosses
/// `threshold`, so blobs that come near each other merge and pull apart
/// again. It is extracted over `box`, a grid of `resolution` cells, and is
/// closed at the box's walls.
/// Tunable physics parameters for the GPU FLIP/PIC lava-lamp fluid simulation.
public struct FluidParams: Equatable, Sendable {
    /// Simulation substeps per frame (1…8).
    public var steps: UInt32
    /// Bottom heating coil strength.
    public var heaterPower: Float
    /// Top cap / glass wall cooling rate.
    public var glassCooling: Float
    /// Ambient room temperature (0…0.5) that cooling pulls toward.
    public var roomTemp: Float
    /// Thermal buoyancy strength (g · Δβ).
    public var buoyancy: Float
    /// Neutral buoyancy crossover temperature T* (0.2…0.8).
    public var crossoverTemp: Float
    /// Continuum Surface Force surface tension σ.
    public var surfaceTension: Float
    /// Drag/damping on hot wax.
    public var hotWaxDrag: Float
    /// How strongly wax thickens as it cools: drag · exp(sensitivity · (1 − T)).
    public var viscositySensitivity: Float
    /// Drag/damping on the surrounding clear liquid.
    public var liquidDrag: Float
    /// Heat diffusion rate between adjacent wax cells.
    public var waxHeatDiffusion: Float
    /// Interface immiscibility cohesion (keeps wisps pulled into round blobs).
    public var cohesion: Float

    public init(
        steps: UInt32 = 2,
        heaterPower: Float = 0.85,
        glassCooling: Float = 0.95,
        roomTemp: Float = 0.10,
        buoyancy: Float = 3.2,
        crossoverTemp: Float = 0.48,
        surfaceTension: Float = 0.55,
        hotWaxDrag: Float = 0.65,
        viscositySensitivity: Float = 2.0,
        liquidDrag: Float = 1.1,
        waxHeatDiffusion: Float = 0.05,
        cohesion: Float = 0.45
    ) {
        self.steps = steps
        self.heaterPower = heaterPower
        self.glassCooling = glassCooling
        self.roomTemp = roomTemp
        self.buoyancy = buoyancy
        self.crossoverTemp = crossoverTemp
        self.surfaceTension = surfaceTension
        self.hotWaxDrag = hotWaxDrag
        self.viscositySensitivity = viscositySensitivity
        self.liquidDrag = liquidDrag
        self.waxHeatDiffusion = waxHeatDiffusion
        self.cohesion = cohesion
    }
}

/// What makes a volume's wax move.
public enum VolumeModel: String, Codable, Equatable, Sendable {
    /// The GPU fluid simulation (shaders/fluid_*): wax as particles in a
    /// liquid on a grid.
    case fluid
    /// `LavaLampModel`: the pool, plumes and blobs a lamp is seen to have,
    /// stepped on the CPU and drawn as metaballs. Real time at any size.
    case lamp
}

public struct MetaballVolume: Equatable, Sendable {
    public var box: Box
    public var resolution: SIMD3<Int32>
    /// 0…1. Lower makes blobs reach further towards each other.
    public var threshold: Float
    public var fluid: FluidParams
    public var model: VolumeModel
    /// The `lamp` model's scenarios (LampClip.swift); none, and it plays
    /// its built-in plume.
    public var clips: [LampClip]
    /// The bulb under the wax: the point light the engine puts at the bottom
    /// of the box, and what the wax's own glow scales with.
    public var bulbIntensity: Float

    /// The bulb the wax's look was tuned under.
    public static let defaultBulbIntensity: Float = 4.8

    public init(
        box: Box, resolution: SIMD3<Int32>, threshold: Float = 0.25,
        fluid: FluidParams = FluidParams(), model: VolumeModel = .fluid,
        clips: [LampClip] = [], bulbIntensity: Float = MetaballVolume.defaultBulbIntensity
    ) {
        self.box = box
        self.resolution = resolution
        self.threshold = threshold
        self.fluid = fluid
        self.model = model
        self.clips = clips
        self.bulbIntensity = bulbIntensity
    }

    /// How far a blob's field reaches, for a blob whose surface on its own
    /// is at `radius`. The kernel is (1 − d²/R²)³ inside R, so alone it
    /// crosses `threshold` at d = R·√(1 − threshold^⅓).
    public func reach(ofRadius radius: Float) -> Float {
        radius / max(sqrtf(1 - powf(min(max(threshold, 0.001), 0.999), 1.0 / 3.0)), 0.01)
    }
}

/// Which script runs on a node, and how it is configured.
///
/// By name, never by type: the scripts are the project's, built into a
/// library the engine loads and reloads, and a scene must still open when the
/// library is missing, stale or broken. `parameters` is the text the script
/// parses (`axis = 0 1 0; speed = 0.5`, see `LavaForgeScript.Parameters`).
public struct ScriptBinding: Equatable, Sendable {
    public var name: String
    public var parameters: String

    public init(_ name: String, _ parameters: String = "") {
        self.name = name
        self.parameters = parameters
    }
}

/// Something that falls, is pushed and carried about, and floats.
public struct LooseBody: Codable, Equatable, Sendable {
    /// kg/m3: under 1000 it floats.
    public var density: Float
    public static let densities: ClosedRange<Float> = 20...12000

    /// Light wood and air: a 0.6 m crate of it is 54 kg.
    public init(density: Float = 250) { self.density = density }
}

public struct SceneNode: Equatable, Sendable {
    public var id: Int32
    public var name: String
    /// -1 for a node at the root.
    public var parent: Int32
    public var transform: Transform
    /// A `MeshLibrary` id; -1 for a group, which draws nothing.
    public var mesh: Int32
    /// sRGB, like every colour in Lava.
    public var color: Vec4
    /// Squares per side on the top face; 0 for none.
    public var checker: Float
    /// 0…1: how much of the colour shows regardless of light — wax with a
    /// lamp under it.
    public var emissive: Float
    /// PBR metallic (0 = dielectric, 1 = metal) and perceptual roughness (0.04…1).
    public var metallic: Float
    public var roughness: Float
    public var script: ScriptBinding?
    public var volume: MetaballVolume?
    /// Drawn as glass rather than lit paint. A mesh's own; a volume ignores it.
    public var glass: Glass?
    /// Camera component: renders the scene from this node's pose at its own resolution.
    public var camera: CameraConfig?
    /// Optional scene light emitted from this node's world pose.
    public var light: LightConfig?
    /// Optional CMS voxel / CSG sculptable object.
    public var voxel: VoxelConfig?
    /// Moves by itself, with what hangs on it. Nil for what stays put.
    public var loose: LooseBody?

    public var shape: Shape {
        if camera != nil { return .camera }
        if light != nil { return .light }
        if voxel != nil { return .voxel }
        if volume != nil { return .volume }
        return mesh < 0 ? .group : .mesh
    }

    public init(
        id: Int32, name: String, parent: Int32 = -1, transform: Transform = Transform(),
        mesh: Int32 = -1, color: Vec4 = Vec4(0.8, 0.8, 0.8, 1), checker: Float = 0,
        emissive: Float = 0, metallic: Float = 0, roughness: Float = 0.45,
        script: ScriptBinding? = nil, volume: MetaballVolume? = nil,
        glass: Glass? = nil, camera: CameraConfig? = nil, light: LightConfig? = nil,
        voxel: VoxelConfig? = nil, loose: LooseBody? = nil
    ) {
        self.loose = loose
        self.id = id
        self.name = name
        self.parent = parent
        self.transform = transform
        self.mesh = mesh
        self.color = color
        self.checker = checker
        self.emissive = emissive
        self.metallic = metallic
        self.roughness = roughness
        self.script = script
        self.volume = volume
        self.glass = glass
        self.camera = camera
        self.light = light
        self.voxel = voxel
    }
}

/// The engine's scene: a flat list of nodes, each naming its parent.
///
/// Flat because that is what crosses the socket and what the tree view walks;
/// the hierarchy is in `parent`. A parent must come before its children,
/// which `add` keeps true by construction.
public struct Scene: Equatable, Sendable {
    public private(set) var nodes: [SceneNode] = []
    private var nextID: Int32 = 1
    /// Modular build grids (`0.25 m` local constructs) anchored to world space or a voxel/planet node.
    public var constructs: [Construct] = []
    /// Power cables between the constructs' parts.
    public var cables: [PowerCable] = []
    /// The sun, moons and planets over the scene's planet; nil for none.
    public var sky: SkySystem?
    private var nextConstructID: UInt32 = 1

    public init() {}

    @discardableResult
    public mutating func addConstruct(
        name: String = "Construct",
        hostNodeId: Int32 = -1,
        origin: SIMD3<Double> = .zero,
        orientation: Quat = .identity,
        cellSize: Float = kDefaultBuildCellSize
    ) -> UInt32 {
        let id = nextConstructID
        nextConstructID += 1
        constructs.append(Construct(
            id: id,
            name: name,
            hostNodeId: hostNodeId,
            origin: origin,
            orientation: orientation,
            cellSize: cellSize
        ))
        return id
    }

    public mutating func adoptConstruct(_ construct: Construct) {
        constructs.append(construct)
        nextConstructID = max(nextConstructID, construct.id + 1)
    }

    public func constructIndex(of id: UInt32) -> Int? {
        constructs.firstIndex { $0.id == id }
    }

    public mutating func updateConstruct(_ id: UInt32, _ change: (inout Construct) -> Void) {
        guard let i = constructIndex(of: id) else { return }
        change(&constructs[i])
    }

    public mutating func removeConstruct(_ id: UInt32) {
        constructs.removeAll { $0.id == id }
    }

    @discardableResult
    public mutating func add(
        _ name: String, parent: Int32 = -1, transform: Transform = Transform(),
        mesh: Int32 = -1, color: Vec4 = Vec4(0.8, 0.8, 0.8, 1), checker: Float = 0,
        emissive: Float = 0, metallic: Float = 0, roughness: Float = 0.45,
        script: ScriptBinding? = nil, volume: MetaballVolume? = nil,
        glass: Glass? = nil, camera: CameraConfig? = nil, light: LightConfig? = nil,
        voxel: VoxelConfig? = nil
    ) -> Int32 {
        precondition(parent == -1 || nodes.contains { $0.id == parent }, "parent first")
        let id = nextID
        nextID += 1
        nodes.append(SceneNode(
            id: id, name: name, parent: parent, transform: transform,
            mesh: mesh, color: color, checker: checker, emissive: emissive,
            metallic: metallic, roughness: roughness, script: script,
            volume: volume, glass: glass, camera: camera, light: light,
            voxel: voxel
        ))
        return id
    }

    /// Takes a node made by another scene, keeping its id — for two scenes
    /// that grow together, as the engine's authored and playing ones do.
    /// Its parent must be here already.
    public mutating func adopt(_ node: SceneNode) {
        precondition(node.parent == -1 || index(of: node.parent) != nil, "parent first")
        precondition(index(of: node.id) == nil, "ids are unique")
        nodes.append(node)
        nextID = max(nextID, node.id + 1)
    }

    public func index(of id: Int32) -> Int? { nodes.firstIndex { $0.id == id } }

    /// `update` for a caller that already knows where the node is: the
    /// script host, which touches nodes by id many times a frame.
    public mutating func update(at index: Int, _ change: (inout SceneNode) -> Void) {
        change(&nodes[index])
    }

    public subscript(id: Int32) -> SceneNode? {
        get { index(of: id).map { nodes[$0] } }
        set {
            guard let i = index(of: id), let newValue else { return }
            nodes[i] = newValue
        }
    }

    public mutating func update(_ id: Int32, _ change: (inout SceneNode) -> Void) {
        guard let i = index(of: id) else { return }
        change(&nodes[i])
    }

    /// Removes `id` and all of its descendants. Returns the removed node IDs.
    @discardableResult
    public mutating func remove(_ id: Int32) -> Set<Int32> {
        guard index(of: id) != nil else { return [] }
        var doomed: Set<Int32> = [id]
        // Parents come before children, so one forward pass finds every descendant.
        for node in nodes where doomed.contains(node.parent) {
            doomed.insert(node.id)
        }
        nodes.removeAll { doomed.contains($0.id) }
        return doomed
    }

    /// Clones `id` and its entire subtree under the same parent, offsetting the
    /// clone's root by `offset` so it is immediately distinguishable.
    @discardableResult
    public mutating func duplicate(_ id: Int32, offset: Vec3 = Vec3(0.6, 0, 0)) -> Int32? {
        guard let rootNode = self[id] else { return nil }
        var idMap: [Int32: Int32] = [:]
        var toClone: [SceneNode] = []
        var subtree: Set<Int32> = [id]
        for node in nodes {
            if node.id == id || subtree.contains(node.parent) {
                subtree.insert(node.id)
                toClone.append(node)
            }
        }
        for original in toClone {
            var copy = original
            let newID = nextID
            nextID += 1
            copy.id = newID
            if original.id == rootNode.id {
                copy.name = original.name + " Copy"
                copy.transform.position += offset
            } else if let mappedParent = idMap[original.parent] {
                copy.parent = mappedParent
            }
            idMap[original.id] = newID
            nodes.append(copy)
        }
        return idMap[id]
    }

    /// Every node's world matrix, in `nodes` order. One pass, because parents
    /// come first.
    public func worldMatrices() -> [Mat4] {
        var byID: [Int32: Mat4] = [:]
        var result: [Mat4] = []
        result.reserveCapacity(nodes.count)
        for node in nodes {
            let parent = node.parent == -1 ? Mat4.identity : (byID[node.parent] ?? .identity)
            let world = parent * node.transform.matrix
            byID[node.id] = world
            result.append(world)
        }
        return result
    }

    /// The nearest drawn node `ray` hits, in world space, by the bounds of
    /// its mesh or its volume's box — a box, not the triangles: good enough
    /// to click on.
    public func pick(_ ray: Ray, bounds: (Int32) -> Box?) -> Int32? {
        var best: (id: Int32, t: Float)?
        let cameraPickBox = Box(min: Vec3(repeating: -0.25), max: Vec3(repeating: 0.25))
        for (node, world) in zip(nodes, worldMatrices())
        where node.mesh >= 0 || node.volume != nil || node.camera != nil {
            let box = node.camera != nil ? cameraPickBox : (node.volume?.box ?? bounds(node.mesh))
            guard let box, let inverse = world.inverse else { continue }
            // An affine map keeps the ray's parameter, so `t` in the node's
            // own space is comparable across nodes.
            let local = Ray(
                origin: inverse.transformPoint(ray.origin),
                direction: inverse.transformDirection(ray.direction)
            )
            guard let t = local.hit(box) else { continue }
            if best == nil || t < best!.t { best = (node.id, t) }
        }
        return best?.id
    }
}

/// Held controls shared by the viewport and engine across SetFlyKeys.
public struct FlyKeys: OptionSet, Sendable {
    public let rawValue: UInt16
    public init(rawValue: UInt16) { self.rawValue = rawValue }

    public static let forward = FlyKeys(rawValue: 1 << 0)
    public static let backward = FlyKeys(rawValue: 1 << 1)
    public static let left = FlyKeys(rawValue: 1 << 2)
    public static let right = FlyKeys(rawValue: 1 << 3)
    public static let up = FlyKeys(rawValue: 1 << 4)
    public static let down = FlyKeys(rawValue: 1 << 5)
    public static let boost = FlyKeys(rawValue: 1 << 6)
    public static let rollLeft = FlyKeys(rawValue: 1 << 7)
    public static let rollRight = FlyKeys(rawValue: 1 << 8)

    fileprivate func axis(_ positive: FlyKeys, _ negative: FlyKeys) -> Float {
        (contains(positive) ? 1 : 0) - (contains(negative) ? 1 : 0)
    }
}

/// Viewport camera. Orbit keeps the target fixed and flight turns around the eye.
public struct OrbitCamera: Equatable, Sendable {
    // Keep small flight steps even when the target is far from the origin.
    // The float property remains the scene editing API.
    public var preciseTarget: SIMD3<Double>
    public var target: Vec3 {
        get { Vec3(preciseTarget) }
        set {
            preciseTarget = SIMD3<Double>(newValue)
            world = nil
        }
    }
    /// The planet whose space it moves in, however far it backs off: worlds
    /// lie apart in the scene, and not where they are in the sky. Nil after
    /// `target` was set, a jump, until the engine has seen which one is near.
    public var world: Int32?
    /// Camera to world. Local axes stay continuous through poles and inverted flight.
    public internal(set) var orientation: Quat
    public var distance: Float
    public var fovY: Float = 50 * .pi / 180

    public init(target: Vec3 = .zero, yaw: Float = 0.6, pitch: Float = 0.45, roll: Float = 0, distance: Float = 9) {
        self.preciseTarget = SIMD3<Double>(target)
        orientation = .eulerZXY(Vec3(-pitch, yaw, roll))
        self.distance = distance
    }

    // Absolute angles for scene files and scripting. Positive pitch places
    // the eye above the target, matching the original spherical coordinates.
    public var yaw: Float {
        get { orientation.eulerZXY.y }
        set { setAngles(yaw: newValue) }
    }
    public var pitch: Float {
        get { -orientation.eulerZXY.x }
        set { setAngles(pitch: newValue) }
    }
    public var roll: Float {
        get { orientation.eulerZXY.z }
        set { setAngles(roll: newValue) }
    }

    public mutating func setAngles(yaw: Float? = nil, pitch: Float? = nil, roll: Float? = nil) {
        guard yaw != nil || pitch != nil || roll != nil else { return }
        var angles = orientation.eulerZXY
        if let yaw { angles.y = yaw }
        if let pitch { angles.x = -pitch }
        if let roll { angles.z = roll }
        orientation = .eulerZXY(angles)
    }

    private var offset: SIMD3<Double> { SIMD3<Double>(-forward) * Double(distance) }
    public var preciseEye: SIMD3<Double> { preciseTarget + offset }
    public var eye: Vec3 { Vec3(preciseEye) }
    public var forward: Vec3 { orientation.matrix.transformDirection(Vec3(0, 0, -1)) }
    public var right: Vec3 { orientation.matrix.transformDirection(Vec3(1, 0, 0)) }
    public var up: Vec3 { orientation.matrix.transformDirection(Vec3(0, 1, 0)) }
    public var relativeView: Mat4 { orientation.conjugate.matrix }
    public var view: Mat4 { relativeView * Mat4.translation(-eye) }

    public func projection(aspect: Float, far: Float = 5000) -> Mat4 {
        Mat4.perspective(fovY: fovY, aspect: max(aspect, 0.01), near: 0.1, far: far)
    }

    public mutating func orbit(dx: Float, dy: Float) {
        rotateLocal(Vec3(-dy * 0.008, -dx * 0.008, 0))
    }

    /// Orbits around `preciseTarget`, yawing around `worldUp` (e.g. local
    /// planet radial up) so the horizon stays level, and pitching around the
    /// camera's local right axis.
    public mutating func orbit(dx: Float, dy: Float, worldUp: Vec3) {
        let upDir = worldUp.normalized
        guard upDir.length > 0.5 else {
            orbit(dx: dx, dy: dy)
            return
        }
        let yawQ = Quat.axisAngle(upDir, -dx * 0.008)
        let pitchQ = Quat.axisAngle(Vec3(1, 0, 0), -dy * 0.008)
        orientation = (yawQ * orientation * pitchQ).normalized
    }

    /// Carries it over into another planet's space: where its eye is there, and
    /// which ways are right and up. It goes on looking as far ahead.
    public mutating func arrive(at world: Int32, eye: SIMD3<Double>, right: SIMD3<Double>, up: SIMD3<Double>) {
        let r = Vec3(right).normalized, u = Vec3(up).normalized, back = r.cross(u)
        orientation = Quat(rotationMatrix: Mat4(Vec4(r.x, r.y, r.z, 0), Vec4(u.x, u.y, u.z, 0),
                                                Vec4(back.x, back.y, back.z, 0), Vec4(0, 0, 0, 1))).normalized
        preciseTarget = eye - offset
        self.world = world
    }

    /// Moves `preciseTarget` along the current view ray to `newDistance` ahead
    /// of `preciseEye` without moving the eye itself.
    public mutating func reanchor(distance newDistance: Float) {
        let eye = preciseEye
        distance = max(0.5, newDistance)
        preciseTarget = eye - offset
    }

    private mutating func rotateLocal(_ angles: Vec3) {
        orientation = (orientation * .eulerZXY(angles)).normalized
    }

    /// Slides the camera and its orbit target parallel to the view plane.
    public mutating func pan(dx: Float, dy: Float) {
        let scale = distance * 0.0022
        preciseTarget += SIMD3<Double>((-right * dx + up * dy) * scale)
    }

    /// Mouse look and banking share the same pivot, even far from the origin.
    private mutating func turnInPlace(_ angles: Vec3) {
        let anchor = preciseEye
        rotateLocal(angles)
        preciseTarget = anchor - offset
    }

    public mutating func look(dx: Float, dy: Float) {
        turnInPlace(Vec3(dy * 0.0055, -dx * 0.0055, 0))
    }

    public mutating func fly(keys: FlyKeys, speed: Float, delta: Float) {
        let bank = keys.axis(.rollLeft, .rollRight)
        if bank != 0 { turnInPlace(Vec3(0, 0, bank * delta * (.pi / 2))) }
        fly(forward: keys.axis(.forward, .backward), right: keys.axis(.right, .left),
            up: keys.axis(.up, .down), speed: speed * (keys.contains(.boost) ? 2.8 : 1), delta: delta)
    }

    /// Moves `eye` and `target` together along the camera's local axes.
    public mutating func fly(forward fwd: Float, right rgt: Float, up vert: Float, speed: Float, delta: Float) {
        let dir = orientation.matrix.transformDirection(Vec3(rgt, vert, -fwd))
        let len = dir.length
        guard len > 1e-4 else { return }
        preciseTarget += SIMD3<Double>((dir / len) * (speed * delta))
    }

    /// Looks along `forward` past `target`, from `distance` behind it, with
    /// the horizon level for somebody whose up is `up`.
    public mutating func follow(_ target: SIMD3<Double>, forward: Vec3, up: Vec3, distance: Float) {
        let right = forward.cross(up).normalized, top = right.cross(forward).normalized
        guard right.length > 0 else { return }
        orientation = Quat(rotationMatrix: Mat4(Vec4(right.x, right.y, right.z, 0), Vec4(top.x, top.y, top.z, 0),
                                                Vec4(-forward.x, -forward.y, -forward.z, 0), Vec4(0, 0, 0, 1))).normalized
        preciseTarget = target
        self.distance = distance
    }

    public mutating func zoom(_ notches: Float, maximum: Float = 2500) {
        distance = min(max(distance * powf(0.88, notches), 1.5), maximum)
    }

    /// The ray through a point of the viewport, `x` and `y` from 0 to 1 with
    /// y down — the way a pointer reports it.
    public func ray(x: Float, y: Float, aspect: Float) -> Ray? {
        // Construct the direction before translating the near point. Far
        // plane unprojection loses the difference at orbital distances.
        let half = tanf(fovY * 0.5)
        let direction = forward + right * ((2 * x - 1) * half * max(aspect, 0.01))
            + up * ((1 - 2 * y) * half)
        guard direction.length > 0 else { return nil }
        return Ray(origin: Vec3(preciseEye + SIMD3<Double>(direction) * 0.1),
                   direction: direction.normalized)
    }
}
