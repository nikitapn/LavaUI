#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

// A surface described by its skeleton: bones, each with a field around it,
// and the surface where their summed field crosses a threshold
// (shaders/volume_blobs.comp). A model says where its bones should be; a
// `BoneRig` moves the drawn bones there.
//
// The rig is what keeps a surface from jumping. A model has stages — a plume
// on its stem, a stem standing alone, a knob, a free blob — and whatever it
// draws at a change of stage is, written naively, a different set of shapes
// from one frame to the next. Through the rig a bone is the same bone for as
// long as its id lives: a change of stage is a change of where its bones are
// headed, eased, a new bone grows out of nothing and a bone the model drops
// shrinks away. A model can be written stage by stage and still never jump.

/// One bone: a point (`end == start`) or a segment whose radius follows an
/// outline: four radii, at its start, a third and two thirds of the way and
/// its end, joined by a smooth curve — a straight taper, or a trumpet that
/// flares at one end and curves in to a neck. `squash` scales the field up and down
/// (below 1 a lens, above an egg), `temperature` is the wax's glow where
/// this bone dominates. Radii are the surface's on the bone's own; the
/// renderer turns them into the field's reach.
public struct Bone: Equatable, Sendable {
    /// Stable for the bone's life; the rig matches bones by it.
    public var id: UInt32
    public var start: Vec3
    public var end: Vec3
    public var radius: Float
    public var endRadius: Float
    /// The radii a third and two thirds of the way along.
    public var middleRadii: SIMD2<Float>
    public var squash: Float
    public var temperature: Float

    /// A straight taper from `radius` to `endRadius` unless `middleRadii`
    /// says otherwise.
    public init(id: UInt32, start: Vec3, end: Vec3, radius: Float, endRadius: Float,
                middleRadii: SIMD2<Float>? = nil, squash: Float = 1, temperature: Float) {
        self.id = id
        self.start = start
        self.end = end
        self.radius = radius
        self.endRadius = endRadius
        self.middleRadii = middleRadii
            ?? SIMD2(radius + (endRadius - radius) / 3, radius + (endRadius - radius) * 2 / 3)
        self.squash = squash
        self.temperature = temperature
    }

    /// A segment whose radius follows `profile`, four radii from start to
    /// end, evenly along it.
    public static func curve(id: UInt32, from start: Vec3, to end: Vec3, profile: SIMD4<Float>,
                             temperature: Float) -> Bone {
        Bone(id: id, start: start, end: end, radius: profile.x, endRadius: profile.w,
             middleRadii: SIMD2(profile.y, profile.z), temperature: temperature)
    }

    /// The four radii, start to end.
    public var profile: SIMD4<Float> {
        SIMD4(radius, middleRadii.x, middleRadii.y, endRadius)
    }

    /// The radius a fraction `t` of the way along: a cubic Hermite curve
    /// through the four radii with Catmull-Rom slopes, never below zero.
    /// shaders/volume_blobs.comp has the same.
    public func radius(at t: Float) -> Float {
        Self.radius(profile, at: t)
    }

    public static func radius(_ p: SIMD4<Float>, at t: Float) -> Float {
        let x = min(max(t, 0), 1) * 3
        let i = min(Int(x), 2)
        let u = x - Float(i)
        let r = [p.x, p.y, p.z, p.w]
        let slope = { (k: Int) -> Float in
            k == 0 ? r[1] - r[0] : k == 3 ? r[3] - r[2] : 0.5 * (r[k + 1] - r[k - 1])
        }
        let u2 = u * u, u3 = u2 * u
        let v = (2 * u3 - 3 * u2 + 1) * r[i] + (u3 - 2 * u2 + u) * slope(i)
            + (-2 * u3 + 3 * u2) * r[i + 1] + (u3 - u2) * slope(i + 1)
        return max(v, 0)
    }

    /// An ellipsoid: horizontal radius `radius`, vertical `radiusY`.
    public static func ball(id: UInt32, center: Vec3, radius: Float, radiusY: Float,
                            temperature: Float) -> Bone {
        Bone(id: id, start: center, end: center, radius: radius, endRadius: radius,
             squash: radiusY / max(radius, 1e-6), temperature: temperature)
    }

    /// A rod from `start` (radius `radius`) to `end` (radius `endRadius`).
    public static func rod(id: UInt32, from start: Vec3, radius: Float, to end: Vec3,
                           endRadius: Float, temperature: Float) -> Bone {
        Bone(id: id, start: start, end: end, radius: radius, endRadius: endRadius,
             temperature: temperature)
    }

    /// The same bone with no size: how one grows in and fades out.
    var collapsed: Bone {
        var b = self
        b.radius = 0
        b.endRadius = 0
        b.middleRadii = .zero
        return b
    }

    /// `self` moved a fraction `k` of the way to `target`.
    func eased(toward target: Bone, _ k: Float) -> Bone {
        func mix(_ a: Float, _ b: Float) -> Float { a + (b - a) * k }
        func mix(_ a: Vec3, _ b: Vec3) -> Vec3 { a + (b - a) * k }
        return Bone(id: id, start: mix(start, target.start), end: mix(end, target.end),
                    radius: mix(radius, target.radius), endRadius: mix(endRadius, target.endRadius),
                    middleRadii: middleRadii + (target.middleRadii - middleRadii) * k,
                    squash: mix(squash, target.squash), temperature: mix(temperature, target.temperature))
    }
}

/// The bones as drawn, following the model's.
public struct BoneRig: Sendable {
    /// The drawn bones, in the order the model last named them, then the
    /// ones it has dropped, fading.
    public private(set) var bones: [Bone] = []

    /// How long a change of shape takes to mostly happen: a fraction
    /// 1 − e^(−dt/τ) of the way each step.
    public var shapeSeconds: Float
    /// The same for where a bone is. Shorter: a moving blob must not trail
    /// behind its physics, and only shapes change at a stage.
    public var placeSeconds: Float
    /// Whether it has followed anything yet: the first targets are taken as
    /// they are, or a lamp would grow out of nothing when it is first shown.
    var started = false

    public init(shapeSeconds: Float = 0.25, placeSeconds: Float = 0.08) {
        self.shapeSeconds = shapeSeconds
        self.placeSeconds = placeSeconds
    }

    /// Moves the drawn bones `dt` seconds toward `targets`. A new id starts
    /// where its target is with no size; an id that is gone shrinks to
    /// nothing where it was and is then dropped.
    public mutating func follow(_ targets: [Bone], dt: Float) {
        guard started else {
            started = true
            bones = targets
            return
        }
        let shape = 1 - expf(-dt / max(shapeSeconds, 1e-4))
        let place = 1 - expf(-dt / max(placeSeconds, 1e-4))
        var previous: [UInt32: Bone] = [:]
        for b in bones { previous[b.id] = b }
        var next: [Bone] = []
        next.reserveCapacity(targets.count)
        for target in targets {
            let from = previous.removeValue(forKey: target.id) ?? target.collapsed
            var b = from.eased(toward: target, shape)
            b.start = from.start + (target.start - from.start) * place
            b.end = from.end + (target.end - from.end) * place
            next.append(b)
        }
        // Dropped: shrink where it stands.
        for old in bones where previous[old.id] != nil {
            let b = old.eased(toward: old.collapsed, shape)
            if max(b.radius, b.endRadius, b.middleRadii.max()) > 1e-4 { next.append(b) }
        }
        bones = next
    }
}
