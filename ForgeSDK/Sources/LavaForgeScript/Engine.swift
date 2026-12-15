import CLavaForgeScriptABI

/// Lower-level reach into the engine, for prototyping: look nodes up and
/// give them textures made in Swift.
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
