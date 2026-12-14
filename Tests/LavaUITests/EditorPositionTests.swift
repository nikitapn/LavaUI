import CxxCanvas
import XCTest

@testable import LavaUI

/// `EditorController.position()` / `restore(_:)` — what a document switcher
/// needs to make coming back to a log feel like coming back to it.
final class EditorPositionTests: XCTestCase {
    private static let viewport: (w: Float, h: Float) = (600, 400)

    private var editor: Editor!
    private var host: LayoutHost!

    private static let longText = (1...400).map { "line \($0)" }.joined(separator: "\n")
    private static let shortText = "one\ntwo\nthree"

    override func setUpWithError() throws {
        try super.setUpWithError()
        editor = try XCTUnwrap(
            Editor.openClient(width: Self.viewport.w, height: Self.viewport.h),
            "client engine failed to open"
        )
        XCTAssertNotNil(
            FontStore.bootstrap(assetsRoot: LavaResources.root, pixelSize: 16, into: editor),
            "default face failed to load"
        )
        host = LayoutHost()
    }

    override func tearDown() {
        host = nil
        editor = nil
        super.tearDown()
    }

    private func settle(text: Binding<String>, controller: EditorController, isReadOnly: Bool = false, wraps: Bool = false) {
        host.setRoot(EditorView(text: text, isReadOnly: isReadOnly, wraps: wraps, visibleLines: 10, controller: controller))
        _ = host.calculateLayout(width: Self.viewport.w, height: Self.viewport.h)
        guard let root = host.rootNode else { return }
        let list = DrawList(editor: editor)
        list.clear()
        list.emitTree(root, viewportW: Self.viewport.w, viewportH: Self.viewport.h)
    }

    private func leaf() throws -> LeafNode {
        func walk(_ node: any AnyViewNode) -> LeafNode? {
            if let leaf = node as? LeafNode, leaf.kind == .editor { return leaf }
            for child in node.childNodes {
                if let hit = walk(child) { return hit }
            }
            return nil
        }
        return try XCTUnwrap(walk(try XCTUnwrap(host.rootNode)))
    }

    func testPositionReportsWhereTheEditorIs() throws {
        var text = Self.longText
        let controller = EditorController()
        settle(text: Binding(get: { text }, set: { text = $0 }), controller: controller)

        controller.reveal(line: 200)
        let position = try XCTUnwrap(controller.position())

        XCTAssertGreaterThan(position.scrollY, 0, "revealing line 200 scrolled nothing")
        // `reveal` selects the line, so the two ends straddle it.
        XCTAssertLessThan(position.anchor, position.focus)
        let line = try leaf().editing.layout.rows[199]
        XCTAssertEqual(position.anchor, line.lowerBound)
    }

    func testRestoreSurvivesTheBufferBeingSwappedOut() throws {
        var text = Self.longText
        let binding = Binding(get: { text }, set: { text = $0 })
        let controller = EditorController()
        settle(text: binding, controller: controller)

        controller.reveal(line: 200)
        let saved = try XCTUnwrap(controller.position())

        // Away: a different document in the same editor.
        text = Self.shortText
        settle(text: binding, controller: controller)
        XCTAssertEqual(try leaf().scrollY, 0, "a short buffer cannot be scrolled")

        // And back. The restore is queued now and applied by the reconcile
        // that puts the long text back — never before it.
        text = Self.longText
        controller.restore(saved)
        settle(text: binding, controller: controller)

        let restored = try XCTUnwrap(controller.position())
        XCTAssertEqual(restored.scrollY, saved.scrollY, accuracy: 0.5)
        XCTAssertEqual(restored.anchor, saved.anchor)
        XCTAssertEqual(restored.focus, saved.focus)
    }

    /// The buffer a position is restored into is not always the one it came
    /// from — a log gets truncated and rotated between sessions.
    func testRestoreClampsToTheBufferItLandsIn() throws {
        var text = Self.shortText
        let controller = EditorController()
        controller.restore(EditorPosition(scrollX: 0, scrollY: 9_000, anchor: 5_000, focus: 6_000))
        settle(text: Binding(get: { text }, set: { text = $0 }), controller: controller)

        let position = try XCTUnwrap(controller.position())
        XCTAssertEqual(position.anchor, Self.shortText.count)
        XCTAssertEqual(position.focus, Self.shortText.count)
        XCTAssertEqual(position.scrollY, 0, accuracy: 0.01)
    }

    /// A restore queued before the editor exists is held, not dropped — the
    /// same contract `reveal(line:)` has, and what a workspace opened into a
    /// collapsed pane depends on.
    func testRestoreQueuedBeforeMountIsApplledOnMount() throws {
        var text = Self.longText
        let controller = EditorController()
        controller.restore(EditorPosition(scrollX: 0, scrollY: 120, anchor: 30, focus: 30))
        XCTAssertNil(controller.position(), "nothing is mounted yet")

        settle(text: Binding(get: { text }, set: { text = $0 }), controller: controller)
        let position = try XCTUnwrap(controller.position())
        XCTAssertEqual(position.scrollY, 120, accuracy: 0.5)
        XCTAssertEqual(position.focus, 30)
    }
    /// A search hit or a definition landed on from another document is
    /// centred, as Vim's `zz` puts it — resolved as the destination is laid
    /// out, so no frame shows it at the top of the view first.
    func testACentredRestorePutsItsRowInTheMiddle() throws {
        var text = Self.shortText
        let binding = Binding(get: { text }, set: { text = $0 })
        let controller = EditorController()
        settle(text: binding, controller: controller)

        text = Self.longText
        let target = try XCTUnwrap(Self.longText.range(of: "line 200\n")).lowerBound
        let offset = Self.longText.distance(from: Self.longText.startIndex, to: target)
        controller.restore(EditorPosition(anchor: offset, focus: offset, topOffset: offset), centred: true)
        settle(text: binding, controller: controller)

        let leaf = try leaf()
        let lineHeight = try XCTUnwrap(leaf.font ?? FontStore.default).lineHeight
        let row = leaf.editing.layout.rowIndex(ofOffset: offset)
        let visible = leaf.viewportHeight - leaf.textInset * 2
        let y = leaf.screenY(ofRow: row, lineHeight: lineHeight)
        XCTAssertEqual(y, (visible - lineHeight) / 2, accuracy: lineHeight, "line 200 is mid-view")
        XCTAssertTrue(controller.isOnScreen(offset, key: AnyHashable(Optional<Int>.none)) == false,
                      "an editor with no state key shows no keyed document")

        // A plain restore of the same position still puts it at the top.
        controller.restore(EditorPosition(anchor: offset, focus: offset, topOffset: offset))
        settle(text: binding, controller: controller)
        XCTAssertEqual(leaf.screenY(ofRow: row, lineHeight: lineHeight), 0, accuracy: 0.5)
    }

    /// What `select` asks before moving the view: is the destination in the
    /// document shown, and on screen.
    func testIsOnScreenAsksAboutTheShownDocument() throws {
        let text = Self.longText
        let controller = EditorController()
        let store = EditorStateStore()
        func show(_ key: Int) {
            host.setRoot(EditorView(text: .constant(text), visibleLines: 10, controller: controller,
                                    stateStore: store, stateKey: key))
            _ = host.calculateLayout(width: Self.viewport.w, height: Self.viewport.h)
            if let root = host.rootNode {
                let list = DrawList(editor: editor)
                list.clear()
                list.emitTree(root, viewportW: Self.viewport.w, viewportH: Self.viewport.h)
            }
        }
        show(1)
        let line3 = Self.longText.distance(from: Self.longText.startIndex,
                                           to: try XCTUnwrap(Self.longText.range(of: "line 3\n")).lowerBound)
        let line300 = Self.longText.distance(from: Self.longText.startIndex,
                                             to: try XCTUnwrap(Self.longText.range(of: "line 300\n")).lowerBound)
        XCTAssertTrue(controller.isOnScreen(line3, key: 1))
        XCTAssertFalse(controller.isOnScreen(line300, key: 1), "below the view")
        XCTAssertFalse(controller.isOnScreen(line3, key: 2), "another document")
    }

    /// Jumping between two matches already on screen re-opens the active
    /// document (queuing a `restore` of its stashed position) and then calls
    /// `reveal(range:)` directly. The next reconcile must not snap the
    /// selection back to the stashed position.
    func testRevealRangeClearsPendingRestore() throws {
        var text = Self.longText
        let binding = Binding(get: { text }, set: { text = $0 })
        let controller = EditorController()
        settle(text: binding, controller: controller)

        let match1Start = Self.longText.distance(
            from: Self.longText.startIndex,
            to: try XCTUnwrap(Self.longText.range(of: "line 3\n")).lowerBound
        )
        let match2Start = Self.longText.distance(
            from: Self.longText.startIndex,
            to: try XCTUnwrap(Self.longText.range(of: "line 5\n")).lowerBound
        )
        let match1 = match1Start..<(match1Start + 6)
        let match2 = match2Start..<(match2Start + 6)

        XCTAssertTrue(controller.reveal(range: match1))
        settle(text: binding, controller: controller)
        let stashed = try XCTUnwrap(controller.position())

        // Mirrors `EditorSession.open` + `EditorSession.select` on the same file:
        controller.restore(stashed)
        XCTAssertTrue(controller.reveal(range: match2))
        XCTAssertEqual(controller.requestedPosition?.anchor, match2.lowerBound)
        XCTAssertEqual(controller.requestedPosition?.focus, match2.upperBound)

        // The body pass scheduled by `restore` must not overwrite `match2`.
        settle(text: binding, controller: controller)
        let after = try XCTUnwrap(controller.position())
        XCTAssertEqual(after.anchor, match2.lowerBound)
        XCTAssertEqual(after.focus, match2.upperBound)
    }

    func testWrappedPositionRestoresIntoFreshEditor() throws {
        let oldBudget = LeafNode.wrapBudget
        LeafNode.wrapBudget = 0 // The destination must work before background wrapping finishes.
        defer { LeafNode.wrapBudget = oldBudget }
        var text = (0..<1000).map { "Line \($0) " + String(repeating: "wrapped text ", count: 30) }
            .joined(separator: "\n")
        let binding = Binding(get: { text }, set: { text = $0 })
        let original = EditorController()
        settle(text: binding, controller: original, wraps: true)
        original.reveal(line: 700)
        settle(text: binding, controller: original, wraps: true)
        let node = try leaf()
        node.scrollY += Double(FontStore.default?.lineHeight ?? 20) * 2.25
        settle(text: binding, controller: original, wraps: true)
        let saved = try XCTUnwrap(original.position())
        XCTAssertGreaterThan(saved.topOffset ?? 0, 100_000)

        // A different process starts without a wrap cache or a previous viewport.
        host = LayoutHost()
        let restored = EditorController()
        restored.restore(try JSONDecoder().decode(EditorPosition.self, from: JSONEncoder().encode(saved)))
        settle(text: binding, controller: restored, wraps: true)
        let position = try XCTUnwrap(restored.position())
        XCTAssertEqual(position.topOffset, saved.topOffset)
        XCTAssertEqual(position.topFraction ?? 0, saved.topFraction ?? 0, accuracy: 0.01)
        XCTAssertEqual(position.anchor, saved.anchor)
        XCTAssertEqual(position.focus, saved.focus)
    }

    func testCaretDepartureAfterScrollingRestoresFirstClicksViewport() throws {
        let binding = Binding.constant(Self.longText)
        let controller = EditorController()
        settle(text: binding, controller: controller)
        let node = try leaf()
        var departures: [EditorPosition] = []
        node.onCaretDeparture = { departures.append($0) }
        defer { FocusManager.clear() }
        func click(_ y: Float) {
            node.onClickLocal?(100, y, 0, 0, 0, 0)
            PointerCapture.release()
        }
        let height = try XCTUnwrap(FontStore.default).lineHeight
        node.scrollBy(20 * height, lineHeight: height)
        click(50)
        let first = try XCTUnwrap(controller.position())
        node.scrollBy(60 * height, lineHeight: height)
        node.scrollBy(20 * height, lineHeight: height)
        XCTAssertEqual(controller.navigationPosition, first)
        XCTAssertGreaterThan(try XCTUnwrap(controller.position()).scrollY, first.scrollY)
        click(90)
        let second = try XCTUnwrap(controller.position())
        XCTAssertGreaterThan(second.focus, first.focus)
        XCTAssertGreaterThan(second.scrollY, first.scrollY)
        XCTAssertEqual(departures.count, 2)
        let back = try XCTUnwrap(departures.last)
        XCTAssertEqual(back, first)
        controller.restore(back)
        settle(text: binding, controller: controller)
        XCTAssertEqual(controller.position(), first)
    }

    func testKeyboardCaretHistoryCoalescesAndIgnoresEditsAndRestores() throws {
        var text = Self.longText
        let binding = Binding(get: { text }, set: { text = $0 })
        let controller = EditorController()
        settle(text: binding, controller: controller)
        let node = try leaf()
        var origins: [Int] = []
        node.onCaretDeparture = { origins.append($0.focus) }
        node.focusSelf(binding: binding, onSubmit: nil)
        defer { FocusManager.clear() }

        FocusManager.handle(KeyEvent(key: KeyCode.left, mods: 0))
        XCTAssertTrue(origins.isEmpty)
        for _ in 0..<30 { FocusManager.handle(KeyEvent(key: KeyCode.right, mods: 0)) }
        XCTAssertEqual(origins, [0])
        FocusManager.handle(character: "x")
        XCTAssertEqual(origins, [0])
        FocusManager.handle(KeyEvent(key: KeyCode.left, mods: 0))
        XCTAssertEqual(origins, [0, 31])
        controller.reveal(line: 80)
        let afterReveal = try XCTUnwrap(controller.position()).focus
        FocusManager.handle(KeyEvent(key: KeyCode.home, mods: KeyMods.control))
        XCTAssertEqual(origins, [0, 31, afterReveal])
    }

    func testOldSavedPositionsStillDecode() throws {
        let data = Data(#"{"scrollX":0,"scrollY":120,"anchor":30,"focus":30}"#.utf8)
        let position = try JSONDecoder().decode(EditorPosition.self, from: data)
        XCTAssertNil(position.topOffset)
        XCTAssertEqual(position.scrollY, 120)
    }

    func testReadOnlyBlocksEditsButAllowsSelectionAndCopy() throws {
        var text = Self.shortText
        let binding = Binding(get: { text }, set: { text = $0 })
        let controller = EditorController()
        settle(text: binding, controller: controller, isReadOnly: true)
        let node = try leaf()
        node.focusSelf(binding: binding, onSubmit: nil)
        defer { FocusManager.clear() }

        var copied = ""
        let oldReader = ClipboardBridge.reader
        let oldWriter = ClipboardBridge.writer
        ClipboardBridge.reader = { "replacement" }
        ClipboardBridge.writer = { copied = $0 }
        defer {
            ClipboardBridge.reader = oldReader
            ClipboardBridge.writer = oldWriter
        }

        FocusManager.handle(KeyEvent(key: KeyCode.a, mods: KeyMods.control))
        FocusManager.handle(KeyEvent(key: KeyCode.c, mods: KeyMods.control))
        XCTAssertEqual(copied, text)
        FocusManager.handle(character: "x")
        for key in [KeyCode.backspace, KeyCode.delete, KeyCode.enter, KeyCode.tab] {
            FocusManager.handle(KeyEvent(key: key, mods: 0))
        }
        for key in [KeyCode.x, KeyCode.v, KeyCode.z, KeyCode.y] {
            FocusManager.handle(KeyEvent(key: key, mods: KeyMods.control))
        }
        XCTAssertEqual(controller.replace([0..<3], with: "changed"), 0)
        XCTAssertEqual(node.editing.text, Self.shortText)
        XCTAssertEqual(text, Self.shortText)

        FocusManager.handle(KeyEvent(key: KeyCode.home, mods: KeyMods.control))
        XCTAssertEqual(controller.position()?.focus, 0)
        // The same mounted editor can become editable again.
        settle(text: binding, controller: controller)
        FocusManager.handle(character: "x")
        XCTAssertEqual(text, "x" + Self.shortText)
    }


    /// `followsEnd`: a buffer replaced from outside with a longer one follows
    /// its end when the reader was there, and keeps its place otherwise.
    func testFollowsEndOnlyFromTheEnd() throws {
        var text = Self.longText
        let binding = Binding(get: { text }, set: { text = $0 })
        let controller = EditorController()
        func show(follows: Bool) {
            host.setRoot(EditorView(text: binding, visibleLines: 10, controller: controller, followsEnd: follows))
            _ = host.calculateLayout(width: Self.viewport.w, height: Self.viewport.h)
            guard let root = host.rootNode else { return }
            let list = DrawList(editor: editor)
            list.clear()
            list.emitTree(root, viewportW: Self.viewport.w, viewportH: Self.viewport.h)
        }
        var lines = 400
        func grow() {
            text += "\n" + ((lines + 1)...(lines + 50)).map { "line \($0)" }.joined(separator: "\n")
            lines += 50
        }
        func end() throws -> Int { try leaf().editing.layout.rows.last?.upperBound ?? 0 }
        /// A plain caret at the end, scrolled there.
        func caretAtEnd() throws {
            controller.reveal(line: lines)
            show(follows: true)
            let at = try end()
            controller.restore(EditorPosition(scrollY: try XCTUnwrap(controller.position()).scrollY, anchor: at, focus: at))
            show(follows: true)
        }

        // At the end with a caret: followed, and the caret goes with the end.
        // A restore queued with the text, as a reload from disk does, does
        // not pull it back.
        show(follows: true)
        try caretAtEnd()
        XCTAssertTrue(try leaf().showsEnd())
        let kept = try XCTUnwrap(controller.position())
        XCTAssertNotNil(kept.topOffset)
        grow()
        controller.restore(kept)
        show(follows: true)
        XCTAssertTrue(try leaf().showsEnd(), "at the end: followed")
        XCTAssertEqual(controller.position()?.focus, try end(), "caret at the new end")

        // At the end with a selection: followed, and the selection kept.
        controller.reveal(line: lines)
        show(follows: true)
        let selected = try XCTUnwrap(controller.position())
        XCTAssertNotEqual(selected.anchor, selected.focus, "reveal(line:) selects the line")
        grow()
        show(follows: true)
        XCTAssertTrue(try leaf().showsEnd(), "followed with a selection")
        let after = try XCTUnwrap(controller.position())
        XCTAssertEqual(after.anchor, selected.anchor)
        XCTAssertEqual(after.focus, selected.focus)

        // Scrolled up: left alone, selection and all.
        controller.reveal(line: 10)
        show(follows: true)
        let scrolled = try XCTUnwrap(controller.position())
        grow()
        show(follows: true)
        XCTAssertFalse(try leaf().showsEnd(), "scrolled up: left alone")
        let still = try XCTUnwrap(controller.position())
        XCTAssertEqual(still.scrollY, scrolled.scrollY, accuracy: 0.5)
        XCTAssertEqual(still.anchor, scrolled.anchor)
        XCTAssertEqual(still.focus, scrolled.focus)

        // Off, the default: at the end, and still not followed.
        try caretAtEnd()
        show(follows: false)
        grow()
        show(follows: false)
        XCTAssertFalse(try leaf().showsEnd(), "followed without being asked to")
    }
}
