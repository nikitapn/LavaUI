#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// Triangles, as the renderer takes them: one vertex per position, normal
/// and texture coordinate, indexed. Counter-clockwise seen from outside.
///
/// What crosses into the renderer once and stays there: the engine uploads a
/// mesh when it first has a renderer, keeps only the handle and the bounds,
/// and nodes name the mesh by `MeshLibrary` id — never the data.
public struct MeshData: Equatable, Sendable {
    public var positions: [Vec3]
    public var normals: [Vec3]
    public var uvs: [SIMD2<Float>]
    public var indices: [UInt32]

    public init(positions: [Vec3], normals: [Vec3], uvs: [SIMD2<Float>], indices: [UInt32]) {
        self.positions = positions
        self.normals = normals
        self.uvs = uvs
        self.indices = indices
    }

    /// Whether every index names a vertex, the arrays agree, and the indices
    /// make whole triangles — the renderer trusts all three.
    public var isValid: Bool {
        normals.count == positions.count && uvs.count == positions.count
            && !indices.isEmpty && indices.count % 3 == 0
            && indices.allSatisfy { Int($0) < positions.count }
    }

    /// Smooth normals: each vertex gets the area-weighted sum of the faces
    /// around it. For a file that brought none.
    public static func smoothNormals(positions: [Vec3], indices: [UInt32]) -> [Vec3] {
        var normals = [Vec3](repeating: .zero, count: positions.count)
        var i = 0
        while i + 2 < indices.count {
            let a = Int(indices[i]), b = Int(indices[i + 1]), c = Int(indices[i + 2])
            // The cross product's length is twice the area: the weighting.
            let n = (positions[b] - positions[a]).cross(positions[c] - positions[a])
            normals[a] += n
            normals[b] += n
            normals[c] += n
            i += 3
        }
        return normals.map { $0.length > 0 ? $0.normalized : Vec3(0, 1, 0) }
    }
}
