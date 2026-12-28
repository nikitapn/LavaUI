import Foundation
import LavaSystem

public struct ServerExit: Sendable, Equatable {
    public let status: Int32
    public let signaled: Bool

    /// For a `WorkspaceProcesses` of another machine's, which hears the
    /// exit from there.
    public init(status: Int32, signaled: Bool) {
        self.status = status
        self.signaled = signaled
    }
}

public struct RestartPolicy: Sendable {
    public let maxRetries: Int
    public let initialDelay: TimeInterval
    public let maximumDelay: TimeInterval

    public init(maxRetries: Int, initialDelay: TimeInterval = 0.25, maximumDelay: TimeInterval = 4) {
        self.maxRetries = max(0, maxRetries)
        self.maximumDelay = maximumDelay.isFinite ? max(0, maximumDelay) : 4
        self.initialDelay = initialDelay.isFinite ? min(max(0, initialDelay), self.maximumDelay) : 0.25
    }

    public static let disabled = Self(maxRetries: 0)
}

public enum LSPClientError: Error, Sendable, Equatable {
    case emptyCommand
    case notReady
    case alreadyStarted
    case cancelled
    case timedOut
    case serverExited(ServerExit)
    case transport(String)
    case invalidResponse(String)
    case rpc(code: Int, message: String, data: JSON?)
    case unsupported
}

public enum LSPEvent: Sendable {
    /// Something the server asked the client to request again.
    public enum Refresh: Sendable { case semanticTokens }

    case ready(ServerCapabilities)
    case refresh(Refresh)
    case diagnostics(PublishedDiagnostics)
    case notification(method: String, params: JSON?)
    case exited(ServerExit, willRestart: Bool)
    case failed(LSPClientError)
    /// What the server wrote to stderr — its own log — as it wrote it.
    /// clangd and sourcekit-lsp say there what they are busy with, which is
    /// the one way to tell a server indexing from one stuck on a file.
    case log(String)
    /// A process was started for the server: the first, or a restart.
    case launched(command: [String])
}

public struct LSPRequestID: Hashable, Sendable {
    fileprivate let value = UUID().uuidString
}

/// Calls enqueue work and return immediately. Events and completions arrive in order on
/// a private serial callback queue, separate from the process and protocol queues.
public final class LSPClient: @unchecked Sendable {
    public typealias Reply<Value> = @Sendable (Result<Value, LSPClientError>) -> Void

    private enum State { case idle, starting, ready, stopping, restarting, failing }
    private struct Document {
        var language: String
        var version: Int
        var text: String
        var pullDiagnostics: Bool
        /// Its pulled problems may be out of date because another file
        /// changed; asked again when it comes to the front.
        var diagnosticsStale = false
    }

    private var config: LanguageServerConfig
    private let root: URL
    private let processes: any WorkspaceProcesses
    private let restart: RestartPolicy
    private let onEvent: @Sendable (LSPEvent) -> Void
    private let stateQueue = DispatchQueue(label: "LavaLSP.state")
    private let callbacks = DispatchQueue(label: "LavaLSP.callbacks")
    private var state = State.idle
    private var transport: ProcessTransport?
    private var lastTransport: ProcessTransport?
    private var generation = UUID()
    private var capabilities: ServerCapabilities?
    private var retries = 0
    private var retryDelay: TimeInterval = 0
    private var pending: [String: Reply<JSON>] = [:]
    private var documents: [String: Document] = [:]
    private var diagnosticRequests: [String: LSPRequestID] = [:]
    /// The document in front, the one pulled again when another changes.
    private var focusedDocument: String?
    private var stopCallbacks: [@Sendable () -> Void] = []

    /// `processes` starts the server — here, or on the host of a remote
    /// folder; everything else the client does is the same either way.
    public init(config: LanguageServerConfig, root: URL, restart: RestartPolicy = .disabled,
                processes: any WorkspaceProcesses = LocalWorkspaceProcesses(),
                onEvent: @escaping @Sendable (LSPEvent) -> Void = { _ in }) {
        self.config = config
        self.processes = processes
        self.root = URL(fileURLWithPath: root.path, isDirectory: true).normalizedFileURL
        self.restart = restart
        self.onEvent = onEvent
    }

    deinit {
        transport?.kill()
        transport?.closeInput()
    }

    /// The first successful handshake and each successful restart emit a ready event.
    public func start() {
        stateQueue.async {
            guard self.state == .idle else {
                self.emit(.failed(.alreadyStarted))
                return
            }
            self.retries = 0
            self.retryDelay = min(self.restart.initialDelay, self.restart.maximumDelay)
            self.launch()
        }
    }

    /// Completes after the child exits. The deadline covers both shutdown and exit.
    public func stop(timeout: TimeInterval = 3, completion: @escaping @Sendable () -> Void = {}) {
        stateQueue.async {
            self.stopCallbacks.append(completion)
            if self.state == .stopping { return }
            let wasReady = self.state == .ready
            self.state = .stopping
            self.documents.removeAll()
            guard self.transport != nil else {
                self.finishStop()
                return
            }

            let generation = self.generation
            self.stateQueue.asyncAfter(deadline: .now() + Self.timeout(timeout, fallback: 3)) { [weak self = self] in
                guard let self, self.generation == generation, self.state == .stopping else { return }
                self.transport?.kill()
            }
            if wasReady {
                self.sendRequest(LSPRequestID(), method: "shutdown", params: nil, timeout: nil) { [weak self = self] _ in
                    guard let self, self.generation == generation else { return }
                    self.sendNotification("exit", nil)
                }
            } else {
                self.transport?.kill()
            }
        }
    }

    /// Returns the latest 64 KiB of stderr from the current or most recent child.
    public func stderrLog(_ completion: @escaping @Sendable (String) -> Void) {
        stateQueue.async {
            let log = (self.transport ?? self.lastTransport)?.stderrLog ?? ""
            self.callbacks.async { completion(log) }
        }
    }

    /// The completion receives cancellation immediately, without waiting for the server's reply.
    public func cancel(_ id: LSPRequestID) {
        stateQueue.async {
            guard let complete = self.pending.removeValue(forKey: id.value) else { return }
            self.sendNotification("$/cancelRequest", .object(["id": .string(id.value)]))
            complete(.failure(.cancelled))
        }
    }

    @discardableResult
    public func request<Value: Decodable & Sendable>(
        _ method: String, params: JSON? = nil, as type: Value.Type,
        timeout: TimeInterval = 30, completion: @escaping Reply<Value>
    ) -> LSPRequestID {
        enqueueRequest(timeout: timeout, completion: completion, prepare: { _ in
            (method, params, { try $0.decode(type) })
        })
    }

    /// New settings for the running server, without a restart: answered to
    /// its next `workspace/configuration` request, and sent now as
    /// `workspace/didChangeConfiguration` for a server that reads them from
    /// there (clangd's `compilationDatabaseChanges`, for one).
    public func updateSettings(_ settings: JSON?) {
        stateQueue.async {
            self.config.settings = settings
            guard self.state == .ready else { return }
            self.sendNotification("workspace/didChangeConfiguration", .object(["settings": settings ?? .null]))
        }
    }

    public func notify(_ method: String, params: JSON? = nil) {
        stateQueue.async {
            guard self.state == .ready else { return }
            self.sendNotification(method, params)
        }
    }

    // Preparation and decoding both use the capabilities of the child that owns this request.
    typealias Prepared<Value> = (method: String, params: JSON?, decode: @Sendable (JSON) throws -> Value)

    @discardableResult
    func enqueueRequest<Value: Sendable>(
        timeout: TimeInterval, completion: @escaping Reply<Value>,
        prepare: @escaping @Sendable (ServerCapabilities) throws -> Prepared<Value>
    ) -> LSPRequestID {
        let id = LSPRequestID()
        stateQueue.async {
            let deliver: Reply<Value> = { [callbacks = self.callbacks] result in
                callbacks.async { completion(result) }
            }
            guard self.state == .ready, let capabilities = self.capabilities else {
                deliver(.failure(.notReady))
                return
            }
            do {
                let request = try prepare(capabilities)
                self.sendRequest(id, method: request.method, params: request.params,
                                 timeout: Self.timeout(timeout, fallback: 30)) { result in
                    deliver(result.flatMap { raw in
                        do { return .success(try request.decode(raw)) }
                        catch { return .failure(.invalidResponse(String(describing: error))) }
                    })
                }
            } catch let error as LSPClientError {
                deliver(.failure(error))
            } catch {
                deliver(.failure(.transport(String(describing: error))))
            }
        }
        return id
    }

    private func launch() {
        state = .starting
        generation = UUID()
        let generation = generation
        do {
            transport = try ProcessTransport(command: config.command, root: root, processes: processes, receive: { [weak self] message in
                self?.stateQueue.async { [weak self] in
                    guard let self, self.generation == generation, self.transport != nil else { return }
                    self.receive(message)
                }
            }, log: { [weak self] chunk in
                // On the callbacks queue like every event, so lines arrive in
                // order with the exit that follows them.
                self?.emit(.log(String(decoding: chunk, as: UTF8.self)))
            }, fail: { [weak self] reason in
                self?.reportTransport(reason, generation: generation)
            }, exited: { [weak self] exit in
                self?.stateQueue.async { [weak self] in
                    guard let self, self.generation == generation else { return }
                    self.didExit(exit)
                }
            })
        } catch {
            emit(.failed(error as? LSPClientError ?? .transport(String(describing: error))))
            scheduleRestart()
            return
        }
        emit(.launched(command: config.command))

        let params: JSON = .object([
            "processId": .integer(Int(ProcessInfo.processInfo.processIdentifier)),
            "rootUri": .string(root.absoluteString),
            "clientInfo": .object(["name": .string("LavaEditor")]),
            "capabilities": ServerCapabilities.client,
            "initializationOptions": config.initializationOptions ?? .null,
        ])
        sendRequest(LSPRequestID(), method: "initialize", params: params, timeout: 30) { [weak self] result in
            guard let self, self.state == .starting else { return }
            do {
                let response = try result.get()
                guard let fields = response["capabilities"] else {
                    throw LSPClientError.invalidResponse("initialize response missing capabilities")
                }
                let capabilities = try fields.decode(ServerCapabilities.self)
                self.capabilities = capabilities
                self.state = .ready
                self.sendNotification("initialized", .object([:]))
                for (uri, document) in self.documents {
                    self.openOnServer(uri, document)
                }
                self.emit(.ready(capabilities))
            } catch {
                self.failChild(error as? LSPClientError ?? .invalidResponse(String(describing: error)))
            }
        }
    }

    private func reportTransport(_ reason: String, generation: UUID) {
        stateQueue.async { [weak self] in
            guard let self, self.generation == generation else { return }
            self.failChild(.transport(reason))
        }
    }

    private func failChild(_ error: LSPClientError) {
        guard transport != nil, state == .starting || state == .ready else { return }
        state = .failing
        emit(.failed(error))
        failRequests(error)
        transport?.kill()
    }

    private func didExit(_ exit: ServerExit) {
        let stopping = state == .stopping
        transport?.closeInput()
        lastTransport = transport
        transport = nil
        capabilities = nil
        state = stopping ? .stopping : .idle
        diagnosticRequests.removeAll()
        failRequests(.serverExited(exit))
        let willRestart = !stopping && retries < restart.maxRetries
        emit(.exited(exit, willRestart: willRestart))
        if stopping { finishStop() }
        else { scheduleRestart() }
    }

    private func scheduleRestart() {
        guard retries < restart.maxRetries else {
            state = .idle
            return
        }
        retries += 1
        state = .restarting
        let generation = generation
        stateQueue.asyncAfter(deadline: .now() + retryDelay) { [weak self] in
            guard let self, self.generation == generation, self.state == .restarting else { return }
            self.launch()
        }
        retryDelay = min(restart.maximumDelay, retryDelay * 2)
    }

    private func finishStop() {
        state = .idle
        let completions = stopCallbacks
        stopCallbacks.removeAll()
        callbacks.async { for complete in completions { complete() } }
    }

    private func failRequests(_ error: LSPClientError) {
        let requests = pending
        pending.removeAll()
        for complete in requests.values { complete(.failure(error)) }
    }

    private static func timeout(_ value: TimeInterval, fallback: TimeInterval) -> TimeInterval {
        value.isFinite ? max(0, value) : fallback
    }

    private func sendRequest(_ id: LSPRequestID, method: String, params: JSON?, timeout: TimeInterval?,
                             completion: @escaping Reply<JSON>) {
        pending[id.value] = completion
        send(["id": .string(id.value), "method": .string(method), "params": params])
        if let timeout {
            stateQueue.asyncAfter(deadline: .now() + timeout) { [weak self] in
                guard let self, let complete = self.pending.removeValue(forKey: id.value) else { return }
                self.sendNotification("$/cancelRequest", .object(["id": .string(id.value)]))
                complete(.failure(.timedOut))
            }
        }
    }

    private func sendNotification(_ method: String, _ params: JSON?) {
        send(["method": .string(method), "params": params])
    }

    private func send(_ fields: [String: JSON?]) {
        var message = fields.compactMapValues { $0 }
        message["jsonrpc"] = .string("2.0")
        let generation = generation
        transport?.send(.object(message)) { [weak self] reason in
            self?.reportTransport(reason, generation: generation)
        }
    }

    private func receive(_ message: JSON) {
        guard message["jsonrpc"] == .string("2.0") else {
            failChild(.invalidResponse("missing JSON-RPC 2.0 version"))
            return
        }
        if let method = message["method"]?.string {
            if let id = message["id"] {
                reply(to: method, id: id, params: message["params"])
            } else if method == "textDocument/publishDiagnostics", let params = message["params"] {
                // A server that answers pulls has its pushes ignored for
                // documents that pull, on purpose: typescript-go pushes an
                // empty list and reports problems only on pull, and the push
                // would wipe the pulled report. A server that pushed some
                // problems and pulled others would lose the pushed ones.
                if capabilities?.supportsPullDiagnostics == true,
                   let uri = params["uri"]?.string, documents[uri]?.pullDiagnostics == true { return }
                do { emit(.diagnostics(try params.decode(PublishedDiagnostics.self))) }
                catch { emit(.failed(.invalidResponse(String(describing: error)))) }
            } else {
                emit(.notification(method: method, params: message["params"]))
            }
        } else if let id = message["id"]?.string, let complete = pending.removeValue(forKey: id) {
            if let result = message["result"] {
                complete(.success(result))
            } else if let error = message["error"], let code = error["code"]?.integer,
                      let reason = error["message"]?.string {
                complete(.failure(.rpc(code: code, message: reason, data: error["data"])))
            } else {
                complete(.failure(.invalidResponse("response missing result or valid error")))
            }
        }
    }

    private func reply(to method: String, id: JSON, params: JSON?) {
        switch method {
        case "workspace/configuration":
            let items = params?["items"]?.array ?? []
            let values = items.map { item in
                let settings = config.settings ?? .null
                guard let section = item["section"]?.string, !section.isEmpty else { return settings }
                return section.split(separator: ".").reduce(settings) { $0[String($1)] ?? .null }
            }
            send(["id": id, "result": .array(values)])
        case "client/registerCapability", "client/unregisterCapability", "window/workDoneProgress/create":
            send(["id": id, "result": .null])
        case "workspace/semanticTokens/refresh":
            // Answered here, acted on by the app: the request is the server
            // saying what it said before is out of date.
            send(["id": id, "result": .null])
            emit(.refresh(.semanticTokens))
        case "workspace/diagnostic/refresh":
            send(["id": id, "result": .null])
            markDiagnosticsStale(except: nil)
        default:
            send(["id": id, "error": .object(["code": .integer(-32601), "message": .string("Method not found")])])
        }
    }

    private func emit(_ event: LSPEvent) {
        callbacks.async { [onEvent] in onEvent(event) }
    }
}

extension LSPClient {
    /// Keeps the latest open snapshots for replay after an automatic restart.
    public func didOpen(uri: String, languageID: String, text: String, version: Int = 1,
                        pullDiagnostics: Bool = true) {
        stateQueue.async {
            guard self.state != .stopping else { return }
            if var document = self.documents[uri] {
                // A tab can take over a document opened to warm semantic tokens.
                if pullDiagnostics, !document.pullDiagnostics {
                    document.pullDiagnostics = true
                    self.documents[uri] = document
                    self.scheduleDiagnostics(for: uri)
                }
                return
            }
            let document = Document(language: languageID, version: version, text: text,
                                    pullDiagnostics: pullDiagnostics)
            self.documents[uri] = document
            if self.state == .ready { self.openOnServer(uri, document) }
        }
    }

    /// Omit the version to advance it by one. Identical text and stale versions are ignored.
    public func didChange(uri: String, text: String, version: Int? = nil) {
        stateQueue.async {
            guard var document = self.documents[uri], document.version < Int.max else { return }
            let nextVersion = version ?? document.version + 1
            guard nextVersion > document.version else { return }

            let content: JSON
            if self.state == .ready, let capabilities = self.capabilities, capabilities.syncKind == .incremental {
                guard let change = IncrementalChange.between(document.text, and: text,
                                                             encoding: capabilities.positionEncoding)
                else { return }
                // The fields are finite integers and strings, so encoding cannot fail.
                guard let encoded = try? JSON(encoding: change) else { return }
                content = encoded
            } else {
                guard !document.text.utf8.elementsEqual(text.utf8) else { return }
                content = .object(["text": .string(text)])
            }

            document.text = text
            document.version = nextVersion
            self.documents[uri] = document
            if self.state == .ready, self.capabilities?.syncKind != ServerCapabilities.SyncKind.none {
                self.sendNotification("textDocument/didChange", .object([
                    "textDocument": .object(["uri": .string(uri), "version": .integer(nextVersion)]),
                    "contentChanges": .array([content]),
                ]))
            }
            self.scheduleDiagnostics(for: uri)
            if self.capabilities?.diagnosticsHaveInterFileDependencies == true {
                self.markDiagnosticsStale(except: uri)
            }
        }
    }

    public func didSave(uri: String) {
        stateQueue.async {
            guard self.state == .ready, let document = self.documents[uri] else { return }
            if let includeText = self.capabilities?.saveIncludesText {
                var params = ["textDocument": Self.documentID(uri)]
                if includeText { params["text"] = .string(document.text) }
                self.sendNotification("textDocument/didSave", .object(params))
            }
            self.scheduleDiagnostics(for: uri)
        }
    }

    public func didClose(uri: String) {
        stateQueue.async {
            guard self.documents.removeValue(forKey: uri) != nil else { return }
            self.cancelDiagnostics(for: uri)
            guard self.state == .ready, self.capabilities?.openClose == true else { return }
            self.sendNotification("textDocument/didClose", .object(["textDocument": Self.documentID(uri)]))
        }
    }

    private func openOnServer(_ uri: String, _ document: Document) {
        scheduleDiagnostics(for: uri)
        guard capabilities?.openClose == true else { return }
        sendNotification("textDocument/didOpen", .object([
            "textDocument": .object([
                "uri": .string(uri), "languageId": .string(document.language),
                "version": .integer(document.version), "text": .string(document.text),
            ]),
        ]))
    }

    /// Says which document is in front, nil for none of this server's. One
    /// whose problems went out of date while it was behind is pulled now.
    public func focus(uri: String?) {
        stateQueue.async {
            guard self.focusedDocument != uri else { return }
            self.focusedDocument = uri
            if let uri, self.documents[uri]?.diagnosticsStale == true { self.scheduleDiagnostics(for: uri, delay: .milliseconds(0)) }
        }
    }

    /// Another file changed, or the server said its reports are out of date.
    /// Only the document in front is pulled again; asking about every open
    /// file after each edit costs a full check of each, and nobody sees the
    /// rest until they come to the front.
    private func markDiagnosticsStale(except changed: String?) {
        for uri in documents.keys where uri != changed {
            if uri == focusedDocument {
                scheduleDiagnostics(for: uri, delay: changed == nil ? .milliseconds(0) : .milliseconds(750))
            } else if documents[uri]?.pullDiagnostics == true {
                documents[uri]?.diagnosticsStale = true
            }
        }
    }

    /// `attempt` counts retries after the server cancelled: each waits twice
    /// as long, and after `maxDiagnosticRetries` the document waits for an
    /// edit, a refresh or coming to the front.
    private func scheduleDiagnostics(for uri: String, delay: DispatchTimeInterval = .milliseconds(200),
                                     attempt: Int = 0) {
        guard state == .ready, capabilities?.supportsPullDiagnostics == true,
              let document = documents[uri], document.pullDiagnostics else { return }
        cancelDiagnostics(for: uri)
        documents[uri]?.diagnosticsStale = false
        let id = LSPRequestID()
        let version = document.version
        diagnosticRequests[uri] = id
        stateQueue.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, self.state == .ready, self.diagnosticRequests[uri] == id else { return }
            var params = ["textDocument": Self.documentID(uri)]
            if let identifier = self.capabilities?.diagnosticIdentifier {
                params["identifier"] = .string(identifier)
            }
            self.sendRequest(id, method: "textDocument/diagnostic", params: .object(params), timeout: 30) { [weak self] result in
                guard let self, self.diagnosticRequests[uri] == id else { return }
                self.diagnosticRequests[uri] = nil
                guard self.state == .ready, self.documents[uri]?.version == version else { return }
                // ServerCancelled requests are retried unless the server opts
                // out, backing off: a server still loading a project can
                // cancel every request for a while.
                if case .failure(.rpc(code: -32802, message: _, data: let data)) = result,
                   data?["retriggerRequest"] != .bool(false) {
                    if attempt < Self.maxDiagnosticRetries {
                        let wait = min(200 << (attempt + 1), 5000)
                        self.scheduleDiagnostics(for: uri, delay: .milliseconds(wait), attempt: attempt + 1)
                    } else {
                        self.documents[uri]?.diagnosticsStale = true
                    }
                    return
                }
                guard let report = try? result.get().decode(DocumentDiagnosticReport.self),
                      report.kind == "full", let items = report.items else { return }
                self.emit(.diagnostics(.init(uri: uri, version: version, diagnostics: items)))
            }
        }
    }

    static let maxDiagnosticRetries = 6

    private func cancelDiagnostics(for uri: String) {
        guard let id = diagnosticRequests.removeValue(forKey: uri),
              pending.removeValue(forKey: id.value) != nil else { return }
        sendNotification("$/cancelRequest", .object(["id": .string(id.value)]))
    }

    static func documentID(_ uri: String) -> JSON {
        .object(["uri": .string(uri)])
    }
}
