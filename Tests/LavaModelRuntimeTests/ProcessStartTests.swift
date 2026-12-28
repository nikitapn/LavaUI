import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaModelRuntime
import WAT
import XCTest

/// A model starts a process in a folder of its workspace, with variables
/// set, removed, or none inherited at all, and is told why when it cannot.
final class ProcessStartTests: XCTestCase {
    private var root: URL!

    override func setUpWithError() throws {
        root = FileManager.default.temporaryDirectory.appendingPathComponent("lava-start-\(UInt64.random(in: 1...UInt64.max))")
        try FileManager.default.createDirectory(at: root.appendingPathComponent("sub"), withIntermediateDirectories: true)
        try "f".write(to: root.appendingPathComponent("f"), atomically: true, encoding: .utf8)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: root)
    }

    /// Text placed in the model's memory: a data segment and its length.
    private struct Segment {
        let offset: Int
        let bytes: [UInt8]
        var wat: String {
            let escaped = bytes.map { byte -> String in
                byte >= 0x20 && byte < 0x7F && byte != UInt8(ascii: "\"") && byte != UInt8(ascii: "\\")
                    ? String(UnicodeScalar(byte)) : "\\" + String(byte, radix: 16).leftPadded(2)
            }.joined()
            return #"(data (i32.const \#(offset)) "\#(escaped)")"#
        }
    }

    func testAProcessStartsInAFolderWithItsEnvironmentAndRefusalsSayWhy() throws {
        var next = 1024
        func segment(_ parts: [String]) -> Segment {
            let bytes = Array(parts.joined(separator: "\0").utf8)
            defer { next += bytes.count + 16 }
            return Segment(offset: next, bytes: bytes)
        }
        let shell = segment(["sh", "-c", "pwd; echo $FOO $KEEP; echo ${HOME-unset}"])
        let sub = segment(["sub"])
        let changes = segment(["FOO=bar", "HOME"])
        let env = segment(["env"])
        let only = segment(["PATH=/usr/bin:/bin", "X=1"])
        let yes = segment(["true"])
        let outside = segment(["/etc"])
        let missing = segment(["missing"])
        let file = segment(["f"])
        func start(_ argv: Segment, _ directory: Segment?, _ environment: Segment?, flags: Int, into slot: Int) -> String {
            """
            (i32.store (i32.const \(200 + slot * 4)) (call $start
              (i32.const \(argv.offset)) (i32.const \(argv.bytes.count))
              (i32.const \(directory?.offset ?? 0)) (i32.const \(directory?.bytes.count ?? 0))
              (i32.const \(environment?.offset ?? 0)) (i32.const \(environment?.bytes.count ?? 0))
              (i32.const \(flags))))
            """
        }
        // start: six starts, their results sent as 24 bytes; then each
        // process's output sent with its handle before it, and its exit as
        // the handle and -1.
        let wat = """
        (module
          (import "lava_model_v1" "process_start_ex" (func $start (param i32 i32 i32 i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "environment" (func $environment (param i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 2)
          \([shell, sub, changes, env, only, yes, outside, missing, file].map(\.wat).joined(separator: "\n  "))
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 8192))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            \(start(shell, sub, changes, flags: 0, into: 0))
            \(start(env, nil, only, flags: 1, into: 1))
            \(start(yes, outside, nil, flags: 0, into: 2))
            \(start(yes, missing, nil, flags: 0, into: 3))
            \(start(yes, file, nil, flags: 0, into: 4))
            \(start(Segment(offset: 0, bytes: []), nil, nil, flags: 0, into: 5))
            (drop (call $send (i32.const 200) (i32.const 24)))
            (drop (call $send (i32.const 300) (call $environment (i32.const 300) (i32.const 500)))))
          (func (export "lava_event") (param $kind i32) (param $id i32) (param $value i64) (param $ptr i32) (param $len i32)
            (if (i32.eq (local.get $kind) (i32.const 1))
              (then
                (i32.store (i32.const 8188) (local.get $id))
                (drop (call $send (i32.const 8188) (i32.add (local.get $len) (i32.const 4))))))
            (if (i32.eq (local.get $kind) (i32.const 3))
              (then
                (i32.store (i32.const 900) (local.get $id))
                (i32.store (i32.const 904) (i32.const -1))
                (drop (call $send (i32.const 900) (i32.const 8))))))
        )
        """
        let lock = NSLock()
        nonisolated(unsafe) var messages: [[UInt8]] = []
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: root.path,
                                   environment: ["PATH": "/usr/bin:/bin", "HOME": "/home/someone", "KEEP": "k"],
                                   onMessage: { bytes in lock.withLock { messages.append(bytes) } })
        defer { model.stop() }
        model.start()
        func int(_ bytes: [UInt8], _ at: Int) -> Int32 { bytes.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: at, as: Int32.self) } }
        let deadline = Date().addingTimeInterval(10)
        while Date() < deadline, lock.withLock({ messages.filter { $0.count == 8 && int($0, 4) == -1 }.count }) < 2 {
            usleep(10_000)
        }
        let seen = lock.withLock { messages }
        XCTAssertGreaterThanOrEqual(seen.count, 2)
        guard seen.count >= 2 else { return }
        let results = (0..<6).map { int(seen[0], $0 * 4) }
        XCTAssertGreaterThan(results[0], 0)
        XCTAssertGreaterThan(results[1], 0)
        XCTAssertEqual(Array(results[2...]), [-EPERM, -ENOENT, -ENOTDIR, -EINVAL])
        XCTAssertEqual(String(decoding: seen[1], as: UTF8.self), "HOME=/home/someone\0KEEP=k\0PATH=/usr/bin:/bin",
                       "what processes inherit, sorted")

        var output: [Int32: String] = [:]
        for message in seen.dropFirst(2) where !(message.count == 8 && int(message, 4) == -1) {
            output[int(message, 0), default: ""] += String(decoding: message.dropFirst(4), as: UTF8.self)
        }
        let real = WorkspaceScope(root: root.path).root
        XCTAssertEqual(output[results[0]], "\(real)/sub\nbar k\nunset\n", "in sub, FOO set, KEEP kept, HOME removed")
        XCTAssertEqual(output[results[1]].map { Set($0.split(separator: "\n")) }, ["PATH=/usr/bin:/bin", "X=1"],
                       "nothing inherited")
    }
}

private extension String {
    func leftPadded(_ width: Int) -> String { String(repeating: "0", count: max(0, width - count)) + self }
}
