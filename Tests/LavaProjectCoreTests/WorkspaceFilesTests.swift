import Foundation
import XCTest
@testable import LavaProjectCore

final class WorkspaceFilesTests: XCTestCase {
    private var root: URL!
    private let files = LocalWorkspaceFiles()

    override func setUpWithError() throws {
        root = FileManager.default.temporaryDirectory
            .appendingPathComponent("workspace-files-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: root)
    }

    private func url(_ name: String) -> URL { root.appendingPathComponent(name) }

    func testWriteReplacesAndReadReturnsTheBytes() throws {
        let file = url("a.txt")
        try files.write(Data("one".utf8), to: file)
        try files.write(Data("two".utf8), to: file)
        XCTAssertEqual(try files.read(file), Data("two".utf8))
        XCTAssertThrowsError(try files.read(url("missing.txt")))
    }

    func testCreateFileRefusesWhatIsThere() throws {
        let file = url("new.txt")
        try files.createFile(file)
        XCTAssertEqual(files.info(file, followingLinks: false)?.size, 0)
        try files.write(Data("kept".utf8), to: file)
        XCTAssertThrowsError(try files.createFile(file))
        XCTAssertEqual(try files.read(file), Data("kept".utf8), "a refused create empties nothing")
    }

    func testMakeFolderAndRename() throws {
        let folder = try files.makeFolder(named: "Box", in: root)
        XCTAssertEqual(folder.path, url("Box").path)
        XCTAssertTrue(files.isDirectory(folder))
        XCTAssertThrowsError(try files.makeFolder(named: "Box", in: root))
        XCTAssertThrowsError(try files.makeFolder(named: "a/b", in: root))

        try files.write(Data("x".utf8), to: url("taken.txt"))
        let renamed = try files.rename(folder, to: "Crate")
        XCTAssertEqual(renamed.path, url("Crate").path)
        XCTAssertFalse(files.exists(folder, followingLinks: false))
        XCTAssertThrowsError(try files.rename(renamed, to: "taken.txt"))
        XCTAssertTrue(files.isDirectory(renamed))
    }

    func testRemoveIfEmptyTakesOnlyEmptyThings() throws {
        let empty = url("empty.txt")
        let full = url("full.txt")
        try files.createFile(empty)
        try files.write(Data("x".utf8), to: full)
        let folder = try files.makeFolder(named: "Empty", in: root)
        let busy = try files.makeFolder(named: "Busy", in: root)
        try files.createFile(busy.appendingPathComponent("inside.txt"))

        XCTAssertTrue(files.removeIfEmpty(empty))
        XCTAssertFalse(files.removeIfEmpty(full))
        XCTAssertTrue(files.removeIfEmpty(folder))
        XCTAssertFalse(files.removeIfEmpty(busy))
        XCTAssertFalse(files.removeIfEmpty(url("missing")))
        XCTAssertEqual(Set(try files.list(root).map(\.name)), ["full.txt", "Busy"])
    }

    func testLinksAreFollowedForKindAndKeptForExistence() throws {
        let folder = try files.makeFolder(named: "Real", in: root)
        try files.write(Data("x".utf8), to: url("file.txt"))
        try FileManager.default.createSymbolicLink(atPath: url("to-folder").path, withDestinationPath: folder.path)
        try FileManager.default.createSymbolicLink(atPath: url("dangling").path, withDestinationPath: url("gone").path)

        let entries = Dictionary(uniqueKeysWithValues: try files.list(root).map { ($0.name, $0.isDirectory) })
        XCTAssertEqual(entries, ["Real": true, "file.txt": false, "to-folder": true, "dangling": false])

        XCTAssertEqual(files.info(url("to-folder"), followingLinks: false)?.kind, .symlink)
        XCTAssertEqual(files.info(url("to-folder"), followingLinks: true)?.kind, .directory)
        XCTAssertTrue(files.isDirectory(url("to-folder")))
        XCTAssertTrue(files.isFile(url("file.txt")))

        // A dangling link holds its name, and leads nowhere.
        XCTAssertTrue(files.exists(url("dangling"), followingLinks: false))
        XCTAssertFalse(files.exists(url("dangling"), followingLinks: true))
    }

    func testInfoReadsSizeTimeAndMode() throws {
        let file = url("sized.txt")
        try files.write(Data(repeating: 7, count: 1234), to: file)
        let info = try XCTUnwrap(files.info(file, followingLinks: false))
        XCTAssertEqual(info.kind, .file)
        XCTAssertEqual(info.size, 1234)
        XCTAssertEqual(info.mode & 0o170000, 0o100000, "S_IFREG")
        XCTAssertLessThan(abs(info.modified.timeIntervalSinceNow), 60)
        XCTAssertNil(files.info(url("missing"), followingLinks: false))
    }

    func testWatcherReportsTheFolderThatChanged() throws {
        let folder = try files.makeFolder(named: "Watched", in: root)
        let quiet = try files.makeFolder(named: "Quiet", in: root)
        let reported = expectation(description: "a change")
        let seen = Locked<Set<String>>([])
        let watcher = try XCTUnwrap(files.watcher(quiet: 0.05, patience: 0.5) { changed in
            seen.update { $0.formUnion(changed) }
            reported.fulfill()
        })
        defer { watcher.stop() }
        watcher.watch([folder.path, quiet.path])
        try files.createFile(folder.appendingPathComponent("new.txt"))
        wait(for: [reported], timeout: 5)
        XCTAssertEqual(seen.value, [folder.path])
    }

    /// The point of the seam: the tree and Find File list whatever they are
    /// given, and never the disk behind its back.
    func testTreeAndFindFileListThroughTheSeam() throws {
        let fake = FakeFiles(listings: [
            "/remote/project": [
                WorkspaceEntry(name: "src", isDirectory: true),
                WorkspaceEntry(name: "README.md", isDirectory: false),
                WorkspaceEntry(name: ".git", isDirectory: true),
            ],
            "/remote/project/src": [WorkspaceEntry(name: "main.swift", isDirectory: false)],
        ])
        var tree = ProjectTree(root: URL(fileURLWithPath: "/remote/project"), files: fake)
        tree.load("")
        XCTAssertEqual(tree.listings[""]?.map(\.name), ["src", "README.md"])
        tree.load("src")
        XCTAssertEqual(tree.listings["src"]?.map(\.path), ["src/main.swift"])

        let entries = try FindFileEntry.list(in: URL(fileURLWithPath: "/remote/project"), files: fake)
        XCTAssertEqual(entries.map(\.name), [".git", "src", "README.md"])
        XCTAssertNil(FindFileDetails.read(URL(fileURLWithPath: "/remote/project/README.md"), files: fake))
    }
}

private final class Locked<Value>: @unchecked Sendable {
    private var stored: Value
    private let lock = NSLock()
    init(_ value: Value) { stored = value }
    var value: Value { lock.withLock { stored } }
    func update(_ change: (inout Value) -> Void) { lock.withLock { change(&stored) } }
}

/// Folders that exist only in a dictionary.
private struct FakeFiles: WorkspaceFiles {
    let listings: [String: [WorkspaceEntry]]

    struct Refused: Error {}

    func read(_ url: URL) throws -> Data { throw Refused() }
    func write(_ data: Data, to url: URL) throws { throw Refused() }
    func createFile(_ url: URL) throws { throw Refused() }
    func makeFolder(named name: String, in directory: URL) throws -> URL { throw Refused() }
    func rename(_ url: URL, to name: String) throws -> URL { throw Refused() }
    func trash(_ url: URL) throws { throw Refused() }
    func removeIfEmpty(_ url: URL) -> Bool { false }
    func list(_ directory: URL) throws -> [WorkspaceEntry] {
        guard let entries = listings[directory.path] else { throw Refused() }
        return entries
    }
    func info(_ url: URL, followingLinks: Bool) -> WorkspaceFileInfo? { nil }
    func watcher(
        quiet: TimeInterval, patience: TimeInterval,
        onChange: @escaping @Sendable (Set<String>) -> Void
    ) -> (any WorkspaceWatcher)? { nil }
}
