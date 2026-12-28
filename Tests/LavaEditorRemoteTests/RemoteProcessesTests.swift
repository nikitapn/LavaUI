import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif

#if canImport(Darwin)
private let streamSocket = SOCK_STREAM
#else
private let streamSocket = Int32(SOCK_STREAM.rawValue)
#endif
import LavaEditorHostAPI
@testable import LavaEditorRemote
@testable import LavaLSPCore
import LavaTermCore
import NPRPC
import XCTest

/// Language servers and shells on the host, through the editor's seams —
/// and what they do across a connection that drops: they keep running on
/// the host, and the editor attaches again with nothing lost or doubled.
///
/// The connection goes through `CuttableProxy`, a TCP forwarder in this
/// process that can drop every connection at once, as a network does.
final class RemoteProcessesTests: XCTestCase {
    nonisolated(unsafe) static var server: EditorHostServer?
    nonisolated(unsafe) static var proxy: CuttableProxy?
    nonisolated(unsafe) static var host: EditorHost?

    override class func setUp() {
        super.setUp()
        // A shell that reads nothing of the user's beyond `~/.profile`.
        setenv("SHELL", "/bin/sh", 1)
        let fixture = HostTestFixture.shared
        do {
            // A short grace, so that running out of it is a test too.
            let table = HostProcessTable(grace: 1.5)
            server = try EditorHostServer(rpc: fixture.rpc, flags: [.tcp], version: "test", processes: table)
            proxy = try CuttableProxy(to: fixture.tcpPort)
            var viaProxy = server!.reference.data
            viaProxy.urls = "tcp://127.0.0.1:\(proxy!.port);"
            host = NPRPCObject.fromObjectId(viaProxy).flatMap { narrow($0, to: EditorHost.self) }
        } catch {
            fatalError("RemoteProcessesTests setUp failed: \(error)")
        }
    }

    override class func tearDown() {
        host = nil
        proxy?.close()
        server = nil
        super.tearDown()
    }

    private func open(_ name: String = #function) throws -> (RemoteWorkspace, URL) {
        let root = HostTestFixture.shared.scratch
            .appendingPathComponent("processes-" + name.filter { $0.isLetter || $0.isNumber })
        try? FileManager.default.removeItem(at: root)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        let resolved = root.realPath
        let host = Self.host!
        let workspace = try waitFor {
            try await RemoteWorkspace.open(host, root: resolved.path, machine: "laptop", takeOver: true)
        }
        return (workspace, resolved)
    }

    func testAShellRunsOnTheHostInItsFolder() throws {
        let (workspace, root) = try open()
        let output = Collected()
        let exited = Collected()
        let terminals: any WorkspaceTerminals = workspace.terminals
        let shell = try XCTUnwrap(terminals.shell(
            cols: 80, rows: 24, directory: root.path,
            onData: { output.add($0) }, onExit: { exited.add(Data("\($0)".utf8)) }))
        XCTAssertNil(shell.shellPid, "a pid on the host means nothing here")

        shell.write(Data("echo here-$((40+2)) && pwd\n".utf8))
        XCTAssertTrue(output.wait(for: "here-42"), output.text)
        XCTAssertTrue(output.wait(for: root.path), output.text)

        shell.resize(cols: 132, rows: 40)
        shell.write(Data("stty size\n".utf8))
        XCTAssertTrue(output.wait(for: "40 132"), output.text)

        shell.write(Data("exit 3\n".utf8))
        XCTAssertTrue(exited.wait(for: "3"), exited.text)
    }

    /// `cat` as a language server: what goes in comes back, so the bytes
    /// out are exactly the bytes the host gave it. The first message has
    /// its `processId` made the host's.
    func testAServerGetsTheHostsPid() throws {
        let (workspace, root) = try open()
        let output = Collected()
        let exit = Collected()
        let server = try workspace.processes.languageServer(
            command: ["cat"], directory: root,
            output: { output.add($0) }, diagnostics: { _ in }, failed: { _ in },
            exited: { exit.add(Data("\($0.status)".utf8)) })

        let initialize = #"{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":424242,"rootUri":null}}"#
        try server.write(LSPFramer.frame(Data(initialize.utf8)))
        let expected = #"{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":\#(getpid()),"rootUri":null}}"#
        XCTAssertTrue(output.wait(for: expected), output.text)
        XCTAssertTrue(output.text.hasPrefix("Content-Length: \(expected.utf8.count)\r\n\r\n"), output.text)

        // Only the first message.
        try server.write(LSPFramer.frame(Data(initialize.utf8)))
        XCTAssertTrue(output.wait(for: "424242"), output.text)

        server.closeInput()
        XCTAssertTrue(exit.wait(for: "0"), exit.text)
    }

    /// The network drops twice while a server talks. It keeps running on
    /// the host; the editor attaches again, sends what the host did not
    /// take, and asks for what it did not get — and the bytes back are
    /// exactly the bytes sent, once each, in order.
    func testAServerOutlivesADroppedConnection() throws {
        let (workspace, root) = try open()
        let output = Collected()
        let exits = Collected()
        let server = try workspace.processes.languageServer(
            command: ["cat"], directory: root,
            output: { output.add($0) }, diagnostics: { _ in }, failed: { _ in },
            exited: { exits.add(Data("\($0.status)".utf8)) })

        var sent = Data()
        func send(_ text: String) throws {
            let data = Data(text.utf8)
            sent.append(data)
            try server.write(data)
        }
        // Not a frame: the rewrite gives up on what is not one, and passes it.
        try send("before|")
        XCTAssertTrue(output.wait(for: "before|"), output.text)

        Self.proxy!.cut()
        // Written into the connection that just went, or after: either way
        // the host may not have it, and the editor sends it again.
        for index in 0..<200 { try send("during-\(index)|") }
        Self.proxy!.cut()
        for index in 0..<200 { try send("after-\(index)|") }
        XCTAssertTrue(output.wait(for: "after-199|", timeout: 20), String(output.text.suffix(200)))
        XCTAssertEqual(output.data, sent, "every byte once, in order")
        XCTAssertTrue(exits.text.isEmpty, "the server was never restarted: \(exits.text)")

        server.kill()
    }

    /// A shell's state survives too: a variable set before the drop is
    /// still set after it.
    func testAShellOutlivesADroppedConnection() throws {
        let (workspace, root) = try open()
        let states = Collected()
        workspace.onConnection { states.add(Data("\($0)\n".utf8)) }
        let output = Collected()
        let shell = try XCTUnwrap(workspace.terminals.shell(
            cols: 80, rows: 24, directory: root.path, onData: { output.add($0) }, onExit: { _ in }))
        // The markers are what the shell prints, never what the terminal
        // echoes of the line typed.
        shell.write(Data("KEPT=yes-it-is\n".utf8))
        shell.write(Data("echo re\"\"ady\n".utf8))
        XCTAssertTrue(output.wait(for: "ready\r\n"), output.text)

        Self.proxy!.cut()
        XCTAssertTrue(states.wait(for: "restored"), states.text)
        shell.write(Data("echo \"$KEPT\"-after\n".utf8))
        XCTAssertTrue(output.wait(for: "yes-it-is-after\r\n", timeout: 20), output.text)
        shell.stop()
    }

    /// What the host lacks is said up front, and a server it lacks is
    /// refused by name rather than started to fail with `env`'s 127.
    func testAMissingServerIsNamed() throws {
        let (workspace, root) = try open()
        let missing = try XCTUnwrap(workspace.missingTools())
        XCTAssertEqual(missing, HostTools.required.filter { HostTools.find($0) == nil })

        XCTAssertThrowsError(try workspace.processes.languageServer(
            command: ["no-such-language-server"], directory: root,
            output: { _ in }, diagnostics: { _ in }, failed: { _ in }, exited: { _ in })) { error in
            let message = String(describing: error)
            XCTAssertTrue(message.contains("no-such-language-server is not installed on the host"), message)
            XCTAssertTrue(message.contains("sourcekit-lsp"), message)
        }
    }

    /// A window whose connection went no longer counts: its workspace goes
    /// with its session, and with no process left the host is idle — what
    /// `lava-editor-host --idle-exit` exits on.
    func testAWindowThatWentLeavesTheHostIdle() throws {
        let server = try XCTUnwrap(Self.server)
        let (workspace, _) = try open()
        XCTAssertFalse(server.isIdle)

        // Gone, and not coming back for a while: nothing in this window
        // reconnects on its own (no watch, no process), and nothing else
        // here may hold the host.
        Self.proxy!.refuse(for: 5)
        Self.proxy!.cut()
        let deadline = Date().addingTimeInterval(10)
        while !server.isIdle && Date() < deadline { Thread.sleep(forTimeInterval: 0.05) }
        XCTAssertTrue(server.isIdle)
        withExtendedLifetime(workspace) {}
        Thread.sleep(forTimeInterval: 5)
    }

    /// Away longer than the grace period: the host ended it, and the editor
    /// is told it is gone — for a server, as an exit, which the client
    /// answers by starting it again.
    func testAProcessIsEndedAfterTheGracePeriod() throws {
        let (workspace, root) = try open()
        let failures = Collected()
        let exits = Collected()
        let server = try workspace.processes.languageServer(
            command: ["cat"], directory: root,
            output: { _ in }, diagnostics: { _ in }, failed: { failures.add(Data($0.utf8)) },
            exited: { exits.add(Data("\($0.status)/\($0.signaled)".utf8)) })
        try server.write(Data("x".utf8))

        Self.proxy!.refuse(for: 3)
        Self.proxy!.cut()
        XCTAssertTrue(exits.wait(for: "1/true", timeout: 20), exits.text)
        XCTAssertTrue(failures.text.contains("no longer"), failures.text)
    }
}

// MARK: - Helpers

final class Collected: @unchecked Sendable {
    private let condition = NSCondition()
    private var bytes = Data()

    func add(_ data: Data) {
        condition.withLock {
            bytes.append(data)
            condition.broadcast()
        }
    }

    var data: Data { condition.withLock { bytes } }
    var text: String { String(decoding: data, as: UTF8.self) }

    func wait(for text: String, timeout: TimeInterval = 10) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        condition.lock()
        defer { condition.unlock() }
        while !String(decoding: bytes, as: UTF8.self).contains(text) {
            guard condition.wait(until: deadline) else { return false }
        }
        return true
    }
}

/// A TCP forwarder that can drop every connection through it at once, and
/// refuse new ones for a while — a network going away and coming back.
final class CuttableProxy: @unchecked Sendable {
    let port: UInt16
    private let listener: Int32
    private let target: UInt16
    private let lock = NSLock()
    private var open: [Int32] = []
    private var refusingUntil = Date.distantPast
    private var closed = false

    init(to target: UInt16) throws {
        self.target = target
        let listener = socket(AF_INET, streamSocket, 0)
        self.listener = listener
        var yes: Int32 = 1
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, socklen_t(MemoryLayout<Int32>.size))
        var address = sockaddr_in()
        address.sin_family = sa_family_t(AF_INET)
        address.sin_addr.s_addr = inet_addr("127.0.0.1")
        var length = socklen_t(MemoryLayout<sockaddr_in>.size)
        let ok = withUnsafeMutablePointer(to: &address) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                bind(listener, $0, length) == 0 && listen(listener, 16) == 0
                    && getsockname(listener, $0, &length) == 0
            }
        }
        guard ok else { throw POSIXError(.EADDRINUSE) }
        port = UInt16(bigEndian: address.sin_port)
        Thread.detachNewThread { [self] in accept() }
    }

    /// Every connection through it, gone.
    func cut() {
        let sockets = lock.withLock { () -> [Int32] in
            defer { open = [] }
            return open
        }
        for fd in sockets { shutdown(fd, Int32(SHUT_RDWR)) }
    }

    /// New connections are dropped as they come, for `seconds`.
    func refuse(for seconds: TimeInterval) {
        lock.withLock { refusingUntil = Date().addingTimeInterval(seconds) }
    }

    func close() {
        lock.withLock { closed = true }
        shutdown(listener, Int32(SHUT_RDWR))
        cut()
    }

    private func accept() {
        while true {
            let client = Foundation.accept(listener, nil, nil)
            if client < 0 {
                if errno == EINTR { continue }
                return
            }
            let (refusing, done) = lock.withLock { (Date() < refusingUntil, closed) }
            if done { Foundation.close(client); return }
            if refusing { Foundation.close(client); continue }
            let upstream = socket(AF_INET, streamSocket, 0)
            var address = sockaddr_in()
            address.sin_family = sa_family_t(AF_INET)
            address.sin_port = target.bigEndian
            address.sin_addr.s_addr = inet_addr("127.0.0.1")
            let connected = withUnsafePointer(to: &address) { pointer in
                pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    connect(upstream, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) == 0
                }
            }
            guard connected else {
                Foundation.close(client)
                Foundation.close(upstream)
                continue
            }
            lock.withLock { open += [client, upstream] }
            Thread.detachNewThread { Self.pump(from: client, to: upstream) }
            Thread.detachNewThread { Self.pump(from: upstream, to: client) }
        }
    }

    private static func pump(from source: Int32, to destination: Int32) {
        var buffer = [UInt8](repeating: 0, count: 64 * 1024)
        while true {
            let count = read(source, &buffer, buffer.count)
            if count <= 0 { break }
            var written = 0
            while written < count {
                let n = buffer.withUnsafeBytes { send(destination, $0.baseAddress! + written, count - written, Int32(MSG_NOSIGNAL)) }
                if n <= 0 { break }
                written += n
            }
            if written < count { break }
        }
        shutdown(source, Int32(SHUT_RDWR))
        shutdown(destination, Int32(SHUT_RDWR))
    }
}
