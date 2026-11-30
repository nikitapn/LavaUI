import Foundation
import LavaEditorHostAPI
import LavaLSPCore
import LavaTermCore
import NPRPC

// MARK: - The seams

/// `WorkspaceProcesses` on a host: the language server runs there, next to
/// the folder and its build, and the LSP client stays here, talking to its
/// bytes as to a local pipe.
public final class RemoteWorkspaceProcesses: WorkspaceProcesses, @unchecked Sendable {
    private let connection: RemoteConnection

    init(_ connection: RemoteConnection) {
        self.connection = connection
    }

    public func languageServer(
        command: [String], directory: URL,
        output: @escaping @Sendable (Data) -> Void,
        diagnostics: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void,
        exited: @escaping @Sendable (ServerExit) -> Void
    ) throws -> any WorkspaceProcess {
        let path = directory.path
        let id: UInt64
        do {
            id = try connection.call { session in
                try await session.processes.languageServer(command: command, directory: path)
            }
        } catch let error as HostError {
            throw HostFailure(message: error.message.contains("not installed")
                ? "\(error.message) \(HostTools.summary)" : error.message)
        }
        return RemoteProcessChannel(id: id, connection: connection, events: { event in
            switch event.kind {
            case .stdout: output(Data(event.data))
            case .stderr: diagnostics(Data(event.data))
            case .failed: failed(event.message)
            default: break
            }
        }, ended: { ending in
            switch ending {
            case .exited(let status, let signaled):
                exited(ServerExit(status: status, signaled: signaled))
            case .lost(let reason):
                // A server the host no longer has is a server that died: the
                // client restarts it, on whatever host answers now.
                failed(reason)
                exited(ServerExit(status: 1, signaled: true))
            }
        })
    }
}

/// `WorkspaceTerminals` on a host: the shell and its PTY run there; the
/// screen — parsing, scrollback, selection — stays here, so typing echoes
/// at the speed of the network and draws at the speed of the editor.
public final class RemoteWorkspaceTerminals: WorkspaceTerminals, @unchecked Sendable {
    private let connection: RemoteConnection

    init(_ connection: RemoteConnection) {
        self.connection = connection
    }

    public func shell(
        cols: Int, rows: Int, directory: String?,
        onData: @escaping @Sendable (Data) -> Void,
        onExit: @escaping @Sendable (Int32) -> Void
    ) -> (any WorkspaceTerminal)? {
        let columns = UInt32(clamping: cols), lines = UInt32(clamping: rows)
        guard let id = try? connection.call({ session in
            try await session.processes.shell(cols: columns, rows: lines, directory: directory)
        }) else { return nil }
        let channel = RemoteProcessChannel(id: id, connection: connection, size: (columns, lines), events: { event in
            if event.kind == .stdout { onData(Data(event.data)) }
        }, ended: { ending in
            switch ending {
            case .exited(let status, _): onExit(status)
            case .lost(let reason):
                onData(Data("\r\n[\(reason)]\r\n".utf8))
                onExit(-1)
            }
        })
        return RemoteShell(channel)
    }
}

final class RemoteShell: WorkspaceTerminal, @unchecked Sendable {
    private let channel: RemoteProcessChannel

    init(_ channel: RemoteProcessChannel) {
        self.channel = channel
    }

    /// A pid on the host means nothing here.
    var shellPid: pid_t? { nil }

    func write(_ data: Data) {
        try? channel.write(data)
    }

    func resize(cols: Int, rows: Int) {
        channel.resize(cols: UInt32(clamping: cols), rows: UInt32(clamping: rows))
    }

    func stop() {
        channel.kill()
    }
}

// MARK: - One process

/// The editor's end of a process on the host, across dropped connections.
///
/// The host keeps the process and its numbered output for a grace period
/// after a connection goes (`HostProcess`); this keeps what the host may not
/// have got: the input since the host last said how much it had taken. On
/// each new session it attaches again from the first event it has not seen
/// and sends again what the host is missing, so neither the LSP client nor
/// the terminal notices more than a pause.
final class RemoteProcessChannel: WorkspaceProcess, @unchecked Sendable {
    enum Ending {
        case exited(status: Int32, signaled: Bool)
        case lost(String)
    }

    /// Most input kept for the host before `write` waits for it to take
    /// some: a paste into a shell that is not reading, a server stuck.
    private static let inputLimit = 8 << 20
    /// The host keeps events until told they arrived; telling it costs a
    /// message, so it is told every so often rather than every time.
    private static let ackEvents: UInt64 = 32
    private static let ackBytes = 256 << 10

    let id: UInt64
    private let connection: RemoteConnection
    private let events: @Sendable (ProcessEvent) -> Void
    private let ended: @Sendable (Ending) -> Void

    private let condition = NSCondition()
    private var sender: InputSender?
    /// The attachment's generation, to tell a stale reader from the current.
    private var attachment = 0
    /// Events had, which is where the next attach starts.
    private var received: UInt64 = 0
    private var acknowledged: UInt64 = 0
    private var bytesSinceAck = 0
    /// Input the host may not have: `unsent` begins at offset `base`.
    private var unsent = Data()
    private var base: UInt64 = 0
    /// Where stdin was closed, once it was.
    private var endOfInput: UInt64?
    private var size: (UInt32, UInt32)?
    private var finished = false
    private var listener = 0

    init(id: UInt64, connection: RemoteConnection, size: (UInt32, UInt32)? = nil,
         events: @escaping @Sendable (ProcessEvent) -> Void,
         ended: @escaping @Sendable (Ending) -> Void) {
        self.id = id
        self.connection = connection
        self.size = size
        self.events = events
        self.ended = ended
        listener = connection.whenReconnected { [weak self] session in self?.attach(on: session) }
        attach(on: connection.current)
    }

    // MARK: WorkspaceProcess

    /// Waits only while too much is unsent — the host's taking of input is
    /// what "taken" means here, not the process's reading of it.
    func write(_ data: Data) throws {
        guard !data.isEmpty else { return }
        condition.lock()
        while unsent.count >= Self.inputLimit && !finished { condition.wait() }
        guard !finished, endOfInput == nil else {
            condition.unlock()
            throw HostFailure(message: "The process has ended.")
        }
        unsent.append(data)
        let sender = sender
        condition.unlock()
        sender?.send(ProcessInput(data: Bytes(data), endOfInput: nil, cols: nil, rows: nil, received: nil))
    }

    func closeInput() {
        let sender = condition.withLock { () -> InputSender? in
            guard !finished, endOfInput == nil else { return nil }
            endOfInput = base + UInt64(unsent.count)
            return self.sender
        }
        sender?.send(ProcessInput(data: nil, endOfInput: true, cols: nil, rows: nil, received: nil))
    }

    func kill() {
        guard finish() else { return }
        let id = id, connection = connection
        // Not waited for: a host that is not answering ends it after its
        // grace period anyway.
        Thread.detachNewThread {
            _ = try? connection.call { session in try await session.processes.stop(id: id) }
        }
    }

    func resize(cols: UInt32, rows: UInt32) {
        let sender = condition.withLock { () -> InputSender? in
            size = (cols, rows)
            return self.sender
        }
        sender?.send(ProcessInput(data: nil, endOfInput: nil, cols: cols, rows: rows, received: nil))
    }

    // MARK: Attaching

    private func attach(on session: RemoteConnection.Session) {
        let (generation, next, old) = condition.withLock { () -> (Int, UInt64, InputSender?) in
            attachment += 1
            defer { sender = nil }
            return (attachment, received, sender)
        }
        old?.stop()
        guard !condition.withLock({ finished }) else { return }
        let stream: NPRPCBidiStream<ProcessInput, ProcessEvent>
        do {
            stream = try session.processes.attach(id: id, next: next)
        } catch {
            noticeEnd(of: generation, session: session)
            return
        }
        let sender = InputSender(stream.writer)
        let reader = stream.reader
        Task.detached { [weak self] in
            do {
                for try await event in reader {
                    guard let self, self.handle(event, generation: generation, sender: sender) else { break }
                }
            } catch {}
            sender.stop()
            reader.cancel()
            self?.noticeEnd(of: generation, session: session)
        }
    }

    /// False once nothing more is wanted from this attachment.
    private func handle(_ event: ProcessEvent, generation: Int, sender: InputSender) -> Bool {
        condition.lock()
        guard attachment == generation, !finished else {
            condition.unlock()
            return false
        }
        taken(event.inputTaken)
        switch event.kind {
        case .attached:
            // Everything the host has not taken goes again, then the rest
            // of what this end knows: where stdin closed, the size.
            self.sender = sender
            var resend: [ProcessInput] = []
            if !unsent.isEmpty {
                resend.append(ProcessInput(data: Bytes(unsent), endOfInput: nil, cols: nil, rows: nil, received: nil))
            }
            if endOfInput != nil {
                resend.append(ProcessInput(data: nil, endOfInput: true, cols: nil, rows: nil, received: nil))
            }
            if let (cols, rows) = size {
                resend.append(ProcessInput(data: nil, endOfInput: nil, cols: cols, rows: rows, received: nil))
            }
            condition.unlock()
            for input in resend { sender.send(input) }
            return true
        case .lost:
            condition.unlock()
            guard finish() else { return false }
            ended(.lost(event.message.isEmpty ? "The host no longer runs it." : event.message))
            return false
        case .exited:
            received += 1
            condition.unlock()
            guard finish() else { return false }
            ended(.exited(status: event.status, signaled: event.signaled))
            let id = id, connection = connection
            Thread.detachNewThread {
                _ = try? connection.call { session in try await session.processes.stop(id: id) }
            }
            return false
        default:
            received += 1
            bytesSinceAck += event.data.count
            var ack: UInt64?
            if received - acknowledged >= Self.ackEvents || bytesSinceAck >= Self.ackBytes {
                ack = received
                acknowledged = received
                bytesSinceAck = 0
            }
            condition.unlock()
            events(event)
            if let ack {
                sender.send(ProcessInput(data: nil, endOfInput: nil, cols: nil, rows: nil, received: ack))
            }
            return true
        }
    }

    /// The host has taken input up to `offset`: forget it. Under the lock.
    private func taken(_ offset: UInt64) {
        guard offset > base else { return }
        let count = Int(min(offset - base, UInt64(unsent.count)))
        unsent.removeFirst(count)
        base += UInt64(count)
        condition.broadcast()
    }

    /// An attachment's stream ended without the process ending: the
    /// connection went, which nothing else may have noticed yet.
    private func noticeEnd(of generation: Int, session: RemoteConnection.Session) {
        let current = condition.withLock { attachment == generation && !finished }
        guard current, connection.current.generation == session.generation else { return }
        connection.reconnectSoon(after: session.generation)
    }

    /// Marks it over, once: true for the caller that did.
    private func finish() -> Bool {
        let sender = condition.withLock { () -> InputSender?? in
            guard !finished else { return nil }
            finished = true
            condition.broadcast()
            return .some(self.sender)
        }
        guard let sender else { return false }
        sender?.stop()
        connection.stopListening(listener)
        return true
    }

    deinit {
        connection.stopListening(listener)
    }
}

/// One attachment's input, written in order from a thread of its own, each
/// write waiting for the host's credits.
private final class InputSender: @unchecked Sendable {
    private let writer: NPRPCStreamWriter<ProcessInput>
    private let condition = NSCondition()
    private var queue: [ProcessInput] = []
    private var stopped = false

    init(_ writer: NPRPCStreamWriter<ProcessInput>) {
        self.writer = writer
        let thread = Thread { [self] in run() }
        thread.name = "lava-remote.input"
        thread.start()
    }

    func send(_ input: ProcessInput) {
        condition.withLock {
            guard !stopped else { return }
            queue.append(input)
            condition.signal()
        }
    }

    func stop() {
        condition.withLock {
            stopped = true
            queue = []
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
            let input = queue.removeFirst()
            condition.unlock()
            // A write parked on credits that never come — the connection
            // went — is abandoned when the attachment is.
            let done = DispatchSemaphore(value: 0)
            let writer = writer
            Task.detached {
                try? await writer.write(input)
                done.signal()
            }
            while done.wait(timeout: .now() + .milliseconds(200)) == .timedOut {
                if isStopped { break }
            }
        }
    }
}
