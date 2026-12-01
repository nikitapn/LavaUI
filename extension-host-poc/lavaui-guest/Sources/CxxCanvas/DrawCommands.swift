// The guest's CxxCanvas: the engine's draw-command structs, in Swift.
//
// LavaUI records into `canvas::DrawCommand` and its side buffers
// (`canvas/src/render/draw_command.hpp`), which natively it reaches through
// C++ interop. Swift 6.4's WASI SDK cannot build any C++ header into a Swift
// module — its libc++ and wasi-libc module maps form a cycle
// (SwiftWASILibc → std_inttypes_h → SwiftWASILibc) — so a guest gets the same
// structs declared here instead: the same fields in the same order with the
// same defaults, which is the same memory layout, checked against the
// header's own `static_assert`s below. A frame a guest records is therefore
// byte for byte what the editor's replay reads.
//
// Plain data only. Nothing that renders is here: a guest lays out and
// records; the editor draws.

public enum canvas {
    public struct DrawCommand {
        /// `DrawCommandKind.rect` (the kinds are LavaUI's, generated from the IDL).
        public var kind: UInt32 = 0
        public var x: Float = 0
        public var y: Float = 0
        public var w: Float = 0
        public var h: Float = 0
        /// RGBA8 little-endian (R in the low byte).
        public var color: UInt32 = 0xffff_ffff
        public var param: UInt32 = 0
        public var aux: Float = 0
        public init() {}
    }

    public struct GlyphInstance {
        public var glyphId: UInt32 = 0
        public var fontId: UInt32 = 0
        public var x: Float = 0
        public var y: Float = 0
        public init() {}
    }

    public struct MeshVertex {
        public var x: Float = 0
        public var y: Float = 0
        public init() {}
    }

    public struct SpatialVertex {
        public var x: Float = 0
        public var y: Float = 0
        public var z: Float = 0
        public var u: Float = 0
        public var v: Float = 0
        public var color: UInt32 = 0xffff_ffff
        public var textured: Float = 0
        public var w: Float = 1
        public init() {}
    }

    public struct GradientDesc {
        public var color0: UInt32 = 0xffff_ffff
        public var color1: UInt32 = 0xffff_ffff
        public var angle: Float = 0
        public var flags: UInt32 = 0
        public init() {}
    }

    public struct InputEvent {
        /// `InputEventKind.none`.
        public var kind: UInt32 = 0
        public var x: Float = 0
        public var y: Float = 0
        public var button: Int32 = 0
        public var mods: Int32 = 0
        public init() {}
    }

    /// The header's `static_assert`s, made at first use: a layout that
    /// drifted from the engine's would record frames the editor misreads.
    public static let layoutChecked: Bool = {
        precondition(MemoryLayout<DrawCommand>.size == 32, "DrawCommand must stay 32 bytes")
        precondition(MemoryLayout<GlyphInstance>.size == 16, "GlyphInstance must stay packed")
        precondition(MemoryLayout<MeshVertex>.size == 8, "MeshVertex must stay packed")
        precondition(MemoryLayout<SpatialVertex>.size == 32, "SpatialVertex must stay packed")
        precondition(MemoryLayout<GradientDesc>.size == 16, "GradientDesc must stay packed")
        return true
    }()
}
