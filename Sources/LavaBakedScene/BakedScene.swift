import Foundation
import LavaClient
import LavaForgeAPI
import LavaForgeCore
import LavaUI
import NPRPC

/// Controls an out-of-process headless Vulkan scene (`LavaForgeEngine --play`)
/// and streams its fenced dma-buf frames to the compositor under this app's
/// connection.
///
/// Safe to embed in any GPU-less Lava app (including `LavaLock`): if the scene
/// runner crashes or the scene file is missing, the host app keeps running and
/// simply renders nothing for the view.
public final class BakedSceneController: @unchecked Sendable {
    public let scenePath: String
    public let cameraName: String
    public let initialWidth: UInt32
    public let initialHeight: UInt32

    private let videoHost: (any VideoFrameHost)?
    private let lock = NSLock()
    private var sets = BufferSets()
    private var arriving: (generation: UInt32, count: UInt32, handles: [UInt32: UInt32])?
    private var latest: (frame: VideoFrame, generation: UInt32)?

    private var epoch = 0
    private var pid: pid_t = 0
    private var viewportObject: UInt64?
    private var player: ScenePlayer?
    private var target: VideoTarget?
    private var poa: Poa?

    private var pendingFloats: [String: Float] = [:]
    private var pendingVec4s: [String: (Float, Float, Float, Float)] = [:]
    private var pendingBools: [String: Bool] = [:]
    private var pendingPaused: Bool?
    private var pendingMaxFps: UInt32?

    private let viewportQueue = DispatchQueue(label: "lava-baked-scene-viewport")
    private let commandQueue = DispatchQueue(label: "lava-baked-scene-commands")

    public init(
        host: any GPUResourceHost,
        scenePath: String,
        camera: String = "",
        width: UInt32 = 0,
        height: UInt32 = 0
    ) {
        self.videoHost = host as? any VideoFrameHost
        self.scenePath = scenePath
        self.cameraName = camera
        self.initialWidth = width
        self.initialHeight = height
    }

    deinit {
        stop()
    }

    /// Starts the headless scene runner process. Must be called on the main thread
    /// (the runner watches its parent thread via `PR_SET_PDEATHSIG`).
    @discardableResult
    public func start() -> Bool {
        guard FileManager.default.fileExists(atPath: scenePath) else {
            Self.log("scene not found: \(scenePath)")
            return false
        }
        guard let videoHost, let target = videoHost.videoTarget() else {
            Self.log("no compositor VideoFrameHost available")
            return false
        }
        let engineBin = Self.enginePath()
        guard FileManager.default.isExecutableFile(atPath: engineBin) else {
            Self.log("LavaForgeEngine not found at \(engineBin)")
            return false
        }

        let reference: String
        let oid: UInt64
        let instance: Int
        do {
            let rpc = try ClientRpcRuntime.start()
            if poa == nil {
                poa = try rpc.createPoa(maxObjects: 16, dispatch: .queue(viewportQueue))
            }
            lock.lock()
            epoch += 1
            instance = epoch
            lock.unlock()
            let id = try poa!.activateObject(PlayerViewportServant(controller: self, epoch: instance), flags: .shm)
            guard let made = ForgeReference.string(for: id) else {
                poa?.deactivateObject(id.object_id)
                return false
            }
            reference = made
            oid = id.object_id
        } catch {
            Self.log("could not activate ScenePlayerViewport: \(error)")
            return false
        }

        guard let child = spawn(engineBin, arguments: ["--play", "--viewport", reference]) else {
            poa?.deactivateObject(oid)
            Self.log("could not spawn \(engineBin)")
            return false
        }

        lock.lock()
        pid = child
        viewportObject = oid
        self.target = target
        lock.unlock()

        let waiter = Thread { [weak self] in
            var status: Int32 = 0
            waitpid(child, &status, 0)
            self?.runnerStopped(instance: instance)
        }
        waiter.name = "lava-baked-scene-waitpid"
        waiter.start()
        return true
    }

    /// Terminates the scene runner and releases compositor buffers.
    public func stop() {
        lock.lock()
        let child = pid
        let oid = viewportObject
        let handles = sets.reset()
        let partial = Array(arriving?.handles.values ?? [:].values)
        arriving = nil
        latest = nil
        pid = 0
        viewportObject = nil
        player = nil
        epoch += 1
        lock.unlock()

        if let oid { poa?.deactivateObject(oid) }
        if child > 0 { kill(child, SIGTERM) }
        if let videoHost {
            for h in handles + partial { videoHost.detachVideoBuffer(h) }
        }
    }

    // MARK: - Realtime parameters

    public func setFloat(_ name: String, _ value: Float) {
        lock.lock()
        pendingFloats[name] = value
        let proxy = player
        lock.unlock()
        proxy?.setFloat(name: name, value: value)
    }

    public func setVec4(_ name: String, _ r: Float, _ g: Float, _ b: Float, _ a: Float = 1.0) {
        lock.lock()
        pendingVec4s[name] = (r, g, b, a)
        let proxy = player
        lock.unlock()
        proxy?.setVec4(name: name, x: r, y: g, z: b, w: a)
    }

    public func setBool(_ name: String, _ value: Bool) {
        lock.lock()
        pendingBools[name] = value
        let proxy = player
        lock.unlock()
        proxy?.setBool(name: name, value: value)
    }

    public func trigger(_ name: String) {
        lock.lock()
        let proxy = player
        lock.unlock()
        proxy?.trigger(name: name)
    }

    public func setPaused(_ paused: Bool) {
        lock.lock()
        pendingPaused = paused
        let proxy = player
        lock.unlock()
        guard let proxy else { return }
        commandQueue.async {
            _ = try? forgeBlocking(timeout: 5) { try await proxy.setPaused(paused: paused) }
        }
    }

    public func setMaxFps(_ fps: UInt32) {
        lock.lock()
        pendingMaxFps = fps
        let proxy = player
        lock.unlock()
        guard let proxy else { return }
        commandQueue.async {
            _ = try? forgeBlocking(timeout: 5) { try await proxy.setMaxFps(fps: fps) }
        }
    }

    public func resize(width: UInt32, height: UInt32) {
        lock.lock()
        let proxy = player
        lock.unlock()
        guard let proxy else { return }
        commandQueue.async {
            _ = try? forgeBlocking(timeout: 5) { try await proxy.resize(width: width, height: height) }
        }
    }

    public func pointer(x: Float, y: Float, kind: UInt8) {
        lock.lock()
        let proxy = player
        lock.unlock()
        proxy?.pointer(x: x, y: y, kind: kind)
    }

    // MARK: - Frame access (main thread)

    public func currentFrame() -> (frame: VideoFrame, generation: UInt32)? {
        lock.lock()
        defer { lock.unlock() }
        return latest
    }

    public func noteDrawn(generation: UInt32) {
        lock.lock()
        let retired = sets.presented(generation: generation)
        lock.unlock()
        guard let videoHost else { return }
        for h in retired { videoHost.detachVideoBuffer(h) }
    }

    // MARK: - Runner callbacks (viewportQueue)

    fileprivate func isCurrent(_ instance: Int) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return instance == epoch && pid != 0
    }

    fileprivate func hello(player reference: String, instance: Int) {
        guard isCurrent(instance),
              let proxy = ForgeReference.connect(reference, as: ScenePlayer.self, timeoutMs: 5000)
        else { return }

        lock.lock()
        let target = target
        lock.unlock()
        guard let target else { return }

        commandQueue.async { [self] in
            do {
                try forgeBlocking(timeout: 15) { [self] in
                    try await proxy.start(
                        renderNode: target.renderNode,
                        modifiers: target.modifiers,
                        scenePath: scenePath,
                        cameraName: cameraName,
                        width: initialWidth,
                        height: initialHeight
                    )
                }
            } catch {
                Self.log("Start failed: \(error)")
                return
            }

            lock.lock()
            guard instance == epoch && pid != 0 else {
                lock.unlock()
                return
            }
            player = proxy
            let floats = pendingFloats
            let vec4s = pendingVec4s
            let bools = pendingBools
            let paused = pendingPaused
            let fps = pendingMaxFps
            lock.unlock()

            for (k, v) in floats { proxy.setFloat(name: k, value: v) }
            for (k, v) in vec4s { proxy.setVec4(name: k, x: v.0, y: v.1, z: v.2, w: v.3) }
            for (k, v) in bools { proxy.setBool(name: k, value: v) }
            if let paused {
                _ = try? forgeBlocking(timeout: 5) { try await proxy.setPaused(paused: paused) }
            }
            if let fps {
                _ = try? forgeBlocking(timeout: 5) { try await proxy.setMaxFps(fps: fps) }
            }
            MainQueue.async { ViewInvalidation.markNeedsRedraw() }
        }
    }

    fileprivate func attach(
        generation: UInt32, slot: UInt32, count: UInt32,
        dmabuf: Int32, layout: ForgeBufferLayout, instance: Int
    ) {
        guard isCurrent(instance), let videoHost else { return }
        let wanted = VideoBufferLayout(
            width: layout.width, height: layout.height, fourcc: layout.fourcc,
            modifier: layout.modifier, offset: layout.planeOffset, stride: layout.stride
        )
        let handle = videoHost.attachVideoBuffer(fd: dmabuf, layout: wanted)

        lock.lock()
        if arriving?.generation != generation { arriving = (generation, count, [:]) }
        guard let handle else {
            let partial = Array(arriving?.handles.values ?? [:].values)
            arriving = nil
            sets.requestFailed()
            lock.unlock()
            for made in partial { videoHost.detachVideoBuffer(made) }
            return
        }
        arriving!.handles[slot] = handle
        var done: BufferSets.Set?
        if arriving!.handles.count == Int(count) {
            let handles = (0..<count).compactMap { arriving!.handles[$0] }
            done = .init(generation: generation, handles: handles, width: layout.width, height: layout.height)
            arriving = nil
        }
        if let done { sets.arrived(done) }
        lock.unlock()
    }

    fileprivate func present(generation: UInt32, slot: UInt32, fence: Int32?, instance: Int) {
        guard isCurrent(instance) else { return }
        lock.lock()
        let handle = sets.handle(generation: generation, index: slot)
        lock.unlock()
        guard let handle, let videoHost else { return }
        let shown = fence.map { videoHost.showVideoBuffer(handle, ready: $0) }
            ?? videoHost.showVideoBuffer(handle)
        guard let frame = shown else { return }

        lock.lock()
        latest = (frame, generation)
        lock.unlock()
        MainQueue.async { ViewInvalidation.markNeedsRedraw() }
    }

    private func runnerStopped(instance: Int) {
        lock.lock()
        guard instance == epoch else {
            lock.unlock()
            return
        }
        let oid = viewportObject
        let handles = sets.reset()
        let partial = Array(arriving?.handles.values ?? [:].values)
        arriving = nil
        latest = nil
        pid = 0
        viewportObject = nil
        player = nil
        lock.unlock()

        if let oid { poa?.deactivateObject(oid) }
        if let videoHost {
            for h in handles + partial { videoHost.detachVideoBuffer(h) }
        }
        MainQueue.async { ViewInvalidation.markNeedsRedraw() }
    }

    // MARK: - Process spawn

    private static func enginePath() -> String {
        if let explicit = ProcessInfo.processInfo.environment["LAVA_FORGE_ENGINE"], !explicit.isEmpty {
            return explicit
        }
        let me = (try? FileManager.default.destinationOfSymbolicLink(atPath: "/proc/self/exe"))
            ?? CommandLine.arguments[0]
        return (me as NSString).deletingLastPathComponent + "/LavaForgeEngine"
    }

    private func spawn(_ path: String, arguments: [String]) -> pid_t? {
        let args = [path] + arguments
        var argv: [UnsafeMutablePointer<CChar>?] = args.map { strdup($0) } + [nil]
        var env = ProcessInfo.processInfo.environment
        if env["SWIFT_BACKTRACE"] == nil {
            env["SWIFT_BACKTRACE"] = "enable=yes,interactive=no,color=no,threads=crashed,"
                + "registers=none,images=none,symbolicate=fast"
        }
        var envp: [UnsafeMutablePointer<CChar>?] = env.map { strdup("\($0.key)=\($0.value)") } + [nil]
        defer {
            for arg in argv { free(arg) }
            for item in envp { free(item) }
        }
        var child: pid_t = 0
        guard posix_spawn(&child, path, nil, nil, &argv, &envp) == 0 else { return nil }
        return child
    }

    private static func log(_ message: String) {
        FileHandle.standardError.write(Data("BakedScene: \(message)\n".utf8))
    }
}

/// Servant bridging `ScenePlayerViewport` RPC calls to `BakedSceneController`.
private final class PlayerViewportServant: ScenePlayerViewportServant, @unchecked Sendable {
    private weak var controller: BakedSceneController?
    private let epoch: Int

    init(controller: BakedSceneController, epoch: Int) {
        self.controller = controller
        self.epoch = epoch
        super.init()
    }

    override func hello(player: String) {
        controller?.hello(player: player, instance: epoch)
    }

    override func attachBuffer(
        generation: UInt32, slot: UInt32, count: UInt32,
        dmabuf: UniqueFD, layout: ForgeBufferLayout
    ) {
        controller?.attach(
            generation: generation, slot: slot, count: count,
            dmabuf: dmabuf.rawValue, layout: layout, instance: epoch
        )
    }

    override func present(generation: UInt32, slot: UInt32, done: UniqueFD) {
        controller?.present(generation: generation, slot: slot, fence: done.rawValue, instance: epoch)
    }

    override func presentFinished(generation: UInt32, slot: UInt32) {
        controller?.present(generation: generation, slot: slot, fence: nil, instance: epoch)
    }

    override func failed(message: String) {
        FileHandle.standardError.write(Data("BakedScene runner: \(message)\n".utf8))
    }
}

/// Declarative LavaUI view that embeds a live, interactive Vulkan scene rendered
/// by `LavaForgeEngine --play` directly into any Lava app.
public struct BakedScene: View {
    public let controller: BakedSceneController
    public let width: LavaUI.Dimension
    public let height: LavaUI.Dimension
    public let flexGrow: Float
    public let interactive: Bool

    public init(
        controller: BakedSceneController,
        width: LavaUI.Dimension = .auto,
        height: LavaUI.Dimension = .auto,
        flexGrow: Float = 0,
        interactive: Bool = true
    ) {
        self.controller = controller
        self.width = width
        self.height = height
        self.flexGrow = flexGrow
        self.interactive = interactive
    }

    public var body: some View {
        Canvas(
            label: "baked-scene",
            width: width,
            height: height,
            flexGrow: flexGrow,
            paint: paint
        )
        .onAnyPress { _ in
            if interactive {
                controller.pointer(x: 0.5, y: 0.5, kind: 1)
            }
        }
    }

    private func paint(_ list: DrawList, _ frame: CanvasFrame) {
        guard let current = controller.currentFrame() else { return }
        let w = Float(current.frame.width), h = Float(current.frame.height)
        let scale = min(frame.w / max(w, 1), frame.h / max(h, 1))
        let dw = w * scale, dh = h * scale
        list.image(
            textureId: current.frame.textureId,
            x: frame.x + (frame.w - dw) / 2,
            y: frame.y + (frame.h - dh) / 2,
            w: dw, h: dh
        )
        controller.noteDrawn(generation: current.generation)
    }
}
