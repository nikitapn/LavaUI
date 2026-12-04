@_exported import LavaBinaryCoding

// JSON-RPC 2.0's messages, read from and written to `JSONValue`.

/// A request's id: a number or a string, and answered with the same.
public enum RPCID: Hashable, Sendable, Codable, CustomStringConvertible {
    case int(Int)
    case string(String)

    public init(from decoder: any Decoder) throws {
        let single = try decoder.singleValueContainer()
        if let number = try? single.decode(Int.self) {
            self = .int(number)
        } else {
            self = .string(try single.decode(String.self))
        }
    }

    public func encode(to encoder: any Encoder) throws {
        var single = encoder.singleValueContainer()
        switch self {
        case .int(let number): try single.encode(number)
        case .string(let text): try single.encode(text)
        }
    }

    var json: JSONValue {
        switch self {
        case .int(let number): .number(Double(number))
        case .string(let text): .string(text)
        }
    }

    init?(json: JSONValue) {
        if let number = json.int {
            self = .int(number)
        } else if let text = json.string {
            self = .string(text)
        } else {
            return nil
        }
    }

    public var description: String {
        switch self {
        case .int(let number): String(number)
        case .string(let text): "\"\(text)\""
        }
    }
}

/// An error a request is answered with. Throw one from a handler to answer
/// with that code; anything else thrown is answered as `internalError`.
public struct RPCError: Error, Equatable, Sendable, CustomStringConvertible {
    public var code: Int
    public var message: String
    public var data: JSONValue?

    public init(code: Int, message: String, data: JSONValue? = nil) {
        self.code = code
        self.message = message
        self.data = data
    }

    public static let parseErrorCode = -32700
    public static let invalidRequestCode = -32600
    public static let methodNotFoundCode = -32601
    public static let invalidParamsCode = -32602
    public static let internalErrorCode = -32603
    /// LSP's: the client cancelled the request.
    public static let requestCancelledCode = -32800
    /// LSP's: the document changed under the request.
    public static let contentModifiedCode = -32801

    public static func parseError(_ message: String) -> RPCError { RPCError(code: parseErrorCode, message: message) }
    public static func invalidRequest(_ message: String) -> RPCError {
        RPCError(code: invalidRequestCode, message: message)
    }
    public static func methodNotFound(_ method: String) -> RPCError {
        RPCError(code: methodNotFoundCode, message: "No such method: \(method)")
    }
    public static func invalidParams(_ message: String) -> RPCError {
        RPCError(code: invalidParamsCode, message: message)
    }
    public static func internalError(_ message: String) -> RPCError {
        RPCError(code: internalErrorCode, message: message)
    }
    public static let requestCancelled = RPCError(code: requestCancelledCode, message: "The request was cancelled.")
    public static let contentModified = RPCError(code: contentModifiedCode, message: "The content changed.")

    public var description: String { "\(message) (\(code))" }

    var json: JSONValue {
        var members: [String: JSONValue] = ["code": .number(Double(code)), "message": .string(message)]
        if let data { members["data"] = data }
        return .object(members)
    }

    init?(json: JSONValue) {
        guard let code = json["code"]?.int, let message = json["message"]?.string else { return nil }
        self.init(code: code, message: message, data: json["data"])
    }
}

/// One message.
public enum RPCMessage: Equatable, Sendable {
    case request(id: RPCID, method: String, params: JSONValue?)
    case notification(method: String, params: JSONValue?)
    /// The answer to a request. `id` is nil only for an error about a
    /// message whose id could not be read.
    case response(id: RPCID?, result: Result<JSONValue, RPCError>)

    /// Reads one message. A message that is not JSON-RPC throws the error
    /// to answer it with; `id` is what to answer, when it could be read.
    public init(json: JSONValue) throws(RPCMessage.Malformed) {
        guard case .object(let members) = json else {
            throw Malformed(id: nil, error: json.array != nil
                ? .invalidRequest("Batches are not supported.")
                : .invalidRequest("A message is an object."))
        }
        let id = members["id"].flatMap { $0.isNull ? nil : RPCID(json: $0) }
        guard members["jsonrpc"]?.string == "2.0" else {
            throw Malformed(id: id, error: .invalidRequest("\"jsonrpc\" must be \"2.0\"."))
        }
        let params = members["params"]
        if let params, params.object == nil, params.array == nil {
            throw Malformed(id: id, error: .invalidRequest("\"params\" is an object or an array."))
        }
        if let method = members["method"] {
            guard let name = method.string else { throw Malformed(id: id, error: .invalidRequest("\"method\" is a string.")) }
            if members["id"] == nil {
                self = .notification(method: name, params: params)
            } else if let id {
                self = .request(id: id, method: name, params: params)
            } else {
                throw Malformed(id: nil, error: .invalidRequest("\"id\" is a number or a string."))
            }
            return
        }
        if let error = members["error"] {
            guard let parsed = RPCError(json: error) else {
                throw Malformed(id: id, error: .invalidRequest("\"error\" needs a code and a message."))
            }
            self = .response(id: id, result: .failure(parsed))
        } else if let result = members["result"] {
            guard let id else { throw Malformed(id: nil, error: .invalidRequest("A result needs an id.")) }
            self = .response(id: id, result: .success(result))
        } else {
            throw Malformed(id: id, error: .invalidRequest("Neither a method nor a result nor an error."))
        }
    }

    /// Reads one message's body.
    public init(body: [UInt8]) throws(RPCMessage.Malformed) {
        guard let json = JSONValue.parse(body) else {
            throw Malformed(id: nil, error: .parseError("The message is not JSON."))
        }
        try self.init(json: json)
    }

    public var json: JSONValue {
        var members: [String: JSONValue] = ["jsonrpc": .string("2.0")]
        switch self {
        case .request(let id, let method, let params):
            members["id"] = id.json
            members["method"] = .string(method)
            if let params { members["params"] = params }
        case .notification(let method, let params):
            members["method"] = .string(method)
            if let params { members["params"] = params }
        case .response(let id, let result):
            members["id"] = id?.json ?? .null
            switch result {
            case .success(let value): members["result"] = value
            case .failure(let error): members["error"] = error.json
            }
        }
        return .object(members)
    }

    /// The message's body, ready to frame.
    public var body: [UInt8] { json.serialized() }

    /// A message that is not JSON-RPC, and what to answer it with.
    public struct Malformed: Error, Equatable, Sendable {
        public var id: RPCID?
        public var error: RPCError
    }
}
