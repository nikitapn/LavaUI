import XCTest
@testable import LavaText

final class MarkdownLexerTests: XCTestCase {
    private func lex(_ lines: [String]) -> [[String]] {
        let lexer = MarkdownLexer()
        var state = MarkdownLexer.initialState
        return lines.map { line in
            let (spans, next) = lexer.highlight(line, state: state)
            state = next
            let chars = Array(line)
            return spans.map { span in
                let name = HighlightName.name(at: span.styleIndex) ?? "#\(span.styleIndex)"
                return "\(name):" + String(chars[span.range])
            }
        }
    }

    func testHeadingsEmphasisLinksAndCodeFences() {
        let lines = [
            "# Title with `code`",
            "Read **bold**, *ital*, ~~gone~~, and [Docs](https://example.com).",
            "Ignore snake_case_var here.",
            "```swift",
            "let x = 42 // comment",
            "```",
        ]
        XCTAssertEqual(lex(lines), [
            ["org.heading.stars:#", "org.heading.1:Title with ", "org.code:`code`"],
            [
                "org.bold:**bold**",
                "org.italic:*ital*",
                "org.strike:~~gone~~",
                "org.link.meta:[",
                "org.link:Docs",
                "org.link.meta:](https://example.com)",
            ],
            [],
            ["org.meta:```swift"],
            ["keyword:let", "number:42", "comment:// comment"],
            ["org.meta:```"],
        ])
    }

    func testProjectionConcealsAndKeepsMarkdownTablesAligned() {
        let lexer = MarkdownLexer()
        let source = MarkdownProjectionSource()

        let header = "| Feature   | Status |"
        let sep    = "|-----------|--------|"
        let row    = "| **Live**  | `ok`   |"

        let (hSpans, _) = lexer.highlight(header, state: .normal)
        let (sSpans, _) = lexer.highlight(sep, state: .normal)
        let (rSpans, _) = lexer.highlight(row, state: .normal)

        let hProj = RowProjection(source: header, replacements: source.replacements(forLine: 0, text: header, spans: hSpans, isCaretLine: false))
        let sProj = RowProjection(source: sep, replacements: source.replacements(forLine: 1, text: sep, spans: sSpans, isCaretLine: false))
        let rProj = RowProjection(source: row, replacements: source.replacements(forLine: 2, text: row, spans: rSpans, isCaretLine: false))

        XCTAssertEqual(hProj.displayCount, rProj.displayCount)
        XCTAssertEqual(hProj.displayCount, sProj.displayCount)
        XCTAssertEqual(rProj.displayText, "  Live        ok      ")

        let linkLine = "- [x] Open [Spec](spec.md)"
        let (lSpans, _) = lexer.highlight(linkLine, state: .normal)
        let lProj = RowProjection(source: linkLine, replacements: source.replacements(forLine: 0, text: linkLine, spans: lSpans, isCaretLine: false))
        XCTAssertEqual(lProj.displayText, "• ☑ Open Spec")
    }

    func testMarkdownTableAlignmentUsesGFMSeparatorsAndFoldingWorks() throws {
        let doc = """
        # Section 1
        | Name | Count |
        | --- | --- |
        | Alpha | 7 |
        ```swift
        let x = 1
        ```
        # Section 2
        Tail
        """
        // Folding H1 at line 0 hides lines 1..<7 (ignoring `#` inside fences if any).
        XCTAssertEqual(MarkdownActions.foldableRange(in: doc, atLine: 0), 1..<7)
        // Folding ```swift at line 4 hides lines 5..<7.
        XCTAssertEqual(MarkdownActions.foldableRange(in: doc, atLine: 4), 5..<7)

        let alphaOffset = try XCTUnwrap(doc.distance(from: doc.startIndex, to: XCTUnwrap(doc.range(of: "Alpha")?.lowerBound)))
        let edit = try XCTUnwrap(OrgTable.align(in: doc, at: alphaOffset, style: .markdown))
        XCTAssertTrue(edit.replacement.contains("|-------|-------|"))
    }

    func testUnalignedMarkdownTableVirtuallyAlignsEveryRowAndSeparator() {
        let doc = """
        | Tag | Meaning |
        |---|---|
        | absent | Not in the public API |
        | partial | Exists under a different shape, or only for some types |
        | different | Present by design, intentionally not SwiftUI-compatible |
        """
        let state = TextEditingState(doc)
        let lexer = MarkdownLexer()
        let source = MarkdownProjectionSource()
        source.prepare(for: state)

        let lines = doc.split(omittingEmptySubsequences: false, whereSeparator: { $0 == "\n" }).map(String.init)
        var projections: [RowProjection] = []
        var pipeCols: [[Int]] = []
        for (i, line) in lines.enumerated() {
            let (spans, _) = lexer.highlight(line, state: .normal)
            let reps = source.replacements(forLine: i, text: line, spans: spans, isCaretLine: false)
            let proj = RowProjection(source: line, replacements: reps)
            projections.append(proj)
            let rawPipes = line.enumerated().compactMap { $0.element == "|" ? $0.offset : nil }
            pipeCols.append(rawPipes.map { proj.displayColumn(forBufferColumn: $0) })
        }

        // Every single row (header, separator, and all 3 data rows) must have identical
        // total display length AND identical display columns for all 3 vertical borders!
        let expectedLen = projections[4].displayCount
        let expectedPipes = pipeCols[4]
        for i in 0..<projections.count {
            XCTAssertEqual(projections[i].displayCount, expectedLen, "row \(i) display length mismatch")
            XCTAssertEqual(pipeCols[i], expectedPipes, "row \(i) pipe columns mismatch")
        }
    }
}
