import LavaExtensionProtocol

/// One connection from the editor's language-server client to a server this
/// model runs: a `languageServers` entry with `"server": "model"` (ADR 004).
/// The editor's client is the one it runs clangd with — framing, restarts,
/// the semantic-token cache — so what crosses is the client's bytes, framed
/// with `Content-Length`, and the server's back.
///
/// `LanguageServer.serveEditor` in LavaLanguageServer is what a model
/// normally uses; this is the transport under it.
public final class LanguageServerSession: @unchecked Sendable {
    /// The editor's number for this session: one per client it starts.
    public let id: Int32
    /// The manifest entry's `name`.
    public let name: String
    /// What the client writes, in order; finishes when the client is gone.
    public let input: AsyncStream<[UInt8]>
    private let continuation: AsyncStream<[UInt8]>.Continuation
    private let output: (Int32, [UInt8]) -> Void
    private let ended: (Int32) -> Void
    private var finished = false

    /// A notice is at most 4 MiB on the channel; the client's framing
    /// reassembles whatever pieces a message arrives in.
    static let chunkBytes = 1 << 20

    init(id: Int32, name: String, output: @escaping (Int32, [UInt8]) -> Void, ended: @escaping (Int32) -> Void) {
        self.id = id
        self.name = name
        self.output = output
        self.ended = ended
        (input, continuation) = AsyncStream.makeStream(of: [UInt8].self, bufferingPolicy: .unbounded)
    }

    /// Writes to the client: bytes of the framed stream.
    public func send(_ bytes: [UInt8]) {
        guard !finished else { return }
        var start = 0
        while start < bytes.count {
            let end = min(start + Self.chunkBytes, bytes.count)
            output(id, Array(bytes[start..<end]))
            start = end
        }
    }

    /// Tells the editor this server has ended — after `exit`, say — so its
    /// client sees the process go.
    public func finish() {
        guard !finished else { return }
        finished = true
        continuation.finish()
        ended(id)
    }

    func received(_ bytes: [UInt8]) { continuation.yield(bytes) }

    /// The client went away: nothing more will be read or sent.
    func closed() {
        finished = true
        continuation.finish()
    }
}

/// Sorts `EditorInvocation.languageServer` steps into sessions. Kept apart
/// from the host calls so it runs natively, in tests and in the editor's
/// own interop checks; on WASI, `EditorLanguageServers` wires it to the
/// channel.
public final class LanguageServerSessions: @unchecked Sendable {
    /// Each session as the editor starts it.
    public let sessions: AsyncStream<LanguageServerSession>
    private let continuation: AsyncStream<LanguageServerSession>.Continuation
    private let output: (Int32, [UInt8]) -> Void
    private let ended: (Int32) -> Void
    private var open: [Int32: LanguageServerSession] = [:]

    /// `output` carries a session's bytes to the editor, `ended` says a
    /// session's server is gone; both from the model's own executor.
    public init(output: @escaping (Int32, [UInt8]) -> Void, ended: @escaping (Int32) -> Void) {
        self.output = output
        self.ended = ended
        (sessions, continuation) = AsyncStream.makeStream(of: LanguageServerSession.self, bufferingPolicy: .unbounded)
    }

    /// One step from the editor, in the order they were sent.
    public func receive(name: String, session id: Int32, event: LanguageServerEvent) {
        switch event {
        case .started:
            open[id]?.closed()
            let session = LanguageServerSession(id: id, name: name, output: output) { [weak self] id in
                self?.open[id] = nil
                self?.ended(id)
            }
            open[id] = session
            continuation.yield(session)
        case .input(let bytes):
            open[id]?.received(bytes)
        case .closed:
            open.removeValue(forKey: id)?.closed()
        }
    }

    /// Sessions the editor has started and not closed. For tests.
    public var openCount: Int { open.count }
}

#if os(WASI)
/// The model's language-server sessions, from `EditorInvocation`s the guest
/// SDK takes out of `EditorCommands`' stream before any handler sees them:
/// they must be read in order, and `serve` answers each in a task of its own.
public enum EditorLanguageServers {
    public static let router = LanguageServerSessions(
        output: { session, bytes in
            _ = try? ModelChannel.send(ModelNotice.languageServerOutput(session: session, bytes: bytes))
        },
        ended: { session in
            _ = try? ModelChannel.send(ModelNotice.languageServerExited(session: session))
        }
    )

    /// Each session the editor starts, for every `"server": "model"` entry.
    public static var sessions: AsyncStream<LanguageServerSession> { router.sessions }
}
#endif
