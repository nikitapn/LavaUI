import CLavaForgeCMS
import Foundation
import LavaForgeCore

/// A sculpt stamp: a glTF model baked into a signed distance grid, used as a
/// brush by `lf_cms_apply_stamp`. Owns its `LFCmsStamp`.
///
/// `@unchecked Sendable` because it is made on a worker thread and handed to
/// the loop thread once, then only ever touched there. Strokes already applied
/// share the grid inside CMS, so dropping a stamp never affects the field.
final class SculptStamp: @unchecked Sendable {
    let handle: OpaquePointer
    /// The model's bounds, in its own units.
    let lo: Vec3
    let hi: Vec3
    /// Half the model's longest side: the brush radius that keeps its size.
    let halfSize: Float
    let triangles: Int

    private init(handle: OpaquePointer, lo: Vec3, hi: Vec3, triangles: Int) {
        self.handle = handle
        self.lo = lo
        self.hi = hi
        halfSize = max(hi.x - lo.x, hi.y - lo.y, hi.z - lo.z) * 0.5
        self.triangles = triangles
    }

    deinit { lf_cms_stamp_destroy(handle) }

    struct Failure: Error, CustomStringConvertible {
        let description: String
    }

    /// Loads `path` and bakes every mesh in it, each under its node's world
    /// transform, so the stamp is the model as Blender exported it. The
    /// model's origin stays the stamp's pivot: put it at the base in Blender
    /// to stamp a mountain onto the ground rather than half into it.
    static func bake(path: String, resolution: Int32) throws -> SculptStamp {
        let model = try GLTFModel.load(contentsOf: URL(fileURLWithPath: path))
        var positions: [Float] = []
        var indices: [UInt32] = []
        func append(_ data: MeshData, _ world: Mat4) {
            let base = UInt32(positions.count / 3)
            for p in data.positions {
                let w = world.transformPoint(p)
                positions.append(contentsOf: [w.x, w.y, w.z])
            }
            indices.append(contentsOf: data.indices.map { $0 + base })
        }
        // Nodes come parents first, so a parent's world matrix is ready.
        var worlds: [Mat4] = []
        for node in model.nodes {
            let parent = node.parent >= 0 ? worlds[node.parent] : Mat4.identity
            let world = parent * node.transform.matrix
            worlds.append(world)
            if let mesh = node.mesh { append(model.meshes[mesh].data, world) }
        }
        // A file of bare meshes, with no scene placing them.
        if model.nodes.isEmpty {
            for mesh in model.meshes { append(mesh.data, .identity) }
        }
        guard !indices.isEmpty else {
            throw Failure(description: "the model has no triangles")
        }

        var lo = Vec3(.greatestFiniteMagnitude, .greatestFiniteMagnitude, .greatestFiniteMagnitude)
        var hi = Vec3(-.greatestFiniteMagnitude, -.greatestFiniteMagnitude, -.greatestFiniteMagnitude)
        for i in stride(from: 0, to: positions.count, by: 3) {
            lo = Vec3(min(lo.x, positions[i]), min(lo.y, positions[i + 1]), min(lo.z, positions[i + 2]))
            hi = Vec3(max(hi.x, positions[i]), max(hi.y, positions[i + 1]), max(hi.z, positions[i + 2]))
        }

        var err = [CChar](repeating: 0, count: 256)
        let handle = positions.withUnsafeBufferPointer { p in
            indices.withUnsafeBufferPointer { ix in
                lf_cms_stamp_bake(p.baseAddress, UInt32(positions.count / 3),
                                  ix.baseAddress, UInt32(indices.count),
                                  resolution, &err, err.count)
            }
        }
        guard let handle else {
            throw Failure(description: err.withUnsafeBufferPointer { String(cString: $0.baseAddress!) })
        }
        return SculptStamp(handle: handle, lo: lo, hi: hi, triangles: indices.count / 3)
    }
}
