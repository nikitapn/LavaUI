import CHostAsync

/// The guest's side of the host's capabilities, as Swift concurrency: what
/// the host reports as events — a process's output, its exit, room to write,
/// a timer — resumes whatever task waits on it.
public enum Host {
    public static func log(_ message: String) {
        var bytes = Array(message.utf8)
        bytes.withUnsafeMutableBytes { lava_log($0.baseAddress, UInt32($0.count)) }
    }

    /// The guest's entry: `body` as the first task. The host calls
    /// `lava_start` once; `finish` is said when `body` returns.
    public static func start(_ body: @escaping @Sendable () async -> Int32) {
        HostExecutor.shared.install()
        Task {
            let status = await body()
            lava_finish(status)
        }
        HostExecutor.shared.drain()
    }

    // MARK: Events

    enum EventKind: Int32 {
        case stdout = 1, stderr, exited, writable, timer
    }

    nonisolated(unsafe) static var processes: [Int32: HostProcess] = [:]

    /// One event from the host, then everything it set going.
    static func deliver(kind: Int32, handle: Int32, value: Int64, bytes: [UInt8]) {
        switch EventKind(rawValue: kind) {
        case .stdout: processes[handle]?.received(bytes, error: false)
        case .stderr: processes[handle]?.received(bytes, error: true)
        case .exited: processes.removeValue(forKey: handle)?.exited(Int32(truncatingIfNeeded: value))
        case .writable: processes[handle]?.becameWritable()
        case .timer: HostExecutor.shared.wake(timer: handle)
        case nil: log("unknown event \(kind)")
        }
        HostExecutor.shared.drain()
    }
}

public struct ProcessGone: Error {}

/// A native process the host runs for this guest. Its pipes are the host's:
/// writing queues on the host and returns, and output arrives as events.
public final class HostProcess: @unchecked Sendable {
    public let handle: Int32
    /// Its stdout, as the host read it.
    public let output: AsyncStream<[UInt8]>
    /// Its stderr.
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
        let handle = bytes.withUnsafeMutableBytes { lava_process_start($0.baseAddress, UInt32($0.count)) }
        guard handle >= 0 else { throw ProcessGone() }
        let process = HostProcess(handle: handle)
        Host.processes[handle] = process
        return process
    }

    /// Queued on the host. Suspends only when the host holds as much as it
    /// will for this process, until it has written some of it — true then.
    @discardableResult
    public func write(_ bytes: [UInt8]) async throws -> Bool {
        var bytes = bytes
        let status = bytes.withUnsafeMutableBytes { lava_process_write(handle, $0.baseAddress, UInt32($0.count)) }
        switch status {
        case 0: return false
        case 1:
            await withCheckedContinuation { writeWaiters.append($0) }
            return true
        default: throw ProcessGone()
        }
    }

    public func closeInput() {
        lava_process_close_input(handle)
    }

    /// Its exit status, once it has exited and its output was delivered.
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
func lavaAlloc(_ length: UInt32) -> UnsafeMutableRawPointer {
    UnsafeMutableRawPointer.allocate(byteCount: max(Int(length), 1), alignment: 1)
}

@_cdecl("lava_free")
func lavaFree(_ address: UnsafeMutableRawPointer?, _ length: UInt32) {
    address?.deallocate()
}

@_cdecl("lava_event")
func lavaEvent(_ kind: Int32, _ handle: Int32, _ value: Int64, _ address: UnsafeRawPointer?, _ length: UInt32) {
    let bytes = address.map { Array(UnsafeRawBufferPointer(start: $0, count: Int(length))) } ?? []
    Host.deliver(kind: kind, handle: handle, value: value, bytes: bytes)
}
