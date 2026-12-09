import CxxCanvas
import Foundation
import LavaIDL
import LavaUI
import NPRPC

// The app's half of the compositor control plane.
//
// Everything here is the side that *asks*: find the compositor, get ids for
// the resources it owns, take a surface, read its input. The serving half
// stays with whoever is the renderer.
//
// Kept out of `LavaUI` itself, and not by accident: NPRPC builds with
// `.unsafeFlags`, which SwiftPM propagates to every dependent and permits only
// for path dependencies, so a LavaUI that linked it could not be used as a
// GitHub dependency. The control plane belongs above the UI framework anyway.


/// The wire event, disambiguated from `LavaUI.InputEvent`.
///
/// They are field-for-field the same shape — that congruence is the point, and
/// it is also why neither module's name wins on its own. Spelling the wire one
/// out keeps every conversion site saying which side of the boundary it is on.
public typealias WireInputEvent = LavaIDL.InputEvent

/// Where the renderer publishes its object reference, and the client reads it.
///
/// A file rather than a nameserver: this is one machine, and requiring a
/// separate `npnameserver` process to start before the compositor would be a
/// deployment step in exchange for nothing. The IOR string already carries the
/// endpoint.
///
/// One file per *session*, though, not one per machine. Two compositors on one
/// `XDG_RUNTIME_DIR` is the ordinary case while developing one — a nested
/// session started from a terminal inside the live one — and a single
/// well-known name makes them fight over it: the second to start owns the
/// file, every client launched afterwards follows it regardless of which
/// session it belongs to, and the live session is left pointing at a deleted
/// path when the nested one ends.
public enum ControlPlane {
    /// Which session this process belongs to, by the name of the Wayland
    /// socket it inherited. Nil outside a session — a plain tty, an ssh
    /// shell, a test harness run by hand.
    public static var sessionName: String? {
        guard let display = ProcessInfo.processInfo.environment["WAYLAND_DISPLAY"],
              !display.isEmpty
        else { return nil }
        // May be an absolute path; the last component is the socket's name.
        return (display as NSString).lastPathComponent
    }

    /// The reference this process should read, in order of how explicit the
    /// answer is: told outright, inherited from a session, or — for a client
    /// started outside one — the single compositor running, if there is
    /// exactly one.
    public static var referencePath: String {
        let environment = ProcessInfo.processInfo.environment
        if let forced = environment["LAVA_COMPOSITOR_IOR"], !forced.isEmpty {
            return forced
        }
        let base = environment["XDG_RUNTIME_DIR"] ?? "/tmp"
        if let session = sessionName {
            return (base as NSString)
                .appendingPathComponent("lava-compositor-\(session).ior")
        }
        let running = published()
        if running.count == 1 { return running[0] }
        // None, or several. Either way there is no answer to give, and the
        // path named here exists only to be reported as missing by
        // `connectToCompositor`, alongside what it did find. Deliberately not
        // a name any compositor writes — including `lava-compositor.ior`,
        // which is what this scheme replaced and may still be lying around
        // from a session that predates it, holding a reference to a
        // compositor that is long gone.
        return (base as NSString)
            .appendingPathComponent("lava-compositor-<no session>.ior")
    }

    /// Every session currently advertising a compositor, as full paths.
    /// Sorted, so an error message reads the same twice in a row.
    ///
    /// A reference whose Wayland socket is gone is left out. The compositor
    /// unlinks its own on the way out, including on a signal, but a session
    /// that was killed outright leaves one behind — and the socket it is named
    /// after is the cheapest thing that says so.
    public static func published() -> [String] {
        let base = ProcessInfo.processInfo.environment["XDG_RUNTIME_DIR"] ?? "/tmp"
        let entries = (try? FileManager.default.contentsOfDirectory(atPath: base)) ?? []
        return entries
            .filter { $0.hasPrefix("lava-compositor-") && $0.hasSuffix(".ior") }
            .filter { name in
                let socket = (base as NSString)
                    .appendingPathComponent(session(ofPath: name))
                return FileManager.default.fileExists(atPath: socket)
            }
            .sorted()
            .map { (base as NSString).appendingPathComponent($0) }
    }
}

public enum ClientRpcRuntime {
    private static let lock = NSLock()
    nonisolated(unsafe) private static var shared: Rpc?

    public static func start(configure: (RpcBuilder) -> Void = { _ in }) throws -> Rpc {
        try lock.withLock {
            if let shared { return shared }
            let builder = RpcBuilder().setLogLevel(.warn)
            configure(builder)
            let rpc = try builder.build()
            try rpc.startThreadPool(2)
            shared = rpc
            return rpc
        }
    }
}

/// Connects to the compositor. Returns the proxy plus the `Rpc` that owns its
/// transport, which the caller must keep alive.
public func connectToCompositor() throws -> (Compositor, Rpc) {
    let path = ControlPlane.referencePath
    guard let published = try? String(contentsOfFile: path, encoding: .utf8) else {
        // Worth spelling out rather than letting a file-not-found through: the
        // usual cause is a client started outside the session it was meant for,
        // and the fix is in the list.
        throw ControlPlaneError.noCompositor(
            path: path, running: ControlPlane.published()
        )
    }
    let ior = published.trimmingCharacters(in: .whitespacesAndNewlines)
    let rpc = try ClientRpcRuntime.start()

    guard let object = NPRPCObject.fromString(ior) else {
        throw ControlPlaneError.badReference(ior)
    }
    // `fromString` hands back a reference with no endpoint chosen, unlike
    // `fromObjectId` which selects one for you.
    guard object.selectEndpoint() else {
        throw ControlPlaneError.noEndpoint(object.urls)
    }
    guard let compositor = narrow(object, to: Compositor.self) else {
        throw ControlPlaneError.classMismatch
    }
    return (compositor, rpc)
}

/// The client's end of resource naming: LavaUI asks, the compositor answers.
///
/// Install it on the editor once, before anything loads, and every font id and
/// texture id the app stamps into a frame becomes one the renderer will
/// resolve to the same thing:
///
/// ```swift
/// guard let editor = LavaClient.open(title: "My App") else { exit(1) }
/// editor.resources = CompositorResources(compositor)
/// ```
///
/// Nothing above that line changes. `FontStore` and `ImageStore` keep their
/// caches, their budget and their eviction, because none of that was ever
/// about who owns the GPU — only the ids were, and this is the whole of that
/// difference. See `GPUResourceHost`.
public final class CompositorResources: GPUResourceHost, @unchecked Sendable {
    private let compositor: Compositor

    /// Texture id per image, so a release can name what registration returned.
    /// Small and short-lived; the real cache is `ImageStore`'s, and this only
    /// exists because `releaseImage` speaks in keys and the wire speaks in ids.
    private let lock = NSLock()
    private var idsByKey: [String: UInt32] = [:]
    /// Keys the compositor has already refused.
    ///
    /// A path that will not decode — a `.ico`, an `.xpm`, a file that is not
    /// an image at all — is asked for again on the very next frame, because
    /// nothing else remembers the answer. That is a round trip *and* a decode
    /// attempt on the compositor's event loop, per broken icon, per frame,
    /// for as long as the window is open. A launcher showing four hundred
    /// applications finds a handful of these on any real machine.
    ///
    /// Remembered for the life of the process rather than retried: a file that
    /// could not be decoded a moment ago is not going to decode now, and a
    /// client that outlives the file being fixed can be restarted.
    private var refusedKeys: Set<String> = []

    /// Where images are registered: the compositor's `Images`, which decodes
    /// off its event loop, asked for once on the first image. Nil until then,
    /// and nil after it against a compositor too old to have one — every
    /// image then goes through `Compositor` as it always did, which works and
    /// stalls the desktop for the length of each decode.
    private var images: Images?
    private var askedForImages = false

    /// The shared memory raw pixels go through, and the handle the compositor
    /// gave it. One arena, replaced by a bigger one when an upload outgrows
    /// it, and every upload holds `pixelLock` from the copy in to the reply —
    /// the reply is what says the region is free again, so two uploads cannot
    /// share it. That serialises a client's uploads, which costs little: the
    /// compositor uploads one at a time on its loop anyway.
    private let pixelLock = NSLock()
    private var pixelArena = canvas.ipc.PixelArena()
    private var pixelArenaHandle: UInt32 = 0
    private var pixelArenaSerial = 0
    /// Set when the compositor would not attach one — too old to have the
    /// call, most likely — so the refusal is said once, not per tile.
    private var pixelsUnavailable = false

    /// Creates a host that registers resources with `compositor`.
    public init(_ compositor: Compositor) { self.compositor = compositor }

    private func imageHost() -> Images? {
        lock.lock()
        if askedForImages {
            defer { lock.unlock() }
            return images
        }
        lock.unlock()
        var found: Images?
        do {
            let object = try blockingCall { [compositor] in try await compositor.getImages() }
            found = narrow(object, to: Images.self)
            // What `Compositor` is given, for what it is given it for: a
            // decode takes as long as the file is large.
            found?.timeout = 10_000
        } catch {
            FileHandle.standardError.write(
                Data("GetImages failed (\(error)); images decode on the compositor's loop\n".utf8)
            )
        }
        lock.lock()
        // Two threads can both have asked; the first answer stands.
        if !askedForImages {
            askedForImages = true
            images = found
        }
        defer { lock.unlock() }
        return images
    }

    public func registerFont(
        path: String, pixelSize26_6: UInt32, faceIndex: UInt32,
        rasterFlags: UInt32
    ) -> UInt32? {
        do {
            return try blockingCall { [compositor] in
                try await compositor.registerFont(
                    path: path, pixelSize26_6: pixelSize26_6,
                    faceIndex: faceIndex, rasterFlags: rasterFlags
                )
            }
        } catch {
            FileHandle.standardError.write(
                Data("RegisterFont(\(path)) failed: \(error)\n".utf8)
            )
            return nil
        }
    }

    public func registerImage(
        path: String, maxPixelSize: UInt32, turn: LavaUI.ImageTurn
    ) -> UIImage? {
        let key = ImageStore.key(
            path: path, maxPixelSize: maxPixelSize, turn: turn
        )
        lock.lock()
        let alreadyRefused = refusedKeys.contains(key)
        lock.unlock()
        if alreadyRefused { return nil }

        let info: ImageInfo
        do {
            let images = imageHost()
            info = try blockingCall(timeout: 10) { [compositor] in
                // Longer than the default: this one decodes and uploads a
                // file on the far side, where `RegisterFont` only opens one.
                if let images {
                    return try await images.registerImage(
                        path: path, maxPixelSize: maxPixelSize, turn: turn.wireTurn
                    )
                }
                return try await compositor.registerImage(
                    path: path, maxPixelSize: maxPixelSize, turn: turn.wireTurn
                )
            }
        } catch {
            // Said once. The `refusedKeys` entry is what makes it once — see
            // above; without it this line is printed every frame.
            FileHandle.standardError.write(
                Data("RegisterImage(\(path)) failed: \(error)\n".utf8)
            )
            lock.lock()
            refusedKeys.insert(key)
            lock.unlock()
            return nil
        }
        lock.lock()
        idsByKey[key] = info.id
        lock.unlock()
        return UIImage(
            path: path, cacheKey: key, textureId: info.id,
            pixelWidth: Float(info.width), pixelHeight: Float(info.height)
        )
    }

    public func registerImage(data: [UInt8], maxPixelSize: UInt32) -> UIImage? {
        let info: ImageInfo
        do {
            let images = imageHost()
            info = try blockingCall(timeout: 10) { [compositor] in
                // Same budget as the path form, and it buys the same thing:
                // a decode and an upload on the far side. The transfer itself
                // is a memcpy into a ring the compositor is already mapped to.
                if let images {
                    return try await images.registerImageData(
                        bytes: data, maxPixelSize: maxPixelSize
                    )
                }
                return try await compositor.registerImageData(
                    bytes: data, maxPixelSize: maxPixelSize
                )
            }
        } catch {
            FileHandle.standardError.write(
                Data("RegisterImageData(\(data.count) bytes) failed: \(error)\n".utf8)
            )
            return nil
        }
        // Derived, not returned: the compositor computes the same key from the
        // same bytes, so sending it back would be sending something the client
        // can check. The `UIImage` has to carry it because `ImageStore` looks
        // entries up by it.
        let key = ImageStore.contentKey(data: data, maxPixelSize: maxPixelSize)
        lock.lock()
        idsByKey[key] = info.id
        lock.unlock()
        return UIImage(
            path: key, cacheKey: key, textureId: info.id,
            pixelWidth: Float(info.width), pixelHeight: Float(info.height)
        )
    }

    public func uploadPixels(
        _ pixels: UnsafeRawBufferPointer, width: UInt32, height: UInt32,
        stride: UInt32, format: LavaUI.PixelFormat
    ) -> UIImage? {
        guard width > 0, height > 0, UInt64(stride) >= UInt64(width) * 4,
              let base = pixels.baseAddress?.assumingMemoryBound(to: UInt8.self)
        else { return nil }
        // Rows as the caller laid them out, padding and all: the compositor
        // packs them as it reads, so repacking here would be a second copy.
        let span = UInt64(stride) * UInt64(height - 1) + UInt64(width) * 4
        guard UInt64(pixels.count) >= span else { return nil }
        guard let images = imageHost() else { return nil }

        pixelLock.lock()
        defer { pixelLock.unlock() }
        guard let arena = pixelArenaFitting(Int(span), images: images),
              pixelArena.write(0, base, Int(span))
        else { return nil }

        var region = PixelRegion()
        region.arena = arena
        region.byteOffset = 0
        region.width = width
        region.height = height
        region.stride = stride
        region.format = format.wireFormat
        let info: ImageInfo
        do {
            // A timeout here leaves the compositor perhaps still reading while
            // the next upload writes: a torn tile, not a fault — it reads with
            // `pread`, never through a mapping.
            info = try blockingCall(timeout: 10) { [region] in
                try await images.uploadPixels(region: region)
            }
        } catch {
            FileHandle.standardError.write(
                Data("UploadPixels(\(width)x\(height)) failed: \(error)\n".utf8)
            )
            return nil
        }
        let key = ImageStore.pixelKey()
        lock.lock()
        idsByKey[key] = info.id
        lock.unlock()
        return UIImage(
            path: key, cacheKey: key, textureId: info.id,
            pixelWidth: Float(info.width), pixelHeight: Float(info.height)
        )
    }

    /// The handle of an attached arena of at least `bytes`, making one if the
    /// current one is too small. Called under `pixelLock`.
    ///
    /// Grows to at least double, so a reader zooming in does not attach a new
    /// arena per tile size, and starts at 8 MiB, which is a 1024² tile twice.
    private func pixelArenaFitting(_ bytes: Int, images: Images) -> UInt32? {
        if pixelArenaHandle != 0, pixelArena.size() >= bytes { return pixelArenaHandle }
        if pixelsUnavailable { return nil }

        let megabyte = 1 << 20
        let wanted = max(bytes, pixelArena.size() * 2, 8 * megabyte)
        let capacity = (wanted + megabyte - 1) / megabyte * megabyte
        pixelArenaSerial += 1
        // Named the way draw arenas are, for whoever is reading /dev/shm — and
        // only until the attach below, after which the name is gone.
        let app = ProcessInfo.processInfo.processName
            .replacingOccurrences(of: "/", with: "-")
            .replacingOccurrences(of: " ", with: "-")
        let session = ControlPlane.sessionName.map { "\($0)-" } ?? ""
        var fresh = canvas.ipc.PixelArena()
        guard fresh.create(
            std.string("\(app)-\(session)\(getpid())-\(pixelArenaSerial)"), capacity
        ) else { return nil }

        let name = String(fresh.name())
        let handle: UInt32
        do {
            handle = try blockingCall { try await images.attachPixelArena(name: name) }
        } catch {
            pixelsUnavailable = true
            FileHandle.standardError.write(
                Data("AttachPixelArena failed (\(error)); no raw pixel uploads\n".utf8)
            )
            return nil
        }
        // The compositor holds the open file now, so the name can go: a
        // client killed from here on leaves nothing behind in /dev/shm.
        fresh.unlinkName()

        let old = pixelArenaHandle
        pixelArena = fresh
        pixelArenaHandle = handle
        if old != 0 {
            Task.detached { try? await images.detachPixelArena(arena: old) }
        }
        return handle
    }

    public func releaseImage(key: String) {
        lock.lock()
        let id = idsByKey.removeValue(forKey: key)
        lock.unlock()
        guard let id else { return }
        // Fire and forget. A failed release costs the renderer a texture until
        // the client exits, which is not worth stalling an eviction over —
        // and eviction runs inside a frame.
        Task.detached { [compositor] in try? await compositor.releaseImage(id: id) }
    }

    // `registerImageAsync` comes from the protocol's default: the call is a
    // round trip that touches nothing local, so a worker thread and a hop back
    // to the main queue is the whole of it. The local host overrides that
    // because its decode and its upload belong on different threads.
}

// ─── Video ──────────────────────────────────────────────────────────────────

extension CompositorResources: VideoFrameHost {
    public func videoTarget() -> LavaUI.VideoTarget? {
        guard let images = imageHost() else { return nil }
        do {
            let target = try blockingCall { try await images.getVideoTarget() }
            guard !target.renderNode.isEmpty, !target.modifiers.isEmpty else {
                return nil
            }
            return LavaUI.VideoTarget(
                renderNode: target.renderNode, modifiers: target.modifiers
            )
        } catch {
            // A compositor from before the call answers with an error; so
            // does one whose connection cannot carry a descriptor. Neither is
            // worth more than the one line: the app falls back to pixels.
            FileHandle.standardError.write(
                Data("GetVideoTarget failed (\(error)); no video path\n".utf8)
            )
            return nil
        }
    }

    public func attachVideoBuffer(fd: Int32, layout: LavaUI.VideoBufferLayout) -> UInt32? {
        guard let images = imageHost() else { return nil }
        var wire = LavaIDL.VideoBufferLayout()
        wire.width = layout.width
        wire.height = layout.height
        wire.fourcc = layout.fourcc
        wire.modifier = layout.modifier
        wire.planeOffset = layout.offset
        wire.stride = layout.stride
        do {
            return try blockingCall(timeout: 5) { [wire] in
                try await images.attachVideoBuffer(dmabuf: fd, layout: wire)
            }
        } catch {
            FileHandle.standardError.write(
                Data("AttachVideoBuffer(\(layout.width)x\(layout.height)) failed: \(error)\n".utf8)
            )
            return nil
        }
    }

    public func showVideoBuffer(_ handle: UInt32) -> VideoFrame? {
        guard let images = imageHost() else { return nil }
        do {
            let info = try blockingCall { try await images.showVideoBuffer(handle: handle) }
            return VideoFrame(textureId: info.id, width: info.width, height: info.height)
        } catch {
            FileHandle.standardError.write(
                Data("ShowVideoBuffer(\(handle)) failed: \(error)\n".utf8)
            )
            return nil
        }
    }

    public func showVideoBuffer(_ handle: UInt32, ready: Int32) -> VideoFrame? {
        guard let images = imageHost() else { return nil }
        do {
            // The compositor may wait for the fence for up to two seconds
            // before it copies, so this waits longer than the default.
            let info = try blockingCall(timeout: 5) {
                try await images.showFencedVideoBuffer(handle: handle, ready: ready)
            }
            return VideoFrame(textureId: info.id, width: info.width, height: info.height)
        } catch {
            FileHandle.standardError.write(
                Data("ShowFencedVideoBuffer(\(handle)) failed: \(error)\n".utf8)
            )
            return nil
        }
    }

    public func detachVideoBuffer(_ handle: UInt32) {
        guard let images = imageHost() else { return }
        _ = try? blockingCall { try await images.detachVideoBuffer(handle: handle) }
    }
}

/// The wire's word for a turn.
///
/// Two enums with the same four cases rather than one shared type, because the
/// IDL owns what crosses the connection and `LavaUI` owns what an app can ask
/// for — and an app that is not a compositor client has no IDL at all. They
/// agree today, and a `rawValue` cast would work today; that is exactly the
/// kind of agreement that stops being true without anything failing to build.
extension LavaUI.ImageTurn {
    var wireTurn: LavaIDL.ImageTurn {
        switch self {
        case .none: .none
        case .clockwise: .clockwise
        case .half: .half
        case .anticlockwise: .anticlockwise
        }
    }
}

/// The wire's word for a pixel format, for the reason `wireTurn` gives.
extension LavaUI.PixelFormat {
    var wireFormat: LavaIDL.PixelFormat {
        switch self {
        case .rgba8: .rgba8
        case .bgra8: .bgra8
        case .rgbx8: .rgbx8
        case .bgrx8: .bgrx8
        }
    }
}

/// The app's end of `SubscribeInput`: an async stream on one side, a frame
/// loop that is not async on the other.
///
/// Same shape as `LoopQueue` in the other direction and for the same reason —
/// events arrive on an NPRPC thread, and the only thread allowed to touch the
/// arena is the one writing frames into it.
public final class InputChannel: @unchecked Sendable {
    private let lock = NSLock()
    private var queue: [WireInputEvent] = []
    private var ended = false
    private let acks: AsyncStream<UInt32>.Continuation

    /// Wraps the input stream from `SubscribeInput` and starts acknowledging
    /// events as they are consumed.
    public init(stream: NPRPCBidiStream<InputAck, WireInputEvent>) {
        // Depth one, because an ack is cumulative: "I have consumed through
        // N" makes every earlier ack redundant. Coalescing here is what keeps
        // a 120 Hz frame loop from putting 120 writes a second on the wire to
        // say something one write already said.
        let (serials, continuation) = AsyncStream<UInt32>.makeStream(
            bufferingPolicy: .bufferingNewest(1)
        )
        acks = continuation

        Task.detached { [self] in
            do {
                for try await event in stream.reader { enqueue(event) }
            } catch {
                FileHandle.standardError.write(
                    Data("input stream ended: \(error)\n".utf8)
                )
            }
            finish()
            continuation.finish()
        }

        Task.detached {
            for await serial in serials {
                try? await stream.writer.write(InputAck(serial: serial))
            }
            stream.writer.close()
        }
    }

    /// Ends the lease cleanly from this side.
    ///
    /// Finishes the ack stream so the writer closes, which is what the
    /// compositor treats as "the surface is gone" when `DestroySurface` is
    /// not used first. Cheap if already closed.
    public func close() {
        acks.finish()
        finish()
    }

    /// Called on the NPRPC thread the moment something arrives, for a client
    /// whose frame loop parks rather than polls.
    ///
    /// A LavaUI client blocks in `pumpEvents` until something happens, and an
    /// input that only becomes
    /// visible on the next tick would be an input that arrives when the next
    /// tick happens to be — which for an idle app is never.
    ///
    /// Arming it is itself an arrival, for whatever landed while it was nil.
    /// The reader task starts in `init`, and the compositor answers
    /// `SubscribeInput` with the opening `Resize` immediately — well before a
    /// caller finishing its bring-up has got as far as installing this. Without
    /// the catch-up call that size waits in the queue for some *other* event to
    /// wake the loop, which for a window nobody has touched yet never comes:
    /// the window sits at its requested size inside a frame the compositor has
    /// already placed and sized, with the desktop showing between the two.
    public var onArrival: (@Sendable () -> Void)? {
        didSet {
            lock.lock()
            let pending = !queue.isEmpty
            lock.unlock()
            if pending { onArrival?() }
        }
    }

    private func enqueue(_ event: WireInputEvent) {
        lock.lock()
        queue.append(event)
        let notify = onArrival
        lock.unlock()
        notify?()
    }

    /// Called once, on whichever thread noticed, when the stream ends —
    /// from either side.
    ///
    /// The stream is the surface's lease, so this is how a client learns its
    /// window is gone. It used to be a thread asking `isClosed` twenty times a
    /// second for the life of the process, which is twenty wakeups a second
    /// from every idle app on the desktop to watch for an event that happens
    /// once. Arming it after the stream has already ended calls it at once.
    public var onClose: (@Sendable () -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return closeHandler
        }
        set {
            lock.lock()
            let already = ended
            closeHandler = already ? nil : newValue
            lock.unlock()
            if already { newValue?() }
        }
    }

    private var closeHandler: (@Sendable () -> Void)?

    private func finish() {
        lock.lock()
        let first = !ended
        ended = true
        let handler = closeHandler
        closeHandler = nil
        lock.unlock()
        if first { handler?() }
    }

    /// True once the renderer has gone away — the app's cue to stop drawing
    /// frames nobody will read.
    public var isClosed: Bool {
        lock.lock()
        defer { lock.unlock() }
        return ended
    }

    /// Everything that arrived since the last call. Acknowledges the batch,
    /// which is the honest moment to do it: the serial now means "consumed",
    /// not "received".
    public func drain() -> [WireInputEvent] {
        lock.lock()
        let events = queue
        queue.removeAll(keepingCapacity: true)
        if let last = events.last { consumed = last.serial }
        lock.unlock()
        if let last = events.last { acks.yield(last.serial) }
        return events
    }

    /// The newest serial this client has taken out of the queue.
    ///
    /// Rides on every `Present` (see `LavaClient.open`), which is what lets
    /// the compositor tell a frame drawn *with* an event from one drawn just
    /// before it — the opening `Resize` being the one that matters, since a
    /// window is held off screen until a frame comes back laid out at the
    /// size it was given. The ack cannot answer that: it is sent from here,
    /// on the way *in*, and the frame is laid out afterwards.
    ///
    /// Read from the frame loop, written on the same thread inside `drain`,
    /// but under the lock like everything else here — `enqueue` runs on an
    /// NPRPC thread and this object has one lock, not one per field.
    public var consumedSerial: UInt32 {
        lock.lock()
        defer { lock.unlock() }
        return consumed
    }

    private var consumed: UInt32 = 0
}

/// Runs an async RPC call to completion from synchronous code.
///
/// A render loop is not an async workflow and should not become one just to
/// make a call — but there is a sharper reason than taste. The generated
/// proxies are `async`, and `await`ing one from `main.swift`'s top level parks
/// the process on Swift's async-main executor. The continuation is then
/// resumed from an NPRPC worker thread and never gets to run, so the call
/// hangs forever: the request is delivered, the servant executes, and the
/// reply is stranded with nobody to hand it to. It looks exactly like a
/// broken transport, which is what makes it worth a comment.

///
/// `Task.detached` puts the await on the global concurrency pool, where
/// resuming it needs nobody's cooperation, and the semaphore hands the answer
/// back to the calling thread.
public func blockingCall<T>(
    timeout: TimeInterval = 2, _ body: @escaping @Sendable () async throws -> T
) throws -> T {
    let done = DispatchSemaphore(value: 0)
    nonisolated(unsafe) var outcome: Result<T, Error>?
    Task.detached {
        do { outcome = .success(try await body()) }
        catch { outcome = .failure(error) }
        done.signal()
    }
    // Bounded, because a client must not be hostage to a compositor that is
    // wedged. Every servant method here hops to the render loop, so "no
    // answer" means the loop is stuck, and a client that waits forever for
    // that just becomes a second stuck process.
    guard done.wait(timeout: .now() + timeout) == .success else {
        throw ControlPlaneError.timedOut
    }
    return try outcome!.get()
}

/// Why connecting to the compositor's control plane failed.
public enum ControlPlaneError: Error, CustomStringConvertible {
    /// No reference file at `path`. `running` lists the reference files of the
    /// sessions that are running, so the message can name them.
    case noCompositor(path: String, running: [String])
    /// The reference file does not hold a usable object reference.
    case badReference(String)
    /// None of the reference's endpoints could be selected.
    case noEndpoint(String)
    /// The reference names an object that is not a `lava.Compositor`.
    case classMismatch
    /// The compositor did not answer in time.
    case timedOut

    public var description: String {
        switch self {
        case .noCompositor(let path, let running):
            var text = "no compositor at \(path)"
            if running.isEmpty {
                text += " — none is running"
            } else {
                let sessions = running.map(ControlPlane.session(ofPath:))
                text += " — sessions running: \(sessions.joined(separator: ", "))."
                text += " Set WAYLAND_DISPLAY to the one you mean"
                text += " (or LAVA_COMPOSITOR_IOR to a reference file)"
            }
            return text
        case .badReference(let s): return "not a usable object reference: \(s)"
        case .noEndpoint(let urls): return "no usable endpoint among: \(urls)"
        case .classMismatch: return "reference is not a lava.Compositor"
        case .timedOut: return "the compositor did not answer"
        }
    }
}

extension ControlPlane {
    /// The session a published reference belongs to — the inverse of the
    /// naming rule in `referencePath`, and only used to say it back to a
    /// human.
    static func session(ofPath path: String) -> String {
        var name = (path as NSString).lastPathComponent
        name = String(name.dropFirst("lava-compositor-".count))
        return String(name.dropLast(".ior".count))
    }
}
