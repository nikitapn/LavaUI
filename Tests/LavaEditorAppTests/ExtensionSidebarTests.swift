import Foundation
import XCTest
@testable import LavaEditorApp

/// `sidebarView` extensions: what the manifest accepts, and how the chosen
/// view is saved and read back.
final class ExtensionSidebarTests: XCTestCase {
    private var scratch: URL!
    private var savedXDGData: String?

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-extension-sidebar-\(UUID().uuidString)", isDirectory: true)
        savedXDGData = ProcessInfo.processInfo.environment["XDG_DATA_HOME"]
        setenv("XDG_DATA_HOME", scratch.path, 1)
    }

    override func tearDownWithError() throws {
        if let savedXDGData { setenv("XDG_DATA_HOME", savedXDGData, 1) } else { unsetenv("XDG_DATA_HOME") }
        try? FileManager.default.removeItem(at: scratch)
        try super.tearDownWithError()
    }

    /// Installs a bundle with `commands` (JSON) and an empty `view.wasm`.
    private func install(_ id: String, commands: String) throws {
        let bundle = ExtensionCatalog.directory.appendingPathComponent(id, isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        try Data().write(to: bundle.appendingPathComponent("view.wasm"))
        let manifest = #"{"schemaVersion": 1, "id": "\#(id)", "view": "view.wasm", "commands": \#(commands)}"#
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
    }

    func testSidebarViewIsAViewServedByTheViewModule() throws {
        try install("a.panel", commands: """
            [{"id": "tests", "title": "Testing", "kind": "sidebarView", "icon": ["M8.5 2h7", "M6 15h12"]},
             {"id": "tab", "title": "Runner", "kind": "viewSurface"}]
            """)
        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(catalog.errors, [])
        let panel = try XCTUnwrap(catalog.commands.first { $0.command.kind == .sidebarView })
        XCTAssertEqual(panel.sidebarKey, "a.panel/tests")
        XCTAssertEqual(panel.command.icon, ["M8.5 2h7", "M6 15h12"])
        XCTAssertEqual(panel.library.lastPathComponent, "view.wasm")
        XCTAssertFalse(panel.servedByModel)
        XCTAssertFalse(panel.command.isMenuCommand)
    }

    func testAnIconMayBeOnePathString() throws {
        try install("a.panel", commands: #"[{"id": "p", "title": "P", "kind": "sidebarView", "icon": "M3 3h18"}]"#)
        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(catalog.commands.first?.command.icon, ["M3 3h18"])
    }

    func testAnIconBelongsOnlyToASidebarView() throws {
        try install("a.tab", commands: #"[{"id": "t", "title": "T", "kind": "viewSurface", "icon": ["M3 3h18"]}]"#)
        let catalog = ExtensionCatalog.discover()
        XCTAssertTrue(catalog.commands.isEmpty)
        XCTAssertEqual(catalog.errors.count, 1)
        XCTAssertTrue(catalog.errors[0].contains("only a sidebarView takes an icon"), catalog.errors[0])
    }

    func testAnEmptyIconIsRefused() throws {
        try install("a.panel", commands: #"[{"id": "p", "title": "P", "kind": "sidebarView", "icon": []}]"#)
        XCTAssertTrue(ExtensionCatalog.discover().commands.isEmpty)
    }

    func testASidebarViewNeedsAViewModule() throws {
        let bundle = ExtensionCatalog.directory.appendingPathComponent("a.panel", isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        let manifest = #"{"schemaVersion": 1, "id": "a.panel", "commands": [{"id": "p", "title": "P", "kind": "sidebarView"}]}"#
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
        XCTAssertTrue(ExtensionCatalog.discover().commands.isEmpty)
    }

    func testTheSavedViewRoundTrips() {
        for view in SidebarView.builtIn + [.extensionView("a.panel/tests")] {
            XCTAssertEqual(SidebarView(rawValue: view.rawValue), view)
        }
        // What sessions saved before extension views existed still reads.
        XCTAssertEqual(SidebarView(rawValue: "sourceControl"), .sourceControl)
        XCTAssertNil(SidebarView(rawValue: "ext:"))
        XCTAssertNil(SidebarView(rawValue: "outline"))
    }
}
