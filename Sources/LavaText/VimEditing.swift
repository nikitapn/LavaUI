/// Vim's unnamed register and last change live across document switches in a window.
public final class VimRegisters {
    public fileprivate(set) var text = ""
    public fileprivate(set) var linewise = false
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
        case normal = "NORMAL", insert = "INSERT", visual = "VISUAL", lines = "VISUAL LINE"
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
    private var prefix = ""
    private var keys = ""
    private var insertStart: Int?
    private var visualStart: String.Index?
    private var visualCursor: String.Index?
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
        if !completeCount { insertCount = 1 }
        if mode == .insert { finishInsert(&state) }
        if visualRevision == state.revision, let visualCursor { state.setCursor(visualCursor) }
        visualStart = nil
        visualCursor = nil
        prompt = ""
        preferredColumn = nil
        mode = .normal
        clearCommand()
    }

    /// A pointer can place the caret anywhere; terminate the previous command
    /// before the pointer changes indices.
    public func pointerWillMove(in state: inout TextEditingState) {
        if mode == .insert {
            insertCount = 1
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
                if insertCount > 1 { state.insert(String(repeating: inserted, count: insertCount - 1)) }
            }
        }
        state.endVimChange()
        insertCount = 1
        if retreat, state.focus > state.text.startIndex {
            let prev = state.text.index(before: state.focus)
            if !state.text[prev].isNewline { state.setCursor(prev) }
        }
        mode = .normal
        insertStart = nil
        clearCommand()
    }

    private func remember(_ insertion: String = "") {
        if !replaying { registers.lastChange = (keys, insertion) }
    }

    public func backspacePrompt() {
        if !prompt.isEmpty { prompt.removeLast() }
    }

    public func submit(in state: inout TextEditingState) -> VimAction? {
        let input = prompt
        prompt = ""
        if input == ":w" { return .command("file.save") }
        if input.hasPrefix("/") {
            if input.count > 1 { registers.search = String(input.dropFirst()) }
            return find(&state, reverse: false)
        }
        return input.isEmpty ? nil : .notice("Unknown Vim command " + input)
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
        if !prompt.isEmpty { prompt.append(key); return nil }
        if visualStart != nil, visualRevision != state.revision { cancel(in: &state) }
        if mode == .normal, prefix.isEmpty, operation == nil, digits == 0 {
            let caret = normalIndex(state.focus, in: state.text)
            if caret != state.focus || state.hasSelection { state.setCursor(caret) }
        }
        keys.append(key)
        if prefix.hasPrefix(" ") {
            prefix.append(key)
            if prefix == " f" || prefix == " p" { return nil }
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
        if prefix.isEmpty, operation == nil, key == "v" || key == "V" {
            let next: Mode = key == "v" ? .visual : .lines
            if mode == next { cancel(in: &state); return nil }
            if mode == .normal { visualStart = state.focus; visualCursor = state.focus }
            visualRevision = state.revision
            mode = next
            selectVisual(&state)
            clearCommand()
            return nil
        }
        if prefix.isEmpty, operation == nil, "dcy".contains(key) {
            if mode != .normal {
                operate(key, range: state.selectedRange, linewise: mode == .lines, state: &state, readOnly: readOnly)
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
        if mode == .visual, motion == "iw" || motion == "aw" {
            let span = wordObject(here, around: motion == "aw", count: count, in: state.text)
            if !span.isEmpty {
                visualStart = span.lowerBound
                visualCursor = state.text.index(before: span.upperBound)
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
            if motion == "iw" || motion == "aw" {
                let range = wordObject(here, around: motion == "aw", count: count, in: state.text)
                operate(op, range: range, linewise: false, state: &state, readOnly: readOnly)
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

    private func selectVisual(_ state: inout TextEditingState) {
        guard let a = visualStart, let b = visualCursor else { return }
        let text = state.text
        let end = max(a,b)
        let range = mode == .lines ? lines(a,b,in: text)
            : min(a,b)..<(end == text.endIndex ? end : text.index(after: end))
        state.setCursor(a <= b ? range.lowerBound : range.upperBound)
        state.setCursor(a <= b ? range.upperBound : range.lowerBound, extending: true)
    }

    private func operate(_ op: Character, range: Range<String.Index>, linewise: Bool,
                         state: inout TextEditingState, readOnly: Bool) {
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
        visualStart = nil
        visualCursor = nil
        mode = .normal
        guard !range.isEmpty || op == "c" || linewise else { return }
        var payload = String(state.text[range])
        if linewise, payload.last?.isNewline != true { payload.append("\n") }
        registers.text = payload
        registers.linewise = linewise
        if op == "y" {
            if wasVisual { state.setCursor(range.lowerBound) }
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
        state.replace(span, with: "")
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
