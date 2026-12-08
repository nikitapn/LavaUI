// What the language server answers, worked out from a file and the files
// it reaches: its imports, the build config every file implicitly imports,
// and the BUILD.gn files its labels name. Reading is handed in, so the
// model reads through the editor's host and `./check.sh` from disk.

public struct GNContext: Sendable {
    /// The folder holding `.gn`; what `//` means.
    public var sourceRoot: String
    /// A file's text, or nil when there is none.
    public var read: @Sendable (String) async -> String?

    public init(sourceRoot: String, read: @escaping @Sendable (String) async -> String?) {
        self.sourceRoot = sourceRoot
        self.read = read
    }

    /// Walks up from `directory` to the first folder with a `.gn` file, no
    /// higher than `limit`; `limit` itself when none has one.
    public static func sourceRoot(from directory: String, limit: String,
                                  read: @Sendable (String) async -> String?) async -> String {
        var dir = normalizePath(directory)
        while true {
            if await read(dir + "/.gn") != nil { return dir }
            if dir == limit || dir == "/" || !dir.hasPrefix(limit) { return limit }
            dir = parentDirectory(of: dir)
        }
    }
}

/// One file reached from another.
public struct GNFile: Sendable {
    public var path: String
    public var text: String
    public var index: GNIndex
}

/// A place in a file, for go-to-definition.
public struct GNLocation: Equatable, Sendable {
    public var path: String
    public var bytes: Range<Int>
}

public enum GNSemanticKind: Int, CaseIterable, Sendable {
    case function = 0
    case parameter = 1

    /// Names the editor's `semanticStyle` knows.
    public static let legend = ["function", "parameter"]
}

public struct GNSemanticToken: Equatable, Sendable {
    public var bytes: Range<Int>
    public var kind: GNSemanticKind
}

/// Words the lexer already colours and a call to which is not a template's.
let builtinCalls: Set<String> = Set(gnDocs.filter { $0.value.kind == .function || $0.value.kind == .target }.keys)

/// `$name` and `${…}` in strings, `template("name")`'s name, and calls of
/// anything that is not a built-in — which in GN is a template.
public func semanticTokens(_ index: GNIndex) -> [GNSemanticToken] {
    var tokens: [GNSemanticToken] = index.expansions.map { GNSemanticToken(bytes: $0.bytes, kind: .parameter) }
    for call in index.calls {
        if call.function == "template", let name = call.firstArgument, name.bytes.count > 2 {
            tokens.append(GNSemanticToken(bytes: (name.bytes.lowerBound + 1)..<(name.bytes.upperBound - 1), kind: .function))
        } else if !builtinCalls.contains(call.function) {
            tokens.append(GNSemanticToken(bytes: call.functionBytes, kind: .function))
        }
    }
    return tokens.sorted { $0.bytes.lowerBound < $1.bytes.lowerBound }
}

/// The identifier at `offset`, or the variable a `$name` there reads.
func word(at offset: Int, in index: GNIndex, text: [UInt8]) -> (name: String, bytes: Range<Int>)? {
    if let expansion = index.expansions.first(where: { $0.bytes.contains(offset) || $0.bytes.upperBound == offset }) {
        return (expansion.name, expansion.nameBytes)
    }
    guard let token = index.token(at: offset), token.kind == .identifier else { return nil }
    return (String(decoding: text[token.bytes], as: UTF8.self), token.bytes)
}

public struct GNAnalysis: Sendable {
    public let path: String
    public let text: String
    public let index: GNIndex
    public let context: GNContext

    public init(path: String, text: String, context: GNContext) {
        self.path = path
        self.text = text
        self.index = scanGN(text)
        self.context = context
    }

    var folder: String { parentDirectory(of: path) }

    /// The files this one imports, and theirs, with the build config first
    /// since every file sees what it defines. At most `limit`.
    public func reachableFiles(limit: Int = 64) async -> [GNFile] {
        var queue: [(String, String)] = []   // (GN path, folder it is relative to)
        if let dotGN = await context.read(context.sourceRoot + "/.gn"), let config = buildConfigPath(inDotGN: dotGN) {
            queue.append((config, context.sourceRoot))
        }
        queue += index.imports.compactMap { $0.value }.map { ($0, folder) }
        var seen: Set<String> = [path]
        var files: [GNFile] = []
        while !queue.isEmpty, files.count < limit {
            let (name, base) = queue.removeFirst()
            let resolved = resolveGNPath(name, sourceRoot: context.sourceRoot, currentDirectory: base)
            guard seen.insert(resolved).inserted, let text = await context.read(resolved) else { continue }
            let file = GNFile(path: resolved, text: text, index: scanGN(text))
            files.append(file)
            queue += file.index.imports.compactMap { $0.value }.map { ($0, parentDirectory(of: resolved)) }
        }
        return files
    }

    // MARK: Definition

    public func definition(at offset: Int) async -> [GNLocation] {
        if let string = index.strings.first(where: { $0.bytes.contains(offset) }), let value = string.value {
            return await definition(ofString: value, at: offset)
        }
        guard let (name, _) = word(at: offset, in: index, text: Array(text.utf8)) else { return [] }
        let isCall = index.calls.contains { $0.functionBytes.contains(offset) || $0.functionBytes.upperBound == offset }
        if !isCall, let local = index.definition(of: name) {
            return [GNLocation(path: path, bytes: local.nameBytes)]
        }
        for file in await reachableFiles() {
            if isCall, let template = file.index.templates.first(where: { $0.firstArgument?.value == name }),
               let argument = template.firstArgument {
                return [GNLocation(path: file.path, bytes: argument.bytes)]
            }
            if !isCall, let assignment = file.index.definition(of: name) {
                return [GNLocation(path: file.path, bytes: assignment.nameBytes)]
            }
        }
        if isCall, let template = index.templates.first(where: { $0.firstArgument?.value == name }),
           let argument = template.firstArgument {
            return [GNLocation(path: path, bytes: argument.bytes)]
        }
        return []
    }

    /// An imported file, a label, or a source file named by a string.
    func definition(ofString value: String, at offset: Int) async -> [GNLocation] {
        let isImport = index.imports.contains { $0.bytes.contains(offset) }
        if !isImport, let label = parseLabel(value, sourceRoot: context.sourceRoot, currentDirectory: folder) {
            let buildFile = label.buildFile
            let source = buildFile == path ? text : await context.read(buildFile)
            if let source {
                let target = scanGN(source).declaration(named: label.name)?.firstArgument?.bytes ?? 0..<0
                return [GNLocation(path: buildFile, bytes: target)]
            }
        }
        let file = resolveGNPath(value, sourceRoot: context.sourceRoot, currentDirectory: folder)
        if value.contains("."), await context.read(file) != nil {
            return [GNLocation(path: file, bytes: 0..<0)]
        }
        return []
    }

    // MARK: Hover

    public func hover(at offset: Int) async -> (markdown: String, bytes: Range<Int>)? {
        if let string = index.strings.first(where: { $0.bytes.contains(offset) }),
           !index.expansions.contains(where: { $0.bytes.contains(offset) }) {
            return await hover(ofString: string)
        }
        guard let (name, bytes) = word(at: offset, in: index, text: Array(text.utf8)) else { return nil }
        let isCall = index.calls.contains { $0.functionBytes == bytes }
        if isCall, let doc = gnDoc(for: name), doc.kind == .function || doc.kind == .target {
            return (gnDocMarkdown(doc), bytes)
        }
        if isCall {
            for file in await reachableFiles() {
                if let template = file.index.templates.first(where: { $0.firstArgument?.value == name }),
                   let argument = template.firstArgument {
                    let comment = gnComment(above: argument.bytes.lowerBound, in: Array(file.text.utf8))
                    return ("```gn\ntemplate(\"\(name)\")\n```\n*template* in `\(display(file.path))`"
                            + (comment.isEmpty ? "" : "\n\n" + comment), bytes)
                }
            }
            return nil
        }
        if let local = index.definition(of: name) {
            return (describe(local, in: path), bytes)
        }
        if let doc = gnDoc(for: name), doc.kind == .variable || doc.kind == .targetVariable {
            return (gnDocMarkdown(doc), bytes)
        }
        for file in await reachableFiles() {
            if let assignment = file.index.definition(of: name) {
                return (describe(assignment, in: file.path), bytes)
            }
        }
        return nil
    }

    func describe(_ assignment: GNAssignment, in file: String) -> String {
        let what = assignment.inDeclareArgs ? "build argument" : "variable"
        var markdown = "```gn\n\(assignment.name) = \(assignment.valuePreview)\n```\n*\(what)*"
        if file != path { markdown += " in `\(display(file))`" }
        if !assignment.comment.isEmpty { markdown += "\n\n" + assignment.comment }
        return markdown
    }

    func hover(ofString string: GNString) async -> (markdown: String, bytes: Range<Int>)? {
        guard let value = string.value,
              !index.imports.contains(where: { $0.bytes == string.bytes }),
              let label = parseLabel(value, sourceRoot: context.sourceRoot, currentDirectory: folder) else { return nil }
        let source = label.buildFile == path ? text : await context.read(label.buildFile)
        guard let source else {
            return ("`\(display(label.buildFile))` does not exist.", string.bytes)
        }
        guard let declaration = scanGN(source).declaration(named: label.name) else {
            return ("`\(display(label.buildFile))` declares no `\(label.name)`.", string.bytes)
        }
        return ("```gn\n\(declaration.function)(\"\(label.name)\")\n```\nin `\(display(label.buildFile))`", string.bytes)
    }

    /// A path as GN writes it, from the source root.
    func display(_ file: String) -> String {
        file.hasPrefix(context.sourceRoot + "/") ? "//" + file.dropFirst(context.sourceRoot.count + 1) : file
    }

    // MARK: Completion

    public struct Completion: Equatable, Sendable {
        public enum Kind: Sendable { case function, template, variable, argument }
        public var label: String
        public var kind: Kind
        public var detail: String
    }

    /// Everything a word here could be: built-ins, templates, and the
    /// variables this file and its imports define.
    public func completions() async -> [Completion] {
        var items: [String: Completion] = [:]
        for (name, doc) in gnDocs {
            let kind: Completion.Kind = doc.kind == .function || doc.kind == .target ? .function : .variable
            items[name] = Completion(label: name, kind: kind, detail: doc.summary)
        }
        let files = await reachableFiles()
        for file in files + [GNFile(path: path, text: text, index: index)] {
            for template in file.index.templates {
                guard let name = template.firstArgument?.value else { continue }
                items[name] = Completion(label: name, kind: .template, detail: "template in \(display(file.path))")
            }
            for assignment in file.index.assignments where assignment.defines && items[assignment.name] == nil
                && (file.path == path || assignment.depth == 0 || assignment.inDeclareArgs) {
                items[assignment.name] = Completion(
                    label: assignment.name, kind: assignment.inDeclareArgs ? .argument : .variable,
                    detail: assignment.inDeclareArgs ? "build argument = \(assignment.valuePreview)" : assignment.valuePreview)
            }
        }
        return items.values.sorted { $0.label < $1.label }
    }

    // MARK: Problems

    public struct Problem: Equatable, Sendable {
        public var bytes: Range<Int>
        public var message: String
        public var isWarning: Bool
    }

    /// What the scanner found malformed, and imports of files that are not
    /// there.
    public func problems() async -> [Problem] {
        var problems = index.problems.map { Problem(bytes: $0.bytes, message: $0.message, isWarning: false) }
        for string in index.imports {
            guard let value = string.value else { continue }
            let file = resolveGNPath(value, sourceRoot: context.sourceRoot, currentDirectory: folder)
            if await context.read(file) == nil {
                problems.append(Problem(bytes: string.bytes, message: "\(display(file)) does not exist.", isWarning: true))
            }
        }
        return problems
    }
}
