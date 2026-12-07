import XCTest
@testable import LavaText

/// Visual `p`/`P`, `:d`/`:y`/`:put` with registers, `:registers`, `".`,
/// `"%`, Insert mode's `Ctrl+R`, and Ex command abbreviations. Expected
/// buffers are Vim 9's for the same typed keys.
final class VimRegisterCommandTests: XCTestCase {
    /// Types `keys`, with Enter submitting a prompt and Escape as the editor
    /// sends it; Insert mode's characters go straight into the buffer.
    @discardableResult
    private func type(_ keys: String, vim: VimEditing, state: inout TextEditingState) -> [VimAction] {
        var actions: [VimAction] = []
        for key in keys {
            if key == "\u{1B}" {
                vim.escape(in: &state)
            } else if vim.mode == .insert {
                if key == "\u{12}" { vim.beginInsertRegister(); continue }
                if vim.insertRegister(key, in: &state) { continue }
                state.insert(String(key))
            } else if key == "\r", !vim.prompt.isEmpty {
                if let action = vim.submit(in: &state) { actions.append(action) }
            } else if let action = vim.input(key, in: &state) {
                actions.append(action)
            }
        }
        return actions
    }

    private func run(_ keys: String, on text: String, registers: VimRegisters = VimRegisters(),
                     fileName: String? = nil) -> (TextEditingState, [VimAction]) {
        var state = TextEditingState(text)
        state.setCursor(state.text.startIndex)
        let vim = VimEditing(registers: registers)
        vim.fileName = fileName
        let actions = type(keys, vim: vim, state: &state)
        return (state, actions)
    }

    private let three = "one two\nthree\nfour\n"

    // MARK: Visual p and P

    func testVisualPutReplacesTheSelection() {
        let registers = VimRegisters()
        XCTAssertEqual(run("\"ayiwwviwp", on: "one two\nthree\n", registers: registers).0.text, "one one\nthree\n")
        XCTAssertEqual(registers.text, "two", "p puts what it replaced in the unnamed register")
        XCTAssertEqual(registers.contents(of: "a")?.text, "one")
        let keep = VimRegisters()
        XCTAssertEqual(run("yiwwviwP", on: "one two\nthree\n", registers: keep).0.text, "one one\nthree\n")
        XCTAssertEqual(keep.text, "one", "P leaves it alone")
    }

    func testVisualPutMixesLinesAndCharactersAsVimDoes() {
        let lines = VimRegisters()
        XCTAssertEqual(run("yyjVp", on: three, registers: lines).0.text, "one two\none two\nfour\n")
        XCTAssertEqual(lines.contents(of: nil), VimRegister(text: "three\n", linewise: true))
        XCTAssertEqual(run("yiwjVp", on: three).0.text, "one two\none\nfour\n")
        XCTAssertEqual(run("yyjwvlp", on: three).0.text, "one two\nthree\n\none two\nur\n")
        XCTAssertEqual(run("yiwjVj2p", on: three).0.text, "one two\none\none\n")
    }

    // MARK: :d :y :put

    func testExDeleteAndYankIntoARegister() {
        let registers = VimRegisters()
        XCTAssertEqual(run(":2,3d a\r", on: three, registers: registers).0.text, "one two\n")
        XCTAssertEqual(registers.contents(of: "a"), VimRegister(text: "three\nfour\n", linewise: true))
        let yank = VimRegisters()
        XCTAssertEqual(run(":2y a\r", on: three, registers: yank).0.text, three)
        XCTAssertEqual(yank.contents(of: "a")?.text, "three\n")
        XCTAssertEqual(run(":2d\r", on: three).0.text, "one two\nfour\n")
        XCTAssertEqual(run(":1d 2\r", on: three).0.text, "four\n", "a count of lines from the range's end")
        XCTAssertEqual(run(":d a 2\r", on: three).0.text, "four\n")
    }

    func testGlobalDeleteIntoARegisterKeepsTheLastLine() {
        let registers = VimRegisters()
        XCTAssertEqual(run(":g/t/d a\r", on: three, registers: registers).0.text, "four\n")
        XCTAssertEqual(registers.contents(of: "a")?.text, "three\n")
    }

    func testPutIsAlwaysWholeLines() {
        XCTAssertEqual(run("\"ayiwj:pu a\r", on: three).0.text, "one two\nthree\none\nfour\n")
        XCTAssertEqual(run("\"ayiwj:pu! a\r", on: three).0.text, "one two\none\nthree\nfour\n")
        XCTAssertEqual(run("yyj:put\r", on: three).0.text, "one two\nthree\none two\nfour\n")
        XCTAssertEqual(run("yiw:0put\r", on: three).0.text, "one\none two\nthree\nfour\n")
        let (state, actions) = run(":$pu q\r", on: three)
        XCTAssertEqual(state.text, three)
        guard case .notice? = actions.last else { return XCTFail("an empty register says so") }
    }

    // MARK: :registers

    func testRegistersListsWhatIsSetInVimsOrder() {
        let registers = VimRegisters()
        let (_, actions) = run("\"ayyj\"byiwddx:reg\r", on: three, registers: registers)
        guard case .registers(let listing)? = actions.last else { return XCTFail("expected a listing") }
        XCTAssertEqual(listing.map(\.name), ["\"", "1", "a", "b", "-"])
        XCTAssertEqual(listing.first { $0.name == "a" }, VimRegisterLine(name: "a", type: "l", text: "one two^J"))
        XCTAssertEqual(listing.first { $0.name == "b" }, VimRegisterLine(name: "b", type: "c", text: "three"))
    }

    func testRegistersCanNameWhichToShow() {
        let (_, actions) = run("\"ayy\"byy:di ab\r", on: three)
        guard case .registers(let listing)? = actions.last else { return XCTFail("expected a listing") }
        XCTAssertEqual(listing.map(\.name), ["a", "b"])
    }

    func testListingShowsControlCharactersAsCarets() {
        let line = VimRegisterLine(name: "q", VimRegister(text: "A;\u{1B}j\r", linewise: false))
        XCTAssertEqual(line.text, "A;^[j^M")
    }

    // MARK: ". and "%

    func testDotIsTheLastInsertAndPercentTheFile() {
        XCTAssertEqual(run("ihi \u{1B}j0\".p", on: "a\nb\n").0.text, "hi a\nbhi \n")
        XCTAssertEqual(run("\"%p", on: "a\n", fileName: "src/x.swift").0.text, "asrc/x.swift\n")
        XCTAssertEqual(run("\"%p", on: "a\n").0.text, "a\n", "no file, nothing to paste")
    }

    func testInsertModeCtrlRTypesARegister() {
        XCTAssertEqual(run("\"ayiwA \u{12}a\u{1B}", on: "word\n").0.text, "word word\n")
        XCTAssertEqual(run("yyA:\u{12}\"\u{1B}", on: "ab\n").0.text, "ab:ab\n\n", "whole lines go in as text")
        XCTAssertEqual(run("A\u{12}q!\u{1B}", on: "x\n").0.text, "x!\n", "an empty register types nothing")
    }

    // MARK: Ex names

    func testCommandsResolveByVimsShortestForms() {
        XCTAssertEqual(VimExName.resolve("reg"), "registers")
        XCTAssertNil(VimExName.resolve("re"), ":re is not :registers")
        XCTAssertEqual(VimExName.resolve("di"), "display")
        XCTAssertEqual(VimExName.resolve("d"), "delete")
        XCTAssertEqual(VimExName.resolve("de"), "delete")
        XCTAssertEqual(VimExName.resolve("s"), "substitute")
        XCTAssertNil(VimExName.resolve("so"))
        XCTAssertEqual(VimExName.resolve("sor"), "sort")
        XCTAssertEqual(VimExName.resolve("w"), "write")
        XCTAssertEqual(VimExName.resolve("wq"), "wq")
        XCTAssertEqual(VimExName.resolve("pu"), "put")
        XCTAssertNil(VimExName.resolve("p"))
        XCTAssertEqual(VimExName.resolve("bN"), "bNext")
        XCTAssertEqual(VimExName.resolve("bprev"), "bprevious")
        XCTAssertNil(VimExName.resolve("registersx"))
    }

    func testPartialNamesAreIncompleteNotUnknown() {
        if case .incomplete = VimExCommand.parse(":re") {} else { XCTFail(":re is on its way to :reg") }
        if case .incomplete = VimExCommand.parse(":s") {} else { XCTFail(":s waits for its delimiter") }
        if case .incomplete = VimExCommand.parse(":g") {} else { XCTFail(":g waits for its delimiter") }
        if case .unknown = VimExCommand.parse(":zz") {} else { XCTFail(":zz is no command") }
        if case .write = VimExCommand.parse(":write") {} else { XCTFail(":write is :w") }
        if case .noHighlight = VimExCommand.parse(":nohl") {} else { XCTFail(":nohl") }
        if case .registers("") = VimExCommand.parse(":registers") {} else { XCTFail(":registers") }
    }

    func testRegisterAndCountArguments() {
        XCTAssertEqual(VimExCommand.registerAndCount("a")?.0, "a")
        XCTAssertNil(VimExCommand.registerAndCount("a")?.1 ?? nil)
        XCTAssertEqual(VimExCommand.registerAndCount("3")?.1, 3)
        XCTAssertNil(VimExCommand.registerAndCount("3")?.0 ?? nil, "a digit is a count, not register 3")
        XCTAssertEqual(VimExCommand.registerAndCount("b 2")?.0, "b")
        XCTAssertEqual(VimExCommand.registerAndCount("b 2")?.1, 2)
        XCTAssertNil(VimExCommand.registerAndCount("!"))
    }
}
