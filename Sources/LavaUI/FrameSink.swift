#if os(WASI)
import LavaGuestCanvas
#else
import CxxCanvas
#endif

/// Element counts for one frame — used both for "how much fits" and for "how
/// much was written", because those two are compared constantly and one type
/// makes the comparison a line rather than four.
public struct FrameCapacity: Equatable, Sendable {
    /// Draw commands.
    public var commands = 0
    /// Shaped glyph instances.
    public var glyphs = 0
    /// 2D mesh vertices, for polygons and polylines.
    public var meshVertices = 0
    /// 3D vertices, for `Scene3D`.
    public var spatialVertices = 0
    /// Gradient descriptors. One per gradient rather than per quad, so this
    /// stays small even on a screen full of them.
    public var gradients = 0

    /// Creates a set of counts, zero by default.
    public init(
        commands: Int = 0, glyphs: Int = 0,
        meshVertices: Int = 0, spatialVertices: Int = 0, gradients: Int = 0
    ) {
        self.commands = commands
        self.glyphs = glyphs
        self.meshVertices = meshVertices
        self.spatialVertices = spatialVertices
        self.gradients = gradients
    }
}

/// Where the frame being built actually lives.
public struct FrameBuffers {
    /// Where draw commands are written.
    public var commands: UnsafeMutablePointer<canvas.DrawCommand>
    /// Where glyph instances are written.
    public var glyphs: UnsafeMutablePointer<canvas.GlyphInstance>
    /// Where mesh vertices are written.
    public var meshVertices: UnsafeMutablePointer<canvas.MeshVertex>
    /// Where 3D vertices are written.
    public var spatialVertices: UnsafeMutablePointer<canvas.SpatialVertex>
    /// Where gradient descriptors are written.
    public var gradients: UnsafeMutablePointer<canvas.GradientDesc>
    /// How many of each the buffers have room for.
    public var capacity: FrameCapacity

    /// Wraps storage a sink has claimed.
    public init(
        commands: UnsafeMutablePointer<canvas.DrawCommand>,
        glyphs: UnsafeMutablePointer<canvas.GlyphInstance>,
        meshVertices: UnsafeMutablePointer<canvas.MeshVertex>,
        spatialVertices: UnsafeMutablePointer<canvas.SpatialVertex>,
        gradients: UnsafeMutablePointer<canvas.GradientDesc>,
        capacity: FrameCapacity
    ) {
        self.commands = commands
        self.glyphs = glyphs
        self.meshVertices = meshVertices
        self.spatialVertices = spatialVertices
        self.gradients = gradients
        self.capacity = capacity
    }
}

/// Where a `DrawList` writes its frame, and who it hands the frame to.
///
/// Those are one question rather than two, and that is the whole point: the
/// property worth keeping is that a draw command is written **once**, into the
/// memory its consumer will read it from. A sink that only received a finished
/// list would have to copy it, and a 1 MB copy is 0.3 ms — 2% of a frame, for
/// something that should cost nothing. So a sink hands out the buffers first
/// and is told what was filled in afterwards.
///
/// Two of them, and the shapes match closely enough that `DrawList` needed no
/// new concepts to support the second:
///
/// - **In-process.** The buffers are the engine's own per-window vectors, and
///   `commit` is a submission the renderer picks up on its next repaint.
/// - **Shared memory.** The buffers are a slot in a `DrawArena` another
///   process reads, and `commit` publishes it. See `ArenaFrameSink`.
///
/// The mid-frame growth is not an optimization either, in either case: how
/// many commands a frame needs is not known when it starts, because `DrawList`
/// grows *during* emit as the tree turns out to be bigger than last time.
public protocol FrameSink: AnyObject {
    /// Claims buffers for a new frame with at least `minimum` room.
    ///
    /// Returns nil if none could be claimed, which `DrawList` treats as a
    /// frame that draws nothing rather than as an error — the next one will
    /// try again, and refusing to emit is better than emitting into memory
    /// somebody else is reading.
    func beginFrame(minimum: FrameCapacity) -> FrameBuffers?

    /// Enlarges mid-frame, preserving the `written` prefix and returning
    /// where it now lives.
    ///
    /// Takes `written` rather than reading it from anywhere because a growth
    /// may move the storage, and the part already filled in has to come with
    /// it. Returns nil if the sink could not grow, leaving the caller with
    /// the buffers it already had — a frame that has to finish smaller than
    /// it wanted, not a frame that is abandoned halfway.
    func grow(to wanted: FrameCapacity, written: FrameCapacity) -> FrameBuffers?

    /// Publishes what was written.
    func commit(_ written: FrameCapacity)

    /// Frames handed over that the consumer has not taken yet.
    ///
    /// Back-pressure, and the producer's half of a frame-callback contract:
    /// a non-zero answer means the last frame has not been picked up, so
    /// building another one is work nobody asked for. Zero for a sink whose
    /// consumer is in this process and takes every frame synchronously.
    ///
    /// Advisory, never a lock. The signal that clears it can be lost, so a
    /// caller that waits on this has to give up after a deadline — see
    /// `DrawArena::framesInFlight`.
    var framesInFlight: Int { get }
}

extension FrameSink {
    /// Nothing is in flight for a sink that has no other process in the loop.
    public var framesInFlight: Int { 0 }
}

extension FrameCapacity {
    /// Element-wise "fits inside".
    public func fits(_ limit: FrameCapacity) -> Bool {
        commands >= limit.commands && glyphs >= limit.glyphs
            && meshVertices >= limit.meshVertices
            && spatialVertices >= limit.spatialVertices
            && gradients >= limit.gradients
    }
}
