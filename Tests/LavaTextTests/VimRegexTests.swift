import XCTest
@testable import LavaText

/// The engine on its own. What `:s` does with it is checked against Neovim
/// in `VimReferenceTests`; this covers what fixtures do not reach.
final class VimRegexTests: XCTestCase {
    private func ranges(_ pattern: String, _ text: String, ignoreCase: Bool = false) throws -> [Range<Int>] {
        try VimRegex(pattern, ignoreCase: ignoreCase).matches(in: text).map(\.range)
    }

    func testMagicLevelsReadTheSameCharactersDifferently() throws {
        XCTAssertEqual(try ranges("a.c", "abc a.c"), [0..<3, 4..<7])
        XCTAssertEqual(try ranges("\\Va.c", "abc a.c"), [4..<7])
        XCTAssertEqual(try ranges("\\Ma\\.c", "abc a.c"), [0..<3, 4..<7])
        XCTAssertEqual(try ranges("\\v(ab)+", "ababx"), [0..<4])
        XCTAssertEqual(try ranges("(ab)", "(ab) ab"), [0..<4], "magic: ( is a character")
        XCTAssertEqual(try ranges("a\\{2}", "aaaaa"), [0..<2, 2..<4])
        XCTAssertEqual(try ranges("\\va{2}", "aaaaa"), [0..<2, 2..<4])
    }

    func testClassesAnchorsAndWordEdges() throws {
        XCTAssertEqual(try ranges("\\<is\\>", "is this is"), [0..<2, 8..<10])
        XCTAssertEqual(try ranges("^\\s*x", "  x\n x\nyx"), [0..<3, 4..<6])
        XCTAssertEqual(try ranges("x$", "x x\nx"), [2..<3, 4..<5])
        XCTAssertEqual(try ranges("[[:digit:]]\\+", "a12b3"), [1..<3, 4..<5])
        XCTAssertEqual(try ranges("[^ ]\\+", "ab cd"), [0..<2, 3..<5])
        XCTAssertEqual(try ranges("[^a]", "a\nb"), [2..<3], "a negated set does not match a line break")
        XCTAssertEqual(try ranges("\\cABC", "abc ABC"), [0..<3, 4..<7])
        XCTAssertEqual(try ranges("abc", "abc ABC", ignoreCase: true), [0..<3, 4..<7])
        XCTAssertEqual(try ranges("\\Cabc", "abc ABC", ignoreCase: true), [0..<3], "\\C in the pattern wins")
    }

    func testGroupsLazinessAndMatchBounds() throws {
        let match = try XCTUnwrap(VimRegex("\\(\\w\\+\\)=\\(\\w*\\)").matches(in: "key=value").first)
        XCTAssertEqual(match.groups, ["key=value", "key", "value"])
        XCTAssertEqual(try ranges("<.\\{-}>", "<a><b>"), [0..<3, 3..<6])
        XCTAssertEqual(try ranges("<.*>", "<a><b>"), [0..<6])
        XCTAssertEqual(try ranges("foo\\zsbar", "foobar"), [3..<6])
        XCTAssertEqual(try ranges("foo\\zebar", "foobar foo"), [0..<3])
        XCTAssertEqual(try ranges("\\(a*\\)*b", "aaab"), [0..<4], "an empty loop body does not spin")
    }

    func testEmptyMatchesFollowVim() throws {
        // Neovim: `:s/x*/-/g` on "abc" is "-a-b-c" — no match at the end.
        XCTAssertEqual(try ranges("x*", "abc"), [0..<0, 1..<1, 2..<2])
        XCTAssertEqual(try ranges("b*", "abc"), [0..<0, 1..<2])
        XCTAssertEqual(try ranges("^", "a\nb"), [0..<0, 2..<2])
        XCTAssertEqual(try ranges("$", "ab\ncd"), [2..<2, 5..<5])
    }

    func testUnicodeAndCRLFAreCharacters() throws {
        XCTAssertEqual(try ranges("é.", "éa éb"), [0..<2, 3..<5])
        XCTAssertEqual(try ranges("b$", "ab\r\nb"), [1..<2, 3..<4])
        XCTAssertEqual(try ranges(".", "🙂"), [0..<1])
        XCTAssertEqual(try ranges("\\<über\\>", "über übers"), [0..<4])
    }

    func testLineBreaksMatchOnlyWhereThePatternSaysSo() throws {
        XCTAssertEqual(try ranges("a\\nb", "a\nb a\nb"), [0..<3, 4..<7])
        XCTAssertEqual(try ranges("\\n", "a\nb\n"), [1..<2, 3..<4])
        XCTAssertEqual(try ranges("^$\\n", "a\n\n\nb\n"), [2..<3, 3..<4], "$ before \\n is an anchor")
        XCTAssertEqual(try ranges("\\n^b", "a\nb\nc"), [1..<3], "^ after \\n is an anchor")
        XCTAssertEqual(try ranges("^\\n\\+", "a\n\n\nb"), [2..<4])
        XCTAssertEqual(try ranges("a\\nb", "a\r\nb"), [0..<3], "CRLF is one break, and one character")
        XCTAssertEqual(try ranges("a\\_.b", "a\nb axb"), [0..<3, 4..<7])
        XCTAssertEqual(try ranges("a\\_s*b", "a \n  b"), [0..<6])
        XCTAssertEqual(try ranges("a\\_[x]*b", "ax\nxb"), [0..<5])
        XCTAssertEqual(try ranges("a[\\n]b", "a\nb"), [0..<3])
        XCTAssertEqual(try ranges("a.b", "a\nb"), [], "only \\n and \\_ cross a line")
        XCTAssertEqual(try ranges("a\\sb", "a\nb"), [])
    }

    func testErrorsSayWhatIsWrong() {
        for (pattern, message) in [("\\(a", "Unmatched \\("), ("a\\)", "Unmatched \\)"), ("a\\_z", "\\_z"),
                                   ("a\\{x}", "Invalid count"), ("\\1", "Back-references"), ("~", "~")] {
            XCTAssertThrowsError(try VimRegex(pattern), pattern) { error in
                XCTAssertTrue((error as? VimRegex.Error)?.message.contains(message) == true, "\(pattern): \(error)")
            }
        }
    }

    func testAPathologicalPatternStopsInsteadOfHanging() throws {
        let text = String(repeating: "a", count: 40) + "b"
        XCTAssertThrowsError(try VimRegex("\\(a*\\)*\\(a*\\)*c").matches(in: text)) { error in
            XCTAssertEqual((error as? VimRegex.Error)?.message, "Pattern too complex for this buffer")
        }
    }

    func testSpeedOnALargeDocument() throws {
        let text = String(repeating: "int value = other_int + 40; // padding text here\n", count: 100_000)
        for pattern in ["int", "\\<int\\>", "\\(\\w\\+\\) = \\(\\w\\+\\)", "o.*r"] {
            let regex = try VimRegex(pattern)
            var t = timespec()
            clock_gettime(CLOCK_MONOTONIC, &t)
            let start = Double(t.tv_sec) + Double(t.tv_nsec) / 1e9
            let count = try regex.matches(in: text).count
            clock_gettime(CLOCK_MONOTONIC, &t)
            print("VimRegex \(pattern) on \(text.utf8.count) bytes: \(count) matches in",
                  Double(t.tv_sec) + Double(t.tv_nsec) / 1e9 - start, "s")
            XCTAssertGreaterThan(count, 0)
        }
    }
}
