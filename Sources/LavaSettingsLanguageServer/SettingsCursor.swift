/// Where an offset is in a settings file, worked out from text that need not
/// parse — a key half typed, a comma missing, a brace not yet closed — the
/// way the file looks while someone is typing into it.
///
/// Scans the whole text once, keeping the stack of objects and arrays it is
/// inside and the key each was opened under, and stops caring once the
/// offset is behind it except to collect the keys its object already has.
struct SettingsCursor: Equatable {
    enum Place: Equatable {
        /// Writing a key in the object at `path`. `partial` is what is typed
        /// of it before the offset; `token` is the whole key token, quotes
        /// included, or an empty range at the offset; `hasColon` says a `:`
        /// already follows it.
        case key(partial: String, token: Range<Int>, hasColon: Bool, full: String)
        /// Writing a value. `inString` with `contents` the string's inside.
        case value(partial: String, token: Range<Int>, inString: Bool, contents: Range<Int>?, full: String)
        /// In a comment, or past the end of the settings object.
        case none
    }

    /// For a key, the object it is in; for a value, the key path it is the
    /// value of — inside an array, the array's own path.
    var path: [String]
    var place: Place
    /// Keys the object at `path` already has (a key place only), not
    /// counting the one being typed.
    var siblings: Set<String>
    /// Whether the value is an element of an array (a value place only).
    var inArray: Bool

    static func at(_ offset: Int, in text: String) -> SettingsCursor {
        var scanner = Scanner(bytes: Array(text.utf8), offset: offset)
        return scanner.run()
    }

    private struct Frame {
        let id: Int
        let path: [String]
        let isArray: Bool
        /// An object's key once its colon is seen.
        var key: String?
        /// The key just read, waiting for its colon.
        var pending: String?
        var expectsKey = true
        var index = 0
    }

    private struct Scanner {
        let bytes: [UInt8]
        let offset: Int
        var i = 0
        var stack: [Frame] = []
        var nextID = 0
        var keys: [Int: Set<String>] = [:]
        var found: (cursor: SettingsCursor, frame: Int?)?

        init(bytes: [UInt8], offset: Int) {
            self.bytes = bytes
            self.offset = max(0, min(offset, bytes.count))
        }

        mutating func run() -> SettingsCursor {
            while i < bytes.count {
                if found == nil, i >= offset { settleAtOffset() }
                let byte = bytes[i]
                switch byte {
                case 0x20, 0x09, 0x0A, 0x0D:
                    i += 1
                case 0x2F where i + 1 < bytes.count && bytes[i + 1] == 0x2F:
                    let start = i
                    while i < bytes.count, bytes[i] != 0x0A { i += 1 }
                    if found == nil, offset > start, offset <= i {
                        found = (SettingsCursor(path: [], place: .none, siblings: [], inArray: false), nil)
                    }
                case 0x7B, 0x5B:
                    open(isArray: byte == 0x5B)
                    i += 1
                case 0x7D, 0x5D:
                    if !stack.isEmpty { stack.removeLast() }
                    i += 1
                case 0x3A:
                    if var top = stack.last, !top.isArray {
                        top.key = top.pending
                        top.pending = nil
                        top.expectsKey = false
                        stack[stack.count - 1] = top
                    }
                    i += 1
                case 0x2C:
                    if var top = stack.last {
                        if top.isArray { top.index += 1 } else {
                            top.expectsKey = true
                            top.key = nil
                            top.pending = nil
                        }
                        stack[stack.count - 1] = top
                    }
                    i += 1
                case 0x22:
                    string()
                default:
                    bare()
                }
            }
            if found == nil { settleAtOffset() }
            guard let (initialCursor, frame) = found else {
                return SettingsCursor(path: [], place: .none, siblings: [], inArray: false)
            }
            var cursor = initialCursor
            if let frame, case .key(_, _, _, let full) = cursor.place {
                cursor.siblings = (keys[frame] ?? []).subtracting([full])
            }
            return cursor
        }

        /// The offset is between tokens: whatever the innermost container
        /// expects next.
        private mutating func settleAtOffset() {
            guard let top = stack.last else {
                found = (SettingsCursor(path: [], place: .none, siblings: [], inArray: false), nil)
                return
            }
            let empty = offset..<offset
            if top.isArray {
                found = (SettingsCursor(path: top.path, place: .value(partial: "", token: empty, inString: false,
                                                                      contents: nil, full: ""),
                                        siblings: [], inArray: true), nil)
            } else if top.expectsKey {
                found = (SettingsCursor(path: top.path, place: .key(partial: "", token: empty,
                                                                    hasColon: false, full: ""),
                                        siblings: [], inArray: false), top.id)
            } else {
                found = (SettingsCursor(path: top.path + [top.key ?? ""],
                                        place: .value(partial: "", token: empty, inString: false, contents: nil, full: ""),
                                        siblings: [], inArray: false), nil)
            }
        }

        private mutating func open(isArray: Bool) {
            let path: [String]
            if let top = stack.last {
                path = top.path + [top.isArray ? String(top.index) : (top.key ?? "")]
            } else {
                path = []
            }
            stack.append(Frame(id: nextID, path: path, isArray: isArray))
            nextID += 1
        }

        /// A string token, which may stop at the end of its line unclosed.
        private mutating func string() {
            let start = i
            i += 1
            var closed = false
            while i < bytes.count {
                let byte = bytes[i]
                if byte == 0x5C { i += 2; continue }
                if byte == 0x22 { closed = true; break }
                if byte == 0x0A { break }
                i += 1
            }
            let contentsEnd = min(i, bytes.count)
            if closed { i += 1 }
            let tokenEnd = i
            let full = String(decoding: bytes[(start + 1)..<contentsEnd], as: UTF8.self)
            if found == nil, offset > start, offset <= contentsEnd {
                let partial = String(decoding: bytes[(start + 1)..<offset], as: UTF8.self)
                place(partial: partial, token: start..<tokenEnd, inString: true,
                      contents: (start + 1)..<contentsEnd, full: full)
                return
            }
            token(full)
        }

        /// `true`, a number, or a key someone started without its quote.
        private mutating func bare() {
            let start = i
            while i < bytes.count, Self.isBare(bytes[i]) { i += 1 }
            if i == start { i += 1; return }
            let full = String(decoding: bytes[start..<i], as: UTF8.self)
            if found == nil, offset > start, offset <= i {
                let partial = String(decoding: bytes[start..<offset], as: UTF8.self)
                place(partial: partial, token: start..<i, inString: false, contents: nil, full: full)
                return
            }
            token(full)
        }

        /// A finished token: a key waiting for its colon, or a value.
        private mutating func token(_ text: String) {
            guard var top = stack.last, !top.isArray, top.expectsKey else { return }
            top.pending = text
            keys[top.id, default: []].insert(text)
            stack[stack.count - 1] = top
        }

        private mutating func place(partial: String, token: Range<Int>, inString: Bool,
                                    contents: Range<Int>?, full: String) {
            guard let top = stack.last else {
                found = (SettingsCursor(path: [], place: .none, siblings: [], inArray: false), nil)
                return
            }
            if !top.isArray, top.expectsKey {
                var j = token.upperBound
                while j < bytes.count, [0x20, 0x09].contains(bytes[j]) { j += 1 }
                let hasColon = j < bytes.count && bytes[j] == 0x3A
                found = (SettingsCursor(path: top.path,
                                        place: .key(partial: partial, token: token, hasColon: hasColon, full: full),
                                        siblings: [], inArray: false), top.id)
                // Still a key of this object for what comes after.
                var frame = top
                frame.pending = full
                stack[stack.count - 1] = frame
            } else {
                let path = top.isArray ? top.path : top.path + [top.key ?? ""]
                found = (SettingsCursor(path: path,
                                        place: .value(partial: partial, token: token, inString: inString,
                                                      contents: contents, full: full),
                                        siblings: [], inArray: top.isArray), nil)
            }
        }

        private static func isBare(_ byte: UInt8) -> Bool {
            (0x30...0x39).contains(byte) || (0x41...0x5A).contains(byte) || (0x61...0x7A).contains(byte)
                || [0x2D, 0x2B, 0x2E, 0x5F].contains(byte)
        }
    }
}
