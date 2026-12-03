import XCTest
@testable import LavaUI

final class VimInputTests: XCTestCase {
    override func tearDown() {
        FocusManager.clear()
        super.tearDown()
    }

    private func type(_ keys: String) {
        for character in keys { XCTAssertTrue(FocusManager.handle(character: character)) }
    }

    func testMouseSelectionHasAnInclusiveVisualCursorInBothDirections() throws {
        var text = "abcd"
        let binding = Binding(get: { text }, set: { text = $0 })
        let registers = VimRegisters()
        let view = EditorView(text: binding, vimRegisters: registers)
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        for (start, end, caret) in [(1, 3, 2), (3, 1, 1)] {
            pane.editing.setCursor(pane.editing.index(atOffset: start))
            pane.editing.setCursor(pane.editing.index(atOffset: end), extending: true)
            pane.adoptVimMouseSelection()
            XCTAssertEqual(pane.vim?.mode, .visual)
            XCTAssertEqual(pane.displayCaretPosition().offset, caret)
            type("y")
            XCTAssertEqual(registers.text, "bc")
        }
    }

    func testPageCommandsScrollTheViewportAndExtendVisualSelection() throws {
        var text = (0..<90).map { "line " + String($0) }.joined(separator: "\n")
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let height = (pane.font ?? FontStore.default)?.lineHeight ?? 18
        pane.viewportHeight = height * 10 + 2 * pane.textInset
        type("v")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.f, mods: KeyMods.control)))
        XCTAssertEqual(pane.displayCaretPosition().row, 8)
        XCTAssertEqual(pane.scrollY, Double(height) * 8, accuracy: 0.01)
        XCTAssertEqual(pane.vim?.mode, .visual)
        XCTAssertTrue(pane.editing.hasSelection)
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.b, mods: KeyMods.control)))
        XCTAssertEqual(pane.scrollY, 0, accuracy: 0.01)
        XCTAssertEqual(pane.displayCaretPosition().row, 9)
    }

    func testPendingCommandFollowsFocusedEditor() throws {
        var text = "one two three"
        let binding = Binding(get: { text }, set: { text = $0 })
        let controller = EditorController()
        let editor = EditorView(text: binding, controller: controller, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(editor.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        type("2d3")
        XCTAssertEqual(controller.pendingVimInput, "2d3")
        type("w")
        XCTAssertEqual(controller.pendingVimInput, "")
        type(" f")
        XCTAssertEqual(controller.pendingVimInput, " f")
        _ = FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0))
        type("/foo")
        _ = FocusManager.handle(KeyEvent(key: KeyCode.backspace, mods: 0))
        XCTAssertEqual(controller.pendingVimInput, "/fo")
        FocusManager.clear()
        XCTAssertEqual(controller.pendingVimInput, "")
        controller.focus()
        XCTAssertEqual(controller.pendingVimInput, "")
        type("ihello")
        XCTAssertEqual(controller.pendingVimInput, "")
    }

    func testVimHoverFollowsNormalMotionsAndClearsForPromptsAndFocusLoss() throws {
        let text = Binding.constant("one two three")
        let controller = EditorController()
        var reported: Int?
        var editor = EditorView(text: text, controller: controller, vimRegisters: VimRegisters())
        editor.onVimHover = { reported = $0 }
        let leaf = try XCTUnwrap(editor.mountPrimitive() as? LeafNode)
        leaf.focusSelf(binding: text, onSubmit: nil)
        type("w")
        XCTAssertEqual(reported, 4)
        XCTAssertEqual(controller.vimHoverOffset, 4)

        type("/")
        XCTAssertNil(reported)
        XCTAssertNil(controller.vimHoverOffset)
        _ = FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0))
        type("w")
        XCTAssertEqual(reported, 8)
        FocusManager.clear()
        XCTAssertNil(reported)
        XCTAssertNil(controller.vimHoverOffset)
    }

    func testLeaderFocusInsertAndEditorActions() throws {
        var text = ""
        let binding = Binding(get: { text }, set: { text = $0 })
        let registers = VimRegisters()
        var actions: [VimAction] = []
        var status = ""
        let editor = EditorView(text: binding, vimRegisters: registers,
                                onVimStatus: { status = $0 }, onVimAction: { actions.append($0) })
        let leaf = try XCTUnwrap(editor.mountPrimitive() as? LeafNode)
        leaf.focusSelf(binding: binding, onSubmit: nil)
        type("ihello world")
        XCTAssertEqual(status, "INSERT")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0)))
        XCTAssertEqual(text, "hello world")
        XCTAssertEqual(status, "NORMAL")
        XCTAssertEqual(leaf.editing.offset(of: leaf.editing.focus), 10)
        type("u")
        XCTAssertEqual(text, "")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.r, mods: KeyMods.control)))
        XCTAssertEqual(text, "hello world")
        type(" ff pf")
        type(" f")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0)))
        // Escape dropped the pending leader: this `f` starts a find, not ` ff`.
        type("f")
        XCTAssertEqual(actions.count, 2)
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0)))
        type("gd:w")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.enter, mods: 0)))
        XCTAssertEqual(actions, [.command("file.find-file"), .command("file.find-project-file"), .definition, .command("file.save")])
        type(" p")
        var query = ""
        let search = Binding(get: { query }, set: { query = $0 })
        let field = try XCTUnwrap(TextField(text: search).mountPrimitive() as? LeafNode)
        field.focusSelf(binding: search, onSubmit: nil)
        type(" ff")
        leaf.focusSelf(binding: binding, onSubmit: nil)
        type("f")
        XCTAssertEqual(actions.count, 4)
        XCTAssertEqual(query, " ff")
    }

    func testDocumentLeaderSearchIsNormalModeOnly() throws {
        var text = ""
        var actions: [VimAction] = []
        let binding = Binding(get: { text }, set: { text = $0 })
        var view = EditorView(text: binding, vimRegisters: VimRegisters(), onVimAction: { actions.append($0) })
        view.vimLeaderCommands = [" r/": "notes.search", " ri": "notes.insert"]
        let leaf = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        leaf.focusSelf(binding: binding, onSubmit: nil)
        type(" r")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0)))
        type(" r/ ri")
        XCTAssertEqual(actions, [.command("notes.search"), .command("notes.insert")])
        type("i r/")
        XCTAssertEqual(text, " r/")
        XCTAssertEqual(actions.count, 2)
    }

    func testRefocusAfterPickerReturnsToSameEditorWhenVimIsToggled() throws {
        var text = "new"
        let binding = Binding(get: { text }, set: { text = $0 })
        var view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let target = try XCTUnwrap(FocusManager.focusedID)
        FocusManager.clear()
        view.vimRegisters = nil
        _ = view.reconcilePrimitive(pane)
        XCTAssertTrue(FocusManager.refocus(target))
        type("i")
        XCTAssertEqual(text, "inew")
    }

    func testTabSwitchDropsPendingOperatorAndSharesRegister() throws {
        let store = EditorStateStore()
        let registers = VimRegisters()
        var documents = ["first", "second"]
        var tab = 0
        let binding = Binding(get: { documents[tab] }, set: { documents[tab] = $0 })
        func view() -> EditorView {
            EditorView(text: binding, stateStore: store, stateKey: tab, vimRegisters: registers)
        }
        let leaf = try XCTUnwrap(view().mountPrimitive() as? LeafNode)
        leaf.focusSelf(binding: binding, onSubmit: nil)
        type("yyd")
        tab = 1
        _ = view().reconcilePrimitive(leaf)
        type("p")
        XCTAssertEqual(documents[1], "second\nfirst")
        type("iX")
        tab = 0
        _ = view().reconcilePrimitive(leaf)
        XCTAssertEqual(leaf.vim?.mode, .normal)
        XCTAssertEqual(documents[0], "first")
        tab = 1
        _ = view().reconcilePrimitive(leaf)
        type("u")
        XCTAssertEqual(documents[1], "second\nfirst")
    }

    func testReadOnlyAllowsYankAndNavigation() throws {
        let binding = Binding.constant("one two")
        let registers = VimRegisters()
        let editor = EditorView(text: binding, isReadOnly: true, vimRegisters: registers)
        let leaf = try XCTUnwrap(editor.mountPrimitive() as? LeafNode)
        leaf.editing.setCursor(leaf.editing.text.startIndex)
        leaf.focusSelf(binding: binding, onSubmit: nil)
        type("wyyxidw")
        XCTAssertEqual(leaf.editing.text, "one two")
        XCTAssertEqual(leaf.editing.offset(of: leaf.editing.focus), 4)
        XCTAssertEqual(registers.text, "one two\n")
    }

    func testSubstitutePreviewScrollsToTheMatchAndEscapeLeavesEverythingAsItWas() throws {
        var text = (0..<90).map { "line " + String($0) }.joined(separator: "\n") + "\nneedle here"
        let original = text
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let height = (pane.font ?? FontStore.default)?.lineHeight ?? 18
        pane.viewportHeight = height * 10 + 2 * pane.textInset
        let revision = pane.editing.revision

        type(":%s/needle")
        XCTAssertEqual(pane.vim?.preview?.matches.count, 1)
        XCTAssertGreaterThan(pane.scrollY, 0, "the match is brought on screen")
        XCTAssertEqual(pane.editing.offset(of: pane.editing.focus), 0, "the caret stays where :s acts from")
        type("/pin")
        XCTAssertEqual(pane.vim?.preview?.replacements, ["pin"])
        XCTAssertEqual(text, original, "a preview edits nothing")

        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0)))
        XCTAssertNil(pane.vim?.preview)
        XCTAssertEqual(pane.scrollY, 0, accuracy: 0.01)
        XCTAssertEqual(pane.editing.revision, revision)
        XCTAssertEqual(text, original)

        type(":%s/needle/pin/")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.enter, mods: 0)))
        XCTAssertTrue(text.hasSuffix("\npin here"))
        XCTAssertEqual(pane.displayCaretPosition().row, 90)
        type("u")
        XCTAssertEqual(text, original)
    }

    func testSubstituteInAReadOnlyEditorReportsAndEditsNothing() throws {
        let text = "aa aa"
        var actions: [VimAction] = []
        let view = EditorView(text: .constant(text), isReadOnly: true, vimRegisters: VimRegisters(),
                              onVimAction: { actions.append($0) })
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: .constant(text), onSubmit: nil)
        type(":s/aa/b/")
        XCTAssertNotNil(pane.vim?.preview, "the preview still shows what it would do")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.enter, mods: 0)))
        XCTAssertEqual(pane.editing.text, text)
        XCTAssertEqual(actions, [.notice("The document is read-only")])
    }

    func testCommandLineEditsAtItsCursorAndRecallsHistory() throws {
        var text = "foo bar\nbaz"
        let binding = Binding(get: { text }, set: { text = $0 })
        let registers = VimRegisters()
        let view = EditorView(text: binding, vimRegisters: registers)
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        func key(_ code: Int32, _ mods: Int32 = 0) { XCTAssertTrue(FocusManager.handle(KeyEvent(key: code, mods: mods))) }
        let vim = try XCTUnwrap(pane.vim)

        type(":abc")
        key(KeyCode.left); key(KeyCode.left)
        type("X")
        XCTAssertEqual(vim.commandLine, ":aXbc")
        XCTAssertEqual(vim.commandLineCursor, 3)
        key(KeyCode.home); key(KeyCode.delete)
        XCTAssertEqual(vim.commandLine, ":Xbc")
        key(KeyCode.end); key(KeyCode.w, KeyMods.control)
        XCTAssertEqual(vim.commandLine, ":", "Ctrl+W takes the word, and stays in the prompt")
        key(KeyCode.backspace)
        XCTAssertEqual(vim.commandLine, "", "Backspace on an empty prompt closes it")

        type(":s/bar/qux/")
        key(KeyCode.enter)
        XCTAssertEqual(text, "foo qux\nbaz")
        type(":2")
        key(KeyCode.enter)
        type("/ba")
        key(KeyCode.enter)

        type(":s")
        key(KeyCode.up)
        XCTAssertEqual(vim.commandLine, ":s/bar/qux/", "Up recalls the newest entry starting with what was typed")
        key(KeyCode.up)
        XCTAssertEqual(vim.commandLine, ":s/bar/qux/", "nothing older matches")
        key(KeyCode.down)
        XCTAssertEqual(vim.commandLine, ":s", "past the newest, what was typed comes back")
        key(KeyCode.up)
        key(KeyCode.left)
        type("!")
        XCTAssertEqual(vim.commandLine, ":s/bar/qux!/", "a recalled entry is edited like a typed one")
        key(KeyCode.escape)

        type(":")
        key(KeyCode.up)
        XCTAssertEqual(vim.commandLine, ":2")
        key(KeyCode.escape)
        type("?")
        key(KeyCode.up)
        XCTAssertEqual(vim.commandLine, "?ba", "searches share a history, without their / or ?")
        key(KeyCode.u, KeyMods.control)
        XCTAssertEqual(vim.commandLine, "?")
        key(KeyCode.escape)
    }

    func testSearchCentresAMatchOffScreenAndZPlacesTheLine() throws {
        var text = (0..<90).map { "line " + String($0) }.joined(separator: "\n")
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let h = Double((pane.font ?? FontStore.default)?.lineHeight ?? 18)
        pane.viewportHeight = Float(h) * 10 + 2 * pane.textInset
        func enter() { XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.enter, mods: 0))) }

        type("/line 5")
        enter()
        XCTAssertEqual(pane.displayCaretPosition().row, 5)
        XCTAssertEqual(pane.scrollY, 0, accuracy: 0.01, "a match already in view leaves the view alone")
        type("n")
        XCTAssertEqual(pane.displayCaretPosition().row, 50)
        XCTAssertEqual(pane.scrollY, h * 50 - h * 4.5, accuracy: 0.01, "off screen: centred")
        type("n")
        XCTAssertEqual(pane.displayCaretPosition().row, 51)
        XCTAssertEqual(pane.scrollY, h * 45.5, accuracy: 0.01, "the next one is in view, so nothing moves")

        type("zt")
        XCTAssertEqual(pane.scrollY, h * 51, accuracy: 0.01)
        type("zb")
        XCTAssertEqual(pane.scrollY, h * 42, accuracy: 0.01)
        type("zz")
        XCTAssertEqual(pane.scrollY, h * 46.5, accuracy: 0.01)
        type("20zt")
        XCTAssertEqual(pane.displayCaretPosition().row, 19)
        XCTAssertEqual(pane.scrollY, h * 19, accuracy: 0.01)
        type("gg")
        type("zz")
        XCTAssertEqual(pane.scrollY, 0, accuracy: 0.01, "clamped at the top")
        type(":80")
        enter()
        XCTAssertEqual(pane.scrollY, h * 74.5, accuracy: 0.01, ":80 is row 79, centred")
    }

    func testMarkJumpsCentreOnlyOffScreenDestinations() throws {
        var text = (0..<90).map { "  line " + String($0) }.joined(separator: "\n")
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let h = Double((pane.font ?? FontStore.default)?.lineHeight ?? 18)
        pane.viewportHeight = Float(h) * 10 + 2 * pane.textInset
        func column() -> Int {
            let caret = pane.displayCaretPosition()
            return caret.offset - pane.editing.layout.rows[caret.row].lowerBound
        }

        type("51G4lma52Gmbgg")
        type("'a")
        XCTAssertEqual(pane.displayCaretPosition().row, 50)
        XCTAssertEqual(column(), 2)
        XCTAssertEqual(pane.scrollY, h * 45.5, accuracy: 0.01)

        type("`b")
        XCTAssertEqual(pane.displayCaretPosition().row, 51)
        XCTAssertEqual(column(), 4)
        XCTAssertEqual(pane.scrollY, h * 45.5, accuracy: 0.01, "an already visible mark leaves the view alone")

        type("ggzt")
        XCTAssertEqual(pane.scrollY, 0, accuracy: 0.01)
        type("``")
        XCTAssertEqual(pane.displayCaretPosition().row, 51)
        XCTAssertEqual(pane.scrollY, h * 46.5, accuracy: 0.01, "the previous jump position is also centred")
    }

    func testScreenMotionsAndScrollingKeepTheColumn() throws {
        var text = (0..<90).map { "line " + String($0) }.joined(separator: "\n")
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let h = Double((pane.font ?? FontStore.default)?.lineHeight ?? 18)
        pane.viewportHeight = Float(h) * 10 + 2 * pane.textInset
        func key(_ code: Int32, _ mods: Int32 = 0) { XCTAssertTrue(FocusManager.handle(KeyEvent(key: code, mods: mods))) }
        func row() -> Int { pane.displayCaretPosition().row }
        func column() -> Int { pane.displayCaretPosition().offset - pane.editing.layout.rows[row()].lowerBound }

        type("ll")
        key(KeyCode.d, KeyMods.control)
        XCTAssertEqual(row(), 5)
        XCTAssertEqual(column(), 2, "the column stays")
        XCTAssertEqual(pane.scrollY, h * 5, accuracy: 0.01)
        key(KeyCode.u, KeyMods.control)
        XCTAssertEqual(row(), 0)
        XCTAssertEqual(pane.scrollY, 0, accuracy: 0.01)

        type("L")
        XCTAssertEqual(row(), 9)
        XCTAssertEqual(column(), 2)
        type("M")
        XCTAssertEqual(row(), 4)
        type("3H")
        XCTAssertEqual(row(), 2)

        key(KeyCode.e, KeyMods.control)
        key(KeyCode.e, KeyMods.control)
        key(KeyCode.e, KeyMods.control)
        XCTAssertEqual(pane.scrollY, h * 3, accuracy: 0.01)
        XCTAssertEqual(row(), 3, "Ctrl+E carries the cursor only once it would leave the view")
        key(KeyCode.y, KeyMods.control)
        XCTAssertEqual(pane.scrollY, h * 2, accuracy: 0.01)
        XCTAssertEqual(row(), 3, "still in view: it stays")

        type("dL")
        XCTAssertTrue(text.hasPrefix("line 0\nline 1\nline 2\nline 12\n"), "dL takes the lines to the bottom of the view")
    }

    func testIncrementAndShiftFollowTheEditorsIndent() throws {
        var text = "x 9\nab"
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding,
                              indentationFormat: EditorIndentationFormat(tabSize: 4, insertSpaces: false),
                              vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.a, mods: KeyMods.control)))
        XCTAssertEqual(text, "x 10\nab")
        type("j>>")
        XCTAssertEqual(text, "x 10\n\tab", "tabs, as the editor indents")
        type(">>")
        XCTAssertEqual(text, "x 10\n\t\tab")
        type("<<")
        XCTAssertEqual(text, "x 10\n\tab")
    }

    func testJumpKeysAndLeaderSearchAskTheEditor() throws {
        var text = "one two"
        let binding = Binding(get: { text }, set: { text = $0 })
        var actions: [VimAction] = []
        let view = EditorView(text: binding, vimRegisters: VimRegisters(), onVimAction: { actions.append($0) })
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        type("2d")
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.o, mods: KeyMods.control)))
        XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.i, mods: KeyMods.control)))
        type(" /")
        XCTAssertEqual(actions, [.command("view.go-back"), .command("view.go-forward"), .command("view.search")])
        type("w")
        XCTAssertEqual(text, "one two", "Ctrl+O dropped the pending 2d")
    }

    func testSearchStaysHighlightedUntilNohAndExCommandsReachTheEditor() throws {
        var text = "one two\none"
        let binding = Binding(get: { text }, set: { text = $0 })
        var actions: [VimAction] = []
        let view = EditorView(text: binding, vimRegisters: VimRegisters(), onVimAction: { actions.append($0) })
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let vim = try XCTUnwrap(pane.vim)
        func enter() { XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.enter, mods: 0))) }
        func highlighted() -> [Range<Int>]? { vim.searchHighlight(in: pane.editing, lines: 0..<text.count)?.matches }

        XCTAssertNil(highlighted())
        type("/one")
        enter()
        XCTAssertEqual(highlighted(), [0..<3, 8..<11], "the matches stay highlighted after Enter")
        type(":noh")
        enter()
        XCTAssertNil(highlighted())
        type("n")
        XCTAssertEqual(highlighted()?.count, 2, "n shows them again")

        for command in [":q", ":wq", ":x!", ":e src/a.c", ":e!", ":bn", ":bp"] {
            type(command)
            enter()
        }
        XCTAssertEqual(actions, [
            .closeTab(write: false, onlyIfModified: false, force: false),
            .closeTab(write: true, onlyIfModified: false, force: false),
            .closeTab(write: true, onlyIfModified: true, force: true),
            .edit(path: "src/a.c", force: false), .edit(path: "", force: true),
            .switchTab(next: true), .switchTab(next: false),
        ])
    }

    func testEscapeInNormalModeClearsSearchHighlight() throws {
        var text = "one two\none three"
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        let vim = try XCTUnwrap(pane.vim)
        func enter() { XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.enter, mods: 0))) }
        func escape() { XCTAssertTrue(FocusManager.handle(KeyEvent(key: KeyCode.escape, mods: 0))) }
        func highlighted() -> [Range<Int>]? { vim.searchHighlight(in: pane.editing, lines: 0..<text.count)?.matches }

        type("/one")
        enter()
        XCTAssertEqual(highlighted(), [0..<3, 8..<11], "matches are highlighted after /one + Enter")

        // Pressing Escape in Normal mode clears the search highlight.
        escape()
        XCTAssertNil(highlighted(), "Escape in Normal mode should clear search highlight")

        // Pressing n still recalls the last search pattern and re-highlights matches.
        type("n")
        XCTAssertEqual(highlighted(), [0..<3, 8..<11], "n should re-highlight the last search pattern")
    }

    func testUnnamedRegisterUsesSystemClipboardForYankAndPaste() throws {
        var clipboard = ""
        let registers = VimRegisters()
        registers.clipboardRead = { clipboard }
        registers.clipboardWrite = { clipboard = $0 }

        var text = "alpha\nbeta"
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: registers)
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)

        // yy mirrors to the system clipboard.
        type("yy")
        XCTAssertEqual(clipboard, "alpha\n")

        // External clipboard text (characterwise) is pasted inline by p.
        clipboard = "XYZ"
        type("p")
        XCTAssertEqual(text, "aXYZlpha\nbeta")

        // External clipboard text ending with newline is pasted linewise by p.
        clipboard = "external line\n"
        type("p")
        XCTAssertEqual(text, "aXYZlpha\nexternal line\nbeta")
    }

    func testScreenRowMotionsRunThroughTheEditor() throws {
        // `gj` asks the editor for its rows while the buffer is borrowed for
        // the input; reading the live state there was an access conflict.
        var text = "ab\ncd\nef"
        let binding = Binding(get: { text }, set: { text = $0 })
        let view = EditorView(text: binding, vimRegisters: VimRegisters())
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        pane.focusSelf(binding: binding, onSubmit: nil)
        type("lgj")
        XCTAssertEqual(pane.displayCaretPosition().offset, 4)
        type("gjgk")
        XCTAssertEqual(pane.displayCaretPosition().offset, 4)
        type("dgj")
        XCTAssertEqual(text, "ab\ncf")
    }
}
