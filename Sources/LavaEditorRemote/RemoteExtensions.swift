import Foundation
import LavaEditorHostAPI
import LavaModelRuntime
import NPRPC

/// Runs paired WASM extension models (`model.wasm`) on the remote host next to
/// the workspace files, bridging view ↔ model messages over `RemoteExtensions`.
public final class RemoteWorkspaceExtensions: @unchecked Sendable {
    static let uploadChunkBytes = 256 * 1024
    static let maximumModuleBytes = 64 << 20

    private let connection: RemoteConnection

    init(_ connection: RemoteConnection) {
        self.connection = connection
    }

    /// Uploads `modelURL` by SHA-256 (if not already cached on the host), starts
    /// a `ModelGuest` in `workspaceRoot`, and attaches its bidirectional message
    /// stream. Survives dropped connections across the host's grace period.
    public func openModel(
        extensionID: String,
        instanceKey: String,
        modelURL: URL,
        workspaceRoot: String,
        onMessage: @escaping @Sendable ([UInt8]) -> Void,
        onReset: @escaping @Sendable () -> Void,
        onError: @escaping @Sendable (String) -> Void,
        onLog: @escaping @Sendable (GuestLogLine) -> Void = { _ in },
        onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void = { _ in },
        onReply: @escaping @Sendable (Int32, [UInt8]) -> Void = { _, _ in }
    ) -> RemoteModelChannel {
        RemoteModelChannel(
            connection: connection,
            extensionID: extensionID,
            instanceKey: instanceKey,
            modelURL: modelURL,
            workspaceRoot: workspaceRoot,
            onMessage: onMessage,
            onReset: onReset,
            onError: onError,
            onLog: onLog,
            onEditorAction: onEditorAction,
            onReply: onReply
        )
    }
}

/// One open view ↔ remote-model channel, across dropped connections.
public final class RemoteModelChannel: @unchecked Sendable {
    private let connection: RemoteConnection
    private let onMessage: @Sendable ([UInt8]) -> Void
    private let onReset: @Sendable () -> Void
    private let onError: @Sendable (String) -> Void
    private let onLog: @Sendable (GuestLogLine) -> Void
    private let onEditorAction: @Sendable (ModelEditorAction) -> Void
    private let onReply: @Sendable (Int32, [UInt8]) -> Void

    private let lock = NSLock()
    private var modelID: UInt64?
    private var sender: ChannelSender?
    private var attachment = 0
    private var listener = 0
    private var finished = false

    init(
        connection: RemoteConnection,
        extensionID: String,
        instanceKey: String,
        modelURL: URL,
        workspaceRoot: String,
        onMessage: @escaping @Sendable ([UInt8]) -> Void,
        onReset: @escaping @Sendable () -> Void,
        onError: @escaping @Sendable (String) -> Void,
        onLog: @escaping @Sendable (GuestLogLine) -> Void,
        onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void,
        onReply: @escaping @Sendable (Int32, [UInt8]) -> Void
    ) {
        self.connection = connection
        self.onReply = onReply
        self.onLog = onLog
        self.onEditorAction = onEditorAction
        self.onMessage = onMessage
        self.onReset = onReset
        self.onError = onError

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            self?.start(extensionID: extensionID, instanceKey: instanceKey,
                        modelURL: modelURL, workspaceRoot: workspaceRoot)
        }
    }

    deinit {
        close()
    }

    private func start(extensionID: String, instanceKey: String, modelURL: URL, workspaceRoot: String) {
        if lock.withLock({ finished }) { return }
        do {
            guard let size = try modelURL.resourceValues(forKeys: [.fileSizeKey]).fileSize,
                  size > 0, size <= RemoteWorkspaceExtensions.maximumModuleBytes else {
                throw Failure("The model module must be between 1 byte and \(RemoteWorkspaceExtensions.maximumModuleBytes >> 20) MiB.")
            }
            let data = try Data(contentsOf: modelURL)
            guard !data.isEmpty, data.count <= RemoteWorkspaceExtensions.maximumModuleBytes else {
                throw Failure("The model module must be between 1 byte and \(RemoteWorkspaceExtensions.maximumModuleBytes >> 20) MiB.")
            }
            let bytes = Array(data)
            let sha256 = ModuleSHA256.hex(bytes)

            let id: UInt64 = try connection.call { session in
                let remote = session.extensions
                if !(try await remote.hasModule(sha256: sha256)) {
                    let token = try await remote.beginModuleUpload(sha256: sha256, totalBytes: UInt64(bytes.count))
                    let writer = try remote.uploadModuleChunk(token: token)
                    var offset = 0
                    while offset < bytes.count {
                        let end = min(offset + RemoteWorkspaceExtensions.uploadChunkBytes, bytes.count)
                        try await writer.write(Bytes(bytes[offset..<end]))
                        offset = end
                    }
                    writer.close()
                    try await remote.commitModuleUpload(token: token)
                }
                return try await remote.openModel(
                    sha256: sha256,
                    extensionID: extensionID,
                    instanceKey: instanceKey,
                    workspaceRoot: workspaceRoot
                )
            }

            let registered: Bool = lock.withLock {
                if finished { return false }
                self.modelID = id
                return true
            }
            guard registered else {
                stopOnHost(id)
                return
            }

            let token = connection.whenReconnected { [weak self] session in
                self?.attach(on: session)
            }
            let stillOpen: Bool = lock.withLock {
                if finished { return false }
                listener = token
                return true
            }
            guard stillOpen else {
                connection.stopListening(token)
                stopOnHost(id)
                return
            }
            attach(on: connection.current)
        } catch let error as HostError {
            fail(error.message)
        } catch {
            fail("Failed to open remote extension model: \(error)")
        }
    }

    /// Non-blocking view → model send (0 = accepted, 1 = queue full, -1 = not attached/closed).
    @discardableResult
    public func send(_ bytes: [UInt8]) -> Int32 {
        let current: ChannelSender? = lock.withLock {
            finished ? nil : sender
        }
        guard let current else { return -1 }
        return current.send(ExtensionChannelOut(data: Bytes(bytes), reset: false, invocation: 0, abandon: false))
    }

    /// Asks the remote model on the editor's behalf (`ModelGuest.invoke`).
    /// -1 while not attached, which a caller retries until its deadline.
    @discardableResult
    public func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 {
        let current: ChannelSender? = lock.withLock { finished ? nil : sender }
        guard let current else { return -1 }
        return current.send(ExtensionChannelOut(data: Bytes(bytes), reset: false, invocation: id, abandon: false))
    }

    public func abandon(_ id: Int32) {
        let current: ChannelSender? = lock.withLock { finished ? nil : sender }
        _ = current?.send(ExtensionChannelOut(data: Bytes(), reset: false, invocation: id, abandon: true))
    }

    /// Asks the remote model to push a fresh snapshot (e.g. after a local view
    /// font-change restart).
    public func reset() {
        let current: ChannelSender? = lock.withLock {
            finished ? nil : sender
        }
        _ = current?.send(ExtensionChannelOut(data: Bytes(), reset: true, invocation: 0, abandon: false))
    }

    /// Permanently closes the channel and stops the model on the host.
    public func close() {
        let (id, oldSender, token) = lock.withLock { () -> (UInt64?, ChannelSender?, Int)? in
            guard !finished else { return nil }
            finished = true
            let info = (modelID, sender, listener)
            sender = nil
            listener = 0
            return info
        } ?? (nil, nil, 0)
        oldSender?.stop()
        if token != 0 { connection.stopListening(token) }
        if let id { stopOnHost(id) }
    }

    private func stopOnHost(_ id: UInt64) {
        let connection = connection
        Thread.detachNewThread {
            _ = try? connection.call { session in
                try await session.extensions.stop(id: id)
            }
        }
    }

    private func attach(on session: RemoteConnection.Session) {
        let (id, generation, old) = lock.withLock { () -> (UInt64?, Int, ChannelSender?) in
            guard !finished, let id = modelID else { return (nil, 0, nil) }
            attachment += 1
            let prev = sender
            sender = nil
            return (id, attachment, prev)
        }
        old?.stop()
        guard let id else { return }

        let stream: NPRPCBidiStream<ExtensionChannelOut, ExtensionChannelIn>
        do {
            stream = try session.extensions.attach(id: id)
        } catch {
            noticeEnd(of: generation, session: session)
            return
        }

        let newSender = ChannelSender(stream.writer)
        let reader = stream.reader
        Task.detached { [weak self] in
            do {
                for try await event in reader {
                    guard let self, self.handle(event, generation: generation, sender: newSender) else { break }
                }
            } catch {}
            newSender.stop()
            reader.cancel()
            self?.noticeEnd(of: generation, session: session)
        }
    }

    private func handle(_ event: ExtensionChannelIn, generation: Int, sender: ChannelSender) -> Bool {
        let active: Bool = lock.withLock {
            guard attachment == generation, !finished else { return false }
            if event.kind == .reset {
                self.sender = sender
            }
            return true
        }
        guard active else { return false }

        switch event.kind {
        case .reset:
            onReset()
            return true
        case .payload:
            onMessage(Array(event.data))
            return true
        case .failed:
            fail(event.message.isEmpty ? "The remote extension model stopped." : event.message)
            return false
        case .lost:
            fail(event.message.isEmpty ? "The host no longer runs this extension model." : event.message)
            return false
        case .log:
            let source = event.data.first.flatMap { GuestLogLine.Source(rawValue: $0) } ?? .log
            onLog(GuestLogLine(source, event.message))
            return true
        case .openFile:
            let data = Array(event.data)
            func word(_ at: Int) -> Int {
                guard data.count >= at + 4 else { return 0 }
                return Int((0..<4).reduce(UInt32(0)) { $0 | UInt32(data[at + $1]) << (8 * UInt32($1)) })
            }
            onEditorAction(.openFile(path: event.message, line: word(0), column: word(4)))
            return true
        case .notice:
            onEditorAction(.notice(event.message))
            return true
        case .configureServer:
            onEditorAction(.configureServer(server: event.message, overlay: Array(event.data)))
            return true
        case .setSetting:
            let data = Array(event.data)
            guard let file = data.first, file <= 1 else { return true }
            onEditorAction(.setSetting(key: event.message, value: Array(data.dropFirst()), user: file == 1))
            return true
        case .prompt:
            onEditorAction(.prompt(Array(event.data)))
            return true
        case .reply:
            onReply(event.invocation, Array(event.data))
            return true
        }
    }

    private func noticeEnd(of generation: Int, session: RemoteConnection.Session) {
        let current = lock.withLock { attachment == generation && !finished }
        guard current, connection.current.generation == session.generation else { return }
        connection.reconnectSoon(after: session.generation)
    }

    private func fail(_ message: String) {
        let info: (ChannelSender?, Int)? = lock.withLock {
            guard !finished else { return nil }
            finished = true
            let old = sender
            sender = nil
            let token = listener
            listener = 0
            return (old, token)
        }
        guard let (old, token) = info else { return }
        old?.stop()
        if token != 0 { connection.stopListening(token) }
        onError(message)
    }

    private struct Failure: Error, CustomStringConvertible {
        let description: String
        init(_ description: String) { self.description = description }
    }
}

private final class ChannelSender: @unchecked Sendable {
    private static let maximumQueued = 256
    private static let maximumQueuedBytes = 8 << 20

    private let writer: NPRPCStreamWriter<ExtensionChannelOut>
    private let condition = NSCondition()
    private var queue: [ExtensionChannelOut] = []
    private var queuedBytes = 0
    private var stopped = false

    init(_ writer: NPRPCStreamWriter<ExtensionChannelOut>) {
        self.writer = writer
        let thread = Thread { [self] in run() }
        thread.name = "lava-remote.ext-send"
        thread.start()
    }

    func send(_ message: ExtensionChannelOut) -> Int32 {
        condition.lock()
        defer { condition.unlock() }
        guard !stopped else { return -1 }
        if !message.reset {
            // An invocation is one bounded request the editor waits on, not
            // a stream of view messages: only the count holds it back.
            let tooMany = queue.count >= Self.maximumQueued
            if tooMany || (message.invocation == 0
                && queuedBytes + message.data.count > Self.maximumQueuedBytes)
            {
                return 1
            }
        }
        queue.append(message)
        queuedBytes += message.data.count
        condition.signal()
        return 0
    }

    func stop() {
        condition.withLock {
            stopped = true
            queue.removeAll()
            queuedBytes = 0
            condition.broadcast()
        }
    }

    private var isStopped: Bool { condition.withLock { stopped } }

    private func run() {
        while true {
            condition.lock()
            while queue.isEmpty && !stopped { condition.wait() }
            if stopped {
                condition.unlock()
                writer.cancel()
                return
            }
            let message = queue.removeFirst()
            queuedBytes = max(0, queuedBytes - message.data.count)
            condition.unlock()

            let done = DispatchSemaphore(value: 0)
            let writer = writer
            Task.detached {
                try? await writer.write(message)
                done.signal()
            }
            while done.wait(timeout: .now() + .milliseconds(200)) == .timedOut {
                if isStopped { break }
            }
        }
    }
}
