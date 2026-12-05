import Foundation
import LavaProjectCore
import XCTest

final class ExtensionEnablementTests: XCTestCase {
    private let here = ExtensionEnablement.Workspace.folder("/work/app")
    private let there = ExtensionEnablement.Workspace.folder("/work/other")

    func testEverythingIsOnUntilTurnedOff() {
        let state = ExtensionEnablement()
        XCTAssertEqual(state.state(of: "glsl", in: here), .on)
        XCTAssertEqual(state.state(of: "glsl", in: nil), .on)
    }

    func testAWorkspaceChoiceWinsOverTheGlobalOne() {
        var state = ExtensionEnablement()
        state.setGlobal("glsl", enabled: false)
        state.setWorkspace("glsl", enabled: true, in: here)
        XCTAssertEqual(state.state(of: "glsl", in: here), .onInWorkspace)
        XCTAssertEqual(state.state(of: "glsl", in: there), .off)
        XCTAssertEqual(state.state(of: "glsl", in: nil), .off)

        state.setGlobal("ts", enabled: true)
        state.setWorkspace("ts", enabled: false, in: here)
        XCTAssertEqual(state.state(of: "ts", in: here), .offInWorkspace)
        XCTAssertEqual(state.state(of: "ts", in: there), .on)

        // Turning it on everywhere leaves the workspace's own choice alone.
        state.setGlobal("ts", enabled: true)
        XCTAssertFalse(state.isEnabled("ts", in: here))
    }

    func testUseGlobalForgetsTheWorkspaceChoice() {
        var state = ExtensionEnablement()
        state.setGlobal("glsl", enabled: false)
        state.setWorkspace("glsl", enabled: true, in: here)
        state.useGlobal("glsl", in: here)
        XCTAssertEqual(state.state(of: "glsl", in: here), .off)
        XCTAssertTrue(state.workspaces.isEmpty)
    }

    func testAWorkspaceChoiceFlipsRatherThanStacking() {
        var state = ExtensionEnablement()
        state.setWorkspace("glsl", enabled: true, in: here)
        state.setWorkspace("glsl", enabled: false, in: here)
        XCTAssertEqual(state.workspaces[here.key], .init(enabled: [], disabled: ["glsl"]))
    }

    func testRemoteFoldersAreKeptApartFromTheSamePathHere() {
        var state = ExtensionEnablement()
        let remote = ExtensionEnablement.Workspace.remote(host: "devbox", path: "/work/app")
        state.setWorkspace("glsl", enabled: false, in: remote)
        XCTAssertFalse(state.isEnabled("glsl", in: remote))
        XCTAssertTrue(state.isEnabled("glsl", in: here))
        XCTAssertEqual(remote.key, "remote:devbox:/work/app")
        XCTAssertNotEqual(ExtensionEnablement.Workspace.workspaceFile("/a").key,
                          ExtensionEnablement.Workspace.folder("/a").key)
    }

    func testForgettingAnUninstalledExtension() {
        var state = ExtensionEnablement()
        state.setGlobal("glsl", enabled: false)
        state.setWorkspace("glsl", enabled: true, in: here)
        state.setWorkspace("ts", enabled: false, in: here)
        state.forget("glsl")
        XCTAssertEqual(state, ExtensionEnablement(workspaces: [here.key: .init(disabled: ["ts"])]))
    }

    func testTheFileRoundTripsAndAMissingOneIsAllOn() throws {
        let folder = FileManager.default.temporaryDirectory
            .appendingPathComponent("enablement-\(UUID().uuidString)")
        defer { try? FileManager.default.removeItem(at: folder) }
        let url = folder.appendingPathComponent("editor-extensions.json")
        XCTAssertEqual(try ExtensionEnablement.load(from: url), ExtensionEnablement())

        var state = ExtensionEnablement()
        state.setGlobal("glsl", enabled: false)
        state.setWorkspace("ts", enabled: false, in: here)
        try state.save(to: url)
        XCTAssertEqual(try ExtensionEnablement.load(from: url), state)

        try Data("{\"disabled\": [\"a\"]}".utf8).write(to: url)
        XCTAssertEqual(try ExtensionEnablement.load(from: url), ExtensionEnablement(disabled: ["a"]))

        // A broken file is an error, not "everything on".
        try Data("{".utf8).write(to: url)
        XCTAssertThrowsError(try ExtensionEnablement.load(from: url))
    }
}
