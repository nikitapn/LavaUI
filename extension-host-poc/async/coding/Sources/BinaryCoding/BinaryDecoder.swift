/// Decodes a BinaryCoding message (`Format`) into a `Codable` value. Input is
/// treated as untrusted: anything malformed, too deep or of the wrong type is
/// a `DecodingError`.
public struct BinaryDecoder {
    public var userInfo: [CodingUserInfoKey: any Sendable] = [:]

    public init() {}

    public func decode<T: Decodable>(_ type: T.Type, from bytes: some Collection<UInt8>) throws -> T {
        var reader = Reader(Array(bytes))
        let root = try reader.message()
        return try Decoding.decode(type, from: root, path: [], userInfo: userInfo)
    }
}

struct Decoding: Decoder {
    let node: Node
    let codingPath: [any CodingKey]
    let userInfoValues: [CodingUserInfoKey: any Sendable]

    var userInfo: [CodingUserInfoKey: Any] { userInfoValues }

    static func decode<T: Decodable>(_ type: T.Type, from node: Node, path: [any CodingKey],
                                     userInfo: [CodingUserInfoKey: any Sendable]) throws -> T {
        if T.self == [UInt8].self, case .bytes(let bytes) = node { return bytes as! T }
        return try T(from: Decoding(node: node, codingPath: path, userInfoValues: userInfo))
    }

    func container<Key: CodingKey>(keyedBy type: Key.Type) throws -> KeyedDecodingContainer<Key> {
        guard case .keyed(let entries) = node else {
            throw DecodingError.typeMismatch([String: Any].self, mismatch("a keyed container", node, codingPath))
        }
        return KeyedDecodingContainer(KeyedDecoding<Key>(entries: entries, codingPath: codingPath,
                                                         userInfo: userInfoValues))
    }

    func unkeyedContainer() throws -> any UnkeyedDecodingContainer {
        switch node {
        case .array(let items):
            return UnkeyedDecoding(items: items, codingPath: codingPath, userInfo: userInfoValues)
        // `[UInt8]` is written whole; something else reading it as a list of
        // numbers — an older peer, a wrapper type — still can.
        case .bytes(let bytes):
            return UnkeyedDecoding(items: bytes.map { .uint(UInt64($0)) }, codingPath: codingPath,
                                   userInfo: userInfoValues)
        default:
            throw DecodingError.typeMismatch([Any].self, mismatch("an array", node, codingPath))
        }
    }

    func singleValueContainer() throws -> any SingleValueDecodingContainer {
        SingleValueDecoding(node: node, codingPath: codingPath, userInfo: userInfoValues)
    }
}

func mismatch(_ expected: String, _ node: Node, _ path: [any CodingKey]) -> DecodingError.Context {
    .init(codingPath: path, debugDescription: "Expected \(expected), found \(node.kind).")
}

/// The primitives every container reads, with the checks in one place.
enum Primitive {
    static func bool(_ node: Node, _ path: [any CodingKey]) throws -> Bool {
        guard case .bool(let value) = node else { throw DecodingError.typeMismatch(Bool.self, mismatch("a Bool", node, path)) }
        return value
    }

    static func string(_ node: Node, _ path: [any CodingKey]) throws -> String {
        guard case .string(let value) = node else {
            throw DecodingError.typeMismatch(String.self, mismatch("a String", node, path))
        }
        return value
    }

    /// Either width, so a `Float` field read as `Double` (or back) works;
    /// integers too, which is what a number in JSON would have been.
    static func double(_ node: Node, _ path: [any CodingKey]) throws -> Double {
        switch node {
        case .double(let value): return value
        case .float(let value): return Double(value)
        case .int(let value): return Double(value)
        case .uint(let value): return Double(value)
        default: throw DecodingError.typeMismatch(Double.self, mismatch("a number", node, path))
        }
    }

    static func float(_ node: Node, _ path: [any CodingKey]) throws -> Float {
        if case .float(let value) = node { return value }
        return Float(try double(node, path))
    }

    /// Any integer that fits `T`, whatever type wrote it.
    static func integer<T: FixedWidthInteger>(_ node: Node, _ path: [any CodingKey]) throws -> T {
        let result: T?
        switch node {
        case .int(let value): result = T(exactly: value)
        case .uint(let value): result = T(exactly: value)
        default: throw DecodingError.typeMismatch(T.self, mismatch("an integer", node, path))
        }
        guard let result else {
            throw DecodingError.dataCorrupted(.init(codingPath: path,
                                                    debugDescription: "The number does not fit \(T.self)."))
        }
        return result
    }
}

struct KeyedDecoding<Key: CodingKey>: KeyedDecodingContainerProtocol {
    let codingPath: [any CodingKey]
    let userInfo: [CodingUserInfoKey: any Sendable]
    private let values: [String: Node]
    private let order: [String]

    init(entries: [(key: String, value: Node)], codingPath: [any CodingKey],
         userInfo: [CodingUserInfoKey: any Sendable]) {
        self.codingPath = codingPath
        self.userInfo = userInfo
        // A key written twice is the last one, as for a dictionary.
        values = Dictionary(entries, uniquingKeysWith: { _, last in last })
        order = entries.map(\.key)
    }

    var allKeys: [Key] { order.compactMap { Key(stringValue: $0) } }

    func contains(_ key: Key) -> Bool { values[key.stringValue] != nil }

    private func node(_ key: Key) throws -> Node {
        guard let node = values[key.stringValue] else {
            throw DecodingError.keyNotFound(key, .init(codingPath: codingPath,
                                                      debugDescription: "No value for \(key.stringValue)."))
        }
        return node
    }

    private func path(_ key: Key) -> [any CodingKey] { codingPath + [key] }

    func decodeNil(forKey key: Key) throws -> Bool {
        if case .null = try node(key) { return true }
        return false
    }

    func decode(_ type: Bool.Type, forKey key: Key) throws -> Bool { try Primitive.bool(node(key), path(key)) }
    func decode(_ type: String.Type, forKey key: Key) throws -> String { try Primitive.string(node(key), path(key)) }
    func decode(_ type: Double.Type, forKey key: Key) throws -> Double { try Primitive.double(node(key), path(key)) }
    func decode(_ type: Float.Type, forKey key: Key) throws -> Float { try Primitive.float(node(key), path(key)) }
    func decode(_ type: Int.Type, forKey key: Key) throws -> Int { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: Int8.Type, forKey key: Key) throws -> Int8 { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: Int16.Type, forKey key: Key) throws -> Int16 { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: Int32.Type, forKey key: Key) throws -> Int32 { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: Int64.Type, forKey key: Key) throws -> Int64 { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: UInt.Type, forKey key: Key) throws -> UInt { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: UInt8.Type, forKey key: Key) throws -> UInt8 { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: UInt16.Type, forKey key: Key) throws -> UInt16 { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: UInt32.Type, forKey key: Key) throws -> UInt32 { try Primitive.integer(node(key), path(key)) }
    func decode(_ type: UInt64.Type, forKey key: Key) throws -> UInt64 { try Primitive.integer(node(key), path(key)) }

    func decode<T: Decodable>(_ type: T.Type, forKey key: Key) throws -> T {
        try Decoding.decode(type, from: node(key), path: path(key), userInfo: userInfo)
    }

    func nestedContainer<NestedKey: CodingKey>(keyedBy type: NestedKey.Type,
                                               forKey key: Key) throws -> KeyedDecodingContainer<NestedKey> {
        try Decoding(node: node(key), codingPath: path(key), userInfoValues: userInfo).container(keyedBy: type)
    }

    func nestedUnkeyedContainer(forKey key: Key) throws -> any UnkeyedDecodingContainer {
        try Decoding(node: node(key), codingPath: path(key), userInfoValues: userInfo).unkeyedContainer()
    }

    func superDecoder() throws -> any Decoder {
        Decoding(node: values[SuperKey.super.stringValue] ?? .null, codingPath: codingPath + [SuperKey.super],
                 userInfoValues: userInfo)
    }

    func superDecoder(forKey key: Key) throws -> any Decoder {
        Decoding(node: values[key.stringValue] ?? .null, codingPath: path(key), userInfoValues: userInfo)
    }
}

struct UnkeyedDecoding: UnkeyedDecodingContainer {
    let items: [Node]
    let codingPath: [any CodingKey]
    let userInfo: [CodingUserInfoKey: any Sendable]
    private(set) var currentIndex = 0

    init(items: [Node], codingPath: [any CodingKey], userInfo: [CodingUserInfoKey: any Sendable]) {
        self.items = items
        self.codingPath = codingPath
        self.userInfo = userInfo
    }

    var count: Int? { items.count }
    var isAtEnd: Bool { currentIndex >= items.count }

    private var path: [any CodingKey] { codingPath + [IndexKey(currentIndex)] }

    private mutating func next() throws -> Node {
        guard !isAtEnd else {
            throw DecodingError.valueNotFound(Any.self, .init(codingPath: path,
                                                              debugDescription: "The array has no more values."))
        }
        defer { currentIndex += 1 }
        return items[currentIndex]
    }

    mutating func decodeNil() throws -> Bool {
        guard !isAtEnd else { return false }
        if case .null = items[currentIndex] {
            currentIndex += 1
            return true
        }
        return false
    }

    mutating func decode(_ type: Bool.Type) throws -> Bool { let p = path; return try Primitive.bool(next(), p) }
    mutating func decode(_ type: String.Type) throws -> String { let p = path; return try Primitive.string(next(), p) }
    mutating func decode(_ type: Double.Type) throws -> Double { let p = path; return try Primitive.double(next(), p) }
    mutating func decode(_ type: Float.Type) throws -> Float { let p = path; return try Primitive.float(next(), p) }
    mutating func decode(_ type: Int.Type) throws -> Int { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: Int8.Type) throws -> Int8 { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: Int16.Type) throws -> Int16 { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: Int32.Type) throws -> Int32 { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: Int64.Type) throws -> Int64 { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: UInt.Type) throws -> UInt { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: UInt8.Type) throws -> UInt8 { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: UInt16.Type) throws -> UInt16 { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: UInt32.Type) throws -> UInt32 { let p = path; return try Primitive.integer(next(), p) }
    mutating func decode(_ type: UInt64.Type) throws -> UInt64 { let p = path; return try Primitive.integer(next(), p) }

    mutating func decode<T: Decodable>(_ type: T.Type) throws -> T {
        let p = path
        return try Decoding.decode(type, from: next(), path: p, userInfo: userInfo)
    }

    mutating func nestedContainer<NestedKey: CodingKey>(keyedBy type: NestedKey.Type)
        throws -> KeyedDecodingContainer<NestedKey> {
        let p = path
        return try Decoding(node: next(), codingPath: p, userInfoValues: userInfo).container(keyedBy: type)
    }

    mutating func nestedUnkeyedContainer() throws -> any UnkeyedDecodingContainer {
        let p = path
        return try Decoding(node: next(), codingPath: p, userInfoValues: userInfo).unkeyedContainer()
    }

    mutating func superDecoder() throws -> any Decoder {
        let p = path
        return Decoding(node: try next(), codingPath: p, userInfoValues: userInfo)
    }
}

struct SingleValueDecoding: SingleValueDecodingContainer {
    let node: Node
    let codingPath: [any CodingKey]
    let userInfo: [CodingUserInfoKey: any Sendable]

    func decodeNil() -> Bool {
        if case .null = node { return true }
        return false
    }

    func decode(_ type: Bool.Type) throws -> Bool { try Primitive.bool(node, codingPath) }
    func decode(_ type: String.Type) throws -> String { try Primitive.string(node, codingPath) }
    func decode(_ type: Double.Type) throws -> Double { try Primitive.double(node, codingPath) }
    func decode(_ type: Float.Type) throws -> Float { try Primitive.float(node, codingPath) }
    func decode(_ type: Int.Type) throws -> Int { try Primitive.integer(node, codingPath) }
    func decode(_ type: Int8.Type) throws -> Int8 { try Primitive.integer(node, codingPath) }
    func decode(_ type: Int16.Type) throws -> Int16 { try Primitive.integer(node, codingPath) }
    func decode(_ type: Int32.Type) throws -> Int32 { try Primitive.integer(node, codingPath) }
    func decode(_ type: Int64.Type) throws -> Int64 { try Primitive.integer(node, codingPath) }
    func decode(_ type: UInt.Type) throws -> UInt { try Primitive.integer(node, codingPath) }
    func decode(_ type: UInt8.Type) throws -> UInt8 { try Primitive.integer(node, codingPath) }
    func decode(_ type: UInt16.Type) throws -> UInt16 { try Primitive.integer(node, codingPath) }
    func decode(_ type: UInt32.Type) throws -> UInt32 { try Primitive.integer(node, codingPath) }
    func decode(_ type: UInt64.Type) throws -> UInt64 { try Primitive.integer(node, codingPath) }

    func decode<T: Decodable>(_ type: T.Type) throws -> T {
        try Decoding.decode(type, from: node, path: codingPath, userInfo: userInfo)
    }
}
