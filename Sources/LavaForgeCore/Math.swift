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
    /// nil if it misses. The slab test; a ray starting inside answers 0.
    public func hitUnitCube() -> Float? {
        var near = -Float.infinity
        var far = Float.infinity
        for axis in 0..<3 {
            let o = origin[axis], d = direction[axis]
            if abs(d) < 1e-9 {
                if o < -0.5 || o > 0.5 { return nil }
                continue
            }
            var t0 = (-0.5 - o) / d
            var t1 = (0.5 - o) / d
            if t0 > t1 { swap(&t0, &t1) }
            near = max(near, t0)
            far = min(far, t1)
            if near > far { return nil }
        }
        guard far >= 0 else { return nil }
        return max(near, 0)
    }
}
