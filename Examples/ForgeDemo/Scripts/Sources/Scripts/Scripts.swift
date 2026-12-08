import LavaForgeScript

#if canImport(Glibc)
import Glibc
#endif

/// The library's one entry point: every script the scene may name.
@_cdecl("lava_forge_scripts")
public func scripts() -> UnsafeRawPointer {
    ScriptLibrary.export(Spin.self, Bob.self, Pulse.self, Wax.self)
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

/// A blob of wax in the lamp: warmed in the pool it rises, cooled at the top
/// it sinks, and drifts a little on the way. A function of time and of where
/// the scene put the blob, so nothing is lost when the library reloads.
///
/// The blob's own shape comes from the volume it is in: blobs that pass
/// near each other, or through the pool, merge and pull apart on their own.
struct Wax: NodeScript {
    /// Heights in the volume's space: the pool, and the top of the climb.
    var low: Float
    var high: Float
    /// Seconds for one trip up and back.
    var period: Float
    /// 0…1, where in the trip it starts — so blobs do not move in step.
    var phase: Float
    /// How far it drifts sideways.
    var wobble: Float

    init(_ parameters: Parameters) throws {
        low = try parameters.number("low", default: 0.3)
        high = try parameters.number("high", default: 1.8)
        period = max(try parameters.number("period", default: 10), 0.5)
        phase = try parameters.number("phase", default: 0)
        wobble = try parameters.number("wobble", default: 0.05)
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        let t = Float(frame.time) / period + phase
        let cycle = t - t.rounded(.down)
        // Rising takes longer than sinking, and both ease in and out twice
        // over, so a blob lingers where it turns: warming, then cooling.
        let rise: Float = 0.58
        let k = cycle < rise ? ease(ease(cycle / rise)) : 1 - ease(ease((cycle - rise) / (1 - rise)))
        node.position.y = low + (high - low) * k
        let angle = 2 * Float.pi * t * 1.3
        node.position.x = node.authored.position.x + wobble * sinf(angle)
        node.position.z = node.authored.position.z + wobble * cosf(angle * 0.8)
    }

    private func ease(_ x: Float) -> Float { x * x * (3 - 2 * x) }
}
