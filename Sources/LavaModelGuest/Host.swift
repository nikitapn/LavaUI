@_exported import LavaBinaryCoding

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
