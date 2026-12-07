import Foundation
import LavaProjectCore
import LavaText
@testable import LavaUI
import XCTest
@testable import LavaEditorApp

/// Split panes: each with its own tabs over the window's one set of
/// documents, focus that commands follow, and closing that keeps files.
final class EditorPaneTests: XCTestCase {
    private var scratchRoot: URL!
    private var saved: [String: String?] = [:]

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratchRoot = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-editor-panes-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: scratchRoot, withIntermediateDirectories: true)
        for name in ["XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME"] {
            saved[name] = ProcessInfo.processInfo.environment[name]
            setenv(name, scratchRoot.appendingPathComponent(name).path, 1)
        }
        AppSettings.configure(appName: "LavaEditorTest-\(UUID().uuidString)")
        SessionPersistence.shared.adoptImplicit()
    }

    override func tearDownWithError() throws {
        SessionPersistence.shared.adoptImplicit()
        for (name, value) in saved {
            if let value { setenv(name, value, 1) } else { unsetenv(name) }
        }
        try? FileManager.default.removeItem(at: scratchRoot)
        try super.tearDownWithError()
    }

    private func file(_ name: String, _ text: String = "text\n") throws -> URL {
        let url = scratchRoot.appendingPathComponent(name)
        try Data(text.utf8).write(to: url)
        return url
    }

    private func names(_ session: EditorSession, _ pane: EditorPane) -> [String] {
        session.tabs(of: pane).map(\.name)
    }

    /// A session showing a.txt and b.txt, b in front.
    private func session() throws -> EditorSession {
        let session = EditorSession()
        session.open([try file("a.txt"), try file("b.txt")])
        XCTAssertEqual(session.active.name, "b.txt")
        return session
    }

    func testSplittingShowsTheSameDocumentInANewFocusedPane() throws {
        let session = try session()
        let first = session.focusedPane
        session.splitPane(.columns)
        XCTAssertTrue(session.isSplit)
        let second = session.focusedPane
        XCTAssertNotEqual(first.id, second.id, "the new pane has the focus")
        XCTAssertEqual(session.active.name, "b.txt")
        XCTAssertEqual(names(session, second), ["b.txt"])
        XCTAssertEqual(names(session, first).sorted(), ["a.txt", "b.txt"])
        guard case .split(_, .columns, .pane(first.id), .pane(second.id)) = session.paneLayout else {
            return XCTFail("side by side, the new pane second: \(session.paneLayout)")
        }
        XCTAssertFalse(first.controller === second.controller, "a pane has its own editor")
        XCTAssertTrue(session.controller === second.controller)
    }

    func testOpeningAFileGivesOnlyTheFocusedPaneATab() throws {
        let session = try session()
        let first = session.focusedPane
        session.splitPane(.rows)
        session.open([try file("c.txt")])
        XCTAssertEqual(names(session, session.focusedPane), ["b.txt", "c.txt"])
        XCTAssertFalse(names(session, first).contains("c.txt"))
        XCTAssertEqual(session.documents.filter { $0.name == "c.txt" }.count, 1)
    }

    func testFocusingAPaneBringsItsDocumentToTheFront() throws {
        let session = try session()
        let first = session.focusedPane
        session.splitPane(.columns)
        session.open([try file("c.txt")])
        XCTAssertEqual(session.active.name, "c.txt")
        session.focusPane(first.id, keyboard: false)
        XCTAssertEqual(session.active.name, "b.txt")
        session.focusNextPane()
        XCTAssertEqual(session.active.name, "c.txt")
    }

    func testTheSameFileInTwoPanesIsOneDocument() throws {
        let session = try session()
        session.splitPane(.columns)
        let ids = session.panes.map { session.document(in: $0)?.id }
        XCTAssertEqual(ids[0], ids[1])
        XCTAssertEqual(session.documents.filter { $0.name == "b.txt" }.count, 1)
    }

    func testClosingATabAnotherPaneShowsKeepsTheFile() throws {
        let session = try session()
        let first = session.focusedPane
        session.splitPane(.columns)
        session.open([try file("c.txt")])
        // The new pane has b and c; closing b there leaves it in the first.
        let b = try XCTUnwrap(session.documents.firstIndex { $0.name == "b.txt" })
        session.close(b)
        XCTAssertEqual(names(session, session.focusedPane), ["c.txt"])
        XCTAssertTrue(names(session, first).contains("b.txt"))
        XCTAssertTrue(session.documents.contains { $0.name == "b.txt" })
    }

    func testClosingAPanesLastTabClosesThePane() throws {
        let session = try session()
        let first = session.focusedPane
        session.splitPane(.columns)
        session.requestClose()
        XCTAssertFalse(session.isSplit)
        XCTAssertEqual(session.focusedPaneID, first.id)
        XCTAssertTrue(session.documents.contains { $0.name == "b.txt" }, "the other pane still had it")
    }

    func testClosingAPaneMovesItsOwnTabsToTheOneThatTakesFocus() throws {
        let session = try session()
        let first = session.focusedPane
        session.splitPane(.columns)
        session.open([try file("c.txt")])
        session.closePane()
        XCTAssertFalse(session.isSplit)
        XCTAssertEqual(session.focusedPaneID, first.id)
        XCTAssertTrue(session.documents.contains { $0.name == "c.txt" }, "nothing is closed with a pane")
        XCTAssertEqual(session.paneLayout, .pane(first.id))
    }

    func testNextTabStaysInThePane() throws {
        let session = try session()
        session.splitPane(.columns)
        session.open([try file("c.txt")])
        session.cycleBuffers(forward: true)
        XCTAssertEqual(session.active.name, "b.txt")
        session.cycleBuffers(forward: true)
        XCTAssertEqual(session.active.name, "c.txt", "a.txt is the other pane's")
    }

    func testCtrlWDirectionsFollowWhereThePanesAre() throws {
        let session = try session()
        let left = session.focusedPane
        session.splitPane(.columns)
        let right = session.focusedPane
        session.splitPane(.rows)
        let bottomRight = session.focusedPane
        session.paneFrames = [
            left.id: CanvasFrame(x: 0, y: 0, w: 400, h: 600),
            right.id: CanvasFrame(x: 400, y: 0, w: 400, h: 300),
            bottomRight.id: CanvasFrame(x: 400, y: 300, w: 400, h: 300),
        ]
        session.performWindowCommand(.up)
        XCTAssertEqual(session.focusedPaneID, right.id)
        session.performWindowCommand(.left)
        XCTAssertEqual(session.focusedPaneID, left.id)
        session.performWindowCommand(.right)
        XCTAssertEqual(session.focusedPaneID, right.id, "two as near: the one focused last")
        session.performWindowCommand(.down)
        XCTAssertEqual(session.focusedPaneID, bottomRight.id)
        session.performWindowCommand(.only)
        XCTAssertEqual(session.panes.map(\.id), [bottomRight.id])
    }

    func testReorderingTabsInAPaneLeavesTheOtherAlone() throws {
        let session = try session()
        let first = session.focusedPane
        session.splitPane(.columns)
        session.open([try file("c.txt")])
        let c = try XCTUnwrap(session.documents.first { $0.name == "c.txt" }).id
        session.reorderTab(id: c, to: 0)
        XCTAssertEqual(names(session, session.focusedPane), ["c.txt", "b.txt"])
        XCTAssertEqual(names(session, first).sorted(), ["a.txt", "b.txt"])
    }

    /// A preview tab replaced where it stands — how a temporary diff opens —
    /// keeps its place in the pane, and in front if it was. Split, the strip
    /// asks the pane which tab is in front, and it named the neighbour.
    func testATabReplacedInPlaceStaysInFrontOfItsPane() throws {
        let session = try session()
        session.splitPane(.columns)
        session.open([try file("c.txt")])
        session.open([try file("d.txt")])
        let pane = session.focusedPane
        let index = session.activeIndex
        let replacement = EditorDocument(id: session.takeID(), url: nil, text: "diff", isLoaded: true)
        session.documents[index] = replacement
        session.activate(index)
        XCTAssertEqual(pane.activeID, replacement.id, "the strip selects the new tab")
        XCTAssertEqual(pane.tabIDs.last, replacement.id, "in the old tab's place, not appended")
        XCTAssertEqual(session.active.id, replacement.id)
        XCTAssertEqual(names(session, pane).count, 3)
    }

    /// `Ctrl+W ←` / `h` with nothing to the left goes into the open sidebar.
    func testLeftOfTheLeftmostPaneIsTheSidebar() throws {
        let session = try session()
        session.openFolder(scratchRoot)
        XCTAssertTrue(session.showsSidebar)
        session.sidebarView = .explorer
        let project = try XCTUnwrap(session.project)
        project.treeFocused = false
        session.performWindowCommand(.left)
        XCTAssertTrue(project.treeFocused, "one pane: straight to the tree")

        // Split: the right pane's left is the left pane, then the sidebar.
        project.treeFocused = false
        let left = session.focusedPane
        session.splitPane(.columns)
        let right = session.focusedPane
        session.paneFrames = [left.id: CanvasFrame(x: 300, y: 0, w: 300, h: 400),
                              right.id: CanvasFrame(x: 600, y: 0, w: 300, h: 400)]
        session.performWindowCommand(.left)
        XCTAssertEqual(session.focusedPaneID, left.id)
        XCTAssertFalse(project.treeFocused)
        session.performWindowCommand(.left)
        XCTAssertTrue(project.treeFocused)

        // Closed, there is nowhere to go.
        project.treeFocused = false
        session.showsSidebar = false
        session.performWindowCommand(.left)
        XCTAssertFalse(project.treeFocused)
    }

    func testSplitPanesSaveAndRestoreWithSession() throws {
        let a = try file("a.txt", "alpha\n")
        let b = try file("b.txt", "beta\n")
        let c = try file("c.txt", "gamma\n")
        let d = try file("d.txt", "delta\n")

        let session = EditorSession()
        session.open([a, b])
        let leftID = session.focusedPaneID
        session.splitPane(.columns)
        session.open([c])
        guard case .split(let colSplitID, .columns, _, _) = session.paneLayout else {
            return XCTFail("expected column split: \(session.paneLayout)")
        }
        session.paneFractions[colSplitID] = 0.35

        session.splitPane(.rows)
        session.open([d])
        guard case .split(_, .columns, _, .split(let rowSplitID, .rows, _, _)) = session.paneLayout else {
            return XCTFail("expected nested row split: \(session.paneLayout)")
        }
        session.paneFractions[rowSplitID] = 0.7

        // Focus left pane and switch it to a.txt.
        session.focusPane(leftID, keyboard: false)
        let aIndex = try XCTUnwrap(session.documents.firstIndex { $0.name == "a.txt" })
        session.activate(aIndex)

        // Round-trip through EditorWorkspace (relative paths) and JSON.
        let snapshot = session.sessionSnapshot()
        XCTAssertNotNil(snapshot.paneLayout)
        let workspaceURL = scratchRoot.appendingPathComponent("test.lava-workspace")
        let data = try EditorWorkspace.encode(snapshot, at: workspaceURL)
        let decoded = try EditorWorkspace.decode(data, at: workspaceURL)

        let restored = EditorSession()
        restored.applySession(decoded, revealActive: false)

        XCTAssertTrue(restored.isSplit)
        XCTAssertEqual(restored.panes.count, 3)
        guard case .split(let rColID, .columns, .pane(let rLeft),
                          .split(let rRowID, .rows, .pane(let rTopRight), .pane(let rBottomRight))) = restored.paneLayout
        else {
            return XCTFail("unexpected restored layout: \(restored.paneLayout)")
        }
        XCTAssertEqual(restored.paneFractions[rColID] ?? 0, 0.35, accuracy: 0.001)
        XCTAssertEqual(restored.paneFractions[rRowID] ?? 0, 0.7, accuracy: 0.001)
        XCTAssertEqual(restored.focusedPaneID, rLeft)
        XCTAssertEqual(restored.active.name, "a.txt")

        let leftPane = try XCTUnwrap(restored.pane(rLeft))
        let topRightPane = try XCTUnwrap(restored.pane(rTopRight))
        let bottomRightPane = try XCTUnwrap(restored.pane(rBottomRight))
        XCTAssertEqual(names(restored, leftPane), ["a.txt", "b.txt"])
        XCTAssertEqual(names(restored, topRightPane), ["b.txt", "c.txt"])
        XCTAssertEqual(names(restored, bottomRightPane), ["c.txt", "d.txt"])
        XCTAssertEqual(restored.document(in: leftPane)?.name, "a.txt")
        XCTAssertEqual(restored.document(in: topRightPane)?.name, "c.txt")
        XCTAssertEqual(restored.document(in: bottomRightPane)?.name, "d.txt")

        // Every visible pane's active document is loaded on restore.
        for pane in restored.panes {
            let doc = try XCTUnwrap(restored.document(in: pane))
            XCTAssertTrue(doc.isLoaded, "\(doc.name) should be loaded for visible pane")
        }
    }

    func testApplyingSinglePaneSessionResetsPreviousSplit() throws {
        let session = try session()
        session.splitPane(.columns)
        XCTAssertTrue(session.isSplit)

        let single = EditorSessionSnapshot(files: [.init(path: try file("only.txt").path)])
        session.applySession(single, revealActive: false)
        XCTAssertFalse(session.isSplit)
        XCTAssertEqual(session.panes.count, 1)
        XCTAssertTrue(session.paneFractions.isEmpty)
        XCTAssertEqual(session.active.name, "only.txt")
    }

    // MARK: Dragging tabs between panes

    func testATabMovedToAnotherPaneLeavesItsOwn() throws {
        let session = try session()
        let left = session.focusedPane
        session.splitPane(.columns)
        let right = session.focusedPane
        let a = try XCTUnwrap(session.documents.first { $0.name == "a.txt" })
        session.focusPane(left.id)
        session.moveTab(a.id, from: left.id, to: right.id, at: 0)
        XCTAssertEqual(names(session, left), ["b.txt"])
        XCTAssertEqual(names(session, right), ["a.txt", "b.txt"])
        XCTAssertEqual(session.focusedPaneID, right.id, "the pane it went to has the focus")
        XCTAssertEqual(session.active.name, "a.txt")
    }

    func testMovingAPanesLastTabClosesThePane() throws {
        let session = try session()
        let left = session.focusedPane
        session.splitPane(.columns)
        let right = session.focusedPane
        let b = session.active.id
        // The right pane has only b; moving it out leaves nothing there.
        session.moveTab(b, from: right.id, to: left.id)
        XCTAssertFalse(session.isSplit)
        XCTAssertEqual(session.focusedPaneID, left.id)
        XCTAssertEqual(session.documents.count, 2, "no file was closed")
    }

    func testATabDroppedOnAnEdgeSplitsThatPane() throws {
        let session = try session()
        let pane = session.focusedPane
        let a = try XCTUnwrap(session.documents.first { $0.name == "a.txt" })
        session.splitOff(a.id, from: pane.id, beside: pane.id, on: .left)
        XCTAssertTrue(session.isSplit)
        let added = session.focusedPane
        XCTAssertNotEqual(added.id, pane.id)
        XCTAssertEqual(names(session, added), ["a.txt"])
        XCTAssertEqual(names(session, pane), ["b.txt"])
        // On the left edge: the new pane comes first.
        XCTAssertEqual(session.paneLayout.paneIDs, [added.id, pane.id])
        guard case .split(_, let axis, _, _) = session.paneLayout else { return XCTFail("not split") }
        XCTAssertEqual(axis, .columns)

        session.splitOff(a.id, from: added.id, beside: pane.id, on: .bottom)
        XCTAssertEqual(session.panes.count, 2, "the pane it left, now empty, closed")
        XCTAssertEqual(session.paneLayout.paneIDs.first, pane.id)
        XCTAssertEqual(names(session, session.focusedPane), ["a.txt"])
    }

    func testThePaneATabLeftShowsItsNeighbourRead() throws {
        let session = EditorSession()
        session.open([try file("a.txt", "a\n"), try file("b.txt", "b\n"), try file("c.txt", "c\n")])
        let pane = session.focusedPane
        let c = session.active.id
        session.splitOff(c, from: pane.id, beside: pane.id, on: .right)
        let shown = try XCTUnwrap(session.document(in: pane))
        XCTAssertEqual(shown.name, "b.txt")
        XCTAssertTrue(shown.isLoaded, "never in front before the drag, and in front now")
        XCTAssertEqual(shown.text, "b\n")
    }
}
