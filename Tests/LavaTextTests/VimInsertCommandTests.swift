import XCTest
@testable import LavaText

/// Insert mode's `Ctrl+O`: one Normal-mode command, then Insert mode again.
/// Expected buffers are Vim 9's for the same typed keys.
final class VimInsertCommandTests: XCTestCase {
    /// Types `keys` as the editor delivers them: `^O` and Escape through
    /// their entry points, Enter to a prompt, Insert mode's characters
    /// straight into the buffer.
    @discardableResult
    private func type(_ keys: String, vim: VimEditing, state: inout TextEditingState) -> [String] {
        var labels: [String] = []
        for key in keys {
            if key == "\u{1B}" {
                vim.escape(in: &state)
            } else if key == "\u{0F}" {
                vim.beginInsertCommand(in: &state)
            } else if vim.mode == .insert {
                state.insert(String(key))
            } else if key == "\r", !vim.prompt.isEmpty {
                _ = vim.submit(in: &state)
            } else {
                _ = vim.input(key, in: &state)
            }
            labels.append(vim.label)
        }
        return labels
    }

    private func run(_ keys: String, on text: String = "one two\nthree\n",
                     registers: VimRegisters = VimRegisters()) -> (TextEditingState, [String]) {
        var state = TextEditingState(text)
        state.setCursor(state.text.startIndex)
        let vim = VimEditing(registers: registers)
        let labels = type(keys, vim: vim, state: &state)
        return (state, labels)
    }

    func testOneMotionThenInsertModeAgain() {
        XCTAssertEqual(run("A!\u{0F}bX\u{1B}").0.text, "one Xtwo!\nthree\n")
        XCTAssertEqual(run("A!\u{0F}0Y\u{1B}").0.text, "Yone two!\nthree\n")
        XCTAssertEqual(run("iX\u{0F}2wY\u{1B}").0.text, "Xone two\nYthree\n")
        XCTAssertEqual(run("ix\u{0F}jY\u{1B}").0.text, "xone two\ntYhree\n", "the column is kept: no step back")
    }

    func testAtTheLineEndACommandThatStaysReturnsThere() {
        XCTAssertEqual(run("A!\u{0F}zzX\u{1B}").0.text, "one two!X\nthree\n")
        XCTAssertEqual(run("i\u{0F}$X\u{1B}", on: "abc\ncd\n").0.text, "abcX\ncd\n", "$ means past the end")
        XCTAssertEqual(run("i\u{0F}$\u{0F}jX\u{1B}", on: "abc\nxy\n").0.text, "abc\nxyX\n", "and stays so down a line")
        XCTAssertEqual(run("A\u{0F}\"ayiw\u{0F}$X\u{1B}", on: "ab\ncd\n").0.text, "abX\ncd\n")
    }

    func testEscapeWhileWaitingGoesBackToInsertMode() {
        XCTAssertEqual(run("A!\u{0F}\u{1B}X\u{1B}").0.text, "one two!X\nthree\n")
        XCTAssertEqual(run("A!\u{0F}d\u{1B}X\u{1B}").0.text, "one two!X\nthree\n", "a half-typed command too")
    }

    func testEditsVisualAndCommandLines() {
        // Neovim's 'nostartofline', which this editor follows: `dd` keeps the
        // column (Vim 9's default gives "Ythree").
        XCTAssertEqual(run("iX\u{0F}ddY\u{1B}").0.text, "tYhree\n")
        XCTAssertEqual(run("iX\u{0F}viwdY\u{1B}").0.text, "Y two\nthree\n")
        XCTAssertEqual(run("iX\u{0F}:s/t/T/\rY\u{1B}").0.text, "YXone Two\nthree\n")
    }

    func testWhatWasTypedIsItsOwnUndoStep() {
        XCTAssertEqual(run("A!\u{0F}uY\u{1B}").0.text, "one twoY\nthree\n")
    }

    func testTheModeSaysInsertInParentheses() {
        let labels = run("A!\u{0F}viw").1
        XCTAssertEqual(labels[2], "(INSERT)")
        XCTAssertEqual(labels[3], "(INSERT) VISUAL")
        XCTAssertEqual(run("A!\u{0F}0").1.last, "INSERT")
    }

    func testRecordedAndPlayedInAMacro() {
        let registers = VimRegisters()
        XCTAssertEqual(run("qaA!\u{0F}0Y\u{1B}jq@a", registers: registers).0.text, "Yone two!\nYthree!\n")
        XCTAssertEqual(registers.contents(of: "a")?.text, "A!\u{0F}0Y\u{1B}j")
    }
}
