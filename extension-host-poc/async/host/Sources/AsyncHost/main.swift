// async-extension-host <model.wasm>: runs a guest whose Swift concurrency is
// driven from here (ADR 004 → Single-threaded instances).
//
// Every call into the guest happens on one serial queue, `guestQueue`, and
// returns as soon as the guest has nothing left to run. Everything slow is
// the host's: processes are read and written on threads of their own, and
// what happens to them — output, exit, room to write — comes back to the
// guest as events, as do timers.

import Foundation
import WasmKit
import WasmKitWASI

let started = DispatchTime.now()
func stamp() -> String {
    String(format: "%7.1f ms", Double(DispatchTime.now().uptimeNanoseconds - started.uptimeNanoseconds) / 1e6)
}

guard CommandLine.arguments.count == 2 else {
    FileHandle.standardError.write(Data("usage: async-extension-host <model.wasm>\n".utf8))
    exit(2)
}

enum EventKind: Int32 {
    case stdout = 1, stderr, exited, writable, timer
}

/// The guest instance. Touched only on `guestQueue`.
final class Guest: @unchecked Sendable {
    let instance: Instance
    let memory: Memory
    /// Calls into the guest, and the time spent inside them.
    var calls = 0
    var busy: UInt64 = 0

    init(instance: Instance) {
        self.instance = instance
        memory = instance.exports[memory: "memory"]!
    }

    func call(_ name: String, _ arguments: [Value] = []) throws -> [Value] {
        let begin = DispatchTime.now().uptimeNanoseconds
        defer {
            calls += 1
            busy += DispatchTime.now().uptimeNanoseconds - begin
        }
        return try instance.exports[function: name]!(arguments)
    }

    /// An event, with its bytes copied into memory the guest allocated.
    func deliver(_ kind: EventKind, handle: Int32, value: Int64 = 0, bytes: Data = Data()) {
        do {
            var address: UInt32 = 0
            if !bytes.isEmpty {
                guard case .i32(let allocated) = try call("lava_alloc", [.i32(UInt32(bytes.count))]).first else { return }
                address = allocated
                try memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: bytes.count) {
                    _ = bytes.copyBytes(to: $0)
                }
            }
            _ = try call("lava_event", [.i32(UInt32(bitPattern: kind.rawValue)), .i32(UInt32(bitPattern: handle)),
                                        .i64(UInt64(bitPattern: value)), .i32(address), .i32(UInt32(bytes.count))])
            if address != 0 { _ = try call("lava_free", [.i32(address), .i32(UInt32(bytes.count))]) }
        } catch {
            print("\(stamp())  host: the guest trapped: \(error)")
            exit(3)
        }
    }

    func bytes(at address: UInt32, count: UInt32) -> Data {
        guard count > 0 else { return Data() }
        return (try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: Int(count)) {
            Data($0)
        }) ?? Data()
    }
}

let guestQueue = DispatchQueue(label: "guest")
nonisolated(unsafe) var guest: Guest!

/// Posts an event to the guest, on its queue.
func post(_ kind: EventKind, handle: Int32, value: Int64 = 0, bytes: Data = Data(), then: (@Sendable () -> Void)? = nil) {
    guestQueue.async {
        guest.deliver(kind, handle: handle, value: value, bytes: bytes)
        then?()
    }
}

// MARK: - Processes

/// A process the guest started. Its pipes are read and written here, on
/// threads of its own; the guest is never blocked by it.
final class HostedProcess: @unchecked Sendable {
    /// What the guest may queue before a write says "wait for room".
    static let inputLimit = 1 << 20
    /// Output chunks posted to the guest and not yet delivered: a reader
    /// past this waits, which stops reading the pipe — a guest that does not
    /// keep up pauses the process rather than filling the host's memory.
    static let outputWindow = 16

    let handle: Int32
    private let process = Process()
    private let stdin = Pipe(), stdout = Pipe(), stderr = Pipe()
    private let condition = NSCondition()
    private var queued: [Data?] = []
    private var queuedBytes = 0
    private var full = false
    private var gone = false

    init(handle: Int32, argv: [String]) throws {
        self.handle = handle
        process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        process.arguments = argv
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
                    post(kind, handle: handle, bytes: data) { window.signal() }
                }
                readers.leave()
            }
        }
        Thread.detachNewThread { [self] in writeLoop() }
        let process = self.process
        Thread.detachNewThread { [self, handle] in
            process.waitUntilExit()
            readers.wait()
            condition.withLock {
                gone = true
                condition.broadcast()
            }
            post(.exited, handle: handle, value: Int64(process.terminationStatus))
        }
    }

    /// From the guest, on its queue: never blocks. 0, room left; 1, queued
    /// past the limit — a `writable` event follows; -1, gone.
    func write(_ data: Data?) -> Int32 {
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

    private func writeLoop() {
        let file = stdin.fileHandleForWriting
        while true {
            condition.lock()
            while queued.isEmpty && !gone { condition.wait() }
            if queued.isEmpty {
                condition.unlock()
                return
            }
            let next = queued.removeFirst()
            condition.unlock()
            guard let next else {
                try? file.close()
                return
            }
            do { try file.write(contentsOf: next) } catch { return }
            condition.lock()
            queuedBytes -= next.count
            let announce = full && queuedBytes <= Self.inputLimit / 2
            if announce { full = false }
            condition.unlock()
            if announce { post(.writable, handle: handle) }
        }
    }
}

nonisolated(unsafe) var processes: [Int32: HostedProcess] = [:]
nonisolated(unsafe) var nextHandle: Int32 = 1
nonisolated(unsafe) var nextTimer: Int32 = 1
nonisolated(unsafe) var timers = 0

// MARK: - Imports

signal(SIGPIPE, SIG_IGN)
let engine = Engine()
let store = Store(engine: engine)
var imports = Imports()
let wasi = try WASIBridgeToHost(args: ["model"], environment: [:], preopens: [WASIBridgeToHost.Preopen]())
wasi.link(to: &imports, store: store)

func define(_ name: String, _ parameters: [ValueType], _ results: [ValueType],
            _ body: @escaping ([Value]) -> [Value]) {
    imports.define(module: "lava_async_v1", name: name,
                   Function(store: store, type: FunctionType(parameters: parameters, results: results)) { _, arguments in
        body(arguments)
    })
}

func i32(_ value: Value) -> UInt32 {
    if case .i32(let raw) = value { return raw }
    return 0
}

define("log", [.i32, .i32], []) { arguments in
    let text = String(decoding: guest.bytes(at: i32(arguments[0]), count: i32(arguments[1])), as: UTF8.self)
    print("\(stamp())  \(text)")
    return []
}
define("process_start", [.i32, .i32], [.i32]) { arguments in
    let argv = guest.bytes(at: i32(arguments[0]), count: i32(arguments[1]))
        .split(separator: 0).map { String(decoding: $0, as: UTF8.self) }
    let handle = nextHandle
    nextHandle += 1
    do {
        processes[handle] = try HostedProcess(handle: handle, argv: argv)
        return [.i32(UInt32(bitPattern: handle))]
    } catch {
        return [.i32(UInt32(bitPattern: -1))]
    }
}
define("process_write", [.i32, .i32, .i32], [.i32]) { arguments in
    let handle = Int32(bitPattern: i32(arguments[0]))
    let data = guest.bytes(at: i32(arguments[1]), count: i32(arguments[2]))
    return [.i32(UInt32(bitPattern: processes[handle]?.write(data) ?? -1))]
}
define("process_close_input", [.i32], []) { arguments in
    _ = processes[Int32(bitPattern: i32(arguments[0]))]?.write(nil)
    return []
}
define("timer_start", [.i64], [.i32]) { arguments in
    guard case .i64(let nanoseconds) = arguments[0] else { return [.i32(0)] }
    let id = nextTimer
    nextTimer += 1
    timers += 1
    DispatchQueue.global().asyncAfter(deadline: .now() + .nanoseconds(Int(min(nanoseconds, UInt64(Int.max))))) {
        post(.timer, handle: id)
    }
    return [.i32(UInt32(bitPattern: id))]
}
define("finish", [.i32], []) { arguments in
    let status = Int32(bitPattern: i32(arguments[0]))
    print("\(stamp())  host: the guest finished with \(status) after \(guest.calls) calls into it, "
          + String(format: "%.1f ms inside them; %d timers", Double(guest.busy) / 1e6, timers))
    guestQueue.async { exit(status) }
    return []
}

// MARK: - Run

let module = try parseWasm(bytes: Array(try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1]))))
let instance = try module.instantiate(store: store, imports: imports)
try wasi.initialize(instance)
guest = Guest(instance: instance)
print("\(stamp())  host: instantiated")
guestQueue.async {
    do { _ = try guest.call("lava_start") } catch {
        print("\(stamp())  host: lava_start trapped: \(error)")
        exit(3)
    }
}
dispatchMain()
