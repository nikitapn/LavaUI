import LavaModelGuest

// Every kind a model can serve, one or two commands each: edits to the
// document (sort-lines), a notice (word-count), opening a file
// (open-readme), problems (mark-todos), selection edits (format-json,
// compact-json) and line actions (todo-lens). No Foundation.

@_cdecl("lava_start")
func start() {
    ModelHost.start {
        await EditorCommands.serve { invocation in
            switch invocation {
            case .command("sort-lines", let context): return sortLines(context)
            case .command("word-count", let context): return wordCount(context)
            case .command("open-readme", let context): return await openReadme(context)
            case .command("mark-todos", let context): return markTodos(context)
            case .selectionEdit(let id, let selection) where id.hasSuffix("-json"):
                return formatJSON(selection, pretty: id == "format-json")
            case .discoverActions("todo-lens", let document): return discoverTodos(document)
            case .runAction("todo-lens", let document, let action): return describeTodo(document, action)
            case .sectionChildren("todos", let parent, _): return await todoSection(parent: parent)
            case .sectionChildren("branches", _, _): return await branchSection()
            case .sectionAction("branches", let branch, let action, _): return await branchAction(branch, action)
            case .decorations("todo-marks", _): return await todoDecorations()
            default: return InvocationResult(error: "\(invocation.commandID) is not something this model does.")
            }
        }
    }
}

/// The lines the selection touches, or the caret's line, sorted as one
/// undo step.
func sortLines(_ context: CommandContext) -> InvocationResult {
    guard context.hasDocument else { return InvocationResult(message: "No document to sort.") }
    let range = context.selectedLines
    let block = String(decoding: Array(context.text.utf8)[range], as: UTF8.self)
    let endsWithNewline = block.hasSuffix("\n")
    var lines = block.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
    if endsWithNewline { lines.removeLast() }
    guard lines.count > 1 else { return InvocationResult(message: "Select two or more lines to sort.") }
    let sorted = lines.sorted().joined(separator: "\n") + (endsWithNewline ? "\n" : "")
    return InvocationResult(edits: [TextEdit(start: range.lowerBound, end: range.upperBound, text: sorted)])
}

func wordCount(_ context: CommandContext) -> InvocationResult {
    guard context.hasDocument else { return InvocationResult(message: "No document to count.") }
    let text = context.selectedText ?? context.text
    let words = text.split(whereSeparator: { $0.isWhitespace || $0.isNewline }).count
    let scope = context.selectedText == nil ? "Document" : "Selection"
    return InvocationResult(message: "\(scope): \(words) words, \(text.count) characters")
}

/// Looks for a README in the workspace through `HostFiles` — on the host,
/// for a remote folder — and asks the editor to open it.
func openReadme(_ context: CommandContext) async -> InvocationResult {
    let names = (try? await HostFiles.list(".")) ?? []
    guard let name = ["README.md", "README", "readme.md", "README.txt"].first(where: names.contains) else {
        return InvocationResult(message: "No README in the open folder.")
    }
    return ModelEditor.openFile(name, line: 1) ? InvocationResult() : InvocationResult(error: "Could not open \(name).")
}

/// Every TODO and FIXME in the document as a problem. Running it again
/// replaces what it found before.
func markTodos(_ context: CommandContext) -> InvocationResult {
    guard context.hasDocument, !context.path.isEmpty else { return InvocationResult(message: "Save the file first.") }
    let found = todos(in: context.text).map { todo in
        Diagnostic(startLine: todo.line, startColumn: todo.column, endLine: todo.line,
                   endColumn: todo.column + todo.marker.utf8.count,
                   severity: todo.marker == "FIXME" ? .warning : .information, message: todo.message)
    }
    return InvocationResult(diagnostics: [FileDiagnostics(path: context.path, diagnostics: found)],
                            message: found.isEmpty ? "No TODOs." : "\(found.count) marked.")
}

/// A hint above each TODO or FIXME line ("TODO 1 of 3"), and a play button.
func discoverTodos(_ document: ActionDocument) -> InvocationResult {
    let found = todos(in: document.text)
    let actions = found.enumerated().map { index, todo in
        LineAction(line: todo.line, id: "\(todo.line)", gutterPlay: true,
                   hint: "\(todo.marker) \(index + 1) of \(found.count)")
    }
    return InvocationResult(lineActions: actions)
}

func describeTodo(_ document: ActionDocument, _ action: String) -> InvocationResult {
    guard let line = Int(action), let todo = todos(in: document.text).first(where: { $0.line == line }) else {
        return InvocationResult(message: "That TODO is gone.")
    }
    return InvocationResult(message: "Line \(line + 1): \(todo.message)")
}

struct Todo {
    var line: Int
    var column: Int
    var marker: String
    var message: String
}

func todos(in text: String) -> [Todo] {
    var found: [Todo] = []
    for (number, line) in text.split(separator: "\n", omittingEmptySubsequences: false).enumerated() {
        let bytes = Array(line.utf8)
        for marker in ["FIXME", "TODO"] {
            let needle = Array(marker.utf8)
            guard let at = (0...max(0, bytes.count - needle.count)).first(where: {
                $0 + needle.count <= bytes.count && Array(bytes[$0..<($0 + needle.count)]) == needle
            }) else { continue }
            let note = String(decoding: bytes[(at + needle.count)...], as: UTF8.self)
                .drop { $0 == ":" || $0 == " " }
            found.append(Todo(line: number, column: at, marker: marker,
                              message: note.isEmpty ? marker : "\(marker): \(note)"))
            break
        }
    }
    return found
}

/// Replaces the selection with its JSON, indented or on one line, keys
/// sorted.
func formatJSON(_ selection: SelectionSnapshot, pretty: Bool) -> InvocationResult {
    guard let value = JSONValue.parse(Array(selection.text.utf8)) else {
        return InvocationResult(error: "The selection is not JSON.")
    }
    var out = ""
    write(value, into: &out, pretty: pretty, indent: 0)
    return InvocationResult(edits: [TextEdit(start: selection.start, end: selection.end, text: out)])
}

func write(_ value: JSONValue, into out: inout String, pretty: Bool, indent: Int) {
    func newline(_ depth: Int) {
        guard pretty else { return }
        out += "\n" + String(repeating: "  ", count: depth)
    }
    switch value {
    case .null: out += "null"
    case .bool(let flag): out += flag ? "true" : "false"
    case .number(let number):
        if number == number.rounded(), abs(number) < 9_007_199_254_740_992 {
            out += String(Int64(number))
        } else {
            out += "\(number)"
        }
    case .string(let text): quote(text, into: &out)
    case .array(let items):
        guard !items.isEmpty else { out += "[]"; return }
        out += "["
        for (index, item) in items.enumerated() {
            if index > 0 { out += "," }
            newline(indent + 1)
            write(item, into: &out, pretty: pretty, indent: indent + 1)
        }
        newline(indent)
        out += "]"
    case .object(let members):
        guard !members.isEmpty else { out += "{}"; return }
        out += "{"
        for (index, key) in members.keys.sorted().enumerated() {
            if index > 0 { out += "," }
            newline(indent + 1)
            quote(key, into: &out)
            out += pretty ? ": " : ":"
            write(members[key]!, into: &out, pretty: pretty, indent: indent + 1)
        }
        newline(indent)
        out += "}"
    }
}

func quote(_ text: String, into out: inout String) {
    out += "\""
    for scalar in text.unicodeScalars {
        switch scalar {
        case "\"": out += "\\\""
        case "\\": out += "\\\\"
        case "\n": out += "\\n"
        case "\r": out += "\\r"
        case "\t": out += "\\t"
        case _ where scalar.value < 0x20:
            let hex = String(scalar.value, radix: 16)
            out += "\\u" + String(repeating: "0", count: 4 - hex.count) + hex
        default: out.unicodeScalars.append(scalar)
        }
    }
    out += "\""
}
