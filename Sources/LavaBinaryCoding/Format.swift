/// The bytes, and the value tree both coders go through.
///
/// ```text
/// message  = version:u8  keyCount:varint  key*  value
/// key      = length:varint  utf8
/// value    = tag:u8  payload
///   nil      0
///   false    1          true   2
///   int      3  zigzag varint          (every signed integer type)
///   uint     4  varint                 (every unsigned integer type)
///   float    5  4 bytes, little-endian
///   double   6  8 bytes, little-endian
///   string   7  length:varint  utf8
///   bytes    8  length:varint  raw     ([UInt8], written whole)
///   array    9  count:varint  value*   (an unkeyed container)
///   keyed   10  count:varint  (key index:varint  value)*
/// ```
///
/// Self-describing, so a decoder checks every type it reads and can step
/// over a field it does not know: a view and a model built from the same
/// message types can still disagree by a field during an upgrade. Key names
/// are written once per message, in a table, and referred to by index — an
/// array of a thousand structs does not repeat their field names a thousand
/// times. Integers are LEB128, signed ones zigzagged, so small numbers are
/// one byte whatever their type.
enum Format {
    static let version: UInt8 = 1

    enum Tag: UInt8 {
        case null = 0, `false`, `true`, int, uint, float, double, string, bytes, array, keyed
    }
}

/// A value between the `Codable` side and the bytes.
indirect enum Node {
    case null
    case bool(Bool)
    case int(Int64)
    case uint(UInt64)
    case float(Float)
    case double(Double)
    case string(String)
    case bytes([UInt8])
    case array([Node])
    /// In the order encoded; a decoder looks keys up by name.
    case keyed([(key: String, value: Node)])

    var kind: String {
        switch self {
        case .null: "nil"
        case .bool: "a Bool"
        case .int: "a signed integer"
        case .uint: "an unsigned integer"
        case .float: "a Float"
        case .double: "a Double"
        case .string: "a String"
        case .bytes: "bytes"
        case .array: "an array"
        case .keyed: "a keyed container"
        }
    }
}

// MARK: - Writing

struct Writer {
    private(set) var body: [UInt8] = []
    private var keys: [String: Int] = [:]
    private var keyOrder: [String] = []

    mutating func write(_ node: Node) {
        switch node {
        case .null:
            body.append(Format.Tag.null.rawValue)
        case .bool(let value):
            body.append(value ? Format.Tag.true.rawValue : Format.Tag.false.rawValue)
        case .int(let value):
            body.append(Format.Tag.int.rawValue)
            varint(UInt64(bitPattern: (value << 1) ^ (value >> 63)))
        case .uint(let value):
            body.append(Format.Tag.uint.rawValue)
            varint(value)
        case .float(let value):
            body.append(Format.Tag.float.rawValue)
            littleEndian(UInt64(value.bitPattern), bytes: 4)
        case .double(let value):
            body.append(Format.Tag.double.rawValue)
            littleEndian(value.bitPattern, bytes: 8)
        case .string(let value):
            body.append(Format.Tag.string.rawValue)
            var value = value
            value.withUTF8 { utf8 in
                varint(UInt64(utf8.count))
                body.append(contentsOf: utf8)
            }
        case .bytes(let value):
            body.append(Format.Tag.bytes.rawValue)
            varint(UInt64(value.count))
            body.append(contentsOf: value)
        case .array(let items):
            body.append(Format.Tag.array.rawValue)
            varint(UInt64(items.count))
            for item in items { write(item) }
        case .keyed(let entries):
            body.append(Format.Tag.keyed.rawValue)
            varint(UInt64(entries.count))
            for (key, value) in entries {
                varint(UInt64(index(of: key)))
                write(value)
            }
        }
    }

    private mutating func index(of key: String) -> Int {
        if let index = keys[key] { return index }
        keys[key] = keyOrder.count
        keyOrder.append(key)
        return keyOrder.count - 1
    }

    private mutating func varint(_ value: UInt64) {
        Self.varint(value, into: &body)
    }

    private mutating func littleEndian(_ value: UInt64, bytes: Int) {
        for shift in 0..<bytes { body.append(UInt8(truncatingIfNeeded: value >> (8 * shift))) }
    }

    static func varint(_ value: UInt64, into out: inout [UInt8]) {
        var value = value
        while value >= 0x80 {
            out.append(UInt8(truncatingIfNeeded: value) | 0x80)
            value >>= 7
        }
        out.append(UInt8(value))
    }

    /// The whole message: version, key table, then the body.
    func message() -> [UInt8] {
        var out: [UInt8] = [Format.version]
        out.reserveCapacity(body.count + keyOrder.count * 8 + 4)
        Self.varint(UInt64(keyOrder.count), into: &out)
        for key in keyOrder {
            var key = key
            key.withUTF8 { utf8 in
                Self.varint(UInt64(utf8.count), into: &out)
                out.append(contentsOf: utf8)
            }
        }
        out.append(contentsOf: body)
        return out
    }
}

// MARK: - Reading

/// Reads a message another process wrote — maybe a buggy or a hostile one:
/// every length is checked against what is left, nesting is bounded, and
/// strings must be valid UTF-8. Anything else is an error, never a trap.
struct Reader {
    static let maximumDepth = 256

    private let bytes: [UInt8]
    private var index = 0
    private var keys: [String] = []

    init(_ bytes: [UInt8]) {
        self.bytes = bytes
    }

    mutating func message() throws -> Node {
        guard try byte() == Format.version else { throw Self.corrupt("an unknown format version") }
        let count = try length()
        keys.reserveCapacity(count)
        for _ in 0..<count { keys.append(try utf8(length())) }
        let node = try value(depth: 0)
        guard index == bytes.count else { throw Self.corrupt("\(bytes.count - index) bytes after the message") }
        return node
    }

    private mutating func value(depth: Int) throws -> Node {
        guard depth < Self.maximumDepth else { throw Self.corrupt("nesting deeper than \(Self.maximumDepth)") }
        guard let tag = Format.Tag(rawValue: try byte()) else { throw Self.corrupt("an unknown tag") }
        switch tag {
        case .null: return .null
        case .false: return .bool(false)
        case .true: return .bool(true)
        case .int:
            let raw = try varint()
            return .int(Int64(bitPattern: raw >> 1) ^ -Int64(bitPattern: raw & 1))
        case .uint: return .uint(try varint())
        case .float: return .float(Float(bitPattern: UInt32(truncatingIfNeeded: try littleEndian(4))))
        case .double: return .double(Double(bitPattern: try littleEndian(8)))
        case .string: return .string(try utf8(length()))
        case .bytes: return .bytes(try take(length()))
        case .array:
            // Each item is at least a byte: a count past what is left is a lie.
            let count = try length()
            var items: [Node] = []
            items.reserveCapacity(count)
            for _ in 0..<count { items.append(try value(depth: depth + 1)) }
            return .array(items)
        case .keyed:
            let count = try length()
            var entries: [(key: String, value: Node)] = []
            entries.reserveCapacity(count)
            for _ in 0..<count {
                let key = try varint()
                guard key < UInt64(keys.count) else { throw Self.corrupt("a key index past the table") }
                entries.append((keys[Int(key)], try value(depth: depth + 1)))
            }
            return .keyed(entries)
        }
    }

    private mutating func byte() throws -> UInt8 {
        guard index < bytes.count else { throw Self.corrupt("the message ends early") }
        defer { index += 1 }
        return bytes[index]
    }

    private mutating func varint() throws -> UInt64 {
        var value: UInt64 = 0
        var shift: UInt64 = 0
        while true {
            let byte = try byte()
            guard shift < 64, shift < 63 || byte <= 1 else { throw Self.corrupt("a number too large") }
            value |= UInt64(byte & 0x7F) << shift
            if byte < 0x80 { return value }
            shift += 7
        }
    }

    /// A length or a count, which cannot exceed the bytes left.
    private mutating func length() throws -> Int {
        let value = try varint()
        guard value <= UInt64(bytes.count - index) else { throw Self.corrupt("a length past the end") }
        return Int(value)
    }

    private mutating func littleEndian(_ count: Int) throws -> UInt64 {
        var value: UInt64 = 0
        for (shift, byte) in try take(count).enumerated() { value |= UInt64(byte) << (8 * UInt64(shift)) }
        return value
    }

    private mutating func take(_ count: Int) throws -> [UInt8] {
        guard count <= bytes.count - index else { throw Self.corrupt("the message ends early") }
        defer { index += count }
        return Array(bytes[index..<(index + count)])
    }

    private mutating func utf8(_ count: Int) throws -> String {
        guard count <= bytes.count - index else { throw Self.corrupt("the message ends early") }
        defer { index += count }
        guard let string = String(validating: bytes[index..<(index + count)], as: UTF8.self) else {
            throw Self.corrupt("a string that is not UTF-8")
        }
        return string
    }

    static func corrupt(_ what: String) -> DecodingError {
        .dataCorrupted(.init(codingPath: [], debugDescription: "Not a BinaryCoding message: \(what)."))
    }
}
