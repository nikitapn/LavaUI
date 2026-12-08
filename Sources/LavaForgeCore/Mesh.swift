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

    public var bounds: Box? { Box(around: positions) }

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

    /// The unit cube centred on the origin, a face at a time so each face has
    /// its own normal. Texture coordinates run 0…1 across every face.
    public static let cube: MeshData = {
        // Each face: its normal, and two axes along it that make the corners
        // counter-clockwise seen from outside (u × v = normal).
        let faces: [(n: Vec3, u: Vec3, v: Vec3)] = [
            (Vec3(0, 0, 1), Vec3(1, 0, 0), Vec3(0, 1, 0)),
            (Vec3(0, 0, -1), Vec3(-1, 0, 0), Vec3(0, 1, 0)),
            (Vec3(1, 0, 0), Vec3(0, 0, -1), Vec3(0, 1, 0)),
            (Vec3(-1, 0, 0), Vec3(0, 0, 1), Vec3(0, 1, 0)),
            (Vec3(0, 1, 0), Vec3(1, 0, 0), Vec3(0, 0, -1)),
            (Vec3(0, -1, 0), Vec3(1, 0, 0), Vec3(0, 0, 1)),
        ]
        var positions: [Vec3] = [], normals: [Vec3] = [], uvs: [SIMD2<Float>] = []
        var indices: [UInt32] = []
        for face in faces {
            let base = UInt32(positions.count)
            for (su, sv) in [(Float(-1), Float(-1)), (1, -1), (1, 1), (-1, 1)] {
                positions.append(face.n * 0.5 + face.u * (su * 0.5) + face.v * (sv * 0.5))
                normals.append(face.n)
                uvs.append(SIMD2((su + 1) / 2, (1 - sv) / 2))
            }
            indices += [base, base + 1, base + 2, base, base + 2, base + 3]
        }
        return MeshData(positions: positions, normals: normals, uvs: uvs, indices: indices)
    }()
}

/// The meshes a scene can name, by id: the position in this list. Ids are
/// never reused or removed while the engine runs; the renderer's handle for
/// each is the engine's business.
public struct MeshLibrary: Sendable {
    public struct Entry: Sendable {
        public var name: String
        public var bounds: Box
    }

    public private(set) var entries: [Entry] = []

    public init() {}

    @discardableResult
    public mutating func add(_ name: String, bounds: Box) -> Int32 {
        entries.append(Entry(name: name, bounds: bounds))
        return Int32(entries.count - 1)
    }

    public func bounds(of id: Int32) -> Box? {
        id >= 0 && Int(id) < entries.count ? entries[Int(id)].bounds : nil
    }
}
