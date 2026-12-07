import XCTest
@testable import LavaText

/// Named, numbered and special registers (Vim roadmap, milestone 9).
/// Expected buffers and register contents are Vim 9's for the same keys
/// (`vim -u NONE -es`, `normal!`, then `getreg()`/`getregtype()`).
final class VimRegisterTests: XCTestCase {
    private func run(_ keys: String, on text: String, registers: VimRegisters = VimRegisters()) -> TextEditingState {
        var state = TextEditingState(text)
        state.setCursor(state.text.startIndex)
        let vim = VimEditing(registers: registers)
        for key in keys { _ = vim.input(key, in: &state) }
        return state
    }

    private func reg(_ registers: VimRegisters, _ name: Character) -> String? { registers.contents(of: name)?.text }

    private let text = "one two\nthree\nfour\n"

    func testNamedRegisterAndUnnamedPointsAtIt() {
        let registers = VimRegisters()
        let state = run("\"ayyj\"byy\"ap\"bP", on: text, registers: registers)
        XCTAssertEqual(state.text, "one two\nthree\nthree\none two\nfour\n")
        XCTAssertEqual(reg(registers, "a"), "one two\n")
        XCTAssertEqual(reg(registers, "b"), "three\n")
        XCTAssertEqual(registers.text, "three\n", "unnamed is the last register written")
        XCTAssertNil(registers.contents(of: "0"), "a named yank leaves 0 alone")
    }

    func testCountBeforeOrAfterTheRegister() {
        XCTAssertEqual(run("\"ayy2\"ap", on: text).text, "one two\none two\none two\nthree\nfour\n")
        XCTAssertEqual(run("\"a2yyj\"ap", on: text).text, "one two\nthree\none two\nthree\nfour\n")
    }

    func testRegistersAreSharedByEveryDocumentOfAWindow() {
        let registers = VimRegisters()
        _ = run("\"ayy", on: text, registers: registers)
        XCTAssertEqual(run("\"ap", on: "x\n", registers: registers).text, "x\none two\n")
    }

    func testUppercaseAppends() {
        let registers = VimRegisters()
        _ = run("\"ayw\"Ayy", on: text, registers: registers)
        XCTAssertEqual(registers.contents(of: "a"), VimRegister(text: "one \none two\n", linewise: true))
        _ = run("\"byy\"Byw", on: text, registers: registers)
        XCTAssertEqual(registers.contents(of: "b"), VimRegister(text: "one two\none \n", linewise: true))
        _ = run("\"cyw\"Cyw", on: text, registers: registers)
        XCTAssertEqual(registers.contents(of: "c"), VimRegister(text: "one one ", linewise: false))
        _ = run("\"Dyy", on: text, registers: registers)
        XCTAssertEqual(registers.contents(of: "d"), VimRegister(text: "one two\n", linewise: true),
                       "appending to an empty register fills it")
        XCTAssertEqual(registers.text, "one two\n", "unnamed holds the whole appended register")
    }

    func testNumberedAndSmallDeleteRegisters() {
        let registers = VimRegisters()
        XCTAssertEqual(run("dwddjdd", on: text, registers: registers).text, "three\n")
        XCTAssertEqual(reg(registers, "1"), "four\n")
        XCTAssertEqual(reg(registers, "2"), "two\n")
        XCTAssertEqual(reg(registers, "-"), "one ")
    }

    func testNamedDeletesStillShiftOneButNotSmallDeletes() {
        let registers = VimRegisters()
        _ = run("\"add", on: text, registers: registers)
        XCTAssertEqual(reg(registers, "a"), "one two\n")
        XCTAssertEqual(reg(registers, "1"), "one two\n")
        let other = VimRegisters()
        _ = run("\"adw", on: text, registers: other)
        XCTAssertEqual(reg(other, "a"), "one ")
        XCTAssertNil(reg(other, "-"))
        XCTAssertNil(reg(other, "1"))
    }

    func testYankRegisterSurvivesADelete() {
        let registers = VimRegisters()
        XCTAssertEqual(run("yyjdd\"0p", on: text, registers: registers).text, "one two\nfour\none two\n")
        XCTAssertEqual(registers.text, "three\n")
        let change = VimRegisters()
        _ = run("yyjcwX", on: text, registers: change)
        XCTAssertEqual(reg(change, "0"), "one two\n")
        XCTAssertEqual(reg(change, "-"), "three")
    }

    func testBlackHoleKeepsNothing() {
        let registers = VimRegisters()
        XCTAssertEqual(run("\"_ddp", on: text, registers: registers).text, "three\nfour\n")
        XCTAssertEqual(registers.text, "")
        XCTAssertNil(registers.contents(of: "1"))
    }

    func testDotWalksTheNumberedRegisters() {
        XCTAssertEqual(run("dddddd\"1p..", on: "a\nb\nc\nd\n").text, "d\nc\nb\na\n")
    }

    func testSmallDeleteIntoANamedRegisterLeavesTheNext() {
        let registers = VimRegisters()
        XCTAssertEqual(run("\"axx\"ap", on: text, registers: registers).text, "eo two\nthree\nfour\n")
        XCTAssertEqual(reg(registers, "a"), "o")
        XCTAssertEqual(reg(registers, "-"), "n")
    }

    func testVisualYankIntoARegister() {
        let registers = VimRegisters()
        _ = run("vl\"ay", on: text, registers: registers)
        XCTAssertEqual(registers.contents(of: "a"), VimRegister(text: "on", linewise: false))
    }

    func testEmptyOrUnknownRegisterPastesNothing() {
        XCTAssertEqual(run("\"qp", on: text).text, text)
        XCTAssertEqual(run("\"!p", on: text).text, text)
    }

    func testClipboardRegistersAndUnnamedplus() {
        var clipboard = "outside\n"
        let registers = VimRegisters()
        registers.clipboardRead = { clipboard }
        registers.clipboardWrite = { clipboard = $0 }
        XCTAssertEqual(run("\"+p", on: "x\n", registers: registers).text, "x\noutside\n")
        _ = run("\"ayy", on: text, registers: registers)
        XCTAssertEqual(clipboard, "outside\n", "a named register leaves the clipboard alone")
        _ = run("\"*yy", on: "copied\n", registers: registers)
        XCTAssertEqual(clipboard, "copied\n")
        _ = run("yy", on: "plain\n", registers: registers)
        XCTAssertEqual(clipboard, "plain\n", "no name is unnamedplus")
        XCTAssertEqual(run("\"ap", on: "x\n", registers: registers).text, "x\none two\n")
    }

    func testClipboardRegistersWithoutAClipboardAreOrdinary() {
        let registers = VimRegisters()
        XCTAssertEqual(run("\"+yyj\"+p", on: text, registers: registers).text, "one two\nthree\none two\nfour\n")
    }

    func testSearchAndCommandRegistersAreReadOnly() {
        let registers = VimRegisters()
        var state = TextEditingState(text)
        let vim = VimEditing(registers: registers)
        for key in "/two" { _ = vim.input(key, in: &state) }
        _ = vim.submit(in: &state)
        XCTAssertEqual(reg(registers, "/"), "two")
        _ = run("\"/yy", on: text, registers: registers)
        XCTAssertEqual(reg(registers, "/"), "two")
        XCTAssertEqual(registers.text, "", "a yank into a read-only register keeps nothing")
    }

    func testDotKeepsTheRegisterAndCount() {
        XCTAssertEqual(VimEditing.replacingCount(in: "\"a2yy", with: 3), "\"a3yy")
        XCTAssertEqual(VimEditing.replacingCount(in: "2\"add", with: 3), "\"a3dd")
        XCTAssertEqual(VimEditing.nextNumberedRegister("\"1p"), "\"2p")
        XCTAssertEqual(VimEditing.nextNumberedRegister("\"9p"), "\"9p")
        XCTAssertEqual(VimEditing.nextNumberedRegister("\"ap"), "\"ap")
    }
}
