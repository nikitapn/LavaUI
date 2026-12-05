import Foundation
import LavaProjectCore
import XCTest
@testable import LavaEditorApp

/// Turning extensions on and off per window, and uninstalling them
/// (`EditorSession+ExtensionEnablement`).
final class ExtensionManagerTests: XCTestCase {
    private var scratch: URL!
    private var saved: [String: String?] = [:]

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-extension-manager-\(UUID().uuidString)", isDirectory: true)
        for (name, folder) in [("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"), ("XDG_STATE_HOME", "state")] {
            saved[name] = ProcessInfo.processInfo.environment[name]
            setenv(name, scratch.appendingPathComponent(folder).path, 1)
        }
    }

    override func tearDownWithError() throws {
        DeclaredLanguages.install([])
        for (name, value) in saved {
            if let value { setenv(name, value, 1) } else { unsetenv(name) }
        }
        try? FileManager.default.removeItem(at: scratch)
        try super.tearDownWithError()
    }

    @discardableResult
    private func install(_ folder: String, _ manifest: String, files: [String: String] = [:]) throws -> URL {
        let bundle = ExtensionCatalog.directory.appendingPathComponent(folder, isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
        for (name, text) in files { try Data(text.utf8).write(to: bundle.appendingPathComponent(name)) }
        return bundle
    }

    private let shaders = """
        {"schemaVersion": 1, "id": "shaders", "name": "Shaders", "description": "GLSL files.",
         "version": "1.0.0", "publisher": "Test", "email": "test@example.com", "icon": "icon.svg",
         "languages": [{"id": "glsl", "title": "GLSL", "fileExtensions": ["frag"]}]}
        """

    private func folder(_ name: String) throws -> URL {
        let url = scratch.appendingPathComponent(name, isDirectory: true)
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
        return url
    }

    private var frag: Language { Language.of(URL(fileURLWithPath: "/p/blur.frag")) }

    func testTheCatalogListsEveryExtensionAndLoadsOnlyWhatIsOn() throws {
        try install("shaders", shaders, files: ["icon.svg": "<svg/>"])
        try install("broken", #"{"schemaVersion": 1, "id": "broken", "model": "model.wasm", "commands": [{"id": "x", "title": "X", "kind": "command"}]}"#)
        try install("unreadable", "{")
        let off = ExtensionCatalog.discover(isEnabled: { $0 != "shaders" })
        XCTAssertEqual(off.installed.map(\.id), ["broken", "shaders", "unreadable"])
        let listed = try XCTUnwrap(off.installed.first { $0.id == "shaders" })
        XCTAssertEqual(listed.name, "Shaders")
        XCTAssertEqual(listed.description, "GLSL files.")
        XCTAssertEqual(listed.version, "1.0.0")
        XCTAssertEqual(listed.email, "test@example.com")
        XCTAssertEqual(listed.icon?.lastPathComponent, "icon.svg")
        XCTAssertEqual(listed.provides, ["GLSL language"])
        XCTAssertFalse(listed.enabled)
        XCTAssertEqual(listed.errors, [])
        XCTAssertTrue(off.languages.isEmpty, "off: not loaded")
        XCTAssertEqual(frag, .plain)
        XCTAssertFalse(try XCTUnwrap(off.installed.first { $0.id == "broken" }).errors.isEmpty)
        XCTAssertFalse(try XCTUnwrap(off.installed.first { $0.id == "unreadable" }).errors.isEmpty)

        _ = ExtensionCatalog.discover()
        XCTAssertEqual(frag.rawValue, "glsl")
    }

    func testAnIconMustBeAnImageInTheFolderAndAnEmailAnAddress() throws {
        try install("a", #"{"schemaVersion": 1, "id": "a", "icon": "../icon.png", "languages": [{"id": "la", "title": "A", "fileExtensions": ["la"]}]}"#)
        try install("b", #"{"schemaVersion": 1, "id": "b", "icon": "icon.gif", "languages": [{"id": "lb", "title": "B", "fileExtensions": ["lb"]}]}"#, files: ["icon.gif": ""])
        try install("c", #"{"schemaVersion": 1, "id": "c", "icon": "missing.png", "languages": [{"id": "lc", "title": "C", "fileExtensions": ["lc"]}]}"#)
        try install("d", #"{"schemaVersion": 1, "id": "d", "email": "not an address", "languages": [{"id": "ld", "title": "D", "fileExtensions": ["ld"]}]}"#)
        let catalog = ExtensionCatalog.discover()
        XCTAssertTrue(catalog.installed.allSatisfy { !$0.errors.isEmpty }, "\(catalog.installed.map(\.errors))")
    }

    func testTurningOffForOneWorkspaceLeavesTheOthers() throws {
        try install("shaders", shaders, files: ["icon.svg": "<svg/>"])
        let here = try folder("here"), there = try folder("there")
        let session = EditorSession()
        session.openFolder(here)
        session.reloadEditorSettings()
        XCTAssertEqual(frag.rawValue, "glsl")

        session.setExtension("shaders", .disableInWorkspace)
        XCTAssertEqual(session.extensionState("shaders"), .offInWorkspace)
        XCTAssertEqual(frag, .plain)
        XCTAssertFalse(try XCTUnwrap(session.extensions.installed.first).enabled)
        let written = try ExtensionEnablement.load(from: EditorSession.extensionEnablementURL)
        XCTAssertEqual(written.workspaces["folder:" + here.standardizedFileURL.path]?.disabled, ["shaders"])

        // Another folder in the same window: on there.
        session.openFolder(there)
        session.reloadEditorSettings()
        XCTAssertEqual(session.extensionState("shaders"), .on)
        XCTAssertEqual(frag.rawValue, "glsl")

        // Off everywhere, then on for this folder alone.
        session.setExtension("shaders", .disable)
        XCTAssertEqual(frag, .plain)
        session.setExtension("shaders", .enableInWorkspace)
        XCTAssertEqual(session.extensionState("shaders"), .onInWorkspace)
        XCTAssertEqual(frag.rawValue, "glsl")
        session.setExtension("shaders", .useGlobal)
        XCTAssertEqual(session.extensionState("shaders"), .off)

        // Back in the first folder, its own choice still stands.
        session.openFolder(here)
        session.reloadEditorSettings()
        XCTAssertEqual(session.extensionState("shaders"), .offInWorkspace)
    }

    func testAGlobalChoiceReplacesThisWorkspacesOwn() throws {
        try install("shaders", shaders, files: ["icon.svg": "<svg/>"])
        let session = EditorSession()
        session.openFolder(try folder("here"))
        session.reloadEditorSettings()
        session.setExtension("shaders", .disableInWorkspace)
        session.setExtension("shaders", .enable)
        XCTAssertEqual(session.extensionState("shaders"), .on)
        XCTAssertEqual(frag.rawValue, "glsl")
    }

    func testUninstallTrashesTheFolderAndForgetsItsChoices() throws {
        let bundle = try install("shaders", shaders, files: ["icon.svg": "<svg/>"])
        let session = EditorSession()
        session.openFolder(try folder("here"))
        session.reloadEditorSettings()
        session.setExtension("shaders", .disableInWorkspace)

        session.uninstallExtension("shaders")
        XCTAssertFalse(FileManager.default.fileExists(atPath: bundle.path))
        let trashed = scratch.appendingPathComponent("data/Trash/files/shaders")
        XCTAssertTrue(FileManager.default.fileExists(atPath: trashed.appendingPathComponent("extension.json").path))
        XCTAssertTrue(session.extensions.installed.isEmpty)
        XCTAssertEqual(try ExtensionEnablement.load(from: EditorSession.extensionEnablementURL), ExtensionEnablement())
    }

    func testUninstallingALinkedExtensionRemovesOnlyTheLink() throws {
        let build = try folder("build/shaders")
        try Data(shaders.utf8).write(to: build.appendingPathComponent("extension.json"))
        try Data("<svg/>".utf8).write(to: build.appendingPathComponent("icon.svg"))
        try FileManager.default.createDirectory(at: ExtensionCatalog.directory, withIntermediateDirectories: true)
        let link = ExtensionCatalog.directory.appendingPathComponent("shaders")
        try FileManager.default.createSymbolicLink(at: link, withDestinationURL: build)

        let session = EditorSession()
        session.reloadEditorSettings()
        XCTAssertEqual(session.extensions.installed.first?.linkTarget?.path, build.resolvingSymlinksInPath().path)
        session.uninstallExtension("shaders")
        XCTAssertNil(try? FileManager.default.destinationOfSymbolicLink(atPath: link.path))
        XCTAssertTrue(FileManager.default.fileExists(atPath: build.appendingPathComponent("extension.json").path))
        XCTAssertFalse(FileManager.default.fileExists(atPath: scratch.appendingPathComponent("data/Trash/files/shaders").path))
    }
}
