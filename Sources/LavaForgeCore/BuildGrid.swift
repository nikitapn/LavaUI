#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

import Foundation
import LavaForgeMath

// MARK: - Grid Primitives

/// Default fine build grid spacing in meters (¼ voxel / world unit).
public let kDefaultBuildCellSize: Float = 0.25

/// Integer cell coordinate inside a `Construct`'s local lattice.
public struct Cell3: Hashable, Codable, Sendable {
    public var x: Int32
    public var y: Int32
    public var z: Int32

    public static let zero = Cell3(0, 0, 0)

    @inlinable
    public init(_ x: Int32, _ y: Int32, _ z: Int32) {
        self.x = x
        self.y = y
        self.z = z
    }

    @inlinable
    public static func + (a: Cell3, b: Cell3) -> Cell3 {
        Cell3(a.x &+ b.x, a.y &+ b.y, a.z &+ b.z)
    }

    @inlinable
    public static func - (a: Cell3, b: Cell3) -> Cell3 {
        Cell3(a.x &- b.x, a.y &- b.y, a.z &- b.z)
    }

    @inlinable
    public static func * (a: Cell3, s: Int32) -> Cell3 {
        Cell3(a.x &* s, a.y &* s, a.z &* s)
    }

    @inlinable
    public var manhattanLength: Int32 {
        abs(x) + abs(y) + abs(z)
    }

    public init(from decoder: Decoder) throws {
        var c = try decoder.unkeyedContainer()
        x = try c.decode(Int32.self)
        y = try c.decode(Int32.self)
        z = try c.decode(Int32.self)
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.unkeyedContainer()
        try c.encode(x)
        try c.encode(y)
        try c.encode(z)
    }
}

/// Six orthogonal face normals inside a `Construct`'s local lattice.
public enum CardinalDir: UInt8, CaseIterable, Codable, Hashable, Sendable {
    case posX = 0
    case negX = 1
    case posY = 2
    case negY = 3
    case posZ = 4
    case negZ = 5

    @inlinable
    public var opposite: CardinalDir {
        CardinalDir(rawValue: rawValue ^ 1)!
    }

    @inlinable
    public var delta: Cell3 {
        switch self {
        case .posX: Cell3(1, 0, 0)
        case .negX: Cell3(-1, 0, 0)
        case .posY: Cell3(0, 1, 0)
        case .negY: Cell3(0, -1, 0)
        case .posZ: Cell3(0, 0, 1)
        case .negZ: Cell3(0, 0, -1)
        }
    }

    @inlinable
    public var vector: Vec3 {
        switch self {
        case .posX: Vec3(1, 0, 0)
        case .negX: Vec3(-1, 0, 0)
        case .posY: Vec3(0, 1, 0)
        case .negY: Vec3(0, -1, 0)
        case .posZ: Vec3(0, 0, 1)
        case .negZ: Vec3(0, 0, -1)
        }
    }

    @inlinable
    public static func from(delta: Cell3) -> CardinalDir? {
        switch (delta.x, delta.y, delta.z) {
        case (1, 0, 0): return .posX
        case (-1, 0, 0): return .negX
        case (0, 1, 0): return .posY
        case (0, -1, 0): return .negY
        case (0, 0, 1): return .posZ
        case (0, 0, -1): return .negZ
        default: return nil
        }
    }
}

/// Proper 90° 3D rotation (the 24-element chiral octahedral group O).
///
/// Using an exact discrete index guarantees rotated part footprints and port
/// normals always land on exact integer cells with zero floating-point drift.
public struct Orientation24: Hashable, Codable, Sendable {
    public let rawValue: UInt8

    public static let identity = Orientation24(unchecked: 0)

    /// All 24 proper 90° rotations, with index 0 = identity.
    public static let allCases: [Orientation24] = (0..<UInt8(24)).map { Orientation24(unchecked: $0) }

    /// Integer 3×3 rotation matrix columns `(c0, c1, c2)` where `v' = c0*v.x + c1*v.y + c2*v.z`.
    public struct Basis: Equatable, Sendable {
        public let c0: Cell3
        public let c1: Cell3
        public let c2: Cell3
    }

    private static let table: [Basis] = {
        // Generate all 24 right-handed orthonormal bases with det = +1,
        // placing identity first so rawValue 0 is always identity.
        var list: [Basis] = [Basis(c0: Cell3(1, 0, 0), c1: Cell3(0, 1, 0), c2: Cell3(0, 0, 1))]
        let dirs = CardinalDir.allCases.map(\.delta)
        for c0 in dirs {
            for c1 in dirs {
                // Orthogonal check: dot(c0, c1) == 0
                if c0.x * c1.x + c0.y * c1.y + c0.z * c1.z != 0 { continue }
                // Right-handed cross product c2 = c0 × c1
                let c2 = Cell3(
                    c0.y * c1.z - c0.z * c1.y,
                    c0.z * c1.x - c0.x * c1.z,
                    c0.x * c1.y - c0.y * c1.x
                )
                let b = Basis(c0: c0, c1: c1, c2: c2)
                if !list.contains(b) {
                    list.append(b)
                }
            }
        }
        precondition(list.count == 24)
        return list
    }()

    private static let quats: [Quat] = table.map { b in
        let m = Mat4(
            Vec4(Float(b.c0.x), Float(b.c0.y), Float(b.c0.z), 0),
            Vec4(Float(b.c1.x), Float(b.c1.y), Float(b.c1.z), 0),
            Vec4(Float(b.c2.x), Float(b.c2.y), Float(b.c2.z), 0),
            Vec4(0, 0, 0, 1)
        )
        return Quat(rotationMatrix: m)
    }

    private static let mulTable: [[UInt8]] = {
        var out = Array(repeating: Array(repeating: UInt8(0), count: 24), count: 24)
        for a in 0..<24 {
            let ba = table[a]
            for b in 0..<24 {
                let bb = table[b]
                let c0 = apply(ba, bb.c0)
                let c1 = apply(ba, bb.c1)
                let c2 = apply(ba, bb.c2)
                let prod = Basis(c0: c0, c1: c1, c2: c2)
                out[a][b] = UInt8(table.firstIndex(of: prod)!)
            }
        }
        return out
    }()

    private static let invTable: [UInt8] = {
        var out = Array(repeating: UInt8(0), count: 24)
        for a in 0..<24 {
            for b in 0..<24 where mulTable[a][b] == 0 {
                out[a] = UInt8(b)
                break
            }
        }
        return out
    }()

    private static func apply(_ b: Basis, _ v: Cell3) -> Cell3 {
        Cell3(
            b.c0.x * v.x + b.c1.x * v.y + b.c2.x * v.z,
            b.c0.y * v.x + b.c1.y * v.y + b.c2.y * v.z,
            b.c0.z * v.x + b.c1.z * v.y + b.c2.z * v.z
        )
    }

    private init(unchecked rawValue: UInt8) {
        self.rawValue = rawValue
    }

    public init?(rawValue: UInt8) {
        guard rawValue < 24 else { return nil }
        self.rawValue = rawValue
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.singleValueContainer()
        let raw = try c.decode(UInt8.self)
        guard raw < 24 else {
            throw DecodingError.dataCorruptedError(in: c, debugDescription: "Orientation24 must be 0..<24")
        }
        self.rawValue = raw
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.singleValueContainer()
        try c.encode(rawValue)
    }

    public var basis: Basis { Self.table[Int(rawValue)] }

    public var quat: Quat { Self.quats[Int(rawValue)] }

    public var inverse: Orientation24 { Orientation24(unchecked: Self.invTable[Int(rawValue)]) }

    public static func * (a: Orientation24, b: Orientation24) -> Orientation24 {
        Orientation24(unchecked: mulTable[Int(a.rawValue)][Int(b.rawValue)])
    }

    public func rotate(_ cell: Cell3) -> Cell3 {
        Self.apply(basis, cell)
    }

    public func rotate(_ dir: CardinalDir) -> CardinalDir {
        CardinalDir.from(delta: rotate(dir.delta))!
    }

    /// +90° step around +Y (counter-clockwise looking down from +Y).
    public static let rotY90: Orientation24 = find(c0: Cell3(0, 0, -1), c1: Cell3(0, 1, 0), c2: Cell3(1, 0, 0))
    /// +90° step around +X.
    public static let rotX90: Orientation24 = find(c0: Cell3(1, 0, 0), c1: Cell3(0, 0, 1), c2: Cell3(0, -1, 0))
    /// +90° step around +Z.
    public static let rotZ90: Orientation24 = find(c0: Cell3(0, 1, 0), c1: Cell3(-1, 0, 0), c2: Cell3(0, 0, 1))

    /// Rotate this orientation by +90° around the construct's +Y axis (yaw).
    public func rotatedYaw90() -> Orientation24 { Self.rotY90 * self }
    /// Rotate this orientation by +90° around the construct's +X axis (pitch).
    public func rotatedPitch90() -> Orientation24 { Self.rotX90 * self }
    /// Rotate this orientation by +90° around the construct's +Z axis (roll).
    public func rotatedRoll90() -> Orientation24 { Self.rotZ90 * self }

    /// Rotate +90° around an arbitrary construct cardinal axis.
    public func rotated90(around axis: CardinalDir) -> Orientation24 {
        switch axis {
        case .posX: return Self.rotX90 * self
        case .negX: return Self.rotX90.inverse * self
        case .posY: return Self.rotY90 * self
        case .negY: return Self.rotY90.inverse * self
        case .posZ: return Self.rotZ90 * self
        case .negZ: return Self.rotZ90.inverse * self
        }
    }

    /// All orientations that map `localDir` onto `targetDir` (always 4: the 4 rolls around `targetDir`).
    public static func matching(localDir: CardinalDir, to targetDir: CardinalDir) -> [Orientation24] {
        allCases.filter { $0.rotate(localDir) == targetDir }
    }

    /// Exact orientation matching two orthogonal local directions `(a -> targetA, b -> targetB)`.
    public static func matching(
        _ a: CardinalDir, to targetA: CardinalDir,
        _ b: CardinalDir, to targetB: CardinalDir
    ) -> Orientation24? {
        allCases.first { $0.rotate(a) == targetA && $0.rotate(b) == targetB }
    }

    private static func find(c0: Cell3, c1: Cell3, c2: Cell3) -> Orientation24 {
        let idx = table.firstIndex(of: Basis(c0: c0, c1: c1, c2: c2))!
        return Orientation24(unchecked: UInt8(idx))
    }
}

// MARK: - Part & Port Definitions

public enum PartCategory: String, CaseIterable, Codable, Hashable, Sendable {
    case pipe
    case machine
    case storage
    case structural
    case power
    case prop

    public var displayName: String {
        switch self {
        case .pipe: "Pipes"
        case .machine: "Machines"
        case .storage: "Storage"
        case .structural: "Structures"
        case .power: "Power"
        case .prop: "Props"
        }
    }
}

public enum PortKind: String, CaseIterable, Codable, Hashable, Sendable {
    case water
    case power
    case structural
}

/// A connection socket on a part, located on a specific face of one of its cells.
public struct PortDef: Equatable, Codable, Sendable {
    public var id: UInt8
    /// Cell inside the part's local footprint that owns this port.
    public var cell: Cell3
    /// Outward face normal in part-local coordinates.
    public var dir: CardinalDir
    public var kind: PortKind
    /// Inner hydraulic diameter in meters (0 for non-water ports).
    public var diameter: Float

    public init(id: UInt8, cell: Cell3, dir: CardinalDir, kind: PortKind, diameter: Float = 0.20) {
        self.id = id
        self.cell = cell
        self.dir = dir
        self.kind = kind
        self.diameter = diameter
    }
}

/// Hydraulic behavior metadata used by `PipeNetwork` (Phase B4).
public enum HydraulicSpec: Equatable, Codable, Sendable {
    case pipe(length: Float, diameter: Float, roughness: Float)
    case junction(minorLossK: Float, diameter: Float)
    case valve(diameter: Float, checkValve: Bool)
    case pump(maxHeadMeters: Float, maxFlowM3s: Float, diameter: Float)
    case intake(maxFlowM3s: Float, diameter: Float)
    case outlet(nozzleDiameter: Float)
    case tank(capacityM3: Float, baseHeight: Float, topHeight: Float)
    /// Through a dam `depth` thick along +Z, by a bore whose middle is
    /// `height` over the ground. It has no pipes: it takes from the water on
    /// one side and gives to the other.
    case turbine(bore: Float, height: Float, depth: Float)
}

/// Where a part's visual mesh comes from.
public enum PartMeshSource: Equatable, Codable, Sendable {
    case procedural(String)
    case gltf(path: String, index: Int)
    /// Every mesh of a glTF file where its node puts it, in its own
    /// material, the origin at `PartDef.modelOrigin`. Nodes named "rotor…"
    /// turn about their own Z, "glow…" shine with the part's power.
    case model(String)
}

/// A box of cells, both corners included, in part-local coordinates.
public struct CellBox: Equatable, Codable, Sendable {
    public var lo: Cell3
    public var hi: Cell3

    public init(_ lo: Cell3, _ hi: Cell3) {
        self.lo = lo
        self.hi = hi
    }
}

/// The piece of a gate that slides up the part's own +Y to open it, as far as
/// `PartState.openFraction` says (shut when unset).
public struct SlidingPanel: Equatable, Codable, Sendable {
    /// Its mesh in the part's frame, shut.
    public var mesh: PartMeshSource
    /// The cells it fills when shut.
    public var cells: CellBox
    /// How many cells it rises to be fully open.
    public var travel: Int32
    public var color: [Float]
    public var metallic: Float
    public var roughness: Float

    public init(mesh: PartMeshSource, cells: CellBox, travel: Int32, color: [Float], metallic: Float, roughness: Float) {
        self.mesh = mesh
        self.cells = cells
        self.travel = travel
        self.color = color
        self.metallic = metallic
        self.roughness = roughness
    }
}

/// Immutable catalog definition of a buildable 3D part.
public struct PartDef: Equatable, Codable, Sendable {
    public var id: String
    public var displayName: String
    public var category: PartCategory
    /// Occupied cells in part-local coordinates (origin `(0, 0, 0)` is the pivot cell).
    public var footprint: [Cell3]
    public var ports: [PortDef]
    public var hydraulic: HydraulicSpec?
    public var mesh: PartMeshSource
    /// Default sRGB albedo color `(r, g, b, a)`.
    public var defaultColor: [Float]
    public var metallic: Float
    public var roughness: Float
    /// If true, part may overlap solid voxel terrain (e.g. foundations, submerged intakes).
    public var allowsTerrainOverlap: Bool
    /// Whether water stops at the part's cells. Unset, structural parts do and
    /// the rest let it by: a 1 m water column would be blocked whole by a
    /// 0.25 m pipe standing in it, and an intake has to be under water.
    /// Optional so that catalogs written before it still decode.
    public var blocksWater: Bool?

    /// What of the part is solid, where that is not its whole footprint: a
    /// gate keeps the room its panel moves in to itself.
    public var solids: [CellBox]?
    public var panel: SlidingPanel?
    /// How many of its lowest cells go into the ground it is put on. Water
    /// finds every dip under a wall that only stands on it.
    public var footing: Int32?
    public var power: PowerSpec?
    /// Nested catalog hierarchy path (e.g. `["Hydraulics", "Pipes", "Straight"]`).
    /// When omitted (for older JSON catalogs), falls back to `[category.displayName]`.
    public var hierarchyPath: [String]?
    /// Human-readable description shown in the Build Catalog overlay.
    public var summary: String?

    public var stopsWater: Bool { blocksWater ?? (category == .structural) }

    /// Simple structural blocks (cubes, foundations, dam walls) support
    /// click-and-drag bulk placement with a live multi-block ghost preview.
    public var isBulkPlaceable: Bool { category == .structural && panel == nil }

    /// Box-solid structural blocks whose visual geometry is exactly `solids`
    /// (e.g. Cement Cube 1m, Cement Wall 2m, Cement Wall 4m) can be merged by
    /// `GreedyBlockMesher` with hidden-face culling and planar meter UVs.
    public var isGreedyMeshable: Bool {
        category == .structural && panel == nil && solids != nil && !(solids?.isEmpty ?? true)
    }

    /// Resolved hierarchy path in the build catalog tree.
    public var effectivePath: [String] {
        if let path = hierarchyPath, !path.isEmpty { return path }
        return [category.displayName]
    }

    /// Resolved description text for UI display.
    public var effectiveSummary: String {
        if let s = summary, !s.isEmpty { return s }
        return "\(displayName) (\(category.displayName.lowercased()) part)."
    }

    /// Axis-aligned bounding dimensions of `footprint` in meters.
    public var dimensionsMeters: (w: Float, h: Float, d: Float) {
        guard let first = footprint.first else { return (0, 0, 0) }
        var lo = first, hi = first
        for c in footprint {
            lo = Cell3(min(lo.x, c.x), min(lo.y, c.y), min(lo.z, c.z))
            hi = Cell3(max(hi.x, c.x), max(hi.y, c.y), max(hi.z, c.z))
        }
        let cs = kDefaultBuildCellSize
        return (
            Float(hi.x - lo.x + 1) * cs,
            Float(hi.y - lo.y + 1) * cs,
            Float(hi.z - lo.z + 1) * cs
        )
    }

    /// Key technical specs formatted for the Build Catalog detail view.
    public var specRows: [(label: String, value: String)] {
        var rows: [(String, String)] = []
        let dim = dimensionsMeters
        rows.append(("Size", String(format: "%.2f × %.2f × %.2f m", dim.w, dim.h, dim.d)))

        if !ports.isEmpty {
            let waterCount = ports.filter { $0.kind == .water }.count
            let powerCount = ports.filter { $0.kind == .power }.count
            let structCount = ports.filter { $0.kind == .structural }.count
            var parts: [String] = []
            if waterCount > 0 { parts.append("\(waterCount) water") }
            if powerCount > 0 { parts.append("\(powerCount) power") }
            if structCount > 0 { parts.append("\(structCount) structural") }
            rows.append(("Ports", parts.joined(separator: ", ")))
        }

        if let h = hydraulic {
            switch h {
            case .pipe(let length, let diameter, _):
                rows.append(("Hydraulics", String(format: "%.2f m run · Ø%.2f m", length, diameter)))
            case .junction(let minorLossK, let diameter):
                rows.append(("Hydraulics", String(format: "Ø%.2f m · K=%.1f", diameter, minorLossK)))
            case .valve(let diameter, let check):
                rows.append(("Hydraulics", String(format: "Ø%.2f m · %@", diameter, check ? "check valve" : "throttling")))
            case .pump(let maxHead, let maxFlow, let diameter):
                rows.append(("Hydraulics", String(format: "%.0f m head · %.1f m³/s · Ø%.2f m", maxHead, maxFlow, diameter)))
            case .intake(let maxFlow, let diameter):
                rows.append(("Hydraulics", String(format: "Up to %.1f m³/s · Ø%.2f m", maxFlow, diameter)))
            case .outlet(let nozzle):
                rows.append(("Hydraulics", String(format: "Ø%.2f m nozzle", nozzle)))
            case .tank(let capacity, _, let topH):
                rows.append(("Capacity", String(format: "%.1f m³ · %.1f m tall", capacity, topH)))
            case .turbine(let bore, _, let depth):
                rows.append(("Hydraulics", String(format: "Ø%.2f m bore · %.1f m dam", bore, depth)))
            }
        }

        if let p = power {
            switch p.role {
            case .turbine(let volts, let maxWatts, let eff):
                rows.append(("Power", String(format: "%.0f V · %.0f kW · %.0f%% eff", volts, maxWatts / 1000, eff * 100)))
            case .load(let volts, let watts):
                let kw = watts >= 1000 ? String(format: "%.1f kW", watts / 1000) : String(format: "%.0f W", watts)
                rows.append(("Power", String(format: "%.0f V · %@ draw", volts, kw)))
            case .pole:
                rows.append(("Power", String(format: "Cable support · %.0f m span", p.reach)))
            case .transformer(let low, let high, _, let iron):
                let hiStr = high >= 1000 ? String(format: "%.0f kV", high / 1000) : String(format: "%.0f V", high)
                rows.append(("Power", String(format: "%.0f V ↔ %@ · %.0f W core", low, hiStr, iron)))
            }
        }

        var flags: [String] = []
        if stopsWater { flags.append("Blocks water") }
        if allowsTerrainOverlap { flags.append("Embeds in terrain") }
        if let f = footing, f > 0 {
            flags.append(String(format: "%.2f m footing", Float(f) * kDefaultBuildCellSize))
        }
        if panel != nil { flags.append("Operable gate") }
        if !flags.isEmpty {
            rows.append(("Placement", flags.joined(separator: " · ")))
        }
        return rows
    }

    /// Case-insensitive multi-token search across name, id, hierarchy, description, and specs.
    public func matchesSearch(_ query: String) -> Bool {
        let tokens = query
            .lowercased()
            .split(whereSeparator: { $0.isWhitespace || $0 == "/" || $0 == ">" })
        guard !tokens.isEmpty else { return true }
        var haystack = displayName.lowercased()
        haystack += " " + id.lowercased()
        haystack += " " + category.rawValue.lowercased()
        haystack += " " + effectivePath.joined(separator: " ").lowercased()
        haystack += " " + effectiveSummary.lowercased()
        for row in specRows {
            haystack += " " + row.label.lowercased() + " " + row.value.lowercased()
        }
        return tokens.allSatisfy { haystack.contains($0) }
    }

    public init(
        id: String,
        displayName: String,
        category: PartCategory,
        footprint: [Cell3],
        ports: [PortDef],
        hydraulic: HydraulicSpec? = nil,
        mesh: PartMeshSource,
        defaultColor: [Float] = [0.62, 0.65, 0.68, 1.0],
        metallic: Float = 0.35,
        roughness: Float = 0.42,
        allowsTerrainOverlap: Bool = false,
        blocksWater: Bool? = nil,
        solids: [CellBox]? = nil,
        panel: SlidingPanel? = nil,
        footing: Int32? = nil,
        power: PowerSpec? = nil,
        hierarchyPath: [String]? = nil,
        summary: String? = nil
    ) {
        self.id = id
        self.displayName = displayName
        self.category = category
        self.footprint = footprint
        self.ports = ports
        self.hydraulic = hydraulic
        self.mesh = mesh
        self.defaultColor = defaultColor
        self.metallic = metallic
        self.roughness = roughness
        self.allowsTerrainOverlap = allowsTerrainOverlap
        self.blocksWater = blocksWater
        self.solids = solids
        self.panel = panel
        self.footing = footing
        self.power = power
        self.hierarchyPath = hierarchyPath
        self.summary = summary
    }

    /// Helper to build a solid box footprint `0..<sx, 0..<sy, 0..<sz`.
    public static func boxFootprint(_ sx: Int32, _ sy: Int32, _ sz: Int32) -> [Cell3] {
        var cells: [Cell3] = []
        cells.reserveCapacity(Int(sx * sy * sz))
        for y in 0..<sy {
            for z in 0..<sz {
                for x in 0..<sx {
                    cells.append(Cell3(x, y, z))
                }
            }
        }
        return cells
    }
}

// MARK: - Placed Parts & Constructs

/// Surface material for bulk-placeable / greedy-meshed structural blocks.
public enum BuildMaterial: UInt8, CaseIterable, Codable, Hashable, Sendable {
    case concrete = 0
    case redBrick = 1
    case darkStone = 2
    case steel = 3

    public var displayName: String {
        switch self {
        case .concrete: "Concrete"
        case .redBrick: "Red Brick"
        case .darkStone: "Dark Stone"
        case .steel: "Steel"
        }
    }

    public var next: BuildMaterial {
        let all = Self.allCases
        let idx = all.firstIndex(of: self) ?? 0
        return all[(idx + 1) % all.count]
    }

    /// Fallback sRGB base color (used for previews, thumbnails, and untextured views).
    public var baseColor: [Float] {
        switch self {
        case .concrete:  [0.66, 0.65, 0.62, 1.0]
        case .redBrick:  [0.68, 0.25, 0.19, 1.0]
        case .darkStone: [0.36, 0.37, 0.39, 1.0]
        case .steel:     [0.44, 0.48, 0.53, 1.0]
        }
    }

    public var metallic: Float {
        switch self {
        case .concrete:  0.0
        case .redBrick:  0.0
        case .darkStone: 0.05
        case .steel:     0.65
        }
    }

    public var roughness: Float {
        switch self {
        case .concrete:  0.90
        case .redBrick:  0.86
        case .darkStone: 0.82
        case .steel:     0.42
        }
    }

    /// Generates a seamless 1 m × 1 m tileable albedo (sRGB RGBA8) and tangent-space
    /// normal map (linear RGBA8) for this block material.
    public func generateTextures(size: Int = 256) -> (albedo: [UInt8], normal: [UInt8]) {
        let n = max(16, size)
        var albedo = [UInt8](repeating: 255, count: n * n * 4)
        var height = [Float](repeating: 0.5, count: n * n)

        func hash2(_ x: Int, _ y: Int) -> Float {
            var h = UInt32(truncatingIfNeeded: x) &* 374761393 &+ UInt32(truncatingIfNeeded: y) &* 668265263
            h = (h ^ (h >> 13)) &* 1274126177
            return Float((h ^ (h >> 16)) & 0xFFFF) / 65535.0
        }

        func clampByte(_ v: Float) -> UInt8 {
            UInt8(max(0, min(255, Int((v * 255.0).rounded()))))
        }

        for py in 0..<n {
            let v = Float(py) / Float(n)
            for px in 0..<n {
                let u = Float(px) / Float(n)
                let idx = (py * n + px) * 4
                let grain = (hash2(px, py) - 0.5) * 0.06
                let coarse = (hash2(px >> 2, py >> 2) - 0.5) * 0.05

                switch self {
                case .concrete:
                    // Subtle poured concrete with faint 0.5 m formwork seam lines.
                    let seamU = min(u.truncatingRemainder(dividingBy: 0.5), 0.5 - u.truncatingRemainder(dividingBy: 0.5))
                    let seamV = min(v.truncatingRemainder(dividingBy: 0.5), 0.5 - v.truncatingRemainder(dividingBy: 0.5))
                    let seam = (seamU < 0.008 || seamV < 0.008) ? -0.07 : Float(0.0)
                    let base = 0.64 + grain + coarse + seam
                    albedo[idx]     = clampByte(base * 1.02)
                    albedo[idx + 1] = clampByte(base * 1.00)
                    albedo[idx + 2] = clampByte(base * 0.96)
                    height[py * n + px] = 0.5 + grain * 1.2 + seam * 3.0

                case .redBrick:
                    // Classic running-bond red brick: 8 courses per meter, 4 bricks across.
                    let rows = 8.0 as Float
                    let cols = 4.0 as Float
                    let fy = v * rows
                    let row = Int(floorf(fy))
                    let localY = fy - Float(row)
                    let stagger: Float = (row % 2 == 0) ? 0.0 : 0.5
                    let fx = (u * cols + stagger).truncatingRemainder(dividingBy: cols)
                    let col = Int(floorf(fx))
                    let localX = fx - Float(col)

                    let mortarY: Float = 0.11
                    let mortarX: Float = 0.055
                    let inMortar = localY < mortarY || localY > (1.0 - mortarY * 0.4)
                        || localX < mortarX || localX > (1.0 - mortarX * 0.4)

                    if inMortar {
                        let m = 0.72 + grain * 0.8
                        albedo[idx]     = clampByte(m * 1.00)
                        albedo[idx + 1] = clampByte(m * 0.97)
                        albedo[idx + 2] = clampByte(m * 0.92)
                        height[py * n + px] = 0.18 + grain * 0.5
                    } else {
                        let tint = (hash2(col + row * 17, row * 31 + 7) - 0.5) * 0.16
                        let r = 0.68 + tint + grain + coarse * 0.7
                        let g = 0.24 + tint * 0.45 + grain * 0.6
                        let b = 0.17 + tint * 0.35 + grain * 0.5
                        albedo[idx]     = clampByte(r)
                        albedo[idx + 1] = clampByte(g)
                        albedo[idx + 2] = clampByte(b)
                        height[py * n + px] = 0.78 + grain * 1.4 + coarse
                    }

                case .darkStone:
                    // Cut ashlar basalt blocks: 4 courses × 2 stones per meter.
                    let rows: Float = 4.0, cols: Float = 2.0
                    let fy = v * rows
                    let row = Int(floorf(fy))
                    let localY = fy - Float(row)
                    let fx = (u * cols + (row % 2 == 0 ? 0.0 : 0.5)).truncatingRemainder(dividingBy: cols)
                    let col = Int(floorf(fx))
                    let localX = fx - Float(col)
                    let inJoint = localY < 0.045 || localX < 0.025
                    if inJoint {
                        let j = 0.22 + grain * 0.5
                        albedo[idx] = clampByte(j); albedo[idx + 1] = clampByte(j); albedo[idx + 2] = clampByte(j * 1.04)
                        height[py * n + px] = 0.2
                    } else {
                        let tint = (hash2(col * 13 + row, row * 29) - 0.5) * 0.10
                        let s = 0.37 + tint + grain + coarse
                        albedo[idx]     = clampByte(s * 0.97)
                        albedo[idx + 1] = clampByte(s * 1.00)
                        albedo[idx + 2] = clampByte(s * 1.05)
                        height[py * n + px] = 0.72 + grain * 1.5 + coarse * 1.5
                    }

                case .steel:
                    // Brushed industrial steel panels with 0.5 m plate seams and corner rivets.
                    let lu = (u * 2.0).truncatingRemainder(dividingBy: 1.0)
                    let lv = (v * 2.0).truncatingRemainder(dividingBy: 1.0)
                    let brush = (hash2(px >> 3, py) - 0.5) * 0.04
                    let seam = (lu < 0.02 || lu > 0.98 || lv < 0.02 || lv > 0.98)
                    let base = (seam ? 0.28 : 0.48) + brush + grain * 0.4
                    albedo[idx]     = clampByte(base * 0.94)
                    albedo[idx + 1] = clampByte(base * 0.98)
                    albedo[idx + 2] = clampByte(base * 1.05)
                    height[py * n + px] = seam ? 0.25 : (0.72 + brush)
                }
            }
        }

        // Convert height field to seamless tangent-space normal map.
        var normal = [UInt8](repeating: 255, count: n * n * 4)
        let strength: Float = 2.6
        for py in 0..<n {
            let ym = (py - 1 + n) % n
            let yp = (py + 1) % n
            for px in 0..<n {
                let xm = (px - 1 + n) % n
                let xp = (px + 1) % n
                let dx = (height[py * n + xp] - height[py * n + xm]) * strength
                let dy = (height[yp * n + px] - height[ym * n + px]) * strength
                let len = sqrtf(dx * dx + dy * dy + 1.0)
                let nx = -dx / len
                let ny = -dy / len
                let nz = 1.0 / len
                let off = (py * n + px) * 4
                normal[off]     = clampByte(nx * 0.5 + 0.5)
                normal[off + 1] = clampByte(ny * 0.5 + 0.5)
                normal[off + 2] = clampByte(nz * 0.5 + 0.5)
                normal[off + 3] = 255
            }
        }
        return (albedo, normal)
    }
}

/// Mutable per-instance configuration (pump power/head, valve openness, custom tint, block material).
public struct PartState: Equatable, Codable, Sendable {
    /// Whether a pump or a turbine runs (it does when unset).
    public var enabled: Bool?
    /// Pump target head in meters (overrides catalog default when set).
    public var headMeters: Float?
    /// How open a valve (open when unset) or a gate (shut when unset) is, `0...1`.
    public var openFraction: Float?
    /// Whether a valve acts as a one-way check valve.
    public var checkValve: Bool?
    /// Optional RGBA tint override.
    public var color: [Float]?
    /// Optional `BuildMaterial.rawValue` override for greedy-meshed structural blocks.
    public var material: UInt8?
    /// Structured Text (IEC 61131-3) source code stored on a `logic.plc` controller.
    public var program: String?
    /// Whether the PLC controller's program should auto-start and run on load.
    public var programRunning: Bool?
    /// Optional human-readable name for a PLC controller (used for `REMOTE('name.signal')` routing).
    public var controllerName: String?
    /// Custom touchscreen widget layout stored on a `logic.hmi` panel.
    public var hmiLayout: HMILayout?

    public init(
        enabled: Bool? = nil,
        headMeters: Float? = nil,
        openFraction: Float? = nil,
        checkValve: Bool? = nil,
        color: [Float]? = nil,
        material: UInt8? = nil,
        program: String? = nil,
        programRunning: Bool? = nil,
        controllerName: String? = nil,
        hmiLayout: HMILayout? = nil
    ) {
        self.enabled = enabled
        self.headMeters = headMeters
        self.openFraction = openFraction
        self.checkValve = checkValve
        self.color = color
        self.material = material
        self.program = program
        self.programRunning = programRunning
        self.controllerName = controllerName
        self.hmiLayout = hmiLayout
    }

    public var isEmpty: Bool {
        enabled == nil && headMeters == nil && openFraction == nil && checkValve == nil
            && color == nil && material == nil && program == nil
            && programRunning == nil && controllerName == nil && hmiLayout == nil
    }
}

/// One placed instance inside a `Construct`.
public struct PlacedPart: Equatable, Codable, Sendable {
    public var id: UInt32
    public var partId: String
    /// Anchor cell of local `(0, 0, 0)` in the construct's lattice.
    public var cell: Cell3
    public var rot: Orientation24
    public var state: PartState?

    public init(id: UInt32, partId: String, cell: Cell3, rot: Orientation24 = .identity, state: PartState? = nil) {
        self.id = id
        self.partId = partId
        self.cell = cell
        self.rot = rot
        self.state = state?.isEmpty == true ? nil : state
    }
}

/// A resolved port in construct-local cell space.
public struct WorldPort: Equatable, Hashable, Sendable {
    public var partInstanceId: UInt32
    public var portId: UInt8
    public var cell: Cell3
    public var dir: CardinalDir
    public var kind: PortKind
    public var diameter: Float

    /// The cell immediately outside this port's face.
    @inlinable
    public var neighborCell: Cell3 { cell + dir.delta }
}

/// A face-to-face connection between two compatible ports in the same construct.
public struct PortConnection: Equatable, Hashable, Sendable {
    public var partA: UInt32
    public var portA: UInt8
    public var partB: UInt32
    public var portB: UInt8
    public var kind: PortKind
    public var diameter: Float
}

/// A local gravity-aligned 0.25 m build grid holding modular parts.
public struct Construct: Equatable, Codable, Sendable {
    public var id: UInt32
    public var name: String
    /// Parent Voxel/Planet node ID, or `-1` for world space.
    public var hostNodeId: Int32
    /// Double-precision origin in host-local space (meters) for planetary precision.
    public var origin: [Double]
    /// Unit quaternion `[x, y, z, w]` aligning `+Y` to local gravity up.
    public var orientation: [Float]
    /// Lattice spacing in meters (default `0.25`).
    public var cellSize: Float
    public var parts: [PlacedPart]
    public var nextPartId: UInt32

    public init(
        id: UInt32,
        name: String = "Construct",
        hostNodeId: Int32 = -1,
        origin: SIMD3<Double> = .zero,
        orientation: Quat = .identity,
        cellSize: Float = kDefaultBuildCellSize,
        parts: [PlacedPart] = []
    ) {
        self.id = id
        self.name = name
        self.hostNodeId = hostNodeId
        self.origin = [origin.x, origin.y, origin.z]
        self.orientation = [orientation.x, orientation.y, orientation.z, orientation.w]
        self.cellSize = cellSize
        self.parts = parts
        self.nextPartId = (parts.map(\.id).max() ?? 0) + 1
    }

    public var originVec: SIMD3<Double> {
        origin.count == 3 ? SIMD3(origin[0], origin[1], origin[2]) : .zero
    }

    public var orientationQuat: Quat {
        orientation.count == 4
            ? Quat(x: orientation[0], y: orientation[1], z: orientation[2], w: orientation[3]).normalized
            : .identity
    }

    /// Rotate a double-precision offset by this construct's orientation.
    public func rotateToHost(_ v: SIMD3<Double>) -> SIMD3<Double> {
        let q = orientationQuat
        let qx = Double(q.x), qy = Double(q.y), qz = Double(q.z), qw = Double(q.w)
        // t = 2 * cross(q.xyz, v); v' = v + qw * t + cross(q.xyz, t)
        let tx = 2.0 * (qy * v.z - qz * v.y)
        let ty = 2.0 * (qz * v.x - qx * v.z)
        let tz = 2.0 * (qx * v.y - qy * v.x)
        return SIMD3(
            v.x + qw * tx + (qy * tz - qz * ty),
            v.y + qw * ty + (qz * tx - qx * tz),
            v.z + qw * tz + (qx * ty - qy * tx)
        )
    }

    /// Rotate a double-precision host-space offset into this construct's local frame.
    public func rotateToLocal(_ v: SIMD3<Double>) -> SIMD3<Double> {
        let q = orientationQuat.conjugate
        let qx = Double(q.x), qy = Double(q.y), qz = Double(q.z), qw = Double(q.w)
        let tx = 2.0 * (qy * v.z - qz * v.y)
        let ty = 2.0 * (qz * v.x - qx * v.z)
        let tz = 2.0 * (qx * v.y - qy * v.x)
        return SIMD3(
            v.x + qw * tx + (qy * tz - qz * ty),
            v.y + qw * ty + (qz * tx - qx * tz),
            v.z + qw * tz + (qx * ty - qy * tx)
        )
    }

    /// Host-local double-precision center of `cell`.
    public func cellCenterInHost(_ cell: Cell3) -> SIMD3<Double> {
        let cs = Double(cellSize)
        let local = SIMD3<Double>(
            (Double(cell.x) + 0.5) * cs,
            (Double(cell.y) + 0.5) * cs,
            (Double(cell.z) + 0.5) * cs
        )
        return originVec + rotateToHost(local)
    }

    /// Host-local double-precision transform matrix for a placed part, relative to `eye`
    /// so planetary rendering stays jitter-free.
    public func partMatrixRelative(to eye: SIMD3<Double>, part: PlacedPart) -> Mat4 {
        let pos = cellCenterInHost(part.cell) - eye
        let q = (orientationQuat * part.rot.quat).normalized
        return Mat4.translation(Vec3(Float(pos.x), Float(pos.y), Float(pos.z))) * q.matrix
    }

    /// Convert a host-local point into the nearest construct `Cell3`.
    public func hostPointToCell(_ hostPoint: SIMD3<Double>) -> Cell3 {
        let delta = hostPoint - originVec
        let q = orientationQuat.conjugate
        let qx = Double(q.x), qy = Double(q.y), qz = Double(q.z), qw = Double(q.w)
        let tx = 2.0 * (qy * delta.z - qz * delta.y)
        let ty = 2.0 * (qz * delta.x - qx * delta.z)
        let tz = 2.0 * (qx * delta.y - qy * delta.x)
        let local = SIMD3(
            delta.x + qw * tx + (qy * tz - qz * ty),
            delta.y + qw * ty + (qz * tx - qx * tz),
            delta.z + qw * tz + (qx * ty - qy * tx)
        )
        let inv = 1.0 / Double(cellSize)
        return Cell3(
            Int32(floor(local.x * inv)),
            Int32(floor(local.y * inv)),
            Int32(floor(local.z * inv))
        )
    }

    /// Occupied cells of `part` in construct lattice space.
    public func occupiedCells(of part: PlacedPart, catalog: PartCatalog) -> [Cell3] {
        guard let def = catalog[part.partId] else { return [part.cell] }
        return def.footprint.map { part.cell + part.rot.rotate($0) }
    }

    /// A box of a structure in host space, for the water to run into.
    public struct SolidBox: Equatable, Sendable {
        public var centre: SIMD3<Double>
        /// Unit axes, at right angles, and half the size along each.
        public var axes: [SIMD3<Double>]
        public var half: SIMD3<Double>
    }

    /// A placed part's gate opening, `0...1`; nil for a part without a panel.
    public func gateOpening(of part: PlacedPart, catalog: PartCatalog) -> Float? {
        guard catalog[part.partId]?.panel != nil else { return nil }
        return min(max(part.state?.openFraction ?? 0, 0), 1)
    }

    /// The boxes of every part that stops water: one for a part that fills
    /// its bounds, those it names as solid, or one for each of its cells.
    /// `openings` says where gates' panels are when that is not where they
    /// are set to be, by part id.
    public func solidBoxes(catalog: PartCatalog, openings: [UInt32: Float] = [:]) -> [SolidBox] {
        let axes = [SIMD3<Double>(1, 0, 0), SIMD3(0, 1, 0), SIMD3(0, 0, 1)].map(rotateToHost)
        let cs = Double(cellSize)
        func box(_ lo: Cell3, _ hi: Cell3, moved: SIMD3<Double> = .zero) -> SolidBox {
            let a = SIMD3(Double(lo.x), Double(lo.y), Double(lo.z)) + moved
            let b = SIMD3(Double(hi.x + 1), Double(hi.y + 1), Double(hi.z + 1)) + moved
            return SolidBox(centre: originVec + rotateToHost((a + b) * (0.5 * cs)), axes: axes, half: (b - a) * (0.5 * cs))
        }
        return parts.flatMap { part -> [SolidBox] in
            guard let def = catalog[part.partId], def.stopsWater else { return [] }
            if let solids = def.solids {
                func placed(_ cells: CellBox, moved: SIMD3<Double> = .zero) -> SolidBox {
                    let a = part.cell + part.rot.rotate(cells.lo), b = part.cell + part.rot.rotate(cells.hi)
                    return box(Cell3(min(a.x, b.x), min(a.y, b.y), min(a.z, b.z)),
                               Cell3(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z)), moved: moved)
                }
                var boxes = solids.map { placed($0) }
                if let panel = def.panel, let set = gateOpening(of: part, catalog: catalog) {
                    let up = part.rot.rotate(CardinalDir.posY).vector
                    let rise = Double(openings[part.id] ?? set) * Double(panel.travel)
                    boxes.append(placed(panel.cells, moved: SIMD3(Double(up.x), Double(up.y), Double(up.z)) * rise))
                }
                return boxes
            }
            let cells = occupiedCells(of: part, catalog: catalog)
            guard var lo = cells.first else { return [] }
            var hi = lo
            for c in cells {
                lo = Cell3(min(lo.x, c.x), min(lo.y, c.y), min(lo.z, c.z))
                hi = Cell3(max(hi.x, c.x), max(hi.y, c.y), max(hi.z, c.z))
            }
            let bounds = Int(hi.x - lo.x + 1) * Int(hi.y - lo.y + 1) * Int(hi.z - lo.z + 1)
            return Set(cells).count == bounds ? [box(lo, hi)] : cells.map { box($0, $0) }
        }
    }

    /// Resolved ports of `part` in construct lattice space.
    public func resolvedPorts(of part: PlacedPart, catalog: PartCatalog) -> [WorldPort] {
        guard let def = catalog[part.partId] else { return [] }
        return def.ports.map { p in
            WorldPort(
                partInstanceId: part.id,
                portId: p.id,
                cell: part.cell + part.rot.rotate(p.cell),
                dir: part.rot.rotate(p.dir),
                kind: p.kind,
                diameter: p.diameter
            )
        }
    }

    /// Build a sparse occupancy map `Cell3 -> PlacedPart.id`.
    public func occupancyMap(catalog: PartCatalog) -> [Cell3: UInt32] {
        var map: [Cell3: UInt32] = [:]
        map.reserveCapacity(parts.count * 2)
        for part in parts {
            for c in occupiedCells(of: part, catalog: catalog) {
                map[c] = part.id
            }
        }
        return map
    }

    /// Check whether placing `partId` at `(cell, rot)` collides with any existing part.
    public func canPlace(
        partId: String,
        at cell: Cell3,
        rot: Orientation24,
        catalog: PartCatalog,
        ignoring ignoredIds: Set<UInt32> = []
    ) -> Bool {
        guard let def = catalog[partId] else { return false }
        let occ = occupancyMap(catalog: catalog)
        for local in def.footprint {
            let worldCell = cell + rot.rotate(local)
            if let existing = occ[worldCell], !ignoredIds.contains(existing) {
                return false
            }
        }
        return true
    }

    /// Place a part if its footprint is free. Returns the newly created `PlacedPart`, or `nil` on collision.
    @discardableResult
    public mutating func place(
        partId: String,
        at cell: Cell3,
        rot: Orientation24 = .identity,
        state: PartState? = nil,
        catalog: PartCatalog
    ) -> PlacedPart? {
        guard canPlace(partId: partId, at: cell, rot: rot, catalog: catalog) else { return nil }
        let placed = PlacedPart(id: nextPartId, partId: partId, cell: cell, rot: rot, state: state)
        nextPartId += 1
        parts.append(placed)
        return placed
    }

    /// Collect occupied cells clipped to `[lo, hi]` (inclusive), skipping
    /// distant parts in O(1) via their box bounds so bulk previews and commits
    /// never rebuild the full construct occupancy map per slot.
    public func occupiedCells(in lo: Cell3, to hi: Cell3, catalog: PartCatalog) -> Set<Cell3> {
        var occ: Set<Cell3> = []
        for part in parts {
            guard let def = catalog[part.partId] else { continue }
            if let solids = def.solids, def.panel == nil {
                for box in solids {
                    let a = part.cell + part.rot.rotate(box.lo)
                    let b = part.cell + part.rot.rotate(box.hi)
                    let x0 = max(lo.x, min(a.x, b.x)), x1 = min(hi.x, max(a.x, b.x))
                    if x0 > x1 { continue }
                    let y0 = max(lo.y, min(a.y, b.y)), y1 = min(hi.y, max(a.y, b.y))
                    if y0 > y1 { continue }
                    let z0 = max(lo.z, min(a.z, b.z)), z1 = min(hi.z, max(a.z, b.z))
                    if z0 > z1 { continue }
                    for y in y0...y1 {
                        for z in z0...z1 {
                            for x in x0...x1 {
                                occ.insert(Cell3(x, y, z))
                            }
                        }
                    }
                }
            } else {
                for local in def.footprint {
                    let c = part.cell + part.rot.rotate(local)
                    if c.x >= lo.x && c.x <= hi.x && c.y >= lo.y && c.y <= hi.y && c.z >= lo.z && c.z <= hi.z {
                        occ.insert(c)
                    }
                }
            }
        }
        return occ
    }

    /// Place multiple instances of the same part in one pass without rebuilding
    /// occupancy on every part. Returns the number of parts placed.
    @discardableResult
    public mutating func placeBulk(
        partId: String,
        cells: [Cell3],
        rot: Orientation24 = .identity,
        state: PartState? = nil,
        catalog: PartCatalog
    ) -> Int {
        guard !cells.isEmpty, let def = catalog[partId] else { return 0 }
        let rotated = def.footprint.map { rot.rotate($0) }
        guard let firstRot = rotated.first else { return 0 }
        var rLo = firstRot, rHi = firstRot
        for r in rotated {
            rLo = Cell3(min(rLo.x, r.x), min(rLo.y, r.y), min(rLo.z, r.z))
            rHi = Cell3(max(rHi.x, r.x), max(rHi.y, r.y), max(rHi.z, r.z))
        }
        var bLo = cells[0] + rLo, bHi = cells[0] + rHi
        for cell in cells {
            bLo = Cell3(min(bLo.x, cell.x + rLo.x), min(bLo.y, cell.y + rLo.y), min(bLo.z, cell.z + rLo.z))
            bHi = Cell3(max(bHi.x, cell.x + rHi.x), max(bHi.y, cell.y + rHi.y), max(bHi.z, cell.z + rHi.z))
        }
        var occ = occupiedCells(in: bLo, to: bHi, catalog: catalog)
        var placedCount = 0
        for cell in cells {
            var free = true
            for r in rotated {
                if occ.contains(cell + r) {
                    free = false
                    break
                }
            }
            guard free else { continue }
            for r in rotated {
                occ.insert(cell + r)
            }
            let placed = PlacedPart(id: nextPartId, partId: partId, cell: cell, rot: rot, state: state)
            nextPartId += 1
            parts.append(placed)
            placedCount += 1
        }
        return placedCount
    }

    /// Remove a placed part by ID. Returns the removed part if found.
    @discardableResult
    public mutating func remove(partInstanceId: UInt32) -> PlacedPart? {
        guard let idx = parts.firstIndex(where: { $0.id == partInstanceId }) else { return nil }
        return parts.remove(at: idx)
    }

    /// Compute all face-to-face compatible port connections inside this construct.
    public func portConnections(catalog: PartCatalog) -> [PortConnection] {
        // Index every port by (cell, dir) for O(N) face-to-face lookup.
        struct FaceKey: Hashable {
            let cell: Cell3
            let dir: CardinalDir
        }
        var byFace: [FaceKey: WorldPort] = [:]
        byFace.reserveCapacity(parts.count * 2)
        var allPorts: [WorldPort] = []
        for part in parts {
            for wp in resolvedPorts(of: part, catalog: catalog) {
                byFace[FaceKey(cell: wp.cell, dir: wp.dir)] = wp
                allPorts.append(wp)
            }
        }
        var connections: [PortConnection] = []
        for a in allPorts {
            let matchKey = FaceKey(cell: a.neighborCell, dir: a.dir.opposite)
            guard let b = byFace[matchKey] else { continue }
            guard a.partInstanceId < b.partInstanceId else { continue }
            guard a.kind == b.kind else { continue }
            // Water ports require matching diameter (or within 1 mm tolerance).
            if a.kind == .water && abs(a.diameter - b.diameter) > 1e-3 { continue }
            connections.append(PortConnection(
                partA: a.partInstanceId,
                portA: a.portId,
                partB: b.partInstanceId,
                portB: b.portId,
                kind: a.kind,
                diameter: min(a.diameter, b.diameter)
            ))
        }
        return connections
    }

    /// Return all open (unconnected) ports in this construct, optionally filtered by `PortKind`.
    public func openPorts(catalog: PartCatalog, kind: PortKind? = nil) -> [WorldPort] {
        let conns = portConnections(catalog: catalog)
        struct Endpoint: Hashable { let part: UInt32; let port: UInt8 }
        var used: Set<Endpoint> = []
        used.reserveCapacity(conns.count * 2)
        for c in conns {
            used.insert(Endpoint(part: c.partA, port: c.portA))
            used.insert(Endpoint(part: c.partB, port: c.portB))
        }
        var result: [WorldPort] = []
        for part in parts {
            for wp in resolvedPorts(of: part, catalog: catalog) {
                if let kind, wp.kind != kind { continue }
                if !used.contains(Endpoint(part: wp.partInstanceId, port: wp.portId)) {
                    result.append(wp)
                }
            }
        }
        return result
    }

    /// Compute a gravity-aligned construct orientation for a point on a planet surface.
    public static func planetOrientation(up: Vec3, yawRadians: Float = 0) -> Quat {
        let u = up.normalized
        // Pick a stable reference forward not parallel to up.
        let ref = abs(u.y) < 0.99 ? Vec3(0, 1, 0) : Vec3(1, 0, 0)
        let right = ref.cross(u).normalized
        let forward = right.cross(u).normalized
        let baseMat = Mat4(
            Vec4(right.x, right.y, right.z, 0),
            Vec4(u.x, u.y, u.z, 0),
            Vec4(forward.x, forward.y, forward.z, 0),
            Vec4(0, 0, 0, 1)
        )
        let baseQ = Quat(rotationMatrix: baseMat)
        if abs(yawRadians) < 1e-6 { return baseQ }
        return (Quat.axisAngle(u, yawRadians) * baseQ).normalized
    }
}
