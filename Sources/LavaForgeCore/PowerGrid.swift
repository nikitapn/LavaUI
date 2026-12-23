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
        /// Only holds cables up, whatever their volts.
        case pole
        /// Two sides, 0 at `low` volts and 1 at `high`, and power either way.
        /// `ohms` is of the windings, seen from the low side; `ironWatts`
        /// goes into the core for as long as there are volts on it.
        case transformer(low: Float, high: Float, ohms: Float, ironWatts: Float)
    }

    public var role: Role
    /// Where cables are tied: for each side, the wires of the line in order
    /// along the part's X, as x, y, z in metres from the middle of the
    /// footprint at ground level. The model's empties `terminal_<side>_<wire>`.
    public var terminals: [[[Float]]]
    /// The longest cable it holds, m. Between two parts, the shorter counts.
    public var reach: Float

    public init(_ role: Role, terminals: [[Vec3]], reach: Float = 40) {
        self.role = role
        self.terminals = terminals.map { $0.map { [$0.x, $0.y, $0.z] } }
        self.reach = reach
    }

    /// What a side is made for; nil for one that takes any.
    public func volts(side: Int) -> Float? {
        switch role {
        case .turbine(let volts, _, _), .load(let volts, _): volts
        case .pole: nil
        case .transformer(let low, let high, _, _): side == 0 ? low : high
        }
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

    /// "5:12". Part ids start at 1 in every construct, so one alone names
    /// nothing in a scene with two.
    public var label: String { "\(construct):\(part)" }

    public init?(label: String) {
        let ids = label.split(separator: ":").compactMap { UInt32($0) }
        guard ids.count == 2 else { return nil }
        self.init(construct: ids[0], part: ids[1])
    }

    static let deviceNumbers: UInt32 = 100_000

    /// The part as one whole number, 500012 for part 12 of construct 5: a PLC
    /// program has only an `INT` to name a gate or turbine with.
    public var deviceNumber: Int32 {
        Int32(clamping: Int64(construct) * Int64(Self.deviceNumbers) + Int64(part))
    }
}

extension Scene {
    /// The part a PLC program means by `number`: a `PartRef.deviceNumber`, or
    /// a part id by itself, which is looked for in the program's own
    /// construct before the others. Only parts `isDevice` accepts count.
    public func device(_ number: Int32, near own: UInt32?, where isDevice: (PlacedPart) -> Bool) -> PartRef? {
        guard number > 0 else { return nil }
        let number = UInt32(number)
        if number > PartRef.deviceNumbers {
            let ref = PartRef(construct: number / PartRef.deviceNumbers, part: number % PartRef.deviceNumbers)
            return part(ref).flatMap { isDevice($0.1) ? ref : nil }
        }
        if let own, let found = part(PartRef(construct: own, part: number)), isDevice(found.1) {
            return PartRef(construct: own, part: number)
        }
        return constructs.first { $0.parts.contains { $0.id == number && isDevice($0) } }
            .map { PartRef(construct: $0.id, part: number) }
    }
}

/// One side of a part, where a cable can end. All but transformers have one.
public struct TerminalRef: Hashable, Sendable {
    public var part: PartRef
    public var side: Int

    public init(_ part: PartRef, side: Int = 0) {
        self.part = part
        self.side = side
    }
}

/// A cable between two parts' terminals.
public struct PowerCable: Hashable, Codable, Sendable {
    public var a: PartRef
    public var b: PartRef
    /// The sides it is tied to, when not the first.
    private var aSide: Int?
    private var bSide: Int?

    public init(_ a: TerminalRef, _ b: TerminalRef) {
        self.a = a.part
        self.b = b.part
        aSide = a.side == 0 ? nil : a.side
        bSide = b.side == 0 ? nil : b.side
    }

    public var from: TerminalRef { TerminalRef(a, side: aSide ?? 0) }
    public var to: TerminalRef { TerminalRef(b, side: bSide ?? 0) }

    public func joins(_ x: TerminalRef, _ y: TerminalRef) -> Bool { (from == x && to == y) || (from == y && to == x) }

    /// Copper of 50 mm², there and back.
    public static let ohmsPerMetre = 2 * 1.72e-8 / 50e-6
    /// Sag at the middle, of the span: 3%.
    public static let sag = 0.03
}

extension PartDef {
    /// The outline of a square tower that narrows from `base` cells wide to
    /// `top` over its first `taper` rows. Hollow: every cell is looked at
    /// under the cursor and when something is placed.
    static func towerFootprint(base: Int32, top: Int32, taper: Int32, height: Int32) -> [Cell3] {
        (0..<height).flatMap { y -> [Cell3] in
            let inset = min(y, taper) * (base - top) / (2 * taper), lo = inset, hi = base - 1 - inset
            return (lo...hi).flatMap { x in
                (lo...hi).compactMap { z in x == lo || x == hi || z == lo || z == hi ? Cell3(x, y, z) : nil }
            }
        }
    }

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

    /// Where the wires of a line are tied to a side of a placed part, in host
    /// space; empty when it has no such side.
    public func terminal(of part: PlacedPart, side: Int = 0, catalog: PartCatalog) -> [SIMD3<Double>] {
        guard let def = catalog[part.partId], let sides = def.power?.terminals, sides.indices.contains(side) else { return [] }
        return sides[side].map { hostPoint(of: part, def, SIMD3(Double($0[0]), Double($0[1]), Double($0[2]))) }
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

    /// Ties two terminals together, or unties them if they were.
    public mutating func toggleCable(_ a: TerminalRef, _ b: TerminalRef) {
        if let i = cables.firstIndex(where: { $0.joins(a, b) }) {
            cables.remove(at: i)
        } else if a.part != b.part {
            cables.append(PowerCable(a, b))
        }
    }

    /// The volts of the line a terminal is on, from any part on it made for
    /// some; nil when it is only poles.
    public func lineVolts(at start: TerminalRef, catalog: PartCatalog) -> Float? {
        var near: [TerminalRef: [TerminalRef]] = [:]
        for c in cables {
            near[c.from, default: []].append(c.to)
            near[c.to, default: []].append(c.from)
        }
        var seen: Set<TerminalRef> = [start], next = [start]
        while let t = next.popLast() {
            if let (_, placed) = part(t.part), let volts = catalog[placed.partId]?.power?.volts(side: t.side) { return volts }
            for n in near[t] ?? [] where seen.insert(n).inserted { next.append(n) }
        }
        return nil
    }

    /// Why a cable cannot go between two terminals `metres` apart, or nil.
    public func cableProblem(_ a: TerminalRef, _ b: TerminalRef, metres: Double, catalog: PartCatalog) -> String? {
        guard a.part != b.part, let x = part(a.part).flatMap({ catalog[$0.1.partId]?.power }),
              let y = part(b.part).flatMap({ catalog[$0.1.partId]?.power }),
              x.terminals.indices.contains(a.side), y.terminals.indices.contains(b.side) else {
            return "a cable goes between two power parts"
        }
        if let v = lineVolts(at: a, catalog: catalog), let w = lineVolts(at: b, catalog: catalog), v != w {
            return "\(Self.voltsText(min(v, w))) and \(Self.voltsText(max(v, w))) need a transformer between them"
        }
        let reach = min(x.reach, y.reach)
        if metres > Double(reach) {
            return "\(Int(metres.rounded(.up))) m is too far for this cable (\(Int(reach)) m at most)"
        }
        return nil
    }

    public static func voltsText(_ v: Float) -> String { v < 1000 ? "\(Int(v)) V" : "\(Int(v / 1000)) kV" }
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

    /// An ideal transformer behind its windings' resistance: `b` at `ratio`
    /// times the volts of `a`, and as much less current.
    public struct Winding: Sendable {
        public var a: Int, b: Int
        public var ratio: Double
        public var siemens: Double // seen from `a`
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
    public private(set) var windings: [Winding] = []

    public init() {}

    public mutating func addNode() -> Int {
        count += 1
        return count - 1
    }

    public mutating func addLine(_ a: Int, _ b: Int, ohms: Double) {
        lines.append(Line(a: a, b: b, siemens: 1 / max(ohms, 1e-6)))
    }

    public mutating func addTransformer(_ a: Int, _ b: Int, ratio: Double, ohms: Double) {
        windings.append(Winding(a: a, b: b, ratio: ratio, siemens: 1 / max(ohms, 1e-6)))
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
            // Current siemens·(Va − Vb/ratio) into `a`, a ratio'th of it out
            // of `b`: still symmetric, so it eliminates like a line.
            for w in grid.windings {
                own[w.a] += w.siemens
                own[w.b] += w.siemens / (w.ratio * w.ratio)
                near[w.a][w.b, default: 0] += w.siemens / w.ratio
                near[w.b][w.a, default: 0] += w.siemens / w.ratio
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
    /// Volts at every power part, over what it is made for; of a
    /// transformer its low side, and of a pole the volts themselves.
    public var level: [PartRef: Float] = [:]
    public var madeWatts: Float = 0
    public var usedWatts: Float = 0
    /// What is made and not used: warm cables and transformers.
    public var lostWatts: Float { max(0, madeWatts - usedWatts) }

    public init() {}

    /// Solves the scene's cables. `water` is what the water gives each
    /// turbine, in W; `apart` how far two parts' terminals are, in metres.
    public static func solve(
        scene: Scene, catalog: PartCatalog, water: [PartRef: Double], apart: (TerminalRef, TerminalRef) -> Double?
    ) -> PowerState {
        var out = PowerState()
        var grid = PowerGrid()
        var node: [TerminalRef: Int] = [:]
        var used: [(node: Int, siemens: Double)] = []
        for construct in scene.constructs {
            for part in construct.parts {
                guard let power = catalog[part.partId]?.power else { continue }
                let ref = PartRef(construct: construct.id, part: part.id), n = grid.addNode()
                node[TerminalRef(ref)] = n
                switch power.role {
                case .turbine(let volts, let maxWatts, let efficiency):
                    let watts = min(Double(maxWatts), (water[ref] ?? 0) * Double(efficiency))
                    grid.addSource(n, volts: Double(volts), ohms: PowerSpec.sourceOhms, maxWatts: watts > 1 ? watts : 0)
                case .load(let volts, let watts):
                    let ohms = Double(volts * volts / watts)
                    grid.addLoad(n, ohms: ohms)
                    used.append((n, 1 / ohms))
                case .pole: break
                case .transformer(let low, let high, let ohms, let ironWatts):
                    let far = grid.addNode()
                    node[TerminalRef(ref, side: 1)] = far
                    grid.addTransformer(n, far, ratio: Double(high / low), ohms: Double(ohms))
                    grid.addLoad(n, ohms: Double(low * low / ironWatts))
                }
            }
        }
        for cable in scene.cables {
            guard let a = node[cable.from], let b = node[cable.to], let metres = apart(cable.from, cable.to) else { continue }
            grid.addLine(a, b, ohms: metres * PowerCable.ohmsPerMetre)
        }
        let solution = grid.solve()
        out.madeWatts = Float(solution.given.reduce(0, +))
        out.usedWatts = Float(used.reduce(0) { $0 + solution.volts[$1.node] * solution.volts[$1.node] * $1.siemens })
        for construct in scene.constructs {
            for part in construct.parts {
                let ref = PartRef(construct: construct.id, part: part.id)
                guard let n = node[TerminalRef(ref)], let power = catalog[part.partId]?.power else { continue }
                out.level[ref] = Float(solution.volts[n]) / (power.volts(side: 0) ?? 1)
            }
        }
        return out
    }
}
