#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

// A lamp's scenario as an artist writes it: what the wax does when the pool
// is hot enough to send something up, as keyframed bones. The physics keeps
// what it is good at — a released blob rises, hangs, cools, sinks and lands
// on its own — and a clip covers what it is not: the shapes a plume goes
// through on its way out of the pool, which no cheap simulation gets right.
//
// A clip is in the plume's own frame: the origin is where it rises from,
// on the pool's surface (which moves with the pool), x and z across, y up,
// and every length — positions and radii — in the bottle's half-width, so a
// clip fits any lamp. Bones are named; a bone in some keys and not others
// grows out of nothing and shrinks back where it is missing. A release
// hands a bone to the physics as a free blob, under the same id, so the
// handover is not a jump either. A scene lists its clips on the volume
// (`"clips"` in the scene file); the lamp picks one by weight each time the
// pool is ready, and the heater sets how fast it plays.

public struct LampClip: Codable, Equatable, Sendable {
    public var name: String
    /// How often it is picked, relative to the others. Default 1.
    public var weight: Float?
    /// Seconds at the reference heat. Default: the last key's time.
    public var duration: Float?
    /// Each playing is scaled by a factor in this range, `[low, high]`, so
    /// no two are the same. Default no scaling.
    public var scale: [Float]?
    public var keys: [Key]
    public var releases: [Release]?

    public struct Key: Codable, Equatable, Sendable {
        public var time: Float
        /// How the way into this key goes: "smooth" (ease in and out, the
        /// default) or "linear".
        public var ease: String?
        public var bones: [BonePose]

        public init(time: Float, ease: String? = nil, bones: [BonePose]) {
            self.time = time
            self.ease = ease
            self.bones = bones
        }
    }

    /// One bone at one key: a ball at `at`, or a rod from `at` to `to` —
    /// tapering from `radius` to `endRadius`, or following `profile`.
    public struct BonePose: Codable, Equatable, Sendable {
        public var name: String
        public var at: [Float]
        public var to: [Float]?
        public var radius: Float
        /// The radius at `to`. Default `radius`.
        public var endRadius: Float?
        /// A rod's outline: four radii, at `at`, a third and two thirds of
        /// the way, and at `to`, joined by a smooth curve. Overrides
        /// `radius` and `endRadius`.
        public var profile: [Float]?
        /// Up and down over across: below 1 a lens, above an egg. Default 1.
        public var squash: Float?
        /// Over the crossover temperature: how it glows, and for a released
        /// bone how hard it rises. Default: the pool's core.
        public var heat: Float?

        public init(name: String, at: [Float], to: [Float]? = nil, radius: Float,
                    endRadius: Float? = nil, profile: [Float]? = nil, squash: Float? = nil,
                    heat: Float? = nil) {
            self.name = name
            self.at = at
            self.to = to
            self.radius = radius
            self.endRadius = endRadius
            self.profile = profile
            self.squash = squash
            self.heat = heat
        }
    }

    /// At `time`, `bone` becomes a free blob, a ball the size and shape it
    /// has then, moving as it was. Its keys after that are ignored.
    public struct Release: Codable, Equatable, Sendable {
        public var time: Float
        public var bone: String
        /// It leaves with the rim a rising head rolls under itself, which
        /// fades as it rounds off. Default no.
        public var roll: Bool?

        public init(time: Float, bone: String, roll: Bool? = nil) {
            self.time = time
            self.bone = bone
            self.roll = roll
        }
    }

    public init(name: String, weight: Float? = nil, duration: Float? = nil, scale: [Float]? = nil,
                keys: [Key], releases: [Release]? = nil) {
        self.name = name
        self.weight = weight
        self.duration = duration
        self.scale = scale
        self.keys = keys
        self.releases = releases
    }

    /// Every bone name, in the order they first appear: a bone's id within
    /// a playing is its place here.
    public var boneNames: [String] {
        var seen: [String] = []
        for key in keys {
            for b in key.bones where !seen.contains(b.name) { seen.append(b.name) }
        }
        return seen
    }

    public var length: Float {
        duration ?? (keys.map(\.time).max() ?? 0)
    }

    /// A bone's pose at `t`, in the clip's own frame and units: between the
    /// keys either side of `t` that name it. Where only one side names it
    /// the other is that pose with no size, so it grows in or shrinks out
    /// in place. Nil before its first key's neighbour and after its last's.
    public func pose(of name: String, at t: Float) -> Pose? {
        let sorted = keys.sorted { $0.time < $1.time }
        guard let first = sorted.first else { return nil }
        if t <= first.time {
            return first.bones.first { $0.name == name }.map(Pose.init)
        }
        for i in 0..<(sorted.count - 1) where t <= sorted[i + 1].time {
            let a = sorted[i], b = sorted[i + 1]
            let pa = a.bones.first { $0.name == name }.map(Pose.init)
            let pb = b.bones.first { $0.name == name }.map(Pose.init)
            guard pa != nil || pb != nil else { return nil }
            let from = pa ?? pb!.collapsed
            let to = pb ?? pa!.collapsed
            var f = (t - a.time) / max(b.time - a.time, 1e-5)
            if b.ease != "linear" { f = f * f * (3 - 2 * f) }
            return from.mixed(with: to, f)
        }
        return sorted.last!.bones.first { $0.name == name }.map(Pose.init)
    }

    /// A bone's pose in numbers, ready to mix.
    public struct Pose: Equatable, Sendable {
        public var at: Vec3
        public var to: Vec3
        public var radius: Float
        public var endRadius: Float
        public var middleRadii: SIMD2<Float>
        public var squash: Float
        public var heat: Float?

        init(_ p: BonePose) {
            func v(_ a: [Float]) -> Vec3 { a.count >= 3 ? Vec3(a[0], a[1], a[2]) : .zero }
            at = v(p.at)
            to = p.to.map(v) ?? at
            if let r = p.profile, r.count == 4 {
                radius = r[0]
                middleRadii = SIMD2(r[1], r[2])
                endRadius = r[3]
            } else {
                radius = p.radius
                endRadius = p.endRadius ?? p.radius
                middleRadii = SIMD2(radius + (endRadius - radius) / 3, radius + (endRadius - radius) * 2 / 3)
            }
            squash = p.squash ?? 1
            heat = p.heat
        }

        var collapsed: Pose {
            var p = self
            p.radius = 0
            p.endRadius = 0
            p.middleRadii = .zero
            return p
        }

        func mixed(with o: Pose, _ f: Float) -> Pose {
            func mix(_ a: Float, _ b: Float) -> Float { a + (b - a) * f }
            var p = self
            p.at = at + (o.at - at) * f
            p.to = to + (o.to - to) * f
            p.radius = mix(radius, o.radius)
            p.endRadius = mix(endRadius, o.endRadius)
            p.middleRadii = middleRadii + (o.middleRadii - middleRadii) * f
            p.squash = mix(squash, o.squash)
            switch (heat, o.heat) {
            case let (a?, b?): p.heat = mix(a, b)
            case (nil, let b?): p.heat = b
            default: break
            }
            return p
        }

        /// The volume of the ball this pose is, in the clip's units cubed.
        public var ballVolume: Float {
            4 / 3 * .pi * radius * radius * radius * squash
        }
    }

    /// The wax every release in the clip takes, at scale 1, in the clip's
    /// units cubed.
    public var releasedVolume: Float {
        (releases ?? []).reduce(0) { $0 + (pose(of: $1.bone, at: $1.time)?.ballVolume ?? 0) }
    }
}
