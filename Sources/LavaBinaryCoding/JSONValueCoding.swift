// `Codable` to and from `JSONValue`, with nothing but the standard library:
// what a guest reads a JSON-RPC request's params into and writes its result
// from. Keys are the coding keys' names; `nil` optionals are left out
// (`encodeIfPresent`), as JSON-RPC's peers expect. A `JSONValue` inside a
// value is passed through as it is.

/// Encodes an `Encodable` value as a `JSONValue`.
public struct JSONValueEncoder: Sendable {
    public init() {}

    public func encode<T: Encodable>(_ value: T) throws -> JSONValue {
        try JSONValueEncoding.encode(value, at: [])
    }
}

/// Decodes a `Decodable` value from a `JSONValue`.
public struct JSONValueDecoder: Sendable {
    public init() {}

    public func decode<T: Decodable>(_ type: T.Type, from value: JSONValue) throws -> T {
        try JSONValueDecoding.decode(type, from: value, at: [])
    }
}

// MARK: - JSONValue itself

extension JSONValue: Codable {
    private struct AnyKey: CodingKey {
        var stringValue: String
        var intValue: Int? { nil }
        init(stringValue: String) { self.stringValue = stringValue }
        init?(intValue: Int) { nil }
    }

    public init(from decoder: any Decoder) throws {
        if let keyed = try? decoder.container(keyedBy: AnyKey.self) {
            var members: [String: JSONValue] = [:]
            for key in keyed.allKeys { members[key.stringValue] = try keyed.decode(JSONValue.self, forKey: key) }
            self = .object(members)
            return
        }
        if var unkeyed = try? decoder.unkeyedContainer() {
            var items: [JSONValue] = []
            while !unkeyed.isAtEnd { items.append(try unkeyed.decode(JSONValue.self)) }
            self = .array(items)
            return
        }
        let single = try decoder.singleValueContainer()
        if single.decodeNil() {
            self = .null
        } else if let value = try? single.decode(Bool.self) {
            self = .bool(value)
        } else if let value = try? single.decode(Double.self) {
            self = .number(value)
        } else {
            self = .string(try single.decode(String.self))
        }
    }

    public func encode(to encoder: any Encoder) throws {
        switch self {
        case .null:
            var single = encoder.singleValueContainer()
            try single.encodeNil()
        case .bool(let value):
            var single = encoder.singleValueContainer()
            try single.encode(value)
        case .number(let value):
            var single = encoder.singleValueContainer()
            try single.encode(value)
        case .string(let value):
            var single = encoder.singleValueContainer()
            try single.encode(value)
        case .array(let items):
            var unkeyed = encoder.unkeyedContainer()
            for item in items { try unkeyed.encode(item) }
        case .object(let members):
            var keyed = encoder.container(keyedBy: AnyKey.self)
            for (key, value) in members { try keyed.encode(value, forKey: AnyKey(stringValue: key)) }
        }
    }
}

// MARK: - Encoding

private enum JSONValueEncoding {
    static func encode<T: Encodable>(_ value: T, at path: [any CodingKey]) throws -> JSONValue {
        if let json = value as? JSONValue { return json }
        let encoder = ValueEncoder(path: path)
        try value.encode(to: encoder)
        return encoder.storage.resolve()
    }

    /// What an encoder has been given so far. A reference, so a nested
    /// container can go on filling its slot after it was handed out.
    final class Storage {
        enum Content {
            case empty
            case value(JSONValue)
            case object([(String, Storage)])
            case array([Storage])
        }

        var content: Content = .empty

        func resolve() -> JSONValue {
            switch content {
            case .empty: return .object([:])
            case .value(let value): return value
            case .object(let members):
                var out: [String: JSONValue] = [:]
                for (key, storage) in members { out[key] = storage.resolve() }
                return .object(out)
            case .array(let items): return .array(items.map { $0.resolve() })
            }
        }

        func member(_ key: String) -> Storage {
            let child = Storage()
            if case .object(var members) = content {
                members.removeAll { $0.0 == key }
                members.append((key, child))
                content = .object(members)
            } else {
                content = .object([(key, child)])
            }
            return child
        }

        func appended() -> Storage {
            let child = Storage()
            if case .array(var items) = content {
                items.append(child)
                content = .array(items)
            } else {
                content = .array([child])
            }
            return child
        }

        var count: Int {
            if case .array(let items) = content { return items.count }
            return 0
        }
    }

    final class ValueEncoder: Encoder {
        let codingPath: [any CodingKey]
        var userInfo: [CodingUserInfoKey: Any] { [:] }
        let storage: Storage

        init(path: [any CodingKey], storage: Storage = Storage()) {
            codingPath = path
            self.storage = storage
        }

        func container<Key: CodingKey>(keyedBy type: Key.Type) -> KeyedEncodingContainer<Key> {
            if case .object = storage.content {} else { storage.content = .object([]) }
            return KeyedEncodingContainer(Keyed<Key>(storage: storage, codingPath: codingPath))
        }

        func unkeyedContainer() -> any UnkeyedEncodingContainer {
            if case .array = storage.content {} else { storage.content = .array([]) }
            return Unkeyed(storage: storage, codingPath: codingPath)
        }

        func singleValueContainer() -> any SingleValueEncodingContainer {
            Single(storage: storage, codingPath: codingPath)
        }
    }

    static func put<T: Encodable>(_ value: T, into slot: Storage, path: [any CodingKey]) throws {
        if let json = value as? JSONValue {
            slot.content = .value(json)
            return
        }
        switch value {
        case let value as Bool: slot.content = .value(.bool(value))
        case let value as String: slot.content = .value(.string(value))
        case let value as Double: slot.content = .value(.number(value))
        case let value as Float: slot.content = .value(.number(Double(value)))
        case let value as Int: slot.content = .value(.number(Double(value)))
        case let value as Int8: slot.content = .value(.number(Double(value)))
        case let value as Int16: slot.content = .value(.number(Double(value)))
        case let value as Int32: slot.content = .value(.number(Double(value)))
        case let value as Int64: slot.content = .value(.number(Double(value)))
        case let value as UInt: slot.content = .value(.number(Double(value)))
        case let value as UInt8: slot.content = .value(.number(Double(value)))
        case let value as UInt16: slot.content = .value(.number(Double(value)))
        case let value as UInt32: slot.content = .value(.number(Double(value)))
        case let value as UInt64: slot.content = .value(.number(Double(value)))
        default:
            try value.encode(to: ValueEncoder(path: path, storage: slot))
        }
    }

    struct Keyed<Key: CodingKey>: KeyedEncodingContainerProtocol {
        let storage: Storage
        let codingPath: [any CodingKey]

        mutating func encodeNil(forKey key: Key) throws { storage.member(key.stringValue).content = .value(.null) }
        mutating func encode<T: Encodable>(_ value: T, forKey key: Key) throws {
            try JSONValueEncoding.put(value, into: storage.member(key.stringValue), path: codingPath + [key])
        }
        mutating func nestedContainer<NestedKey: CodingKey>(
            keyedBy keyType: NestedKey.Type, forKey key: Key
        ) -> KeyedEncodingContainer<NestedKey> {
            ValueEncoder(path: codingPath + [key], storage: storage.member(key.stringValue)).container(keyedBy: keyType)
        }
        mutating func nestedUnkeyedContainer(forKey key: Key) -> any UnkeyedEncodingContainer {
            ValueEncoder(path: codingPath + [key], storage: storage.member(key.stringValue)).unkeyedContainer()
        }
        mutating func superEncoder() -> any Encoder {
            ValueEncoder(path: codingPath, storage: storage.member("super"))
        }
        mutating func superEncoder(forKey key: Key) -> any Encoder {
            ValueEncoder(path: codingPath + [key], storage: storage.member(key.stringValue))
        }
    }

    struct Unkeyed: UnkeyedEncodingContainer {
        let storage: Storage
        let codingPath: [any CodingKey]
        var count: Int { storage.count }

        mutating func encodeNil() throws { storage.appended().content = .value(.null) }
        mutating func encode<T: Encodable>(_ value: T) throws {
            try JSONValueEncoding.put(value, into: storage.appended(), path: codingPath + [IndexKey(count)])
        }
        mutating func nestedContainer<NestedKey: CodingKey>(keyedBy keyType: NestedKey.Type) -> KeyedEncodingContainer<NestedKey> {
            ValueEncoder(path: codingPath + [IndexKey(count)], storage: storage.appended()).container(keyedBy: keyType)
        }
        mutating func nestedUnkeyedContainer() -> any UnkeyedEncodingContainer {
            ValueEncoder(path: codingPath + [IndexKey(count)], storage: storage.appended()).unkeyedContainer()
        }
        mutating func superEncoder() -> any Encoder {
            ValueEncoder(path: codingPath + [IndexKey(count)], storage: storage.appended())
        }
    }

    struct Single: SingleValueEncodingContainer {
        let storage: Storage
        let codingPath: [any CodingKey]

        mutating func encodeNil() throws { storage.content = .value(.null) }
        mutating func encode<T: Encodable>(_ value: T) throws {
            try JSONValueEncoding.put(value, into: storage, path: codingPath)
        }
    }
}

// MARK: - Decoding

private enum JSONValueDecoding {
    static func decode<T: Decodable>(_ type: T.Type, from value: JSONValue, at path: [any CodingKey]) throws -> T {
        if T.self == JSONValue.self { return value as! T }
        if let primitive = try primitive(type, from: value, at: path) { return primitive }
        return try T(from: ValueDecoder(value: value, path: path))
    }

    static func mismatch(_ type: Any.Type, _ value: JSONValue, _ path: [any CodingKey]) -> DecodingError {
        .typeMismatch(type, .init(codingPath: path, debugDescription: "Expected \(type), found \(value.text)."))
    }

    /// Numbers, strings and bools, read straight from the value. Nil for a
    /// type that is not one of them.
    static func primitive<T>(_ type: T.Type, from value: JSONValue, at path: [any CodingKey]) throws -> T? {
        func number() throws -> Double {
            guard case .number(let n) = value else { throw mismatch(type, value, path) }
            return n
        }
        func integer<I: FixedWidthInteger>(_: I.Type) throws -> I {
            let n = try number()
            guard n.rounded() == n, let exact = I(exactly: n) else {
                throw DecodingError.dataCorrupted(.init(codingPath: path, debugDescription: "\(n) does not fit \(I.self)."))
            }
            return exact
        }
        switch type {
        case is Bool.Type:
            guard case .bool(let b) = value else { throw mismatch(type, value, path) }
            return b as? T
        case is String.Type:
            guard case .string(let s) = value else { throw mismatch(type, value, path) }
            return s as? T
        case is Double.Type: return try number() as? T
        case is Float.Type: return Float(try number()) as? T
        case is Int.Type: return try integer(Int.self) as? T
        case is Int8.Type: return try integer(Int8.self) as? T
        case is Int16.Type: return try integer(Int16.self) as? T
        case is Int32.Type: return try integer(Int32.self) as? T
        case is Int64.Type: return try integer(Int64.self) as? T
        case is UInt.Type: return try integer(UInt.self) as? T
        case is UInt8.Type: return try integer(UInt8.self) as? T
        case is UInt16.Type: return try integer(UInt16.self) as? T
        case is UInt32.Type: return try integer(UInt32.self) as? T
        case is UInt64.Type: return try integer(UInt64.self) as? T
        default: return nil
        }
    }

    struct ValueDecoder: Decoder {
        let value: JSONValue
        let path: [any CodingKey]
        var codingPath: [any CodingKey] { path }
        var userInfo: [CodingUserInfoKey: Any] { [:] }

        func container<Key: CodingKey>(keyedBy type: Key.Type) throws -> KeyedDecodingContainer<Key> {
            guard case .object(let members) = value else { throw mismatch([String: JSONValue].self, value, path) }
            return KeyedDecodingContainer(Keyed<Key>(members: members, codingPath: path))
        }

        func unkeyedContainer() throws -> any UnkeyedDecodingContainer {
            guard case .array(let items) = value else { throw mismatch([JSONValue].self, value, path) }
            return Unkeyed(items: items, codingPath: path)
        }

        func singleValueContainer() throws -> any SingleValueDecodingContainer {
            Single(value: value, codingPath: path)
        }
    }

    struct Keyed<Key: CodingKey>: KeyedDecodingContainerProtocol {
        let members: [String: JSONValue]
        let codingPath: [any CodingKey]
        var allKeys: [Key] { members.keys.compactMap { Key(stringValue: $0) } }

        func contains(_ key: Key) -> Bool { members[key.stringValue] != nil }

        private func member(_ key: Key) throws -> JSONValue {
            guard let value = members[key.stringValue] else {
                throw DecodingError.keyNotFound(key, .init(codingPath: codingPath,
                                                           debugDescription: "No \"\(key.stringValue)\"."))
            }
            return value
        }

        func decodeNil(forKey key: Key) throws -> Bool { members[key.stringValue]?.isNull ?? true }
        func decode<T: Decodable>(_ type: T.Type, forKey key: Key) throws -> T {
            try JSONValueDecoding.decode(type, from: member(key), at: codingPath + [key])
        }
        func nestedContainer<NestedKey: CodingKey>(
            keyedBy type: NestedKey.Type, forKey key: Key
        ) throws -> KeyedDecodingContainer<NestedKey> {
            try ValueDecoder(value: member(key), path: codingPath + [key]).container(keyedBy: type)
        }
        func nestedUnkeyedContainer(forKey key: Key) throws -> any UnkeyedDecodingContainer {
            try ValueDecoder(value: member(key), path: codingPath + [key]).unkeyedContainer()
        }
        func superDecoder() throws -> any Decoder {
            ValueDecoder(value: members["super"] ?? .null, path: codingPath)
        }
        func superDecoder(forKey key: Key) throws -> any Decoder {
            ValueDecoder(value: members[key.stringValue] ?? .null, path: codingPath + [key])
        }
    }

    struct Unkeyed: UnkeyedDecodingContainer {
        let items: [JSONValue]
        let codingPath: [any CodingKey]
        var currentIndex = 0
        var count: Int? { items.count }
        var isAtEnd: Bool { currentIndex >= items.count }

        private mutating func next<T>(_ type: T.Type) throws -> JSONValue {
            guard !isAtEnd else {
                throw DecodingError.valueNotFound(type, .init(codingPath: codingPath + [IndexKey(currentIndex)],
                                                              debugDescription: "The array has ended."))
            }
            defer { currentIndex += 1 }
            return items[currentIndex]
        }

        mutating func decodeNil() throws -> Bool {
            guard !isAtEnd, items[currentIndex].isNull else { return false }
            currentIndex += 1
            return true
        }
        mutating func decode<T: Decodable>(_ type: T.Type) throws -> T {
            let path = codingPath + [IndexKey(currentIndex)]
            return try JSONValueDecoding.decode(type, from: next(type), at: path)
        }
        mutating func nestedContainer<NestedKey: CodingKey>(keyedBy type: NestedKey.Type) throws -> KeyedDecodingContainer<NestedKey> {
            let path = codingPath + [IndexKey(currentIndex)]
            return try ValueDecoder(value: next(type), path: path).container(keyedBy: type)
        }
        mutating func nestedUnkeyedContainer() throws -> any UnkeyedDecodingContainer {
            let path = codingPath + [IndexKey(currentIndex)]
            return try ValueDecoder(value: next([JSONValue].self), path: path).unkeyedContainer()
        }
        mutating func superDecoder() throws -> any Decoder {
            let path = codingPath + [IndexKey(currentIndex)]
            return ValueDecoder(value: try next(JSONValue.self), path: path)
        }
    }

    struct Single: SingleValueDecodingContainer {
        let value: JSONValue
        let codingPath: [any CodingKey]

        func decodeNil() -> Bool { value.isNull }
        func decode<T: Decodable>(_ type: T.Type) throws -> T {
            try JSONValueDecoding.decode(type, from: value, at: codingPath)
        }
    }
}
