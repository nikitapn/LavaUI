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
}
