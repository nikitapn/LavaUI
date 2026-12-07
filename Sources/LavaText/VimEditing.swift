/// Vim's unnamed register and last change live across document switches in a window.
public final class VimRegisters {
    public fileprivate(set) var text = ""
    public fileprivate(set) var linewise = false
    fileprivate var blockWidth: Int?
    /// Optional system clipboard hooks (`clipboard=unnamedplus` behaviour):
    /// yanks and deletes mirror to `clipboardWrite`, and `p`/`P` pick up
    /// external clipboard changes from `clipboardRead`.
    public var clipboardRead: (() -> String)?
    public var clipboardWrite: ((String) -> Void)?
    fileprivate var lastChange: (keys: String, insertion: String)?
    /// The last search pattern, a `VimRegex`: `/`, `?`, `*` and `:s` set it.
    fileprivate var search = ""
    /// The last `:s` replacement as typed, which `~` stands for.
    fileprivate var replacement = ""
    /// Submitted `:` commands and searches, oldest first; Up and Down in
    /// the prompt walk them. Searches are stored without their `/` or `?`.
    fileprivate var commandHistory: [String] = []
    fileprivate var searchHistory: [String] = []
    /// `?` and `#` search backward, and `n` follows them.
    fileprivate var searchBackward = false
    /// `q{register}` in progress: what it records into, and the keys so
    /// far. Window-wide, as Vim's is: switching tabs keeps recording.
    fileprivate var recording: (register: Character, keys: String)?
    /// The register `@@` runs again.
    fileprivate var lastMacro: Character?
    /// `":`: the last command line run, without its `:`. Set once it has
    /// run, so `:reg` lists the one before itself, as Vim's does.
    fileprivate var lastCommand = ""
    /// `".`: what the last Insert mode put in, in any tab.
    fileprivate var lastInsert = ""
    /// The register being recorded into, for "recording @a".
    public var recordingRegister: Character? { recording?.register }

    /// A finished recording. It is plain keys, as Vim's is — `^[` for
    /// Escape, `^M` for Enter — so `"ap` shows it and a line yanked back
    /// runs. Unlike a yank it leaves the unnamed register and the
    /// clipboard alone, except when recording into `"` itself.
    fileprivate func storeMacro(_ keys: String, into name: Character) {
        let value = VimRegister(text: keys, linewise: false)
        if name == "\"" {
            text = keys
            linewise = false
            blockWidth = nil
            clipboardWrite?(keys)
        } else if name.isUppercase {
            let lower = Character(name.lowercased())
            stored[lower] = stored[lower].map { $0.appending(value) } ?? value
        } else {
            stored[name] = value
        }
    }
    /// The last `f`, `F`, `t` or `T`, for `;` and `,`.
    fileprivate var find: (kind: Character, char: Character)?
    public init() {}

    /// Every register but the unnamed one, by name: `a`–`z`, `0`–`9`, `-`,
    /// and `+`/`*` when no clipboard is wired up. Window-wide, as the unnamed
    /// register is, so `"ayy` in one tab and `"ap` in another agree.
    fileprivate var stored: [Character: VimRegister] = [:]

    /// What a register holds now, for `"xp` and for tests; nil when it is
    /// empty or not a register. `A`–`Z` read their lowercase register, and
    /// `+`/`*` the system clipboard when there is one.
    public func contents(of name: Character? = nil) -> VimRegister? {
        let value: VimRegister?
        switch name {
        case nil, "\"":
            syncFromClipboard()
            value = VimRegister(text: text, linewise: linewise, blockWidth: blockWidth)
        case "+", "*":
            if let raw = clipboardRead?() {
                let normalized = Self.normalizeLineEndings(raw)
                value = VimRegister(text: normalized, linewise: normalized.last == "\n")
            } else {
                value = stored[name!]
            }
        case "/": value = VimRegister(text: search, linewise: false)
        case ".": value = VimRegister(text: lastInsert, linewise: false)
        case ":": value = VimRegister(text: lastCommand, linewise: false)
        case let name?:
            value = stored[name.isUppercase ? Character(name.lowercased()) : name]
        }
        guard let value, !value.text.isEmpty else { return nil }
        return value
    }

    /// Whether `name` may follow `"`.
    static func isRegisterName(_ name: Character) -> Bool {
        guard name.isASCII else { return false }
        return name.isLetter || name.isNumber || "\"-_+*/:.%".contains(name)
    }

    /// What yanking or deleting does to the registers, by Vim's rules
    /// (`:help registers`). Unnamed points at whatever was written last, and
    /// with the clipboard wired up it is also the clipboard — `unnamedplus` —
    /// but only when no register was named, or `+`/`*` was. A yank with no
    /// name also goes to `0`. A delete of a line or more shifts `1`–`9`, even
    /// into a named register; a smaller one goes to `-` when none was named.
    /// `_` keeps nothing; `/` and `:` are read-only, and keep nothing either.
    fileprivate func record(_ value: VimRegister, into name: Character?, deleting: Bool, multiline: Bool) {
        let name: Character? = name == "\"" ? nil : name
        if name == "_" || name == "/" || name == ":" || name == "." || name == "%" { return }
        var unnamed = value
        switch name {
        case nil, "+", "*":
            if let name, clipboardWrite == nil { stored[name] = value }
            clipboardWrite?(value.text)
        case let name? where name.isUppercase:
            let lower = Character(name.lowercased())
            unnamed = stored[lower].map { $0.appending(value) } ?? value
            stored[lower] = unnamed
        case let name?:
            stored[name] = value
        }
        text = unnamed.text
        linewise = unnamed.linewise
        blockWidth = unnamed.blockWidth
        if !deleting {
            if name == nil { stored["0"] = value }
        } else if multiline {
            for k in stride(from: 9, to: 1, by: -1) {
                stored[Character(String(k))] = stored[Character(String(k - 1))]
            }
            stored["1"] = value
        } else if name == nil {
            stored["-"] = value
        }
    }

    /// The unnamed register written without the clipboard: `:g/…/d`, whose
    /// lines Vim also puts there.
    fileprivate func store(_ payload: String, linewise: Bool, blockWidth: Int? = nil) {
        record(VimRegister(text: payload, linewise: linewise, blockWidth: blockWidth), into: nil,
               deleting: true, multiline: linewise)
    }

    @discardableResult
    fileprivate func syncFromClipboard() -> Bool {
        if let raw = clipboardRead?(), !raw.isEmpty {
            let normalized = Self.normalizeLineEndings(raw)
            if normalized != text {
                text = normalized
                linewise = normalized.last == "\n"
                blockWidth = nil
            }
        }
        return !text.isEmpty
    }

    private static func normalizeLineEndings(_ s: String) -> String {
        guard s.utf8.contains(0x0d) else { return s }
        var out = ""
        out.reserveCapacity(s.utf8.count)
        var iter = s.makeIterator()
        var pendingCR = false
        while let ch = iter.next() {
            if ch == "\r\n" {
                out.append("\n")
                pendingCR = false
            } else if ch == "\r" {
                out.append("\n")
                pendingCR = true
            } else {
                if pendingCR && ch == "\n" {
                    pendingCR = false
                    continue
                }
                pendingCR = false
                out.append(ch)
            }
        }
        return out
    }
}

/// One register's contents and how it pastes: characters, whole lines, or a
/// block `blockWidth` columns wide.
public struct VimRegister: Equatable, Sendable {
    public var text: String
    public var linewise: Bool
    public var blockWidth: Int?

    public init(text: String, linewise: Bool, blockWidth: Int? = nil) {
        self.text = text
        self.linewise = linewise
        self.blockWidth = blockWidth
    }

    /// `"Ayy` and friends. Whole lines appended to characters, or the other
    /// way round, start a line of their own and make the register linewise,
    /// as Vim does.
    func appending(_ more: VimRegister) -> VimRegister {
        if blockWidth != nil || more.blockWidth != nil {
            return VimRegister(text: text + "\n" + more.text, linewise: false,
                               blockWidth: max(blockWidth ?? 0, more.blockWidth ?? 0))
        }
        switch (linewise, more.linewise) {
        case (false, false): return VimRegister(text: text + more.text, linewise: false)
        case (true, false): return VimRegister(text: text + more.text + "\n", linewise: true)
        case (false, true): return VimRegister(text: text + "\n" + more.text, linewise: true)
        case (true, true): return VimRegister(text: text + more.text, linewise: true)
        }
    }
}

/// A UTF-8 position at a particular buffer revision, following recorded edits.
public struct VimMark: Equatable {
    public let offset: Int
    public let revision: UInt64

    public init(offset: Int, revision: UInt64) {
        self.offset = offset
        self.revision = revision
    }

    public func rebased(in state: TextEditingState) -> VimMark {
        guard revision != state.revision else { return self }
        var offset = min(offset, state.text.utf8.count)
        if let changes = state.changes(since: revision) {
            offset = self.offset
            for change in changes {
                if offset >= change.offset + change.removedLength {
                    offset += change.inserted.utf8.count - change.removedLength
                } else if offset > change.offset {
                    offset = change.offset
                }
            }
        }
        return VimMark(offset: offset, revision: state.revision)
    }
}

public enum VimAction: Equatable {
    case command(String), definition, notice(String)
    /// `:q`, `:wq`, `:x` and their `!` forms.
    case closeTab(write: Bool, onlyIfModified: Bool, force: Bool)
    /// `:e path`; an empty path is the current file again.
    case edit(path: String, force: Bool)
    /// `:bn`, `:bp`.
    case switchTab(next: Bool)
    case setMark(Character, VimMark)
    case jumpToMark(Character, linewise: Bool)
    /// `q{register}` started recording into it, or `q` stopped (nil): what
    /// Vim shows as "recording @a".
    case recording(Character?)
    /// What a macro asked the host for, in order: marks it set, and the
    /// action that ended it early, if one did.
    case sequence([VimAction])
    /// `:registers`: what to list, in Vim's order.
    case registers([VimRegisterLine])
    /// `Ctrl+W …` and `:split` and friends: the host's panes.
    case window(VimWindowCommand)
}

/// What `Ctrl+W` and the window Ex commands ask of the host's panes.
public enum VimWindowCommand: Equatable {
    /// `Ctrl+W v` / `:vsplit` (columns), `Ctrl+W s` / `:split`: this pane in
    /// two, the new one showing the same document, or `path` when given.
    case split(columns: Bool, path: String?)
    /// `Ctrl+W n` / `:new`, `:vnew`: a new pane with an empty document.
    case new(columns: Bool)
    /// `Ctrl+W w` / `Ctrl+W W`: the next or previous pane, round.
    case next, previous
    /// `Ctrl+W h j k l`.
    case left, down, up, right
    /// `Ctrl+W q` / `Ctrl+W c` / `:close`.
    case close
    /// `Ctrl+W o` / `:only`.
    case only
}

/// One row of `:registers`: its name, `c`, `l` or `b` for how it pastes, and
/// its text with line breaks as `^J` and control characters as `^X`, as
/// Vim prints them.
public struct VimRegisterLine: Equatable, Sendable {
    public var name: Character
    public var type: Character
    public var text: String

    public init(name: Character, type: Character, text: String) {
        self.name = name
        self.type = type
        self.text = text
    }

    init(name: Character, _ register: VimRegister) {
        self.name = name
        type = register.blockWidth != nil ? "b" : (register.linewise ? "l" : "c")
        var shown = ""
        for scalar in register.text.unicodeScalars {
            if scalar == "\n" { shown += "^J" }
            else if scalar.value < 32 { shown += "^" + String(Character(Unicode.Scalar(scalar.value + 64)!)) }
            else if scalar.value == 127 { shown += "^?" }
            else { shown.unicodeScalars.append(scalar) }
        }
        text = shown
    }
}

/// Each mounted document has its own parser. The native editing state owns every splice.
public final class VimEditing {
    public enum Mode: String {
        case normal = "NORMAL", insert = "INSERT", visual = "VISUAL", lines = "VISUAL LINE", block = "VISUAL BLOCK"
    }
    public private(set) var mode = Mode.normal
    public private(set) var prompt = ""
    public var label: String {
        guard prompt.isEmpty else { return prompt }
        // Vim's "-- (insert) --": one command, then back to Insert mode.
        guard oneCommand != nil else { return mode.rawValue }
        return mode == .normal ? "(INSERT)" : "(INSERT) " + mode.rawValue
    }
    /// Input still awaiting a motion, command suffix, or prompt submission.
    public var pendingInput: String {
        guard mode == .normal, confirm == nil else { return "" }
        return prompt.isEmpty ? keys : prompt
    }
    /// Where the cursor is in `commandLine`, in characters.
    public var commandLineCursor: Int { prompt.isEmpty ? commandLine.count : promptCursor }
    /// The prompt's cursor: at least 1, after its `:`, `/` or `?`.
    private var promptCursor = 0
    /// Walking the history: the entry shown, and what was typed before the
    /// walk began, which filters it as a prefix and comes back after the newest.
    private var historyWalk: (index: Int, typed: String)?

    /// What Vim's command line shows: the prompt being typed, or the
    /// question `:s///c` asks about each match.
    public var commandLine: String {
        if !prompt.isEmpty { return prompt }
        guard let confirm else { return "" }
        let shown = confirm.replacements[confirm.index].map { $0.isNewline ? "⏎" : $0 }
        return "replace with " + String(shown) + " (y/n/a/q/l)?"
    }
    /// Where the last Visual selection began and ended, as UTF-8 offsets,
    /// for `'<` and `'>`. Not moved by later edits, which Vim's marks are.
    private var lastVisual: (Int, Int)?

    private func visualLines(in state: TextEditingState) -> ClosedRange<Int>? {
        guard let (a, b) = lastVisual else { return nil }
        let bytes = state.text.utf8.count
        let offsets = [min(a, bytes), min(b, bytes)].map { state.offset(of: state.index(atUTF8Offset: $0)) }
        let lines = TextLines.lineNumbers(of: offsets, in: state.text)
        return lines[0]...lines[1]
    }

    /// How the view should place the caret's row after a command. The editor
    /// knows the viewport, so it does the scrolling; this only asks.
    public enum Scroll: Equatable {
        /// `zz`, `zt`, `zb`.
        case center, top, bottom
        /// Centre a jump only when its destination row was outside the viewport.
        case centerIfHidden
    }
    /// Set by the command just run; the editor takes it once.
    public private(set) var scrollRequest: Scroll?
    public func takeScrollRequest() -> Scroll? {
        defer { scrollRequest = nil }
        return scrollRequest
    }

    public let registers: VimRegisters
    private var digits = 0
    private var operatorCount = 1
    private var operation: Character?
    /// Extra Normal-mode sequences supplied by the document host, including the leading space.
    public var leaderCommands: [String: String] = [:]
    private var prefix = ""
    /// The register `"x` named for the command being typed; taken by the
    /// yank, delete or put that uses it.
    private var register: Character?
    private var keys = ""
    private var insertStart: Int?
    private var visualStart: String.Index?
    private var visualCursor: String.Index?
    public var tabWidth = 4 { didSet { tabWidth = max(1, tabWidth) } }
    /// `>>` and `<<`: one level of indent, and whether it is spaces. The
    /// editor's indentation setting, as Vim's 'shiftwidth' and 'expandtab'.
    public var shiftWidth = 4 { didSet { shiftWidth = max(1, shiftWidth) } }
    public var expandTab = true
    /// The logical lines fully in view, for `H`, `M` and `L`; set by the
    /// editor, which knows the viewport.
    public var visibleLines: ClosedRange<Int>?
    /// `gj` and `gk`: the character offset `delta` screen rows from an offset,
    /// keeping its place in the row, or nil at the first or last row. Set by
    /// the editor, which knows how lines wrap.
    public var screenRows: ((Int, Int) -> Int?)?

    public enum MarkTarget {
        case here(VimMark)
        case otherDocument
    }

    /// A host can share named marks across documents. A standalone editor
    /// keeps them in its interpreter.
    public var fileMark: ((Character) -> MarkTarget?)?
    private var marks: [Character: VimMark] = [:]
    /// Where the cursor was before the last jump, for `''` and ``` `` ```.
    private var lastJump: VimMark?
    /// Search matches stay highlighted after Enter until `:noh`, as
    /// Neovim's 'hlsearch' does by default.
    private var highlightsSearch = false
    private var highlightCache: (revision: UInt64, pattern: String, lines: Range<Int>, preview: VimPreview?)?
    public private(set) var block: Block?
    private var changeRows = 0
    private var blockInsertOrigin: Int?
    private var padBlockInsert = false
    private var visualRevision: UInt64?
    private var insertCount = 1
    private var preferredColumn: Int?
    private var replaying = false
    /// Calls into the public entry points currently open: a key typed by
    /// the user is depth 1, anything they run on its behalf is deeper and
    /// is not recorded again.
    private var entryDepth = 0
    /// Macros running, nested `@a` inside `@b` included.
    private var macroDepth = 0
    /// Keys a top-level `@` has played, against a runaway recursive macro.
    private var macroBudget = 0
    private var macroActions: [VimAction] = []
    private var macroStopped = false
    /// Marks a running macro set: the host applies `.setMark` only once the
    /// macro is over, and a `'a` later in the same macro must find it.
    private var macroMarks: [Character: VimMark] = [:]
    /// The text the last Insert mode put in, for a recording.
    private var lastInserted = ""
    /// Insert mode's `Ctrl+O` waiting for its one command: the line it left,
    /// whether the caret was past the line's end, and the entry depth the
    /// command's keys arrive at — the user's own, or a macro's.
    private var oneCommand: (line: Int, atLineEnd: Bool, depth: Int)?
    /// The indent `o` or `O` put on the line it opened, removed again if
    /// nothing is typed there, and repeated with the line for a count.
    private var openedIndent: String?
    /// Whether the motion just resolved was a forward `f`/`t` (inclusive
    /// under an operator) — set by `destination` for finds, nil otherwise.
    private var findForward: Bool?

    public init(registers: VimRegisters) { self.registers = registers }

    public enum Navigation { case none, move, jump }

    public func navigation(for key: Character) -> Navigation {
        guard operation == nil, prompt.isEmpty, confirm == nil else { return .none }
        if prefix == "'" || prefix == "`" { return .jump }
        if prefix == "g" && key == "g" { return .jump }
        guard prefix.isEmpty else { return .none }
        if "GnN*#%{}HML".contains(key) { return .jump }
        return "hjklwbeWBE0^_$;,".contains(key) ? .move : .none
    }

    public func willInsert(in state: TextEditingState) {
        if mode == .insert, insertStart == nil { insertStart = state.utf8Offset(of: state.focus) }
    }

    private func clearCommand() {
        digits = 0
        operatorCount = 1
        operation = nil
        prefix = ""
        register = nil
        keys = ""
    }

    /// `"1p` repeated is `"2p`, and so on to `"9p`, which stays.
    static func nextNumberedRegister(_ keys: String) -> String {
        var chars = Array(keys)
        var i = 0
        while i < chars.count, chars[i].isNumber { i += 1 }
        guard i + 1 < chars.count, chars[i] == "\"", let n = chars[i + 1].wholeNumberValue,
              (1...8).contains(n) else { return keys }
        chars[i + 1] = Character(String(n + 1))
        return String(chars)
    }

    /// A count given to `.` replaces the command's own, which may come
    /// before its register or after it (`3"ayy`, `"a3yy`).
    static func replacingCount(in keys: String, with count: Int) -> String {
        var rest = Substring(keys).drop(while: { $0.isNumber })
        var register = ""
        if rest.first == "\"", rest.count >= 2 {
            register = String(rest.prefix(2))
            rest = rest.dropFirst(2).drop(while: { $0.isNumber })
        }
        return register + String(count) + rest
    }

    // MARK: Macros

    /// `@a`, `@@`, `@:`, with a count.
    private func run(_ name: Character, count: Int, state: inout TextEditingState, readOnly: Bool) -> VimAction? {
        let register = name == "@" ? registers.lastMacro : name
        guard let register else { return .notice("No previous macro") }
        let keys: String
        if register == ":" {
            guard let command = registers.contents(of: ":")?.text else { return .notice("No previous command line") }
            keys = ":" + command + "\r"
        } else {
            guard let text = registers.contents(of: register)?.text else { return nil }
            keys = text
        }
        registers.lastMacro = register
        return play(keys, count: count, state: &state, readOnly: readOnly)
    }

    /// Plays `keys` as if typed, `count` times. Vim's rule for ending one
    /// early is kept: a key that fails — a search with no match, a motion
    /// that cannot move — stops every repetition and any macro running it,
    /// which is how `100@a` and a macro that calls itself come to an end.
    private func play(_ keys: String, count: Int, state: inout TextEditingState, readOnly: Bool) -> VimAction? {
        let top = macroDepth == 0
        if top {
            macroBudget = 0
            macroActions = []
            macroMarks = [:]
            macroStopped = false
        }
        if macroDepth >= 100 {
            macroActions.append(.notice("Macro nested too deeply"))
            macroStopped = true
        } else {
            macroDepth += 1
            playing: for _ in 0..<count {
                var chars = Substring(keys)
                while let c = chars.popFirst() {
                    macroBudget += 1
                    if macroBudget > Self.macroKeyLimit {
                        macroActions.append(.notice("Macro stopped after \(Self.macroKeyLimit) keys"))
                        macroStopped = true
                        break playing
                    }
                    if let action = playKey(c, rest: &chars, state: &state, readOnly: readOnly) {
                        macroActions.append(action)
                        if case .setMark(let name, let mark) = action {
                            macroMarks[name] = mark
                        } else {
                            // Anything else the host must do — a notice, a
                            // jump, another tab — ends the macro here.
                            macroStopped = true
                        }
                    }
                    if macroStopped { break playing }
                }
            }
            macroDepth -= 1
        }
        guard top else { return nil }
        let actions = macroActions
        macroActions = []
        macroMarks = [:]
        return actions.count <= 1 ? actions.first : .sequence(actions)
    }

    static let macroKeyLimit = 1_000_000

    /// One key of a macro. Insert mode's text goes in as a run up to its
    /// Escape, and a prompt as a whole line up to its Enter.
    private func playKey(_ c: Character, rest: inout Substring, state: inout TextEditingState,
                         readOnly: Bool) -> VimAction? {
        if mode == .insert {
            if c == "\u{1B}" { cancel(in: &state); return nil }
            if c == "\u{0F}" { beginInsertCommand(in: &state); return nil }
            var run = c == "\r" ? "\n" : String(c)
            while let next = rest.first, next != "\u{1B}", next != "\u{0F}" {
                run.append(next == "\r" ? "\n" : next)
                rest.removeFirst()
            }
            if !readOnly { state.insert(run) }
            return nil
        }
        switch c {
        case "\u{1B}":
            cancel(in: &state)
            return nil
        case "\r", "\n":
            if !prompt.isEmpty { return submit(in: &state, readOnly: readOnly) }
            // Enter in Normal mode is `+`: the next line's first non-blank.
            if let failed = failure(of: "j", state: &state, readOnly: readOnly) { return failed }
            return input("^", in: &state, readOnly: readOnly)
        case "\u{08}", "\u{7F}":
            if !prompt.isEmpty { editPrompt(.backspace, in: state) }
            return nil
        case "\u{12}":
            redo(in: &state, readOnly: readOnly)
            return nil
        default:
            break
        }
        let promptWasOpen = !prompt.isEmpty
        let finding = "fFtT".contains(prefix)
        let action = failure(of: c, finding: finding, state: &state, readOnly: readOnly)
        if !promptWasOpen, !prompt.isEmpty {
            // The rest of the line is the prompt. A recorded `:` from Visual
            // mode already holds the `'<,'>` that typing `:` there adds.
            var typed = String(c)
            while let next = rest.first, next != "\r", next != "\n", next != "\u{1B}" {
                typed.append(next)
                rest.removeFirst()
            }
            prompt = typed.hasPrefix(prompt) ? typed : prompt + typed.dropFirst()
            promptCursor = prompt.count
            if rest.isEmpty { updatePreview(in: state) }
        }
        return action
    }

    /// `input`, and a notice when the key was a motion that could not move:
    /// `l` at the end of a line, `j` on the last, an `f` with nothing to
    /// find. Vim beeps there, and a beep ends a macro.
    private func failure(of key: Character, finding: Bool = false, state: inout TextEditingState,
                         readOnly: Bool) -> VimAction? {
        let focus = state.focus, revision = state.revision
        let motion = finding || ("hjkl".contains(key) && prefix.isEmpty && operation == nil)
        let action = input(key, in: &state, readOnly: readOnly)
        if action == nil, motion, state.focus == focus, state.revision == revision, prefix.isEmpty,
           operation == nil {
            return .notice("Macro stopped: " + String(key) + " could not move")
        }
        return action
    }

    /// `"%`: the document's file name, as the host knows it.
    public var fileName: String?

    /// A register's contents for pasting: `"%` is this document's, the rest
    /// are the window's.
    private func value(of name: Character?) -> VimRegister? {
        if name == "%" { return fileName.flatMap { $0.isEmpty ? nil : VimRegister(text: $0, linewise: false) } }
        return registers.contents(of: name)
    }

    /// `:registers` / `:display`: every register that holds something, in
    /// Vim's order, or only those named.
    private func registerListing(_ names: String) -> [VimRegisterLine] {
        let order = Array("\"0123456789abcdefghijklmnopqrstuvwxyz-*+.:%/")
        let wanted = names.isEmpty ? order : order.filter { names.lowercased().contains($0) }
        return wanted.compactMap { name in
            // The unnamed register without the clipboard: listing must not
            // pull the clipboard into it.
            let register = name == "\"" ? VimRegister(text: registers.text, linewise: registers.linewise,
                                                     blockWidth: registers.blockWidth)
                : value(of: name)
            guard let register, !register.text.isEmpty else { return nil }
            return VimRegisterLine(name: name, register)
        }
    }

    // MARK: Insert mode's Ctrl+O

    /// `preferredColumn` after `$`: the end of whatever line.
    static let endOfLine = Int.max / 2

    /// `Ctrl+O` in Insert mode: one Normal-mode command, then Insert mode
    /// again. What was typed so far becomes its own undo step, as in Vim.
    public func beginInsertCommand(in state: inout TextEditingState) {
        guard mode == .insert, oneCommand == nil else { return }
        let depth = entryDepth + 1
        entryDepth += 1
        defer { entryDepth -= 1 }
        let text = state.text
        let atLineEnd = (state.focus == text.endIndex || text[state.focus].isNewline)
            && state.focus > text.startIndex && !text[text.index(before: state.focus)].isNewline
        let line = caretLine(in: state)
        insertCount = 1
        finishInsert(&state, retreat: false)
        if recordsNow, registers.recording != nil { registers.recording!.keys += lastInserted + "\u{0F}" }
        // Normal mode cannot sit past the end: on the last character, and
        // back to the end afterwards if the command leaves it there.
        normalize(&state)
        oneCommand = (line, atLineEnd, depth)
    }

    /// Back to Insert mode once `Ctrl+O`'s command is complete: nothing
    /// pending, no Visual mode, no prompt. A command that started Insert
    /// mode itself (`o`, `cw`) has already done it.
    private func resumeInsertIfDone(_ state: inout TextEditingState) {
        guard let pending = oneCommand, entryDepth == pending.depth else { return }
        if mode == .insert { oneCommand = nil; return }
        guard mode == .normal, prompt.isEmpty, confirm == nil, prefix.isEmpty, operation == nil, digits == 0,
              register == nil else { return }
        oneCommand = nil
        let text = state.text
        let askedForEnd = preferredColumn == Self.endOfLine
        let wantsEnd = askedForEnd || (pending.atLineEnd && caretLine(in: state) == pending.line)
        if wantsEnd, state.focus < text.endIndex, !text[state.focus].isNewline {
            let next = text.index(after: state.focus)
            if next == text.endIndex || text[next].isNewline { state.setCursor(next) }
        }
        startInsert(&state)
        // Typing at the end keeps it the end; an arrow key starts a new
        // insertion, which clears this again.
        if askedForEnd { preferredColumn = Self.endOfLine }
    }

    // MARK: Insert mode's Ctrl+R

    /// After `Ctrl+R` in Insert mode, the next character names a register.
    public private(set) var awaitsInsertRegister = false

    public func beginInsertRegister() {
        guard mode == .insert else { return }
        awaitsInsertRegister = true
    }

    /// The register named after `Ctrl+R`, typed in at the caret as text —
    /// whole lines too, as Vim does there. False when nothing was waiting.
    public func insertRegister(_ name: Character, in state: inout TextEditingState) -> Bool {
        guard awaitsInsertRegister else { return false }
        awaitsInsertRegister = false
        guard VimRegisters.isRegisterName(name), let register = value(of: name) else { return true }
        state.insert(register.text)
        return true
    }

    /// The register named for this command, once: whatever stores or
    /// pastes asks, so a `c` left in Insert mode does not keep it.
    private func takeRegister() -> Character? {
        defer { register = nil }
        return register
    }

    /// `applyConfirmed: false` drops what `:s///c` was told to replace
    /// instead of applying it, for a cancel that is not the user's Escape.
    /// `clearSearchHighlight: true` clears `:hlsearch` when Escape is pressed
    /// in idle Normal mode (matching modern Neovim / editor defaults).
    public func cancel(
        in state: inout TextEditingState,
        completeCount: Bool = true,
        applyConfirmed: Bool = true,
        clearSearchHighlight: Bool = false
    ) {
        let wasIdleNormal = mode == .normal && confirm == nil && prompt.isEmpty
            && operation == nil && prefix.isEmpty && digits == 0 && block == nil
        if confirm != nil {
            if applyConfirmed { finishConfirm(quit: true, state: &state) } else { confirm = nil }
        }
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
        if clearSearchHighlight && wasIdleNormal {
            highlightsSearch = false
        }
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
        lastInserted = ""
        if let start = insertStart, start <= state.utf8Offset(of: state.focus) {
            let inserted = String(state.text[state.index(atUTF8Offset: start)..<state.focus])
            lastInserted = inserted
            if !inserted.isEmpty { registers.lastInsert = inserted }
            if inserted.isEmpty, let indent = openedIndent, !indent.isEmpty {
                // `o` then Escape leaves an empty line, not the indent.
                let from = state.index(atUTF8Offset: start - indent.utf8.count)
                state.replace(from..<state.index(atUTF8Offset: start), with: "")
            }
            if !inserted.isEmpty || keys.contains("c") || openedIndent != nil {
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
                if insertCount > 1 {
                    // A count on `o`/`O` repeats the whole opened line.
                    let unit = openedIndent.map { "\n" + $0 + inserted } ?? inserted
                    state.insert(String(repeating: unit, count: insertCount - 1))
                }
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
        openedIndent = nil
        clearCommand()
    }

    private func remember(_ insertion: String = "") {
        if !replaying { registers.lastChange = (keys, insertion) }
    }

    // MARK: Editing the prompt

    public enum PromptEdit {
        case left, right, home, end
        case backspace, delete, deleteWord, deleteToStart
        case older, newer
    }

    /// Cursor movement, deletion and history in the prompt, as Vim's command
    /// line has them. Backspace on an empty prompt closes it.
    public func editPrompt(_ edit: PromptEdit, in state: TextEditingState) {
        guard !prompt.isEmpty else { return }
        var chars = Array(prompt)
        var cursor = max(1, min(promptCursor, chars.count))
        if edit != .older, edit != .newer { historyWalk = nil }
        switch edit {
        case .left: cursor = max(1, cursor - 1)
        case .right: cursor = min(chars.count, cursor + 1)
        case .home: cursor = 1
        case .end: cursor = chars.count
        case .backspace:
            if chars.count == 1 { clearPrompt(); return }
            if cursor > 1 { chars.remove(at: cursor - 1); cursor -= 1 }
        case .delete:
            if cursor < chars.count { chars.remove(at: cursor) }
        case .deleteWord:
            var start = cursor
            while start > 1, chars[start - 1] == " " { start -= 1 }
            let word = start > 1 && TextEditingState.isWordCharacter(chars[start - 1])
            while start > 1, chars[start - 1] != " ",
                  TextEditingState.isWordCharacter(chars[start - 1]) == word { start -= 1 }
            chars.removeSubrange(start..<cursor)
            cursor = start
        case .deleteToStart:
            chars.removeSubrange(1..<cursor)
            cursor = 1
        case .older, .newer:
            recall(older: edit == .older)
            updatePreview(in: state)
            return
        }
        prompt = String(chars)
        promptCursor = cursor
        updatePreview(in: state)
    }

    /// Kept for callers that only delete backward.
    public func backspacePrompt(in state: TextEditingState) { editPrompt(.backspace, in: state) }

    private func recall(older: Bool) {
        let leader = prompt.first!
        let search = leader != ":"
        let history = search ? registers.searchHistory : registers.commandHistory
        let typed = historyWalk?.typed ?? String(prompt.dropFirst())
        var index = historyWalk?.index ?? history.count
        while true {
            index += older ? -1 : 1
            if index < 0 { return }
            if index >= history.count {
                historyWalk = nil
                prompt = String(leader) + typed
                promptCursor = prompt.count
                return
            }
            let entry = search ? history[index] : String(history[index].dropFirst())
            if entry.hasPrefix(typed) {
                historyWalk = (index, typed)
                prompt = String(leader) + entry
                promptCursor = prompt.count
                return
            }
        }
    }

    private func remember(prompt input: String) {
        guard input.count > 1, let leader = input.first else { return }
        if leader == ":" {
            registers.commandHistory.removeAll { $0 == input }
            registers.commandHistory.append(input)
            if registers.commandHistory.count > 100 { registers.commandHistory.removeFirst() }
        } else {
            let pattern = String(input.dropFirst())
            registers.searchHistory.removeAll { $0 == pattern }
            registers.searchHistory.append(pattern)
            if registers.searchHistory.count > 100 { registers.searchHistory.removeFirst() }
        }
    }

    /// What the prompt shows in the document as it is typed: a search's
    /// matches, or a substitute's matches and replacements. Nil with no
    /// prompt, nothing to show, or a command that cannot run.
    public private(set) var preview: VimPreview?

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

    // MARK: Matching, cached per buffer revision

    /// Every match of the last pattern searched, with each one's line, kept
    /// so typing only the replacement, the flags or the range does not search
    /// the buffer again.
    private var matchCache: (key: MatchKey, result: Result<Found, VimRegex.Error>)?
    private struct MatchKey: Equatable {
        var revision: UInt64, pattern: String, ignoreCase: Bool?
    }
    private struct Found {
        var matches: [VimRegex.Match]
        var lines: [Int]
    }
    private var lineCountCache: (revision: UInt64, last: Int)?

    private func found(_ pattern: String, ignoreCase: Bool?, in state: TextEditingState) -> Result<Found, VimRegex.Error> {
        let key = MatchKey(revision: state.revision, pattern: pattern, ignoreCase: ignoreCase)
        if let matchCache, matchCache.key == key { return matchCache.result }
        let result: Result<Found, VimRegex.Error>
        do {
            let regex = try VimRegex(pattern, ignoreCase: ignoreCase ?? false)
            let matches = try regex.matches(in: state.text)
            result = .success(Found(matches: matches,
                                    lines: TextLines.lineNumbers(of: matches.map(\.range.lowerBound), in: state.text)))
        } catch let error as VimRegex.Error {
            result = .failure(error)
        } catch {
            result = .failure(VimRegex.Error("\(error)"))
        }
        matchCache = (key, result)
        return result
    }

    private func caretLine(in state: TextEditingState) -> Int {
        TextLines.lineNumbers(of: [state.offset(of: state.focus)], in: state.text)[0]
    }

    private func lastLine(in state: TextEditingState) -> Int {
        if let lineCountCache, lineCountCache.revision == state.revision { return lineCountCache.last }
        let last = TextLines.lineNumbers(of: [Int.max], in: state.text)[0]
        lineCountCache = (state.revision, last)
        return last
    }

    /// The text of each match, in one forward pass, for `&` and `\0` when
    /// the pattern had no groups to carry it.
    private func texts(of ranges: [Range<Int>], in text: String) -> [String] {
        var out: [String] = []
        out.reserveCapacity(ranges.count)
        var index = text.startIndex, offset = 0
        for range in ranges {
            index = text.index(index, offsetBy: range.lowerBound - offset)
            let end = text.index(index, offsetBy: range.count)
            out.append(String(text[index..<end]))
            index = end
            offset = range.upperBound
        }
        return out
    }

    private struct Plan {
        var matches: [Range<Int>]
        var replacements: [String]?
    }

    /// The matches `command` addresses — every one in its lines while only
    /// the pattern is typed, as Vim's incremental search shows them — and,
    /// once it has a replacement, what each becomes. Throws what is wrong.
    /// `onlyLines` narrows the range further, for `:g/…/s`.
    private func plan(_ command: VimSubstitution, everyMatch: Bool, in state: TextEditingState,
                      onlyLines: Set<Int>? = nil) throws -> Plan {
        if let problem = command.problem { throw VimRegex.Error(problem) }
        let pattern = command.pattern.isEmpty ? registers.search : command.pattern
        guard !pattern.isEmpty else { throw VimRegex.Error("No previous search pattern") }
        let lines = try command.range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                              visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
        let all = try found(pattern, ignoreCase: command.ignoreCase, in: state).get()
        var picked: [VimRegex.Match] = []
        var lastLine = -1
        for (match, line) in zip(all.matches, all.lines) where lines.contains(line) && onlyLines?.contains(line) != false {
            if !command.global, !everyMatch, line == lastLine { continue }
            lastLine = line
            picked.append(match)
        }
        guard let replacement = command.replacement, !everyMatch else {
            return Plan(matches: picked.map(\.range), replacements: nil)
        }
        var ranges = picked.map(\.range)
        // The break that ends the buffer is the file's last end-of-line, as
        // Vim keeps it: `\n` matches it, and a substitution leaves it be —
        // `:%s/\n//` joins every line and the file still ends in one.
        let length = state.text.count
        if state.text.last?.isNewline == true, let last = ranges.last, last.upperBound == length,
           last.lowerBound < length {
            ranges[ranges.count - 1] = last.lowerBound..<(length - 1)
        }
        guard replacement.usesMatch else {
            let text = replacement.expand { _ in "" }
            return Plan(matches: ranges, replacements: Array(repeating: text, count: ranges.count))
        }
        let wholes = picked.first?.groups.isEmpty == false ? nil : texts(of: ranges, in: state.text)
        var replacements: [String] = []
        replacements.reserveCapacity(picked.count)
        for (k, match) in picked.enumerated() {
            replacements.append(replacement.expand { n in
                if n == 0 { return wholes?[k] ?? match.groups.first.flatMap { $0 } ?? "" }
                return n < match.groups.count ? match.groups[n] ?? "" : ""
            })
        }
        return Plan(matches: ranges, replacements: replacements)
    }

    // MARK: `:g` and `:v`

    /// The zero-based lines `command` marks, ascending: those in its range
    /// with a match starting on them, or with none for `:v`.
    private func markedLines(_ command: VimGlobal, in state: TextEditingState) throws -> [Int] {
        if let problem = command.problem { throw VimRegex.Error(problem) }
        let pattern = command.pattern.isEmpty ? registers.search : command.pattern
        guard !pattern.isEmpty else { throw VimRegex.Error("No previous search pattern") }
        var lines = try command.range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                              visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
        // The empty line after a final break is the file's end-of-line, not
        // a line Vim would have: `:v/x/d` must not take it, and the break.
        if state.text.last?.isNewline == true, lines.upperBound == lastLine(in: state), lines.count > 1 {
            lines = lines.lowerBound...(lines.upperBound - 1)
        }
        let all = try found(pattern, ignoreCase: nil, in: state).get()
        var hit = Set<Int>()
        for line in all.lines where lines.contains(line) { hit.insert(line) }
        return command.invert ? lines.filter { !hit.contains($0) } : hit.sorted()
    }

    /// `:g/…/s` as a substitution over every line of the buffer, and the
    /// lines it is narrowed to.
    private func globalSubstitution(_ command: VimGlobal, _ inner: VimSubstitution,
                                    in state: TextEditingState) throws -> (VimSubstitution, Set<Int>) {
        let lines = try markedLines(command, in: state)
        var inner = inner
        inner.range = .whole
        if inner.pattern.isEmpty { inner.pattern = command.pattern.isEmpty ? registers.search : command.pattern }
        return (inner, Set(lines))
    }

    /// Each run of consecutive `lines` as the characters deleting it takes:
    /// its lines and the break after the last, or — for a run that ends the
    /// buffer — the break before the first, so no empty line is left behind.
    private func lineDeletions(_ lines: [Int], in text: String) -> [Range<Int>] {
        lineDeletionRuns(lines, in: text).map(\.range)
    }

    /// As `lineDeletions`, saying which runs took the break before their
    /// first line instead of the one after their last.
    private func lineDeletionRuns(_ lines: [Int], in text: String) -> [(range: Range<Int>, leadingBreak: Bool)] {
        guard !lines.isEmpty else { return [] }
        var runs: [ClosedRange<Int>] = []
        for line in lines {
            if let last = runs.last, last.upperBound + 1 == line {
                runs[runs.count - 1] = last.lowerBound...line
            } else {
                runs.append(line...line)
            }
        }
        // Start offset of every line up to one past the last wanted, and the
        // offset each line's text ends at (before its break).
        let wanted = runs.last!.upperBound + 1
        var starts = [0], ends: [Int] = []
        var offset = 0
        for c in text {
            if c.isNewline {
                ends.append(offset)
                starts.append(offset + 1)
                if starts.count > wanted { break }
            }
            offset += 1
        }
        if ends.count < starts.count { ends.append(text.count) }
        return runs.map { run in
            if run.upperBound + 1 < starts.count { return (starts[run.lowerBound]..<starts[run.upperBound + 1], false) }
            if run.lowerBound > 0 { return (ends[run.lowerBound - 1]..<text.count, true) }
            return (0..<text.count, false)
        }
    }

    /// `:g/…/d` as one undo step. The register holds the last line deleted,
    /// as Vim's does after `:g` ran `:d` once per line, and the caret lands
    /// on the first non-blank of the line that followed it.
    /// `whole`: the register gets every line (`:2,5d`), not only the last
    /// (`:g/…/d`, which in Vim is one `:d` per line).
    private func deleteLines(_ lines: [Int], register: Character? = nil, whole: Bool = false,
                             in state: inout TextEditingState) {
        let runs = lineDeletionRuns(lines, in: state.text)
        let ranges = runs.map(\.range)
        guard let lastRun = runs.last, let lastLine = lines.last else { return }
        let texts = self.texts(of: ranges, in: state.text)
        var line = texts.last!.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline)
        // The run's own last line: a run ending the buffer starts with a break.
        let tail = lastRun.leadingBreak
        if tail { line.removeFirst() } else { line.removeLast() }
        var payload = String(line.last ?? "") + "\n"
        if whole {
            payload = zip(runs, texts).map { $0.leadingBreak ? String($1.dropFirst()) : $1 }.joined()
            if payload.last?.isNewline != true { payload += "\n" }
        }
        registers.record(VimRegister(text: payload, linewise: true), into: register, deleting: true, multiline: true)
        var target = max(0, lastLine + 1 - lines.count)
        state.setCursor(state.index(atOffset: ranges[0].lowerBound))
        state.replaceEach(ranges.map { ($0, "") })
        let newLast = self.lastLine(in: state)
        target = min(target, state.text.last?.isNewline == true ? max(0, newLast - 1) : newLast)
        let start = vertical(from: state.text.startIndex, delta: target, in: state.text, column: 0)
        state.setCursor(firstNonblank(start, in: state.text))
    }

    /// The lines `:d` and `:y` act on: the range, or with a count that many
    /// from the range's last line, as in Vim. A notice when the range is bad.
    private func exLines(_ range: VimLineRange, count: Int?, in state: TextEditingState,
                         _ act: (ClosedRange<Int>) -> Void) -> VimAction? {
        do {
            var lines = try range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                          visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
            if let count {
                let last = lastLine(in: state) - (state.text.last?.isNewline == true ? 1 : 0)
                lines = lines.upperBound...min(max(lines.upperBound, last), lines.upperBound + count - 1)
            }
            act(lines)
            return nil
        } catch let error as VimRegex.Error {
            return .notice(error.message)
        } catch { return nil }
    }

    /// `:y`: the lines into a register; the caret stays.
    private func yankLines(_ lines: ClosedRange<Int>, register: Character?, in state: TextEditingState) {
        let text = state.text
        let first = vertical(from: text.startIndex, delta: lines.lowerBound, in: text, column: 0)
        let lastStart = vertical(from: text.startIndex, delta: lines.upperBound, in: text, column: 0)
        var payload = String(text[first..<lineEnd(lastStart, in: text)])
        payload += "\n"
        registers.record(VimRegister(text: payload, linewise: true), into: register, deleting: false, multiline: true)
    }

    /// `:put`: a register as whole lines — characters too — below `line`, or
    /// above it. The caret lands on the last line put, at its first
    /// non-blank.
    private func putLines(_ register: VimRegister, at line: Int, above: Bool, in state: inout TextEditingState) {
        var body = register.text
        if body.last?.isNewline != true { body += "\n" }
        let text = state.text
        let start = vertical(from: text.startIndex, delta: line, in: text, column: 0)
        var at = start
        if !above {
            at = lineEnd(start, in: text)
            if at < text.endIndex { at = text.index(after: at) } else { body = "\n" + body.dropLast() }
        }
        let offset = state.offset(of: at)
        state.beginVimChange()
        state.replace(at..<at, with: body)
        state.endVimChange()
        var landing = offset + body.count - 1
        if let lastBreak = body.dropLast().lastIndex(where: \.isNewline) {
            landing = offset + body.distance(from: body.startIndex, to: lastBreak) + 1
        } else {
            landing = offset + (body.first?.isNewline == true ? 1 : 0)
        }
        state.setCursor(firstNonblank(state.index(atOffset: min(landing, state.text.count)), in: state.text))
    }

    /// Visual `p` and `P`: the selection replaced by a register. `p` puts
    /// what it replaced in the unnamed register; `P` leaves that alone.
    /// Whole lines into characters split the line around them; characters
    /// into whole lines become a line of their own, as in Vim.
    private func replaceSelection(keepUnnamed: Bool, count: Int, state: inout TextEditingState) {
        // Read first: `p` is about to overwrite the unnamed register.
        let register = value(of: takeRegister()) ?? VimRegister(text: "", linewise: false)
        let linewiseSelection = mode == .lines
        // A Visual line selection is whole lines already, its break included.
        let range = state.selectedRange
        let replaced = String(state.text[range])
        var body = String(repeating: register.text, count: count)
        if linewiseSelection {
            if !register.linewise { body = String(repeating: register.text + "\n", count: count) }
            if range.upperBound == state.text.endIndex, replaced.last?.isNewline != true, body.last == "\n" {
                body.removeLast()
            }
        } else if register.linewise {
            body = "\n" + body
        }
        let start = state.offset(of: range.lowerBound)
        visualStart = nil
        visualCursor = nil
        mode = .normal
        state.beginVimChange()
        state.replace(range, with: body)
        state.endVimChange()
        if !keepUnnamed, !replaced.isEmpty {
            var payload = replaced
            if linewiseSelection, payload.last?.isNewline != true { payload += "\n" }
            registers.record(VimRegister(text: payload, linewise: linewiseSelection), into: nil, deleting: true,
                             multiline: linewiseSelection || payload.contains(where: \.isNewline))
        }
        if linewiseSelection || register.linewise {
            let first = start + (linewiseSelection ? 0 : 1)
            state.setCursor(firstNonblank(state.index(atOffset: min(first, state.text.count)), in: state.text))
        } else {
            let end = start + body.count
            state.setCursor(normalIndex(state.index(atOffset: max(start, end - 1)), in: state.text))
        }
    }

    /// Recomputes `preview` and `promptHint` from the prompt and the buffer
    /// as they are now.
    public func updatePreview(in state: TextEditingState) {
        (preview, promptHint) = makePreview(in: state)
        if prompt.isEmpty, confirm == nil { matchCache = nil }
    }

    private func makePreview(in state: TextEditingState) -> (VimPreview?, PromptHint?) {
        if let confirm {
            let shown = confirm.accepted + [confirm.index]
            return (VimPreview(revision: state.revision, matches: shown.map { confirm.matches[$0] },
                               replacements: shown.map { confirm.replacements[$0] }, current: shown.count - 1),
                    PromptHint("\(confirm.index + 1) of \(confirm.matches.count)"))
        }
        if prompt.hasPrefix("/") || prompt.hasPrefix("?") {
            let query = String(prompt.dropFirst())
            guard !query.isEmpty else { return (nil, nil) }
            switch found(query, ignoreCase: nil, in: state) {
            case .failure(let error): return (nil, PromptHint(error.message, isError: true))
            case .success(let all):
                let matches = all.matches.map(\.range)
                guard !matches.isEmpty else { return (nil, PromptHint("No match", isError: true)) }
                let here = state.offset(of: state.focus)
                let current = prompt.hasPrefix("?")
                    ? matches.lastIndex { $0.lowerBound < here } ?? matches.count - 1
                    : matches.firstIndex { $0.lowerBound > here } ?? 0
                return (VimPreview(revision: state.revision, matches: matches, current: current),
                        PromptHint("\(current + 1)/\(matches.count)"))
            }
        }
        guard prompt.hasPrefix(":") else { return (nil, nil) }
        switch VimExCommand.parse(prompt, previous: registers.replacement) {
        case .write, .incomplete, .quit, .edit, .buffer, .noHighlight, .registers, .window: return (nil, nil)
        case .deleteLines(let range, _, _), .yankLines(let range, _, _), .put(let range?, _, _):
            do {
                _ = try range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                      visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
                return (nil, nil)
            } catch let error as VimRegex.Error {
                return (nil, PromptHint(error.message, isError: true))
            } catch { return (nil, nil) }
        case .put(nil, _, _): return (nil, nil)
        case .sort(let range, _, _, _, _):
            do {
                _ = try range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                      visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
                return (nil, nil)
            } catch let error as VimRegex.Error {
                return (nil, PromptHint(error.message, isError: true))
            } catch { return (nil, nil) }
        case .unknown: return (nil, PromptHint("Unknown command", isError: true))
        case .global(let command):
            if let problem = command.problem { return (nil, PromptHint(problem, isError: true)) }
            if command.pattern.isEmpty, case .none = command.command { return (nil, nil) }
            do {
                switch command.command {
                case .substitute(let inner):
                    if let problem = inner.problem { return (nil, PromptHint(problem, isError: true)) }
                    let (substitution, lines) = try globalSubstitution(command, inner, in: state)
                    let plan = try plan(substitution, everyMatch: substitution.replacement == nil,
                                        in: state, onlyLines: lines)
                    guard !plan.matches.isEmpty else { return (nil, PromptHint("No match", isError: true)) }
                    let n = plan.matches.count
                    let hint = plan.replacements != nil
                        ? (n == 1 ? "1 substitution" : "\(n) substitutions") : (n == 1 ? "1 match" : "\(n) matches")
                    return (VimPreview(revision: state.revision, matches: plan.matches,
                                       replacements: plan.replacements, current: 0), PromptHint(hint))
                case .none, .delete:
                    let lines = try markedLines(command, in: state)
                    guard !lines.isEmpty else { return (nil, PromptHint("No match", isError: true)) }
                    let hint = PromptHint(lines.count == 1 ? "1 line" : "\(lines.count) lines")
                    if case .none = command.command, !command.invert {
                        // Only the pattern so far: its matches, as a search shows them.
                        let marked = Set(lines)
                        let all = try found(command.pattern.isEmpty ? registers.search : command.pattern,
                                            ignoreCase: nil, in: state).get()
                        let matches = zip(all.matches, all.lines).filter { marked.contains($0.1) }.map(\.0.range)
                        return (VimPreview(revision: state.revision, matches: matches, current: 0), hint)
                    }
                    // Whole lines, struck through once `d` is typed.
                    let ranges = lineDeletions(lines, in: state.text)
                    let deleting: Bool
                    if case .delete = command.command { deleting = true } else { deleting = false }
                    return (VimPreview(revision: state.revision, matches: ranges,
                                       replacements: deleting ? ranges.map { _ in "" } : nil, current: 0), hint)
                }
            } catch let error as VimRegex.Error {
                return (nil, PromptHint(error.message, isError: true))
            } catch { return (nil, nil) }
        case .line(let range):
            do {
                _ = try range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state), visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
                return (nil, nil)
            } catch let error as VimRegex.Error {
                return (nil, PromptHint(error.message, isError: true))
            } catch { return (nil, nil) }
        case .substitute(let command):
            if let problem = command.problem { return (nil, PromptHint(problem, isError: true)) }
            if command.pattern.isEmpty, command.replacement == nil { return (nil, nil) }
            do {
                let plan = try plan(command, everyMatch: command.replacement == nil, in: state)
                guard !plan.matches.isEmpty else { return (nil, PromptHint("No match", isError: true)) }
                let here = state.offset(of: state.focus)
                let preview = VimPreview(revision: state.revision, matches: plan.matches, replacements: plan.replacements,
                                         current: plan.matches.firstIndex { $0.lowerBound >= here } ?? 0)
                let n = plan.matches.count
                let hint = plan.replacements != nil
                    ? (n == 1 ? "1 substitution" : "\(n) substitutions") : (n == 1 ? "1 match" : "\(n) matches")
                return (preview, PromptHint(hint))
            } catch let error as VimRegex.Error {
                return (nil, PromptHint(error.message, isError: true))
            } catch { return (nil, nil) }
        }
    }

    private func clearPrompt() {
        prompt = ""
        preview = nil
        promptHint = nil
        matchCache = nil
    }

    public func submit(in state: inout TextEditingState, readOnly: Bool = false) -> VimAction? {
        entryDepth += 1
        defer { entryDepth -= 1 }
        if recordsNow, registers.recording != nil, !prompt.isEmpty { registers.recording!.keys += prompt + "\r" }
        defer { resumeInsertIfDone(&state) }
        let input = prompt
        remember(prompt: input)
        defer { if input.hasPrefix(":"), input.count > 1 { registers.lastCommand = String(input.dropFirst()) } }
        historyWalk = nil
        let jumpFrom = VimMark(offset: state.utf8Offset(of: state.focus), revision: state.revision)
        defer {
            if state.utf8Offset(of: state.focus) != jumpFrom.offset, state.revision == jumpFrom.revision {
                lastJump = jumpFrom
            }
        }
        if input.hasPrefix("/") || input.hasPrefix("?") {
            clearPrompt()
            if input.count > 1 { registers.search = String(input.dropFirst()) }
            registers.searchBackward = input.hasPrefix("?")
            return find(&state, reverse: false)
        }
        guard input.hasPrefix(":") else { clearPrompt(); return nil }
        switch VimExCommand.parse(input, previous: registers.replacement) {
        case .substitute(let command):
            // The buffer moved under the preview (a reload from disk): show
            // the edits Enter would make now, and let the user look first.
            if let preview, preview.revision != state.revision {
                updatePreview(in: state)
                return .notice("The document changed; check the preview and press Enter again")
            }
            clearPrompt()
            return substitute(command, in: &state, readOnly: readOnly)
        case .global(let command):
            if let preview, preview.revision != state.revision {
                updatePreview(in: state)
                return .notice("The document changed; check the preview and press Enter again")
            }
            clearPrompt()
            return global(command, in: &state, readOnly: readOnly)
        case .window(let command):
            clearPrompt()
            return .window(command)
        case .registers(let names):
            clearPrompt()
            let listing = registerListing(names)
            return listing.isEmpty ? .notice("No registers to show") : .registers(listing)
        case .deleteLines(let range, let register, let count):
            clearPrompt()
            guard !readOnly else { return .notice("The document is read-only") }
            return exLines(range, count: count, in: state) { lines in
                deleteLines(Array(lines), register: register, whole: true, in: &state)
            }
        case .yankLines(let range, let register, let count):
            clearPrompt()
            return exLines(range, count: count, in: state) { lines in
                yankLines(lines, register: register, in: state)
            }
        case .put(let range, let above, let register):
            clearPrompt()
            guard !readOnly else { return .notice("The document is read-only") }
            guard let value = value(of: register) else {
                return .notice("Nothing in register " + String(register ?? "\""))
            }
            do {
                let line = try range.map {
                    try $0.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                   visual: visualLines(in: state), mark: { self.markLine($0, in: state) }).upperBound
                } ?? 0
                putLines(value, at: line, above: above, in: &state)
                return nil
            } catch let error as VimRegex.Error {
                return .notice(error.message)
            } catch { return nil }
        case .write:
            clearPrompt()
            return .command("file.save")
        case .line(let range):
            clearPrompt()
            do {
                let lines = try range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                              visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
                // Neovim leaves 'startofline' off: the column stays.
                let column = state.text.distance(from: lineStart(state.focus, in: state.text), to: state.focus)
                let target = vertical(from: state.focus, delta: lines.upperBound - caretLine(in: state),
                                      in: state.text, column: column)
                state.setCursor(normalIndex(target, in: state.text))
                scrollRequest = .centerIfHidden
                return nil
            } catch let error as VimRegex.Error {
                return .notice(error.message)
            } catch { return nil }
        case .quit(let write, let onlyIfModified, let force):
            clearPrompt()
            return .closeTab(write: write, onlyIfModified: onlyIfModified, force: force)
        case .edit(let path, let force):
            clearPrompt()
            return .edit(path: path, force: force)
        case .buffer(let next):
            clearPrompt()
            return .switchTab(next: next)
        case .noHighlight:
            clearPrompt()
            highlightsSearch = false
            return nil
        case .sort(let range, let reverse, let ignoreCase, let numeric, let unique):
            clearPrompt()
            guard !readOnly else { return .notice("The document is read-only") }
            do {
                let lines = try range.resolve(caretLine: caretLine(in: state), lastLine: lastLine(in: state),
                                              visual: visualLines(in: state), mark: { self.markLine($0, in: state) })
                sortLines(lines, reverse: reverse, ignoreCase: ignoreCase, numeric: numeric, unique: unique, state: &state)
                return nil
            } catch let error as VimRegex.Error {
                return .notice(error.message)
            } catch { return nil }
        case .incomplete, .unknown:
            clearPrompt()
            let name = input.dropFirst()
            return name.isEmpty ? nil : .notice("Not an editor command: " + name)
        }
    }

    /// Commits `command` as one undo step, or with `c` starts asking about
    /// each match. The caret ends where Neovim's does: the first non-blank of
    /// the last substituted line; `u` and `Ctrl+r` put it at the start of the
    /// first.
    private func substitute(_ command: VimSubstitution, in state: inout TextEditingState, readOnly: Bool) -> VimAction? {
        var command = command
        if command.replacement == nil {
            // `:s/pattern` with no replacement deletes the matches, as in Vim.
            command.replacement = try? VimReplacement("")
            command.replacementSource = ""
        }
        if let problem = command.problem { return .notice(problem) }
        let pattern = command.pattern.isEmpty ? registers.search : command.pattern
        guard !pattern.isEmpty else { return .notice("No previous search pattern") }
        guard !readOnly else { return .notice("The document is read-only") }
        let plan: Plan
        do {
            plan = try self.plan(command, everyMatch: false, in: state)
        } catch let error as VimRegex.Error {
            return .notice(error.message)
        } catch { return nil }
        registers.search = pattern
        registers.searchBackward = false
        registers.replacement = command.replacementSource ?? ""
        highlightsSearch = true
        guard !plan.matches.isEmpty, let replacements = plan.replacements else {
            return command.quiet ? nil : .notice("Pattern not found: " + pattern)
        }
        if command.confirm {
            confirm = Confirm(matches: plan.matches, replacements: replacements)
            state.setCursor(state.index(atOffset: plan.matches[0].lowerBound))
            scrollRequest = .centerIfHidden
            updatePreview(in: state)
            return nil
        }
        apply(plan.matches, replacements, in: &state)
        return nil
    }

    private func global(_ command: VimGlobal, in state: inout TextEditingState, readOnly: Bool) -> VimAction? {
        if let problem = command.problem { return .notice(problem) }
        let pattern = command.pattern.isEmpty ? registers.search : command.pattern
        guard !pattern.isEmpty else { return .notice("No previous search pattern") }
        do {
            switch command.command {
            case .none:
                let lines = try markedLines(command, in: state)
                registers.search = pattern
                highlightsSearch = true
                if lines.isEmpty { return .notice("Pattern not found: " + pattern) }
                return .notice((lines.count == 1 ? "1 line" : "\(lines.count) lines") + "; add a command, as in :g/…/d")
            case .delete(let register):
                guard !readOnly else { return .notice("The document is read-only") }
                let lines = try markedLines(command, in: state)
                registers.search = pattern
                guard !lines.isEmpty else {
                    return .notice(command.invert ? "Pattern found in every line: " + pattern
                                                  : "Pattern not found: " + pattern)
                }
                deleteLines(lines, register: register, in: &state)
                return nil
            case .substitute(let inner):
                if let problem = inner.problem { return .notice(problem) }
                guard !readOnly else { return .notice("The document is read-only") }
                var (substitution, lines) = try globalSubstitution(command, inner, in: state)
                if substitution.replacement == nil {
                    substitution.replacement = try? VimReplacement("")
                    substitution.replacementSource = ""
                }
                let plan = try self.plan(substitution, everyMatch: false, in: state, onlyLines: lines)
                registers.search = pattern
                registers.replacement = substitution.replacementSource ?? ""
                highlightsSearch = true
                guard !plan.matches.isEmpty, let replacements = plan.replacements else {
                    return substitution.quiet ? nil : .notice("Pattern not found: " + substitution.pattern)
                }
                if substitution.confirm {
                    confirm = Confirm(matches: plan.matches, replacements: replacements)
                    state.setCursor(state.index(atOffset: plan.matches[0].lowerBound))
                    scrollRequest = .centerIfHidden
                    updatePreview(in: state)
                    return nil
                }
                apply(plan.matches, replacements, in: &state)
                return nil
            }
        } catch let error as VimRegex.Error {
            return .notice(error.message)
        } catch { return nil }
    }

    /// One undo step for a substitution. The recorded edit starts at the
    /// first changed line, and the caret ends on the last one's first
    /// non-blank.
    private func apply(_ matches: [Range<Int>], _ replacements: [String], in state: inout TextEditingState) {
        guard let first = matches.first, let lastMatch = matches.last, let lastText = replacements.last else { return }
        let firstLine = lineStart(state.index(atOffset: first.lowerBound), in: state.text)
        let spanStart = state.offset(of: firstLine)
        // Undo returns the caret to where it was before the edit.
        state.setCursor(firstLine)
        var delta = 0
        for (match, text) in zip(matches.dropLast(), replacements) { delta += text.count - match.count }
        state.replaceEach(Array(zip(matches, replacements)).map { ($0.0, $0.1) }, spanStart: spanStart,
                          allowEmpty: true)
        // A replacement that broke the line leaves the caret on its last part.
        var landing = lastMatch.lowerBound + delta
        if let lastBreak = lastText.lastIndex(where: \.isNewline) {
            landing += lastText.distance(from: lastText.startIndex, to: lastBreak) + 1
        }
        state.setCursor(firstNonblank(state.index(atOffset: min(landing, state.text.count)), in: state.text))
    }

    // MARK: Confirming each substitution (`c`)

    private struct Confirm {
        var matches: [Range<Int>]
        var replacements: [String]
        var index = 0
        var accepted: [Int] = []
    }
    private var confirm: Confirm?

    /// `y` replace this one, `n` skip it, `a` this and the rest, `l` this one
    /// and stop, `q` or Escape stop. What was accepted is applied together,
    /// as one undo step, when it ends.
    private func confirmKey(_ key: Character, state: inout TextEditingState) -> VimAction? {
        guard var current = confirm else { return nil }
        switch key {
        case "y", "l":
            current.accepted.append(current.index)
            confirm = current
            if key == "l" { finishConfirm(quit: false, state: &state); return nil }
        case "n":
            break
        case "a":
            current.accepted += Array(current.index..<current.matches.count)
            confirm = current
            finishConfirm(quit: false, state: &state)
            return nil
        case "q":
            finishConfirm(quit: true, state: &state)
            return nil
        default:
            return nil
        }
        current.index += 1
        confirm = current
        if current.index == current.matches.count {
            finishConfirm(quit: false, state: &state)
        } else {
            state.setCursor(state.index(atOffset: current.matches[current.index].lowerBound))
            scrollRequest = .centerIfHidden
            updatePreview(in: state)
        }
        return nil
    }

    /// Applies what was accepted. Quitting leaves the caret on the match that
    /// was being asked about, as Vim does; finishing, on the last line changed.
    private func finishConfirm(quit: Bool, state: inout TextEditingState) {
        guard let done = confirm else { return }
        confirm = nil
        preview = nil
        promptHint = nil
        matchCache = nil
        guard !done.accepted.isEmpty else { return }
        apply(done.accepted.map { done.matches[$0] }, done.accepted.map { done.replacements[$0] }, in: &state)
        if quit, done.index < done.matches.count {
            var at = done.matches[done.index].lowerBound
            for k in done.accepted where k < done.index { at += done.replacements[k].count - done.matches[k].count }
            state.setCursor(state.index(atOffset: at))
        }
    }

    private func find(_ state: inout TextEditingState, reverse: Bool) -> VimAction? {
        let query = registers.search
        guard !query.isEmpty else { return nil }
        let here = state.offset(of: state.focus)
        let matches: [Range<Int>]
        do {
            matches = try VimRegex(query).matches(in: state.text).map(\.range)
        } catch let error as VimRegex.Error {
            return .notice(error.message)
        } catch { return nil }
        let backward = registers.searchBackward != reverse
        let hit = backward
            ? matches.last(where: { $0.lowerBound < here }) ?? matches.last
            : matches.first(where: { $0.lowerBound > here }) ?? matches.first
        highlightsSearch = true
        guard let hit else { return .notice("Pattern not found: " + query) }
        state.setCursor(state.index(atOffset: hit.lowerBound))
        scrollRequest = .centerIfHidden
        return nil
    }

    /// Called only for committed characters outside native Insert mode.
    public func input(_ key: Character, in state: inout TextEditingState, readOnly: Bool = false) -> VimAction? {
        guard mode != .insert else { return nil }
        entryDepth += 1
        defer { entryDepth -= 1 }
        let recorded = recordsNow && registers.recording != nil
        let promptWasOpen = !prompt.isEmpty
        let action = handle(key, in: &state, readOnly: readOnly)
        // A prompt is recorded whole when it is submitted (`submit`), so its
        // opening key and what is typed into it are not recorded here; nor
        // is the `q` that stopped the recording.
        if recorded, registers.recording != nil, !promptWasOpen, prompt.isEmpty {
            registers.recording!.keys.append(key)
        }
        resumeInsertIfDone(&state)
        return action
    }

    /// Whether the call in progress is a key the user pressed, and not one a
    /// macro or another command is playing.
    private var recordsNow: Bool { entryDepth == 1 && macroDepth == 0 }

    /// Escape, as the user presses it. Internal cancels are not keys, and are
    /// not recorded.
    public func escape(in state: inout TextEditingState) {
        entryDepth += 1
        defer { entryDepth -= 1 }
        let inserting = mode == .insert
        let promptWasOpen = !prompt.isEmpty
        cancel(in: &state, clearSearchHighlight: true)
        // Escape while `Ctrl+O` waits goes back to Insert mode, as in Vim.
        resumeInsertIfDone(&state)
        guard recordsNow, registers.recording != nil, !promptWasOpen else { return }
        // What Insert mode typed went to the native editor, not through
        // here: recorded as the text it left, as `.` repeats it.
        registers.recording!.keys += (inserting ? lastInserted : "") + "\u{1B}"
    }

    private func handle(_ key: Character, in state: inout TextEditingState, readOnly: Bool) -> VimAction? {
        // A jump remembers where it left from, for `''`.
        let jumpFrom = mode == .normal && navigation(for: key) == .jump
            ? VimMark(offset: state.utf8Offset(of: state.focus), revision: state.revision) : nil
        defer {
            if let jumpFrom, state.utf8Offset(of: state.focus) != jumpFrom.offset || state.revision != jumpFrom.revision {
                lastJump = jumpFrom
            }
        }
        if confirm != nil { return confirmKey(key, state: &state) }
        if !prompt.isEmpty {
            let at = prompt.index(prompt.startIndex, offsetBy: max(1, min(promptCursor, prompt.count)))
            prompt.insert(key, at: at)
            promptCursor += 1
            historyWalk = nil
            updatePreview(in: state)
            return nil
        }
        if key == ":", prefix.isEmpty, operation == nil, mode != .normal {
            // From Visual mode `:` addresses the selected lines, as `'<,'>`.
            cancel(in: &state)
            prompt = ":'<,'>"
            promptCursor = prompt.count
            updatePreview(in: state)
            return nil
        }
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
            // The project search panel, as Ctrl+Shift+F opens it: a search
            // box with results, rather than a minibuffer.
            case " /": return .command("view.search")
            default: return nil
            }
        }
        if prefix == "\"" {
            prefix = ""
            guard VimRegisters.isRegisterName(key) else { clearCommand(); return nil }
            register = key
            return nil
        }
        if prefix.isEmpty, operation == nil, key == "\"" {
            prefix = "\""
            return nil
        }
        if prefix.isEmpty, let n = key.wholeNumberValue, key.isASCII, n != 0 || digits != 0 {
            digits = min(9999, digits * 10 + n)
            return nil
        }
        let count = min(9999, max(1, digits) * operatorCount)
        if prefix == "\u{17}" {
            // `Ctrl+W` then one key; Ctrl with the key means the same.
            clearCommand()
            let command: VimWindowCommand? = switch key {
            case "w", "\u{17}": .next
            case "W": .previous
            case "h", "\u{08}": .left
            case "j", "\u{0A}": .down
            case "k", "\u{0B}": .up
            case "l", "\u{0C}": .right
            case "s", "S", "\u{13}": .split(columns: false, path: nil)
            case "v", "\u{16}": .split(columns: true, path: nil)
            case "n", "\u{0E}": .new(columns: false)
            case "q", "c", "\u{11}": .close
            case "o", "\u{0F}": .only
            default: nil
            }
            return command.map(VimAction.window)
        }
        if prefix.isEmpty, operation == nil, mode == .normal, key == "\u{17}" {
            prefix = "\u{17}"
            return nil
        }
        if prefix == "q" {
            clearCommand()
            guard macroDepth == 0, key.isASCII, key.isLetter || key.isNumber || key == "\"" else { return nil }
            registers.recording = (key, "")
            return .recording(key)
        }
        if prefix == "@" {
            let count = max(1, digits)
            clearCommand()
            return run(key, count: count, state: &state, readOnly: readOnly)
        }
        if prefix.isEmpty, operation == nil, mode == .normal {
            if key == " " { prefix = " "; return nil }
            if key == "q" {
                if let recording = registers.recording {
                    // Stopping: the `q` itself is not part of the macro.
                    clearCommand()
                    guard macroDepth == 0 else { return nil }
                    registers.recording = nil
                    registers.storeMacro(recording.keys, into: recording.register)
                    return .recording(nil)
                }
                prefix = "q"
                return nil
            }
            if key == "@" { prefix = "@"; return nil }
            if key == ":" || key == "/" || key == "?" {
                prompt = String(key)
                promptCursor = 1
                historyWalk = nil
                clearCommand()
                return nil
            }
            if key == "n" || key == "N" { clearCommand(); return find(&state, reverse: key == "N") }
            if key == "*" || key == "#" { clearCommand(); return searchWord(&state, backward: key == "#", whole: true) }
            // Shorthands, recorded as what they stand for so `.` repeats them.
            if let expansion = ["D": "d$", "C": "c$", "X": "dh", "s": "cl", "S": "cc", "Y": "yy"][key] {
                keys.removeLast()
                var action: VimAction?
                for k in expansion { action = input(k, in: &state, readOnly: readOnly) }
                return action
            }
            if key == "I" || key == "A" || key == "o" || key == "O" {
                guard !readOnly else { clearCommand(); return nil }
                openLine(key, count: count, state: &state)
                return nil
            }
            if key == "P" {
                if !readOnly, let value = value(of: takeRegister()) {
                    paste(value, count, into: &state, before: true)
                    remember()
                }
                clearCommand()
                return nil
            }
            if key == "~" {
                if !readOnly { toggleCase(count: count, state: &state) }
                clearCommand()
                return nil
            }
            if key == "\u{01}" || key == "\u{18}" {
                if !readOnly { increment(by: key == "\u{01}" ? count : -count, state: &state) }
                clearCommand()
                return nil
            }
            if key == "J" {
                if !readOnly { join(max(2, count), state: &state) }
                clearCommand()
                return nil
            }
            if key == "r" { prefix = "r"; return nil }
            if key == "." {
                let replacementCount = digits
                clearCommand()
                guard !readOnly, let change = registers.lastChange else { return nil }
                var commands = Self.nextNumberedRegister(change.keys)
                if replacementCount > 0 {
                    commands = Self.replacingCount(in: commands, with: replacementCount)
                }
                // `"1p..` walks back through the deletes: the next `.` is `"3p`.
                registers.lastChange = (commands, change.insertion)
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
                if !readOnly, let value = value(of: takeRegister()) {
                    paste(value, count, into: &state, before: false)
                    remember()
                }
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
        if prefix == "r" {
            if !readOnly { replaceCharacters(with: key, count: count, state: &state) }
            clearCommand()
            return nil
        }
        if mode == .block, prefix.isEmpty, key == "I" || key == "A" {
            if !readOnly { insertInBlock(append: key == "A", state: &state) }
            return nil
        }
        if prefix.isEmpty, operation == nil, mode == .visual || mode == .lines, key == "p" || key == "P" {
            if readOnly {
                cancel(in: &state)
            } else {
                replaceSelection(keepUnnamed: key == "P", count: count, state: &state)
            }
            clearCommand()
            return nil
        }
        if prefix.isEmpty, operation == nil, mode != .normal, mode != .block, "uU~".contains(key) {
            // Visual `u`, `U`, `~`: the selection's case.
            operate(key, range: state.selectedRange, linewise: mode == .lines, state: &state, readOnly: readOnly)
            return nil
        }
        if prefix.isEmpty, operation == nil, "dcy<>".contains(key) || (mode != .normal && key == "x") {
            if mode == .block, key == "<" || key == ">" {
                // A block shifts the lines it spans.
                let range = lines(state.selectedRange.lowerBound, state.selectedRange.upperBound, in: state.text)
                operate(key, range: range, linewise: true, state: &state, readOnly: readOnly)
            } else if mode == .block {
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
        if prefix.isEmpty, "fFtT".contains(key) { prefix = String(key); return nil }
        if prefix.isEmpty, operation == nil, mode == .normal, key == "m" { prefix = "m"; return nil }
        if prefix == "m" {
            clearCommand()
            guard let key = Self.markName(key) else { return nil }
            let mark = VimMark(offset: state.utf8Offset(of: state.focus), revision: state.revision)
            if fileMark != nil { return .setMark(key, mark) }
            marks[key] = mark
            return nil
        }
        if prefix.isEmpty, key == "'" || key == "`" { prefix = String(key); return nil }
        if prefix == "'" || prefix == "`", let name = Self.markName(key), macroMarks[name] == nil,
           case .otherDocument? = fileMark?(name) {
            let linewise = prefix == "'"
            let canJump = operation == nil && mode == .normal
            clearCommand()
            return canJump ? .jumpToMark(name, linewise: linewise) : .notice("Mark is in another document")
        }
        if prefix.isEmpty, key == "z", operation == nil, mode == .normal { prefix = "z"; return nil }
        if prefix == "z" {
            // `zz` `zt` `zb` keep the column; `z.` `z-` go to the first
            // non-blank. A count first goes to that line.
            let placement: Scroll? = ["z": .center, ".": .center, "t": .top, "b": .bottom, "-": .bottom][key]
            if let placement {
                if digits > 0 {
                    let column = state.text.distance(from: lineStart(state.focus, in: state.text), to: state.focus)
                    let target = vertical(from: state.text.startIndex, delta: digits - 1, in: state.text, column: column)
                    state.setCursor(normalIndex(target, in: state.text))
                }
                if key == "." || key == "-" { state.setCursor(firstNonblank(state.focus, in: state.text)) }
                scrollRequest = placement
            }
            clearCommand()
            return nil
        }
        if prefix.isEmpty, key == "g" { prefix = "g"; return nil }
        if prefix == "g", "uU~".contains(key) {
            if mode != .normal {
                operate(key, range: state.selectedRange, linewise: mode == .lines, state: &state, readOnly: readOnly)
                return nil
            }
            if let op = operation, op == key {
                // `gugu`, `gUgU`, `g~g~`: as `guu`.
                prefix = ""
                let last = vertical(from: state.focus, delta: count - 1, in: state.text, column: 0)
                operate(op, range: lines(state.focus, last, in: state.text), linewise: true, state: &state,
                        readOnly: readOnly, whole: true)
                return nil
            }
            if operation == nil {
                prefix = ""
                operation = key
                operatorCount = max(1, digits)
                digits = 0
                return nil
            }
        }
        if prefix == "g", key == "*" || key == "#", operation == nil, mode == .normal {
            clearCommand()
            return searchWord(&state, backward: key == "#", whole: false)
        }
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
                operate(op, range: lines(here, last, in: state.text), linewise: true, state: &state, readOnly: readOnly,
                        whole: true)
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
            let linewise = ["j","k","gg","G","_","H","M","L"].contains(motion) || (motion == "%" && digits > 0)
                || (motion.count == 2 && motion.first == "'")
            var end = max(here, dest)
            let inclusive = ["e","$","E","ge","gE","%"].contains(motion) || findForward == true
            if motion == "{" || motion == "}", dest != here {
                // Vim's exclusive-linewise rule: ending at a line's start, from
                // at or before the first non-blank, takes whole lines.
                let low = min(here, dest), high = max(here, dest)
                var lead = lineStart(low, in: state.text)
                while lead < low, state.text[lead] == " " || state.text[lead] == "\t" { state.text.formIndex(after: &lead) }
                if high > low, high == state.text.endIndex || high == lineStart(high, in: state.text), low <= lead {
                    let lastLine = state.text.index(before: high)
                    operate(op, range: lines(low, lastLine, in: state.text), linewise: true, state: &state, readOnly: readOnly)
                    return nil
                }
            }
            if inclusive, end < state.text.endIndex, !state.text[end].isNewline {
                end = state.text.index(after: end)
            }
            let range = linewise ? lines(here, dest, in: state.text) : min(here, dest)..<end
            operate(op, range: range, linewise: linewise, state: &state, readOnly: readOnly)
        } else {
            let caret = normalIndex(dest, in: state.text)
            if mode == .normal { state.setCursor(caret) }
            else { visualCursor = caret; selectVisual(&state) }
            if prefix == "'" || prefix == "`" { scrollRequest = .centerIfHidden }
            clearCommand()
        }
        return nil
    }

    public func redo(in state: inout TextEditingState, readOnly: Bool) {
        entryDepth += 1
        defer { entryDepth -= 1 }
        // Its count was recorded already, as the digits were typed.
        if recordsNow, registers.recording != nil { registers.recording!.keys += "\u{12}" }
        defer { resumeInsertIfDone(&state) }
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
        registers.record(VimRegister(text: pieces.joined(separator: "\n"), linewise: false,
                                     blockWidth: block.columns.count),
                         into: takeRegister(), deleting: op != "y", multiline: pieces.count > 1)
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

    private func pasteBlock(_ register: VimRegister, count: Int, before: Bool = false, state: inout TextEditingState) {
        var row = lineStart(state.focus, in: state.text)
        let column = Block.width(state.text[row..<(before ? state.focus : advance(state.focus, by: 1, in: state.text))],
                                 tabWidth: tabWidth)
        var first = 0
        state.beginVimChange()
        for (index, part) in register.text.split(separator: "\n", omittingEmptySubsequences: false).enumerated() {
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
        // `'<` and `'>` outlive the selection, however it ends.
        lastVisual = (state.utf8Offset(of: min(a, b)), state.utf8Offset(of: max(a, b)))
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
                         state: inout TextEditingState, readOnly: Bool, object: Bool = false, whole: Bool = false) {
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
        if op == ">" || op == "<" {
            shift(range, right: op == ">", from: wasVisual ? range.lowerBound : state.focus, state: &state)
            remember()
            return
        }
        if "uU~".contains(op) {
            changeCase(op, range: range, linewise: linewise, whole: whole || wasVisual, state: &state)
            remember()
            return
        }
        let column = state.text.distance(from: lineStart(state.focus, in: state.text), to: state.focus)
        // An empty object (`f()`, `""`) still takes the cursor inside it.
        if object, range.isEmpty { state.setCursor(range.lowerBound) }
        guard !range.isEmpty || op == "c" || linewise else { return }
        var payload = String(state.text[range])
        if linewise, payload.last?.isNewline != true { payload.append("\n") }
        // Vim fills `1` for these motions even within a line (`:help quote1`).
        let viMotion = keys.last.map { "%(){}nN".contains($0) } ?? false
        registers.record(VimRegister(text: payload, linewise: linewise), into: takeRegister(), deleting: op != "y",
                         multiline: linewise || viMotion || payload.contains(where: \.isNewline))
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
            // Whole lines gone: the column stays, as with Neovim's 'nostartofline'.
            if linewise {
                state.setCursor(normalIndex(vertical(from: state.focus, delta: 0, in: state.text, column: column),
                                            in: state.text))
            }
            normalize(&state)
            remember()
        }
    }

    private func paste(_ register: VimRegister, _ count: Int, into state: inout TextEditingState, before: Bool) {
        if register.blockWidth != nil {
            pasteBlock(register, count: count, before: before, state: &state)
            return
        }
        var text = String(repeating: register.text, count: count)
        var at = state.focus
        var appendAtEOF = false
        if before {
            // `P`: at the caret, or above the line for whole lines.
            if register.linewise { at = lineStart(at, in: state.text) }
        } else if register.linewise {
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
        if register.linewise {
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

    /// `I`, `A`, `o` and `O`: Insert mode at the line's first non-blank, its
    /// end, or on a new line below or above with the line's indent (Neovim's
    /// default autoindent).
    private func openLine(_ key: Character, count: Int, state: inout TextEditingState) {
        let text = state.text
        let start = lineStart(state.focus, in: text), end = lineEnd(state.focus, in: text)
        insertCount = count
        switch key {
        case "I":
            var i = start
            while i < end, text[i] == " " || text[i] == "\t" { text.formIndex(after: &i) }
            state.setCursor(i)
            startInsert(&state)
        case "A":
            state.setCursor(end)
            startInsert(&state)
        default:
            let indent = String(text[start..<end].prefix { $0 == " " || $0 == "\t" })
            let below = key == "o"
            state.setCursor(below ? end : start)
            startInsert(&state)
            let at = state.utf8Offset(of: state.focus)
            state.insert(below ? "\n" + indent : indent + "\n")
            let caret = below ? at + 1 + indent.utf8.count : at + indent.utf8.count
            state.setCursor(state.index(atUTF8Offset: caret))
            insertStart = caret
            openedIndent = indent
        }
    }

    /// `r`: `count` characters from the cursor become `with`, or nothing
    /// changes when the line has fewer.
    private func replaceCharacters(with char: Character, count: Int, state: inout TextEditingState) {
        let text = state.text
        let start = state.focus
        var end = start
        for _ in 0..<count {
            guard end < text.endIndex, !text[end].isNewline else { return }
            text.formIndex(after: &end)
        }
        state.beginVimChange()
        state.replace(start..<end, with: String(repeating: String(char), count: count))
        state.endVimChange()
        state.setCursor(state.text.index(before: state.focus))
        remember()
    }

    /// `J`: `lines` lines into one, each joined line's indent replaced by one
    /// space — none after a line ending in a blank, before `)`, or onto an
    /// empty line. The cursor ends where the last join was made.
    private func join(_ lines: Int, state: inout TextEditingState) {
        guard lineEnd(state.focus, in: state.text) < state.text.endIndex else { return }
        state.beginVimChange()
        var joinPoint = state.utf8Offset(of: state.focus)
        for _ in 1..<lines {
            let text = state.text
            let end = lineEnd(state.focus, in: text)
            guard end < text.endIndex else { break }
            var next = text.index(after: end)
            while next < text.endIndex, text[next] == " " || text[next] == "\t" { text.formIndex(after: &next) }
            let start = lineStart(end, in: text)
            let last = end > start ? text[text.index(before: end)] : nil
            let space = start < end && next < text.endIndex && !text[next].isNewline && text[next] != ")"
                && last != " " && last != "\t"
            joinPoint = state.utf8Offset(of: end)
            state.replace(end..<next, with: space ? " " : "")
        }
        state.endVimChange()
        state.setCursor(state.index(atUTF8Offset: joinPoint))
        normalize(&state)
        remember()
    }

    /// `f`/`F`/`t`/`T` on the cursor's line. `;` and `,` repeat a `t` past
    /// a target right beside the cursor rather than stopping on it.
    private func findInLine(_ kind: Character, _ char: Character, from at: String.Index, count: Int,
                            repeating: Bool, in text: String) -> String.Index? {
        let forward = kind == "f" || kind == "t"
        let till = kind == "t" || kind == "T"
        let start = lineStart(at, in: text), end = lineEnd(at, in: text)
        var i = at
        var found: String.Index?
        var remaining = count
        var skip = repeating && till
        if forward {
            while i < end {
                text.formIndex(after: &i)
                guard i < end else { break }
                if text[i] == char {
                    if skip, text.index(after: at) == i { skip = false; continue }
                    remaining -= 1
                    if remaining == 0 { found = i; break }
                }
            }
        } else {
            while i > start {
                text.formIndex(before: &i)
                if text[i] == char {
                    if skip, text.index(before: at) == i { skip = false; continue }
                    remaining -= 1
                    if remaining == 0 { found = i; break }
                }
            }
        }
        guard let found else { return nil }
        findForward = forward
        if !till { return found }
        return forward ? text.index(before: found) : text.index(after: found)
    }

    /// `*`, `#`, `g*` and `g#`: the keyword under the cursor, or the next one
    /// on its line, searched for from its start.
    private func searchWord(_ state: inout TextEditingState, backward: Bool, whole: Bool) -> VimAction? {
        let text = state.text
        let end = lineEnd(state.focus, in: text)
        var i = state.focus
        while i < end, !TextEditingState.isWordCharacter(text[i]) { text.formIndex(after: &i) }
        guard i < end else { return .notice("No string under cursor") }
        var start = i
        while start > text.startIndex {
            let p = text.index(before: start)
            guard TextEditingState.isWordCharacter(text[p]) else { break }
            start = p
        }
        var stop = i
        while stop < end, TextEditingState.isWordCharacter(text[stop]) { text.formIndex(after: &stop) }
        let word = String(text[start..<stop])
        registers.search = whole ? "\\<" + word + "\\>" : word
        registers.searchBackward = backward
        state.setCursor(start)
        return find(&state, reverse: false)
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
        case "p":
            return paragraphObject(at: at, around: around, count: count, in: text)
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
            let target = vertical(from: i, delta: motion == "j" ? count : -count, in: text, column: column)
            // Vim's `j` on the last line (`k` on the first) fails, and so
            // does an operator waiting on it.
            return lineStart(target, in: text) == lineStart(i, in: text) ? nil : target
        }
        // Neovim leaves 'startofline' off: line jumps keep the column.
        let keptColumn = text.distance(from: lineStart(i, in: text), to: i)
        preferredColumn = nil
        findForward = nil
        if motion.count == 2, let kind = motion.first, "fFtT".contains(kind) {
            registers.find = (kind, motion.last!)
            return findInLine(kind, motion.last!, from: i, count: count, repeating: false, in: text)
        }
        if motion == ";" || motion == "," {
            guard let last = registers.find else { return nil }
            let swapped: [Character: Character] = ["f": "F", "F": "f", "t": "T", "T": "t"]
            let kind = motion == ";" ? last.kind : swapped[last.kind]!
            return findInLine(kind, last.char, from: i, count: count, repeating: true, in: text)
        }
        if let target = moreDestinations(motion, from: i, count: count, numbered: numbered, column: keptColumn,
                                         in: text) {
            return target
        }
        if motion.count == 2, let kind = motion.first, kind == "'" || kind == "`", let name = motion.last {
            guard let offset = markOffset(name, in: state) else { return nil }
            return markIndex(at: offset, linewise: kind == "'", in: state)
        }
        if motion == "gj" || motion == "gk" {
            // With no editor to say how lines wrap, screen rows are lines.
            guard let rows = screenRows else {
                return destination(motion == "gj" ? "j" : "k", from: at, count: count, numbered: numbered, state: state)
            }
            guard let target = rows(state.offset(of: i), motion == "gj" ? count : -count) else { return nil }
            return normalIndex(state.index(atOffset: target), in: text)
        }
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
            // Vim's curswant at MAXCOL: `j` and `k` after `$` keep to the end
            // of each line, and Insert mode's `Ctrl+O $` returns past it.
            if mode != .block { preferredColumn = Self.endOfLine }
            return normalIndex(lineEnd(i, in: text), in: text)
        case "gg", "G":
            let last = TextLines.lineNumbers(of: [Int.max], in: text)[0]
            let line = motion == "G" && !numbered ? last : min(last, count - 1)
            return normalIndex(vertical(from: text.startIndex, delta: line, in: text, column: keptColumn), in: text)
        case "w", "b", "e", "W", "B", "E":
            // `W B E` take a WORD: any run of non-blanks.
            let big = motion == "W" || motion == "B" || motion == "E"
            func kind(_ c: Character) -> Int { big ? (c.isWhitespace ? 0 : 1) : self.kind(c) }
            func runEnd(_ at: String.Index, in text: String) -> String.Index {
                guard at < text.endIndex else { return at }
                let group = kind(text[at])
                var i = text.index(after: at)
                while i < text.endIndex, !text[i].isNewline, kind(text[i]) == group { text.formIndex(after: &i) }
                return i
            }
            let motion = motion.lowercased()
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

// MARK: - Motions, operators and objects added with the everyday keys

extension VimEditing {
    /// `ge` `gE` `^` `_` `%` `{` `}` `H` `M` `L`. Nil for any other motion,
    /// and for those it cannot make here (no bracket on the line).
    fileprivate func moreDestinations(_ motion: String, from at: String.Index, count: Int, numbered: Bool,
                                      column: Int, in text: String) -> String.Index? {
        switch motion {
        case "ge", "gE":
            let big = motion == "gE"
            func group(_ c: Character) -> Int { big ? (c.isWhitespace ? 0 : 1) : kind(c) }
            var i = at
            for _ in 0..<count {
                // To the start of the word under the cursor, one back, then
                // over blanks to the end of the word before. An empty line
                // stops it, being a word of its own.
                var j = i
                if j < text.endIndex, !text[j].isWhitespace {
                    let g = group(text[j])
                    while j > text.startIndex {
                        let p = text.index(before: j)
                        guard !text[p].isNewline, group(text[p]) == g else { break }
                        j = p
                    }
                }
                guard j > text.startIndex else { return i == at ? nil : i }
                j = text.index(before: j)
                while j > text.startIndex, text[j].isWhitespace {
                    if text[j].isNewline, text[text.index(before: j)].isNewline { break }
                    j = text.index(before: j)
                }
                i = j
            }
            return i
        case "^":
            return firstNonblank(at, in: text)
        case "_":
            return firstNonblank(vertical(from: at, delta: count - 1, in: text, column: 0), in: text)
        case "%":
            if numbered {
                // `50%`: that far down the buffer.
                let total = TextLines.lineNumbers(of: [Int.max], in: text)[0] + 1
                let line = min(total, (count * total + 99) / 100)
                return firstNonblank(vertical(from: text.startIndex, delta: line - 1, in: text, column: 0), in: text)
            }
            return matchingBracket(from: at, in: text)
        case "{", "}":
            let forward = motion == "}"
            func empty(_ p: String.Index) -> Bool { p == text.endIndex || text[p].isNewline }
            func step(_ p: String.Index) -> String.Index? {
                if forward {
                    let e = lineEnd(p, in: text)
                    return e == text.endIndex ? nil : text.index(after: e)
                }
                return p == text.startIndex ? nil : lineStart(text.index(before: p), in: text)
            }
            // Over empty lines, then over the paragraph, to the empty line
            // beyond it — or the buffer's end.
            var p = lineStart(at, in: text)
            for _ in 0..<count {
                while empty(p) {
                    guard let q = step(p) else { return forward ? text.endIndex : text.startIndex }
                    p = q
                }
                while !empty(p) {
                    guard let q = step(p) else { return forward ? text.endIndex : text.startIndex }
                    p = q
                }
            }
            return p
        case "H", "M", "L":
            guard let visible = visibleLines else { return nil }
            let line: Int
            switch motion {
            case "H": line = min(visible.upperBound, visible.lowerBound + count - 1)
            case "L": line = max(visible.lowerBound, visible.upperBound - (count - 1))
            default: line = (visible.lowerBound + visible.upperBound) / 2
            }
            return normalIndex(vertical(from: text.startIndex, delta: line, in: text, column: column), in: text)
        default:
            return nil
        }
    }

    /// `%`: the bracket at or after the cursor on its line, and the one that
    /// pairs with it, across lines.
    fileprivate func matchingBracket(from at: String.Index, in text: String) -> String.Index? {
        let pairs: [Character: (Character, Bool)] = ["(": (")", true), "[": ("]", true), "{": ("}", true),
                                                     ")": ("(", false), "]": ("[", false), "}": ("{", false)]
        var i = at
        let end = lineEnd(at, in: text)
        while i < end, pairs[text[i]] == nil { text.formIndex(after: &i) }
        guard i < end, let (other, forward) = pairs[text[i]] else { return nil }
        let this = text[i]
        var depth = 0
        var j = i
        while true {
            if text[j] == this { depth += 1 } else if text[j] == other {
                depth -= 1
                if depth == 0 { return j }
            }
            if forward {
                text.formIndex(after: &j)
                if j == text.endIndex { return nil }
            } else {
                if j == text.startIndex { return nil }
                text.formIndex(before: &j)
            }
        }
    }

    /// The screen column a Normal-mode cursor shows at: on a tab, its last
    /// cell, which is where Vim keeps it.
    fileprivate func screenColumn(_ at: String.Index, in text: String) -> Int {
        let before = Block.width(text[lineStart(at, in: text)..<at], tabWidth: tabWidth)
        if at < text.endIndex, text[at] == "\t" { return before + tabWidth - before % tabWidth - 1 }
        return before
    }

    /// `>` and `<`: each line in `range` one `shiftWidth` in or out, its
    /// indent rewritten as spaces (or tabs and spaces without `expandTab`).
    /// Empty lines are left alone. The cursor goes to the first line, at the
    /// screen column it was at (Neovim leaves 'startofline' off).
    fileprivate func shift(_ range: Range<String.Index>, right: Bool, from cursor: String.Index,
                           state: inout TextEditingState) {
        let text = state.text
        let column = screenColumn(cursor, in: text)
        let first = lineStart(range.lowerBound, in: text)
        var last = range.upperBound > range.lowerBound ? text.index(before: range.upperBound) : range.lowerBound
        if last > first, last < text.endIndex, text[last].isNewline { last = text.index(before: last) }
        let end = lineEnd(last, in: text)
        let shifted = text[first..<end].split(separator: "\n", omittingEmptySubsequences: false).map { line -> String in
            guard !line.isEmpty else { return "" }
            let blanks = line.prefix { $0 == " " || $0 == "\t" }
            let width = Block.width(blanks, tabWidth: tabWidth)
            let target = right ? width + shiftWidth : max(0, width - shiftWidth)
            let indent = expandTab ? String(repeating: " ", count: target)
                : String(repeating: "\t", count: target / tabWidth) + String(repeating: " ", count: target % tabWidth)
            return indent + line.dropFirst(blanks.count)
        }
        let firstOffset = state.utf8Offset(of: first)
        state.beginVimChange()
        state.replace(first..<end, with: shifted.joined(separator: "\n"))
        state.endVimChange()
        let line = state.index(atUTF8Offset: firstOffset)
        let landing = Block.boundary(column, from: line, in: state.text, tabWidth: tabWidth).index
        state.setCursor(normalIndex(landing, in: state.text))
    }

    /// `gu`, `gU`, `g~` and Visual `u`, `U`, `~`. The cursor goes to the start
    /// of what changed; for the doubled forms (`guu`) that is the line's
    /// start, and a linewise motion keeps the cursor's column on the first line.
    fileprivate func changeCase(_ op: Character, range: Range<String.Index>, linewise: Bool, whole: Bool,
                                state: inout TextEditingState) {
        guard !range.isEmpty else { return }
        let text = state.text
        let column = text.distance(from: lineStart(state.focus, in: text), to: state.focus)
        let start = state.utf8Offset(of: range.lowerBound)
        var out = ""
        for c in text[range] {
            switch op {
            case "u": out += c.lowercased()
            case "U": out += c.uppercased()
            default: out += c.isUppercase ? c.lowercased() : c.uppercased()
            }
        }
        state.beginVimChange()
        state.replace(range, with: out)
        state.endVimChange()
        var landing = state.index(atUTF8Offset: start)
        if linewise, !whole { landing = vertical(from: landing, delta: 0, in: state.text, column: column) }
        state.setCursor(normalIndex(landing, in: state.text))
    }

    /// `~` in Normal mode: `count` characters' case, the cursor after them.
    fileprivate func toggleCase(count: Int, state: inout TextEditingState) {
        let end = advance(state.focus, by: count, in: state.text)
        guard end > state.focus else { return }
        let start = state.utf8Offset(of: state.focus)
        var out = ""
        for c in state.text[state.focus..<end] { out += c.isUppercase ? c.lowercased() : c.uppercased() }
        state.beginVimChange()
        state.replace(state.focus..<end, with: out)
        state.endVimChange()
        state.setCursor(normalIndex(state.index(atUTF8Offset: start + out.utf8.count), in: state.text))
        remember()
    }

    /// `Ctrl+A` and `Ctrl+X`: the first number on the line that the cursor is
    /// in or before, changed by `delta` — decimal, signed by a `-` touching
    /// it, or `0x` hex, which keeps its width and its letters' case. Leading
    /// zeros keep the width too. The cursor ends on the last digit.
    fileprivate func increment(by delta: Int, state: inout TextEditingState) {
        let text = state.text
        let start = lineStart(state.focus, in: text), end = lineEnd(state.focus, in: text)
        let chars = Array(text[start..<end])
        let cursor = text.distance(from: start, to: state.focus)
        func digit(_ c: Character) -> Bool { c.isASCII && c.isNumber }
        var found: (lo: Int, hi: Int, hex: Bool)?
        var p = 0
        while p < chars.count, found == nil {
            if chars[p] == "0", p + 2 < chars.count, chars[p + 1] == "x" || chars[p + 1] == "X", chars[p + 2].isHexDigit {
                var e = p + 2
                while e < chars.count, chars[e].isHexDigit { e += 1 }
                if e > cursor { found = (p + 2, e, true) }
                p = e
            } else if digit(chars[p]) {
                var e = p
                while e < chars.count, digit(chars[e]) { e += 1 }
                if e > cursor { found = (p, e, false) }
                p = e
            } else {
                p += 1
            }
        }
        guard let (lo, hi, hex) = found else { return }
        let digits = String(chars[lo..<hi])
        var from = lo
        var replacement: String
        if hex {
            guard let value = UInt64(digits, radix: 16) else { return }
            replacement = String(UInt64(bitPattern: Int64(bitPattern: value) &+ Int64(delta)), radix: 16)
            if digits.contains(where: \.isUppercase) { replacement = replacement.uppercased() }
        } else {
            guard let magnitude = Int(digits) else { return }
            let negative = lo > 0 && chars[lo - 1] == "-"
            if negative { from = lo - 1 }
            let value = (negative ? -magnitude : magnitude) &+ delta
            replacement = String(value.magnitude)
            if digits.count > 1, digits.first == "0", replacement.count < digits.count {
                replacement = String(repeating: "0", count: digits.count - replacement.count) + replacement
            }
            if value < 0 { replacement = "-" + replacement }
        }
        if hex, replacement.count < digits.count {
            replacement = String(repeating: "0", count: digits.count - replacement.count) + replacement
        }
        state.beginVimChange()
        state.replace(text.index(start, offsetBy: from)..<text.index(start, offsetBy: hi), with: replacement)
        state.endVimChange()
        state.setCursor(state.text.index(before: state.focus))
        remember()
    }

    /// `ip` and `ap`: a run of lines that are all blank or all not — `count`
    /// runs for `ip`. `ap` takes each paragraph with the blank lines after it,
    /// or the ones before the last when none follow. Always whole lines.
    fileprivate func paragraphObject(at: String.Index, around: Bool, count: Int,
                                     in text: String) -> (range: Range<String.Index>, linewise: Bool)? {
        func blank(_ p: String.Index) -> Bool {
            text[p..<lineEnd(p, in: text)].allSatisfy { $0 == " " || $0 == "\t" }
        }
        func next(_ p: String.Index) -> String.Index? {
            let e = lineEnd(p, in: text)
            return e == text.endIndex ? nil : text.index(after: e)
        }
        func previous(_ p: String.Index) -> String.Index? {
            p == text.startIndex ? nil : lineStart(text.index(before: p), in: text)
        }
        func runEnd(_ p: String.Index) -> String.Index {
            let kind = blank(p)
            var q = p
            while let n = next(q), blank(n) == kind { q = n }
            return q
        }
        var first = lineStart(at, in: text)
        let startsBlank = blank(first)
        while let p = previous(first), blank(p) == startsBlank { first = p }
        var last = runEnd(first)
        var runs = 1
        let wanted = around ? count * 2 : count
        while runs < wanted, let n = next(last) {
            last = runEnd(n)
            runs += 1
        }
        if around, runs < wanted, !startsBlank, let p = previous(first), blank(p) {
            first = p
            while let q = previous(first), blank(q) { first = q }
        }
        let endLine = lineEnd(last, in: text)
        return (first..<(endLine == text.endIndex ? endLine : text.index(after: endLine)), true)
    }
}


// MARK: - Marks, the search highlight and :sort

extension VimEditing {
    /// Places the caret after the host switches to the marked buffer.
    public func land(on mark: VimMark, linewise: Bool, in state: inout TextEditingState) {
        state.setCursor(markIndex(at: mark.rebased(in: state).offset, linewise: linewise, in: state))
    }

    private func markIndex(at offset: Int, linewise: Bool, in state: TextEditingState) -> String.Index {
        let at = state.index(atUTF8Offset: offset)
        return linewise ? firstNonblank(at, in: state.text) : normalIndex(at, in: state.text)
    }

    /// `a`–`z`, `'` or `` ` `` (before the last jump), `<` and `>` (the last
    /// Visual selection's ends). Nil when it is not set.
    fileprivate func markOffset(_ name: Character, in state: TextEditingState) -> Int? {
        switch name {
        case "'", "`":
            guard let jump = lastJump else { return nil }
            return jump.rebased(in: state).offset
        case "<", ">":
            guard let (a, b) = lastVisual else { return nil }
            return name == "<" ? a : b
        default:
            guard let name = Self.markName(name) else { return nil }
            if let mark = macroMarks[name] { return mark.rebased(in: state).offset }
            if let fileMark {
                guard case .here(let mark)? = fileMark(name) else { return nil }
                return mark.rebased(in: state).offset
            }
            guard let mark = marks[name] else { return nil }
            let current = mark.rebased(in: state)
            marks[name] = current
            return current.offset
        }
    }

    /// The mark a typed name sets or jumps to: `a`–`z`, and `0`–`9` as Doom
    /// Emacs (evil) allows — Vim keeps those for its own history, which this
    /// editor does not have. Every mark is window-wide already, which is
    /// what Vim's capitals add, so `A` is `a`. Nil for anything else.
    static func markName(_ key: Character) -> Character? {
        guard key.isASCII else { return nil }
        if key.isLowercase || key.isNumber { return key }
        if key.isUppercase { return Character(key.lowercased()) }
        return nil
    }

    /// A mark's line, for ranges such as `:'a,'bs`.
    fileprivate func markLine(_ name: Character, in state: TextEditingState) -> Int? {
        guard let offset = markOffset(name, in: state) else { return nil }
        let index = state.index(atUTF8Offset: min(offset, state.text.utf8.count))
        return TextLines.lineNumbers(of: [state.offset(of: index)], in: state.text)[0]
    }

    /// The last search's matches in `lines` (character offsets, whole logical
    /// lines), while it is highlighted: after a search until `:noh`. Only what
    /// is on screen is searched, so a long buffer costs nothing per keystroke.
    public func searchHighlight(in state: TextEditingState, lines: Range<Int>) -> VimPreview? {
        guard highlightsSearch, prompt.isEmpty, confirm == nil, !registers.search.isEmpty else { return nil }
        if let cache = highlightCache, cache.revision == state.revision, cache.pattern == registers.search,
           cache.lines == lines {
            return cache.preview
        }
        var preview: VimPreview?
        if let regex = try? VimRegex(registers.search) {
            let lower = state.index(atOffset: lines.lowerBound)
            let upper = state.text.index(lower, offsetBy: lines.count, limitedBy: state.text.endIndex) ?? state.text.endIndex
            if let found = try? regex.matches(in: String(state.text[lower..<upper])), !found.isEmpty {
                let matches = found.map { ($0.range.lowerBound + lines.lowerBound)..<($0.range.upperBound + lines.lowerBound) }
                let caret = state.offset(of: state.focus)
                preview = VimPreview(revision: state.revision, matches: matches,
                                     current: matches.firstIndex { $0.contains(caret) || $0.lowerBound == caret })
            }
        }
        highlightCache = (state.revision, registers.search, lines, preview)
        return preview
    }

    /// `:sort`: the lines in `range` in order — by their text, ignoring case
    /// with `i`, by the first number in each with `n` (lines without one
    /// first), reversed with `!`, duplicates dropped with `u`. One undo step;
    /// the cursor goes to the first line.
    fileprivate func sortLines(_ range: ClosedRange<Int>, reverse: Bool, ignoreCase: Bool, numeric: Bool,
                               unique: Bool, state: inout TextEditingState) {
        let text = state.text
        let first = vertical(from: text.startIndex, delta: range.lowerBound, in: text, column: 0)
        let lastStart = vertical(from: text.startIndex, delta: range.upperBound, in: text, column: 0)
        let end = lineEnd(lastStart, in: text)
        var lines = text[first..<end].split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        func number(_ line: String) -> Int? {
            var digits = ""
            var sign = ""
            for c in line {
                if c.isASCII, c.isNumber { digits.append(c) } else if !digits.isEmpty { break } else { sign = c == "-" ? "-" : "" }
            }
            return digits.isEmpty ? nil : Int(sign + digits)
        }
        func key(_ line: String) -> String { ignoreCase ? line.lowercased() : line }
        if numeric {
            lines = lines.enumerated().sorted { a, b in
                switch (number(a.element), number(b.element)) {
                case let (x?, y?): return x != y ? x < y : a.offset < b.offset
                case (nil, _?): return true
                case (_?, nil): return false
                default: return a.offset < b.offset
                }
            }.map(\.element)
        } else {
            lines = lines.enumerated().sorted { a, b in
                let (x, y) = (key(a.element), key(b.element))
                return x != y ? x < y : a.offset < b.offset
            }.map(\.element)
        }
        if reverse { lines.reverse() }
        if unique {
            var kept: [String] = []
            for line in lines where kept.last.map({ numeric ? number($0) != number(line) : key($0) != key(line) }) ?? true {
                kept.append(line)
            }
            lines = kept
        }
        let firstOffset = state.utf8Offset(of: first)
        state.beginVimChange()
        state.replace(first..<end, with: lines.joined(separator: "\n"))
        state.endVimChange()
        state.setCursor(state.index(atUTF8Offset: firstOffset))
    }
}
