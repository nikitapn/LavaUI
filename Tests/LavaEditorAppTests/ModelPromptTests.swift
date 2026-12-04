import Foundation
import LavaExtensionProtocol
import LavaUI
import XCTest
@testable import LavaEditorApp

/// A model's question in the palette: a pick narrowed as commands are, a
/// line of text, answered exactly once whatever closes it.
final class ModelPromptTests: XCTestCase {
    private var scratch: URL!
    private var saved: [String: String?] = [:]

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-prompt-\(UUID().uuidString)", isDirectory: true)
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

    /// Answers given, in order.
    private final class Answers: @unchecked Sendable {
        private let lock = NSLock()
        private var values: [String?] = []
        var all: [String?] { lock.withLock { values } }
        var respond: @Sendable (String?) -> Void { { value in self.lock.withLock { self.values.append(value) } } }
    }

    private let configurations = PromptRequest(id: 1, kind: .pick, title: "Configuration", placeholder: "Pick one",
                                               items: [PickItem(id: "pc-debug", label: "pc debug", description: "x86_64"),
                                                       PickItem(id: "arm-release", label: "arm release")])

    func testAPickIsNarrowedAndAnswersWithTheRowsID() {
        let session = EditorSession()
        let answers = Answers()
        session.showPrompt(configurations, from: "build", allowed: true, respond: answers.respond)
        let palette = session.commandPalette
        XCTAssertEqual(palette?.mode, .prompt)
        XCTAssertEqual(palette?.matches.map(\.title), ["pc debug", "arm release"])
        palette?.query = "arm"
        XCTAssertEqual(palette?.matches.map(\.id.raw), ["arm-release"])
        session.runCommand(palette!.matches[0])
        XCTAssertNil(session.commandPalette)
        XCTAssertEqual(answers.all, ["arm-release"])
        session.closeCommandPalette()
        XCTAssertEqual(answers.all, ["arm-release"], "once")
    }

    func testAnInputStartsWithItsValueAndAnswersWithTheText() {
        let session = EditorSession()
        let answers = Answers()
        session.showPrompt(PromptRequest(id: 2, kind: .input, title: "Target", value: "//app:main"),
                           from: "build", allowed: true, respond: answers.respond)
        XCTAssertEqual(session.commandPalette?.query, "//app:main")
        session.commandPalette?.query = "//app:tests"
        session.answerPrompt(session.commandPalette?.query)
        XCTAssertEqual(answers.all, ["//app:tests"])
    }

    func testClosingOrReplacingAQuestionAnswersNil() {
        let session = EditorSession()
        let closed = Answers(), replaced = Answers()
        session.showPrompt(configurations, from: "build", allowed: true, respond: closed.respond)
        session.closeCommandPalette()
        XCTAssertEqual(closed.all, [nil], "Escape")
        session.showPrompt(configurations, from: "build", allowed: true, respond: replaced.respond)
        session.openBufferPicker()
        XCTAssertEqual(replaced.all, [nil], "another palette over it")
        XCTAssertEqual(session.commandPalette?.mode, .buffers)
    }

    func testQuestionsNobodyAskedForOrOverAnotherAreRefused() {
        let session = EditorSession()
        let unasked = Answers(), first = Answers(), second = Answers(), repeated = Answers()
        session.showPrompt(configurations, from: "build", allowed: false, respond: unasked.respond)
        XCTAssertEqual(unasked.all, [nil])
        XCTAssertNil(session.commandPalette)

        session.showPrompt(configurations, from: "build", allowed: true, respond: first.respond)
        session.showPrompt(configurations, from: "other", allowed: true, respond: second.respond)
        XCTAssertEqual(second.all, [nil], "one question at a time")
        XCTAssertEqual(first.all, [], "the first is still open")

        session.closeCommandPalette()
        var twice = configurations
        twice.items.append(PickItem(id: "pc-debug", label: "again"))
        session.showPrompt(twice, from: "build", allowed: true, respond: repeated.respond)
        XCTAssertEqual(repeated.all, [nil], "rows whose ids repeat")
        MainQueue.drain()
        let log = session.extensionLog.entries.map(\.text).joined(separator: "\n")
        XCTAssertTrue(log.contains("without being asked"), log)
        XCTAssertTrue(log.contains("another question is open"), log)
    }
}
