import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaEditorHostAPI
import LavaLSPCore
import LavaTermCore
import NPRPC

/// Every language server and shell the host runs, whoever started them.
///
/// They belong to the host rather than to a session (docs/lavaeditor-remote.md
/// → One host per user): a dropped connection detaches a process, and it runs
/// on for `grace` seconds, its output kept, so that the editor reconnecting
/// finds it where it was. Only the laptop that started it may attach again.
public final class HostProcessTable: @unchecked Sendable {
    /// How long a process nobody is attached to keeps running.
    public let grace: TimeInterval
    /// What language servers start with. Read once, the first time one is.
    private let environmentSource: @Sendable () -> [String: String]?
    private lazy var environment: [String: String]? = environmentSource()
    private let lock = NSLock()
    private var processes: [UInt64: HostProcess] = [:]

    public init(grace: TimeInterval = 60,
                environment: @escaping @Sendable () -> [String: String]? = { nil }) {
        self.grace = grace
        self.environmentSource = environment
    }

    var serverEnvironment: [String: String]? { lock.withLock { environment } }

    public var count: Int { lock.withLock { processes.count } }

    func add(_ process: HostProcess) {
        lock.withLock { processes[process.id] = process }
    }

    func find(_ id: UInt64) -> HostProcess? {
        lock.withLock { processes[id] }
    }

    func remove(_ id: UInt64) {
        lock.withLock { _ = processes.removeValue(forKey: id) }
    }

    /// Ends what runs for `root` on behalf of anyone but `owner`: the folder
    /// was taken over by another laptop, whose editor has its own servers to
    /// start and no use for another's shells.
    func stopAll(root: String, except owner: String) {
        let doomed = lock.withLock { processes.values.filter { $0.root == root && $0.owner != owner } }
        for process in doomed { process.stop() }
    }

    func newId() -> UInt64 {
        lock.withLock {
            var id: UInt64
            repeat { id = UInt64.random(in: 1...UInt64.max) } while processes[id] != nil
            return id
        }
    }
}

/// The programs the editor runs on a host, and what a host lacking them
/// means — said in the editor's window when it connects, and when one fails
/// to start.
public enum HostTools {
    public static let required = ["rg", "clangd", "sourcekit-lsp", "pylsp"]

    public static let summary = "A remote host needs ripgrep (rg) for search and Find File, "
        + "clangd for C and C++, the Swift toolchain (sourcekit-lsp) for Swift, "
        + "and python-lsp-server (pylsp) for Python."

    /// `name`, as `env` would find it on `PATH`.
    public static func find(_ name: String,
                            path: String? = ProcessInfo.processInfo.environment["PATH"]) -> String? {
        for folder in (path ?? "/usr/bin:/bin").split(separator: ":") where !folder.isEmpty {
            let candidate = "\(folder)/\(name)"
            if FileManager.default.isExecutableFile(atPath: candidate) { return candidate }
        }
        return nil
    }

    static func missing() -> [String] {
        required.filter { find($0) == nil }
    }
}

/// A login shell's environment: what a language server on `PATH` needs, when
/// the host itself was started by a non-interactive `ssh` command. Nil when
/// the shell would not say within a few seconds.
public func loginEnvironment() -> [String: String]? {
    let shell = ProcessInfo.processInfo.environment["SHELL"] ?? "/bin/sh"
    let process = Process()
    process.executableURL = URL(fileURLWithPath: shell)
    // By its path: the login PATH this is reading may well not have it.
    process.arguments = ["-l", "-c", "/usr/bin/env -0"]
    let output = Pipe()
    process.standardOutput = output
    process.standardError = FileHandle.nullDevice
    process.standardInput = FileHandle.nullDevice
    do { try process.run() } catch { return nil }
    let timer = DispatchWorkItem { if process.isRunning { process.terminate() } }
    DispatchQueue.global().asyncAfter(deadline: .now() + 5, execute: timer)
    let data = output.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    timer.cancel()
    guard process.terminationStatus == 0 else { return nil }
    var environment: [String: String] = [:]
    for entry in data.split(separator: 0) {
        guard let equals = entry.firstIndex(of: UInt8(ascii: "=")) else { continue }
        let name = String(decoding: entry[entry.startIndex..<equals], as: UTF8.self)
        environment[name] = String(decoding: entry[(equals + 1)...], as: UTF8.self)
    }
    for name in ["SHLVL", "_", "PWD", "OLDPWD"] { environment[name] = nil }
    return environment.isEmpty ? nil : environment
}

// MARK: - The servant

/// One session's `RemoteProcesses`: starts processes for its workspace, and
/// attaches to the ones its laptop started — in this session or an earlier.
final class ProcessesServantImpl: RemoteProcessesServant, @unchecked Sendable {
    private let table: HostProcessTable
    private let lease: WorkspaceLease
    private let owner: String

    init(table: HostProcessTable, lease: WorkspaceLease, owner: String) {
        self.table = table
        self.lease = lease
        self.owner = owner
        super.init()
    }

    override func languageServer(command: [String], directory: String) throws -> UInt64 {
        try lease.check(directory)
        // Said now, by name, rather than as `env`'s exit 127 three restarts
        // later.
        if let name = command.first, !name.contains("/"),
           HostTools.find(name, path: table.serverEnvironment?["PATH"]
                                    ?? ProcessInfo.processInfo.environment["PATH"]) == nil {
            throw HostError(path: directory, message: "\(name) is not installed on the host (not on its PATH).")
        }
        let process = HostProcess(id: table.newId(), root: lease.root, owner: owner, kind: .server,
                                  table: table)
        let local = LocalWorkspaceProcesses(environment: table.serverEnvironment)
        let log = process.log
        do {
            let server = try local.languageServer(
                command: command, directory: URL(fileURLWithPath: directory),
                output: { log.append(.stdout, $0) },
                diagnostics: { log.append(.stderr, $0) },
                failed: { log.append(ProcessEvent(kind: .failed, data: Bytes(), status: 0, signaled: false,
                                                  message: $0, inputTaken: 0)) },
                exited: { exit in
                    log.finish(ProcessEvent(kind: .exited, data: Bytes(), status: exit.status,
                                            signaled: exit.signaled, message: "", inputTaken: 0))
                })
            process.run(server: server)
        } catch {
            throw HostError(path: directory, message: String(describing: error))
        }
        table.add(process)
        process.detached()
        return process.id
    }

    override func shell(cols: UInt32, rows: UInt32, directory: String?) throws -> UInt64 {
        try lease.check(directory ?? lease.root)
        let process = HostProcess(id: table.newId(), root: lease.root, owner: owner, kind: .shell, table: table)
        let log = process.log
        let pty = PtySession(
            onData: { log.append(.stdout, $0) },
            onExit: { status in
                log.finish(ProcessEvent(kind: .exited, data: Bytes(), status: status, signaled: false,
                                        message: "", inputTaken: 0))
            })
        guard pty.start(cols: Int(cols), rows: Int(rows), directory: directory) else {
            throw HostError(path: directory ?? lease.root, message: "Could not start a shell")
        }
        process.run(shell: pty)
        table.add(process)
        process.detached()
        return process.id
    }

    override func attach(id: UInt64, next: UInt64, stream: NPRPCBidiStream<ProcessEvent, ProcessInput>) async {
        let writer = stream.writer
        guard !lease.isRevoked, let process = table.find(id), process.owner == owner,
              process.root == lease.root else {
            try? await writer.write(ProcessEvent(kind: .lost, data: Bytes(), status: 0, signaled: false,
                                                 message: "The host no longer runs it.", inputTaken: 0))
            writer.close()
            return
        }
        let attachment = process.attach(writer: writer, next: next)
        let reader = stream.reader
        lease.whenRevoked { _ in reader.cancel() }
        do {
            for try await input in reader {
                process.take(input, from: attachment)
            }
        } catch {}
        process.detach(attachment)
        writer.close()
    }

    override func stop(id: UInt64) {
        guard let process = table.find(id), process.owner == owner else { return }
        process.stop()
    }
}

// MARK: - A process

/// A language server or a shell, and everything about it that must outlive
/// the editor's connection: its numbered output, the input it has taken,
/// and who is attached.
final class HostProcess: @unchecked Sendable {
    enum Kind { case server, shell }

    let id: UInt64
    let root: String
    /// The laptop that started it: its certificate's fingerprint, or its name.
    let owner: String
    let kind: Kind
    let log: ProcessEventLog
    private weak var table: HostProcessTable?
    private let input: ProcessInputQueue

    private let lock = NSLock()
    private var server: (any WorkspaceProcess)?
    private var shell: PtySession?
    /// The attachment input is taken from; a newer one supersedes it.
    private var attachment = 0
    private var attachedNow = false
    private var stopped = false

    init(id: UInt64, root: String, owner: String, kind: Kind, table: HostProcessTable) {
        self.id = id
        self.root = root
        self.owner = owner
        self.kind = kind
        self.table = table
        // A server's replies are large now and then (a whole file's semantic
        // tokens); a shell's screen is redrawn often and needs less kept.
        log = ProcessEventLog(capacity: kind == .server ? 16 << 20 : 4 << 20)
        input = ProcessInputQueue(rewritingInitialize: kind == .server)
    }

    func run(server: any WorkspaceProcess) {
        lock.withLock { self.server = server }
        input.start { [weak self] data in
            guard let server = self?.lock.withLock({ self?.server }) else { return false }
            if let data {
                do { try server.write(data) } catch { return false }
            } else {
                server.closeInput()
            }
            return true
        }
    }

    func run(shell: PtySession) {
        lock.withLock { self.shell = shell }
        input.start { [weak self] data in
            guard let shell = self?.lock.withLock({ self?.shell }) else { return false }
            if let data { shell.write(data) }
            return true
        }
    }

    /// Starts sending to `writer` from event `next`, superseding whoever was
    /// attached. Returns the attachment, which input is taken from.
    func attach(writer: NPRPCStreamWriter<ProcessEvent>, next: UInt64) -> Int {
        let (mine, taken) = lock.withLock { () -> (Int, UInt64) in
            self.attachment += 1
            attachedNow = true
            // Read under the same lock `take` holds while queueing, so no
            // input of the old attachment can land after this count.
            return (self.attachment, input.taken)
        }
        log.wake()
        let log = log, input = input
        let thread = Thread { [weak self] in
            let pump = EventPump(writer: writer) { [weak self] in
                guard let self else { return true }
                return self.lock.withLock { self.attachment != mine || self.stopped }
            }
            guard pump.send(ProcessEvent(kind: .attached, data: Bytes(), status: 0, signaled: false,
                                         message: "", inputTaken: taken)) else { return }
            var number = next
            while true {
                switch log.event(number, cancelled: pump.cancelled) {
                case .event(var event):
                    event.inputTaken = input.taken
                    guard pump.send(event) else { return }
                    if event.kind == .exited { return }
                    number += 1
                case .forgotten:
                    _ = pump.send(ProcessEvent(kind: .lost, data: Bytes(), status: 0, signaled: false,
                                               message: "The host no longer has its output.", inputTaken: 0))
                    return
                case .cancelled:
                    return
                }
            }
        }
        thread.name = "lava-host.attach"
        thread.start()
        return mine
    }

    func take(_ message: ProcessInput, from attachment: Int) {
        if let received = message.received { log.forget(below: received) }
        let (current, shell) = lock.withLock { (self.attachment == attachment && !stopped, self.shell) }
        guard current else { return }
        if let cols = message.cols, let rows = message.rows {
            shell?.resize(cols: Int(cols), rows: Int(rows))
        }
        lock.withLock {
            guard self.attachment == attachment else { return }
            if let data = message.data, !data.isEmpty { input.push(Data(data)) }
            if message.endOfInput == true { input.push(nil) }
        }
    }

    /// The attachment ended without a `Stop`: the connection went. The
    /// process runs on for the grace period.
    func detach(_ attachment: Int) {
        let mine = lock.withLock { () -> Bool in
            guard self.attachment == attachment else { return false }
            attachedNow = false
            return true
        }
        log.wake()
        if mine { detached() }
    }

    /// Nobody is attached: ended after `grace` unless somebody attaches.
    func detached() {
        guard let grace = table?.grace else { return }
        let attachment = lock.withLock { self.attachment }
        DispatchQueue.global().asyncAfter(deadline: .now() + grace) { [weak self] in
            guard let self else { return }
            let abandoned = self.lock.withLock { !self.attachedNow && self.attachment == attachment }
            if abandoned { self.stop() }
        }
    }

    func stop() {
        let (server, shell) = lock.withLock { () -> ((any WorkspaceProcess)?, PtySession?) in
            guard !stopped else { return (nil, nil) }
            stopped = true
            defer { self.server = nil; self.shell = nil }
            return (self.server, self.shell)
        }
        table?.remove(id)
        log.close()
        input.close()
        server?.kill()
        if let shell { DispatchQueue.global().async { shell.stop() } }
    }
}

/// Sends events to one attachment from a thread of its own, waiting for the
/// editor's credits — a slow network slows the pump, and the log keeps what
/// it has not sent.
private struct EventPump {
    let writer: NPRPCStreamWriter<ProcessEvent>
    let cancelled: () -> Bool

    init(writer: NPRPCStreamWriter<ProcessEvent>, cancelled: @escaping () -> Bool) {
        self.writer = writer
        self.cancelled = cancelled
    }

    /// False once the write failed or the attachment ended. A write parked
    /// on credits that will never come — the connection went — is given up
    /// when the attachment ends.
    func send(_ event: ProcessEvent) -> Bool {
        let done = DispatchSemaphore(value: 0)
        let result = Flag()
        let writer = writer
        Task.detached {
            do {
                try await writer.write(event)
                result.set()
            } catch {}
            done.signal()
        }
        while done.wait(timeout: .now() + .milliseconds(200)) == .timedOut {
            if cancelled() { return false }
        }
        return result.isSet && !cancelled()
    }
}

private final class Flag: @unchecked Sendable {
    private let lock = NSLock()
    private var value = false
    func set() { lock.withLock { value = true } }
    var isSet: Bool { lock.withLock { value } }
}

// MARK: - Output

/// A process's events, numbered from 0 and kept until the editor says it
/// has them. Appending blocks while `capacity` bytes are kept, which stops
/// the reading of the process: the editor not keeping up — or not being
/// there at all — pauses it, and loses nothing.
final class ProcessEventLog: @unchecked Sendable {
    enum Next {
        case event(ProcessEvent)
        /// Asked for an event the editor already said it had.
        case forgotten
        case cancelled
    }

    private let condition = NSCondition()
    private let capacity: Int
    private var events: [ProcessEvent] = []
    /// The number of `events[0]`.
    private var first: UInt64 = 0
    private var bytes = 0
    /// The last event is in: `exited` came.
    private var finished = false
    /// Stopped: nothing more is appended, and nothing waits.
    private var closed = false

    init(capacity: Int) {
        self.capacity = capacity
    }

    func append(_ kind: ProcessEventKind, _ data: Data) {
        append(ProcessEvent(kind: kind, data: Bytes(data), status: 0, signaled: false, message: "",
                            inputTaken: 0))
    }

    func append(_ event: ProcessEvent) {
        condition.lock()
        defer { condition.unlock() }
        while bytes >= capacity && !closed { condition.wait() }
        guard !closed, !finished else { return }
        events.append(event)
        bytes += event.data.count
        condition.broadcast()
    }

    /// The last event. Never waits for room: it is small, and the process
    /// is gone, so there is nothing left to pause.
    func finish(_ event: ProcessEvent) {
        condition.lock()
        defer { condition.unlock() }
        guard !closed, !finished else { return }
        events.append(event)
        finished = true
        condition.broadcast()
    }

    /// The editor has every event below `number`.
    func forget(below number: UInt64) {
        condition.lock()
        defer { condition.unlock() }
        guard number > first else { return }
        let count = Int(min(number - first, UInt64(events.count)))
        for event in events.prefix(count) { bytes -= event.data.count }
        events.removeFirst(count)
        first += UInt64(count)
        condition.broadcast()
    }

    /// Event `number`, waited for.
    func event(_ number: UInt64, cancelled: () -> Bool) -> Next {
        condition.lock()
        defer { condition.unlock() }
        while true {
            if closed || cancelled() { return .cancelled }
            if number < first { return .forgotten }
            let index = Int(number - first)
            if index < events.count { return .event(events[index]) }
            _ = condition.wait(until: Date().addingTimeInterval(0.2))
        }
    }

    /// Wakes whoever waits, to look at their cancellation again.
    func wake() {
        condition.lock()
        condition.broadcast()
        condition.unlock()
    }

    func close() {
        condition.lock()
        closed = true
        condition.broadcast()
        condition.unlock()
    }
}

// MARK: - Input

/// What the editor sent, held on the host and written to the process from a
/// thread of its own. Counted when it lands here rather than when the
/// process reads it: a server that is not reading its stdin must not keep
/// an attach waiting, and bytes here survive the connection.
final class ProcessInputQueue: @unchecked Sendable {
    private let condition = NSCondition()
    /// nil: close the process's stdin.
    private var queue: [Data?] = []
    private var total: UInt64 = 0
    private var closed = false
    private var rewriter: InitializeRewriter?

    init(rewritingInitialize: Bool) {
        rewriter = rewritingInitialize ? InitializeRewriter() : nil
    }

    var taken: UInt64 {
        condition.lock()
        defer { condition.unlock() }
        return total
    }

    func push(_ data: Data?) {
        condition.lock()
        defer { condition.unlock() }
        guard !closed else { return }
        queue.append(data)
        total += UInt64(data?.count ?? 0)
        condition.signal()
    }

    /// `write` takes each piece, or nil for the end of input; false when
    /// the process cannot take more.
    func start(_ write: @escaping @Sendable (Data?) -> Bool) {
        let thread = Thread { [self] in
            while true {
                condition.lock()
                while queue.isEmpty && !closed { condition.wait() }
                if closed {
                    condition.unlock()
                    return
                }
                var next = queue.removeFirst()
                condition.unlock()
                if let data = next, rewriter != nil {
                    next = rewriter!.pass(data)
                    if rewriter!.done { rewriter = nil }
                    if next?.isEmpty == true { continue }
                }
                guard write(next) else {
                    close()
                    return
                }
            }
        }
        thread.name = "lava-host.input"
        thread.start()
    }

    func close() {
        condition.lock()
        closed = true
        queue = []
        condition.broadcast()
        condition.unlock()
    }
}

/// Replaces `processId` in a language server's first message, `initialize`,
/// with the host's own pid. Servers watch that process and exit when it is
/// gone, and the editor's pid is nobody's on this machine — or worse,
/// somebody's. Everything after the first message passes as it is.
struct InitializeRewriter {
    private var pending = Data()
    private(set) var done = false

    /// What to write of `data`: nothing until the first message is whole.
    mutating func pass(_ data: Data) -> Data {
        guard !done else { return data }
        pending.append(data)
        // Not a header at all — whatever this is, it is passed as it is.
        let start = Array("content-length:".utf8)
        let head = pending.prefix(start.count).map { (0x41...0x5A).contains($0) ? $0 | 0x20 : $0 }
        if !start.starts(with: head) { return flush() }
        let separator = Data("\r\n\r\n".utf8)
        guard let end = pending.range(of: separator) else {
            // Not a header we understand within any sensible size: give up.
            if pending.count > 64 * 1024 { return flush() }
            return Data()
        }
        let header = String(decoding: pending[pending.startIndex..<end.lowerBound], as: UTF8.self)
        guard let length = header.split(separator: "\r\n").lazy
                .compactMap({ line -> Int? in
                    let parts = line.split(separator: ":", maxSplits: 1)
                    guard parts.count == 2,
                          parts[0].trimmingCharacters(in: .whitespaces).lowercased() == "content-length"
                    else { return nil }
                    return Int(parts[1].trimmingCharacters(in: .whitespaces))
                }).first
        else { return flush() }
        let bodyStart = end.upperBound
        guard pending.count - (bodyStart - pending.startIndex) >= length else { return Data() }
        let bodyEnd = bodyStart + length
        let body = String(decoding: pending[bodyStart..<bodyEnd], as: UTF8.self)
        let rest = pending[bodyEnd...]
        let rewritten = Self.rewrite(body)
        var out = Data("Content-Length: \(rewritten.utf8.count)\r\n\r\n".utf8)
        out.append(Data(rewritten.utf8))
        out.append(rest)
        pending = Data()
        done = true
        return out
    }

    private mutating func flush() -> Data {
        done = true
        defer { pending = Data() }
        return pending
    }

    static func rewrite(_ body: String) -> String {
        guard body.contains("\"initialize\""),
              let match = body.range(of: #""processId"\s*:\s*(-?[0-9]+|null)"#, options: .regularExpression)
        else { return body }
        return body.replacingCharacters(in: match, with: "\"processId\":\(getpid())")
    }
}
