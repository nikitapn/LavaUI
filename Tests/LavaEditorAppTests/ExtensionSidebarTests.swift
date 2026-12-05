import Foundation
import LavaBinaryCoding
import LavaExtensionProtocol
import LavaModelRuntime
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

    func testAnIconBelongsOnlyToASidebarViewOrContainer() throws {
        try install("a.tab", commands: #"[{"id": "t", "title": "T", "kind": "viewSurface", "icon": ["M3 3h18"]}]"#)
        let catalog = ExtensionCatalog.discover()
        XCTAssertTrue(catalog.commands.isEmpty)
        XCTAssertEqual(catalog.errors.count, 1)
        XCTAssertTrue(catalog.errors[0].contains("only a sidebarView or sidebarContainer takes an icon"), catalog.errors[0])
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

    /// Installs a bundle with a `model.wasm` (empty: never started here).
    private func installModel(_ id: String, commands: String) throws {
        let bundle = ExtensionCatalog.directory.appendingPathComponent(id, isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        try Data().write(to: bundle.appendingPathComponent("model.wasm"))
        let manifest = #"{"schemaVersion": 1, "id": "\#(id)", "model": "model.wasm", "commands": \#(commands)}"#
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
    }

    func testASidebarSectionIsServedByTheModelInItsContainer() throws {
        try installModel("a.sections", commands: """
            [{"id": "todos", "title": "TODOs", "kind": "sidebarSection", "container": "explorer"},
             {"id": "branches", "title": "Branches", "kind": "sidebarSection", "container": "sourceControl"},
             {"id": "count", "title": "Count", "kind": "command"}]
            """)
        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(catalog.errors, [])
        let todos = try XCTUnwrap(catalog.commands.first { $0.command.id == "todos" })
        XCTAssertEqual(todos.command.container, .explorer)
        XCTAssertEqual(todos.model?.lastPathComponent, "model.wasm")
        XCTAssertTrue(todos.servedByModel)
        XCTAssertFalse(todos.command.isMenuCommand)
        XCTAssertEqual(catalog.commands.first { $0.command.id == "branches" }?.command.container, .sourceControl)
    }

    func testASidebarContainerIsAViewOfItsOwnHoldingItsExtensionsSections() throws {
        try installModel("a.build", commands: """
            [{"id": "builds", "title": "Builds", "kind": "sidebarContainer", "icon": "M4 17h16"},
             {"id": "state", "title": "State", "kind": "sidebarSection", "container": "builds"},
             {"id": "todos", "title": "TODOs", "kind": "sidebarSection", "container": "explorer"}]
            """)
        try installModel("b.other", commands: """
            [{"id": "stray", "title": "Stray", "kind": "sidebarSection", "container": "builds"}]
            """)
        try installModel("c.named", commands: """
            [{"id": "explorer", "title": "X", "kind": "sidebarContainer"}]
            """)
        try installModel("d.iconic", commands: """
            [{"id": "s", "title": "S", "kind": "sidebarSection", "container": "explorer", "icon": "M0 0"}]
            """)
        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(Set(catalog.commands.map(\.extensionID)), ["a.build"])
        let errors = catalog.errors.joined(separator: "\n")
        XCTAssertTrue(errors.contains(#"its container "builds" is neither"#), "another extension's container: \(errors)")
        XCTAssertTrue(errors.contains("cannot be named like a built-in panel"), errors)
        XCTAssertTrue(errors.contains("only a sidebarView or sidebarContainer takes an icon"), errors)

        let session = EditorSession()
        session.extensions = catalog
        XCTAssertEqual(session.sidebarViews.last, .extensionView("a.build/builds"))
        XCTAssertEqual(session.sidebarTitle(.extensionView("a.build/builds")), "Builds")
        XCTAssertEqual(session.sidebarExtension("a.build/builds")?.command.kind, .sidebarContainer)
        let container = ExtensionCommand.SectionContainer(rawValue: "builds")
        XCTAssertEqual(session.extensionSections(in: container, of: "a.build").map(\.installed.command.id), ["state"])
        XCTAssertEqual(session.extensionSections(in: container, of: "b.other").map(\.installed.command.id), [],
                       "an extension's container holds its own sections only")
        XCTAssertEqual(session.extensionSections(in: .explorer).map(\.installed.command.id), ["todos"])
    }

    func testFileDecorationsAreServedByTheModelAndNameNoContainer() throws {
        try installModel("a.marks", commands: #"[{"id": "marks", "title": "Marks", "kind": "fileDecorations"}]"#)
        try installModel("a.boxed", commands: #"[{"id": "m", "title": "M", "kind": "fileDecorations", "container": "explorer"}]"#)
        try install("a.viewOnly", commands: #"[{"id": "m", "title": "M", "kind": "fileDecorations"}]"#)
        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(catalog.commands.map(\.extensionID), ["a.marks"])
        let marks = try XCTUnwrap(catalog.commands.first)
        XCTAssertTrue(marks.servedByModel)
        XCTAssertEqual(marks.sidebarKey, "a.marks/marks")
        XCTAssertEqual(catalog.errors.count, 2)
    }

    func testASidebarSectionNeedsAModelAndAContainer() throws {
        try install("a.noModel", commands: #"[{"id": "s", "title": "S", "kind": "sidebarSection", "container": "explorer"}]"#)
        try installModel("a.noContainer", commands: #"[{"id": "s", "title": "S", "kind": "sidebarSection"}]"#)
        try installModel("a.strayContainer", commands: #"[{"id": "c", "title": "C", "kind": "command", "container": "explorer"}]"#)
        try installModel("a.badContainer", commands: #"[{"id": "s", "title": "S", "kind": "sidebarSection", "container": "outline"}]"#)
        let catalog = ExtensionCatalog.discover()
        XCTAssertTrue(catalog.commands.isEmpty, "\(catalog.commands.map(\.extensionID))")
        XCTAssertEqual(catalog.errors.count, 4)
    }

    func testAModelsNoticesReachTheEditorAndOnlyItsRestartsCountAsRestarts() throws {
        try installModel("a.sections", commands: #"[{"id": "todos", "title": "T", "kind": "sidebarSection", "container": "explorer"}]"#)
        let installed = try XCTUnwrap(ExtensionCatalog.discover().commands.first)
        let runtime = FakeExtensions()
        let heard = Heard()
        let commands = ModelCommands(runtime: runtime, log: ExtensionLog().sink, actions: { _, _ in },
                                     notices: { id, notice in heard.add("\(id) \(notice)") },
                                     restarted: { id in heard.add("restarted \(id)") })
        // Opens the channel; the stand-in answers nothing, so this times out.
        XCTAssertThrowsError(try commands.invoke(
            installed, .sectionChildren(commandID: "todos", parentID: nil, context: SectionContext(projectRoot: "/")),
            root: "/", timeout: 0.05))
        let channel = try XCTUnwrap(runtime.opened)
        channel.onReset()  // the start itself
        channel.onMessage(try BinaryEncoder().encode(ModelNotice.sectionChanged(commandID: "todos", itemID: "a.c")))
        channel.onMessage([1, 2, 3])  // not a notice: logged, not delivered
        channel.onReset()  // a reattach
        XCTAssertEqual(heard.lines, [
            #"a.sections sectionChanged(commandID: "todos", itemID: Optional("a.c"))"#,
            "restarted a.sections",
        ])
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

private final class Heard: @unchecked Sendable {
    private let lock = NSLock()
    private var stored: [String] = []
    func add(_ line: String) { lock.withLock { stored.append(line) } }
    var lines: [String] { lock.withLock { stored } }
}

/// A model runtime that only records what the editor handed it.
private final class FakeExtensions: WorkspaceExtensions, @unchecked Sendable {
    final class Channel: ExtensionModelChannel, @unchecked Sendable {
        let onMessage: @Sendable ([UInt8]) -> Void
        let onReset: @Sendable () -> Void
        init(onMessage: @escaping @Sendable ([UInt8]) -> Void, onReset: @escaping @Sendable () -> Void) {
            self.onMessage = onMessage
            self.onReset = onReset
        }
        func send(_ bytes: [UInt8]) -> Int32 { 0 }
        func reset() {}
        func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 { 0 }
        func abandon(_ id: Int32) {}
        func close() {}
    }

    var opened: Channel?

    func openModel(
        extensionID: String, instanceKey: String, modelURL: URL, workspaceRoot: String,
        onMessage: @escaping @Sendable ([UInt8]) -> Void, onReset: @escaping @Sendable () -> Void,
        onError: @escaping @Sendable (String) -> Void, onLog: @escaping @Sendable (GuestLogLine) -> Void,
        onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void,
        onReply: @escaping @Sendable (Int32, [UInt8]) -> Void
    ) -> any ExtensionModelChannel {
        let channel = Channel(onMessage: onMessage, onReset: onReset)
        opened = channel
        return channel
    }
}
