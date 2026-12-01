import LavaBinaryCoding

/// Per-test execution state shared between `SwiftTestModel` and `SwiftTestView`.
public enum TestStatus: UInt8, Codable, Equatable, Sendable {
    case idle = 0
    case running = 1
    case passed = 2
    case failed = 3
    case skipped = 4
}

/// One discovered SwiftPM test case.
public struct TestEntry: Codable, Equatable, Sendable {
    /// Full SwiftPM identifier, e.g. `"MyTests.ParserTests/testEmpty"`.
    public var id: String
    /// Module + suite prefix, e.g. `"MyTests.ParserTests"`.
    public var suite: String
    /// Short method name, e.g. `"testEmpty"`.
    public var name: String
    public var status: TestStatus
    public var duration: String
    public var output: String

    public init(
        id: String,
        suite: String,
        name: String,
        status: TestStatus = .idle,
        duration: String = "",
        output: String = ""
    ) {
        self.id = id
        self.suite = suite
        self.name = name
        self.status = status
        self.duration = duration
        self.output = output
    }
}

/// Complete view-ready state pushed by `model.wasm` on every update and on
/// every `reset` (initial attach, font-zoom view restart, or remote reconnect).
public struct RunnerSnapshot: Codable, Equatable, Sendable {
    public var workspaceRoot: String
    public var phase: String
    public var busy: Bool
    public var tests: [TestEntry]
    public var logTail: String
    public var error: String

    public init(
        workspaceRoot: String = "",
        phase: String = "Connecting…",
        busy: Bool = false,
        tests: [TestEntry] = [],
        logTail: String = "",
        error: String = ""
    ) {
        self.workspaceRoot = workspaceRoot
        self.phase = phase
        self.busy = busy
        self.tests = tests
        self.logTail = logTail
        self.error = error
    }
}

/// Messages sent from `view.wasm` → `model.wasm`.
public enum ViewToModel: Codable, Equatable, Sendable {
    case discover
    case runAll(filter: String)
    case runOne(id: String)
    case cancel
    /// Open the source of a failed test's first reported issue in the editor.
    case openFailure(id: String)
}

/// Messages sent from `model.wasm` → `view.wasm`.
public enum ModelToView: Codable, Equatable, Sendable {
    case snapshot(RunnerSnapshot)
}
