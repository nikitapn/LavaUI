import Dispatch
import Foundation
import LavaSystem
import LavaExtensionProtocol
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
@_spi(Fuzzing) internal import WasmKit
internal import WasmKitWASI

/// A WASM extension model running inside a bounded WasmKit store (ADR 004).
///
/// Engine-free (no `LavaUI`, no Vulkan/GLFW) so the exact same runtime runs
/// inside `LavaEditor` for local workspaces and inside `LavaEditorHost` on
/// headless remote servers.
///
/// The guest's imports are `lava_model_v1` (`Sources/CLavaModelHost`) and WASI
/// with no preopened directories. Its exports are:
/// - `lava_start()`
/// - `lava_alloc(length: i32) -> i32`, `lava_free(ptr: i32, length: i32)`
/// - `lava_event(kind: i32, handle: i32, value: i64, ptr: i32, length: i32)`
///
/// All calls into the guest run on one serial queue; blocking work (child
/// process I/O, timers) runs on host threads and posts events back.
public final class ModelGuest: @unchecked Sendable {
    public struct Limits: Equatable, Sendable {
        /// Longest any single event delivery may run inside the guest.
        public var callSeconds: Double
        /// Longest instantiation and `lava_start` may run.
        public var startSeconds: Double
        /// Maximum linear memory the guest may grow to.
        public var memoryBytes: Int
        /// Maximum table elements.
        public var tableElements: Int
        /// Maximum concurrent child processes a single model may spawn.
        public var maxProcesses: Int

        public init(callSeconds: Double = 2, startSeconds: Double = 5, memoryBytes: Int = 256 << 20,
                    tableElements: Int = 1 << 20, maxProcesses: Int = 8) {
            self.callSeconds = callSeconds
            self.startSeconds = startSeconds
            self.memoryBytes = memoryBytes
            self.tableElements = tableElements
            self.maxProcesses = maxProcesses
        }

        public static let standard: Limits = {
            #if DEBUG
            Limits(callSeconds: 20, startSeconds: 50)
            #else
            Limits()
            #endif
        }()
    }

    public enum Failure: Error, Equatable, CustomStringConvertible, Sendable {
        case missingExport(String)
        case trapped(String)
        case timedOut(seconds: Double)
        case outOfMemory(limitBytes: Int)
        case closed

        public var description: String {
            switch self {
            case .missingExport(let name): "the model exports no \(name)"
            case .trapped(let message): "the model trapped: \(message)"
            case .timedOut(let seconds):
                "the model ran for more than \(seconds < 1 ? "\(Int(seconds * 1000)) ms" : "\(Int(seconds)) s") without returning"
            case .outOfMemory(let limit): "the model wanted more than \(limit >> 20) MiB of memory"
            case .closed: "the model was stopped"
            }
        }
    }

    public static let maximumChannelMessageBytes = 4 << 20
    private static let maximumQueuedMessages = 256
    private static let maximumQueuedBytes = 8 << 20
    private static let tickSeconds = 0.01
    private static let ignoreSigpipe: Void = { signal(SIGPIPE, SIG_IGN) }()

    private enum EventKind: Int32 {
        case stdout = 1
        case stderr = 2
        case exited = 3
        case writable = 4
        case timer = 5
        case channelMessage = 6
        case channelReset = 7
        case fileRead = 8
        case fileWritten = 9
        case fileListed = 10
        case invoke = 11
        case fileStatus = 12
        case fileChanged = 13
    }

    /// The largest request or answer of an editor invocation: an 8 MiB
    /// document and its edits, with room for the encoding.
    public static let maximumInvocationBytes = 20 << 20
    /// Invocations a model may have unanswered at once.
    public static let maximumInvocations = 16
    private var pendingInvocations: Set<Int32> = []

    /// File requests a model may have in flight at once.
    public static let maximumFileRequests = 16
    /// File watches a model may hold at once.
    public static let maximumWatches = 32
    /// Folders a model's watches may cover together: each is an inotify
    /// watch, from a per-user limit shared with every other program.
    public static let maximumWatchedFolders = 256
    /// Editor actions a model may ask for in a burst, and how many a second
    /// after that: enough for a click, not for a loop opening tabs.
    static let editorActionBurst = 10.0
    static let editorActionsPerSecond = 4.0
    /// The longest notice, in bytes.
    public static let maximumNoticeBytes = 1000

    public let limits: Limits
    /// Where `file_read`, `file_write`, `file_list` and `open_file` may go.
    public let scope: WorkspaceScope
    private let fileQueue = DispatchQueue(label: "lavaeditor.model-files", qos: .utility, attributes: .concurrent)
    private var fileRequests = 0
    private var nextFileRequest: Int32 = 1
    private var actionTokens = ModelGuest.editorActionBurst
    private var actionRefilled = DispatchTime.now()
    public let workspaceRoot: String
    private let processEnvironment: [String: String]?

    private let queue = DispatchQueue(label: "lavaeditor.model-guest", qos: .userInitiated)
    private let stateLock = NSLock()
    private var stoppedFailure: Failure?
    private var closed = false
    private var queuedChannel: [[UInt8]] = []
    private var queuedChannelBytes = 0
    private var drainScheduled = false

    private let store: Store
    private let limiter: Limiter
    private let ticker: DispatchSourceTimer
    private let instance: Instance
    private let wasi: WASIBridgeToHost
    private let memory: Memory?
    private let fnStart: Function
    private let fnAlloc: Function
    private let fnFree: Function
    private let fnEvent: Function
    private let link: Link

    private var processes: [Int32: HostedProcess] = [:]
    /// Confined to `queue`, as `processes` is.
    private var watches: [Int32: FileWatch] = [:]
    private var nextWatch: Int32 = 1
    private let watchBudget = WatchBudget(limit: ModelGuest.maximumWatchedFolders)
    private var nextHandle: Int32 = 1
    private var nextTimer: Int32 = 1

    private let onMessage: @Sendable ([UInt8]) -> Void
    private let onLog: (@Sendable (GuestLogLine) -> Void)?
    /// The guest's stdout and stderr; drained after each call, on the queue.
    private let output: GuestOutput
    private let onStopped: (@Sendable (Failure) -> Void)?
    private let onExit: (@Sendable (Int32) -> Void)?
    private let onEditorAction: (@Sendable (ModelEditorAction) -> Void)?
    private let onReply: (@Sendable (Int32, [UInt8]) -> Void)?

    public var isStopped: Bool {
        stateLock.withLock { stoppedFailure != nil || closed }
    }

    public init(
        wasm: [UInt8],
        workspaceRoot: String,
        environment: [String: String]? = nil,
        limits: Limits = .standard,
        onMessage: @escaping @Sendable ([UInt8]) -> Void = { _ in },
        onLog: (@Sendable (GuestLogLine) -> Void)? = nil,
        onStopped: (@Sendable (Failure) -> Void)? = nil,
        onExit: (@Sendable (Int32) -> Void)? = nil,
        onEditorAction: (@Sendable (ModelEditorAction) -> Void)? = nil,
        onReply: (@Sendable (Int32, [UInt8]) -> Void)? = nil
    ) throws {
        _ = Self.ignoreSigpipe
        self.limits = limits
        self.workspaceRoot = workspaceRoot
        self.processEnvironment = environment
        self.onMessage = onMessage
        self.onLog = onLog
        self.onStopped = onStopped
        self.onExit = onExit
        self.onEditorAction = onEditorAction
        self.onReply = onReply
        self.scope = WorkspaceScope(root: workspaceRoot)

        let engine = Engine(configuration: EngineConfiguration(epochInterruption: true))
        let store = Store(engine: engine)
        let limiter = Limiter(limits)
        store.resourceLimiter = limiter
        self.store = store
        self.limiter = limiter

        let epoch = engine.epochTicker
        let ticker = DispatchSource.makeTimerSource(queue: DispatchQueue(label: "lavaeditor.model-epoch"))
        let tick = DispatchTimeInterval.milliseconds(Int(Self.tickSeconds * 1000))
        ticker.schedule(deadline: .now() + tick, repeating: tick, leeway: .milliseconds(2))
        ticker.setEventHandler { epoch.increment() }
        ticker.resume()
        self.ticker = ticker

        var imports = Imports()
        let output: GuestOutput
        let wasi: WASIBridgeToHost
        do {
            output = try GuestOutput()
            wasi = try WASIBridgeToHost(args: ["model"], environment: [:], preopens: [WASIBridgeToHost.Preopen](),
                                        stdin: output.stdin, stdout: output.stdout, stderr: output.stderr)
        } catch {
            ticker.cancel()
            throw error
        }
        self.output = output
        wasi.link(to: &imports, store: store)

        let link = Link(workspaceRoot: Array(workspaceRoot.utf8))
        self.link = link
        Self.define(&imports, store: store, link: link)

        let instance: Instance
        let fnStart: Function, fnAlloc: Function, fnFree: Function, fnEvent: Function
        do {
            Self.arm(store, seconds: limits.startSeconds)
            instance = try parseWasm(bytes: wasm).instantiate(store: store, imports: imports)
            guard let s = instance.exports[function: "lava_start"] else { throw Failure.missingExport("lava_start") }
            guard let a = instance.exports[function: "lava_alloc"] else { throw Failure.missingExport("lava_alloc") }
            guard let f = instance.exports[function: "lava_free"] else { throw Failure.missingExport("lava_free") }
            guard let e = instance.exports[function: "lava_event"] else { throw Failure.missingExport("lava_event") }
            (fnStart, fnAlloc, fnFree, fnEvent) = (s, a, f, e)
            try wasi.initialize(instance)
        } catch {
            try? wasi.close()
            ticker.cancel()
            throw Self.classify(error, limits: limits, limiter: limiter, seconds: limits.startSeconds)
        }

        self.wasi = wasi
        self.instance = instance
        self.memory = instance.exports[memory: "memory"]
        self.fnStart = fnStart
        self.fnAlloc = fnAlloc
        self.fnFree = fnFree
        self.fnEvent = fnEvent
        link.memory = memory

        link.onLog = { [weak self] text in self?.onLog?(GuestLogLine(.log, text)) }
        link.onProcessStart = { [weak self] argv in self?.startProcess(argv) ?? -1 }
        link.onProcessStartEx = { [weak self] argv, directory, changes, flags in
            self?.startProcess(argv, directory: directory, changes: changes, inherit: flags & 1 == 0) ?? -EINVAL
        }
        link.onEnvironment = { [weak self] in
            guard let self else { return [] }
            return Array(self.inheritedEnvironment.sorted { $0.key < $1.key }
                .map { "\($0.key)=\($0.value)" }.joined(separator: "\0").utf8)
        }
        link.onProcessWrite = { [weak self] handle, data in self?.processes[handle]?.write(data) ?? -1 }
        link.onProcessCloseInput = { [weak self] handle in _ = self?.processes[handle]?.write(nil) }
        link.onProcessStop = { [weak self] handle in self?.stopProcess(handle) }
        link.onTimerStart = { [weak self] ns in self?.startTimer(nanoseconds: ns) ?? -1 }
        link.onChannelSend = { [weak self] bytes in
            guard let self, !self.isStopped else { return -1 }
            self.onMessage(bytes)
            return 0
        }
        link.onFinish = { [weak self] status in self?.onExit?(status) }
        link.onFileRead = { [weak self] path in
            self?.startFileRequest(.fileRead) { $0.read(path) } ?? -1
        }
        link.onFileWrite = { [weak self] path, bytes in
            self?.startFileRequest(.fileWritten) { $0.write(path, bytes).map { [] } } ?? -1
        }
        link.onFileList = { [weak self] path in
            self?.startFileRequest(.fileListed) { $0.list(path).map { Array($0.joined(separator: "\0").utf8) } } ?? -1
        }
        link.onFileStat = { [weak self] path in
            self?.startFileRequest(.fileStatus) { $0.status(path).map(\.encoded) } ?? -1
        }
        link.onFileReadRange = { [weak self] path, offset, length, expecting in
            self?.startFileRequest(.fileRead) { $0.read(path, offset: offset, length: length, expecting: expecting) } ?? -1
        }
        link.onFileListStatus = { [weak self] path in
            self?.startFileRequest(.fileListed) { $0.listWithStatus(path).map(FileListEntry.encode) } ?? -1
        }
        link.onWatchStart = { [weak self] paths, flags, globs, latency in
            self?.startWatch(paths, recursive: flags & 1 != 0, globs: globs, latencyMilliseconds: latency) ?? -EINVAL
        }
        link.onWatchStop = { [weak self] handle in self?.watches.removeValue(forKey: handle)?.stop() }
        link.onOpenFile = { [weak self] path, line, column in self?.openFile(path, line: line, column: column) ?? -1 }
        link.onNotice = { [weak self] text in self?.notice(text) ?? -1 }
        link.onConfigureServer = { [weak self] name, overlay in self?.configureServer(name, overlay: overlay) ?? -1 }
        link.onSettingsSet = { [weak self] key, value, file in self?.setSetting(key, value: value, file: file) ?? -1 }
        link.onPrompt = { [weak self] request in self?.prompt(request) ?? -1 }
        link.onReply = { [weak self] id, bytes in self?.reply(id, bytes) ?? -1 }
    }

    deinit {
        ticker.cancel()
        for process in processes.values { process.terminate() }
        processes.removeAll()
        for watch in watches.values { watch.stop() }
        watches.removeAll()
        try? wasi.close()
    }

    /// Runs `lava_start` asynchronously on the model's serial queue.
    public func start() {
        queue.async { [weak self] in
            guard let self, !self.isStopped else { return }
            self.runGuarded(seconds: self.limits.startSeconds) {
                _ = try self.fnStart([])
            }
        }
    }

    /// Enqueues one whole view → model message without blocking.
    /// Returns 0 = queued, 1 = queue full, -1 = stopped or too large.
    @discardableResult
    public func sendMessage(_ bytes: [UInt8]) -> Int32 {
        guard bytes.count <= Self.maximumChannelMessageBytes else { return -1 }
        let shouldSchedule: Bool
        stateLock.lock()
        if stoppedFailure != nil || closed {
            stateLock.unlock()
            return -1
        }
        if queuedChannel.count >= Self.maximumQueuedMessages
            || queuedChannelBytes + bytes.count > Self.maximumQueuedBytes
        {
            stateLock.unlock()
            return 1
        }
        queuedChannel.append(bytes)
        queuedChannelBytes += bytes.count
        shouldSchedule = !drainScheduled
        drainScheduled = true
        stateLock.unlock()

        if shouldSchedule {
            queue.async { [weak self] in self?.drainChannelMessages() }
        }
        return 0
    }

    /// Asks the model something on the editor's behalf (`EditorInvocation`
    /// bytes, from LavaExtensionProtocol): an `invoke` event with `id`,
    /// answered through `onReply` with the same id. 0 = sent, 1 = too many
    /// unanswered, -1 = stopped, too large, or `id` already in use.
    @discardableResult
    public func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 {
        guard bytes.count <= Self.maximumInvocationBytes else { return -1 }
        let status: Int32 = stateLock.withLock {
            if stoppedFailure != nil || closed { return -1 }
            if pendingInvocations.count >= Self.maximumInvocations { return 1 }
            return pendingInvocations.insert(id).inserted ? 0 : -1
        }
        if status == 0 { post(.invoke, handle: id, bytes: bytes) }
        return status
    }

    /// The editor stopped waiting for `id` (it timed out): its slot is
    /// free, and a late answer is refused.
    public func abandon(_ id: Int32) {
        _ = stateLock.withLock { pendingInvocations.remove(id) }
    }

    private func reply(_ id: Int32, _ bytes: [UInt8]) -> Int32 {
        let known: Bool = stateLock.withLock { pendingInvocations.remove(id) != nil }
        guard known else { return -1 }
        onReply?(id, bytes)
        return 0
    }

    /// Clears stale queued inbound messages and delivers a channel reset event
    /// so the model pushes a fresh snapshot to the newly attached view.
    public func sendReset() {
        stateLock.lock()
        if stoppedFailure != nil || closed {
            stateLock.unlock()
            return
        }
        queuedChannel.removeAll(keepingCapacity: true)
        queuedChannelBytes = 0
        stateLock.unlock()

        queue.async { [weak self] in
            guard let self, !self.isStopped else { return }
            self.deliver(.channelReset, handle: 0)
        }
    }

    /// Permanently stops the model and terminates any child processes it started.
    public func stop() {
        let alreadyClosed: Bool = stateLock.withLock {
            let was = closed
            closed = true
            queuedChannel.removeAll()
            queuedChannelBytes = 0
            return was
        }
        guard !alreadyClosed else { return }
        ticker.cancel()
        queue.async { [weak self] in
            guard let self else { return }
            for process in self.processes.values { process.terminate() }
            self.processes.removeAll()
            for watch in self.watches.values { watch.stop() }
            self.watches.removeAll()
        }
    }

    /// Folders the model's watches cover now. For tests.
    public var watchedFolderCount: Int { watchBudget.inUse }

    /// `watch_start`: a handle, or a negative errno — `EINVAL` for no paths,
    /// `EPERM`/`ENOENT` for a path outside the workspace or under a folder
    /// that does not exist, `EMFILE` past `maximumWatches`, `ENOSPC` past
    /// `maximumWatchedFolders` or the kernel's limit, `ENOSYS` without
    /// inotify. A file that does not exist yet may be watched, as long as
    /// its folder does.
    private func startWatch(_ paths: [String], recursive: Bool, globs: [String], latencyMilliseconds: UInt32) -> Int32 {
        guard !paths.isEmpty else { return -EINVAL }
        guard watches.count < Self.maximumWatches else { return -EMFILE }
        func file(_ real: String) -> FileWatch.Root {
            let url = URL(fileURLWithPath: real)
            return .file(folder: url.deletingLastPathComponent().path, name: url.lastPathComponent)
        }
        var roots: [FileWatch.Root] = []
        for path in paths {
            if let real = scope.resolve(path) {
                var info = stat()
                guard stat(real, &info) == 0 else { return -errno }
                roots.append((info.st_mode & S_IFMT) == S_IFDIR ? .folder(real) : file(real))
            } else if let real = scope.resolve(path, forWriting: true) {
                roots.append(file(real))
            } else {
                return -WorkspaceScope.Errno(path: path, scope: scope).code
            }
        }
        let id = nextWatch
        nextWatch = nextWatch == Int32.max ? 1 : nextWatch + 1
        let latency = Double(min(max(latencyMilliseconds, 10), 10_000)) / 1000
        switch FileWatch.start(roots, recursive: recursive, globs: globs, latency: latency, budget: watchBudget,
                               deliver: { [weak self] batch in
                                   self?.post(.fileChanged, handle: id, bytes: FileChange.encode(batch))
                               }) {
        case .success(let watch):
            watches[id] = watch
            return id
        case .failure(let error):
            return -error.code
        }
    }

    // MARK: - Queue-confined execution

    private func drainChannelMessages() {
        while true {
            stateLock.lock()
            if stoppedFailure != nil || closed || queuedChannel.isEmpty {
                drainScheduled = false
                stateLock.unlock()
                return
            }
            let next = queuedChannel.removeFirst()
            queuedChannelBytes -= next.count
            stateLock.unlock()

            deliver(.channelMessage, handle: 0, bytes: next)
        }
    }

    private func post(_ kind: EventKind, handle: Int32, value: Int64 = 0, bytes: [UInt8] = [],
                      then: (@Sendable () -> Void)? = nil) {
        queue.async { [weak self] in
            defer { then?() }
            guard let self, !self.isStopped else { return }
            if kind == .exited {
                self.processes.removeValue(forKey: handle)
            }
            self.deliver(kind, handle: handle, value: value, bytes: bytes)
        }
    }

    private func deliver(_ kind: EventKind, handle: Int32, value: Int64 = 0, bytes: [UInt8] = []) {
        guard !isStopped else { return }
        runGuarded(seconds: limits.callSeconds) {
            var address: UInt32 = 0
            if !bytes.isEmpty {
                guard let memory = self.memory,
                      case .i32(let allocated)? = try self.fnAlloc([.i32(UInt32(bytes.count))]).first
                else { return }
                address = allocated
                try memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: bytes.count) { buffer in
                    for (index, byte) in bytes.enumerated() { buffer[index] = byte }
                }
            }
            _ = try self.fnEvent([
                .i32(UInt32(bitPattern: kind.rawValue)),
                .i32(UInt32(bitPattern: handle)),
                .i64(UInt64(bitPattern: value)),
                .i32(address),
                .i32(UInt32(bytes.count)),
            ])
            if address != 0 {
                _ = try self.fnFree([.i32(address), .i32(UInt32(bytes.count))])
            }
        }
    }

    private func runGuarded(seconds: Double, _ body: () throws -> Void) {
        guard !isStopped else { return }
        Self.arm(store, seconds: seconds)
        defer { forwardOutput() }
        do {
            try body()
        } catch {
            let failure = Self.classify(error, limits: limits, limiter: limiter, seconds: seconds)
            let notify: Bool = stateLock.withLock {
                guard stoppedFailure == nil, !closed else { return false }
                stoppedFailure = failure
                queuedChannel.removeAll()
                queuedChannelBytes = 0
                return true
            }
            ticker.cancel()
            for process in processes.values { process.terminate() }
            processes.removeAll()
            if notify { onStopped?(failure) }
        }
    }

    private func forwardOutput() {
        let lines = output.drain(flush: isStopped)
        guard let onLog else { return }
        for line in lines { onLog(line) }
    }

    private func startProcess(_ argv: [String]) -> Int32 {
        let handle = startProcess(argv, directory: workspaceRoot, environment: processEnvironment)
        return handle < 0 ? -1 : handle
    }

    /// The environment a process the model starts inherits: the one the
    /// model was given, or this process's own.
    var inheritedEnvironment: [String: String] {
        processEnvironment ?? ProcessInfo.processInfo.environment
    }

    /// `process_start_ex`: `directory` resolved inside the workspace (the
    /// root when empty); `changes` applied over the inherited environment,
    /// or over none — `NAME=value` sets, a bare `NAME` removes. A handle, or
    /// a negative errno: `EINVAL` for an empty argv or a bad name, `EPERM` /
    /// `ENOENT` / `ENOTDIR` for the folder, `EAGAIN` past `maxProcesses`.
    private func startProcess(_ argv: [String], directory: String, changes: [String], inherit: Bool) -> Int32 {
        var folder = workspaceRoot
        if !directory.isEmpty {
            guard let real = scope.resolve(directory) else {
                return -WorkspaceScope.Errno(path: directory, scope: scope).code
            }
            var info = stat()
            guard stat(real, &info) == 0 else { return -errno }
            guard (info.st_mode & S_IFMT) == S_IFDIR else { return -ENOTDIR }
            folder = real
        }
        var environment = inherit ? inheritedEnvironment : [:]
        for change in changes {
            if let equals = change.firstIndex(of: "=") {
                let name = String(change[..<equals])
                guard !name.isEmpty else { return -EINVAL }
                environment[name] = String(change[change.index(after: equals)...])
            } else {
                environment[change] = nil
            }
        }
        return startProcess(argv, directory: folder, environment: environment)
    }

    private func startProcess(_ argv: [String], directory: String, environment: [String: String]?) -> Int32 {
        guard !argv.isEmpty else { return -EINVAL }
        guard processes.count < limits.maxProcesses else { return -EAGAIN }
        let handle = nextHandle
        nextHandle &+= 1
        do {
            let process = try HostedProcess(
                handle: handle,
                argv: argv,
                directory: directory,
                environment: environment,
                post: { [weak self] kind, handle, value, bytes, then in
                    self?.post(kind, handle: handle, value: value, bytes: bytes, then: then)
                }
            )
            processes[handle] = process
            return handle
        } catch {
            return -ENOEXEC
        }
    }

    /// Starts a file call off the model's queue; its answer is a `kind`
    /// event for the request id, `value` 0 or a negative errno, and the
    /// bytes `work` returned. -1 when too many are in flight.
    private func startFileRequest(_ kind: EventKind,
                                  _ work: @escaping @Sendable (WorkspaceScope) -> Result<[UInt8], WorkspaceScope.Errno>) -> Int32 {
        let id: Int32? = stateLock.withLock {
            guard fileRequests < Self.maximumFileRequests else { return nil }
            fileRequests += 1
            defer { nextFileRequest = nextFileRequest == Int32.max ? 1 : nextFileRequest + 1 }
            return nextFileRequest
        }
        guard let id else { return -1 }
        let scope = scope
        fileQueue.async { [weak self] in
            let value: Int64
            var answer: [UInt8] = []
            switch work(scope) {
            case .success(let data): (value, answer) = (0, data)
            case .failure(let error): value = -Int64(error.code)
            }
            guard let self else { return }
            self.post(kind, handle: id, value: value, bytes: answer) { [weak self] in
                guard let self else { return }
                self.stateLock.withLock { self.fileRequests -= 1 }
            }
        }
        return id
    }

    /// Whether another editor action fits the rate; spends one if so.
    private func takeActionToken() -> Bool {
        let now = DispatchTime.now()
        let elapsed = Double(now.uptimeNanoseconds - actionRefilled.uptimeNanoseconds) / 1e9
        actionRefilled = now
        actionTokens = min(Self.editorActionBurst, actionTokens + elapsed * Self.editorActionsPerSecond)
        guard actionTokens >= 1 else { return false }
        actionTokens -= 1
        return true
    }

    private func openFile(_ path: String, line: UInt32, column: UInt32) -> Int32 {
        guard let onEditorAction, let real = scope.resolve(path) else { return -1 }
        var info = stat()
        guard stat(real, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG, takeActionToken() else { return -1 }
        onEditorAction(.openFile(path: real, line: Int(line), column: Int(column)))
        return 0
    }

    private func notice(_ text: String) -> Int32 {
        guard let onEditorAction, !text.isEmpty, takeActionToken() else { return -1 }
        onEditorAction(.notice(text))
        return 0
    }

    /// `settings_set`: the key's shape is checked here, the rest by the
    /// editor against the manifest.
    private func setSetting(_ key: String, value: [UInt8], file: UInt32) -> Int32 {
        guard let onEditorAction, !key.isEmpty, key.utf8.count <= 128, file <= 1, takeActionToken() else { return -1 }
        onEditorAction(.setSetting(key: key, value: value, user: file == 1))
        return 0
    }

    /// The largest question a model may ask: a pick of many rows.
    public static let maximumPromptBytes = 8 << 20

    /// `prompt`: passed on whole; the editor decodes it and decides.
    private func prompt(_ request: [UInt8]) -> Int32 {
        guard let onEditorAction, !request.isEmpty, takeActionToken() else { return -1 }
        onEditorAction(.prompt(request))
        return 0
    }

    /// The largest overlay a model may send for a language server.
    public static let maximumServerOverlayBytes = 64 << 10

    /// `configure_server`: checked for shape here; whether this extension may
    /// configure that server is the editor's to decide, by its manifest.
    private func configureServer(_ name: String, overlay: [UInt8]) -> Int32 {
        guard let onEditorAction, !name.isEmpty, name.utf8.count <= 128,
              name.utf8.allSatisfy({ (97...122).contains($0) || (65...90).contains($0) || (48...57).contains($0)
                  || [45, 46, 95].contains($0) }),
              takeActionToken() else { return -1 }
        onEditorAction(.configureServer(server: name, overlay: overlay))
        return 0
    }

    private func stopProcess(_ handle: Int32) {
        processes[handle]?.terminate()
    }

    private func startTimer(nanoseconds: UInt64) -> Int32 {
        let id = nextTimer
        nextTimer &+= 1
        let clamped = Int(min(nanoseconds, UInt64(Int.max)))
        DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + .nanoseconds(clamped)) { [weak self] in
            self?.post(.timer, handle: id)
        }
        return id
    }

    // MARK: - Bounds

    private static func arm(_ store: Store, seconds: Double) {
        store.setEpochDeadline(ticksBeyondCurrent: UInt64((seconds / tickSeconds).rounded(.up)) + 1)
    }

    private static func classify(_ error: Error, limits: Limits, limiter: Limiter, seconds: Double) -> Failure {
        if let failure = error as? Failure { return failure }
        let detail = String(describing: error)
        if detail.contains("epoch deadline reached") { return .timedOut(seconds: seconds) }
        if limiter.refused { return .outOfMemory(limitBytes: limits.memoryBytes) }
        return .trapped(detail)
    }

    private final class Limiter: ResourceLimiter, @unchecked Sendable {
        let limits: Limits
        private(set) var refused = false

        init(_ limits: Limits) { self.limits = limits }

        func limitMemoryGrowth(to desired: Int) throws -> Bool {
            guard desired <= limits.memoryBytes else {
                refused = true
                return false
            }
            return true
        }

        func limitTableGrowth(to desired: Int) throws -> Bool {
            guard desired <= limits.tableElements else {
                refused = true
                return false
            }
            return true
        }
    }

    // MARK: - Hosted child processes

    private final class HostedProcess: @unchecked Sendable {
        static let inputLimit = 1 << 20
        static let outputWindow = 16

        let handle: Int32
        private let process = Process()
        private let stdin = Pipe(), stdout = Pipe(), stderr = Pipe()
        private let condition = NSCondition()
        private var queued: [[UInt8]?] = []
        private var queuedBytes = 0
        private var full = false
        private var gone = false

        init(
            handle: Int32,
            argv: [String],
            directory: String,
            environment: [String: String]?,
            post: @escaping @Sendable (EventKind, Int32, Int64, [UInt8], (@Sendable () -> Void)?) -> Void
        ) throws {
            self.handle = handle
            process.setCommand(URL(fileURLWithPath: "/usr/bin/env"), argv)
            if let environment {
                process.environment = environment
            }
            if !directory.isEmpty {
                process.currentDirectoryURL = URL(fileURLWithPath: directory)
            }
            process.standardInput = stdin
            process.standardOutput = stdout
            process.standardError = stderr
            try process.run()

            let readers = DispatchGroup()
            for (pipe, kind) in [(stdout, EventKind.stdout), (stderr, .stderr)] {
                readers.enter()
                Thread.detachNewThread { [handle] in
                    let window = DispatchSemaphore(value: Self.outputWindow)
                    let file = pipe.fileHandleForReading
                    while true {
                        let data = file.availableData
                        if data.isEmpty { break }
                        window.wait()
                        post(kind, handle, 0, Array(data)) { window.signal() }
                    }
                    readers.leave()
                }
            }
            Thread.detachNewThread { [self] in writeLoop(post: post) }
            let process = self.process
            Thread.detachNewThread { [self, handle] in
                process.waitUntilExit()
                readers.wait()
                condition.lock()
                gone = true
                condition.broadcast()
                condition.unlock()
                post(.exited, handle, Int64(process.terminationStatus), [], nil)
            }
        }

        func write(_ data: [UInt8]?) -> Int32 {
            condition.lock()
            defer { condition.unlock() }
            guard !gone else { return -1 }
            queued.append(data)
            queuedBytes += data?.count ?? 0
            condition.broadcast()
            if queuedBytes > Self.inputLimit {
                full = true
                return 1
            }
            return 0
        }

        func terminate() {
            condition.lock()
            gone = true
            queued.removeAll()
            queuedBytes = 0
            condition.broadcast()
            condition.unlock()
            if process.isRunning {
                process.terminate()
            }
        }

        private func writeLoop(
            post: @escaping @Sendable (EventKind, Int32, Int64, [UInt8], (@Sendable () -> Void)?) -> Void
        ) {
            let file = stdin.fileHandleForWriting
            while true {
                condition.lock()
                while queued.isEmpty && !gone { condition.wait() }
                if queued.isEmpty {
                    condition.unlock()
                    try? file.close()
                    return
                }
                let next = queued.removeFirst()
                condition.unlock()
                guard let next else {
                    try? file.close()
                    return
                }
                do { try file.write(contentsOf: Data(next)) } catch { return }
                condition.lock()
                queuedBytes -= next.count
                let announce = full && queuedBytes <= Self.inputLimit / 2
                if announce { full = false }
                condition.unlock()
                if announce { post(.writable, handle, 0, [], nil) }
            }
        }
    }

    // MARK: - lava_model_v1

    private final class Link {
        var memory: Memory?
        let workspaceRoot: [UInt8]
        var onLog: (String) -> Void = { _ in }
        var onProcessStart: ([String]) -> Int32 = { _ in -1 }
        var onProcessStartEx: ([String], String, [String], UInt32) -> Int32 = { _, _, _, _ in -EINVAL }
        var onEnvironment: () -> [UInt8] = { [] }
        var onProcessWrite: (Int32, [UInt8]) -> Int32 = { _, _ in -1 }
        var onProcessCloseInput: (Int32) -> Void = { _ in }
        var onProcessStop: (Int32) -> Void = { _ in }
        var onTimerStart: (UInt64) -> Int32 = { _ in -1 }
        var onChannelSend: ([UInt8]) -> Int32 = { _ in -1 }
        var onFinish: (Int32) -> Void = { _ in }
        var onFileRead: (String) -> Int32 = { _ in -1 }
        var onFileWrite: (String, [UInt8]) -> Int32 = { _, _ in -1 }
        var onFileList: (String) -> Int32 = { _ in -1 }
        var onFileStat: (String) -> Int32 = { _ in -1 }
        var onFileReadRange: (String, UInt64, Int, FileStatus?) -> Int32 = { _, _, _, _ in -1 }
        var onFileListStatus: (String) -> Int32 = { _ in -1 }
        var onWatchStart: ([String], UInt32, [String], UInt32) -> Int32 = { _, _, _, _ in -EINVAL }
        var onWatchStop: (Int32) -> Void = { _ in }
        var onOpenFile: (String, UInt32, UInt32) -> Int32 = { _, _, _ in -1 }
        var onNotice: (String) -> Int32 = { _ in -1 }
        var onConfigureServer: (String, [UInt8]) -> Int32 = { _, _ in -1 }
        var onSettingsSet: (String, [UInt8], UInt32) -> Int32 = { _, _, _ in -1 }
        var onPrompt: ([UInt8]) -> Int32 = { _ in -1 }
        var onReply: (Int32, [UInt8]) -> Int32 = { _, _ in -1 }

        /// A path argument: UTF-8, at most 4 KiB.
        func path(_ address: UInt32, _ count: UInt32) -> String? {
            guard let raw = bytes(address, count, limit: 4096) else { return nil }
            return String(validating: raw, as: UTF8.self)
        }

        init(workspaceRoot: [UInt8]) {
            self.workspaceRoot = workspaceRoot
        }

        func bytes(_ address: UInt32, _ count: UInt32, limit: Int = ModelGuest.maximumChannelMessageBytes) -> [UInt8]? {
            guard Int(count) <= limit else { return nil }
            guard count > 0 else { return [] }
            guard let memory else { return nil }
            return try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: Int(count)) {
                Array($0)
            }
        }

        func store(_ address: UInt32, _ data: [UInt8]) {
            guard !data.isEmpty, let memory else { return }
            _ = try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: data.count) { buffer in
                for (index, byte) in data.enumerated() { buffer[index] = byte }
            }
        }

        func offer(_ data: [UInt8], at address: UInt32, capacity: UInt32) -> [Value] {
            if data.count <= Int(capacity) { store(address, data) }
            return [.i32(UInt32(data.count))]
        }
    }

    private static func define(_ imports: inout Imports, store: Store, link: Link) {
        func i32(_ value: Value) -> UInt32 { if case .i32(let raw) = value { return raw }; return 0 }
        func s32(_ value: Value) -> Int32 { Int32(bitPattern: i32(value)) }
        func i64(_ value: Value) -> UInt64 { if case .i64(let raw) = value { return raw }; return 0 }

        func define(_ name: String, _ parameters: [ValueType], _ results: [ValueType],
                    _ body: @escaping ([Value]) -> [Value]) {
            imports.define(module: "lava_model_v1", name: name,
                           Function(store: store, type: FunctionType(parameters: parameters, results: results)) {
                _, arguments in
                guard arguments.count == parameters.count else { return results.map { _ in .i32(0) } }
                return body(arguments)
            })
        }

        define("log", [.i32, .i32], []) { a in
            if let data = link.bytes(i32(a[0]), i32(a[1]), limit: 65536) {
                link.onLog(String(decoding: data, as: UTF8.self))
            }
            return []
        }
        define("workspace_root", [.i32, .i32], [.i32]) { a in
            link.offer(link.workspaceRoot, at: i32(a[0]), capacity: i32(a[1]))
        }
        define("process_start", [.i32, .i32], [.i32]) { a in
            guard let raw = link.bytes(i32(a[0]), i32(a[1]), limit: 65536) else {
                return [.i32(UInt32(bitPattern: -1))]
            }
            let argv = raw.split(separator: 0).map { String(decoding: $0, as: UTF8.self) }
            return [.i32(UInt32(bitPattern: link.onProcessStart(argv)))]
        }
        // (argv, argv_length, directory, directory_length, environment,
        // environment_length, flags): argv and environment NUL-separated,
        // flags bit 0 to start from an empty environment. A handle, or a
        // negative errno.
        define("process_start_ex", [.i32, .i32, .i32, .i32, .i32, .i32, .i32], [.i32]) { a in
            let invalid: [Value] = [.i32(UInt32(bitPattern: -EINVAL))]
            guard let rawArgv = link.bytes(i32(a[0]), i32(a[1]), limit: 65536),
                  let directory = i32(a[3]) == 0 ? "" : link.path(i32(a[2]), i32(a[3])),
                  let rawEnvironment = link.bytes(i32(a[4]), i32(a[5]), limit: 1 << 20) else { return invalid }
            func strings(_ raw: [UInt8]) -> [String]? {
                var out: [String] = []
                for part in raw.split(separator: 0) {
                    guard let text = String(validating: part, as: UTF8.self) else { return nil }
                    out.append(text)
                }
                return out
            }
            guard let argv = strings(rawArgv), let changes = strings(rawEnvironment) else { return invalid }
            return [.i32(UInt32(bitPattern: link.onProcessStartEx(argv, directory, changes, i32(a[6]))))]
        }
        define("environment", [.i32, .i32], [.i32]) { a in
            link.offer(link.onEnvironment(), at: i32(a[0]), capacity: i32(a[1]))
        }
        define("process_write", [.i32, .i32, .i32], [.i32]) { a in
            guard let data = link.bytes(i32(a[1]), i32(a[2]), limit: 1 << 20) else {
                return [.i32(UInt32(bitPattern: -1))]
            }
            return [.i32(UInt32(bitPattern: link.onProcessWrite(s32(a[0]), data)))]
        }
        define("process_close_input", [.i32], []) { a in
            link.onProcessCloseInput(s32(a[0]))
            return []
        }
        define("process_stop", [.i32], []) { a in
            link.onProcessStop(s32(a[0]))
            return []
        }
        define("timer_start", [.i64], [.i32]) { a in
            [.i32(UInt32(bitPattern: link.onTimerStart(i64(a[0]))))]
        }
        define("channel_send", [.i32, .i32], [.i32]) { a in
            guard let data = link.bytes(i32(a[0]), i32(a[1]), limit: ModelGuest.maximumChannelMessageBytes) else {
                return [.i32(UInt32(bitPattern: -1))]
            }
            return [.i32(UInt32(bitPattern: link.onChannelSend(data)))]
        }
        define("finish", [.i32], []) { a in
            link.onFinish(s32(a[0]))
            return []
        }
        let refused: [Value] = [.i32(UInt32(bitPattern: -1))]
        define("file_read", [.i32, .i32], [.i32]) { a in
            guard let path = link.path(i32(a[0]), i32(a[1])) else { return refused }
            return [.i32(UInt32(bitPattern: link.onFileRead(path)))]
        }
        define("file_write", [.i32, .i32, .i32, .i32], [.i32]) { a in
            guard let path = link.path(i32(a[0]), i32(a[1])),
                  let data = link.bytes(i32(a[2]), i32(a[3]), limit: WorkspaceScope.maximumFileBytes)
            else { return refused }
            return [.i32(UInt32(bitPattern: link.onFileWrite(path, data)))]
        }
        define("file_list", [.i32, .i32], [.i32]) { a in
            guard let path = link.path(i32(a[0]), i32(a[1])) else { return refused }
            return [.i32(UInt32(bitPattern: link.onFileList(path)))]
        }
        define("file_stat", [.i32, .i32], [.i32]) { a in
            guard let path = link.path(i32(a[0]), i32(a[1])) else { return refused }
            return [.i32(UInt32(bitPattern: link.onFileStat(path)))]
        }
        // (path, path_length, offset, length, expected_status, expected_length):
        // the status is `FileStatus.encodedSize` bytes, or none to read whatever is there.
        define("file_read_range", [.i32, .i32, .i64, .i32, .i32, .i32], [.i32]) { a in
            guard let path = link.path(i32(a[0]), i32(a[1])),
                  Int(i32(a[3])) <= WorkspaceScope.maximumFileBytes,
                  let raw = link.bytes(i32(a[4]), i32(a[5]), limit: FileStatus.encodedSize)
            else { return refused }
            var expecting: FileStatus?
            if !raw.isEmpty {
                guard let status = FileStatus(encoded: raw) else { return refused }
                expecting = status
            }
            return [.i32(UInt32(bitPattern: link.onFileReadRange(path, i64(a[2]), Int(i32(a[3])), expecting)))]
        }
        define("file_list_status", [.i32, .i32], [.i32]) { a in
            guard let path = link.path(i32(a[0]), i32(a[1])) else { return refused }
            return [.i32(UInt32(bitPattern: link.onFileListStatus(path)))]
        }
        // (paths, paths_length, flags, globs, globs_length, latency_ms): paths
        // and globs NUL-separated, flags bit 0 for recursive. A handle, or a
        // negative errno.
        define("watch_start", [.i32, .i32, .i32, .i32, .i32, .i32], [.i32]) { a in
            let invalid: [Value] = [.i32(UInt32(bitPattern: -EINVAL))]
            guard let rawPaths = link.bytes(i32(a[0]), i32(a[1]), limit: 65536),
                  let rawGlobs = link.bytes(i32(a[3]), i32(a[4]), limit: 65536) else { return invalid }
            func list(_ raw: [UInt8]) -> [String]? {
                var out: [String] = []
                for part in raw.split(separator: 0) {
                    guard part.count <= 4096, let text = String(validating: part, as: UTF8.self) else { return nil }
                    out.append(text)
                }
                return out
            }
            guard let paths = list(rawPaths), paths.count <= 256, let globs = list(rawGlobs), globs.count <= 64 else {
                return invalid
            }
            return [.i32(UInt32(bitPattern: link.onWatchStart(paths, i32(a[2]), globs, i32(a[5]))))]
        }
        define("watch_stop", [.i32], []) { a in
            link.onWatchStop(s32(a[0]))
            return []
        }
        define("open_file", [.i32, .i32, .i32, .i32], [.i32]) { a in
            guard let path = link.path(i32(a[0]), i32(a[1])) else { return refused }
            return [.i32(UInt32(bitPattern: link.onOpenFile(path, i32(a[2]), i32(a[3]))))]
        }
        define("invocation_reply", [.i32, .i32, .i32], [.i32]) { a in
            guard let data = link.bytes(i32(a[1]), i32(a[2]), limit: ModelGuest.maximumInvocationBytes) else {
                return refused
            }
            return [.i32(UInt32(bitPattern: link.onReply(s32(a[0]), data)))]
        }
        // (name, name_length, overlay, overlay_length): the overlay JSON, or
        // none to remove this extension's overlay for the server.
        define("configure_server", [.i32, .i32, .i32, .i32], [.i32]) { a in
            guard let raw = link.bytes(i32(a[0]), i32(a[1]), limit: 128),
                  let name = String(validating: raw, as: UTF8.self),
                  let overlay = link.bytes(i32(a[2]), i32(a[3]), limit: ModelGuest.maximumServerOverlayBytes)
            else { return refused }
            return [.i32(UInt32(bitPattern: link.onConfigureServer(name, overlay)))]
        }
        // (key, key_length, value, value_length, file): the value JSON, or
        // none to remove; file 0 the folder's, 1 the user's.
        define("settings_set", [.i32, .i32, .i32, .i32, .i32], [.i32]) { a in
            guard let raw = link.bytes(i32(a[0]), i32(a[1]), limit: 128),
                  let key = String(validating: raw, as: UTF8.self),
                  let value = link.bytes(i32(a[2]), i32(a[3]), limit: 1 << 20)
            else { return refused }
            return [.i32(UInt32(bitPattern: link.onSettingsSet(key, value, i32(a[4]))))]
        }
        // (request, length): a PromptRequest.
        define("prompt", [.i32, .i32], [.i32]) { a in
            guard let request = link.bytes(i32(a[0]), i32(a[1]), limit: ModelGuest.maximumPromptBytes) else {
                return refused
            }
            return [.i32(UInt32(bitPattern: link.onPrompt(request)))]
        }
        define("show_notice", [.i32, .i32], [.i32]) { a in
            guard let raw = link.bytes(i32(a[0]), i32(a[1]), limit: ModelGuest.maximumNoticeBytes) else {
                return refused
            }
            return [.i32(UInt32(bitPattern: link.onNotice(String(decoding: raw, as: UTF8.self))))]
        }
    }
}
