// Finds the tests in one Swift file, for the editor's gutter: `@Test`
// functions (Swift Testing) and `test…` methods of `XCTestCase` subclasses.
//
// A scanner, not a parser. SwiftParser would be exact, but it is a large
// module, and inside a WASM interpreter a big test file risks the model's
// per-call deadline; discovery runs every time typing pauses. This skips
// comments and string literals (multi-line, raw, interpolated), follows
// braces, and knows declarations by their keywords — enough for test files
// as people write them. What it does not do: evaluate `#if` (tests in both
// branches are found), or tell a bare regex literal from division.
// Stdlib only, so it compiles into the guest and into a native check.

/// One test, as `swift test --filter` names it after the module: types
/// joined with `/`, then the function — with its argument labels for Swift
/// Testing (`Suite/add(_:)`), bare for XCTest (`ParserTests/testEmpty`).
public struct DiscoveredTest: Equatable, Sendable {
    /// Zero-based: the `@Test` attribute's line, or the `func`'s.
    public var line: Int
    public var name: String
    public var swiftTesting: Bool

    public init(line: Int, name: String, swiftTesting: Bool) {
        self.line = line
        self.name = name
        self.swiftTesting = swiftTesting
    }
}

public func discoverSwiftTests(in text: String) -> [DiscoveredTest] {
    var scanner = SwiftScanner(Array(text.utf8))
    let tokens = scanner.tokens()
    // Twice: the first pass learns which classes here are XCTestCase
    // subclasses, so the second can count the tests in an extension of one —
    // however far down the file the class is declared.
    var first = TestParser(tokens: tokens)
    _ = first.run()
    var parser = TestParser(tokens: tokens, xctestClasses: first.xctestClasses)
    return parser.run()
}

// MARK: - Tokens

struct Token: Equatable {
    enum Kind: Equatable {
        /// Identifiers and keywords, backticks removed; `#if` and friends
        /// keep their `#`.
        case word(String)
        /// One byte of punctuation: `{ } ( ) < > : , . @ ;` and the rest.
        case punct(UInt8)
        /// A string or number literal, its contents dropped.
        case literal
    }

    var kind: Kind
    var line: Int

    var word: String? {
        if case .word(let value) = kind { return value }
        return nil
    }

    func isPunct(_ byte: UInt8) -> Bool { kind == .punct(byte) }
}

struct SwiftScanner {
    private let bytes: [UInt8]
    private var at = 0
    private var line = 0
    private var out: [Token] = []

    init(_ bytes: [UInt8]) { self.bytes = bytes }

    private func peek(_ offset: Int = 0) -> UInt8 {
        at + offset < bytes.count ? bytes[at + offset] : 0
    }

    private static func isIdentifierStart(_ byte: UInt8) -> Bool {
        (byte >= 65 && byte <= 90) || (byte >= 97 && byte <= 122) || byte == 95 || byte >= 0x80 || byte == 36
    }

    private static func isIdentifierByte(_ byte: UInt8) -> Bool {
        isIdentifierStart(byte) || (byte >= 48 && byte <= 57)
    }

    private mutating func advance() {
        if bytes[at] == 10 { line += 1 }
        at += 1
    }

    mutating func tokens() -> [Token] {
        while at < bytes.count {
            let byte = bytes[at]
            switch byte {
            case 10, 13, 32, 9:
                advance()
            case 47 where peek(1) == 47:  // //
                while at < bytes.count, bytes[at] != 10 { at += 1 }
            case 47 where peek(1) == 42:  // /* nested */
                skipBlockComment()
            case 34:  // "
                let start = line
                skipString(hashes: 0)
                out.append(Token(kind: .literal, line: start))
            case 35:  // #
                var hashes = 0
                while peek(hashes) == 35 { hashes += 1 }
                if peek(hashes) == 34 {
                    let start = line
                    at += hashes
                    skipString(hashes: hashes)
                    out.append(Token(kind: .literal, line: start))
                } else if peek(hashes) == 47 {
                    // An extended regex literal: `#/…/#`.
                    let start = line
                    at += hashes + 1
                    while at < bytes.count, !(bytes[at] == 47 && hasHashes(hashes, after: at + 1)) { advance() }
                    at = min(bytes.count, at + 1 + hashes)
                    out.append(Token(kind: .literal, line: start))
                } else if Self.isIdentifierStart(peek(1)) {
                    let start = at
                    at += 1
                    while at < bytes.count, Self.isIdentifierByte(bytes[at]) { at += 1 }
                    out.append(Token(kind: .word(String(decoding: bytes[start..<at], as: UTF8.self)), line: line))
                } else {
                    out.append(Token(kind: .punct(byte), line: line))
                    at += 1
                }
            case 96:  // `name`
                let start = at + 1
                at += 1
                while at < bytes.count, bytes[at] != 96, bytes[at] != 10 { at += 1 }
                out.append(Token(kind: .word(String(decoding: bytes[start..<at], as: UTF8.self)), line: line))
                if at < bytes.count, bytes[at] == 96 { at += 1 }
            case 48...57:
                while at < bytes.count, Self.isIdentifierByte(bytes[at]) || bytes[at] == 46 && (48...57).contains(peek(1)) {
                    at += 1
                }
                out.append(Token(kind: .literal, line: line))
            default:
                if Self.isIdentifierStart(byte) {
                    let start = at
                    while at < bytes.count, Self.isIdentifierByte(bytes[at]) { at += 1 }
                    out.append(Token(kind: .word(String(decoding: bytes[start..<at], as: UTF8.self)), line: line))
                } else {
                    out.append(Token(kind: .punct(byte), line: line))
                    at += 1
                }
            }
        }
        return out
    }

    private func hasHashes(_ count: Int, after index: Int) -> Bool {
        guard index + count <= bytes.count else { return false }
        return (0..<count).allSatisfy { bytes[index + $0] == 35 }
    }

    private mutating func skipBlockComment() {
        var depth = 0
        while at < bytes.count {
            if bytes[at] == 47, peek(1) == 42 {
                depth += 1
                at += 2
            } else if bytes[at] == 42, peek(1) == 47 {
                depth -= 1
                at += 2
                if depth == 0 { return }
            } else {
                advance()
            }
        }
    }

    /// From the opening quote; `hashes` for a raw string. Leaves `at` after
    /// the closing delimiter.
    private mutating func skipString(hashes: Int) {
        let multiline = peek() == 34 && peek(1) == 34 && peek(2) == 34
        at += multiline ? 3 : 1
        while at < bytes.count {
            let byte = bytes[at]
            if byte == 92, hasHashes(hashes, after: at + 1) {  // \ (or \# in a raw string)
                at += 1 + hashes
                if peek() == 40 {  // \( interpolation )
                    skipInterpolation()
                } else if at < bytes.count {
                    advance()
                }
                continue
            }
            if byte == 34 {
                let closes = multiline ? (peek(1) == 34 && peek(2) == 34) : true
                let quotes = multiline ? 3 : 1
                if closes, hasHashes(hashes, after: at + quotes) {
                    at += quotes + hashes
                    return
                }
            }
            // A single-line string ends at the line, closed or not, so one
            // unterminated quote cannot swallow the rest of the file.
            if byte == 10, !multiline { return }
            advance()
        }
    }

    /// From the `(` of `\(`: to its matching `)`, strings inside included.
    private mutating func skipInterpolation() {
        var depth = 0
        while at < bytes.count {
            let byte = bytes[at]
            if byte == 34 {
                skipString(hashes: 0)
                continue
            }
            if byte == 40 { depth += 1 }
            if byte == 41 {
                depth -= 1
                if depth == 0 {
                    at += 1
                    return
                }
            }
            advance()
        }
    }
}

// MARK: - Declarations

struct TestParser {
    private enum Scope {
        /// A type's body; `names` is what it adds to a test's path (an
        /// extension of `A.B` adds both).
        case type(names: [String], xctest: Bool, isProtocol: Bool)
        case function
        /// A closure, an accessor, a `switch` — nothing tests are declared in.
        case other
    }

    private enum Pending {
        case none
        case type(names: [String], xctest: Bool, isProtocol: Bool)
        case function
    }

    private static let typeKeywords: Set<String> = ["class", "struct", "enum", "actor", "extension", "protocol"]
    /// What can follow `class` when it is a modifier rather than a type.
    private static let notATypeName: Set<String> = [
        "func", "var", "let", "subscript", "init", "deinit", "override", "final", "static", "private",
        "public", "internal", "fileprivate", "open", "required", "convenience", "dynamic", "nonisolated",
        "mutating", "nonmutating", "lazy", "weak", "unowned", "typealias", "class", "struct", "enum",
        "protocol", "extension", "actor", "package",
    ]
    /// Words that start some other declaration: whatever attributes were
    /// collected belong to it, and a body-less `func` before it has ended.
    private static let otherDeclarations: Set<String> = [
        "var", "let", "init", "deinit", "subscript", "case", "typealias", "import", "associatedtype",
    ]

    private let tokens: [Token]
    private var at = 0
    private var scopes: [Scope] = []
    private var pending: Pending = .none
    private var attributes: [(name: String, line: Int)] = []
    private var isStatic = false
    private var found: [DiscoveredTest] = []
    /// `XCTestCase` subclasses declared in the file, by name. A class
    /// declared in another file is not known, so tests in an extension of
    /// it are not found.
    private(set) var xctestClasses: Set<String>

    init(tokens: [Token], xctestClasses: Set<String> = []) {
        self.tokens = tokens
        self.xctestClasses = xctestClasses
    }

    mutating func run() -> [DiscoveredTest] {
        while at < tokens.count {
            let token = tokens[at]
            switch token.kind {
            case .punct(123):  // {
                switch pending {
                case .type(let names, let xctest, let isProtocol):
                    scopes.append(.type(names: names, xctest: xctest, isProtocol: isProtocol))
                case .function: scopes.append(.function)
                case .none: scopes.append(.other)
                }
                pending = .none
                endDeclaration()
                at += 1
            case .punct(125):  // }
                if !scopes.isEmpty { scopes.removeLast() }
                pending = .none
                endDeclaration()
                at += 1
            case .punct(59):  // ;
                endDeclaration()
                at += 1
            case .punct(64):  // @
                attribute()
            case .word(let word):
                if word == "static" {
                    isStatic = true
                    at += 1
                } else if word == "class", !isTypeDeclaration() {
                    isStatic = true
                    at += 1
                } else if Self.typeKeywords.contains(word) {
                    typeDeclaration(word)
                } else if word == "func" {
                    function()
                } else if Self.otherDeclarations.contains(word) {
                    pending = .none
                    endDeclaration()
                    at += 1
                } else {
                    at += 1
                }
            default:
                at += 1
            }
        }
        return found
    }

    private mutating func endDeclaration() {
        attributes.removeAll()
        isStatic = false
    }

    private func isTypeDeclaration() -> Bool {
        guard at + 1 < tokens.count, let next = tokens[at + 1].word else { return false }
        return !Self.notATypeName.contains(next)
    }

    /// `@Name`, `@Module.Name`, with any `(arguments)` skipped.
    private mutating func attribute() {
        let line = tokens[at].line
        at += 1
        var name = ""
        while at < tokens.count, let word = tokens[at].word {
            name += word
            at += 1
            guard at + 1 < tokens.count, tokens[at].isPunct(46), tokens[at + 1].word != nil else { break }
            name += "."
            at += 1
        }
        attributes.append((name, line))
        if at < tokens.count, tokens[at].isPunct(40) { skipBalanced(open: 40, close: 41) }
    }

    /// From an opening bracket to just past its match.
    private mutating func skipBalanced(open: UInt8, close: UInt8) {
        var depth = 0
        while at < tokens.count {
            if tokens[at].isPunct(open) { depth += 1 }
            if tokens[at].isPunct(close) {
                depth -= 1
                if depth == 0 {
                    at += 1
                    return
                }
            }
            at += 1
        }
    }

    /// From the keyword to its `{` — left for `run` to open — or to whatever
    /// ends a declaration without a body.
    private mutating func typeDeclaration(_ keyword: String) {
        at += 1
        var names: [String] = []
        while at < tokens.count, let word = tokens[at].word {
            names.append(word)
            at += 1
            // An extension names a path: `extension A.B`.
            guard keyword == "extension", at + 1 < tokens.count, tokens[at].isPunct(46) else { break }
            at += 1
        }
        var xctest = false
        var angle = 0
        while at < tokens.count {
            let token = tokens[at]
            if token.isPunct(123) && angle == 0 { break }
            if token.isPunct(125) || token.isPunct(59) { break }
            if token.isPunct(60) { angle += 1 }
            if token.isPunct(62) { angle = max(0, angle - 1) }
            if token.word == "XCTestCase" { xctest = true }
            at += 1
        }
        let subclass = keyword == "class" && xctest
        if subclass, let name = names.last { xctestClasses.insert(name) }
        let extended = keyword == "extension" && names.last.map(xctestClasses.contains) == true
        pending = .type(names: names, xctest: subclass || extended, isProtocol: keyword == "protocol")
        endDeclaration()
    }

    private mutating func function() {
        let line = tokens[at].line
        let attributes = self.attributes
        let isStatic = self.isStatic
        endDeclaration()
        at += 1
        guard at < tokens.count else { return }
        let name = tokens[at].word ?? ""
        at += 1
        // Generic parameters, then the parameter list.
        if at < tokens.count, tokens[at].isPunct(60) { skipBalanced(open: 60, close: 62) }
        var labels: [String] = []
        if at < tokens.count, tokens[at].isPunct(40) {
            var depth = 0
            var expectLabel = true
            while at < tokens.count {
                let token = tokens[at]
                if token.isPunct(40) || token.isPunct(91) || token.isPunct(60) {
                    depth += 1
                    if depth == 1 { expectLabel = true }
                } else if token.isPunct(62), at > 0, tokens[at - 1].isPunct(45) {
                    // The `>` of `->` in a closure type: not a bracket.
                } else if token.isPunct(41) || token.isPunct(93) || token.isPunct(62) {
                    depth -= 1
                    if depth == 0 {
                        at += 1
                        break
                    }
                } else if depth == 1, token.isPunct(44) {
                    expectLabel = true
                } else if depth == 1, expectLabel {
                    if let word = token.word { labels.append(word) }
                    expectLabel = false
                }
                at += 1
            }
        }
        // To the body's `{`, or to what ends a body-less declaration.
        var hasBody = false
        while at < tokens.count {
            let token = tokens[at]
            if token.isPunct(123) { hasBody = true; break }
            if token.isPunct(125) || token.isPunct(59) || token.isPunct(64) { break }
            if let word = token.word,
               word == "func" || Self.typeKeywords.contains(word) || Self.otherDeclarations.contains(word) { break }
            at += 1
        }
        pending = hasBody ? .function : .none
        record(name: name, line: line, labels: labels, attributes: attributes, isStatic: isStatic)
    }

    private mutating func record(name: String, line: Int, labels: [String],
                                 attributes: [(name: String, line: Int)], isStatic: Bool) {
        var path: [String] = []
        var xctest = false
        for scope in scopes {
            switch scope {
            case .type(let names, let isXCTest, let isProtocol):
                if isProtocol { return }
                path += names
                xctest = xctest || isXCTest
            case .function, .other:
                // Declared inside a function or a closure: not a test.
                return
            }
        }
        if let test = attributes.first(where: { $0.name == "Test" || $0.name == "Testing.Test" }) {
            let signature = name + "(" + labels.map { $0 + ":" }.joined() + ")"
            found.append(DiscoveredTest(line: test.line, name: (path + [signature]).joined(separator: "/"),
                                        swiftTesting: true))
        } else if xctest, name.hasPrefix("test"), labels.isEmpty, !isStatic {
            found.append(DiscoveredTest(line: line, name: (path + [name]).joined(separator: "/"), swiftTesting: false))
        }
    }
}
