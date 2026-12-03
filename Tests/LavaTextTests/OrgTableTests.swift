import XCTest
@testable import LavaText

final class OrgTableTests: XCTestCase {
    private func apply(_ edit: OrgTable.Edit, to text: String) -> String {
        let lo = text.index(text.startIndex, offsetBy: edit.range.lowerBound)
        let hi = text.index(text.startIndex, offsetBy: edit.range.upperBound)
        var out = text
        out.replaceSubrange(lo..<hi, with: edit.replacement)
        return out
    }

    func testAlignFormatsColumnsSeparatorsAndRightAlignsNumbers() throws {
        let doc = """
        Intro
        | Name | Count |
        |-
        | Alpha | 7 |
        | BetaGamma | 123 |
        Outro
        """
        let caret = try XCTUnwrap(doc.distance(from: doc.startIndex, to: XCTUnwrap(doc.range(of: "Alpha")?.lowerBound)))
        let edit = try XCTUnwrap(OrgTable.align(in: doc, at: caret))
        XCTAssertEqual(apply(edit, to: doc), """
        Intro
        | Name      | Count |
        |-----------+-------|
        | Alpha     |     7 |
        | BetaGamma |   123 |
        Outro
        """)
    }

    func testTabAdvancesCellsAndAppendsRowAtEnd() throws {
        let doc = """
        | A | B |
        |---+---|
        | x | y |
        """
        // Caret on 'y' (last cell of last row).
        let caret = try XCTUnwrap(doc.distance(from: doc.startIndex, to: XCTUnwrap(doc.range(of: "y")?.lowerBound)))
        let edit = try XCTUnwrap(OrgTable.tab(in: doc, at: caret, backwards: false))
        let updated = apply(edit, to: doc)
        XCTAssertEqual(updated, """
        | A | B |
        |---+---|
        | x | y |
        |   |   |
        """)
        // Caret should land inside first cell of the newly appended row.
        let lastLineStart = updated.count - "|   |   |".count
        XCTAssertEqual(edit.caret, lastLineStart + 2)
    }

    func testShiftTabMovesBackwardsAcrossSeparator() throws {
        let doc = """
        | A | B |
        |---+---|
        | x | y |
        """
        // Caret on 'x' (first cell after separator).
        let caret = try XCTUnwrap(doc.distance(from: doc.startIndex, to: XCTUnwrap(doc.range(of: "x")?.lowerBound)))
        let edit = try XCTUnwrap(OrgTable.tab(in: doc, at: caret, backwards: true))
        // Should land on cell 'B' in row 0 (offset 6 in "| A | B |").
        XCTAssertEqual(edit.caret, 6)
    }

    func testNewlineMovesDownOrInsertsRow() throws {
        let doc = """
        | Name | Status |
        |------+--------|
        | Org  | Done   |
        """
        let caret = try XCTUnwrap(doc.distance(from: doc.startIndex, to: XCTUnwrap(doc.range(of: "Done")?.lowerBound)))
        let edit = try XCTUnwrap(OrgTable.newline(in: doc, at: caret))
        let updated = apply(edit, to: doc)
        XCTAssertEqual(updated, """
        | Name | Status |
        |------+--------|
        | Org  | Done   |
        |      |        |
        """)
        // Caret stays in column 1 of the new row.
        let lastLineStart = updated.count - "|      |        |".count
        XCTAssertEqual(edit.caret, lastLineStart + 9)
    }

    func testOrgProjectionPadsConcealedTableCellsToKeepPipesAligned() {
        let lexer = OrgLexer()
        let source = OrgProjectionSource()

        let header = "| Name    | Status |"
        let row    = "| *Hello* | ~ok~   |"

        let (hSpans, _) = lexer.highlight(header, state: .normal)
        let (rSpans, _) = lexer.highlight(row, state: .normal)

        let hProj = RowProjection(source: header, replacements: source.replacements(forLine: 0, text: header, spans: hSpans, isCaretLine: false))
        let rProj = RowProjection(source: row, replacements: source.replacements(forLine: 1, text: row, spans: rSpans, isCaretLine: false))

        // Both rows must have identical display length and identical pipe display columns!
        XCTAssertEqual(hProj.displayCount, rProj.displayCount)
        XCTAssertEqual(hProj.displayText, "  Name      Status  ")
        XCTAssertEqual(rProj.displayText, "  Hello     ok      ")
        XCTAssertEqual(hProj.displayColumn(forBufferColumn: 10), rProj.displayColumn(forBufferColumn: 10))
    }
}
