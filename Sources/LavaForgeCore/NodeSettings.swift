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
    /// `LavaLamp` (forge/client): the pool, plumes and blobs a lamp is seen to have,
    /// stepped on the CPU and drawn as metaballs. Real time at any size.
    case lamp
}

/// Something that falls, is pushed and carried about, and floats.
public struct LooseBody: Codable, Equatable, Sendable {
    /// kg/m3: under 1000 it floats.
    public var density: Float
    public static let densities: ClosedRange<Float> = 20...12000

    /// Light wood and air: a 0.6 m crate of it is 54 kg.
    public init(density: Float = 250) { self.density = density }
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
}
