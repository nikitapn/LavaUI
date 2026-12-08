// Reads a CMakeLists.txt or .cmake file into commands and an index: what it
// sets, defines and declares, where it reads variables (`${…}`) and uses
// generator expressions (`$<…>`), and what is malformed. Stdlib only, on
// UTF-8 bytes, so it runs in the model and in `./check.sh` alike. Offsets
// are byte offsets into the file.

/// One argument of a command.
public struct CMakeArgument: Equatable, Sendable {
    public enum Kind: Equatable, Sendable { case unquoted, quoted, bracket }
    public var kind: Kind
    /// The whole argument, quotes and brackets included.
    public var bytes: Range<Int>
    /// Between the quotes or brackets, as written.
    public var raw: String
    /// `raw` with escapes undone, nil when it reads a variable or holds a
    /// generator expression and so has no value until CMake runs.
    public var value: String?
}

/// `name(arguments)`. Command names are case-insensitive: `name` is
/// lowercased.
public struct CMakeCommand: Equatable, Sendable {
    public var name: String
    public var nameBytes: Range<Int>
    public var arguments: [CMakeArgument]
    /// Between the brackets.
    public var argumentBytes: Range<Int>
    public var closes: Bool
}

/// `${NAME}` (or `$CACHE{NAME}`); `$ENV{…}` is not a variable of the
/// project's and is left out.
public struct CMakeReference: Equatable, Sendable {
    /// From `$` to `}`.
    public var bytes: Range<Int>
    public var name: String
    public var nameBytes: Range<Int>
}

public struct CMakeProblem: Equatable, Sendable {
    public var bytes: Range<Int>
    public var message: String
}

/// `set(NAME …)`, `option(NAME …)`, `list(APPEND NAME …)`, a function's
/// parameter, a loop variable.
public struct CMakeVariable: Equatable, Sendable {
    public var name: String
    public var nameBytes: Range<Int>
    /// What set it: `set`, `option`, `list`, `function`, `foreach`, …
    public var command: String
    /// The value as written, up to `CACHE` / `PARENT_SCOPE`.
    public var valuePreview: String
    /// An option's description, or a cache entry's.
    public var documentation: String
    /// The `#` lines just above the command.
    public var comment: String
    /// Into the cache (`CACHE`, `option`), which every scope sees.
    public var cached: Bool
}

/// `function(name …)` / `macro(name …)`.
public struct CMakeFunction: Equatable, Sendable {
    public var name: String
    public var nameBytes: Range<Int>
    public var isMacro: Bool
    public var parameters: [String]
    public var comment: String
}

/// `add_executable(name …)`, `add_library(name …)`, `add_custom_target(name …)`.
public struct CMakeTarget: Equatable, Sendable {
    public var name: String
    public var nameBytes: Range<Int>
    public var command: String
    /// What it is: `STATIC`, `SHARED`, `INTERFACE`, `ALIAS`, … for a library.
    public var kind: String?
    public var comment: String
}

public struct CMakeIndex: Sendable {
    public var commands: [CMakeCommand] = []
    public var references: [CMakeReference] = []
    public var generatorExpressions: [Range<Int>] = []
    /// Comments, `#` and `#[[…]]`.
    public var comments: [Range<Int>] = []
    /// Quoted and bracket arguments.
    public var strings: [Range<Int>] = []
    public var problems: [CMakeProblem] = []
    public var variables: [CMakeVariable] = []
    public var functions: [CMakeFunction] = []
    public var targets: [CMakeTarget] = []

    public func commands(_ name: String) -> [CMakeCommand] { commands.filter { $0.name == name } }

    /// The last place `name` is set before `offset`, else the first.
    public func variable(_ name: String, before offset: Int = .max) -> CMakeVariable? {
        let all = variables.filter { $0.name == name }
        return all.last { $0.nameBytes.lowerBound < offset } ?? all.first
    }

    public func function(_ name: String) -> CMakeFunction? {
        functions.first { $0.name.lowercased() == name.lowercased() }
    }

    public func target(_ name: String) -> CMakeTarget? { targets.first { $0.name == name } }

    /// The argument holding `offset`, with its command.
    public func argument(at offset: Int) -> (CMakeCommand, CMakeArgument)? {
        for command in commands where command.argumentBytes.contains(offset) || command.argumentBytes.upperBound == offset {
            if let argument = command.arguments.first(where: { $0.bytes.contains(offset) || $0.bytes.upperBound == offset }) {
                return (command, argument)
            }
        }
        return nil
    }
}

public func scanCMake(_ text: String) -> CMakeIndex {
    var scanner = CMakeScanner(Array(text.utf8))
    scanner.run()
    scanner.collect()
    return scanner.index
}

func isIdentifierStart(_ b: UInt8) -> Bool {
    (b >= 97 && b <= 122) || (b >= 65 && b <= 90) || b == 95
}

func isIdentifier(_ b: UInt8) -> Bool {
    isIdentifierStart(b) || (b >= 48 && b <= 57)
}

/// Characters a variable name may hold without escaping.
func isVariableCharacter(_ b: UInt8) -> Bool {
    isIdentifier(b) || b == UInt8(ascii: "/") || b == UInt8(ascii: ".") || b == UInt8(ascii: "+") || b == UInt8(ascii: "-")
}

/// The run of `#` lines directly above the line holding `offset`.
func cmakeComment(above offset: Int, in b: [UInt8]) -> String {
    var lineStart = offset
    while lineStart > 0, b[lineStart - 1] != 10 { lineStart -= 1 }
    var lines: [String] = []
    var end = lineStart - 1
    while end > 0 {
        var start = end
        while start > 0, b[start - 1] != 10 { start -= 1 }
        let line = String(decoding: b[start..<end], as: UTF8.self).trimmingSpaces()
        guard line.hasPrefix("#"), !line.hasPrefix("#[") else { break }
        lines.append(String(line.dropFirst()).trimmingSpaces())
        end = start - 1
    }
    return lines.reversed().joined(separator: "\n")
}

private struct CMakeScanner {
    let b: [UInt8]
    var i = 0
    var index = CMakeIndex()

    init(_ bytes: [UInt8]) { b = bytes }

    func text(_ range: Range<Int>) -> String { String(decoding: b[range], as: UTF8.self) }

    func line(of offset: Int) -> Int {
        var n = 1
        for k in 0..<min(offset, b.count) where b[k] == 10 { n += 1 }
        return n
    }

    func at(_ k: Int) -> UInt8 { k < b.count ? b[k] : 0 }

    /// `[[`, `[=[`, `[==[`: the number of `=`, or nil.
    func bracketOpen(at k: Int) -> Int? {
        guard at(k) == UInt8(ascii: "[") else { return nil }
        var n = k + 1
        while at(n) == UInt8(ascii: "=") { n += 1 }
        return at(n) == UInt8(ascii: "[") ? n - k - 1 : nil
    }

    /// Past the `]=…=]` closing a bracket of `level`, or nil at the end.
    func bracketClose(from k: Int, level: Int) -> Int? {
        var n = k
        while n < b.count {
            if b[n] == UInt8(ascii: "]") {
                var m = n + 1
                var equals = 0
                while at(m) == UInt8(ascii: "=") { m += 1; equals += 1 }
                if equals == level, at(m) == UInt8(ascii: "]") { return m + 1 }
            }
            n += 1
        }
        return nil
    }

    mutating func run() {
        while i < b.count {
            let c = b[i]
            if c == 32 || c == 9 || c == 10 || c == 13 {
                i += 1
            } else if c == UInt8(ascii: "#") {
                comment()
            } else if isIdentifierStart(c) {
                command()
            } else {
                let start = i
                while i < b.count, b[i] != 10 { i += 1 }
                index.problems.append(CMakeProblem(bytes: start..<i, message: "Expected a command."))
            }
        }
    }

    mutating func comment() {
        let start = i
        if let level = bracketOpen(at: i + 1) {
            if let end = bracketClose(from: i + level + 3, level: level) {
                i = end
            } else {
                i = b.count
                index.problems.append(CMakeProblem(bytes: start..<(start + 1), message: "This bracket comment is never closed."))
            }
        } else {
            while i < b.count, b[i] != 10 { i += 1 }
        }
        index.comments.append(start..<i)
    }

    mutating func command() {
        let start = i
        while i < b.count, isIdentifier(b[i]) { i += 1 }
        let nameBytes = start..<i
        while i < b.count, b[i] == 32 || b[i] == 9 { i += 1 }
        guard at(i) == UInt8(ascii: "(") else {
            index.problems.append(CMakeProblem(bytes: nameBytes, message: "'\(text(nameBytes))' needs its arguments in brackets."))
            while i < b.count, b[i] != 10 { i += 1 }
            return
        }
        let open = i
        i += 1
        var arguments: [CMakeArgument] = []
        var depth = 0
        var closes = false
        while i < b.count {
            let c = b[i]
            if c == 32 || c == 9 || c == 10 || c == 13 {
                i += 1
            } else if c == UInt8(ascii: "#") {
                comment()
            } else if c == UInt8(ascii: "(") {
                depth += 1
                i += 1
            } else if c == UInt8(ascii: ")") {
                i += 1
                if depth == 0 { closes = true; break }
                depth -= 1
            } else if c == UInt8(ascii: "\"") {
                arguments.append(quoted())
            } else if let level = bracketOpen(at: i) {
                arguments.append(bracket(level: level))
            } else {
                arguments.append(unquoted())
            }
        }
        if !closes {
            index.problems.append(CMakeProblem(bytes: open..<(open + 1), message: "'\(text(nameBytes))(' is never closed."))
        }
        index.commands.append(CMakeCommand(
            name: text(nameBytes).lowercased(), nameBytes: nameBytes, arguments: arguments,
            argumentBytes: (open + 1)..<(closes ? i - 1 : i), closes: closes))
    }

    mutating func quoted() -> CMakeArgument {
        let start = i
        i += 1
        var value: [UInt8] = []
        var dynamic = false
        var closed = false
        while i < b.count {
            let c = b[i]
            if c == UInt8(ascii: "\"") { i += 1; closed = true; break }
            if c == UInt8(ascii: "\\") {
                let next = at(i + 1)
                switch next {
                case UInt8(ascii: "n"): value.append(10)
                case UInt8(ascii: "t"): value.append(9)
                case 10: break   // a line continuation
                default: value.append(next)
                }
                i += 2
                continue
            }
            if c == UInt8(ascii: "$"), dollar() { dynamic = true; continue }
            value.append(c)
            i += 1
        }
        if !closed {
            index.problems.append(CMakeProblem(bytes: start..<(start + 1), message: "This string is never closed."))
        }
        index.strings.append(start..<i)
        return CMakeArgument(kind: .quoted, bytes: start..<i, raw: text((start + 1)..<(closed ? i - 1 : i)),
                             value: dynamic ? nil : String(decoding: value, as: UTF8.self))
    }

    mutating func bracket(level: Int) -> CMakeArgument {
        let start = i
        let contentStart = i + level + 2
        // A newline straight after the opening bracket is not content.
        let skip = at(contentStart) == 10 ? 1 : 0
        let end = bracketClose(from: contentStart, level: level)
        i = end ?? b.count
        if end == nil {
            index.problems.append(CMakeProblem(bytes: start..<(start + 1), message: "This bracket argument is never closed."))
        }
        index.strings.append(start..<i)
        let content = text((contentStart + skip)..<max(contentStart + skip, end.map { $0 - level - 2 } ?? i))
        return CMakeArgument(kind: .bracket, bytes: start..<i, raw: content, value: content)
    }

    mutating func unquoted() -> CMakeArgument {
        let start = i
        var value: [UInt8] = []
        var dynamic = false
        while i < b.count {
            let c = b[i]
            if c == 32 || c == 9 || c == 10 || c == 13 || c == UInt8(ascii: "(") || c == UInt8(ascii: ")")
                || c == UInt8(ascii: "#") || c == UInt8(ascii: "\"") { break }
            if c == UInt8(ascii: "\\") {
                value.append(at(i + 1))
                i += 2
                continue
            }
            if c == UInt8(ascii: "$"), dollar() { dynamic = true; continue }
            value.append(c)
            i += 1
        }
        return CMakeArgument(kind: .unquoted, bytes: start..<i, raw: text(start..<i),
                             value: dynamic ? nil : String(decoding: value, as: UTF8.self))
    }

    /// At a `$`: a variable reference or a generator expression, recorded
    /// and stepped over. False for a `$` that is only a character.
    mutating func dollar() -> Bool {
        let start = i
        if at(i + 1) == UInt8(ascii: "<") {
            var depth = 0
            var n = i
            while n < b.count {
                if b[n] == UInt8(ascii: "$"), at(n + 1) == UInt8(ascii: "<") { depth += 1; n += 2; continue }
                if b[n] == UInt8(ascii: ">") { depth -= 1; n += 1; if depth == 0 { break }; continue }
                if b[n] == 10 || b[n] == UInt8(ascii: "\"") { break }
                n += 1
            }
            // References inside are read on their own.
            var k = i + 2
            let end = n
            index.generatorExpressions.append(start..<end)
            while k < end {
                if b[k] == UInt8(ascii: "$"), at(k + 1) == UInt8(ascii: "{") {
                    i = k
                    _ = dollar()
                    k = i
                } else {
                    k += 1
                }
            }
            i = end
            return true
        }
        var open = i + 1
        var isEnv = false
        if at(open) != UInt8(ascii: "{") {
            var n = open
            while isIdentifier(at(n)) { n += 1 }
            let word = text(open..<n)
            guard (word == "ENV" || word == "CACHE"), at(n) == UInt8(ascii: "{") else { return false }
            isEnv = word == "ENV"
            open = n
        }
        // `${a_${b}}`: the inner reference is a variable too.
        var n = open + 1
        let nameStart = n
        var nested = false
        while n < b.count, b[n] != UInt8(ascii: "}"), b[n] != 10 {
            if b[n] == UInt8(ascii: "$"), at(n + 1) == UInt8(ascii: "{") {
                nested = true
                i = n
                _ = dollar()
                n = i
                continue
            }
            n += 1
        }
        let closed = at(n) == UInt8(ascii: "}")
        let end = closed ? n + 1 : n
        if !closed {
            index.problems.append(CMakeProblem(bytes: start..<end, message: "'${' is never closed."))
        }
        let nameBytes = nameStart..<n
        if !isEnv, !nested, !nameBytes.isEmpty, b[nameBytes].allSatisfy(isVariableCharacter) {
            index.references.append(CMakeReference(bytes: start..<end, name: text(nameBytes), nameBytes: nameBytes))
        }
        i = end
        return true
    }

    // MARK: What the commands mean

    mutating func collect() {
        var blocks: [(closer: String, command: CMakeCommand)] = []
        let openers = ["if": "endif", "foreach": "endforeach", "while": "endwhile",
                       "function": "endfunction", "macro": "endmacro", "block": "endblock"]
        let closers = Set(openers.values)
        for command in index.commands {
            let name = command.name
            if let closer = openers[name] {
                blocks.append((closer, command))
            } else if closers.contains(name) {
                if let last = blocks.last, last.closer == name {
                    blocks.removeLast()
                } else if let last = blocks.last {
                    index.problems.append(CMakeProblem(
                        bytes: command.nameBytes,
                        message: "'\(name)()' closes the '\(last.command.name)()' on line \(line(of: last.command.nameBytes.lowerBound)), which ends with '\(last.closer)()'."))
                    blocks.removeLast()
                } else {
                    index.problems.append(CMakeProblem(bytes: command.nameBytes, message: "'\(name)()' has nothing to close."))
                }
            } else if name == "elseif" || name == "else" {
                if blocks.last?.closer != "endif" {
                    index.problems.append(CMakeProblem(bytes: command.nameBytes, message: "'\(name)()' is outside an 'if()'."))
                }
            }
            definitions(of: command)
        }
        for (closer, command) in blocks {
            index.problems.append(CMakeProblem(bytes: command.nameBytes, message: "This '\(command.name)()' is never closed with '\(closer)()'."))
        }
    }

    mutating func definitions(of command: CMakeCommand) {
        let arguments = command.arguments
        guard let first = arguments.first, let firstValue = first.value else { return }
        let comment = cmakeComment(above: command.nameBytes.lowerBound, in: b)
        func variable(_ argument: CMakeArgument, preview: String, documentation: String = "", cached: Bool = false) {
            guard let name = argument.value, !name.isEmpty else { return }
            index.variables.append(CMakeVariable(name: name, nameBytes: argument.bytes, command: command.name,
                                                 valuePreview: preview, documentation: documentation,
                                                 comment: comment, cached: cached))
        }
        switch command.name {
        case "set":
            let rest = Array(arguments.dropFirst())
            let cacheAt = rest.firstIndex { $0.raw == "CACHE" }
            let valueEnd = cacheAt ?? rest.firstIndex { $0.raw == "PARENT_SCOPE" } ?? rest.count
            let value = rest[..<valueEnd].map { text($0.bytes) }.joined(separator: " ")
            var documentation = ""
            if let cacheAt, cacheAt + 2 < rest.count { documentation = rest[cacheAt + 2].value ?? rest[cacheAt + 2].raw }
            variable(first, preview: value, documentation: documentation, cached: cacheAt != nil)
        case "option":
            let documentation = arguments.count > 1 ? (arguments[1].value ?? arguments[1].raw) : ""
            let value = arguments.count > 2 ? text(arguments[2].bytes) : "OFF"
            variable(first, preview: value, documentation: documentation, cached: true)
        case "list":
            if ["APPEND", "PREPEND", "INSERT", "REMOVE_ITEM", "REMOVE_DUPLICATES", "FILTER", "SORT", "REVERSE", "TRANSFORM"]
                .contains(firstValue), arguments.count > 1 {
                variable(arguments[1], preview: "\(firstValue) " + arguments.dropFirst(2).map { text($0.bytes) }.joined(separator: " "))
            }
        case "foreach":
            variable(first, preview: "(loop variable)")
        case "function", "macro":
            index.functions.append(CMakeFunction(name: firstValue, nameBytes: first.bytes, isMacro: command.name == "macro",
                                                 parameters: arguments.dropFirst().map(\.raw), comment: comment))
            for parameter in arguments.dropFirst() { variable(parameter, preview: "(parameter of \(firstValue))") }
        case "add_executable", "add_library", "add_custom_target":
            let kinds: Set<String> = ["STATIC", "SHARED", "MODULE", "OBJECT", "INTERFACE", "ALIAS", "IMPORTED", "UNKNOWN"]
            let kind = arguments.dropFirst().first { kinds.contains($0.raw) }?.raw
            index.targets.append(CMakeTarget(name: firstValue, nameBytes: first.bytes, command: command.name,
                                             kind: kind, comment: comment))
        default:
            break
        }
    }
}

extension String {
    func trimmingSpaces() -> String {
        var s = Substring(self)
        while let f = s.first, f == " " || f == "\t" || f == "\r" { s.removeFirst() }
        while let l = s.last, l == " " || l == "\t" || l == "\r" { s.removeLast() }
        return String(s)
    }
}
