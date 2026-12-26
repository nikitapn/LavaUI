import Foundation
import LavaForgeMath

/// What a part is to the electricity (PartDef.power).
public struct PowerSpec: Equatable, Codable, Sendable {
    public enum Role: Equatable, Codable, Sendable {
        /// Holds `volts` while its water gives it the power that takes, and
        /// never more than `maxWatts`. `efficiency` is of the water's power.
        case turbine(volts: Float, maxWatts: Float, efficiency: Float)
        /// Draws `watts` at `volts`, as a resistance: half the volts, a
        /// quarter of the power.
        case load(volts: Float, watts: Float)
        /// A pump's: `inrush` times its `watts` until it is up to speed.
        case motor(volts: Float, watts: Float, inrush: Float, spinUpSeconds: Float)
        /// Burns oil, and never gives more than `maxWatts`.
        case generator(volts: Float, maxWatts: Float)
        /// Charged from side 0 with what is left there, and gives to side 1.
        case battery(volts: Float, watts: Float, joules: Float)
        /// Turns with the sun, `height` m over the ground.
        case solar(volts: Float, maxWatts: Float, height: Float)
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
        case .turbine(let volts, _, _), .load(let volts, _), .motor(let volts, _, _, _), .generator(let volts, _), .battery(let volts, _, _), .solar(let volts, _, _): volts
        case .pole: nil
        case .transformer(let low, let high, _, _): side == 0 ? low : high
        }
    }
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
