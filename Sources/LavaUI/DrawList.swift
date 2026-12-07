#if os(WASI)
import LavaGuestCanvas
#else
import CxxCanvas
#endif
import CYoga
#if os(WASI)
import WASILibc
#else
import Foundation
#endif

// Phase 3 — immediate draw list. C++ owns `canvas::DrawCommand` layout.

/// What one draw command draws.
public typealias DrawKind = DrawCommandKind

extension DrawKind {
    /// Whether a `glass` prefix in front of this kind is consumed by it. The
    /// renderer's list, in `render_window.cpp`; anything else would leave the
    /// prefix for a later command.
    var takesGlass: Bool {
        switch self {
        case .rect, .roundedRect, .linearGradientRect, .image, .imageSurface,
             .beginBackdropBlur:
            return true
        default:
            return false
        }
    }
}

/// Bits in a `beginNode` command's `color` field.
public struct SceneNodeFlags: OptionSet, Sendable {
    /// The flag bits.
    public let rawValue: UInt32
    /// Creates a flag set from its bits.
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Clip children to the node's viewport, moving with the node.
    public static let clip = SceneNodeFlags(rawValue: SceneNodeFlag.clip.rawValue)
    /// The renderer owns a vertical scroll offset for this node — wheel
    /// events inside it move the subtree without the producer hearing about
    /// it, or being woken to redraw.
    public static let scrollY = SceneNodeFlags(rawValue: SceneNodeFlag.scrollY.rawValue)
    /// The renderer owns a horizontal scroll offset for this node. See `scrollY`.
    public static let scrollX = SceneNodeFlags(rawValue: SceneNodeFlag.scrollX.rawValue)
    /// Report hover for this node even when it declares no hover tint, so a
    /// hover callback can hear about it.
    public static let hitTest = SceneNodeFlags(rawValue: SceneNodeFlag.hitTest.rawValue)
    /// Commands inside the node use LavaUI's window-space coordinates. The
    /// renderer applies only retained transforms, not the node origin again.
    public static let absoluteCoordinates = SceneNodeFlags(rawValue: SceneNodeFlag.absoluteCoordinates.rawValue)
    /// This node handles the wheel itself, so the renderer must not scroll an
    /// enclosing container on its behalf. See `ScrollRouter`.
    public static let wheel = SceneNodeFlags(rawValue: SceneNodeFlag.wheel.rawValue)
    /// Snap the hover tint off instead of easing it. Dense full-width rows
    /// need this; a button does not. See `SceneNodeFlag.hoverSnap`.
    public static let hoverSnap = SceneNodeFlags(rawValue: SceneNodeFlag.hoverSnap.rawValue)

    /// With `clip`: let the children draw `points` below the node's rect,
    /// up to 255. The rect itself — hit testing, scrolling — is unchanged.
    /// Bits 16–23; see `SceneNodeFlag` in idl/drawlist.npidl.
    public static func clipOutsetBottom(_ points: Float) -> SceneNodeFlags {
        SceneNodeFlags(rawValue: UInt32(min(255, max(0, points.rounded(.up)))) << 16)
    }
}

/// Bits in a `scrollNode` command's `color` field. Mirrors
/// `canvas::SceneScrollFlags`.
public struct SceneScrollFlags: OptionSet, Sendable {
    /// The flag bits.
    public let rawValue: UInt32
    /// Creates a flag set from its bits.
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Set the node's position, not just its target: this frame draws at the
    /// requested offset rather than easing toward it. For a request that names
    /// where the pointer already is, where an ease is lag rather than
    /// smoothing. See `kSceneScrollImmediate`.
    public static let immediate = SceneScrollFlags(rawValue: 1 << 0)
}

/// Which properties a `animateNode` call is stating. Mirrors
/// `canvas::SceneAnimationFlags`.
public struct SceneAnimationFlags: OptionSet, Sendable {
    /// The flag bits.
    public let rawValue: UInt32
    /// Creates a flag set from its bits.
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// The call states a target opacity.
    public static let opacity = SceneAnimationFlags(rawValue: 1 << 0)
    /// The call states a target translation.
    public static let translate = SceneAnimationFlags(rawValue: 1 << 1)
    /// Read the time value as a duration rather than a decay constant — see
    /// `kSceneAnimDuration` in `draw_command.hpp`.
    public static let duration = SceneAnimationFlags(rawValue: 1 << 2)
}

/// Reused arena: draw commands plus the shaped glyphs they reference.
/// Shaping itself is cached per line on `UIFont`, so re-emission is cheap.
public final class DrawList {
    unowned let editor: Editor
    /// Which window's arena this list writes into. One list per window: the
    /// storage pointers below are that window's, and a frame is committed to
    /// the window it was built for.
    let window: WindowID

    /// The output scale this list's window is drawn at — see `DisplayScale`.
    /// Set by the window from its `Scale` events; 1 for a list that goes
    /// anywhere else (a drag chip).
    public internal(set) var displayScale: Float = 1
    private var commandStorage: UnsafeMutablePointer<canvas.DrawCommand>
    private var commandCapacity: Int
    /// Public so a harness outside LavaUI (`LavaBench`) can assert on the
    /// *shape* of a frame — command/glyph counts are exact where timings are
    /// noisy. See `PerfCounters`.
    public private(set) var commandCount = 0

    /// Shaped glyphs in absolute window pixels; `Text` commands index this.
    /// Replaces the old string blob — the renderer no longer shapes anything,
    /// so strings never cross the boundary.
    private var glyphStorage: UnsafeMutablePointer<canvas.GlyphInstance>
    private var glyphCapacity: Int
    /// How many shaped glyphs this frame has emitted so far.
    public private(set) var glyphCount = 0

    /// Polygon vertices in absolute window pixels; `Mesh` commands index this
    /// the same way `Text` indexes `glyphs`.
    private var meshVertexStorage: UnsafeMutablePointer<canvas.MeshVertex>
    private var meshVertexCapacity: Int
    /// How many mesh vertices this frame has emitted so far.
    public private(set) var meshVertexCount = 0
    private var spatialVertexStorage: UnsafeMutablePointer<canvas.SpatialVertex>
    private var spatialVertexCapacity: Int
    /// How many 3D (`Scene3D`) vertices this frame has emitted so far.
    public private(set) var spatialVertexCount = 0
    private var gradientStorage: UnsafeMutablePointer<canvas.GradientDesc>
    private var gradientCapacity: Int
    /// How many gradients this frame has emitted so far.
    public private(set) var gradientCount = 0

    /// Overlays found during the current walk, emitted once it finishes.
    private var pendingOverlays: [PendingOverlay] = []

    /// Desktop frost asked for by `frostDesktop` during the current walk. Sent
    /// with the overlays' rects at the end of the pass, because the bridge
    /// takes the whole list at once — a rect sent on its own would be wiped by
    /// the overlays' (usually empty) list a moment later.
    private var desktopFrost: [BackdropBridge.FrostRect] = []
    private var desktopFrostRadius: Float = 0
    /// Whether this frame's `.backdropBlur` views frost the desktop through
    /// the compositor rather than this window's framebuffer. Decided once per
    /// frame — see `WindowBackdrop.showsDesktop`.
    private var backdropIsDesktop = false
    /// Blur and glass on a view the size of the whole window, this frame —
    /// the surface's own plate, through `BackdropBridge.surfaceBackdrop`.
    private var windowBackdrop: BackdropBridge.WindowPlate?
    private var viewport: (w: Float, h: Float) = (0, 0)

    /// Fade applied to everything appended, for transitions. A multiplier
    /// rather than a value so nested transitions compose.
    private var alphaMultiplier: Float = 1

    /// True inside any blur scope, of either kind. See `withBlurScope`.
    private var insideBlurScope = false

    /// Glass for the next command that can take it, held rather than written.
    ///
    /// The wire's `Glass` is a prefix consumed by whatever fill, image or
    /// backdrop comes next — so one written ahead of a primitive that then
    /// decides to draw nothing (a zero size, an image not loaded yet) would
    /// land on some unrelated view further down the list. `append` writes it
    /// only immediately before a command that consumes it, and `withGlass`
    /// drops it whatever happened. See `glass` in `idl/drawlist.npidl`.
    private var heldGlass: (
        refraction: Float, rim: Float, corner: Float, frost: Float,
        magnification: Float
    )?

    /// Axis-aligned cull region in window pixels. Starts as the framebuffer;
    /// each `ScrollView` intersects it with its scissor so off-screen scroll
    /// content is skipped before any draw commands are issued.
    private var cullStack: [CullRect] = []
    private var flattensSceneNodes = false

    /// What the renderer will add to the subtree currently being emitted,
    /// accumulated from the scroll containers around it.
    ///
    /// Ordinary commands never need this — the renderer applies it as their
    /// vertices are built, which is the entire point of a retained node. An
    /// *overlay* does. It is recorded during the walk but emitted after it,
    /// outside every node, so nothing is going to move it: its anchor has to
    /// be stated in the coordinates it will actually be drawn in, or a popup
    /// opens where its button would have been had the page never scrolled.
    ///
    /// Scroll only. A producer-declared translation moves a node too, but
    /// nothing in LavaUI declares one around an overlay presenter yet, and
    /// guessing at the arithmetic for a case with no caller would be a second
    /// thing to keep true.
    private var retainedShift: (x: Float, y: Float) = (0, 0)
    /// The tooltip anchor's rect, if this frame's walk passed it. See
    /// `Tooltips`.
    /// Set while the main tree is emitted under a modal overlay. See
    /// `emitTree`.
    private var hoverBlocked = false

    private var pendingTooltip: (
        text: String, placement: TooltipPlacement, x: Float, y: Float, w: Float, h: Float
    )?

    /// Where this frame lives and who gets it. The engine's own buffers
    /// unless the editor was told otherwise — see `Editor.frames`.
    private let sink: any FrameSink

    /// The first frame's ask. Only a starting point: `grow` doubles from here
    /// as a tree turns out to be bigger than the last one was.
    private static let initialCapacity = FrameCapacity(
        commands: 256, glyphs: 2048, meshVertices: 256, spatialVertices: 256,
        gradients: 16
    )

    /// Creates a list that writes into `window`'s draw arena.
    public convenience init(editor: Editor, window: WindowID = .main) {
        self.init(editor: editor, window: window, sink: editor.frames(for: window))
    }

    /// A list whose frame goes to `sink` instead of to a window — a drag
    /// chip, captured into memory to be sent rather than shown. See
    /// `DragChipCapture`.
    init(editor: Editor, window: WindowID = .main, sink: any FrameSink) {
        self.editor = editor
        self.window = window
        self.sink = sink
        let buffers = sink.beginFrame(minimum: Self.initialCapacity)
        commandStorage = buffers?.commands ?? Self.nowhere()
        glyphStorage = buffers?.glyphs ?? Self.nowhere()
        meshVertexStorage = buffers?.meshVertices ?? Self.nowhere()
        spatialVertexStorage = buffers?.spatialVertices ?? Self.nowhere()
        gradientStorage = buffers?.gradients ?? Self.nowhere()
        commandCapacity = buffers?.capacity.commands ?? 0
        glyphCapacity = buffers?.capacity.glyphs ?? 0
        meshVertexCapacity = buffers?.capacity.meshVertices ?? 0
        spatialVertexCapacity = buffers?.capacity.spatialVertices ?? 0
        gradientCapacity = buffers?.capacity.gradients ?? 0
    }

    /// A one-element buffer for a frame with no storage, so the pointers are
    /// never null and every append is refused by the capacity check instead.
    /// Reached only when a sink declines to hand out a slot.
    private static func nowhere<T>() -> UnsafeMutablePointer<T> {
        UnsafeMutablePointer<T>.allocate(capacity: 1)
    }

    /// Starts a frame: resets the counts and claims storage for it.
    ///
    /// Claiming here rather than once at init is what a shared arena needs —
    /// it is triple buffered, so the slot a frame is written into is chosen
    /// per frame and the pointers move with it. The in-process sink hands back
    /// the same buffers every time, so nothing changes for a windowed app.
    public func clear() {
        commandCount = 0
        glyphCount = 0
        meshVertexCount = 0
        spatialVertexCount = 0
        gradientCount = 0
        cullStack.removeAll(keepingCapacity: true)
        adopt(sink.beginFrame(minimum: Self.initialCapacity))
    }

    /// One emitted command, for tests asserting on the shape of a frame.
    ///
    /// Read-back rather than a mirror kept alongside: what a test wants to know
    /// is what actually reached the arena, and a second record of it could
    /// agree with the test while the arena disagreed with both.
    ///
    /// Repackaged into a plain tuple rather than handed over as the C++ struct
    /// it is stored as: a member whose signature names a C++ type is not
    /// visible to a module that has not itself enabled interop, so returning
    /// one would make this accessor unusable from exactly the place it exists
    /// for.
    func emitted(at index: Int)
        -> (
            kind: DrawKind?, x: Float, y: Float, w: Float, h: Float,
            aux: Float, param: UInt32, color: UInt32
        )?
    {
        guard index >= 0, index < commandCount else { return nil }
        let cmd = commandStorage[index]
        return (
            DrawKind(rawValue: cmd.kind), cmd.x, cmd.y, cmd.w, cmd.h, cmd.aux,
            cmd.param, cmd.color
        )
    }

    /// Hands the frame to its sink. Returns whether anything was published —
    /// false when no storage was claimed, which is a frame skipped rather
    /// than a failure.
    @discardableResult
    public func publish() -> Bool {
        guard commandCapacity > 0 else { return false }
        sink.commit(written)
        return true
    }

    private var written: FrameCapacity {
        FrameCapacity(
            commands: commandCount, glyphs: glyphCount,
            meshVertices: meshVertexCount, spatialVertices: spatialVertexCount,
            gradients: gradientCount
        )
    }

    /// Says once that a frame is being truncated.
    ///
    /// Every append below refuses rather than overruns when its sink would not
    /// grow, which is right — but silent. Content that is simply missing from
    /// a frame is one of the most expensive things to debug: no crash, no
    /// error, and it usually looks like a layout or culling bug rather than a
    /// capacity one. So it says so.
    private static func noteTruncated(_ what: String, at count: Int) {
        guard !truncationWarned else { return }
        truncationWarned = true
        let line = "DrawList: out of room for \(what) at \(count); this frame "
            + "is truncated and content will be missing.\n"
        StandardError.write(line)
    }

    nonisolated(unsafe) private static var truncationWarned = false

    private func adopt(_ buffers: FrameBuffers?) {
        guard let buffers else {
            // Nothing to write into. Zero capacity refuses every append, so
            // the frame comes out empty rather than landing somewhere else.
            commandCapacity = 0
            glyphCapacity = 0
            meshVertexCapacity = 0
            spatialVertexCapacity = 0
            gradientCapacity = 0
            return
        }
        commandStorage = buffers.commands
        glyphStorage = buffers.glyphs
        meshVertexStorage = buffers.meshVertices
        spatialVertexStorage = buffers.spatialVertices
        gradientStorage = buffers.gradients
        commandCapacity = buffers.capacity.commands
        glyphCapacity = buffers.capacity.glyphs
        meshVertexCapacity = buffers.capacity.meshVertices
        spatialVertexCapacity = buffers.capacity.spatialVertices
        gradientCapacity = buffers.capacity.gradients
    }

    private func grow(
        commands: Int = 0, glyphs: Int = 0, meshVertices: Int = 0,
        spatialVertices: Int = 0, gradients: Int = 0
    ) {
        let wanted = FrameCapacity(
            commands: commands > commandCapacity
                ? max(commands, max(256, commandCapacity * 2)) : commandCapacity,
            glyphs: glyphs > glyphCapacity
                ? max(glyphs, max(2048, glyphCapacity * 2)) : glyphCapacity,
            meshVertices: meshVertices > meshVertexCapacity
                ? max(meshVertices, max(256, meshVertexCapacity * 2)) : meshVertexCapacity,
            spatialVertices: spatialVertices > spatialVertexCapacity
                ? max(spatialVertices, max(256, spatialVertexCapacity * 2))
                : spatialVertexCapacity,
            gradients: gradients > gradientCapacity
                ? max(gradients, max(16, gradientCapacity * 2)) : gradientCapacity
        )
        // A sink that cannot grow leaves the buffers it already handed out
        // valid, so the frame finishes smaller rather than being abandoned
        // partway through emit — which it could not be anyway, since the tree
        // walk is already halfway down.
        guard let buffers = sink.grow(to: wanted, written: written) else { return }
        adopt(buffers)
    }

    private func appendCommand(_ command: canvas.DrawCommand) {
        if commandCount == commandCapacity { grow(commands: commandCount + 1) }
        guard commandCount < commandCapacity else {
            Self.noteTruncated("commands", at: commandCount)
            return
        }
        commandStorage[commandCount] = command
        commandCount += 1
    }

    private func appendGlyph(_ glyph: canvas.GlyphInstance) {
        if glyphCount == glyphCapacity { grow(glyphs: glyphCount + 1) }
        guard glyphCount < glyphCapacity else {
            Self.noteTruncated("glyphs", at: glyphCount)
            return
        }
        glyphStorage[glyphCount] = glyph
        glyphCount += 1
    }

    private func appendMeshVertex(_ vertex: canvas.MeshVertex) {
        if meshVertexCount == meshVertexCapacity {
            grow(meshVertices: meshVertexCount + 1)
        }
        guard meshVertexCount < meshVertexCapacity else {
            Self.noteTruncated("mesh vertices", at: meshVertexCount)
            return
        }
        meshVertexStorage[meshVertexCount] = vertex
        meshVertexCount += 1
    }

    private func appendSpatialVertex(_ vertex: canvas.SpatialVertex) {
        if spatialVertexCount == spatialVertexCapacity {
            grow(spatialVertices: spatialVertexCount + 1)
        }
        guard spatialVertexCount < spatialVertexCapacity else {
            Self.noteTruncated("spatial vertices", at: spatialVertexCount)
            return
        }
        spatialVertexStorage[spatialVertexCount] = vertex
        spatialVertexCount += 1
    }

    /// Records one gradient and returns its index, or nil if there was no room.
    ///
    /// Returning the index rather than taking one is what keeps the two halves
    /// in step: the command that names it is written immediately afterwards,
    /// with whatever this actually allocated.
    private func appendGradient(_ desc: canvas.GradientDesc) -> UInt32? {
        if gradientCount == gradientCapacity {
            grow(gradients: gradientCount + 1)
        }
        guard gradientCount < gradientCapacity else {
            Self.noteTruncated("gradients", at: gradientCount)
            return nil
        }
        gradientStorage[gradientCount] = desc
        let index = UInt32(gradientCount)
        gradientCount += 1
        return index
    }

    func spatialTriangles(_ vertices: [SpatialProjectedVertex], texture: UIImage?) {
        guard vertices.count >= 3, vertices.count.isMultiple(of: 3) else { return }
        if let texture { ImageStore.touch(texture) }
        let first = spatialVertexCount
        for point in vertices {
            var vertex = canvas.SpatialVertex()
            vertex.x = point.x
            vertex.y = point.y
            vertex.z = point.depth
            vertex.u = point.u
            vertex.v = point.v
            vertex.color = fadedColor(point.color)
            vertex.textured = point.sampleMode
            vertex.w = point.w
            appendSpatialVertex(vertex)
        }
        if let texture, texture.surfaceId != 0 {
            append(
                kind: .spatialTriangles,
                x: Float(texture.surfaceId), y: 1,
                w: Float(vertices.count), h: 0,
                color: Color(r: 1, g: 1, b: 1), param: UInt32(first),
                aux: Float(texture.surfaceMaxSide)
            )
        } else {
            append(
                kind: .spatialTriangles, x: Float(texture?.textureId ?? 0), y: 0,
                w: Float(vertices.count), h: 0,
                color: Color(r: 1, g: 1, b: 1), param: UInt32(first)
            )
        }
    }

    func beginSpatialScene(_ frame: CanvasFrame) {
        append(
            kind: .spatialBegin, x: frame.x, y: frame.y, w: frame.w, h: frame.h,
            color: Color(r: 1, g: 1, b: 1)
        )
    }

    /// Inclusive-exclusive AABB (x0 ≤ x < x1).
    private struct CullRect {
        var x0: Float
        var y0: Float
        var x1: Float
        var y1: Float

        static let empty = CullRect(x0: 0, y0: 0, x1: 0, y1: 0)

        var isEmpty: Bool { x1 <= x0 || y1 <= y0 }

        func intersects(x: Float, y: Float, w: Float, h: Float) -> Bool {
            // One-pixel pad so subpixel/scissor edges do not pop.
            let pad: Float = 1
            return x < x1 + pad && x + w > x0 - pad
                && y < y1 + pad && y + h > y0 - pad
        }

        func intersection(_ o: CullRect) -> CullRect {
            CullRect(
                x0: max(x0, o.x0), y0: max(y0, o.y0),
                x1: min(x1, o.x1), y1: min(y1, o.y1)
            )
        }
    }

    private var cull: CullRect {
        cullStack.last ?? CullRect(x0: 0, y0: 0, x1: 1e9, y1: 1e9)
    }

    private func append(
        kind: DrawKind,
        x: Float, y: Float, w: Float, h: Float,
        color: Color,
        param: UInt32 = 0,
        aux: Float = 0
    ) {
        if let glass = heldGlass, kind.takesGlass {
            heldGlass = nil
            var prefix = canvas.DrawCommand()
            prefix.kind = DrawKind.glass.rawValue
            prefix.w = glass.corner
            prefix.h = glass.frost
            prefix.color = Color(r: 1, g: 1, b: 1).rgba8
            prefix.param = UInt32((min(max(glass.rim, 0), 1) * 255).rounded())
            prefix.aux = glass.refraction
            prefix.x = glass.magnification > 1 ? glass.magnification : 0
            appendCommand(prefix)
        }
        var cmd = canvas.DrawCommand()
        cmd.kind = kind.rawValue
        cmd.x = x
        cmd.y = y
        cmd.w = w
        cmd.h = h
        // The single choke point every primitive goes through, which is why
        // the fade lives here rather than in each of them.
        // A backdrop's alpha is its `adaptation`, not a visibility, so it is
        // not faded; an invisible subtree is never emitted at all (`emitNode`).
        cmd.color = kind == .beginBackdropBlur ? color.rgba8 : fadedColor(color)
        cmd.param = param
        cmd.aux = aux
        appendCommand(cmd)
    }

    private func fadedColor(_ color: Color) -> UInt32 {
        var faded = color
        faded.a *= alphaMultiplier
        return faded.rgba8
    }

    /// Fills a rectangle. Coordinates are window pixels.
    public func rect(x: Float, y: Float, w: Float, h: Float, color: Color) {
        append(kind: .rect, x: x, y: y, w: w, h: h, color: color)
    }

    /// A rect the renderer blinks — a caret. Drawn every frame it is wanted;
    /// the renderer decides which half of `period` it is in, and redraws for
    /// the flip itself. A `generation` it has not drawn before restarts the
    /// blink, shown. See `blinkRect` in idl/drawlist.npidl.
    public func blinkingRect(
        x: Float, y: Float, w: Float, h: Float, color: Color,
        generation: UInt32, period: Double
    ) {
        append(kind: .blinkRect, x: x, y: y, w: w, h: h, color: color,
               param: generation, aux: Float(period))
    }

    /// Promises that `x,y,w,h` of this frame is fully opaque, so a compositor
    /// showing it can skip blending there — and skip drawing whatever is
    /// behind it entirely.
    ///
    /// Only worth saying for a compositor surface; a windowed app is pasted
    /// onto a swapchain and nobody asks. Emit before the tree, at the top
    /// level: the renderer ignores a claim made inside a scene node or a faded
    /// subtree, because those are about pixels the frame may not own.
    ///
    /// Claiming too little costs a blend. Claiming too much punches a hole
    /// through to the desktop, so anything uncertain — a translucent wash, a
    /// backdrop blur, a rounded corner the client drew itself — is a reason
    /// not to call this. The window's *own* rounding needs no allowance; the
    /// renderer insets for that, since it is the one that cuts the corners.
    public func opaqueBounds(x: Float, y: Float, w: Float, h: Float) {
        guard alphaMultiplier >= 1 else { return }
        append(kind: .opaqueBounds, x: x, y: y, w: w, h: h, color: .clear)
    }

    /// An outline of `width` pixels lying *inside* `x,y,w,h`, with the outer
    /// edge rounded by `radius`.
    ///
    /// Inside, not centred on the edge, so a bordered view occupies exactly
    /// the rect it was laid out in — which is what `.border()` promises and
    /// what lets this take the same rect and radius as the fill underneath it.
    ///
    /// The width crosses to the renderer as 24.8 fixed point because the
    /// command struct has no float field left. A hairline is 1.25 or 1.5
    /// physical pixels on a fractional-scale output, so rounding it to whole
    /// pixels is the difference between a border and none at all.
    public func strokedRect(
        x: Float, y: Float, w: Float, h: Float, color: Color,
        radius: Float = 0, width: Float = 1
    ) {
        guard w > 0, h > 0, width > 0 else { return }
        append(
            kind: .strokedRect, x: x, y: y, w: w, h: h, color: color,
            param: UInt32(min(16_777_215, max(1, (width * 256).rounded()))),
            aux: max(0, radius)
        )
    }

    /// Fills a rectangle with rounded corners.
    ///
    /// `radius` is the corner radius in pixels; the edges are anti-aliased.
    public func roundedRect(
        x: Float, y: Float, w: Float, h: Float, color: Color, radius: Float = 4
    ) {
        append(kind: .roundedRect, x: x, y: y, w: w, h: h, color: color, aux: radius)
    }

    /// A rect filled with a two-stop linear ramp.
    ///
    /// `angle` is in radians from +x towards +y, so 0 runs left to right and
    /// `.pi / 2` runs top to bottom. The ramp spans the rect exactly whatever
    /// the angle and whatever the aspect ratio, and both stops carry their own
    /// alpha — a fade to transparent is `to:` with alpha 0, not a separate
    /// mechanism.
    ///
    /// Falls back to a flat `from` fill if the frame has no room left for
    /// another gradient, which is the same shape as every other truncation
    /// here: draw less than was asked for rather than nothing.
    public func linearGradientRect(
        x: Float, y: Float, w: Float, h: Float,
        from: Color, to: Color, angle: Float = .pi / 2, radius: Float = 0
    ) {
        var desc = canvas.GradientDesc()
        desc.color0 = fadedColor(from)
        desc.color1 = fadedColor(to)
        desc.angle = angle
        desc.flags = 0
        guard let index = appendGradient(desc) else {
            append(kind: .roundedRect, x: x, y: y, w: w, h: h, color: from,
                   aux: radius)
            return
        }
        append(kind: .linearGradientRect, x: x, y: y, w: w, h: h, color: from,
               param: index, aux: radius)
    }

    /// Shapes `string` (cached on the font) and appends its glyphs at
    /// absolute positions. `y` is the line box top; the pen sits at the
    /// baseline, i.e. `y + ascent`.
    public func text(
        _ string: String, x: Float, y: Float, w: Float, h: Float,
        color: Color, font: UIFont? = nil
    ) {
        guard let font = font ?? FontStore.default, !string.isEmpty else { return }
        font.ensureRegistered(with: editor)
        let run = font.shape(string)
        guard !run.isEmpty else { return }

        let first = UInt32(glyphCount)
        let penX = x + 4  // matches the inset the old renderText path used
        let penY = y + font.ascent
        for g in run {
            var inst = canvas.GlyphInstance()
            inst.glyphId = g.glyphId
            // Per glyph, not per run: a fallback substitution puts glyphs from
            // another face in this same run, and ids are face-relative.
            inst.fontId = g.fontId
            inst.x = penX + g.x
            inst.y = penY + g.y
            appendGlyph(inst)
        }
        // `w` carries the glyph count for `text` (see idl/drawlist.npidl).
        append(
            kind: .text, x: x, y: y, w: Float(run.count), h: h,
            color: color, param: first
        )
    }

    /// In a `shadow` command's `param`: leave the casting rect's own interior
    /// alone. Mirrors `canvas::kShadowHollow`.
    static let shadowHollowBit: UInt32 = 0x8000_0000

    /// A soft shadow cast by the rounded rect `x,y,w,h`, moved by
    /// `offsetX`,`offsetY` and fading out over `blur` pixels past its edge —
    /// a CSS `box-shadow` with no spread.
    ///
    /// `hollow` leaves the caster's inside undrawn, as CSS does: a shadow
    /// under a translucent plate would otherwise darken the plate. The hole
    /// is the caster's rect, not the moved one — cut at the shadow's own, a
    /// shadow dropped below a glass bar shows its falloff inside the bar's
    /// top edge. Opaque casters can leave it off and save the discard.
    public func shadow(
        x: Float, y: Float, w: Float, h: Float, cornerRadius: Float,
        blur: Float, color: Color, offsetX: Float = 0, offsetY: Float = 0,
        hollow: Bool = false
    ) {
        let blurPx = UInt32(max(0, min(blur, 4096)).rounded())
        // The caster relative to the shadow, as 9-bit two's complement in
        // bits 13–21 (x) and 22–30 (y); see `canvas::shadowHoleOffset`.
        func field(_ v: Float) -> UInt32 {
            UInt32(bitPattern: Int32(max(-255, min(255, (-v).rounded())))) & 0x1ff
        }
        let hole = hollow ? (field(offsetX) << 13) | (field(offsetY) << 22) : 0
        append(kind: .shadow, x: x + offsetX, y: y + offsetY, w: w, h: h, color: color,
               param: blurPx | hole | (hollow ? Self.shadowHollowBit : 0),
               aux: cornerRadius)
    }

    /// Fills a circle centred on `cx`,`cy`.
    public func circle(cx: Float, cy: Float, radius: Float, color: Color) {
        append(kind: .circle, x: cx, y: cy, w: 0, h: 0, color: color, aux: radius)
    }

    /// Stroke from (x1,y1) to (x2,y2). `width` is in pixels (capsule).
    public func line(
        x1: Float, y1: Float, x2: Float, y2: Float, color: Color, width: Float = 1.5
    ) {
        append(kind: .line, x: x1, y: y1, w: x2, h: y2, color: color, aux: max(0.5, width))
    }

    /// Strokes connected points, `width` pixels wide, with round caps and
    /// round joins. Repeat the first point last to close the path, which
    /// joins it there too.
    ///
    /// Each segment is an antialiased capsule cut at its joints, so the
    /// stroke has one edge rather than a fringe per segment — the reason to
    /// prefer this over a `line` per segment for anything curved. Opaque
    /// colours draw exactly; a translucent stroke still darkens where the
    /// path crosses itself or turns 120° or more.
    public func polyline(_ points: [(x: Float, y: Float)], color: Color, width: Float = 1) {
        guard points.count >= 2 else { return }
        let first = UInt32(meshVertexCount)
        if meshVertexCount + points.count > meshVertexCapacity {
            grow(meshVertices: meshVertexCount + points.count)
        }
        for point in points {
            var vertex = canvas.MeshVertex()
            vertex.x = point.x
            vertex.y = point.y
            appendMeshVertex(vertex)
        }
        append(
            kind: .polyline, x: 0, y: 0, w: Float(points.count), h: max(0.5, width),
            color: color, param: first
        )
    }

    /// Fills a custom region fanned from its first point. Correct for any
    /// convex polygon, or any shape star-shaped from `points[0]` (able to
    /// see its whole boundary from there) — a wedge fanned from its centre,
    /// for instance. Concave shapes that are *not* star-shaped from the
    /// first point will self-intersect; that triangulation isn't supported.
    public func polygon(_ points: [(x: Float, y: Float)], color: Color) {
        guard points.count >= 3 else { return }
        emitMesh(points, color: color, isRing: false)
    }

    /// Fills a ring segment (annulus sector) between two arcs of equal point
    /// count — the shape a donut-chart wedge needs, where a hole in the
    /// middle means no single point can fan to the whole boundary.
    ///
    /// `topUnderPrev`: the edge between the two arcs' first points meets a
    /// shape drawn before this one — this one runs half a pixel into it rather
    /// than fading too.
    /// `bottomUnderNext`: the edge between the two arcs' last points meets a
    /// shape drawn after this one, which antialiases the seam — this one runs
    /// half a pixel under it rather than fading too (see `PieSliceEdges`).
    public func ring(
        inner: [(x: Float, y: Float)], outer: [(x: Float, y: Float)], color: Color,
        topUnderPrev: Bool = false,
        bottomUnderNext: Bool = false
    ) {
        guard inner.count == outer.count, inner.count >= 2 else { return }
        var points: [(x: Float, y: Float)] = []
        points.reserveCapacity(inner.count * 2)
        for i in 0..<inner.count {
            points.append(inner[i])
            points.append(outer[i])
        }
        // `mesh`'s flags: 4 = start side runs under/into neighbour, 8 = end side does.
        let seams: UInt32 = (topUnderPrev ? 4 : 0) | (bottomUnderNext ? 8 : 0)
        emitMesh(points, color: color, isRing: true, seams: seams)
    }

    /// How a pie wedge's two straight sides meet the wedges beside it.
    ///
    /// A seam between two wedges is antialiased once, by whichever is drawn
    /// second: that one fades its side over the first, which runs half a
    /// pixel past the seam underneath (`underNext`). Fading both lets the
    /// background through as a hairline; fading neither is a staircase. So
    /// the renderer has to be told the drawing order, and for slices drawn
    /// in a loop of increasing angle that is the same three answers every
    /// time — `first`, `inOrder`, `last`.
    public struct PieSliceEdges: Sendable, Equatable {
        public enum Side: Sendable, Equatable {
            /// Antialiased: open, or meeting a wedge drawn *before* this one.
            case faded
            /// Meets a wedge drawn *after* this one, which fades over it.
            case underNext
        }
        public var start: Side
        public var end: Side
        public init(start: Side, end: Side) {
            self.start = start
            self.end = end
        }
        /// A slice between two others, drawn in order of increasing angle:
        /// its start meets the one before, its end the one after.
        public static let inOrder = PieSliceEdges(start: .faded, end: .underNext)
        /// The first slice of a pie that closes: the last slice, drawn later,
        /// meets its start.
        public static let first = PieSliceEdges(start: .underNext, end: .underNext)
        /// The last slice of a pie that closes, whose neighbours on both sides
        /// are already drawn — and a slice on its own.
        public static let last = PieSliceEdges(start: .faded, end: .faded)
        public static let alone = last
    }

    /// Filled pie or donut wedge. `innerRadius <= 0` draws a solid slice
    /// (fanned from the centre); `innerRadius > 0` draws a ring segment.
    /// `segments` defaults to a density that keeps the arc looking smooth
    /// without over-tessellating short spans. `edges` says which neighbours
    /// are drawn before and after it — see `PieSliceEdges`.
    public func pieSlice(
        cx: Float, cy: Float,
        innerRadius: Float, outerRadius: Float,
        startAngle: Float, endAngle: Float,
        color: Color, segments: Int? = nil,
        edges: PieSliceEdges = .inOrder
    ) {
        // `mesh`'s flags: 4 = the start side runs under the next wedge,
        // 8 = the end side does (idl/drawlist.npidl).
        let seams: UInt32 = (edges.start == .underNext ? 4 : 0)
            | (edges.end == .underNext ? 8 : 0)
        let span = abs(endAngle - startAngle)
        guard span > 0.0001, outerRadius > 0 else { return }
        let n = segments ?? max(3, min(96, Int(span / 0.026)))
        if innerRadius <= 0 {
            var points: [(x: Float, y: Float)] = [(cx, cy)]
            points.reserveCapacity(n + 2)
            for i in 0...n {
                let a = startAngle + (endAngle - startAngle) * (Float(i) / Float(n))
                points.append((cx + cos(a) * outerRadius, cy + sin(a) * outerRadius))
            }
            emitMesh(points, color: color, isRing: false, seams: seams)
        } else {
            var inner: [(x: Float, y: Float)] = []
            var outer: [(x: Float, y: Float)] = []
            inner.reserveCapacity(n + 1)
            outer.reserveCapacity(n + 1)
            for i in 0...n {
                let a = startAngle + (endAngle - startAngle) * (Float(i) / Float(n))
                let c = cos(a)
                let s = sin(a)
                inner.append((cx + c * innerRadius, cy + s * innerRadius))
                outer.append((cx + c * outerRadius, cy + s * outerRadius))
            }
            var points: [(x: Float, y: Float)] = []
            points.reserveCapacity(inner.count * 2)
            for i in 0..<inner.count {
                points.append(inner[i])
                points.append(outer[i])
            }
            emitMesh(points, color: color, isRing: true, seams: seams)
        }
    }

    /// `sharedEnds`: the shape's two closing edges (a wedge's straight sides)
    /// meet a neighbour, so the renderer leaves them unfaded — see `mesh` in
    /// `idl/drawlist.npidl`.
    private func emitMesh(
        _ points: [(x: Float, y: Float)], color: Color, isRing: Bool, seams: UInt32 = 0
    ) {
        let first = UInt32(meshVertexCount)
        if meshVertexCount + points.count > meshVertexCapacity {
            grow(meshVertices: meshVertexCount + points.count)
        }
        for p in points {
            var v = canvas.MeshVertex()
            v.x = p.x
            v.y = p.y
            appendMeshVertex(v)
        }
        append(
            kind: .mesh, x: 0, y: 0, w: Float(points.count), h: 0,
            color: color, param: first, aux: Float((isRing ? 1 : 0) | seams)
        )
    }

    /// Opens a node for a view, taking its scene id from its `NodeID`.
    ///
    /// The overload views should use: reconciliation already keeps `NodeID`
    /// stable across frames, and `SceneNodeIdentity` is what makes the number
    /// the renderer sees stable *and* safe to hand on when the node is gone.
    public func beginNode(
        _ node: NodeID, x: Float, y: Float, w: Float, h: Float,
        flags: SceneNodeFlags = [], hoverInset: HoverInset = .zero
    ) {
        beginNode(
            id: SceneNodeIdentity.id(for: node),
            x: x, y: y, w: w, h: h, flags: flags, hoverInset: hoverInset
        )
    }

    /// Opens a scene node — a subtree the renderer can move on its own.
    ///
    /// `id` is yours to assign and must be stable across frames: it is what
    /// the renderer keys its retained state on, so an id that changes between
    /// frames scrolls back to the top on every one. Close it with `endNode`.
    ///
    /// Not routed through `append`, unlike every primitive: `color` here is a
    /// flags bitfield, and `append` exists to put a *colour* through the
    /// opacity multiplier. Fading a node would turn `scrollY` into `clip`.
    ///
    /// `hoverInset` moves the node's hover and press tints in from its edges;
    /// the hit rect stays `w`×`h`. See `BeginNode.aux` for the encoding.
    public func beginNode(
        id: UInt32, x: Float, y: Float, w: Float, h: Float,
        flags: SceneNodeFlags = [], hoverInset: HoverInset = .zero
    ) {
        var cmd = canvas.DrawCommand()
        cmd.kind = DrawKind.beginNode.rawValue
        cmd.x = x
        cmd.y = y
        cmd.w = w
        cmd.h = h
        cmd.color = flags.rawValue
        cmd.param = id
        cmd.aux = Self.packHoverInset(hoverInset)
        appendCommand(cmd)
    }

    /// `BeginNode.aux`: both insets in quarter points, horizontal in the low
    /// ten bits, as one integer-valued float. Exact while the total stays
    /// under 2^24 — horizontal up to 255.75, vertical up to 4095.75, which a
    /// hover chip never comes near. Zero is no inset, which is also what a
    /// producer that predates the field sends.
    static func packHoverInset(_ inset: HoverInset) -> Float {
        let x = UInt32(min(1023, max(0, (inset.horizontal * 4).rounded())))
        let y = UInt32(min(16383, max(0, (inset.vertical * 4).rounded())))
        return Float(x | y << 10)
    }

    /// Closes the innermost node. `contentW`/`contentH` are how big its
    /// children turned out to be, which is what bounds a scroll.
    ///
    /// `emittedTop`/`emittedBottom` are the vertical span actually drawn, for
    /// a virtualized node that declares more content than it emits. Left at
    /// zero they mean "all of it", which is the truth for anything that draws
    /// its whole content.
    /// `hoverTint`/`pressTint` are drawn over the node while the pointer is
    /// inside it, and while it is additionally being pressed. The renderer
    /// applies them without asking, which is the point: hover is the most
    /// frequent state change in an interface and recomputing it here would
    /// cost a round trip per mouse move to reach an answer the renderer
    /// already had.
    public func endNode(
        contentW: Float, contentH: Float,
        emittedTop: Float = 0, emittedBottom: Float = 0,
        hoverTint: Color? = nil, pressTint: Color? = nil,
        cornerRadius: Float = 0
    ) {
        var cmd = canvas.DrawCommand()
        cmd.kind = DrawKind.endNode.rawValue
        cmd.x = contentW
        cmd.y = contentH
        cmd.w = emittedTop
        cmd.h = emittedBottom
        // No hover while something is being dragged: the pointer is carrying
        // a separator, a tab or a scrollbar thumb, not pointing at the rows it
        // sweeps across. The press tint stays, so whatever the drag started
        // on still reads as held. Both sources repaint when they begin and
        // end, which is what puts the tints back.
        let suspended = DragGestureRouter.isActive || ScrollbarDrag.isActive || hoverBlocked
        cmd.color = suspended ? 0 : (hoverTint.map(fadedColor) ?? 0)
        cmd.param = pressTint.map(fadedColor) ?? 0
        // Renderer hover/press tints honour this so a rounded row does
        // not grow a square highlight. See `EndNode.aux`.
        cmd.aux = max(0, cornerRadius)
        appendCommand(cmd)
    }

    /// States where the enclosing node should end up. The renderer takes it
    /// there — at the display rate, without this process being scheduled
    /// again, and without stopping if this process gets busy.
    ///
    /// A property left `nil` is not stated, and keeps whatever target it had.
    /// The first frame a node states one it snaps rather than eases: a node
    /// that has just appeared has nothing to have moved from. To animate an
    /// entrance, state the start on one frame and the end on the next.
    /// Pass `duration` instead of `timeConstant` when several nodes have to
    /// arrive together: a decay from a longer distance takes visibly longer
    /// to settle, so a group easing with one time constant lands raggedly,
    /// while a group sharing a duration lands on one frame.
    public func animateNode(
        opacity: Float? = nil,
        translateX: Float? = nil, translateY: Float? = nil,
        timeConstant: Float = 0, duration: Float? = nil
    ) {
        var flags: SceneAnimationFlags = []
        if opacity != nil { flags.insert(.opacity) }
        if translateX != nil || translateY != nil { flags.insert(.translate) }
        if duration != nil { flags.insert(.duration) }
        guard !flags.isEmpty else { return }

        var cmd = canvas.DrawCommand()
        cmd.kind = DrawKind.nodeAnimate.rawValue
        cmd.x = translateX ?? 0
        cmd.y = translateY ?? 0
        cmd.w = opacity ?? 1
        cmd.color = flags.rawValue
        cmd.aux = duration ?? timeConstant
        appendCommand(cmd)
    }

    /// Asks the enclosing retained node to scroll toward a position. The
    /// renderer applies each serial once, so later wheel input is not undone
    /// merely because the same draw list is published again.
    /// Asks the renderer to put an open scroll node at `offset` along `axis`.
    ///
    /// The axis is not decoration: the renderer takes a target for *both*
    /// components of this command, and filling only `y` told it that a
    /// horizontal container should go to zero on the axis it actually scrolls
    /// — so every programmatic scroll of one was a snap back to the start.
    /// A scroll node has one axis, so the other component is genuinely zero.
    ///
    /// `immediate` asks the renderer to be at the offset on this frame rather
    /// than to ease toward it — see `kSceneScrollImmediate`. Only a caller
    /// naming a position the user is already pointing at may set it, and only
    /// if this frame draws that position.
    func scrollNode(
        to offset: Float, axis: ScrollAxis, serial: UInt32,
        immediate: Bool = false
    ) {
        guard serial != 0 else { return }
        var cmd = canvas.DrawCommand()
        cmd.kind = DrawKind.nodeScrollTo.rawValue
        cmd.x = axis == .horizontal ? max(0, offset) : 0
        cmd.y = axis == .vertical ? max(0, offset) : 0
        cmd.param = serial
        cmd.color = immediate ? SceneScrollFlags.immediate.rawValue : 0
        appendCommand(cmd)
    }

    /// Clips everything drawn until the matching `popClip` to this rectangle,
    /// intersected with any clip already in force.
    ///
    /// A rectangle with no area clears the clip to the whole window instead of
    /// hiding everything, so check for an empty rectangle before calling this.
    ///
    /// `fixedToWindow` keeps the rect where it is when a renderer-side scroll
    /// moves the content around it, so scrolled content is cut at a place
    /// that stays put. Without it the clip scrolls with what it clips.
    public func pushClip(x: Float, y: Float, w: Float, h: Float, fixedToWindow: Bool = false) {
        append(kind: .pushClip, x: x, y: y, w: w, h: h, color: .primary,
               param: fixedToWindow ? 1 : 0)
    }

    /// Ends the innermost `pushClip`.
    public func popClip() {
        append(kind: .popClip, x: 0, y: 0, w: 0, h: 0, color: .primary)
    }

    /// Textured quad. `param` = engine texture id; `color` = RGBA tint.
    public func image(
        textureId: UInt32,
        x: Float, y: Float, w: Float, h: Float,
        tint: Color = Color(r: 1, g: 1, b: 1)
    ) {
        guard w > 0, h > 0, textureId > 0 else { return }
        append(
            kind: .image, x: x, y: y, w: w, h: h,
            color: tint, param: textureId
        )
    }

    /// Textured quad from a `UIImage`, including compositor surface posters.
    public func image(
        _ image: UIImage,
        x: Float, y: Float, w: Float, h: Float,
        tint: Color = Color(r: 1, g: 1, b: 1)
    ) {
        guard w > 0, h > 0 else { return }
        if image.surfaceId != 0 {
            append(
                kind: .imageSurface, x: x, y: y, w: w, h: h,
                color: tint, param: image.surfaceId,
                aux: Float(image.surfaceMaxSide)
            )
            return
        }
        self.image(
            textureId: image.textureId, x: x, y: y, w: w, h: h, tint: tint
        )
    }

    /// Barrier: engine flushes UI drawn so far, blurs under this rect, composites.
    /// The colour's RGB is unused by the engine (tint the glass with a
    /// following fill); its alpha carries `adaptation`.
    ///
    /// `cornerRadius` is the radius of the surface that will be drawn over the
    /// frost. The composite is the one piece of a rounded glass panel the
    /// panel's own fill cannot hide — it is underneath it — so a square one
    /// shows as four bright tabs around the shape.
    ///
    /// `adaptation` (0…1) is how far a bright backdrop is pulled down toward
    /// light grey, per pixel, so glass over a white page still separates from
    /// it. It travels as the command colour's alpha.
    public func beginBackdropBlur(
        x: Float, y: Float, w: Float, h: Float, radius: Float,
        cornerRadius: Float = 0, adaptation: Float = 1, saturation: Float = 1
    ) {
        guard w > 0, h > 0, radius > 0 else { return }
        appendBackdropBlur(
            x: x, y: y, w: w, h: h, radius: radius,
            cornerRadius: cornerRadius, adaptation: adaptation,
            saturation: saturation
        )
    }

    /// `beginBackdropBlur` without its guard on the radius: zero is a sharp
    /// capture, which means something only to glass held in front of it.
    private func appendBackdropBlur(
        x: Float, y: Float, w: Float, h: Float, radius: Float,
        cornerRadius: Float, adaptation: Float, saturation: Float = 1
    ) {
        // Saturation rides in the red byte (`canvas::encodeSaturation`):
        // white, which every older producer sends, is unchanged.
        append(
            kind: .beginBackdropBlur, x: x, y: y, w: w, h: h,
            color: Color(r: Self.saturationByte(saturation) / 255, g: 1, b: 1,
                         a: min(max(adaptation, 0), 1)),
            param: UInt32(max(0, cornerRadius.rounded())), aux: max(0, radius)
        )
    }

    /// Mirrors `canvas::encodeSaturation`: 255 is unchanged, anything else the
    /// factor times 64.
    static func saturationByte(_ factor: Float) -> Float {
        guard factor >= 0, abs(factor - 1) > 0.001 else { return 255 }
        return min(254, (factor * 64).rounded())
    }

    /// Frost the *desktop* under this rect, when a compositor is there to do
    /// it. Returns false when there is not (a windowed app), and the caller
    /// falls back to `beginBackdropBlur`.
    ///
    /// For glass that is not an overlay: a dock's shelf, a panel's strip. On
    /// those surfaces the framebuffer behind the shape is empty, and in-window
    /// backdrop blur would only smear that. `x,y,w,h` are window space.
    @discardableResult
    public func frostDesktop(
        x: Float, y: Float, w: Float, h: Float, radius: Float,
        cornerRadius: Float = 0,
        refraction: Float = -1, frost: Float = 0,
        magnification: Float = 1, saturation: Float = 1
    ) -> Bool {
        guard BackdropBridge.frostOverlays != nil else { return false }
        guard w > 0, h > 0, radius > 0 else { return true }
        desktopFrost.append(
            BackdropBridge.FrostRect(
                x: x, y: y, w: w, h: h, cornerRadius: cornerRadius,
                refraction: refraction, frost: frost,
                magnification: magnification, saturation: saturation
            )
        )
        desktopFrostRadius = max(desktopFrostRadius, radius)
        return true
    }

    /// Runs `body` with glass on the first fill, image or backdrop it draws,
    /// and on nothing else. `rim` overrides the effect's own, for a backdrop
    /// whose rim a fill on top is going to draw instead.
    public func withGlass(
        _ glass: GlassEffect?, rim: Float? = nil, cornerRadius: Float = 0,
        body: () -> Void
    ) {
        guard let glass,
              glass.bends || (rim ?? glass.rim) > 0 || glass.frost > 0
        else {
            return body()
        }
        heldGlass = (
            glass.refraction, rim ?? glass.rim, max(0, cornerRadius), glass.frost,
            glass.magnification
        )
        body()
        heldGlass = nil
    }

    /// Closes the scope a `beginBackdropBlur` opened.
    public func endBackdropBlur() {
        append(
            kind: .endBackdropBlur, x: 0, y: 0, w: 0, h: 0,
            color: Color(r: 1, g: 1, b: 1)
        )
    }

    /// Barrier: engine draws everything until `endContentBlur` into an offscreen
    /// target, blurs it, and composites it back over this rect.
    public func beginContentBlur(
        x: Float, y: Float, w: Float, h: Float, radius: Float
    ) {
        guard w > 0, h > 0, radius > 0 else { return }
        append(
            kind: .beginContentBlur, x: x, y: y, w: w, h: h,
            color: Color(r: 1, g: 1, b: 1), aux: radius
        )
    }

    /// Ends the content blur scope `beginContentBlur` opened: everything drawn
    /// since is blurred and composited back.
    public func endContentBlur() {
        append(
            kind: .endContentBlur, x: 0, y: 0, w: 0, h: 0,
            color: Color(r: 1, g: 1, b: 1)
        )
    }

    /// One offscreen blur pass for a Scene3D effect such as a projected
    /// shadow mask or softened planar reflection.
    /// Avoid nested blur targets: if an ancestor already blurs the whole scene,
    /// the mask is emitted into that target and participates in its blur.
    func withSpatialBlur(
        frame: CanvasFrame, radius: Float, body: () -> Void
    ) {
        guard radius > 0, !insideBlurScope else { body(); return }
        beginContentBlur(
            x: frame.x, y: frame.y, w: frame.w, h: frame.h, radius: radius
        )
        body()
        endContentBlur()
    }

    /// Run `body` inside optional blur bookends, of whichever kind the node asked
    /// for.
    ///
    /// Scopes do not nest, in either kind or across them. Each one costs a
    /// render-target switch and reads back what the previous one composited, so
    /// an inner scope would blur the outer one's output a second time. The
    /// outermost wins — which is also what lets an overlay hoist its content's
    /// backdrop scope up over the panel's own chrome.
    ///
    /// Content wins over backdrop on the same node: `.blur()` is a statement
    /// about this view, and a frosted backdrop under a view that is itself
    /// being softened is not something you can see.
    ///
    /// Glass that bends — or magnifies — opens a backdrop scope of its own when the node asked
    /// for no blur — radius zero, a sharp capture — since bending needs
    /// something captured to bend. Its rim goes on the node's fill when it has
    /// one (`fillsOver`), which is drawn over the backdrop; on the backdrop it
    /// would be under the tint.
    private func withBlurScope(
        content contentRadius: Float?,
        backdrop backdropRadius: Float?,
        x: Float, y: Float, w: Float, h: Float,
        cornerRadius: Float = 0,
        adaptation: Float? = nil,
        saturation: Float? = nil,
        glass: GlassEffect? = nil,
        fillsOver: Bool = false,
        plateRefraction: Float = 0,
        body: () -> Void
    ) {
        guard w > 0, h > 0, !insideBlurScope else { return body() }

        // In a window whose backdrop is the desktop, the compositor frosts the
        // desktop under this view's rectangle, cut to its own corner, among
        // however many others the frame asks for — so two glass buttons are two
        // plates with desktop between them, as a menu and its fly-out are. Its
        // own bend, or none: a frosted view beside a glass one stays flat,
        // whatever the surface was opened with (an overlay with no glass keeps
        // the surface's, `plateRefraction`).
        //
        // As well as the scope below, not instead of it. Behind the view may be
        // something this window painted — the launcher's search pill floats on
        // the launcher's own panel — and that covers the plate; there the
        // in-window blur of it is what shows. Where the window painted nothing
        // the capture is clear and the plate shows through it. Skipping the
        // scope took the pill's blur away entirely.
        //
        // Glass that bends with no blur cannot frost the desktop: a plate is a
        // blur, and a radius of 0 clears it.
        //
        // A view covering the whole window states the window's own plate: its
        // blur and its glass are the plate's, cut to the window's corner — a
        // popup says `.backdropBlur(radius:).glassEffect(…)` on its root, and
        // that is all of its backdrop. Not a rectangle among the others: a
        // rectangle is cut to the view's corner, which a root view rarely
        // states, and the window's mask is the outline the plate must match.
        //
        // Unless it does state one. A card filling its popup with a corner
        // rounder than the window's is a rectangle like any other: cut to the
        // window's corner instead, the frost showed in the gap between the
        // two curves, darker where the blur ran out of picture at the edge.
        if contentRadius == nil, cornerRadius <= 0, glass != nil || (backdropRadius ?? 0) > 0,
           x <= 0.5, y <= 0.5, w >= viewport.w - 1, h >= viewport.h - 1
        {
            windowBackdrop = BackdropBridge.WindowPlate(
                radius: backdropRadius ?? 0, glass: glass, saturation: saturation ?? 1
            )
            // Nothing of this window is behind its whole extent, so there is
            // nothing of its own to capture and bend: the plate does that. The
            // rim still comes from the view's fill (`withGlass`). Only a window
            // with no compositor to ask blurs what it drew itself.
            if backdropIsDesktop || (backdropRadius ?? 0) <= 0 { return body() }
        }

        if backdropIsDesktop, contentRadius == nil || contentRadius! <= 0,
           let radius = backdropRadius, radius > 0
        {
            desktopFrost.append(
                BackdropBridge.FrostRect(
                    x: x, y: y, w: w, h: h, cornerRadius: cornerRadius,
                    refraction: glass?.refraction ?? plateRefraction,
                    frost: glass?.frost ?? 0,
                    magnification: glass?.magnification ?? 1,
                    saturation: saturation ?? 1
                )
            )
            desktopFrostRadius = max(desktopFrostRadius, radius)
        }

        if let radius = contentRadius, radius > 0 {
            insideBlurScope = true
            beginContentBlur(x: x, y: y, w: w, h: h, radius: radius)
            body()
            endContentBlur()
            insideBlurScope = false
        } else if (backdropRadius ?? 0) > 0 || glass?.bends == true {
            insideBlurScope = true
            withGlass(glass, rim: fillsOver ? 0 : nil) {
                appendBackdropBlur(
                    x: x, y: y, w: w, h: h, radius: backdropRadius ?? 0,
                    cornerRadius: cornerRadius, adaptation: adaptation ?? 1,
                    saturation: saturation ?? 1
                )
            }
            body()
            endBackdropBlur()
            insideBlurScope = false
        } else {
            body()
        }
    }

    /// Scissor children to a box (`.clipped()`). Overlays collected during the
    /// walk still emit after the tree with an empty clip stack, so a menubar
    /// dropdown is not trapped inside the strip.
    private func withContentClip(
        _ enabled: Bool,
        x: Float, y: Float, w: Float, h: Float,
        body: () -> Void
    ) {
        guard enabled, w > 0, h > 0 else {
            body()
            return
        }
        let viewCull = CullRect(x0: x, y0: y, x1: x + w, y1: y + h)
        let nextCull = cull.intersection(viewCull)
        if nextCull.isEmpty { return }
        pushClip(x: x, y: y, w: w, h: h)
        cullStack.append(nextCull)
        body()
        cullStack.removeLast()
        popClip()
    }

    // MARK: - Tree emission (pre-order DFS = paint order)

    /// Emit chrome from a laid-out retained tree.
    /// `originX/Y` shift the tree. Viewport seeds the
    /// cull stack; `ScrollView` further intersects so long lists skip off-screen
    /// subtrees entirely (not only leaves).
    public func emitTree(
        _ root: any AnyViewNode,
        originX: Float = 0,
        originY: Float = 0,
        viewportW: Float,
        viewportH: Float
    ) {
        pendingOverlays.removeAll(keepingCapacity: true)
        pendingTooltip = nil
        desktopFrost.removeAll(keepingCapacity: true)
        desktopFrostRadius = 0
        windowBackdrop = nil
        viewport = (viewportW, viewportH)
        backdropIsDesktop = BackdropBridge.frostOverlays != nil
            && WindowBackdrop.current.showsDesktop
        cullStack.removeAll(keepingCapacity: true)
        cullStack.append(CullRect(x0: 0, y0: 0, x1: viewportW, y1: viewportH))
        retainedShift = (0, 0)
        NodeVisibility.beginFrame()
        WidgetProfiler.beginFrame()
        // Here rather than at the loop's `advanceFrame()`: this is the one
        // place that knows a wake turned into drawing, and scene ids age on
        // passes that draw. See `SceneNodeIdentity`.
        SceneNodeIdentity.noteEmitPass()
        // Under a modal overlay the window behind takes no pointer, so none
        // of it may light up under one either: the renderer resolves hover
        // tints by itself, and would.
        hoverBlocked = OverlayScan.presented(in: root).contains(where: \.modal)
        emitNode(root, ox: originX, oy: originY)
        hoverBlocked = false

        // After the main walk, so overlays paint above everything and — because
        // the clip stack is balanced by now — are not scissored by whatever
        // ancestor the presenter happened to sit inside.
        // Collected across the whole pass and sent once at the end. Sending
        // per overlay meant the last one won: a submenu's rect replaced the
        // menu's, and the frost jumped out from under the menu it flew out of.
        // By index, because emitting one overlay can append another: a menu's
        // submenu is presented from inside the menu's own subtree, and its
        // anchor is only known once the row it hangs off has been laid out
        // here. Appended entries are picked up by this same loop, after the
        // overlay that owns them, which is also the order they have to paint
        // in.
        var pendingIndex = 0
        while pendingIndex < pendingOverlays.count {
            let pending = pendingOverlays[pendingIndex]
            pendingIndex += 1
            let att = pending.attachment
            // An editor can update the overlay anchor after it is queued.
            guard att.isPresented() else { continue }
            let savedAlpha = alphaMultiplier
            alphaMultiplier = pending.opacity
            defer { alphaMultiplier = savedAlpha }
            att.layoutAndPlace(
                anchorX: pending.x, anchorY: pending.y,
                anchorW: pending.w, anchorH: pending.h,
                viewportW: viewportW, viewportH: viewportH
            )
            guard let overlayRoot = att.root else { continue }
            if let scrim = att.scrim {
                rect(x: 0, y: 0, w: viewportW, h: viewportH, color: scrim)
            }

            // A glass overlay must frost what is *behind* the panel, not the
            // panel's own chrome, so the capture has to happen before any of it.
            // Hoisting the scope up here does that; `withBlurScope` then
            // no-ops the scope the content node would have opened.
            //
            // One level down is where a collapsed `.blur()` lands, because the
            // shell wraps exactly one mounted content node. Behind a fragment
            // (a tuple, an `if`) it stays where it was.
            let glassChild = overlayRoot.childNodes.first as? YogaBoxNode
            let glassRadius = overlayRoot.backdropBlurRadius
                ?? glassChild?.backdropBlurRadius
            let glassAdaptation = overlayRoot.backdropBlurRadius != nil
                ? overlayRoot.backdropAdaptation
                : glassChild?.backdropAdaptation

            // Which shape the frost is cut to. Normally the panel's own, since
            // the frost rect *is* the panel — but a "transparent shell" panel
            // (no fill, no padding, the pattern for putting the glass on the
            // content instead) draws nothing itself, and there the visible
            // surface is the child. Cutting to the panel then leaves frost
            // outside the only rounded thing on screen.
            let shellIsBare = (overlayRoot.fillColor?.a ?? 0) <= 0
                && overlayRoot.padding == .zero
            let glassCorner = shellIsBare
                ? (cornerRadius(of: glassChild) ?? att.cornerRadius)
                : att.cornerRadius

            // Glass hoists with the blur, from the same node, for the same
            // reason: the scope it would open is the one already open here.
            // `withBlurScope` also puts the desktop's plate under it when the
            // window shows the desktop — the panel's own popups — keeping the
            // surface's bend for an overlay that asks for no glass of its own.
            let glassNode: YogaBoxNode? = overlayRoot.glass != nil
                ? overlayRoot : (glassChild?.glass != nil ? glassChild : nil)
            withBlurScope(
                content: nil, backdrop: glassRadius,
                x: att.origin.x, y: att.origin.y, w: att.size.w, h: att.size.h,
                cornerRadius: glassCorner, adaptation: glassAdaptation,
                glass: glassNode?.glass,
                fillsOver: paintsFill(glassNode),
                plateRefraction: -1
            ) {
                // Outline first, one pixel proud on every side, so the panel's
                // own fill covers the middle of it — which is exactly why a
                // glass panel gets none. A plate is not a stroke: under a
                // translucent fill its middle shows through as a flat wash, and
                // it would be the only thing the blur had to capture. Until the
                // SDF pipeline can stroke a rounded rect, a frosted panel's
                // edge comes from its own fill and corner radius.
                if let border = att.border, glassRadius == nil {
                    roundedRect(
                        x: att.origin.x - 1, y: att.origin.y - 1,
                        w: att.size.w + 2, h: att.size.h + 2,
                        color: border, radius: att.cornerRadius + 1
                    )
                }
                // Overlays get a fresh cull of the full viewport so a popup
                // is not discarded just because its anchor was inside a
                // scrolled-away region that tightened the main-walk cull.
                let savedCull = cullStack
                cullStack = [CullRect(x0: 0, y0: 0, x1: viewportW, y1: viewportH)]
                emitNode(
                    overlayRoot,
                    ox: att.origin.x, oy: att.origin.y
                )
                cullStack = savedCull
            }
        }
        // Collected across the whole pass, overlays included, and sent once:
        // sending per overlay meant the last one won — a submenu's rect
        // replaced the menu's, and the frost jumped out from under the menu
        // it flew out of. One radius covers the surface, so the strongest
        // wins.
        BackdropBridge.frostOverlays?(desktopFrostRadius, desktopFrost)
        BackdropBridge.surfaceBackdrop?(windowBackdrop)
        pendingOverlays.removeAll(keepingCapacity: true)
        // Last of all, over the overlays too: a tooltip on a menu row is
        // about the row.
        if let tip = pendingTooltip, Tooltips.isVisible(at: FrameScheduler.now()) {
            emitTooltip(
                tip.text, placement: tip.placement,
                anchorX: tip.x, anchorY: tip.y, anchorW: tip.w, anchorH: tip.h,
                viewportW: viewportW, viewportH: viewportH
            )
        }
        pendingTooltip = nil
        cullStack.removeAll(keepingCapacity: true)
        WidgetProfiler.endFrame()
    }

    /// Emits a tree that belongs to no window, with its top-left at 0,0.
    ///
    /// A drag chip or an embedded view (`EmbeddedWindow`). Not `emitTree`,
    /// which also starts a frame for the window — resetting node visibility,
    /// ageing scene ids, beginning a profile — and doing any of that between
    /// two of the window's own frames would have the next one misjudge what it
    /// last drew. Overlays are omitted by default (a chip is a static picture)
    /// and laid out and emitted when `emitOverlays` is true.
    func emitDetached(
        _ root: any AnyViewNode, width: Float, height: Float,
        flattenScene: Bool = false, emitOverlays: Bool = false
    ) {
        flattensSceneNodes = flattenScene
        defer {
            flattensSceneNodes = false
            hoverBlocked = false
        }
        pendingOverlays.removeAll(keepingCapacity: true)
        cullStack.removeAll(keepingCapacity: true)
        cullStack.append(CullRect(x0: 0, y0: 0, x1: width, y1: height))
        retainedShift = (0, 0)
        hoverBlocked = emitOverlays && OverlayScan.presented(in: root).contains(where: \.modal)
        emitNode(root, ox: 0, oy: 0)
        hoverBlocked = false
        if emitOverlays {
            var pendingIndex = 0
            while pendingIndex < pendingOverlays.count {
                let pending = pendingOverlays[pendingIndex]
                pendingIndex += 1
                let att = pending.attachment
                guard att.isPresented() else { continue }
                let savedAlpha = alphaMultiplier
                alphaMultiplier = pending.opacity
                defer { alphaMultiplier = savedAlpha }
                att.layoutAndPlace(
                    anchorX: pending.x, anchorY: pending.y,
                    anchorW: pending.w, anchorH: pending.h,
                    viewportW: width, viewportH: height
                )
                guard let overlayRoot = att.root else { continue }
                if let scrim = att.scrim {
                    rect(x: 0, y: 0, w: width, h: height, color: scrim)
                }
                if let border = att.border {
                    roundedRect(
                        x: att.origin.x - 1, y: att.origin.y - 1,
                        w: att.size.w + 2, h: att.size.h + 2,
                        color: border, radius: att.cornerRadius + 1
                    )
                }
                let savedCull = cullStack
                cullStack = [CullRect(x0: 0, y0: 0, x1: width, y1: height)]
                emitNode(overlayRoot, ox: att.origin.x, oy: att.origin.y)
                cullStack = savedCull
            }
        }
        pendingOverlays.removeAll(keepingCapacity: true)
        cullStack.removeAll(keepingCapacity: true)
    }

    /// A node's corner radius, wherever it happens to keep it.
    ///
    /// Three classes declare their own rather than sharing one on the base, so
    /// asking the question needs all three names. Same shape as the fill
    /// branches in `applyViewStyle`.
    /// Strokes a box's own edge, if `.border()` asked for one.
    ///
    /// Called after the box's children and *outside* its content clip. Over
    /// the children because that is what a border is for — framing what is
    /// inside it, which a fill drawn first cannot do — and outside the clip
    /// because the scissor is this box's own rect, so a border sitting on that
    /// boundary would have its outer half trimmed by it.
    ///
    /// Under the renderer's hover/press tint, which `endNode` applies over the
    /// whole retained node: a border is part of the thing being lit up, not
    /// something that should stay unlit while its middle brightens.
    private func emitBorder(_ box: YogaBoxNode, x: Float, y: Float, w: Float, h: Float) {
        guard let border = box.borderStyle, border.width > 0, border.color.a > 0
        else { return }
        strokedRect(
            x: x, y: y, w: w, h: h, color: border.color,
            radius: cornerRadius(of: box) ?? 0, width: border.width
        )
    }

    private func cornerRadius(of node: (any AnyViewNode)?) -> Float? {
        if let leaf = node as? LeafNode { return leaf.cornerRadius }
        if let stack = node as? StackNode { return stack.cornerRadius }
        if let box = node as? StyleBoxNode { return box.cornerRadius }
        return nil
    }

    /// Whether a box draws a fill of its own, which is where its glass rim
    /// goes. Same three node types as `cornerRadius(of:)`.
    private func paintsFill(_ node: (any AnyViewNode)?) -> Bool {
        if let leaf = node as? LeafNode {
            return leaf.fillColor != nil || leaf.fillGradient != nil
        }
        if let stack = node as? StackNode {
            return stack.fillColor != nil || stack.fillGradient != nil
        }
        if let box = node as? StyleBoxNode {
            return box.fillColor != nil || box.fillGradient != nil
        }
        return false
    }

    private struct PendingOverlay {
        let attachment: OverlayAttachment
        let x: Float
        let y: Float
        let w: Float
        let h: Float
        let opacity: Float
    }

    private func emitNode(
        _ node: any AnyViewNode,
        ox: Float, oy: Float
    ) {
        // Hidden: mounted, not drawn. Yoga has already skipped it, so its
        // children still carry whatever frames they had when it was last
        // visible — walking in would draw the pane where it used to be. See
        // `View.hidden(_:)`.
        if let box = node as? YogaBoxNode, box.isHidden { return }

        let savedAlpha = alphaMultiplier
        if let opacity = node as? OpacityNode {
            alphaMultiplier *= opacity.opacity
            // Not drawn rather than drawn at zero: a frost or glass scope has
            // no colour to fade, and would otherwise stay on screen at full
            // strength under a view that is meant to be invisible.
            if alphaMultiplier <= 0 {
                alphaMultiplier = savedAlpha
                return
            }
        }
        defer { alphaMultiplier = savedAlpha }

        // A transitioning subtree is drawn faded and displaced. Wrapping the
        // whole walk means every primitive underneath inherits it without
        // knowing anything about transitions, and nesting multiplies.
        if let box = node as? YogaBoxNode,
           let transition = box.transitionState,
           transition.isTransitioning
        {
            let saved = alphaMultiplier
            alphaMultiplier *= transition.alpha
            let shift = transition.translation
            emitNodeBody(node, ox: ox + shift.x, oy: oy + shift.y)
            alphaMultiplier = saved
            return
        }
        emitNodeBody(node, ox: ox, oy: oy)
    }

    private func emitNodeBody(
        _ node: any AnyViewNode,
        ox: Float, oy: Float
    ) {
        if let box = node as? YogaBoxNode, let yref = box.yoga {
            let x = ox + YGNodeLayoutGetLeft(yref) + box.visualOffsetX
            let y = oy + YGNodeLayoutGetTop(yref)
            let w = YGNodeLayoutGetWidth(yref)
            let h = YGNodeLayoutGetHeight(yref)

            // Recorded here rather than emitted here: this is the one place
            // that knows the presenter's absolute rect, but drawing at this
            // point would put the popup underneath every later sibling.
            // Always register, even if the anchor is culled — the popup may
            // still sit on-screen after placement.
            if node.id == Tooltips.anchor, let label = box.tooltip {
                pendingTooltip = (
                    label, box.tooltipPlacement, x - retainedShift.x, y - retainedShift.y, w, h
                )
            }
            if let presenter = node as? OverlayBoxNode, presenter.attachment.presented {
                // Anchored where the presenter will be *seen*, not where it is
                // emitted — see `retainedShift`.
                pendingOverlays.append(
                    PendingOverlay(
                        attachment: presenter.attachment,
                        x: x - retainedShift.x, y: y - retainedShift.y,
                        w: w, h: h, opacity: alphaMultiplier
                    )
                )
            }

            if let scroll = node as? ScrollNode {
                // Record what Yoga granted; clamping against the requested size
                // would let content scroll out of reach.
                scroll.usesProducerScrolling = flattensSceneNodes
                scroll.updateScrollMetrics(
                    viewport: scroll.axis == .vertical ? h : w,
                    content: scroll.measureContentLength()
                )
                if flattensSceneNodes {
                    // The receiving renderer owns no scene node for this snapshot.
                    // Bake the producer's offset into the children and clip in surface space.
                    guard w > 0, h > 0 else { return }
                    let shift = scroll.childOffset
                    withContentClip(true, x: x, y: y, w: w, h: h) {
                        for child in scroll.childNodes {
                            emitNode(child, ox: x - shift.x, oy: y - shift.y)
                        }
                    }
                    if scroll.showsIndicator, scroll.maxOffset > 0 {
                        emitScrollIndicator(scroll, x: x, y: y, w: w, h: h)
                    }
                    return
                }
                // The renderer owns the transform and clip. Swift keeps only
                // its last reported offset so virtualization/culling can emit
                // the right content; applying it to commands here as well
                // would move the subtree twice.
                //
                // One consequence: this cull is in the node's *content*
                // coordinates while every cull above it is in window
                // coordinates, so the two cannot be intersected and this
                // replaces the stack rather than narrowing it. Ancestor
                // clipping is not lost — it moved to the renderer's scissor.
                let span = scroll.paintedSpan()
                let viewCull: CullRect
                switch scroll.axis {
                case .vertical:
                    viewCull = CullRect(
                        x0: x, y0: y + span.top,
                        x1: x + w, y1: y + span.bottom
                    )
                case .horizontal:
                    // Everything along the scroll axis. `EndNode` carries one
                    // span and the renderer reads it as vertical, so a
                    // horizontal container has no way to *say* it drew a
                    // window — and a claim it cannot make is one it must not
                    // rely on. Drawing all of it makes the silence true.
                    viewCull = CullRect(
                        x0: x, y0: y,
                        x1: x + max(w, scroll.contentLength), y1: y + h
                    )
                }
                if viewCull.isEmpty { return }
                NodeVisibility.mark(scroll.id)

                var flags: SceneNodeFlags = scroll.axis == .vertical
                    ? [.clip, .scrollY, .absoluteCoordinates]
                    : [.clip, .scrollX, .absoluteCoordinates]
                if scroll.clipOutsetBottom > 0 {
                    flags.formUnion(.clipOutsetBottom(scroll.clipOutsetBottom))
                }
                beginNode(scroll.id, x: x, y: y, w: w, h: h, flags: flags)
                if let request = scroll.revealRequest {
                    scrollNode(
                        to: request.offset, axis: scroll.axis,
                        serial: request.serial, immediate: request.immediate
                    )
                }
                cullStack.append(viewCull)
                // The renderer will subtract this from everything below, so
                // anything recorded here for later emission has to know.
                let shift = scroll.childOffset
                retainedShift.x += shift.x
                retainedShift.y += shift.y
                for c in scroll.childNodes {
                    emitNode(c, ox: x, oy: y)
                }
                retainedShift.x -= shift.x
                retainedShift.y -= shift.y
                cullStack.removeLast()
                // The span goes back with the extent, from the same
                // computation that culled — see `ScrollNode.paintedSpan`. A
                // horizontal container reports nothing, which the wire format
                // reads as "all of it", which is what it just drew.
                endNode(
                    contentW: scroll.axis == .horizontal ? scroll.contentLength : w,
                    contentH: scroll.axis == .vertical ? scroll.contentLength : h,
                    emittedTop: scroll.axis == .vertical ? span.top : 0,
                    emittedBottom: scroll.axis == .vertical ? span.bottom : 0
                )

                if scroll.showsIndicator, scroll.maxOffset > 0 {
                    emitScrollIndicator(scroll, x: x, y: y, w: w, h: h)
                }
                return
            }

            // Subtree skip: if this box misses the current cull rect, nothing
            // under it can paint (scroll content is already under a tight cull;
            // window-level stacks rarely overflow their Yoga frame in paint).
            if !cull.intersects(x: x, y: y, w: w, h: h) {
                return
            }
            NodeVisibility.mark(box.id)

            if let zone = node as? EditorZoneNode {
                emitEditorZone(zone, x: x, y: y, w: w, h: h)
                return
            }

            if let styled = node as? StyleBoxNode {
                withBlurScope(
                    content: styled.contentBlurRadius,
                    backdrop: styled.backdropBlurRadius,
                    x: x, y: y, w: w, h: h,
                    cornerRadius: styled.cornerRadius,
                    adaptation: styled.backdropAdaptation,
                    saturation: styled.backdropSaturation,
                    glass: styled.glass,
                    fillsOver: styled.fillGradient != nil || styled.fillColor != nil
                ) {
                    // A region with no tint still has to be a hit-test node:
                    // over its bare background, it is the only thing the
                    // renderer can name as hovered. `cursor` is left out, as
                    // it always was — see `isRendererInteractive`.
                    let interactive = styled.hoverFill != nil || styled.hoverRegion != nil
                    let flags = nodeFlags(
                        for: styled.id, interactive: interactive,
                        hoverSnap: styled.hoverSnap
                    )
                    if let flags {
                        beginNode(styled.id, x: x, y: y, w: w, h: h, flags: flags,
                                  hoverInset: styled.hoverInset)
                    }
                    withGlass(styled.glass) {
                        if let g = styled.fillGradient {
                            linearGradientRect(
                                x: x, y: y, w: w, h: h, from: g.from, to: g.to,
                                angle: g.angle, radius: styled.cornerRadius
                            )
                        } else if let fill = styled.fillColor {
                            if styled.cornerRadius > 0 {
                                roundedRect(
                                    x: x, y: y, w: w, h: h,
                                    color: fill, radius: styled.cornerRadius
                                )
                            } else {
                                rect(x: x, y: y, w: w, h: h, color: fill)
                            }
                        }
                    }
                    withContentClip(styled.clipsContent, x: x, y: y, w: w, h: h) {
                        for c in styled.childNodes {
                            emitNode(c, ox: x, oy: y)
                        }
                    }
                    emitBorder(styled, x: x, y: y, w: w, h: h)
                    if flags != nil {
                        endNode(
                            contentW: w, contentH: h,
                            hoverTint: hoverTint(
                                base: styled.fillColor, target: styled.hoverFill
                            ),
                            cornerRadius: styled.cornerRadius
                        )
                    } else {
                        flatHoverTint(
                            styled.id, x: x, y: y, w: w, h: h,
                            tint: hoverTint(base: styled.fillColor, target: styled.hoverFill),
                            cornerRadius: styled.cornerRadius, inset: styled.hoverInset
                        )
                    }
                }
                return
            }

            if let stack = node as? StackNode {
                withBlurScope(
                    content: stack.contentBlurRadius,
                    backdrop: stack.backdropBlurRadius,
                    x: x, y: y, w: w, h: h,
                    cornerRadius: stack.cornerRadius,
                    adaptation: stack.backdropAdaptation,
                    saturation: stack.backdropSaturation,
                    glass: stack.glass,
                    fillsOver: stack.fillGradient != nil || stack.fillColor != nil
                ) {
                    let flags = nodeFlags(
                        for: stack.id, interactive: stack.isRendererInteractive,
                        hoverSnap: stack.hoverSnap
                    )
                    if let flags {
                        beginNode(stack.id, x: x, y: y, w: w, h: h, flags: flags,
                                  hoverInset: stack.hoverInset)
                    }
                    let fill = stack.fillColor
                    withGlass(stack.glass) {
                        if let g = stack.fillGradient {
                            linearGradientRect(
                                x: x, y: y, w: w, h: h, from: g.from, to: g.to,
                                angle: g.angle, radius: stack.cornerRadius
                            )
                        } else if let fill {
                            if stack.cornerRadius > 0 {
                                roundedRect(
                                    x: x, y: y, w: w, h: h,
                                    color: fill, radius: stack.cornerRadius
                                )
                            } else {
                                rect(x: x, y: y, w: w, h: h, color: fill)
                            }
                        }
                    }
                    withContentClip(stack.clipsContent, x: x, y: y, w: w, h: h) {
                        for c in stack.childNodes {
                            emitNode(c, ox: x, oy: y)
                        }
                    }
                    emitBorder(stack, x: x, y: y, w: w, h: h)
                    if flags != nil {
                        endNode(
                            contentW: w, contentH: h,
                            hoverTint: hoverTint(base: fill, target: stack.hoverFill),
                            cornerRadius: stack.cornerRadius
                        )
                    } else {
                        flatHoverTint(
                            stack.id, x: x, y: y, w: w, h: h,
                            tint: hoverTint(base: fill, target: stack.hoverFill),
                            cornerRadius: stack.cornerRadius, inset: stack.hoverInset
                        )
                    }
                }
                return
            }

            if let leaf = node as? LeafNode {
                withBlurScope(
                    content: leaf.contentBlurRadius,
                    backdrop: leaf.backdropBlurRadius,
                    x: x, y: y, w: w, h: h,
                    cornerRadius: leaf.cornerRadius,
                    adaptation: leaf.backdropAdaptation,
                    saturation: leaf.backdropSaturation,
                    // A picture is what its glass bends; capturing what is
                    // behind it would only be covered by it.
                    glass: leaf.kind == .image ? nil : leaf.glass,
                    fillsOver: leaf.fillGradient != nil || leaf.fillColor != nil
                ) {
                    let interaction = interactionTints(for: leaf)
                    let flags = nodeFlags(
                        for: leaf.id, interactive: interaction.isInteractive,
                        hoverSnap: leaf.hoverSnap
                    )
                    if let flags {
                        beginNode(leaf.id, x: x, y: y, w: w, h: h, flags: flags,
                                  hoverInset: leaf.hoverInset)
                    }
                    // Stacks and style boxes already scissor *children* for
                    // `.clipped()`. A leaf has no children — the overflow is
                    // its own paint (a `Text` in a narrower `.frame`). Without
                    // this the glyphs ignore the box and `.clipped()` is a
                    // no-op on the one view people actually put it on.
                    withContentClip(leaf.clipsContent, x: x, y: y, w: w, h: h) {
                        WidgetProfiler.measure(leaf.agentId ?? leaf.label) {
                            emitLeafContents(leaf, x: x, y: y, w: w, h: h)
                        }
                    }
                    emitBorder(leaf, x: x, y: y, w: w, h: h)
                    if flags != nil {
                        endNode(
                            contentW: w, contentH: h,
                            hoverTint: interaction.hover,
                            pressTint: interaction.press,
                            cornerRadius: leaf.cornerRadius
                        )
                    } else {
                        flatHoverTint(
                            leaf.id, x: x, y: y, w: w, h: h,
                            tint: interaction.hover, pressTint: interaction.press,
                            cornerRadius: leaf.cornerRadius, inset: leaf.hoverInset
                        )
                    }
                }
                return
            }

            for c in node.childNodes {
                emitNode(c, ox: x, oy: y)
            }
            return
        }

        // Fragments have no box of their own — always walk children.
        for c in node.childNodes {
            emitNode(c, ox: ox, oy: oy)
        }
    }

    /// Paint for a leaf inside an optional backdrop-blur scope.
    /// Flags for a node worth telling the renderer about, or nil for one that
    /// is not.
    ///
    /// Two unrelated reasons to open a node, which is why they are decided in
    /// one place: the renderer draws the interaction feedback, and the
    /// renderer arbitrates the wheel. A widget with wheel behaviour of its own
    /// needs to be visible to that arbitration even when it paints no tint and
    /// hover means nothing to it — otherwise the renderer sees only the scroll
    /// container enclosing it, scrolls that, and the widget's handler never
    /// runs. A `Scene3D` inside a `ScrollView` is the case that shows it: the
    /// wheel is supposed to move the camera.
    private func nodeFlags(
        for id: NodeID, interactive: Bool, hoverSnap: Bool = false
    ) -> SceneNodeFlags? {
        guard !flattensSceneNodes else { return nil }
        let claimsWheel = ScrollRouter.claimsWheel(id)
        guard interactive || claimsWheel else { return nil }
        var flags: SceneNodeFlags = [.absoluteCoordinates]
        if interactive { flags.insert(.hitTest) }
        if claimsWheel { flags.insert(.wheel) }
        if hoverSnap { flags.insert(.hoverSnap) }
        return flags
    }

    /// The hover or press tint a renderer lays over a hovered/pressed node,
    /// drawn here instead when the frame is flat (`emitDetached(flattenScene:)`)
    /// and has no node for a renderer to tint: an embedded view's, whose
    /// producer resolves hover and pointer capture itself (`EmbeddedWindow`).
    /// Over the node's own paint, inset and rounded as the renderer's is, and
    /// not while something is dragged. Matching the C++ renderer, `pressTint`
    /// replaces `tint` while the node holds pointer capture and the pointer
    /// remains inside it.
    private func flatHoverTint(
        _ id: NodeID, x: Float, y: Float, w: Float, h: Float,
        tint: Color?, pressTint: Color? = nil,
        cornerRadius: Float, inset: HoverInset
    ) {
        guard flattensSceneNodes, HoverState.current == id,
              !(DragGestureRouter.isActive || ScrollbarDrag.isActive || hoverBlocked)
        else { return }
        let pressed = PointerCapture.holder == id
        guard let activeTint = (pressed ? pressTint : nil) ?? tint else { return }
        let tx = x + inset.horizontal, ty = y + inset.vertical
        let tw = max(0, w - 2 * inset.horizontal), th = max(0, h - 2 * inset.vertical)
        guard tw > 0, th > 0 else { return }
        if cornerRadius > 0 {
            roundedRect(x: tx, y: ty, w: tw, h: th, color: activeTint, radius: cornerRadius)
        } else {
            rect(x: tx, y: ty, w: tw, h: th, color: activeTint)
        }
    }

    /// Returns the smallest source-over tint that turns a uniform `base` into
    /// `target`. Keeping its alpha minimal also disturbs foreground glyphs as
    /// little as possible when the renderer lays the interaction tint over the
    /// complete retained node.
    private func interactionTint(from base: Color, to target: Color) -> Color {
        target.overlay(over: base)
    }

    private func hoverTint(base: Color?, target: Color?) -> Color? {
        // A transparent target is "no tint", not a tint towards nothing:
        // `.hoverBackground(.clear)` is how a selected row keeps its own fill
        // free of a wash while staying the node the renderer hovers.
        guard let target, target.a > 0.01 else { return nil }
        // A fully transparent fill is not a colour — `.background(.clear)`
        // is how an open-state chip turns off, and treating it as black
        // made the hover tint a dark slab. Menu rows have no fill of their
        // own either: they sit on the panel. Overlaying `target` at 0.18
        // used to be the fallback, which for a dark hover token is a dark
        // wash on a dark panel and disappears. Assuming the panel as the
        // surface makes the overlay a lift instead.
        let surface: Color
        if let base, base.a > 0.01 {
            surface = base
        } else {
            surface = Theme.current.panel
        }
        return target.hoverOverlay(over: surface)
    }

    private func interactionTints(
        for leaf: LeafNode
    ) -> (isInteractive: Bool, hover: Color?, press: Color?) {
        if leaf.kind == .button, let style = leaf.buttonStyle, leaf.isEnabled {
            return (true,
                    interactionTint(from: style.background, to: style.hover),
                    interactionTint(from: style.background, to: style.pressed))
        }
        return (
            leaf.isRendererInteractive,
            hoverTint(base: leaf.fillColor, target: leaf.hoverFill),
            nil
        )
    }

    private func emitLeafContents(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float
    ) {
        // Hover wins over the base fill; both honour the radius.
        let leafFill = leaf.fillColor
        withGlass(leaf.glass) {
            if let g = leaf.fillGradient {
                linearGradientRect(
                    x: x, y: y, w: w, h: h, from: g.from, to: g.to,
                    angle: g.angle, radius: leaf.cornerRadius
                )
            } else if let fill = leafFill {
                if leaf.cornerRadius > 0 {
                    roundedRect(
                        x: x, y: y, w: w, h: h,
                        color: fill, radius: leaf.cornerRadius
                    )
                } else {
                    rect(x: x, y: y, w: w, h: h, color: fill)
                }
            }
        }
        if (leaf.kind == .text || leaf.kind == .markdown), !leaf.text.isEmpty {
            let textColor = leaf.color
            // Multi-line: emit one command per wrapped line (same breaks
            // as Yoga measure via TextLayoutCache / Font::wrapLines).
            // `measureForYoga` measures the glyphs and nothing else, and Yoga
            // adds modifier padding around that, so the glyphs start at the
            // padding edge.
            let lineH = (leaf.font ?? FontStore.default)?.lineHeight ?? 18
            let measured = !leaf.cachedLines.isEmpty
            var lines = measured
                ? leaf.linesForBox(
                    contentWidth: w - leaf.padding.leading - leaf.padding.trailing
                )
                : [leaf.text]
            // Yoga skips the measure func when a frame fixes both width and
            // height, so `cachedLines` stays empty and the ellipsis
            // `lineLimit` asked for never ran. Honour it here instead,
            // against the box we actually have.
            //
            // Only when layout never measured, which is what an empty
            // `cachedLines` says. A measured text already had the cap applied
            // by `LeafNode.measureForYoga`, and re-deciding here would put the
            // question to a different oracle: `shapedRun` re-shapes missing
            // characters through the fallback chain, while the C++
            // `Font::measure` behind the box sees only the primary face. A
            // title carrying one ⏸ or → is wider by that gap, so a text at
            // its own natural width read as overflowing and lost its tail to
            // an ellipsis it had all the room in the world for.
            if !measured, leaf.kind == .text, let limit = leaf.textLineLimit,
               let font = leaf.font ?? FontStore.default
            {
                lines = Array(lines.prefix(max(1, limit)))
                if let last = lines.indices.last {
                    let budget = max(
                        0, w - leaf.padding.leading - leaf.padding.trailing
                    )
                    if budget > 0, font.shapedRun(lines[last]).width > budget {
                        lines[last] = font.ellipsized(
                            lines[last], availWidth: budget
                        )
                    }
                }
            }
            let textXBase = x + leaf.padding.leading
            let textYBase = y + leaf.padding.top
            // Room the glyphs are free to move in, per axis. About zero for a
            // box shrink-wrapped around its own text — the overwhelmingly
            // common case — so an unaligned label costs nothing it did not
            // before.
            //
            // Deliberately allowed to go **negative**, for a box smaller than
            // the line it holds: centring then means overflowing equally at
            // both ends, which is what a frame's own alignment does and what
            // makes the two spellings interchangeable. The panel's weekday
            // strip is exactly this — a 22pt cell around a 22pt line — and
            // clamping the slack at zero put it three pixels lower than the
            // frame did.
            //
            // Both shifts are rounded to a whole pixel, for two reasons.
            // Glyphs rasterise crisper on the pixel grid than half off it, and
            // the measure Yoga laid out against is 26.6 fixed point while
            // `shapedRun` is an exact float — so a box that fits its text
            // exactly still reports about 1/32pt of slack that is not really
            // there. Without the rounding, centring a label with nowhere to go
            // still moved it a 64th of a point.
            // Per row: centring or right-aligning a wrapped label means each
            // row on its own, the way `text-align` does it — placing the block
            // by its widest row left every shorter row hanging off the same
            // left edge, which reads as left-aligned text in a centred box.
            // One row, which is nearly every label, is the same either way.
            let alignFont = leaf.textAlign.horizontal == .leading
                ? nil : (leaf.font ?? FontStore.default)
            let inner = w - leaf.padding.leading - leaf.padding.trailing
            func hSlack(_ line: String) -> Float {
                guard let alignFont else { return 0 }
                return inner - alignFont.shapedRun(line).width
            }
            let vSlack: Float = {
                guard leaf.textAlign.vertical != .top else { return 0 }
                let inner = h - leaf.padding.top - leaf.padding.bottom
                return inner - Float(lines.count) * lineH
            }()
            func hShift(_ line: String) -> Float {
                switch leaf.textAlign.horizontal {
                case .leading: 0
                case .center: (hSlack(line) / 2).rounded()
                case .trailing: hSlack(line).rounded()
                }
            }
            let vShift: Float = switch leaf.textAlign.vertical {
            case .top: 0
            case .center: (vSlack / 2).rounded()
            case .bottom: vSlack.rounded()
            }
            let textY = textYBase + vShift
            if leaf.kind == .markdown {
                leaf.markdownLinkHits.removeAll(keepingCapacity: true)
            }
            var searchStart = leaf.text.startIndex
            for (i, line) in lines.enumerated() {
                let ly = textY + Float(i) * lineH
                let textX = textXBase + hShift(line)
                if leaf.kind == .markdown, let style = leaf.markdownStyle,
                   let range = leaf.text.firstRange(ofBytes: line, from: searchStart)
                {
                    let offset = leaf.text.distance(from: leaf.text.startIndex, to: range.lowerBound)
                    emitMarkdownLine(
                        line, documentOffset: offset, spans: leaf.markdownSpans,
                        style: style, baseColor: textColor, theme: leaf.theme,
                        font: leaf.font, x: textX, y: ly, h: lineH,
                        leaf: leaf, leafX: x, leafY: y
                    )
                    searchStart = range.upperBound
                } else {
                    // `text` adds 4 of its own to the pen.
                    text(
                        line, x: textX - 4, y: ly, w: w, h: lineH,
                        color: textColor, font: leaf.font
                    )
                }
            }
        }
        if leaf.kind == .button {
            let style = leaf.buttonStyle ?? ButtonStyle()
            let fill = leaf.isEnabled ? style.background : style.disabledBackground
            roundedRect(
                x: x, y: y, w: w, h: h,
                color: fill, radius: leaf.cornerRadius
            )
            if !leaf.text.isEmpty, let f = leaf.font ?? FontStore.default {
                let lineH = f.lineHeight
                let labelW = f.shapedRun(leaf.text).width
                // Centred on the line box, as a `Text` is — never on the ink.
                // Ink centring lifted any label with a descender above its
                // neighbours ("Use Keyring" beside "Unlock"), so buttons of one
                // height share a baseline only this way. An icon that needs
                // optical centring should be drawn, not taken from a font.
                // `text()` adds its historical 4px pen inset.
                text(
                    leaf.text,
                    x: x + (w - labelW) / 2 - 4,
                    y: y + max(0, (h - lineH) / 2),
                    w: w, h: lineH, color: leaf.color, font: f
                )
            }
            return
        }

        if leaf.kind == .toggle {
            emitToggle(leaf, x: x, y: y, w: w, h: h)
            return
        }

        if leaf.kind == .slider {
            emitSlider(leaf, x: x, y: y, w: w, h: h)
            return
        }

        if leaf.kind == .canvas {
            let frame = CanvasFrame(x: x, y: y, w: w, h: h)
            // Two different frames, because they answer to two different
            // coordinate systems. Paint gets the emit frame: the renderer
            // moves the result, so painting where the node is *declared* is
            // right. `lastCanvasFrame` is what the gesture and wheel handlers
            // subtract from a window-space pointer, so it has to be where the
            // canvas is *seen* — see `retainedShift`.
            leaf.lastCanvasFrame = CanvasFrame(
                x: x - retainedShift.x, y: y - retainedShift.y, w: w, h: h
            )
            // App owns every command for this box (background, glyphs, bars…).
            leaf.canvasPaint?(self, frame)
            return
        }

        if leaf.kind == .scene3D {
            let frame = CanvasFrame(x: x, y: y, w: w, h: h)
            leaf.spatialRuntime?.emit(self, frame: frame)
            return
        }

        if leaf.kind == .divider, let style = leaf.dividerStyle {
            let t = max(1, style.thickness)
            // Rounded to a whole pixel: a 1px rule landing on a half
            // pixel is smeared across two rows by the SDF and reads as
            // a smudge rather than a line.
            if leaf.isVerticalDivider {
                rect(
                    x: (x + (w - t) / 2).rounded(), y: y,
                    w: t, h: h, color: style.color
                )
            } else {
                rect(
                    x: x, y: (y + (h - t) / 2).rounded(),
                    w: w, h: t, color: style.color
                )
            }
            return
        }

        if leaf.kind == .textField {
            emitTextField(leaf, x: x, y: y, w: w, h: h)
        }
        if leaf.kind == .editor {
            EditorProbe.measure("emit.total") {
                emitEditor(leaf, x: x, y: y, w: w, h: h)
            }
            // Outside the span, so the summary it may print is not counted as
            // part of the frame it is reporting on.
            EditorProbe.endFrame(
                chars: leaf.editing.text.utf8.count,
                rows: leaf.editing.layout.count
            )
        }
        if leaf.kind == .image {
            // A path-backed image resolves here rather than in `body`. Two
            // things fall out of that, both wanted: an image that arrives later
            // needs only a redraw, and — because this runs *after* the cull
            // test — only images the frame actually draws are ever requested,
            // so viewport gating is automatic instead of the app's job.
            var resolved = leaf.image
            if resolved == nil, let path = leaf.imagePath {
                // The cap was worked out in layout pixels; the image is drawn
                // over that many times the scale in device pixels. Decided
                // here rather than in `body` so a window that moves to a
                // screen with another scale re-decodes on its next frame.
                let cap = leaf.imageDecodePixels == 0
                    ? 0
                    : DisplayScale.pixels(
                        Float(leaf.imageDecodePixels), scale: displayScale
                    )
                resolved = ImageStore.imageIfLoaded(
                    path: path,
                    maxPixelSize: cap,
                    into: editor
                )
            }
            guard let img = resolved else {
                if let placeholder = leaf.imagePlaceholder {
                    if leaf.imagePlaceholderRadius > 0 {
                        roundedRect(
                            x: x, y: y, w: w, h: h,
                            color: placeholder, radius: leaf.imagePlaceholderRadius
                        )
                    } else {
                        rect(x: x, y: y, w: w, h: h, color: placeholder)
                    }
                }
                return
            }
            // Least-recently-*drawn*, not least-recently-requested: an image
            // held by a view that is scrolled away should age out, and one
            // being painted every frame must not.
            ImageStore.touch(img)
            let dest = imageDestRect(
                boxX: x, boxY: y, boxW: w, boxH: h,
                srcW: img.pixelWidth, srcH: img.pixelHeight,
                mode: leaf.imageContentMode
            )
            // `.fill` overshoots the box on one axis by design; the overshoot
            // is meant to be cropped, not drawn over the neighbours. A square
            // picture in a square box never shows this, a 16:9 thumbnail does.
            let overflows = dest.w > w + 0.5 || dest.h > h + 0.5
            if overflows { pushClip(x: x, y: y, w: w, h: h) }
            // `.cornerRadius` on an image rounds the picture, cut to the box
            // when `.fill` overshoots it and to the picture's own rect when
            // it does not. Glass on it carries its own outline instead.
            if leaf.cornerRadius > 0, leaf.glass == nil {
                let box = overflows ? (x: x, y: y, w: w, h: h) : dest
                append(kind: .imageClip, x: box.x, y: box.y, w: box.w, h: box.h,
                       color: Color(r: 1, g: 1, b: 1), aux: leaf.cornerRadius)
            }
            withGlass(leaf.glass, cornerRadius: leaf.cornerRadius) {
                self.image(
                    img,
                    x: dest.x, y: dest.y, w: dest.w, h: dest.h,
                    tint: leaf.imageTint
                )
            }
            if overflows { popClip() }
        }
    }

    /// Layout box → dest rect for the bitmap under `contentMode`.
    private func imageDestRect(
        boxX: Float, boxY: Float, boxW: Float, boxH: Float,
        srcW: Float, srcH: Float,
        mode: ImageContentMode
    ) -> (x: Float, y: Float, w: Float, h: Float) {
        guard srcW > 0, srcH > 0, boxW > 0, boxH > 0 else {
            return (boxX, boxY, boxW, boxH)
        }
        switch mode {
        case .stretch:
            return (boxX, boxY, boxW, boxH)
        case .fit:
            let sx = boxW / srcW
            let sy = boxH / srcH
            let s = min(sx, sy)
            let dw = srcW * s
            let dh = srcH * s
            return (boxX + (boxW - dw) * 0.5, boxY + (boxH - dh) * 0.5, dw, dh)
        case .fill:
            let sx = boxW / srcW
            let sy = boxH / srcH
            let s = max(sx, sy)
            let dw = srcW * s
            let dh = srcH * s
            return (boxX + (boxW - dw) * 0.5, boxY + (boxH - dh) * 0.5, dw, dh)
        }
    }
}

extension DrawList {
    /// Draws a toggle as: capsule track, knob, then label.
    ///
    /// The knob position comes from the animation, never from `isOn` directly —
    /// reading the boolean would snap it, which is the whole thing the
    /// animation exists to avoid. `isOn` is only the fallback for a node that
    /// somehow has no animation yet.
    fileprivate func emitToggle(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float
    ) {
        guard let style = leaf.toggleStyle else { return }
        let trackH = style.trackHeight
        // The +4 mirrors the horizontal half of the padding `measureForYoga`
        // added, so the track sits where the box was sized for it.
        let trackX = x + 4
        let trackY = y + (h - trackH) / 2
        let track = leaf.toggleTrack?.current
            ?? style.track(on: leaf.isOn, hovered: false, enabled: leaf.isEnabled)
        roundedRect(
            x: trackX, y: trackY, w: style.trackWidth, h: trackH,
            color: track, radius: trackH / 2
        )

        let t = leaf.toggleKnob?.current ?? (leaf.isOn ? 1 : 0)
        let radius = trackH / 2 - style.knobInset
        // Travel is measured centre-to-centre, so the knob stays inset at both
        // ends regardless of how wide the track is.
        let travel = style.trackWidth - trackH
        circle(
            cx: trackX + trackH / 2 + travel * t,
            cy: trackY + trackH / 2,
            radius: radius,
            color: leaf.toggleKnobColor?.current
                ?? style.knobColor(over: track, enabled: leaf.isEnabled)
        )

        if !leaf.text.isEmpty, let font = leaf.font ?? FontStore.default {
            let lineH = font.lineHeight
            text(
                leaf.text,
                // -4 cancels the pen inset `text(_:)` applies.
                x: trackX + style.trackWidth + style.labelGap - 4,
                y: y + max(0, (h - lineH) / 2),
                w: w, h: lineH, color: leaf.color, font: font
            )
        }
    }

    /// Draws a slider as: inactive track, active track, knob, then readout.
    ///
    /// This is also where the drag geometry is recorded. Deriving it here
    /// rather than in the drag handler is what keeps the knob under the
    /// pointer: the numbers that convert a click back to a value are, by
    /// construction, the same ones that drew the track.
    fileprivate func emitSlider(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float
    ) {
        guard let style = leaf.sliderStyle else { return }
        let readoutW = leaf.text.isEmpty ? 0 : style.valueGap + style.valueWidth
        let knobR = style.knobRadius
        // The +4/-8 mirror the padding `measureForYoga` added.
        let trackX = x + 4
        let trackW = max(0, w - 8 - readoutW)
        let cy = y + h / 2

        // The knob's centre never reaches the track ends, so travel is shorter
        // than the track by one diameter.
        leaf.sliderInset = 4 + knobR
        leaf.sliderTravel = max(0, trackW - knobR * 2)

        let enabled = leaf.isEnabled
        let thickness = style.trackThickness
        roundedRect(
            x: trackX, y: cy - thickness / 2, w: trackW, h: thickness,
            color: enabled ? style.inactiveTrack : style.disabledTrack,
            radius: thickness / 2
        )

        let cx = trackX + knobR + leaf.sliderTravel * leaf.sliderFraction
        let filled = cx - trackX
        if filled > 0, enabled {
            roundedRect(
                x: trackX, y: cy - thickness / 2, w: filled, h: thickness,
                color: style.activeTrack, radius: thickness / 2
            )
        }

        let radius = knobR * (leaf.sliderKnobScale?.current ?? 1)
        if let ring = style.knobRing, enabled {
            circle(cx: cx, cy: cy, radius: radius, color: ring)
            circle(cx: cx, cy: cy, radius: max(0, radius - style.knobRingWidth),
                   color: style.knob)
        } else {
            circle(cx: cx, cy: cy, radius: radius,
                   color: enabled ? style.knob : style.disabledKnob)
        }

        if !leaf.text.isEmpty, let font = leaf.font ?? FontStore.default {
            text(
                leaf.text,
                // -4 cancels the pen inset `text(_:)` applies.
                x: trackX + trackW + style.valueGap - 4,
                y: cy - font.lineHeight / 2,
                w: style.valueWidth, h: font.lineHeight,
                color: leaf.color, font: font
            )
        }
    }

    /// Focus chrome for a text field. The pipeline cannot stroke a rounded
    /// rect, so `.rounded` draws an outer plate in the ring colour and punches
    /// the field fill back on top — the same approach overlay borders use.
    fileprivate func emitFocusRing(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float
    ) {
        let theme = leaf.theme
        emitFieldEdge(
            leaf, x: x, y: y, w: w, h: h,
            style: leaf.focusRingStyle ?? theme.focusRingStyle,
            width: max(0.5, leaf.focusRingWidth ?? theme.focusRingWidth),
            color: leaf.focusRingColor ?? theme.focusRingColor ?? theme.accent
        )
    }

    /// A field's edge at rest: one pixel of `theme.border`, where the focus
    /// ring goes when it is focused. Without it a field is only its fill, and
    /// in `Theme.dark` that fill (`inset`) is within a hundredth of
    /// `background` — a field on the window's own surface could not be seen
    /// until it was clicked. `Theme.restingOutline` turns it off for a whole
    /// theme and `TextField(restingOutline:)` for one field; a field that
    /// turned its ring off is taken to want no chrome, unless it says so.
    fileprivate func emitRestingEdge(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float
    ) {
        let theme = leaf.theme
        let ring = leaf.focusRingStyle ?? theme.focusRingStyle
        guard leaf.restingOutline ?? (theme.restingOutline && ring != .none) else { return }
        // The edge is a plate with the fill punched back over it, so a fill
        // that can be seen through would show the whole plate. Such a field
        // is drawn by whatever it sits on, and has no edge of its own.
        guard (leaf.fillColor ?? theme.inset).a >= 1 else { return }
        // The ring's shape, so focusing changes the colour and not the
        // outline; a field with no ring that asked for an edge gets a rounded one.
        emitFieldEdge(
            leaf, x: x, y: y, w: w, h: h,
            style: ring == .none ? .rounded : ring, width: 1, color: theme.border
        )
    }

    fileprivate func emitFieldEdge(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float,
        style: FocusRingStyle, width bw: Float, color: Color
    ) {
        let theme = leaf.theme
        let fill = leaf.fillColor ?? theme.inset
        let radius = leaf.cornerRadius

        switch style {
        case .none:
            return
        case .underline:
            // Historical look: accent bars on the top and bottom edges only.
            rect(x: x, y: y, w: w, h: bw, color: color)
            rect(x: x, y: y + h - bw, w: w, h: bw, color: color)
        case .rectangle:
            rect(x: x, y: y, w: w, h: bw, color: color)
            rect(x: x, y: y + h - bw, w: w, h: bw, color: color)
            rect(x: x, y: y, w: bw, h: h, color: color)
            rect(x: x + w - bw, y: y, w: bw, h: h, color: color)
        case .rounded:
            if radius > 0 {
                roundedRect(x: x, y: y, w: w, h: h, color: color, radius: radius)
                let innerR = max(0, radius - bw)
                let iw = max(0, w - bw * 2)
                let ih = max(0, h - bw * 2)
                if iw > 0, ih > 0 {
                    roundedRect(
                        x: x + bw, y: y + bw, w: iw, h: ih,
                        color: fill, radius: innerR
                    )
                }
            } else {
                // Degenerate to a hard rectangle when the field is square.
                rect(x: x, y: y, w: w, h: bw, color: color)
                rect(x: x, y: y + h - bw, w: w, h: bw, color: color)
                rect(x: x, y: y, w: bw, h: h, color: color)
                rect(x: x + w - bw, y: y, w: bw, h: h, color: color)
            }
        }
    }

    /// Draws a field as: selection, then glyphs, then caret.
    ///
    /// That order is the whole point of the unified pipeline — under the old
    /// three-renderer split the caret was geometry and text always drew last,
    /// so a caret could never appear over its own glyphs.
    fileprivate func emitTextField(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float
    ) {
        guard let font = leaf.font ?? FontStore.default else { return }
        let inset = leaf.textInset
        let lineH = font.lineHeight
        let focused = FocusManager.isFocused(leaf.id)
        let state = leaf.editing
        let theme = leaf.theme

        if focused {
            emitFocusRing(leaf, x: x, y: y, w: w, h: h)
        } else {
            emitRestingEdge(leaf, x: x, y: y, w: w, h: h)
        }

        // Single-line is centred in its box, and stays centred in a box
        // shorter than the line: the overflow is cut evenly off the top and
        // bottom by the clip below, which is where a line's empty leading is.
        // Pinned at the top instead, a short box cut the descenders and kept
        // the space above the caps. Multi-line starts at the top inset.
        let firstTop = leaf.isMultiline ? y + inset : y + (h - lineH) / 2

        // Across, as well as down: a row that fits vertically can still run
        // past the right edge — a long path in an address bar narrowed by a
        // split drew straight over the button beside it.
        //
        // Across, the clip is the text area, not the box: a row slid left
        // has a selection starting before the visible part, and clipped at
        // the box it filled the padding and painted over the focus ring and
        // the rounded corner. The caret's width is let through on the right,
        // where the caret sits at the end of a row slid as far as it goes.
        //
        // The placeholder is under it too. It used to be drawn outside, and
        // as the only part of a field not held to the rows' rule below it was
        // what still showed in a box too short for a line — the typed text
        // and the caret were skipped, and the field looked like it was not
        // taking input.
        let clipLeft = x + min(inset, w / 2)
        // The slack is the snapped caret's (`caret(x:y:h:theme:)`): its width
        // rounded, and the half pixel its x may round by.
        let caretSlack = max(1, theme.caretWidth.rounded()) + 1
        let clipRight = x + min(w, max(w - inset + caretSlack, w / 2))
        pushClip(x: clipLeft, y: y, w: max(0, clipRight - clipLeft), h: h)
        defer { popClip() }

        if state.text.isEmpty {
            if !leaf.placeholder.isEmpty {
                text(
                    leaf.placeholder, x: x + inset - 4, y: firstTop,
                    w: w, h: lineH, color: theme.textMuted, font: font
                )
            }
            if focused {
                caret(x: x + inset, y: firstTop, h: lineH, theme: theme)
            }
            return
        }

        // A row wider than the box slides under it rather than running out of
        // it, and only the caret moves it: `followCaret` after a key, the drag
        // of a selection. No wheel — a field is not a scroll container, and
        // inside a list the wheel belongs to the list. Unfocused, the field
        // shows its start, which is the part of a path or a name that says
        // what it is; the next click lands on what that drew.
        leaf.textViewportWidth = max(0, w - inset * 2)
        if focused {
            // Only shrinks it: a path made shorter under the caret pulls the
            // row back rather than drawing blank space after its end.
            leaf.scrollX = min(leaf.scrollX, leaf.maxScrollX(font: font))
        } else {
            leaf.scrollX = 0
        }
        let textX = x + inset - leaf.scrollX

        let rows = state.layout.rows
        let selection = state.hasSelection ? state.selectedRange : nil
        let caretRow = state.layout.rowIndex(
            ofOffset: state.offset(of: state.focus), affinity: state.affinity
        )

        // Laid out before anything is drawn: a row's share of the rounded
        // selection depends on the rows either side (`selectionSlice`), and
        // the draw below reaches a row before the next. A field is a handful
        // of rows, so each is shaped once and kept rather than walked twice.
        var lines: [(top: Float, start: String.Index, text: String, run: ShapedRun,
                     selection: (lo: Float, hi: Float)?)] = []
        for (row, rowRange) in rows.enumerated() {
            let lineTop = firstTop + Float(row) * lineH
            // Same rule as the editor for several rows: draw only rows that
            // fully fit, so a shrunk box shows whole lines. A single-line
            // field has one row and always draws it, cut by the clip — a row
            // held to the rule there vanished whole, with the caret, in a box
            // a few points shorter than the line.
            if leaf.isMultiline, lineTop + lineH > y + h { break }

            let lineStart = state.index(atOffset: rowRange.lowerBound)
            let lineEnd = state.index(atOffset: rowRange.upperBound)
            let lineText = String(state.text[lineStart..<lineEnd])
            let run = font.shapedRun(lineText)

            // Selection is a range over the whole buffer; clip it to this line
            // so each row draws only its own share.
            var span: (lo: Float, hi: Float)?
            if let sel = selection, sel.lowerBound < lineEnd, sel.upperBound > lineStart {
                let from = max(sel.lowerBound, lineStart)
                let to = min(sel.upperBound, lineEnd)
                let x0 = run.caretX(for: localIndex(in: lineText, matching: from, lineStart: lineStart, state: state))
                let x1 = run.caretX(for: localIndex(in: lineText, matching: to, lineStart: lineStart, state: state))
                // A selection crossing a newline should show the break, so an
                // empty tail still paints a sliver.
                let spansNewline = sel.upperBound > lineEnd
                span = (textX + x0, textX + x0 + max(spansNewline ? 6 : 1, x1 - x0))
            }
            lines.append((lineTop, lineStart, lineText, run, span))
        }

        for (row, line) in lines.enumerated() {
            let lineTop = line.top, lineStart = line.start
            let lineText = line.text, run = line.run

            if let span = line.selection {
                emitSelectionSlice(
                    top: lineTop, height: lineH, span: span,
                    above: row > 0 ? lines[row - 1].selection : nil,
                    below: row + 1 < lines.count ? lines[row + 1].selection : nil,
                    color: leaf.selectionColor(focused: focused)
                )
            }

            if !lineText.isEmpty {
                text(
                    lineText, x: textX - 4, y: lineTop,
                    w: w + leaf.scrollX, h: lineH, color: leaf.color, font: font
                )
            }

            if focused, !state.hasSelection, row == caretRow {
                let local = localIndex(
                    in: lineText, matching: state.focus, lineStart: lineStart, state: state
                )
                caret(x: textX + run.caretX(for: local), y: lineTop, h: lineH, theme: theme)
            }
        }
    }

    /// The caret, on whole pixels.
    ///
    /// It stands at a glyph advance, which is fractional, and the theme's
    /// width is 1.5: drawn where it fell, an edge between pixels is
    /// antialiased across two columns, so the caret was crisp at one offset
    /// and a soft double-width bar at the next — thicker and thinner by turns
    /// as the user typed. Snapped, it is the same bar wherever it stands, at
    /// least one pixel wide.
    ///
    /// Blinked by the renderer, not by re-emitting: drawn on every frame the
    /// field is focused, and the renderer hides it for the second half of each
    /// period. Where it stands is part of its generation, so moving it — an
    /// edit, an arrow key, a click — restarts the blink shown, not only the
    /// edits that call `CaretBlink.noteEdit`.
    fileprivate func caret(x: Float, y: Float, h: Float, theme: Theme) {
        let x = x.rounded()
        blinkingRect(
            x: x, y: y, w: max(1, theme.caretWidth.rounded()), h: h,
            color: theme.textPrimary,
            generation: CaretBlink.generation(x: x, y: y), period: CaretBlink.period
        )
    }

    /// Buffer index → index into a single line's own string, which is what
    /// `ShapedRun` (shaped per line) expects.
    fileprivate func localIndex(
        in lineText: String, matching index: String.Index,
        lineStart: String.Index, state: TextEditingState
    ) -> String.Index {
        let column = state.text.distance(from: lineStart, to: index)
        let clamped = max(0, min(column, lineText.count))
        return lineText.index(lineText.startIndex, offsetBy: clamped)
    }
}

extension DrawList {
    /// Draw order per row: current-line wash, search matches, selection,
    /// syntax-coloured text, caret. Backgrounds before glyphs, caret after —
    /// the ordering the unified pipeline made expressible.
    fileprivate func emitEditor(
        _ leaf: LeafNode, x: Float, y: Float, w: Float, h: Float
    ) {
        leaf.lineActionHits.removeAll(keepingCapacity: true)
        let hintAnchor = leaf.lineEndHint?.anchor
        hintAnchor?.frame = nil
        hintAnchor?.localFrame = nil
        hintAnchor?.line = nil
        guard let font = leaf.font ?? FontStore.default else { return }
        let style = leaf.codeStyle ?? CodeStyle()
        let inset = leaf.textInset
        let lineH = font.lineHeight
        let focused = FocusManager.isFocused(leaf.id)

        // Re-wrap against the box Yoga actually granted, before anything reads
        // the rows.
        //
        // The measure callback also does this, and for an editor that sizes
        // itself that is where it happens. But Yoga skips the measure function
        // entirely when a node's width *and* height are both definite, which is
        // every editor filling a flex box — `EditorView(...).flexGrow(1)` in a
        // stretched column, which is what an app that is mostly editor looks
        // like. Such an editor never measured again after its first pass, so
        // toggling `wraps` on it changed the flag and nothing else.
        //
        // Cheap when nothing moved: `refreshVisualRows` compares the width and
        // the buffer and returns. The width it is given here is the border box,
        // which is what the measure pass is handed too, so the two agree and
        // neither invalidates the other's work.
        leaf.refreshVisualRows(availableWidth: w)
        // Copied *after* the re-wrap. `TextEditingState` is a value, and a copy
        // taken first kept the rows of the previous width: on every frame of
        // a window drag the text was drawn from the old table at the scroll
        // offset computed for the new one, while the gutter — which reads the
        // leaf's own tables — drew the new. Line numbers held still and the
        // text flicked to the wrong place, until the drag stopped and a frame
        // with no width change drew the two from the same table again.
        let state = leaf.editing
        let rows = state.layout.rows
        // Keyed by logical line, which is what a lexer threads state through
        // and is no longer the same as `row` — see `EditorView(wraps:)`. The
        // draw loop maps one to the other through `leaf.logicalLine(ofRow:)`
        // and clips each row's spans to its own slice of the line.
        //
        // Gated on isStateful so the common rule-list (or no-highlighter)
        // case never pays for `state.lines` — a fresh O(length) split — on
        // every single emit. The cache itself no-ops for that case anyway;
        // this is what stops it from even trying every frame.
        if let highlighter = leaf.highlighter, highlighter.isStateful {
            EditorProbe.measure("emit.highlight") {
                leaf.highlightCache.update(state: state, with: highlighter)
            }
        }

        // Yoga may have shrunk the box below the measured height; the clamp
        // and the row window must use what was granted, not what was asked.
        leaf.viewportHeight = h
        leaf.viewportWidth = w
        leaf.textViewportWidth = max(0, w - leaf.gutterWidth - inset * 2)
        leaf.scrollLink?.applyPendingReveal(leaf, font: font)

        // A scroll offset outlives what justified it. The buffer can be
        // replaced by a shorter one (an editor bound to whichever document is
        // in front), the box can be dragged smaller, and either leaves the
        // editor scrolled past its own content — drawing nothing, which reads
        // as an empty file rather than as a stale offset. Every handler that
        // *sets* a scroll offset already clamps it; this is for the changes
        // that arrive without one.
        leaf.clampScroll(font: font)

        let textX = x + leaf.gutterWidth + inset - leaf.scrollX
        let visibleText = (x + leaf.gutterWidth)...max(x + leaf.gutterWidth, x + w)

        // Both cached on `leaf` against the exact `focus`/`affinity` they
        // were computed from — see `LeafNode.focusOffset()`/`focusRow()`.
        // `offset(of:)` walks the buffer from its start and `rowIndex` scans
        // every row; without this, a caret that hasn't moved still paid
        // both on every redraw a blink caused, indefinitely, for as long as
        // the editor stayed focused.
        let (caretOffset, caretRow) = leaf.displayCaretPosition()
        let hintLine = leaf.lineEndHint.map { _ in leaf.logicalLine(ofRow: caretRow) }
        let hintRow = hintLine.map { line in
            line + 1 < leaf.logicalLineCount ? leaf.firstRow(ofLine: line + 1) - 1 : rows.count - 1
        }
        let activeLine = style.activeGutterText.map { _ in leaf.logicalLine(ofRow: caretRow) }
        let selection = state.hasSelection ? state.selectedRange : nil
        // Once per emit rather than once per row a selection happens to span,
        // and cached per end on the leaf: a drag moves one end and leaves the
        // other alone, so only the moving end is ever recomputed — and from
        // the offset anchor, not from the buffer's start. See
        // `LeafNode.selectionOffsets`.
        let selectionOffsets = leaf.selectionOffsets(selection)
        let selFromOffset = selectionOffsets?.from
        let selToOffset = selectionOffsets?.to

        // Only rows intersecting the viewport are emitted: a long buffer costs
        // a screenful of quads, not a file's worth.
        let firstRow = max(0, leaf.row(atScreenY: 0, lineHeight: lineH))
        let lastRow = min(rows.count - 1, leaf.row(atScreenY: h, lineHeight: lineH) + 1)
        guard firstRow <= lastRow else { return }

        // Rows are placed from the first one drawn, not from the top of the
        // document. `Float(row) * lineH` is a document coordinate, and past
        // 2^23 — row ~365k at 23 px — a Float holds only whole pixels, so each
        // row rounded on its own and the gaps came out 22, 23, 22 px. The one
        // large difference is taken in Double; what is added to it per row is
        // a screenful at most.
        // Blank rows (`lineGaps`) put a row at its slot rather than its
        // index; with none the two are the same and this is the old sum.
        let gaps = leaf.rowGaps
        let folds = leaf.rowFolds
        let firstTop = y + inset + leaf.screenY(ofRow: firstRow, lineHeight: lineH)
        let firstSlot = leaf.displaySlot(ofRow: firstRow)
        @inline(__always) func rowTopOf(_ row: Int) -> Float {
            (gaps.isEmpty && folds.isEmpty)
                ? firstTop + Float(row - firstRow) * lineH
                : firstTop + Float(leaf.displaySlot(ofRow: row) - firstSlot) * lineH
        }

        // Where the zone's gap is, for `.editorZone` to put its view: the
        // gap's rows above the anchor line, less the hint row that sits
        // nearest the line. Every frame, scrolled out of view or not — the
        // zone node clips, and a stale answer is a box left behind.
        if let anchor = leaf.zoneAnchor {
            anchor.lineHeight = lineH
            let line = anchor.line
            let row = line >= leaf.logicalLineCount ? rows.count : leaf.firstRow(ofLine: line)
            let count = gaps.count(aboveRow: row)
            let hint = row < rows.count ? leaf.hintRowCount(above: row) : 0
            if count > hint {
                let bottom = rowTopOf(row) - Float(hint) * lineH
                let height = Float(count - hint) * lineH
                let left = leaf.gutterWidth
                anchor.frame = CGRect(x: CGFloat(left), y: CGFloat(bottom - height - y),
                                      width: CGFloat(max(0, w - left)), height: CGFloat(height))
            } else {
                anchor.frame = nil
            }
        }

        // Pass 1 — chrome that must not scroll horizontally. The gutter stays
        // pinned while text moves under it, which is the whole reason this is
        // two clip regions instead of one.
        pushClip(x: x, y: y, w: w, h: h)
        if leaf.showsGutter, leaf.gutterWidth > 0 {
            rect(x: x, y: y, w: leaf.gutterWidth, h: h, color: style.gutterBackground)
        }
        if !gaps.isEmpty {
            emitRowGaps(
                gaps, leaf: leaf, rows: firstRow...(lastRow + 1), rowTop: rowTopOf, lineH: lineH,
                style: style, x: x + leaf.gutterWidth, y: y, w: max(0, w - leaf.gutterWidth), h: h
            )
        }
        let marks = leaf.lineMarks
        // A column for the marks' signs (a diff's `+`), between the numbers
        // and the bar, so every number moves over by the same amount.
        let signW: Float = marks.contains { $0.sign != nil } ? font.shapedRun("+").width + 2 : 0
        // Where the bar and the notch sit: the gutter's inner edge, clear of
        // the right-aligned numbers, or the box's own edge with no gutter.
        let barX = leaf.showsGutter && leaf.gutterWidth > 0 ? x + leaf.gutterWidth - 6 : x
        var chromeRow = firstRow
        while chromeRow <= lastRow {
            if !folds.isEmpty, let fold = folds.fold(containing: chromeRow) {
                chromeRow = fold.upperBound
                continue
            }
            let row = chromeRow
            chromeRow += 1
            let rowTop = rowTopOf(row)
            var filled = false
            if !marks.isEmpty {
                let logical = leaf.logicalLine(ofRow: row)
                if let mark = Self.lineMark(covering: logical, in: marks) {
                    if let fill = mark.fill {
                        rect(
                            x: x + leaf.gutterWidth, y: rowTop,
                            w: max(0, w - leaf.gutterWidth), h: lineH, color: fill
                        )
                        filled = true
                    }
                    if let bar = mark.bar {
                        rect(x: barX, y: rowTop, w: 3, h: lineH, color: bar)
                    }
                }
                // Removed lines have no row of their own, so they are a notch
                // on the boundary they were taken from: the top of the line
                // that now follows, or the bottom of the last line.
                if leaf.isLineStart(ofRow: row) {
                    for gap in Self.removals(at: logical, in: marks) {
                        rect(x: barX - 3, y: rowTop - 2, w: 9, h: 4, color: gap)
                    }
                }
                if row == rows.count - 1 {
                    for gap in Self.removals(at: leaf.logicalLineCount, in: marks) {
                        rect(x: barX - 3, y: rowTop + lineH - 2, w: 9, h: 4, color: gap)
                    }
                }
            }
            if !filled, row == caretRow, activeLine != nil || (focused && selection == nil) {
                let gutter = activeLine == nil ? leaf.gutterWidth : 0
                rect(
                    x: x + gutter, y: rowTop,
                    w: w - gutter, h: lineH, color: style.currentLine
                )
            }
            if !leaf.lineActions.isEmpty, leaf.isLineStart(ofRow: row),
               let action = leaf.lineActions[leaf.logicalLine(ofRow: row)]?.first(where: \.gutterPlay) {
                let center = rowTop + lineH / 2
                let tint = Color(r: 0.22, g: 0.68, b: 0.38)
                polyline([(x + 5, center - 6), (x + 15, center), (x + 5, center + 6), (x + 5, center - 6)], color: tint)
                leaf.lineActionHits.append((CGRect(x: 0, y: CGFloat(rowTop - y), width: CGFloat(leaf.actionGutterWidth), height: CGFloat(lineH)), action))
            }
            if leaf.showsGutter, leaf.gutterWidth > 0 {
                // Numbers count logical lines, and only the row a line starts
                // on carries one. While wrapping, numbering every row would
                // number the wraps — the file would claim more lines than it
                // has, and every number below the fold would be wrong.
                if leaf.isLineStart(ofRow: row) {
                    // Right-aligned so numbers stay in a column as they widen.
                    let logicalLine = leaf.logicalLine(ofRow: row)
                    let label = String(logicalLine + 1)
                    let isActive = logicalLine == activeLine
                    let labelFont = isActive ? style.activeGutterFont ?? font : font
                    let labelW = labelFont.shapedRun(label).width
                    text(
                        label, x: x + leaf.gutterWidth - inset - labelW - 4 - signW,
                        y: rowTop + (lineH - labelFont.lineHeight) / 2,
                        w: leaf.gutterWidth, h: lineH,
                        color: isActive ? style.activeGutterText ?? style.gutterText : style.gutterText,
                        font: labelFont
                    )
                    if !marks.isEmpty, let mark = Self.lineMark(covering: logicalLine, in: marks),
                       let sign = mark.sign
                    {
                        text(
                            sign, x: x + leaf.gutterWidth - inset - 3 - signW,
                            y: rowTop + (lineH - font.lineHeight) / 2, w: signW + 4, h: lineH,
                            color: mark.bar ?? style.gutterText, font: font
                        )
                    }
                }
                if !leaf.decorations.isEmpty {
                    let rowRange = rows[row]
                    // Worst severity wins the gutter glyph when a row has more
                    // than one — matches how IDEs collapse multiple markers.
                    if let deco = leaf.decorations
                        .filter({ $0.range.overlaps(rowRange) })
                        .min(by: { $0.severity.rank < $1.severity.rank })
                    {
                        text(
                            deco.resolvedGutterIcon, x: x + leaf.actionGutterWidth + 2, y: rowTop,
                            w: inset * 2, h: lineH,
                            color: deco.resolvedColor, font: font
                        )
                    }
                }
            }
        }
        popClip()

        // Pass 2 — everything that scrolls, clipped to the text area so a
        // horizontally scrolled line cannot draw over the gutter.
        pushClip(
            x: x + leaf.gutterWidth, y: y,
            w: max(0, w - leaf.gutterWidth), h: h
        )
        if state.text.isEmpty, let placeholder = style.placeholder {
            text(placeholder, x: textX - 4, y: firstTop,
                 w: leaf.textViewportWidth, h: lineH, color: leaf.theme.textMuted, font: font)
        }

        // A running cursor, advanced by *relative* offset row to row, instead
        // of `state.index(atOffset:)` per row: that walks from the start of
        // the whole buffer every single call, so on a large file scrolled
        // any distance in, converting each visible row's bounds independently
        // cost the distance scrolled once *per row* — the difference between
        // one ~200ms stall and a few dozen microseconds, every redraw
        // (including just a blinking caret) for as long as the editor stayed
        // focused. Paying that walk once, to reach the first visible row,
        // and advancing by each row's own length from there, is the standard
        // fix for sequential `String.Index` access.
        // Anchored (`LeafNode.textIndex(atOffset:)` carries the last index it
        // resolved), so this is cheap while scrolling and expensive on the
        // first frame after a jump. Watching it is how the anchor is known to
        // still be doing its job.
        // Spans of the logical line the loop is currently inside. Its rows are
        // consecutive, so one slot is enough — and without it a line wrapped
        // into twelve rows would be re-highlighted twelve times per frame.
        var spanLine = -1
        var spanCache: [HighlightSpan] = []

        // A highlight source's layer for the logical lines on screen, asked
        // for once per emit. Where it has a line, that is the line's base and
        // the highlighter is not consulted; where it has none — the first
        // parse of a large file, a frame after a jump — the highlighter
        // stands in. See `HighlightLayer.spans(forLine:)` for a layer that is
        // a revision or two behind the buffer.
        let sourceLayer: HighlightLayer? = leaf.highlightSource.flatMap { source in
            EditorProbe.measure("emit.highlightSource") {
                source.highlights(
                    for: state,
                    lines: leaf.logicalLine(ofRow: firstRow)..<(leaf.logicalLine(ofRow: lastRow) + 1)
                )
            }
        }
        let logicalLineCount = sourceLayer == nil ? 0 : leaf.logicalLineCount

        var cursor = EditorProbe.measure(
            "emit.rowWindow", at: rows[firstRow].lowerBound
        ) {
            leaf.textIndex(atOffset: rows[firstRow].lowerBound)
        }
        var cursorOffset = rows[firstRow].lowerBound
        var popupAnchors = EditorPopupAnchors(
            hover: leaf.hoverCard?.anchor.lowerBound, completion: leaf.completion?.anchor
        )

        // The selection's horizontal extent on each row it touches, a row
        // either side of the window included: a row's slice of the rounded
        // outline depends on its neighbours (see `selectionSlice`), and the
        // loop below draws a row before it has seen the next one. Only the
        // selected rows are walked, and the shaping is the font's cache hit
        // when the loop asks for the same lines again.
        let caretLogicalLine = leaf.logicalLine(ofRow: caretRow)
        let hasProjection = leaf.projectionSource != nil

        var selectionSpans: [Int: (lo: Float, hi: Float)] = [:]
        var blockLine: Int?
        var blockSlice: VimEditing.Block.Slice?
        let block = leaf.vim?.block
        if block == nil, selection != nil, let selFromOffset, let selToOffset {
            let low = max(0, firstRow - 1), high = min(rows.count - 1, lastRow + 1)
            var row = low
            while row <= high, rows[row].upperBound <= selFromOffset { row += 1 }
            if row <= high, rows[row].lowerBound < selToOffset {
                var index = leaf.textIndex(atOffset: rows[row].lowerBound)
                var indexOffset = rows[row].lowerBound
                while row <= high, rows[row].lowerBound < selToOffset {
                    let range = rows[row]
                    if range.lowerBound > indexOffset {
                        index = state.text.index(index, offsetBy: range.lowerBound - indexOffset)
                    }
                    let end = state.text.index(index, offsetBy: range.upperBound - range.lowerBound)
                    let lineText = String(state.text[index..<end])
                    index = end
                    indexOffset = range.upperBound
                    let proj = hasProjection
                        ? leaf.rowProjection(forRow: row, lineText: lineText, caretLogicalLine: caretLogicalLine)
                        : nil
                    let shaped = proj?.displayText ?? lineText
                    let run = font.shapedRun(shaped)
                    func columnX(_ column: Int) -> Float {
                        let dcol = proj?.displayColumn(forBufferColumn: column) ?? column
                        let clamped = max(0, min(dcol, shaped.count))
                        return run.caretX(for: shaped.index(shaped.startIndex, offsetBy: clamped))
                    }
                    let a = columnX(max(selFromOffset, range.lowerBound) - range.lowerBound)
                    let b = columnX(min(selToOffset, range.upperBound) - range.lowerBound)
                    // A selection crossing a newline should show the break,
                    // so an empty line inside one is still visibly selected.
                    let spansNewline = selToOffset > range.upperBound
                    selectionSpans[row] = (textX + a, textX + a + max(spansNewline ? 6 : 1, b - a))
                    row += 1
                }
            }
        }

        // A Vim prompt's matches, or its substitution, for the buffer as it
        // is: a preview from another revision describes text that moved.
        // Or, with no prompt open, the last search while it stays highlighted —
        // searched only over the logical lines on screen.
        let shownLines = leaf.logicalLineRange(ofRow: firstRow).lowerBound
            ..< leaf.logicalLineRange(ofRow: lastRow).upperBound
        let vimPreview = (leaf.vim?.preview ?? leaf.vim?.searchHighlight(in: state, lines: shownLines))
            .flatMap { $0.revision == state.revision ? $0 : nil }
        // How wide a previewed line break is drawn: one column.
        let breakWidth = vimPreview == nil ? 0 : font.shapedRun(" ").width

        var drawRow = firstRow
        while drawRow <= lastRow {
            if !folds.isEmpty, let fold = folds.fold(containing: drawRow) {
                drawRow = fold.upperBound
                continue
            }
            let row = drawRow
            drawRow += 1
            let range = rows[row]
            let rowTop = rowTopOf(row)

            if range.lowerBound > cursorOffset {
                cursor = state.text.index(cursor, offsetBy: range.lowerBound - cursorOffset)
            }
            let lo = cursor
            let hi = state.text.index(lo, offsetBy: range.upperBound - range.lowerBound)
            cursor = hi
            cursorOffset = range.upperBound

            let lineText = String(state.text[lo..<hi])

            var lineSpans: [HighlightSpan]
            var logicalForRow = row
            var logicalSpansForRow: [HighlightSpan] = []
            // A highlighter with no rules and no lexer has nothing to say, and
            // asking it costs the line: while wrapping, that is an index walk
            // and a copy per visible logical line, every frame, for an empty
            // array. `EditorView` installs one unconditionally, so a plain-text
            // document takes this branch.
            if let highlighter = leaf.highlighter, !highlighter.isEmpty {
                if !leaf.wraps {
                    // Row is line: nothing to translate either way.
                    lineSpans = sourceLayer?.spans(
                        forLine: row, revision: state.revision, lineCount: logicalLineCount,
                        text: { lineText[...] }
                    ) ?? (highlighter.isStateful
                        ? leaf.highlightCache.spans(atRow: row)
                        : highlighter.spans(in: lineText))
                    if let semantic = leaf.semanticHighlights {
                        lineSpans = semantic.overlay(lineSpans, line: row)
                    }
                    logicalSpansForRow = lineSpans
                } else {
                    let logical = leaf.logicalLine(ofRow: row)
                    logicalForRow = logical
                    if logical != spanLine {
                        spanLine = logical
                        if let spans = sourceLayer?.spans(
                            forLine: logical, revision: state.revision, lineCount: logicalLineCount,
                            text: {
                                let extent = leaf.logicalLineRange(ofRow: row)
                                let start = leaf.textIndex(atOffset: extent.lowerBound)
                                return state.text[start..<state.text.index(
                                    start, offsetBy: extent.upperBound - extent.lowerBound
                                )]
                            }
                        ) {
                            spanCache = spans
                        } else if highlighter.isStateful {
                            spanCache = leaf.highlightCache.spans(atRow: logical)
                        } else {
                            let extent = leaf.logicalLineRange(ofRow: row)
                            let start = leaf.textIndex(atOffset: extent.lowerBound)
                            let end = state.text.index(
                                start, offsetBy: extent.upperBound - extent.lowerBound
                            )
                            spanCache = highlighter.spans(in: String(state.text[start..<end]))
                        }
                        if let semantic = leaf.semanticHighlights {
                            spanCache = semantic.overlay(spanCache, line: logical)
                        }
                    }
                    logicalSpansForRow = spanCache
                    let column = leaf.columnStart(ofRow: row)
                    lineSpans = spanCache.clipped(to: column..<(column + lineText.count))
                }
            } else {
                lineSpans = []
            }

            // A previewed substitution draws each replacement after the text
            // it replaces, so the row is shaped with them in: `shownText`.
            // Every column below is still the buffer's, and `shown(_:)` says
            // where it landed — after any replacement inserted at or before
            // it, so the next token moves aside instead of being covered.
            // A row that ends at a line break, rather than where the line
            // wraps: a match taking the break (`\n`) shows it as one more
            // column after the text, or a blank line's would show nothing.
            let endsAtBreak = row + 1 < rows.count && rows[row + 1].lowerBound > range.upperBound
            let previewHits = vimPreview.map {
                Self.previewMatches(overlapping: range, in: $0.matches, endsAtBreak: endsAtBreak)
            } ?? 0..<0
            func takesBreak(_ match: Range<Int>) -> Bool {
                endsAtBreak && match.lowerBound <= range.upperBound && match.upperBound > range.upperBound
            }
            var insertions: [(column: Int, text: String)] = []
            if let replacements = vimPreview?.replacements {
                for i in previewHits {
                    let end = vimPreview!.matches[i].upperBound
                    if end > range.lowerBound || (end == range.lowerBound && vimPreview!.matches[i].isEmpty),
                       end <= range.upperBound, !replacements[i].isEmpty {
                        // A line break the replacement makes is drawn as ⏎,
                        // one column, so the row stays one row.
                        insertions.append((end - range.lowerBound,
                                           String(replacements[i].map { $0.isNewline ? "⏎" : $0 })))
                    }
                }
            }
            let rowProj: RowProjection? = (insertions.isEmpty && hasProjection)
                ? leaf.rowProjection(
                    forRow: row,
                    lineText: lineText,
                    logicalLine: logicalForRow,
                    logicalSpans: logicalSpansForRow,
                    caretLogicalLine: caretLogicalLine
                )
                : nil
            func shown(_ column: Int, before: Bool = false) -> Int {
                if let rowProj, !rowProj.isIdentity {
                    return rowProj.displayColumn(forBufferColumn: column, beforeInsertions: before)
                }
                var c = column
                for insertion in insertions where before ? insertion.column < column : insertion.column <= column {
                    c += insertion.text.count
                }
                return c
            }
            var shownText = rowProj?.displayText ?? lineText
            if !insertions.isEmpty {
                shownText = ""
                var at = lineText.startIndex, column = 0
                for insertion in insertions {
                    let to = lineText.index(at, offsetBy: insertion.column - column)
                    shownText += lineText[at..<to]
                    shownText += insertion.text
                    at = to
                    column = insertion.column
                }
                shownText += lineText[at...]
            }
            let run = font.shapedRun(shownText)
            if !leaf.lineActions.isEmpty, leaf.isLineStart(ofRow: row),
               let actions = leaf.lineActions[leaf.logicalLine(ofRow: row)] {
                let indent = lineText.prefix { $0 == " " || $0 == "\t" }
                var hintX = textX + font.shapedRun(String(indent)).width - 4
                let hintY = rowTop - lineH
                for action in actions where !action.hint.isEmpty {
                    let width = font.shapedRun(action.hint).width + 8
                    text(action.hint, x: hintX, y: hintY, w: width, h: lineH,
                         color: style.gutterText, font: font)
                    let left = max(x + leaf.gutterWidth, hintX)
                    let right = min(x + w, hintX + width)
                    if right > left {
                        leaf.lineActionHits.append((CGRect(x: CGFloat(left - x), y: CGFloat(hintY - y),
                                                         width: CGFloat(right - left), height: CGFloat(lineH)), action))
                    }
                    hintX += width + inset
                }
            }

            // One pass over the row for every column question below: each
            // used to walk the line from its start (see `ShapedRun.Columns`).
            let columns = run.columns()
            let lineCount = lineText.count
            func shownX(_ column: Int) -> Float { columns.caretX(column) }
            func columnX(_ column: Int) -> Float {
                shownX(shown(max(0, min(column, lineCount))))
            }

            if !leaf.rangeFills.isEmpty {
                for fill in Self.rangeFills(overlapping: range, in: leaf.rangeFills) {
                    let a = columnX(max(fill.range.lowerBound, range.lowerBound) - range.lowerBound)
                    let b = columnX(min(fill.range.upperBound, range.upperBound) - range.lowerBound)
                    rect(x: textX + a, y: rowTop, w: max(2, b - a), h: lineH, color: fill.color)
                }
            }

            for (i, match) in leaf.search.matches.enumerated() {
                guard match.lowerBound < range.upperBound,
                      match.upperBound > range.lowerBound else { continue }
                let a = columnX(match.lowerBound - range.lowerBound)
                let b = columnX(match.upperBound - range.lowerBound)
                let isCurrent = leaf.search.currentIndex == i
                // Enter selects the current match, and the selection says
                // which one it is; a fill under it only shows as a rim
                // round the selection's antialiased edge.
                if isCurrent, selection != nil, selFromOffset == match.lowerBound,
                   selToOffset == match.upperBound { continue }
                // Rounded like the selection, so the selection Enter puts on
                // the current match sits inside its fill instead of the
                // fill's square corners showing round it.
                roundedRect(
                    x: textX + a, y: rowTop, w: max(2, b - a), h: lineH,
                    color: isCurrent ? style.currentSearchMatch : style.searchMatch,
                    radius: Self.matchRadius(width: b - a, height: lineH)
                )
            }

            // The prompt's matches over the search's own: what Enter would
            // do now is what the user is looking at.
            if let vimPreview {
                for i in previewHits {
                    let match = vimPreview.matches[i]
                    let from = max(match.lowerBound, range.lowerBound) - range.lowerBound
                    let to = min(match.upperBound, range.upperBound) - range.lowerBound
                    // A match ending where this row starts belongs to the one before.
                    if from == to, !match.isEmpty, !takesBreak(match) { continue }
                    let a = columnX(from)
                    let b = shownX(shown(to, before: true)) + (takesBreak(match) ? breakWidth : 0)
                    if let replacements = vimPreview.replacements {
                        if !match.isEmpty {
                            roundedRect(x: textX + a, y: rowTop, w: max(2, b - a), h: lineH,
                                        color: style.previewRemoved, radius: Self.matchRadius(width: b - a, height: lineH))
                        }
                        if match.upperBound <= range.upperBound, !replacements[i].isEmpty {
                            let c = shownX(shown(to, before: true) + replacements[i].count)
                            roundedRect(x: textX + b, y: rowTop, w: c - b, h: lineH, color: style.previewInserted,
                                        radius: Self.matchRadius(width: c - b, height: lineH))
                        }
                    } else {
                        roundedRect(x: textX + a, y: rowTop, w: max(2, b - a), h: lineH,
                                    color: vimPreview.current == i ? style.currentSearchMatch : style.searchMatch,
                                    radius: Self.matchRadius(width: b - a, height: lineH))
                    }
                }
            }

            if let block {
                let logical = leaf.logicalLine(ofRow: row)
                if logical != blockLine {
                    blockLine = logical
                    let lineStart = leaf.textIndex(atOffset: rows[leaf.firstRow(ofLine: logical)].lowerBound)
                    blockSlice = block.lines.contains(lineStart) ? block.slice(from: lineStart, in: state.text) : nil
                }
                if let slice = blockSlice, slice.range.overlaps(lo..<hi), !slice.range.isEmpty, lo < hi {
                    let selected = slice.range.clamped(to: lo..<hi)
                    let first = state.text.distance(from: lo, to: selected.lowerBound)
                    let end = state.text.distance(from: selected.lowerBound, to: selected.upperBound) + first
                    var left = columnX(first), right = columnX(end)
                    if selected.lowerBound == slice.range.lowerBound {
                        left += (columnX(first + 1) - left) * slice.leftFraction
                    }
                    if selected.upperBound == slice.range.upperBound {
                        right -= (right - columnX(end - 1)) * (1 - slice.rightFraction)
                    }
                    rect(x: textX + left, y: rowTop, w: right - left, h: lineH,
                         color: leaf.selectionColor(focused: focused))
                }
            } else if let span = selectionSpans[row] {
                // A neighbour joins only if it is the next row on screen: a
                // blank row (`lineGaps`) between the two separates them.
                // Decided on slots, which are whole numbers — comparing the
                // rows' tops in Float failed on about one pair in a hundred
                // at a fractional scroll offset, and the outline broke there.
                func touches(_ a: Int, _ b: Int) -> Bool {
                    gaps.isEmpty || gaps.slot(ofRow: b) == gaps.slot(ofRow: a) + 1
                }
                let above = selectionSpans[row - 1].flatMap { touches(row - 1, row) ? $0 : nil }
                let below = selectionSpans[row + 1].flatMap { touches(row, row + 1) ? $0 : nil }
                emitSelectionSlice(
                    top: rowTop, height: lineH, span: span, above: above, below: below,
                    color: leaf.selectionColor(focused: focused)
                )
            }

            if insertions.isEmpty {
                let drawSpans = (rowProj.map { !$0.isIdentity ? $0.projectSpans(lineSpans) : lineSpans }) ?? lineSpans
                if style.hasSpanStyles, let rowProj, !rowProj.isIdentity {
                    emitOrgTableChrome(
                        lineText: lineText, lineSpans: lineSpans,
                        style: style, textX: textX, rowTop: rowTop, lineH: lineH,
                        columnX: columnX
                    )
                }
                emitCodeLine(
                    shownText, spans: drawSpans,
                    style: style, run: run, columns: columns, visible: visibleText,
                    font: font, x: textX, y: rowTop, h: lineH
                )
            } else {
                // The buffer's spans moved to where their text is shown; an
                // inserted replacement is plain text on its own fill.
                var shownSpans: [HighlightSpan] = []
                for span in lineSpans {
                    var start = span.range.lowerBound
                    for insertion in insertions where insertion.column > start && insertion.column < span.range.upperBound {
                        shownSpans.append(HighlightSpan(range: shown(start)..<shown(insertion.column, before: true),
                                                        styleIndex: span.styleIndex))
                        start = insertion.column
                    }
                    shownSpans.append(HighlightSpan(range: shown(start)..<shown(span.range.upperBound, before: true),
                                                    styleIndex: span.styleIndex))
                }
                emitCodeLine(
                    shownText, spans: shownSpans,
                    style: style, run: run, columns: columns, visible: visibleText,
                    font: font, x: textX, y: rowTop, h: lineH
                )
            }
            // Struck through over the glyphs, so it reads as "this goes".
            if let vimPreview, vimPreview.replacements != nil {
                for i in previewHits {
                    let match = vimPreview.matches[i]
                    let from = max(match.lowerBound, range.lowerBound) - range.lowerBound
                    let to = min(match.upperBound, range.upperBound) - range.lowerBound
                    guard from < to || takesBreak(match) else { continue }
                    let a = columnX(from), b = shownX(shown(to, before: true)) + (takesBreak(match) ? breakWidth : 0)
                    rect(x: textX + a, y: rowTop + (lineH / 2).rounded(), w: b - a, h: 1, color: style.text)
                }
            }

            if row == hintRow, let hintLine, let hint = leaf.lineEndHint {
                let hintX = textX + run.width + 18
                let room = x + w - inset - style.scrollbarWidth - hintX
                if hintX >= x + leaf.gutterWidth, room >= font.shapedRun("…").width,
                   rowTop < y + h, rowTop + lineH > y,
                   let label = hint.text(hintLine), !label.isEmpty {
                    let fitted = font.ellipsized(label, availWidth: room)
                    let width = font.shapedRun(fitted).width
                    text(fitted, x: hintX - 4, y: rowTop, w: width, h: lineH,
                         color: leaf.theme.textMuted, font: font)
                    let frame = CGRect(x: CGFloat(hintX), y: CGFloat(max(y, rowTop)),
                                       width: CGFloat(width),
                                       height: CGFloat(min(y + h, rowTop + lineH) - max(y, rowTop)))
                    hint.anchor.frame = frame.offsetBy(dx: -CGFloat(retainedShift.x), dy: -CGFloat(retainedShift.y))
                    hint.anchor.localFrame = frame.offsetBy(dx: -CGFloat(x), dy: -CGFloat(y))
                    hint.anchor.line = hintLine
                    hint.anchor.scroll = CGPoint(x: CGFloat(leaf.scrollX), y: leaf.scrollY)
                }
            }

            for deco in leaf.decorations where deco.underline != .none && deco.range.overlaps(range) {
                let from = max(deco.range.lowerBound, range.lowerBound)
                let to = min(deco.range.upperBound, range.upperBound)
                guard from < to else { continue }
                emitUnderline(
                    deco.underline, color: deco.resolvedColor,
                    x0: textX + columnX(from - range.lowerBound),
                    x1: textX + columnX(to - range.lowerBound),
                    y: rowTop + lineH - 2
                )
            }

            if popupAnchors.hoverOffset != nil || popupAnchors.completionOffset != nil {
                popupAnchors.note(row: range, top: rowTop, bottom: rowTop + lineH) {
                    textX + columnX($0)
                }
            }

            // The Ctrl+hover link, under the text like a decoration.
            if let link = leaf.linkRange, link.overlaps(range) {
                let from = max(link.lowerBound, range.lowerBound)
                let to = min(link.upperBound, range.upperBound)
                emitUnderline(
                    .straight, color: leaf.theme.accent,
                    x0: textX + columnX(from - range.lowerBound),
                    x1: textX + columnX(to - range.lowerBound),
                    y: rowTop + lineH - 2
                )
            }

            if !folds.isEmpty, let hiddenCount = folds.foldedCount(afterRow: row) {
                let badge = "⋯ \(hiddenCount)"
                let badgeW = font.shapedRun(badge).width
                let badgeX = textX + run.width + 10
                roundedRect(
                    x: badgeX - 4, y: rowTop + 2,
                    w: badgeW + 8, h: max(1, lineH - 4),
                    color: leaf.theme.accent.opacity(0.14), radius: 3
                )
                text(
                    badge, x: badgeX - 4, y: rowTop,
                    w: badgeW + 8, h: lineH,
                    color: leaf.theme.accent, font: font
                )
            }

            if focused, row == caretRow {
                let column = caretOffset - range.lowerBound
                let left = columnX(column)
                let cellCursor = leaf.vim.map { $0.mode != .insert } ?? false
                let cellWidth = cellCursor ? columnX(column + 1) - left : 0
                let width = cellCursor ? (cellWidth > 0 ? cellWidth : font.shapedRun(" ").width)
                    : max(1, leaf.theme.caretWidth.rounded())
                let x = cellCursor ? textX + left : (textX + left).rounded()
                let color = cellCursor ? leaf.theme.textPrimary.opacity(0.5) : leaf.theme.textPrimary
                if leaf.cursorBlink {
                    blinkingRect(x: x, y: rowTop, w: width, h: lineH, color: color,
                                 generation: CaretBlink.generation(x: x, y: rowTop), period: CaretBlink.period)
                } else {
                    rect(x: x, y: rowTop, w: width, h: lineH, color: color)
                }
            }
        }
        popClip()

        // Pass 3 — the scrollbars, over everything and clipped by nothing:
        // they describe the content, so being scrolled or painted over by it
        // would be a contradiction.
        emitEditorScrollbars(leaf, font: font, style: style, x: x, y: y, w: w, h: h)

        // Pass 4 — the hover card or the completion list, over everything.
        emitEditorPopups(leaf, anchors: popupAnchors, font: font, style: style, x: x, y: y, w: w, h: h)
    }

    /// The editor's own bars.
    ///
    /// `ScrollView` gets its indicator from `emitScrollIndicator`, and an
    /// editor is not a `ScrollView` — it scrolls by moving its own offset and
    /// re-emitting rather than by a renderer-owned transform, so nothing it
    /// inherits draws one. The geometry is shared even though the mechanism
    /// is not: see `Scrollbar`.
    private func emitEditorScrollbars(
        _ leaf: LeafNode, font: UIFont, style: CodeStyle, x: Float, y: Float, w: Float, h: Float
    ) {
        if let m = leaf.verticalScrollbar(font: font) {
            scrollbarThumb(
                axis: .vertical, metrics: m, theme: leaf.theme,
                active: ScrollbarDrag.isDragging(leaf.id, axis: .vertical),
                x: x, y: y, w: w, h: h,
                color: style.scrollbarColor, thickness: style.scrollbarWidth
            )
            // Over the thumb, as VS Code draws its overview ruler: a change
            // under the thumb is where the reader is, not something to hide.
            if leaf.showsOverviewMarks {
                let t = min(Scrollbar.hitThickness - Scrollbar.margin, max(1, style.scrollbarWidth))
                let left = x + w - t - Scrollbar.margin
                for mark in leaf.overviewMarks(font: font, track: m.track) {
                    let (mx, mw): (Float, Float)
                    switch mark.lane {
                    case .left: (mx, mw) = (left, t / 2)
                    case .right: (mx, mw) = (left + t / 2, t / 2)
                    case .full: (mx, mw) = (left, t)
                    }
                    rect(x: mx, y: y + mark.y, w: mw, h: mark.h, color: mark.color)
                }
            }
        }
        if let m = leaf.horizontalScrollbar(font: font) {
            scrollbarThumb(
                axis: .horizontal, metrics: m, theme: leaf.theme,
                active: ScrollbarDrag.isDragging(leaf.id, axis: .horizontal),
                x: x + leaf.horizontalScrollbarInset, y: y, w: m.track, h: h,
                color: style.scrollbarColor, thickness: style.scrollbarWidth
            )
        }
    }

    /// Underline beneath a decorated span. `wavy` has no dedicated curve
    /// primitive — it is a handful of short `line()` zigzags, cheap enough
    /// per decorated span not to need one.
    private func emitUnderline(
        _ style: DecorationUnderline, color: Color, x0: Float, x1: Float, y: Float
    ) {
        switch style {
        case .none:
            return
        case .straight:
            line(x1: x0, y1: y, x2: x1, y2: y, color: color, width: 1.5)
        case .wavy:
            let period: Float = 4
            let amplitude: Float = 1.5
            var x = x0
            var up = true
            while x < x1 {
                let nx = min(x1, x + period)
                line(
                    x1: x, y1: y + (up ? 0 : amplitude),
                    x2: nx, y2: y + (up ? amplitude : 0),
                    color: color, width: 1
                )
                x = nx
                up.toggle()
            }
        }
    }

    /// Emits one line as coloured segments.
    ///
    private static let orgTablePipeStyle = HighlightName.index(of: "org.table.pipe")
    private static let orgTableRuleStyle = HighlightName.index(of: "org.table.rule")

    /// Draws crisp 1px grid borders and subtle background tint for projected
    /// Org-mode table rows (`org.table.pipe` / `org.table.rule`).
    private func emitOrgTableChrome(
        lineText: String,
        lineSpans: [HighlightSpan],
        style: CodeStyle,
        textX: Float,
        rowTop: Float,
        lineH: Float,
        columnX: (Int) -> Float
    ) {
        let pipeStyle = Self.orgTablePipeStyle
        let ruleStyle = Self.orgTableRuleStyle
        var hasPipe = false
        var ruleSpan: HighlightSpan?
        for span in lineSpans {
            if span.styleIndex == pipeStyle { hasPipe = true }
            else if span.styleIndex == ruleStyle { ruleSpan = span; break }
        }
        guard hasPipe || ruleSpan != nil else { return }

        let borderColor = style.spanStyle(for: pipeStyle)?.color ?? style.gutterText.opacity(0.6)
        let fillColor = borderColor.opacity(0.08)

        if let rule = ruleSpan {
            let chars = Array(lineText)
            let lo = max(0, min(rule.range.lowerBound, chars.count))
            let hi = max(lo, min(rule.range.upperBound, chars.count))
            guard hi > lo else { return }
            let leftCenter = textX + (columnX(lo) + columnX(lo + 1)) * 0.5
            let rightCenter = textX + (columnX(hi - 1) + columnX(hi)) * 0.5
            if rightCenter > leftCenter {
                rect(x: leftCenter, y: rowTop, w: rightCenter - leftCenter, h: lineH, color: fillColor)
                rect(x: leftCenter, y: rowTop + (lineH * 0.5).rounded(), w: rightCenter - leftCenter + 1, h: 1, color: borderColor)
            }
            for col in lo..<hi where chars[col] == "|" || chars[col] == "+" {
                let cx = (textX + (columnX(col) + columnX(col + 1)) * 0.5).rounded()
                rect(x: cx, y: rowTop, w: 1, h: lineH, color: borderColor)
            }
            return
        }

        // Data row: subtle fill across table width + 1px vertical rules at each pipe column.
        var firstX: Float?
        var lastX: Float?
        var centers: [Float] = []
        for span in lineSpans where span.styleIndex == pipeStyle {
            let col = span.range.lowerBound
            let cx = (textX + (columnX(col) + columnX(col + 1)) * 0.5).rounded()
            if firstX == nil { firstX = cx }
            lastX = cx
            centers.append(cx)
        }
        if let firstX, let lastX, lastX > firstX {
            rect(x: firstX, y: rowTop, w: lastX - firstX, h: lineH, color: fillColor)
        }
        for cx in centers {
            rect(x: cx, y: rowTop, w: 1, h: lineH, color: borderColor)
        }
    }

    /// Each segment is shaped on its own, so shaping does not carry across a
    /// span boundary — a ligature spanning a keyword edge would break. That is
    /// the same trade every token-colouring editor makes, and it only shows on
    /// text where a ligature straddles two token types.
    /// `visible` is the window-space x span the row is seen through, when the
    /// caller knows it: a piece of the line wholly outside it is not drawn,
    /// and one reaching past it is cut a character beyond the edge. A line
    /// with no wrapping can be thousands of characters long, and every glyph
    /// of it went into the draw list on every frame of a scroll.
    private func emitCodeLine(
        _ line: String, spans: [HighlightSpan], style: CodeStyle,
        run: ShapedRun, columns: ShapedRun.Columns? = nil, visible: ClosedRange<Float>? = nil,
        font: UIFont, x: Float, y: Float, h: Float
    ) {
        guard !line.isEmpty else { return }
        let columns = columns ?? run.columns()
        let count = columns.count

        /// The part of `a..<b` worth drawing, or nil when none is.
        func shownPart(_ a: Int, _ b: Int) -> Range<Int>? {
            guard let visible else { return a..<b }
            let left = x + columns.caretX(a), right = x + columns.caretX(b)
            guard right >= visible.lowerBound, left <= visible.upperBound else { return nil }
            var from = a, to = b
            if left < visible.lowerBound {
                from = max(a, columns.firstColumn(atOrAfter: visible.lowerBound - x) - 2)
            }
            if right > visible.upperBound {
                to = min(b, columns.firstColumn(atOrAfter: visible.upperBound - x) + 2)
            }
            return from < to ? from..<to : nil
        }
        func plain(_ a: Int, _ b: Int, color: Color, font: UIFont) {
            guard let part = shownPart(a, b) else { return }
            text(
                String(columns.slice(line, part)), x: x + columns.caretX(part.lowerBound) - 4, y: y,
                w: 10_000, h: h, color: color, font: font
            )
        }

        guard !spans.isEmpty else {
            plain(0, count, color: style.text, font: font)
            return
        }

        let rich = style.hasSpanStyles
        var cursor = 0
        let inOrder = zip(spans, spans.dropFirst()).allSatisfy { $0.range.lowerBound <= $1.range.lowerBound }
        let ordered = inOrder ? spans : spans.sorted { $0.range.lowerBound < $1.range.lowerBound }
        for span in ordered {
            let lower = max(0, min(span.range.lowerBound, count))
            let upper = max(lower, min(span.range.upperBound, count))
            if lower > cursor {
                plain(cursor, lower, color: style.text, font: font)
            }
            let spanStyle = rich ? style.spanStyle(for: span.styleIndex) : nil
            let spanColor = spanStyle?.color ?? style.color(for: span.styleIndex)
            let spanFont = rich ? style.font(for: spanStyle, base: font) : font
            let startX = x + columns.caretX(lower)
            if let spanStyle, spanStyle.background != nil || spanStyle.underline || spanStyle.strikethrough {
                let endX = x + columns.caretX(upper)
                let spanW = endX - startX
                let seen = visible.map { endX >= $0.lowerBound && startX <= $0.upperBound } ?? true
                if seen, let bg = spanStyle.background, spanW > 0 {
                    roundedRect(
                        x: startX - 2, y: y + 1,
                        w: spanW + 4, h: max(1, h - 2),
                        color: bg, radius: spanStyle.cornerRadius
                    )
                }
                plain(lower, upper, color: spanColor, font: spanFont)
                if seen, spanStyle.underline, spanW > 0 {
                    rect(x: startX, y: y + h - 2, w: spanW, h: 1, color: spanColor.opacity(0.75))
                }
                if seen, spanStyle.strikethrough, spanW > 0 {
                    rect(x: startX, y: y + (h / 2).rounded(), w: spanW, h: 1, color: spanColor.opacity(0.8))
                }
            } else {
                plain(lower, upper, color: spanColor, font: spanFont)
            }
            cursor = max(cursor, upper)
        }
        if cursor < count {
            plain(cursor, count, color: style.text, font: font)
        }
    }

    /// The non-empty mark containing logical line `line`, if any. `marks` is
    /// sorted by first line; marks do not overlap in any use this has, and
    /// where they do the later-starting one wins.
    /// The fills that reach into `row`, from fills sorted by start and not
    /// overlapping each other (a diff's words): back from the first fill
    /// that starts past the row, while they still end inside it.
    /// The indices of the matches, sorted and disjoint, that reach into `row`.
    static func previewMatches(overlapping row: Range<Int>, in matches: [Range<Int>],
                               endsAtBreak: Bool = false) -> Range<Int> {
        var low = 0, high = matches.count
        while low < high {
            let mid = (low + high) / 2
            if matches[mid].upperBound < row.lowerBound { low = mid + 1 } else { high = mid }
        }
        // An empty match (`:s/^/…/`, `:s/$/…/`) belongs to the row it sits
        // at either end of.
        var end = low
        while end < matches.count,
              matches[end].lowerBound < row.upperBound
                || (matches[end].lowerBound == row.upperBound && (matches[end].isEmpty || endsAtBreak)) { end += 1 }
        return low..<end
    }

    static func rangeFills(overlapping row: Range<Int>, in fills: [EditorRangeFill]) -> ArraySlice<EditorRangeFill> {
        var low = 0, high = fills.count
        while low < high {
            let mid = (low + high) / 2
            if fills[mid].range.lowerBound < row.upperBound { low = mid + 1 } else { high = mid }
        }
        var start = low
        while start > 0, fills[start - 1].range.upperBound > row.lowerBound { start -= 1 }
        return fills[start..<low]
    }

    /// Blank rows (`EditorView(lineGaps:)`): a fill and, with
    /// `CodeStyle.gapStripe`, diagonal hatching, over the text area only —
    /// the gutter carries on as it was, unnumbered. A hint row shares the
    /// gap above its line (nearest the line) and is left to the text pass.
    private func emitRowGaps(
        _ gaps: RowGaps, leaf: LeafNode, rows: ClosedRange<Int>, rowTop: (Int) -> Float, lineH: Float,
        style: CodeStyle, x: Float, y: Float, w: Float, h: Float
    ) {
        for entry in gaps.entries(above: rows) {
            let hint = leaf.hintRowCount(above: entry.row)
            guard entry.count > hint else { continue }
            let bottom = rowTop(entry.row) - Float(hint) * lineH
            let top = bottom - Float(entry.count - hint) * lineH
            let y0 = max(top, y), y1 = min(bottom, y + h)
            guard y1 > y0, w > 0 else { continue }
            rect(x: x, y: y0, w: w, h: y1 - y0, color: style.gapFill ?? style.gutterBackground)
            guard let stripe = style.gapStripe else { continue }
            pushClip(x: x, y: y0, w: w, h: y1 - y0)
            // Stripes are `x + (y - top) = k * spacing`: anchored to the
            // gap's own top, so the hatching scrolls with it instead of
            // crawling under a fixed pattern. Only the part on screen is
            // drawn, so a gap of a thousand rows costs a screenful.
            let spacing: Float = 8
            var k = ((y0 - top) / spacing).rounded(.down)
            while k * spacing <= w + (y1 - top) {
                let c = k * spacing
                line(x1: x + c - (y1 - top), y1: y1, x2: x + c - (y0 - top), y2: y0,
                     color: stripe, width: 1.2)
                k += 1
            }
            popClip()
        }
    }

    static func lineMark(covering line: Int, in marks: [EditorLineMark]) -> EditorLineMark? {
        var lo = 0, hi = marks.count
        while lo < hi {
            let mid = (lo + hi) / 2
            if marks[mid].lines.lowerBound <= line { lo = mid + 1 } else { hi = mid }
        }
        var i = lo - 1
        while i >= 0 {
            let mark = marks[i]
            if !mark.lines.isEmpty {
                return mark.lines.contains(line) ? mark : nil
            }
            i -= 1
        }
        return nil
    }

    /// Bar colours of the empty marks — removals — sitting above line `line`.
    static func removals(at line: Int, in marks: [EditorLineMark]) -> [Color] {
        var lo = 0, hi = marks.count
        while lo < hi {
            let mid = (lo + hi) / 2
            if marks[mid].lines.lowerBound < line { lo = mid + 1 } else { hi = mid }
        }
        var out: [Color] = []
        var i = lo
        while i < marks.count, marks[i].lines.lowerBound == line {
            if marks[i].lines.isEmpty, let bar = marks[i].bar { out.append(bar) }
            i += 1
        }
        return out
    }

    /// Draws one line of code coloured by `spans`, the way `EditorView` draws
    /// its rows — for a custom view (a diff, a preview) that shows code and
    /// should colour it exactly as the editor does. `y` is the row's top and
    /// `h` its height; nothing is clipped.
    public func codeLine(
        _ line: String, spans: [HighlightSpan], style: CodeStyle,
        font: UIFont, x: Float, y: Float, h: Float
    ) {
        emitCodeLine(
            line, spans: spans, style: style, run: font.shapedRun(line),
            font: font, x: x, y: y, h: h
        )
    }

    /// Emits a wrapped Markdown row using document-relative character spans.
    private func emitMarkdownLine(
        _ line: String, documentOffset: Int, spans: [MarkdownSpan],
        style: MarkdownStyle, baseColor: Color, theme: Theme,
        font explicitFont: UIFont?,
        x: Float, y: Float, h: Float,
        leaf: LeafNode, leafX: Float, leafY: Float
    ) {
        guard let font = explicitFont ?? FontStore.default, !line.isEmpty else { return }
        let run = font.shapedRun(line)
        let lineRange = documentOffset..<(documentOffset + line.count)

        func slice(_ range: Range<Int>) -> String {
            let lo = line.index(line.startIndex, offsetBy: max(0, min(range.lowerBound, line.count)))
            let hi = line.index(line.startIndex, offsetBy: max(0, min(range.upperBound, line.count)))
            return String(line[lo..<hi])
        }
        func xFor(_ column: Int) -> Float {
            let index = line.index(line.startIndex, offsetBy: max(0, min(column, line.count)))
            return run.caretX(for: index)
        }

        var cursor = 0
        for span in spans {
            let lo = max(span.range.lowerBound, lineRange.lowerBound)
            let hi = min(span.range.upperBound, lineRange.upperBound)
            guard lo < hi else { continue }
            let local = (lo - documentOffset)..<(hi - documentOffset)
            if local.lowerBound > cursor {
                text(
                    slice(cursor..<local.lowerBound), x: x + xFor(cursor) - 4,
                    y: y, w: 10_000, h: h, color: baseColor, font: font
                )
            }
            let x0 = x + xFor(local.lowerBound)
            let x1 = x + xFor(local.upperBound)
            let spanW = max(0, x1 - x0)
            let spanColor = style.color(for: span.style)

            if span.style == .code, spanW > 0 {
                let padX: Float = 2
                let pillY = (y + 1).rounded()
                let pillH = max(1, (h - 2).rounded())
                roundedRect(
                    x: x0 - padX, y: pillY, w: spanW + padX * 2, h: pillH,
                    color: theme.hover.opacity(0.75), radius: 4
                )
            }

            text(
                slice(local), x: x0 - 4,
                y: y, w: 10_000, h: h, color: spanColor, font: font
            )

            if span.style == .link, spanW > 0 {
                let underlineY = (y + h - 2).rounded()
                rect(x: x0, y: underlineY, w: spanW, h: 1, color: spanColor.opacity(0.65))
                if let url = span.url, !url.isEmpty {
                    leaf.markdownLinkHits.append((x: x0 - leafX, y: y - leafY, w: spanW, h: h, url: url))
                }
            } else if span.style == .strikethrough, spanW > 0 {
                let strikeY = (y + h * 0.52).rounded()
                rect(x: x0, y: strikeY, w: spanW, h: 1, color: spanColor.opacity(0.85))
            }

            cursor = max(cursor, local.upperBound)
        }
        if cursor < line.count {
            text(
                slice(cursor..<line.count), x: x + xFor(cursor) - 4,
                y: y, w: 10_000, h: h, color: baseColor, font: font
            )
        }
    }
}

extension DrawList {
    /// A thin position indicator, drawn outside the clip so it is never
    /// scrolled away with the content it describes.
    fileprivate func emitScrollIndicator(
        _ scroll: ScrollNode, x: Float, y: Float, w: Float, h: Float
    ) {
        // `effectiveOffset`, not the reported one: while the bar is being
        // dragged the thumb belongs under the finger holding it, and the
        // position the renderer last reported is a frame of round trip behind
        // the request that produced it. Drawing the thumb from the request
        // pins it to the pointer and leaves the content to arrive, which is
        // the way round every toolkit does it.
        guard let m = scroll.indicatorMetrics(offset: scroll.effectiveOffset)
        else { return }
        // The thumb is placed along the track, which starts `indicatorInset`
        // in from the box — so it is handed the track's box, not the node's.
        let inset = scroll.indicatorInset
        let vertical = scroll.axis == .vertical
        scrollbarThumb(
            axis: scroll.axis, metrics: m, theme: scroll.theme,
            active: ScrollbarDrag.isDragging(scroll.id),
            x: vertical ? x : x + inset, y: vertical ? y + inset : y,
            w: vertical ? w : w - inset * 2, h: vertical ? h - inset * 2 : h
        )
    }

    /// The thumb itself, in the box's own frame.
    ///
    /// Drawn brighter while it is being dragged. That is the only feedback a
    /// bar this thin can give that the pointer has hold of it — without it a
    /// drag that starts a pixel off the track looks identical to one that
    /// took, right up until the content fails to move.
    func scrollbarThumb(
        axis: ScrollAxis, metrics m: Scrollbar.Metrics, theme: Theme,
        active: Bool, x: Float, y: Float, w: Float, h: Float,
        color customColor: Color? = nil, thickness: Float = Scrollbar.thickness
    ) {
        let base = theme.textSecondary
        let color = customColor.map { active ? base : $0 }
            ?? base.opacity(active ? 0.85 : 0.55)
        let t = min(Scrollbar.hitThickness - Scrollbar.margin, max(1, thickness))
        if axis == .vertical {
            roundedRect(
                x: x + w - t - Scrollbar.margin, y: y + m.along,
                w: t, h: m.thumb, color: color, radius: t / 2
            )
        } else {
            roundedRect(
                x: x + m.along, y: y + h - t - Scrollbar.margin,
                w: m.thumb, h: t, color: color, radius: t / 2
            )
        }
    }
}

extension DrawList {
    /// Imports a complete surface inside the editor's existing frame and clip.
    /// `font` draws slot 0, the viewport's face; `fonts` the producer's
    /// others, by the ids the frame was validated with. A face not yet
    /// registered with the engine is registered here — an unregistered face
    /// is id 0, which would draw its glyph ids from the primary.
    public func drawEmbedded(_ surface: EmbeddedDrawFrame, in box: CanvasFrame, font: UIFont,
                             fonts: [UInt32: UIFont] = [:], images: [UInt32: UIImage]) {
        let neededCommands = commandCount + surface.commands.count + 2
        let neededGlyphs = glyphCount + surface.glyphs.count
        if neededCommands > commandCapacity || neededGlyphs > glyphCapacity {
            grow(commands: neededCommands, glyphs: neededGlyphs)
        }
        guard neededCommands <= commandCapacity, neededGlyphs <= glyphCapacity else { return }
        pushClip(x: box.x, y: box.y, w: box.w, h: box.h)
        defer { popClip() }
        let base = UInt32(glyphCount)
        font.ensureRegistered(with: editor)
        var engineIDs: [UInt32: UInt32] = [0: font.engineId]
        for (id, face) in fonts where id != 0 {
            face.ensureRegistered(with: editor)
            engineIDs[id] = face.engineId
        }
        for var glyph in surface.glyphs {
            glyph.x += box.x
            glyph.y += box.y
            // Validated against the same ids; a face that would not register
            // falls back to the viewport's rather than to engine slot 0.
            glyph.fontId = engineIDs[glyph.fontId].flatMap { $0 == 0 ? nil : $0 } ?? font.engineId
            appendGlyph(glyph)
        }
        for var command in surface.commands {
            command.x += box.x
            command.y += box.y
            if command.kind == DrawKind.text.rawValue { command.param += base }
            if command.kind == DrawKind.image.rawValue {
                guard let image = images[command.param] else { continue }
                command.param = image.textureId
            }
            let alpha = Float(command.color >> 24) * alphaMultiplier
            command.color = command.color & 0x00ff_ffff | (UInt32(clamping: Int(alpha.rounded())) << 24)
            appendCommand(command)
        }
    }
}

extension DrawList {
    /// An editor and the view at its zone (`.editorZone`). The editor first:
    /// drawing it is what says where its gap is now. The zone is then drawn
    /// there, whatever the last layout said — in the same frame the text
    /// moved — and laid out there on the next, so its clicks catch up.
    fileprivate func emitEditorZone(_ zone: EditorZoneNode, x: Float, y: Float, w: Float, h: Float) {
        emitNode(zone.contentNode, ox: x, oy: y)
        guard zone.isPresented else { return }
        // A level raised during emit is cleared when the frame ends, so the
        // layout is asked for after it.
        defer { if zone.place() { FrameTasks.after { ViewInvalidation.markNeedsLayout() } } }
        guard let frame = zone.anchor.frame, let laid = zone.laidOutFrame else { return }
        // Only a move is drawn ahead of layout. A box laid out at another
        // width — the first frame, a resized window — would be drawn with its
        // contents wrapped for that width; it waits the frame instead. The
        // height is the app's (`rows`), so a growing box is already right.
        guard abs(laid.w - Float(frame.width)) < 0.5, abs(laid.x - Float(frame.minX)) < 0.5 else { return }
        let shift = Float(frame.minY) - laid.y
        withContentClip(true, x: x, y: y, w: w, h: h) {
            emitNode(zone.zoneBox, ox: x, oy: y + shift)
        }
    }
}

extension DrawList {
    /// Corner radius of an editor selection, in pixels.
    static let selectionCornerRadius: Float = 4

    /// A match fill's corners: the selection's radius, no more than half a
    /// narrow match, so a one-letter hit is a pill rather than a blob.
    static func matchRadius(width: Float, height: Float) -> Float {
        max(0, min(selectionCornerRadius, width / 2, height / 2))
    }

    /// One row's piece of a selection drawn as a single rounded outline.
    ///
    /// A selection over several rows is a staircase of spans. Its outer
    /// corners are rounded; where a row meets a neighbour that reaches past
    /// it, the inside corner is filled with a fillet curving the other way,
    /// so the outline flows from one row into the next. Every curve lies
    /// within a radius of the row boundary it belongs to, on one side of it,
    /// so each row can draw its own band and the bands meet exactly — no
    /// shape spans two rows, and the loop never has to look further than the
    /// rows on either side.
    ///
    /// The piece is monotone in y: `left[i]` and `right[i]` are the edges at
    /// the same height, top to bottom, ready for `ring(inner:outer:)`.
    ///
    /// Only an edge completely covered by its neighbour may use the `under`
    /// seam flag (`kMeshStartUnder` / `kMeshEndUnder`): extending an edge that
    /// overhangs the neighbour leaves an un-antialiased outer edge and flips
    /// its normal against the overhanging rounded corner's nearly-vertical
    /// normal, slanting the bottom/top edge by ~0.4 px and producing a 1 px
    /// step at fractional scroll offsets. So whichever row fits inside the
    /// other owns the `under` flag, and a staggered pair seals its interior
    /// overlap with `staggeredSeamBelow`.
    struct SelectionSlice {
        var left: [(x: Float, y: Float)]
        var right: [(x: Float, y: Float)]
        var joinsAbove: Bool
        var joinsBelow: Bool
        var staggeredSeamBelow: (lo: Float, hi: Float)?
    }

    private func emitSelectionSlice(
        top: Float, height: Float, span: (lo: Float, hi: Float),
        above: (lo: Float, hi: Float)?, below: (lo: Float, hi: Float)?,
        color: Color
    ) {
        let slice = Self.selectionSlice(
            top: top, height: height, span: span, above: above, below: below,
            radius: Self.selectionCornerRadius
        )
        ring(
            inner: slice.left, outer: slice.right, color: color,
            topUnderPrev: slice.joinsAbove,
            bottomUnderNext: slice.joinsBelow
        )
        if let seam = slice.staggeredSeamBelow, seam.hi > seam.lo {
            rect(x: seam.lo, y: top + height - 0.5, w: seam.hi - seam.lo, h: 1, color: color)
        }
    }

    static func selectionSlice(
        top: Float, height: Float, span: (lo: Float, hi: Float),
        above: (lo: Float, hi: Float)?, below: (lo: Float, hi: Float)?, radius: Float
    ) -> SelectionSlice {
        let width = span.hi - span.lo
        let limit = max(0, min(radius, height / 2))

        /// The radius and direction of the corner on one side of one edge:
        /// `bulge` +1 rounds inward (an outer corner), −1 curves outward
        /// (the fillet of an inside corner), 0 is straight down.
        func corner(neighbour: (lo: Float, hi: Float)?, left: Bool) -> (r: Float, bulge: Float) {
            let outer = min(limit, width / 2)
            guard let n = neighbour, n.lo < span.hi, n.hi > span.lo else { return (outer, 1) }
            // How far the neighbour reaches past this row on this side. A
            // corner on each row shares that distance, so each takes half.
            let reach = left ? span.lo - n.lo : n.hi - span.hi
            if abs(reach) < 0.5 { return (0, 0) }
            return reach > 0 ? (min(limit, reach / 2), -1) : (min(outer, -reach / 2), 1)
        }
        let topLeft = corner(neighbour: above, left: true)
        let topRight = corner(neighbour: above, left: false)
        let bottomLeft = corner(neighbour: below, left: true)
        let bottomRight = corner(neighbour: below, left: false)

        /// How far a corner moves the edge in, at `d` from its row boundary.
        func inset(_ c: (r: Float, bulge: Float), _ d: Float) -> Float {
            guard c.r > 0, d < c.r else { return 0 }
            let e = c.r - d
            return c.bulge * (c.r - (c.r * c.r - e * e).squareRoot())
        }

        // Heights to sample: spaced evenly in angle along every arc, so the
        // flat end of a curve is not over-sampled and the steep end starved.
        let steps = 6
        var ds: [Float] = [0, height]
        for c in [topLeft, topRight] where c.r > 0 {
            for j in 1...steps {
                ds.append(c.r * (1 - cos(Float.pi / 2 * Float(j) / Float(steps))))
            }
        }
        for c in [bottomLeft, bottomRight] where c.r > 0 {
            for j in 1...steps {
                ds.append(height - c.r * (1 - cos(Float.pi / 2 * Float(j) / Float(steps))))
            }
        }
        ds.sort()
        var left: [(x: Float, y: Float)] = []
        var right: [(x: Float, y: Float)] = []
        var previous = -Float.infinity
        for d in ds where d - previous > 1e-3 {
            previous = d
            let up = height - d
            left.append((span.lo + inset(topLeft, d) + inset(bottomLeft, up), top + d))
            right.append((span.hi - inset(topRight, d) - inset(bottomRight, up), top + d))
        }
        func overlaps(_ a: (lo: Float, hi: Float), _ b: (lo: Float, hi: Float)) -> Bool {
            a.lo < b.hi && a.hi > b.lo
        }
        func fitsWithin(_ inner: (lo: Float, hi: Float), _ outer: (lo: Float, hi: Float)) -> Bool {
            inner.lo >= outer.lo - 0.5 && inner.hi <= outer.hi + 0.5
        }
        let joinsBelow = below.map { overlaps(span, $0) && fitsWithin(span, $0) } ?? false
        let joinsAbove = above.map {
            overlaps(span, $0) && fitsWithin(span, $0) && !fitsWithin($0, span)
        } ?? false
        let staggeredSeamBelow: (lo: Float, hi: Float)? = below.flatMap { b in
            guard overlaps(span, b), !fitsWithin(span, b), !fitsWithin(b, span) else { return nil }
            return (lo: max(span.lo, b.lo), hi: min(span.hi, b.hi))
        }
        return SelectionSlice(
            left: left, right: right,
            joinsAbove: joinsAbove, joinsBelow: joinsBelow,
            staggeredSeamBelow: staggeredSeamBelow
        )
    }
}
