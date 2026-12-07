import XCTest
@testable import LavaText

/// Which names a mark may have. `0`–`9` are Doom Emacs's (evil sets any
/// character); Vim reserves them for its own history, which this editor
/// does not keep. Capitals are the lowercase marks: every mark here is
/// window-wide already, which is all a capital adds in Vim.
final class VimMarkNameTests: XCTestCase {
    private func run(_ keys: String, on text: String, vim: VimEditing? = nil) -> TextEditingState {
        var state = TextEditingState(text)
        state.setCursor(state.text.startIndex)
        let vim = vim ?? VimEditing(registers: VimRegisters())
        for key in keys { _ = vim.input(key, in: &state) }
        return state
    }

    private func caretLine(_ state: TextEditingState) -> Int {
        state.text[..<state.focus].filter(\.isNewline).count
    }

    func testDigitMarksSetAndJump() {
        XCTAssertEqual(caretLine(run("jjm1gg'1", on: "a\nb\nc\nd\n")), 2)
        XCTAssertEqual(caretLine(run("jm1jjm2gg'2'1", on: "a\nb\nc\nd\n")), 1)
        XCTAssertEqual(run("jm1jjd'1", on: "a\nb\nc\nd\ne\n").text, "a\ne\n")
    }

    func testDigitsAfterMAreNotACount() {
        // `m1` sets a mark: no `1` left over to multiply the next command.
        XCTAssertEqual(run("m1dd", on: "a\nb\nc\n").text, "b\nc\n")
    }

    func testCapitalsAreTheLowercaseMarks() {
        XCTAssertEqual(caretLine(run("jjmAgg'a", on: "a\nb\nc\n")), 2)
        XCTAssertEqual(caretLine(run("jjmagg'A", on: "a\nb\nc\n")), 2)
    }

    func testDigitMarksInRanges() {
        var state = TextEditingState("a\nb\nc\nd\n")
        state.setCursor(state.text.startIndex)
        let vim = VimEditing(registers: VimRegisters())
        for key in "jm1jm2:'1,'2s/$/!/" { _ = vim.input(key, in: &state) }
        _ = vim.submit(in: &state)
        XCTAssertEqual(state.text, "a\nb!\nc!\nd\n")
    }

    func testAHostKeepsDigitMarksToo() {
        var hostMarks: [Character: VimMark] = [:]
        var state = TextEditingState("a\nb\nc\n")
        state.setCursor(state.text.startIndex)
        let vim = VimEditing(registers: VimRegisters())
        vim.fileMark = { name in hostMarks[name].map { .here($0) } }
        for key in "jm5" {
            if case .setMark(let name, let mark)? = vim.input(key, in: &state) { hostMarks[name] = mark }
        }
        XCTAssertNotNil(hostMarks["5"])
        for key in "mB" {
            if case .setMark(let name, let mark)? = vim.input(key, in: &state) { hostMarks[name] = mark }
        }
        XCTAssertNotNil(hostMarks["b"], "the host is told the lowercase name")
        for key in "gg'5" { _ = vim.input(key, in: &state) }
        XCTAssertEqual(caretLine(state), 1)
    }

    func testOtherCharactersAreNotMarks() {
        XCTAssertNil(VimEditing.markName("!"))
        XCTAssertNil(VimEditing.markName("é"))
        XCTAssertEqual(VimEditing.markName("Q"), "q")
        XCTAssertEqual(VimEditing.markName("7"), "7")
    }
}
