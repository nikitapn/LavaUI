import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaExtensionProtocol
import LavaModelRuntime
import WAT
import XCTest

/// A model's files stay inside its workspace, links resolved, and its
/// requests to the editor carry paths it was allowed to see.
final class WorkspaceScopeTests: XCTestCase {
    private var root: URL!
    private var outside: URL!

    override func setUpWithError() throws {
        let base = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-scope-\(UInt64.random(in: 1...UInt64.max))")
        root = base.appendingPathComponent("work")
        outside = base.appendingPathComponent("elsewhere")
        try FileManager.default.createDirectory(at: root.appendingPathComponent("sub"), withIntermediateDirectories: true)
        try FileManager.default.createDirectory(at: outside, withIntermediateDirectories: true)
        try "inside".write(to: root.appendingPathComponent("a.txt"), atomically: true, encoding: .utf8)
        try "secret".write(to: outside.appendingPathComponent("secret.txt"), atomically: true, encoding: .utf8)
        try FileManager.default.createSymbolicLink(atPath: root.appendingPathComponent("escape").path,
                                                   withDestinationPath: outside.path)
        try FileManager.default.createSymbolicLink(atPath: root.appendingPathComponent("alias.txt").path,
                                                   withDestinationPath: "a.txt")
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: root.deletingLastPathComponent())
    }

    private var scope: WorkspaceScope { WorkspaceScope(root: root.path) }

    func testPathsInsideResolveAndPathsOutsideDoNot() {
        let real = scope.root
        XCTAssertEqual(scope.resolve("a.txt"), real + "/a.txt")
        XCTAssertEqual(scope.resolve(real + "/sub"), real + "/sub")
        XCTAssertEqual(scope.resolve("alias.txt"), real + "/a.txt", "a link inside stays inside")
        XCTAssertNil(scope.resolve("../elsewhere/secret.txt"))
        XCTAssertNil(scope.resolve(outside.path + "/secret.txt"))
        XCTAssertNil(scope.resolve("escape/secret.txt"), "a link that leaves is refused")
        XCTAssertNil(scope.resolve("missing.txt"))
        XCTAssertEqual(scope.resolve("new.txt", forWriting: true), real + "/new.txt")
        XCTAssertNil(scope.resolve("escape/new.txt", forWriting: true))
        XCTAssertNil(scope.resolve("..", forWriting: true))
    }

    func testReadWriteAndList() throws {
        XCTAssertEqual(try scope.read("a.txt").get(), Array("inside".utf8))
        XCTAssertEqual(scope.read("escape/secret.txt").failure, WorkspaceScope.Errno(EPERM))
        XCTAssertEqual(scope.read("nope.txt").failure, WorkspaceScope.Errno(ENOENT))
        XCTAssertEqual(scope.read("sub").failure, WorkspaceScope.Errno(EISDIR))

        chmod(root.appendingPathComponent("a.txt").path, 0o600)
        XCTAssertNoThrow(try scope.write("alias.txt", Array("changed".utf8)).get())
        XCTAssertEqual(try String(contentsOf: root.appendingPathComponent("a.txt"), encoding: .utf8), "changed")
        var info = stat()
        stat(root.appendingPathComponent("a.txt").path, &info)
        XCTAssertEqual(info.st_mode & 0o777, 0o600, "a replaced file keeps its permissions")
        XCTAssertEqual((try? FileManager.default.destinationOfSymbolicLink(
            atPath: root.appendingPathComponent("alias.txt").path)), "a.txt", "and a link stays a link")
        XCTAssertNotNil(scope.write("escape/x.txt", [1]).failure, "no writing through a link that leaves")
        XCTAssertFalse(FileManager.default.fileExists(atPath: outside.appendingPathComponent("x.txt").path))

        XCTAssertEqual(try scope.list(".").get(), ["a.txt", "alias.txt", "escape/", "sub/"])
        XCTAssertEqual(scope.list("escape").failure, WorkspaceScope.Errno(EPERM))
    }

    func testAModelReadsWritesAndListsThroughEvents() throws {
        // start: write "out.txt" = "hello"; written -> read it; read -> send
        // the bytes and list "."; listed -> send the listing. Any failure
        // sends "E".
        let wat = #"""
        (module
          (import "lava_model_v1" "file_read" (func $read (param i32 i32) (result i32)))
          (import "lava_model_v1" "file_write" (func $write (param i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "file_list" (func $list (param i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "out.txt")
          (data (i32.const 120) "hello")
          (data (i32.const 140) ".")
          (data (i32.const 160) "E")
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (drop (call $write (i32.const 100) (i32.const 7) (i32.const 120) (i32.const 5))))
          (func (export "lava_event") (param $kind i32) (param $id i32) (param $value i64) (param $ptr i32) (param $len i32)
            (if (i64.ne (local.get $value) (i64.const 0))
              (then (drop (call $send (i32.const 160) (i32.const 1))) (return)))
            (if (i32.eq (local.get $kind) (i32.const 9))
              (then (drop (call $read (i32.const 100) (i32.const 7)))))
            (if (i32.eq (local.get $kind) (i32.const 8))
              (then
                (drop (call $send (local.get $ptr) (local.get $len)))
                (drop (call $list (i32.const 140) (i32.const 1)))))
            (if (i32.eq (local.get $kind) (i32.const 10))
              (then (drop (call $send (local.get $ptr) (local.get $len))))))
        )
        """#
        let got = expectation(description: "content and listing")
        got.expectedFulfillmentCount = 2
        let lock = NSLock()
        nonisolated(unsafe) var messages: [String] = []
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: root.path, onMessage: { bytes in
            lock.withLock { messages.append(String(decoding: bytes, as: UTF8.self)) }
            got.fulfill()
        })
        defer { model.stop() }
        model.start()
        wait(for: [got], timeout: 5)
        XCTAssertEqual(lock.withLock { messages }, ["hello", "a.txt\0alias.txt\0escape/\0out.txt\0sub/"])
    }

    func testStatusRangedReadsAndListingWithStatus() throws {
        let status = try scope.status("alias.txt").get()
        XCTAssertEqual(status.kind, .file)
        XCTAssertEqual(status.size, 6)
        XCTAssertEqual(status, try scope.status("a.txt").get(), "a link inside reports its target")
        XCTAssertEqual(try scope.status("sub").get().kind, .directory)
        XCTAssertEqual(scope.status("escape/secret.txt").failure, WorkspaceScope.Errno(EPERM))
        XCTAssertEqual(scope.status("nope").failure, WorkspaceScope.Errno(ENOENT))

        XCTAssertEqual(try scope.read("a.txt", offset: 2, length: 3).get(), Array("sid".utf8))
        XCTAssertEqual(try scope.read("a.txt", offset: 4, length: 100).get(), Array("de".utf8), "short at the end")
        XCTAssertEqual(try scope.read("a.txt", offset: 6, length: 10).get(), [], "nothing past it")
        XCTAssertEqual(try scope.read("a.txt", offset: 0, length: 6, expecting: status).get(), Array("inside".utf8))
        XCTAssertEqual(scope.read("a.txt", offset: 0, length: 17 << 20).failure, WorkspaceScope.Errno(EINVAL))
        XCTAssertEqual(scope.read("sub", offset: 0, length: 1).failure, WorkspaceScope.Errno(EISDIR))
        XCTAssertEqual(scope.read("escape/secret.txt", offset: 0, length: 1).failure, WorkspaceScope.Errno(EPERM))

        // Replaced the way a build replaces its outputs: same size, renamed
        // over. The status a reader started with no longer matches.
        try "INSIDE".write(to: root.appendingPathComponent("a.txt"), atomically: true, encoding: .utf8)
        XCTAssertEqual(scope.read("a.txt", offset: 0, length: 6, expecting: status).failure,
                       WorkspaceScope.Errno(FileStatus.staleErrno))
        XCTAssertNotEqual(try scope.status("a.txt").get().identity, status.identity)

        let entries = try scope.listWithStatus(".").get()
        XCTAssertEqual(entries.map(\.name), ["a.txt", "alias.txt", "escape", "sub"])
        XCTAssertEqual(entries.map(\.status.kind), [.file, .file, .other, .directory])
        XCTAssertEqual(entries[2].status, FileStatus(kind: .other, size: 0, modified: 0, identity: 0),
                       "nothing about a place outside")
    }

    func testAFileLargerThanOneReadIsReadInPieces() throws {
        // A pattern that does not repeat on a piece boundary, so a piece in
        // the wrong place would not compare equal.
        let pattern = (0..<65_521).map { UInt8(truncatingIfNeeded: $0 &* 31) }
        var big: [UInt8] = []
        while big.count < WorkspaceScope.maximumFileBytes + 1000 { big += pattern }
        try Data(big).write(to: root.appendingPathComponent("big.bin"))
        XCTAssertEqual(scope.read("big.bin").failure, WorkspaceScope.Errno(EFBIG), "a whole read still has its limit")
        let status = try scope.status("big.bin").get()
        var pieces: [UInt8] = []
        while pieces.count < big.count {
            let piece = try scope.read("big.bin", offset: UInt64(pieces.count), length: 5 << 20, expecting: status).get()
            XCTAssertFalse(piece.isEmpty)
            pieces += piece
        }
        XCTAssertTrue(pieces == big)
    }

    func testStatusAndListingEncodingsRoundTrip() {
        let status = FileStatus(kind: .directory, size: 1 << 40 | 7, modified: 1_733_000_000_123_456_789, identity: .max)
        XCTAssertEqual(status.encoded.count, FileStatus.encodedSize)
        XCTAssertEqual(FileStatus(encoded: status.encoded), status)
        XCTAssertNil(FileStatus(encoded: status.encoded.dropLast()))
        XCTAssertNil(FileStatus(encoded: [9] + status.encoded.dropFirst()), "an unknown kind")

        let entries = [FileListEntry(name: "out.debug", status: status),
                       FileListEntry(name: "ü.json", status: FileStatus(kind: .file, size: 3, modified: 1, identity: 2))]
        XCTAssertEqual(FileListEntry.decode(FileListEntry.encode(entries)), entries)
        XCTAssertEqual(FileListEntry.decode([]), [])
        XCTAssertNil(FileListEntry.decode(Array(FileListEntry.encode(entries).dropLast())))
    }

    func testAModelStatsReadsRangesAndListsWithStatusThroughEvents() throws {
        // start: stat "a.txt"; status (12) -> send it, then read 3 bytes at 2
        // expecting that status; read (8), first -> send the bytes, then read
        // expecting a status the file does not have; read, second -> send "S"
        // if that failed as stale, then list "." with status; listed (10) ->
        // send it. Any other failure sends "E".
        let wat = #"""
        (module
          (import "lava_model_v1" "file_stat" (func $stat (param i32 i32) (result i32)))
          (import "lava_model_v1" "file_read_range" (func $range (param i32 i32 i64 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "file_list_status" (func $list (param i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "a.txt")
          (data (i32.const 140) ".")
          (data (i32.const 160) "E")
          (data (i32.const 170) "S")
          (data (i32.const 200) "\00\01\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00\00")
          (global $reads (mut i32) (i32.const 0))
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (drop (call $stat (i32.const 100) (i32.const 5))))
          (func (export "lava_event") (param $kind i32) (param $id i32) (param $value i64) (param $ptr i32) (param $len i32)
            (if (i32.eq (local.get $kind) (i32.const 8))
              (then
                (global.set $reads (i32.add (global.get $reads) (i32.const 1)))
                (if (i32.eq (global.get $reads) (i32.const 2))
                  (then
                    (if (i64.eq (local.get $value) (i64.const -116))
                      (then (drop (call $send (i32.const 170) (i32.const 1))))
                      (else (drop (call $send (i32.const 160) (i32.const 1)))))
                    (drop (call $list (i32.const 140) (i32.const 1)))
                    (return)))))
            (if (i64.ne (local.get $value) (i64.const 0))
              (then (drop (call $send (i32.const 160) (i32.const 1))) (return)))
            (if (i32.eq (local.get $kind) (i32.const 12))
              (then
                (drop (call $send (local.get $ptr) (local.get $len)))
                (drop (call $range (i32.const 100) (i32.const 5) (i64.const 2) (i32.const 3)
                                   (local.get $ptr) (local.get $len)))))
            (if (i32.eq (local.get $kind) (i32.const 8))
              (then
                (drop (call $send (local.get $ptr) (local.get $len)))
                (drop (call $range (i32.const 100) (i32.const 5) (i64.const 0) (i32.const 3)
                                   (i32.const 200) (i32.const 25)))))
            (if (i32.eq (local.get $kind) (i32.const 10))
              (then (drop (call $send (local.get $ptr) (local.get $len))))))
        )
        """#
        let got = expectation(description: "status, bytes, stale, listing")
        got.expectedFulfillmentCount = 4
        let lock = NSLock()
        nonisolated(unsafe) var messages: [[UInt8]] = []
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: root.path, onMessage: { bytes in
            lock.withLock { messages.append(bytes) }
            got.fulfill()
        })
        defer { model.stop() }
        model.start()
        wait(for: [got], timeout: 5)
        let seen = lock.withLock { messages }
        XCTAssertEqual(seen.count, 4)
        guard seen.count == 4 else { return }
        XCTAssertEqual(FileStatus(encoded: seen[0]), try scope.status("a.txt").get())
        XCTAssertEqual(seen[1], Array("sid".utf8))
        XCTAssertEqual(seen[2], Array("S".utf8))
        XCTAssertEqual(FileListEntry.decode(seen[3]), try scope.listWithStatus(".").get())
    }

    func testAModelsEditorActionsAreCheckedAndRateLimited() throws {
        // start: open "a.txt" at 3:4, open "escape/secret.txt", ask for a
        // notice, then open "a.txt" 20 more times; sends the count accepted.
        let wat = #"""
        (module
          (import "lava_model_v1" "open_file" (func $open (param i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "show_notice" (func $notice (param i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "a.txt")
          (data (i32.const 120) "escape/secret.txt")
          (data (i32.const 160) "tests passed")
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (local $accepted i32) (local $i i32)
            (if (i32.eqz (call $open (i32.const 100) (i32.const 5) (i32.const 3) (i32.const 4)))
              (then (local.set $accepted (i32.add (local.get $accepted) (i32.const 1)))))
            (if (i32.eqz (call $open (i32.const 120) (i32.const 17) (i32.const 1) (i32.const 1)))
              (then (local.set $accepted (i32.add (local.get $accepted) (i32.const 100)))))
            (if (i32.eqz (call $notice (i32.const 160) (i32.const 12)))
              (then (local.set $accepted (i32.add (local.get $accepted) (i32.const 1)))))
            (block $done (loop $more
              (br_if $done (i32.ge_u (local.get $i) (i32.const 20)))
              (if (i32.eqz (call $open (i32.const 100) (i32.const 5) (i32.const 0) (i32.const 0)))
                (then (local.set $accepted (i32.add (local.get $accepted) (i32.const 1)))))
              (local.set $i (i32.add (local.get $i) (i32.const 1)))
              (br $more)))
            (i32.store (i32.const 0) (local.get $accepted))
            (drop (call $send (i32.const 0) (i32.const 4))))
          (func (export "lava_event") (param i32 i32 i64 i32 i32))
        )
        """#
        let got = expectation(description: "count")
        let lock = NSLock()
        nonisolated(unsafe) var actions: [ModelEditorAction] = []
        nonisolated(unsafe) var accepted: UInt32 = 0
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: root.path, onMessage: { bytes in
            accepted = bytes.withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }
            got.fulfill()
        }, onEditorAction: { action in lock.withLock { actions.append(action) } })
        defer { model.stop() }
        model.start()
        wait(for: [got], timeout: 5)
        // The burst is ten: the first open, the notice, and eight more; the
        // file outside never counted.
        XCTAssertEqual(accepted, 10)
        let seen = lock.withLock { actions }
        XCTAssertEqual(seen.first, .openFile(path: scope.root + "/a.txt", line: 3, column: 4))
        XCTAssertEqual(seen[1], .notice("tests passed"))
        XCTAssertEqual(seen.count, 10)
    }
}

private extension Result {
    var failure: Failure? {
        if case .failure(let error) = self { return error }
        return nil
    }
}
