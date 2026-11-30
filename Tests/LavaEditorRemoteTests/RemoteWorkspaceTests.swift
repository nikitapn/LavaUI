import Foundation
import LavaEditorHostAPI
@testable import LavaEditorRemote
import LavaExplorerCore
import LavaGitCore
import LavaProjectCore
import NPRPC
import XCTest

/// The editor's seam over a host: the same calls the editor makes, answered
/// by the in-process host through `RemoteWorkspace`. Synchronous tests, as
/// the seam is — each call blocks its caller, which an async test would do
/// on a thread of the concurrency pool.
final class RemoteWorkspaceTests: XCTestCase {
    nonisolated(unsafe) static var server: EditorHostServer?
    nonisolated(unsafe) static var overShm: EditorHost?
    nonisolated(unsafe) static var overTcp: EditorHost?

    override class func setUp() {
        super.setUp()
        let fixture = HostTestFixture.shared
        do {
            server = try EditorHostServer(rpc: fixture.rpc, flags: [.shm, .tcp], version: "test")
            var tcpOnly = server!.reference.data
            tcpOnly.urls = "tcp://localhost:\(fixture.tcpPort);"
            overShm = narrow(server!.reference, to: EditorHost.self)
            overTcp = NPRPCObject.fromObjectId(tcpOnly).flatMap { narrow($0, to: EditorHost.self) }
        } catch {
            fatalError("RemoteWorkspaceTests setUp failed: \(error)")
        }
    }

    override class func tearDown() {
        overShm = nil
        overTcp = nil
        server = nil
        super.tearDown()
    }

    private func folder(_ name: String = #function) throws -> URL {
        let url = HostTestFixture.shared.scratch
            .appendingPathComponent("remote-" + name.filter { $0.isLetter || $0.isNumber })
        try? FileManager.default.removeItem(at: url)
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
        return url.resolvingSymlinksInPath()
    }

    private func open(_ root: URL, over host: EditorHost = overShm!, machine: String = "laptop",
                      takeOver: Bool = false) throws -> RemoteWorkspace {
        try waitFor { try await RemoteWorkspace.open(host, root: root.path, machine: machine, takeOver: takeOver) }
    }

    func testFilesAsTheEditorUsesThem() throws {
        let root = try folder()
        let workspace = try open(root)
        XCTAssertEqual(workspace.root.path, root.path)
        let files: any WorkspaceFiles = workspace.files

        let file = root.appendingPathComponent("main.swift")
        let text = Data(String(repeating: "print(\"hello\")\n", count: 40_000).utf8)
        try files.write(text, to: file)
        XCTAssertEqual(try files.read(file), text)
        XCTAssertEqual(try Data(contentsOf: file), text)
        XCTAssertTrue(files.isFile(file))
        XCTAssertFalse(files.exists(root.appendingPathComponent("nothing"), followingLinks: false))

        let sub = try files.makeFolder(named: "Sources", in: root)
        try files.createFile(sub.appendingPathComponent("a.swift"))
        XCTAssertThrowsError(try files.createFile(sub.appendingPathComponent("a.swift"))) { error in
            XCTAssertEqual((error as? FileAccessError)?.path, sub.appendingPathComponent("a.swift").path)
        }
        XCTAssertThrowsError(try files.read(root.appendingPathComponent("missing"))) { error in
            XCTAssertEqual((error as? FileAccessError)?.message, "No such file or directory")
        }
        let renamed = try files.rename(sub.appendingPathComponent("a.swift"), to: "b.swift")
        XCTAssertEqual(renamed.lastPathComponent, "b.swift")

        // The project tree, listed through the host.
        var tree = ProjectTree(root: root, files: files)
        _ = tree.load("")
        XCTAssertEqual(tree.rows.map(\.node.name), ["Sources", "main.swift"])
        XCTAssertTrue(files.removeIfEmpty(renamed))
    }

    func testWatcherHearsTheHost() throws {
        let root = try folder()
        let workspace = try open(root)
        let heard = expectation(description: "a change")
        heard.assertForOverFulfill = false
        let changed = Changed()
        let watcher = try XCTUnwrap(workspace.files.watcher(quiet: 0.05, patience: 0.5) { folders in
            changed.set(folders)
            heard.fulfill()
        })
        watcher.watch([root.path])
        Thread.sleep(forTimeInterval: 0.2)
        try Data("x".utf8).write(to: root.appendingPathComponent("new"))
        wait(for: [heard], timeout: 3)
        XCTAssertEqual(changed.value, [root.path])
        watcher.stop()
    }

    func testSearchMatchesALocalSearch() throws {
        guard ProcessInfo.processInfo.environment["PATH"]?.split(separator: ":").contains(where: {
            FileManager.default.isExecutableFile(atPath: "\($0)/rg")
        }) == true else { throw XCTSkip("ripgrep is not installed") }
        let root = try folder()
        try Data("let needle = 1\n\tneedle()  // needle\nnone\n".utf8).write(to: root.appendingPathComponent("a.swift"))
        try Data("Needle\n".utf8).write(to: root.appendingPathComponent("b.txt"))
        let workspace = try open(root)

        var options = ProjectSearchOptions()
        options.query = "needle"
        let local = try LocalWorkspaceSearch().search(root: root, options: options,
                                                      cancellation: ProjectSearchCancellation())
        let remote = try workspace.search.search(root: root, options: options,
                                                 cancellation: ProjectSearchCancellation())
        XCTAssertEqual(remote.count, local.count)
        XCTAssertEqual(remote.capped, local.capped)
        XCTAssertEqual(remote.files.map(\.path), local.files.map(\.path))
        for (r, l) in zip(remote.files.flatMap(\.lines), local.files.flatMap(\.lines)) {
            XCTAssertEqual(r.number, l.number)
            XCTAssertEqual(r.matches, l.matches)
            XCTAssertEqual(r.preview, l.preview)
            XCTAssertEqual(r.highlights, l.highlights)
        }
        XCTAssertEqual(workspace.search.files(root: root)?.sorted(), LocalWorkspaceSearch().files(root: root)?.sorted())

        options.query = "("
        options.regularExpression = true
        XCTAssertThrowsError(try workspace.search.search(root: root, options: options,
                                                         cancellation: ProjectSearchCancellation())) { error in
            guard case .failed = error as? ProjectSearchError else {
                return XCTFail("not a search failure: \(error)")
            }
        }
    }

    func testGitAsTheEditorUsesIt() throws {
        let root = try folder()
        func git(_ arguments: String...) throws {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
            process.arguments = ["git", "-c", "user.name=Test", "-c", "user.email=test@example.com",
                                 "-c", "commit.gpgsign=false", "-c", "core.hooksPath=/dev/null"] + arguments
            process.currentDirectoryURL = root
            process.environment = ["GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_NOSYSTEM": "1",
                                   "PATH": ProcessInfo.processInfo.environment["PATH"] ?? "/usr/bin"]
            process.standardOutput = FileHandle.nullDevice
            process.standardError = FileHandle.nullDevice
            try process.run()
            process.waitUntilExit()
            XCTAssertEqual(process.terminationStatus, 0, "git \(arguments)")
        }
        let file = root.appendingPathComponent("file.txt")
        try git("init", "-q", "-b", "main")
        try Data("one\n".utf8).write(to: file)
        try git("add", "file.txt")
        try git("commit", "-q", "-m", "First")
        try git("branch", "other")
        try Data("one\ntwo\n".utf8).write(to: file)
        try git("commit", "-q", "-am", "Second")
        try Data("changed\n".utf8).write(to: file)

        let workspace = try open(root)
        let remote = try XCTUnwrap(workspace.git.repository(containing: file))
        let local = try XCTUnwrap(LocalWorkspaceGit().repository(containing: file))
        XCTAssertEqual(remote.root, local.root)
        XCTAssertEqual(remote.relativePath(of: file), "file.txt")
        XCTAssertNil(remote.relativePath(of: URL(fileURLWithPath: "/elsewhere/file.txt")))
        XCTAssertNil(workspace.git.repository(containing: HostTestFixture.shared.state))

        XCTAssertEqual(try remote.status(), try local.status())
        XCTAssertEqual(try remote.contents(of: file), try local.contents(of: file))
        XCTAssertEqual(try remote.log(limit: 10), try local.log(limit: 10))
        XCTAssertEqual(try remote.branches(), try local.branches())
        XCTAssertEqual(try remote.headFolders(), try local.headFolders())
        XCTAssertEqual(try remote.patch(["file.txt"], staged: false), try local.patch(["file.txt"], staged: false))
        let head = try XCTUnwrap(try remote.headOID())
        var remoteCommits: [String: GitBlameCommit] = [:]
        var localCommits: [String: GitBlameCommit] = [:]
        let remoteBlame = try XCTUnwrap(try remote.blame(file, at: head, commits: &remoteCommits))
        let localBlame = try XCTUnwrap(try local.blame(file, at: head, commits: &localCommits))
        XCTAssertEqual(remoteBlame[0], localBlame[0])
        XCTAssertEqual(remoteBlame[1]?.subject, "Second")
        XCTAssertEqual(Set(remoteCommits.keys), Set(localCommits.keys))

        // A refused checkout is the same refusal the branch picker lists.
        XCTAssertThrowsError(try remote.checkout(branch: "other")) { error in
            XCTAssertEqual(error as? GitCheckoutError, .wouldOverwrite(["file.txt"]))
        }
        // A git failure arrives worded as the host's git put it.
        XCTAssertThrowsError(try local.changes(in: "no-such-commit"))
        XCTAssertThrowsError(try remote.changes(in: "no-such-commit")) { error in
            XCTAssertTrue(error is HostFailure, "\(error)")
        }

        try remote.stage(["file.txt"])
        _ = try remote.commit(message: "Third")
        XCTAssertEqual(try local.log(limit: 10).commits.map(\.subject), ["Third", "Second", "First"])
    }

    func testTakeOverIsHeard() throws {
        let root = try folder()
        let first = try open(root, over: Self.overShm!, machine: "laptop")
        let heard = expectation(description: "taken over")
        let machine = Changed()
        first.watchEvents { taker in
            machine.set([taker])
            heard.fulfill()
        }
        XCTAssertThrowsError(try open(root, over: Self.overTcp!, machine: "desktop")) { error in
            XCTAssertEqual((error as? WorkspaceTaken)?.machine, "laptop")
        }
        let second = try open(root, over: Self.overTcp!, machine: "desktop", takeOver: true)
        wait(for: [heard], timeout: 3)
        XCTAssertEqual(machine.value, ["desktop"])
        XCTAssertNoThrow(try second.files.list(root))
        XCTAssertThrowsError(try first.files.list(root)) { error in
            XCTAssertTrue((error as? FileAccessError)?.message.contains("desktop") == true, "\(error)")
        }
    }
}

private final class Changed: @unchecked Sendable {
    private let lock = NSLock()
    private var folders: Set<String> = []
    func set(_ value: Set<String>) { lock.withLock { folders = value } }
    var value: Set<String> { lock.withLock { folders } }
}
