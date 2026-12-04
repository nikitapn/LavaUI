import Foundation
import LavaEditorSyntax
import XCTest
@testable import LavaEditorApp

/// Languages an extension declares in its manifest (`DeclaredLanguage`).
final class DeclaredLanguageTests: XCTestCase {
    private var scratch: URL!
    private var savedXDGData: String?

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-declared-language-\(UUID().uuidString)", isDirectory: true)
        savedXDGData = ProcessInfo.processInfo.environment["XDG_DATA_HOME"]
        setenv("XDG_DATA_HOME", scratch.path, 1)
    }

    override func tearDownWithError() throws {
        DeclaredLanguages.install([])
        if let savedXDGData { setenv("XDG_DATA_HOME", savedXDGData, 1) } else { unsetenv("XDG_DATA_HOME") }
        try? FileManager.default.removeItem(at: scratch)
        try super.tearDownWithError()
    }

    private func installLanguage(_ id: String, manifest: String) throws {
        let bundle = ExtensionCatalog.directory.appendingPathComponent(id, isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
    }

    /// An extension of languages alone: the files it names are in that
    /// language, coloured by its table, and no longer plain text — but a
    /// suffix the editor knows stays the editor's.
    func testADeclaredLanguageTakesWhatWouldBePlainText() throws {
        try installLanguage("shaders", manifest: """
            {"schemaVersion": 1, "id": "shaders", "languages": [{
              "id": "glsl", "title": "GLSL", "fileExtensions": ["frag", ".VERT", "c"], "fileNames": ["Shaders.list"],
              "lineComment": "//", "blockComment": ["/*", "*/"], "keywords": ["uniform"], "types": ["vec4"],
              "indentation": "braces"}]}
            """)
        let catalog = ExtensionCatalog.discover()
        defer { DeclaredLanguages.install([]) }
        XCTAssertEqual(catalog.errors, [])
        XCTAssertEqual(catalog.commands.count, 0)
        let frag = Language.of(URL(fileURLWithPath: "/p/blur.frag"))
        XCTAssertEqual(frag.rawValue, "glsl")
        XCTAssertEqual(frag.title, "GLSL")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/Blur.vert")).rawValue, "glsl", "suffixes are case-blind")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/shaders.list")).rawValue, "glsl", "a file name")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/main.c")), .c, "the editor keeps its own")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/notes.txt")), .plain)
        XCTAssertTrue(frag.highlighter.identity.hasPrefix("lexer:declared:glsl:"))
        if case .braces = frag.indentation(using: SyntaxDocument(), url: nil) {} else { XCTFail("braces") }

        // A command can match the language by id.
        let command = try JSONDecoder().decode(ExtensionCommand.self, from: Data(
            #"{"id": "check", "title": "Check", "kind": "documentActions", "languages": ["glsl"]}"#.utf8))
        XCTAssertTrue(command.matches(language: frag.rawValue, url: URL(fileURLWithPath: "/p/blur.frag")))

        // Uninstalled, the files are plain again.
        try FileManager.default.removeItem(at: ExtensionCatalog.directory.appendingPathComponent("shaders"))
        _ = ExtensionCatalog.discover()
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/blur.frag")), .plain)
    }

    func testADeclaredLanguageIsChecked() throws {
        try installLanguage("a", manifest: #"{"schemaVersion": 1, "id": "a", "languages": [{"id": "swift", "title": "S", "fileExtensions": ["s"]}]}"#)
        try installLanguage("b", manifest: #"{"schemaVersion": 1, "id": "b", "languages": [{"id": "x", "title": "X"}]}"#)
        try installLanguage("c", manifest: #"{"schemaVersion": 1, "id": "c", "languages": [{"id": "y", "title": "Y", "fileExtensions": ["y"], "indentation": "tabs"}]}"#)
        try installLanguage("d", manifest: #"{"schemaVersion": 1, "id": "d", "languages": [{"id": "z1", "title": "Z1", "fileExtensions": ["z"]}]}"#)
        try installLanguage("e", manifest: #"{"schemaVersion": 1, "id": "e", "languages": [{"id": "z2", "title": "Z2", "fileExtensions": ["z", "zz"]}]}"#)
        let catalog = ExtensionCatalog.discover()
        defer { DeclaredLanguages.install([]) }
        let errors = catalog.errors.joined(separator: "\n")
        XCTAssertTrue(errors.contains("a: language swift: the editor has a language of that id already."), errors)
        XCTAssertTrue(errors.contains("b: language x: it takes at least one file extension or file name."), errors)
        XCTAssertTrue(errors.contains("c: language y: indentation is"), errors)
        XCTAssertTrue(errors.contains("e: .z stays Z1 (d), not Z2."), errors)
        XCTAssertEqual(catalog.languages.map(\.id), ["z1", "z2"])
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/a.z")).rawValue, "z1")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/a.zz")).rawValue, "z2")
    }
}

/// An extension's hover speaks UTF-8 bytes; the editor, characters.
final class ExtensionHoverOffsetTests: XCTestCase {
    func testOffsetsConvertAcrossMultibyteText() {
        let text = "// ü → x\nvec4 c = texture(t, uv);"
        // "// ü → x\n" is 9 characters and 12 bytes: ü is 2 bytes, → is 3.
        let character = text.distance(from: text.startIndex, to: text.range(of: "texture")!.lowerBound)
        XCTAssertEqual(character, 18)
        XCTAssertEqual(EditorSession.utf8Offset(ofCharacter: character, in: text), 21)
        XCTAssertEqual(EditorSession.characterRange(ofBytes: 21..<28, in: text), 18..<25)
        XCTAssertNil(EditorSession.characterRange(ofBytes: 4..<5, in: text), "inside ü")
        XCTAssertNil(EditorSession.characterRange(ofBytes: 22..<999, in: text), "past the end")
        XCTAssertNil(EditorSession.utf8Offset(ofCharacter: 999, in: text))
    }
}
