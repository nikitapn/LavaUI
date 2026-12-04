import LavaModelGuest

extension LanguageServer {
    /// Serves each session as it starts, with a server of its own from
    /// `make`: a client the editor restarts gets a fresh one, as a process
    /// would. Returns when `sessions` finishes.
    public static func serve(_ sessions: AsyncStream<LanguageServerSession>,
                             report: @escaping @Sendable (String) -> Void = { _ in },
                             make: @escaping @Sendable (LanguageServerSession) -> LanguageServer) async {
        for await session in sessions {
            Task { await run(session, server: make(session), report: report) }
        }
    }

    private static func run(_ session: LanguageServerSession, server: LanguageServer,
                            report: @escaping @Sendable (String) -> Void) async {
        await server.onExit { session.finish() }
        let connection = await server.connect(report: report, send: { session.send($0) })
        for await bytes in session.input { await connection.receive(bytes) }
        await connection.close()
    }

    #if os(WASI)
    /// Serves the editor's sessions for this model's `"server": "model"`
    /// entries. Does not return: run it beside `EditorCommands.serve`.
    ///
    /// ```swift
    /// ModelHost.start {
    ///     Task { await LanguageServer.serveEditor { _ in LanguageServer(name: "glsl", features: features) } }
    ///     await EditorCommands.serve { … }
    /// }
    /// ```
    public static func serveEditor(make: @escaping @Sendable (LanguageServerSession) -> LanguageServer) async {
        await serve(EditorLanguageServers.sessions, report: { ModelHost.log($0) }, make: make)
    }
    #endif
}
