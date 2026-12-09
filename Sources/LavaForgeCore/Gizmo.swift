#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// Which transform operation the 3D viewport gizmo performs.
public enum GizmoMode: UInt8, Equatable, Sendable, CaseIterable {
    case move = 0
    case rotate = 1
    case scale = 2
}

/// One interactive handle on the 3D transform gizmo.
public enum GizmoHandle: Equatable, Sendable {
    case axisX
    case axisY
    case axisZ
    case planeXY
    case planeXZ
    case planeYZ
}

/// One unlit 3D vertex emitted for the renderer's overlay line/triangle pipelines.
public struct OverlayVertex: Equatable, Sendable {
    public var position: Vec3
    public var color: Vec4

    public init(_ position: Vec3, _ color: Vec4) {
        self.position = position
        self.color = color
    }
}

/// Geometry emitted for a gizmo: line segments (`LINE_LIST`) and triangles (`TRIANGLE_LIST`).
public struct GizmoGeometry: Equatable, Sendable {
    public var lines: [OverlayVertex] = []
    public var triangles: [OverlayVertex] = []

    public init() {}
}

/// World-space placement and orientation of the gizmo for a selected node.
public struct GizmoFrame: Equatable, Sendable {
    public var origin: Vec3
    /// Unit X, Y, Z axes in world space.
    public var axisX: Vec3
    public var axisY: Vec3
    public var axisZ: Vec3
    /// World-space length of one gizmo arm (scaled with camera distance so
    /// the gizmo stays a steady size on screen).
    public var scale: Float

    public init(origin: Vec3, axisX: Vec3 = Vec3(1, 0, 0), axisY: Vec3 = Vec3(0, 1, 0),
                axisZ: Vec3 = Vec3(0, 0, 1), scale: Float = 1) {
        self.origin = origin
        self.axisX = axisX.normalized
        self.axisY = axisY.normalized
        self.axisZ = axisZ.normalized
        self.scale = max(scale, 0.05)
    }

    /// Builds a gizmo frame for a node's world matrix and the active mode.
    /// Move uses world axes (predictable screen-aligned translation); Rotate
    /// and Scale use the node's own orthonormalized axes so scaling along X
    /// stretches the object's local X.
    public static func forNode(world: Mat4, cameraEye: Vec3, mode: GizmoMode) -> GizmoFrame {
        let origin = Vec3(world.c3.x, world.c3.y, world.c3.z)
        let dist = (cameraEye - origin).length
        let scale = max(dist * 0.16, 0.25)
        switch mode {
        case .move:
            return GizmoFrame(origin: origin, scale: scale)
        case .rotate, .scale:
            let x = Vec3(world.c0.x, world.c0.y, world.c0.z)
            let y = Vec3(world.c1.x, world.c1.y, world.c1.z)
            let z = Vec3(world.c2.x, world.c2.y, world.c2.z)
            let ax = x.length > 1e-5 ? x.normalized : Vec3(1, 0, 0)
            let ay = y.length > 1e-5 ? y.normalized : Vec3(0, 1, 0)
            let az = z.length > 1e-5 ? z.normalized : Vec3(0, 0, 1)
            return GizmoFrame(origin: origin, axisX: ax, axisY: ay, axisZ: az, scale: scale)
        }
    }

    public func axis(_ handle: GizmoHandle) -> Vec3 {
        switch handle {
        case .axisX, .planeYZ: axisX
        case .axisY, .planeXZ: axisY
        case .axisZ, .planeXY: axisZ
        }
    }

    public func planeAxes(_ handle: GizmoHandle) -> (u: Vec3, v: Vec3, normal: Vec3)? {
        switch handle {
        case .planeXY: (axisX, axisY, axisZ)
        case .planeXZ: (axisX, axisZ, axisY)
        case .planeYZ: (axisY, axisZ, axisX)
        case .axisX, .axisY, .axisZ: nil
        }
    }
}

/// Active drag state for a gizmo manipulation.
public struct GizmoDrag: Equatable, Sendable {
    public var nodeID: Int32
    public var mode: GizmoMode
    public var handle: GizmoHandle
    public var frame: GizmoFrame
    public var startTransform: Transform
    /// Inverse of the node's parent world matrix (identity for root nodes).
    public var parentWorldInverse: Mat4
    /// Initial parameter along the axis line (for 1-axis Move/Scale).
    public var startAxisT: Float
    /// Initial intersection point on the constraint plane (for Plane Move/Scale or Rotate).
    public var startPlaneHit: Vec3
    /// Current angle in radians (for Rotate feedback).
    public var currentAngle: Float = 0

    /// Starts a drag on `handle` if the ray can establish an initial anchor.
    public static func begin(
        nodeID: Int32, mode: GizmoMode, handle: GizmoHandle,
        frame: GizmoFrame, startTransform: Transform, parentWorld: Mat4, ray: Ray
    ) -> GizmoDrag? {
        let parentInv = parentWorld.inverse ?? .identity
        switch mode {
        case .move, .scale:
            if let (_, _, normal) = frame.planeAxes(handle) {
                guard let hit = Gizmo.intersectPlane(ray: ray, origin: frame.origin, normal: normal) else {
                    return nil
                }
                return GizmoDrag(
                    nodeID: nodeID, mode: mode, handle: handle, frame: frame,
                    startTransform: startTransform, parentWorldInverse: parentInv,
                    startAxisT: 0, startPlaneHit: hit
                )
            } else {
                let axis = frame.axis(handle)
                guard let t = Gizmo.closestParameterOnAxis(ray: ray, origin: frame.origin, axis: axis) else {
                    return nil
                }
                return GizmoDrag(
                    nodeID: nodeID, mode: mode, handle: handle, frame: frame,
                    startTransform: startTransform, parentWorldInverse: parentInv,
                    startAxisT: t, startPlaneHit: frame.origin
                )
            }
        case .rotate:
            let normal = frame.axis(handle)
            guard let hit = Gizmo.intersectPlane(ray: ray, origin: frame.origin, normal: normal) else {
                return nil
            }
            return GizmoDrag(
                nodeID: nodeID, mode: mode, handle: handle, frame: frame,
                startTransform: startTransform, parentWorldInverse: parentInv,
                startAxisT: 0, startPlaneHit: hit
            )
        }
    }

    /// Computes the updated local `Transform` for the pointer's current `ray`.
    public mutating func updatedTransform(for ray: Ray) -> Transform {
        var result = startTransform
        switch mode {
        case .move:
            if let (_, _, normal) = frame.planeAxes(handle) {
                guard let hit = Gizmo.intersectPlane(ray: ray, origin: frame.origin, normal: normal) else {
                    return result
                }
                let worldDelta = hit - startPlaneHit
                result.position = startTransform.position + parentWorldInverse.transformDirection(worldDelta)
            } else {
                let axis = frame.axis(handle)
                guard let t = Gizmo.closestParameterOnAxis(ray: ray, origin: frame.origin, axis: axis) else {
                    return result
                }
                let worldDelta = axis * (t - startAxisT)
                result.position = startTransform.position + parentWorldInverse.transformDirection(worldDelta)
            }

        case .scale:
            let minScale: Float = 0.05
            if let (u, v, normal) = frame.planeAxes(handle) {
                guard let hit = Gizmo.intersectPlane(ray: ray, origin: frame.origin, normal: normal) else {
                    return result
                }
                let startOff = startPlaneHit - frame.origin
                let curOff = hit - frame.origin
                let du = (curOff.dot(u) - startOff.dot(u)) / frame.scale
                let dv = (curOff.dot(v) - startOff.dot(v)) / frame.scale
                let factor = max(minScale, 1 + (du + dv) * 0.5)
                switch handle {
                case .planeXY:
                    result.scale.x = max(minScale, startTransform.scale.x * factor)
                    result.scale.y = max(minScale, startTransform.scale.y * factor)
                case .planeXZ:
                    result.scale.x = max(minScale, startTransform.scale.x * factor)
                    result.scale.z = max(minScale, startTransform.scale.z * factor)
                case .planeYZ:
                    result.scale.y = max(minScale, startTransform.scale.y * factor)
                    result.scale.z = max(minScale, startTransform.scale.z * factor)
                default: break
                }
            } else {
                let axis = frame.axis(handle)
                guard let t = Gizmo.closestParameterOnAxis(ray: ray, origin: frame.origin, axis: axis) else {
                    return result
                }
                let factor = max(minScale, 1 + (t - startAxisT) / frame.scale)
                switch handle {
                case .axisX: result.scale.x = max(minScale, startTransform.scale.x * factor)
                case .axisY: result.scale.y = max(minScale, startTransform.scale.y * factor)
                case .axisZ: result.scale.z = max(minScale, startTransform.scale.z * factor)
                default: break
                }
            }

        case .rotate:
            let normal = frame.axis(handle)
            guard let hit = Gizmo.intersectPlane(ray: ray, origin: frame.origin, normal: normal) else {
                return result
            }
            let v0 = (startPlaneHit - frame.origin).normalized
            let v1 = (hit - frame.origin).normalized
            guard v0.length > 1e-4, v1.length > 1e-4 else { return result }
            let angle = atan2f(normal.dot(v0.cross(v1)), max(-1, min(1, v0.dot(v1))))
            currentAngle = angle
            // Compose local axis rotation directly as a quaternion — smooth at
            // every angle with no gimbal lock.
            let localAxis: Vec3
            switch handle {
            case .axisX: localAxis = Vec3(1, 0, 0)
            case .axisY: localAxis = Vec3(0, 1, 0)
            case .axisZ: localAxis = Vec3(0, 0, 1)
            default: localAxis = Vec3(0, 1, 0)
            }
            result.rotation = (startTransform.rotation * Quat.axisAngle(localAxis, angle)).normalized
        }
        return result
    }
}

/// 3D gizmo hit-testing and overlay mesh generation.
public enum Gizmo {
    static let colorX = Vec4(0.95, 0.24, 0.22, 1)
    static let colorY = Vec4(0.24, 0.84, 0.34, 1)
    static let colorZ = Vec4(0.24, 0.54, 0.98, 1)
    static let colorHot = Vec4(1.00, 0.88, 0.22, 1)

    static let planeMin: Float = 0.22
    static let planeMax: Float = 0.48
    static let rotateRadius: Float = 0.86

    // MARK: - Ray math

    /// Intersects `ray` with the plane `(p - origin) · normal = 0`.
    public static func intersectPlane(ray: Ray, origin: Vec3, normal: Vec3) -> Vec3? {
        let denom = ray.direction.dot(normal)
        guard abs(denom) > 1e-5 else { return nil }
        let t = (origin - ray.origin).dot(normal) / denom
        guard t > 0 else { return nil }
        return ray.origin + ray.direction * t
    }

    /// Parameter `s` of the closest point `origin + axis * s` on a 3D line to `ray`.
    public static func closestParameterOnAxis(ray: Ray, origin: Vec3, axis: Vec3) -> Float? {
        let u = ray.direction
        let v = axis.normalized
        let w = ray.origin - origin
        let a = u.dot(u)
        let b = u.dot(v)
        let c = v.dot(v)
        let d = u.dot(w)
        let e = v.dot(w)
        let denom = a * c - b * b
        guard abs(denom) > 1e-6 else { return nil }
        return (a * e - b * d) / denom
    }

    /// Shortest distance from `ray` to the segment `[p0, p1]`, along with ray
    /// distance `t` (for depth-ordering overlapping handles).
    private static func raySegmentDistance(ray: Ray, p0: Vec3, p1: Vec3) -> (distance: Float, rayT: Float) {
        let u = ray.direction
        let v = p1 - p0
        let w = ray.origin - p0
        let a = u.dot(u)
        let b = u.dot(v)
        let c = v.dot(v)
        let d = u.dot(w)
        let e = v.dot(w)
        let denom = a * c - b * b

        var sc: Float = 0
        var tc: Float = 0
        if denom < 1e-6 {
            tc = c > 1e-6 ? max(0, min(1, e / c)) : 0
            sc = max(0, (b * tc - d) / max(a, 1e-6))
        } else {
            sc = (b * e - c * d) / denom
            tc = (a * e - b * d) / denom
            if tc < 0 {
                tc = 0
                sc = max(0, -d / max(a, 1e-6))
            } else if tc > 1 {
                tc = 1
                sc = max(0, (b - d) / max(a, 1e-6))
            }
            if sc < 0 {
                sc = 0
                tc = max(0, min(1, e / max(c, 1e-6)))
            }
        }
        let diff = (ray.origin + u * sc) - (p0 + v * tc)
        return (diff.length, sc)
    }

    // MARK: - Hit testing

    /// Returns the gizmo handle under `ray`, or nil if none is hit.
    public static func hitTest(ray: Ray, frame: GizmoFrame, mode: GizmoMode) -> GizmoHandle? {
        let s = frame.scale
        switch mode {
        case .move, .scale:
            var best: (handle: GizmoHandle, t: Float)?
            // Test plane squares first (they sit inside the inner corner).
            let planes: [(GizmoHandle, Vec3, Vec3, Vec3)] = [
                (.planeXY, frame.axisX, frame.axisY, frame.axisZ),
                (.planeXZ, frame.axisX, frame.axisZ, frame.axisY),
                (.planeYZ, frame.axisY, frame.axisZ, frame.axisX),
            ]
            for (handle, u, v, normal) in planes {
                guard let hit = intersectPlane(ray: ray, origin: frame.origin, normal: normal) else { continue }
                let rel = hit - frame.origin
                let pu = rel.dot(u) / s
                let pv = rel.dot(v) / s
                if pu >= planeMin && pu <= planeMax && pv >= planeMin && pv <= planeMax {
                    let t = (hit - ray.origin).dot(ray.direction)
                    if best == nil || t < best!.t { best = (handle, t) }
                }
            }
            if let best { return best.handle }

            // Test the three axis arms (including arrow/cube tips).
            let axes: [(GizmoHandle, Vec3)] = [
                (.axisX, frame.axisX), (.axisY, frame.axisY), (.axisZ, frame.axisZ),
            ]
            let threshold = 0.11 * s
            var bestAxis: (handle: GizmoHandle, dist: Float, t: Float)?
            for (handle, dir) in axes {
                let p0 = frame.origin + dir * (0.08 * s)
                let p1 = frame.origin + dir * (1.08 * s)
                let (dist, t) = raySegmentDistance(ray: ray, p0: p0, p1: p1)
                if dist <= threshold {
                    if bestAxis == nil || dist < bestAxis!.dist {
                        bestAxis = (handle, dist, t)
                    }
                }
            }
            return bestAxis?.handle

        case .rotate:
            let rings: [(GizmoHandle, Vec3)] = [
                (.axisX, frame.axisX), (.axisY, frame.axisY), (.axisZ, frame.axisZ),
            ]
            let r = rotateRadius * s
            let tol = 0.10 * s
            var best: (handle: GizmoHandle, t: Float)?
            for (handle, normal) in rings {
                guard let hit = intersectPlane(ray: ray, origin: frame.origin, normal: normal) else { continue }
                let dist = (hit - frame.origin).length
                if abs(dist - r) <= tol {
                    let t = (hit - ray.origin).dot(ray.direction)
                    if best == nil || t < best!.t { best = (handle, t) }
                }
            }
            return best?.handle
        }
    }

    // MARK: - Geometry

    /// Emits world-space overlay lines and triangles for the gizmo.
    public static func buildGeometry(
        frame: GizmoFrame, mode: GizmoMode, hovered: GizmoHandle?, active: GizmoHandle?
    ) -> GizmoGeometry {
        var geo = GizmoGeometry()
        let hot = active ?? hovered
        let s = frame.scale

        func axisColor(_ h: GizmoHandle) -> Vec4 {
            if hot == h { return colorHot }
            switch h {
            case .axisX: return colorX
            case .axisY: return colorY
            case .axisZ: return colorZ
            default: return colorHot
            }
        }

        switch mode {
        case .move, .scale:
            // Plane handles: translucent quad + crisp border lines.
            let planes: [(GizmoHandle, Vec3, Vec3, Vec4)] = [
                (.planeXY, frame.axisX, frame.axisY, colorZ),
                (.planeXZ, frame.axisX, frame.axisZ, colorY),
                (.planeYZ, frame.axisY, frame.axisZ, colorX),
            ]
            for (handle, u, v, baseColor) in planes {
                let isHot = hot == handle
                let fill = isHot
                    ? Vec4(colorHot.x, colorHot.y, colorHot.z, 0.45)
                    : Vec4(baseColor.x, baseColor.y, baseColor.z, 0.24)
                let border = isHot ? colorHot : Vec4(baseColor.x, baseColor.y, baseColor.z, 0.85)
                let p00 = frame.origin + u * (planeMin * s) + v * (planeMin * s)
                let p10 = frame.origin + u * (planeMax * s) + v * (planeMin * s)
                let p11 = frame.origin + u * (planeMax * s) + v * (planeMax * s)
                let p01 = frame.origin + u * (planeMin * s) + v * (planeMax * s)
                geo.triangles.append(contentsOf: [
                    OverlayVertex(p00, fill), OverlayVertex(p10, fill), OverlayVertex(p11, fill),
                    OverlayVertex(p00, fill), OverlayVertex(p11, fill), OverlayVertex(p01, fill),
                ])
                geo.lines.append(contentsOf: [
                    OverlayVertex(p00, border), OverlayVertex(p10, border),
                    OverlayVertex(p10, border), OverlayVertex(p11, border),
                    OverlayVertex(p11, border), OverlayVertex(p01, border),
                    OverlayVertex(p01, border), OverlayVertex(p00, border),
                ])
            }

            // Axis shafts + tips (cones for Move, cubes for Scale).
            let axes: [(GizmoHandle, Vec3, Vec3, Vec3)] = [
                (.axisX, frame.axisX, frame.axisY, frame.axisZ),
                (.axisY, frame.axisY, frame.axisZ, frame.axisX),
                (.axisZ, frame.axisZ, frame.axisX, frame.axisY),
            ]
            for (handle, dir, u, v) in axes {
                let col = axisColor(handle)
                let shaftEnd = frame.origin + dir * (0.85 * s)
                geo.lines.append(OverlayVertex(frame.origin, col))
                geo.lines.append(OverlayVertex(shaftEnd, col))
                if mode == .move {
                    appendCone(into: &geo.triangles, base: shaftEnd, tip: frame.origin + dir * (1.08 * s),
                               u: u, v: v, radius: 0.065 * s, color: col)
                } else {
                    appendCube(into: &geo.triangles, center: frame.origin + dir * (0.94 * s),
                               x: dir, y: u, z: v, halfSize: 0.065 * s, color: col)
                }
            }

        case .rotate:
            let rings: [(GizmoHandle, Vec3, Vec3)] = [
                (.axisX, frame.axisY, frame.axisZ),
                (.axisY, frame.axisZ, frame.axisX),
                (.axisZ, frame.axisX, frame.axisY),
            ]
            let r = rotateRadius * s
            let segments = 48
            for (handle, u, v) in rings {
                let col = axisColor(handle)
                for i in 0..<segments {
                    let a0 = Float(i) / Float(segments) * 2 * .pi
                    let a1 = Float(i + 1) / Float(segments) * 2 * .pi
                    let p0 = frame.origin + (u * cosf(a0) + v * sinf(a0)) * r
                    let p1 = frame.origin + (u * cosf(a1) + v * sinf(a1)) * r
                    geo.lines.append(OverlayVertex(p0, col))
                    geo.lines.append(OverlayVertex(p1, col))
                }
            }
        }
        return geo
    }

    /// Emits wireframe overlay lines for a scene `CameraConfig` node: a lens
    /// frustum pyramid pointing along local `-Z` plus an "up" indicator triangle
    /// above the top edge so orientation and aspect ratio are immediately clear.
    public static func buildCameraFrustum(
        world: Mat4, config: CameraConfig, selected: Bool
    ) -> [OverlayVertex] {
        let eye = Vec3(world.c3.x, world.c3.y, world.c3.z)
        let right = Vec3(world.c0.x, world.c0.y, world.c0.z).normalized
        let up = Vec3(world.c1.x, world.c1.y, world.c1.z).normalized
        let forward = (-Vec3(world.c2.x, world.c2.y, world.c2.z)).normalized

        let depth: Float = 0.85
        let halfH = tanf(min(max(config.fovDegrees, 10), 140) * 0.5 * .pi / 180) * depth
        let halfW = halfH * max(config.aspect, 0.1)
        let center = eye + forward * depth
        let tl = center - right * halfW + up * halfH
        let tr = center + right * halfW + up * halfH
        let br = center + right * halfW - up * halfH
        let bl = center - right * halfW - up * halfH

        // Up-indicator triangle sitting above the top frustum edge.
        let upBaseL = center - right * (halfW * 0.35) + up * (halfH * 1.10)
        let upBaseR = center + right * (halfW * 0.35) + up * (halfH * 1.10)
        let upTip = center + up * (halfH * 1.48)

        let col = selected ? colorHot : Vec4(0.75, 0.80, 0.90, 0.85)
        let edges: [(Vec3, Vec3)] = [
            (eye, tl), (eye, tr), (eye, br), (eye, bl),
            (tl, tr), (tr, br), (br, bl), (bl, tl),
            (upBaseL, upBaseR), (upBaseR, upTip), (upTip, upBaseL),
        ]
        var lines: [OverlayVertex] = []
        lines.reserveCapacity(edges.count * 2)
        for (a, b) in edges {
            lines.append(OverlayVertex(a, col))
            lines.append(OverlayVertex(b, col))
        }
        return lines
    }

    /// Emits wireframe overlay lines for a `LightConfig` node: an octahedron
    /// bulb marker in the light's colour plus a direction ray for directional
    /// and spot lights.
    public static func buildLightIndicator(
        world: Mat4, config: LightConfig, selected: Bool
    ) -> [OverlayVertex] {
        let center = Vec3(world.c3.x, world.c3.y, world.c3.z)
        let right = Vec3(world.c0.x, world.c0.y, world.c0.z).normalized
        let up = Vec3(world.c1.x, world.c1.y, world.c1.z).normalized
        let forward = (-Vec3(world.c2.x, world.c2.y, world.c2.z)).normalized

        let r: Float = 0.14
        let px = center + right * r, nx = center - right * r
        let py = center + up * r, ny = center - up * r
        let pz = center + forward * r, nz = center - forward * r

        let col = selected
            ? colorHot
            : Vec4(max(config.color.x, 0.35), max(config.color.y, 0.35), max(config.color.z, 0.35), 0.92)
        var edges: [(Vec3, Vec3)] = [
            (py, px), (py, nx), (py, pz), (py, nz),
            (ny, px), (ny, nx), (ny, pz), (ny, nz),
            (px, pz), (pz, nx), (nx, nz), (nz, px),
        ]
        if config.kind != .point {
            edges.append((center, center + forward * 0.75))
        }
        var lines: [OverlayVertex] = []
        lines.reserveCapacity(edges.count * 2)
        for (a, b) in edges {
            lines.append(OverlayVertex(a, col))
            lines.append(OverlayVertex(b, col))
        }
        return lines
    }

    private static func appendCone(
        into tris: inout [OverlayVertex], base: Vec3, tip: Vec3,
        u: Vec3, v: Vec3, radius: Float, color: Vec4
    ) {
        let segments = 12
        let capColor = Vec4(color.x * 0.75, color.y * 0.75, color.z * 0.75, color.w)
        for i in 0..<segments {
            let a0 = Float(i) / Float(segments) * 2 * .pi
            let a1 = Float(i + 1) / Float(segments) * 2 * .pi
            let p0 = base + (u * cosf(a0) + v * sinf(a0)) * radius
            let p1 = base + (u * cosf(a1) + v * sinf(a1)) * radius
            tris.append(contentsOf: [
                OverlayVertex(p0, color), OverlayVertex(p1, color), OverlayVertex(tip, color),
                OverlayVertex(base, capColor), OverlayVertex(p1, capColor), OverlayVertex(p0, capColor),
            ])
        }
    }

    private static func appendCube(
        into tris: inout [OverlayVertex], center: Vec3,
        x: Vec3, y: Vec3, z: Vec3, halfSize h: Float, color: Vec4
    ) {
        let sx = x * h, sy = y * h, sz = z * h
        let faces: [(Vec3, Vec3, Vec3, Float)] = [
            (sx, sy, sz, 1.0), (-sx, sy, -sz, 0.75),
            (sy, sz, sx, 0.95), (-sy, sz, -sx, 0.70),
            (sz, sx, sy, 0.88), (-sz, sx, -sy, 0.78),
        ]
        for (n, u, v, shade) in faces {
            let c = Vec4(color.x * shade, color.y * shade, color.z * shade, color.w)
            let p00 = center + n - u - v
            let p10 = center + n + u - v
            let p11 = center + n + u + v
            let p01 = center + n - u + v
            tris.append(contentsOf: [
                OverlayVertex(p00, c), OverlayVertex(p10, c), OverlayVertex(p11, c),
                OverlayVertex(p00, c), OverlayVertex(p11, c), OverlayVertex(p01, c),
            ])
        }
    }
}
