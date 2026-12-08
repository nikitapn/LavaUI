// What the language server answers, worked out from a meson.build and the
// files it shares variables with. Meson runs one program across the tree:
// `subdir('x')` runs x/meson.build at that point, with every variable so
// far — so a variable here may have been set in the parent above the
// `subdir` call, or in a sibling folder the parent ran before this one.
// Reading is handed in, so the model reads through the editor's host and
// `./check.sh` from disk.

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

func lastComponent(of path: String) -> String {
    path.split(separator: "/").last.map(String.init) ?? path
}

public struct MesonContext: Sendable {
    /// The folder of the meson.build that calls `project()`.
    public var projectRoot: String
    public var read: @Sendable (String) async -> String?

    public init(projectRoot: String, read: @escaping @Sendable (String) async -> String?) {
        self.projectRoot = projectRoot
        self.read = read
    }

    /// The top of the run of folders with a meson.build above `directory`
    /// whose file calls `project()` — a subproject's `subprojects/` folder
    /// has none, which stops the walk there. No higher than `limit`.
    public static func projectRoot(from directory: String, limit: String,
                                   read: @Sendable (String) async -> String?) async -> String {
        var dir = normalizePath(directory)
        var found = dir
        while true {
            guard let text = await read(dir + "/meson.build") else { break }
            if text.contains("project(") { found = dir }
            if dir == limit || dir == "/" || !dir.hasPrefix(limit) { break }
            dir = parentDirectory(of: dir)
        }
        return found
    }
}

/// A build option, from `meson.options` or `meson_options.txt`.
public struct MesonOption: Equatable, Sendable {
    public var name: String
    public var type: String
    public var value: String
    public var description: String
    public var path: String
    public var bytes: Range<Int>
}

public struct MesonLocation: Equatable, Sendable {
    public var path: String
    public var bytes: Range<Int>
}

public enum MesonSemanticKind: Int, CaseIterable, Sendable {
    case method = 0
    case parameter = 1
    /// `@name@` in an f-string.
    case substitution = 2

    /// Names the editor's `semanticStyle` knows: methods, keyword arguments
    /// in the parameter colour, substitutions in the property colour.
    public static let legend = ["method", "parameter", "property"]
}

public struct MesonSemanticToken: Equatable, Sendable {
    public var bytes: Range<Int>
    public var kind: MesonSemanticKind
}

/// Methods, keyword arguments and `@name@` in f-strings.
public func semanticTokens(_ index: MesonIndex) -> [MesonSemanticToken] {
    var tokens = index.calls.filter(\.isMethod).map { MesonSemanticToken(bytes: $0.functionBytes, kind: .method) }
    tokens += index.keywords.map { MesonSemanticToken(bytes: $0.nameBytes, kind: .parameter) }
    tokens += index.substitutions.map { MesonSemanticToken(bytes: $0.bytes, kind: .substitution) }
    return tokens.sorted { $0.bytes.lowerBound < $1.bytes.lowerBound }
}

/// A file read and scanned.
public struct MesonFile: Sendable {
    public var path: String
    public var text: String
    public var index: MesonIndex
}

public struct MesonAnalysis: Sendable {
    public let path: String
    public let text: String
    public let index: MesonIndex
    public let context: MesonContext

    public init(path: String, text: String, context: MesonContext) {
        self.path = path
        self.text = text
        self.index = scanMeson(text)
        self.context = context
    }

    var folder: String { parentDirectory(of: path) }
    var isOptionsFile: Bool {
        let name = lastComponent(of: path)
        return name == "meson.options" || name == "meson_options.txt"
    }

    func file(_ path: String) async -> MesonFile? {
        if path == self.path { return MesonFile(path: path, text: text, index: index) }
        guard let text = await context.read(path) else { return nil }
        return MesonFile(path: path, text: text, index: scanMeson(text))
    }

    // MARK: Options

    public func options() async -> [MesonOption] {
        for name in ["meson.options", "meson_options.txt"] {
            let optionsPath = context.projectRoot + "/" + name
            guard let file = await file(optionsPath) else { continue }
            return file.index.calls.compactMap { call -> MesonOption? in
                guard !call.isMethod, call.function == "option", let name = call.firstArgument?.value else { return nil }
                let arguments = String(decoding: Array(file.text.utf8)[call.argumentBytes], as: UTF8.self)
                func keyword(_ key: String) -> String {
                    // `key : value` up to the next top-level comma.
                    guard let range = arguments.firstRange(of: key + " :") ?? arguments.firstRange(of: key + ":") else { return "" }
                    var depth = 0
                    var value = ""
                    var quoted = false
                    for c in arguments[range.upperBound...] {
                        if c == "'" { quoted.toggle() }
                        if !quoted {
                            if c == "[" || c == "(" { depth += 1 }
                            if c == "]" || c == ")" { depth -= 1 }
                            if c == ",", depth == 0 { break }
                        }
                        value.append(c)
                    }
                    return value.trimmingSpaces().replacingNewlines()
                }
                let description = keyword("description")
                return MesonOption(
                    name: name, type: keyword("type").trimmingQuotes(), value: keyword("value"),
                    description: description.trimmingQuotes(), path: optionsPath,
                    bytes: call.firstArgument?.bytes ?? call.functionBytes)
            }
        }
        return []
    }

    /// The string at `offset`, when it is `get_option`'s argument.
    func optionName(at offset: Int) -> MesonString? {
        index.calls.first { !$0.isMethod && $0.function == "get_option" && $0.firstArgument?.bytes.contains(offset) == true }?
            .firstArgument
    }

    // MARK: Variables

    /// Where `name` got the value it has at `offset`: earlier in this file,
    /// else in the files that ran before this one — the parent above its
    /// `subdir` call and the siblings it ran first, nearest first.
    public func definition(of name: String, before offset: Int) async -> (MesonLocation, MesonAssignment)? {
        if let local = index.definition(of: name, before: offset), local.nameBytes.lowerBound < offset {
            return (MesonLocation(path: path, bytes: local.nameBytes), local)
        }
        var child = folder
        var budget = 64
        while child != context.projectRoot, child.hasPrefix(context.projectRoot) {
            let parentFolder = parentDirectory(of: child)
            guard let parent = await file(parentFolder + "/meson.build") else { break }
            let callAt = parent.index.calls.first {
                !$0.isMethod && $0.function == "subdir" && normalizePath(parentFolder + "/" + ($0.firstArgument?.value ?? "")) == child
            }?.functionBytes.lowerBound ?? parent.text.utf8.count
            // The latest of: the parent's own assignment, or a sibling run
            // after it, both before the call.
            var best: (at: Int, location: MesonLocation, assignment: MesonAssignment)?
            if let own = parent.index.definition(of: name, before: callAt), own.nameBytes.lowerBound < callAt {
                best = (own.nameBytes.lowerBound, MesonLocation(path: parent.path, bytes: own.nameBytes), own)
            }
            for sibling in parent.index.subdirs.reversed() {
                guard callAt > sibling.bytes.lowerBound, sibling.bytes.lowerBound > (best?.at ?? -1),
                      let value = sibling.value else { continue }
                let siblingFolder = normalizePath(parentFolder + "/" + value)
                if let found = await lastDefinition(of: name, inTreeAt: siblingFolder, budget: &budget) {
                    best = (sibling.bytes.lowerBound, found.0, found.1)
                    break
                }
            }
            if let best { return (best.location, best.assignment) }
            child = parentFolder
        }
        return nil
    }

    /// The last assignment of `name` that running `folder/meson.build`
    /// would make, its own `subdir`s included.
    func lastDefinition(of name: String, inTreeAt folder: String, budget: inout Int) async -> (MesonLocation, MesonAssignment)? {
        guard budget > 0, let file = await file(folder + "/meson.build") else { return nil }
        budget -= 1
        let own = file.index.definition(of: name)
        for sibling in file.index.subdirs.reversed() {
            guard let value = sibling.value, sibling.bytes.lowerBound > (own?.nameBytes.lowerBound ?? -1) else { continue }
            if let found = await lastDefinition(of: name, inTreeAt: normalizePath(folder + "/" + value), budget: &budget) {
                return found
            }
        }
        return own.map { (MesonLocation(path: file.path, bytes: $0.nameBytes), $0) }
    }

    /// The names set before `offset` in this file and above it.
    func visibleNames(before offset: Int) async -> [String: MesonAssignment] {
        var names: [String: MesonAssignment] = [:]
        for assignment in index.assignments + index.loopVariables where assignment.nameBytes.lowerBound < offset {
            names[assignment.name] = assignment
        }
        var child = folder
        var budget = 16
        while child != context.projectRoot, child.hasPrefix(context.projectRoot), budget > 0 {
            budget -= 1
            let parentFolder = parentDirectory(of: child)
            guard let parent = await file(parentFolder + "/meson.build") else { break }
            for assignment in parent.index.assignments where names[assignment.name] == nil {
                names[assignment.name] = assignment
            }
            for sibling in parent.index.subdirs {
                guard let value = sibling.value, budget > 0,
                      let other = await file(normalizePath(parentFolder + "/" + value) + "/meson.build"),
                      other.path != path else { continue }
                budget -= 1
                for assignment in other.index.assignments where names[assignment.name] == nil {
                    names[assignment.name] = assignment
                }
            }
            child = parentFolder
        }
        return names
    }

    // MARK: Definition

    public func definition(at offset: Int) async -> [MesonLocation] {
        if let string = optionName(at: offset), let name = string.value {
            return await options().filter { $0.name == name }.map { MesonLocation(path: $0.path, bytes: $0.bytes) }
        }
        if let string = index.strings.first(where: { $0.bytes.contains(offset) }) {
            guard let value = string.value else { return [] }
            if index.subdirs.contains(where: { $0.bytes == string.bytes }) {
                let target = normalizePath(folder + "/" + value + "/meson.build")
                return await context.read(target) != nil ? [MesonLocation(path: target, bytes: 0..<0)] : []
            }
            // A source file named relative to this folder.
            let target = normalizePath(folder + "/" + value)
            if value.contains("."), await context.read(target) != nil {
                return [MesonLocation(path: target, bytes: 0..<0)]
            }
            return []
        }
        guard let (name, _) = word(at: offset) else { return [] }
        return await definition(of: name, before: offset).map { [$0.0] } ?? []
    }

    /// The identifier at `offset`, or the variable an `@name@` there reads.
    func word(at offset: Int) -> (name: String, bytes: Range<Int>)? {
        if let substitution = index.substitutions.first(where: { $0.bytes.contains(offset) }) {
            return (substitution.name, substitution.nameBytes)
        }
        guard let token = index.token(at: offset), token.kind == .identifier else { return nil }
        return (String(decoding: Array(text.utf8)[token.bytes], as: UTF8.self), token.bytes)
    }

    // MARK: Hover

    public func hover(at offset: Int) async -> (markdown: String, bytes: Range<Int>)? {
        if let string = optionName(at: offset), let name = string.value {
            guard let option = await options().first(where: { $0.name == name }) else {
                return builtinOptions.contains(name)
                    ? ("`\(name)` — a built-in option (`meson configure` lists it).", string.bytes)
                    : ("No option `\(name)` in this project.", string.bytes)
            }
            return (describe(option), string.bytes)
        }
        if let string = index.strings.first(where: { $0.bytes.contains(offset) }),
           index.subdirs.contains(where: { $0.bytes == string.bytes }), let value = string.value {
            let target = normalizePath(folder + "/" + value + "/meson.build")
            let exists = await context.read(target) != nil
            return (exists ? "Runs `\(display(target))` here." : "`\(display(target))` does not exist.", string.bytes)
        }
        guard let (name, bytes) = word(at: offset) else { return nil }
        if let call = index.calls.first(where: { $0.functionBytes == bytes }) {
            if call.isMethod, let doc = mesonMethods[name] { return (mesonDocMarkdown(doc), bytes) }
            if !call.isMethod, let doc = mesonFunctions[name] { return (mesonDocMarkdown(doc), bytes) }
            return nil
        }
        if let keyword = index.keywords.first(where: { $0.nameBytes == bytes }) {
            let summary = mesonKeywords[name].map { " — \($0)" } ?? ""
            return ("`\(name)` *keyword argument of* `\(keyword.function)()`\(summary)", bytes)
        }
        if let doc = mesonObjects[name] { return (mesonDocMarkdown(doc), bytes) }
        guard let (location, assignment) = await definition(of: name, before: bytes.lowerBound + 1) else { return nil }
        var markdown = "```meson\n\(assignment.name) = \(assignment.valuePreview)\n```"
        if location.path != path { markdown += "\nset in `\(display(location.path))`" }
        if !assignment.comment.isEmpty { markdown += "\n\n" + assignment.comment }
        return (markdown, bytes)
    }

    func describe(_ option: MesonOption) -> String {
        var markdown = "```meson\noption('\(option.name)', type : '\(option.type)', value : \(option.value))\n```"
        if !option.description.isEmpty { markdown += "\n" + option.description }
        return markdown
    }

    func display(_ file: String) -> String {
        file.hasPrefix(context.projectRoot + "/") ? String(file.dropFirst(context.projectRoot.count + 1)) : file
    }

    // MARK: Completion

    public struct Completion: Equatable, Sendable {
        public enum Kind: Sendable { case function, method, object, variable, option, keyword }
        public var label: String
        public var kind: Kind
        public var detail: String
    }

    /// Option names inside `get_option('…')`; after a `.`, methods; inside
    /// a call's brackets, its keyword arguments too; else functions,
    /// objects and the variables set so far.
    public func completions(at offset: Int) async -> [Completion] {
        let bytes = Array(text.utf8)
        if optionName(at: offset) != nil {
            return await options().map { Completion(label: $0.name, kind: .option, detail: $0.description) }
                + builtinOptions.sorted().map { Completion(label: $0, kind: .option, detail: "built-in option") }
        }
        if index.tokens.contains(where: { ($0.kind == .string || $0.kind == .comment)
            && $0.bytes.lowerBound < offset && offset < $0.bytes.upperBound }) {
            return []
        }
        var start = min(offset, bytes.count)
        while start > 0, isIdentifier(bytes[start - 1]) { start -= 1 }
        if start > 0, bytes[start - 1] == UInt8(ascii: ".") {
            return mesonMethods.map { Completion(label: $0.key, kind: .method, detail: $0.value.signature) }
                .sorted { $0.label < $1.label }
        }
        var items: [Completion] = []
        if let call = index.calls.last(where: { $0.argumentBytes.lowerBound <= offset && offset <= $0.argumentBytes.upperBound }) {
            let doc = (call.isMethod ? mesonMethods[call.function] : mesonFunctions[call.function])?.signature ?? ""
            for (keyword, summary) in mesonKeywords where doc.contains(keyword + " :") || doc.contains("…") {
                items.append(Completion(label: keyword, kind: .keyword, detail: summary))
            }
        }
        items += mesonFunctions.map { Completion(label: $0.key, kind: .function, detail: $0.value.summary) }
        items += mesonObjects.map { Completion(label: $0.key, kind: .object, detail: $0.value.summary) }
        for (name, assignment) in await visibleNames(before: start) {
            items.append(Completion(label: name, kind: .variable, detail: assignment.valuePreview))
        }
        return items.sorted { $0.label < $1.label }
    }

    // MARK: Problems

    public struct Problem: Equatable, Sendable {
        public var bytes: Range<Int>
        public var message: String
        public var isWarning: Bool
    }

    /// What the scanner found malformed; `subdir`s and `files()` naming
    /// what is not there; options this project does not have.
    public func problems() async -> [Problem] {
        var problems = index.problems.map { Problem(bytes: $0.bytes, message: $0.message, isWarning: false) }
        guard !isOptionsFile else { return problems }
        for string in index.subdirs {
            guard let value = string.value else { continue }
            let target = normalizePath(folder + "/" + value + "/meson.build")
            if await context.read(target) == nil {
                problems.append(Problem(bytes: string.bytes, message: "\(display(target)) does not exist.", isWarning: false))
            }
        }
        for call in index.calls where !call.isMethod && call.function == "files" {
            for string in call.stringArguments {
                guard let value = string.value, !value.isEmpty else { continue }
                let target = normalizePath(folder + "/" + value)
                if await context.read(target) == nil {
                    problems.append(Problem(bytes: string.bytes, message: "\(display(target)) does not exist.", isWarning: true))
                }
            }
        }
        let optionCalls = index.calls.filter { !$0.isMethod && $0.function == "get_option" }
        if !optionCalls.isEmpty {
            let known = Set(await options().map(\.name)).union(builtinOptions)
            for call in optionCalls {
                guard let string = call.firstArgument, let name = string.value,
                      !name.contains(":"), !known.contains(name) else { continue }
                problems.append(Problem(bytes: string.bytes, message: "No option '\(name)' in this project.", isWarning: true))
            }
        }
        return problems
    }
}

/// Meson's own options, which `get_option` reads too.
public let builtinOptions: Set<String> = [
    "prefix", "bindir", "datadir", "includedir", "infodir", "libdir", "licensedir", "libexecdir",
    "localedir", "localstatedir", "mandir", "sbindir", "sharedstatedir", "sysconfdir",
    "auto_features", "backend", "buildtype", "debug", "default_library", "default_both_libraries",
    "errorlogs", "install_umask", "layout", "optimization", "pkg_config_path", "prefer_static",
    "cmake_prefix_path", "stdsplit", "strip", "unity", "unity_size", "warning_level", "werror",
    "wrap_mode", "force_fallback_for", "vsenv", "b_asneeded", "b_coverage", "b_lto", "b_ndebug",
    "b_pch", "b_pgo", "b_pie", "b_sanitize", "b_staticpic", "c_std", "cpp_std", "c_args", "cpp_args",
    "c_link_args", "cpp_link_args", "python.install_env", "pkgconfig.relocatable",
]

extension String {
    func trimmingQuotes() -> String {
        hasPrefix("'") && hasSuffix("'") && count >= 2 ? String(dropFirst().dropLast()) : self
    }

    func replacingNewlines() -> String {
        String(map { $0 == "\n" ? " " : $0 })
    }
}
