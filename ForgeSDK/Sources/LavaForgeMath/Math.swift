#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

public typealias Vec3 = SIMD3<Float>
public typealias Vec4 = SIMD4<Float>

extension SIMD3 where Scalar == Float {
    @inlinable
    public func dot(_ other: Vec3) -> Float { (self * other).sum() }

    @inlinable
    public func cross(_ other: Vec3) -> Vec3 {
        Vec3(
            y * other.z - z * other.y,
            z * other.x - x * other.z,
            x * other.y - y * other.x
        )
    }

    @inlinable
    public var length: Float { sqrtf(dot(self)) }

    @inlinable
    public var normalized: Vec3 {
        let l = length
        return l > 0 ? self / l : self
    }
}

/// A 4x4 matrix, column-major — the layout Vulkan and the shaders read, so it
/// crosses to the renderer as its sixteen floats in order.
///
/// Conventions: right-handed, the camera looks down -z, clip space is
/// Vulkan's (y down, depth 0...1).
public struct Mat4: Equatable, Sendable {
    public var c0, c1, c2, c3: Vec4

    @inlinable
    public init(_ c0: Vec4, _ c1: Vec4, _ c2: Vec4, _ c3: Vec4) {
        self.c0 = c0
        self.c1 = c1
        self.c2 = c2
        self.c3 = c3
    }

    public static let identity = Mat4(
        Vec4(1, 0, 0, 0), Vec4(0, 1, 0, 0), Vec4(0, 0, 1, 0), Vec4(0, 0, 0, 1)
    )

    @inlinable
    public subscript(column: Int, row: Int) -> Float {
        get {
            switch column {
            case 0: c0[row]
            case 1: c1[row]
            case 2: c2[row]
            default: c3[row]
            }
        }
        set {
            switch column {
            case 0: c0[row] = newValue
            case 1: c1[row] = newValue
            case 2: c2[row] = newValue
            default: c3[row] = newValue
            }
        }
    }

    @inlinable
    public var floats: [Float] {
        [c0.x, c0.y, c0.z, c0.w, c1.x, c1.y, c1.z, c1.w,
         c2.x, c2.y, c2.z, c2.w, c3.x, c3.y, c3.z, c3.w]
    }

    @inlinable
    public static func * (a: Mat4, b: Mat4) -> Mat4 {
        Mat4(a * b.c0, a * b.c1, a * b.c2, a * b.c3)
    }

    @inlinable
    public static func * (m: Mat4, v: Vec4) -> Vec4 {
        m.c0 * v.x + m.c1 * v.y + m.c2 * v.z + m.c3 * v.w
    }

    @inlinable
    public func transformPoint(_ p: Vec3) -> Vec3 {
        let r = self * Vec4(p.x, p.y, p.z, 1)
        return Vec3(r.x, r.y, r.z) / (r.w == 0 ? 1 : r.w)
    }

    @inlinable
    public func transformDirection(_ d: Vec3) -> Vec3 {
        let r = self * Vec4(d.x, d.y, d.z, 0)
        return Vec3(r.x, r.y, r.z)
    }

    /// Compose a chunk offset with the node's linear transform and subtract
    /// the eye before rounding the translation for the GPU. Multiplying two
    /// float matrices first loses the fractional offset at large origins.
    @inlinable
    public func relative(to eye: SIMD3<Double>, localOrigin: Vec3 = .zero) -> Mat4 {
        let ox = Double(localOrigin.x), oy = Double(localOrigin.y), oz = Double(localOrigin.z)
        let tx = Float(Double(c3.x) - eye.x + Double(c0.x) * ox + Double(c1.x) * oy + Double(c2.x) * oz)
        let ty = Float(Double(c3.y) - eye.y + Double(c0.y) * ox + Double(c1.y) * oy + Double(c2.y) * oz)
        let tz = Float(Double(c3.z) - eye.z + Double(c0.z) * ox + Double(c1.z) * oy + Double(c2.z) * oz)
        return Mat4(c0, c1, c2, Vec4(tx, ty, tz, c3.w))
    }

    // MARK: Builders

    @inlinable
    public static func translation(_ t: Vec3) -> Mat4 {
        Mat4(Vec4(1, 0, 0, 0), Vec4(0, 1, 0, 0), Vec4(0, 0, 1, 0), Vec4(t.x, t.y, t.z, 1))
    }

    @inlinable
    public static func scale(_ s: Vec3) -> Mat4 {
        Mat4(Vec4(s.x, 0, 0, 0), Vec4(0, s.y, 0, 0), Vec4(0, 0, s.z, 0), Vec4(0, 0, 0, 1))
    }

    @inlinable
    public static func rotationX(_ a: Float) -> Mat4 {
        let c = cosf(a), s = sinf(a)
        return Mat4(Vec4(1, 0, 0, 0), Vec4(0, c, s, 0), Vec4(0, -s, c, 0), Vec4(0, 0, 0, 1))
    }

    @inlinable
    public static func rotationY(_ a: Float) -> Mat4 {
        let c = cosf(a), s = sinf(a)
        return Mat4(Vec4(c, 0, -s, 0), Vec4(0, 1, 0, 0), Vec4(s, 0, c, 0), Vec4(0, 0, 0, 1))
    }

    @inlinable
    public static func rotationZ(_ a: Float) -> Mat4 {
        let c = cosf(a), s = sinf(a)
        return Mat4(Vec4(c, s, 0, 0), Vec4(-s, c, 0, 0), Vec4(0, 0, 1, 0), Vec4(0, 0, 0, 1))
    }

    /// Vulkan's clip space: y flipped so the picture is upright in a y-down
    /// framebuffer, depth from 0 at `near` to 1 at `far`.
    @inlinable
    public static func perspective(fovY: Float, aspect: Float, near: Float, far: Float) -> Mat4 {
        let f = 1 / tanf(fovY / 2)
        return Mat4(
            Vec4(f / aspect, 0, 0, 0),
            Vec4(0, -f, 0, 0),
            Vec4(0, 0, far / (near - far), -1),
            Vec4(0, 0, near * far / (near - far), 0)
        )
    }

    @inlinable
    public static func lookAt(eye: Vec3, target: Vec3, up: Vec3) -> Mat4 {
        let f = (target - eye).normalized
        let s = f.cross(up).normalized
        let u = s.cross(f)
        return Mat4(
            Vec4(s.x, u.x, -f.x, 0),
            Vec4(s.y, u.y, -f.y, 0),
            Vec4(s.z, u.z, -f.z, 0),
            Vec4(-s.dot(eye), -u.dot(eye), f.dot(eye), 1)
        )
    }

    /// The general inverse, by cofactors. Nil for a singular matrix — a node
    /// scaled to zero, which no ray can hit anyway.
    @inlinable
    public var inverse: Mat4? {
        let m0 = c0.x, m1 = c0.y, m2 = c0.z, m3 = c0.w
        let m4 = c1.x, m5 = c1.y, m6 = c1.z, m7 = c1.w
        let m8 = c2.x, m9 = c2.y, m10 = c2.z, m11 = c2.w
        let m12 = c3.x, m13 = c3.y, m14 = c3.z, m15 = c3.w

        let i0 = m5 * m10 * m15 - m5 * m11 * m14 - m9 * m6 * m15
            + m9 * m7 * m14 + m13 * m6 * m11 - m13 * m7 * m10
        let i4 = -m4 * m10 * m15 + m4 * m11 * m14 + m8 * m6 * m15
            - m8 * m7 * m14 - m12 * m6 * m11 + m12 * m7 * m10
        let i8 = m4 * m9 * m15 - m4 * m11 * m13 - m8 * m5 * m15
            + m8 * m7 * m13 + m12 * m5 * m11 - m12 * m7 * m9
        let i12 = -m4 * m9 * m14 + m4 * m10 * m13 + m8 * m5 * m14
            - m8 * m6 * m13 - m12 * m5 * m10 + m12 * m6 * m9

        let det = m0 * i0 + m1 * i4 + m2 * i8 + m3 * i12
        guard abs(det) > 1e-12 else { return nil }

        let i1 = -m1 * m10 * m15 + m1 * m11 * m14 + m9 * m2 * m15
            - m9 * m3 * m14 - m13 * m2 * m11 + m13 * m3 * m10
        let i5 = m0 * m10 * m15 - m0 * m11 * m14 - m8 * m2 * m15
            + m8 * m3 * m14 + m12 * m2 * m11 - m12 * m3 * m10
        let i9 = -m0 * m9 * m15 + m0 * m11 * m13 + m8 * m1 * m15
            - m8 * m3 * m13 - m12 * m1 * m11 + m12 * m3 * m9
        let i13 = m0 * m9 * m14 - m0 * m10 * m13 - m8 * m1 * m14
            + m8 * m2 * m13 + m12 * m1 * m10 - m12 * m2 * m9
        let i2 = m1 * m6 * m15 - m1 * m7 * m14 - m5 * m2 * m15
            + m5 * m3 * m14 + m13 * m2 * m7 - m13 * m3 * m6
        let i6 = -m0 * m6 * m15 + m0 * m7 * m14 + m4 * m2 * m15
            - m4 * m3 * m14 - m12 * m2 * m7 + m12 * m3 * m6
        let i10 = m0 * m5 * m15 - m0 * m7 * m13 - m4 * m1 * m15
            + m4 * m3 * m13 + m12 * m1 * m7 - m12 * m3 * m5
        let i14 = -m0 * m5 * m14 + m0 * m6 * m13 + m4 * m1 * m14
            - m4 * m2 * m13 - m12 * m1 * m6 + m12 * m2 * m5
        let i3 = -m1 * m6 * m11 + m1 * m7 * m10 + m5 * m2 * m11
            - m5 * m3 * m10 - m9 * m2 * m7 + m9 * m3 * m6
        let i7 = m0 * m6 * m11 - m0 * m7 * m10 - m4 * m2 * m11
            + m4 * m3 * m10 + m8 * m2 * m7 - m8 * m3 * m6
        let i11 = -m0 * m5 * m11 + m0 * m7 * m9 + m4 * m1 * m11
            - m4 * m3 * m9 - m8 * m1 * m7 + m8 * m3 * m5
        let i15 = m0 * m5 * m10 - m0 * m6 * m9 - m4 * m1 * m10
            + m4 * m2 * m9 + m8 * m1 * m6 - m8 * m2 * m5

        let r = 1 / det
        return Mat4(
            Vec4(i0, i1, i2, i3) * r,
            Vec4(i4, i5, i6, i7) * r,
            Vec4(i8, i9, i10, i11) * r,
            Vec4(i12, i13, i14, i15) * r
        )
    }
}

public struct Ray: Equatable, Sendable {
    public var origin: Vec3
    public var direction: Vec3

    @inlinable
    public init(origin: Vec3, direction: Vec3) {
        self.origin = origin
        self.direction = direction
    }

    /// Where along the ray it enters the unit cube centred on the origin, or
    /// nil if it misses. A ray starting inside answers 0.
    @inlinable
    public func hitUnitCube() -> Float? {
        hit(Box(min: Vec3(repeating: -0.5), max: Vec3(repeating: 0.5)))
    }

    /// Where along the ray it enters `box`, or nil if it misses. The slab
    /// test; a ray starting inside answers 0.
    @inlinable
    public func hit(_ box: Box) -> Float? {
        var near = -Float.infinity
        var far = Float.infinity
        for axis in 0..<3 {
            let o = origin[axis], d = direction[axis]
            let lo = box.min[axis], hi = box.max[axis]
            if abs(d) < 1e-9 {
                if o < lo || o > hi { return nil }
                continue
            }
            var t0 = (lo - o) / d
            var t1 = (hi - o) / d
            if t0 > t1 { swap(&t0, &t1) }
            near = max(near, t0)
            far = min(far, t1)
            if near > far { return nil }
        }
        guard far >= 0 else { return nil }
        return max(near, 0)
    }
}

/// An axis-aligned box: a mesh's bounds, in its own space.
public struct Box: Equatable, Sendable {
    public var min: Vec3
    public var max: Vec3

    @inlinable
    public init(min: Vec3, max: Vec3) {
        self.min = min
        self.max = max
    }

    /// The smallest box holding every point; nil for none.
    @inlinable
    public init?(around points: some Sequence<Vec3>) {
        var iterator = points.makeIterator()
        guard let first = iterator.next() else { return nil }
        var lo = first, hi = first
        while let p = iterator.next() {
            lo = pointwiseMin(lo, p)
            hi = pointwiseMax(hi, p)
        }
        self.init(min: lo, max: hi)
    }
}

/// A unit quaternion, `w` last as glTF writes it.
public struct Quat: Equatable, Sendable {
    public var x, y, z, w: Float

    public static let identity = Quat(x: 0, y: 0, z: 0, w: 1)

    @inlinable
    public init(x: Float, y: Float, z: Float, w: Float) {
        self.x = x
        self.y = y
        self.z = z
        self.w = w
    }

    @inlinable
    public var normalized: Quat {
        let n = (x * x + y * y + z * z + w * w).squareRoot()
        guard n > 0 else { return .identity }
        return Quat(x: x / n, y: y / n, z: z / n, w: w / n)
    }

    @inlinable
    public var conjugate: Quat { Quat(x: -x, y: -y, z: -z, w: w) }

    @inlinable
    public static func * (a: Quat, b: Quat) -> Quat {
        Quat(
            x: a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            y: a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            z: a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            w: a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
        )
    }

    /// Rotation of `radians` around unit `axis`.
    @inlinable
    public static func axisAngle(_ axis: Vec3, _ radians: Float) -> Quat {
        let a = axis.normalized
        let half = radians * 0.5
        let s = sinf(half)
        return Quat(x: a.x * s, y: a.y * s, z: a.z * s, w: cosf(half))
    }

    /// From ZXY Euler angles in radians (Z, then X, then Y — yaw last),
    /// matching `Mat4.rotationY(y) * Mat4.rotationX(x) * Mat4.rotationZ(z)`.
    @inlinable
    public static func eulerZXY(_ angles: Vec3) -> Quat {
        let qx = axisAngle(Vec3(1, 0, 0), angles.x)
        let qy = axisAngle(Vec3(0, 1, 0), angles.y)
        let qz = axisAngle(Vec3(0, 0, 1), angles.z)
        return (qy * qx * qz).normalized
    }

    /// From an orthonormal 3×3 rotation matrix (upper-left of `m`).
    @inlinable
    public init(rotationMatrix m: Mat4) {
        let r00 = m.c0.x, r01 = m.c1.x, r02 = m.c2.x
        let r10 = m.c0.y, r11 = m.c1.y, r12 = m.c2.y
        let r20 = m.c0.z, r21 = m.c1.z, r22 = m.c2.z
        let trace = r00 + r11 + r22
        if trace > 0 {
            let s = (trace + 1).squareRoot() * 2
            self.init(x: (r21 - r12) / s, y: (r02 - r20) / s, z: (r10 - r01) / s, w: 0.25 * s)
        } else if r00 > r11 && r00 > r22 {
            let s = (1 + r00 - r11 - r22).squareRoot() * 2
            self.init(x: 0.25 * s, y: (r01 + r10) / s, z: (r02 + r20) / s, w: (r21 - r12) / s)
        } else if r11 > r22 {
            let s = (1 + r11 - r00 - r22).squareRoot() * 2
            self.init(x: (r01 + r10) / s, y: 0.25 * s, z: (r12 + r21) / s, w: (r02 - r20) / s)
        } else {
            let s = (1 + r22 - r00 - r11).squareRoot() * 2
            self.init(x: (r02 + r20) / s, y: (r12 + r21) / s, z: 0.25 * s, w: (r10 - r01) / s)
        }
        self = normalized
    }

    @inlinable
    public var eulerZXY: Vec3 { matrix.eulerZXY }

    @inlinable
    public var matrix: Mat4 {
        let n = (x * x + y * y + z * z + w * w).squareRoot()
        guard n > 0 else { return .identity }
        let x = self.x / n, y = self.y / n, z = self.z / n, w = self.w / n
        return Mat4(
            Vec4(1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w), 0),
            Vec4(2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w), 0),
            Vec4(2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y), 0),
            Vec4(0, 0, 0, 1)
        )
    }
}

/// Position, rotation (unit quaternion) and scale, relative to the parent.
public struct Transform: Equatable, Sendable {
    public var position: Vec3
    public var rotation: Quat
    public var scale: Vec3

    @inlinable
    public init(position: Vec3 = .zero, rotation: Quat = .identity, scale: Vec3 = .one) {
        self.position = position
        self.rotation = rotation
        self.scale = scale
    }

    /// Convenience view of `rotation` as ZXY Euler angles in radians (for UI
    /// inspectors and simple scripts).
    @inlinable
    public var eulerAngles: Vec3 {
        get { rotation.eulerZXY }
        set { rotation = .eulerZXY(newValue) }
    }

    @inlinable
    public var matrix: Mat4 {
        Mat4.translation(position) * rotation.matrix * Mat4.scale(scale)
    }
}

extension Mat4 {
    /// The Euler angles `Transform` uses — Z, then X, then Y — of this
    /// matrix's rotation, its columns taken as unit length. For a rotation
    /// R = Ry·Rx·Rz: R[1][2] = −sin x, R[0][2] = sin y cos x, R[2][2] =
    /// cos y cos x, R[1][0] = cos x sin z, R[1][1] = cos x cos z (row, column).
    /// At cos x = 0 only y + z is defined; z is taken as 0.
    @inlinable
    public var eulerZXY: Vec3 {
        let sx = -c2.y
        let x = asinf(Swift.min(Swift.max(sx, -1), 1))
        if abs(sx) > 0.99999 {
            return Vec3(x, atan2f(-c0.z, c0.x), 0)
        }
        return Vec3(x, atan2f(c2.x, c2.z), atan2f(c0.y, c1.y))
    }

    /// Translation, rotation and scale, for a matrix that has no shear.
    @inlinable
    public var decomposed: Transform {
        let sx = Vec3(c0.x, c0.y, c0.z).length
        let sy = Vec3(c1.x, c1.y, c1.z).length
        let sz = Vec3(c2.x, c2.y, c2.z).length
        var rotation = self
        rotation.c0 = sx > 0 ? c0 / sx : c0
        rotation.c1 = sy > 0 ? c1 / sy : c1
        rotation.c2 = sz > 0 ? c2 / sz : c2
        return Transform(
            position: Vec3(c3.x, c3.y, c3.z), rotation: Quat(rotationMatrix: rotation), scale: Vec3(sx, sy, sz)
        )
    }
}
