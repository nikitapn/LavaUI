/// Vim's unnamed register and last change live across document switches in a window.
public final class VimRegisters {
    public fileprivate(set) var text = ""
    public fileprivate(set) var linewise = false
    fileprivate var blockWidth: Int?
    fileprivate var lastChange: (keys: String, insertion: String)?
    fileprivate var search = ""
    public init() {}
}

public enum VimAction: Equatable {
    case command(String), definition, notice(String)
}

/// Each mounted document has its own parser. The native editing state owns every splice.
public final class VimEditing {
    public enum Mode: String {
        case normal = "NORMAL", insert = "INSERT", visual = "VISUAL", lines = "VISUAL LINE", block = "VISUAL BLOCK"
    }
    public private(set) var mode = Mode.normal
    public private(set) var prompt = ""
    public var label: String { prompt.isEmpty ? mode.rawValue : prompt }
    /// Input still awaiting a motion, command suffix, or prompt submission.
    public var pendingInput: String {
        guard mode == .normal else { return "" }
        return prompt.isEmpty ? keys : prompt
    }

    public let registers: VimRegisters
    private var digits = 0
    private var operatorCount = 1
    private var operation: Character?
    /// Extra Normal-mode sequences supplied by the document host, including the leading space.
    public var leaderCommands: [String: String] = [:]
    private var prefix = ""
    private var keys = ""
    private var insertStart: Int?
    private var visualStart: String.Index?
    private var visualCursor: String.Index?
    public var tabWidth = 4 { didSet { tabWidth = max(1, tabWidth) } }
    public private(set) var block: Block?
    private var changeRows = 0
    private var blockInsertOrigin: Int?
    private var padBlockInsert = false
    private var visualRevision: UInt64?
    private var insertCount = 1
    private var preferredColumn: Int?
    private var replaying = false

    public init(registers: VimRegisters) { self.registers = registers }

    public enum Navigation { case none, move, jump }

    public func navigation(for key: Character) -> Navigation {
        guard operation == nil, prompt.isEmpty else { return .none }
        if prefix == "g" && key == "g" { return .jump }
        guard prefix.isEmpty else { return .none }
        if "GnN".contains(key) { return .jump }
        return "hjklwbe0$".contains(key) ? .move : .none
    }

    public func willInsert(in state: TextEditingState) {
        if mode == .insert, insertStart == nil { insertStart = state.utf8Offset(of: state.focus) }
    }

    private func clearCommand() {
        digits = 0
        operatorCount = 1
        operation = nil
        prefix = ""
        keys = ""
    }

    public func cancel(in state: inout TextEditingState, completeCount: Bool = true) {
        if !completeCount {
            insertCount = 1
            changeRows = 0
            blockInsertOrigin = nil
        }
        if mode == .insert { finishInsert(&state) }
        if visualRevision == state.revision, let visualCursor { state.setCursor(visualCursor) }
        block = nil
        visualStart = nil
        visualCursor = nil
        prompt = ""
        preview = nil
        promptHint = nil
        matchCache = nil
        preferredColumn = nil
        mode = .normal
        clearCommand()
    }

    /// A pointer can place the caret anywhere; terminate the previous command
    /// before the pointer changes indices.
    public func pointerWillMove(in state: inout TextEditingState) {
        if mode == .insert {
            insertCount = 1
            changeRows = 0
            finishInsert(&state, retreat: false)
            keys = "i"
            startInsert(&state)
            insertStart = nil
        } else {
            cancel(in: &state)
        }
    }

    private func startInsert(_ state: inout TextEditingState) {
        preferredColumn = nil
        state.beginVimChange()
        mode = .insert
        insertStart = state.utf8Offset(of: state.focus)
    }

    private func finishInsert(_ state: inout TextEditingState, retreat: Bool = true) {
        if let start = insertStart, start <= state.utf8Offset(of: state.focus) {
            let inserted = String(state.text[state.index(atUTF8Offset: start)..<state.focus])
            if !inserted.isEmpty || keys.contains("c") {
                remember(inserted)
                if changeRows > 0, !inserted.contains(where: { $0.isNewline }) {
                    let caret = state.utf8Offset(of: state.focus)
                    let at = state.index(atUTF8Offset: start)
                    let column = Block.width(state.text[lineStart(at, in: state.text)..<at], tabWidth: tabWidth)
                    var row = lineStart(at, in: state.text)
                    for _ in 0..<changeRows {
                        let end = lineEnd(row, in: state.text)
                        guard end < state.text.endIndex else { break }
                        row = state.text.index(after: end)
                        let pos = Block.boundary(column, from: row, in: state.text, tabWidth: tabWidth)
                        if pos.column == column || padBlockInsert {
                            let before = column - pos.column + pos.insideTab
                            let after = pos.insideTab == 0 ? 0 : tabWidth - pos.insideTab
                            let end = after == 0 ? pos.index : state.text.index(after: pos.index)
                            state.replace(pos.index..<end, with: String(repeating: " ", count: before)
                                          + inserted + String(repeating: " ", count: after))
                        }
                    }
                    state.setCursor(state.index(atUTF8Offset: caret))
                }
                if insertCount > 1 { state.insert(String(repeating: inserted, count: insertCount - 1)) }
            }
        }
        state.endVimChange()
        insertCount = 1
        changeRows = 0
        if retreat, let blockInsertOrigin {
            state.setCursor(state.index(atUTF8Offset: blockInsertOrigin))
        } else if retreat, state.focus > state.text.startIndex {
            let prev = state.text.index(before: state.focus)
            if !state.text[prev].isNewline { state.setCursor(prev) }
        }
        mode = .normal
        insertStart = nil
        blockInsertOrigin = nil
        padBlockInsert = false
        clearCommand()
    }

    private func remember(_ insertion: String = "") {
        if !replaying { registers.lastChange = (keys, insertion) }
    }

    public func backspacePrompt(in state: TextEditingState) {
        if !prompt.isEmpty { prompt.removeLast() }
        updatePreview(in: state)
    }

    /// What the prompt shows in the document as it is typed: a `/` search's
    /// matches, or a substitute's matches and replacements. Nil with no
    /// prompt, nothing to show, or a command that cannot run.
    public private(set) var preview: VimPreview?
    /// The last matching run, kept so typing only the replacement (or the
    /// flags, as far as `g` leaves them) does not search the buffer again.
    private var matchCache: (key: MatchKey, matches: [Range<Int>])?
    private struct MatchKey: Equatable {
        var revision: UInt64, pattern: String, ignoreCase: Bool, scope: VimSubstitution.Scope?
        var caretLine: Int, global: Bool
    }

    private func cachedMatches(_ key: MatchKey, _ compute: () -> [Range<Int>]) -> [Range<Int>] {
        if let matchCache, matchCache.key == key { return matchCache.matches }
        let matches = compute()
        matchCache = (key, matches)
        return matches
    }

    private func caretLine(in state: TextEditingState) -> Int {
        TextLines.lineNumbers(of: [state.offset(of: state.focus)], in: state.text)[0]
    }

    /// A note after the prompt while it is typed, as Vim prints after a
    /// command: what is wrong with it, or how much it would find.
    public struct PromptHint: Equatable {
        public var text: String
        public var isError: Bool
        public init(_ text: String, isError: Bool = false) {
            self.text = text
            self.isError = isError
        }
    }
    public private(set) var promptHint: PromptHint?

    /// Recomputes `preview` from the prompt and the buffer as they are now.
    public func updatePreview(in state: TextEditingState) {
        preview = makePreview(in: state)
        promptHint = makeHint()
        if prompt.isEmpty { matchCache = nil }
    }

    private func makeHint() -> PromptHint? {
        if prompt.hasPrefix("/") {
            guard prompt.count > 1 else { return nil }
            guard let preview else { return PromptHint("No match", isError: true) }
            return PromptHint("\((preview.current ?? 0) + 1)/\(preview.matches.count)")
        }
        guard prompt.hasPrefix(":") else { return nil }
        if let command = VimSubstitution.parse(prompt) {
            if let reason = command.unsupported { return PromptHint("Not supported: " + reason, isError: true) }
            if command.pattern.isEmpty, command.replacement == nil { return nil }
            guard let preview else {
                return command.pattern.isEmpty && registers.search.isEmpty
                    ? PromptHint("No previous search", isError: true) : PromptHint("No match", isError: true)
            }
            let n = preview.matches.count
            if preview.replacements != nil { return PromptHint(n == 1 ? "1 substitution" : "\(n) substitutions") }
            return PromptHint(n == 1 ? "1 match" : "\(n) matches")
        }
        // Still on its way to a command this knows: say nothing yet.
        var rest = prompt.dropFirst().drop { $0 == " " }
        if rest.isEmpty { return nil }
        if rest.first == "%" { rest = rest.dropFirst() }
        let name = rest.prefix { $0.isLetter }
        let tail = rest.dropFirst(name.count)
        if tail.isEmpty, "substitute".hasPrefix(name) || name == "w" { return nil }
        return PromptHint("Unknown command", isError: true)
    }

    private func makePreview(in state: TextEditingState) -> VimPreview? {
        if prompt.hasPrefix("/") {
            let query = String(prompt.dropFirst())
            guard !query.isEmpty else { return nil }
            let matches = cachedMatches(MatchKey(revision: state.revision, pattern: query, ignoreCase: false,
                                                 scope: nil, caretLine: 0, global: true)) {
                TextSearch.locate(query, in: state.text, caseSensitive: true)
            }
            guard !matches.isEmpty else { return nil }
            let here = state.offset(of: state.focus)
            let current = matches.firstIndex { $0.lowerBound > here } ?? 0
            return VimPreview(revision: state.revision, matches: matches, current: current)
        }
        guard let command = VimSubstitution.parse(prompt), command.unsupported == nil else { return nil }
        return plan(command, in: state)
    }

    /// The edits `command` makes in `state`, as a preview. Before the
    /// replacement is typed, every match in the addressed lines, as Vim's
    /// incremental search shows them.
    private func plan(_ command: VimSubstitution, in state: TextEditingState) -> VimPreview? {
        let pattern = command.pattern.isEmpty ? registers.search : command.pattern
        guard !pattern.isEmpty else { return nil }
        let line = command.scope == .line ? caretLine(in: state) : 0
        let every = command.replacement == nil
        let key = MatchKey(revision: state.revision, pattern: pattern, ignoreCase: command.ignoreCase,
                           scope: command.scope, caretLine: line, global: every || command.global)
        let matches = cachedMatches(key) {
            command.matches(in: state.text, pattern: pattern, caretLine: line, everyMatch: every)
        }
        guard !matches.isEmpty else { return nil }
        var replacements: [String]?
        if command.replacement != nil {
            if command.replacement?.contains(VimSubstitution.wholeMatch) == true {
                // Forward once over the buffer for the matched text.
                var out: [String] = []
                out.reserveCapacity(matches.count)
                var index = state.text.startIndex, offset = 0
                for match in matches {
                    index = state.text.index(index, offsetBy: match.lowerBound - offset)
                    let end = state.text.index(index, offsetBy: match.count)
                    out.append(command.replacement(for: state.text[index..<end]) ?? "")
                    index = end
                    offset = match.upperBound
                }
                replacements = out
            } else {
                replacements = Array(repeating: command.replacement ?? "", count: matches.count)
            }
        }
        let here = state.offset(of: state.focus)
        return VimPreview(revision: state.revision, matches: matches, replacements: replacements,
                          current: matches.firstIndex { $0.lowerBound >= here } ?? 0)
    }

    public func submit(in state: inout TextEditingState, readOnly: Bool = false) -> VimAction? {
        let input = prompt
        if let command = VimSubstitution.parse(input), command.replacement != nil {
            // The buffer moved under the preview (a reload from disk): show
            // the edits Enter would make now, and let the user look first.
            if let preview, preview.revision != state.revision {
                updatePreview(in: state)
                return .notice("The document changed; check the preview and press Enter again")
            }
            prompt = ""
            preview = nil
            promptHint = nil
            matchCache = nil
            return substitute(command, in: &state, readOnly: readOnly)
        }
        prompt = ""
        preview = nil
        promptHint = nil
        matchCache = nil
        if input == ":w" { return .command("file.save") }
        if input.hasPrefix("/") {
            if input.count > 1 { registers.search = String(input.dropFirst()) }
            return find(&state, reverse: false)
        }
        if let command = VimSubstitution.parse(input) {
            return .notice(command.unsupported.map { "Not supported in :s yet: " + $0 }
                           ?? "Repeating the last substitution is not supported yet")
        }
        return input.isEmpty ? nil : .notice("Unknown Vim command " + input)
    }

    /// Commits `command` as one undo step. The caret ends where Neovim's
    /// does: the first non-blank of the last substituted line; `u` and
    /// `Ctrl+r` put it at the start of the first.
    private func substitute(_ command: VimSubstitution, in state: inout TextEditingState, readOnly: Bool) -> VimAction? {
        if let reason = command.unsupported { return .notice("Not supported in :s yet: " + reason) }
        let pattern = command.pattern.isEmpty ? registers.search : command.pattern
        guard !pattern.isEmpty else { return .notice("No previous search pattern") }
        guard !readOnly else { return .notice("The document is read-only") }
        registers.search = pattern
        guard let plan = plan(command, in: state), let replacements = plan.replacements else {
            return command.quiet ? nil : .notice("Pattern not found: " + pattern)
        }
        let firstLine = lineStart(state.index(atOffset: plan.matches[0].lowerBound), in: state.text)
        let spanStart = state.offset(of: firstLine)
        // Undo returns the caret to where it was before the edit.
        state.setCursor(firstLine)
        let delta = zip(plan.matches.dropLast(), replacements).reduce(0) { $0 + $1.1.count - $1.0.count }
        state.replaceEach(Array(zip(plan.matches, replacements)).map { ($0.0, $0.1) }, spanStart: spanStart)
        let last = state.index(atOffset: plan.matches[plan.matches.count - 1].lowerBound + delta)
        state.setCursor(firstNonblank(last, in: state.text))
        return nil
    }

    private func find(_ state: inout TextEditingState, reverse: Bool) -> VimAction? {
        let query = registers.search
        guard !query.isEmpty else { return nil }
        var search = TextSearch()
        let here = state.offset(of: state.focus)
        search.find(query, in: state.text, caseSensitive: true, near: here)
        let hit = reverse
            ? search.matches.last(where: { $0.lowerBound < here }) ?? search.matches.last
            : search.matches.first(where: { $0.lowerBound > here }) ?? search.matches.first
        guard let hit else { return .notice("Pattern not found: " + query) }
        state.setCursor(state.index(atOffset: hit.lowerBound))
        return nil
    }

    /// Called only for committed characters outside native Insert mode.
    public func input(_ key: Character, in state: inout TextEditingState, readOnly: Bool = false) -> VimAction? {
        guard mode != .insert else { return nil }
        if !prompt.isEmpty { prompt.append(key); updatePreview(in: state); return nil }
        if visualStart != nil, visualRevision != state.revision { cancel(in: &state) }
        if mode == .normal, prefix.isEmpty, operation == nil, digits == 0 {
            let caret = normalIndex(state.focus, in: state.text)
            if caret != state.focus || state.hasSelection { state.setCursor(caret) }
        }
        keys.append(key)
        if prefix.hasPrefix(" ") {
            prefix.append(key)
            if let id = leaderCommands[prefix] {
                clearCommand()
                return .command(id)
            }
            if prefix == " f" || prefix == " p" || leaderCommands.keys.contains(where: { $0.hasPrefix(prefix) }) { return nil }
            let sequence = prefix
            clearCommand()
            switch sequence {
            case " ff": return .command("file.find-file")
            case " pf": return .command("file.find-project-file")
            default: return nil
            }
        }
        if prefix.isEmpty, let n = key.wholeNumberValue, key.isASCII, n != 0 || digits != 0 {
            digits = min(9999, digits * 10 + n)
            return nil
        }
        let count = min(9999, max(1, digits) * operatorCount)
        if prefix.isEmpty, operation == nil, mode == .normal {
            if key == " " { prefix = " "; return nil }
            if key == ":" || key == "/" { prompt = String(key); clearCommand(); return nil }
            if key == "n" || key == "N" { clearCommand(); return find(&state, reverse: key == "N") }
            if key == "." {
                let replacementCount = digits
                clearCommand()
                guard !readOnly, let change = registers.lastChange else { return nil }
                var commands = change.keys
                if replacementCount > 0 {
                    commands = String(replacementCount) + commands.drop(while: { $0.isNumber })
                }
                replaying = true
                for command in commands { _ = input(command, in: &state) }
                if mode == .insert {
                    state.insert(change.insertion)
                    finishInsert(&state)
                }
                replaying = false
                return nil
            }
            if key == "i" || key == "a" {
                guard !readOnly else { clearCommand(); return nil }
                if key == "a", state.focus < state.text.endIndex, !state.text[state.focus].isNewline {
                    state.setCursor(state.text.index(after: state.focus))
                }
                insertCount = count
                startInsert(&state)
                return nil
            }
            if key == "u" {
                if !readOnly {
                    for _ in 0..<count {
                        if !state.undo() { break }
                    }
                    normalize(&state)
                }
                clearCommand()
                return nil
            }
            if key == "p" {
                if !readOnly, !registers.text.isEmpty { paste(count, into: &state); remember() }
                clearCommand()
                return nil
            }
            if key == "x" {
                let end = advance(state.focus, by: count, in: state.text)
                operate("d", range: state.focus..<end, linewise: false, state: &state, readOnly: readOnly)
                return nil
            }
        }
        if prefix.isEmpty, operation == nil, key == "v" || key == "V" || key == "\u{16}" {
            let next: Mode = key == "\u{16}" ? .block : (key == "v" ? .visual : .lines)
            if mode == next { cancel(in: &state); return nil }
            if mode == .normal { visualStart = state.focus; visualCursor = state.focus }
            visualRevision = state.revision
            preferredColumn = nil
            mode = next
            selectVisual(&state)
            clearCommand()
            return nil
        }
        if mode == .block, key == "I" || key == "A" {
            if !readOnly { insertInBlock(append: key == "A", state: &state) }
            return nil
        }
        if prefix.isEmpty, operation == nil, "dcy".contains(key) || (mode != .normal && key == "x") {
            if mode == .block {
                operateBlock(key == "x" ? "d" : key, state: &state, readOnly: readOnly)
            } else if mode != .normal {
                operate(key == "x" ? "d" : key, range: state.selectedRange, linewise: mode == .lines, state: &state, readOnly: readOnly)
            } else {
                operation = key
                operatorCount = max(1, digits)
                digits = 0
            }
            return nil
        }
        if prefix.isEmpty, operation != nil || mode == .visual, key == "i" || key == "a" {
            prefix = String(key)
            return nil
        }
        if prefix.isEmpty, key == "g" { prefix = "g"; return nil }
        if prefix == "g", key == "d", operation == nil {
            clearCommand()
            return .definition
        }
        let motion = prefix + String(key)
        let here = visualCursor ?? state.focus
        if mode == .visual, let object = textObject(motion, at: here, count: count, in: state.text) {
            if !object.range.isEmpty {
                visualStart = object.range.lowerBound
                visualCursor = state.text.index(before: object.range.upperBound)
                // A block that is whole lines selects them as lines, as Vim does.
                if object.linewise {
                    mode = .lines
                    visualCursor = lineStart(visualCursor!, in: state.text)
                }
                selectVisual(&state)
            }
            clearCommand()
            return nil
        }
        if let op = operation {
            if key == op, prefix.isEmpty {
                let last = vertical(from: here, delta: count - 1, in: state.text, column: 0)
                operate(op, range: lines(here, last, in: state.text), linewise: true, state: &state, readOnly: readOnly)
                return nil
            }
            if motion.count == 2, motion.first == "i" || motion.first == "a" {
                if let object = textObject(motion, at: here, count: count, in: state.text) {
                    operate(op, range: object.range, linewise: object.linewise, state: &state, readOnly: readOnly,
                            object: true)
                } else {
                    clearCommand()
                }
                return nil
            }
        }
        guard let dest = destination(motion, from: here, count: count, numbered: digits > 0, state: state) else {
            clearCommand()
            return nil
        }
        if let op = operation {
            let linewise = ["j","k","gg","G"].contains(motion)
            var end = max(here, dest)
            if ["e","$"].contains(motion), end < state.text.endIndex, !state.text[end].isNewline {
                end = state.text.index(after: end)
            }
            let range = linewise ? lines(here, dest, in: state.text) : min(here, dest)..<end
            operate(op, range: range, linewise: linewise, state: &state, readOnly: readOnly)
        } else {
            let caret = normalIndex(dest, in: state.text)
            if mode == .normal { state.setCursor(caret) }
            else { visualCursor = caret; selectVisual(&state) }
            clearCommand()
        }
        return nil
    }

    public func redo(in state: inout TextEditingState, readOnly: Bool) {
        guard !readOnly else { clearCommand(); return }
        for _ in 0..<max(1, digits) {
            if !state.redo(atChangeStart: true) { break }
        }
        normalize(&state)
        clearCommand()
    }

    /// A click or a restored tab can leave a native insertion caret past the line.
    public func alignNormalCursor(in state: inout TextEditingState) {
        guard mode == .normal, !state.hasSelection else { return }
        let at = normalIndex(state.focus, in: state.text)
        if at != state.focus { state.setCursor(at) }
    }

    private func normalize(_ state: inout TextEditingState) {
        state.setCursor(normalIndex(state.focus, in: state.text))
    }

    private func normalIndex(_ i: String.Index, in text: String) -> String.Index {
        if i > text.startIndex, i == text.endIndex || text[i].isNewline {
            let prev = text.index(before: i)
            if !text[prev].isNewline { return prev }
        }
        return i
    }

    public func visualCaret(in state: TextEditingState) -> String.Index? {
        visualRevision == state.revision ? visualCursor : nil
    }

    /// Native mouse selection is half-open. Vim keeps the two included characters.
    public func adoptMouseSelection(in state: inout TextEditingState, wholeLine: Bool = false) {
        if mode == .insert {
            changeRows = 0
            finishInsert(&state, retreat: false)
        }
        block = nil
        clearCommand()
        preferredColumn = nil
        guard state.hasSelection else {
            visualStart = nil
            visualCursor = nil
            mode = .normal
            return
        }
        let forward = state.anchor < state.focus
        let last = state.text.index(before: state.selectedRange.upperBound)
        visualStart = forward ? state.anchor : last
        visualCursor = forward ? last : state.focus
        visualRevision = state.revision
        mode = wholeLine ? .lines : .visual
    }

    public var pageCount: Int { max(1, digits) }

    public func page(to offset: Int, in state: inout TextEditingState) {
        if visualStart != nil, visualRevision != state.revision { cancel(in: &state) }
        let at = normalIndex(state.index(atOffset: offset), in: state.text)
        clearCommand()
        preferredColumn = nil
        if mode == .normal { state.setCursor(at) }
        else {
            visualCursor = at
            selectVisual(&state)
        }
    }

    private func insertInBlock(append: Bool, state: inout TextEditingState) {
        guard let block else { return }
        let row = block.lines.lowerBound
        let extraRows = state.text[row..<block.lines.upperBound].reduce(0) { $0 + ($1.isNewline ? 1 : 0) }
        let target = append ? block.columns.upperBound : block.columns.lowerBound
        let pos = Block.boundary(target, from: row, in: state.text, tabWidth: tabWidth)
        let first = Block.boundary(block.columns.lowerBound, from: row, in: state.text, tabWidth: tabWidth)
        let origin = state.utf8Offset(of: first.index)
        let byte = state.utf8Offset(of: pos.index)
        cancel(in: &state)
        state.setCursor(first.index)
        state.beginVimChange()
        let before = target - pos.column + pos.insideTab
        let after = pos.insideTab == 0 ? 0 : tabWidth - pos.insideTab
        if before + after > 0 {
            let end = after == 0 ? pos.index : state.text.index(after: pos.index)
            state.replace(pos.index..<end, with: String(repeating: " ", count: before + after))
        }
        state.setCursor(state.index(atUTF8Offset: byte + before))
        insertStart = byte + before
        blockInsertOrigin = origin
        padBlockInsert = append
        changeRows = extraRows
        keys = blockChangeKeys(extraRows: extraRows, width: block.columns.count, op: append ? "A" : "I")
        mode = .insert
    }

    private func blockChangeKeys(extraRows: Int, width: Int, op: Character) -> String {
        "\u{16}" + (extraRows > 0 ? String(extraRows) + "j" : "")
            + (width > 1 ? String(width - 1) + "l" : "") + String(op)
    }

    private func operateBlock(_ op: Character, state: inout TextEditingState, readOnly: Bool) {
        guard let block, !readOnly || op == "y" else { clearCommand(); return }
        var row = block.lines.lowerBound
        var ranges: [(bytes: Range<Int>, keep: Int)] = []
        var topInset = 0
        var pieces: [String] = []
        while true {
            let slice = block.slice(from: row, in: state.text)
            let bytes = state.utf8Offset(of: slice.range.lowerBound)..<state.utf8Offset(of: slice.range.upperBound)
            if ranges.isEmpty { topInset = slice.keepLeft }
            ranges.append((bytes, slice.keepLeft + slice.keepRight))
            pieces.append(slice.contents(in: state.text, width: block.columns.count, tabWidth: tabWidth))
            if row == block.lines.upperBound { break }
            row = state.text.index(after: lineEnd(row, in: state.text))
        }
        registers.text = pieces.joined(separator: "\n")
        registers.blockWidth = block.columns.count
        registers.linewise = false
        cancel(in: &state)
        let top = ranges[0].bytes.lowerBound
        state.setCursor(state.index(atUTF8Offset: top))
        if op != "y" {
            keys = blockChangeKeys(extraRows: ranges.count - 1, width: block.columns.count, op: op)
            state.beginVimChange()
            for (range, keep) in ranges.reversed() where !range.isEmpty {
                state.replace(state.index(atUTF8Offset: range.lowerBound)..<state.index(atUTF8Offset: range.upperBound),
                              with: String(repeating: " ", count: keep))
            }
        }
        let insertion = top + (op == "y" ? 0 : topInset)
        state.setCursor(state.index(atUTF8Offset: insertion))
        if op == "c" {
            changeRows = ranges.count - 1
            mode = .insert
            insertStart = insertion
        } else if op != "y" {
            state.endVimChange()
            normalize(&state)
            remember()
            clearCommand()
        }
    }

    private func pasteBlock(count: Int, state: inout TextEditingState) {
        var row = lineStart(state.focus, in: state.text)
        let column = Block.width(state.text[row..<advance(state.focus, by: 1, in: state.text)], tabWidth: tabWidth)
        var first = 0
        state.beginVimChange()
        for (index, part) in registers.text.split(separator: "\n", omittingEmptySubsequences: false).enumerated() {
            if index > 0 {
                let end = lineEnd(row, in: state.text)
                if end == state.text.endIndex { state.replace(end..<end, with: "\n") }
                row = state.text.index(after: end)
            }
            let pos = Block.boundary(column, from: row, in: state.text, tabWidth: tabWidth)
            let pad = column - pos.column + pos.insideTab
            let tail = pos.insideTab == 0 ? 0 : tabWidth - pos.insideTab
            let end = tail == 0 ? pos.index : state.text.index(after: pos.index)
            let payload = String(repeating: " ", count: pad) + String(repeating: String(part), count: count)
                + String(repeating: " ", count: tail)
            if index == 0 { first = state.utf8Offset(of: pos.index) + pad }
            state.replace(pos.index..<end, with: payload)
        }
        state.endVimChange()
        state.setCursor(state.index(atUTF8Offset: first))
        normalize(&state)
    }

    private func selectVisual(_ state: inout TextEditingState) {
        guard let a = visualStart, let b = visualCursor else { return }
        let text = state.text
        block = nil
        if mode == .block {
            let first = lineStart(a, in: text), last = lineStart(b, in: text)
            let left = Block.width(text[first..<a], tabWidth: tabWidth)
            let right = Block.width(text[last..<b], tabWidth: tabWidth)
            let aWidth = a < text.endIndex && text[a] == "\t" ? tabWidth : 1
            let bWidth = b < text.endIndex && text[b] == "\t" ? tabWidth : 1
            block = Block(lines: min(first,last)...max(first,last), columns: min(left,right)..<max(left + aWidth, right + bWidth), tabWidth: tabWidth)
            state.setCursor(a)
            state.setCursor(b, extending: true)
            return
        }
        let end = max(a,b)
        let range = mode == .lines ? lines(a,b,in: text)
            : min(a,b)..<(end == text.endIndex ? end : text.index(after: end))
        state.setCursor(a <= b ? range.lowerBound : range.upperBound)
        state.setCursor(a <= b ? range.upperBound : range.lowerBound, extending: true)
    }

    private func operate(_ op: Character, range: Range<String.Index>, linewise: Bool,
                         state: inout TextEditingState, readOnly: Bool, object: Bool = false) {
        defer { if mode != .insert { clearCommand() } }
        guard !readOnly || op == "y" else { return }
        let wasVisual = visualStart != nil
        if wasVisual, op != "y", !range.isEmpty {
            // Repeat the selected dimensions starting at the new caret.
            let selected = state.text[range]
            if linewise {
                let rows = selected.reduce(0) { $0 + ($1.isNewline ? 1 : 0) } + (selected.last?.isNewline == true ? 0 : 1)
                keys = String(max(1, rows)) + String(repeating: String(op), count: 2)
            } else {
                let last = state.text.index(before: range.upperBound)
                let rows = state.text[range.lowerBound..<last].reduce(0) { $0 + ($1.isNewline ? 1 : 0) }
                let column = state.text.distance(from: rows == 0 ? range.lowerBound : lineStart(last, in: state.text), to: last)
                keys = "v" + (rows > 0 ? String(rows) + "j0" : "") + (column > 0 ? String(column) + "l" : "") + String(op)
            }
        }
        block = nil
        visualStart = nil
        visualCursor = nil
        mode = .normal
        // An empty object (`f()`, `""`) still takes the cursor inside it.
        if object, range.isEmpty { state.setCursor(range.lowerBound) }
        guard !range.isEmpty || op == "c" || linewise else { return }
        var payload = String(state.text[range])
        if linewise, payload.last?.isNewline != true { payload.append("\n") }
        registers.blockWidth = nil
        registers.text = payload
        registers.linewise = linewise
        if op == "y" {
            // Yanking a selection or a text object leaves the cursor at its start.
            if wasVisual || object { state.setCursor(range.lowerBound) }
            return
        }
        var span = range
        if linewise, op == "d", span.upperBound == state.text.endIndex, span.lowerBound > state.text.startIndex,
           span.isEmpty || state.text.last?.isNewline != true {
            span = state.text.index(before: span.lowerBound)..<span.upperBound
        }
        if linewise, op == "c", span.upperBound > span.lowerBound {
            let prev = state.text.index(before: span.upperBound)
            if state.text[prev].isNewline { span = span.lowerBound..<prev }
        }
        state.beginVimChange()
        // Changing whole lines keeps the first one's indent: Neovim's
        // autoindent is on by default, so that is what `cc` and `ci{` do there.
        let indent = linewise && op == "c"
            ? String(state.text[span.lowerBound...].prefix { $0 == " " || $0 == "\t" }) : ""
        state.replace(span, with: indent)
        if op == "c" {
            mode = .insert
            insertStart = state.utf8Offset(of: state.focus)
        } else {
            state.endVimChange()
            if linewise { state.setCursor(firstNonblank(state.focus, in: state.text)) }
            normalize(&state)
            remember()
        }
    }

    private func paste(_ count: Int, into state: inout TextEditingState) {
        if registers.blockWidth != nil {
            pasteBlock(count: count, state: &state)
            return
        }
        var text = String(repeating: registers.text, count: count)
        var at = state.focus
        var appendAtEOF = false
        if registers.linewise {
            at = lineEnd(at, in: state.text)
            if at < state.text.endIndex { at = state.text.index(after: at) }
            else { appendAtEOF = true; text = "\n" + String(text.dropLast()) }
        } else if at < state.text.endIndex, !state.text[at].isNewline {
            at = state.text.index(after: at)
        }
        let start = state.utf8Offset(of: at)
        state.beginVimChange()
        state.replace(at..<at, with: text)
        state.endVimChange()
        if registers.linewise {
            let landed = state.index(atUTF8Offset: start + (appendAtEOF ? 1 : 0))
            state.setCursor(firstNonblank(landed, in: state.text))
        } else if state.focus > state.text.startIndex {
            state.setCursor(state.text.index(before: state.focus))
        }
    }

    private func lineStart(_ at: String.Index, in text: String) -> String.Index {
        var i = at
        while i > text.startIndex {
            let previous = text.index(before: i)
            if text[previous].isNewline { break }
            i = previous
        }
        return i
    }

    private func lineEnd(_ at: String.Index, in text: String) -> String.Index {
        var i = at
        while i < text.endIndex, !text[i].isNewline { text.formIndex(after: &i) }
        return i
    }

    private func firstNonblank(_ at: String.Index, in text: String) -> String.Index {
        var i = lineStart(at, in: text)
        while i < text.endIndex, text[i].isWhitespace, !text[i].isNewline { text.formIndex(after: &i) }
        return normalIndex(i, in: text)
    }

    private func advance(_ at: String.Index, by count: Int, in text: String) -> String.Index {
        var i = at
        for _ in 0..<count {
            guard i < text.endIndex, !text[i].isNewline else { break }
            text.formIndex(after: &i)
        }
        return i
    }

    private func lines(_ a: String.Index, _ b: String.Index, in text: String) -> Range<String.Index> {
        let end = lineEnd(max(a, b), in: text)
        return lineStart(min(a, b), in: text)..<(end == text.endIndex ? end : text.index(after: end))
    }

    private func vertical(from at: String.Index, delta: Int, in text: String, column: Int) -> String.Index {
        var start = lineStart(at, in: text)
        for _ in 0..<abs(delta) {
            if delta < 0 {
                guard start > text.startIndex else { break }
                start = lineStart(text.index(before: start), in: text)
            } else {
                let end = lineEnd(start, in: text)
                guard end < text.endIndex else { break }
                start = text.index(after: end)
            }
        }
        return advance(start, by: column, in: text)
    }

    private func kind(_ c: Character) -> Int {
        if c.isWhitespace { return 0 }
        return TextEditingState.isWordCharacter(c) ? 1 : 2
    }

    private func runEnd(_ at: String.Index, in text: String) -> String.Index {
        guard at < text.endIndex else { return at }
        let group = kind(text[at])
        var i = text.index(after: at)
        while i < text.endIndex, !text[i].isNewline, kind(text[i]) == group { text.formIndex(after: &i) }
        return i
    }

    /// `iw`/`aw`, the bracket objects (`i(` `ib` `i{` `iB` `i[` `i<`, and
    /// their `a` forms) and the quote objects (`i"` `i'` `` i` ``). Nil for
    /// anything else, or when there is no such object at the cursor.
    private func textObject(_ motion: String, at: String.Index, count: Int,
                            in text: String) -> (range: Range<String.Index>, linewise: Bool)? {
        guard motion.count == 2, let kind = motion.last else { return nil }
        let around = motion.first == "a"
        switch kind {
        case "w":
            return (wordObject(at, around: around, count: count, in: text), false)
        case "(", ")", "b": return blockObject(open: "(", close: ")", at: at, around: around, count: count, in: text)
        case "{", "}", "B": return blockObject(open: "{", close: "}", at: at, around: around, count: count, in: text)
        case "[", "]": return blockObject(open: "[", close: "]", at: at, around: around, count: count, in: text)
        case "<", ">": return blockObject(open: "<", close: ">", at: at, around: around, count: count, in: text)
        case "\"", "'", "`": return quoteObject(kind, at: at, around: around, in: text).map { ($0, false) }
        default: return nil
        }
    }

    /// The `count`-th pair of brackets around `at`; with none around it, the
    /// first pair that opens later on the same line (Neovim 0.11 does both).
    private func blockObject(open: Character, close: Character, at: String.Index, around: Bool, count: Int,
                             in text: String) -> (range: Range<String.Index>, linewise: Bool)? {
        guard !text.isEmpty else { return nil }
        // The matching close for the open at `start`.
        func matchForward(_ start: String.Index) -> String.Index? {
            var depth = 0
            var i = start
            while i < text.endIndex {
                if text[i] == open { depth += 1 } else if text[i] == close {
                    depth -= 1
                    if depth == 0 { return i }
                }
                text.formIndex(after: &i)
            }
            return nil
        }
        // The nearest unmatched open before `end` (exclusive).
        func openBefore(_ end: String.Index) -> String.Index? {
            var depth = 0
            var i = end
            while i > text.startIndex {
                text.formIndex(before: &i)
                if text[i] == close { depth += 1 } else if text[i] == open {
                    if depth == 0 { return i }
                    depth -= 1
                }
            }
            return nil
        }
        var start: String.Index?
        let here = at < text.endIndex ? at : text.index(before: at)
        if text[here] == open {
            start = here
        } else if text[here] == close {
            start = openBefore(here)
        } else {
            start = openBefore(text.index(after: here))
        }
        for _ in 1..<max(1, count) {
            guard let inner = start else { break }
            start = openBefore(inner)
        }
        var end = start.flatMap(matchForward)
        if start == nil || end == nil, count <= 1 {
            // Not inside one: the next pair that opens on this line.
            var i = here
            let stop = lineEnd(here, in: text)
            while i < stop, text[i] != open { text.formIndex(after: &i) }
            if i < stop {
                start = i
                end = matchForward(i)
            }
        }
        guard let start, let end else { return nil }
        if around { return (start..<text.index(after: end), false) }
        var lower = text.index(after: start)
        var upper = end
        // `{` ending its line and `}` alone on its own: the lines between,
        // whole, without the line breaks either side of them.
        var startsLine = false, endsLine = false
        if lower < upper, text[lower].isNewline {
            lower = text.index(after: lower)
            startsLine = true
        }
        let closeLine = lineStart(end, in: text)
        if closeLine > lower, text[closeLine..<end].allSatisfy({ $0 == " " || $0 == "\t" }) {
            upper = closeLine
            endsLine = true
            if !startsLine, upper > lower { upper = text.index(before: upper) }
        }
        if lower >= upper { return (lower..<lower, false) }
        return (lower..<upper, startsLine && endsLine)
    }

    /// A quoted string on the cursor's line. The quotes either side of the
    /// cursor, or on a quote the pair it opens or closes counting from the
    /// line's start, or with none before it the first string after it.
    /// `a` takes the space after the string, or else the space before.
    private func quoteObject(_ quote: Character, at: String.Index, around: Bool,
                             in text: String) -> Range<String.Index>? {
        let start = lineStart(at, in: text), end = lineEnd(at, in: text)
        var quotes: [String.Index] = []
        var i = start
        var escaped = false
        while i < end {
            if escaped { escaped = false } else if text[i] == "\\" { escaped = true } else if text[i] == quote {
                quotes.append(i)
            }
            text.formIndex(after: &i)
        }
        guard quotes.count >= 2 else { return nil }
        var pair: (String.Index, String.Index)?
        if let k = quotes.firstIndex(of: at) {
            if k % 2 == 0 { if k + 1 < quotes.count { pair = (quotes[k], quotes[k + 1]) } } else { pair = (quotes[k - 1], quotes[k]) }
        } else if let before = quotes.last(where: { $0 < at }) {
            if let after = quotes.first(where: { $0 > at }) { pair = (before, after) }
        } else {
            pair = (quotes[0], quotes[1])
        }
        guard let (open, close) = pair else { return nil }
        if !around { return text.index(after: open)..<close }
        var lower = open, upper = text.index(after: close)
        let trailing = upper
        while upper < end, text[upper] == " " || text[upper] == "\t" { text.formIndex(after: &upper) }
        if upper == trailing {
            while lower > start {
                let p = text.index(before: lower)
                guard text[p] == " " || text[p] == "\t" else { break }
                lower = p
            }
        }
        return lower..<upper
    }

    private func wordObject(_ at: String.Index, around: Bool, count: Int, in text: String) -> Range<String.Index> {
        guard at < text.endIndex, !text[at].isNewline else { return at..<at }
        var start = at
        let group = kind(text[at])
        while start > text.startIndex {
            let p = text.index(before: start)
            if text[p].isNewline || kind(text[p]) != group { break }
            start = p
        }
        var end = runEnd(at, in: text)
        for _ in 1..<count where end < text.endIndex && !text[end].isNewline {
            if around, text[end].isWhitespace { end = runEnd(end, in: text) }
            if end < text.endIndex, !text[end].isNewline { end = runEnd(end, in: text) }
        }
        if around {
            if end < text.endIndex, !text[end].isNewline, group == 0 || text[end].isWhitespace {
                end = runEnd(end, in: text)
            } else {
                while start > text.startIndex {
                    let p = text.index(before: start)
                    guard text[p].isWhitespace, !text[p].isNewline else { break }
                    start = p
                }
            }
        }
        return start..<end
    }

    private func destination(_ motion: String, from at: String.Index, count: Int, numbered: Bool,
                             state: TextEditingState) -> String.Index? {
        let text = state.text
        var i = at
        if motion == "j" || motion == "k" {
            if mode == .block {
                let column = preferredColumn ?? Block.width(text[lineStart(i, in: text)..<i], tabWidth: tabWidth)
                preferredColumn = column
                let row = vertical(from: i, delta: motion == "j" ? count : -count, in: text, column: 0)
                return Block.boundary(column, from: row, in: text, tabWidth: tabWidth).index
            }
            let column = preferredColumn ?? text.distance(from: lineStart(i, in: text), to: i)
            preferredColumn = column
            return vertical(from: i, delta: motion == "j" ? count : -count, in: text, column: column)
        }
        preferredColumn = nil
        switch motion {
        case "h":
            for _ in 0..<count where i > text.startIndex {
                let p = text.index(before: i)
                if text[p].isNewline { break }
                i = p
            }
        case "l": return advance(i, by: count, in: text)
        case "0": return lineStart(i, in: text)
        case "$":
            if count > 1 { i = vertical(from: i, delta: count - 1, in: text, column: 0) }
            return normalIndex(lineEnd(i, in: text), in: text)
        case "gg", "G":
            i = motion == "G" && !numbered ? text.endIndex : vertical(from: text.startIndex, delta: count - 1, in: text, column: 0)
            return firstNonblank(i, in: text)
        case "w", "b", "e":
            for step in 1...count {
                if motion == "b" {
                    guard i > text.startIndex else { break }
                    text.formIndex(before: &i)
                    while i > text.startIndex, text[i].isWhitespace { text.formIndex(before: &i) }
                    let group = kind(text[i])
                    while i > text.startIndex {
                        let p = text.index(before: i)
                        if kind(text[p]) != group { break }
                        i = p
                    }
                } else if motion == "w" {
                    guard i < text.endIndex else { break }
                    if !text[i].isWhitespace {
                        i = runEnd(i, in: text)
                        if step == count, operation != nil,
                           operation == "c" || i == text.endIndex || text[i].isNewline { break }
                    }
                    while i < text.endIndex, text[i].isWhitespace {
                        let crossedLine = text[i].isNewline
                        text.formIndex(after: &i)
                        if crossedLine, i < text.endIndex, text[i].isNewline { break }
                    }
                } else {
                    guard i < text.endIndex else { break }
                    text.formIndex(after: &i)
                    while i < text.endIndex, text[i].isWhitespace { text.formIndex(after: &i) }
                    if i < text.endIndex { i = text.index(before: runEnd(i, in: text)) }
                }
            }
        default: return nil
        }
        return i
    }
}
