import Foundation
import Testing
@testable import LavaLSPCore

@Suite struct LavaLSPCoreTests {
    @Test func framingHandlesPartialReadsAndCoalescedMessages() throws {
        let first = Data(#"{"string":"𐐀"}"#.utf8)
        let second = Data(#"{"id":2}"#.utf8)
        let header = Data("cOnTeNt-LeNgTh: \(first.count)\r\nContent-Type: application/vscode-jsonrpc\r\n\r\n".utf8)
        let stream = header + first + LSPFramer.frame(second) + LSPFramer.frame(first)
        for split in 0...stream.count {
            var framing = LSPFramer()
            var received: [Data] = []
            try framing.append(Data(stream.prefix(split))) { received.append($0) }
            try framing.append(Data(stream.dropFirst(split))) { received.append($0) }
            #expect(received == [first, second, first])
        }

        var framing = LSPFramer()
        #expect(throws: LSPFramingError.invalidHeader) {
            try framing.append(Data("content-length: 5\r\nContent-Length: 9\r\n\r\n".utf8)) { _ in }
        }
    }

    @Test func positionsRoundTripAcrossGraphemesAndLineEndings() {
        let text = "A😀👩‍💻e\u{301}\r\nβ\n"
        for (encoding, columns) in [(PositionEncoding.utf8, [0, 1, 5, 16, 19, 0, 2, 0]),
                                    (.utf16, [0, 1, 3, 8, 10, 0, 1, 0])] {
            let map = DocumentPositions(text, encoding: encoding)
            #expect(map.lineCount == 3)
            #expect(map.characterCount == 7)
            for (offset, column) in columns.enumerated() {
                let position = LSPPosition(line: offset < 5 ? 0 : (offset < 7 ? 1 : 2), character: column)
                #expect(map.position(atCharacterOffset: offset) == position)
                #expect(map.characterOffset(at: position) == offset)
            }
            let middle = LSPPosition(line: 0, character: 2)
            #expect(map.characterOffset(at: middle) == 1)
            #expect(map.characterOffset(at: middle, roundingUp: true) == 2)
            #expect(map.characterOffset(at: .init(line: 0, character: 100)) == 4)
            #expect(map.characterOffset(at: .init(line: 99, character: 0)) == nil)
        }
        #expect(DocumentPositions("").position(atCharacterOffset: 0) == .init(line: 0, character: 0))
        #expect(DocumentPositions("x\ry").lineCount == 1)
        let ascii = DocumentPositions("ab\r\ncd\n")
        #expect(ascii.characterOffset(at: .init(line: 0, character: 9)) == 2)
        #expect(ascii.characterOffset(at: .init(line: 1, character: 1)) == 4)
        #expect(ascii.position(atCharacterOffset: 5) == .init(line: 1, character: 2))
    }

    /// The line table is built from bytes; every Character offset it reports
    /// must be the one a walk by Character gives.
    @Test func positionsAgreeWithACharacterWalk() {
        let texts = ["", "\n", "\r\n", "\r", "a\r", "a\r\n", "ab\r\ncd", "x\r\r\ny",
                     "e\u{301}\n\u{301}x", "😀\r\n👩‍💻\n", "\n\n", "abc", "\r\u{301}\n",
                     "A😀👩‍💻e\u{301}\r\nβ\n", "plain\nascii\r\nlines\n"]
        for text in texts {
            var expected: [Int] = []
            for (offset, index) in zip(0..., text.indices) where text[index] == "\n" || text[index] == "\r\n" {
                expected.append(offset + 1)
                _ = index
            }
            let map = DocumentPositions(text)
            #expect(map.characterCount == text.count, "\(Array(text.unicodeScalars))")
            #expect(map.lineCount == expected.count + 1, "\(Array(text.unicodeScalars))")
            for (line, offset) in zip(1..., expected) {
                #expect(map.characterOffset(at: LSPPosition(line: line, character: 0)) == offset,
                        "\(Array(text.unicodeScalars)) line \(line)")
            }
            for offset in 0...text.count {
                let position = map.position(atCharacterOffset: offset)
                #expect(position.flatMap { map.characterOffset(at: $0) } == offset)
            }
        }
    }

    @Test func incrementalChangePreservesExactText() throws {
        let old = "a\r\n😀old👩‍💻\nend"
        let new = "a\r\n😀new\r\n👩‍💻\nend"
        for (encoding, start) in [(PositionEncoding.utf8, 4), (.utf16, 2)] {
            let edit = try #require(IncrementalChange.between(old, and: new, encoding: encoding))
            #expect(edit.range.start == .init(line: 1, character: start))
            #expect(edit.range.end == .init(line: 1, character: start + 3))
            #expect(edit.text == "new\r\n")
        }
        #expect(IncrementalChange.between(old, and: old) == nil)
        let accent = try #require(IncrementalChange.between("é", and: "e\u{301}"))
        #expect(accent.range.end.character == 1)
        #expect(Array(accent.text.utf8) == [101, 204, 129])
        let insertion = try #require(IncrementalChange.between("a\n", and: "a\nb"))
        #expect(insertion.range.start == .init(line: 1, character: 0))
        #expect(insertion.range.end == insertion.range.start)
        let deletion = try #require(IncrementalChange.between("aa", and: "a"))
        #expect(deletion.range.start.character == 1)
        #expect(deletion.range.end.character == 2)
        #expect(deletion.text.isEmpty)
        // Bytes agree past a boundary only one side has: the combining mark
        // joins the `e` in the new text, so the `e` is part of the change.
        let joined = try #require(IncrementalChange.between("ae", and: "ae\u{301}", encoding: .utf8))
        #expect(joined.range.start.character == 1)
        #expect(joined.range.end.character == 2)
        #expect(joined.text == "e\u{301}")
        // And the same at the end: a shared combining mark is not a shared suffix.
        let mark = try #require(IncrementalChange.between("ab\u{301}", and: "ac\u{301}", encoding: .utf8))
        #expect(mark.range.start.character == 1)
        #expect(mark.range.end.character == 4)
        #expect(mark.text == "c\u{301}")
    }

    @Test func semanticTokensDecodeApplyDeltaAndShift() throws {
        let legend = SemanticTokenLegend(tokenTypes: ["variable", "function"], tokenModifiers: ["readonly", "static"])
        let snapshot = SemanticTokensSnapshot(resultId: "one", data: [
            0, 1, 2, 0, 1, 0, 4, 3, 1, 3, 2, 7, 4, 0, 0,
        ])
        let updated = try snapshot.applying([
            .init(start: 11, deleteCount: 1, data: [8]),
            .init(start: 6, deleteCount: 1, data: [5]),
            .init(start: 15, deleteCount: 0, data: [1, 2, 1, 1, 0]),
        ], resultId: "two")
        #expect(updated.resultId == "two")
        let tokens = try legend.decode(updated.data)
        #expect(tokens.map(\.line) == [0, 0, 2, 3])
        #expect(tokens.map(\.start) == [1, 6, 8, 2])
        #expect(tokens[1].type == "function")
        #expect(tokens[1].modifiers == ["readonly", "static"])
        let change = IncrementalChange(range: .init(start: .init(line: 0, character: 3),
                                                     end: .init(line: 2, character: 6)),
                                       text: "x\r\n😀")
        let shifted = SemanticToken.shifting(tokens, for: change, encoding: .utf8)
        #expect(shifted.map(\.line) == [0, 1, 2])
        #expect(shifted.map(\.start) == [1, 6, 2])
        #expect(shifted.map(\.length) == [2, 4, 1])
        let insert = IncrementalChange(range: .init(start: .init(line: 0, character: 2),
                                                     end: .init(line: 0, character: 2)), text: "😀")
        #expect(SemanticToken.shifting(tokens, for: insert, encoding: .utf16).map(\.start) == [8, 8, 2])
        #expect(throws: SemanticTokensError.invalidDelta) {
            try snapshot.applying([.init(start: 14, deleteCount: 2)], resultId: nil)
        }
        #expect(throws: SemanticTokensError.invalidData) { try legend.decode([0, 0, 1, 8, 0]) }
    }

    @Test func definitionNormalizesAllResultShapes() throws {
        let range = #"{"start":{"line":1,"character":2},"end":{"line":1,"character":4}}"#
        let location = #"{"uri":"file:///main.swift","range":\#(range)}"#
        let link = #"[{"targetUri":"file:///main.swift","targetRange":{"start":{"line":0,"character":0},"end":{"line":2,"character":0}},"targetSelectionRange":\#(range)}]"#
        let expected = LSPLocation(uri: "file:///main.swift",
                                   range: .init(start: .init(line: 1, character: 2), end: .init(line: 1, character: 4)))
        for result in [location, "[\(location)]", link] {
            #expect(try decode(DefinitionResult.self, result).locations == [expected])
        }
        #expect(try decode(DefinitionResult.self, "null").locations.isEmpty)
    }

    @Test func hoverAndCompletionDecodeTheirWireVariants() throws {
        let hover = try decode(LSPHover.self, #"{"contents":[{"language":"swift","value":"let a = 1"},"**value** defined in [file](file:///a)"]}"#)
        #expect(hover.contents.map(\.text) == ["let a = 1", "value defined in file"])
        #expect(hover.contents.map(\.language) == ["swift", nil])
        let markdown = try decode(LSPHover.self, #"{"contents":{"kind":"markdown","value":"```cpp\nint x = a * b;\n```\nThe `value`."}}"#)
        #expect(markdown.contents.first?.language == "cpp")
        #expect(markdown.contents.first?.text == "int x = a * b;\nThe value.")
        let list = try decode(CompletionResult.self, #"{"isIncomplete":true,"items":[{"label":"word","sortText":"1","filterText":"w","textEdit":{"newText":"word","range":{"start":{"line":0,"character":0},"end":{"line":0,"character":1}}}}]}"#)
        #expect(list.isIncomplete)
        #expect(list.items.first?.textEdit?.newText == "word")
        #expect(list.items.first?.textEdit?.replace.end.character == 1)
        let items = try decode(CompletionResult.self, #"[{"label":"word","kind":6,"insertText":"a"}]"#)
        #expect(items.items.first?.insertText == "a")
        #expect(items.items.first?.kind == 6)
    }

    @Test func configSelectsNearestMarkerOrWorkspace() async throws {
        let workspace = try temporaryWorkspace()
        defer { try? FileManager.default.removeItem(at: workspace) }
        let nested = workspace.appendingPathComponent("nested")
        let source = nested.appendingPathComponent("src")
        try FileManager.default.createDirectory(at: source, withIntermediateDirectories: true)
        try Data().write(to: workspace.appendingPathComponent("Package.swift"))
        try Data().write(to: nested.appendingPathComponent("Package.swift"))
        let file = source.appendingPathComponent("main.swift")
        let config = LanguageServerConfig(name: "Swift", command: ["sourcekit-lsp"], languages: ["swift"],
                                          rootMarkers: ["Package.swift"])
        let selected = await LanguageServerConfig.select(for: file, in: workspace, configs: [config])
        #expect(selected?.root.path == nested.path)
        let noMatch = await LanguageServerConfig.select(for: file, in: workspace, configs: [config], language: "text")
        #expect(noMatch == nil)
        var fallback = config
        fallback.rootMarkers = []
        let defaultRoot = await LanguageServerConfig.select(for: file, in: workspace, configs: [fallback])
        #expect(defaultRoot?.root == workspace)
    }

    /// Markers are looked for only through the files given — for a remote
    /// folder, the host's — and never on this machine's disk.
    @Test func selectionReadsMarkersThroughTheGivenFiles() async throws {
        let root = URL(fileURLWithPath: "/remote/project")
        let present: Set<String> = ["/remote/project/nested/Package.swift"]
        let files = ServerFiles(exists: { present.contains($0.path) }, modified: { _ in nil }, read: { _ in nil })
        let config = LanguageServerConfig(name: "Swift", command: ["sourcekit-lsp"], languages: ["swift"],
                                          rootMarkers: ["Package.swift"])
        let selected = await LanguageServerConfig.select(
            for: root.appendingPathComponent("nested/src/main.swift"), in: root, configs: [config], files: files)
        #expect(selected?.root.path == "/remote/project/nested")
    }

    /// `choose` says why: warming leaves out files only a guess would serve.
    @Test func choosingSaysWhy() {
        let root = URL(fileURLWithPath: "/remote/project")
        let present: Set<String> = ["/remote/project/Package.swift"]
        let files = ServerFiles(exists: { present.contains($0.path) }, modified: { _ in nil }, read: { _ in nil })
        let swift = LanguageServerConfig(name: "Swift", command: ["sourcekit-lsp"], languages: ["swift"],
                                         rootMarkers: ["Package.swift"])
        let python = LanguageServerConfig(name: "pylsp", command: ["pylsp"], languages: ["python"],
                                          rootMarkers: ["pyproject.toml"])
        let marked = LanguageServerConfig.choose(for: root.appendingPathComponent("Sources/a.swift"), in: root,
                                                 configs: [swift, python], files: files)
        #expect(marked?.reason == .marker)
        let guessed = LanguageServerConfig.choose(for: root.appendingPathComponent("tools/a.py"), in: root,
                                                  configs: [swift, python], language: "python", files: files)
        #expect(guessed?.reason == .fallback)
    }

    /// The two C-family servers, as the editor's defaults configure them.
    private var cFamily: [LanguageServerConfig] {
        [
            LanguageServerConfig(name: "clangd", command: ["clangd"], languages: ["c", "cpp", "objective-c"],
                                 rootMarkers: ["compile_commands.json", "build/compile_commands.json",
                                               "compile_flags.txt", ".git"]),
            LanguageServerConfig(name: "sourcekit-lsp", command: ["sourcekit-lsp"],
                                 languages: ["swift", "c", "cpp", "objective-c"],
                                 rootMarkers: ["Package.swift", ".git"]),
        ]
    }

    /// This repository's shape: a SwiftPM package whose C targets meson's
    /// compile database does not list, beside C++ it does.
    @Test func cFilesGoWhereTheirBuildSettingsAre() async throws {
        let root = try temporaryWorkspace()
        defer { try? FileManager.default.removeItem(at: root) }
        let files = FileManager.default
        for folder in [".git", "build", "Sources/CPulse/include", "canvas/src/render", "compositor/src"] {
            try files.createDirectory(at: root.appendingPathComponent(folder), withIntermediateDirectories: true)
        }
        try Data().write(to: root.appendingPathComponent("Package.swift"))
        let database = """
        [{"directory": "\(root.path)/build", "file": "../canvas/src/render/quad.cpp", "command": "c++"},
         {"directory": "\(root.path)/build", "file": "\(root.path)/compositor/src/main.cpp", "command": "c++"}]
        """
        try Data(database.utf8).write(to: root.appendingPathComponent("build/compile_commands.json"))
        func server(_ path: String) async -> String? {
            // As the editor names them: a header is C++ to a server.
            let language = path.hasSuffix(".c") ? "c" : "cpp"
            return await LanguageServerConfig.select(for: root.appendingPathComponent(path), in: root,
                                                     configs: cFamily, language: language)?.config.name
        }
        // In the package, listed nowhere: the package's server.
        #expect(await server("Sources/CPulse/lava_pulse.c") == "sourcekit-lsp")
        #expect(await server("Sources/CPulse/include/lava_pulse.h") == "sourcekit-lsp")
        // Listed by the build that compiles it, and its headers beside it.
        #expect(await server("canvas/src/render/quad.cpp") == "clangd")
        #expect(await server("canvas/src/render/quad.hpp") == "clangd")
        #expect(await server("compositor/src/main.cpp") == "clangd")
        let selected = await LanguageServerConfig.select(
            for: root.appendingPathComponent("compositor/src/main.cpp"), in: root, configs: cFamily)
        #expect(selected?.root.standardizedFileURL.path == root.standardizedFileURL.path)
    }

    @Test func plainCWithoutAPackageStaysWithClangd() async throws {
        let root = try temporaryWorkspace()
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent(".git"), withIntermediateDirectories: true)
        let selected = await LanguageServerConfig.select(for: root.appendingPathComponent("main.c"), in: root,
                                                         configs: cFamily)
        #expect(selected?.config.name == "clangd")
    }

    private func decode<T: Decodable>(_ type: T.Type, _ json: String) throws -> T {
        try JSONDecoder().decode(type, from: Data(json.utf8))
    }
}

func temporaryWorkspace() throws -> URL {
    let directory = FileManager.default.temporaryDirectory.appendingPathComponent("LavaLSP-\(UUID())", isDirectory: true)
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false)
    // Links resolved, as language servers report files: macOS keeps temporary
    // ones under /var, a link to /private/var.
    guard let resolved = realpath(directory.path, nil) else { return directory }
    defer { free(resolved) }
    return URL(fileURLWithPath: String(cString: resolved), isDirectory: true)
}
