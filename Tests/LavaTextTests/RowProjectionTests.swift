import XCTest
@testable import LavaText

final class RowProjectionTests: XCTestCase {
    func testConcealmentMapsColumnsAndSpans() {
        let source = "Read *bold* now"
        // Conceal the two `*` markers at indices 5 and 10.
        let boldStyle = HighlightName.index(of: "org.bold")
        let proj = RowProjection(source: source, replacements: [
            InlineReplacement(range: 5..<6, replacement: ""),
            InlineReplacement(range: 10..<11, replacement: ""),
        ])
        XCTAssertEqual(proj.displayText, "Read bold now")
        XCTAssertEqual(proj.displayColumn(forBufferColumn: 0), 0)
        XCTAssertEqual(proj.displayColumn(forBufferColumn: 6), 5) // 'b'
        XCTAssertEqual(proj.displayColumn(forBufferColumn: 12), 10) // 'n'

        XCTAssertEqual(proj.bufferColumn(forDisplayColumn: 0), 0)
        XCTAssertEqual(proj.bufferColumn(forDisplayColumn: 5), 5) // start of concealed/bold
        XCTAssertEqual(proj.bufferColumn(forDisplayColumn: 6), 7) // 'o'
        XCTAssertEqual(proj.bufferColumn(forDisplayColumn: 10), 12) // 'n'

        let projected = proj.projectSpans([HighlightSpan(range: 5..<11, styleIndex: boldStyle)])
        XCTAssertEqual(projected, [HighlightSpan(range: 5..<9, styleIndex: boldStyle)])
    }

    func testReplacementAndInlayHintRoundTrip() {
        let source = "let x = 1"
        let proj = RowProjection(source: source, replacements: [
            InlineReplacement(range: 5..<5, replacement: ": Int"),
        ])
        XCTAssertEqual(proj.displayText, "let x: Int = 1")
        XCTAssertEqual(proj.displayColumn(forBufferColumn: 5, beforeInsertions: true), 5)
        XCTAssertEqual(proj.displayColumn(forBufferColumn: 5, beforeInsertions: false), 10)
        // Clicking on '1' (display col 13) maps back to buffer col 8.
        XCTAssertEqual(proj.bufferColumn(forDisplayColumn: 13), 8)
    }

    func testOrgProjectionConcealsNonCaretLinesAndRevealsCaretLine() {
        let lexer = OrgLexer()
        let source = OrgProjectionSource()

        func project(_ line: String, isCaretLine: Bool) -> (text: String, spans: [String]) {
            let (spans, _) = lexer.highlight(line, state: .normal)
            let replacements = source.replacements(forLine: 0, text: line, spans: spans, isCaretLine: isCaretLine)
            let proj = RowProjection(source: line, replacements: replacements)
            let chars = Array(proj.displayText)
            let names = proj.projectSpans(spans).map { span in
                let name = HighlightName.name(at: span.styleIndex) ?? "#\(span.styleIndex)"
                return "\(name):" + String(chars[span.range])
            }
            return (proj.displayText, names)
        }

        let heading = project("** TODO Design [[id:1][Spec]]", isCaretLine: false)
        XCTAssertEqual(heading.text, " ○ TODO Design Spec")
        XCTAssertTrue(heading.spans.contains("org.heading.stars: ○"))
        XCTAssertTrue(heading.spans.contains("org.link:Spec"))

        let task = project("- [X] Ship *bold* and ~code~", isCaretLine: false)
        XCTAssertEqual(task.text, "• ☑ Ship bold and code")
        XCTAssertTrue(task.spans.contains("org.checkbox.checked:☑"))
        XCTAssertTrue(task.spans.contains("org.bold:bold"))
        XCTAssertTrue(task.spans.contains("org.code:code"))

        // Caret line must reveal raw Org syntax untouched.
        let raw = project("- [X] Ship *bold* and ~code~", isCaretLine: true)
        XCTAssertEqual(raw.text, "- [X] Ship *bold* and ~code~")
    }

    func testClippedReplacementsDropsWrapStraddlers() {
        let replacements = [
            InlineReplacement(range: 2..<4, replacement: "X"),
            InlineReplacement(range: 8..<12, replacement: "Y"),
            InlineReplacement(range: 14..<15, replacement: "Z"),
        ]
        XCTAssertEqual(replacements.clipped(to: 0..<10), [
            InlineReplacement(range: 2..<4, replacement: "X"),
        ])
        XCTAssertEqual(replacements.clipped(to: 10..<20), [
            InlineReplacement(range: 4..<5, replacement: "Z"),
        ])
    }

    func testOrgProjectionIndentsBodyLinesUnderNestedHeadings() {
        let doc = """
        #+title: Test
        * Level 1
        body 1
        ** Level 2
        body 2
        *** Level 3
        body 3
        """
        let state = TextEditingState(doc)
        let lexer = OrgLexer()
        let source = OrgProjectionSource()
        source.prepare(for: state)

        let lines = doc.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" }).map(String.init)
        var lexState = OrgLexer.initialState
        var displayed: [String] = []
        for (i, line) in lines.enumerated() {
            let (spans, next) = lexer.highlight(line, state: lexState)
            lexState = next
            let reps = source.replacements(forLine: i, text: line, spans: spans, isCaretLine: false)
            displayed.append(RowProjection(source: line, replacements: reps).displayText)
        }

        XCTAssertEqual(displayed, [
            "#+title: Test",
            "◉ Level 1",
            "  body 1",
            " ○ Level 2",
            "   body 2",
            "  ✸ Level 3",
            "    body 3",
        ])

        // Even on the caret line, body indentation stays steady (no horizontal jump).
        let caretReps = source.replacements(forLine: 4, text: lines[4], spans: [], isCaretLine: true)
        let caretProj = RowProjection(source: lines[4], replacements: caretReps)
        XCTAssertEqual(caretProj.displayText, "   body 2")
        XCTAssertEqual(caretProj.displayColumn(forBufferColumn: 0), 3)
        XCTAssertEqual(caretProj.bufferColumn(forDisplayColumn: 3), 0)
    }
}
