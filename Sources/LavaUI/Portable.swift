#if os(WASI)
import WASILibc
#else
import Foundation
#endif

// What LavaUI's portable files used Foundation for, on the standard library
// and libc instead. An extension guest builds those files for WASI without
// linking Foundation, which is most of its size (`LavaUIGuest` /
// `tools/wasm-guest-parity`). Natively nothing changes.

/// Text to the process's standard error, unbuffered.
enum StandardError {
    static func write(_ text: String) {
        var text = text
        text.withUTF8 { bytes in
            guard var next = UnsafeRawPointer(bytes.baseAddress) else { return }
            var left = bytes.count
            while left > 0 {
                let written = writeToDescriptor(2, next, left)
                if written <= 0 { return }
                next += written
                left -= written
            }
        }
    }
}

/// `write(2)`, under a name `StandardError.write` does not shadow.
private func writeToDescriptor(_ fd: Int32, _ buffer: UnsafeRawPointer, _ count: Int) -> Int {
    write(fd, buffer, count)
}

/// The process's environment.
enum ProcessEnvironment {
    static func value(_ name: String) -> String? {
        getenv(name).map { String(cString: $0) }
    }
}

#if os(WASI)
/// A guest instance is single-threaded (ADR 004): the host never enters it
/// twice at once, so there is nothing to exclude.
final class Lock: @unchecked Sendable {
    init() {}
    func lock() {}
    func unlock() {}
}
#else
typealias Lock = NSLock
#endif

/// `printf`'s `%.Nf` and `%0NX`, which is all LavaUI formats numbers with.
enum NumberFormat {
    /// `value` rounded to `digits` places, as `%.<digits>f` writes it.
    static func fixed(_ value: Double, digits: Int) -> String {
        guard value.isFinite else { return value.isNaN ? "nan" : (value < 0 ? "-inf" : "inf") }
        var scale = 1.0
        for _ in 0..<digits { scale *= 10 }
        let scaled = (abs(value) * scale).rounded()
        guard scaled < 9.0e18 else { return String(value) }
        let units = UInt64(scaled)
        let whole = units / UInt64(scale)
        // printf keeps the sign of a negative value that rounds to zero: "-0.00".
        var text = (value.sign == .minus ? "-" : "") + String(whole)
        if digits > 0 {
            let fraction = String(units % UInt64(scale))
            text += "." + String(repeating: "0", count: digits - fraction.count) + fraction
        }
        return text
    }

    static func fixed(_ value: Float, digits: Int) -> String {
        fixed(Double(value), digits: digits)
    }

    /// `value` in upper-case hexadecimal, zero-padded to `width`.
    static func hex<T: BinaryInteger>(_ value: T, width: Int) -> String {
        let digits = String(value, radix: 16, uppercase: true)
        return String(repeating: "0", count: max(0, width - digits.count)) + digits
    }
}

extension NumberFormat {
    /// `text` padded with spaces to `width` characters: on the left for a
    /// positive width, on the right for a negative one — `printf`'s `%5s`
    /// and `%-5s`.
    static func padded(_ text: String, to width: Int) -> String {
        let fill = String(repeating: " ", count: max(0, abs(width) - text.count))
        return width < 0 ? text + fill : fill + text
    }
}

extension StringProtocol {
    /// Without the whitespace and line breaks at either end.
    func trimmingWhitespace() -> String {
        guard let first = firstIndex(where: { !$0.isWhitespace }),
              let last = lastIndex(where: { !$0.isWhitespace }) else { return "" }
        return String(self[first...last])
    }
}

extension String {
    /// Where `needle`'s bytes first occur at or after `start`. Exact UTF-8,
    /// with none of Foundation's Unicode-equivalence matching, which is what
    /// finding a piece cut out of this same string needs.
    func firstRange(ofBytes needle: some StringProtocol, from start: Index) -> Range<Index>? {
        let bytes = Array(needle.utf8)
        guard let first = bytes.first else { return start..<start }
        let haystack = utf8
        var i = start
        while let hit = haystack[i...].firstIndex(of: first) {
            var end = hit, matched = 0
            while matched < bytes.count, end < haystack.endIndex, haystack[end] == bytes[matched] {
                haystack.formIndex(after: &end)
                matched += 1
            }
            if matched == bytes.count { return hit..<end }
            i = haystack.index(after: hit)
        }
        return nil
    }
}

/// The path arithmetic and the one file question LavaUI asks, without
/// `NSString` or `FileManager`.
enum FilePath {
    /// `base` and `component` joined with one slash, as
    /// `NSString.appendingPathComponent` joins them.
    static func join(_ base: String, _ component: String) -> String {
        if base.isEmpty { return component }
        let head = base.hasSuffix("/") ? String(base.dropLast(base.reversed().prefix { $0 == "/" }.count)) : base
        let tail = component.drop { $0 == "/" }
        if head.isEmpty { return "/" + tail }
        return tail.isEmpty ? head : head + "/" + tail
    }

    static func join(_ base: String, _ components: String...) -> String {
        components.reduce(base) { join($0, $1) }
    }

    /// The part after the last slash, trailing slashes ignored.
    static func lastComponent(_ path: String) -> String {
        let trimmed = path.count > 1 ? path.reversed().drop { $0 == "/" }.reversed() : Array(path)
        guard let slash = trimmed.lastIndex(of: "/") else { return String(trimmed) }
        let name = trimmed[trimmed.index(after: slash)...]
        return name.isEmpty ? "/" : String(name)
    }

    static func exists(_ path: String) -> Bool {
        access(path, F_OK) == 0
    }
}

extension StringProtocol {
    /// Without spaces and tabs at either end, line breaks kept —
    /// Foundation's `.whitespaces`.
    func trimmingSpaces() -> String {
        let blank: (Character) -> Bool = { $0.isWhitespace && !$0.isNewline }
        guard let first = firstIndex(where: { !blank($0) }),
              let last = lastIndex(where: { !blank($0) }) else { return "" }
        return String(self[first...last])
    }
}
