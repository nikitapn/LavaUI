#if !os(WASI)
import CxxCanvas
import Foundation

// The sinks that hand a frame to the engine — its own buffers, or a shared
// draw arena another process reads. Apart from `FrameSink.swift` so that a
// build with no engine (a WASI guest, docs/adr-002-wasm-view-layout.md) has
// the protocol and the buffers without them.

// ─── In-process ──────────────────────────────────────────────────────────────

/// The engine's own per-window buffers: what every windowed app uses, and the
/// default for any `DrawList` built against an `Editor`.
public final class EngineFrameSink: FrameSink {
    private unowned let editor: Editor
    private let window: WindowID
    /// The engine's vectors outlive a frame, so the pointers are re-read only
    /// when a growth may have reallocated them.
    private var buffers: FrameBuffers?

    /// Creates the sink for one of `editor`'s windows.
    public init(editor: Editor, window: WindowID) {
        self.editor = editor
        self.window = window
    }

    public func beginFrame(minimum: FrameCapacity) -> FrameBuffers? {
        if let buffers, buffers.capacity.fits(minimum) { return buffers }
        return refresh(ensuring: minimum)
    }

    public func grow(to wanted: FrameCapacity, written: FrameCapacity) -> FrameBuffers? {
        // `written` is not needed: `ensureDrawListCapacity` resizes vectors
        // that already hold the prefix, so nothing has to be carried across.
        // It stays in the signature because the shared-memory sink cannot make
        // that assumption, and a protocol shaped around the easy case would
        // not fit the one it exists for.
        refresh(ensuring: wanted)
    }

    public func commit(_ written: FrameCapacity) {
        editor.commitFrame(written, window: window)
    }

    private func refresh(ensuring wanted: FrameCapacity) -> FrameBuffers? {
        editor.ensureDrawListCapacity(
            commands: wanted.commands, glyphs: wanted.glyphs,
            meshVertices: wanted.meshVertices,
            spatialVertices: wanted.spatialVertices,
            gradients: wanted.gradients, window: window
        )
        let storage = editor.drawListStorage(window: window)
        let next = FrameBuffers(
            commands: storage.commands, glyphs: storage.glyphs,
            meshVertices: storage.meshVertices,
            spatialVertices: storage.spatialVertices,
            gradients: storage.gradients,
            capacity: FrameCapacity(
                commands: storage.commandCapacity, glyphs: storage.glyphCapacity,
                meshVertices: storage.meshVertexCapacity,
                spatialVertices: storage.spatialVertexCapacity,
                gradients: storage.gradientCapacity
            )
        )
        buffers = next
        return next
    }
}

// ─── Shared memory ───────────────────────────────────────────────────────────

/// Publishes frames into a `DrawArena` for a renderer in another process.
///
/// The producer creates the arena and the renderer attaches to it, so a client
/// makes one of these before asking for a surface — the compositor opens what
/// the producer made, which is what keeps the arena's capacity and geometry
/// the producer's business alone.
///
/// `onPublish` is called after each commit, on the frame loop's own thread.
/// It exists because a shared-memory store wakes nobody: the arena's published
/// sequence is the authority on what is current, but somebody still has to say
/// "come and look". That is `Compositor.Present`, and it stays out of here
/// because LavaUI does not know what a compositor is.
public final class ArenaFrameSink: FrameSink {
    private var arena = canvas.ipc.DrawArena()
    private var frame = canvas.ipc.ArenaFrame()
    private let onPublish: () -> Void

    /// Creates the arena named `id`. Returns nil if one by that name already
    /// exists, which is what stops two producers from writing over each other.
    public init?(
        id: String,
        capacity: FrameCapacity = FrameCapacity(
            commands: 1024, glyphs: 4096, meshVertices: 1024,
            spatialVertices: 1024, gradients: 64
        ),
        onPublish: @escaping () -> Void = {}
    ) {
        self.onPublish = onPublish
        guard arena.create(std.string(id), capacity.arenaCapacity) else { return nil }
    }

    /// Frames published that the renderer has not yet taken.
    public var framesInFlight: Int { Int(arena.framesInFlight()) }

    /// Name the renderer attaches by, and what the arena has grown to — both
    /// only for logging and tests.
    public var generation: UInt32 { arena.generation() }
    /// Bytes of shared memory the arena currently maps.
    public var mappedBytes: Int { arena.mappedBytes() }

    public func beginFrame(minimum: FrameCapacity) -> FrameBuffers? {
        frame = arena.beginFrame()
        guard frame.valid else { return nil }
        guard let buffers = current else { return nil }
        guard !buffers.capacity.fits(minimum) else { return buffers }
        return grow(to: minimum, written: FrameCapacity())
    }

    public func grow(to wanted: FrameCapacity, written: FrameCapacity) -> FrameBuffers? {
        guard arena.growFrame(&frame, wanted.arenaCapacity, written.arenaCapacity)
        else { return nil }
        return current
    }

    public func commit(_ written: FrameCapacity) {
        guard frame.valid else { return }
        arena.commitFrame(frame, written.arenaCapacity)
        frame = canvas.ipc.ArenaFrame()
        onPublish()
    }

    /// The current slot as `FrameBuffers`. Nil only if the arena handed back a
    /// frame with a null array, which would be a bug in `DrawArena` rather
    /// than a state a producer can reach.
    private var current: FrameBuffers? {
        guard let commands = frame.commands, let glyphs = frame.glyphs,
              let mesh = frame.meshVertices, let spatial = frame.spatialVertices,
              let gradients = frame.gradients
        else { return nil }
        return FrameBuffers(
            commands: commands, glyphs: glyphs,
            meshVertices: mesh, spatialVertices: spatial, gradients: gradients,
            capacity: FrameCapacity(
                commands: Int(frame.capacity.commands),
                glyphs: Int(frame.capacity.glyphs),
                meshVertices: Int(frame.capacity.meshVertices),
                spatialVertices: Int(frame.capacity.spatialVertices),
                gradients: Int(frame.capacity.gradients)
            )
        )
    }
}

extension FrameCapacity {
    var arenaCapacity: canvas.ipc.ArenaCapacity {
        var c = canvas.ipc.ArenaCapacity()
        c.commands = UInt32(max(0, commands))
        c.glyphs = UInt32(max(0, glyphs))
        c.meshVertices = UInt32(max(0, meshVertices))
        c.spatialVertices = UInt32(max(0, spatialVertices))
        c.gradients = UInt32(max(0, gradients))
        return c
    }
}
#endif
