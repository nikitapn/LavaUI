import CxxCanvas
import XCTest

@testable import LavaUI

/// The ticks along the editor's scrollbar: where in the file each is, at
/// the thumb's scale, in its lane, merged and kept between frames.
final class EditorOverviewMarksTests: XCTestCase {
    private func leaf(in node: any AnyViewNode) -> LeafNode? {
        if let leaf = node as? LeafNode, leaf.showsOverviewMarks { return leaf }
        for child in node.childNodes { if let found = leaf(in: child) { return found } }
        return nil
    }

    func testMarksSitWhereTheirLinesAreInTheWholeFile() throws {
        let editor = try XCTUnwrap(Editor.openClient(width: 400, height: 200))
        let font = try XCTUnwrap(FontStore.bootstrap(assetsRoot: LavaResources.root, pixelSize: 16, into: editor))
        // 200 lines in a box that shows a few: the bar is there.
        let source = (0..<200).map { "line \($0)" }.joined(separator: "\n")
        let error = source.range(of: "line 150")!
        let offset = source.distance(from: source.startIndex, to: error.lowerBound)
        let host = LayoutHost()
        host.setRoot(VStack(width: .pt(400), height: .pt(200), padding: 0) {
            EditorView(
                text: .constant(source), font: font, showLineNumbers: false,
                decorations: [EditorDecoration(range: offset..<(offset + 4), severity: .error)],
                lineMarks: [EditorLineMark(lines: 50..<60, bar: .green)],
                overviewMarks: true
            )
            .flexGrow(1)
        })
        _ = host.calculateLayout(width: 400, height: 200)
        let root = try XCTUnwrap(host.rootNode)
        let list = DrawList(editor: editor)
        list.clear()
        list.emitTree(root, viewportW: 400, viewportH: 200)
        let node = try XCTUnwrap(leaf(in: root))
        let track = try XCTUnwrap(node.verticalScrollbar(font: font)).track
        let marks = node.overviewMarks(font: font, track: track)

        let change = try XCTUnwrap(marks.first { $0.lane == .left })
        let problem = try XCTUnwrap(marks.first { $0.lane == .right })
        // A quarter of the way down, ten lines tall; three quarters down.
        XCTAssertEqual(change.y / track, 0.25, accuracy: 0.02)
        XCTAssertEqual(change.h / track, 0.05, accuracy: 0.01)
        XCTAssertEqual(problem.y / track, 0.75, accuracy: 0.02)
        XCTAssertGreaterThanOrEqual(problem.h, 2, "a single line still shows")
        XCTAssertEqual(marks.count, 2)
        // Unchanged inputs: the same answer, from the cache.
        XCTAssertEqual(node.overviewMarks(font: font, track: track), marks)
    }

    func testOverviewMarksAlignWithDisplayedRowsWhenSectionsAreFolded() throws {
        let editor = try XCTUnwrap(Editor.openClient(width: 400, height: 200))
        let font = try XCTUnwrap(FontStore.bootstrap(assetsRoot: LavaResources.root, pixelSize: 16, into: editor))
        // 200 lines with a change at lines 150..<160 (75% down when unfolded).
        let source = (0..<200).map { "line \($0)" }.joined(separator: "\n")
        let host = LayoutHost()
        host.setRoot(VStack(width: .pt(400), height: .pt(200), padding: 0) {
            EditorView(
                text: .constant(source), font: font, showLineNumbers: false,
                lineMarks: [EditorLineMark(lines: 150..<160, bar: .green)],
                overviewMarks: true
            )
            .flexGrow(1)
        })
        _ = host.calculateLayout(width: 400, height: 200)
        let root = try XCTUnwrap(host.rootNode)
        let list = DrawList(editor: editor)
        list.clear()
        list.emitTree(root, viewportW: 400, viewportH: 200)
        let node = try XCTUnwrap(leaf(in: root))
        let track = try XCTUnwrap(node.verticalScrollbar(font: font)).track

        let unfolded = try XCTUnwrap(node.overviewMarks(font: font, track: track).first { $0.lane == .left })
        XCTAssertEqual(unfolded.y / track, 0.75, accuracy: 0.02)
        XCTAssertEqual(unfolded.h / track, 0.05, accuracy: 0.01)

        // Collapse 100 lines above the edit: 100 visible lines remain, so
        // lines 150..<160 now sit at visible rows 50..<60 (50% down, 10% tall).
        node.foldedLines = [10..<110]
        let folded = try XCTUnwrap(node.overviewMarks(font: font, track: track).first { $0.lane == .left })
        XCTAssertEqual(folded.y / track, 0.50, accuracy: 0.02)
        XCTAssertEqual(folded.h / track, 0.10, accuracy: 0.02)

        // Expanding restores the original position and invalidates the cache.
        node.foldedLines = []
        let restored = try XCTUnwrap(node.overviewMarks(font: font, track: track).first { $0.lane == .left })
        XCTAssertEqual(restored.y / track, 0.75, accuracy: 0.02)
    }

    func testPageDownAndPageUpSkipCollapsedSections() throws {
        let editor = try XCTUnwrap(Editor.openClient(width: 400, height: 200))
        let font = try XCTUnwrap(FontStore.bootstrap(assetsRoot: LavaResources.root, pixelSize: 16, into: editor))
        var source = (0..<120).map { "line \($0)" }.joined(separator: "\n")
        let binding = Binding(get: { source }, set: { source = $0 })
        let view = EditorView(
            text: binding,
            font: font, showLineNumbers: false,
            foldedLines: [3..<83]
        )
        let node = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        node.viewportWidth = 400
        node.viewportHeight = font.lineHeight * 10
        node.editing.setCursor(node.editing.text.startIndex)
        node.focusSelf(binding: binding, onSubmit: nil)
        defer { FocusManager.resignFocus(node.id) }

        let down = KeyEvent(key: KeyCode.pageDown, mods: 0)
        let up = KeyEvent(key: KeyCode.pageUp, mods: 0)

        // Page Down from row 0 skips the 80 folded rows (3..<83) and lands on a visible row.
        XCTAssertTrue(FocusManager.handle(down))
        let afterDown = node.editing.layout.rowIndex(ofOffset: node.focusOffset())
        XCTAssertFalse(node.rowFolds.isHidden(afterDown), "caret must stay on a visible row, got \(afterDown)")
        XCTAssertGreaterThanOrEqual(afterDown, 83)

        // Page Up from below the collapsed section skips back past it onto a visible row.
        XCTAssertTrue(FocusManager.handle(up))
        let afterUp = node.editing.layout.rowIndex(ofOffset: node.focusOffset())
        XCTAssertFalse(node.rowFolds.isHidden(afterUp), "caret must stay on a visible row, got \(afterUp)")
        XCTAssertEqual(afterUp, 0)

        // A trailing collapsed section must not trap Page Down inside hidden rows.
        node.foldedLines = [5..<120]
        XCTAssertTrue(FocusManager.handle(down))
        let trailing1 = node.editing.layout.rowIndex(ofOffset: node.focusOffset())
        XCTAssertEqual(trailing1, 4)
        XCTAssertTrue(FocusManager.handle(down))
        let trailing2 = node.editing.layout.rowIndex(ofOffset: node.focusOffset())
        XCTAssertEqual(trailing2, 4)
    }
}
