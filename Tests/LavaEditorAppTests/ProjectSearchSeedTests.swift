import XCTest
@testable import LavaEditorApp

/// Ctrl+Shift+F with text selected searches for it (`showProjectSearch`).
final class ProjectSearchSeedTests: XCTestCase {
    func testTheSelectionOnOneLineIsTheQuery() {
        let text = "let émoji = 1\nsecond line"
        XCTAssertEqual(EditorSession.searchQuery(selecting: 4, 9, in: text), "émoji")
        XCTAssertEqual(EditorSession.searchQuery(selecting: 9, 4, in: text), "émoji", "either direction")
        XCTAssertNil(EditorSession.searchQuery(selecting: 4, 4, in: text), "a caret is no query")
        XCTAssertNil(EditorSession.searchQuery(selecting: 4, 20, in: text), "across lines")
        XCTAssertNil(EditorSession.searchQuery(selecting: 3, 4, in: text), "blank")
        XCTAssertNil(EditorSession.searchQuery(selecting: 0, 99, in: text), "past the end")
        XCTAssertNil(EditorSession.searchQuery(selecting: 0, 501, in: String(repeating: "a", count: 600)))
    }

    func testARegexSearchGetsTheSelectionEscaped() {
        XCTAssertEqual(EditorSession.regexEscaped("a.b(c)*[d]{2}|^$+?\\"), #"a\.b\(c\)\*\[d\]\{2\}\|\^\$\+\?\\"#)
        XCTAssertEqual(EditorSession.regexEscaped("plain_word"), "plain_word")
    }
}
