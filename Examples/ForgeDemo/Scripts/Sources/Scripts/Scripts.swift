import LavaForgeScript

#if canImport(Glibc)
import Glibc
#endif

/// The library's one entry point: every script the scene may name.
@_cdecl("lava_forge_scripts")
public func scripts() -> UnsafeRawPointer {
    ScriptLibrary.export(Spin.self, Bob.self, Pulse.self)
}

/// Turns about `axis` at `speed` radians a second.
struct Spin: NodeScript {
    var axis: SIMD3<Float>
    var speed: Float

    init(_ parameters: Parameters) throws {
        axis = try parameters.vector("axis", default: [0, 1, 0])
        speed = try parameters.number("speed", default: 1)
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        node.rotation += axis * speed * Float(frame.delta)
    }
}

/// Bobs up and down about where the scene put it.
struct Bob: NodeScript {
    var amplitude: Float
    var speed: Float

    init(_ parameters: Parameters) throws {
        amplitude = try parameters.number("amplitude", default: 0.5)
        speed = try parameters.number("speed", default: 2)
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        node.position.y = node.authored.position.y + amplitude * Float(sin(frame.time * Double(speed)))
    }
}

/// Breathes: a uniform scale between two sizes.
struct Pulse: NodeScript {
    var low: Float
    var high: Float
    var speed: Float

    init(_ parameters: Parameters) throws {
        low = try parameters.number("low", default: 0.8)
        high = try parameters.number("high", default: 1.2)
        speed = try parameters.number("speed", default: 1)
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        let t = Float(0.5 + 0.5 * sin(frame.time * Double(speed)))
        node.scale = SIMD3(repeating: low + (high - low) * t)
    }
}
