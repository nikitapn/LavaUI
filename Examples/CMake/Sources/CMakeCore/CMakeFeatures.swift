// What the language server answers, worked out from a CMake file and the
// files it reaches. CMake's scoping decides where to look:
// `add_subdirectory` runs a folder in a child scope that starts with the
// parent's variables as they were at the call; `include` runs a file in
// this scope; functions, macros and targets are global; cache entries
// (`option`, `set(… CACHE …)`) are seen everywhere. Reading is handed in,
// so the model reads through the editor's host and `./check.sh` from disk.

/// `a/./b/../c` → `a/c`, keeping a leading `/`.
public func normalizePath(_ path: String) -> String {
    var parts: [Substring] = []
    for part in path.split(separator: "/", omittingEmptySubsequences: true) {
        if part == "." { continue }
        if part == "..", let last = parts.last, last != ".." {
            parts.removeLast()
            continue
        }
        parts.append(part)
    }
    return (path.hasPrefix("/") ? "/" : "") + parts.joined(separator: "/")
}

public func parentDirectory(of path: String) -> String {
    guard let slash = path.lastIndex(of: "/") else { return "." }
    return slash == path.startIndex ? "/" : String(path[..<slash])
}

func replacing(_ text: String, _ target: String, with replacement: String) -> String {
    guard !target.isEmpty else { return text }
    var result = ""
    var rest = Substring(text)
    while let range = rest.firstRange(of: target) {
        result += rest[..<range.lowerBound] + replacement
        rest = rest[range.upperBound...]
    }
    return result + rest
}

public struct CMakeContext: Sendable {
    /// The folder of the CMakeLists.txt that calls `project()` at the top.
    public var projectRoot: String
    public var read: @Sendable (String) async -> String?

    public init(projectRoot: String, read: @escaping @Sendable (String) async -> String?) {
        self.projectRoot = projectRoot
        self.read = read
    }

    /// The highest folder above `directory` whose CMakeLists.txt calls
    /// `project()`, no higher than `limit`; `directory` when none does. The
    /// folders between need no CMakeLists.txt of their own:
    /// `add_subdirectory(src/app)` skips them.
    public static func projectRoot(from directory: String, limit: String,
                                   read: @Sendable (String) async -> String?) async -> String {
        var dir = normalizePath(directory)
        var found = dir
        while true {
            if let text = await read(dir + "/CMakeLists.txt"), text.lowercased().contains("project(") { found = dir }
            if dir == limit || dir == "/" || !dir.hasPrefix(limit) { break }
            dir = parentDirectory(of: dir)
        }
        return found
    }
}

public struct CMakeLocation: Equatable, Sendable {
    public var path: String
    public var bytes: Range<Int>
}

public enum CMakeSemanticKind: Int, CaseIterable, Sendable {
    case variable = 0
    case generatorExpression = 1
    case function = 2
    case target = 3
    case comment = 4

    /// Names the editor's `semanticStyle` knows.
    public static let legend = ["parameter", "property", "function", "type", "comment"]
}

public struct CMakeSemanticToken: Equatable, Sendable {
    public var bytes: Range<Int>
    public var kind: CMakeSemanticKind
}

/// `${…}` and `$<…>`, user commands, targets and bracket comments. Each
/// byte gets the kind painted on it last — references over the generator
/// expressions they sit in — and tokens are the runs, cut at newlines,
/// since a token may not span lines.
public func semanticTokens(_ index: CMakeIndex, text: String) -> [CMakeSemanticToken] {
    let bytes = Array(text.utf8)
    var paint = [Int8](repeating: -1, count: bytes.count)
    func add(_ range: Range<Int>, _ kind: CMakeSemanticKind) {
        for k in range where k < paint.count { paint[k] = Int8(kind.rawValue) }
    }
    for range in index.comments where bytes[range].contains(10) { add(range, .comment) }
    for range in index.generatorExpressions { add(range, .generatorExpression) }
    let targets = Set(index.targets.map(\.name))
    for command in index.commands where !["set", "option", "list", "message"].contains(command.name) {
        for argument in command.arguments where argument.kind == .unquoted {
            if let value = argument.value, targets.contains(value) { add(argument.bytes, .target) }
        }
    }
    for command in index.commands where cmakeCommands[command.name] == nil { add(command.nameBytes, .function) }
    for function in index.functions { add(function.nameBytes, .function) }
    for reference in index.references { add(reference.bytes, .variable) }

    var tokens: [CMakeSemanticToken] = []
    var k = 0
    while k < paint.count {
        guard paint[k] >= 0, bytes[k] != 10 else { k += 1; continue }
        let kind = paint[k]
        let start = k
        while k < paint.count, paint[k] == kind, bytes[k] != 10 { k += 1 }
        tokens.append(CMakeSemanticToken(bytes: start..<k, kind: CMakeSemanticKind(rawValue: Int(kind))!))
    }
    return tokens
}

/// A file read and scanned.
public struct CMakeFile: Sendable {
    public var path: String
    public var text: String
    public var index: CMakeIndex
}

public struct CMakeAnalysis: Sendable {
    public let path: String
    public let text: String
    public let index: CMakeIndex
    public let context: CMakeContext

    public init(path: String, text: String, context: CMakeContext) {
        self.path = path
        self.text = text
        self.index = scanCMake(text)
        self.context = context
    }

    var folder: String { parentDirectory(of: path) }
    var isListsFile: Bool { path.hasSuffix("/CMakeLists.txt") || path == "CMakeLists.txt" }

    func file(_ path: String) async -> CMakeFile? {
        if path == self.path { return CMakeFile(path: path, text: text, index: index) }
        guard let text = await context.read(path) else { return nil }
        return CMakeFile(path: path, text: text, index: scanCMake(text))
    }

    // MARK: Paths

    /// An argument naming a path, with the folder variables CMake would
    /// put in; nil when it still reads another variable.
    func resolve(_ raw: String, in folder: String) -> String? {
        var path = raw
        for name in ["CMAKE_CURRENT_SOURCE_DIR", "CMAKE_CURRENT_LIST_DIR"] {
            path = replacing(path, "${\(name)}", with: folder)
        }
        for name in ["CMAKE_SOURCE_DIR", "PROJECT_SOURCE_DIR", "\(projectName ?? "\u{0}")_SOURCE_DIR"] {
            path = replacing(path, "${\(name)}", with: context.projectRoot)
        }
        guard !path.contains("$"), !path.isEmpty else { return nil }
        return normalizePath(path.hasPrefix("/") ? path : folder + "/" + path)
    }

    var projectName: String? {
        index.commands("project").first?.arguments.first?.value
    }

    /// The folders `include(<module>)` looks in: `CMAKE_MODULE_PATH` as this
    /// file and its parents append to it, then the usual `cmake/`.
    func modulePaths(_ files: [CMakeFile]) -> [String] {
        var paths: [String] = []
        for file in files {
            for command in file.index.commands where command.name == "set" || command.name == "list" {
                let arguments = command.arguments.map(\.raw)
                let values: ArraySlice<String>
                if command.name == "set", arguments.first == "CMAKE_MODULE_PATH" {
                    values = arguments.dropFirst()
                } else if command.name == "list", arguments.count > 2, arguments[1] == "CMAKE_MODULE_PATH",
                          ["APPEND", "PREPEND", "INSERT"].contains(arguments[0]) {
                    values = arguments.dropFirst(2)
                } else {
                    continue
                }
                for value in values {
                    for part in value.split(separator: ";") {
                        if let path = resolve(String(part), in: parentDirectory(of: file.path)) { paths.append(path) }
                    }
                }
            }
        }
        return paths + [folder + "/cmake", context.projectRoot + "/cmake"]
    }

    /// The file an `include()` argument runs, if there is one.
    func includeTarget(_ raw: String, from file: CMakeFile, modulePaths: [String]) async -> String? {
        let base = parentDirectory(of: file.path)
        if raw.contains("/") || raw.hasSuffix(".cmake") {
            guard let path = resolve(raw, in: base) else { return nil }
            return await context.read(path) != nil ? path : nil
        }
        for folder in modulePaths {
            let path = folder + "/" + raw + ".cmake"
            if await context.read(path) != nil { return path }
        }
        return nil
    }

    /// The folder an `add_subdirectory()` argument runs.
    func subdirectory(_ command: CMakeCommand, in file: CMakeFile) -> String? {
        guard command.name == "add_subdirectory", let raw = command.arguments.first?.raw else { return nil }
        return resolve(raw, in: parentDirectory(of: file.path))
    }

    /// Every file of the project: the top CMakeLists.txt and what it runs,
    /// through `add_subdirectory` and `include`, at most `limit`; this one
    /// always.
    public func projectFiles(limit: Int = 64) async -> [CMakeFile] {
        var files: [CMakeFile] = []
        var queue = [context.projectRoot + "/CMakeLists.txt"]
        var seen: Set<String> = []
        while !queue.isEmpty, files.count < limit {
            let next = queue.removeFirst()
            guard seen.insert(next).inserted, let file = await file(next) else { continue }
            files.append(file)
            let paths = modulePaths(files)
            for command in file.index.commands {
                if let folder = subdirectory(command, in: file) {
                    queue.append(folder + "/CMakeLists.txt")
                } else if command.name == "include", let raw = command.arguments.first?.raw,
                          let target = await includeTarget(raw, from: file, modulePaths: paths) {
                    queue.append(target)
                }
            }
        }
        if !seen.contains(path) { files.append(CMakeFile(path: path, text: text, index: index)) }
        return files
    }

    // MARK: Variables

    /// The scope above this file: the CMakeLists.txt whose
    /// `add_subdirectory` runs this folder, and where it calls it.
    func parentScope(of folder: String) async -> (CMakeFile, Int)? {
        var ancestor = folder
        while ancestor != context.projectRoot, ancestor.hasPrefix(context.projectRoot) {
            ancestor = parentDirectory(of: ancestor)
            guard let file = await file(ancestor + "/CMakeLists.txt") else { continue }
            if let call = file.index.commands.first(where: { subdirectory($0, in: file) == folder }) {
                return (file, call.nameBytes.lowerBound)
            }
        }
        return nil
    }

    /// The last value `name` gets in `file` before `limit`, counting the
    /// files it includes before then.
    func lastVariable(_ name: String, in file: CMakeFile, before limit: Int, budget: inout Int)
        async -> (at: Int, location: CMakeLocation, variable: CMakeVariable)? {
        guard budget > 0 else { return nil }
        budget -= 1
        var best: (at: Int, location: CMakeLocation, variable: CMakeVariable)?
        if let own = file.index.variable(name, before: limit), own.nameBytes.lowerBound < limit {
            best = (own.nameBytes.lowerBound, CMakeLocation(path: file.path, bytes: own.nameBytes), own)
        }
        let paths = modulePaths([file])
        for command in file.index.commands("include").reversed() {
            let at = command.nameBytes.lowerBound
            guard limit > at, at > (best?.at ?? -1), let raw = command.arguments.first?.raw,
                  let target = await includeTarget(raw, from: file, modulePaths: paths),
                  let included = await self.file(target),
                  let found = await lastVariable(name, in: included, before: .max, budget: &budget) else { continue }
            best = (at, found.location, found.variable)
            break
        }
        return best
    }

    /// Where `name` got the value it has at `offset`: this file and what it
    /// included so far, then each enclosing scope up to its
    /// `add_subdirectory` call, then any cache entry of the project.
    public func variable(_ name: String, before offset: Int) async -> (CMakeLocation, CMakeVariable)? {
        var budget = 48
        var current = CMakeFile(path: path, text: text, index: index)
        var limit = offset
        var scopeFolder = folder
        for _ in 0..<16 {
            if let found = await lastVariable(name, in: current, before: limit, budget: &budget) {
                return (found.location, found.variable)
            }
            guard isListsFile || current.path != path, let (parent, call) = await parentScope(of: scopeFolder) else { break }
            current = parent
            limit = call
            scopeFolder = parentDirectory(of: parent.path)
        }
        for file in await projectFiles() {
            if let cached = file.index.variables.first(where: { $0.name == name && $0.cached }) {
                return (CMakeLocation(path: file.path, bytes: cached.nameBytes), cached)
            }
        }
        return nil
    }

    func function(_ name: String) async -> (CMakeLocation, CMakeFunction)? {
        if let own = index.function(name) { return (CMakeLocation(path: path, bytes: own.nameBytes), own) }
        for file in await projectFiles() {
            if let found = file.index.function(name) { return (CMakeLocation(path: file.path, bytes: found.nameBytes), found) }
        }
        return nil
    }

    func target(_ name: String) async -> (CMakeLocation, CMakeTarget)? {
        if let own = index.target(name) { return (CMakeLocation(path: path, bytes: own.nameBytes), own) }
        for file in await projectFiles() {
            if let found = file.index.target(name) { return (CMakeLocation(path: file.path, bytes: found.nameBytes), found) }
        }
        return nil
    }

    // MARK: Definition

    public func definition(at offset: Int) async -> [CMakeLocation] {
        if let reference = index.references.first(where: { $0.bytes.contains(offset) }) {
            return await variable(reference.name, before: reference.bytes.lowerBound).map { [$0.0] } ?? []
        }
        if let command = index.commands.first(where: { $0.nameBytes.contains(offset) || $0.nameBytes.upperBound == offset }) {
            return await function(command.name).map { [$0.0] } ?? []
        }
        guard let (command, argument) = index.argument(at: offset) else { return [] }
        let me = CMakeFile(path: path, text: text, index: index)
        if command.name == "add_subdirectory", argument == command.arguments.first, let folder = subdirectory(command, in: me) {
            let target = folder + "/CMakeLists.txt"
            return await context.read(target) != nil ? [CMakeLocation(path: target, bytes: 0..<0)] : []
        }
        if command.name == "include", argument == command.arguments.first,
           let target = await includeTarget(argument.raw, from: me, modulePaths: modulePaths(await scopeFiles())) {
            return [CMakeLocation(path: target, bytes: 0..<0)]
        }
        guard let value = argument.value else { return [] }
        if let (location, _) = await target(value) { return [location] }
        if ["if", "elseif", "while", "unset"].contains(command.name) || isVariableArgument(command, argument),
           let (location, _) = await variable(value, before: argument.bytes.lowerBound) {
            return [location]
        }
        if value.contains("."), let file = resolve(value, in: folder), await context.read(file) != nil {
            return [CMakeLocation(path: file, bytes: 0..<0)]
        }
        return []
    }

    /// `set(X …)`'s and `list(APPEND X …)`'s name: one being written,
    /// whose definition is where it had a value before.
    func isVariableArgument(_ command: CMakeCommand, _ argument: CMakeArgument) -> Bool {
        switch command.name {
        case "set", "option", "unset": return argument == command.arguments.first
        case "list": return command.arguments.count > 1 && argument == command.arguments[1]
        default: return false
        }
    }

    /// This file and its enclosing scopes, for `CMAKE_MODULE_PATH`.
    func scopeFiles() async -> [CMakeFile] {
        var files = [CMakeFile(path: path, text: text, index: index)]
        var scopeFolder = folder
        for _ in 0..<16 {
            guard let (parent, _) = await parentScope(of: scopeFolder) else { break }
            files.insert(parent, at: 0)
            scopeFolder = parentDirectory(of: parent.path)
        }
        return files
    }

    // MARK: Hover

    public func hover(at offset: Int) async -> (markdown: String, bytes: Range<Int>)? {
        if let reference = index.references.first(where: { $0.nameBytes.contains(offset) || $0.nameBytes.upperBound == offset })
            ?? index.references.first(where: { $0.bytes.contains(offset) }) {
            return (await describeVariable(reference.name, before: reference.bytes.lowerBound) ?? "`\(reference.name)` is not set here.",
                    reference.bytes)
        }
        if let command = index.commands.first(where: { $0.nameBytes.contains(offset) || $0.nameBytes.upperBound == offset }) {
            if let doc = cmakeCommands[command.name] { return (cmakeDocMarkdown(doc), command.nameBytes) }
            if let (location, function) = await function(command.name) {
                var markdown = "```cmake\n\(function.isMacro ? "macro" : "function")(\(([function.name] + function.parameters).joined(separator: " ")))\n```"
                if location.path != path { markdown += "\nin `\(display(location.path))`" }
                if !function.comment.isEmpty { markdown += "\n\n" + function.comment }
                return (markdown, command.nameBytes)
            }
            return nil
        }
        guard let (command, argument) = index.argument(at: offset) else { return nil }
        let me = CMakeFile(path: path, text: text, index: index)
        if command.name == "add_subdirectory", argument == command.arguments.first, let folder = subdirectory(command, in: me) {
            let target = folder + "/CMakeLists.txt"
            let exists = await context.read(target) != nil
            return (exists ? "Runs `\(display(target))` in a scope of its own." : "`\(display(target))` does not exist.", argument.bytes)
        }
        if command.name == "include", argument == command.arguments.first {
            if let target = await includeTarget(argument.raw, from: me, modulePaths: modulePaths(await scopeFiles())) {
                return ("Runs `\(display(target))` in this scope.", argument.bytes)
            }
            return ("A module of CMake's own, or one on `CMAKE_MODULE_PATH`.", argument.bytes)
        }
        guard let value = argument.value else { return nil }
        if argument.kind == .unquoted, let summary = cmakeKeywords[value] {
            return ("`\(value)` — \(summary)", argument.bytes)
        }
        if let (location, target) = await target(value) {
            var markdown = "```cmake\n\(target.command)(\(target.name)\(target.kind.map { " " + $0 } ?? ""))\n```"
            if location.path != path { markdown += "\nin `\(display(location.path))`" }
            if !target.comment.isEmpty { markdown += "\n\n" + target.comment }
            return (markdown, argument.bytes)
        }
        if ["if", "elseif", "while"].contains(command.name) || isVariableArgument(command, argument),
           let markdown = await describeVariable(value, before: argument.bytes.lowerBound + (isVariableArgument(command, argument) ? 1 : 0)) {
            return (markdown, argument.bytes)
        }
        return nil
    }

    func describeVariable(_ name: String, before offset: Int) async -> String? {
        if let (location, variable) = await variable(name, before: offset) {
            var markdown = "```cmake\n\(variable.command)(\(variable.name) \(variable.valuePreview))\n```"
            var notes: [String] = []
            if variable.cached { notes.append("cache entry") }
            if location.path != path { notes.append("set in `\(display(location.path))`") }
            if !notes.isEmpty { markdown += "\n" + notes.joined(separator: ", ") }
            if !variable.documentation.isEmpty { markdown += "\n\n" + variable.documentation }
            if !variable.comment.isEmpty { markdown += "\n\n" + variable.comment }
            return markdown
        }
        if let summary = cmakeVariables[name] { return "`\(name)` — \(summary)" }
        return nil
    }

    func display(_ file: String) -> String {
        file.hasPrefix(context.projectRoot + "/") ? String(file.dropFirst(context.projectRoot.count + 1)) : file
    }

    // MARK: Completion

    public struct Completion: Equatable, Sendable {
        public enum Kind: Sendable { case command, function, variable, target, keyword }
        public var label: String
        public var kind: Kind
        public var detail: String
    }

    /// Variables after `${`; commands where a command goes; else targets,
    /// variables and keywords.
    public func completions(at offset: Int) async -> [Completion] {
        let bytes = Array(text.utf8)
        var start = min(offset, bytes.count)
        while start > 0, isVariableCharacter(bytes[start - 1]) { start -= 1 }
        if index.comments.contains(where: { $0.lowerBound < offset && offset <= $0.upperBound }) { return [] }
        let files = await projectFiles()
        func variables() async -> [Completion] {
            var names: [String: Completion] = [:]
            for (name, summary) in cmakeVariables { names[name] = Completion(label: name, kind: .variable, detail: summary) }
            for file in files {
                for variable in file.index.variables where file.path == path || variable.cached || file.path.hasSuffix(".cmake")
                    || path.hasPrefix(parentDirectory(of: file.path) + "/") {
                    names[variable.name] = Completion(label: variable.name, kind: .variable, detail: variable.valuePreview)
                }
            }
            return Array(names.values)
        }
        if start >= 2, bytes[start - 1] == UInt8(ascii: "{"), bytes[start - 2] == UInt8(ascii: "$") {
            return await variables().sorted { $0.label < $1.label }
        }
        let inArguments = index.commands.contains { $0.argumentBytes.lowerBound <= offset && offset <= $0.argumentBytes.upperBound && $0.closes }
            || index.commands.contains { !$0.closes && $0.argumentBytes.lowerBound <= offset }
        var items: [Completion] = []
        if !inArguments {
            items += cmakeCommands.map { Completion(label: $0.key, kind: .command, detail: $0.value.summary) }
            for file in files {
                items += file.index.functions.map {
                    Completion(label: $0.name, kind: .function, detail: "\($0.isMacro ? "macro" : "function") in \(display(file.path))")
                }
            }
        } else {
            items += await variables()
            for file in files {
                items += file.index.targets.map { Completion(label: $0.name, kind: .target, detail: "\($0.command) in \(display(file.path))") }
            }
            items += cmakeKeywords.map { Completion(label: $0.key, kind: .keyword, detail: $0.value) }
        }
        var seen = Set<String>()
        return items.filter { seen.insert($0.label).inserted }.sorted { $0.label < $1.label }
    }

    // MARK: Problems

    public struct Problem: Equatable, Sendable {
        public var bytes: Range<Int>
        public var message: String
        public var isWarning: Bool
    }

    /// What the scanner found malformed; an `add_subdirectory` or
    /// `include` of what is not there; sources that are not there.
    public func problems() async -> [Problem] {
        var problems = index.problems.map { Problem(bytes: $0.bytes, message: $0.message, isWarning: false) }
        let me = CMakeFile(path: path, text: text, index: index)
        for command in index.commands {
            switch command.name {
            case "add_subdirectory":
                guard let folder = subdirectory(command, in: me), let argument = command.arguments.first else { continue }
                if await context.read(folder + "/CMakeLists.txt") == nil {
                    problems.append(Problem(bytes: argument.bytes, message: "\(display(folder))/CMakeLists.txt does not exist.", isWarning: false))
                }
            case "include":
                guard let argument = command.arguments.first, argument.raw.contains("/") || argument.raw.hasSuffix(".cmake"),
                      !command.arguments.contains(where: { $0.raw == "OPTIONAL" }),
                      let file = resolve(argument.raw, in: folder) else { continue }
                if await context.read(file) == nil {
                    problems.append(Problem(bytes: argument.bytes, message: "\(display(file)) does not exist.", isWarning: false))
                }
            case "add_executable", "add_library", "target_sources":
                let skipKinds = ["ALIAS", "IMPORTED", "INTERFACE"]
                if command.arguments.contains(where: { skipKinds.contains($0.raw) && $0.kind == .unquoted }), command.name != "target_sources" { continue }
                for argument in command.arguments.dropFirst() {
                    guard let value = argument.value, value.contains("."), !value.contains("::"),
                          !value.uppercased().elementsEqual(value) || value.contains("/"),
                          let file = resolve(value, in: folder) else { continue }
                    if await context.read(file) == nil {
                        problems.append(Problem(bytes: argument.bytes, message: "\(display(file)) does not exist.", isWarning: true))
                    }
                }
            default:
                break
            }
        }
        return problems
    }
}
