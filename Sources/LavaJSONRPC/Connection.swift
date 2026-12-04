// A JSON-RPC peer over a byte stream: what a model that serves a protocol —
// a language server — is written against. It frames and parses what comes
// in, routes each request to a typed handler and sends the answer, and can
// ask the other side things itself.

/// What a connection answers, by method. Built before the connection starts,
/// so nothing arrives before its handler is there.
///
/// ```swift
/// var handlers = RPCHandlers()
/// handlers.request("textDocument/hover") { (params: HoverParams) in
///     Hover(contents: ...)
/// }
/// handlers.notification("textDocument/didOpen") { (params: DidOpenParams) in
///     documents.open(params)
/// }
/// ```
public struct RPCHandlers: Sendable {
    typealias Request = @Sendable (JSONValue?, RPCRequestContext) async throws -> JSONValue
    typealias Notification = @Sendable (JSONValue?) async throws -> Void

    var requests: [String: Request] = [:]
    var notifications: [String: Notification] = [:]

    public init() {}

    /// Answers `method` with `handler`'s result. Params that do not decode
    /// as `P` are answered with `invalidParams` without calling it; an
    /// `RPCError` it throws is the answer; anything else thrown is answered
    /// as `internalError`, and a cancelled request as `requestCancelled`.
    public mutating func request<P: Decodable & Sendable, R: Encodable & Sendable>(
        _ method: String, _ handler: @escaping @Sendable (P) async throws -> R
    ) {
        requests[method] = { params, _ in
            let decoded: P = try RPCHandlers.decodeParams(params)
            return try JSONValueEncoder().encode(try await handler(decoded))
        }
    }

    /// `request`, for a handler that also wants the request's id — to say
    /// in a log which request it is, or to check `Task.isCancelled` with
    /// something to show for it.
    public mutating func request<P: Decodable & Sendable, R: Encodable & Sendable>(
        _ method: String, _ handler: @escaping @Sendable (P, RPCRequestContext) async throws -> R
    ) {
        requests[method] = { params, context in
            let decoded: P = try RPCHandlers.decodeParams(params)
            return try JSONValueEncoder().encode(try await handler(decoded, context))
        }
    }

    /// A request with no params, such as `shutdown`.
    public mutating func request<R: Encodable & Sendable>(_ method: String, _ handler: @escaping @Sendable () async throws -> R) {
        requests[method] = { _, _ in try JSONValueEncoder().encode(try await handler()) }
    }

    /// Handles notification `method`. Notifications are handled one at a
    /// time in the order they came, before anything that came after them:
    /// a `didChange` is applied before the request that follows it is
    /// started. Params that do not decode are dropped — a notification has
    /// no answer to carry the error.
    public mutating func notification<P: Decodable & Sendable>(
        _ method: String, _ handler: @escaping @Sendable (P) async throws -> Void
    ) {
        notifications[method] = { params in
            try await handler(try RPCHandlers.decodeParams(params))
        }
    }

    /// A notification with no params, such as `initialized` or `exit`.
    public mutating func notification(_ method: String, _ handler: @escaping @Sendable () async throws -> Void) {
        notifications[method] = { _ in try await handler() }
    }

    /// Params as `P`. Missing params read as an empty object, so a type
    /// whose fields are all optional decodes from none.
    static func decodeParams<P: Decodable>(_ params: JSONValue?) throws -> P {
        if P.self == JSONValue.self { return (params ?? .null) as! P }
        do {
            return try JSONValueDecoder().decode(P.self, from: params ?? .object([:]))
        } catch {
            throw RPCError.invalidParams("\(error)")
        }
    }
}

/// About the request a handler is answering.
public struct RPCRequestContext: Sendable {
    public let id: RPCID
    public let method: String
}

/// One end of a JSON-RPC conversation.
///
/// Feed it what arrives with `receive(_:)`, in order; it calls `send` with
/// framed bytes to write. Requests run concurrently, each in a task of its
/// own, and are cancelled by `$/cancelRequest`; notifications run in order,
/// in `receive`. In a model, `receive` is called from the loop reading its
/// channel, and `send` writes to it.
public actor RPCConnection {
    public typealias Send = @Sendable ([UInt8]) -> Void

    private let handlers: RPCHandlers
    private let send: Send
    private let framed: Bool
    private var framer = MessageFramer()
    private var running: [RPCID: Task<Void, Never>] = [:]
    private var waiting: [RPCID: CheckedContinuation<JSONValue, any Error>] = [:]
    private var nextID = 1
    private var closed = false
    /// Said about anything that could not be answered: a broken header, a
    /// notification that failed. Where to: the model's log, usually.
    private let report: @Sendable (String) -> Void

    /// `framed`: whether bytes in and out carry `Content-Length` headers.
    /// A transport that keeps message boundaries itself (a model's channel)
    /// can leave them off.
    public init(handlers: RPCHandlers, framed: Bool = true, report: @escaping @Sendable (String) -> Void = { _ in },
                send: @escaping Send) {
        self.handlers = handlers
        self.framed = framed
        self.report = report
        self.send = send
    }

    // MARK: Incoming

    /// Bytes from the other side: a piece of the stream when framed, one
    /// whole message when not.
    public func receive(_ bytes: [UInt8]) async {
        guard !closed else { return }
        let bodies: [[UInt8]]
        if framed {
            do {
                bodies = try framer.append(bytes)
            } catch {
                report("JSON-RPC: dropped unreadable input: \(error)")
                return
            }
        } else {
            bodies = [bytes]
        }
        for body in bodies { await handle(body) }
    }

    private func handle(_ body: [UInt8]) async {
        let message: RPCMessage
        do {
            message = try RPCMessage(body: body)
        } catch {
            // Malformed: answered when it might have been a request.
            write(.response(id: error.id, result: .failure(error.error)))
            return
        }
        switch message {
        case .request(let id, let method, let params):
            start(id: id, method: method, params: params)
        case .notification(let method, let params):
            await notify(method: method, params: params)
        case .response(let id, let result):
            guard let id, let continuation = waiting.removeValue(forKey: id) else { return }
            switch result {
            case .success(let value): continuation.resume(returning: value)
            case .failure(let error): continuation.resume(throwing: error)
            }
        }
    }

    private func start(id: RPCID, method: String, params: JSONValue?) {
        guard let handler = handlers.requests[method] else {
            write(.response(id: id, result: .failure(.methodNotFound(method))))
            return
        }
        guard running[id] == nil else {
            write(.response(id: id, result: .failure(.invalidRequest("Request \(id) is already running."))))
            return
        }
        let context = RPCRequestContext(id: id, method: method)
        running[id] = Task {
            let result: Result<JSONValue, RPCError>
            do {
                let value = try await handler(params, context)
                result = Task.isCancelled ? .failure(.requestCancelled) : .success(value)
            } catch let error as RPCError {
                result = .failure(error)
            } catch is CancellationError {
                result = .failure(.requestCancelled)
            } catch {
                result = .failure(.internalError("\(error)"))
            }
            self.finished(id, result)
        }
    }

    private func finished(_ id: RPCID, _ result: Result<JSONValue, RPCError>) {
        running[id] = nil
        write(.response(id: id, result: result))
    }

    private func notify(method: String, params: JSONValue?) async {
        if method == "$/cancelRequest" {
            if let id = params?["id"].flatMap(RPCID.init(json:)) { running[id]?.cancel() }
            return
        }
        // Unknown notifications are dropped, as the protocol says; `$/`
        // ones may always be.
        guard let handler = handlers.notifications[method] else { return }
        do {
            try await handler(params)
        } catch {
            report("JSON-RPC: \(method) failed: \(error)")
        }
    }

    // MARK: Outgoing

    /// Tells the other side something; there is no answer.
    public func notify<P: Encodable>(_ method: String, _ params: P) throws {
        write(.notification(method: method, params: try Self.params(params)))
    }

    public func notify(_ method: String) {
        write(.notification(method: method, params: nil))
    }

    /// Asks the other side something and waits for the answer: its result
    /// as `R`, or the `RPCError` it answered with. Cancelling the calling
    /// task sends `$/cancelRequest` and stops waiting.
    public func request<P: Encodable, R: Decodable>(_ method: String, _ params: P, as: R.Type = R.self) async throws -> R {
        let value = try await requestValue(method, params: try Self.params(params))
        return try JSONValueDecoder().decode(R.self, from: value)
    }

    /// A request with no params.
    public func request<R: Decodable>(_ method: String, as: R.Type = R.self) async throws -> R {
        try JSONValueDecoder().decode(R.self, from: await requestValue(method, params: nil))
    }

    private func requestValue(_ method: String, params: JSONValue?) async throws -> JSONValue {
        guard !closed else { throw RPCError.internalError("The connection is closed.") }
        let id = RPCID.int(nextID)
        nextID += 1
        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                waiting[id] = continuation
                write(.request(id: id, method: method, params: params))
            }
        } onCancel: {
            Task { await self.cancelOutgoing(id) }
        }
    }

    private func cancelOutgoing(_ id: RPCID) {
        guard let continuation = waiting.removeValue(forKey: id) else { return }
        write(.notification(method: "$/cancelRequest", params: .object(["id": id.json])))
        continuation.resume(throwing: CancellationError())
    }

    /// Stops: running requests are cancelled and get no answer, requests
    /// this side made fail, and nothing more is read or written.
    public func close() {
        guard !closed else { return }
        closed = true
        for task in running.values { task.cancel() }
        running.removeAll()
        for continuation in waiting.values {
            continuation.resume(throwing: RPCError.internalError("The connection closed."))
        }
        waiting.removeAll()
    }

    /// Requests started and not yet answered. For tests.
    public var runningCount: Int { running.count }

    private func write(_ message: RPCMessage) {
        guard !closed else { return }
        let body = message.body
        send(framed ? MessageFramer.frame(body) : body)
    }

    /// Params must be an object or an array; a struct encodes to an object.
    private static func params<P: Encodable>(_ params: P) throws -> JSONValue? {
        let value = try JSONValueEncoder().encode(params)
        if value.isNull { return nil }
        guard value.object != nil || value.array != nil else {
            throw RPCError.invalidParams("Params are an object or an array, not \(value.text).")
        }
        return value
    }
}
