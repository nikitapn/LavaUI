import XCTest
@testable import LavaText

/// What the Neovim fixtures cannot say: the preview while a command is typed,
/// what is refused, and how it scales. Committed results, cursor and undo are
/// `VimReferenceTests` (`scripts/gen-vim-fixtures.lua`).
final class VimSubstituteTests: XCTestCase {
    private func typing(_ prompt: String, in text: String, caret: Int = 0,
                        registers: VimRegisters = VimRegisters()) -> (VimEditing, TextEditingState) {
        var state = TextEditingState(text)
        state.setCursor(state.index(atOffset: caret))
        let vim = VimEditing(registers: registers)
        for key in prompt { _ = vim.input(key, in: &state) }
        return (vim, state)
    }

    func testParsesPartialAndCompleteCommands() {
        XCTAssertNil(VimSubstitution.parse(":"))
        XCTAssertNil(VimSubstitution.parse(":%s"))
        XCTAssertNil(VimSubstitution.parse(":set"))
        XCTAssertNil(VimSubstitution.parse(":sa/b/"), "not a prefix of substitute")
        let pattern = VimSubstitution.parse(":%s/aa")
        XCTAssertEqual(pattern?.range, .whole)
        XCTAssertEqual(pattern?.pattern, "aa")
        XCTAssertNil(pattern?.replacement)
        XCTAssertEqual(VimSubstitution.parse(":%s/aa/")?.replacementSource, "")
        XCTAssertEqual(VimSubstitution.parse(":s/aa/b")?.replacementSource, "b")
        XCTAssertEqual(VimSubstitution.parse(":s/aa/b")?.range, .current)
        XCTAssertEqual(VimSubstitution.parse(":substitute/aa/b/g")?.global, true)
        XCTAssertEqual(VimSubstitution.parse(":s/aa/b/gg")?.global, false)
        XCTAssertEqual(VimSubstitution.parse(":s/aa/b/gc")?.confirm, true)
        XCTAssertEqual(VimSubstitution.parse(":s/a\\/b/c\\/d/")?.pattern, "a/b")
        XCTAssertEqual(VimSubstitution.parse(":s/a\\/b/c\\/d/")?.replacementSource, "c/d")
        XCTAssertEqual(VimSubstitution.parse(":s#a/b#c#")?.pattern, "a/b")
        XCTAssertEqual(VimSubstitution.parse(":s/a\\.b/x/")?.pattern, "a\\.b", "regex escapes stay for the regex")
        XCTAssertEqual(VimSubstitution.parse(":s/x/a~b/", previous: "P")?.replacementSource, "aPb")
        XCTAssertEqual(VimSubstitution.parse(":2,4s/a/b/")?.range,
                       VimLineRange(start: VimAddress(base: .line(2)), end: VimAddress(base: .line(4))))
        XCTAssertEqual(VimSubstitution.parse(":.,+2s/a/b/")?.range,
                       VimLineRange(start: VimAddress(base: .current), end: VimAddress(base: .current, offset: 2)))
        XCTAssertEqual(VimSubstitution.parse(":'<,'>s/a/b/")?.range,
                       VimLineRange(start: VimAddress(base: .visualStart), end: VimAddress(base: .visualEnd)))
    }

    func testRefusesWhatItDoesNotImplement() {
        for command in [":s/a\\nb/x/", ":s/\\_s/x/", ":s/\\(a\\)\\1/x/", ":s/a\\@=/x/", ":s/a/\\n/",
                        ":s/a/\\=1/", ":s/a/b/z", ":s/a/b/g 3", ":s/~/x/", ":s/\\(a/x/"] {
            XCTAssertNotNil(VimSubstitution.parse(command).flatMap { cmd in
                cmd.problem ?? (try? VimRegex(cmd.pattern)).map { _ in nil } ?? "regex"
            }, command)
        }
        XCTAssertNil(VimSubstitution.parse(":s/a.b*\\(c\\)/x/")?.problem)
    }

    func testUnsupportedCommandMakesNoEditAndSaysWhy() {
        var (vim, state) = typing(":%s/a\\(a/b/", in: "aaa a.a")
        XCTAssertNil(vim.preview, "no preview of edits that would not happen")
        let action = vim.submit(in: &state)
        XCTAssertEqual(state.text, "aaa a.a")
        guard case .notice(let message)? = action else { return XCTFail("expected a notice") }
        XCTAssertTrue(message.contains("Unmatched"), message)
    }

    func testPreviewFollowsTheTypedCommand() {
        let text = "int main(int argc)\nint x"
        var (vim, state) = typing(":%s/int", in: text)
        XCTAssertEqual(vim.preview?.matches, [0..<3, 9..<12, 19..<22], "every match while only the pattern is typed")
        XCTAssertNil(vim.preview?.replacements)

        _ = vim.input("/", in: &state)
        _ = vim.input("v", in: &state)
        XCTAssertEqual(vim.preview?.matches, [0..<3, 19..<22], "no g: the first match on each line")
        XCTAssertEqual(vim.preview?.replacements, ["v", "v"])
        for key in "oid/g" { _ = vim.input(key, in: &state) }
        XCTAssertEqual(vim.preview?.matches, [0..<3, 9..<12, 19..<22])
        XCTAssertEqual(vim.preview?.replacements, ["void", "void", "void"])
        vim.backspacePrompt(in: state)
        XCTAssertEqual(vim.preview?.matches.count, 2)
        XCTAssertEqual(state.text, text, "nothing is edited while typing")

        let revision = state.revision
        vim.cancel(in: &state)
        XCTAssertNil(vim.preview)
        XCTAssertEqual(state.text, text)
        XCTAssertEqual(state.revision, revision)
        XCTAssertFalse(state.undo(), "nothing to undo after Escape")
    }

    func testSearchPromptHighlightsAsItIsTyped() {
        var (vim, state) = typing("/on", in: "one two one", caret: 0)
        XCTAssertEqual(vim.preview?.matches, [0..<2, 8..<10])
        XCTAssertEqual(vim.preview?.current, 1, "the match after the caret, as Enter would find")
        _ = vim.input("x", in: &state)
        XCTAssertNil(vim.preview)
        vim.backspacePrompt(in: state)
        XCTAssertEqual(vim.preview?.matches.count, 2)
        _ = vim.submit(in: &state)
        XCTAssertNil(vim.preview)
        XCTAssertEqual(state.offset(of: state.focus), 8)
    }

    func testBackwardSearchPreviewsTheMatchBeforeTheCaret() {
        var (vim, state) = typing("?one", in: "one two one two", caret: 14)
        XCTAssertEqual(vim.preview?.matches, [0..<3, 8..<11])
        XCTAssertEqual(vim.preview?.current, 1)
        XCTAssertEqual(vim.promptHint, .init("2/2"))
        _ = vim.submit(in: &state)
        XCTAssertEqual(state.offset(of: state.focus), 8)
        _ = vim.input("n", in: &state)
        XCTAssertEqual(state.offset(of: state.focus), 0, "n keeps going backward")
    }

    func testStarSearchesWholeWordsAndSubstituteReusesIt() {
        var (vim, state) = typing("*", in: "foo foobar foo")
        XCTAssertEqual(state.offset(of: state.focus), 11)
        for key in ":%s//x/g" { _ = vim.input(key, in: &state) }
        XCTAssertEqual(vim.preview?.matches, [0..<3, 11..<14], "foobar is not a match")
        _ = vim.submit(in: &state)
        XCTAssertEqual(state.text, "x foobar x")
    }

    func testLiveMatchingStopsAtTheReplacementDelimiterOnly() {
        var (vim, state) = typing(":s/aa/b", in: "aa aa")
        XCTAssertEqual(vim.preview?.matches, [0..<2])
        // The same plan is what Enter commits.
        XCTAssertNil(vim.submit(in: &state))
        XCTAssertEqual(state.text, "b aa")
    }

    func testReadOnlyAndUnmatchedMakeNoEdit() {
        var (vim, state) = typing(":%s/aa/b/g", in: "aa aa")
        if case .notice? = vim.submit(in: &state, readOnly: true) {} else { XCTFail("read-only should say so") }
        XCTAssertEqual(state.text, "aa aa")
        (vim, state) = typing(":%s/zz/b/g", in: "aa aa")
        if case .notice(let message)? = vim.submit(in: &state) {
            XCTAssertEqual(message, "Pattern not found: zz")
        } else { XCTFail("an unmatched pattern should say so") }
        (vim, state) = typing(":%s/zz/b/ge", in: "aa aa")
        XCTAssertNil(vim.submit(in: &state), "e: no error")
    }

    func testABufferThatChangedUnderThePreviewIsShownAgainFirst() {
        var (vim, state) = typing(":%s/aa/b/g", in: "aa aa")
        state.setCursor(state.text.endIndex)
        state.insert(" aa")
        guard case .notice? = vim.submit(in: &state) else { return XCTFail("expected a notice") }
        XCTAssertEqual(state.text, "aa aa aa", "nothing applied from the stale plan")
        XCTAssertEqual(vim.preview?.matches.count, 3)
        XCTAssertEqual(vim.preview?.revision, state.revision)
        XCTAssertNil(vim.submit(in: &state))
        XCTAssertEqual(state.text, "b b b")
    }

    func testOneUndoStepAndRedo() {
        var (vim, state) = typing(":%s/aa/bb/g", in: "aa aa\naa\nzz aa")
        _ = vim.submit(in: &state)
        XCTAssertEqual(state.text, "bb bb\nbb\nzz bb")
        _ = vim.input("u", in: &state)
        XCTAssertEqual(state.text, "aa aa\naa\nzz aa")
        vim.redo(in: &state, readOnly: false)
        XCTAssertEqual(state.text, "bb bb\nbb\nzz bb")
    }

    func testCRLFAndUnicodeCountLinesAsTheEditorDoes() {
        var (vim, state) = typing(":s/é/E/g", in: "é é\r\né", caret: 0)
        XCTAssertEqual(vim.preview?.matches, [0..<1, 2..<3])
        _ = vim.submit(in: &state)
        XCTAssertEqual(state.text, "E E\r\né")
        XCTAssertEqual(TextLines.lineNumbers(of: [0, 2, 3], in: "ab\r\nc"), [0, 0, 1], "CRLF is one character and one break")
        XCTAssertEqual(TextLines.lineNumbers(of: [0, 3, 4], in: "ab\ncd"), [0, 1, 1])
    }

    func testShorterLongerAndEmptyReplacements() {
        for (command, expected) in [(":%s/ab/x/g", "x x\nx"), (":%s/ab/abcd/g", "abcd abcd\nabcd"),
                                    (":%s/ab//g", " \n"), (":%s/ab/ab/g", "ab ab\nab")] {
            var (vim, state) = typing(command, in: "ab ab\nab")
            _ = vim.submit(in: &state)
            XCTAssertEqual(state.text, expected, command)
        }
    }

    func testPromptHintsSayWhatTheCommandWouldDo() {
        func hint(_ prompt: String, in text: String = "aa aa\nbb", search: String = "") -> VimEditing.PromptHint? {
            let registers = VimRegisters()
            var state = TextEditingState(text)
            if !search.isEmpty {
                let vim = VimEditing(registers: registers)
                for key in "/" + search { _ = vim.input(key, in: &state) }
                _ = vim.submit(in: &state)
                state.setCursor(state.text.startIndex)
            }
            return typing(prompt, in: text, registers: registers).0.promptHint
        }
        XCTAssertNil(hint(":"))
        XCTAssertNil(hint(":%s"), "on its way to a known command")
        XCTAssertNil(hint(":su"))
        XCTAssertNil(hint(":w"))
        XCTAssertEqual(hint(":wed"), .init("Unknown command", isError: true))
        XCTAssertEqual(hint(":qq"), .init("Unknown command", isError: true))
        XCTAssertNil(hint(":q"))
        XCTAssertNil(hint(":no"), "on its way to :noh")
        XCTAssertEqual(hint(":%s/aa"), .init("2 matches"))
        XCTAssertEqual(hint(":%s/aa/x"), .init("1 substitution"))
        XCTAssertEqual(hint(":%s/aa/x/g"), .init("2 substitutions"))
        XCTAssertEqual(hint(":%s/zz"), .init("No match", isError: true))
        XCTAssertEqual(hint(":%s//x/"), .init("No previous search pattern", isError: true))
        XCTAssertEqual(hint(":%s//x/g", search: "bb"), .init("1 substitution"))
        XCTAssertEqual(hint(":%s/a\\(/x/")?.isError, true)
        XCTAssertEqual(hint(":%s/a.a/x/"), .init("1 substitution"), "a.a matches \"a a\"")
        XCTAssertEqual(hint(":2,1s/a/x/"), .init("Backwards range", isError: true))
        XCTAssertEqual(hint(":5s/a/x/"), .init("Invalid range", isError: true))
        XCTAssertNil(hint(":2"))
        XCTAssertNil(hint("/"))
        XCTAssertEqual(hint("/aa"), .init("2/2"), "the first match after the caret is the second")
        XCTAssertEqual(hint("/zz"), .init("No match", isError: true))

        var (vim, state) = typing(":wed", in: "x")
        vim.cancel(in: &state)
        XCTAssertNil(vim.promptHint, "Escape clears it")
    }

    func testReplacementOnlyChangesReuseTheMatchesOnALargeDocument() {
        // ~4 MB, 100,000 lines and 200,000 matches.
        let text = String(repeating: "int value = other_int + 40; // padding text here\n", count: 100_000)
        var (vim, state) = typing(":%s/int/", in: text)
        let started = MonotonicClock.now()
        for key in "long/g" { _ = vim.input(key, in: &state) }
        let typing = MonotonicClock.now() - started
        XCTAssertEqual(vim.preview?.matches.count, 200_000)
        let commitStart = MonotonicClock.now()
        _ = vim.submit(in: &state)
        let commit = MonotonicClock.now() - commitStart
        XCTAssertTrue(state.text.hasPrefix("long value = other_long + 40;"))
        print("substitute on \(text.utf8.count) bytes: typing 5 keys \(typing) s, commit \(commit) s")
    }
}

/// Seconds on a monotonic clock, for the timing printout above.
private enum MonotonicClock {
    static func now() -> Double {
        var ts = timespec()
        clock_gettime(CLOCK_MONOTONIC, &ts)
        return Double(ts.tv_sec) + Double(ts.tv_nsec) / 1e9
    }
}
