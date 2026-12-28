import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaEditorHostAPI
import LavaModelRuntime
import NPRPC

/// Every WASM extension model running on the host, plus the in-memory cache of
/// uploaded `model.wasm` modules keyed by SHA-256 (ADR 004).
///
/// Matches `HostProcessTable`: models belong to the host rather than to a
/// single RPC session, survive a dropped connection for `grace` seconds so
/// long-running work (`swift test`) keeps going while the laptop reconnects,
/// and only the laptop (`owner`) that started a model may reattach to it.
public final class HostExtensionTable: @unchecked Sendable {
    public static let maximumModuleBytes = 64 << 20
    public static let maximumCachedModules = 16

    public let grace: TimeInterval
    private let environmentSource: @Sendable () -> [String: String]?
    private lazy var environment: [String: String]? = environmentSource()

    private let lock = NSLock()
    private var modules: [String: (bytes: [UInt8], stamp: UInt64)] = [:]
    private var moduleStamp: UInt64 = 0
    private var instances: [UInt64: HostModelInstance] = [:]

    public init(grace: TimeInterval = 60,
                environment: @escaping @Sendable () -> [String: String]? = { nil }) {
        self.grace = grace
        self.environmentSource = environment
    }

    var modelEnvironment: [String: String]? { lock.withLock { environment } }

    public var count: Int { lock.withLock { instances.count } }

    func hasModule(_ sha256: String) -> Bool {
        lock.withLock {
            guard var entry = modules[sha256] else { return false }
            moduleStamp &+= 1
            entry.stamp = moduleStamp
            modules[sha256] = entry
            return true
        }
    }

    func moduleBytes(_ sha256: String) -> [UInt8]? {
        lock.withLock {
            guard var entry = modules[sha256] else { return nil }
            moduleStamp &+= 1
            entry.stamp = moduleStamp
            modules[sha256] = entry
            return entry.bytes
        }
    }

    func storeModule(_ sha256: String, bytes: [UInt8]) {
        lock.withLock {
            moduleStamp &+= 1
            modules[sha256] = (bytes, moduleStamp)
            while modules.count > Self.maximumCachedModules {
                if let oldest = modules.min(by: { $0.value.stamp < $1.value.stamp })?.key {
                    modules.removeValue(forKey: oldest)
                } else {
                    break
                }
            }
        }
    }

    func add(_ instance: HostModelInstance) {
        lock.withLock { instances[instance.id] = instance }
    }

    func find(_ id: UInt64) -> HostModelInstance? {
        lock.withLock { instances[id] }
    }

    func remove(_ id: UInt64) {
        lock.withLock { _ = instances.removeValue(forKey: id) }
    }

    /// Stops models for `root` belonging to anyone other than `owner` when
    /// another laptop takes the workspace over.
    func stopAll(root: String, except owner: String) {
        let doomed = lock.withLock { instances.values.filter { $0.root == root && $0.owner != owner } }
        for instance in doomed { instance.stop() }
    }

    func newId() -> UInt64 {
        lock.withLock {
            var id: UInt64
            repeat { id = UInt64.random(in: 1...UInt64.max) } while instances[id] != nil
            return id
        }
    }
}

// MARK: - The servant

final class ExtensionsServantImpl: RemoteExtensionsServant, @unchecked Sendable {
    private let table: HostExtensionTable
    private let lease: WorkspaceLease
    private let owner: String
    private let lock = NSLock()
    private var uploads: [UInt64: PendingModuleUpload] = [:]

    init(table: HostExtensionTable, lease: WorkspaceLease, owner: String) {
        self.table = table
        self.lease = lease
        self.owner = owner
        super.init()
    }

    deinit {
        lock.withLock { uploads.removeAll() }
    }

    override func hasModule(sha256: String) throws -> Bool {
        try lease.check(lease.root)
        guard ModuleSHA256.isValidHex(sha256) else {
            throw HostError(path: sha256, message: "Invalid module SHA-256 digest.")
        }
        return table.hasModule(sha256)
    }

    override func beginModuleUpload(sha256: String, totalBytes: UInt64) throws -> UInt64 {
        try lease.check(lease.root)
        guard ModuleSHA256.isValidHex(sha256) else {
            throw HostError(path: sha256, message: "Invalid module SHA-256 digest.")
        }
        guard totalBytes > 0, totalBytes <= UInt64(HostExtensionTable.maximumModuleBytes) else {
            throw HostError(path: sha256, message: "Module size must be between 1 byte and \(HostExtensionTable.maximumModuleBytes >> 20) MiB.")
        }
        let upload = PendingModuleUpload(sha256: sha256, totalBytes: Int(totalBytes))
        return lock.withLock {
            var token: UInt64
            repeat { token = UInt64.random(in: 1...UInt64.max) } while uploads[token] != nil
            uploads[token] = upload
            return token
        }
    }

    override func uploadModuleChunk(token: UInt64, data: NPRPCStreamReader<Bytes>) async {
        guard let upload = lock.withLock({ uploads[token] }) else {
            data.cancel()
            return
        }
        do {
            for try await chunk in data {
                try upload.append(chunk)
            }
        } catch {
            upload.fail(String(describing: error))
            data.cancel()
        }
        upload.finishReading()
    }

    override func commitModuleUpload(token: UInt64) async throws {
        guard let upload = lock.withLock({ uploads.removeValue(forKey: token) }) else {
            throw HostError(path: "", message: "No such module upload.")
        }
        guard await upload.read(within: 60) else {
            throw HostError(path: upload.sha256, message: "The module's bytes never arrived.")
        }
        try lease.check(lease.root)
        let bytes = try upload.verify()
        table.storeModule(upload.sha256, bytes: bytes)
    }

    override func openModel(sha256: String, extensionID: String, instanceKey: String, workspaceRoot: String) throws -> UInt64 {
        try lease.check(workspaceRoot.isEmpty ? lease.root : workspaceRoot)
        guard let wasm = table.moduleBytes(sha256) else {
            throw HostError(path: sha256, message: "Module \(sha256.prefix(12)) is not cached on the host.")
        }
        let targetRoot = try Self.resolveWorkspaceRoot(workspaceRoot, within: lease.root)
        let instance: HostModelInstance
        do {
            instance = try HostModelInstance(
                id: table.newId(),
                root: lease.root,
                owner: owner,
                extensionID: extensionID,
                instanceKey: instanceKey,
                wasm: wasm,
                workspaceRoot: targetRoot,
                table: table
            )
        } catch {
            throw HostError(path: targetRoot, message: "Failed to start extension model: \(error)")
        }
        table.add(instance)
        instance.start()
        instance.detached()
        return instance.id
    }

    override func attach(id: UInt64, stream: NPRPCBidiStream<ExtensionChannelIn, ExtensionChannelOut>) async {
        let writer = stream.writer
        guard !lease.isRevoked, let instance = table.find(id), instance.owner == owner,
              instance.root == lease.root else {
            try? await writer.write(ExtensionChannelIn(kind: .lost, data: Bytes(),
                                                       message: "The host no longer runs this extension model.",
                                                       invocation: 0))
            writer.close()
            return
        }
        let attachment = instance.attach(writer: writer)
        let reader = stream.reader
        lease.whenRevoked { _ in reader.cancel() }
        do {
            for try await input in reader {
                instance.take(input, from: attachment)
            }
        } catch {}
        instance.detach(attachment)
        writer.close()
    }

    override func stop(id: UInt64) {
        guard let instance = table.find(id), instance.owner == owner else { return }
        instance.stop()
    }

    private static func resolveWorkspaceRoot(_ requested: String, within leaseRoot: String) throws -> String {
        if requested.isEmpty { return leaseRoot }
        guard let resolved = realpath(requested, nil) else {
            throw HostError(path: requested, message: String(cString: strerror(errno)))
        }
        let path = String(cString: resolved)
        free(resolved)
        var info = stat()
        guard stat(path, &info) == 0, info.st_mode & S_IFMT == S_IFDIR else {
            throw HostError(path: requested, message: String(cString: strerror(ENOTDIR)))
        }
        let prefix = leaseRoot.hasSuffix("/") ? leaseRoot : leaseRoot + "/"
        guard path == leaseRoot || path.hasPrefix(prefix) else {
            throw HostError(path: requested, message: "Model workspace root must stay inside \(leaseRoot).")
        }
        return path
    }
}

// MARK: - Pending upload

private final class PendingModuleUpload: @unchecked Sendable {
    let sha256: String
    let totalBytes: Int
    private let lock = NSLock()
    private var bytes: [UInt8]
    private var failure: String?
    private var readingDone = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    init(sha256: String, totalBytes: Int) {
        self.sha256 = sha256
        self.totalBytes = totalBytes
        self.bytes = []
        self.bytes.reserveCapacity(min(totalBytes, 4 << 20))
    }

    func append(_ chunk: Bytes) throws {
        try lock.withLock {
            if bytes.count + chunk.count > totalBytes {
                throw HostError(path: sha256, message: "Uploaded module exceeded declared size.")
            }
            bytes.append(contentsOf: chunk)
        }
    }

    func fail(_ message: String) {
        lock.withLock { if failure == nil { failure = message } }
    }

    func finishReading() {
        let resume = lock.withLock { () -> [CheckedContinuation<Void, Never>] in
            readingDone = true
            defer { waiters = [] }
            return waiters
        }
        for waiter in resume { waiter.resume() }
    }

    func read(within seconds: Double) async -> Bool {
        await withTaskGroup(of: Bool.self) { group in
            group.addTask {
                await withCheckedContinuation { continuation in
                    let done = self.lock.withLock { () -> Bool in
                        if self.readingDone { return true }
                        self.waiters.append(continuation)
                        return false
                    }
                    if done { continuation.resume() }
                }
                return true
            }
            group.addTask {
                try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
                return false
            }
            let first = await group.next() ?? false
            if !first { finishReading() }
            group.cancelAll()
            return first
        }
    }

    func verify() throws -> [UInt8] {
        let (data, error): ([UInt8], String?) = lock.withLock { (bytes, failure) }
        if let error {
            throw HostError(path: sha256, message: error)
        }
        guard data.count == totalBytes else {
            throw HostError(path: sha256, message: "Module upload incomplete (\(data.count) of \(totalBytes) bytes).")
        }
        let actual = ModuleSHA256.hex(data)
        guard actual == sha256 else {
            throw HostError(path: sha256, message: "Module SHA-256 mismatch (got \(actual.prefix(12))).")
        }
        return data
    }
}

// MARK: - Running model instance

final class HostModelInstance: @unchecked Sendable {
    private static let maximumQueuedOutbound = 256
    private static let maximumQueuedOutboundBytes = 8 << 20

    let id: UInt64
    let root: String
    let owner: String
    let extensionID: String
    let instanceKey: String

    private weak var table: HostExtensionTable?
    private let condition = NSCondition()
    private var model: ModelGuest?
    private var outbound: [ExtensionChannelIn] = []
    private var outboundBytes = 0
    private var attachment = 0
    private var attachedNow = false
    private var terminalFailure: String?
    private var stopped = false

    init(
        id: UInt64,
        root: String,
        owner: String,
        extensionID: String,
        instanceKey: String,
        wasm: [UInt8],
        workspaceRoot: String,
        table: HostExtensionTable
    ) throws {
        self.id = id
        self.root = root
        self.owner = owner
        self.extensionID = extensionID
        self.instanceKey = instanceKey
        self.table = table

        let guest = try ModelGuest(
            wasm: wasm,
            workspaceRoot: workspaceRoot,
            environment: table.modelEnvironment,
            onMessage: { [weak self] bytes in
                self?.enqueueMessage(bytes)
            },
            onLog: { [weak self] line in
                self?.enqueueLog(line)
            },
            onStopped: { [weak self] failure in
                self?.recordFailure(failure.description)
            },
            onEditorAction: { [weak self] action in
                self?.enqueueAction(action)
            },
            onReply: { [weak self] id, bytes in
                self?.enqueueReply(id, bytes)
            }
        )
        self.model = guest
    }

    func start() {
        let guest = condition.withLock { model }
        guest?.start()
    }

    private func enqueueMessage(_ bytes: [UInt8]) {
        condition.lock()
        defer { condition.unlock() }
        guard !stopped, terminalFailure == nil, attachedNow else { return }
        if outbound.count >= Self.maximumQueuedOutbound
            || outboundBytes + bytes.count > Self.maximumQueuedOutboundBytes
        {
            return
        }
        outbound.append(ExtensionChannelIn(kind: .payload, data: Bytes(bytes), message: "", invocation: 0))
        outboundBytes += bytes.count
        condition.broadcast()
    }

    /// A line for the editor's Extensions log. It shares the outbound queue
    /// with the model's messages but only half of it, so a model printing in
    /// a loop cannot crowd out what its view is waiting for; past that, and
    /// while no view is attached, lines are dropped.
    private func enqueueLog(_ line: GuestLogLine) {
        condition.lock()
        defer { condition.unlock() }
        guard !stopped, terminalFailure == nil, attachedNow,
              outbound.count < Self.maximumQueuedOutbound / 2 else { return }
        outbound.append(ExtensionChannelIn(kind: .log, data: Bytes([line.source.rawValue]), message: line.text, invocation: 0))
        condition.broadcast()
    }

    /// What the model asks of the editor goes to the one attached, behind
    /// whatever the model sent before it. Nothing while none is: a request
    /// to open a file is about now, and replaying it on reconnect would be
    /// a surprise.
    private func enqueueAction(_ action: ModelEditorAction) {
        let event: ExtensionChannelIn
        switch action {
        case .openFile(let path, let line, let column):
            var data: [UInt8] = []
            for value in [UInt32(clamping: line), UInt32(clamping: column)] {
                for shift in stride(from: 0, to: 32, by: 8) { data.append(UInt8(truncatingIfNeeded: value >> shift)) }
            }
            event = ExtensionChannelIn(kind: .openFile, data: Bytes(data), message: path, invocation: 0)
        case .notice(let text):
            event = ExtensionChannelIn(kind: .notice, data: Bytes(), message: text, invocation: 0)
        case .configureServer(let server, let overlay):
            event = ExtensionChannelIn(kind: .configureServer, data: Bytes(overlay), message: server, invocation: 0)
        case .setSetting(let key, let value, let user):
            event = ExtensionChannelIn(kind: .setSetting, data: Bytes([user ? 1 : 0] + value), message: key, invocation: 0)
        case .prompt(let request):
            event = ExtensionChannelIn(kind: .prompt, data: Bytes(request), message: "", invocation: 0)
        }
        condition.lock()
        defer { condition.unlock() }
        guard !stopped, terminalFailure == nil, attachedNow, outbound.count < Self.maximumQueuedOutbound else { return }
        outbound.append(event)
        condition.broadcast()
    }

    /// An answer is owed to the editor that asked, so it is not held to the
    /// byte budget messages are (an 8 MiB document's edits are bigger than
    /// that); only to the count. Dropped with no editor attached, which
    /// times the request out there.
    private func enqueueReply(_ id: Int32, _ bytes: [UInt8]) {
        condition.lock()
        defer { condition.unlock() }
        guard !stopped, terminalFailure == nil, attachedNow, outbound.count < Self.maximumQueuedOutbound else { return }
        outbound.append(ExtensionChannelIn(kind: .reply, data: Bytes(bytes), message: "", invocation: id))
        condition.broadcast()
    }

    private func recordFailure(_ message: String) {
        let shouldRemove: Bool = condition.withLock {
            guard !stopped, terminalFailure == nil else { return false }
            terminalFailure = message
            outbound.append(ExtensionChannelIn(kind: .failed, data: Bytes(), message: message, invocation: 0))
            condition.broadcast()
            return true
        }
        if shouldRemove {
            table?.remove(id)
        }
    }

    func attach(writer: NPRPCStreamWriter<ExtensionChannelIn>) -> Int {
        let (mine, guest, failed): (Int, ModelGuest?, String?) = condition.withLock {
            attachment += 1
            attachedNow = true
            outbound.removeAll(keepingCapacity: true)
            outboundBytes = 0
            if let terminalFailure {
                outbound.append(ExtensionChannelIn(kind: .failed, data: Bytes(), message: terminalFailure, invocation: 0))
            } else {
                outbound.append(ExtensionChannelIn(kind: .reset, data: Bytes(), message: "", invocation: 0))
            }
            condition.broadcast()
            return (attachment, model, terminalFailure)
        }

        if failed == nil {
            guest?.sendReset()
        }

        let thread = Thread { [weak self] in
            self?.pump(attachment: mine, writer: writer)
        }
        thread.name = "lava-host.ext-attach"
        thread.start()
        return mine
    }

    private func pump(attachment mine: Int, writer: NPRPCStreamWriter<ExtensionChannelIn>) {
        while true {
            condition.lock()
            while outbound.isEmpty && attachment == mine && !stopped {
                _ = condition.wait(until: Date().addingTimeInterval(0.2))
            }
            guard attachment == mine, !stopped else {
                condition.unlock()
                return
            }
            guard !outbound.isEmpty else {
                condition.unlock()
                continue
            }
            let event = outbound.removeFirst()
            outboundBytes = max(0, outboundBytes - event.data.count)
            condition.unlock()

            guard Self.send(event, on: writer, cancelled: { [weak self] in
                guard let self else { return true }
                return self.condition.withLock { self.attachment != mine || self.stopped }
            }) else {
                return
            }
            if event.kind == .failed || event.kind == .lost {
                return
            }
        }
    }

    private static func send(
        _ event: ExtensionChannelIn,
        on writer: NPRPCStreamWriter<ExtensionChannelIn>,
        cancelled: () -> Bool
    ) -> Bool {
        let done = DispatchSemaphore(value: 0)
        let ok = SendFlag()
        Task.detached {
            do {
                try await writer.write(event)
                ok.set()
            } catch {}
            done.signal()
        }
        while done.wait(timeout: .now() + .milliseconds(200)) == .timedOut {
            if cancelled() { return false }
        }
        return ok.isSet && !cancelled()
    }

    func take(_ input: ExtensionChannelOut, from attachment: Int) {
        let guest: ModelGuest? = condition.withLock {
            guard self.attachment == attachment, !stopped, terminalFailure == nil else { return nil }
            return model
        }
        guard let guest else { return }
        if input.invocation != 0 {
            if input.abandon {
                guest.abandon(input.invocation)
            } else if guest.invoke(input.invocation, Array(input.data)) != 0 {
                // Refused (busy, stopped, too big): an empty answer says so
                // at once, rather than leaving the editor to time out.
                enqueueReply(input.invocation, [])
            }
        } else if input.reset {
            guest.sendReset()
        } else {
            _ = guest.sendMessage(Array(input.data))
        }
    }

    func detach(_ attachment: Int) {
        let mine: Bool = condition.withLock {
            guard self.attachment == attachment else { return false }
            attachedNow = false
            outbound.removeAll(keepingCapacity: true)
            outboundBytes = 0
            condition.broadcast()
            return true
        }
        if mine { detached() }
    }

    func detached() {
        guard let grace = table?.grace else { return }
        let mine = condition.withLock { attachment }
        DispatchQueue.global().asyncAfter(deadline: .now() + grace) { [weak self] in
            guard let self else { return }
            let abandoned = self.condition.withLock { !self.attachedNow && self.attachment == mine }
            if abandoned { self.stop() }
        }
    }

    func stop() {
        let guest: ModelGuest? = condition.withLock {
            guard !stopped else { return nil }
            stopped = true
            outbound.removeAll()
            outboundBytes = 0
            let current = model
            model = nil
            condition.broadcast()
            return current
        }
        table?.remove(id)
        guest?.stop()
    }
}

private final class SendFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var value = false
    func set() { lock.withLock { value = true } }
    var isSet: Bool { lock.withLock { value } }
}
