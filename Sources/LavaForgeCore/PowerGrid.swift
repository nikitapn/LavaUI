import Foundation
import LavaForgeMath

// MARK: - Parts & Cables

/// What a part is to the electricity (PartDef.power).
public struct PowerSpec: Equatable, Codable, Sendable {
    public enum Role: Equatable, Codable, Sendable {
        /// Holds `volts` while its water gives it the power that takes, and
        /// never more than `maxWatts`. `efficiency` is of the water's power.
        case turbine(volts: Float, maxWatts: Float, efficiency: Float)
        /// Draws `watts` at `volts`, as a resistance: half the volts, a
        /// quarter of the power.
        case load(volts: Float, watts: Float)
        /// Only holds cables up.
        case pole
    }

    public var role: Role
    /// Where cables are tied, in metres from the middle of the footprint at
    /// ground level: the model's empty named "terminal".
    public var terminal: [Float]

    public init(_ role: Role, terminal: Vec3) {
        self.role = role
        self.terminal = [terminal.x, terminal.y, terminal.z]
    }

    /// Resistance inside a generator, which its volts sag over.
    public static let sourceOhms = 0.02
}

/// One placed part, across constructs.
public struct PartRef: Hashable, Codable, Sendable {
    public var construct: UInt32
    public var part: UInt32

    public init(construct: UInt32, part: UInt32) {
        self.construct = construct
        self.part = part
    }
}

/// A two-wire cable between two parts' terminals.
public struct PowerCable: Equatable, Codable, Sendable {
    public var a: PartRef
    public var b: PartRef

    public init(_ a: PartRef, _ b: PartRef) {
        self.a = a
        self.b = b
    }

    public func joins(_ x: PartRef, _ y: PartRef) -> Bool { (a == x && b == y) || (a == y && b == x) }

    /// The furthest apart two terminals can be; poles go further.
    public static let maxSpan = 40.0
    /// Copper of 50 mm², there and back.
    public static let ohmsPerMetre = 2 * 1.72e-8 / 50e-6
    /// Sag at the middle, of the span: 3%.
    public static let sag = 0.03
}

extension PartDef {
    /// The middle of the footprint at ground level, from the middle of the
    /// anchor cell, in cells: where a model's origin goes.
    public var modelOrigin: SIMD3<Float> {
        var lo = footprint.first ?? .zero, hi = lo
        for c in footprint {
            lo = Cell3(min(lo.x, c.x), min(lo.y, c.y), min(lo.z, c.z))
            hi = Cell3(max(hi.x, c.x), max(hi.y, c.y), max(hi.z, c.z))
        }
        return SIMD3(Float(lo.x + hi.x) / 2, Float(lo.y + (footing ?? 0)) - 0.5, Float(lo.z + hi.z) / 2)
    }
}

extension Construct {
    /// A point of a placed part in host space; `p` in metres from the
    /// part's model origin.
    public func hostPoint(of part: PlacedPart, _ def: PartDef, _ p: SIMD3<Double>) -> SIMD3<Double> {
        let o = def.modelOrigin, cs = Double(cellSize)
        return cellCenterInHost(part.cell) + rotateToHost(part.rot.rotate(SIMD3(Double(o.x), Double(o.y), Double(o.z)) * cs + p))
    }

    /// Where cables are tied to a placed part, in host space.
    public func terminal(of part: PlacedPart, catalog: PartCatalog) -> SIMD3<Double>? {
        guard let def = catalog[part.partId], let t = def.power?.terminal, t.count == 3 else { return nil }
        return hostPoint(of: part, def, SIMD3(Double(t[0]), Double(t[1]), Double(t[2])))
    }
}

extension Orientation24 {
    public func rotate(_ v: SIMD3<Double>) -> SIMD3<Double> {
        let b = basis
        func d(_ c: Cell3) -> SIMD3<Double> { SIMD3(Double(c.x), Double(c.y), Double(c.z)) }
        return d(b.c0) * v.x + d(b.c1) * v.y + d(b.c2) * v.z
    }
}

extension Scene {
    public func part(_ ref: PartRef) -> (Construct, PlacedPart)? {
        guard let i = constructIndex(of: ref.construct),
              let part = constructs[i].parts.first(where: { $0.id == ref.part }) else { return nil }
        return (constructs[i], part)
    }

    /// Takes away the cables of parts that are gone.
    public mutating func pruneCables() {
        guard !cables.isEmpty else { return }
        cables = cables.filter { part($0.a) != nil && part($0.b) != nil }
    }

    /// Ties two parts together, or unties them if they were.
    public mutating func toggleCable(_ a: PartRef, _ b: PartRef) {
        if let i = cables.firstIndex(where: { $0.joins(a, b) }) {
            cables.remove(at: i)
        } else if a != b {
            cables.append(PowerCable(a, b))
        }
    }
}

// MARK: - The circuit

/// A direct-current circuit solved by nodal analysis: the voltages at which
/// what flows into every node is what flows out, G·V = I with G the
/// conductances. Every node is measured from the ground.
public struct PowerGrid: Sendable {
    public struct Line: Sendable {
        public var a: Int, b: Int
        public var siemens: Double
    }

    public struct Source: Sendable {
        public var node: Int
        public var volts: Double
        public var ohms: Double
        /// What it can give at the moment; its volts fall until it does not
        /// give more, as a generator slows under too much load.
        public var maxWatts: Double
    }

    public private(set) var count = 0
    public private(set) var lines: [Line] = []
    public private(set) var loads: [(node: Int, siemens: Double)] = []
    public private(set) var sources: [Source] = []

    public init() {}

    public mutating func addNode() -> Int {
        count += 1
        return count - 1
    }

    public mutating func addLine(_ a: Int, _ b: Int, ohms: Double) {
        lines.append(Line(a: a, b: b, siemens: 1 / max(ohms, 1e-6)))
    }

    public mutating func addLoad(_ node: Int, ohms: Double) { loads.append((node, 1 / max(ohms, 1e-6))) }

    @discardableResult
    public mutating func addSource(_ node: Int, volts: Double, ohms: Double, maxWatts: Double) -> Int {
        sources.append(Source(node: node, volts: volts, ohms: ohms, maxWatts: maxWatts))
        return sources.count - 1
    }

    public struct Solution: Sendable {
        public var volts: [Double]
        /// What each source gives, W.
        public var given: [Double]
    }

    public func solve() -> Solution {
        let factors = Factors(self)
        // A source without power is still a coil across the line, but its
        // breaker is open: it must not be the others' load.
        var emf = sources.map { $0.maxWatts > 0 ? $0.volts : 0 }
        var on = sources.map { $0.maxWatts > 0 }
        var volts = [Double](repeating: 0, count: count)
        var given = [Double](repeating: 0, count: sources.count)
        var tripped = on.contains(false) ? Factors(self, on: on) : factors
        for _ in 0..<24 {
            var current = [Double](repeating: 0, count: count)
            for (k, s) in sources.enumerated() where on[k] { current[s.node] += emf[k] / s.ohms }
            volts = tripped.solve(current)
            var settled = true
            for (k, s) in sources.enumerated() {
                given[k] = 0
                guard on[k] else { continue }
                let amps = (emf[k] - volts[s.node]) / s.ohms
                if amps < -1e-9 {
                    // Pushed backwards by stronger ones.
                    on[k] = false
                    tripped = Factors(self, on: on)
                    settled = false
                    continue
                }
                given[k] = volts[s.node] * amps
                let made = emf[k] * amps
                if made > s.maxWatts * 1.0001 {
                    emf[k] *= (s.maxWatts / made).squareRoot()
                    settled = false
                }
            }
            if settled { break }
        }
        return Solution(volts: volts, given: given)
    }

    /// The conductance matrix eliminated once, fewest neighbours first.
    /// Cables make trees with a few loops, which that keeps nearly as empty
    /// as they were: work in proportion to the grid, not its cube.
    private struct Factors {
        var order: [Int] = []
        var pivot: [Double] = []
        var rows: [[(node: Int, siemens: Double)]] = []

        init(_ grid: PowerGrid, on: [Bool]? = nil) {
            // To ground, a trace of leakage, so that a loose cable is at 0 V
            // and not at no voltage at all.
            var own = [Double](repeating: 1e-9, count: grid.count)
            var near = [[Int: Double]](repeating: [:], count: grid.count)
            for l in grid.lines where l.a != l.b {
                own[l.a] += l.siemens
                own[l.b] += l.siemens
                near[l.a][l.b, default: 0] += l.siemens
                near[l.b][l.a, default: 0] += l.siemens
            }
            for l in grid.loads { own[l.node] += l.siemens }
            for (k, s) in grid.sources.enumerated() where on?[k] ?? true { own[s.node] += 1 / s.ohms }

            // Nodes by how many neighbours they have, looked at again when taken.
            var buckets: [[Int]] = [[]]
            func put(_ i: Int) {
                let d = near[i].count
                while buckets.count <= d { buckets.append([]) }
                buckets[d].append(i)
            }
            var done = [Bool](repeating: false, count: grid.count)
            for i in 0..<grid.count { put(i) }
            var d = 0
            order.reserveCapacity(grid.count)
            while d < buckets.count {
                guard let i = buckets[d].popLast() else { d += 1; continue }
                if done[i] || near[i].count != d { continue }
                done[i] = true
                let row = near[i].map { (node: $0.key, siemens: $0.value) }
                order.append(i)
                pivot.append(own[i])
                rows.append(row)
                for (j, g) in row {
                    near[j][i] = nil
                    own[j] -= g * g / own[i]
                }
                for x in row.indices {
                    for y in row.indices where y > x {
                        let g = row[x].siemens * row[y].siemens / own[i]
                        near[row[x].node][row[y].node, default: 0] += g
                        near[row[y].node][row[x].node, default: 0] += g
                    }
                }
                for (j, _) in row {
                    put(j)
                    d = min(d, near[j].count)
                }
            }
        }

        func solve(_ current: [Double]) -> [Double] {
            var v = current
            for (k, i) in order.enumerated() {
                let flow = v[i] / pivot[k]
                for (j, g) in rows[k] { v[j] += g * flow }
            }
            for (k, i) in order.enumerated().reversed() {
                var sum = v[i]
                for (j, g) in rows[k] { sum += g * v[j] }
                v[i] = sum / pivot[k]
            }
            return v
        }
    }
}

// MARK: - The scene's grid

/// What the electricity does in a scene at the moment.
public struct PowerState: Equatable, Sendable {
    /// Volts at every part with a terminal, over what it is made for.
    public var level: [PartRef: Float] = [:]
    public var madeWatts: Float = 0
    public var usedWatts: Float = 0

    public init() {}

    /// Solves the scene's cables. `water` is what the water gives each
    /// turbine, in W; `apart` how far two parts' terminals are, in metres.
    public static func solve(
        scene: Scene, catalog: PartCatalog, water: [PartRef: Double], apart: (PartRef, PartRef) -> Double?
    ) -> PowerState {
        var out = PowerState()
        var grid = PowerGrid()
        var node: [PartRef: Int] = [:]
        var used: [(node: Int, siemens: Double)] = []
        for construct in scene.constructs {
            for part in construct.parts {
                guard let power = catalog[part.partId]?.power else { continue }
                let ref = PartRef(construct: construct.id, part: part.id), n = grid.addNode()
                node[ref] = n
                switch power.role {
                case .turbine(let volts, let maxWatts, let efficiency):
                    let watts = min(Double(maxWatts), (water[ref] ?? 0) * Double(efficiency))
                    grid.addSource(n, volts: Double(volts), ohms: PowerSpec.sourceOhms, maxWatts: watts > 1 ? watts : 0)
                case .load(let volts, let watts):
                    let ohms = Double(volts * volts / watts)
                    grid.addLoad(n, ohms: ohms)
                    used.append((n, 1 / ohms))
                case .pole: break
                }
            }
        }
        for cable in scene.cables {
            guard let a = node[cable.a], let b = node[cable.b], let metres = apart(cable.a, cable.b) else { continue }
            grid.addLine(a, b, ohms: metres * PowerCable.ohmsPerMetre)
        }
        let solution = grid.solve()
        out.madeWatts = Float(solution.given.reduce(0, +))
        out.usedWatts = Float(used.reduce(0) { $0 + solution.volts[$1.node] * solution.volts[$1.node] * $1.siemens })
        for construct in scene.constructs {
            for part in construct.parts {
                let ref = PartRef(construct: construct.id, part: part.id)
                guard let n = node[ref], let role = catalog[part.partId]?.power?.role else { continue }
                switch role {
                case .turbine(let volts, _, _), .load(let volts, _): out.level[ref] = Float(solution.volts[n]) / volts
                case .pole: out.level[ref] = Float(solution.volts[n])
                }
            }
        }
        return out
    }
}
