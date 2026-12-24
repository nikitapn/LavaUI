import Foundation

/// The sun, planets and moons of a scene, on fixed orbits.
///
/// Where everything is follows from the time alone (`SkySystem.state`), so a
/// save is one number, going fast costs nothing, and a system cannot drift
/// apart. No world of the scene is moved: each lies where the scene has it, and
/// the sky is turned about whichever somebody is on, so terrain, water and
/// buildings never notice (docs/forge-sky.md).
///
/// Metres, seconds and radians in doubles. The system's axes are fixed among
/// the stars, with +y out of the plane the planets go around in; a planet's
/// own +y is its north pole.
public struct Orbit: Equatable, Codable, Sendable {
    public var semiMajor: Double
    public var eccentricity: Double
    /// Tilt of the orbit's plane, and where it is tilted about.
    public var inclination: Double
    public var ascendingNode: Double
    /// Where along the orbit it is closest.
    public var periapsis: Double
    /// Where along it the body is at time 0, as a mean anomaly.
    public var phase: Double

    public init(semiMajor: Double, eccentricity: Double = 0, inclination: Double = 0,
                ascendingNode: Double = 0, periapsis: Double = 0, phase: Double = 0) {
        self.semiMajor = semiMajor
        self.eccentricity = eccentricity
        self.inclination = inclination
        self.ascendingNode = ascendingNode
        self.periapsis = periapsis
        self.phase = phase
    }

    /// Seconds once around a body of gravity `mu` (GM, m³/s²).
    public func period(around mu: Double) -> Double { 2 * .pi * (semiMajor * semiMajor * semiMajor / mu).squareRoot() }

    /// Where the body is from the one it goes around.
    public func position(at time: Double, around mu: Double) -> SIMD3<Double> {
        let mean = (phase + 2 * .pi * (time / period(around: mu)).truncatingRemainder(dividingBy: 1))
            .remainder(dividingBy: 2 * .pi)
        // Kepler's equation, E - e sin E = M, by Newton from a start that
        // converges for every e below 1.
        var anomaly = eccentricity < 0.8 ? mean : (mean < 0 ? -Double.pi : .pi)
        for _ in 0..<30 {
            let step = (anomaly - eccentricity * sin(anomaly) - mean) / (1 - eccentricity * cos(anomaly))
            anomaly -= step
            if abs(step) < 1e-14 { break }
        }
        let x = semiMajor * (cos(anomaly) - eccentricity)
        let z = semiMajor * (1 - eccentricity * eccentricity).squareRoot() * sin(anomaly)
        // Counter-clockwise seen from +y: from +x towards -z.
        let flat = SIMD3(x, 0, -z)
        return turnedY(turnedX(turnedY(flat, periapsis), inclination), ascendingNode)
    }

    var isValid: Bool {
        semiMajor.isFinite && semiMajor > 0 && eccentricity >= 0 && eccentricity < 1
            && inclination.isFinite && ascendingNode.isFinite && periapsis.isFinite && phase.isFinite
    }
}

/// What of a sky the editor sets.
public struct SkySettings: Equatable, Sendable {
    public var dayMinutes: Float
    public var tiltDegrees: Float
    public var speed: Float

    public init(dayMinutes: Float = 24, tiltDegrees: Float = 18, speed: Float = 1) {
        self.dayMinutes = dayMinutes
        self.tiltDegrees = tiltDegrees
        self.speed = speed
    }

    public init(_ sky: SkySystem) {
        self.init(dayMinutes: Float(sky.dayLength / 60), tiltDegrees: Float(sky.tilt * 180 / .pi), speed: Float(sky.speed))
    }
}

private func turnedX(_ v: SIMD3<Double>, _ a: Double) -> SIMD3<Double> {
    SIMD3(v.x, cos(a) * v.y - sin(a) * v.z, sin(a) * v.y + cos(a) * v.z)
}

private func turnedY(_ v: SIMD3<Double>, _ a: Double) -> SIMD3<Double> {
    SIMD3(cos(a) * v.x + sin(a) * v.z, v.y, -sin(a) * v.x + cos(a) * v.z)
}

private func dot(_ a: SIMD3<Double>, _ b: SIMD3<Double>) -> Double { (a * b).sum() }
private func length(_ a: SIMD3<Double>) -> Double { dot(a, a).squareRoot() }

public struct CelestialBody: Equatable, Codable, Sendable {
    public var name: String
    /// Which body it goes around, by its place in `SkySystem.bodies`, always
    /// an earlier one. Nil for the star, which is first.
    public var parent: Int?
    public var orbit: Orbit?
    /// Metres.
    public var radius: Double
    /// Gravity, GM in m³/s²: what sets how fast things go around it.
    public var mu: Double
    /// Linear, what it reflects (of the star: the colour of its light).
    public var color: [Float]
    /// The scene's planet that is this body, to land on; nil for one that is
    /// only seen. The home body's may be nil too: the scene's first planet.
    public var node: Int32?

    public init(name: String, parent: Int? = nil, orbit: Orbit? = nil, radius: Double, mu: Double, color: [Float], node: Int32? = nil) {
        self.name = name
        self.parent = parent
        self.orbit = orbit
        self.radius = radius
        self.mu = mu
        self.color = color
        self.node = node
    }
}

public struct SkySystem: Equatable, Codable, Sendable {
    /// The star first, then others, each after what it goes around.
    public var bodies: [CelestialBody]
    /// The body the scene's first planet is.
    public var home: Int
    /// Seconds from noon to noon.
    public var dayLength: Double
    /// How far the planet's axis leans, in radians: its seasons.
    public var tilt: Double
    /// How many times faster than the scene the sky goes.
    public var speed: Double
    /// Seconds, where the scene starts.
    public var time: Double

    public static let dayRange: ClosedRange<Double> = 60...172_800
    public static let speedRange: ClosedRange<Double> = 0...1000

    /// A star, a planet of `radius` with two moons, and two more planets.
    public init(homeRadius radius: Double, gravity: Double = 9.81) {
        let s = radius / 10_000 // everything keeps its size in the sky
        func deg(_ d: Double) -> Double { d * .pi / 180 }
        bodies = [
            CelestialBody(name: "Sun", radius: 87_000 * s, mu: 2.1e13 * s * s * s, color: [1, 0.96, 0.9]),
            CelestialBody(name: "Home", parent: 0, orbit: Orbit(semiMajor: 1e7 * s, eccentricity: 0.02),
                          radius: radius, mu: gravity * radius * radius, color: [0.16, 0.2, 0.24]),
            CelestialBody(name: "Moon", parent: 1,
                          orbit: Orbit(semiMajor: 80_000 * s, eccentricity: 0.05, inclination: deg(9),
                                       ascendingNode: deg(70), phase: deg(150)),
                          radius: 1500 * s, mu: 1.6 * pow(1500 * s, 2), color: [0.42, 0.41, 0.39]),
            CelestialBody(name: "Ember", parent: 1,
                          orbit: Orbit(semiMajor: 165_000 * s, eccentricity: 0.12, inclination: deg(-21),
                                       ascendingNode: deg(10), phase: deg(260)),
                          radius: 1300 * s, mu: 1.2 * pow(1300 * s, 2), color: [0.42, 0.2, 0.13]),
            CelestialBody(name: "Dune", parent: 0,
                          orbit: Orbit(semiMajor: 1.45e7 * s, eccentricity: 0.06, inclination: deg(2), phase: deg(35)),
                          radius: 14_000 * s, mu: 7 * pow(14_000 * s, 2), color: [0.55, 0.36, 0.2]),
            CelestialBody(name: "Colossus", parent: 0,
                          orbit: Orbit(semiMajor: 2.9e7 * s, eccentricity: 0.03, inclination: deg(1.3), phase: deg(100)),
                          radius: 160_000 * s, mu: 20 * pow(160_000 * s, 2), color: [0.5, 0.43, 0.33]),
        ]
        home = 1
        dayLength = 1440
        tilt = deg(18)
        speed = 1
        time = 0
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        bodies = try c.decode([CelestialBody].self, forKey: .bodies)
        home = try c.decode(Int.self, forKey: .home)
        dayLength = try c.decode(Double.self, forKey: .dayLength)
        tilt = try c.decodeIfPresent(Double.self, forKey: .tilt) ?? 0
        speed = try c.decodeIfPresent(Double.self, forKey: .speed) ?? 1
        time = try c.decodeIfPresent(Double.self, forKey: .time) ?? 0
        if let problem {
            throw DecodingError.dataCorruptedError(forKey: .bodies, in: c, debugDescription: "The sky: \(problem)")
        }
    }

    /// Why it cannot be used, or nil.
    public var problem: String? {
        guard let star = bodies.first, star.parent == nil, star.orbit == nil else { return "the first body must be the star" }
        guard bodies.indices.contains(home), home > 0 else { return "home must be a body going around the star" }
        for (i, b) in bodies.enumerated() {
            guard b.radius.isFinite, b.radius > 0, b.mu.isFinite, b.mu > 0, b.color.count == 3,
                  b.color.allSatisfy({ $0.isFinite && $0 >= 0 }) else { return "\(b.name) needs a size, gravity and colour" }
            guard i == 0 || (b.parent.map { $0 >= 0 && $0 < i } == true && b.orbit?.isValid == true)
            else { return "\(b.name) must go around a body before it" }
        }
        guard Self.dayRange.contains(dayLength), Self.speedRange.contains(speed), tilt.isFinite, time.isFinite
        else { return "the day, speed, tilt or time is out of range" }
        return nil
    }

    /// Gives a body another gravity at its surface, m/s². Its moons go round
    /// faster or slower from then on, from where they are at `time`.
    public mutating func setGravity(_ gravity: Double, of body: Int, at time: Double) {
        let old = bodies[body].mu, mu = gravity * bodies[body].radius * bodies[body].radius
        guard mu.isFinite, mu > 0, mu != old else { return }
        bodies[body].mu = mu
        for i in bodies.indices where bodies[i].parent == body {
            guard var orbit = bodies[i].orbit else { continue }
            let ahead = (time / orbit.period(around: old)).truncatingRemainder(dividingBy: 1)
                - (time / orbit.period(around: mu)).truncatingRemainder(dividingBy: 1)
            orbit.phase = (orbit.phase + 2 * .pi * ahead).remainder(dividingBy: 2 * .pi)
            bodies[i].orbit = orbit
        }
    }

    /// Makes a planet of the scene one of the moons that are only seen, `radius`
    /// metres and pulling `gravity` at its surface: the first moon of home whose
    /// planet is none of `planets`. Returns false when there is none left.
    public mutating func settle(node: Int32, radius: Double, gravity: Double, planets: Set<Int32>) -> Bool {
        guard let i = bodies.indices.first(where: { i in
            bodies[i].parent == home && !(bodies[i].node.map(planets.contains) ?? false)
        }) else { return false }
        bodies[i].node = node
        bodies[i].radius = radius
        bodies[i].mu = gravity * radius * radius
        return true
    }

    // MARK: Where things are

    /// Every body from the star.
    public func positions(at time: Double) -> [SIMD3<Double>] {
        var out: [SIMD3<Double>] = []
        out.reserveCapacity(bodies.count)
        for b in bodies {
            guard let parent = b.parent, let orbit = b.orbit else { out.append(.zero); continue }
            out.append(out[parent] + orbit.position(at: time, around: bodies[parent].mu))
        }
        return out
    }

    /// Whether a body always turns the same side to the one it goes around.
    private func isLocked(_ i: Int) -> Bool { i != home && bodies[i].parent != 0 }

    /// Seconds from noon to noon on a body.
    public func dayLength(on body: Int) -> Double {
        guard isLocked(body), let parent = bodies[body].parent, let orbit = bodies[body].orbit else { return dayLength }
        var i = body
        while let p = bodies[i].parent, p != 0 { i = p }
        return 1 / (1 / orbit.period(around: bodies[parent].mu) - 1 / bodies[i].orbit!.period(around: bodies[0].mu))
    }

    /// How far a planet has turned among the stars. Noon to noon is a little
    /// more than once around, for the planet has moved on along its orbit.
    private func turn(at time: Double, of body: Int) -> Double {
        var i = body
        while let p = bodies[i].parent, p != 0 { i = p }
        let year = bodies[i].orbit!.period(around: bodies[0].mu)
        let turns = (time / dayLength).truncatingRemainder(dividingBy: 1) + (time / year).truncatingRemainder(dividingBy: 1)
        return 2 * .pi * turns
    }

    /// A direction of the system's axes in a body's own, which turn with it:
    /// home's unless said. A moon has its -x towards what it goes around.
    public func toSurface(_ v: SIMD3<Double>, at time: Double, on body: Int? = nil) -> SIMD3<Double> {
        let body = body ?? home
        guard isLocked(body), let parent = bodies[body].parent, let orbit = bodies[body].orbit else {
            return turnedY(turnedX(v, -tilt), -turn(at: time, of: body))
        }
        // Evenly, while it goes round unevenly: what it goes around sways.
        let round = 2 * .pi * (time / orbit.period(around: bodies[parent].mu)).truncatingRemainder(dividingBy: 1)
        return turnedY(turnedX(turnedY(v, -orbit.ascendingNode), -orbit.inclination), -(orbit.phase + round + orbit.periapsis))
    }

    /// A direction of `a`'s own axes in those of `b`.
    public func turned(_ v: SIMD3<Double>, from a: Int, to b: Int, at time: Double) -> SIMD3<Double> {
        toSurface(toSystem(v, at: time, on: a), at: time, on: b)
    }

    /// A point of `a`'s own space in that of `b`.
    public func carried(_ p: SIMD3<Double>, from a: Int, to b: Int, at time: Double) -> SIMD3<Double> {
        let at = positions(at: time)
        return toSurface(toSystem(p, at: time, on: a) + (at[a] - at[b]), at: time, on: b)
    }

    /// The velocity over there, m/s, of what goes at `v` past `p` here. The two
    /// worlds turn and pass each other, `speed` seconds of theirs in one of the
    /// clock's: so it is from where it was and will be a moment off.
    public func carried(velocity v: SIMD3<Double>, at p: SIMD3<Double>, from a: Int, to b: Int, at time: Double) -> SIMD3<Double> {
        let h = 1.0 / 64
        let soon = carried(p + v * h, from: a, to: b, at: time + h * speed)
        return (soon - carried(p - v * h, from: a, to: b, at: time - h * speed)) / (2 * h)
    }

    private func toSystem(_ v: SIMD3<Double>, at time: Double, on body: Int) -> SIMD3<Double> {
        SIMD3(dot(toSurface(SIMD3(1, 0, 0), at: time, on: body), v), dot(toSurface(SIMD3(0, 1, 0), at: time, on: body), v),
              dot(toSurface(SIMD3(0, 0, 1), at: time, on: body), v))
    }

    /// One thing in the sky.
    public struct Seen: Equatable, Sendable {
        public var body: Int
        /// Towards it, in the planet's axes.
        public var direction: SIMD3<Double>
        /// Half its width, in radians.
        public var angularRadius: Double
        public var distance: Double
        /// From it towards the star, in the planet's axes.
        public var towardsSun: SIMD3<Double>
        /// How much of the star's light reaches it past the planet, 0 to 1.
        public var sunlight: Double
        /// How much of its lit side is turned this way, 0 new to 1 full.
        public var phase: Double { 0.5 * (1 - (direction * towardsSun).sum()) }
    }

    public struct State: Equatable, Sendable {
        public var sun: Seen
        /// How much of the star shows past what is before it, 0 to 1.
        public var sunShown: Double
        /// Farthest first.
        public var others: [Seen]
        /// Rows of the turn from the planet's axes to the system's.
        public var toSystem: [SIMD3<Double>]
    }

    /// The sky at `time` from `eye`, a point in the own space of `body`, home
    /// unless said.
    public func state(at time: Double, from eye: SIMD3<Double>, on body: Int? = nil) -> State {
        let home = body ?? self.home
        func toSurface(_ v: SIMD3<Double>, at time: Double) -> SIMD3<Double> { self.toSurface(v, at: time, on: home) }
        let at = positions(at: time)
        let homeAt = at[home]
        func seen(_ i: Int) -> Seen {
            let to = toSurface(at[i] - homeAt, at: time) - eye
            let d = max(length(to), 1)
            let sun = toSurface(at[0] - at[i], at: time)
            return Seen(body: i, direction: to / d, angularRadius: asin(min(bodies[i].radius / d, 1)), distance: d,
                        towardsSun: i == 0 ? -to / d : sun / max(length(sun), 1), sunlight: 1)
        }
        let sun = seen(0)
        var others = bodies.indices.filter { $0 != 0 && $0 != home }.map(seen)
        var shown = 1.0
        for i in others.indices {
            let o = others[i]
            if o.distance < sun.distance {
                shown = min(shown, 1 - Self.covered(sun.angularRadius, by: o.angularRadius, apart: Self.angle(o.direction, sun.direction)))
            }
            // In the planet's shadow: the star and the planet as seen from it.
            let toHome = homeAt - at[o.body], toSun = at[0] - at[o.body]
            let dh = length(toHome), ds = length(toSun)
            if dh < ds {
                others[i].sunlight = 1 - Self.covered(asin(min(bodies[0].radius / ds, 1)), by: asin(min(bodies[home].radius / dh, 1)),
                                                      apart: Self.angle(toHome / dh, toSun / ds))
            }
        }
        others.sort { $0.distance > $1.distance }
        // The rows' product with a surface direction is its system one: each
        // is a system axis seen from the surface.
        let rows = [SIMD3<Double>(1, 0, 0), SIMD3(0, 1, 0), SIMD3(0, 0, 1)].map { toSurface($0, at: time) }
        return State(sun: sun, sunShown: shown, others: others, toSystem: rows)
    }

    private static func angle(_ a: SIMD3<Double>, _ b: SIMD3<Double>) -> Double {
        let d = a - b
        return 2 * asin(min(0.5 * length(d), 1)) // precise for small ones, unlike acos of a product
    }

    /// How much of a disc of radius `a` one of radius `b` covers, `d` apart.
    static func covered(_ a: Double, by b: Double, apart d: Double) -> Double {
        if d >= a + b { return 0 }
        if d <= b - a { return 1 }
        if d <= a - b { return b * b / (a * a) }
        let x = (d * d + a * a - b * b) / (2 * d), y = (d * d + b * b - a * a) / (2 * d)
        let lens = a * a * acos(min(max(x / a, -1), 1)) + b * b * acos(min(max(y / b, -1), 1))
            - d * max(a * a - x * x, 0).squareRoot()
        return min(max(lens / (.pi * a * a), 0), 1)
    }

    // MARK: The clock

    /// The hour by the sun over `place`, a point in the planet's own space: 12
    /// when it is highest, 0 to 24.
    public func hour(at time: Double, over place: SIMD3<Double>, on body: Int? = nil) -> Double {
        let at = positions(at: time)
        let sun = toSurface(at[0] - at[body ?? home], at: time, on: body)
        // Longitude grows eastwards, the way the planet turns: from +x to -z.
        let ahead = atan2(-place.z, place.x) - atan2(-sun.z, sun.x)
        let h = 12 + ahead * 12 / .pi
        return h - 24 * (h / 24).rounded(.down)
    }

    /// The first time from `time` on when it is `hour` over `place`.
    public func time(ofHour hour: Double, over place: SIMD3<Double>, from time: Double, on body: Int? = nil) -> Double {
        var t = time
        let day = dayLength(on: body ?? home)
        // Hours by the sun are not quite even through the year: twice is
        // within a second.
        for pass in 0..<5 {
            var ahead = (hour - self.hour(at: t, over: place, on: body)) / 24
            ahead -= pass == 0 ? ahead.rounded(.down) : ahead.rounded()
            t += ahead * day
        }
        return t
    }
}
