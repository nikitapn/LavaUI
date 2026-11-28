import XCTest

@testable import LavaUI

/// How a tooltip breaks its text into lines: its own lines wrapped, blank
/// ones kept between paragraphs, and a long one cut with "…".
final class TooltipLinesTests: XCTestCase {
    /// Stands in for the font: wraps every 10 characters.
    private func wrap(_ line: String) -> [String] {
        stride(from: 0, to: line.count, by: 10).map { start in
            let from = line.index(line.startIndex, offsetBy: start)
            let to = line.index(from, offsetBy: min(10, line.count - start))
            return String(line[from..<to])
        }
    }

    func testAShortTipIsOneLine() {
        XCTAssertEqual(DrawList.tooltipLines("Close Tab", maxLines: 16, wrap: wrap), ["Close Tab"])
    }

    func testParagraphsWrapAndKeepTheirBlankLine() {
        let lines = DrawList.tooltipLines("subject\n\nbody that is long\n", maxLines: 16, wrap: wrap)
        XCTAssertEqual(lines, ["subject", "", "body that ", "is long"])
    }

    func testALongTipIsCutWithAnEllipsis() {
        let text = (1...30).map { "line \($0)" }.joined(separator: "\n")
        let lines = DrawList.tooltipLines(text, maxLines: 4, wrap: wrap)
        XCTAssertEqual(lines, ["line 1", "line 2", "line 3", "line 4…"])
    }
}
