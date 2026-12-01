#if os(WASI)
import CLavaUIHost
import LavaGuestCanvas

// The guest's `Editor`: what LavaUI's views and `DrawList` ask of the window
// they draw in, answered for a WASI guest (docs/adr-002-wasm-view-layout.md).
//
// Natively an `Editor` is the engine: Vulkan, windows, input. A guest has
// none of that. It lays out and records, and its frames, fonts and images
// are the editor's — so this `Editor` keeps frame buffers of its own, hands
// each finished frame to the host (`frame_submit`), and registers fonts and
// images through it. Input is not wired yet: nothing arrives.

public final class Editor: @unchecked Sendable {
    private var sinks: [WindowID: GuestFrameSink] = [:]

    public init() {
        _ = canvas.layoutChecked
    }

    /// Where fonts and images are registered: the host.
    public var resources: any GPUResourceHost = GuestResources()

    func frames(for window: WindowID) -> any FrameSink {
        if let sink = sinks[window] { return sink }
        let sink = GuestFrameSink()
        sinks[window] = sink
        return sink
    }

    public func loadImage(path: String) -> UIImage? {
        resources.registerImage(path: path, maxPixelSize: 0, turn: .none)
    }

    public func setCursor(_ shape: CursorShape, window: WindowID = .main) {}

    public func blinkDeadline(window: WindowID = .main) -> Double? { nil }

    @discardableResult
    public func scrollSceneUnclaimed(dx: Float, dy: Float, window: WindowID = .main) -> Bool { false }

    public func pollInputEvent(window: WindowID = .main) -> InputEvent? { nil }

    public func droppedFiles(window: WindowID = .main) -> [String] { [] }
}

/// A frame's buffers, kept between frames and grown as asked; a committed
/// frame goes to the host, which copies it.
final class GuestFrameSink: FrameSink {
    /// Handed out as pointers a `DrawList` writes through. Reallocated only
    /// on growth, when new pointers go out.
    private var storage: FrameStorage?

    func beginFrame(minimum: FrameCapacity) -> FrameBuffers? {
        buffers(for: minimum, keeping: FrameCapacity(commands: 0, glyphs: 0, meshVertices: 0,
                                                     spatialVertices: 0, gradients: 0))
    }

    func grow(to wanted: FrameCapacity, written: FrameCapacity) -> FrameBuffers? {
        buffers(for: wanted, keeping: written)
    }

    func commit(_ written: FrameCapacity) {
        guard let storage else { return }
        lava_frame_submit(storage.commands, UInt32(written.commands),
                          storage.glyphs, UInt32(written.glyphs),
                          storage.meshVertices, UInt32(written.meshVertices),
                          storage.spatialVertices, UInt32(written.spatialVertices),
                          storage.gradients, UInt32(written.gradients))
    }

    private func buffers(for wanted: FrameCapacity, keeping written: FrameCapacity) -> FrameBuffers? {
        if let storage, storage.capacity.fits(wanted) { return storage.buffers }
        let capacity = FrameCapacity(
            commands: max(wanted.commands, storage.map { $0.capacity.commands * 2 } ?? 256),
            glyphs: max(wanted.glyphs, storage.map { $0.capacity.glyphs * 2 } ?? 1024),
            meshVertices: max(wanted.meshVertices, storage?.capacity.meshVertices ?? 64),
            spatialVertices: max(wanted.spatialVertices, storage?.capacity.spatialVertices ?? 16),
            gradients: max(wanted.gradients, storage?.capacity.gradients ?? 16))
        let next = FrameStorage(capacity: capacity)
        if let storage { next.copy(from: storage, written: written) }
        storage = next
        return next.buffers
    }
}

final class FrameStorage {
    let capacity: FrameCapacity
    let commands: UnsafeMutablePointer<canvas.DrawCommand>
    let glyphs: UnsafeMutablePointer<canvas.GlyphInstance>
    let meshVertices: UnsafeMutablePointer<canvas.MeshVertex>
    let spatialVertices: UnsafeMutablePointer<canvas.SpatialVertex>
    let gradients: UnsafeMutablePointer<canvas.GradientDesc>

    init(capacity: FrameCapacity) {
        self.capacity = capacity
        commands = .allocate(capacity: max(capacity.commands, 1))
        glyphs = .allocate(capacity: max(capacity.glyphs, 1))
        meshVertices = .allocate(capacity: max(capacity.meshVertices, 1))
        spatialVertices = .allocate(capacity: max(capacity.spatialVertices, 1))
        gradients = .allocate(capacity: max(capacity.gradients, 1))
    }

    deinit {
        commands.deallocate()
        glyphs.deallocate()
        meshVertices.deallocate()
        spatialVertices.deallocate()
        gradients.deallocate()
    }

    var buffers: FrameBuffers {
        FrameBuffers(commands: commands, glyphs: glyphs, meshVertices: meshVertices,
                     spatialVertices: spatialVertices, gradients: gradients, capacity: capacity)
    }

    func copy(from old: FrameStorage, written: FrameCapacity) {
        commands.update(from: old.commands, count: written.commands)
        glyphs.update(from: old.glyphs, count: written.glyphs)
        meshVertices.update(from: old.meshVertices, count: written.meshVertices)
        spatialVertices.update(from: old.spatialVertices, count: written.spatialVertices)
        gradients.update(from: old.gradients, count: written.gradients)
    }
}

/// Fonts and images, registered by the host.
final class GuestResources: GPUResourceHost, @unchecked Sendable {
    func registerFont(path: String, pixelSize26_6: UInt32, faceIndex: UInt32, rasterFlags: UInt32) -> UInt32? {
        var bytes = Array(path.utf8)
        let id = bytes.withUnsafeMutableBytes {
            lava_resource_register_font($0.baseAddress, UInt32($0.count), pixelSize26_6, faceIndex, rasterFlags)
        }
        return id == 0 ? nil : id
    }

    func registerImage(path: String, maxPixelSize: UInt32, turn: ImageTurn) -> UIImage? {
        var bytes = Array(path.utf8)
        var size: [Float] = [0, 0]
        let id = bytes.withUnsafeMutableBytes { path in
            size.withUnsafeMutableBufferPointer {
                lava_resource_register_image(path.baseAddress, UInt32(path.count), maxPixelSize, turn.rawValue,
                                             $0.baseAddress!)
            }
        }
        guard id != 0 else { return nil }
        return UIImage(
            path: path,
            cacheKey: "guest-image:\(id)",
            textureId: id,
            pixelWidth: size[0],
            pixelHeight: size[1]
        )
    }

    func registerImageAsync(path: String, maxPixelSize: UInt32, turn: ImageTurn,
                            completion: @escaping @Sendable (UIImage?) -> Void) {
        completion(registerImage(path: path, maxPixelSize: maxPixelSize, turn: turn))
    }

    /// Bytes are not sent: an image crosses as a path the host opens itself,
    /// or as raw pixels through `uploadPixels`.
    func registerImage(data: [UInt8], maxPixelSize: UInt32) -> UIImage? { nil }

    func uploadPixels(_ pixels: UnsafeRawBufferPointer, width: UInt32, height: UInt32, stride: UInt32,
                      format: PixelFormat) -> UIImage? {
        guard width > 0, height > 0, let base = pixels.baseAddress, pixels.count > 0 else { return nil }
        let id = lava_resource_upload_pixels(base, UInt32(pixels.count), width, height, stride, format.rawValue)
        guard id != 0 else { return nil }
        return UIImage(
            path: "guest-image:\(id)",
            cacheKey: "guest-image:\(id)",
            textureId: id,
            pixelWidth: Float(width),
            pixelHeight: Float(height)
        )
    }

    func releaseImage(key: String) {
        var bytes = Array(key.utf8)
        bytes.withUnsafeMutableBytes { lava_resource_release_image($0.baseAddress, UInt32($0.count)) }
    }
}

/// What `WindowControls` asks of the app: a guest's window is the editor's,
/// which a guest does not close.
public enum LavaApp {
    public static func closeWindow(_ window: WindowID) {}
}
#endif
