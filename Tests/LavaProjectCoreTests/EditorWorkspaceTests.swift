import Foundation
import LavaProjectCore
import XCTest

final class EditorWorkspaceTests: XCTestCase {
    func testWorkspaceMovesWithCheckout() throws {
        let source = URL(fileURLWithPath: "/old/repo/.editor/Project.lava-workspace")
        let moved = URL(fileURLWithPath: "/new/repo/.editor/Project.lava-workspace")
        let position = EditorSessionSnapshot.Position(
            scrollX: 5, scrollY: 18.5, anchor: 42, focus: 46, topOffset: 25, topFraction: 0.5
        )
        let snapshot = EditorSessionSnapshot(
            files: [.init(path: "/old/repo/src/main#.swift", position: position, tabState: .pinned),
                    .init(path: "/old/repo/.editor/notes %25.txt", tabState: .preview),
                    .init(path: "/old/repo-other/notes.txt")],
            activePath: "/old/repo/src/main#.swift", fontSize: 14, projectRoot: "/old/repo",
            expandedFolders: ["src", "src/tests"], showsSidebar: false, sidebarFraction: 0.3,
            showsTabs: false
        )

        let data = try EditorWorkspace.encode(snapshot, at: source)
        let stored = try JSONDecoder().decode(EditorSessionSnapshot.self, from: data)
        XCTAssertEqual(stored.projectRoot, "..")
        XCTAssertEqual(stored.files.map(\.tabState), [.pinned, .preview, nil])
        XCTAssertEqual(stored.activePath, "../src/main#.swift")
        XCTAssertEqual(stored.files.map(\.path),
                       ["../src/main#.swift", "notes %25.txt", "/old/repo-other/notes.txt"])
        XCTAssertEqual(try EditorWorkspace.decode(data, at: source), snapshot)

        var expected = snapshot
        expected.projectRoot = "/new/repo"
        expected.activePath = "/new/repo/src/main#.swift"
        expected.files[0].path = "/new/repo/src/main#.swift"
        expected.files[1].path = "/new/repo/.editor/notes %25.txt"
        XCTAssertEqual(try EditorWorkspace.decode(data, at: moved), expected)
    }

    func testDocumentZoomRoundTripsAtLegacyDefaultSize() throws {
        let snapshot = EditorSessionSnapshot(fontSize: 17)
        let encoded = try JSONEncoder().encode(snapshot)
        XCTAssertEqual(try JSONDecoder().decode(EditorSessionSnapshot.self, from: encoded), snapshot)
        let legacy = Data(#"{"fontSize":17}"#.utf8)
        XCTAssertNil(try JSONDecoder().decode(EditorSessionSnapshot.self, from: legacy).fontSize)
        let zoomed = Data(#"{"fontSize":18}"#.utf8)
        XCTAssertEqual(try JSONDecoder().decode(EditorSessionSnapshot.self, from: zoomed).fontSize, 18)
    }

    func testProjectAtWorkspaceDirectoryUsesDot() throws {
        let url = URL(fileURLWithPath: "/repo/Dev.lava-workspace")
        let snapshot = EditorSessionSnapshot(projectRoot: "/repo")
        let data = try EditorWorkspace.encode(snapshot, at: url)
        XCTAssertEqual(try JSONDecoder().decode(EditorSessionSnapshot.self, from: data).projectRoot, ".")
        XCTAssertEqual(try EditorWorkspace.decode(data, at: url), snapshot)
    }

    func testOlderWorkspaceMayOmitFieldsAndPositions() throws {
        let url = URL(fileURLWithPath: "/repo/Dev.lava-workspace")
        let folderOnly = Data(#"{"projectRoot":"."}"#.utf8)
        XCTAssertEqual(try EditorWorkspace.decode(folderOnly, at: url),
                       EditorSessionSnapshot(projectRoot: "/repo"))

        let files = Data(#"{"files":[{"path":"a.swift"},{"path":"b.swift","position":{"anchor":7}}]}"#.utf8)
        XCTAssertEqual(try EditorWorkspace.decode(files, at: url).files, [
            .init(path: "/repo/a.swift"),
            .init(path: "/repo/b.swift", position: .init(anchor: 7, focus: 7)),
        ])
        XCTAssertThrowsError(try EditorWorkspace.decode(Data("[]".utf8), at: url))
    }

    func testImplicitSessionStillDecodesAbsolutePathsAndOldPositions() throws {
        let data = Data(#"{"files":[{"path":"/repo/a.swift","position":{"scrollX":0,"scrollY":4.5,"anchor":2,"focus":3}}],"activePath":"/repo/a.swift"}"#.utf8)
        let snapshot = try JSONDecoder().decode(EditorSessionSnapshot.self, from: data)
        XCTAssertEqual(snapshot.activePath, "/repo/a.swift")
        XCTAssertEqual(snapshot.files.first?.tabState ?? .open, .open)
        XCTAssertEqual(snapshot.files.first?.position, .init(scrollY: 4.5, anchor: 2, focus: 3))
    }

    func testImplicitSessionRoundTripsTabStates() throws {
        let snapshot = EditorSessionSnapshot(files: [
            .init(path: "/repo/pinned.swift", tabState: .pinned),
            .init(path: "/repo/preview.swift", tabState: .preview),
            .init(path: "/repo/open.swift", tabState: .open),
        ])
        let data = try JSONEncoder().encode(snapshot)
        XCTAssertEqual(try JSONDecoder().decode(EditorSessionSnapshot.self, from: data), snapshot)
    }

    func testRecentPathsAreStandardizedDeduplicatedAndCapped() {
        let paths = ["/repo/./src", "/repo/temp/../src", "relative"]
            + (0..<12).map { "/repo/\($0)" }
        let recent = RecentProjectPaths.normalized(paths)
        XCTAssertEqual(recent, ["/repo/src"] + (0..<9).map { "/repo/\($0)" })
        let reopened = RecentProjectPaths.recording(URL(fileURLWithPath: "/repo/4/."), in: recent)
        XCTAssertEqual(reopened, ["/repo/4"] + recent.filter { $0 != "/repo/4" })
        XCTAssertEqual(RecentProjectPaths.recording(URL(fileURLWithPath: "/new"), in: recent),
                       ["/new"] + Array(recent.prefix(9)))
    }

    func testFolderSessionStoreIsolatesFoldersAndCanonicalizesPaths() throws {
        let sessionsDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-folder-sessions-\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: sessionsDir) }

        let folderA = URL(fileURLWithPath: "/work/alpha/app", isDirectory: true)
        let folderB = URL(fileURLWithPath: "/work/beta/app", isDirectory: true)
        let folderAAlias = URL(fileURLWithPath: "/work/alpha/sub/../app/", isDirectory: true)

        XCTAssertEqual(FolderSessionStore.fileURL(for: folderA, in: sessionsDir),
                       FolderSessionStore.fileURL(for: folderAAlias, in: sessionsDir))
        XCTAssertNotEqual(FolderSessionStore.fileURL(for: folderA, in: sessionsDir),
                          FolderSessionStore.fileURL(for: folderB, in: sessionsDir))

        let snapA = EditorSessionSnapshot(
            files: [.init(path: "/work/alpha/app/main.swift",
                          position: .init(scrollY: 120, anchor: 10, focus: 15),
                          tabState: .pinned)],
            activePath: "/work/alpha/app/main.swift",
            fontSize: 16,
            projectRoot: "/work/alpha/app",
            expandedFolders: ["Sources", "Tests"],
            showsSidebar: true,
            sidebarFraction: 0.28,
            sidebarView: "sourceControl",
            bottomPanelFraction: 0.7
        )
        let snapB = EditorSessionSnapshot(
            files: [.init(path: "/work/beta/app/README.md")],
            activePath: "/work/beta/app/README.md",
            projectRoot: "/work/beta/app",
            expandedFolders: ["docs"],
            showsSidebar: false,
            sidebarFraction: 0.2,
            sidebarView: "search"
        )

        XCTAssertNil(FolderSessionStore.load(for: folderA, in: sessionsDir))
        try FolderSessionStore.save(snapA, for: folderA, in: sessionsDir)
        try FolderSessionStore.save(snapB, for: folderB, in: sessionsDir)

        XCTAssertEqual(FolderSessionStore.load(for: folderAAlias, in: sessionsDir), snapA)
        XCTAssertEqual(FolderSessionStore.load(for: folderB, in: sessionsDir), snapB)
    }

    func testEditorInstanceLockTracksMultipleInstances() {
        let lockDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-instance-lock-\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: lockDir) }

        let first = EditorInstanceLock(directory: lockDir)
        XCTAssertTrue(first.isFirstInstance)

        let second = EditorInstanceLock(directory: lockDir)
        XCTAssertFalse(second.isFirstInstance)

        // First instance exits while second is still running: third must still see a running instance.
        first.release()
        let third = EditorInstanceLock(directory: lockDir)
        XCTAssertFalse(third.isFirstInstance)

        // Once all running instances exit, the next one becomes first again.
        second.release()
        third.release()
        let fourth = EditorInstanceLock(directory: lockDir)
        XCTAssertTrue(fourth.isFirstInstance)
        fourth.release()
    }
}
