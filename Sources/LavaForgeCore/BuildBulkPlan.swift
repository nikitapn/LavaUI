import Foundation
import LavaForgeMath

/// The 2D plane along which a bulk structural drag tiles blocks.
public enum BuildBulkPlane: String, CaseIterable, Equatable, Sendable {
    /// Horizontal floor/deck plane (tiles along X and Z).
    case xz
    /// Vertical wall plane facing ±Z (tiles along X and Y).
    case xy
    /// Vertical wall plane facing ±X (tiles along Z and Y).
    case zy

    /// Next plane in the cycle (`XZ → XY → ZY → XZ`), bound to `Tab` mid-drag.
    public var next: BuildBulkPlane {
        switch self {
        case .xz: .xy
        case .xy: .zy
        case .zy: .xz
        }
    }

    /// Natural drag plane for the face the user started dragging on.
    public static func forSnapFace(_ face: CardinalDir?) -> BuildBulkPlane {
        switch face {
        case .posZ, .negZ: .xy
        case .posX, .negX: .zy
        case .posY, .negY, nil: .xz
        }
    }
}

/// One slot in a bulk placement drag plan.
public struct BuildBulkItem: Equatable, Sendable {
    public var cell: Cell3
    public var isValid: Bool

    public init(cell: Cell3, isValid: Bool) {
        self.cell = cell
        self.isValid = isValid
    }
}

/// Pure-Swift bulk placement plan for tiling simple structural blocks in 1D/2D
/// rows, platforms, or vertical stacks during a single LMB drag.
public struct BuildBulkPlan: Equatable, Sendable {
    public var partId: String
    public var rot: Orientation24
    public var cellSize: Float
    public var startCell: Cell3
    /// Rotated footprint extent in cells along each construct axis (always >= 1).
    public var stride: Cell3
    /// Inclusive slot counts along each axis (always >= 1).
    public var dimensions: Cell3
    /// All planned slots (valid slots are placed on release; invalid slots preview in red).
    public var items: [BuildBulkItem]
    /// Overall occupied cell bounding box across all items (inclusive).
    public var boundsMin: Cell3
    public var boundsMax: Cell3

    public var validCount: Int { items.reduce(0) { $0 + ($1.isValid ? 1 : 0) } }

    /// Compute the rotated footprint bounds `(lo, hi)` and tiling stride for `def` at `rot`.
    public static func rotatedBounds(of def: PartDef, rot: Orientation24) -> (lo: Cell3, hi: Cell3, stride: Cell3) {
        let cells = def.footprint.isEmpty ? [Cell3.zero] : def.footprint
        var lo = rot.rotate(cells[0])
        var hi = lo
        for c in cells {
            let r = rot.rotate(c)
            lo = Cell3(min(lo.x, r.x), min(lo.y, r.y), min(lo.z, r.z))
            hi = Cell3(max(hi.x, r.x), max(hi.y, r.y), max(hi.z, r.z))
        }
        let stride = Cell3(
            max(1, hi.x - lo.x + 1),
            max(1, hi.y - lo.y + 1),
            max(1, hi.z - lo.z + 1)
        )
        return (lo, hi, stride)
    }

    /// Project a construct-local ray from `(origin, dir)` onto the active 2D
    /// drag `plane` (`xz`, `xy`, or `zy`) passing through the anchor block's
    /// center.
    public static func targetCell(
        startCell: Cell3,
        rot: Orientation24,
        cellSize: Float,
        part: PartDef,
        plane: BuildBulkPlane = .xz,
        localRayOrigin o: SIMD3<Double>,
        localRayDir d: SIMD3<Double>
    ) -> Cell3 {
        let (lo, hi, _) = rotatedBounds(of: part, rot: rot)
        let cs = Double(cellSize)
        let midX = (Double(startCell.x) + Double(lo.x + hi.x) * 0.5) * cs
        let midY = (Double(startCell.y) + Double(lo.y + hi.y) * 0.5) * cs
        let midZ = (Double(startCell.z) + Double(lo.z + hi.z) * 0.5) * cs

        func clampCellDelta(_ deltaMeters: Double) -> Int32? {
            let raw = (deltaMeters / cs).rounded()
            guard raw.isFinite else { return nil }
            return Int32(max(-4096.0, min(4096.0, raw)))
        }

        switch plane {
        case .xz:
            if abs(d.y) > 1e-4 {
                let t = (midY - o.y) / d.y
                if t.isFinite && t > 0.05 && t < 180.0 {
                    let hit = o + d * t
                    if let dx = clampCellDelta(hit.x - midX), let dz = clampCellDelta(hit.z - midZ) {
                        return Cell3(startCell.x &+ dx, startCell.y, startCell.z &+ dz)
                    }
                }
            }
        case .xy:
            if abs(d.z) > 1e-4 {
                let t = (midZ - o.z) / d.z
                if t.isFinite && t > 0.05 && t < 180.0 {
                    let hit = o + d * t
                    if let dx = clampCellDelta(hit.x - midX), let dy = clampCellDelta(hit.y - midY) {
                        return Cell3(startCell.x &+ dx, startCell.y &+ dy, startCell.z)
                    }
                }
            }
        case .zy:
            if abs(d.x) > 1e-4 {
                let t = (midX - o.x) / d.x
                if t.isFinite && t > 0.05 && t < 180.0 {
                    let hit = o + d * t
                    if let dz = clampCellDelta(hit.z - midZ), let dy = clampCellDelta(hit.y - midY) {
                        return Cell3(startCell.x, startCell.y &+ dy, startCell.z &+ dz)
                    }
                }
            }
        }

        return startCell
    }

    /// Build a tiled bulk placement plan from `startCell` to `endCell`.
    public static func plan(
        partId: String,
        startCell: Cell3,
        endCell: Cell3,
        rot: Orientation24,
        cellSize: Float = kDefaultBuildCellSize,
        construct: Construct?,
        catalog: PartCatalog,
        maxCount: Int = 256
    ) -> BuildBulkPlan? {
        guard let def = catalog[partId] else { return nil }
        let (lo, hi, stride) = rotatedBounds(of: def, rot: rot)

        func signedSteps(delta: Int32, step: Int32) -> Int32 {
            guard step > 0 else { return 0 }
            // Round toward nearest whole block step (half-block threshold feels crisp).
            if delta >= 0 {
                return (delta + step / 2) / step
            } else {
                return -((-delta + step / 2) / step)
            }
        }

        let cap = max(1, maxCount)
        let maxStep = Int32(cap - 1)
        var sx = max(-maxStep, min(maxStep, signedSteps(delta: endCell.x &- startCell.x, step: stride.x)))
        var sy = max(-maxStep, min(maxStep, signedSteps(delta: endCell.y &- startCell.y, step: stride.y)))
        var sz = max(-maxStep, min(maxStep, signedSteps(delta: endCell.z &- startCell.z, step: stride.z)))

        // Clamp total block count to `maxCount` by shrinking the longest axis first.
        while Int(abs(sx) + 1) * Int(abs(sy) + 1) * Int(abs(sz) + 1) > cap {
            if abs(sx) >= abs(sy) && abs(sx) >= abs(sz) && sx != 0 {
                sx += sx > 0 ? -1 : 1
            } else if abs(sz) >= abs(sy) && sz != 0 {
                sz += sz > 0 ? -1 : 1
            } else if sy != 0 {
                sy += sy > 0 ? -1 : 1
            } else {
                break
            }
        }

        let xRange: [Int32] = sx >= 0 ? Array(0...sx) : Array(Swift.stride(from: 0, through: sx, by: -1))
        let yRange: [Int32] = sy >= 0 ? Array(0...sy) : Array(Swift.stride(from: 0, through: sy, by: -1))
        let zRange: [Int32] = sz >= 0 ? Array(0...sz) : Array(Swift.stride(from: 0, through: sz, by: -1))

        let minIX = min(0, sx), maxIX = max(0, sx)
        let minIY = min(0, sy), maxIY = max(0, sy)
        let minIZ = min(0, sz), maxIZ = max(0, sz)
        let bMin = Cell3(
            startCell.x &+ minIX &* stride.x &+ lo.x,
            startCell.y &+ minIY &* stride.y &+ lo.y,
            startCell.z &+ minIZ &* stride.z &+ lo.z
        )
        let bMax = Cell3(
            startCell.x &+ maxIX &* stride.x &+ hi.x,
            startCell.y &+ maxIY &* stride.y &+ hi.y,
            startCell.z &+ maxIZ &* stride.z &+ hi.z
        )

        // Query occupied cells ONCE clipped to the bulk bounding box (O(nearby parts)),
        // instead of rebuilding the full construct occupancy map on every slot.
        let occ: Set<Cell3> = construct?.occupiedCells(in: bMin, to: bMax, catalog: catalog) ?? []
        let rotatedFootprint = def.footprint.map { rot.rotate($0) }

        var items: [BuildBulkItem] = []
        items.reserveCapacity(xRange.count * yRange.count * zRange.count)

        for iy in yRange {
            for iz in zRange {
                for ix in xRange {
                    let cell = Cell3(
                        startCell.x &+ ix &* stride.x,
                        startCell.y &+ iy &* stride.y,
                        startCell.z &+ iz &* stride.z
                    )
                    var valid = true
                    if !occ.isEmpty {
                        for r in rotatedFootprint {
                            if occ.contains(cell + r) {
                                valid = false
                                break
                            }
                        }
                    }
                    items.append(BuildBulkItem(cell: cell, isValid: valid))
                }
            }
        }

        return BuildBulkPlan(
            partId: partId,
            rot: rot,
            cellSize: cellSize,
            startCell: startCell,
            stride: stride,
            dimensions: Cell3(Int32(xRange.count), Int32(yRange.count), Int32(zRange.count)),
            items: items,
            boundsMin: bMin,
            boundsMax: bMax
        )
    }
}
