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

    /// Rotate this orientation by +90° around the construct's +Y axis (yaw).
    public func rotatedYaw90() -> Orientation24 { Self.rotY90 * self }
    /// Rotate this orientation by +90° around the construct's +X axis (pitch).
    public func rotatedPitch90() -> Orientation24 { Self.rotX90 * self }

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
            case .motor(let volts, let watts, let inrush, _):
                rows.append(("Power", String(format: "%.0f V · %.0f kW · %.0f× to start", volts, watts / 1000, inrush)))
            case .generator(let volts, let maxWatts):
                rows.append(("Power", String(format: "%.0f V · %.0f kW from oil", volts, maxWatts / 1000)))
            case .battery(let volts, let watts, let joules):
                rows.append(("Power", String(format: "%.0f V · %.0f kW · holds %.0f kWh", volts, watts / 1000, joules / 3.6e6)))
            case .solar(let volts, let maxWatts, _):
                rows.append(("Power", String(format: "%.0f V · %.0f kW in full sun", volts, maxWatts / 1000)))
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
}
