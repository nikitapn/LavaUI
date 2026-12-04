@_exported import LavaBinaryCoding
@_exported import LavaExtensionProtocol
@_exported import LavaJSONRPC

/// One event arriving on a model's view↔model channel (ADR 004).
public enum ModelChannelEvent: Equatable, Sendable {
    /// One whole message sent by the paired view.
    case message([UInt8])
    /// The view attached (or reattached after a reconnect): resend a fresh snapshot.
    case reset
}

#if os(WASI)
import CLavaModelHost

/// The guest model's side of the workspace host's capabilities (ADR 004):
/// workspace root, non-blocking child processes, timers, log, and the single
/// view↔model channel.
public enum ModelHost {
    public static func log(_ message: String) {
        var bytes = Array(message.utf8)
        bytes.withUnsafeMutableBytes { lava_model_log($0.baseAddress, UInt32($0.count)) }
    }

    /// The workspace folder on the host machine (local or remote).
    public static var workspaceRoot: String {
        var capacity = 256
        while true {
            var out = [UInt8](repeating: 0, count: capacity)
            let length = out.withUnsafeMutableBytes { lava_model_workspace_root($0.baseAddress, UInt32($0.count)) }
            guard length >= 0 else { return "" }
            if Int(length) > capacity {
                capacity = Int(length)
                continue
            }
            return String(decoding: out.prefix(Int(length)), as: UTF8.self)
        }
    }

    /// Entry point for `lava_start`: installs the host-driven Swift concurrency
    /// executor and starts `body` as the root task.
    public static func start(_ body: @escaping @Sendable () async -> Void) {
        ModelHostExecutor.shared.install()
        Task {
            await body()
            lava_model_finish(0)
        }
        ModelHostExecutor.shared.drain()
    }

    /// Entry point returning an explicit exit status (useful for standalone test models).
    public static func start(_ body: @escaping @Sendable () async -> Int32) {
        ModelHostExecutor.shared.install()
        Task {
            let status = await body()
            lava_model_finish(status)
        }
        ModelHostExecutor.shared.drain()
    }

    // MARK: Events

    enum EventKind: Int32 {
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
    }

    nonisolated(unsafe) static var processes: [Int32: HostProcess] = [:]

    static func deliver(kind: Int32, handle: Int32, value: Int64, bytes: [UInt8]) {
        switch EventKind(rawValue: kind) {
        case .stdout: processes[handle]?.received(bytes, error: false)
        case .stderr: processes[handle]?.received(bytes, error: true)
        case .exited: processes.removeValue(forKey: handle)?.exited(Int32(truncatingIfNeeded: value))
        case .writable: processes[handle]?.becameWritable()
        case .timer: ModelHostExecutor.shared.wake(timer: handle)
        case .channelMessage: ModelChannel.deliver(.message(bytes))
        case .channelReset: ModelChannel.deliver(.reset)
        case .fileRead, .fileWritten, .fileListed: HostFiles.answer(handle, status: value, bytes: bytes)
        case .invoke: EditorCommands.received(handle, bytes)
        case nil: log("model: unknown event \(kind)")
        }
        ModelHostExecutor.shared.drain()
    }
}

/// The model's end of the single ordered view↔model channel (ADR 004).
public enum ModelChannel {
    nonisolated(unsafe) private static var pair: (
        stream: AsyncStream<ModelChannelEvent>,
        continuation: AsyncStream<ModelChannelEvent>.Continuation
    ) = AsyncStream.makeStream(of: ModelChannelEvent.self, bufferingPolicy: .unbounded)

    /// Incoming messages and reset notifications from the paired view.
    public static var events: AsyncStream<ModelChannelEvent> { pair.stream }

    /// Sends one whole message to the paired view. Returns true when accepted.
    @discardableResult
    public static func send(_ bytes: [UInt8]) -> Bool {
        var bytes = bytes
        let status = bytes.withUnsafeMutableBytes {
            lava_model_channel_send($0.baseAddress, UInt32($0.count))
        }
        return status == 0
    }

    /// Encodes `value` with `BinaryEncoder` and sends it to the paired view.
    @discardableResult
    public static func send<T: Encodable>(_ value: T) throws -> Bool {
        send(try BinaryEncoder().encode(value))
    }

    static func deliver(_ event: ModelChannelEvent) {
        pair.continuation.yield(event)
    }
}

/// What the editor showing this model's view is asked to do. Each returns
/// false when refused: a path outside the workspace or not a file, too many
/// asked too fast, or no editor to ask (a model run on its own).
public enum ModelEditor {
    /// Opens `path` (absolute, or relative to the workspace root) in a tab,
    /// at `line` and `column`, one-based; 0 leaves the tab's caret.
    @discardableResult
    public static func openFile(_ path: String, line: Int = 0, column: Int = 0) -> Bool {
        var bytes = Array(path.utf8)
        return bytes.withUnsafeMutableBytes {
            lava_model_open_file($0.baseAddress, UInt32($0.count), UInt32(clamping: line), UInt32(clamping: column))
        } == 0
    }

    /// A line for the editor's notice bar; cut to 1000 bytes.
    @discardableResult
    public static func showNotice(_ text: String) -> Bool {
        var bytes = Array(text.utf8.prefix(1000))
        while !bytes.isEmpty, String(validating: bytes, as: UTF8.self) == nil { bytes.removeLast() }
        return bytes.withUnsafeMutableBytes { lava_model_show_notice($0.baseAddress, UInt32($0.count)) } == 0
    }
}

/// The model's side of the extension kinds that run on a model rather than
/// a native library — `command`, `selectionEdit`, `documentActions` (ADR
/// 004). The editor starts one instance of the model per extension for them
/// and asks it things; each answer goes back once, whenever it is ready.
///
/// ```swift
/// @_cdecl("lava_start") func start() {
///     ModelHost.start {
///         await EditorCommands.serve { invocation in
///             switch invocation {
///             case .selectionEdit(_, let selection):
///                 return InvocationResult(edits: [TextEdit(start: selection.start, end: selection.end,
///                                                          text: selection.text.uppercased())])
///             default:
///                 return InvocationResult(error: "not handled")
///             }
///         }
///     }
/// }
/// ```
public enum EditorCommands {
    nonisolated(unsafe) private static var pair: (
        stream: AsyncStream<(Int32, EditorInvocation)>,
        continuation: AsyncStream<(Int32, EditorInvocation)>.Continuation
    ) = AsyncStream.makeStream(of: (Int32, EditorInvocation).self, bufferingPolicy: .unbounded)

    /// Answers every invocation with `handler`, each in a task of its own,
    /// so a long one does not hold up the next. A thrown error is the
    /// answer's `error`. Does not return.
    public static func serve(_ handler: @escaping @Sendable (EditorInvocation) async throws -> InvocationResult) async {
        for await (id, invocation) in pair.stream {
            Task {
                let result: InvocationResult
                do { result = try await handler(invocation) } catch { result = InvocationResult(error: "\(error)") }
                reply(id, result)
            }
        }
    }

    /// Tells the editor a `sidebarSection`'s rows changed, so it asks for
    /// them again: `itemID`'s, or the whole section's (every opened row
    /// with it) for nil. Rows not shown are not asked for.
    @discardableResult
    public static func sectionChanged(_ commandID: String, itemID: String? = nil) -> Bool {
        (try? ModelChannel.send(ModelNotice.sectionChanged(commandID: commandID, itemID: itemID))) ?? false
    }

    /// Tells the editor a `fileDecorations` extension's marks changed, so it
    /// asks for them again — a language server's diagnostics arriving, say.
    @discardableResult
    public static func decorationsChanged(_ commandID: String) -> Bool {
        (try? ModelChannel.send(ModelNotice.decorationsChanged(commandID: commandID))) ?? false
    }

    static func received(_ id: Int32, _ bytes: [UInt8]) {
        guard let invocation = try? BinaryDecoder().decode(EditorInvocation.self, from: bytes) else {
            reply(id, InvocationResult(error: "The model could not read the editor's request."))
            return
        }
        if case .languageServer(let name, let session, let event) = invocation {
            // In order, here: a handler task per invocation would not keep it.
            reply(id, InvocationResult())
            EditorLanguageServers.router.receive(name: name, session: session, event: event)
            return
        }
        pair.continuation.yield((id, invocation))
    }

    private static func reply(_ id: Int32, _ result: InvocationResult) {
        guard var bytes = try? BinaryEncoder().encode(result) else { return }
        _ = bytes.withUnsafeMutableBytes { lava_model_invocation_reply(id, $0.baseAddress, UInt32($0.count)) }
    }
}

/// A file call that failed: `code` is the errno (`EPERM` for a path outside
/// the workspace, `ENOENT`, `EFBIG` over 16 MiB, …), or -1 when the host
/// refused it at once.
public struct HostFileError: Error, Equatable, Sendable {
    public let code: Int32
}

/// The workspace's files, on the machine the model runs on. Paths are
/// absolute or relative to `ModelHost.workspaceRoot`, and stay inside it.
/// What is on disk — not the editor's unsaved edits.
public enum HostFiles {
    nonisolated(unsafe) private static var waiting: [Int32: CheckedContinuation<[UInt8], Error>] = [:]

    public static func read(_ path: String) async throws -> [UInt8] {
        try await request { lava_model_file_read($0, $1) }(path)
    }

    /// The file as UTF-8 text; invalid bytes are replaced.
    public static func readText(_ path: String) async throws -> String {
        String(decoding: try await read(path), as: UTF8.self)
    }

    /// Replaces the file whole; its folder must exist.
    public static func write(_ path: String, _ bytes: [UInt8]) async throws {
        var data = bytes
        _ = try await request { path, length in
            data.withUnsafeMutableBytes { lava_model_file_write(path, length, $0.baseAddress, UInt32($0.count)) }
        }(path)
    }

    public static func write(_ path: String, text: String) async throws {
        try await write(path, Array(text.utf8))
    }

    /// A folder's entries, sorted; a folder's name ends in "/".
    public static func list(_ path: String = ".") async throws -> [String] {
        let bytes = try await request { lava_model_file_list($0, $1) }(path)
        return bytes.isEmpty ? [] : bytes.split(separator: 0, omittingEmptySubsequences: false)
            .map { String(decoding: $0, as: UTF8.self) }
    }

    private static func request(
        _ call: @escaping (UnsafeMutableRawPointer?, UInt32) -> Int32
    ) -> (String) async throws -> [UInt8] {
        { path in
            var bytes = Array(path.utf8)
            let id = bytes.withUnsafeMutableBytes { call($0.baseAddress, UInt32($0.count)) }
            guard id >= 0 else { throw HostFileError(code: -1) }
            return try await withCheckedThrowingContinuation { waiting[id] = $0 }
        }
    }

    static func answer(_ id: Int32, status: Int64, bytes: [UInt8]) {
        guard let continuation = waiting.removeValue(forKey: id) else { return }
        if status < 0 {
            continuation.resume(throwing: HostFileError(code: Int32(truncatingIfNeeded: -status)))
        } else {
            continuation.resume(returning: bytes)
        }
    }
}

public struct ProcessGone: Error, Sendable {}

/// A native child process run by the host in `ModelHost.workspaceRoot`.
public final class HostProcess: @unchecked Sendable {
    public let handle: Int32
    public let output: AsyncStream<[UInt8]>
    public let errors: AsyncStream<[UInt8]>
    private let outputSink: AsyncStream<[UInt8]>.Continuation
    private let errorSink: AsyncStream<[UInt8]>.Continuation
    private var status: Int32?
    private var exitWaiters: [CheckedContinuation<Int32, Never>] = []
    private var writeWaiters: [CheckedContinuation<Void, Never>] = []

    private init(handle: Int32) {
        self.handle = handle
        (output, outputSink) = AsyncStream.makeStream(of: [UInt8].self, bufferingPolicy: .unbounded)
        (errors, errorSink) = AsyncStream.makeStream(of: [UInt8].self, bufferingPolicy: .unbounded)
    }

    public static func start(_ argv: [String]) throws -> HostProcess {
        var bytes = Array(argv.joined(separator: "\0").utf8)
        let handle = bytes.withUnsafeMutableBytes { lava_model_process_start($0.baseAddress, UInt32($0.count)) }
        guard handle >= 0 else { throw ProcessGone() }
        let process = HostProcess(handle: handle)
        ModelHost.processes[handle] = process
        return process
    }

    @discardableResult
    public func write(_ bytes: [UInt8]) async throws -> Bool {
        var bytes = bytes
        let status = bytes.withUnsafeMutableBytes { lava_model_process_write(handle, $0.baseAddress, UInt32($0.count)) }
        switch status {
        case 0: return false
        case 1:
            await withCheckedContinuation { writeWaiters.append($0) }
            return true
        default: throw ProcessGone()
        }
    }

    public func closeInput() {
        lava_model_process_close_input(handle)
    }

    /// Terminates this process on the host.
    public func stop() {
        lava_model_process_stop(handle)
    }

    public var exitStatus: Int32 {
        get async {
            if let status { return status }
            return await withCheckedContinuation { exitWaiters.append($0) }
        }
    }

    func received(_ bytes: [UInt8], error: Bool) {
        (error ? errorSink : outputSink).yield(bytes)
    }

    func becameWritable() {
        let waiters = writeWaiters
        writeWaiters = []
        for waiter in waiters { waiter.resume() }
    }

    func exited(_ code: Int32) {
        status = code
        outputSink.finish()
        errorSink.finish()
        becameWritable()
        let waiters = exitWaiters
        exitWaiters = []
        for waiter in waiters { waiter.resume(returning: code) }
    }
}

// MARK: - Exports

@_cdecl("lava_alloc")
func lavaModelAlloc(_ length: UInt32) -> UnsafeMutableRawPointer {
    UnsafeMutableRawPointer.allocate(byteCount: max(Int(length), 1), alignment: 1)
}

@_cdecl("lava_free")
func lavaModelFree(_ address: UnsafeMutableRawPointer?, _ length: UInt32) {
    address?.deallocate()
}

@_cdecl("lava_event")
func lavaModelEvent(_ kind: Int32, _ handle: Int32, _ value: Int64, _ address: UnsafeRawPointer?, _ length: UInt32) {
    let bytes = address.map { Array(UnsafeRawBufferPointer(start: $0, count: Int(length))) } ?? []
    ModelHost.deliver(kind: kind, handle: handle, value: value, bytes: bytes)
}
#endif
