import Foundation
import Glibc
import LavaEditorHostAPI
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
        let resolved = root.resolvingSymlinksInPath()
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
