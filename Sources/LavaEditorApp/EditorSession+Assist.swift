import Foundation
import LavaExtensionProtocol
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
        hoverParts = [:]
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
        requestExtensionHover(at: offset, document: document, revision: revision, generation: generation)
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
                session.showHoverPart(0, anchor: anchor, lines: lines.map { EditorCardLine($0.text, isCode: $0.isCode) })
            }
        }
    }

    /// One source's answer into the card: the parts in order, a blank line
    /// between them, about the first part's range.
    private func showHoverPart(_ order: Int, anchor: Range<Int>, lines: [EditorCardLine]) {
        hoverParts[order] = (anchor, lines)
        let parts = hoverParts.sorted { $0.key < $1.key }.map(\.value)
        var merged: [EditorCardLine] = []
        for part in parts {
            if !merged.isEmpty { merged.append(EditorCardLine("", isCode: false)) }
            merged += part.lines
        }
        hoverCard = EditorHoverCard(anchor: parts[0].anchor, lines: merged)
    }

    /// `"kind": "hover"` extensions for the document, asked off the main
    /// thread with the text as it is; each answer joins the card on arrival.
    private func requestExtensionHover(at offset: Int, document: Int, revision: Int, generation: Int) {
        guard let models = modelCommands, active.preview == nil else { return }
        let providers = extensions.commands.filter {
            $0.command.kind == .hover && $0.command.matches(language: active.language.rawValue, url: active.url)
        }
        let text = active.text
        guard !providers.isEmpty, text.utf8.count <= SelectionExtension.limit,
              let byte = Self.utf8Offset(ofCharacter: offset, in: text) else { return }
        let path = active.url?.path ?? "", root = extensionWorkspaceRoot, log = extensionLog.sink
        let owner = LanguageSessionRef(self)
        for (index, provider) in providers.enumerated() {
            let invocation = EditorInvocation.hover(commandID: provider.command.id,
                                                    document: ActionDocument(path: path, text: text), offset: byte)
            DispatchQueue.global(qos: .userInitiated).async {
                let answer: HoverAnswer?
                do {
                    let result = try models.invoke(provider, invocation, root: root, timeout: 3)
                    if let error = result.error { throw ModelCommands.Failure(message: error) }
                    answer = result.hover
                } catch {
                    log.failure("\(provider.command.title): \((error as? LocalizedError)?.errorDescription ?? "\(error)")",
                                from: provider.extensionID + "/model")
                    return
                }
                guard let answer else { return }
                MainQueue.async {
                    guard let session = owner.session,
                          session.isCurrentHover(at: offset, document: document, revision: revision, generation: generation)
                    else { return }
                    let contents = answer.sections.prefix(16).map {
                        HoverContent(text: String($0.text.prefix(4000)), language: $0.isCode ? "code" : nil)
                    }
                    let lines = HoverPresentation.lines(LSPHover(contents: Array(contents)))
                    guard !lines.isEmpty else { return }
                    let anchor = Self.characterRange(ofBytes: answer.start..<max(answer.start, answer.end), in: text)
                        .flatMap { $0.isEmpty ? nil : $0 } ?? offset..<(offset + 1)
                    guard anchor.contains(offset) else { return }
                    session.showHoverPart(index + 1, anchor: anchor,
                                          lines: lines.map { EditorCardLine($0.text, isCode: $0.isCode) })
                }
            }
        }
    }

    /// The UTF-8 offset of a character offset, or nil past the end.
    static func utf8Offset(ofCharacter offset: Int, in text: String) -> Int? {
        guard offset >= 0, let index = text.index(text.startIndex, offsetBy: offset, limitedBy: text.endIndex)
        else { return nil }
        return text.utf8.distance(from: text.utf8.startIndex, to: index)
    }

    /// Character offsets for a UTF-8 range, or nil when it is outside the
    /// text or splits a character.
    static func characterRange(ofBytes range: Range<Int>, in text: String) -> Range<Int>? {
        let utf8 = text.utf8
        guard range.lowerBound >= 0, range.upperBound <= utf8.count,
              let lower = utf8.index(utf8.startIndex, offsetBy: range.lowerBound, limitedBy: utf8.endIndex)
                .flatMap({ $0.samePosition(in: text) }),
              let upper = utf8.index(utf8.startIndex, offsetBy: range.upperBound, limitedBy: utf8.endIndex)
                .flatMap({ $0.samePosition(in: text) })
        else { return nil }
        let start = text.distance(from: text.startIndex, to: lower)
        return start..<(start + text.distance(from: lower, to: upper))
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
                    isIncomplete: list.isIncomplete, encoding: encoding, shown: shown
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
        var text = item.insertText ?? item.label
        if let edit = item.textEdit {
            // The server's range is for the text it was asked about; its end
            // is wherever the caret has got to since.
            let positions = languageServers.positions(for: active.id, text: active.text, encoding: open.encoding)
            if let range = positions.characterRange(for: edit.insert), range.lowerBound <= caret {
                start = range.lowerBound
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
        controller.insert(text, replacing: start..<max(start, caret), caretAt: caretAt)
        insertingCompletion = false
    }
}
