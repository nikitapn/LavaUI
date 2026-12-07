import XCTest
@testable import LavaText

/// `q`, `@`, `@@` (Vim roadmap, milestone 9). Expected buffers and register
/// contents are Vim 9's for the same typed keys (`feedkeys(…, "xt")`, so
/// recording happens as it does from a keyboard).
final class VimMacroTests: XCTestCase {
    /// Types `keys` as the editor delivers them: Escape and Enter through
    /// their own entry points, and Insert mode's characters straight into
    /// the buffer, as the native editor takes them.
    @discardableResult
    private func type(_ keys: String, vim: VimEditing, state: inout TextEditingState,
                      host: (VimAction) -> Void = { _ in }) -> [VimAction] {
        var actions: [VimAction] = [] {
            didSet { if let last = actions.last, actions.count > oldValue.count { host(last) } }
        }
        for key in keys {
            if key == "\u{1B}" {
                vim.escape(in: &state)
            } else if vim.mode == .insert {
                state.insert(String(key))
            } else if key == "\r", !vim.prompt.isEmpty {
                if let action = vim.submit(in: &state) { actions.append(action) }
            } else if let action = vim.input(key, in: &state) {
                actions.append(action)
            }
        }
        return actions
    }

    private func run(_ keys: String, on text: String,
                     registers: VimRegisters = VimRegisters()) -> (TextEditingState, [VimAction]) {
        var state = TextEditingState(text)
        state.setCursor(state.text.startIndex)
        let vim = VimEditing(registers: registers)
        let actions = type(keys, vim: vim, state: &state)
        return (state, actions)
    }

    func testRecordAndPlayWithACount() {
        let registers = VimRegisters()
        let (state, actions) = run("qaA;\u{1B}jq2@a", on: "a\nb\nc\nd\n", registers: registers)
        XCTAssertEqual(state.text, "a;\nb;\nc;\nd\n")
        XCTAssertEqual(registers.contents(of: "a")?.text, "A;\u{1B}j", "plain keys, as Vim stores them")
        XCTAssertEqual(actions.first, .recording("a"))
        XCTAssertTrue(actions.contains(.recording(nil)))
        XCTAssertNil(registers.recordingRegister)
    }

    func testRecordingLeavesTheUnnamedRegisterAlone() {
        let registers = VimRegisters()
        _ = run("yyqaxq", on: "ab\n", registers: registers)
        XCTAssertEqual(registers.contents(of: "a")?.text, "x")
        XCTAssertEqual(registers.contents(of: "-")?.text, "a", "the x the macro typed still deletes")
        let (pasted, _) = run("qaxq\"ap", on: "ab\n")
        XCTAssertEqual(pasted.text, "bx\n", "\"ap shows the keys")
    }

    func testAFailingMotionEndsTheRepetitions() {
        XCTAssertEqual(run("qaA!\u{1B}jq100@a", on: "a\nb\nc\nd").0.text, "a!\nb!\nc!\nd!")
        let (state, actions) = run("qallq@a", on: "ab\ncd\n")
        XCTAssertEqual(state.text, "ab\ncd\n")
        guard case .notice? = actions.last else { return XCTFail("the failed motion says so") }
    }

    func testARecursiveMacroStopsAtTheEnd() {
        XCTAssertEqual(run("qaqqaA!\u{1B}j@aq@a", on: "a\nb\nc\nd").0.text, "a!\nb!\nc!\nd!")
    }

    func testACommandLineIsRecordedWhole() {
        let registers = VimRegisters()
        XCTAssertEqual(run("qa:s/a/b/\rjq@a@@", on: "a1\na2\na3\n", registers: registers).0.text, "b1\nb2\nb3\n")
        XCTAssertEqual(registers.contents(of: "a")?.text, ":s/a/b/\rj")
    }

    func testAtColonRepeatsTheLastCommandLine() {
        XCTAssertEqual(run(":s/a/b/\rj@:", on: "a1\na2\na3\n").0.text, "b1\nb2\na3\n")
    }

    func testChangeAndOpenLineRecordWhatWasTyped() {
        let registers = VimRegisters()
        XCTAssertEqual(run("qaciwX\u{1B}q", on: "one two\nthree\n", registers: registers).0.text, "X two\nthree\n")
        XCTAssertEqual(registers.contents(of: "a")?.text, "ciwX\u{1B}")
        XCTAssertEqual(run("qa0wiX\u{1B}jq@a", on: "a b\nc d\n").0.text, "a Xb\nc Xd\n")
        let open = VimRegisters()
        XCTAssertEqual(run("qaoX\u{1B}q@a", on: "a\nb\n", registers: open).0.text, "a\nX\nX\nb\n")
        XCTAssertEqual(open.contents(of: "a")?.text, "oX\u{1B}")
    }

    func testUppercaseAppendsToTheMacro() {
        let registers = VimRegisters()
        XCTAssertEqual(run("qaA1\u{1B}qqAA2\u{1B}qj@a", on: "a\nb\nc\n", registers: registers).0.text,
                       "a12\nb12\nc\n")
        XCTAssertEqual(registers.contents(of: "a")?.text, "A1\u{1B}A2\u{1B}")
    }

    func testAYankedLineRunsAsAMacro() {
        XCTAssertEqual(run("\"ayiwj@a", on: "dd\nb\nc\n").0.text, "dd\nc\n")
    }

    func testAFailedFindEndsTheMacro() {
        XCTAssertEqual(run("qafadwjq@a", on: "xax\nbbb\nxax\n").0.text, "x\nbbb\nxax\n")
    }

    func testRecordingFollowsTheWindowAcrossDocuments() {
        let registers = VimRegisters()
        var first = TextEditingState("a\n")
        let firstVim = VimEditing(registers: registers)
        type("qaA1\u{1B}", vim: firstVim, state: &first)
        var second = TextEditingState("b\n")
        let secondVim = VimEditing(registers: registers)
        type("A2\u{1B}q", vim: secondVim, state: &second)
        XCTAssertEqual(registers.contents(of: "a")?.text, "A1\u{1B}A2\u{1B}")
        XCTAssertEqual(second.text, "b2\n")
    }

    func testMarksSetInAMacroAreSeenByItsOwnJumps() {
        let registers = VimRegisters()
        var state = TextEditingState("a\nb\nc\n")
        let vim = VimEditing(registers: registers)
        var hostMarks: [Character: VimMark] = [:]
        // As the editor does: marks are the host's, applied after the macro.
        vim.fileMark = { name in hostMarks[name].map { .here($0) } }
        let apply: (VimAction) -> Void = { action in
            if case .setMark(let name, let mark) = action { hostMarks[name] = mark }
        }
        type("qamajd'aq", vim: vim, state: &state, host: apply)
        XCTAssertEqual(state.text, "c\n")
        state = TextEditingState("a\nb\nc\nd\n")
        hostMarks = [:]
        // Applied only once the macro is over, so `'a` must find it without.
        let played = type("@a", vim: vim, state: &state)
        XCTAssertEqual(state.text, "c\nd\n", "'a found the mark the macro had just set")
        guard case .setMark("a", _)? = played.first else { return XCTFail("the mark goes to the host") }
    }

    func testARunawayMacroIsStopped() {
        // `l` never fails here: each pass inserts more for it to cross.
        let (state, actions) = run("qaqqaix\u{1B}l@aq@a", on: "ab\n")
        XCTAssertGreaterThan(state.text.count, 3)
        guard case .notice? = actions.last else { return XCTFail("a notice says why it stopped") }
    }

    func testAtAtWithNothingRunSaysSo() {
        guard case .notice? = run("@@", on: "a\n").1.last else { return XCTFail("expected a notice") }
        XCTAssertEqual(run("@q", on: "a\n").0.text, "a\n", "an empty register does nothing")
    }
}
