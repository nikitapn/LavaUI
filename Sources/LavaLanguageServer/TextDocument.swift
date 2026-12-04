/// A document as the client has it — unsaved edits included — kept in step
/// by the server from `didOpen` and `didChange`. A value: a handler gets the
/// document as it was when the request came, whatever arrives meanwhile.
///
/// Handlers think in UTF-8 byte offsets, as the rest of the guest SDK does;
/// `offset(of:)`, `position(of:)` and `range(_:)` convert to and from the
/// encoding agreed at `initialize`. With a client that takes UTF-8 (the
/// editor does) a character is a byte and nothing is walked.
public struct TextDocument: Sendable {
    public let uri: String
    public let languageId: String
    public let version: Int
    public let text: String
    public let encoding: PositionEncoding
    /// The UTF-8 offset where each line starts.
    private let lineStarts: [Int]
    private let bytes: [UInt8]

    public init(uri: String, languageId: String = "", version: Int = 0, text: String,
                encoding: PositionEncoding = .utf8) {
        self.uri = uri
        self.languageId = languageId
        self.version = version
        self.text = text
        self.encoding = encoding
        bytes = Array(text.utf8)
        var starts = [0]
        for (index, byte) in bytes.enumerated() where byte == 0x0A { starts.append(index + 1) }
        lineStarts = starts
    }

    /// The file's path, for a `file://` URI; nil for any other scheme.
    public var path: String? { Self.path(of: uri) }

    public var lineCount: Int { lineStarts.count }

    /// The UTF-8 offset of a position, clamped to its line, and to the
    /// document: a position past the end of a line is the line's end, as
    /// the protocol says; one inside a surrogate pair is the character's
    /// start.
    public func offset(of position: LSPPosition) -> Int {
        guard position.line >= 0 else { return 0 }
        guard position.line < lineStarts.count else { return bytes.count }
        let start = lineStarts[position.line]
        let end = lineEnd(position.line)
        guard position.character > 0 else { return start }
        switch encoding {
        case .utf8:
            var offset = min(start + position.character, end)
            // Not inside a character.
            while offset > start, offset < bytes.count, bytes[offset] & 0xC0 == 0x80 { offset -= 1 }
            return offset
        case .utf16:
            var units = 0
            var offset = start
            while offset < end {
                let width = Self.scalarWidth(bytes[offset])
                let scalarUnits = width == 4 ? 2 : 1
                if units + scalarUnits > position.character { break }
                units += scalarUnits
                offset += width
            }
            return min(offset, end)
        }
    }

    /// The position of a UTF-8 offset, clamped to the document.
    public func position(of offset: Int) -> LSPPosition {
        let offset = max(0, min(offset, bytes.count))
        // The last line starting at or before it.
        var low = 0, high = lineStarts.count - 1
        while low < high {
            let mid = (low + high + 1) / 2
            if lineStarts[mid] <= offset { low = mid } else { high = mid - 1 }
        }
        let start = lineStarts[low]
        switch encoding {
        case .utf8:
            return LSPPosition(line: low, character: offset - start)
        case .utf16:
            var units = 0, index = start
            while index < offset {
                let width = Self.scalarWidth(bytes[index])
                units += width == 4 ? 2 : 1
                index += width
            }
            return LSPPosition(line: low, character: units)
        }
    }

    /// A range of UTF-8 offsets as the protocol's range.
    public func range(_ bytes: Swift.Range<Int>) -> LSPRange {
        LSPRange(start: position(of: bytes.lowerBound), end: position(of: bytes.upperBound))
    }

    /// The protocol's range as UTF-8 offsets.
    public func offsets(of range: LSPRange) -> Swift.Range<Int> {
        let start = offset(of: range.start)
        return start..<max(start, offset(of: range.end))
    }

    /// The text of a range of UTF-8 offsets.
    public func text(in range: Swift.Range<Int>) -> String {
        let clamped = max(0, range.lowerBound)..<min(bytes.count, max(range.lowerBound, range.upperBound))
        return String(decoding: bytes[clamped], as: UTF8.self)
    }

    /// The UTF-8 offsets of a line, without its line break.
    public func line(_ index: Int) -> Swift.Range<Int> {
        guard index >= 0, index < lineStarts.count else { return bytes.count..<bytes.count }
        return lineStarts[index]..<lineEnd(index)
    }

    /// The document after one change: a replaced range, or all of it.
    public func applying(_ change: TextDocumentContentChangeEvent, version: Int? = nil) -> TextDocument {
        let new: String
        if let range = change.range {
            let replaced = offsets(of: range)
            new = String(decoding: bytes[..<replaced.lowerBound] + Array(change.text.utf8) + bytes[replaced.upperBound...],
                         as: UTF8.self)
        } else {
            new = change.text
        }
        return TextDocument(uri: uri, languageId: languageId, version: version ?? self.version, text: new,
                            encoding: encoding)
    }

    /// Where line `index` ends, before `\n` or `\r\n`.
    private func lineEnd(_ index: Int) -> Int {
        var end = index + 1 < lineStarts.count ? lineStarts[index + 1] - 1 : bytes.count
        if end > lineStarts[index], end - 1 < bytes.count, bytes[end - 1] == 0x0D { end -= 1 }
        return end
    }

    /// Bytes in the UTF-8 sequence starting with `lead`.
    private static func scalarWidth(_ lead: UInt8) -> Int {
        switch lead {
        case 0..<0x80: 1
        case 0xC0..<0xE0: 2
        case 0xE0..<0xF0: 3
        case 0xF0...: 4
        default: 1  // a stray continuation byte: step over it
        }
    }

    /// `/a/b c` for `file:///a/b%20c`; nil for another scheme.
    public static func path(of uri: String) -> String? {
        guard uri.hasPrefix("file://") else { return nil }
        let encoded = Array(uri.utf8.dropFirst("file://".count))
        var out: [UInt8] = []
        var index = 0
        while index < encoded.count {
            if encoded[index] == UInt8(ascii: "%"), index + 2 < encoded.count,
               let high = hex(encoded[index + 1]), let low = hex(encoded[index + 2]) {
                out.append(high << 4 | low)
                index += 3
            } else {
                out.append(encoded[index])
                index += 1
            }
        }
        return String(decoding: out, as: UTF8.self)
    }

    /// `file:///a/b%20c` for `/a/b c`.
    public static func uri(ofPath path: String) -> String {
        let hex = Array("0123456789ABCDEF".utf8)
        var out = Array("file://".utf8)
        for byte in path.utf8 {
            let plain = (byte >= 0x30 && byte <= 0x39) || (byte >= 0x41 && byte <= 0x5A) || (byte >= 0x61 && byte <= 0x7A)
                || "/-._~".utf8.contains(byte)
            if plain {
                out.append(byte)
            } else {
                out += [UInt8(ascii: "%"), hex[Int(byte >> 4)], hex[Int(byte & 0xF)]]
            }
        }
        return String(decoding: out, as: UTF8.self)
    }

    private static func hex(_ byte: UInt8) -> UInt8? {
        switch byte {
        case 0x30...0x39: byte - 0x30
        case 0x41...0x46: byte - 0x41 + 10
        case 0x61...0x66: byte - 0x61 + 10
        default: nil
        }
    }
}
