import CLavaForgePhysics
import CLavaForgeRender
import Foundation
import LavaForgeCore
import LavaForgeMath

/// Which built parts are near something: along the cursor's ray, round a new
/// part or round the walker. A tree of the parts' boxes in the world, so that
/// a town costs hardly more to point at than a house.
final class PartFinder {
    struct Known {
        var construct: Construct
        var host: Mat4
        /// Of each part, in the same order.
        var slots: [Int]
        /// Made when asked for.
        var ports: [WorldPort]?
    }

    private struct Slot {
        var construct: UInt32
        var part: PlacedPart
        var box: Int32
    }

    private let tree: OpaquePointer = lf_box_tree_create()
    private var slots: [Slot] = []
    private var free: [Int] = []
    private var tags = [UInt64](repeating: 0, count: 256)

    var known: [UInt32: Known] = [:]
    var constructs: [Construct] = []
    var hosts: [Int32: Mat4] = [:]
    /// The box of each kind of part in its own frame, metres.
    var bounds: [String: (cells: Box, mesh: Box?)] = [:]
    /// The crosses on the open ports, for the build tool.
    var portMarks: [LFOverlayVertex]?

    deinit { lf_box_tree_destroy(tree) }

    func add(_ part: PlacedPart, of construct: UInt32, _ box: Box) -> Int {
        let slot = free.popLast() ?? slots.count
        let id = lf_box_tree_add(tree, [box.min.x, box.min.y, box.min.z], [box.max.x, box.max.y, box.max.z], UInt64(slot))
        let new = Slot(construct: construct, part: part, box: id)
        if slot == slots.count { slots.append(new) } else { slots[slot] = new }
        return slot
    }

    func remove(_ slot: Int) {
        lf_box_tree_remove(tree, slots[slot].box)
        free.append(slot)
    }

    func touching(_ box: Box) -> [(construct: UInt32, part: PlacedPart)] {
        found {
            lf_box_tree_touching(tree, [box.min.x, box.min.y, box.min.z], [box.max.x, box.max.y, box.max.z], $0, $1)
        }.map { (slots[$0].construct, slots[$0].part) }
    }

    /// The parts along a ray up to `range`, within `reach` of where it is
    /// after so many metres, which grows. By construct, in the order of their ids.
    func along(_ ray: (origin: SIMD3<Double>, dir: SIMD3<Double>), range: Double,
               reach: (Double) -> Double) -> [UInt32: [PlacedPart]] {
        var all = Set<Int>()
        var from = 0.0
        // In pieces, as the tree knows only what is as wide all the way.
        while from < range {
            let to = min(range, max(from * 3, 10))
            let start = Vec3(ray.origin + ray.dir * from), way = Vec3(ray.dir * (to - from))
            all.formUnion(found {
                lf_box_tree_along(tree, [start.x, start.y, start.z], [way.x, way.y, way.z], Float(reach(to)), $0, $1)
            })
            from = to
        }
        var out: [UInt32: [PlacedPart]] = [:]
        for slot in all { out[slots[slot].construct, default: []].append(slots[slot].part) }
        return out.mapValues { $0.sorted { $0.id < $1.id } }
    }

    private func found(_ search: (UnsafeMutablePointer<UInt64>, UInt32) -> UInt32) -> [Int] {
        while true {
            let count = Int(tags.withUnsafeMutableBufferPointer { search($0.baseAddress!, UInt32($0.count)) })
            if count <= tags.count { return tags[..<count].map(Int.init) }
            tags = .init(repeating: 0, count: count * 2)
        }
    }
}

private extension Box {
    func union(_ other: Box) -> Box { Box(min: pointwiseMin(min, other.min), max: pointwiseMax(max, other.max)) }

    func transformed(by m: Mat4) -> Box {
        Box(around: (0..<8).map { i in
            m.transformPoint(Vec3(i & 1 == 0 ? min.x : max.x, i & 2 == 0 ? min.y : max.y, i & 4 == 0 ? min.z : max.z))
        })!
    }
}

extension Engine {
    /// The finder, up to date with the scene.
    var finder: PartFinder {
        let finder = partFinder
        // Comparing an array with its own copy is one pointer comparison.
        let moved = finder.hosts.contains { id, at in (worldMatrix(of: id) ?? .identity) != at }
        guard moved || finder.constructs != scene.constructs else { return finder }
        finder.constructs = scene.constructs
        finder.hosts = Dictionary(scene.constructs.filter { $0.hostNodeId >= 0 }
            .map { ($0.hostNodeId, worldMatrix(of: $0.hostNodeId) ?? .identity) }, uniquingKeysWith: { a, _ in a })
        finder.portMarks = nil
        var gone = finder.known
        for construct in scene.constructs {
            let host = finder.hosts[construct.hostNodeId] ?? .identity
            let old = gone.removeValue(forKey: construct.id)
            if let old, old.host == host, old.construct == construct { continue }
            // An edit changes a part or a few in a row: the others keep their boxes.
            var head = 0, tail = 0
            var slots = old?.slots ?? []
            if let was = old?.construct, old?.host == host, was.origin == construct.origin,
               was.orientation == construct.orientation, was.cellSize == construct.cellSize {
                let least = min(was.parts.count, construct.parts.count)
                while head < least, was.parts[head] == construct.parts[head] { head += 1 }
                while tail < least - head,
                      was.parts[was.parts.count - 1 - tail] == construct.parts[construct.parts.count - 1 - tail] { tail += 1 }
            }
            for slot in slots[head..<(slots.count - tail)] { finder.remove(slot) }
            let new = construct.parts[head..<(construct.parts.count - tail)].map {
                finder.add($0, of: construct.id, partBox($0, in: construct))
            }
            slots.replaceSubrange(head..<(slots.count - tail), with: new)
            finder.known[construct.id] = .init(construct: construct, host: host, slots: slots)
        }
        for (id, old) in gone {
            old.slots.forEach(finder.remove)
            finder.known[id] = nil
        }
        return finder
    }

    /// Where a part may be in the world, its gate open or shut.
    private func partBox(_ part: PlacedPart, in construct: Construct) -> Box {
        let at = partMatrix(part, in: construct, relativeTo: .zero)
        let kind = partFinder.bounds[part.partId] ?? {
            let made = kindBounds(part.partId)
            partFinder.bounds[part.partId] = made
            return made
        }()
        let cs = construct.cellSize
        var box = Box(min: kind.cells.min * cs, max: kind.cells.max * cs).transformed(by: at)
        if let mesh = kind.mesh { box = box.union(mesh.transformed(by: at)) }
        // More than a float is off by at a planet's surface.
        return Box(min: box.min - Vec3(repeating: 0.05), max: box.max + Vec3(repeating: 0.05))
    }

    /// The cells of a kind of part, in cells from the middle of its first,
    /// and its meshes wherever they move, in metres.
    private func kindBounds(_ id: String) -> (cells: Box, mesh: Box?) {
        let half = Vec3(repeating: 0.5)
        guard let def = buildCatalog[id] else { return (Box(min: -half, max: half), nil) }
        var cells = Box(min: -half, max: half)
        for cell in def.footprint {
            let c = Vec3(Float(cell.x), Float(cell.y), Float(cell.z))
            cells = cells.union(Box(min: c - half, max: c + half))
        }
        var mesh: Box?
        func add(_ box: Box) { mesh = mesh?.union(box) ?? box }
        for piece in partPieces(def) {
            guard let bounds = meshData[piece.mesh]?.bounds else { continue }
            var box = bounds.transformed(by: piece.local)
            if piece.motion == .rotor {
                // Whichever way it is turned.
                let r = max(abs(bounds.min.x), abs(bounds.max.x), abs(bounds.min.y), abs(bounds.max.y)) * Float(2).squareRoot()
                box = Box(min: Vec3(-r, -r, bounds.min.z), max: Vec3(r, r, bounds.max.z)).transformed(by: piece.local)
            }
            add(box)
            if case .panel(let travel) = piece.motion {
                add(Box(min: box.min + Vec3(0, travel, 0), max: box.max + Vec3(0, travel, 0)))
            }
        }
        return (cells, mesh)
    }

    /// The constructs with no other parts than those a ray through the world
    /// passes near, `ports` or only what it hits.
    func constructs(along ray: (origin: SIMD3<Double>, dir: SIMD3<Double>), ports: Bool = false) -> [Construct] {
        let finder = finder
        // What the snapper measures is in the host's metres.
        let scale = finder.hosts.values.reduce(1.0) { most, m in
            max(most, Double(max(Vec3(m.c0.x, m.c0.y, m.c0.z).length, Vec3(m.c1.x, m.c1.y, m.c1.z).length,
                                 Vec3(m.c2.x, m.c2.y, m.c2.z).length)))
        }
        let cell = Double(scene.constructs.map(\.cellSize).max() ?? 0)
        var near = finder.along(ray, range: 250 * scale) { _ in 0.05 }
        if ports {
            // And what is next to a port, which may be joined to it.
            let wide = finder.along(ray, range: BuildSnapper.portRange * scale) { t in
                (BuildSnapper.portReach(cellSize: cell, at: t / scale) + 2 * cell) * scale + t * 0.025
            }
            near.merge(wide) { a, b in
                let known = Set(b.map(\.id))
                return (b + a.filter { !known.contains($0.id) }).sorted { $0.id < $1.id }
            }
        }
        return scene.constructs.map { construct in
            var c = construct
            c.parts = near[construct.id] ?? []
            return c
        }
    }

    /// The parts of a construct that have a cell between two.
    func placedParts(of id: UInt32, from lo: Cell3, to hi: Cell3) -> [PlacedPart] {
        let finder = finder
        guard let known = finder.known[id] else { return [] }
        let cs = Double(known.construct.cellSize)
        // Its frame at `lo`, and the cells from there.
        let frame = known.host * known.construct.partMatrixRelative(to: .zero, part: PlacedPart(id: 0, partId: "", cell: lo))
        let size = Vec3(Float(Double(hi.x - lo.x) * cs), Float(Double(hi.y - lo.y) * cs), Float(Double(hi.z - lo.z) * cs))
        let half = Vec3(repeating: Float(cs) / 2)
        return finder.touching(Box(min: -half, max: size + half).transformed(by: frame)).filter { $0.construct == id }.map(\.part)
    }

    /// The open ports of a construct as it is now.
    func openPorts(of construct: Construct, kind: PortKind? = nil) -> [WorldPort] {
        let finder = finder
        guard finder.known[construct.id] != nil else { return [] }
        if finder.known[construct.id]!.ports == nil {
            finder.known[construct.id]!.ports = construct.openPorts(catalog: buildCatalog)
        }
        let all = finder.known[construct.id]!.ports!
        return kind.map { kind in all.filter { $0.kind == kind } } ?? all
    }
}
