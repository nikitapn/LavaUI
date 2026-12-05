import CxxCanvas
import XCTest

@testable import LavaUI

/// `ShapedRun.columns()` answers in one pass what `caretX(for:)` and
/// `index(_:offsetBy:)` answer a column at a time, and the editor draws every
/// row through it now — so it must agree with them exactly, ligatures,
/// combining marks and clusters included.
final class ShapedRunColumnsTests: XCTestCase {
    private var font: UIFont!

    override func setUpWithError() throws {
        try super.setUpWithError()
        let editor = try XCTUnwrap(
            Editor.openClient(width: 400, height: 200), "client engine failed to open"
        )
        font = try XCTUnwrap(
            FontStore.bootstrap(assetsRoot: LavaResources.root, pixelSize: 16, into: editor),
            "default face failed to load"
        )
    }

    override func tearDown() {
        font = nil
        super.tearDown()
    }

    func testColumnsAgreeWithTheOneAtATimeAnswers() {
        for line in ["", "plain ascii", "\tfi ffi -> != ===", "cafe\u{301} na\u{EF}ve", "👩‍👩‍👧 family", "שלום abc"] {
            let run = font.shapedRun(line)
            let columns = run.columns()
            XCTAssertEqual(columns.count, line.count, line)
            for column in 0...line.count {
                let index = line.index(line.startIndex, offsetBy: column)
                XCTAssertEqual(columns.indices[column], index, "\(line) @ \(column)")
                XCTAssertEqual(columns.caretX(column), run.caretX(for: index), "\(line) @ \(column)")
            }
            XCTAssertEqual(String(columns.slice(line, 1..<3)), String(line.dropFirst().prefix(2)), line)
        }
    }

    func testFirstColumnAtOrAfterAPosition() {
        let run = font.shapedRun("abcdefghij")
        let columns = run.columns()
        XCTAssertEqual(columns.firstColumn(atOrAfter: -5), 0)
        XCTAssertEqual(columns.firstColumn(atOrAfter: columns.caretX(3)), 3)
        XCTAssertEqual(columns.firstColumn(atOrAfter: columns.caretX(3) + 0.5), 4)
        XCTAssertEqual(columns.firstColumn(atOrAfter: 10_000), 10)
    }
}
