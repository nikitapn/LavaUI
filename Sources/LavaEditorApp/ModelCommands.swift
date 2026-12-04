import Dispatch
import Foundation
import LavaBinaryCoding
import LavaExtensionProtocol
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

    private let lock = NSLock()
    private var instances: [String: Instance] = [:]
    private var nextID: Int32 = 1

    private final class Instance: @unchecked Sendable {
        let module: URL
        let root: String
        var channel: (any ExtensionModelChannel)?
        var failure: String?
        var waiting: [Int32: Waiter] = [:]
        /// The first reset is the start itself; any after it, a restart.
        var started = false

        init(module: URL, root: String) {
            self.module = module
            self.root = root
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
         restarted: @escaping @Sendable (String) -> Void = { _ in }) {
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
        let bytes = try BinaryEncoder().encode(invocation)
        let deadline = DispatchTime.now() + timeout
        let (instance, id, waiter) = lock.withLock { () -> (Instance, Int32, Waiter) in
            let instance = self.instance(for: installed.extensionID, module: module, root: root)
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
        guard waiter.done.wait(timeout: deadline) == .success else {
            lock.withLock { instance.channel }?.abandon(id)
            throw Failure(message: "The extension did not answer within \(Int(timeout)) s.")
        }
        if let failure = waiter.failure { throw Failure(message: failure) }
        guard let reply = waiter.reply, !reply.isEmpty else { throw Failure(message: "The extension refused the request.") }
        do {
            return try BinaryDecoder().decode(InvocationResult.self, from: reply)
        } catch {
            throw Failure(message: "The extension's answer could not be read: \(error)")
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
            let (channel, waiting) = lock.withLock { (instance.channel, instance.waiting) }
            channel?.close()
            for waiter in waiting.values {
                waiter.failure = "The extension was reloaded."
                waiter.done.signal()
            }
        }
    }

    /// Under the lock.
    private func instance(for extensionID: String, module: URL, root: String) -> Instance {
        if let existing = instances[extensionID], existing.failure == nil, existing.module == module,
           existing.root == root {
            return existing
        }
        instances[extensionID]?.channel?.close()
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
            // channel is for the editor, and only notices are understood.
            onMessage: { bytes in
                guard let notice = try? BinaryDecoder().decode(ModelNotice.self, from: bytes) else {
                    log.failure("Sent a message the editor does not understand.", from: origin)
                    return
                }
                notices(extensionID, notice)
            },
            onReset: { [weak self, weak instance] in
                guard let self, let instance else { return }
                let again = self.lock.withLock { () -> Bool in
                    defer { instance.started = true }
                    return instance.started
                }
                if again { restarted(extensionID) }
            },
            onError: { [weak self, weak instance] message in
                log.failure(message, from: origin)
                guard let self, let instance else { return }
                let waiting: [Waiter] = self.lock.withLock {
                    instance.failure = message
                    return Array(instance.waiting.values)
                }
                for waiter in waiting {
                    waiter.failure = message
                    waiter.done.signal()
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
