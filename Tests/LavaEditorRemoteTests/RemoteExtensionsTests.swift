import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaBinaryCoding
import LavaEditorHostAPI
import LavaModelRuntime
@testable import LavaEditorRemote
import NPRPC
import WAT
import XCTest

/// Paired `model.wasm` extensions running on `EditorHostServer` over
/// `RemoteWorkspaceExtensions` — module upload/caching by SHA-256, message
/// round-trips, workspace root delivery, and surviving dropped connections
/// across the host's grace period with `onReset` snapshot replay.
final class RemoteExtensionsTests: XCTestCase {
    nonisolated(unsafe) static var server: EditorHostServer?
    nonisolated(unsafe) static var extensionTable: HostExtensionTable?
    nonisolated(unsafe) static var proxy: CuttableProxy?
    nonisolated(unsafe) static var host: EditorHost?

    override class func setUp() {
        super.setUp()
        let fixture = HostTestFixture.shared
        do {
            extensionTable = fixture.extensionTable
            server = fixture.server
            proxy = try CuttableProxy(to: fixture.tcpPort)
            var viaProxy = server!.reference.data
            viaProxy.urls = "tcp://127.0.0.1:\(proxy!.port);"
            host = NPRPCObject.fromObjectId(viaProxy).flatMap { narrow($0, to: EditorHost.self) }
        } catch {
            fatalError("RemoteExtensionsTests setUp failed: \(error)")
        }
    }

    override class func tearDown() {
        host = nil
        proxy?.close()
        server = nil
        extensionTable = nil
        super.tearDown()
    }

    private func open(_ name: String = #function) throws -> (RemoteWorkspace, URL) {
        let root = HostTestFixture.shared.scratch
            .appendingPathComponent("extensions-" + name.filter { $0.isLetter || $0.isNumber })
        try? FileManager.default.removeItem(at: root)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        let resolved = root.realPath
        let host = Self.host!
        let workspace = try waitFor {
            try await RemoteWorkspace.open(host, root: resolved.path, machine: "laptop", takeOver: true)
        }
        return (workspace, resolved)
    }

    /// A tiny stateful `model.wasm` written in WAT:
    /// - Keeps a `counter` global (starts at 0).
    /// - On `channelReset` (kind == 7): sends `"reset:<counter>:<workspaceRoot>"`
    ///   (actually sends counter byte + workspaceRoot so we can verify both
    ///   preserved state across reconnect AND the remote workspace root!).
    /// - On `channelMessage` (kind == 6): increments `counter` and echoes the
    ///   message back over `channel_send`.
    private func makeStatefulEchoModelWasm() throws -> URL {
        let wat = """
        (module
          (import "lava_model_v1" "workspace_root" (func $ws_root (param i32 i32) (result i32)))
          (import "lava_model_v1" "channel_send" (func $send (param i32 i32) (result i32)))
          (memory (export "memory") 2)
          (global $heap (mut i32) (i32.const 4096))
          (global $counter (mut i32) (i32.const 0))

          (func (export "lava_start"))

          (func (export "lava_alloc") (param $n i32) (result i32)
            (local $p i32)
            (local.set $p (global.get $heap))
            (global.set $heap (i32.add (local.get $p) (local.get $n)))
            (local.get $p))

          (func (export "lava_free") (param i32 i32))

          (func (export "lava_event") (param $kind i32) (param $handle i32) (param $value i64) (param $ptr i32) (param $len i32)
            (local $n i32)
            ;; kind == 7: channelReset -> write [0x52 ('R'), 0x30 + counter, ':'] + workspace_root into 0..
            (if (i32.eq (local.get $kind) (i32.const 7))
              (then
                (i32.store8 (i32.const 0) (i32.const 82))
                (i32.store8 (i32.const 1) (i32.add (i32.const 48) (global.get $counter)))
                (i32.store8 (i32.const 2) (i32.const 58))
                (local.set $n (call $ws_root (i32.const 3) (i32.const 1024)))
                (drop (call $send (i32.const 0) (i32.add (i32.const 3) (local.get $n))))))
            ;; kind == 6: channelMessage -> increment counter and echo bytes
            (if (i32.eq (local.get $kind) (i32.const 6))
              (then
                (global.set $counter (i32.add (global.get $counter) (i32.const 1)))
                (drop (call $send (local.get $ptr) (local.get $len)))))))
        """
        let wasm = try wat2wasm(wat)
        let url = HostTestFixture.shared.scratch.appendingPathComponent("stateful-echo-\(UInt64.random(in: 1...UInt64.max)).wasm")
        try Data(wasm).write(to: url)
        return url
    }

    func testSHA256MatchesNISTVectors() {
        XCTAssertEqual(
            ModuleSHA256.hex([]),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        )
        XCTAssertEqual(
            ModuleSHA256.hex(Array("abc".utf8)),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        )
        XCTAssertEqual(
            ModuleSHA256.hex(Array("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq".utf8)),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
        )
    }

    func testAModelsOutputOnTheHostReachesTheEditor() throws {
        // On each reset (a view attached): "on host" to stdout, "warned" to
        // stderr, "noted" through lava_model_log.
        let wat = #"""
        (module
          (import "wasi_snapshot_preview1" "fd_write" (func $write (param i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "log" (func $log (param i32 i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "on host\0a")
          (data (i32.const 120) "warned\0a")
          (data (i32.const 140) "noted")
          (func $print (param $fd i32) (param $at i32) (param $n i32)
            (i32.store (i32.const 0) (local.get $at))
            (i32.store (i32.const 4) (local.get $n))
            (drop (call $write (local.get $fd) (i32.const 0) (i32.const 1) (i32.const 8))))
          (func (export "lava_start"))
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 2048))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_event") (param $kind i32) (param i32 i64 i32 i32)
            (if (i32.eq (local.get $kind) (i32.const 7))
              (then
                (call $print (i32.const 1) (i32.const 100) (i32.const 8))
                (call $print (i32.const 2) (i32.const 120) (i32.const 7))
                (call $log (i32.const 140) (i32.const 5)))))
        )
        """#
        let modelURL = HostTestFixture.shared.scratch
            .appendingPathComponent("logger-\(UInt64.random(in: 1...UInt64.max)).wasm")
        try Data(try wat2wasm(wat)).write(to: modelURL)
        let (workspace, root) = try open()
        let lock = NSLock()
        nonisolated(unsafe) var lines: [String] = []
        let channel = workspace.extensions.openModel(
            extensionID: "test.logger", instanceKey: "tab:1", modelURL: modelURL, workspaceRoot: root.path,
            onMessage: { _ in }, onReset: {}, onError: { XCTFail("model failed: \($0)") },
            onLog: { line in lock.withLock { lines.append("\(line.source):\(line.text)") } })
        defer { channel.close() }
        let deadline = Date().addingTimeInterval(10)
        while lock.withLock({ lines.count }) < 3, Date() < deadline { Thread.sleep(forTimeInterval: 0.05) }
        XCTAssertEqual(Set(lock.withLock { lines }), ["stdout:on host", "stderr:warned", "log:noted"])
    }

    func testAModelsEditorActionsOnTheHostReachTheEditor() throws {
        // On each reset: open "f.txt" at 2:5, then a notice, then configure
        // clangd with an overlay.
        let wat = #"""
        (module
          (import "lava_model_v1" "open_file" (func $open (param i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "show_notice" (func $notice (param i32 i32) (result i32)))
          (import "lava_model_v1" "configure_server" (func $configure (param i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "settings_set" (func $set (param i32 i32 i32 i32 i32) (result i32)))
          (import "lava_model_v1" "prompt" (func $prompt (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 100) "f.txt")
          (data (i32.const 120) "2 failed")
          (data (i32.const 140) "clangd")
          (data (i32.const 160) "{\22arguments\22:[\22--x\22]}")
          (data (i32.const 200) "config")
          (data (i32.const 220) "\22debug\22")
          (func (export "lava_start"))
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 2048))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_event") (param $kind i32) (param i32 i64 i32 i32)
            (if (i32.eq (local.get $kind) (i32.const 7))
              (then
                (drop (call $open (i32.const 100) (i32.const 5) (i32.const 2) (i32.const 5)))
                (drop (call $notice (i32.const 120) (i32.const 8)))
                (drop (call $configure (i32.const 140) (i32.const 6) (i32.const 160) (i32.const 21)))
                (drop (call $set (i32.const 200) (i32.const 6) (i32.const 220) (i32.const 7) (i32.const 1)))
                (drop (call $prompt (i32.const 200) (i32.const 6))))))
        )
        """#
        let modelURL = HostTestFixture.shared.scratch
            .appendingPathComponent("actions-\(UInt64.random(in: 1...UInt64.max)).wasm")
        try Data(try wat2wasm(wat)).write(to: modelURL)
        let (workspace, root) = try open()
        try "one\ntwo\n".write(to: root.appendingPathComponent("f.txt"), atomically: true, encoding: .utf8)
        let lock = NSLock()
        nonisolated(unsafe) var actions: [ModelEditorAction] = []
        let channel = workspace.extensions.openModel(
            extensionID: "test.actions", instanceKey: "tab:1", modelURL: modelURL, workspaceRoot: root.path,
            onMessage: { _ in }, onReset: {}, onError: { XCTFail("model failed: \($0)") },
            onEditorAction: { action in lock.withLock { actions.append(action) } })
        defer { channel.close() }
        let deadline = Date().addingTimeInterval(10)
        while lock.withLock({ actions.count }) < 5, Date() < deadline { Thread.sleep(forTimeInterval: 0.05) }
        XCTAssertEqual(lock.withLock { actions }, [
            .openFile(path: root.path + "/f.txt", line: 2, column: 5), .notice("2 failed"),
            .configureServer(server: "clangd", overlay: Array(#"{"arguments":["--x"]}"#.utf8)),
            .setSetting(key: "config", value: Array(#""debug""#.utf8), user: true),
            .prompt(Array("config".utf8)),
        ])
    }

    func testInvocationsRoundTripOverTheHost() throws {
        // Answers every invocation with the bytes it was sent.
        let wat = #"""
        (module
          (import "lava_model_v1" "invocation_reply" (func $reply (param i32 i32 i32) (result i32)))
          (memory (export "memory") 160)
          (func (export "lava_alloc") (param i32) (result i32) (i32.const 4096))
          (func (export "lava_free") (param i32 i32))
          (func (export "lava_start"))
          (func (export "lava_event") (param $kind i32) (param $id i32) (param i64) (param $ptr i32) (param $len i32)
            (if (i32.eq (local.get $kind) (i32.const 11))
              (then (drop (call $reply (local.get $id) (local.get $ptr) (local.get $len))))))
        )
        """#
        let modelURL = HostTestFixture.shared.scratch
            .appendingPathComponent("invoke-\(UInt64.random(in: 1...UInt64.max)).wasm")
        try Data(try wat2wasm(wat)).write(to: modelURL)
        let (workspace, root) = try open()
        let lock = NSLock()
        nonisolated(unsafe) var replies: [Int32: [UInt8]] = [:]
        let channel = workspace.extensions.openModel(
            extensionID: "test.invoke", instanceKey: "commands", modelURL: modelURL, workspaceRoot: root.path,
            onMessage: { _ in }, onReset: {}, onError: { XCTFail("model failed: \($0)") },
            onReply: { id, bytes in lock.withLock { replies[id] = bytes } })
        defer { channel.close() }

        // Refused until the channel attaches; a caller retries.
        let big = [UInt8](repeating: 7, count: 9 << 20)  // past the message budget: invocations are not held to it
        let deadline = Date().addingTimeInterval(10)
        while channel.invoke(5, Array("ping".utf8)) != 0, Date() < deadline { Thread.sleep(forTimeInterval: 0.02) }
        XCTAssertEqual(channel.invoke(6, big), 0)
        XCTAssertEqual(channel.invoke(7, [UInt8](repeating: 0, count: 21 << 20)), 0, "sent; the host refuses it")
        while lock.withLock({ replies.count }) < 3, Date() < deadline { Thread.sleep(forTimeInterval: 0.05) }
        lock.withLock {
            XCTAssertEqual(replies[5], Array("ping".utf8))
            XCTAssertEqual(replies[6]?.count, big.count)
            XCTAssertEqual(replies[7], [], "a refused invocation is answered empty at once")
        }
    }

    func testUploadOpenAndMessageRoundTripOverHost() throws {
        let (workspace, root) = try open()
        let modelURL = try makeStatefulEchoModelWasm()
        let events = ChannelCollector()

        let channel = workspace.extensions.openModel(
            extensionID: "test.echo",
            instanceKey: "tab:1",
            modelURL: modelURL,
            workspaceRoot: root.path,
            onMessage: { events.addMessage(String(decoding: $0, as: UTF8.self)) },
            onReset: { events.addReset() },
            onError: { events.addError($0) }
        )
        defer { channel.close() }

        XCTAssertTrue(events.wait(resets: 1, messages: 1), "state=\(events.summary)")
        XCTAssertEqual(events.messages.first, "R0:\(root.path)")
        XCTAssertEqual(Self.extensionTable?.count, 1)

        // Send two messages and check echoes.
        XCTAssertEqual(channel.send(Array("hello".utf8)), 0)
        XCTAssertEqual(channel.send(Array("remote".utf8)), 0)
        XCTAssertTrue(events.wait(resets: 1, messages: 3), "state=\(events.summary)")
        XCTAssertEqual(Array(events.messages.dropFirst()), ["hello", "remote"])

        // Request an explicit reset (simulates view restart on font zoom):
        // model keeps counter == 2 and sends R2:<root>.
        channel.reset()
        XCTAssertTrue(events.wait(resets: 1, messages: 4), "state=\(events.summary)")
        XCTAssertEqual(events.messages.last, "R2:\(root.path)")
        XCTAssertTrue(events.errors.isEmpty, "unexpected errors: \(events.errors)")

        // Close and confirm host cleans up the model instance.
        channel.close()
        let deadline = Date().addingTimeInterval(5)
        while (Self.extensionTable?.count ?? 0) != 0 && Date() < deadline {
            Thread.sleep(forTimeInterval: 0.05)
        }
        XCTAssertEqual(Self.extensionTable?.count, 0)
    }

    func testModelOutlivesDroppedConnectionAndResetsOnReattach() throws {
        let (workspace, root) = try open()
        let modelURL = try makeStatefulEchoModelWasm()
        let events = ChannelCollector()

        let channel = workspace.extensions.openModel(
            extensionID: "test.reconnect",
            instanceKey: "tab:2",
            modelURL: modelURL,
            workspaceRoot: root.path,
            onMessage: { events.addMessage(String(decoding: $0, as: UTF8.self)) },
            onReset: { events.addReset() },
            onError: { events.addError($0) }
        )
        defer { channel.close() }

        XCTAssertTrue(events.wait(resets: 1, messages: 1), "initial attach: \(events.summary)")
        XCTAssertEqual(events.messages.first, "R0:\(root.path)")

        XCTAssertEqual(channel.send(Array("before-drop".utf8)), 0)
        XCTAssertTrue(events.wait(resets: 1, messages: 2), "before drop: \(events.summary)")
        XCTAssertEqual(events.messages[1], "before-drop")

        // Cut the TCP connection! The model stays alive on the host (grace = 2s),
        // RemoteConnection reconnects, reattaches to the same ModelGuest, and
        // delivers a second reset + fresh snapshot carrying counter == 1.
        Self.proxy?.cut()

        XCTAssertTrue(events.wait(resets: 2, messages: 3, timeout: 10), "after reconnect: \(events.summary)")
        XCTAssertEqual(events.messages[2], "R1:\(root.path)")
        XCTAssertTrue(events.errors.isEmpty, "unexpected errors: \(events.errors)")

        // Channel works normally after reconnect.
        XCTAssertEqual(channel.send(Array("after-drop".utf8)), 0)
        XCTAssertTrue(events.wait(resets: 2, messages: 4, timeout: 5), "after send: \(events.summary)")
        XCTAssertEqual(events.messages[3], "after-drop")
    }

    /// End-to-end test of the real compiled `Examples/SwiftTestRunner/model.wasm`
    /// running on `EditorHostServer`: discovers tests in a real temporary SwiftPM
    /// package via `swift test list`, runs them via `swift test`, streams live
    /// pass/fail snapshots, survives a dropped TCP connection, and replays the
    /// final snapshot on reconnect.
    func testRealSwiftTestRunnerModelRunsOverRemoteHost() throws {
        let repoRoot = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
        let modelURL = repoRoot.appendingPathComponent("Examples/SwiftTestRunner/model.wasm")
        guard FileManager.default.fileExists(atPath: modelURL.path) else {
            throw XCTSkip("Run Examples/SwiftTestRunner/build.sh to build model.wasm")
        }

        let (workspace, root) = try open()
        // Create a tiny SwiftPM package inside the remote workspace root.
        let testsDir = root.appendingPathComponent("Tests/SampleTests")
        try FileManager.default.createDirectory(at: testsDir, withIntermediateDirectories: true)
        try """
        // swift-tools-version: 6.0
        import PackageDescription
        let package = Package(
            name: "SamplePkg",
            targets: [
                .testTarget(name: "SampleTests"),
            ]
        )
        """.write(to: root.appendingPathComponent("Package.swift"), atomically: true, encoding: .utf8)
        try """
        import XCTest
        final class SampleTests: XCTestCase {
            func testPasses() { XCTAssertEqual(2 + 2, 4) }
            func testFails() { XCTAssertEqual(2 + 2, 5, "math mismatch") }
        }
        """.write(to: testsDir.appendingPathComponent("SampleTests.swift"), atomically: true, encoding: .utf8)

        let collector = SnapshotCollector()
        let channel = workspace.extensions.openModel(
            extensionID: "examples.swift-test-runner",
            instanceKey: "runner:1",
            modelURL: modelURL,
            workspaceRoot: root.path,
            onMessage: { bytes in
                if let msg = try? BinaryDecoder().decode(WireModelToView.self, from: bytes) {
                    collector.apply(msg)
                }
            },
            onReset: { collector.recordReset() },
            onError: { collector.recordError($0) }
        )
        defer { channel.close() }

        // 1. Model auto-discovers both tests on initial reset.
        let discovered = collector.wait(timeout: 60) { _, _, snap in
            !snap.busy && snap.tests.count == 2
        }
        let initial = try XCTUnwrap(discovered, "discovery failed; state=\(collector.summary)")
        XCTAssertEqual(initial.workspaceRoot, root.path)
        XCTAssertEqual(Set(initial.tests.map(\.name)), ["testPasses", "testFails"])
        XCTAssertTrue(initial.error.isEmpty, initial.error)

        // 2. Run all tests via BinaryCoding ViewToModel.runAll(filter: "").
        let runCmd = try BinaryEncoder().encode(WireViewToModel.runAll(filter: ""))
        XCTAssertEqual(channel.send(runCmd), 0)

        let finished = collector.wait(timeout: 60) { _, _, snap in
            !snap.busy
                && snap.tests.first(where: { $0.name == "testPasses" })?.status == 2
                && snap.tests.first(where: { $0.name == "testFails" })?.status == 3
        }
        let ran = try XCTUnwrap(finished, "run failed; state=\(collector.summary)")
        let failedEntry = try XCTUnwrap(ran.tests.first(where: { $0.name == "testFails" }))
        XCTAssertFalse(failedEntry.output.isEmpty, "expected XCTAssert failure detail in output")

        // 3. Cut the TCP connection — remote model stays alive and replays the
        //    finished snapshot on reconnect!
        let resetsBefore = collector.resets
        let countBefore = collector.snapshotCount
        Self.proxy?.cut()

        let replayed = collector.wait(timeout: 15) { resets, count, snap in
            resets > resetsBefore
                && count > countBefore
                && snap.tests.first(where: { $0.name == "testPasses" })?.status == 2
                && snap.tests.first(where: { $0.name == "testFails" })?.status == 3
        }
        XCTAssertNotNil(replayed, "replayed snapshot after drop missing; state=\(collector.summary)")
        XCTAssertTrue(collector.errors.isEmpty, "unexpected errors: \(collector.errors)")
    }
}

private struct WireTestEntry: Codable, Sendable {
    var id: String
    var suite: String
    var name: String
    var status: UInt8
    var duration: String
    var output: String
}

/// What the view would show: the last snapshot with every later status and
/// test change applied, as the view's own store does.
private struct WireRunnerState: Sendable {
    var workspaceRoot: String
    var phase: String
    var busy: Bool
    var tests: [WireTestEntry]
    var logTail: String
    var error: String
    var generation: Int
}

// SwiftTestProtocol's wire types, by field name.
private struct WireRunnerStatus: Codable, Sendable {
    var workspaceRoot: String
    var phase: String
    var busy: Bool
    var logTail: String
    var error: String
}

private struct WireRunnerSnapshot: Codable, Sendable {
    var status: WireRunnerStatus
    var tests: [WireTestEntry]
    var generation: Int
}

private struct WireTestUpdate: Codable, Sendable {
    var index: Int
    var status: UInt8
    var duration: String
    var output: String
}

private enum WireViewToModel: Codable, Sendable {
    case discover
    case runAll(filter: String)
    case runOne(id: String)
    case cancel
}

private enum WireModelToView: Codable, Sendable {
    case snapshot(WireRunnerSnapshot)
    case status(WireRunnerStatus)
    case tests(generation: Int, updates: [WireTestUpdate])
}

private final class SnapshotCollector: @unchecked Sendable {
    private let condition = NSCondition()
    private var _resets = 0
    /// The state after each message.
    private var _snapshots: [WireRunnerState] = []
    private var _errors: [String] = []

    var resets: Int { condition.withLock { _resets } }
    var snapshotCount: Int { condition.withLock { _snapshots.count } }
    var errors: [String] { condition.withLock { _errors } }
    var summary: String {
        condition.withLock {
            let last = _snapshots.last.map { "phase=\($0.phase) busy=\($0.busy) tests=\($0.tests.map { "\($0.name):\($0.status)" }) err=\($0.error)" } ?? "none"
            return "resets=\(_resets) count=\(_snapshots.count) last=[\(last)] errors=\(_errors)"
        }
    }

    func recordReset() {
        condition.withLock {
            _resets += 1
            condition.broadcast()
        }
    }

    func apply(_ message: WireModelToView) {
        condition.withLock {
            var state = _snapshots.last
            switch message {
            case .snapshot(let snap):
                state = WireRunnerState(workspaceRoot: snap.status.workspaceRoot, phase: snap.status.phase,
                                        busy: snap.status.busy, tests: snap.tests, logTail: snap.status.logTail,
                                        error: snap.status.error, generation: snap.generation)
            case .status(let status):
                state?.workspaceRoot = status.workspaceRoot
                state?.phase = status.phase
                state?.busy = status.busy
                state?.logTail = status.logTail
                state?.error = status.error
            case .tests(let generation, let updates):
                guard state?.generation == generation else { return }
                for update in updates where state?.tests.indices.contains(update.index) == true {
                    state?.tests[update.index].status = update.status
                    state?.tests[update.index].duration = update.duration
                    state?.tests[update.index].output = update.output
                }
            }
            guard let state else { return }
            _snapshots.append(state)
            condition.broadcast()
        }
    }

    func recordError(_ error: String) {
        condition.withLock {
            _errors.append(error)
            condition.broadcast()
        }
    }

    func wait(timeout: TimeInterval, matching predicate: (Int, Int, WireRunnerState) -> Bool) -> WireRunnerState? {
        let deadline = Date().addingTimeInterval(timeout)
        condition.lock()
        defer { condition.unlock() }
        while true {
            if let last = _snapshots.last, predicate(_resets, _snapshots.count, last) { return last }
            if !_errors.isEmpty { return nil }
            if !condition.wait(until: deadline) { return nil }
        }
    }
}

private final class ChannelCollector: @unchecked Sendable {
    private let condition = NSCondition()
    private var _resets = 0
    private var _messages: [String] = []
    private var _errors: [String] = []

    var resets: Int { condition.withLock { _resets } }
    var messages: [String] { condition.withLock { _messages } }
    var errors: [String] { condition.withLock { _errors } }
    var summary: String {
        condition.withLock { "resets=\(_resets) messages=\(_messages) errors=\(_errors)" }
    }

    func addReset() {
        condition.withLock {
            _resets += 1
            condition.broadcast()
        }
    }

    func addMessage(_ msg: String) {
        condition.withLock {
            _messages.append(msg)
            condition.broadcast()
        }
    }

    func addError(_ err: String) {
        condition.withLock {
            _errors.append(err)
            condition.broadcast()
        }
    }

    func wait(resets minResets: Int, messages minMessages: Int, timeout: TimeInterval = 10) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        condition.lock()
        defer { condition.unlock() }
        while (_resets < minResets || _messages.count < minMessages) && _errors.isEmpty {
            if !condition.wait(until: deadline) { return false }
        }
        return _resets >= minResets && _messages.count >= minMessages && _errors.isEmpty
    }
}
