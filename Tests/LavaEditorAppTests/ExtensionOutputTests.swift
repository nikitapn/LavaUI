import Foundation
import LavaUI
import XCTest
@testable import LavaEditorApp

/// Extensions' output channels: lines as they come, whatever pieces they
/// come in, capped, and the panel brought up only for something the user did.
final class ExtensionOutputTests: XCTestCase {
    private var scratch: URL!
    private var saved: [String: String?] = [:]

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-output-\(UUID().uuidString)", isDirectory: true)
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

    func testLinesComeWholeWhateverPiecesTheyArriveIn() {
        let output = ExtensionOutput()
        let build = output.channel("Build", of: "build.tool")
        for piece in ["[1/3] CX", "X a.o\n../a.cc:1:2: err", "or: boom\nprogress 10%\rprogress 100%\n",
                      "\u{1B}[31mFAILED:\u{1B}[0m a.o\npart"] {
            output.append(piece, to: build)
        }
        XCTAssertEqual(build.lines.map(\.text), ["[1/3] CXX a.o", "../a.cc:1:2: error: boom", "progress 100%", "FAILED: a.o"])
        XCTAssertEqual(build.partial, "part", "the last line waits for its newline")
        XCTAssertEqual(build.text, "[1/3] CXX a.o\n../a.cc:1:2: error: boom\nprogress 100%\nFAILED: a.o\n",
                       "the editor's buffer is the same lines")
        XCTAssertEqual(build.characters, build.text.count)
        XCTAssertEqual(ExtensionOutput.severity(of: build.lines[1].text), .error)
        XCTAssertEqual(ExtensionOutput.severity(of: build.lines[3].text), .error)
        XCTAssertNil(ExtensionOutput.severity(of: build.lines[0].text))
        XCTAssertEqual(ExtensionOutput.severity(of: "x.h:3: warning: hm"), .warning)

        let other = output.channel("Tests", of: "build.tool")
        XCTAssertEqual(output.channels.map(\.key), ["build.tool/Build", "build.tool/Tests"])
        XCTAssertTrue(output.channel("Build", of: "build.tool") === build, "one channel per name")
        output.clear(build)
        XCTAssertEqual(build.lines, [])
        XCTAssertEqual(build.text, "")
        XCTAssertEqual(build.partial, "")
        _ = other
    }

    func testAChannelKeepsItsNewestLines() {
        let output = ExtensionOutput()
        let build = output.channel("Build", of: "build.tool")
        output.append((1...(ExtensionOutput.capacity + 5)).map { "line \($0)" }.joined(separator: "\n") + "\n", to: build)
        XCTAssertEqual(build.lines.count, ExtensionOutput.capacity)
        XCTAssertEqual(build.lines.first?.text, "line 6")
        XCTAssertEqual(build.lines.last?.text, "line \(ExtensionOutput.capacity + 5)")
        XCTAssertTrue(build.text.hasPrefix("line 6\n"), "the buffer drops the same lines")
        XCTAssertEqual(build.characters, build.text.count)
    }

    func testThePanelComesUpOnlyForSomethingTheUserDid() {
        let session = EditorSession()
        session.extensionOutputArrived("Build", text: "started\n", clear: true, show: true, from: "build.tool")
        XCTAssertFalse(session.terminal.isOpen && session.terminal.content == .output, "nobody asked")
        XCTAssertEqual(session.extensionOutput.shown?.lines.map(\.text), ["started"], "but the text is kept")

        session.extensionSettingsRelay.intent.begin("build.tool")
        session.extensionOutputArrived("Build", text: "", clear: false, show: true, from: "build.tool")
        session.extensionSettingsRelay.intent.end("build.tool")
        XCTAssertTrue(session.terminal.isOpen)
        XCTAssertEqual(session.terminal.content, .output)
        XCTAssertEqual(session.extensionOutput.selected, "build.tool/Build")
    }
}
