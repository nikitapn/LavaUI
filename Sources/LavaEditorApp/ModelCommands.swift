import Dispatch
import Foundation
import LavaBinaryCoding
import LavaExtensionProtocol
import LavaLSPCore
import LavaModelRuntime

/// Runs the extension kinds a `model.wasm` can serve instead of a native
/// library — `command`, `selectionEdit`, `documentActions` (ADR 004,
/// "Commands on a model").
///
/// One model instance per extension, started on first use and kept for the
/// session, as a reused discovery worker is: discovery runs every time
/// typing pauses, and starting a module each time would be most of its
/// cost. It is a separate instance from any view's, on the same
/// `WorkspaceExtensions` — so on the host, for a remote folder, beside the
/// files its commands read. A model that stops is started again on the next
/// request.
final class ModelCommands: @unchecked Sendable {
    private let runtime: any WorkspaceExtensions
    private let log: ExtensionLogSink
    private let actions: @Sendable (String, ModelEditorAction) -> Void
    /// What a model says unasked (`ModelNotice`), and that one started again
    /// and has forgotten everything; both with the extension's id, from any
    /// thread.
    private let notices: @Sendable (String, ModelNotice) -> Void
    private let restarted: @Sendable (String) -> Void
    /// Told when the user asks an extension for something, which is when
    /// its model may ask the user something back.
    private let intent: UserIntent

    private let lock = NSLock()
    private var instances: [String: Instance] = [:]
    private var nextID: Int32 = 1
    private var nextSessionID: Int32 = 1

    private final class Instance: @unchecked Sendable {
        let module: URL
        let root: String
        var channel: (any ExtensionModelChannel)?
        var failure: String?
        var waiting: [Int32: Waiter] = [:]
        var languageServers: [Int32: LanguageServerHandle] = [:]
        /// The first reset is the start itself; any after it, a restart.
        var started = false

        init(module: URL, root: String) {
            self.module = module
            self.root = root
        }
    }

    fileprivate final class LanguageServerHandle: @unchecked Sendable {
        private let lock = NSLock()
        private var ended = false
        private let output: @Sendable (Data) -> Void
        private let failed: @Sendable (String) -> Void
        private let exited: @Sendable (ServerExit) -> Void

        init(output: @escaping @Sendable (Data) -> Void,
             failed: @escaping @Sendable (String) -> Void,
             exited: @escaping @Sendable (ServerExit) -> Void) {
            self.output = output
            self.failed = failed
            self.exited = exited
        }

        func deliverOutput(_ data: Data) {
            let active = lock.withLock { !ended }
            guard active else { return }
            output(data)
        }

        func fail(_ message: String) {
            let active = lock.withLock { !ended }
            guard active else { return }
            failed(message)
        }

        func finish(_ status: ServerExit) {
            let shouldNotify: Bool = lock.withLock {
                guard !ended else { return false }
                ended = true
                return true
            }
            if shouldNotify { exited(status) }
        }
    }

    private final class Waiter: @unchecked Sendable {
        let done = DispatchSemaphore(value: 0)
        var reply: [UInt8]?
        var failure: String?
    }

    struct Failure: LocalizedError {
        let message: String
        var errorDescription: String? { message }
    }

    init(runtime: any WorkspaceExtensions, log: ExtensionLogSink,
         actions: @escaping @Sendable (String, ModelEditorAction) -> Void,
         notices: @escaping @Sendable (String, ModelNotice) -> Void = { _, _ in },
         restarted: @escaping @Sendable (String) -> Void = { _ in },
         intent: UserIntent = UserIntent()) {
        self.intent = intent
        self.runtime = runtime
        self.log = log
        self.actions = actions
        self.notices = notices
        self.restarted = restarted
    }

    /// Asks `installed`'s model and waits for the answer: off the main
    /// thread. `root` is the workspace it runs in. Throws on a timeout, a
    /// model that stopped or refused, or an answer that does not decode; an
    /// answer with `error` set is returned as it is.
    func invoke(_ installed: InstalledCommand, _ invocation: EditorInvocation, root: String,
                timeout: Double) throws -> InvocationResult {
        guard let module = installed.model else { throw Failure(message: "The extension has no model.") }
        return try invoke(extensionID: installed.extensionID, module: module, invocation, root: root, timeout: timeout)
    }

    private func invoke(extensionID: String, module: URL, _ invocation: EditorInvocation, root: String,
                        timeout: Double) throws -> InvocationResult {
        let bytes = try BinaryEncoder().encode(invocation)
        var deadline = DispatchTime.now() + timeout
        switch invocation {
        case .command, .selectionEdit, .runAction, .sectionAction:
            intent.begin(extensionID)
        default:
            break
        }
        defer {
            switch invocation {
            case .command, .selectionEdit, .runAction, .sectionAction: intent.end(extensionID)
            default: break
            }
        }
        let (instance, id, waiter) = lock.withLock { () -> (Instance, Int32, Waiter) in
            let instance = self.instance(for: extensionID, module: module, root: root)
            let id = nextID
            nextID = nextID == Int32.max ? 1 : nextID + 1
            let waiter = Waiter()
            instance.waiting[id] = waiter
            return (instance, id, waiter)
        }
        defer { lock.withLock { _ = instance.waiting.removeValue(forKey: id) } }

        // Until the module is read and compiled — or, remote, until the
        // channel attaches — a request is refused; keep asking.
        var status: Int32 = -1
        while true {
            let channel = lock.withLock { instance.failure == nil ? instance.channel : nil }
            guard let channel else { break }
            status = channel.invoke(id, bytes)
            if status == 0 || DispatchTime.now() >= deadline { break }
            Thread.sleep(forTimeInterval: 0.02)
        }
        guard status == 0 else {
            let failure = lock.withLock { instance.failure }
            throw Failure(message: failure ?? (status == 1 ? "The extension is busy." : "The extension did not start in time."))
        }
        // The time the user spends on a question the model asked them is
        // not the model's: while one is open, and for `timeout` after it.
        while waiter.done.wait(timeout: deadline) != .success {
            guard let later = intent.extended(extensionID, deadline: deadline, timeout: timeout) else {
                lock.withLock { instance.channel }?.abandon(id)
                throw Failure(message: "The extension did not answer within \(Int(timeout)) s.")
            }
            deadline = later
        }
        if let failure = waiter.failure { throw Failure(message: failure) }
        guard let reply = waiter.reply, !reply.isEmpty else { throw Failure(message: "The extension refused the request.") }
        do {
            return try BinaryDecoder().decode(InvocationResult.self, from: reply)
        } catch {
            throw Failure(message: "The extension's answer could not be read: \(error)")
        }
    }

    /// Starts a language-server session on `extensionID`'s model instance,
    /// returning a `WorkspaceProcess` whose stdin/stdout cross the model's
    /// channel. Non-blocking: the model compiles in the background and the
    /// first `write` waits for it to be ready.
    func openLanguageServer(
        extensionID: String,
        name: String,
        module: URL,
        root: String,
        output: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void,
        exited: @escaping @Sendable (ServerExit) -> Void
    ) -> any WorkspaceProcess {
        let handle = LanguageServerHandle(output: output, failed: failed, exited: exited)
        let sessionID: Int32 = lock.withLock {
            let instance = self.instance(for: extensionID, module: module, root: root)
            let id = nextSessionID
            nextSessionID = nextSessionID == Int32.max ? 1 : nextSessionID + 1
            instance.languageServers[id] = handle
            return id
        }
        return ModelLanguageServerProcess(
            owner: self, extensionID: extensionID, name: name, module: module, root: root,
            sessionID: sessionID, handle: handle
        )
    }

    fileprivate func sendLanguageServerEvent(
        extensionID: String, module: URL, root: String, name: String,
        session: Int32, event: LanguageServerEvent, timeout: Double
    ) throws {
        let result = try invoke(
            extensionID: extensionID, module: module,
            .languageServer(commandID: name, session: session, event: event),
            root: root, timeout: timeout
        )
        if let error = result.error { throw Failure(message: error) }
    }

    fileprivate func closeLanguageServer(
        extensionID: String, module: URL, root: String, name: String,
        session: Int32, handle: LanguageServerHandle
    ) {
        let removed: LanguageServerHandle? = lock.withLock {
            instances[extensionID]?.languageServers.removeValue(forKey: session)
        }
        DispatchQueue.global(qos: .utility).async { [weak self] in
            if removed != nil {
                _ = try? self?.sendLanguageServerEvent(
                    extensionID: extensionID, module: module, root: root,
                    name: name, session: session, event: .closed, timeout: 1
                )
            }
            handle.finish(ServerExit(status: 0, signaled: true))
        }
    }

    /// Stops every instance: extensions reloaded, or the window closing.
    func stopAll() {
        let stopped = lock.withLock {
            let all = instances.values
            instances.removeAll()
            return all
        }
        for instance in stopped {
            let (channel, waiting, servers) = lock.withLock { () -> ((any ExtensionModelChannel)?, [Waiter], [LanguageServerHandle]) in
                let servers = Array(instance.languageServers.values)
                instance.languageServers.removeAll()
                return (instance.channel, Array(instance.waiting.values), servers)
            }
            channel?.close()
            for waiter in waiting {
                waiter.failure = "The extension was reloaded."
                waiter.done.signal()
            }
            for server in servers {
                server.finish(ServerExit(status: 0, signaled: true))
            }
        }
    }

    /// Under the lock.
    private func instance(for extensionID: String, module: URL, root: String) -> Instance {
        if let existing = instances[extensionID], existing.failure == nil, existing.module == module,
           existing.root == root || root.hasPrefix(existing.root.hasSuffix("/") ? existing.root : existing.root + "/") {
            return existing
        }
        if let replaced = instances[extensionID] {
            let servers = Array(replaced.languageServers.values)
            replaced.languageServers.removeAll()
            replaced.channel?.close()
            if !servers.isEmpty {
                DispatchQueue.global(qos: .utility).async {
                    for server in servers { server.finish(ServerExit(status: 0, signaled: true)) }
                }
            }
        }
        let instance = Instance(module: module, root: root)
        instances[extensionID] = instance
        let origin = extensionID + "/model"
        let log = log, actions = actions, notices = notices, restarted = restarted
        instance.channel = runtime.openModel(
            extensionID: extensionID,
            instanceKey: "commands",
            modelURL: module,
            workspaceRoot: root,
            // A model serving commands has no view: what it sends on the
            // channel is for the editor — notices and language-server bytes.
            onMessage: { [weak self, weak instance] bytes in
                guard let notice = try? BinaryDecoder().decode(ModelNotice.self, from: bytes) else {
                    log.failure("Sent a message the editor does not understand.", from: origin)
                    return
                }
                switch notice {
                case .languageServerOutput(let session, let data):
                    let handle = self?.lock.withLock { instance?.languageServers[session] }
                    handle?.deliverOutput(Data(data))
                case .languageServerExited(let session):
                    let handle = self?.lock.withLock { instance?.languageServers.removeValue(forKey: session) }
                    handle?.finish(ServerExit(status: 0, signaled: false))
                case .sectionChanged, .decorationsChanged, .output:
                    notices(extensionID, notice)
                }
            },
            onReset: { [weak self, weak instance] in
                guard let self, let instance else { return }
                let (again, servers) = self.lock.withLock { () -> (Bool, [LanguageServerHandle]) in
                    defer { instance.started = true }
                    guard instance.started else { return (false, []) }
                    let servers = Array(instance.languageServers.values)
                    instance.languageServers.removeAll()
                    return (true, servers)
                }
                for server in servers { server.finish(ServerExit(status: 1, signaled: false)) }
                if again { restarted(extensionID) }
            },
            onError: { [weak self, weak instance] message in
                log.failure(message, from: origin)
                guard let self, let instance else { return }
                let (waiting, servers) = self.lock.withLock { () -> ([Waiter], [LanguageServerHandle]) in
                    instance.failure = message
                    let servers = Array(instance.languageServers.values)
                    instance.languageServers.removeAll()
                    return (Array(instance.waiting.values), servers)
                }
                for waiter in waiting {
                    waiter.failure = message
                    waiter.done.signal()
                }
                for server in servers {
                    server.fail(message)
                    server.finish(ServerExit(status: 1, signaled: false))
                }
            },
            onLog: { line in log.write(line, from: origin) },
            onEditorAction: { action in actions(extensionID, action) },
            onReply: { [weak self, weak instance] id, bytes in
                guard let self, let instance else { return }
                guard let waiter = self.lock.withLock({ instance.waiting[id] }) else { return }
                waiter.reply = bytes
                waiter.done.signal()
            }
        )
        return instance
    }
}

private final class ModelLanguageServerProcess: WorkspaceProcess, @unchecked Sendable {
    private weak var owner: ModelCommands?
    private let extensionID: String
    private let name: String
    private let module: URL
    private let root: String
    private let sessionID: Int32
    private let handle: ModelCommands.LanguageServerHandle
    private let lock = NSLock()
    private var started = false
    private var closed = false

    init(owner: ModelCommands, extensionID: String, name: String, module: URL, root: String,
         sessionID: Int32, handle: ModelCommands.LanguageServerHandle) {
        self.owner = owner
        self.extensionID = extensionID
        self.name = name
        self.module = module
        self.root = root
        self.sessionID = sessionID
        self.handle = handle
    }

    func write(_ data: Data) throws {
        let needStart: Bool = try lock.withLock {
            if closed { throw ModelCommands.Failure(message: "The language server has stopped.") }
            if !started {
                started = true
                return true
            }
            return false
        }
        guard let owner else { throw ModelCommands.Failure(message: "The extension host has stopped.") }
        if needStart {
            try owner.sendLanguageServerEvent(
                extensionID: extensionID, module: module, root: root,
                name: name, session: sessionID, event: .started, timeout: 25
            )
        }
        try owner.sendLanguageServerEvent(
            extensionID: extensionID, module: module, root: root,
            name: name, session: sessionID, event: .input(Array(data)), timeout: 25
        )
    }

    func closeInput() {}

    func kill() {
        let shouldClose: Bool = lock.withLock {
            guard !closed else { return false }
            closed = true
            return true
        }
        guard shouldClose else { return }
        if let owner {
            owner.closeLanguageServer(
                extensionID: extensionID, module: module, root: root,
                name: name, session: sessionID, handle: handle
            )
        } else {
            DispatchQueue.global(qos: .utility).async { [handle] in
                handle.finish(ServerExit(status: 0, signaled: true))
            }
        }
    }
}

/// Routes `ModelLanguageServerCommand` launches to `ModelCommands`, and
/// passes native language-server commands straight to `base` (local or remote).
struct ModelLanguageServerProcesses: WorkspaceProcesses {
    let base: any WorkspaceProcesses
    let models: ModelCommands

    func languageServer(
        command: [String], directory: URL,
        output: @escaping @Sendable (Data) -> Void,
        diagnostics: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void,
        exited: @escaping @Sendable (ServerExit) -> Void
    ) throws -> any WorkspaceProcess {
        if let target = ModelLanguageServerCommand.parse(command) {
            return models.openLanguageServer(
                extensionID: target.extensionID, name: target.name, module: target.module,
                root: directory.path, output: output, failed: failed, exited: exited
            )
        }
        return try base.languageServer(
            command: command, directory: directory, output: output,
            diagnostics: diagnostics, failed: failed, exited: exited
        )
    }
}
