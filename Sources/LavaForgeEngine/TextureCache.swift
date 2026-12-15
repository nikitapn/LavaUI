import CLavaForgeRender
import Foundation
import LavaForgeAPI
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

    /// Returns a GPU material handle for `node` if its mesh has textures or uses
    /// a dedicated shading model like `LF_SHADING_VOXEL` (updating it in place
    /// with the node's live colour/PBR/emissive factors), or 0 for plain PBR.
    /// `overrides` are maps a script gave this node (`ScriptTextures`): each
    /// non-negative one replaces the mesh's own, and any makes a material
    /// for a mesh that has none.
    func materialHandle(for node: SceneNode, renderer: OpaquePointer,
                        overrides: MeshTextureSet? = nil) -> UInt32 {
        if node.voxel != nil {
            var mat = LFMaterial()
            mat.color = (node.color.x, node.color.y, node.color.z, node.color.w)
            mat.metallic = node.metallic
            mat.roughness = node.roughness
            mat.emissive = node.emissive
            mat.normal_strength = 1.0
            mat.shading_model = LF_SHADING_VOXEL
            mat.albedo_tex = -1
            mat.normal_tex = -1
            mat.mr_tex = -1
            mat.emissive_tex = -1
            if let existing = nodeMaterials[node.id] {
                lf_renderer_update_material(renderer, existing, &mat)
                return existing
            }
            var error = [CChar](repeating: 0, count: 256)
            let handle = lf_renderer_create_material(renderer, &mat, &error, error.count)
            if handle != 0 { nodeMaterials[node.id] = handle }
            return handle
        }
        guard var tex = byMesh[node.mesh] ?? overrides.map({ _ in MeshTextureSet() }) else { return 0 }
        if let overrides {
            if overrides.albedo >= 0 { tex.albedo = overrides.albedo }
            if overrides.normal >= 0 { tex.normal = overrides.normal }
            if overrides.metallicRoughness >= 0 { tex.metallicRoughness = overrides.metallicRoughness }
            if overrides.emissive >= 0 { tex.emissive = overrides.emissive }
        }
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
            log("texture \(assetKey)#\(index) failed: \(cText(error))")
        }
        uploaded[key] = slot
        return slot
    }

    /// Retains the uploaded image data so an edited or removed file cannot
    /// change the environment during Vulkan device replacement.
    private var uploadEnvironment: ((OpaquePointer, (String) -> Void) -> Bool)?

    func copyEnvironment(to cache: TextureCache, renderer: OpaquePointer, log: (String) -> Void) throws {
        guard let uploadEnvironment else { return }
        guard uploadEnvironment(renderer, log) else {
            throw EngineFailure(message: "Could not restore the environment on the replacement renderer.")
        }
        cache.uploadEnvironment = uploadEnvironment
    }

    func validateReplacement(_ cache: TextureCache) throws {
        for (key, slot) in uploaded where slot >= 0 && (cache.uploaded[key] ?? -1) < 0 {
            throw EngineFailure(message: "Could not restore texture \(key.asset)#\(key.imageIndex).")
        }
    }

    /// Loads an optional environment map into the renderer:
    /// - `nil` or empty: reverts to the built-in procedural studio gradient.
    /// - A directory containing 6 cubemap faces (`posx/negx/posy/negy/posz/negz`,
    ///   `px/nx/py/ny/pz/nz`, or `right/left/top/bottom/front/back`): loads as a
    ///   skybox + IBL cubemap.
    /// - A Radiance `.hdr` file: loads as an equirectangular IBL environment.
    func setEnvironment(
        path: String?, baseURL: URL, renderer: OpaquePointer, log: (String) -> Void
    ) {
        var error = [CChar](repeating: 0, count: 256)
        guard let path, !path.isEmpty else {
            if lf_renderer_set_environment_hdr(renderer, nil, 0, &error, error.count) == 0 {
                uploadEnvironment = nil
            }
            return
        }
        let url = path.hasPrefix("/")
            ? URL(fileURLWithPath: path)
            : baseURL.appendingPathComponent(path)

        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) else {
            log("environment not found: \(url.path)")
            return
        }
        if isDir.boolValue {
            loadCubemapDirectory(url: url, renderer: renderer, log: log)
            return
        }
        guard let data = try? Data(contentsOf: url), !data.isEmpty else {
            log("environment HDR unreadable: \(url.path)")
            return
        }
        let name = url.lastPathComponent
        let upload: (OpaquePointer, (String) -> Void) -> Bool = { renderer, log in
            var error = [CChar](repeating: 0, count: 256)
            let rc = data.withUnsafeBytes { raw in
                lf_renderer_set_environment_hdr(renderer, raw.bindMemory(to: UInt8.self).baseAddress,
                                                data.count, &error, error.count)
            }
            if rc != 0 {
                log("environment HDR failed (\(name)): \(cText(error))")
                return false
            }
            log("loaded environment HDR \(name)")
            return true
        }
        if upload(renderer, log) { uploadEnvironment = upload }
    }

    private func loadCubemapDirectory(
        url: URL, renderer: OpaquePointer, log: (String) -> Void
    ) {
        let entries = (try? FileManager.default.contentsOfDirectory(atPath: url.path)) ?? []
        let imageExts: Set<String> = ["png", "jpg", "jpeg", "hdr"]
        let files = entries.filter {
            imageExts.contains(($0 as NSString).pathExtension.lowercased())
        }
        // Vulkan cubemap layer order: [+X, -X, +Y, -Y, +Z, -Z].
        let faceTokens: [[String]] = [
            ["posx", "px", "right", "+x"],
            ["negx", "nx", "left", "-x"],
            ["posy", "py", "top", "up", "+y"],
            ["negy", "ny", "bottom", "down", "-y"],
            ["posz", "pz", "front", "+z"],
            ["negz", "nz", "back", "-z"],
        ]
        var faceData: [Data] = []
        faceData.reserveCapacity(6)
        for (idx, tokens) in faceTokens.enumerated() {
            guard let match = files.first(where: { name in
                let stem = (name as NSString).deletingPathExtension.lowercased()
                return tokens.contains(where: { tok in
                    stem == tok || stem.hasSuffix("_\(tok)") || stem.hasSuffix("-\(tok)")
                })
            }) else {
                log("cubemap \(url.lastPathComponent): missing face \(idx) (\(tokens[0]))")
                return
            }
            let faceURL = url.appendingPathComponent(match)
            guard let data = try? Data(contentsOf: faceURL), !data.isEmpty else {
                log("cubemap \(url.lastPathComponent): could not read \(match)")
                return
            }
            faceData.append(data)
        }

        let faces = faceData
        let name = url.lastPathComponent
        let upload: (OpaquePointer, (String) -> Void) -> Bool = { renderer, log in
            var error = [CChar](repeating: 0, count: 256)
            let rc = Self.withFacePointers(faces) { ptrs, sizes in
                lf_renderer_set_skybox_cubemap(renderer, ptrs, sizes, &error, error.count)
            }
            if rc != 0 {
                log("cubemap failed (\(name)): \(cText(error))")
                return false
            }
            log("loaded skybox cubemap \(name)")
            return true
        }
        if upload(renderer, log) { uploadEnvironment = upload }
    }

    private static func withFacePointers(
        _ faces: [Data],
        _ body: (UnsafePointer<UnsafePointer<UInt8>?>, UnsafePointer<Int>) -> Int32
    ) -> Int32 {
        let sizes = faces.map(\.count)
        return faces[0].withUnsafeBytes { b0 in
            faces[1].withUnsafeBytes { b1 in
                faces[2].withUnsafeBytes { b2 in
                    faces[3].withUnsafeBytes { b3 in
                        faces[4].withUnsafeBytes { b4 in
                            faces[5].withUnsafeBytes { b5 in
                                let ptrs: [UnsafePointer<UInt8>?] = [
                                    b0.baseAddress?.assumingMemoryBound(to: UInt8.self),
                                    b1.baseAddress?.assumingMemoryBound(to: UInt8.self),
                                    b2.baseAddress?.assumingMemoryBound(to: UInt8.self),
                                    b3.baseAddress?.assumingMemoryBound(to: UInt8.self),
                                    b4.baseAddress?.assumingMemoryBound(to: UInt8.self),
                                    b5.baseAddress?.assumingMemoryBound(to: UInt8.self),
                                ]
                                return ptrs.withUnsafeBufferPointer { pBuf in
                                    sizes.withUnsafeBufferPointer { sBuf in
                                        body(pBuf.baseAddress!, sBuf.baseAddress!)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
