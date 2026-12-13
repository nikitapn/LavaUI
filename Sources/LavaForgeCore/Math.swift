#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

public typealias Vec3 = SIMD3<Float>
public typealias Vec4 = SIMD4<Float>

extension SIMD3 where Scalar == Float {
    public func dot(_ other: Vec3) -> Float { (self * other).sum() }

    public func cross(_ other: Vec3) -> Vec3 {
        Vec3(
            y * other.z - z * other.y,
            z * other.x - x * other.z,
            x * other.y - y * other.x
        )
    }

    public var length: Float { sqrtf(dot(self)) }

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

    public init(_ c0: Vec4, _ c1: Vec4, _ c2: Vec4, _ c3: Vec4) {
        self.c0 = c0
        self.c1 = c1
        self.c2 = c2
        self.c3 = c3
    }

    public static let identity = Mat4(
        Vec4(1, 0, 0, 0), Vec4(0, 1, 0, 0), Vec4(0, 0, 1, 0), Vec4(0, 0, 0, 1)
    )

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

    public var floats: [Float] {
        [c0.x, c0.y, c0.z, c0.w, c1.x, c1.y, c1.z, c1.w,
         c2.x, c2.y, c2.z, c2.w, c3.x, c3.y, c3.z, c3.w]
    }

    public static func * (a: Mat4, b: Mat4) -> Mat4 {
        Mat4(a * b.c0, a * b.c1, a * b.c2, a * b.c3)
    }

    public static func * (m: Mat4, v: Vec4) -> Vec4 {
        m.c0 * v.x + m.c1 * v.y + m.c2 * v.z + m.c3 * v.w
    }

    public func transformPoint(_ p: Vec3) -> Vec3 {
        let r = self * Vec4(p.x, p.y, p.z, 1)
        return Vec3(r.x, r.y, r.z) / (r.w == 0 ? 1 : r.w)
    }

    public func transformDirection(_ d: Vec3) -> Vec3 {
        let r = self * Vec4(d.x, d.y, d.z, 0)
        return Vec3(r.x, r.y, r.z)
    }

    /// Compose a chunk offset with the node's linear transform and subtract
    /// the eye before rounding the translation for the GPU. Multiplying two
    /// float matrices first loses the fractional offset at large origins.
    public func relative(to eye: SIMD3<Double>, localOrigin: Vec3 = .zero) -> Mat4 {
        var result = self
        for axis in 0..<3 {
            var t = Double(c3[axis]) - eye[axis]
            t += Double(c0[axis]) * Double(localOrigin.x)
            t += Double(c1[axis]) * Double(localOrigin.y)
            t += Double(c2[axis]) * Double(localOrigin.z)
            result.c3[axis] = Float(t)
        }
        return result
    }

    // MARK: Builders

    public static func translation(_ t: Vec3) -> Mat4 {
        var m = identity
        m.c3 = Vec4(t.x, t.y, t.z, 1)
        return m
    }

    public static func scale(_ s: Vec3) -> Mat4 {
        Mat4(Vec4(s.x, 0, 0, 0), Vec4(0, s.y, 0, 0), Vec4(0, 0, s.z, 0), Vec4(0, 0, 0, 1))
    }

    public static func rotationX(_ a: Float) -> Mat4 {
        let c = cosf(a), s = sinf(a)
        return Mat4(Vec4(1, 0, 0, 0), Vec4(0, c, s, 0), Vec4(0, -s, c, 0), Vec4(0, 0, 0, 1))
    }

    public static func rotationY(_ a: Float) -> Mat4 {
        let c = cosf(a), s = sinf(a)
        return Mat4(Vec4(c, 0, -s, 0), Vec4(0, 1, 0, 0), Vec4(s, 0, c, 0), Vec4(0, 0, 0, 1))
    }

    public static func rotationZ(_ a: Float) -> Mat4 {
        let c = cosf(a), s = sinf(a)
        return Mat4(Vec4(c, s, 0, 0), Vec4(-s, c, 0, 0), Vec4(0, 0, 1, 0), Vec4(0, 0, 0, 1))
    }

    /// Vulkan's clip space: y flipped so the picture is upright in a y-down
    /// framebuffer, depth from 0 at `near` to 1 at `far`.
    public static func perspective(fovY: Float, aspect: Float, near: Float, far: Float) -> Mat4 {
        let f = 1 / tanf(fovY / 2)
        return Mat4(
            Vec4(f / aspect, 0, 0, 0),
            Vec4(0, -f, 0, 0),
            Vec4(0, 0, far / (near - far), -1),
            Vec4(0, 0, near * far / (near - far), 0)
        )
    }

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
    public var inverse: Mat4? {
        let m = floats
        var inv = [Float](repeating: 0, count: 16)
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15]
            + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10]
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15]
            - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10]
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15]
            + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9]
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14]
            - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9]
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15]
            - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10]
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15]
            + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10]
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15]
            - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9]
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14]
            + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9]
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15]
            + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6]
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15]
            - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6]
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15]
            + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5]
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14]
            - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5]
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11]
            - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6]
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11]
            + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6]
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11]
            - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5]
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10]
            + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5]

        let det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12]
        guard abs(det) > 1e-12 else { return nil }
        let r = 1 / det
        return Mat4(
            Vec4(inv[0], inv[1], inv[2], inv[3]) * r,
            Vec4(inv[4], inv[5], inv[6], inv[7]) * r,
            Vec4(inv[8], inv[9], inv[10], inv[11]) * r,
            Vec4(inv[12], inv[13], inv[14], inv[15]) * r
        )
    }
}

public struct Ray: Equatable, Sendable {
    public var origin: Vec3
    public var direction: Vec3

    public init(origin: Vec3, direction: Vec3) {
        self.origin = origin
        self.direction = direction
    }

    /// Where along the ray it enters the unit cube centred on the origin, or
    /// nil if it misses. A ray starting inside answers 0.
    public func hitUnitCube() -> Float? {
        hit(Box(min: Vec3(repeating: -0.5), max: Vec3(repeating: 0.5)))
    }

    /// Where along the ray it enters `box`, or nil if it misses. The slab
    /// test; a ray starting inside answers 0.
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

    public init(min: Vec3, max: Vec3) {
        self.min = min
        self.max = max
    }

    /// The smallest box holding every point; nil for none.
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

    public init(x: Float, y: Float, z: Float, w: Float) {
        self.x = x
        self.y = y
        self.z = z
        self.w = w
    }

    public var normalized: Quat {
        let n = (x * x + y * y + z * z + w * w).squareRoot()
        guard n > 0 else { return .identity }
        return Quat(x: x / n, y: y / n, z: z / n, w: w / n)
    }

    public var conjugate: Quat { Quat(x: -x, y: -y, z: -z, w: w) }

    public static func * (a: Quat, b: Quat) -> Quat {
        Quat(
            x: a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            y: a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            z: a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            w: a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
        )
    }

    /// Rotation of `radians` around unit `axis`.
    public static func axisAngle(_ axis: Vec3, _ radians: Float) -> Quat {
        let a = axis.normalized
        let half = radians * 0.5
        let s = sinf(half)
        return Quat(x: a.x * s, y: a.y * s, z: a.z * s, w: cosf(half))
    }

    /// From ZXY Euler angles in radians (Z, then X, then Y — yaw last),
    /// matching `Mat4.rotationY(y) * Mat4.rotationX(x) * Mat4.rotationZ(z)`.
    public static func eulerZXY(_ angles: Vec3) -> Quat {
        let qx = axisAngle(Vec3(1, 0, 0), angles.x)
        let qy = axisAngle(Vec3(0, 1, 0), angles.y)
        let qz = axisAngle(Vec3(0, 0, 1), angles.z)
        return (qy * qx * qz).normalized
    }

    /// From an orthonormal 3×3 rotation matrix (upper-left of `m`).
    public init(rotationMatrix m: Mat4) {
        let r00 = m[0, 0], r01 = m[1, 0], r02 = m[2, 0]
        let r10 = m[0, 1], r11 = m[1, 1], r12 = m[2, 1]
        let r20 = m[0, 2], r21 = m[1, 2], r22 = m[2, 2]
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

    public var eulerZXY: Vec3 { matrix.eulerZXY }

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

extension Mat4 {
    /// The Euler angles `Transform` uses — Z, then X, then Y — of this
    /// matrix's rotation, its columns taken as unit length. For a rotation
    /// R = Ry·Rx·Rz: R[1][2] = −sin x, R[0][2] = sin y cos x, R[2][2] =
    /// cos y cos x, R[1][0] = cos x sin z, R[1][1] = cos x cos z (row, column).
    /// At cos x = 0 only y + z is defined; z is taken as 0.
    public var eulerZXY: Vec3 {
        let r = { (row: Int, column: Int) in self[column, row] }
        let sx = -r(1, 2)
        let x = asinf(Swift.min(Swift.max(sx, -1), 1))
        if abs(sx) > 0.99999 {
            return Vec3(x, atan2f(-r(2, 0), r(0, 0)), 0)
        }
        return Vec3(x, atan2f(r(0, 2), r(2, 2)), atan2f(r(1, 0), r(1, 1)))
    }

    /// Translation, rotation and scale, for a matrix that has no shear.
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
