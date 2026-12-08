import Foundation
import LavaBinaryCoding
import LavaEditorSettings
import LavaExtensionProtocol
import LavaLSPCore
import LavaLanguageServer
import LavaModelGuest
import LavaModelRuntime
import XCTest
@testable import LavaEditorApp

/// Manifest `languageServers` entries (native commands and `"server": "model"`)
/// and running a guest `LanguageServer` through `ModelCommands` and `LSPClient`.
final class ExtensionLanguageServerTests: XCTestCase {
    private var scratch: URL!
    private var savedXDGData: String?

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-ext-lsp-\(UUID().uuidString)", isDirectory: true)
        savedXDGData = ProcessInfo.processInfo.environment["XDG_DATA_HOME"]
        setenv("XDG_DATA_HOME", scratch.path, 1)
    }

    override func tearDownWithError() throws {
        DeclaredLanguages.install([])
        if let savedXDGData { setenv("XDG_DATA_HOME", savedXDGData, 1) } else { unsetenv("XDG_DATA_HOME") }
        try? FileManager.default.removeItem(at: scratch)
        try super.tearDownWithError()
    }

    @discardableResult
    private func install(_ id: String, manifest: String, model: Bool = false) throws -> URL {
        let bundle = ExtensionCatalog.directory.appendingPathComponent(id, isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
        if model {
            try Data([0x00, 0x61, 0x73, 0x6D]).write(to: bundle.appendingPathComponent("model.wasm"))
        }
        return bundle
    }

    func testManifestLanguageServersValidateAndMergeAfterUserSettings() throws {
        try install("a-native", manifest: """
            {"schemaVersion": 1, "id": "a-native", "languageServers": [{
              "name": "pyright", "languages": ["Python"], "command": ["pyright-langserver", "--stdio"],
              "rootMarkers": ["pyproject.toml"], "initializationOptions": {"strict": true}
            }]}
            """)
        try install("b-model", manifest: """
            {"schemaVersion": 1, "id": "b-model", "model": "model.wasm",
             "languages": [{"id": "glsl", "title": "GLSL", "fileExtensions": ["frag"]}],
             "languageServers": [{"name": "glsl", "languages": ["glsl"], "server": "model"}]}
            """, model: true)
        // Duplicate server name across extensions stays with the first.
        try install("c-dup", manifest: """
            {"schemaVersion": 1, "id": "c-dup", "languageServers": [
              {"name": "pyright", "languages": ["python"], "command": ["other"]}
            ]}
            """)
        // Invalid: both command and server, and missing model.wasm.
        try install("d-bad", manifest: """
            {"schemaVersion": 1, "id": "d-bad", "languageServers": [
              {"name": "bad", "languages": ["glsl"], "server": "model"}
            ]}
            """)

        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(catalog.languageServers.map(\.name), ["pyright", "glsl"])
        XCTAssertEqual(catalog.languageServers[0].languages, ["python"])
        XCTAssertEqual(catalog.languageServers[0].rootMarkers, ["pyproject.toml"])
        XCTAssertEqual(catalog.languageServers[0].initializationOptions, .object(["strict": .bool(true)]))
        XCTAssertTrue(ModelLanguageServerCommand.parse(catalog.languageServers[1].config().command) != nil)
        XCTAssertTrue(catalog.errors.contains { $0.contains("c-dup: language server pyright stays a-native's.") },
                      "\(catalog.errors)")
        XCTAssertTrue(catalog.errors.contains { $0.hasPrefix("d-bad:") }, "\(catalog.errors)")

        // LanguageServers.languageID recognizes declared languages while keeping C/C++ distinct.
        XCTAssertEqual(LanguageServers.languageID(for: URL(fileURLWithPath: "/p/blur.frag")), "glsl")
        XCTAssertEqual(LanguageServers.languageID(for: URL(fileURLWithPath: "/p/main.py")), "python")
        XCTAssertEqual(LanguageServers.languageID(for: URL(fileURLWithPath: "/p/a.c")), "c")
        XCTAssertEqual(LanguageServers.languageID(for: URL(fileURLWithPath: "/p/a.hpp")), "cpp")
        XCTAssertNil(LanguageServers.languageID(for: URL(fileURLWithPath: "/p/notes.txt")))

        // User lsp.servers wins on a name clash — even when disabled in settings.
        let userDoc = try SettingsDocument.parse(
            Data(#"{"lsp": {"servers": {"pyright": {"enabled": false}}}}"#.utf8),
            at: scratch.appendingPathComponent("editor.json")
        )
        let settings = EditorSettings(user: userDoc)
        let merged = LanguageServerConfig.from(settings, extensions: catalog.languageServers)
        XCTAssertFalse(merged.contains { $0.name == "pyright" }, "user disabled pyright must win")
        XCTAssertTrue(merged.contains { $0.name == "glsl" })
    }

    func testTypeScriptAndJavaScriptLanguageIDs() {
        for (suffixes, language) in [
            (["ts", "mts", "cts"], "typescript"),
            (["tsx"], "typescriptreact"),
            (["js", "mjs", "cjs"], "javascript"),
            (["jsx"], "javascriptreact"),
        ] {
            for suffix in suffixes {
                let file = URL(fileURLWithPath: "/project/file.\(suffix)")
                XCTAssertEqual(LanguageServers.languageID(for: file), language)
                XCTAssertEqual(Language.of(file), .javascript)
            }
        }
    }

    func testModelBackedLanguageServerThroughLSPClient() throws {
        let modelRuntime = InProcessModelLanguageServerRuntime { _ in
            var features = LavaLanguageServer.LanguageServer.Features()
            features.hover = { document, offset in
                let line = document.line(0)
                guard line.contains(offset) else { return nil }
                return Hover(contents: .markdown("```glsl\nvec4 texture(sampler2D, vec2)\n```\nSamples a texture."),
                             range: document.range(line))
            }
            features.diagnostics = { document in
                [LavaLanguageServer.LSPDiagnostic(
                    range: document.range(0..<min(4, document.text.utf8.count)),
                    severity: .error, source: "glsl", message: "bad shader"
                )]
            }
            return LavaLanguageServer.LanguageServer(name: "glsl", features: features)
        }

        let log = ExtensionLogSink(files: nil)
        let models = ModelCommands(runtime: modelRuntime, log: log, actions: { _, _ in })
        defer { models.stopAll() }

        let processes = ModelLanguageServerProcesses(base: LocalWorkspaceProcesses(), models: models)
        let module = URL(fileURLWithPath: "/ext/glsl/model.wasm")
        let config = LanguageServerConfig(
            name: "glsl",
            command: ModelLanguageServerCommand.encode(extensionID: "glsl", name: "glsl", module: module),
            languages: ["glsl"]
        )

        let events = EventBox()
        let client = LSPClient(
            config: config, root: URL(fileURLWithPath: "/work"),
            processes: processes, onEvent: events.add
        )
        client.start()

        wait("server initialized") { events.capabilities != nil }
        XCTAssertEqual(events.capabilities?.positionEncoding, .utf8)

        let uri = "file:///work/blur.frag"
        client.didOpen(uri: uri, languageID: "glsl", text: "vec4 c = texture(t, uv);\n")

        let hover: LSPHover? = try waitReply {
            client.hover(uri: uri, at: LavaLSPCore.LSPPosition(line: 0, character: 10), completion: $0)
        }
        let lines = HoverPresentation.lines(try XCTUnwrap(hover)).map(\.text)
        XCTAssertEqual(lines.first, "vec4 texture(sampler2D, vec2)")
        XCTAssertTrue(lines.contains("Samples a texture."), "\(lines)")

        wait("diagnostics published") { !events.diagnostics.isEmpty }
        XCTAssertEqual(events.diagnostics.last?.diagnostics.first?.message, "bad shader")

        let stopped = DispatchSemaphore(value: 0)
        client.stop(timeout: 3) { stopped.signal() }
        XCTAssertEqual(stopped.wait(timeout: .now() + 3), .success, "clean shutdown via exit notice")
    }

    func testRealGLSLModelWasmAnswersLSPHover() throws {
        let repoRoot = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
        let wasm = repoRoot.appendingPathComponent("Examples/GLSL/model.wasm")
        try XCTSkipUnless(FileManager.default.fileExists(atPath: wasm.path),
                          "Examples/GLSL/model.wasm not built")

        let log = ExtensionLogSink(files: nil)
        let models = ModelCommands(runtime: LocalWorkspaceExtensions(), log: log, actions: { _, _ in })
        defer { models.stopAll() }

        let processes = ModelLanguageServerProcesses(base: LocalWorkspaceProcesses(), models: models)
        let config = LanguageServerConfig(
            name: "glsl",
            command: ModelLanguageServerCommand.encode(extensionID: "glsl", name: "glsl", module: wasm),
            languages: ["glsl"]
        )

        let events = EventBox()
        let client = LSPClient(
            config: config, root: scratch,
            processes: processes, onEvent: events.add
        )
        client.start()

        wait("GLSL WASI model initialized", timeout: 25) { events.capabilities != nil }
        XCTAssertEqual(events.capabilities?.positionEncoding, .utf8)
        XCTAssertTrue(events.capabilities?.supportsSemanticTokensFull == true)

        // Write an included helper file into the workspace so #include & cross-file definition work.
        try FileManager.default.createDirectory(at: scratch, withIntermediateDirectories: true)
        let helperURL = scratch.appendingPathComponent("helper.glsl")
        try Data("struct Material { vec3 albedo; };\nfloat helperFn(Material m) { return m.albedo.x; }\n".utf8)
            .write(to: helperURL)

        let shader = """
        #include "helper.glsl"
        float localFn(float x) { return x * 2.0; }
        void main() {
            Material m;
            float a = helperFn(m);
            float b = localFn(a);
            vec4 c = texture(t, uv);
        }
        """
        let uri = scratch.appendingPathComponent("blur.frag").absoluteString
        client.didOpen(uri: uri, languageID: "glsl", text: shader)

        // 1. Hover on built-in `texture` (line 6: "    vec4 c = texture(t, uv);")
        let hover: LSPHover? = try waitReply {
            client.hover(uri: uri, at: LavaLSPCore.LSPPosition(line: 6, character: 15), completion: $0)
        }
        let lines = HoverPresentation.lines(try XCTUnwrap(hover)).map(\.text)
        XCTAssertTrue(lines.contains { $0.contains("texture(") }, "expected GLSL texture signature, got \(lines)")
        XCTAssertEqual(hover?.range?.start, LavaLSPCore.LSPPosition(line: 6, character: 13))
        XCTAssertEqual(hover?.range?.end, LavaLSPCore.LSPPosition(line: 6, character: 20))

        // 2. Definition on local function call `localFn` (line 5) -> line 1
        let localDef: [LavaLSPCore.LSPLocation] = try waitReply {
            client.definition(uri: uri, at: LavaLSPCore.LSPPosition(line: 5, character: 16), completion: $0)
        }
        XCTAssertEqual(localDef.first?.uri, uri)
        XCTAssertEqual(localDef.first?.range.start.line, 1)

        // 3. Definition on #include "helper.glsl" (line 0) -> helper.glsl:0
        let incDef: [LavaLSPCore.LSPLocation] = try waitReply {
            client.definition(uri: uri, at: LavaLSPCore.LSPPosition(line: 0, character: 12), completion: $0)
        }
        XCTAssertEqual(incDef.first?.uri, helperURL.absoluteString)
        XCTAssertEqual(incDef.first?.range.start.line, 0)

        // 4. Cross-file definition on `helperFn` (line 4) -> helper.glsl:1
        let crossDef: [LavaLSPCore.LSPLocation] = try waitReply {
            client.definition(uri: uri, at: LavaLSPCore.LSPPosition(line: 4, character: 16), completion: $0)
        }
        XCTAssertEqual(crossDef.first?.uri, helperURL.absoluteString)
        XCTAssertEqual(crossDef.first?.range.start.line, 1)

        // 5. Semantic tokens include Material (type from #include) and localFn/helperFn (function)
        let tokens = try XCTUnwrap(try waitReply { client.semanticTokens(uri: uri, completion: $0) })
        let tokenTypes = Set(tokens.tokens.map(\.type))
        XCTAssertTrue(tokenTypes.contains("type"), "expected user type from #include, got \(tokens.tokens)")
        XCTAssertTrue(tokenTypes.contains("function"), "expected user function tokens, got \(tokens.tokens)")

        let stopped = DispatchSemaphore(value: 0)
        client.stop(timeout: 5) { stopped.signal() }
        XCTAssertEqual(stopped.wait(timeout: .now() + 5), .success, "GLSL model server exited cleanly")
    }

    /// `Examples/GN`: the real model, over a small source tree with a build
    /// config, a template and a build argument in an imported file.
    func testRealGNModelWasmAnswersThroughLSPClient() throws {
        let repoRoot = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let wasm = repoRoot.appendingPathComponent("Examples/GN/model.wasm")
        try XCTSkipUnless(FileManager.default.fileExists(atPath: wasm.path), "Examples/GN/model.wasm not built")

        func write(_ path: String, _ text: String) throws {
            let url = scratch.appendingPathComponent(path)
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
            try Data(text.utf8).write(to: url)
        }
        try write(".gn", "buildconfig = \"//build/BUILDCONFIG.gn\"\n")
        try write("build/BUILDCONFIG.gn", "import(\"//build/args.gni\")\n")
        try write("build/args.gni", "declare_args() {\n  # Use the system's zlib.\n  use_system_zlib = false\n}\n")
        try write("base/BUILD.gn", "static_library(\"base\") {\n}\n")

        let log = ExtensionLogSink(files: nil)
        let models = ModelCommands(runtime: LocalWorkspaceExtensions(), log: log, actions: { _, _ in })
        defer { models.stopAll() }
        let processes = ModelLanguageServerProcesses(base: LocalWorkspaceProcesses(), models: models)
        let config = LanguageServerConfig(
            name: "gn", command: ModelLanguageServerCommand.encode(extensionID: "examples.gn", name: "gn", module: wasm),
            languages: ["gn"])
        let events = EventBox()
        let client = LSPClient(config: config, root: scratch, processes: processes, onEvent: events.add)
        client.start()
        wait("GN model initialized", timeout: 25) { events.capabilities != nil }

        let text = """
        import("//build/missing.gni")
        executable("app") {
          deps = [ "//base" ]
          outputs = [ "$target_gen_dir/x" ]
          if (use_system_zlib) { }
        }
        """
        try write("app/BUILD.gn", text)
        let uri = scratch.appendingPathComponent("app/BUILD.gn").absoluteString
        client.didOpen(uri: uri, languageID: "gn", text: text)

        let hover: LSPHover? = try waitReply {
            client.hover(uri: uri, at: LavaLSPCore.LSPPosition(line: 4, character: 8), completion: $0)
        }
        let lines = HoverPresentation.lines(try XCTUnwrap(hover)).map(\.text).joined(separator: "\n")
        XCTAssertTrue(lines.contains("Use the system's zlib."), lines)

        let label: [LavaLSPCore.LSPLocation] = try waitReply {
            client.definition(uri: uri, at: LavaLSPCore.LSPPosition(line: 2, character: 13), completion: $0)
        }
        XCTAssertEqual(label.first?.uri, scratch.appendingPathComponent("base/BUILD.gn").absoluteString)
        XCTAssertEqual(label.first?.range.start.character, 15)

        let tokens = try XCTUnwrap(try waitReply { client.semanticTokens(uri: uri, completion: $0) })
        XCTAssertTrue(tokens.tokens.contains { $0.type == "parameter" && $0.line == 3 }, "\(tokens.tokens)")

        let completion: CompletionResult = try waitReply {
            client.completion(uri: uri, at: LavaLSPCore.LSPPosition(line: 4, character: 9), completion: $0)
        }
        XCTAssertTrue(completion.items.contains { $0.label == "use_system_zlib" }, "\(completion.items.map(\.label))")

        wait("missing import reported", timeout: 10) {
            events.diagnostics.contains { $0.uri == uri && $0.diagnostics.contains { $0.message.contains("missing.gni") } }
        }

        let stopped = DispatchSemaphore(value: 0)
        client.stop(timeout: 5) { stopped.signal() }
        XCTAssertEqual(stopped.wait(timeout: .now() + 5), .success, "GN model server exited cleanly")
    }

    /// `Examples/Meson`: the real model, over a project whose variable is
    /// set in a sibling folder and whose option is in meson.options.
    func testRealMesonModelWasmAnswersThroughLSPClient() throws {
        let repoRoot = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let wasm = repoRoot.appendingPathComponent("Examples/Meson/model.wasm")
        try XCTSkipUnless(FileManager.default.fileExists(atPath: wasm.path), "Examples/Meson/model.wasm not built")

        func write(_ path: String, _ text: String) throws {
            let url = scratch.appendingPathComponent(path)
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
            try Data(text.utf8).write(to: url)
        }
        try write("meson.build", "project('demo', 'c')\nsubdir('lib')\nsubdir('app')\n")
        try write("meson.options", "option('with_gui', type : 'boolean', value : false, description : 'Build the window')\n")
        try write("lib/meson.build", "# The library everything links.\nmylib = static_library('my', 'my.c')\n")

        let log = ExtensionLogSink(files: nil)
        let models = ModelCommands(runtime: LocalWorkspaceExtensions(), log: log, actions: { _, _ in })
        defer { models.stopAll() }
        let processes = ModelLanguageServerProcesses(base: LocalWorkspaceProcesses(), models: models)
        let config = LanguageServerConfig(
            name: "meson",
            command: ModelLanguageServerCommand.encode(extensionID: "examples.meson", name: "meson", module: wasm),
            languages: ["meson"])
        let events = EventBox()
        let client = LSPClient(config: config, root: scratch, processes: processes, onEvent: events.add)
        client.start()
        wait("Meson model initialized", timeout: 25) { events.capabilities != nil }

        let text = """
        exe = executable('app', 'main.c', link_with : mylib)
        if get_option('with_gui')
        """
        try write("app/meson.build", text)
        let uri = scratch.appendingPathComponent("app/meson.build").absoluteString
        client.didOpen(uri: uri, languageID: "meson", text: text)

        let hover: LSPHover? = try waitReply {
            client.hover(uri: uri, at: LavaLSPCore.LSPPosition(line: 0, character: 47), completion: $0)
        }
        let lines = HoverPresentation.lines(try XCTUnwrap(hover)).map(\.text).joined(separator: "\n")
        XCTAssertTrue(lines.contains("The library everything links."), lines)

        let option: [LavaLSPCore.LSPLocation] = try waitReply {
            client.definition(uri: uri, at: LavaLSPCore.LSPPosition(line: 1, character: 17), completion: $0)
        }
        XCTAssertEqual(option.first?.uri, scratch.appendingPathComponent("meson.options").absoluteString)

        let tokens = try XCTUnwrap(try waitReply { client.semanticTokens(uri: uri, completion: $0) })
        XCTAssertTrue(tokens.tokens.contains { $0.type == "parameter" && $0.line == 0 }, "\(tokens.tokens)")

        let completion: CompletionResult = try waitReply {
            client.completion(uri: uri, at: LavaLSPCore.LSPPosition(line: 1, character: 18), completion: $0)
        }
        XCTAssertTrue(completion.items.contains { $0.label == "with_gui" }, "\(completion.items.map(\.label))")

        wait("the open if reported", timeout: 10) {
            events.diagnostics.contains { $0.uri == uri && $0.diagnostics.contains { $0.message.contains("endif") } }
        }

        let stopped = DispatchSemaphore(value: 0)
        client.stop(timeout: 5) { stopped.signal() }
        XCTAssertEqual(stopped.wait(timeout: .now() + 5), .success, "Meson model server exited cleanly")
    }

    /// `Examples/CMake`: the real model, over a project with a target in a
    /// subdirectory and an option at the top.
    func testRealCMakeModelWasmAnswersThroughLSPClient() throws {
        let repoRoot = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let wasm = repoRoot.appendingPathComponent("Examples/CMake/model.wasm")
        try XCTSkipUnless(FileManager.default.fileExists(atPath: wasm.path), "Examples/CMake/model.wasm not built")

        func write(_ path: String, _ text: String) throws {
            let url = scratch.appendingPathComponent(path)
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
            try Data(text.utf8).write(to: url)
        }
        try write("CMakeLists.txt", "project(demo CXX)\noption(WITH_GUI \"Build the window\" OFF)\nadd_subdirectory(lib)\nadd_subdirectory(app)\n")
        try write("lib/CMakeLists.txt", "# The library everything links.\nadd_library(mylib STATIC my.cpp)\n")

        let log = ExtensionLogSink(files: nil)
        let models = ModelCommands(runtime: LocalWorkspaceExtensions(), log: log, actions: { _, _ in })
        defer { models.stopAll() }
        let processes = ModelLanguageServerProcesses(base: LocalWorkspaceProcesses(), models: models)
        let config = LanguageServerConfig(
            name: "cmake",
            command: ModelLanguageServerCommand.encode(extensionID: "examples.cmake", name: "cmake", module: wasm),
            languages: ["cmake"])
        let events = EventBox()
        let client = LSPClient(config: config, root: scratch, processes: processes, onEvent: events.add)
        client.start()
        wait("CMake model initialized", timeout: 25) { events.capabilities != nil }

        let text = """
        add_executable(app main.cpp)
        target_link_libraries(app PRIVATE mylib)
        if(${WITH_GUI})
        """
        try write("app/CMakeLists.txt", text)
        let uri = scratch.appendingPathComponent("app/CMakeLists.txt").absoluteString
        client.didOpen(uri: uri, languageID: "cmake", text: text)

        let hover: LSPHover? = try waitReply {
            client.hover(uri: uri, at: LavaLSPCore.LSPPosition(line: 1, character: 36), completion: $0)
        }
        let lines = HoverPresentation.lines(try XCTUnwrap(hover)).map(\.text).joined(separator: "\n")
        XCTAssertTrue(lines.contains("The library everything links."), lines)

        let option: [LavaLSPCore.LSPLocation] = try waitReply {
            client.definition(uri: uri, at: LavaLSPCore.LSPPosition(line: 2, character: 7), completion: $0)
        }
        XCTAssertEqual(option.first?.uri, scratch.appendingPathComponent("CMakeLists.txt").absoluteString)
        XCTAssertEqual(option.first?.range.start.line, 1)

        let tokens = try XCTUnwrap(try waitReply { client.semanticTokens(uri: uri, completion: $0) })
        XCTAssertTrue(tokens.tokens.contains { $0.type == "parameter" && $0.line == 2 }, "\(tokens.tokens)")
        XCTAssertTrue(tokens.tokens.contains { $0.type == "type" && $0.line == 1 }, "\(tokens.tokens)")

        let completion: CompletionResult = try waitReply {
            client.completion(uri: uri, at: LavaLSPCore.LSPPosition(line: 2, character: 8), completion: $0)
        }
        XCTAssertTrue(completion.items.contains { $0.label == "WITH_GUI" }, "\(completion.items.map(\.label))")

        wait("the open if reported", timeout: 10) {
            events.diagnostics.contains { $0.uri == uri && $0.diagnostics.contains { $0.message.contains("endif") } }
        }

        let stopped = DispatchSemaphore(value: 0)
        client.stop(timeout: 5) { stopped.signal() }
        XCTAssertEqual(stopped.wait(timeout: .now() + 5), .success, "CMake model server exited cleanly")
    }

    private func wait(_ what: String, timeout: TimeInterval = 5, _ condition: () -> Bool) {
        let deadline = Date().addingTimeInterval(timeout)
        while !condition(), Date() < deadline { Thread.sleep(forTimeInterval: 0.01) }
        XCTAssertTrue(condition(), what)
    }

    private func waitReply<T>(_ ask: (@escaping LSPClient.Reply<T>) -> Void) throws -> T {
        let done = DispatchSemaphore(value: 0)
        let box = ResultBox<T>()
        ask { result in
            box.result = result
            done.signal()
        }
        XCTAssertEqual(done.wait(timeout: .now() + 5), .success)
        return try XCTUnwrap(box.result).get()
    }

    private final class ResultBox<T>: @unchecked Sendable { var result: Result<T, LSPClientError>? }
}

private final class EventBox: @unchecked Sendable {
    private let lock = NSLock()
    private var all: [LSPEvent] = []
    func add(_ event: LSPEvent) { lock.withLock { all.append(event) } }
    var capabilities: LavaLSPCore.ServerCapabilities? {
        lock.withLock {
            for case .ready(let capabilities) in all { return capabilities }
            return nil
        }
    }
    var diagnostics: [PublishedDiagnostics] {
        lock.withLock {
            all.compactMap { if case .diagnostics(let published) = $0 { published } else { nil } }
        }
    }
}

/// Runs `LanguageServer.serve` in-process behind `WorkspaceExtensions`,
/// exercising the exact `EditorInvocation.languageServer` ↔ `ModelNotice`
/// encoding and `ModelCommands` plumbing without compiling a WASM binary.
private final class InProcessModelLanguageServerRuntime: WorkspaceExtensions, @unchecked Sendable {
    private let make: @Sendable (LanguageServerSession) -> LavaLanguageServer.LanguageServer

    init(make: @escaping @Sendable (LanguageServerSession) -> LavaLanguageServer.LanguageServer) {
        self.make = make
    }

    func openModel(
        extensionID: String, instanceKey: String, modelURL: URL, workspaceRoot: String,
        onMessage: @escaping @Sendable ([UInt8]) -> Void, onReset: @escaping @Sendable () -> Void,
        onError: @escaping @Sendable (String) -> Void, onLog: @escaping @Sendable (GuestLogLine) -> Void,
        onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void,
        onReply: @escaping @Sendable (Int32, [UInt8]) -> Void
    ) -> any ExtensionModelChannel {
        let router = LanguageServerSessions(
            output: { session, bytes in
                if let encoded = try? BinaryEncoder().encode(ModelNotice.languageServerOutput(session: session, bytes: bytes)) {
                    onMessage(encoded)
                }
            },
            ended: { session in
                if let encoded = try? BinaryEncoder().encode(ModelNotice.languageServerExited(session: session)) {
                    onMessage(encoded)
                }
            }
        )
        let make = make
        let task = Task { await LavaLanguageServer.LanguageServer.serve(router.sessions, make: make) }
        return Channel(router: router, task: task, onReply: onReply)
    }

    private final class Channel: ExtensionModelChannel, @unchecked Sendable {
        let router: LanguageServerSessions
        let task: Task<Void, Never>
        let onReply: @Sendable (Int32, [UInt8]) -> Void
        let queue = DispatchQueue(label: "test.model-lsp")

        init(router: LanguageServerSessions, task: Task<Void, Never>, onReply: @escaping @Sendable (Int32, [UInt8]) -> Void) {
            self.router = router
            self.task = task
            self.onReply = onReply
        }

        func send(_ bytes: [UInt8]) -> Int32 { 0 }
        func reset() {}
        func abandon(_ id: Int32) {}
        func close() { task.cancel() }

        func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 {
            queue.async { [router, onReply] in
                guard let invocation = try? BinaryDecoder().decode(EditorInvocation.self, from: bytes),
                      case .languageServer(let name, let session, let event) = invocation else {
                    if let err = try? BinaryEncoder().encode(InvocationResult(error: "unexpected")) {
                        onReply(id, err)
                    }
                    return
                }
                if let ok = try? BinaryEncoder().encode(InvocationResult()) {
                    onReply(id, ok)
                }
                router.receive(name: name, session: session, event: event)
            }
            return 0
        }
    }
}
