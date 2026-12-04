import Foundation
import Testing
@testable import LavaLSPCore

/// What an extension's model sets for a language server: merged over the
/// configuration, picked up in choosing a server, and sent to one running.
extension LavaLSPCoreTests {
    @Test func overlaysAppendArgumentsAndMergeObjectsKeyByKey() {
        let base = LanguageServerConfig(
            name: "clangd", command: ["clangd", "--background-index"], languages: ["cpp"],
            initializationOptions: .object(["fallbackFlags": .array([.string("-std=c++17")]), "keep": .bool(true)]),
            settings: .object(["clangd": .object(["a": .integer(1), "b": .integer(2)])]))
        let config = base.applying([
            LanguageServerOverlay(arguments: ["--compile-commands-dir=out/debug"],
                                  initializationOptions: .object(["fallbackFlags": .array([.string("-std=c++20")])])),
            LanguageServerOverlay(arguments: ["--query-driver=/opt/**/g++"],
                                  settings: .object(["clangd": .object(["b": .integer(3)])])),
        ])
        #expect(config.command == ["clangd", "--background-index", "--compile-commands-dir=out/debug",
                                   "--query-driver=/opt/**/g++"])
        #expect(config.initializationOptions == .object(["fallbackFlags": .array([.string("-std=c++20")]),
                                                         "keep": .bool(true)]), "an array is replaced, not appended")
        #expect(config.settings == .object(["clangd": .object(["a": .integer(1), "b": .integer(3)])]),
                "objects merge at every level")
        #expect(base.applying([]) == base)

        var settingsOnly = base
        settingsOnly.settings = .object(["clangd": .null])
        #expect(settingsOnly.differsOnlyInSettings(from: base))
        #expect(!config.differsOnlyInSettings(from: base), "new arguments need a restart")
        #expect(!base.differsOnlyInSettings(from: base))
    }

    @Test func overlaysDecodeWithEverythingOptional() throws {
        let overlay = try JSONDecoder().decode(LanguageServerOverlay.self, from: Data(#"{"settings": {"x": 1}}"#.utf8))
        #expect(overlay == LanguageServerOverlay(settings: .object(["x": .integer(1)])))
    }

    /// A build folder beside the sources, not above them: only the argument
    /// that points clangd at it makes clangd the server for its files.
    @Test func aCompileCommandsDirArgumentClaimsTheFilesItsDatabaseLists() async throws {
        let root = try temporaryWorkspace()
        defer { try? FileManager.default.removeItem(at: root) }
        let files = FileManager.default
        for folder in [".git", "out/debug", "src"] {
            try files.createDirectory(at: root.appendingPathComponent(folder), withIntermediateDirectories: true)
        }
        try Data().write(to: root.appendingPathComponent("Package.swift"))
        let database = #"[{"directory": "\#(root.path)/out/debug", "file": "../../src/a.cpp", "command": "g++"}]"#
        try Data(database.utf8).write(to: root.appendingPathComponent("out/debug/compile_commands.json"))
        func server(_ path: String, _ clangdArguments: [String]) async -> String? {
            var configs = cFamilyServers
            configs[0].command += clangdArguments
            return await LanguageServerConfig.select(for: root.appendingPathComponent(path), in: root, configs: configs,
                                                     language: "cpp")?.config.name
        }
        #expect(await server("src/a.cpp", []) == "sourcekit-lsp", "without it, the package's marker wins")
        #expect(await server("src/a.cpp", ["--compile-commands-dir=out/debug"]) == "clangd")
        #expect(await server("src/a.cpp", ["--compile-commands-dir", "out/debug"]) == "clangd")
        #expect(await server("src/a.cpp", ["--compile-commands-dir=\(root.path)/out/debug"]) == "clangd")
        #expect(await server("src/a.hpp", ["--compile-commands-dir=out/debug"]) == "clangd", "and the headers beside them")
        #expect(await server("src/other/b.cpp", ["--compile-commands-dir=out/debug"]) == "sourcekit-lsp",
                "not what it does not list")
    }

    private var cFamilyServers: [LanguageServerConfig] {
        [
            LanguageServerConfig(name: "clangd", command: ["clangd"], languages: ["c", "cpp", "objective-c"],
                                 rootMarkers: ["compile_commands.json", "build/compile_commands.json",
                                               "compile_flags.txt", ".git"]),
            LanguageServerConfig(name: "sourcekit-lsp", command: ["sourcekit-lsp"],
                                 languages: ["swift", "c", "cpp", "objective-c"],
                                 rootMarkers: ["Package.swift", ".git"]),
        ]
    }
}
