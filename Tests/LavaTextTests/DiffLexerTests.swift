import LavaText
import XCTest

final class DiffLexerTests: XCTestCase {
    /// Each line's styles by name, over the whole line or as `text:name`
    /// pieces.
    private func lex(_ text: String) -> [[String]] {
        let lexer = DiffLexer()
        var state = DiffLexer.initialState
        var out: [[String]] = []
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            let (spans, next) = lexer.highlight(String(line), state: state)
            let chars = Array(line)
            out.append(spans.map { span in
                let name = HighlightName.name(at: span.styleIndex) ?? "?"
                return span.range == 0..<chars.count ? name : "\(String(chars[span.range])):\(name)"
            })
            state = next
        }
        return out
    }

    func testAGitDiff() {
        let lines = lex("""
            diff --git a/x.c b/x.c
            index 1234567..89abcde 100644
            --- a/x.c
            +++ b/x.c
            @@ -1,3 +1,3 @@ int main()
             keep
            -old
            +new
             keep
            \\ No newline at end of file
            """)
        XCTAssertEqual(lines[0], ["diff.header"])
        XCTAssertEqual(lines[1], ["diff.header"])
        XCTAssertEqual(lines[2], ["diff.header"])
        XCTAssertEqual(lines[3], ["diff.header"])
        XCTAssertEqual(lines[4], ["@@ -1,3 +1,3 @@:diff.hunk", " int main():function"])
        XCTAssertEqual(lines[5], [])
        XCTAssertEqual(lines[6], ["diff.minus"])
        XCTAssertEqual(lines[7], ["diff.plus"])
        XCTAssertEqual(lines[8], [])
        XCTAssertEqual(lines[9], ["comment"])
    }

    /// The counts decide where a hunk ends: a removed `--- a` line is a
    /// removal, and the mail signature after the last hunk is not.
    func testTheHunkCountsAreFollowed() {
        let lines = lex("""
            @@ -1,2 +1 @@
            --- a
            -b
            +c
            -- 
            2.47.0
            """)
        XCTAssertEqual(lines[1], ["diff.minus"], "inside the hunk")
        XCTAssertEqual(lines[2], ["diff.minus"])
        XCTAssertEqual(lines[3], ["diff.plus"])
        XCTAssertEqual(lines[4], [], "past the hunk: the signature")
        XCTAssertEqual(lines[5], [])
    }

    /// A blank line inside a hunk is a context line whose space was eaten.
    func testABlankLineInsideAHunkIsContext() {
        let lines = lex("@@ -1,3 +1,3 @@\n a\n\n-b\n+c")
        XCTAssertEqual(lines[3], ["diff.minus"])
        XCTAssertEqual(lines[4], ["diff.plus"])
    }

    func testAFormatPatchPreamble() {
        let lines = lex("""
            From 2f1e3c7a9b0d4e5f6a7b8c9d0e1f2a3b4c5d6e7f Mon Sep 17 00:00:00 2001
            From: Someone <someone@example.com>
            Subject: [PATCH] Fix it
            - a bullet in the message
            ---
             Sources/x.swift | 3 ++-
             1 file changed, 2 insertions(+), 1 deletion(-)
            """)
        XCTAssertEqual(lines[0], ["comment"])
        XCTAssertEqual(lines[1], ["From::property"])
        XCTAssertEqual(lines[2], ["Subject::property"])
        XCTAssertEqual(lines[3], [], "a message line starting with '-' is not a removal")
        XCTAssertEqual(lines[4], ["diff.header"])
        XCTAssertEqual(lines[5], ["++:diff.plus", "-:diff.minus"])
        XCTAssertEqual(lines[6], [])
    }
}
