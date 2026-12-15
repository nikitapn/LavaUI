import CLavaForgeScriptABI
@_exported import LavaForgeMath

/// Lower-level reach into the engine, for prototyping: look nodes up, move
/// any of them, and give them textures made in Swift.
///
/// ```swift
/// // On a group: turn its children in a ring.
/// for (i, child) in frame.engine.children(of: node.id).enumerated() {
///     let angle = Float(frame.time) + Float(i) * 2 * .pi / 3
///     frame.engine[child]?.position = SIMD3(cos(angle), 0, sin(angle)) * 2
/// }
/// ```
///
/// ```swift
/// mutating func update(_ node: inout Node, _ frame: Frame) {
///     guard frame.time - drawn > 0.1 else { return }
///     drawn = frame.time
///     let image = Image(width: 128, height: 128) { u, v in
///         SIMD4(u, v, Float(sin(frame.time)) * 0.5 + 0.5, 1)
///     }
///     frame.engine.setTexture(image, on: node.id)
/// }
/// ```
///
/// What a script makes here is the engine's, not the script's, and it is
/// named by node and slot: the same call after a reload rewrites the same
/// texture instead of making another. A texture stays until it is cleared
/// or the node whose script made it loses that script.
///
/// Only valid inside the `update` it came with: do not keep it.
public struct Engine: @unchecked Sendable {
    private let table: UnsafePointer<LFScriptEngine>?

    /// An engine that does nothing: what tests run scripts against.
    public init() { table = nil }

    init(_ table: UnsafePointer<LFScriptEngine>?) { self.table = table }

    /// An engine over a table a test made, to run a script without one.
    public init(testing table: UnsafePointer<LFScriptEngine>) { self.table = table }

    /// The first node named `name`.
    public func node(named name: String) -> NodeID? {
        guard let table else { return nil }
        let id = table.pointee.find_node(table.pointee.context, name)
        return id >= 0 ? NodeID(id) : nil
    }

    /// Replaces one of `node`'s material maps with `image`. Writing the same
    /// size again rewrites the texture in place; the upload waits for the
    /// GPU, so call it when the pixels change rather than every frame, and
    /// keep animated images small. False, with the reason in the engine's
    /// log, when the engine refused (nothing to draw it on, too large).
    @discardableResult
    public func setTexture(_ image: Image, on node: NodeID, slot: TextureSlot = .albedo) -> Bool {
        guard let table else { return false }
        var error = [CChar](repeating: 0, count: 256)
        let result = image.pixels.withUnsafeBufferPointer { pixels in
            table.pointee.write_texture(
                table.pointee.context, node.raw, slot.rawValue, UInt32(image.width), UInt32(image.height),
                pixels.baseAddress, pixels.count, &error, error.count
            )
        }
        return result == 0
    }

    /// A node as it is now, any node: read it, or write it back with a
    /// change (`frame.engine[id]?.position.y += 1`). Written at once; a
    /// script that runs later this frame sees it. Played, not authored:
    /// Reset puts it back. For this script's own node, change the `node`
    /// `update` is given instead: what that returns wins.
    public subscript(id: NodeID) -> Node? {
        get {
            guard let table else { return nil }
            var live = LFScriptNode(), authored = LFScriptNode()
            guard table.pointee.get_node(table.pointee.context, id.raw, &live, &authored) == 0 else { return nil }
            var node = Node(live, authored: authored)
            node.id = id
            return node
        }
        nonmutating set {
            guard let table, var value = newValue?.c else { return }
            _ = table.pointee.set_node(table.pointee.context, id.raw, &value)
        }
    }

    /// The node's parent; nil at the root.
    public func parent(of node: NodeID) -> NodeID? {
        guard let table else { return nil }
        let id = table.pointee.parent(table.pointee.context, node.raw)
        return id >= 0 ? NodeID(id) : nil
    }

    /// The node's direct children, in scene order.
    public func children(of node: NodeID) -> [NodeID] {
        guard let table else { return [] }
        let count = table.pointee.children(table.pointee.context, node.raw, nil, 0)
        guard count > 0 else { return [] }
        var ids = [Int32](repeating: -1, count: Int(count))
        let written = table.pointee.children(table.pointee.context, node.raw, &ids, count)
        return ids.prefix(Int(min(written, count))).map(NodeID.init)
    }

    /// The node's world matrix, this frame's writes included.
    public func worldMatrix(of node: NodeID) -> Mat4? {
        guard let table else { return nil }
        var m = [Float](repeating: 0, count: 16)
        guard table.pointee.world_matrix(table.pointee.context, node.raw, &m) == 0 else { return nil }
        return Mat4(
            Vec4(m[0], m[1], m[2], m[3]),
            Vec4(m[4], m[5], m[6], m[7]),
            Vec4(m[8], m[9], m[10], m[11]),
            Vec4(m[12], m[13], m[14], m[15])
        )
    }

    /// Where the node is in the world.
    public func worldPosition(of node: NodeID) -> Vec3? {
        worldMatrix(of: node).map { Vec3($0.c3.x, $0.c3.y, $0.c3.z) }
    }

    /// Gives `slot` back to the node's own material.
    public func clearTexture(on node: NodeID, slot: TextureSlot = .albedo) {
        guard let table else { return }
        table.pointee.clear_texture(table.pointee.context, node.raw, slot.rawValue)
    }
}

/// Which material map a script texture replaces.
public enum TextureSlot: UInt32, Sendable, CaseIterable {
    /// Multiplies the node's colour. sRGB.
    case albedo = 0
    /// Tangent-space normals, 0.5 for zero. Linear.
    case normal = 1
    /// Roughness in green, metallic in blue, as glTF. Linear.
    case metallicRoughness = 2
    /// Light the surface gives off, scaled by the node's emissive. sRGB.
    case emissive = 3
}

/// RGBA8 pixels, rows top to bottom, for `Engine.setTexture`.
public struct Image: Sendable, Equatable {
    public let width: Int
    public let height: Int
    /// `width * height * 4` bytes: red, green, blue, alpha.
    public var pixels: [UInt8]

    /// Every pixel `fill`.
    public init(width: Int, height: Int, fill: SIMD4<UInt8> = [0, 0, 0, 255]) {
        precondition(width > 0 && height > 0, "an image needs pixels")
        self.width = width
        self.height = height
        var bytes = [UInt8](repeating: 0, count: width * height * 4)
        for i in stride(from: 0, to: bytes.count, by: 4) {
            bytes[i] = fill.x; bytes[i + 1] = fill.y; bytes[i + 2] = fill.z; bytes[i + 3] = fill.w
        }
        pixels = bytes
    }

    /// Each pixel from `shade(u, v)`, its centre in 0…1 with v down, as a
    /// colour in 0…1 (clamped). Albedo and emissive are sRGB.
    public init(width: Int, height: Int, _ shade: (Float, Float) -> SIMD4<Float>) {
        self.init(width: width, height: height)
        pixels.withUnsafeMutableBufferPointer { bytes in
            for y in 0..<height {
                let v = (Float(y) + 0.5) / Float(height)
                for x in 0..<width {
                    let u = (Float(x) + 0.5) / Float(width)
                    let unit = shade(u, v).clamped(lowerBound: SIMD4<Float>(repeating: 0), upperBound: SIMD4<Float>(repeating: 1))
                    let c = (unit * Float(255)).rounded(.toNearestOrAwayFromZero)
                    let i = (y * width + x) * 4
                    bytes[i] = UInt8(c.x); bytes[i + 1] = UInt8(c.y)
                    bytes[i + 2] = UInt8(c.z); bytes[i + 3] = UInt8(c.w)
                }
            }
        }
    }

    public subscript(x: Int, y: Int) -> SIMD4<UInt8> {
        get {
            let i = (y * width + x) * 4
            return SIMD4(pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3])
        }
        set {
            let i = (y * width + x) * 4
            pixels[i] = newValue.x; pixels[i + 1] = newValue.y
            pixels[i + 2] = newValue.z; pixels[i + 3] = newValue.w
        }
    }
}
