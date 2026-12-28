#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// One line an extension guest wrote: through `lava_model_log`, or to its
/// WASI standard output or error.
public struct GuestLogLine: Sendable, Equatable {
    public enum Source: UInt8, Sendable {
        case log, stdout, stderr
    }

    public var source: Source
    public var text: String

    public init(_ source: Source, _ text: String) {
        self.source = source
        self.text = text
    }
}

/// What a guest writes to its standard output and error, kept as lines for
/// the editor to show rather than mixed into the editor's own stderr.
///
/// Each stream is a pipe whose write end the guest's WASI bridge borrows.
/// Both ends are non-blocking, and nothing reads them on a thread of their
/// own: whoever runs the guest calls `drain()` after each call into it, on
/// the same queue. A guest that writes more than the pipe holds within one
/// call gets `EAGAIN` and loses the rest — it never blocks the host inside a
/// WASI write, where no epoch deadline can reach it.
///
/// Standard input is `/dev/null`: a guest has no business reading the
/// editor's terminal.
public final class GuestOutput: @unchecked Sendable {
    /// The longest line kept whole; a longer one is cut into pieces of this.
    public static let maximumLineBytes = 4096
    /// Lines handed out per drain; what is over is counted, not kept.
    public static let maximumLinesPerDrain = 256

    public let stdin: CInt
    public let stdout: CInt
    public let stderr: CInt
    private let readEnds: [(GuestLogLine.Source, CInt)]
    private var partial: [GuestLogLine.Source: [UInt8]] = [:]

    public struct Failure: Error, CustomStringConvertible {
        public let description: String
    }

    public init() throws {
        func pipePair() throws -> (CInt, CInt) {
            var ends: [CInt] = [0, 0]
            guard pipe(&ends) == 0 else {
                throw Failure(description: "Cannot open a pipe for a guest's output (errno \(errno)).")
            }
            for end in ends {
                _ = fcntl(end, F_SETFD, FD_CLOEXEC)
                _ = fcntl(end, F_SETFL, fcntl(end, F_GETFL) | O_NONBLOCK)
            }
            // Room for a burst; refused above the system's limit, which is fine.
            _ = fcntl(ends[1], 1031 /* F_SETPIPE_SZ */, CInt(1 << 20))
            return (ends[0], ends[1])
        }
        let null = open("/dev/null", O_RDONLY | O_CLOEXEC)
        guard null >= 0 else { throw Failure(description: "Cannot open /dev/null (errno \(errno)).") }
        let out: (CInt, CInt), err: (CInt, CInt)
        do {
            out = try pipePair()
            do { err = try pipePair() } catch {
                close(out.0); close(out.1)
                throw error
            }
        } catch {
            close(null)
            throw error
        }
        stdin = null
        stdout = out.1
        stderr = err.1
        readEnds = [(.stdout, out.0), (.stderr, err.0)]
    }

    deinit {
        close(stdin)
        close(stdout)
        close(stderr)
        for (_, fd) in readEnds { close(fd) }
    }

    /// The whole lines written since the last drain, stdout's before
    /// stderr's. A line still being written stays until its newline, or
    /// until `flush`.
    public func drain(flush: Bool = false) -> [GuestLogLine] {
        var lines: [GuestLogLine] = []
        var dropped = 0
        func emit(_ source: GuestLogLine.Source, _ bytes: ArraySlice<UInt8>) {
            guard lines.count < Self.maximumLinesPerDrain else {
                dropped += 1
                return
            }
            var bytes = bytes
            if bytes.last == 13 { bytes = bytes.dropLast() }
            lines.append(GuestLogLine(source, String(decoding: bytes, as: UTF8.self)))
        }
        func emitLine(_ source: GuestLogLine.Source, _ bytes: ArraySlice<UInt8>) {
            var start = bytes.startIndex
            while bytes.endIndex - start > Self.maximumLineBytes {
                emit(source, bytes[start..<(start + Self.maximumLineBytes)])
                start += Self.maximumLineBytes
            }
            emit(source, bytes[start...])
        }
        var buffer = [UInt8](repeating: 0, count: 16 << 10)
        for (source, fd) in readEnds {
            var pending = partial[source] ?? []
            while true {
                let count = buffer.withUnsafeMutableBytes { read(fd, $0.baseAddress, $0.count) }
                if count <= 0 { break }
                pending.append(contentsOf: buffer[0..<count])
                // Keep only what may still be emitted, so a guest printing in a
                // loop costs the host a bounded amount of memory.
                var start = 0
                while let newline = pending[start...].firstIndex(of: 10) {
                    emitLine(source, pending[start..<newline])
                    start = newline + 1
                }
                while pending.count - start >= Self.maximumLineBytes {
                    emit(source, pending[start..<(start + Self.maximumLineBytes)])
                    start += Self.maximumLineBytes
                }
                pending.removeFirst(start)
            }
            if flush, !pending.isEmpty {
                emitLine(source, pending[...])
                pending.removeAll()
            }
            partial[source] = pending
        }
        if dropped > 0 {
            lines.append(GuestLogLine(.stderr, "… \(dropped) more lines not shown"))
        }
        return lines
    }
}
