import Foundation
import LavaLSPCore
import XCTest
@testable import LavaEditorApp

/// An extension's model configures a language server only when its manifest
/// says it may, for the folder it was set in, until it takes it back.
final class ServerOverlayTests: XCTestCase {
    private var scratch: URL!
    private var saved: [String: String?] = [:]

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-overlay-\(UUID().uuidString)", isDirectory: true)
        for (name, folder) in [("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"), ("XDG_STATE_HOME", "state")] {
            saved[name] = ProcessInfo.processInfo.environment[name]
            let url = scratch.appendingPathComponent(folder, isDirectory: true)
            try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
            setenv(name, url.path, 1)
        }
    }

    override func tearDownWithError() throws {
        for (name, value) in saved {
            if let value { setenv(name, value, 1) } else { unsetenv(name) }
        }
        try? FileManager.default.removeItem(at: scratch)
        try super.tearDownWithError()
    }

    private func install(_ id: String, manifest: String) throws {
        let bundle = ExtensionCatalog.directory.appendingPathComponent(id, isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
        try Data([0x00, 0x61, 0x73, 0x6D]).write(to: bundle.appendingPathComponent("model.wasm"))
    }

    private func clangd(_ session: EditorSession) -> LanguageServerConfig? {
        session.languageServerConfigs().first { $0.name == "clangd" }
    }

    func testAManifestNamesTheServersItsModelMayConfigure() throws {
        try install("build", manifest: """
            {"schemaVersion": 1, "id": "build", "model": "model.wasm", "configuresServers": ["clangd"],
             "commands": [{"id": "pick", "title": "Pick", "kind": "command"}]}
            """)
        try install("bad", manifest: """
            {"schemaVersion": 1, "id": "bad", "configuresServers": ["clangd"],
             "languages": [{"id": "x", "title": "X", "fileExtensions": ["x"]}]}
            """)
        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(catalog.configurableServers, ["build": ["clangd"]])
        XCTAssertTrue(catalog.errors.contains { $0.contains("configuresServers needs a model") }, "\(catalog.errors)")
    }

    func testAnOverlayAppliesWhereAllowedAndGoesWhenTakenBack() throws {
        try install("build", manifest: """
            {"schemaVersion": 1, "id": "build", "model": "model.wasm", "configuresServers": ["clangd"],
             "commands": [{"id": "pick", "title": "Pick", "kind": "command"}]}
            """)
        let session = EditorSession()
        let before = try XCTUnwrap(clangd(session), "the built-in clangd")
        let overlay = #"{"arguments": ["--compile-commands-dir=out/debug"], "settings": {"clangd": {"x": 1}}}"#

        session.configureServer("sourcekit-lsp", overlay: Array(overlay.utf8), from: "build")
        session.configureServer("clangd", overlay: Array(overlay.utf8), from: "other")
        XCTAssertEqual(session.languageServerConfigs().first { $0.name == "sourcekit-lsp" }?.command, ["sourcekit-lsp"],
                       "not a server its manifest names")
        XCTAssertEqual(clangd(session), before, "not an extension whose manifest names it")

        session.configureServer("clangd", overlay: Array("not json".utf8), from: "build")
        XCTAssertEqual(clangd(session), before, "not an overlay")

        session.configureServer("clangd", overlay: Array(overlay.utf8), from: "build")
        XCTAssertEqual(clangd(session)?.command, before.command + ["--compile-commands-dir=out/debug"])
        XCTAssertEqual(clangd(session)?.settings?["clangd"]?["x"], .integer(1))

        session.configureServer("clangd", overlay: [], from: "build")
        XCTAssertEqual(clangd(session), before, "taken back")
    }

    func testOverlaysBelongToTheFolderTheyWereSetIn() throws {
        try install("build", manifest: """
            {"schemaVersion": 1, "id": "build", "model": "model.wasm", "configuresServers": ["clangd"],
             "commands": [{"id": "pick", "title": "Pick", "kind": "command"}]}
            """)
        let session = EditorSession()
        let before = try XCTUnwrap(clangd(session))
        session.configureServer("clangd", overlay: Array(#"{"arguments": ["--x"]}"#.utf8), from: "build")
        XCTAssertNotEqual(clangd(session), before)
        let folder = scratch.appendingPathComponent("project", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        session.restoreProject(folder.path, expanded: [])
        XCTAssertEqual(clangd(session), before, "another folder starts without them")
    }
}
