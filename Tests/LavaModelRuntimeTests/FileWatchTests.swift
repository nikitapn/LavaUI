import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaExtensionProtocol
@testable import LavaModelRuntime
import WAT
import XCTest

/// A model's file watches report what a build does to its outputs — new
/// files, files replaced by a rename, files removed — in batches, and stay
/// inside the budget they were given.
final class FileWatchTests: XCTestCase {
    private var root: URL!
    private var real: String!

    override func setUpWithError() throws {
        root = FileManager.default.temporaryDirectory.appendingPathComponent("lava-watch-\(UInt64.random(in: 1...UInt64.max))")
        try FileManager.default.createDirectory(at: root.appendingPathComponent("out"), withIntermediateDirectories: true)
        real = WorkspaceScope(root: root.path).root
        try XCTSkipIf(InotifyHub.shared == nil, "no inotify here")
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: root)
    }

    /// Batches delivered to a watch, waited for one at a time.
    private final class Batches: @unchecked Sendable {
        private let lock = NSLock()
        private var batches: [[FileChange]] = []
        private var waiting: (Int, XCTestExpectation)?

        func deliver(_ batch: [FileChange]) {
            lock.withLock {
                batches.append(batch)
                if let (count, expectation) = waiting, batches.count >= count { expectation.fulfill(); waiting = nil }
            }
        }

        /// The next batch, or nil if none comes in `timeout`.
        func next(after seen: inout Int, in test: XCTestCase, timeout: Double = 3) -> [FileChange]? {
            let expectation = test.expectation(description: "batch \(seen + 1)")
            let ready: Bool = lock.withLock {
                if batches.count > seen { return true }
                waiting = (seen + 1, expectation)
                return false
            }
            if !ready { _ = XCTWaiter().wait(for: [expectation], timeout: timeout) }
            return lock.withLock {
                waiting = nil
                guard batches.count > seen else { return nil }
                seen += 1
                return batches[seen - 1]
            }
        }

        var count: Int { lock.withLock { batches.count } }
    }

    private func start(_ roots: [FileWatch.Root], recursive: Bool = false, globs: [String] = [],
                       budget: WatchBudget = WatchBudget(limit: 256), batches: Batches) throws -> FileWatch {
        try FileWatch.start(roots, recursive: recursive, globs: globs, latency: 0.05, budget: budget,
                            deliver: { batches.deliver($0) }).get()
    }

    private func write(_ text: String, _ path: String) throws {
        try text.write(toFile: real + "/" + path, atomically: false, encoding: .utf8)
    }

    func testAFolderReportsWhatMatchesAndFoldsABatch() throws {
        let batches = Batches()
        let watch = try start([.folder(real + "/out")], globs: ["*.json"], batches: batches)
        defer { watch.stop() }
        var seen = 0

        try write("[]", "out/compile_commands.json")
        try write("x", "out/build.ninja")
        XCTAssertEqual(batches.next(after: &seen, in: self),
                       [FileChange(path: real + "/out/compile_commands.json", kind: .created)],
                       "names the globs leave out are not reported")

        // As a build replaces an output: written beside it, renamed over it.
        try "[1]".write(toFile: real + "/out/compile_commands.json", atomically: true, encoding: .utf8)
        XCTAssertEqual(batches.next(after: &seen, in: self),
                       [FileChange(path: real + "/out/compile_commands.json", kind: .modified)],
                       "a rename over an existing file is a change to it, not a new file")

        try write("{}", "out/temp.json")
        try FileManager.default.removeItem(atPath: real + "/out/temp.json")
        try FileManager.default.removeItem(atPath: real + "/out/compile_commands.json")
        XCTAssertEqual(batches.next(after: &seen, in: self),
                       [FileChange(path: real + "/out/compile_commands.json", kind: .deleted)],
                       "a file made and removed within a batch is not reported")
    }

    func testAFileIsWatchedThroughItsFolderBeforeItExists() throws {
        let batches = Batches()
        let watch = try start([.file(folder: real + "/out", name: "project.json")], batches: batches)
        defer { watch.stop() }
        var seen = 0
        try write("a", "out/other.json")
        try write("{}", "out/project.json")
        XCTAssertEqual(batches.next(after: &seen, in: self), [FileChange(path: real + "/out/project.json", kind: .created)])
        try "{\"a\": 1}".write(toFile: real + "/out/project.json", atomically: true, encoding: .utf8)
        XCTAssertEqual(batches.next(after: &seen, in: self), [FileChange(path: real + "/out/project.json", kind: .modified)])
    }

    func testARecursiveWatchFollowsNewFoldersAndWhatWasWrittenBeforeItsWatch() throws {
        let batches = Batches()
        let budget = WatchBudget(limit: 256)
        let watch = try start([.folder(real + "/out")], recursive: true, budget: budget, batches: batches)
        defer { watch.stop() }
        var seen = 0
        // Made with a file in it before the watch can be added for it.
        try FileManager.default.createDirectory(atPath: real + "/out/obj/deep", withIntermediateDirectories: true)
        try write("o", "out/obj/deep/a.o")
        var changes = Set<FileChange>()
        while let batch = batches.next(after: &seen, in: self, timeout: 1) { changes.formUnion(batch) }
        XCTAssertTrue(changes.contains(FileChange(path: real + "/out/obj", kind: .created)))
        XCTAssertTrue(changes.contains(FileChange(path: real + "/out/obj/deep/a.o", kind: .created)), "\(changes)")
        XCTAssertEqual(watch.folderCount, 3)

        try write("o2", "out/obj/deep/b.o")
        XCTAssertEqual(batches.next(after: &seen, in: self), [FileChange(path: real + "/out/obj/deep/b.o", kind: .created)],
                       "and the new folders are watched from then on")
        watch.stop()
        XCTAssertEqual(budget.inUse, 0, "stopping gives its folders back")
    }

    func testABudgetRefusesARecursiveWatchWholeAndAWatchStoppedReportsNothing() throws {
        for index in 0..<5 {
            try FileManager.default.createDirectory(atPath: real + "/out/d\(index)", withIntermediateDirectories: true)
        }
        let budget = WatchBudget(limit: 4)
        let batches = Batches()
        XCTAssertEqual(FileWatch.start([.folder(real + "/out")], recursive: true, globs: [], latency: 0.05, budget: budget,
                                       deliver: { batches.deliver($0) }).failure, WorkspaceScope.Errno(ENOSPC))
        XCTAssertEqual(budget.inUse, 0, "nothing is left watched")

        let watch = try start([.folder(real + "/out")], budget: budget, batches: batches)
        XCTAssertEqual(budget.inUse, 1)
        watch.stop()
        try write("x", "out/late.txt")
        var seen = 0
        XCTAssertNil(batches.next(after: &seen, in: self, timeout: 0.3))
    }

    func testAModelWatchesThroughTheImportsAndGetsBatchesAsEvents() throws {
        // start: watch "out" for "*.json" with 50 ms batches, and "/etc",
        // which is outside; send both results as 4-byte numbers. Each
        // fileChanged event (13) is sent on as it came.
        let wat = #"""
        (module
          (import "lava_model_v1" "watch_start" (func $watch (param i32 i32 i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "out")
          (data (i32.const 120) "*.json")
          (data (i32.const 140) "/etc")
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start")
            (i32.store (i32.const 200) (call $watch (i32.const 100) (i32.const 3) (i32.const 0)
                                                   (i32.const 120) (i32.const 6) (i32.const 50)))
            (i32.store (i32.const 204) (call $watch (i32.const 140) (i32.const 4) (i32.const 0)
                                                   (i32.const 0) (i32.const 0) (i32.const 50)))
            (drop (call $send (i32.const 200) (i32.const 8))))
          (func (export "lava_event") (param $kind i32) (param $id i32) (param $value i64) (param $ptr i32) (param $len i32)
            (if (i32.eq (local.get $kind) (i32.const 13))
              (then (drop (call $send (local.get $ptr) (local.get $len))))))
        )
        """#
        let lock = NSLock()
        nonisolated(unsafe) var messages: [[UInt8]] = []
        let started = expectation(description: "handles")
        let changed = expectation(description: "a batch")
        let model = try ModelGuest(wasm: try wat2wasm(wat), workspaceRoot: root.path, onMessage: { bytes in
            let count = lock.withLock { messages.append(bytes); return messages.count }
            (count == 1 ? started : changed).fulfill()
        })
        defer { model.stop() }
        model.start()
        wait(for: [started], timeout: 5)
        let handles = lock.withLock { messages[0] }.withUnsafeBytes { ($0.load(as: Int32.self), $0.load(fromByteOffset: 4, as: Int32.self)) }
        XCTAssertGreaterThan(handles.0, 0)
        XCTAssertEqual(handles.1, -EPERM, "outside the workspace")
        XCTAssertEqual(model.watchedFolderCount, 1)

        try write("[]", "out/compile_commands.json")
        wait(for: [changed], timeout: 5)
        XCTAssertEqual(FileChange.decode(lock.withLock { messages[1] }),
                       [FileChange(path: real + "/out/compile_commands.json", kind: .created)])
        model.stop()
        let released = expectation(description: "released")
        DispatchQueue.global().asyncAfter(deadline: .now() + 0.2) { released.fulfill() }
        wait(for: [released], timeout: 1)
        XCTAssertEqual(model.watchedFolderCount, 0, "a stopped model's watches end with it")
    }

    func testChangeBatchesRoundTrip() {
        let batch = [FileChange(path: "/w/out/ü.json", kind: .created), FileChange(path: "/w", kind: .overflow)]
        XCTAssertEqual(FileChange.decode(FileChange.encode(batch)), batch)
        XCTAssertNil(FileChange.decode([9, 0, 0]), "an unknown kind")
        XCTAssertNil(FileChange.decode(Array(FileChange.encode(batch).dropLast())))
    }
}

private extension Result {
    var failure: Failure? {
        if case .failure(let error) = self { return error }
        return nil
    }
}
