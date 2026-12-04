// The base protocol's framing, as language servers use it: a header of
// `Name: value` lines ending in an empty line, then exactly
// `Content-Length` bytes of JSON.
//
//     Content-Length: 52\r\n
//     \r\n
//     {"jsonrpc":"2.0","id":1,"method":"initialize",...}

/// Cuts a byte stream into messages, however it was chunked on the way.
public struct MessageFramer: Sendable {
    /// Larger bodies are refused rather than buffered: a peer that claims
    /// gigabytes is broken, and a model's memory is bounded.
    public static let maximumBody = 64 << 20

    public enum Failure: Error, Equatable, Sendable {
        /// A header with no usable `Content-Length`; what it was, cut short.
        case badHeader(String)
        case tooLarge(Int)
    }

    private var buffer: [UInt8] = []

    public init() {}

    /// Adds `bytes` and returns the bodies now complete, in order. A broken
    /// header throws, and the buffer is dropped with it: there is no telling
    /// where the next message starts.
    public mutating func append(_ bytes: some Collection<UInt8>) throws(Failure) -> [[UInt8]] {
        buffer.append(contentsOf: bytes)
        var bodies: [[UInt8]] = []
        var start = 0
        while let headerEnd = Self.headerEnd(in: buffer, from: start) {
            let header = String(decoding: buffer[start..<headerEnd], as: UTF8.self)
            guard let length = Self.contentLength(header) else {
                buffer.removeAll()
                throw .badHeader(String(header.prefix(200)))
            }
            guard length <= Self.maximumBody else {
                buffer.removeAll()
                throw .tooLarge(length)
            }
            let bodyStart = headerEnd + 4
            guard buffer.count - bodyStart >= length else { break }
            bodies.append(Array(buffer[bodyStart..<(bodyStart + length)]))
            start = bodyStart + length
        }
        if start > 0 { buffer.removeFirst(start) }
        return bodies
    }

    /// `body` with its header in front.
    public static func frame(_ body: [UInt8]) -> [UInt8] {
        Array("Content-Length: \(body.count)\r\n\r\n".utf8) + body
    }

    /// Where `\r\n\r\n` starts, at or after `start`.
    private static func headerEnd(in bytes: [UInt8], from start: Int) -> Int? {
        guard bytes.count - start >= 4 else { return nil }
        var i = start
        while i + 3 < bytes.count {
            if bytes[i] == 0x0D, bytes[i + 1] == 0x0A, bytes[i + 2] == 0x0D, bytes[i + 3] == 0x0A { return i }
            i += 1
        }
        return nil
    }

    private static func contentLength(_ header: String) -> Int? {
        for line in header.split(separator: "\r\n") {
            guard let colon = line.firstIndex(of: ":") else { continue }
            let name = line[..<colon].lowercased()
            guard name == "content-length" else { continue }
            let value = line[line.index(after: colon)...].filter { $0 != " " && $0 != "\t" }
            guard let length = Int(value), length >= 0 else { return nil }
            return length
        }
        return nil
    }
}
