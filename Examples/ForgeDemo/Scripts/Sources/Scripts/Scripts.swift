import LavaForgeScript

#if canImport(Glibc)
import Glibc
#endif

/// The library's one entry point: every script the scene may name.
@_cdecl("lava_forge_scripts")
public func scripts() -> UnsafeRawPointer {
    ScriptLibrary.export(Spin.self, Bob.self, Pulse.self, Plasma.self, Marble.self, Ring.self, Follow.self)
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

// MARK: - Moving other nodes
//
// `frame.engine[id]` reads and writes any node, not just the script's own,
// so one script can drive many: a group arranging its children, a node
// chasing another.

/// On a group: spaces its children evenly on a circle about it, turning at
/// `speed` radians a second, each bobbing about its authored height.
struct Ring: NodeScript {
    var radius: Float
    var speed: Float
    var bob: Float

    init(_ parameters: Parameters) throws {
        radius = try parameters.number("radius", default: 1)
        speed = try parameters.number("speed", default: 0.5)
        bob = try parameters.number("bob", default: 0.1)
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        let children = frame.engine.children(of: node.id)
        let t = Float(frame.time)
        for (i, id) in children.enumerated() {
            guard var child = frame.engine[id] else { continue }
            let angle = t * speed + Float(i) * 2 * .pi / Float(children.count)
            let height = child.authored.position.y + bob * sin(t * 2 + Float(i))
            child.position = SIMD3(cos(angle) * radius, height, sin(angle) * radius)
            frame.engine[id] = child
        }
    }
}

/// Chases another node (`target`, by name) through the world, `offset`
/// from it, closing `stiffness` of the gap a second. Put it at the root:
/// it writes its own position as a world one.
struct Follow: NodeScript {
    var target: String
    var offset: SIMD3<Float>
    var stiffness: Float

    init(_ parameters: Parameters) throws {
        target = parameters.text("target", default: "")
        offset = try parameters.vector("offset", default: [0, 0.5, 0])
        stiffness = try parameters.number("stiffness", default: 4)
        guard !target.isEmpty else { throw ParameterError("say which node to follow: target = <name>") }
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        guard let id = frame.engine.node(named: target),
              let goal = frame.engine.worldPosition(of: id) else { return }
        let k = min(1, stiffness * Float(frame.delta))
        node.position += (goal + offset - node.position) * k
    }
}

// MARK: - Textures made in Swift
//
// `frame.engine` reaches past the node into the engine. These two give
// nodes textures computed here, which a rebuild of this package changes in
// a second or two, against minutes for the engine's. The engine keeps the
// textures, named by node and slot, so a reload rewrites them in place.

/// An animated plasma, redrawn `rate` times a second into its own node's
/// albedo, or into `target`'s (a node name) when given. It also glows.
struct Plasma: NodeScript {
    var size: Int
    var rate: Double
    var target: String
    var glow: Bool
    var drawn = -Double.infinity

    init(_ parameters: Parameters) throws {
        size = Int(try parameters.number("size", default: 128))
        rate = Double(try parameters.number("rate", default: 20))
        target = parameters.text("target", default: "")
        glow = try parameters.number("glow", default: 1) != 0
        guard (8...1024).contains(size) else { throw ParameterError("size must be 8…1024, not \(size)") }
        guard rate > 0 else { throw ParameterError("rate must be above 0") }
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        // The upload waits for the GPU: draw at `rate`, not every frame.
        guard frame.time - drawn >= 1 / rate || frame.time < drawn else { return }
        drawn = frame.time
        let id = target.isEmpty ? node.id : frame.engine.node(named: target)
        guard let id else { return }

        let t = Float(frame.time)
        let image = Image(width: size, height: size) { u, v in
            let x = u * 10, y = v * 10
            var p = sin(x + t)
            p += sin((y + t) * 0.5)
            p += sin((x + y + t) * 0.5)
            let cx = x + 5 * sin(t / 3), cy = y + 5 * cos(t / 2)
            p += sin((cx * cx + cy * cy).squareRoot() + t)
            p *= 0.5 * .pi
            return SIMD4(0.5 + 0.5 * sin(p), 0.5 + 0.5 * sin(p + 2.1), 0.5 + 0.5 * sin(p + 4.2), 1)
        }
        frame.engine.setTexture(image, on: id, slot: .albedo)
        if glow { frame.engine.setTexture(image, on: id, slot: .emissive) }
    }
}

/// Veined marble, made once (again after each reload): albedo from turbulent
/// value noise, and a roughness map that polishes the veins.
struct Marble: NodeScript {
    var size: Int
    var scale: Float
    var veins: SIMD3<Float>
    var made = false

    init(_ parameters: Parameters) throws {
        size = Int(try parameters.number("size", default: 512))
        scale = try parameters.number("scale", default: 6)
        veins = try parameters.vector("veins", default: [0.18, 0.2, 0.26])
        guard (8...4096).contains(size) else { throw ParameterError("size must be 8…4096, not \(size)") }
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        guard !made else { return }
        made = true
        let scale = scale, veins = veins
        func vein(_ u: Float, _ v: Float) -> Float {
            // Tiles: the noise wraps at `period` cells, like the UVs.
            let period = Int(scale.rounded())
            let s = Float(period)
            let turbulence = Noise.turbulence(u * s, v * s, period: period)
            return abs(sin((u * s + turbulence * 3.5) * .pi))
        }
        let albedo = Image(width: size, height: size) { u, v in
            let k = pow(vein(u, v), 0.35)
            let base = SIMD3<Float>(0.93, 0.92, 0.89)
            let c = veins + (base - veins) * k
            return SIMD4(c.x, c.y, c.z, 1)
        }
        // glTF packing: roughness in green, metallic in blue.
        let roughness = Image(width: size, height: size) { u, v in
            SIMD4(0, 0.25 + 0.6 * pow(vein(u, v), 0.35), 0, 1)
        }
        frame.engine.setTexture(albedo, on: node.id, slot: .albedo)
        frame.engine.setTexture(roughness, on: node.id, slot: .metallicRoughness)
    }
}

/// Value noise on an integer lattice that wraps every `period` cells.
enum Noise {
    static func hash(_ x: Int, _ y: Int) -> Float {
        var h = UInt32(truncatingIfNeeded: x &* 374_761_393 &+ y &* 668_265_263)
        h = (h ^ (h >> 13)) &* 1_274_126_177
        h ^= h >> 16
        return Float(h & 0xFFFF) / 65535
    }

    static func value(_ x: Float, _ y: Float, period: Int) -> Float {
        let x0 = Int(x.rounded(.down)), y0 = Int(y.rounded(.down))
        let fx = x - Float(x0), fy = y - Float(y0)
        let sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy)
        func at(_ i: Int, _ j: Int) -> Float {
            let p = max(period, 1)
            return hash(((i % p) + p) % p, ((j % p) + p) % p)
        }
        let a = at(x0, y0) + (at(x0 + 1, y0) - at(x0, y0)) * sx
        let b = at(x0, y0 + 1) + (at(x0 + 1, y0 + 1) - at(x0, y0 + 1)) * sx
        return a + (b - a) * sy
    }

    /// Octaves of |noise|, each twice the frequency, still wrapping.
    static func turbulence(_ x: Float, _ y: Float, period: Int) -> Float {
        var sum: Float = 0, amplitude: Float = 0.5, frequency = 1
        for _ in 0..<5 {
            sum += abs(value(x * Float(frequency), y * Float(frequency), period: period * frequency) * 2 - 1) * amplitude
            amplitude *= 0.5
            frequency *= 2
        }
        return sum
    }
}
