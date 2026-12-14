import Foundation

/// JSON-RPC over a language server's standard streams: the framing, the
/// queue writes go out on, and the tail of what it says on stderr. The
/// process itself is a `WorkspaceProcess`, here or on a remote host.
final class ProcessTransport: @unchecked Sendable {
    private let process: any WorkspaceProcess
    private let writer = DispatchQueue(label: "LavaLSP.stdin")
    private let stderr: StderrTail

    var stderrLog: String { stderr.text }

    init(command: [String], root: URL, processes: any WorkspaceProcesses,
         receive: @escaping @Sendable (JSON) -> Void,
         log: @escaping @Sendable (Data) -> Void = { _ in },
         fail: @escaping @Sendable (String) -> Void,
         exited: @escaping @Sendable (ServerExit) -> Void) throws {
        let framer = FramerBox()
        let tail = StderrTail()
        stderr = tail
        process = try processes.languageServer(
            command: command, directory: root,
            output: { bytes in
                // A framing error ends the stream for this transport: what
                // follows a broken frame cannot be found again.
                guard !framer.broken else { return }
                do {
                    try framer.framer.append(bytes) { body in
                        receive(try JSONDecoder().decode(JSON.self, from: body))
                    }
                } catch {
                    framer.broken = true
                    fail(String(describing: error))
                }
            },
            diagnostics: { chunk in
                tail.append(chunk)
                log(chunk)
            },
            failed: fail,
            exited: exited
        )
    }

    func send(_ message: JSON, fail: @escaping @Sendable (String) -> Void) {
        let process = process
        writer.async {
            do {
                let body = try JSONEncoder().encode(message)
                try process.write(LSPFramer.frame(body))
            } catch {
                fail(String(describing: error))
            }
        }
    }

    func closeInput() {
        let process = process
        writer.async { process.closeInput() }
    }

    func kill() {
        process.kill()
    }
}

/// The framer, touched only from the one thread stdout is read on.
private final class FramerBox: @unchecked Sendable {
    var framer = LSPFramer()
    var broken = false
}

private final class StderrTail: @unchecked Sendable {
    private static let limit = 64 * 1024
    private let lock = NSLock()
    private var bytes = Data()

    func append(_ chunk: Data) {
        lock.withLock {
            bytes.append(chunk)
            if bytes.count > Self.limit { bytes.removeFirst(bytes.count - Self.limit) }
        }
    }

    var text: String {
        lock.withLock { String(decoding: bytes, as: UTF8.self) }
    }
}
