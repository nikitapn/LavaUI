import Foundation
import LavaLSPCore
import LavaText
import LavaUI

/// The completion list as the session keeps it: everything the server
/// offered, and the part of it that still matches what has been typed.
struct CompletionSession {
    let documentID: Int
    /// Character offset where the word being completed starts.
    let anchor: Int
    let items: [CompletionItem]
    let isIncomplete: Bool
    let encoding: PositionEncoding
    /// Where the caret was when the server was asked: what its ranges are
    /// relative to.
    var askedAt: Int = 0
    /// Indices into `items`, best first.
    var shown: [Int]
    var selected = 0
}

enum HoverSource { case pointer, caret }

/// Hover cards and completion: what a language server says about the code
/// under the pointer and at the caret.
extension EditorSession {
    // MARK: Hover

    /// The pointer came to rest on a character, or left the text.
    func pointerMoved(to offset: Int?) {
        scheduleHover(at: offset, source: .pointer)
    }

    func vimHoverMoved(to offset: Int?) {
        scheduleHover(at: offset, source: .caret)
    }

    func dismissHover() {
        guard hoverSource != nil || hoverCard != nil else { return }
        hoverSource = nil
        hoverGeneration &+= 1
        hoverDelay?.cancel()
        hoverDelay = nil
        hoverCard = nil
    }

    private func scheduleHover(at offset: Int?, source: HoverSource) {
        guard let offset else {
            if hoverSource == source { dismissHover() }
            return
        }
        guard eldocMode, active.url != nil, completion == nil, controller.vimPrompt.isEmpty,
              controller.pendingVimInput.isEmpty else { return }
        if hoverSource == source, hoverCard?.anchor.contains(offset) == true { return }
        dismissHover()
        hoverSource = source
        let owner = LanguageSessionRef(self)
        let document = active.id
        let revision = self.revision
        let generation = hoverGeneration
        let delay = DispatchWorkItem {
            MainQueue.async {
                guard let session = owner.session, session.hoverGeneration == generation else { return }
                session.hoverDelay = nil
                session.requestHover(at: offset, document: document, revision: revision, generation: generation)
            }
        }
        hoverDelay = delay
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.5, execute: delay)
    }

    private func isCurrentHover(at offset: Int, document: Int, revision: Int, generation: Int) -> Bool {
        eldocMode && hoverGeneration == generation && active.id == document && self.revision == revision
            && completion == nil && (hoverSource != .caret || controller.vimHoverOffset == offset)
    }

    private func requestHover(at offset: Int, document: Int, revision: Int, generation: Int) {
        guard isCurrentHover(at: offset, document: document, revision: revision, generation: generation) else { return }
        syncLanguageServers()
        guard let server = languageServers.ready(document) else { return }
        let positions = languageServers.positions(for: document, text: active.text, encoding: server.encoding)
        guard let position = positions.position(atCharacterOffset: offset) else { return }
        let owner = LanguageSessionRef(self)
        server.client.hover(uri: server.uri, at: position, timeout: 5) { result in
            MainQueue.async {
                guard let session = owner.session,
                      session.isCurrentHover(at: offset, document: document, revision: revision, generation: generation),
                      case .success(let hover?) = result else { return }
                let lines = HoverPresentation.lines(hover)
                guard !lines.isEmpty else { return }
                // The server's range for the symbol, or the character itself.
                let anchor = hover.range.flatMap { positions.characterRange(for: $0) }
                    .flatMap { $0.isEmpty ? nil : $0 } ?? offset..<(offset + 1)
                guard anchor.contains(offset) else { return }
                session.hoverCard = EditorHoverCard(
                    anchor: anchor, lines: lines.map { EditorCardLine($0.text, isCode: $0.isCode) }
                )
            }
        }
    }

    // MARK: Completion

    /// The list as the editor draws it.
    func completionList() -> EditorCompletionList? {
        guard let completion, completion.documentID == active.id, !completion.shown.isEmpty else { return nil }
        let items = completion.shown.map { index in
            let item = completion.items[index]
            return EditorCompletionItem(
                label: item.label, detail: item.detail,
                kind: CompletionRanking.glyph(forKind: item.kind)
            )
        }
        return EditorCompletionList(anchor: completion.anchor, items: items, selected: completion.selected)
    }

    /// After every edit made through the editor. Narrows an open list, or
    /// opens one when what was just typed is the start or the middle of a
    /// name, or a member access.
    func textEdited(typedOne: Bool) {
        dismissHover()
        guard let prefix = controller.linePrefix(maxCharacters: 120),
              let caret = controller.caretOffset() else {
            completion = nil
            return
        }
        let word = String(prefix.reversed().prefix { TextEditingState.isWordCharacter($0) }.reversed())
        if var open = completion, open.documentID == active.id {
            guard caret - word.count == open.anchor else {
                completion = nil
                if typedOne, Self.triggers(prefix) { scheduleCompletion() }
                return
            }
            if open.isIncomplete {
                scheduleCompletion()
                return
            }
            open.shown = CompletionRanking.rank(open.items, prefix: word)
            open.selected = 0
            completion = open.shown.isEmpty ? nil : open
            return
        }
        if typedOne, Self.triggers(prefix) { scheduleCompletion() }
    }

    /// A name being typed, or the character after which a member comes.
    private static func triggers(_ prefix: String) -> Bool {
        guard let last = prefix.last else { return false }
        if TextEditingState.isWordCharacter(last) { return true }
        return last == "." || prefix.hasSuffix("->") || prefix.hasSuffix("::")
    }

    /// Ctrl+Space, or a trigger: asks once the typing pauses.
    func scheduleCompletion(immediately: Bool = false) {
        dismissHover()
        completionGeneration &+= 1
        let generation = completionGeneration
        let owner = LanguageSessionRef(self)
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + (immediately ? 0 : 0.12)) {
            MainQueue.async {
                guard let session = owner.session, session.completionGeneration == generation else { return }
                session.requestCompletion(generation: generation)
            }
        }
    }

    private func requestCompletion(generation: Int) {
        syncLanguageServers()
        guard let server = languageServers.ready(active.id),
              let caret = controller.caretOffset(),
              let prefix = controller.linePrefix(maxCharacters: 120) else { return }
        let positions = languageServers.positions(for: active.id, text: active.text, encoding: server.encoding)
        guard let position = positions.position(atCharacterOffset: caret) else { return }
        let word = prefix.reversed().prefix { TextEditingState.isWordCharacter($0) }.count
        let anchor = caret - word
        let owner = LanguageSessionRef(self)
        let document = active.id
        let encoding = server.encoding
        server.client.completion(uri: server.uri, at: position, timeout: 5) { result in
            MainQueue.async {
                guard let session = owner.session, session.completionGeneration == generation,
                      session.active.id == document, case .success(let list) = result,
                      let caretNow = session.controller.caretOffset(),
                      let prefixNow = session.controller.linePrefix(maxCharacters: 120) else { return }
                // Typed past the word, or moved away, while the server worked.
                let typed = String(prefixNow.reversed().prefix { TextEditingState.isWordCharacter($0) }.reversed())
                guard caretNow - typed.count == anchor else { return }
                let shown = CompletionRanking.rank(list.items, prefix: typed)
                session.completion = shown.isEmpty ? nil : CompletionSession(
                    documentID: document, anchor: anchor, items: list.items,
                    isIncomplete: list.isIncomplete, encoding: encoding, askedAt: caret, shown: shown
                )
            }
        }
    }

    /// Keys the list takes while it is up; anything else closes the hover card
    /// and goes on to the editor.
    func editorKey(_ event: KeyEvent) -> Bool {
        dismissHover()
        if event.key == KeyCode.space, event.control {
            scheduleCompletion(immediately: true)
            return true
        }
        guard var open = completion, open.documentID == active.id, !open.shown.isEmpty else {
            if event.key == KeyCode.escape, find.isOpen { closeFind() }
            if handleOrgKey(event) { return true }
            // Let the editor handle its selection after the overlay closes.
            return false
        }
        let count = open.shown.count
        switch event.key {
        case KeyCode.down: open.selected = (open.selected + 1) % count
        case KeyCode.up: open.selected = (open.selected + count - 1) % count
        case KeyCode.pageDown: open.selected = min(count - 1, open.selected + EditorCompletionList.visibleRows)
        case KeyCode.pageUp: open.selected = max(0, open.selected - EditorCompletionList.visibleRows)
        case KeyCode.enter, KeyCode.tab:
            acceptCompletion(open.selected)
            return true
        case KeyCode.escape:
            completion = nil
            return true
        case KeyCode.left, KeyCode.right, KeyCode.home, KeyCode.end:
            completion = nil
            return false
        default:
            return false
        }
        completion = open
        return true
    }

    /// A row was clicked (an index into what is shown), or the editor was
    /// clicked somewhere else (nil).
    func completionPicked(_ row: Int?) {
        guard let row else {
            completion = nil
            return
        }
        acceptCompletion(row)
    }

    private func handleOrgKey(_ event: KeyEvent) -> Bool {
        let lang = active.language
        guard (lang == .org || lang == .markdown), !active.hasInvalidUTF8,
              let caret = controller.caretOffset() else { return false }
        let tableStyle: OrgTable.Style = lang == .markdown ? .markdown : .org

        // Ctrl+Enter / Alt+Enter: toggle checkbox or (in Org) cycle TODO keyword on the current line.
        if event.key == KeyCode.enter, (event.control || event.alt), !event.superKey {
            let edit = OrgActions.toggleCheckbox(in: active.text, at: caret)
                ?? (lang == .org ? OrgActions.cycleTodo(in: active.text, at: caret) : nil)
            if let edit {
                return controller.insert(
                    edit.replacement,
                    replacing: edit.range,
                    caretAt: edit.caret - edit.range.lowerBound
                )
            }
            return false
        }

        guard !event.control, !event.alt, !event.superKey else { return false }

        // Inside a pipe table: Tab / Shift+Tab / Enter handle alignment & cell navigation.
        if event.key == KeyCode.tab {
            if let edit = OrgTable.tab(in: active.text, at: caret, backwards: event.shift, style: tableStyle) {
                return controller.insert(
                    edit.replacement,
                    replacing: edit.range,
                    caretAt: edit.caret - edit.range.lowerBound
                )
            }
            // Outside a table (in Normal mode or non-Vim): Tab folds heading/drawer/block,
            // Shift+Tab cycles global overview folding.
            if !vimEnabled || vimStatus != VimEditing.Mode.insert.rawValue {
                if event.shift {
                    return cycleOrgGlobalFolds()
                }
                if let line = controller.caretLine(), line > 0 {
                    return toggleOrgFold(atLine: line - 1)
                }
            }
            return false
        }

        if event.key == KeyCode.enter, !event.shift,
           !vimEnabled || vimStatus == VimEditing.Mode.insert.rawValue
        {
            if let edit = OrgTable.newline(in: active.text, at: caret, style: tableStyle) {
                return controller.insert(
                    edit.replacement,
                    replacing: edit.range,
                    caretAt: edit.caret - edit.range.lowerBound
                )
            }
        }
        return false
    }

    private func acceptCompletion(_ row: Int) {
        guard let open = completion, open.shown.indices.contains(row),
              let caret = controller.caretOffset() else { return }
        completion = nil
        let item = open.items[open.shown[row]]
        var start = open.anchor
        var end = caret
        var text = item.insertText ?? item.label
        if let edit = item.textEdit {
            // The server's range is for the text it was asked about; its end
            // is wherever the caret has got to since.
            let positions = languageServers.positions(for: active.id, text: active.text, encoding: open.encoding)
            if let range = positions.characterRange(for: edit.insert), range.lowerBound <= caret {
                start = range.lowerBound
                // A plain edit (one range, not insert-and-replace) replaces
                // all of it — a quoted key, its closing quote included —
                // shifted by what was typed since the server was asked.
                if edit.insert == edit.replace, range.upperBound > open.askedAt {
                    end = max(caret, range.upperBound + caret - open.askedAt)
                }
            }
            text = edit.newText
        }
        var caretAt: Int?
        if item.isSnippet {
            let expanded = SnippetText.expand(text)
            text = expanded.text
            caretAt = expanded.caret
        }
        insertingCompletion = true
        controller.insert(text, replacing: start..<max(start, end), caretAt: caretAt)
        insertingCompletion = false
    }
}
