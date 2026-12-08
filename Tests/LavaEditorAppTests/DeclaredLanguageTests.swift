import Foundation
import LavaEditorSyntax
import LavaText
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

    /// The GN example's manifest (`Examples/GN`): its language loads and colours.
    func testTheGNExampleColoursABuildFile() throws {
        let example = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .appendingPathComponent("../../Examples/GN/extension.json").standardizedFileURL
        try installLanguage("examples.gn", manifest: String(contentsOf: example, encoding: .utf8))
        // Its language server is a model; the colours here need none of it.
        try Data([0x00, 0x61, 0x73, 0x6D]).write(
            to: ExtensionCatalog.directory.appendingPathComponent("examples.gn/model.wasm"))
        let catalog = ExtensionCatalog.discover()
        defer { DeclaredLanguages.install([]) }
        XCTAssertEqual(catalog.errors, [])
        for name in ["BUILD.gn", "toolchain.gni", ".gn"] {
            XCTAssertEqual(Language.of(URL(fileURLWithPath: "/src/\(name)")).rawValue, "gn", name)
        }
        let gn = Language.of(URL(fileURLWithPath: "/src/BUILD.gn"))
        let line = #"if (is_linux) { static_library(target_name) { sources += [ "a.cc" ] } }  # note"#
        let (spans, _) = gn.highlighter.highlight(line, state: gn.highlighter.initialState)
        func style(of word: String) -> String? {
            let start = line.distance(from: line.startIndex, to: line.range(of: word)!.lowerBound)
            return spans.first { $0.range.contains(start) }.flatMap { HighlightName.name(at: $0.styleIndex) }
        }
        XCTAssertEqual(style(of: "if"), "keyword")
        XCTAssertEqual(style(of: "static_library"), "type")
        XCTAssertNotNil(style(of: "target_name"))
        XCTAssertNotNil(style(of: "sources"))
        XCTAssertEqual(style(of: "\"a.cc\""), "string")
        XCTAssertEqual(style(of: "# note"), "comment")
        XCTAssertNil(style(of: "is_linux"), "an argument of the build's own is plain")
    }

    /// meson.build is Python to the editor until an extension declares
    /// Meson, which then takes it.
    func testAnExtensionTakesMesonBuildFromThePythonFallback() throws {
        let build = URL(fileURLWithPath: "/p/meson.build")
        XCTAssertEqual(Language.of(build), .python)
        let example = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .appendingPathComponent("../../Examples/Meson/extension.json").standardizedFileURL
        try installLanguage("examples.meson", manifest: String(contentsOf: example, encoding: .utf8))
        try Data([0x00, 0x61, 0x73, 0x6D]).write(
            to: ExtensionCatalog.directory.appendingPathComponent("examples.meson/model.wasm"))
        let catalog = ExtensionCatalog.discover()
        defer { DeclaredLanguages.install([]) }
        XCTAssertEqual(catalog.errors, [])
        XCTAssertEqual(Language.of(build).rawValue, "meson")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/meson_options.txt")).rawValue, "meson")
        let meson = Language.of(build)
        let line = "if host_machine.system() == 'linux'  # note"
        let (spans, _) = meson.highlighter.highlight(line, state: meson.highlighter.initialState)
        func style(of word: String) -> String? {
            let start = line.distance(from: line.startIndex, to: line.range(of: word)!.lowerBound)
            return spans.first { $0.range.contains(start) }.flatMap { HighlightName.name(at: $0.styleIndex) }
        }
        XCTAssertEqual(style(of: "if"), "keyword")
        XCTAssertNotNil(style(of: "host_machine"))
        XCTAssertEqual(style(of: "'linux'"), "string")
        XCTAssertEqual(style(of: "# note"), "comment")
    }

    /// The CMake example's manifest: CMakeLists.txt and .cmake files.
    func testTheCMakeExampleColoursAListsFile() throws {
        let example = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .appendingPathComponent("../../Examples/CMake/extension.json").standardizedFileURL
        try installLanguage("examples.cmake", manifest: String(contentsOf: example, encoding: .utf8))
        try Data([0x00, 0x61, 0x73, 0x6D]).write(
            to: ExtensionCatalog.directory.appendingPathComponent("examples.cmake/model.wasm"))
        let catalog = ExtensionCatalog.discover()
        defer { DeclaredLanguages.install([]) }
        XCTAssertEqual(catalog.errors, [])
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/CMakeLists.txt")).rawValue, "cmake")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/cmake/Helpers.cmake")).rawValue, "cmake")
        XCTAssertEqual(Language.of(URL(fileURLWithPath: "/p/notes.txt")), .plain)
        let cmake = Language.of(URL(fileURLWithPath: "/p/CMakeLists.txt"))
        let line = #"target_link_libraries(app PRIVATE "${LIBS}")  # note"#
        let (spans, _) = cmake.highlighter.highlight(line, state: cmake.highlighter.initialState)
        func style(of word: String) -> String? {
            let start = line.distance(from: line.startIndex, to: line.range(of: word)!.lowerBound)
            return spans.first { $0.range.contains(start) }.flatMap { HighlightName.name(at: $0.styleIndex) }
        }
        XCTAssertNotNil(style(of: "target_link_libraries"))
        XCTAssertEqual(style(of: "PRIVATE"), "keyword")
        XCTAssertEqual(style(of: "\"${LIBS}\""), "string")
        XCTAssertEqual(style(of: "# note"), "comment")
        XCTAssertNil(style(of: "app"))

        // A path is one argument: the `include` in it is not the command.
        for path in ["  include/nprpc_base_ext.hpp", "  ${ROOT}/include", "  src/install.cpp"] {
            let (pathSpans, _) = cmake.highlighter.highlight(path, state: cmake.highlighter.initialState)
            XCTAssertFalse(pathSpans.contains { HighlightName.name(at: $0.styleIndex)?.hasPrefix("function") == true },
                           "\(path): \(pathSpans)")
        }
        let (call, _) = cmake.highlighter.highlight("include(GNUInstallDirs)", state: cmake.highlighter.initialState)
        XCTAssertEqual(call.first?.range, 0..<7, "the command itself still is")
    }
}
