import Dispatch
import Foundation
import LavaModelRuntime
#if canImport(LavaEditorRemote)
import LavaEditorRemote
#endif

/// One open view ↔ model channel for a paired WASM extension (ADR 004).
///
/// Implementations live behind `WorkspaceSeam`: `LocalWorkspaceExtensions`
/// runs `ModelGuest` in-process inside the editor; remote workspaces run the
/// exact same `model.wasm` on `LavaEditorHost` and bridge messages over NPRPC.
protocol ExtensionModelChannel: AnyObject, Sendable {
    /// Non-blocking view → model send: 0 = accepted, 1 = queue full, -1 = closed.
    @discardableResult
    func send(_ bytes: [UInt8]) -> Int32

    /// Notifies the model that the view restarted / reattached and needs a
    /// fresh snapshot.
    func reset()

    /// Asks the model on the editor's behalf (`EditorInvocation` bytes);
    /// the answer comes to `onReply` with the same id. 0 = sent, 1 = busy,
    /// -1 = not (yet) running or closed.
    @discardableResult
    func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32

    /// The caller stopped waiting for `id`.
    func abandon(_ id: Int32)

    /// Permanently closes the channel and stops the model.
    func close()
}

/// Where paired WASM extension models run: locally or on the remote host.
protocol WorkspaceExtensions: Sendable {
    func openModel(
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
    ) -> any ExtensionModelChannel
}

/// Runs `model.wasm` locally inside `LavaEditor` over `LavaModelRuntime`.
struct LocalWorkspaceExtensions: WorkspaceExtensions {
    static let maximumModuleBytes = 64 << 20

    func openModel(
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
    ) -> any ExtensionModelChannel {
        LocalExtensionModelChannel(
            extensionID: extensionID,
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

private final class LocalExtensionModelChannel: ExtensionModelChannel, @unchecked Sendable {
    private static let maximumPendingMessages = 64
    private static let maximumPendingBytes = 4 << 20

    private let lock = NSLock()
    private var guest: ModelGuest?
    private var closed = false
    private var pendingMessages: [[UInt8]] = []
    private var pendingBytes = 0

    init(
        extensionID: String,
        modelURL: URL,
        workspaceRoot: String,
        onMessage: @escaping @Sendable ([UInt8]) -> Void,
        onReset: @escaping @Sendable () -> Void,
        onError: @escaping @Sendable (String) -> Void,
        onLog: @escaping @Sendable (GuestLogLine) -> Void,
        onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void,
        onReply: @escaping @Sendable (Int32, [UInt8]) -> Void
    ) {
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            guard let self else { return }
            if self.lock.withLock({ self.closed }) { return }
            do {
                guard let size = try modelURL.resourceValues(forKeys: [.fileSizeKey]).fileSize,
                      size <= LocalWorkspaceExtensions.maximumModuleBytes else {
                    throw Failure("The model module is larger than \(LocalWorkspaceExtensions.maximumModuleBytes >> 20) MiB.")
                }
                let data = try Data(contentsOf: modelURL)
                guard data.count <= LocalWorkspaceExtensions.maximumModuleBytes else {
                    throw Failure("The model module is larger than \(LocalWorkspaceExtensions.maximumModuleBytes >> 20) MiB.")
                }
                let guest = try ModelGuest(
                    wasm: Array(data),
                    workspaceRoot: workspaceRoot,
                    onMessage: onMessage,
                    onLog: onLog,
                    onStopped: { [weak self] failure in
                        guard let self else { return }
                        let wasClosed = self.lock.withLock { self.closed }
                        if !wasClosed {
                            onError("The extension model stopped: \(failure).")
                        }
                    },
                    onEditorAction: onEditorAction,
                    onReply: onReply
                )
                let queued: [[UInt8]]? = self.lock.withLock {
                    if self.closed { return nil }
                    self.guest = guest
                    let items = self.pendingMessages
                    self.pendingMessages.removeAll()
                    self.pendingBytes = 0
                    return items
                }
                guard let queued else {
                    guest.stop()
                    return
                }
                guest.start()
                guest.sendReset()
                onReset()
                for message in queued {
                    _ = guest.sendMessage(message)
                }
            } catch {
                let wasClosed = self.lock.withLock {
                    let c = self.closed
                    self.closed = true
                    self.pendingMessages.removeAll()
                    self.pendingBytes = 0
                    return c
                }
                if !wasClosed {
                    onError("The extension model failed to start: \(error)")
                }
            }
        }
    }

    deinit {
        close()
    }

    @discardableResult
    func send(_ bytes: [UInt8]) -> Int32 {
        let running: ModelGuest?
        lock.lock()
        if closed {
            lock.unlock()
            return -1
        }
        if let guest {
            running = guest
            lock.unlock()
            return running!.sendMessage(bytes)
        }
        if pendingMessages.count >= Self.maximumPendingMessages
            || pendingBytes + bytes.count > Self.maximumPendingBytes
        {
            lock.unlock()
            return 1
        }
        pendingMessages.append(bytes)
        pendingBytes += bytes.count
        lock.unlock()
        return 0
    }

    /// -1 until the model has started: the caller retries until its
    /// deadline, which covers the module being read and compiled.
    @discardableResult
    func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 {
        let running: ModelGuest? = lock.withLock { closed ? nil : guest }
        return running?.invoke(id, bytes) ?? -1
    }

    func abandon(_ id: Int32) {
        let running: ModelGuest? = lock.withLock { closed ? nil : guest }
        running?.abandon(id)
    }

    func reset() {
        let running: ModelGuest? = lock.withLock {
            if closed { return nil }
            pendingMessages.removeAll(keepingCapacity: true)
            pendingBytes = 0
            return guest
        }
        running?.sendReset()
    }

    func close() {
        let running: ModelGuest? = lock.withLock {
            if closed { return nil }
            closed = true
            pendingMessages.removeAll()
            pendingBytes = 0
            let current = guest
            guest = nil
            return current
        }
        running?.stop()
    }

    private struct Failure: Error, CustomStringConvertible {
        let description: String
        init(_ description: String) { self.description = description }
    }
}

#if canImport(LavaEditorRemote)
/// Bridges `RemoteWorkspaceExtensions` into the editor's `WorkspaceExtensions`
/// seam so paired WASM extensions run their `model.wasm` on `LavaEditorHost`.
struct RemoteWorkspaceExtensionsAdapter: WorkspaceExtensions {
    let remote: RemoteWorkspaceExtensions

    func openModel(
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
    ) -> any ExtensionModelChannel {
        RemoteChannelBox(remote.openModel(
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
        ))
    }

    private final class RemoteChannelBox: ExtensionModelChannel, @unchecked Sendable {
        private let channel: RemoteModelChannel
        init(_ channel: RemoteModelChannel) { self.channel = channel }
        func send(_ bytes: [UInt8]) -> Int32 { channel.send(bytes) }
        func reset() { channel.reset() }
        func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 { channel.invoke(id, bytes) }
        func abandon(_ id: Int32) { channel.abandon(id) }
        func close() { channel.close() }
    }
}
#endif
