#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

import Foundation
import LavaForgeMath

// MARK: - Raycasting & 3-Tier Snapping for Build Mode

/// Hit result against an existing placed part inside a `Construct`.
public struct ConstructPartHit: Equatable, Sendable {
    public var constructId: UInt32
    public var partInstanceId: UInt32
    public var cell: Cell3
    public var faceNormal: CardinalDir
    public var distance: Float
    public var hostPoint: SIMD3<Double>
}

/// Candidate placement produced by `BuildSnapper` for ghost preview & commit.
public struct BuildCandidate: Equatable, Sendable {
    public enum Anchor: Equatable, Sendable {
        /// Place into an existing construct.
        case existingConstruct(UInt32)
        /// Create a new construct anchored at `(hostNodeId, origin, orientation)`.
        case newConstruct(hostNodeId: Int32, origin: SIMD3<Double>, orientation: Quat)
    }

    public enum SnapKind: Equatable, Sendable {
        case port(targetPartId: UInt32, targetPortId: UInt8, ghostPortId: UInt8)
        case constructGrid
        case terrain
    }

    public var anchor: Anchor
    public var cell: Cell3
    public var rot: Orientation24
    public var partId: String
    public var snapKind: SnapKind
    /// True if all footprint cells are unoccupied (and valid).
    public var isValid: Bool
    /// Host-local center of the anchor cell `(0,0,0)` for debug/preview overlays.
    public var hostPreviewCenter: SIMD3<Double>
    /// Orientation of the construct frame in host space.
    public var hostConstructOrientation: Quat
    /// Cell size in meters.
    public var cellSize: Float
    /// Face normal of the existing part this candidate snapped onto, if any.
    public var snapFace: CardinalDir? = nil
}

/// Portable 3-tier build snapper:
/// 1. Port-to-port snap (highest priority, face-to-face compatible ports)
/// 2. Construct grid snap (adjacent cell to hit part face, quantized to `snapCells`)
/// 3. Terrain anchor snap (flat world -> default Construct #1; planet -> gravity-aligned Construct)
public enum BuildSnapper {

    /// Raycast in host-local space against all placed parts across `constructs`.
    public static func raycastParts(
        rayOrigin: SIMD3<Double>,
        rayDir: SIMD3<Double>,
        constructs: [Construct],
        catalog: PartCatalog,
        maxDistance: Double = 250.0
    ) -> ConstructPartHit? {
        var best: ConstructPartHit?
        var bestT = maxDistance

        for construct in constructs where !construct.parts.isEmpty {
            let cs = Double(construct.cellSize)
            let invCs = 1.0 / cs
            let localOrigin = hostToConstructLocal(rayOrigin, construct: construct)
            let localDir = rotateHostToConstruct(rayDir, construct: construct)
            let ray = Ray(
                origin: Vec3(Float(localOrigin.x * invCs), Float(localOrigin.y * invCs), Float(localOrigin.z * invCs)),
                direction: Vec3(Float(localDir.x), Float(localDir.y), Float(localDir.z))
            )

            for part in construct.parts {
                for cell in construct.occupiedCells(of: part, catalog: catalog) {
                    let lo = Vec3(Float(cell.x), Float(cell.y), Float(cell.z))
                    let hi = lo + Vec3(1, 1, 1)
                    guard let tCells = ray.hit(Box(min: lo, max: hi)) else { continue }
                    let tMeters = Double(tCells) * cs
                    guard tMeters >= 0 && tMeters < bestT else { continue }

                    let hitInCells = ray.origin + ray.direction * tCells
                    let face = nearestFaceNormal(hitInCells: hitInCells, cell: cell)
                    let hostPt = rayOrigin + rayDir * tMeters
                    bestT = tMeters
                    best = ConstructPartHit(
                        constructId: construct.id,
                        partInstanceId: part.id,
                        cell: cell,
                        faceNormal: face,
                        distance: Float(tMeters),
                        hostPoint: hostPt
                    )
                }
            }
        }
        return best
    }

    /// A construct's parts with a cell between two, both included. It may
    /// give more than those.
    public typealias PartsAround = (_ construct: UInt32, _ lo: Cell3, _ hi: Cell3) -> [PlacedPart]

    /// How far from the ray a port still catches the ghost, `t` metres along
    /// it: farther when the camera is farther away.
    public static func portReach(cellSize: Double, at t: Double) -> Double { max(cellSize * 1.15, t * 0.025) }
    /// How far along the ray ports catch it, metres.
    public static let portRange = 120.0

    /// Compute the best placement candidate for `partId` given a ray and optional terrain hit.
    ///
    /// With `around`, the constructs need to have no other parts than those
    /// near the ray, and those next to them; it gives the parts that may be
    /// in the ghost's way.
    public static func snap(
        partId: String,
        requestedRot: Orientation24,
        portIndex: UInt8,
        snapCells: Int32,
        rayOrigin: SIMD3<Double>,
        rayDir: SIMD3<Double>,
        constructs: [Construct],
        catalog: PartCatalog,
        terrainHit: (hostNodeId: Int32, hostPoint: SIMD3<Double>, isPlanet: Bool)? = nil,
        around: PartsAround? = nil
    ) -> BuildCandidate? {
        guard let def = catalog[partId] else { return nil }
        func fits(_ construct: Construct, at cell: Cell3) -> Bool {
            self.fits(def, at: cell, rot: requestedRot, in: construct, catalog: catalog, around: around)
        }
        let step = max(Int32(1), snapCells)

        // 1. Port-to-port snap: check open compatible ports close to the cursor ray.
        if !def.ports.isEmpty {
            if let portCandidate = snapToNearestOpenPort(
                def: def,
                requestedRot: requestedRot,
                portIndex: portIndex,
                rayOrigin: rayOrigin,
                rayDir: rayDir,
                constructs: constructs,
                catalog: catalog,
                around: around
            ) {
                return portCandidate
            }
        }

        // 2. Construct grid snap: raycast placed parts and snap adjacent to the hit face.
        if let hit = raycastParts(
            rayOrigin: rayOrigin,
            rayDir: rayDir,
            constructs: constructs,
            catalog: catalog
        ), let construct = constructs.first(where: { $0.id == hit.constructId }),
           let hitPart = construct.parts.first(where: { $0.id == hit.partInstanceId }),
           !isBuried(hit, footing: catalog[hitPart.partId]?.footing, rayOrigin: rayOrigin, terrain: terrainHit?.hostPoint) {
            let rawCell = hit.cell + hit.faceNormal.delta
            // Shift anchor so the ghost's rotated footprint doesn't protrude back into the hit face.
            var anchorCell = offsetOutwardFromFace(
                targetCell: rawCell,
                faceNormal: hit.faceNormal,
                footprint: def.footprint,
                rot: requestedRot
            )
            if def.footing != nil, catalog[hitPart.partId]?.footing != nil {
                anchorCell = alignToWall(
                    anchorCell, face: hit.faceNormal, cursor: hit.cell, footprint: def.footprint, rot: requestedRot,
                    wall: construct.occupiedCells(of: hitPart, catalog: catalog)
                )
            }
            let valid = fits(construct, at: anchorCell)
            return BuildCandidate(
                anchor: .existingConstruct(construct.id),
                cell: anchorCell,
                rot: requestedRot,
                partId: partId,
                snapKind: .constructGrid,
                isValid: valid,
                hostPreviewCenter: construct.cellCenterInHost(anchorCell),
                hostConstructOrientation: construct.orientationQuat,
                cellSize: construct.cellSize,
                snapFace: hit.faceNormal
            )
        }

        // 3. Terrain anchor snap.
        guard let terrain = terrainHit else { return nil }

        // On flat terrain, reuse an existing world/host-aligned construct if one exists.
        if !terrain.isPlanet,
           let existing = constructs.first(where: { $0.hostNodeId == terrain.hostNodeId }) {
            let raw = existing.hostPointToCell(terrain.hostPoint)
            let snapped = Cell3(
                quantize(raw.x, step: step),
                raw.y,
                quantize(raw.z, step: step)
            )
            let anchorCell = liftAboveFloor(cell: snapped, footprint: def.footprint, rot: requestedRot, footing: def.footing)
            let valid = fits(existing, at: anchorCell)
            return BuildCandidate(
                anchor: .existingConstruct(existing.id),
                cell: anchorCell,
                rot: requestedRot,
                partId: partId,
                snapKind: .terrain,
                isValid: valid,
                hostPreviewCenter: existing.cellCenterInHost(anchorCell),
                hostConstructOrientation: existing.orientationQuat,
                cellSize: existing.cellSize
            )
        }

        // On planets, if within 16 m of an existing construct on the same planet, join its grid.
        if terrain.isPlanet {
            var nearest: (Construct, Double)?
            for c in constructs where c.hostNodeId == terrain.hostNodeId {
                let d = (terrain.hostPoint - c.originVec)
                let dist = sqrt(d.x * d.x + d.y * d.y + d.z * d.z)
                if dist < 16.0 && (nearest == nil || dist < nearest!.1) {
                    nearest = (c, dist)
                }
            }
            if let (existing, _) = nearest {
                let raw = existing.hostPointToCell(terrain.hostPoint)
                let snapped = Cell3(
                    quantize(raw.x, step: step),
                    raw.y,
                    quantize(raw.z, step: step)
                )
                let anchorCell = liftAboveFloor(cell: snapped, footprint: def.footprint, rot: requestedRot, footing: def.footing)
                let valid = fits(existing, at: anchorCell)
                return BuildCandidate(
                    anchor: .existingConstruct(existing.id),
                    cell: anchorCell,
                    rot: requestedRot,
                    partId: partId,
                    snapKind: .terrain,
                    isValid: valid,
                    hostPreviewCenter: existing.cellCenterInHost(anchorCell),
                    hostConstructOrientation: existing.orientationQuat,
                    cellSize: existing.cellSize
                )
            }
        }

        // Otherwise create a new construct anchored on the terrain surface.
        let cs = kDefaultBuildCellSize
        let origin: SIMD3<Double>
        let orientation: Quat
        let startCell: Cell3
        if terrain.isPlanet {
            let up = Vec3(Float(terrain.hostPoint.x), Float(terrain.hostPoint.y), Float(terrain.hostPoint.z)).normalized
            orientation = Construct.planetOrientation(up: up)
            origin = terrain.hostPoint
            startCell = liftAboveFloor(cell: .zero, footprint: def.footprint, rot: requestedRot, footing: def.footing)
        } else {
            orientation = .identity
            origin = .zero
            let inv = 1.0 / Double(cs)
            let raw = Cell3(
                Int32(floor(terrain.hostPoint.x * inv)),
                Int32(floor(terrain.hostPoint.y * inv)),
                Int32(floor(terrain.hostPoint.z * inv))
            )
            let snapped = Cell3(quantize(raw.x, step: step), raw.y, quantize(raw.z, step: step))
            startCell = liftAboveFloor(cell: snapped, footprint: def.footprint, rot: requestedRot, footing: def.footing)
        }
        let tempConstruct = Construct(
            id: 0,
            hostNodeId: terrain.hostNodeId,
            origin: origin,
            orientation: orientation,
            cellSize: cs
        )
        return BuildCandidate(
            anchor: .newConstruct(hostNodeId: terrain.hostNodeId, origin: origin, orientation: orientation),
            cell: startCell,
            rot: requestedRot,
            partId: partId,
            snapKind: .terrain,
            isValid: true,
            hostPreviewCenter: tempConstruct.cellCenterInHost(startCell),
            hostConstructOrientation: orientation,
            cellSize: cs
        )
    }

    // MARK: - Port-to-Port Snapping Helper

    private static func snapToNearestOpenPort(
        def: PartDef,
        requestedRot: Orientation24,
        portIndex: UInt8,
        rayOrigin: SIMD3<Double>,
        rayDir: SIMD3<Double>,
        constructs: [Construct],
        catalog: PartCatalog,
        around: PartsAround?
    ) -> BuildCandidate? {
        struct BestMatch {
            let construct: Construct
            let targetPort: WorldPort
            let ghostPort: PortDef
            let score: Double
        }

        var best: BestMatch?
        let preferredIdx = Int(portIndex) % def.ports.count

        for construct in constructs where !construct.parts.isEmpty {
            let cs = Double(construct.cellSize)
            for open in construct.openPorts(catalog: catalog) {
                // Find a compatible port on the ghost part (preferring `portIndex`).
                var matchedGhostPort: PortDef?
                for offset in 0..<def.ports.count {
                    let gp = def.ports[(preferredIdx + offset) % def.ports.count]
                    guard gp.kind == open.kind else { continue }
                    if gp.kind == .water && abs(gp.diameter - open.diameter) > 1e-3 { continue }
                    matchedGhostPort = gp
                    break
                }
                guard let ghostPort = matchedGhostPort else { continue }

                // Port face center in host space.
                let cellCenter = construct.cellCenterInHost(open.cell)
                let faceOffset = construct.rotateToHost(
                    SIMD3<Double>(Double(open.dir.vector.x), Double(open.dir.vector.y), Double(open.dir.vector.z)) * (cs * 0.5)
                )
                let portPos = cellCenter + faceOffset

                // Distance from portPos to cursor ray.
                let toPort = portPos - rayOrigin
                let t = toPort.x * rayDir.x + toPort.y * rayDir.y + toPort.z * rayDir.z
                guard t > 0.05 && t < portRange else { continue }
                let closest = rayOrigin + rayDir * t
                let diff = portPos - closest
                let perpDist = sqrt(diff.x * diff.x + diff.y * diff.y + diff.z * diff.z)
                guard perpDist <= portReach(cellSize: cs, at: t) else { continue }

                let score = perpDist + t * 0.002
                if best == nil || score < best!.score {
                    best = BestMatch(construct: construct, targetPort: open, ghostPort: ghostPort, score: score)
                }
            }
        }

        guard let match = best else { return nil }

        // Choose among the 4 orientations that align `ghostPort.dir -> targetPort.dir.opposite`.
        let desiredDir = match.targetPort.dir.opposite
        let candidates = Orientation24.matching(localDir: match.ghostPort.dir, to: desiredDir)
        // Use `requestedRot` to pick the roll index (0..3) deterministically so pressing `R` rolls cleanly.
        let rollIdx = Int(requestedRot.rawValue) % candidates.count
        var chosenRot = candidates[rollIdx]
        var chosenCell = match.targetPort.neighborCell - chosenRot.rotate(match.ghostPort.cell)
        var valid = fits(def, at: chosenCell, rot: chosenRot, in: match.construct, catalog: catalog, around: around)

        // If the preferred roll collides, fall back to the first non-colliding roll if any.
        if !valid {
            for k in 1..<candidates.count {
                let altRot = candidates[(rollIdx + k) % candidates.count]
                let altCell = match.targetPort.neighborCell - altRot.rotate(match.ghostPort.cell)
                if fits(def, at: altCell, rot: altRot, in: match.construct, catalog: catalog, around: around) {
                    chosenRot = altRot
                    chosenCell = altCell
                    valid = true
                    break
                }
            }
        }

        return BuildCandidate(
            anchor: .existingConstruct(match.construct.id),
            cell: chosenCell,
            rot: chosenRot,
            partId: def.id,
            snapKind: .port(
                targetPartId: match.targetPort.partInstanceId,
                targetPortId: match.targetPort.portId,
                ghostPortId: match.ghostPort.id
            ),
            isValid: valid,
            hostPreviewCenter: match.construct.cellCenterInHost(chosenCell),
            hostConstructOrientation: match.construct.orientationQuat,
            cellSize: match.construct.cellSize
        )
    }

    private static func fits(
        _ def: PartDef, at cell: Cell3, rot: Orientation24, in construct: Construct, catalog: PartCatalog, around: PartsAround?
    ) -> Bool {
        var construct = construct
        if let around {
            let cells = def.footprint.map { cell + rot.rotate($0) }
            guard var lo = cells.first else { return true }
            var hi = lo
            for c in cells {
                lo = Cell3(min(lo.x, c.x), min(lo.y, c.y), min(lo.z, c.z))
                hi = Cell3(max(hi.x, c.x), max(hi.y, c.y), max(hi.z, c.z))
            }
            construct.parts = around(construct.id, lo, hi)
        }
        return construct.canPlace(partId: def.id, at: cell, rot: rot, catalog: catalog)
    }

    // MARK: - Math Helpers

    private static func quantize(_ v: Int32, step: Int32) -> Int32 {
        guard step > 1 else { return v }
        if v >= 0 { return (v / step) * step }
        return ((v - step + 1) / step) * step
    }

    private static func liftAboveFloor(cell: Cell3, footprint: [Cell3], rot: Orientation24, footing: Int32?) -> Cell3 {
        var minY: Int32 = 0
        for local in footprint {
            minY = min(minY, rot.rotate(local).y)
        }
        // Lying on its side a wall has no footing.
        let sunk = rot.rotate(CardinalDir.posY) == .posY ? footing ?? 0 : 0
        return Cell3(cell.x, cell.y - minY - sunk, cell.z)
    }

    /// Whether the ray met a part's footing under the ground it points at.
    private static func isBuried(
        _ hit: ConstructPartHit, footing: Int32?, rayOrigin: SIMD3<Double>, terrain: SIMD3<Double>?
    ) -> Bool {
        guard footing != nil, let terrain else { return false }
        let d = terrain - rayOrigin
        return Double(hit.distance) > (d * d).sum().squareRoot() + 0.25
    }

    /// Lines a wall up with the one it is put against: feet level beside it,
    /// and across the face at whichever end or the middle is nearest the
    /// cursor (all the same when they are equally thick).
    private static func alignToWall(
        _ anchor: Cell3, face: CardinalDir, cursor: Cell3, footprint: [Cell3], rot: Orientation24, wall: [Cell3]
    ) -> Cell3 {
        let ghost = footprint.map { rot.rotate($0) }
        func aligned(_ axis: KeyPath<Cell3, Int32>) -> Int32 {
            let lo = wall.map { $0[keyPath: axis] }.min()!, hi = wall.map { $0[keyPath: axis] }.max()!
            let a = ghost.map { $0[keyPath: axis] }.min()!, b = ghost.map { $0[keyPath: axis] }.max()!
            let first = lo - a, last = hi - b
            let at = 2 * cursor[keyPath: axis] - (a + b) // twice the anchor that centres the ghost on the cursor
            return [first, last, (first + last) / 2].min { abs(2 * $0 - at) < abs(2 * $1 - at) }!
        }
        var out = anchor
        if face != .posX, face != .negX { out.x = aligned(\.x) }
        if face != .posZ, face != .negZ { out.z = aligned(\.z) }
        if face != .posY, face != .negY { out.y = wall.map(\.y).min()! - ghost.map(\.y).min()! }
        return out
    }

    private static func offsetOutwardFromFace(
        targetCell: Cell3,
        faceNormal: CardinalDir,
        footprint: [Cell3],
        rot: Orientation24
    ) -> Cell3 {
        // Ensure every rotated footprint cell lies on the outward side of `targetCell` along `faceNormal`.
        var minProj: Int32 = 0
        let n = faceNormal.delta
        for local in footprint {
            let r = rot.rotate(local)
            let proj = r.x * n.x + r.y * n.y + r.z * n.z
            minProj = min(minProj, proj)
        }
        return targetCell - n * minProj
    }

    private static func nearestFaceNormal(hitInCells: Vec3, cell: Cell3) -> CardinalDir {
        let local = hitInCells - Vec3(Float(cell.x) + 0.5, Float(cell.y) + 0.5, Float(cell.z) + 0.5)
        let ax = abs(local.x), ay = abs(local.y), az = abs(local.z)
        if ax >= ay && ax >= az {
            return local.x >= 0 ? .posX : .negX
        } else if ay >= az {
            return local.y >= 0 ? .posY : .negY
        } else {
            return local.z >= 0 ? .posZ : .negZ
        }
    }

    private static func hostToConstructLocal(_ hostPoint: SIMD3<Double>, construct: Construct) -> SIMD3<Double> {
        rotateHostToConstruct(hostPoint - construct.originVec, construct: construct)
    }

    private static func rotateHostToConstruct(_ v: SIMD3<Double>, construct: Construct) -> SIMD3<Double> {
        let q = construct.orientationQuat.conjugate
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
}
