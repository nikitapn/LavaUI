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

/// Everything but the tests: small, and sent whenever any of it changes.
public struct RunnerStatus: Codable, Equatable, Sendable {
    public var workspaceRoot: String
    public var phase: String
    public var busy: Bool
    public var logTail: String
    public var error: String

    public init(workspaceRoot: String = "", phase: String = "Connecting…", busy: Bool = false,
                logTail: String = "", error: String = "") {
        self.workspaceRoot = workspaceRoot
        self.phase = phase
        self.busy = busy
        self.logTail = logTail
        self.error = error
    }
}

/// Complete view-ready state. Sent on every `reset` (initial attach,
/// font-zoom view restart, remote reconnect) and when discovery replaces the
/// list — not on every change: with this repository's 1,855 tests it is
/// 287 KB, 143 ms for a release view to decode, and a run used to send it
/// once per test result. Changes go as `ModelToView.status` and `.tests`.
public struct RunnerSnapshot: Codable, Equatable, Sendable {
    public var status: RunnerStatus
    public var tests: [TestEntry]
    /// Which list `tests` is; a `TestUpdate`'s index means a position in it.
    public var generation: Int

    public init(status: RunnerStatus = RunnerStatus(), tests: [TestEntry] = [], generation: Int = 0) {
        self.status = status
        self.tests = tests
        self.generation = generation
    }
}

/// What changed about one test, by its position in the snapshot's list.
public struct TestUpdate: Codable, Equatable, Sendable {
    public var index: Int
    public var status: TestStatus
    public var duration: String
    public var output: String

    public init(index: Int, status: TestStatus, duration: String, output: String) {
        self.index = index
        self.status = status
        self.duration = duration
        self.output = output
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
    case status(RunnerStatus)
    /// Tests of list `generation` that changed. One of another generation is
    /// stale — a snapshot replaced the list after it was sent — and dropped.
    case tests(generation: Int, updates: [TestUpdate])
}
