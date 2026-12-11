import CLavaForgeRender
import Foundation
import LavaForgeCore

/// Bindless texture indices extracted from a glTF mesh primitive.
struct MeshTextureSet {
    var albedo: Int32 = -1
    var normal: Int32 = -1
    var normalScale: Float = 1.0
    var metallicRoughness: Int32 = -1
    var emissive: Int32 = -1
    var isUnlit: Bool = false

    var hasAny: Bool {
        albedo >= 0 || normal >= 0 || metallicRoughness >= 0 || emissive >= 0 || isUnlit
    }
}

/// Uploads glTF images into the renderer's bindless texture table (deduplicated
/// by asset path + image index + colour space) and maintains per-node GPU
/// `LFMaterial` handles for textured meshes.
final class TextureCache {
    private struct Key: Hashable {
        let asset: String
        let imageIndex: Int
        let srgb: Bool
    }

    private var uploaded: [Key: Int32] = [:]
    private var byMesh: [Int32: MeshTextureSet] = [:]
    private var nodeMaterials: [Int32: UInt32] = [:]

    func register(
        model: GLTFModel, assetKey: String, meshIDs: [Int32?],
        renderer: OpaquePointer, log: (String) -> Void
    ) {
        for (i, mesh) in model.meshes.enumerated() {
            guard i < meshIDs.count, let id = meshIDs[i] else { continue }
            var set = MeshTextureSet()
            set.isUnlit = mesh.isUnlit
            if !model.images.isEmpty {
                set.albedo = upload(model: model, assetKey: assetKey, index: mesh.albedoTexture,
                                    srgb: true, renderer: renderer, log: log)
                set.normal = upload(model: model, assetKey: assetKey, index: mesh.normalTexture,
                                    srgb: false, renderer: renderer, log: log)
                set.normalScale = mesh.normalScale
                set.metallicRoughness = upload(model: model, assetKey: assetKey,
                                               index: mesh.metallicRoughnessTexture,
                                               srgb: false, renderer: renderer, log: log)
                set.emissive = upload(model: model, assetKey: assetKey, index: mesh.emissiveTexture,
                                      srgb: true, renderer: renderer, log: log)
            }
            if set.hasAny {
                byMesh[id] = set
            }
        }
    }

    /// Returns a GPU material handle for `node` if its mesh has textures
    /// (updating it in place with the node's live colour/PBR/emissive factors),
    /// or 0 when untextured.
    func materialHandle(for node: SceneNode, renderer: OpaquePointer) -> UInt32 {
        guard let tex = byMesh[node.mesh] else { return 0 }
        var mat = LFMaterial()
        mat.color = (node.color.x, node.color.y, node.color.z, node.color.w)
        mat.metallic = node.metallic
        mat.roughness = node.roughness
        mat.emissive = node.emissive
        mat.normal_strength = tex.normalScale
        if let glass = node.glass {
            mat.shading_model = LF_SHADING_GLASS
            mat.ior = glass.ior
            mat.thickness = glass.thickness
        } else if tex.isUnlit {
            mat.shading_model = LF_SHADING_UNLIT
        } else {
            mat.shading_model = LF_SHADING_PBR
        }
        mat.checker = node.checker
        mat.albedo_tex = tex.albedo
        mat.normal_tex = tex.normal
        mat.mr_tex = tex.metallicRoughness
        mat.emissive_tex = tex.emissive

        if let existing = nodeMaterials[node.id] {
            lf_renderer_update_material(renderer, existing, &mat)
            return existing
        }
        var error = [CChar](repeating: 0, count: 256)
        let handle = lf_renderer_create_material(renderer, &mat, &error, error.count)
        if handle != 0 {
            nodeMaterials[node.id] = handle
        }
        return handle
    }

    private func upload(
        model: GLTFModel, assetKey: String, index: Int?, srgb: Bool,
        renderer: OpaquePointer, log: (String) -> Void
    ) -> Int32 {
        guard let index, index >= 0, index < model.images.count else { return -1 }
        let key = Key(asset: assetKey, imageIndex: index, srgb: srgb)
        if let existing = uploaded[key] { return existing }
        let data = model.images[index]
        guard !data.isEmpty else { return -1 }
        var error = [CChar](repeating: 0, count: 256)
        let slot: Int32 = data.withUnsafeBytes { raw in
            guard let ptr = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return -1 }
            return lf_renderer_create_texture_encoded(
                renderer, ptr, data.count, srgb ? 1 : 0, &error, error.count
            )
        }
        if slot < 0 {
            log("texture \(assetKey)#\(index) failed: \(String(cString: error))")
        }
        uploaded[key] = slot
        return slot
    }

    /// Loads an optional equirectangular `.hdr` environment map into the
    /// renderer (or reverts to the built-in studio gradient when `path` is nil).
    func setEnvironment(
        path: String?, baseURL: URL, renderer: OpaquePointer, log: (String) -> Void
    ) {
        var error = [CChar](repeating: 0, count: 256)
        guard let path, !path.isEmpty else {
            _ = lf_renderer_set_environment_hdr(renderer, nil, 0, &error, error.count)
            return
        }
        let url = path.hasPrefix("/")
            ? URL(fileURLWithPath: path)
            : baseURL.appendingPathComponent(path)
        guard let data = try? Data(contentsOf: url), !data.isEmpty else {
            log("environment HDR not found: \(url.path)")
            return
        }
        let rc: Int32 = data.withUnsafeBytes { raw in
            guard let ptr = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return -1 }
            return lf_renderer_set_environment_hdr(renderer, ptr, data.count, &error, error.count)
        }
        if rc != 0 {
            log("environment HDR failed (\(url.lastPathComponent)): \(String(cString: error))")
        } else {
            log("loaded environment HDR \(url.lastPathComponent)")
        }
    }
}
