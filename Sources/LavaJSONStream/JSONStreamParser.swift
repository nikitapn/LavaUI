// A JSON parser that is fed a document in pieces and reports it as events,
// for files too large to hold whole: a model reading a build's 20 MB
// compile database through `HostFiles.chunks` keeps the index it builds and
// never the text. Stdlib only; compiled into WASI guests.
//
// The handler steers what it is told: `.skip` passes over a value without
// decoding its strings, `.collect` hands it over as one `JSONValue` — an
// entry of a list, say, small enough to want whole.

import LavaBinaryCoding

/// What the parser reports. Containers arrive as `begin…`/`end…` around
/// their contents, unless the handler asked for them to be skipped or
/// collected.
public enum JSONStreamEvent: Equatable, Sendable {
    case beginObject
    case endObject
    case beginArray
    case endArray
    /// An object member's name; its value follows.
    case key(String)
    case string(String)
    case number(Double)
    case bool(Bool)
    case null
    /// A value the handler asked to `.collect`, whole, at the depth of the
    /// event that asked: the `.key`'s, or the `.beginObject`'s or
    /// `.beginArray`'s.
    case value(JSONValue)
}

/// A document that is not JSON, or is larger than the parser allows.
public struct JSONStreamError: Error, Equatable, Sendable, CustomStringConvertible {
    /// Bytes into the document, counting every piece fed so far.
    public let offset: UInt64
    public let reason: String

    public init(offset: UInt64, reason: String) {
        self.offset = offset
        self.reason = reason
    }

    public var description: String { "JSON at byte \(offset): \(reason)" }
}

public struct JSONStreamParser {
    /// What the handler wants done with the value an event opens. It counts
    /// after `.key` (for the member's value) and after `.beginObject` or
    /// `.beginArray` (for that container); after any other event it is
    /// ignored.
    public enum Control: Sendable {
        case proceed
        /// No events for it, and its strings are not decoded: the cheap way
        /// past a member that does not matter.
        case skip
        /// One `.value` event with all of it once it ends, instead of its
        /// events.
        case collect
    }

    /// The deepest nesting allowed.
    public let maximumDepth: Int
    /// The longest string, key or collected string allowed, in bytes after
    /// escapes. One string is held whole while it is read.
    public let maximumStringBytes: Int

    public init(maximumDepth: Int = 512, maximumStringBytes: Int = 16 << 20) {
        self.maximumDepth = maximumDepth
        self.maximumStringBytes = maximumStringBytes
    }

    /// Bytes fed so far.
    public private(set) var offset: UInt64 = 0

    // The grammar: what may come next, and the open containers.
    private enum Expect: UInt8 { case value, firstValueOrEnd, firstKeyOrEnd, key, colon, commaOrEnd, end }
    private var expect = Expect.value
    private var stack: [Bool] = []          // true for an object

    // The token being read, which may continue into the next piece.
    private enum Lexing: UInt8 { case between, string, escape, unicode, number, literal }
    private var lexing = Lexing.between
    private var stringIsKey = false
    private var discarding = false          // a skipped string: track it, keep nothing
    private var text: [UInt8] = []          // a string's bytes after escapes, or a number's
    private var unicodeDigits = 0
    private var unicodeValue: UInt32 = 0
    private var highSurrogate: UInt32?
    private var literalWord: [UInt8] = []
    private var literalMatched = 0
    private var literalValue = JSONValue.null
    private var sawByteOrderMark = false

    // Skipping and collecting.
    private enum Mode: UInt8 { case report, skip, collect }
    private var mode = Mode.report
    private var modeDepth = 0               // containers opened since the mode began
    private var modeStartDepth = 0          // the depth of the event that asked for the mode
    private var nextValue = Control.proceed // asked for by the handler at `.key`
    private enum Builder {
        case object([String: JSONValue], key: String?)
        case array([JSONValue])
    }
    private var builders: [Builder] = []

    /// Parses the next piece. `handle` gets each event and the nesting level
    /// it is at: the number of containers open, counting the one a
    /// `begin…`/`end…` opens or closes, so the members of a top-level object
    /// are at 1 and the objects in a top-level array begin at 2.
    public mutating func feed<Bytes: Collection>(
        _ bytes: Bytes, _ handle: (JSONStreamEvent, Int) throws -> Control
    ) throws where Bytes.Element == UInt8 {
        let parsedInPlace: Void? = try bytes.withContiguousStorageIfAvailable { try run($0, handle) }
        if parsedInPlace == nil { try Array(bytes).withUnsafeBufferPointer { try run($0, handle) } }
    }

    /// The document is complete: reports a number that ended with the last
    /// piece, and throws if anything is left open.
    public mutating func finish(_ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        if lexing == .number {
            lexing = .between
            try endNumber(handle)
        }
        guard lexing == .between else { throw failure("the document ends inside a value") }
        guard expect == .end else { throw failure(stack.isEmpty ? "the document is empty" : "the document ends inside a container") }
    }

    /// The whole of a document already in memory.
    public static func parse<Bytes: Collection>(
        _ bytes: Bytes, maximumDepth: Int = 512, maximumStringBytes: Int = 16 << 20,
        _ handle: (JSONStreamEvent, Int) throws -> Control
    ) throws where Bytes.Element == UInt8 {
        var parser = JSONStreamParser(maximumDepth: maximumDepth, maximumStringBytes: maximumStringBytes)
        try parser.feed(bytes, handle)
        try parser.finish(handle)
    }

    // MARK: - Bytes

    private static let quote = UInt8(ascii: "\"")
    private static let backslash = UInt8(ascii: "\\")

    private mutating func run(_ buffer: UnsafeBufferPointer<UInt8>,
                              _ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        var index = 0
        let count = buffer.count
        defer { offset += UInt64(count) }
        // Errors count from where this piece started.
        func fail(_ reason: String) -> JSONStreamError {
            JSONStreamError(offset: offset + UInt64(index), reason: reason)
        }

        if offset == 0, !sawByteOrderMark, count >= 3, buffer[0] == 0xEF, buffer[1] == 0xBB, buffer[2] == 0xBF {
            sawByteOrderMark = true
            index = 3
        }

        while index < count {
            switch lexing {
            case .string:
                // The common case, a run of plain characters, is copied in
                // one go rather than byte by byte.
                var end = index
                while end < count {
                    let byte = buffer[end]
                    if byte == Self.quote || byte == Self.backslash || byte < 0x20 { break }
                    end += 1
                }
                if !discarding, end > index {
                    flushSurrogate()   // a high half with no low half after it
                    guard text.count + (end - index) <= maximumStringBytes else {
                        index = end
                        throw fail("a string is longer than \(maximumStringBytes) bytes")
                    }
                    text.append(contentsOf: UnsafeBufferPointer(rebasing: buffer[index..<end]))
                }
                index = end
                guard index < count else { break }
                let byte = buffer[index]
                if byte == Self.quote {
                    index += 1
                    lexing = .between
                    do { try endString(handle) } catch let error as Reason { throw fail(error.text) }
                } else if byte == Self.backslash {
                    index += 1
                    lexing = .escape
                } else {
                    throw fail("a control character inside a string")
                }

            case .escape:
                let byte = buffer[index]
                index += 1
                let plain: UInt8
                switch byte {
                case UInt8(ascii: "\""): plain = 0x22
                case UInt8(ascii: "\\"): plain = 0x5C
                case UInt8(ascii: "/"): plain = 0x2F
                case UInt8(ascii: "b"): plain = 0x08
                case UInt8(ascii: "f"): plain = 0x0C
                case UInt8(ascii: "n"): plain = 0x0A
                case UInt8(ascii: "r"): plain = 0x0D
                case UInt8(ascii: "t"): plain = 0x09
                case UInt8(ascii: "u"):
                    lexing = .unicode
                    unicodeDigits = 0
                    unicodeValue = 0
                    continue
                default:
                    index -= 1
                    throw fail("an unknown escape")
                }
                flushSurrogate()
                if !discarding { text.append(plain) }
                lexing = .string

            case .unicode:
                let byte = buffer[index]
                let digit: UInt32
                switch byte {
                case UInt8(ascii: "0")...UInt8(ascii: "9"): digit = UInt32(byte - UInt8(ascii: "0"))
                case UInt8(ascii: "a")...UInt8(ascii: "f"): digit = UInt32(byte - UInt8(ascii: "a") + 10)
                case UInt8(ascii: "A")...UInt8(ascii: "F"): digit = UInt32(byte - UInt8(ascii: "A") + 10)
                default: throw fail("a \\u escape needs four hex digits")
                }
                index += 1
                unicodeValue = unicodeValue << 4 | digit
                unicodeDigits += 1
                if unicodeDigits == 4 {
                    lexing = .string
                    escaped(unicodeValue)
                }

            case .number:
                let byte = buffer[index]
                switch byte {
                case UInt8(ascii: "0")...UInt8(ascii: "9"), UInt8(ascii: "-"), UInt8(ascii: "+"),
                     UInt8(ascii: "."), UInt8(ascii: "e"), UInt8(ascii: "E"):
                    guard text.count < 512 else { throw fail("a number is longer than 512 bytes") }
                    text.append(byte)
                    index += 1
                default:
                    lexing = .between
                    do { try endNumber(handle) } catch let error as Reason { throw fail(error.text) }
                }

            case .literal:
                guard buffer[index] == literalWord[literalMatched] else { throw fail("not a value") }
                index += 1
                literalMatched += 1
                if literalMatched == literalWord.count {
                    lexing = .between
                    do { try scalar(literalValue, handle) } catch let error as Reason { throw fail(error.text) }
                }

            case .between:
                let byte = buffer[index]
                index += 1
                do {
                    switch byte {
                    case 0x20, 0x0A, 0x0D, 0x09:
                        continue
                    case UInt8(ascii: "{"): try open(object: true, handle)
                    case UInt8(ascii: "["): try open(object: false, handle)
                    case UInt8(ascii: "}"): try close(object: true, handle)
                    case UInt8(ascii: "]"): try close(object: false, handle)
                    case UInt8(ascii: ","):
                        guard expect == .commaOrEnd else { throw expect == .end ? misplaced() : Reason("a comma where none belongs") }
                        expect = stack.last == true ? .key : .value
                    case UInt8(ascii: ":"):
                        guard expect == .colon else { throw Reason("a colon where none belongs") }
                        expect = .value
                    case Self.quote:
                        if expect == .key || expect == .firstKeyOrEnd {
                            stringIsKey = true
                            discarding = mode == .skip
                        } else {
                            try beginScalar()
                            stringIsKey = false
                            discarding = mode == .skip
                        }
                        text.removeAll(keepingCapacity: true)
                        highSurrogate = nil
                        lexing = .string
                    case UInt8(ascii: "-"), UInt8(ascii: "0")...UInt8(ascii: "9"):
                        try beginScalar()
                        text.removeAll(keepingCapacity: true)
                        text.append(byte)
                        lexing = .number
                    case UInt8(ascii: "t"): try beginLiteral("true", .bool(true))
                    case UInt8(ascii: "f"): try beginLiteral("false", .bool(false))
                    case UInt8(ascii: "n"): try beginLiteral("null", .null)
                    default:
                        throw expect == .value || expect == .firstValueOrEnd ? Reason("not a value") : misplaced()
                    }
                } catch let error as Reason {
                    index -= 1
                    throw fail(error.text)
                }
            }
        }
    }

    /// A grammar error from a helper, given its offset by `run`.
    private struct Reason: Error {
        let text: String
        init(_ text: String) { self.text = text }
    }

    /// Something arrived where the grammar wanted something else: says what
    /// was wanted.
    private func misplaced() -> Reason {
        switch expect {
        case .colon: Reason("a colon is missing after a member name")
        case .key, .firstKeyOrEnd: Reason("a member name must be a string")
        case .commaOrEnd: Reason("a comma is missing")
        case .end: Reason("something after the document")
        case .value, .firstValueOrEnd: Reason("not a value")
        }
    }

    private func failure(_ reason: String) -> JSONStreamError {
        JSONStreamError(offset: offset, reason: reason)
    }

    // MARK: - Strings

    /// A `\u` escape: a surrogate pair becomes one character; half of one,
    /// alone, becomes U+FFFD, as a decoder of bad UTF-8 would.
    private mutating func escaped(_ unit: UInt32) {
        if (0xD800...0xDBFF).contains(unit) {
            flushSurrogate()
            highSurrogate = unit
            return
        }
        if (0xDC00...0xDFFF).contains(unit) {
            if let high = highSurrogate {
                highSurrogate = nil
                appendScalar(0x10000 + ((high - 0xD800) << 10) + (unit - 0xDC00))
            } else {
                appendScalar(0xFFFD)
            }
            return
        }
        flushSurrogate()
        appendScalar(unit)
    }

    private mutating func flushSurrogate() {
        if highSurrogate != nil {
            highSurrogate = nil
            appendScalar(0xFFFD)
        }
    }

    private mutating func appendScalar(_ value: UInt32) {
        guard !discarding else { return }
        let scalar = Unicode.Scalar(value) ?? "\u{FFFD}"
        text.append(contentsOf: UTF8.encode(scalar)!)
    }

    private mutating func endString(_ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        flushSurrogate()
        guard text.count <= maximumStringBytes else { throw Reason("a string is longer than \(maximumStringBytes) bytes") }
        if stringIsKey {
            expect = .colon
            switch mode {
            case .report:
                nextValue = try handle(.key(String(decoding: text, as: UTF8.self)), stack.count)
            case .collect:
                if case .object(let members, _) = builders.removeLast() {
                    builders.append(.object(members, key: String(decoding: text, as: UTF8.self)))
                }
            case .skip:
                break
            }
        } else {
            try scalar(discarding ? .null : .string(String(decoding: text, as: UTF8.self)), handle)
        }
    }

    // MARK: - Values

    private mutating func endNumber(_ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        guard Self.isNumber(text), let value = Double(String(decoding: text, as: UTF8.self)) else {
            throw Reason("not a number")
        }
        try scalar(.number(value), handle)
    }

    /// JSON's number grammar, which `Double(_:)` is looser than: no leading
    /// `+`, no leading zeros, digits on both sides of the point.
    private static func isNumber(_ bytes: [UInt8]) -> Bool {
        var index = 0
        func digits() -> Int {
            let start = index
            while index < bytes.count, (UInt8(ascii: "0")...UInt8(ascii: "9")).contains(bytes[index]) { index += 1 }
            return index - start
        }
        if index < bytes.count, bytes[index] == UInt8(ascii: "-") { index += 1 }
        let start = index
        let whole = digits()
        guard whole > 0, whole == 1 || bytes[start] != UInt8(ascii: "0") else { return false }
        if index < bytes.count, bytes[index] == UInt8(ascii: ".") {
            index += 1
            guard digits() > 0 else { return false }
        }
        if index < bytes.count, bytes[index] == UInt8(ascii: "e") || bytes[index] == UInt8(ascii: "E") {
            index += 1
            if index < bytes.count, bytes[index] == UInt8(ascii: "+") || bytes[index] == UInt8(ascii: "-") { index += 1 }
            guard digits() > 0 else { return false }
        }
        return index == bytes.count
    }

    private mutating func beginLiteral(_ word: StaticString, _ value: JSONValue) throws {
        try beginScalar()
        literalWord = Array(UnsafeBufferPointer(start: word.utf8Start, count: word.utf8CodeUnitCount))
        literalMatched = 1
        literalValue = value
        lexing = .literal
    }

    /// A value that is not a container starts: checks it may, and starts
    /// skipping or collecting it if the handler asked at its key.
    private mutating func beginScalar() throws {
        guard expect == .value || expect == .firstValueOrEnd else { throw misplaced() }
        if mode == .report, nextValue != .proceed {
            mode = nextValue == .skip ? .skip : .collect
            modeDepth = 0
            modeStartDepth = stack.count
        }
        nextValue = .proceed
    }

    private mutating func scalar(_ value: JSONValue, _ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        expect = stack.isEmpty ? .end : .commaOrEnd
        switch mode {
        case .report:
            let event: JSONStreamEvent = switch value {
            case .string(let text): .string(text)
            case .number(let number): .number(number)
            case .bool(let flag): .bool(flag)
            default: .null
            }
            _ = try handle(event, stack.count)
        case .skip:
            if modeDepth == 0 { mode = .report }
        case .collect:
            try collected(value, handle)
        }
    }

    private mutating func open(object: Bool, _ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        guard expect == .value || expect == .firstValueOrEnd else { throw misplaced() }
        guard stack.count < maximumDepth else { throw Reason("nested deeper than \(maximumDepth)") }
        stack.append(object)
        expect = object ? .firstKeyOrEnd : .firstValueOrEnd
        if mode == .report {
            var control = nextValue
            var askedAt = stack.count - 1   // the key's: the object this one is in
            nextValue = .proceed
            if control == .proceed {
                control = try handle(object ? .beginObject : .beginArray, stack.count)
                if control == .proceed { return }
                askedAt = stack.count
            }
            mode = control == .skip ? .skip : .collect
            modeDepth = 0
            modeStartDepth = askedAt
        }
        modeDepth += 1
        if mode == .collect { builders.append(object ? .object([:], key: nil) : .array([])) }
    }

    private mutating func close(object: Bool, _ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        let allowed = object ? (expect == .firstKeyOrEnd || expect == .commaOrEnd)
                             : (expect == .firstValueOrEnd || expect == .commaOrEnd)
        guard allowed, stack.last == object else {
            if expect == .value || expect == .key { throw Reason("a comma before the end of a container") }
            throw Reason(object ? "a } where none belongs" : "a ] where none belongs")
        }
        let depth = stack.count
        stack.removeLast()
        expect = stack.isEmpty ? .end : .commaOrEnd
        switch mode {
        case .report:
            _ = try handle(object ? .endObject : .endArray, depth)
        case .skip:
            modeDepth -= 1
            if modeDepth == 0 { mode = .report }
        case .collect:
            modeDepth -= 1
            let value: JSONValue = switch builders.removeLast() {
            case .object(let members, _): .object(members)
            case .array(let items): .array(items)
            }
            try collected(value, handle)
        }
    }

    /// A value finished while collecting: into the container being built,
    /// or, when it is the one asked for, to the handler.
    private mutating func collected(_ value: JSONValue, _ handle: (JSONStreamEvent, Int) throws -> Control) throws {
        guard let top = builders.popLast() else {
            mode = .report
            _ = try handle(.value(value), modeStartDepth)
            return
        }
        switch top {
        case .object(var members, let key):
            members[key ?? ""] = value
            builders.append(.object(members, key: nil))
        case .array(var items):
            items.append(value)
            builders.append(.array(items))
        }
    }
}
