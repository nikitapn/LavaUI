import Foundation
import LavaEditorHostAPI
@testable import LavaEditorRemote
import NPRPC
import XCTest

/// The host's servants, in this process: one `Rpc` serves them over shared
/// memory and TCP, and the tests call them through the generated proxies —
/// as the editor will. Two transports are two sessions, which is what a
/// take-over needs.
final class EditorHostServerTests: XCTestCase {
    nonisolated(unsafe) static var rpc: Rpc?
    nonisolated(unsafe) static var server: EditorHostServer?
    nonisolated(unsafe) static var overShm: EditorHost?
    nonisolated(unsafe) static var overTcp: EditorHost?
    nonisolated(unsafe) static var scratch: URL?

    override class func setUp() {
        super.setUp()
        let fixture = HostTestFixture.shared
        scratch = fixture.scratch
        do {
            rpc = fixture.rpc
            server = try EditorHostServer(rpc: fixture.rpc, flags: [.shm, .tcp], version: "test")
            var tcpOnly = server!.reference.data
            tcpOnly.urls = "tcp://localhost:\(fixture.tcpPort);"
            guard let tcp = NPRPCObject.fromObjectId(tcpOnly),
                  let overShm = narrow(server!.reference, to: EditorHost.self),
                  let overTcp = narrow(tcp, to: EditorHost.self) else {
                fatalError("EditorHostServerTests: no proxies")
            }
            self.overShm = overShm
            self.overTcp = overTcp
        } catch {
            fatalError("EditorHostServerTests setUp failed: \(error)")
        }
    }

    override class func tearDown() {
        overShm = nil
        overTcp = nil
        server = nil
        super.tearDown()
    }

    /// A fresh folder for one test.
    private func folder(_ name: String = #function) throws -> URL {
        let url = Self.scratch!.appendingPathComponent(name.filter { $0.isLetter || $0.isNumber })
        try? FileManager.default.removeItem(at: url)
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
        return url.resolvingSymlinksInPath()
    }

    private func hello(_ host: EditorHost, machine: String) async throws {
        _ = try await host.hello(client: ClientHello(protocolVersion: HostProtocolVersion.current,
                                                     machine: machine))
    }

    private func workspace(_ root: URL, over host: EditorHost = overShm!, machine: String = "laptop",
                           takeOver: Bool = false) async throws -> Workspace {
        try await hello(host, machine: machine)
        let object = try await host.openWorkspace(root: root.path, takeOver: takeOver)
        return try XCTUnwrap(narrow(object, to: Workspace.self))
    }

    private func files(_ workspace: Workspace) async throws -> RemoteFiles {
        let object = try await workspace.files()
        return try XCTUnwrap(narrow(object, to: RemoteFiles.self))
    }

    private func read(_ files: RemoteFiles, _ path: String) async throws -> Data {
        var data = Data()
        for try await chunk in try files.read(path: path) { data.append(contentsOf: chunk) }
        return data
    }

    private func write(_ files: RemoteFiles, _ data: Data, to path: String,
                       expectedModified: Double? = nil) async throws -> FileInfo {
        let token = try await files.beginWrite(path: path, expectedModified: expectedModified)
        let writer = try files.writeData(token: token)
        var offset = 0
        while offset < data.count {
            let end = min(offset + 100_000, data.count)
            try await writer.write(Bytes(data[offset..<end]))
            offset = end
        }
        writer.close()
        return try await files.commitWrite(token: token)
    }

    // MARK: -

    func testHelloRefusesAnotherProtocol() async throws {
        let hello = try await Self.overShm!.hello(
            client: ClientHello(protocolVersion: HostProtocolVersion.current, machine: "laptop"))
        XCTAssertEqual(hello.protocolVersion, HostProtocolVersion.current)
        XCTAssertEqual(hello.version, "test")
        XCTAssertFalse(hello.user.isEmpty)
        XCTAssertTrue(hello.system.hasPrefix("Linux"))

        do {
            _ = try await Self.overShm!.hello(
                client: ClientHello(protocolVersion: HostProtocolVersion.current + 1, machine: "laptop"))
            XCTFail("a newer protocol was accepted")
        } catch let mismatch as ProtocolMismatch {
            XCTAssertEqual(mismatch.host, HostProtocolVersion.current)
        }
    }

    func testOpeningAFileOrNothingFails() async throws {
        let root = try folder()
        let file = root.appendingPathComponent("plain")
        try Data().write(to: file)
        try await hello(Self.overShm!, machine: "laptop")
        for path in [file.path, root.appendingPathComponent("missing").path] {
            do {
                _ = try await Self.overShm!.openWorkspace(root: path, takeOver: false)
                XCTFail("opened \(path)")
            } catch let error as HostError {
                XCTAssertEqual(error.path, path)
            }
        }
    }

    func testFilesReadWriteAndList() async throws {
        let root = try folder()
        let workspace = try await workspace(root)
        let rootPath = try await workspace.root()
        XCTAssertEqual(rootPath, root.path)
        let files = try await files(workspace)

        // More than one chunk, and not a multiple of one.
        let big = Data((0..<(FilesServantImpl.chunk * 2 + 1234)).map { UInt8($0 % 251) })
        let path = root.appendingPathComponent("big.bin").path
        let written = try await write(files, big, to: path)
        XCTAssertEqual(written.kind, .file)
        XCTAssertEqual(written.size, Int64(big.count))
        let readBack = try await read(files, path)
        XCTAssertEqual(readBack, big)
        let empty = root.appendingPathComponent("empty").path
        _ = try await write(files, Data(), to: empty)
        let emptyBack = try await read(files, empty)
        XCTAssertEqual(emptyBack, Data())

        // The mode survives a save; no temporary file is left beside it.
        chmod(path, 0o640)
        let before = try await files.info(path: path, followingLinks: true)
        let modified = try XCTUnwrap(before).modified
        _ = try await write(files, Data("short".utf8), to: path, expectedModified: modified)
        let after = try await files.info(path: path, followingLinks: true)
        let info = try XCTUnwrap(after)
        XCTAssertEqual(info.mode & 0o777, 0o640)
        XCTAssertEqual(info.size, 5)
        let names = try await files.list(directory: root.path).map(\.name).sorted()
        XCTAssertEqual(names, ["big.bin", "empty"])

        // A file changed since it was read is not overwritten.
        do {
            _ = try await files.beginWrite(path: path, expectedModified: modified)
            XCTFail("wrote over a file that changed")
        } catch let error as HostError {
            XCTAssertEqual(error.path, path)
        }

        do {
            _ = try await read(files, root.appendingPathComponent("missing").path)
            XCTFail("read a missing file")
        } catch let error as HostError {
            XCTAssertTrue(error.message.contains("No such file"), error.message)
        }
        let missing = try await files.info(path: root.appendingPathComponent("missing").path,
                                           followingLinks: false)
        XCTAssertNil(missing)
    }

    func testFilesMakeRenameTrashAndRemove() async throws {
        let root = try folder()
        let files = try await files(try await workspace(root))

        let made = try await files.makeFolder(name: "sub", directory: root.path)
        XCTAssertEqual(made, root.appendingPathComponent("sub").path)
        let created = root.appendingPathComponent("sub/new.txt").path
        try await files.createFile(path: created)
        do {
            try await files.createFile(path: created)
            XCTFail("created over an existing file")
        } catch let error as HostError {
            XCTAssertTrue(error.message.contains("exists"), error.message)
        }
        let renamed = try await files.rename(path: created, name: "renamed.txt")
        XCTAssertEqual(renamed, root.appendingPathComponent("sub/renamed.txt").path)
        let entries = try await files.list(directory: root.path)
        XCTAssertEqual(entries.map(\.name), ["sub"])
        XCTAssertEqual(entries.map(\.isDirectory), [true])

        let notEmpty = try await files.removeIfEmpty(path: made)
        XCTAssertFalse(notEmpty)
        try await files.trash(path: renamed)
        XCTAssertFalse(FileManager.default.fileExists(atPath: renamed))
        let removed = try await files.removeIfEmpty(path: made)
        XCTAssertTrue(removed)
    }

    func testWatchReportsAChangedFolder() async throws {
        let root = try folder()
        let files = try await files(try await workspace(root))
        let stream = try files.watch(quietMs: 50, patienceMs: 500)
        try await stream.writer.write(WatchedFolders(paths: [root.path]))
        // Give the watch time to be in place before changing anything.
        try await Task.sleep(nanoseconds: 200_000_000)
        try Data("x".utf8).write(to: root.appendingPathComponent("appeared"))

        let changed = try await withThrowingTaskGroup(of: [String]?.self) { group in
            group.addTask {
                for try await folders in stream.reader { return folders.paths }
                return nil
            }
            group.addTask {
                try await Task.sleep(nanoseconds: 3_000_000_000)
                return nil
            }
            let first = try await group.next() ?? nil
            group.cancelAll()
            return first
        }
        XCTAssertEqual(changed, [root.path])
        stream.writer.close()
    }

    func testSearchListsAndFinds() async throws {
        guard ProcessInfo.processInfo.environment["PATH"]?.split(separator: ":").contains(where: {
            FileManager.default.isExecutableFile(atPath: "\($0)/rg")
        }) == true else { throw XCTSkip("ripgrep is not installed") }
        let root = try folder()
        try Data("alpha\nneedle here\nomega needle\n".utf8).write(to: root.appendingPathComponent("a.txt"))
        try Data("nothing\n".utf8).write(to: root.appendingPathComponent("b.txt"))
        let workspace = try await workspace(root)
        let searchObject = try await workspace.search()
        let search = try XCTUnwrap(narrow(searchObject, to: RemoteSearch.self))

        var listed: [String] = []
        for try await batch in try search.files(root: root.path) { listed += batch }
        XCTAssertEqual(listed.sorted(), ["a.txt", "b.txt"].map { root.appendingPathComponent($0).path })

        var options = SearchOptions()
        options.query = "needle"
        var found: [SearchFile] = []
        var capped: Bool?
        for try await batch in try search.search(root: root.path, options: options, limit: 100, paths: nil) {
            found += batch.files
            capped = batch.capped
        }
        XCTAssertEqual(capped, false)
        let file = try XCTUnwrap(found.first)
        XCTAssertEqual(found.count, 1)
        XCTAssertEqual(file.path, "a.txt")
        XCTAssertEqual(file.lines.map(\.number), [2, 3])
        XCTAssertEqual(file.lines.map(\.text), ["needle here", "omega needle"])
        XCTAssertEqual(file.lines[1].matches.map { [$0.start, $0.end] }, [[6, 12]])
        // What the editor makes of it: the same preview as a local search.
        let local = file.local
        XCTAssertEqual(local.lines[1].preview, "omega needle")
        XCTAssertEqual(local.lines[1].selection(in: "alpha\nneedle here\nomega needle\n", match: 0), 24..<30)
    }

    func testGitThroughTheRepositoryObject() async throws {
        let root = try folder()
        func git(_ arguments: String...) throws {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
            process.arguments = ["git", "-c", "user.name=Test", "-c", "user.email=test@example.com",
                                 "-c", "commit.gpgsign=false", "-c", "core.hooksPath=/dev/null"] + arguments
            process.currentDirectoryURL = root
            process.environment = ["GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_NOSYSTEM": "1",
                                   "PATH": ProcessInfo.processInfo.environment["PATH"] ?? "/usr/bin"]
            try process.run()
            process.waitUntilExit()
            XCTAssertEqual(process.terminationStatus, 0, "git \(arguments)")
        }
        try git("init", "-q", "-b", "main")
        try Data("one\ntwo\n".utf8).write(to: root.appendingPathComponent("file.txt"))
        try git("add", "file.txt")
        try git("commit", "-q", "-m", "First")
        try Data("one\nTWO\n".utf8).write(to: root.appendingPathComponent("file.txt"))

        let workspace = try await workspace(root)
        let gitObject = try await workspace.git()
        let remoteGit = try XCTUnwrap(narrow(gitObject, to: RemoteGit.self))
        let file = root.appendingPathComponent("file.txt").path
        let object = try await remoteGit.repository(path: file)
        let repository = try XCTUnwrap(narrow(try XCTUnwrap(object), to: RemoteRepository.self))
        let repositoryRoot = try await repository.root()
        XCTAssertEqual(repositoryRoot, root.path)
        let outside = try await remoteGit.repository(path: Self.scratch!.path)
        XCTAssertNil(outside)

        let status = try await repository.status(ignored: false).map(\.local)
        XCTAssertEqual(status.map(\.path), ["file.txt"])
        XCTAssertEqual(status.first?.unstaged, .modified)
        let head = try await repository.contentsAt(path: file, revision: Revision(.head))
        XCTAssertEqual(head.local, .text("one\ntwo\n"))
        let log = try await repository.readLog(limit: 10).local
        XCTAssertEqual(log.commits.map(\.subject), ["First"])
        let branch = try await repository.currentBranch()
        XCTAssertEqual(branch, "main")
        let headOID = try await repository.headOID()
        XCTAssertEqual(headOID, log.head)
        let read = try await repository.readBlame(path: file, oid: try XCTUnwrap(headOID))
        let blame = try XCTUnwrap(read?.local)
        XCTAssertEqual(blame[1]?.subject, "First")

        try await repository.stage(paths: ["file.txt"])
        let staged = try await repository.status(ignored: false).map(\.local)
        XCTAssertEqual(staged.first?.staged, .modified)
        _ = try await repository.makeCommit(message: "Second", all: false)
        let after = try await repository.readLog(limit: 10).local
        XCTAssertEqual(after.commits.map(\.subject), ["Second", "First"])

        do {
            try await repository.checkout(branch: "nowhere")
            XCTFail("checked out a branch that does not exist")
        } catch is GitFailed {}
    }

    func testAnotherEditorTakesTheFolderOver() async throws {
        let root = try folder()
        let first = try await workspace(root, over: Self.overShm!, machine: "laptop")
        let firstFiles = try await files(first)
        let events = try first.events()

        // The same session asking again gets the same workspace.
        let again = try await workspace(root, over: Self.overShm!, machine: "laptop")
        let againRoot = try await again.root()
        XCTAssertEqual(againRoot, root.path)

        do {
            _ = try await workspace(root, over: Self.overTcp!, machine: "desktop")
            XCTFail("a second editor opened a folder that is open")
        } catch let taken as WorkspaceTaken {
            XCTAssertEqual(taken.machine, "laptop")
        }

        let second = try await workspace(root, over: Self.overTcp!, machine: "desktop", takeOver: true)
        let secondFiles = try await files(second)
        let listed = try await secondFiles.list(directory: root.path)
        XCTAssertEqual(listed.count, 0)

        var heard: [WorkspaceEvent] = []
        for try await event in events { heard.append(event) }
        XCTAssertEqual(heard.map(\.kind), [.takenOver])
        XCTAssertEqual(heard.map(\.machine), ["desktop"])
        do {
            _ = try await firstFiles.list(directory: root.path)
            XCTFail("the old workspace still answers")
        } catch let error as HostError {
            XCTAssertTrue(error.message.contains("desktop"), error.message)
        }
    }

    func testLanguageServersAndShellsSaySoForNow() async throws {
        let root = try folder()
        let workspace = try await workspace(root)
        let processesObject = try await workspace.processes()
        let processes = try XCTUnwrap(narrow(processesObject, to: RemoteProcesses.self))
        XCTAssertThrowsError(try processes.languageServer(command: ["clangd"], directory: root.path))
    }
}
