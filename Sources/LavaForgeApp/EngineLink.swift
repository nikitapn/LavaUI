import Foundation
import LavaClient
import LavaForgeAPI
import LavaForgeCore
import LavaUI
import NPRPC

/// The engine process, and its frames on their way to the compositor.
///
/// The engine draws; this side owns everything the compositor sees. Buffers
/// the engine hands over are attached here, under this app's connection, so
/// that when the engine dies — and a broken script will kill it — nothing it
/// made outlives the app (see idl/forge.npidl).
///
/// Three threads meet here:
///
///   * **the viewport queue** runs `ForgeViewport`, the engine's calls. A
///     frame is answered there: name it to the compositor with its
///     sync_file, which the compositor waits for before it copies, then
///     reply — and the reply gives the buffer back.
///   * **the command queue** makes this side's calls to `ForgeEngine`, one
///     at a time and in order, so the UI loop never waits for the engine.
///   * **the main thread** paints whichever frame is newest, and asks for a
///     new buffer size when the viewport's changes.
///
/// What they share is behind `lock`.
final class EngineLink: @unchecked Sendable {
    enum Status: Equatable {
        case starting
        case running(device: String)
        /// The engine is gone; the string says how.
        case stopped(String)
        /// There is nowhere to show frames: no compositor, or one too old.
        case unsupported(String)
    }

    private let videoHost: (any VideoFrameHost)?
    private let lock = NSLock()
    private var sets = BufferSets()
    /// A set whose buffers are still arriving, by slot.
    private var arriving: (generation: UInt32, count: UInt32, handles: [UInt32: UInt32])?
    /// Replacement sets stay separate until the new renderer presents them.
    private var staged: [UInt32: (generation: UInt32, width: UInt32, height: UInt32, count: UInt32, handles: [UInt32: UInt32])] = [:]
    private var latest: (frame: VideoFrame, generation: UInt32)?
    /// Secondary render target (target == 1): separate Camera Preview window.
    private var previewSets = BufferSets()
    private var previewOpen = false
    private var switchingRenderer = false
    private var previewArriving: (generation: UInt32, count: UInt32, handles: [UInt32: UInt32])?
    private var previewLatest: (frame: VideoFrame, generation: UInt32)?
    private var shownThisSecond = 0
    private var secondStarted = Date()

    /// The running engine: which instance it is, its process, our object for
    /// it, and its object once it has said hello.
    private var epoch = 0
    private var pid: pid_t = 0
    private var viewportObject: UInt64?
    private var engine: ForgeEngine?
    private var target: VideoTarget?

    private var poa: Poa?
    private let viewportQueue = DispatchQueue(label: "lava-forge-viewport")
    private let commandQueue = DispatchQueue(label: "lava-forge-commands")

    /// Main thread, always.
    var onStatus: ((Status) -> Void)?
    var onScene: ((SceneSummary) -> Void)?
    var onTransform: ((Int32, Transform) -> Void)?
    /// An auditioned clip's playhead: node, clip, seconds (below zero: stopped).
    var onClipPlayback: ((Int32, String, Float) -> Void)?
    /// Live CMS mesher stats for a Voxel node.
    var onVoxelStats: ((Int32, ForgeVoxelStats) -> Void)?
    var onWaterIslands: ((Int32, [ForgeWaterIsland]) -> Void)?
    /// Periodic renderer / CPU / memory / CMS / water telemetry for the HUD overlay.
    var onPerfStats: ((ForgePerfStats) -> Void)?
    /// A stamp bake finished: path, error (empty on success), half-size.
    var onSculptStamp: ((String, String, Float) -> Void)?
    /// Player clicked a placed `logic.plc` cabinet in Operate mode.
    var onOpenPlc: ((String) -> Void)?
    /// Player clicked EDIT on a 3D `logic.hmi` touchscreen.
    var onOpenHmi: ((String) -> Void)?
    var onWalkAim: ((UInt8) -> Void)?
    var onShipStatus: ((ShipStatus) -> Void)?
    var onNotice: ((String) -> Void)?
    var onRate: ((Int) -> Void)?

    /// Optional DRM render node override (e.g. `"/dev/dri/renderD129"` for a
    /// discrete GPU). Nil uses the compositor's GPU (`target.renderNode`).
    private var _preferredRenderNode: String?
    var preferredRenderNode: String? {
        get { lock.lock(); defer { lock.unlock() }; return _preferredRenderNode }
        set { lock.lock(); _preferredRenderNode = newValue; lock.unlock() }
    }

    /// Main-thread preference applied when the engine creates its Vulkan device.
    var rayTracingEnabled = true

    init(host: any GPUResourceHost) {
        videoHost = host as? any VideoFrameHost
    }

    // MARK: - Process

    /// Starts an engine. Main thread — and it must stay the main thread: the
    /// engine asks the kernel to signal it when its parent *thread* exits.
    func start() {
        guard let videoHost, let target = videoHost.videoTarget() else {
            post(.unsupported(
                "The viewport needs the Lava compositor. Run LavaForge with LAVA_CLIENT=1."
            ))
            return
        }
        let reference: String
        let oid: UInt64
        let instance: Int
        do {
            // The process's one runtime, the one the compositor connection
            // already made: NPRPC refuses a second.
            let rpc = try ClientRpcRuntime.start()
            if poa == nil {
                // Executed on a serial queue of our own, not on the transport
                // thread: a `Present` blocks on a GPU fence and on the
                // compositor, and the transport must stay free meanwhile.
                poa = try rpc.createPoa(maxObjects: 16, dispatch: .queue(viewportQueue))
            }
            lock.lock()
            epoch += 1
            instance = epoch
            lock.unlock()
            let id = try poa!.activateObject(ViewportServant(link: self, epoch: instance), flags: .shm)
            guard let made = ForgeReference.string(for: id) else {
                throw ForgeCallError.timedOut
            }
            reference = made
            oid = id.object_id
        } catch {
            post(.stopped("Could not offer the engine a viewport: \(error)"))
            return
        }

        let engine = Self.enginePath()
        guard let child = spawn(engine, arguments: ["--viewport", reference]) else {
            poa?.deactivateObject(oid)
            post(.stopped("Could not start \(engine)."))
            return
        }
        lock.lock()
        pid = child
        viewportObject = oid
        self.target = target
        lock.unlock()
        post(.starting)

        // NPRPC says nothing when a peer goes, so a thread waits on the
        // process itself.
        let waiter = Thread { [self] in
            var status: Int32 = 0
            waitpid(child, &status, 0)
            engineStopped(instance: instance, status: status)
        }
        waiter.name = "lava-forge-waitpid"
        waiter.start()
    }

    /// Main thread. Kills the engine; its waiter retires it and starts the
    /// next, so the two never hold buffers on the compositor at once.
    func restart() {
        lock.lock()
        let running = pid
        lock.unlock()
        guard running > 0 else {
            start()
            return
        }
        restartWhenStopped = true
        // A kill rather than a call, because a wedged engine answers none.
        kill(running, SIGKILL)
    }

    private var restartWhenStopped = false

    private static func enginePath() -> String {
        if let explicit = ProcessInfo.processInfo.environment["LAVA_FORGE_ENGINE"] {
            return explicit
        }
        let me = (try? FileManager.default.destinationOfSymbolicLink(atPath: "/proc/self/exe"))
            ?? CommandLine.arguments[0]
        return (me as NSString).deletingLastPathComponent + "/LavaForgeEngine"
    }

    /// Starts the engine with its stderr on a pipe of ours, so that what a
    /// dying script said reaches the window (`lastWords`). Everything is
    /// passed on to our own stderr as well.
    private func spawn(_ path: String, arguments: [String]) -> pid_t? {
        let args = [path] + arguments
        var argv: [UnsafeMutablePointer<CChar>?] = args.map { strdup($0) } + [nil]
        // A crash backtrace that is quick to write: the crashed thread,
        // symbolicated without inlined frames. The full one took 11 s in a
        // debug build, with the viewport frozen on its last frame and the
        // app none the wiser until it ended. A user's own setting wins.
        var env = ProcessInfo.processInfo.environment
        env["LAVA_FORGE_NO_RT"] = rayTracingEnabled ? nil : "1"
        if env["SWIFT_BACKTRACE"] == nil {
            env["SWIFT_BACKTRACE"] = "enable=yes,interactive=no,color=no,threads=crashed,"
                + "registers=none,images=none,symbolicate=fast"
        }
        var envp: [UnsafeMutablePointer<CChar>?] = env.map { strdup("\($0.key)=\($0.value)") } + [nil]
        defer {
            for arg in argv { free(arg) }
            for item in envp { free(item) }
        }

        var pipe: [Int32] = [-1, -1]
        guard pipe2(&pipe, O_CLOEXEC) == 0 else { return nil }
        lock.lock()
        stderrTail = []
        lock.unlock()
        var actions = posix_spawn_file_actions_t()
        posix_spawn_file_actions_init(&actions)
        defer { posix_spawn_file_actions_destroy(&actions) }
        // dup2 clears close-on-exec on the copy, so only fd 2 survives.
        posix_spawn_file_actions_adddup2(&actions, pipe[1], 2)

        var child: pid_t = 0
        let spawned = posix_spawn(&child, path, &actions, nil, &argv, &envp) == 0
        close(pipe[1])
        guard spawned else {
            close(pipe[0])
            return nil
        }
        let readEnd = pipe[0]
        let reader = Thread { [self] in readStderr(readEnd) }
        reader.name = "lava-forge-engine-stderr"
        reader.start()
        return child
    }

    /// The engine's last lines, newest last.
    private var stderrTail: [String] = []

    /// Until every writer is gone — the engine, and the backtracer it runs.
    private func readStderr(_ fd: Int32) {
        defer { close(fd) }
        var pending = [UInt8]()
        var chunk = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = read(fd, &chunk, chunk.count)
            if n < 0, errno == EINTR { continue }
            guard n > 0 else { break }
            FileHandle.standardError.write(Data(chunk[0..<n]))
            pending += chunk[0..<n]
            while let newline = pending.firstIndex(of: 10) {
                let line = String(decoding: pending[..<newline], as: UTF8.self)
                pending.removeSubrange(...newline)
                lock.lock()
                stderrTail.append(line)
                if stderrTail.count > 60 { stderrTail.removeFirst(stderrTail.count - 60) }
                lock.unlock()
            }
        }
    }

    /// What Swift printed when it trapped — `…/Scripts.swift:58: Fatal error:
    /// Pulse broke` — from the end of the engine's stderr.
    private func lastWords() -> String? {
        lock.lock()
        defer { lock.unlock() }
        guard let line = stderrTail.last(where: { $0.contains("Fatal error:") }) else { return nil }
        // The path as far as the file's name.
        guard let colon = line.range(of: ": Fatal error:") else { return line }
        let place = line[..<colon.lowerBound]
        let file = place.split(separator: "/").last.map(String.init) ?? String(place)
        return file + line[colon.lowerBound...]
    }

    private func engineStopped(instance: Int, status: Int32) {
        let how: String
        // WIFEXITED / WTERMSIG are macros; this is what they expand to.
        if status & 0x7f == 0 {
            how = "The engine exited (status \((status >> 8) & 0xff))."
        } else {
            let signal = status & 0x7f
            let name = strsignal(signal).map { String(cString: $0) } ?? "signal \(signal)"
            how = "The engine stopped: \(name)."
                + (lastWords().map { " \($0)." } ?? "")
        }
        lock.lock()
        let oid = viewportObject
        latest = nil
        previewLatest = nil
        engine = nil
        pid = 0
        viewportObject = nil
        lock.unlock()
        // Calls it made and we have not run yet now fail for it rather than
        // reaching the next engine's object; `ViewportServant` also checks
        // the epoch for the ones already queued.
        if let oid { poa?.deactivateObject(oid) }

        MainQueue.async { [self] in
            ViewInvalidation.markNeedsRedraw()
            // Registered from main-queue work, so it runs after the frame
            // about to be drawn — the first that names none of these textures.
            FrameTasks.after { [self] in
                lock.lock()
                var gone = sets.reset()
                if let partial = arriving { gone += partial.handles.values }
                arriving = nil
                gone += previewSets.reset()
                if let partial = previewArriving { gone += partial.handles.values }
                previewArriving = nil
                gone += staged.values.flatMap { $0.handles.values }
                staged.removeAll()
                lock.unlock()
                for handle in gone { videoHost?.detachVideoBuffer(handle) }
                if restartWhenStopped {
                    restartWhenStopped = false
                    start()
                } else {
                    post(.stopped(how))
                }
            }
        }
        _ = instance
    }

    // MARK: - Calls to the engine

    /// Queues a call to the engine, in order with every other.
    func send(_ what: String, _ call: @escaping @Sendable (ForgeEngine) async throws -> Void) {
        lock.lock()
        let engine = engine
        lock.unlock()
        guard let engine else { return }
        commandQueue.async { [self] in
            do {
                try blockingCall(timeout: 5) { try await call(engine) }
            } catch let failure as EngineFailure {
                notice(failure.message)
            } catch {
                // Usually the engine has just gone; its waiter says so.
                FileHandle.standardError.write(Data("LavaForge: \(what) failed: \(error)\n".utf8))
            }
        }
    }

    func setRayTracing(_ enabled: Bool, completion: @escaping @Sendable (String?) -> Void) {
        lock.lock()
        guard let engine else {
            lock.unlock()
            completion("The engine is unavailable.")
            return
        }
        switchingRenderer = true
        let instance = epoch
        lock.unlock()
        commandQueue.async { [self] in
            let failure: String?
            do {
                try blockingCall(timeout: 65) { try await engine.setRayTracing(enabled: enabled) }
                failure = nil
            } catch let error as EngineFailure {
                failure = error.message
            } catch {
                failure = "Could not switch ray tracing: \(error)"
            }
            MainQueue.async { [self] in
                lock.lock()
                switchingRenderer = false
                let current = instance == epoch && pid != 0
                lock.unlock()
                completion(current ? failure : "The engine stopped during the ray tracing switch.")
                ViewInvalidation.markNeedsRedraw()
            }
        }
    }

    /// Sends a PLC control action (`"deploy"`, `"stop"`, `"status"`, `"clear_console"`)
    /// to the engine and delivers the JSON status snapshot on the main thread.
    func plcAction(
        action: String,
        controllerId: String,
        source: String,
        completion: @escaping @Sendable (String?) -> Void
    ) {
        lock.lock()
        let engine = engine
        lock.unlock()
        guard let engine else {
            MainQueue.async {
                completion(nil)
                ViewInvalidation.markNeedsRedraw()
            }
            return
        }
        commandQueue.async {
            let reply: String?
            do {
                reply = try blockingCall(timeout: 15) {
                    try await engine.plcAction(action: action, controllerId: controllerId, source: source)
                }
            } catch {
                FileHandle.standardError.write(Data("LavaForge: PlcAction(\(action)) failed: \(error)\n".utf8))
                reply = nil
            }
            MainQueue.async {
                completion(reply)
                ViewInvalidation.markNeedsRedraw()
            }
        }
    }

    func hmiAction(
        action: String,
        panelId: String,
        payload: String,
        completion: @escaping @Sendable (String?) -> Void
    ) {
        lock.lock()
        let engine = engine
        lock.unlock()
        guard let engine else {
            MainQueue.async {
                completion(nil)
                ViewInvalidation.markNeedsRedraw()
            }
            return
        }
        commandQueue.async {
            let reply: String?
            do {
                reply = try blockingCall(timeout: 10) {
                    try await engine.hmiAction(action: action, panelId: panelId, payload: payload)
                }
            } catch {
                FileHandle.standardError.write(Data("LavaForge: HmiAction(\(action)) failed: \(error)\n".utf8))
                reply = nil
            }
            MainQueue.async {
                completion(reply)
                ViewInvalidation.markNeedsRedraw()
            }
        }
    }

    /// An `[unreliable]` call, sent from the calling thread at once.
    ///
    /// Nothing comes back, so it need not wait its turn on the command queue,
    /// where a `LoadScripts` or `Resize` in progress would hold a drag's
    /// motion until it finished. It can overtake a reliable call still queued
    /// there — a pick on release ahead of the drag's last motion is not
    /// possible, since motion stops before the release is sent.
    func sendUnreliable(_ call: (ForgeEngine) -> Void) {
        lock.lock()
        let engine = engine
        lock.unlock()
        guard let engine else { return }
        call(engine)
    }

    // MARK: - The engine's calls (viewport queue)

    fileprivate func isCurrent(_ instance: Int) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return instance == epoch && pid != 0
    }

    fileprivate func hello(engine reference: String, instance: Int) {
        guard isCurrent(instance),
              let proxy = ForgeReference.connect(reference, as: ForgeEngine.self, timeoutMs: 60000)
        else { return }
        lock.lock()
        engine = proxy
        let target = target
        let preferred = _preferredRenderNode
        lock.unlock()
        guard let target else { return }
        let renderNode = preferred ?? target.renderNode
        // Cross-GPU PRIME dma-buf handover requires a vendor-neutral modifier:
        // DRM_FORMAT_MOD_LINEAR (0). Tiled modifiers only match same-GPU.
        let modifiers: [UInt64] = (renderNode != target.renderNode && target.modifiers.contains(0))
            ? [0]
            : target.modifiers
        commandQueue.async { [self] in
            do {
                let device = try blockingCall(timeout: 10) {
                    try await proxy.start(renderNode: renderNode, modifiers: modifiers)
                }
                post(.running(device: device))
                // The next paint asks for buffers at the viewport's size.
                MainQueue.async { ViewInvalidation.markNeedsRedraw() }
            } catch let failure as EngineFailure {
                post(.stopped(failure.message))
            } catch {
                post(.stopped("The engine did not start: \(error)"))
            }
        }
    }

    fileprivate func attach(target: UInt32, generation: UInt32, slot: UInt32, count: UInt32,
                            dmabuf: Int32, layout: ForgeBufferLayout, staged isStaged: Bool, instance: Int) -> Bool {
        guard isCurrent(instance), let videoHost else { return false }
        if isStaged {
            lock.lock()
            let previous = staged[target]
            let retiring = target == 1 ? previewSets.retiring : sets.retiring
            let canAttach = (target != 1 || previewOpen)
                && retiring.isEmpty && (previous == nil || previous?.generation == generation)
            lock.unlock()
            guard canAttach else { return false }
        }
        let wanted = VideoBufferLayout(
            width: layout.width, height: layout.height, fourcc: layout.fourcc,
            modifier: layout.modifier, offset: layout.planeOffset, stride: layout.stride
        )
        let handle = videoHost.attachVideoBuffer(fd: dmabuf, layout: wanted)

        lock.lock()
        if isStaged {
            if target == 1 && !previewOpen {
                lock.unlock()
                if let handle { videoHost.detachVideoBuffer(handle) }
                return false
            }
            if let handle {
                staged[target, default: (generation, layout.width, layout.height, count, [:])].handles[slot] = handle
            }
            lock.unlock()
            return handle != nil
        }
        let isPreview = target == 1
        var curArriving = isPreview ? previewArriving : arriving
        if curArriving?.generation != generation { curArriving = (generation, count, [:]) }
        guard let handle else {
            let partial = Array(curArriving?.handles.values ?? [:].values)
            if isPreview {
                previewArriving = nil
                previewSets.requestFailed()
            } else {
                arriving = nil
                sets.requestFailed()
            }
            lock.unlock()
            for made in partial { videoHost.detachVideoBuffer(made) }
            notice("The compositor refused a \(layout.width)×\(layout.height) frame buffer.")
            return false
        }
        curArriving!.handles[slot] = handle
        var done: BufferSets.Set?
        if curArriving!.handles.count == Int(count) {
            let handles = (0..<count).compactMap { curArriving!.handles[$0] }
            done = .init(generation: generation, handles: handles, width: layout.width, height: layout.height)
            curArriving = nil
        }
        if isPreview {
            previewArriving = curArriving
            if let done { previewSets.arrived(done) }
        } else {
            arriving = curArriving
            if let done { sets.arrived(done) }
        }
        let superseded = done == nil ? nil : staged.removeValue(forKey: target)
        lock.unlock()
        if let superseded {
            for handle in superseded.handles.values { videoHost.detachVideoBuffer(handle) }
        }
        return true
    }

    fileprivate func discardStagedBuffers(target: UInt32, generation: UInt32, instance: Int) {
        guard isCurrent(instance) else { return }
        lock.lock()
        let discarded = staged[target]?.generation == generation ? staged.removeValue(forKey: target) : nil
        lock.unlock()
        if let discarded {
            for handle in discarded.handles.values { videoHost?.detachVideoBuffer(handle) }
        }
    }

    fileprivate func present(target: UInt32, generation: UInt32, slot: UInt32, fence: Int32?, instance: Int) {
        guard isCurrent(instance) else { return }
        let isPreview = target == 1
        lock.lock()
        let replacement = staged[target]
        let stagedSet: BufferSets.Set?
        if let replacement, replacement.generation == generation,
           replacement.handles.count == Int(replacement.count) {
            stagedSet = .init(generation: generation,
                              handles: (0..<replacement.count).compactMap { replacement.handles[$0] },
                              width: replacement.width, height: replacement.height)
        } else {
            stagedSet = nil
        }
        let handle = stagedSet.flatMap { slot < $0.handles.count ? $0.handles[Int(slot)] : nil }
            ?? (isPreview ? previewSets.handle(generation: generation, index: slot)
                          : sets.handle(generation: generation, index: slot))
        lock.unlock()
        guard let handle, let videoHost else { return }
        let shown = fence.map { videoHost.showVideoBuffer(handle, ready: $0) }
            ?? videoHost.showVideoBuffer(handle)
        guard let frame = shown else { return }
        var rate: Int?
        lock.lock()
        if isPreview && !previewOpen {
            lock.unlock()
            return
        }
        if let stagedSet, staged[target]?.generation == generation {
            staged.removeValue(forKey: target)
            if isPreview { previewSets.arrived(stagedSet) } else { sets.arrived(stagedSet) }
        }
        if isPreview {
            previewLatest = (frame, generation)
        } else {
            latest = (frame, generation)
            shownThisSecond += 1
            let now = Date()
            if now.timeIntervalSince(secondStarted) >= 1 {
                rate = shownThisSecond
                shownThisSecond = 0
                secondStarted = now
            }
        }
        lock.unlock()
        MainQueue.async { [self, rate] in
            ViewInvalidation.markNeedsRedraw()
            if let rate { onRate?(rate) }
        }
    }

    fileprivate func sceneChanged(_ scene: ForgeScene, instance: Int) {
        guard isCurrent(instance) else { return }
        let summary = SceneSummary(scene)
        MainQueue.async { [self] in onScene?(summary) }
    }

    fileprivate func transformChanged(node: Int32, _ transform: ForgeTransform, instance: Int) {
        guard isCurrent(instance) else { return }
        let value = Transform(transform)
        MainQueue.async { [self] in onTransform?(node, value) }
    }

    fileprivate func clipPlayback(node: Int32, clip: String, time: Float, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onClipPlayback?(node, clip, time) }
    }

    fileprivate func voxelStats(node: Int32, _ stats: ForgeVoxelStats, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onVoxelStats?(node, stats) }
    }

    fileprivate func waterIslands(node: Int32, _ islands: [ForgeWaterIsland], instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onWaterIslands?(node, islands) }
    }

    fileprivate func perfStats(_ stats: ForgePerfStats, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onPerfStats?(stats) }
    }

    fileprivate func sculptStampLoaded(path: String, error: String, size: Float, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onSculptStamp?(path, error, size) }
    }

    fileprivate func shipStatus(_ status: ShipStatus, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onShipStatus?(status) }
    }

    fileprivate func openPlc(controllerId: String, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onOpenPlc?(controllerId) }
    }

    fileprivate func openHmi(panelId: String, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onOpenHmi?(panelId) }
    }

    fileprivate func walkAim(state: UInt8, instance: Int) {
        guard isCurrent(instance) else { return }
        MainQueue.async { [self] in onWalkAim?(state) }
    }

    fileprivate func notice(_ message: String) {
        MainQueue.async { [self] in onNotice?(message) }
    }

    // MARK: - Main thread

    /// The newest frame for `target` (0 = main viewport, 1 = camera preview).
    func currentFrame(target: UInt32 = 0) -> (frame: VideoFrame, generation: UInt32)? {
        lock.lock()
        defer { lock.unlock() }
        return target == 1 ? previewLatest : latest
    }

    /// Paint drew a frame of `generation` on `target`. Once presented, older
    /// buffer sets are named by nothing and can be detached.
    func noteDrawn(target: UInt32 = 0, generation: UInt32) {
        FrameTasks.after { [self] in
            lock.lock()
            let gone = target == 1
                ? previewSets.presented(generation: generation)
                : sets.presented(generation: generation)
            lock.unlock()
            for handle in gone { videoHost?.detachVideoBuffer(handle) }
        }
    }

    func beginPreview() {
        lock.lock()
        previewOpen = true
        lock.unlock()
    }

    /// Clears the preview target's cached frame and detaches its buffers when
    /// the Camera Preview window closes.
    func clearPreview() {
        lock.lock()
        previewOpen = false
        previewLatest = nil
        lock.unlock()
        FrameTasks.after { [self] in
            lock.lock()
            var gone = previewSets.reset()
            if let partial = previewArriving { gone += partial.handles.values }
            if let replacement = staged.removeValue(forKey: 1) { gone += replacement.handles.values }
            previewArriving = nil
            lock.unlock()
            for handle in gone { videoHost?.detachVideoBuffer(handle) }
        }
    }

    /// The viewport's size in pixels; every paint calls it, and only a change
    /// the buffer book allows reaches the engine.
    func setSize(width: Float, height: Float) {
        lock.lock()
        let hasEngine = engine != nil && !switchingRenderer && staged[0] == nil
        let wanted = hasEngine
            ? sets.request(width: UInt32(max(0, width.rounded())), height: UInt32(max(0, height.rounded())))
            : nil
        lock.unlock()
        guard let wanted else { return }
        send("Resize") { [self] engine in
            do {
                try await engine.resize(width: wanted.width, height: wanted.height)
            } catch {
                resizeFailed()
                throw error
            }
        }
    }

    /// The next paint asks again.
    private func resizeFailed() {
        lock.lock()
        sets.requestFailed()
        lock.unlock()
    }

    private func post(_ status: Status) {
        if Thread.isMainThread {
            onStatus?(status)
        } else {
            MainQueue.async { [self] in onStatus?(status) }
        }
    }
}

/// `ForgeViewport`: one per engine started, run on the viewport queue.
///
/// The epoch is which engine this object was made for. A call from an engine
/// that has since been replaced does nothing — above all, it attaches nothing,
/// since no one would ever detach it.
private final class ViewportServant: ForgeViewportServant, @unchecked Sendable {
    private weak var link: EngineLink?
    private let epoch: Int

    init(link: EngineLink, epoch: Int) {
        self.link = link
        self.epoch = epoch
        super.init()
    }

    override func hello(engine: String) {
        link?.hello(engine: engine, instance: epoch)
    }

    override func attachBuffer(target: UInt32, generation: UInt32, slot: UInt32, count: UInt32,
                               dmabuf: UniqueFD, layout: ForgeBufferLayout, staged: Bool) -> Bool {
        link?.attach(target: target, generation: generation, slot: slot, count: count,
                     dmabuf: dmabuf.rawValue, layout: layout, staged: staged, instance: epoch) ?? false
    }

    override func discardStagedBuffers(target: UInt32, generation: UInt32) {
        link?.discardStagedBuffers(target: target, generation: generation, instance: epoch)
    }

    override func present(target: UInt32, generation: UInt32, slot: UInt32, done: UniqueFD) {
        link?.present(target: target, generation: generation, slot: slot, fence: done.rawValue, instance: epoch)
    }

    override func presentFinished(target: UInt32, generation: UInt32, slot: UInt32) {
        link?.present(target: target, generation: generation, slot: slot, fence: nil, instance: epoch)
    }

    override func sceneChanged(scene: ForgeScene) {
        link?.sceneChanged(scene, instance: epoch)
    }

    override func transformChanged(node: Int32, transform: ForgeTransform) {
        link?.transformChanged(node: node, transform, instance: epoch)
    }

    override func failed(message: String) {
        link?.notice(message)
    }

    override func clipPlayback(node: Int32, clip: String, time: Float) {
        link?.clipPlayback(node: node, clip: clip, time: time, instance: epoch)
    }

    override func voxelStats(node: Int32, stats: ForgeVoxelStats) {
        link?.voxelStats(node: node, stats, instance: epoch)
    }

    override func waterIslands(node: Int32, islands: [ForgeWaterIsland]) {
        link?.waterIslands(node: node, islands, instance: epoch)
    }

    override func perfStats(stats: ForgePerfStats) {
        link?.perfStats(stats, instance: epoch)
    }

    override func sculptStampLoaded(path: String, error: String, size: Float) {
        link?.sculptStampLoaded(path: path, error: error, size: size, instance: epoch)
    }

    override func shipStatus(speed: Float, height: Float, world: String) {
        link?.shipStatus(ShipStatus(speed: speed, height: height, world: world), instance: epoch)
    }

    override func openPlc(controllerId: String) {
        link?.openPlc(controllerId: controllerId, instance: epoch)
    }

    override func openHmi(panelId: String) {
        link?.openHmi(panelId: panelId, instance: epoch)
    }

    override func walkAim(state: UInt8) {
        link?.walkAim(state: state, instance: epoch)
    }
}

/// How a flight goes (`ShipStatus` in the IDL): m/s and metres.
struct ShipStatus: Equatable, Sendable {
    var speed: Float
    var height: Float
    var world: String
}
