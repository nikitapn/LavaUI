import Foundation
import LavaForgeMath

// MARK: - 3D Orthogonal Pipe Auto-Router & Auto-Junction Upgrades

/// One planned part placement inside a construct.
public struct PlannedPart: Equatable, Sendable {
    public var partId: String
    public var cell: Cell3
    public var rot: Orientation24

    public init(partId: String, cell: Cell3, rot: Orientation24) {
        self.partId = partId
        self.cell = cell
        self.rot = rot
    }
}

/// An automatic replacement of an existing pipe (e.g. splitting a straight pipe to insert a Tee,
/// or upgrading a Tee to a Cross).
public struct JunctionUpgrade: Equatable, Sendable {
    public var removePartId: UInt32
    public var replacements: [PlannedPart]

    public init(removePartId: UInt32, replacements: [PlannedPart]) {
        self.removePartId = removePartId
        self.replacements = replacements
    }
}

/// Complete atomic pipe-routing plan ready for ghost preview or commit.
public struct PipeRoutePlan: Equatable, Sendable {
    public var constructId: UInt32
    public var pathCells: [Cell3]
    public var placements: [PlannedPart]
    public var upgrades: [JunctionUpgrade]
    public var isValid: Bool

    public init(
        constructId: UInt32,
        pathCells: [Cell3],
        placements: [PlannedPart],
        upgrades: [JunctionUpgrade] = [],
        isValid: Bool
    ) {
        self.constructId = constructId
        self.pathCells = pathCells
        self.placements = placements
        self.upgrades = upgrades
        self.isValid = isValid
    }
}

/// Bounded 3D orthogonal A* pipe router with minimal-bend heuristic, greedy segment packing
/// (`pipe.straight.4` -> `pipe.straight.2` -> `pipe.straight.1` + `pipe.elbow90`), and
/// automatic Tee/Cross junction upgrades.
public enum PipeRouter {

    /// Route an orthogonal pipe run inside `construct` from `startCell` (entered along `startDir`,
    /// i.e. moving away from a source port facing `startDir`) to `goalCell` (optionally exiting
    /// along `goalExitDir` into a target port facing `goalExitDir.opposite`).
    public static func route(
        in construct: Construct,
        startCell: Cell3,
        startDir: CardinalDir,
        goalCell: Cell3,
        goalExitDir: CardinalDir? = nil,
        catalog: PartCatalog,
        maxExpansions: Int = 4096,
        turnPenalty: Float = 0.35,
        isBlocked: ((Cell3) -> Bool)? = nil
    ) -> PipeRoutePlan {
        let occ = construct.occupancyMap(catalog: catalog)
        guard occ[startCell] == nil, occ[goalCell] == nil else {
            return PipeRoutePlan(constructId: construct.id, pathCells: [], placements: [], isValid: false)
        }
        if let isBlocked, (isBlocked(startCell) || isBlocked(goalCell)) {
            return PipeRoutePlan(constructId: construct.id, pathCells: [], placements: [], isValid: false)
        }

        // Trivial 1-cell route.
        if startCell == goalCell {
            let outDir = goalExitDir ?? startDir
            let packed = packSegments(cells: [startCell], entryDir: startDir, exitDir: outDir)
            return PipeRoutePlan(
                constructId: construct.id,
                pathCells: [startCell],
                placements: packed,
                isValid: !packed.isEmpty
            )
        }

        struct NodeKey: Hashable {
            let cell: Cell3
            let dir: CardinalDir // direction taken to enter `cell`
        }

        struct HeapEntry {
            let key: NodeKey
            let f: Float
            let g: Float
        }

        // Simple binary min-heap for fast bounded A*.
        var heap: [HeapEntry] = []
        heap.reserveCapacity(512)
        func heapPush(_ e: HeapEntry) {
            heap.append(e)
            var i = heap.count - 1
            while i > 0 {
                let p = (i - 1) >> 1
                if heap[p].f <= heap[i].f { break }
                heap.swapAt(p, i)
                i = p
            }
        }
        func heapPop() -> HeapEntry {
            let top = heap[0]
            let last = heap.removeLast()
            if !heap.isEmpty {
                heap[0] = last
                var i = 0
                while true {
                    let l = 2 * i + 1
                    let r = l + 1
                    var m = i
                    if l < heap.count && heap[l].f < heap[m].f { m = l }
                    if r < heap.count && heap[r].f < heap[m].f { m = r }
                    if m == i { break }
                    heap.swapAt(i, m)
                    i = m
                }
            }
            return top
        }

        func heuristic(_ c: Cell3) -> Float {
            Float((goalCell - c).manhattanLength)
        }

        let startKey = NodeKey(cell: startCell, dir: startDir)
        var gScore: [NodeKey: Float] = [startKey: 0]
        var parent: [NodeKey: NodeKey] = [:]
        heapPush(HeapEntry(key: startKey, f: heuristic(startCell), g: 0))

        var expansions = 0
        var goalKey: NodeKey?

        while !heap.isEmpty && expansions < maxExpansions {
            let cur = heapPop()
            if let known = gScore[cur.key], cur.g > known + 1e-4 { continue }
            expansions += 1

            if cur.key.cell == goalCell {
                // If a specific exit direction is required into a target port, we can still
                // place an elbow at `goalCell` as long as we didn't arrive from `goalExitDir`
                // itself (a 180° U-turn inside one cell is impossible).
                if let reqOut = goalExitDir, cur.key.dir == reqOut.opposite {
                    // Reject 180° reversal in a single cell; keep searching.
                } else {
                    goalKey = cur.key
                    break
                }
            }

            for dir in CardinalDir.allCases {
                // Never immediately double back 180°.
                if dir == cur.key.dir.opposite { continue }
                let nextCell = cur.key.cell + dir.delta
                if occ[nextCell] != nil { continue }
                if let isBlocked, isBlocked(nextCell) { continue }
                let stepCost: Float = 1.0 + (dir == cur.key.dir ? 0.0 : turnPenalty)
                let ng = cur.g + stepCost
                let nextKey = NodeKey(cell: nextCell, dir: dir)
                if let prev = gScore[nextKey], ng >= prev - 1e-4 { continue }
                gScore[nextKey] = ng
                parent[nextKey] = cur.key
                heapPush(HeapEntry(key: nextKey, f: ng + heuristic(nextCell), g: ng))
            }
        }

        guard let found = goalKey else {
            return PipeRoutePlan(constructId: construct.id, pathCells: [], placements: [], isValid: false)
        }

        // Reconstruct cell path from start to goal.
        var path: [Cell3] = []
        var cursor: NodeKey? = found
        while let k = cursor {
            path.append(k.cell)
            cursor = parent[k]
        }
        path.reverse()

        let finalExit = goalExitDir ?? found.dir
        let packed = packSegments(cells: path, entryDir: startDir, exitDir: finalExit)
        return PipeRoutePlan(
            constructId: construct.id,
            pathCells: path,
            placements: packed,
            isValid: !packed.isEmpty
        )
    }

    /// Pack an orthogonal cell path into minimal modular segments (`pipe.straight.4`,
    /// `pipe.straight.2`, `pipe.straight.1`, and `pipe.elbow90`).
    ///
    /// - `entryDir`: direction of flow entering `cells[0]` (i.e. source port's outward normal).
    /// - `exitDir`: direction of flow leaving `cells.last` (i.e. opposite of target port's normal).
    public static func packSegments(
        cells: [Cell3],
        entryDir: CardinalDir,
        exitDir: CardinalDir
    ) -> [PlannedPart] {
        guard !cells.isEmpty else { return [] }
        let n = cells.count

        // Determine incoming and outgoing direction at every cell along the path.
        var inDirs: [CardinalDir] = []
        var outDirs: [CardinalDir] = []
        inDirs.reserveCapacity(n)
        outDirs.reserveCapacity(n)

        for i in 0..<n {
            let inD: CardinalDir
            if i == 0 {
                inD = entryDir
            } else {
                guard let d = CardinalDir.from(delta: cells[i] - cells[i - 1]) else { return [] }
                inD = d
            }
            let outD: CardinalDir
            if i == n - 1 {
                outD = exitDir
            } else {
                guard let d = CardinalDir.from(delta: cells[i + 1] - cells[i]) else { return [] }
                outD = d
            }
            // A single cell cannot reverse 180°.
            if inD == outD.opposite { return [] }
            inDirs.append(inD)
            outDirs.append(outD)
        }

        var result: [PlannedPart] = []
        var i = 0
        while i < n {
            if inDirs[i] != outDirs[i] {
                // 90° elbow: local ports are `-Z` (inlet) and `+X` (outlet).
                // We need local `-Z -> inDir.opposite` and local `+X -> outDir`.
                guard let rot = Orientation24.matching(.negZ, to: inDirs[i].opposite, .posX, to: outDirs[i]) else {
                    return []
                }
                result.append(PlannedPart(partId: "pipe.elbow90", cell: cells[i], rot: rot))
                i += 1
            } else {
                // Straight run along `dir = outDirs[i]`.
                let dir = outDirs[i]
                var runEnd = i + 1
                while runEnd < n && inDirs[runEnd] == dir && outDirs[runEnd] == dir {
                    runEnd += 1
                }
                let runLen = runEnd - i
                let packed = packStraightRun(startCell: cells[i], dir: dir, length: runLen)
                result.append(contentsOf: packed)
                i = runEnd
            }
        }
        return result
    }

    /// Greedily pack `length` contiguous cells along `dir` into `straight.4`, `straight.2`, `straight.1`.
    public static func packStraightRun(startCell: Cell3, dir: CardinalDir, length: Int) -> [PlannedPart] {
        guard length > 0 else { return [] }
        // Straight pipes extend along local `+Z` from cell `(0, 0, 0)` to `(0, 0, len-1)`.
        let rot = Orientation24.matching(localDir: .posZ, to: dir).first ?? .identity
        var out: [PlannedPart] = []
        var offset = 0
        var remaining = length
        while remaining > 0 {
            let chunk: Int
            let partId: String
            if remaining >= 4 {
                chunk = 4; partId = "pipe.straight.4"
            } else if remaining >= 2 {
                chunk = 2; partId = "pipe.straight.2"
            } else {
                chunk = 1; partId = "pipe.straight.1"
            }
            let anchor = startCell + dir.delta * Int32(offset)
            out.append(PlannedPart(partId: partId, cell: anchor, rot: rot))
            offset += chunk
            remaining -= chunk
        }
        return out
    }

    /// Plan an automatic Tee or Cross upgrade when tapping into the side of an existing
    /// straight pipe or tee at `tapCell` in perpendicular direction `branchDir`.
    public static func planTapUpgrade(
        in construct: Construct,
        partInstanceId: UInt32,
        tapCell: Cell3,
        branchDir: CardinalDir,
        catalog: PartCatalog
    ) -> JunctionUpgrade? {
        guard let existing = construct.parts.first(where: { $0.id == partInstanceId }) else { return nil }

        // Case 1: Existing straight pipe -> split into [before] + pipe.tee + [after].
        if existing.partId == "pipe.straight.1" ||
           existing.partId == "pipe.straight.2" ||
           existing.partId == "pipe.straight.4" {
            let axisDir = existing.rot.rotate(.posZ)
            // Branch must be perpendicular to the pipe axis.
            guard branchDir != axisDir && branchDir != axisDir.opposite else { return nil }

            let cells = construct.occupiedCells(of: existing, catalog: catalog)
            // Sort cells along `axisDir` so index 0 is start and index count-1 is end.
            let d = axisDir.delta
            let sorted = cells.sorted { a, b in
                (a.x * d.x + a.y * d.y + a.z * d.z) < (b.x * d.x + b.y * d.y + b.z * d.z)
            }
            guard let tapIdx = sorted.firstIndex(of: tapCell) else { return nil }
            guard let teeRot = Orientation24.matching(.posZ, to: axisDir, .posX, to: branchDir) else {
                return nil
            }

            var replacements: [PlannedPart] = []
            if tapIdx > 0 {
                replacements.append(contentsOf: packStraightRun(startCell: sorted[0], dir: axisDir, length: tapIdx))
            }
            replacements.append(PlannedPart(partId: "pipe.tee", cell: tapCell, rot: teeRot))
            let afterCount = sorted.count - 1 - tapIdx
            if afterCount > 0 {
                replacements.append(contentsOf: packStraightRun(
                    startCell: sorted[tapIdx + 1], dir: axisDir, length: afterCount
                ))
            }
            return JunctionUpgrade(removePartId: existing.id, replacements: replacements)
        }

        // Case 2: Existing tee -> upgrade to cross if tapping opposite the tee's side branch.
        if existing.partId == "pipe.tee" && existing.cell == tapCell {
            let axisDir = existing.rot.rotate(.posZ)
            let existingBranch = existing.rot.rotate(.posX)
            guard branchDir == existingBranch.opposite else { return nil }
            guard let crossRot = Orientation24.matching(.posZ, to: axisDir, .posX, to: existingBranch) else {
                return nil
            }
            return JunctionUpgrade(
                removePartId: existing.id,
                replacements: [PlannedPart(partId: "pipe.cross", cell: tapCell, rot: crossRot)]
            )
        }

        return nil
    }
}

extension Construct {
    /// Atomically apply a `PipeRoutePlan` (performing any junction upgrades and placing all routed segments).
    /// Returns `true` if every piece was placed cleanly.
    @discardableResult
    public mutating func applyRoute(_ plan: PipeRoutePlan, catalog: PartCatalog) -> Bool {
        guard plan.isValid && plan.constructId == id else { return false }
        let backupParts = parts
        let backupNext = nextPartId

        for up in plan.upgrades {
            guard remove(partInstanceId: up.removePartId) != nil else {
                parts = backupParts; nextPartId = backupNext
                return false
            }
            for rep in up.replacements {
                guard place(partId: rep.partId, at: rep.cell, rot: rep.rot, catalog: catalog) != nil else {
                    parts = backupParts; nextPartId = backupNext
                    return false
                }
            }
        }
        for p in plan.placements {
            guard place(partId: p.partId, at: p.cell, rot: p.rot, catalog: catalog) != nil else {
                parts = backupParts; nextPartId = backupNext
                return false
            }
        }
        return true
    }
}
