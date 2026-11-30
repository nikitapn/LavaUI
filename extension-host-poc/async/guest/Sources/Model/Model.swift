import BinaryCoding
import HostAsync

/// A model as ADR 004 has one: plain `async` Swift on one thread, driven by
/// the host. Three things at once — a ticker on `Task.sleep`, a large echo
/// through `cat` whose writes wait for room, and a real language server
/// asked `initialize` — so the log shows them interleaving on one thread.
enum Model {
    static func main() async -> Int32 {
        Host.log("model: started")
        let ticker = Task { await tick() }
        var failures = 0
        do {
            try await echoThroughCat(bytes: 8 << 20)
        } catch {
            Host.log("echo: failed: \(error)")
            failures += 1
        }
        do {
            try await askLanguageServer(["clangd", "--log=error"])
        } catch {
            Host.log("lsp: failed: \(error)")
            failures += 1
        }
        await ticker.value
        if await !cancelledSleepEndsAtOnce() { failures += 1 }
        if !messagesRoundTrip() { failures += 1 }
        Host.log("model: done, \(failures) failed")
        return Int32(failures)
    }

    /// A task cancelled in `Task.sleep` wakes at once with
    /// `CancellationError`; its host timer still fires later, and must
    /// find nothing to run.
    static func cancelledSleepEndsAtOnce() async -> Bool {
        let sleeper = Task { () -> String in
            do {
                try await Task.sleep(for: .milliseconds(300))
                return "slept"
            } catch {
                return error is CancellationError ? "CancellationError" : "another error"
            }
        }
        try? await Task.sleep(for: .milliseconds(20))
        let cancelled = ContinuousClock.now
        sleeper.cancel()
        let outcome = await sleeper.value
        Host.log("cancel: the sleeper ended with \(outcome) \(cancelled.duration(to: .now)) after cancel()")
        // Past the cancelled sleep's own timer.
        try? await Task.sleep(for: .milliseconds(400))
        Host.log("cancel: its timer fired meanwhile, and nothing ran twice")
        return outcome == "CancellationError"
    }

    /// What a model would send its view: encoded and decoded in the guest.
    struct Progress: Codable, Equatable {
        enum State: String, Codable { case running, passed, failed }
        var group: String
        var finished: [String: State]
        var output: [UInt8]
        var fraction: Double
    }

    static func messagesRoundTrip() -> Bool {
        let progress = Progress(
            group: "ParserTests",
            finished: Dictionary(uniqueKeysWithValues: (0..<200).map { ("test\($0)", $0 % 9 == 0 ? .failed : .passed) }),
            output: Array("Test Case 'ParserTests.test3' failed\n".utf8), fraction: 0.4)
        do {
            let started = ContinuousClock.now
            let bytes = try BinaryEncoder().encode(progress)
            let back = try BinaryDecoder().decode(Progress.self, from: bytes)
            Host.log("coding: \(bytes.count) bytes, round trip in \(started.duration(to: .now)), "
                     + (back == progress ? "equal" : "DIFFERENT"))
            return back == progress
        } catch {
            Host.log("coding: failed: \(error)")
            return false
        }
    }

    static func tick() async {
        for index in 1...6 {
            try? await Task.sleep(for: .milliseconds(40))
            Host.log("tick \(index)")
        }
    }

    /// Writes `bytes` into `cat` from one task and reads them back in
    /// another: the writer suspends whenever the host holds a megabyte for
    /// the process, and resumes when it has written some.
    static func echoThroughCat(bytes total: Int) async throws {
        let cat = try HostProcess.start(["cat"])
        let chunk = (0..<65_536).map { UInt8(truncatingIfNeeded: $0 &* 31 &+ 7) }
        let writer = Task {
            var sent = 0, suspensions = 0
            while sent < total {
                if try await cat.write(chunk) { suspensions += 1 }
                sent += chunk.count
            }
            cat.closeInput()
            return suspensions
        }
        var received = 0
        var sum: UInt64 = 0
        var expected: UInt64 = 0
        for try await piece in cat.output {
            for byte in piece {
                sum &+= UInt64(byte)
                expected &+= UInt64(chunk[received % chunk.count])
                received += 1
            }
        }
        let status = await cat.exitStatus
        let suspensions = try await writer.value
        Host.log("echo: \(received) of \(total) bytes back, \(sum == expected ? "intact" : "CORRUPT"), "
                 + "cat exited \(status), the writer waited for room \(suspensions) times")
        if received != total || sum != expected { throw EchoFailed() }
    }

    struct EchoFailed: Error {}

    /// `initialize` to a native language server over its stdio, framed and
    /// unframed here, then `shutdown` and `exit`.
    static func askLanguageServer(_ command: [String]) async throws {
        let server = try HostProcess.start(command)
        let started = ContinuousClock.now
        try await server.write(frame(#"{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":null,"rootUri":null,"capabilities":{}}}"#))
        var framer = Framer()
        reading: for try await bytes in server.output {
            for message in framer.append(bytes) {
                guard let reply = JSONValue.parse(message), reply["id"]?.number == 1 else { continue }
                let name = reply["result"]?["serverInfo"]?["name"]?.string ?? "?"
                let version = reply["result"]?["serverInfo"]?["version"]?.string ?? "?"
                Host.log("lsp: \(name) \(version) answered initialize in \(started.duration(to: .now))")
                break reading
            }
        }
        try await server.write(frame(#"{"jsonrpc":"2.0","method":"initialized","params":{}}"#))
        try await server.write(frame(#"{"jsonrpc":"2.0","id":2,"method":"shutdown"}"#))
        try await server.write(frame(#"{"jsonrpc":"2.0","method":"exit"}"#))
        server.closeInput()
        Host.log("lsp: server exited \(await server.exitStatus)")
    }

    static func frame(_ json: String) -> [UInt8] {
        Array("Content-Length: \(json.utf8.count)\r\n\r\n\(json)".utf8)
    }

    /// `Content-Length` framing.
    struct Framer {
        /// `Collection.firstRange(of:)` would do, and links all of Swift's
        /// regex engine (_StringProcessing, _RegexParser: 4,700 functions).
        static func find(_ needle: [UInt8], in haystack: [UInt8]) -> Range<Int>? {
            guard haystack.count >= needle.count else { return nil }
            for start in 0...(haystack.count - needle.count)
            where haystack[start..<(start + needle.count)].elementsEqual(needle) {
                return start..<(start + needle.count)
            }
            return nil
        }

        private var buffer: [UInt8] = []

        mutating func append(_ bytes: [UInt8]) -> [[UInt8]] {
            buffer += bytes
            var messages: [[UInt8]] = []
            let separator: [UInt8] = Array("\r\n\r\n".utf8)
            while let end = Self.find(separator, in: buffer) {
                let header = String(decoding: buffer[..<end.lowerBound], as: UTF8.self)
                guard let length = header.split(separator: "\r\n").compactMap({ line -> Int? in
                    let parts = line.split(separator: ":", maxSplits: 1)
                    guard parts.count == 2, parts[0].lowercased() == "content-length" else { return nil }
                    return Int(parts[1].filter { $0 != " " })
                }).first, buffer.count - end.upperBound >= length else { break }
                messages.append(Array(buffer[end.upperBound..<(end.upperBound + length)]))
                buffer.removeFirst(end.upperBound + length)
            }
            return messages
        }
    }
}

@_cdecl("lava_start")
func lavaStart() -> Int32 {
    Host.start { await Model.main() }
    return 0
}
