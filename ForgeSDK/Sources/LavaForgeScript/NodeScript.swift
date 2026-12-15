/// What a LavaForge project's scripts are written against.
///
/// A script is a type that acts on one node every frame. Its settings are
/// `@Param` fields, which the editor draws as controls and the scene
/// saves with the binding:
///
/// ```swift
/// import LavaForgeScript
///
/// struct Spin: NodeScript {
///     @Param var axis: SIMD3<Float> = [0, 1, 0]
///     @Param(0...20) var speed: Float = 1
///
///     mutating func update(_ node: inout Node, _ frame: Frame) {
///         node.rotation += axis * speed * Float(frame.delta)
///     }
/// }
///
/// @_cdecl("lava_forge_scripts")
/// public func scripts() -> UnsafeRawPointer {
///     ScriptLibrary.export(Spin.self)
/// }
/// ```
///
/// The project builds them into one shared library, and the engine loads it
/// again after every build without stopping. **A script's own fields do not
/// survive that**: each instance is made again, with `init()` and then its
/// `@Param`s from the binding. Anything that has to carry over is on the
/// node, which the engine keeps, and `Node.authored` is the node as the
/// scene was made, so a script that moves something about where it started
/// need remember nothing.
///
/// A script that traps takes the engine down with it, never the editor.
public protocol NodeScript {
    /// How the scene names this script. The type's name unless it says
    /// otherwise.
    static var name: String { get }

    /// Every field at its default. A struct whose fields all have one gets
    /// this for free.
    init()

    /// After the `@Param`s are set: throw `ParameterError` (or anything) to
    /// refuse a binding for a reason one field's range cannot say. The
    /// editor shows the message.
    mutating func validate() throws

    mutating func update(_ node: inout Node, _ frame: Frame)
}

extension NodeScript {
    public static var name: String { String(describing: Self.self) }
    public mutating func validate() throws {}
}

/// A node's transform and colour, as a script may change them.
public struct Node: Sendable {
    /// Which node this is, for `Frame.engine`. Changing it changes nothing.
    public var id: NodeID
    public var position: SIMD3<Float>
    /// Euler angles in radians, applied Z, then X, then Y.
    public var rotation: SIMD3<Float>
    public var scale: SIMD3<Float>
    /// sRGB, like every colour in Lava.
    public var color: SIMD4<Float>

    /// The node as the scene was authored, before any script ran. Its own
    /// `authored` is itself.
    public var authored: Authored

    public struct Authored: Sendable {
        public var position: SIMD3<Float>
        public var rotation: SIMD3<Float>
        public var scale: SIMD3<Float>
        public var color: SIMD4<Float>

        public init(position: SIMD3<Float>, rotation: SIMD3<Float>, scale: SIMD3<Float>, color: SIMD4<Float>) {
            self.position = position
            self.rotation = rotation
            self.scale = scale
            self.color = color
        }
    }

    public init(
        id: NodeID = NodeID(-1),
        position: SIMD3<Float> = .zero, rotation: SIMD3<Float> = .zero,
        scale: SIMD3<Float> = .one, color: SIMD4<Float> = .one, authored: Authored? = nil
    ) {
        self.id = id
        self.position = position
        self.rotation = rotation
        self.scale = scale
        self.color = color
        self.authored = authored ?? Authored(position: position, rotation: rotation, scale: scale, color: color)
    }
}

/// When this frame is. `time` stops while the scene is paused and carries on
/// across a reload.
public struct Frame: Sendable {
    /// Seconds of play.
    public var time: Double
    /// Seconds since the last frame, at most a tenth.
    public var delta: Double
    /// The engine, for this frame only: see `Engine`.
    public var engine: Engine

    public init(time: Double, delta: Double, engine: Engine = Engine()) {
        self.time = time
        self.delta = delta
        self.engine = engine
    }
}

/// A node, as the engine names it: stable for as long as the node exists,
/// and across script reloads.
public struct NodeID: Hashable, Sendable, CustomStringConvertible {
    public var raw: Int32
    public init(_ raw: Int32) { self.raw = raw }
    public var description: String { "#\(raw)" }
}
