import Foundation

/// A glTF 2.0 model, read into what LavaForge draws: meshes and a node tree.
///
/// Static geometry only, which is all the engine has yet: positions, normals,
/// the first texture coordinates, indices, and each material's base colour
/// factor. Textures, skins, morph targets, animations, cameras and lights are
/// skipped, and so is any primitive that is not a triangle list — each with a
/// line in `skipped`, so an import that lost something says what.
///
/// Both forms: `.glb`, one file, and `.gltf`, JSON with its buffers beside it
/// or inline as `data:` URIs.
public struct GLTFModel: Sendable {
    public struct Mesh: Sendable {
        /// The glTF mesh's name, `#n` after it for its n-th primitive when it
        /// has several.
        public var name: String
        public var data: MeshData
        /// The material's base colour, sRGB like every colour here (glTF
        /// writes it linear).
        public var color: Vec4
        /// The material's `emissiveFactor`, as the share of the colour that
        /// shows unlit.
        public var emissive: Float
        /// PBR metallic (0…1) and perceptual roughness (0.04…1).
        public var metallic: Float = 0
        public var roughness: Float = 0.45
        /// From `KHR_materials_transmission` (any transmission makes it
        /// glass), `KHR_materials_ior` and `KHR_materials_volume`'s
        /// thickness.
        public var glass: Glass?
        /// From `KHR_materials_unlit`.
        public var isUnlit: Bool = false
        /// Indices into `GLTFModel.images` (nil = none).
        public var albedoTexture: Int? = nil
        public var normalTexture: Int? = nil
        public var normalScale: Float = 1.0
        public var metallicRoughnessTexture: Int? = nil
        public var emissiveTexture: Int? = nil
    }

    public struct Node: Sendable {
        public var name: String
        /// An index into `nodes`, always earlier; -1 at the model's root.
        public var parent: Int
        public var transform: Transform
        /// An index into `meshes`; nil for a node that only holds others.
        public var mesh: Int?
        /// `extras.script` and `extras.parameters`, which an exporter writes
        /// from an object's custom properties (Blender does).
        public var script: ScriptBinding?
        /// `extras.volume`: this node is a `MetaballVolume` and its children
        /// are the blobs. LavaForge's own, so its colour is sRGB as written.
        public var volume: MetaballVolume?
        public var color: Vec4?
        public var emissive: Float = 0
        /// From glTF `cameras`.
        public var camera: CameraConfig? = nil
        /// From `KHR_lights_punctual`.
        public var light: LightConfig? = nil
    }

    public var meshes: [Mesh] = []
    /// Parents before their children.
    public var nodes: [Node] = []
    /// Encoded image bytes (PNG, JPEG, etc.) indexed by glTF image index.
    public var images: [Data] = []
    public var skipped: [String] = []

    public init(meshes: [Mesh], nodes: [Node], images: [Data] = [], skipped: [String] = []) {
        self.meshes = meshes
        self.nodes = nodes
        self.images = images
        self.skipped = skipped
    }

    public static func load(contentsOf url: URL) throws -> GLTFModel {
        let bytes = try Data(contentsOf: url)
        return try parse(bytes, baseURL: url.deletingLastPathComponent())
    }

    /// `baseURL` is where a `.gltf`'s external buffers are; nil refuses them.
    public static func parse(_ bytes: Data, baseURL: URL? = nil) throws -> GLTFModel {
        var json = bytes
        var binary: Data?
        if bytes.count >= 12, bytes.readU32(0) == 0x4654_6C67 {  // "glTF"
            (json, binary) = try splitGLB(bytes)
        }
        let document: Document
        do {
            document = try JSONDecoder().decode(Document.self, from: json)
        } catch {
            throw GLTFError("not glTF JSON: \(error)")
        }
        guard document.asset.version.hasPrefix("2") else {
            throw GLTFError("glTF \(document.asset.version); only 2.x is read")
        }
        let buffers = try (document.buffers ?? []).enumerated().map { index, buffer in
            try load(buffer, index: index, binary: binary, baseURL: baseURL)
        }
        var reader = Reader(document: document, buffers: buffers, baseURL: baseURL)
        return try reader.read()
    }

    // MARK: - GLB

    private static func splitGLB(_ bytes: Data) throws -> (Data, Data?) {
        guard bytes.readU32(4) == 2 else { throw GLTFError("GLB version \(bytes.readU32(4))") }
        let total = min(Int(bytes.readU32(8)), bytes.count)
        var offset = 12
        var json: Data?, binary: Data?
        while offset + 8 <= total {
            let length = Int(bytes.readU32(offset))
            let kind = bytes.readU32(offset + 4)
            let start = offset + 8
            guard start + length <= total else { throw GLTFError("GLB chunk runs past the file") }
            let chunk = bytes.subdata(in: bytes.startIndex + start..<bytes.startIndex + start + length)
            if kind == 0x4E4F_534A { json = json ?? chunk }  // "JSON"
            if kind == 0x004E_4942 { binary = binary ?? chunk }  // "BIN\0"
            offset = start + ((length + 3) & ~3)
        }
        guard let json else { throw GLTFError("GLB has no JSON chunk") }
        return (json, binary)
    }

    private static func load(
        _ buffer: Document.Buffer, index: Int, binary: Data?, baseURL: URL?
    ) throws -> Data {
        guard let uri = buffer.uri else {
            // The one buffer a GLB may leave without a URI is its BIN chunk.
            guard index == 0, let binary else { throw GLTFError("buffer \(index) has no data") }
            return binary
        }
        if uri.hasPrefix("data:") {
            guard let comma = uri.firstIndex(of: ","), uri[..<comma].hasSuffix(";base64"),
                  let data = Data(base64Encoded: String(uri[uri.index(after: comma)...]))
            else { throw GLTFError("buffer \(index): a data URI that is not base64") }
            return data
        }
        guard let baseURL else { throw GLTFError("buffer \(index) is a file, and there is no folder to read it from") }
        let path = uri.removingPercentEncoding ?? uri
        // A model names files beside it, not anywhere on the disk.
        guard !path.hasPrefix("/"), !path.split(separator: "/").contains("..") else {
            throw GLTFError("buffer \(index) points outside the model's folder: \(uri)")
        }
        return try Data(contentsOf: baseURL.appendingPathComponent(path))
    }

    // MARK: - The document, as far as it is read

    struct Document: Decodable {
        struct Asset: Decodable { var version: String }
        struct Scene: Decodable { var nodes: [Int]? }
        struct Node: Decodable {
            var name: String?
            var children: [Int]?
            var mesh: Int?
            var camera: Int?
            var translation: [Float]?
            var rotation: [Float]?
            var scale: [Float]?
            var matrix: [Float]?
            var extras: Extras?
            var extensions: NodeExtensions?
            struct NodeExtensions: Decodable {
                var KHR_lights_punctual: LightRef?
                struct LightRef: Decodable { var light: Int }
            }
        }
        struct Camera: Decodable {
            var name: String?
            var type: String
            var perspective: Perspective?
            struct Perspective: Decodable {
                var aspectRatio: Float?
                var yfov: Float
                var znear: Float
                var zfar: Float?
            }
        }
        struct DocExtensions: Decodable {
            var KHR_lights_punctual: LightsPunctual?
            struct LightsPunctual: Decodable {
                var lights: [PunctualLight]
            }
            struct PunctualLight: Decodable {
                var name: String?
                var type: String
                var color: [Float]?
                var intensity: Float?
                var range: Float?
                var spot: Spot?
                struct Spot: Decodable {
                    var innerConeAngle: Float?
                    var outerConeAngle: Float?
                }
            }
        }
        struct Extras: Decodable {
            var script: String?
            var parameters: String?
            var volume: Volume?
        }
        /// `{"box": [x0, y0, z0, x1, y1, z1], "resolution": [x, y, z],
        ///   "threshold": 0.25, "color": [r, g, b, a], "emissive": 0.5,
        ///   "model": "fluid" or "lamp" (`VolumeModel`; fluid if absent)}`
        struct Volume: Decodable {
            var box: [Float]
            var resolution: [Int32]
            var threshold: Float?
            var color: [Float]?
            var emissive: Float?
            var model: String?
        }
        struct Mesh: Decodable {
            var name: String?
            var primitives: [Primitive]
        }
        struct Primitive: Decodable {
            var attributes: [String: Int]
            var indices: Int?
            var material: Int?
            var mode: Int?
        }
        struct Accessor: Decodable {
            var bufferView: Int?
            var byteOffset: Int?
            var componentType: Int
            var normalized: Bool?
            var count: Int
            var type: String
            var sparse: Sparse?
            struct Sparse: Decodable { var count: Int }
        }
        struct BufferView: Decodable {
            var buffer: Int
            var byteOffset: Int?
            var byteLength: Int
            var byteStride: Int?
        }
        struct Buffer: Decodable { var uri: String? }
        struct Image: Decodable {
            var uri: String?
            var mimeType: String?
            var bufferView: Int?
        }
        struct Texture: Decodable {
            var sampler: Int?
            var source: Int?
        }
        struct TextureInfo: Decodable {
            var index: Int
            var texCoord: Int?
        }
        struct NormalTextureInfo: Decodable {
            var index: Int
            var texCoord: Int?
            var scale: Float?
        }
        struct Material: Decodable {
            var name: String?
            var pbrMetallicRoughness: PBR?
            var normalTexture: NormalTextureInfo?
            var emissiveTexture: TextureInfo?
            var emissiveFactor: [Float]?
            var extensions: Extensions?
            struct PBR: Decodable {
                var baseColorFactor: [Float]?
                var baseColorTexture: TextureInfo?
                var metallicFactor: Float?
                var roughnessFactor: Float?
                var metallicRoughnessTexture: TextureInfo?
            }
            struct Extensions: Decodable {
                var KHR_materials_transmission: Transmission?
                var KHR_materials_ior: IOR?
                var KHR_materials_volume: Volume?
                var KHR_materials_unlit: Unlit?
                struct Transmission: Decodable { var transmissionFactor: Float? }
                struct IOR: Decodable { var ior: Float? }
                struct Volume: Decodable { var thicknessFactor: Float? }
                struct Unlit: Decodable {}
            }
        }

        var asset: Asset
        var scene: Int?
        var scenes: [Scene]?
        var nodes: [Node]?
        var meshes: [Mesh]?
        var cameras: [Camera]?
        var accessors: [Accessor]?
        var bufferViews: [BufferView]?
        var buffers: [Buffer]?
        var images: [Image]?
        var textures: [Texture]?
        var materials: [Material]?
        var extensions: DocExtensions?
    }

    // MARK: - Reading

    private struct Reader {
        let document: Document
        let buffers: [Data]
        let baseURL: URL?
        var model = GLTFModel(meshes: [], nodes: [])
        /// glTF mesh index → the indices of its primitives in `model.meshes`.
        var primitives: [Int: [Int]] = [:]

        init(document: Document, buffers: [Data], baseURL: URL?) {
            self.document = document
            self.buffers = buffers
            self.baseURL = baseURL
        }

        mutating func read() throws -> GLTFModel {
            loadImages()
            let nodes = document.nodes ?? []
            let roots: [Int]
            if let scenes = document.scenes, !scenes.isEmpty {
                roots = scenes[min(max(document.scene ?? 0, 0), scenes.count - 1)].nodes ?? []
            } else {
                // No scene: every node no other node claims is a root.
                let children = Set(nodes.flatMap { $0.children ?? [] })
                roots = nodes.indices.filter { !children.contains($0) }
            }
            var visited = Set<Int>()
            for root in roots { try visit(root, parent: -1, visited: &visited) }
            return model
        }

        /// Depth first, so a parent is always listed before its children.
        private mutating func visit(_ index: Int, parent: Int, visited: inout Set<Int>) throws {
            let nodes = document.nodes ?? []
            guard nodes.indices.contains(index) else { throw GLTFError("node \(index) does not exist") }
            // A node has one parent in glTF; a loop or a shared child is a
            // broken file, and reading it twice would never end.
            guard visited.insert(index).inserted else { throw GLTFError("node \(index) is reached twice") }
            let node = nodes[index]
            let name = node.name ?? "Node \(index)"
            let script = node.extras?.script.map { ScriptBinding($0, node.extras?.parameters ?? "") }

            var meshIndices: [Int] = []
            if let mesh = node.mesh { meshIndices = try meshes(of: mesh) }
            var volume: MetaballVolume?
            var volumeColor: Vec4?
            var volumeEmissive: Float = 0
            if let v = node.extras?.volume {
                guard v.box.count == 6, v.resolution.count == 3,
                      v.resolution.allSatisfy({ (2...256).contains($0) }),
                      v.box[0] < v.box[3], v.box[1] < v.box[4], v.box[2] < v.box[5]
                else { throw GLTFError("\(name): extras.volume needs a box of 6 and a resolution of 3 (2…256)") }
                guard let model = VolumeModel(rawValue: v.model ?? "fluid") else {
                    throw GLTFError("\(name): extras.volume.model is \"fluid\" or \"lamp\"")
                }
                volume = MetaballVolume(
                    box: Box(min: Vec3(v.box[0], v.box[1], v.box[2]), max: Vec3(v.box[3], v.box[4], v.box[5])),
                    resolution: SIMD3(v.resolution[0], v.resolution[1], v.resolution[2]),
                    threshold: v.threshold ?? 0.25, model: model
                )
                if let c = v.color, c.count == 4 { volumeColor = Vec4(c[0], c[1], c[2], c[3]) }
                volumeEmissive = v.emissive ?? 0
            }
            let me = model.nodes.count
            let camConfig = node.camera.flatMap { cameraConfig(of: $0) }
            let lightConfig = node.extensions?.KHR_lights_punctual.flatMap { punctualLight(of: $0.light) }
            model.nodes.append(Node(
                name: name, parent: parent, transform: transform(of: node),
                mesh: meshIndices.count == 1 ? meshIndices[0] : nil, script: script,
                volume: volume, color: volumeColor, emissive: volumeEmissive,
                camera: camConfig, light: lightConfig
            ))
            // A mesh of several primitives — several materials — is a child
            // node per primitive, since a node draws one mesh in one colour.
            if meshIndices.count > 1 {
                for primitive in meshIndices {
                    model.nodes.append(Node(
                        name: model.meshes[primitive].name, parent: me, transform: Transform(),
                        mesh: primitive, script: nil, volume: nil, color: nil
                    ))
                }
            }
            for child in node.children ?? [] { try visit(child, parent: me, visited: &visited) }
        }

        private func transform(of node: Document.Node) -> Transform {
            if let m = node.matrix, m.count == 16 {
                return Mat4(
                    Vec4(m[0], m[1], m[2], m[3]), Vec4(m[4], m[5], m[6], m[7]),
                    Vec4(m[8], m[9], m[10], m[11]), Vec4(m[12], m[13], m[14], m[15])
                ).decomposed
            }
            var transform = Transform()
            if let t = node.translation, t.count == 3 { transform.position = Vec3(t[0], t[1], t[2]) }
            if let s = node.scale, s.count == 3 { transform.scale = Vec3(s[0], s[1], s[2]) }
            if let r = node.rotation, r.count == 4 {
                transform.rotation = Quat(x: r[0], y: r[1], z: r[2], w: r[3]).normalized
            }
            return transform
        }

        /// Every primitive of glTF mesh `index`, read once however many
        /// nodes use it.
        private mutating func meshes(of index: Int) throws -> [Int] {
            if let known = primitives[index] { return known }
            guard let mesh = document.meshes?[safe: index] else { throw GLTFError("mesh \(index) does not exist") }
            let base = mesh.name ?? "Mesh \(index)"
            var made: [Int] = []
            for (n, primitive) in mesh.primitives.enumerated() {
                let name = mesh.primitives.count > 1 ? "\(base) #\(n)" : base
                guard (primitive.mode ?? 4) == 4 else {
                    model.skipped.append("\(name): primitive mode \(primitive.mode ?? 4), not triangles")
                    continue
                }
                guard let position = primitive.attributes["POSITION"] else {
                    model.skipped.append("\(name): no positions")
                    continue
                }
                let positions = try vectors3(position)
                let indices: [UInt32] = try primitive.indices.map(integers)
                    ?? (0..<UInt32(positions.count)).map { $0 }
                let normals = try primitive.attributes["NORMAL"].map(vectors3)
                    ?? MeshData.smoothNormals(positions: positions, indices: indices)
                let uvs = try primitive.attributes["TEXCOORD_0"].map(vectors2)
                    ?? [SIMD2<Float>](repeating: .zero, count: positions.count)
                let data = MeshData(positions: positions, normals: normals, uvs: uvs, indices: indices)
                guard data.isValid else {
                    model.skipped.append("\(name): attribute counts or indices do not agree")
                    continue
                }
                let material = primitive.material.flatMap { document.materials?[safe: $0] }
                let emissive = material?.emissiveFactor?.max() ?? 0
                var glass: Glass?
                if let ext = material?.extensions, (ext.KHR_materials_transmission?.transmissionFactor ?? 0) > 0 {
                    glass = Glass(
                        ior: ext.KHR_materials_ior?.ior ?? 1.5,
                        thickness: ext.KHR_materials_volume?.thicknessFactor ?? 0.5
                    )
                }
                let pbr = material?.pbrMetallicRoughness
                let albedoTex = imageIndex(of: pbr?.baseColorTexture?.index)
                let normalTex = imageIndex(of: material?.normalTexture?.index)
                let normalScale = min(max(material?.normalTexture?.scale ?? 1.0, 0), 1)
                let mrTex = imageIndex(of: pbr?.metallicRoughnessTexture?.index)
                let emissiveTex = imageIndex(of: material?.emissiveTexture?.index)
                // A material that omits metallicFactor means 1.0, per glTF 2.0, and
                // Blender omits it for full metal. A primitive with no material
                // stays non-metal. Roughness departs from the spec's 1.0 unless a
                // metallicRoughnessTexture is bound, whose values it would scale.
                let defaultMetallic: Float = material != nil ? 1.0 : 0.0
                let defaultRoughness: Float = mrTex != nil ? 1.0 : 0.45
                let metallic = min(max(pbr?.metallicFactor ?? defaultMetallic, 0), 1)
                let roughness = min(max(pbr?.roughnessFactor ?? defaultRoughness, 0.04), 1)
                let baseColor = color(of: primitive.material, hasTexture: albedoTex != nil)
                let isUnlit = material?.extensions?.KHR_materials_unlit != nil
                model.meshes.append(Mesh(
                    name: name, data: data, color: baseColor,
                    emissive: min(max(emissive, 0), 1),
                    metallic: metallic, roughness: roughness, glass: glass,
                    isUnlit: isUnlit,
                    albedoTexture: albedoTex, normalTexture: normalTex,
                    normalScale: normalScale, metallicRoughnessTexture: mrTex,
                    emissiveTexture: emissiveTex
                ))
                made.append(model.meshes.count - 1)
            }
            primitives[index] = made
            return made
        }

        private mutating func cameraConfig(of index: Int) -> CameraConfig? {
            guard let cam = document.cameras?[safe: index] else { return nil }
            guard cam.type == "perspective", let p = cam.perspective else {
                model.skipped.append("camera \(cam.name ?? "#\(index)"): orthographic cameras are not supported")
                return nil
            }
            let fovDeg = p.yfov * 180 / .pi
            let width: UInt32 = 1280
            let height: UInt32 = p.aspectRatio.map { ar in
                UInt32(max(64, Int((Float(width) / max(ar, 0.1)).rounded())))
            } ?? 720
            return CameraConfig(
                fovDegrees: fovDeg, near: p.znear, far: p.zfar ?? 200,
                width: width, height: height
            )
        }

        private func punctualLight(of index: Int) -> LightConfig? {
            guard let l = document.extensions?.KHR_lights_punctual?.lights[safe: index] else { return nil }
            let kind: LightConfig.Kind
            switch l.type {
            case "directional": kind = .directional
            case "spot": kind = .spot
            default: kind = .point
            }
            let c = l.color.flatMap { $0.count == 3 ? Vec3(srgb($0[0]), srgb($0[1]), srgb($0[2])) : nil }
                ?? Vec3(1, 1, 1)
            // glTF KHR_lights_punctual intensities are in candela (point/spot)
            // or lux (directional); Blender exports watts/(4*pi) ~ candela.
            let intensity = max(l.intensity ?? 1.0, 0)
            let range = max(l.range ?? 0, 0)
            let innerDeg = (l.spot?.innerConeAngle ?? 0) * 180 / .pi
            let outerDeg = (l.spot?.outerConeAngle ?? (.pi / 4)) * 180 / .pi
            return LightConfig(
                kind: kind, color: c, intensity: intensity, range: range,
                radius: kind == .directional ? 0.05 : 0.15,
                innerAngleDegrees: innerDeg, outerAngleDegrees: max(outerDeg, innerDeg + 1)
            )
        }

        private func color(of material: Int?, hasTexture: Bool) -> Vec4 {
            guard let factor = material.flatMap({ document.materials?[safe: $0] })?
                .pbrMetallicRoughness?.baseColorFactor, factor.count == 4
            else { return hasTexture ? Vec4(1, 1, 1, 1) : Vec4(0.8, 0.8, 0.8, 1) }
            return Vec4(srgb(factor[0]), srgb(factor[1]), srgb(factor[2]), factor[3])
        }

        private func imageIndex(of textureIndex: Int?) -> Int? {
            guard let ti = textureIndex,
                  let src = document.textures?[safe: ti]?.source,
                  model.images.indices.contains(src),
                  !model.images[src].isEmpty
            else { return nil }
            return src
        }

        private mutating func loadImages() {
            guard let images = document.images, !images.isEmpty else { return }
            model.images.reserveCapacity(images.count)
            for (index, img) in images.enumerated() {
                if let bvIndex = img.bufferView {
                    if let view = document.bufferViews?[safe: bvIndex],
                       let buffer = buffers[safe: view.buffer] {
                        let start = view.byteOffset ?? 0
                        let end = start + view.byteLength
                        if start >= 0 && end <= buffer.count {
                            model.images.append(buffer.subdata(in: buffer.startIndex + start..<buffer.startIndex + end))
                            continue
                        }
                    }
                    model.skipped.append("image \(index): invalid bufferView \(bvIndex)")
                    model.images.append(Data())
                } else if let uri = img.uri {
                    if uri.hasPrefix("data:") {
                        if let comma = uri.firstIndex(of: ","),
                           uri[..<comma].hasSuffix(";base64"),
                           let data = Data(base64Encoded: String(uri[uri.index(after: comma)...])) {
                            model.images.append(data)
                            continue
                        }
                        model.skipped.append("image \(index): unsupported data URI")
                        model.images.append(Data())
                    } else if let baseURL {
                        let path = uri.removingPercentEncoding ?? uri
                        if !path.hasPrefix("/"), !path.split(separator: "/").contains(".."),
                           let data = try? Data(contentsOf: baseURL.appendingPathComponent(path)) {
                            model.images.append(data)
                            continue
                        }
                        model.skipped.append("image \(index): could not read \(uri)")
                        model.images.append(Data())
                    } else {
                        model.skipped.append("image \(index): external URI \(uri) without base folder")
                        model.images.append(Data())
                    }
                } else {
                    model.images.append(Data())
                }
            }
        }

        // MARK: Accessors

        private func vectors3(_ accessor: Int) throws -> [Vec3] {
            let floats = try components(accessor, type: "VEC3", width: 3)
            return stride(from: 0, to: floats.count, by: 3).map { Vec3(floats[$0], floats[$0 + 1], floats[$0 + 2]) }
        }

        private func vectors2(_ accessor: Int) throws -> [SIMD2<Float>] {
            let floats = try components(accessor, type: "VEC2", width: 2)
            return stride(from: 0, to: floats.count, by: 2).map { SIMD2(floats[$0], floats[$0 + 1]) }
        }

        private func integers(_ accessor: Int) throws -> [UInt32] {
            let a = try self.accessor(accessor, type: "SCALAR")
            guard [5121, 5123, 5125].contains(a.componentType) else {
                throw GLTFError("indices of component type \(a.componentType)")
            }
            return try elements(a, width: 1).map { UInt32($0) }
        }

        /// Float components, `width` per element; normalized integers mapped
        /// to 0…1 or −1…1 as the specification says.
        private func components(_ index: Int, type: String, width: Int) throws -> [Float] {
            let a = try accessor(index, type: type)
            return try elements(a, width: width).map { raw in
                guard a.normalized == true else { return Float(raw) }
                switch a.componentType {
                case 5121: return Float(raw) / 255
                case 5123: return Float(raw) / 65535
                case 5120: return max(Float(raw) / 127, -1)
                case 5122: return max(Float(raw) / 32767, -1)
                default: return Float(raw)
                }
            }
        }

        private func accessor(_ index: Int, type: String) throws -> Document.Accessor {
            guard let a = document.accessors?[safe: index] else { throw GLTFError("accessor \(index) does not exist") }
            guard a.type == type else { throw GLTFError("accessor \(index) is \(a.type), not \(type)") }
            guard a.sparse == nil else { throw GLTFError("accessor \(index) is sparse, which is not read") }
            return a
        }

        /// Every component of every element as a Double — wide enough for
        /// any component type — reading through the view's stride.
        private func elements(_ a: Document.Accessor, width: Int) throws -> [Double] {
            let size: Int
            switch a.componentType {
            case 5120, 5121: size = 1
            case 5122, 5123: size = 2
            case 5125, 5126: size = 4
            default: throw GLTFError("component type \(a.componentType)")
            }
            // An accessor with no view is all zeros, as the specification says.
            guard let viewIndex = a.bufferView else { return [Double](repeating: 0, count: a.count * width) }
            guard let view = document.bufferViews?[safe: viewIndex], let buffer = buffers[safe: view.buffer]
            else { throw GLTFError("buffer view \(viewIndex) does not exist") }
            let stride = view.byteStride ?? size * width
            let start = (view.byteOffset ?? 0) + (a.byteOffset ?? 0)
            let last = start + (a.count > 0 ? (a.count - 1) * stride + size * width : 0)
            guard last <= (view.byteOffset ?? 0) + view.byteLength, last <= buffer.count else {
                throw GLTFError("accessor reads past its buffer")
            }
            var out: [Double] = []
            out.reserveCapacity(a.count * width)
            buffer.withUnsafeBytes { raw in
                for element in 0..<a.count {
                    let at = start + element * stride
                    for component in 0..<width {
                        let p = at + component * size
                        switch a.componentType {
                        case 5120: out.append(Double(raw.load(fromByteOffset: p, as: Int8.self)))
                        case 5121: out.append(Double(raw.load(fromByteOffset: p, as: UInt8.self)))
                        case 5122: out.append(Double(Int16(littleEndian: raw.loadUnaligned(fromByteOffset: p, as: Int16.self))))
                        case 5123: out.append(Double(UInt16(littleEndian: raw.loadUnaligned(fromByteOffset: p, as: UInt16.self))))
                        case 5125: out.append(Double(UInt32(littleEndian: raw.loadUnaligned(fromByteOffset: p, as: UInt32.self))))
                        default:
                            let bits = UInt32(littleEndian: raw.loadUnaligned(fromByteOffset: p, as: UInt32.self))
                            out.append(Double(Float(bitPattern: bits)))
                        }
                    }
                }
            }
            return out
        }
    }
}

public struct GLTFError: Error, CustomStringConvertible, Sendable {
    public var description: String
    public init(_ description: String) { self.description = description }
}

/// Linear to sRGB-encoded, for glTF's linear colour factors.
func srgb(_ linear: Float) -> Float {
    let c = min(max(linear, 0), 1)
    return c <= 0.0031308 ? c * 12.92 : 1.055 * powf(c, 1 / 2.4) - 0.055
}

extension Data {
    fileprivate func readU32(_ offset: Int) -> UInt32 {
        guard offset + 4 <= count else { return 0 }
        return withUnsafeBytes { UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: offset, as: UInt32.self)) }
    }
}

extension Array {
    fileprivate subscript(safe index: Int) -> Element? {
        indices.contains(index) ? self[index] : nil
    }
}
