#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

import Foundation
import LavaForgeMath

/// Pure-Swift software 3D isometric thumbnail renderer for `PartDef` items.
///
/// Lives in `LavaForgeCore` (no Vulkan or UI dependencies) so both the editor
/// (`LavaForgeApp`) and a future standalone `LavaForgeEngine` HUD can render
/// consistent previews for procedural parts and `.glb` models alike.
public enum PartThumbnailRenderer {
    /// One mesh piece in part-local coordinates with its material properties.
    private struct Piece {
        var mesh: MeshData
        var transform: Mat4
        var color: Vec3
        var metallic: Float
        var roughness: Float
    }

    /// Render a 3/4 isometric studio preview of `part` as packed sRGB RGBA8 bytes
    /// (`width * height * 4` bytes, top-to-bottom).
    ///
    /// - Parameters:
    ///   - part: Catalog part definition to render.
    ///   - width: Output image width in pixels.
    ///   - height: Output image height in pixels.
    ///   - modelSearchDirs: Directories searched in order when resolving `.model(file)`
    ///     or relative `.gltf(path, index)` references.
    public static func render(
        _ part: PartDef,
        width: Int = 224,
        height: Int = 168,
        modelSearchDirs: [URL] = []
    ) -> [UInt8] {
        let w = max(1, width)
        let h = max(1, height)
        var rgba = [UInt8](repeating: 0, count: w * h * 4)

        // Subtle dark studio gradient background matching LavaForge's dark panel theme.
        for y in 0..<h {
            let ty = Float(y) / Float(max(1, h - 1))
            let baseR: Float = 26.0 + (1.0 - ty) * 14.0
            let baseG: Float = 30.0 + (1.0 - ty) * 16.0
            let baseB: Float = 38.0 + (1.0 - ty) * 20.0
            let rowOff = y * w * 4
            for x in 0..<w {
                let tx = (Float(x) / Float(max(1, w - 1))) - 0.5
                let vignette = max(0.78, 1.0 - (tx * tx * 0.55 + (ty - 0.45) * (ty - 0.45) * 0.45))
                let off = rowOff + x * 4
                rgba[off]     = clampByte(baseR * vignette)
                rgba[off + 1] = clampByte(baseG * vignette)
                rgba[off + 2] = clampByte(baseB * vignette)
                rgba[off + 3] = 255
            }
        }

        let pieces = collectPieces(for: part, modelSearchDirs: modelSearchDirs)
        guard !pieces.isEmpty else {
            return rgba
        }

        // Isometric 3/4 camera basis: look from (+X, +Y, +Z) toward origin.
        let yaw: Float = 0.64       // ~37 deg
        let pitch: Float = 0.44     // ~25 deg
        let viewDir = Vec3(
            cosf(pitch) * sinf(yaw),
            sinf(pitch),
            cosf(pitch) * cosf(yaw)
        ).normalized
        let worldUp = Vec3(0, 1, 0)
        let camRight = worldUp.cross(viewDir).normalized
        let camUp = viewDir.cross(camRight).normalized

        // Transform all vertices once and compute projected 2D bounds so the part
        // always fills the frame cleanly regardless of whether it is 0.25 m or 17 m tall.
        struct TransformedPiece {
            var positions: [Vec3]
            var normals: [Vec3]
            var indices: [UInt32]
            var color: Vec3
            var metallic: Float
            var roughness: Float
        }

        var transformed: [TransformedPiece] = []
        transformed.reserveCapacity(pieces.count)

        var minU: Float = .greatestFiniteMagnitude
        var maxU: Float = -.greatestFiniteMagnitude
        var minV: Float = .greatestFiniteMagnitude
        var maxV: Float = -.greatestFiniteMagnitude
        var minY: Float = .greatestFiniteMagnitude

        for piece in pieces {
            let count = piece.mesh.positions.count
            guard count > 0, piece.mesh.indices.count >= 3 else { continue }
            var worldPos = [Vec3]()
            worldPos.reserveCapacity(count)
            var worldNorm = [Vec3]()
            worldNorm.reserveCapacity(count)

            let hasNormals = piece.mesh.normals.count == count
            for i in 0..<count {
                let p = piece.transform.transformPoint(piece.mesh.positions[i])
                worldPos.append(p)
                let n = hasNormals
                    ? piece.transform.transformDirection(piece.mesh.normals[i]).normalized
                    : Vec3(0, 1, 0)
                worldNorm.append(n)

                let u = p.dot(camRight)
                let v = p.dot(camUp)
                if u < minU { minU = u }
                if u > maxU { maxU = u }
                if v < minV { minV = v }
                if v > maxV { maxV = v }
                if p.y < minY { minY = p.y }
            }

            transformed.append(TransformedPiece(
                positions: worldPos,
                normals: worldNorm,
                indices: piece.mesh.indices,
                color: piece.color,
                metallic: piece.metallic,
                roughness: piece.roughness
            ))
        }

        guard minU < maxU, minV < maxV else { return rgba }

        let spanU = max(maxU - minU, 1e-4)
        let spanV = max(maxV - minV, 1e-4)
        let centerU = (minU + maxU) * 0.5
        let centerV = (minV + maxV) * 0.5

        let pad: Float = 0.80
        let scale = min(Float(w) * pad / spanU, Float(h) * pad / spanV)
        let halfW = Float(w) * 0.5
        let halfH = Float(h) * 0.5

        // Soft elliptical ground shadow under the bottom of the part.
        let shadowCy = halfH - (minV - centerV) * scale + 2.0
        let shadowRx = max(14.0, spanU * scale * 0.42)
        let shadowRy = max(5.0, shadowRx * 0.24)
        for y in 0..<h {
            let dy = (Float(y) - shadowCy) / shadowRy
            if abs(dy) > 1.0 { continue }
            let rowOff = y * w * 4
            for x in 0..<w {
                let dx = (Float(x) - halfW) / shadowRx
                let d2 = dx * dx + dy * dy
                if d2 >= 1.0 { continue }
                let factor = 1.0 - (1.0 - d2) * 0.42
                let off = rowOff + x * 4
                rgba[off]     = clampByte(Float(rgba[off]) * factor)
                rgba[off + 1] = clampByte(Float(rgba[off + 1]) * factor)
                rgba[off + 2] = clampByte(Float(rgba[off + 2]) * factor)
            }
        }

        // Lighting setup (key + fill + rim).
        let keyDir = Vec3(0.55, 0.78, 0.42).normalized
        let fillDir = Vec3(-0.72, 0.35, -0.25).normalized
        let rimDir = Vec3(-0.35, 0.55, -0.78).normalized
        let halfKey = (keyDir + viewDir).normalized

        var zbuf = [Float](repeating: -.greatestFiniteMagnitude, count: w * h)

        for piece in transformed {
            let pos = piece.positions
            let norm = piece.normals
            let idx = piece.indices
            let albedo = piece.color
            let metallic = piece.metallic
            let shininess = max(8.0, (1.0 - piece.roughness) * 64.0)
            let specStrength = 0.12 + metallic * 0.45

            var t = 0
            while t + 2 < idx.count {
                let i0 = Int(idx[t]), i1 = Int(idx[t + 1]), i2 = Int(idx[t + 2])
                t += 3
                guard i0 < pos.count, i1 < pos.count, i2 < pos.count else { continue }

                let p0 = pos[i0], p1 = pos[i1], p2 = pos[i2]
                let x0 = halfW + (p0.dot(camRight) - centerU) * scale
                let y0 = halfH - (p0.dot(camUp) - centerV) * scale
                let z0 = p0.dot(viewDir)

                let x1 = halfW + (p1.dot(camRight) - centerU) * scale
                let y1 = halfH - (p1.dot(camUp) - centerV) * scale
                let z1 = p1.dot(viewDir)

                let x2 = halfW + (p2.dot(camRight) - centerU) * scale
                let y2 = halfH - (p2.dot(camUp) - centerV) * scale
                let z2 = p2.dot(viewDir)

                let area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0)
                if abs(area) < 1e-4 { continue }
                let invArea = 1.0 / area

                let minX = max(0, Int(floorf(min(x0, min(x1, x2)))))
                let maxX = min(w - 1, Int(ceilf(max(x0, max(x1, x2)))))
                let minYpx = max(0, Int(floorf(min(y0, min(y1, y2)))))
                let maxYpx = min(h - 1, Int(ceilf(max(y0, max(y1, y2)))))
                if minX > maxX || minYpx > maxYpx { continue }

                let n0 = norm[i0], n1 = norm[i1], n2 = norm[i2]

                for py in minYpx...maxYpx {
                    let fy = Float(py) + 0.5
                    let rowIdx = py * w
                    for px in minX...maxX {
                        let fx = Float(px) + 0.5
                        let w0 = ((x1 - fx) * (y2 - fy) - (y1 - fy) * (x2 - fx)) * invArea
                        let w1 = ((x2 - fx) * (y0 - fy) - (y2 - fy) * (x0 - fx)) * invArea
                        let w2 = 1.0 - w0 - w1
                        if w0 < -1e-4 || w1 < -1e-4 || w2 < -1e-4 { continue }

                        let z = w0 * z0 + w1 * z1 + w2 * z2
                        let pix = rowIdx + px
                        if z <= zbuf[pix] { continue }
                        zbuf[pix] = z

                        var n = (n0 * w0 + n1 * w1 + n2 * w2).normalized
                        // Flip backfacing normal for thin/double-sided geometry.
                        if n.dot(viewDir) < 0 { n = -n }

                        let ndlKey = max(0.0, n.dot(keyDir))
                        let ndlFill = max(0.0, n.dot(fillDir))
                        let ndlRim = max(0.0, n.dot(rimDir))
                        let hemi = 0.5 + 0.5 * n.y

                        let spec = powf(max(0.0, n.dot(halfKey)), shininess) * specStrength
                        let fresnel = powf(1.0 - max(0.0, n.dot(viewDir)), 3.0) * (0.14 + 0.16 * ndlRim)

                        // Diffuse + hemisphere ambient + warm key + cool fill + rim.
                        let ambR = 0.16 + 0.16 * hemi
                        let ambG = 0.18 + 0.18 * hemi
                        let ambB = 0.22 + 0.22 * hemi

                        let litR = albedo.x * (ambR + 0.88 * ndlKey + 0.22 * ndlFill) + spec + fresnel * 0.75
                        let litG = albedo.y * (ambG + 0.85 * ndlKey + 0.26 * ndlFill) + spec + fresnel * 0.85
                        let litB = albedo.z * (ambB + 0.80 * ndlKey + 0.34 * ndlFill) + spec + fresnel * 1.00

                        let off = pix * 4
                        rgba[off]     = linearToSrgbByte(litR)
                        rgba[off + 1] = linearToSrgbByte(litG)
                        rgba[off + 2] = linearToSrgbByte(litB)
                        rgba[off + 3] = 255
                    }
                }
            }
        }

        return rgba
    }

    // MARK: - Mesh Collection

    private static func collectPieces(for part: PartDef, modelSearchDirs: [URL]) -> [Piece] {
        var out: [Piece] = []

        func appendSource(_ source: PartMeshSource, color: [Float], metallic: Float, roughness: Float) {
            let c = Vec3(
                color.count > 0 ? color[0] : 0.65,
                color.count > 1 ? color[1] : 0.65,
                color.count > 2 ? color[2] : 0.68
            )
            switch source {
            case .procedural(let key):
                guard let mesh = ProceduralPartMeshes.generate(key) else { return }
                out.append(Piece(mesh: mesh, transform: .identity, color: c, metallic: metallic, roughness: roughness))
            case .gltf(let path, let index):
                let url = resolveModelURL(path, searchDirs: modelSearchDirs)
                guard let url, let model = try? GLTFModel.load(contentsOf: url),
                      model.meshes.indices.contains(index) else { return }
                out.append(Piece(mesh: model.meshes[index].data, transform: .identity, color: c, metallic: metallic, roughness: roughness))
            case .model(let file):
                guard let url = resolveModelURL(file, searchDirs: modelSearchDirs),
                      let model = try? GLTFModel.load(contentsOf: url) else { return }
                let o = part.modelOrigin * kDefaultBuildCellSize
                var worlds: [Mat4] = []
                worlds.reserveCapacity(model.nodes.count)
                for node in model.nodes {
                    let world = (node.parent >= 0 ? worlds[node.parent] : .translation(Vec3(o.x, o.y, o.z))) * node.transform.matrix
                    worlds.append(world)
                    guard let meshIdx = node.mesh, model.meshes.indices.contains(meshIdx) else { continue }
                    let mesh = model.meshes[meshIdx]
                    out.append(Piece(
                        mesh: mesh.data,
                        transform: world,
                        color: Vec3(mesh.color.x, mesh.color.y, mesh.color.z),
                        metallic: mesh.metallic,
                        roughness: mesh.roughness
                    ))
                }
            }
        }

        appendSource(part.mesh, color: part.defaultColor, metallic: part.metallic, roughness: part.roughness)
        if let panel = part.panel {
            appendSource(panel.mesh, color: panel.color, metallic: panel.metallic, roughness: panel.roughness)
        }
        return out
    }

    private static func resolveModelURL(_ file: String, searchDirs: [URL]) -> URL? {
        if file.hasPrefix("/") {
            let url = URL(fileURLWithPath: file)
            return FileManager.default.fileExists(atPath: url.path) ? url : nil
        }
        for dir in searchDirs {
            let candidate = dir.appendingPathComponent(file)
            if FileManager.default.fileExists(atPath: candidate.path) {
                return candidate
            }
        }
        return nil
    }

    @inline(__always)
    private static func clampByte(_ v: Float) -> UInt8 {
        UInt8(max(0, min(255, Int(v.rounded()))))
    }

    @inline(__always)
    private static func linearToSrgbByte(_ v: Float) -> UInt8 {
        let c = max(0.0, min(1.0, v))
        let s = c <= 0.0031308 ? c * 12.92 : 1.055 * powf(c, 1.0 / 2.4) - 0.055
        return UInt8(max(0, min(255, Int((s * 255.0).rounded()))))
    }
}
