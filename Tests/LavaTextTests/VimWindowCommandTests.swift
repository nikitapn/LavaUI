import XCTest
@testable import LavaText

/// `Ctrl+W` and the window Ex commands, as the host is asked to do them.
final class VimWindowCommandTests: XCTestCase {
    private func keys(_ keys: String) -> VimAction? {
        var state = TextEditingState("a\n")
        let vim = VimEditing(registers: VimRegisters())
        var last: VimAction?
        for key in keys { last = vim.input(key, in: &state) }
        return last
    }

    func testCtrlWThenAKey() {
        XCTAssertEqual(keys("\u{17}w"), .window(.next))
        XCTAssertEqual(keys("\u{17}\u{17}"), .window(.next), "Ctrl+W Ctrl+W")
        XCTAssertEqual(keys("\u{17}W"), .window(.previous))
        XCTAssertEqual(keys("\u{17}h"), .window(.left))
        XCTAssertEqual(keys("\u{17}j"), .window(.down))
        XCTAssertEqual(keys("\u{17}k"), .window(.up))
        XCTAssertEqual(keys("\u{17}l"), .window(.right))
        XCTAssertEqual(keys("\u{17}s"), .window(.split(columns: false, path: nil)))
        XCTAssertEqual(keys("\u{17}v"), .window(.split(columns: true, path: nil)))
        XCTAssertEqual(keys("\u{17}q"), .window(.close))
        XCTAssertEqual(keys("\u{17}o"), .window(.only))
        XCTAssertEqual(keys("\u{17}n"), .window(.new(columns: false)))
        XCTAssertNil(keys("\u{17}z"), "not a window command: nothing")
    }

    func testAfterCtrlWNormalModeCarriesOn() {
        var state = TextEditingState("ab\n")
        let vim = VimEditing(registers: VimRegisters())
        for key in "\u{17}zx" { _ = vim.input(key, in: &state) }
        XCTAssertEqual(state.text, "b\n", "the x after an unknown Ctrl+W key is a plain x")
    }

    func testWindowExCommands() {
        XCTAssertEqual(exCommand(":sp"), .split(columns: false, path: nil))
        XCTAssertEqual(exCommand(":split notes.md"), .split(columns: false, path: "notes.md"))
        XCTAssertEqual(exCommand(":vs"), .split(columns: true, path: nil))
        XCTAssertEqual(exCommand(":vsplit ../x.swift"), .split(columns: true, path: "../x.swift"))
        XCTAssertEqual(exCommand(":new"), .new(columns: false))
        XCTAssertEqual(exCommand(":vne"), .new(columns: true))
        XCTAssertEqual(exCommand(":on"), .only)
        XCTAssertEqual(exCommand(":clo"), .close)
        if case .substitute = VimExCommand.parse(":s/a/b/") {} else { XCTFail(":s is still substitute") }
        if case .sort = VimExCommand.parse(":sor") {} else { XCTFail(":sor is still sort") }
    }

    private func exCommand(_ prompt: String) -> VimWindowCommand? {
        if case .window(let command) = VimExCommand.parse(prompt) { return command }
        return nil
    }
}
