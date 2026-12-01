/// Encodes a `Codable` value as a BinaryCoding message (`Format`).
public struct BinaryEncoder {
    public var userInfo: [CodingUserInfoKey: any Sendable] = [:]

    public init() {}

    public func encode<T: Encodable>(_ value: T) throws -> [UInt8] {
        let root = Slot()
        try Slot.encode(value, into: root, path: [], userInfo: userInfo)
        var writer = Writer()
        writer.write(root.node())
        return writer.message()
    }
}

/// Where one value goes. A container writes into it, possibly more than
/// once — a type may ask for its keyed container twice — so slots are
/// references, turned into nodes when encoding is done.
final class Slot {
    enum Content {
        case empty
        case leaf(Node)
        case keyed(Keyed)
        case unkeyed(Unkeyed)
    }

    final class Keyed {
        var order: [String] = []
        var slots: [String: Slot] = [:]

        func slot(_ key: String) -> Slot {
            if let slot = slots[key] { return slot }
            let slot = Slot()
            slots[key] = slot
            order.append(key)
            return slot
        }
    }

    final class Unkeyed {
        var items: [Slot] = []

        func next() -> Slot {
            let slot = Slot()
            items.append(slot)
            return slot
        }
    }

    var content: Content = .empty

    func node() -> Node {
        switch content {
        // A type that encoded nothing at all, as an empty struct can.
        case .empty: return .keyed([])
        case .leaf(let node): return node
        case .keyed(let keyed): return .keyed(keyed.order.map { ($0, keyed.slots[$0]!.node()) })
        case .unkeyed(let unkeyed): return .array(unkeyed.items.map { $0.node() })
        }
    }

    var keyed: Keyed {
        if case .keyed(let keyed) = content { return keyed }
        let keyed = Keyed()
        content = .keyed(keyed)
        return keyed
    }

    var unkeyed: Unkeyed {
        if case .unkeyed(let unkeyed) = content { return unkeyed }
        let unkeyed = Unkeyed()
        content = .unkeyed(unkeyed)
        return unkeyed
    }

    /// `value` into `slot`: bytes whole, anything else through its own
    /// `encode(to:)`.
    static func encode<T: Encodable>(_ value: T, into slot: Slot, path: [any CodingKey],
                                     userInfo: [CodingUserInfoKey: any Sendable]) throws {
        if let bytes = value as? [UInt8] {
            slot.content = .leaf(.bytes(bytes))
            return
        }
        try value.encode(to: Encoding(slot: slot, codingPath: path, userInfo: userInfo))
    }
}

struct Encoding: Encoder {
    let slot: Slot
    let codingPath: [any CodingKey]
    let userInfoValues: [CodingUserInfoKey: any Sendable]

    init(slot: Slot, codingPath: [any CodingKey], userInfo: [CodingUserInfoKey: any Sendable]) {
        self.slot = slot
        self.codingPath = codingPath
        self.userInfoValues = userInfo
    }

    var userInfo: [CodingUserInfoKey: Any] { userInfoValues }

    func container<Key: CodingKey>(keyedBy type: Key.Type) -> KeyedEncodingContainer<Key> {
        KeyedEncodingContainer(KeyedEncoding<Key>(storage: slot.keyed, codingPath: codingPath,
                                                  userInfo: userInfoValues))
    }

    func unkeyedContainer() -> any UnkeyedEncodingContainer {
        UnkeyedEncoding(storage: slot.unkeyed, codingPath: codingPath, userInfo: userInfoValues)
    }

    func singleValueContainer() -> any SingleValueEncodingContainer {
        SingleValueEncoding(slot: slot, codingPath: codingPath, userInfo: userInfoValues)
    }
}

extension Node {
    static func signed<T: FixedWidthInteger & SignedInteger>(_ value: T) -> Node { .int(Int64(value)) }
    static func unsigned<T: FixedWidthInteger & UnsignedInteger>(_ value: T) -> Node { .uint(UInt64(value)) }
}

struct KeyedEncoding<Key: CodingKey>: KeyedEncodingContainerProtocol {
    let storage: Slot.Keyed
    let codingPath: [any CodingKey]
    let userInfo: [CodingUserInfoKey: any Sendable]

    private func put(_ node: Node, _ key: Key) {
        storage.slot(key.stringValue).content = .leaf(node)
    }

    mutating func encodeNil(forKey key: Key) throws { put(.null, key) }
    mutating func encode(_ value: Bool, forKey key: Key) throws { put(.bool(value), key) }
    mutating func encode(_ value: String, forKey key: Key) throws { put(.string(value), key) }
    mutating func encode(_ value: Double, forKey key: Key) throws { put(.double(value), key) }
    mutating func encode(_ value: Float, forKey key: Key) throws { put(.float(value), key) }
    mutating func encode(_ value: Int, forKey key: Key) throws { put(.signed(value), key) }
    mutating func encode(_ value: Int8, forKey key: Key) throws { put(.signed(value), key) }
    mutating func encode(_ value: Int16, forKey key: Key) throws { put(.signed(value), key) }
    mutating func encode(_ value: Int32, forKey key: Key) throws { put(.signed(value), key) }
    mutating func encode(_ value: Int64, forKey key: Key) throws { put(.signed(value), key) }
    mutating func encode(_ value: UInt, forKey key: Key) throws { put(.unsigned(value), key) }
    mutating func encode(_ value: UInt8, forKey key: Key) throws { put(.unsigned(value), key) }
    mutating func encode(_ value: UInt16, forKey key: Key) throws { put(.unsigned(value), key) }
    mutating func encode(_ value: UInt32, forKey key: Key) throws { put(.unsigned(value), key) }
    mutating func encode(_ value: UInt64, forKey key: Key) throws { put(.unsigned(value), key) }

    mutating func encode<T: Encodable>(_ value: T, forKey key: Key) throws {
        try Slot.encode(value, into: storage.slot(key.stringValue), path: codingPath + [key], userInfo: userInfo)
    }

    mutating func nestedContainer<NestedKey: CodingKey>(keyedBy keyType: NestedKey.Type,
                                                        forKey key: Key) -> KeyedEncodingContainer<NestedKey> {
        KeyedEncodingContainer(KeyedEncoding<NestedKey>(storage: storage.slot(key.stringValue).keyed,
                                                        codingPath: codingPath + [key], userInfo: userInfo))
    }

    mutating func nestedUnkeyedContainer(forKey key: Key) -> any UnkeyedEncodingContainer {
        UnkeyedEncoding(storage: storage.slot(key.stringValue).unkeyed, codingPath: codingPath + [key],
                        userInfo: userInfo)
    }

    mutating func superEncoder() -> any Encoder {
        Encoding(slot: storage.slot(SuperKey.super.stringValue), codingPath: codingPath + [SuperKey.super],
                 userInfo: userInfo)
    }

    mutating func superEncoder(forKey key: Key) -> any Encoder {
        Encoding(slot: storage.slot(key.stringValue), codingPath: codingPath + [key], userInfo: userInfo)
    }
}

struct UnkeyedEncoding: UnkeyedEncodingContainer {
    let storage: Slot.Unkeyed
    let codingPath: [any CodingKey]
    let userInfo: [CodingUserInfoKey: any Sendable]

    var count: Int { storage.items.count }

    private func put(_ node: Node) {
        storage.next().content = .leaf(node)
    }

    private var nextKey: IndexKey { IndexKey(count) }

    mutating func encodeNil() throws { put(.null) }
    mutating func encode(_ value: Bool) throws { put(.bool(value)) }
    mutating func encode(_ value: String) throws { put(.string(value)) }
    mutating func encode(_ value: Double) throws { put(.double(value)) }
    mutating func encode(_ value: Float) throws { put(.float(value)) }
    mutating func encode(_ value: Int) throws { put(.signed(value)) }
    mutating func encode(_ value: Int8) throws { put(.signed(value)) }
    mutating func encode(_ value: Int16) throws { put(.signed(value)) }
    mutating func encode(_ value: Int32) throws { put(.signed(value)) }
    mutating func encode(_ value: Int64) throws { put(.signed(value)) }
    mutating func encode(_ value: UInt) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt8) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt16) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt32) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt64) throws { put(.unsigned(value)) }

    mutating func encode<T: Encodable>(_ value: T) throws {
        let key = nextKey
        try Slot.encode(value, into: storage.next(), path: codingPath + [key], userInfo: userInfo)
    }

    mutating func nestedContainer<NestedKey: CodingKey>(keyedBy keyType: NestedKey.Type)
        -> KeyedEncodingContainer<NestedKey> {
        let key = nextKey
        return KeyedEncodingContainer(KeyedEncoding<NestedKey>(storage: storage.next().keyed,
                                                               codingPath: codingPath + [key], userInfo: userInfo))
    }

    mutating func nestedUnkeyedContainer() -> any UnkeyedEncodingContainer {
        let key = nextKey
        return UnkeyedEncoding(storage: storage.next().unkeyed, codingPath: codingPath + [key], userInfo: userInfo)
    }

    mutating func superEncoder() -> any Encoder {
        let key = nextKey
        return Encoding(slot: storage.next(), codingPath: codingPath + [key], userInfo: userInfo)
    }
}

struct SingleValueEncoding: SingleValueEncodingContainer {
    let slot: Slot
    let codingPath: [any CodingKey]
    let userInfo: [CodingUserInfoKey: any Sendable]

    private func put(_ node: Node) { slot.content = .leaf(node) }

    mutating func encodeNil() throws { put(.null) }
    mutating func encode(_ value: Bool) throws { put(.bool(value)) }
    mutating func encode(_ value: String) throws { put(.string(value)) }
    mutating func encode(_ value: Double) throws { put(.double(value)) }
    mutating func encode(_ value: Float) throws { put(.float(value)) }
    mutating func encode(_ value: Int) throws { put(.signed(value)) }
    mutating func encode(_ value: Int8) throws { put(.signed(value)) }
    mutating func encode(_ value: Int16) throws { put(.signed(value)) }
    mutating func encode(_ value: Int32) throws { put(.signed(value)) }
    mutating func encode(_ value: Int64) throws { put(.signed(value)) }
    mutating func encode(_ value: UInt) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt8) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt16) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt32) throws { put(.unsigned(value)) }
    mutating func encode(_ value: UInt64) throws { put(.unsigned(value)) }

    mutating func encode<T: Encodable>(_ value: T) throws {
        try Slot.encode(value, into: slot, path: codingPath, userInfo: userInfo)
    }
}

/// The key a superclass is encoded under, as Foundation's coders name it.
enum SuperKey: String, CodingKey {
    case `super`
}

/// An unkeyed container's position, for coding paths.
struct IndexKey: CodingKey {
    let intValue: Int?
    var stringValue: String { "Index \(intValue ?? 0)" }

    init(_ index: Int) { intValue = index }
    init?(stringValue: String) { nil }
    init?(intValue: Int) { self.intValue = intValue }
}
