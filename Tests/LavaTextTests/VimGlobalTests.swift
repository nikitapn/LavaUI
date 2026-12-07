import XCTest
@testable import LavaText

/// `:g`, `:v` and `\n` in `:s`. Expected buffers, carets and registers are
/// Vim 9's for the same command on the same file (`vim -u NONE -es`).
final class VimGlobalTests: XCTestCase {
    private func run(_ prompt: String, on text: String, caret: Int = 0,
                     registers: VimRegisters = VimRegisters()) -> (VimEditing, TextEditingState, VimAction?) {
        var state = TextEditingState(text)
        state.setCursor(state.index(atOffset: caret))
        let vim = VimEditing(registers: registers)
        for key in prompt.dropLast(prompt.hasSuffix("\n") ? 1 : 0) { _ = vim.input(key, in: &state) }
        let action = vim.submit(in: &state)
        return (vim, state, action)
    }

    private func caretLine(_ state: TextEditingState) -> Int {
        state.text[..<state.focus].filter(\.isNewline).count
    }

    func testParsesGlobalAndItsInverse() {
        XCTAssertNil(VimGlobal.parse(":gx"))
        XCTAssertNil(VimGlobal.parse(":v!/a/d"), ":v! is not a command")
        let g = VimGlobal.parse(":g/a\\/b/d")
        XCTAssertEqual(g?.pattern, "a/b")
        XCTAssertEqual(g?.range, .whole, "no range is the whole buffer")
        XCTAssertEqual(g?.invert, false)
        if case .delete? = g?.command {} else { XCTFail("d") }
        XCTAssertEqual(VimGlobal.parse(":g!/a/d")?.invert, true)
        XCTAssertEqual(VimGlobal.parse(":vglobal/a/delete")?.invert, true)
        XCTAssertEqual(VimGlobal.parse(":2,4g/a/d")?.range,
                       VimLineRange(start: VimAddress(base: .line(2)), end: VimAddress(base: .line(4))))
        if case .none? = VimGlobal.parse(":g/a")?.command {} else { XCTFail("still the pattern") }
        if case .none? = VimGlobal.parse(":g/a/s")?.command {} else { XCTFail("s on its way") }
        XCTAssertNil(VimGlobal.parse(":g/a/s")?.problem)
        XCTAssertNotNil(VimGlobal.parse(":g/a/normal x")?.problem)
        XCTAssertNotNil(VimGlobal.parse(":g/a/.s/x/y/")?.problem)
        if case .substitute(let s)? = VimGlobal.parse(":g/a/s/x/y/g")?.command {
            XCTAssertEqual(s.pattern, "x")
            XCTAssertTrue(s.global)
        } else { XCTFail("s") }
    }

    func testDeletesMatchingLinesAsOneUndoStep() {
        var (_, state, action) = run(":g/^$/d\n", on: "a\n\n\n\nb\n\nc\n")
        XCTAssertNil(action)
        XCTAssertEqual(state.text, "a\nb\nc\n")
        XCTAssertTrue(state.undo())
        XCTAssertEqual(state.text, "a\n\n\n\nb\n\nc\n")
    }

    func testCaretAndRegisterAfterDeleting() {
        let registers = VimRegisters()
        var (_, state, _) = run(":g/a/d\n", on: "x\na1\ny\n  a2\nz\n", registers: registers)
        XCTAssertEqual(state.text, "x\ny\nz\n")
        XCTAssertEqual(caretLine(state), 2)
        XCTAssertEqual(registers.text, "  a2\n", "the last line deleted")
        XCTAssertTrue(registers.linewise)

        (_, state, _) = run(":g/a/d\n", on: "x\na1\ny\na2\n")
        XCTAssertEqual(state.text, "x\ny\n")
        XCTAssertEqual(caretLine(state), 1, "the last line, not the empty one after the final break")
    }

    func testTheRegisterIsRightWhenTheLastLineGoes() {
        // The run that reaches the end of the buffer once lost its first
        // character here: it was taken to start with the break before it.
        let registers = VimRegisters()
        XCTAssertEqual(run(":g/a/d\n", on: "x\nab\n", registers: registers).1.text, "x\n")
        XCTAssertEqual(registers.text, "ab\n")
        let unterminated = VimRegisters()
        XCTAssertEqual(run(":g/a/d\n", on: "x\nab", registers: unterminated).1.text, "x")
        XCTAssertEqual(unterminated.text, "ab\n")
    }

    func testInverseRangeAndBufferEnd() {
        XCTAssertEqual(run(":v/a/d\n", on: "a\n\n\n\nb\n\nc\n").1.text, "a\n")
        XCTAssertEqual(run(":g!/b/d\n", on: "a\n\n\n\nb\n\nc\n").1.text, "b\n")
        XCTAssertEqual(run(":2,5g/^$/d\n", on: "a\n\n\n\nb\n\nc\n").1.text, "a\nb\n\nc\n")
        XCTAssertEqual(run(":g/a/d\n", on: "a\nb\n").1.text, "b\n")
        XCTAssertEqual(run(":g/b/d\n", on: "a\nb").1.text, "a", "a last line with no break takes the one before")
        XCTAssertEqual(run(":g/^/d\n", on: "a\nb\n").1.text, "")
        XCTAssertEqual(run(":g/x/d\n", on: "a\r\nx\r\nb").1.text, "a\r\nb")
    }

    func testSubstituteOnMarkedLines() {
        XCTAssertEqual(run(":g/x/s/a/b/\n", on: "xa a\nya\nxa\n").1.text, "xb a\nya\nxb\n")
        XCTAssertEqual(run(":g/x/s//b/g\n", on: "xa a\nya\nxa\n").1.text, "ba a\nya\nba\n",
                       "an empty pattern is :g's")
        XCTAssertEqual(run(":v/x/s/a/b/\n", on: "xa a\nya\nxa\n").1.text, "xa a\nyb\nxa\n")
    }

    func testNothingMarkedSaysSoAndChangesNothing() {
        let (_, state, action) = run(":g/q/d\n", on: "a\nb\n")
        XCTAssertEqual(state.text, "a\nb\n")
        guard case .notice? = action else { return XCTFail("expected a notice") }
        let readOnly: (VimAction?) = {
            var state = TextEditingState("a\n")
            let vim = VimEditing(registers: VimRegisters())
            for key in ":g/a/d" { _ = vim.input(key, in: &state) }
            return vim.submit(in: &state, readOnly: true)
        }()
        guard case .notice? = readOnly else { return XCTFail("read-only should say so") }
    }

    func testPreviewStrikesTheLinesThroughOnceDIsTyped() {
        var state = TextEditingState("a\n\nb\n\n")
        let vim = VimEditing(registers: VimRegisters())
        for key in ":g/^$/" { _ = vim.input(key, in: &state) }
        XCTAssertEqual(vim.promptHint?.text, "2 lines")
        XCTAssertNil(vim.preview?.replacements)
        _ = vim.input("d", in: &state)
        XCTAssertEqual(vim.preview?.matches, [2..<3, 5..<6])
        XCTAssertEqual(vim.preview?.replacements, ["", ""])
    }

    func testSubstitutingLineBreaksKeepsTheFinalOne() {
        XCTAssertEqual(run(":%s/^$\\n//\n", on: "a\n\n\n\nb\n\nc\n").1.text, "a\nb\nc\n")
        XCTAssertEqual(run(":%s/^$\\n//\n", on: "a\n\n\nb\n\n").1.text, "a\nb\n\n")
        XCTAssertEqual(run(":%s/^$\\n//\n", on: "a\n\n").1.text, "a\n\n")
        XCTAssertEqual(run(":%s/\\n//\n", on: "a\nb\n").1.text, "ab\n")
        XCTAssertEqual(run(":%s/b\\n/X/\n", on: "a\nb\n").1.text, "a\nX\n")
        XCTAssertEqual(run(":%s/a\\_.b/X/\n", on: "a\nb\nc\n").1.text, "X\nc\n")
        XCTAssertEqual(run(":%s/a\\nb/X/\n", on: "a\nb\n").1.text, "X\n")
        XCTAssertEqual(run(":%s/^\\n\\+//\n", on: "a\n\n\nb\n").1.text, "a\nb\n")
        XCTAssertEqual(run(":%s/,\\n/, /\n", on: "a,\nb,\nc\n").1.text, "a, b, c\n")
    }
}
