import LavaModelGuest
import SwiftTestProtocol

@_cdecl("lava_start")
func start() {
    ModelHost.start { () async -> Void in
        // One module, two roles. The editor runs an instance per runner tab,
        // which talks to its view, and one for the gutter lens, which it
        // asks through `EditorCommands`; each waits on the other's stream
        // for nothing.
        async let lens: Void = EditorCommands.serve { invocation in await TestLens.answer(invocation) }
        await TestRunnerModel().run()
        await lens
    }
}

/// Keep test discovery and execution in the same build tree, separate from
/// terminal builds. Swift Build shares generated module maps across debug
/// and release within a scratch path, and SwiftPM locks that path per build.
func runnerSwiftPM(_ subcommand: String, root: String) -> [String] {
    ["swift", subcommand, "--package-path", root, "--scratch-path", root + "/.build/lavaeditor-tests"]
}

/// Runs inside `model.wasm` next to the workspace (locally in LavaEditor OR
/// remotely on LavaEditorHost). Single-threaded on `ModelHostExecutor`, so all
/// state mutations are race-free without locks.
final class TestRunnerModel: @unchecked Sendable {
    private var status = RunnerStatus(workspaceRoot: ModelHost.workspaceRoot, phase: "Ready")
    private var tests: [TestEntry] = []
    /// Bumped whenever discovery replaces `tests`.
    private var generation = 0
    /// What changed since the view last heard: sent together at most every
    /// `flushInterval`, so a run of 1,855 tests is a few dozen small
    /// messages rather than 1,855 copies of the list.
    private var dirtyTests: Set<Int> = []
    private var statusDirty = false
    private var flushScheduled = false
    private static let flushInterval: Duration = .milliseconds(100)
    private var hasDiscoveredOnce = false
    private var activeProcess: HostProcess?
    private var activeTask: Task<Void, Never>?
    private var cancelledCurrent = false
    private var logLines: [String] = []
    private var discoveredBuffer: [TestEntry] = []
    private var discoveredSeen: Set<String> = []
    private var runCurrentIndex: Int?
    private var runTouched: Set<Int> = []

    func run() async {
        let decoder = BinaryDecoder()
        for await event in ModelChannel.events {
            switch event {
            case .reset:
                pushSnapshot()
                if !hasDiscoveredOnce && !status.busy {
                    hasDiscoveredOnce = true
                    startDiscover()
                }
            case .message(let bytes):
                guard let command = try? decoder.decode(ViewToModel.self, from: bytes) else {
                    ModelHost.log("SwiftTestModel: ignored undecodable command (\(bytes.count) bytes)")
                    continue
                }
                handle(command)
            }
        }
    }

    private func handle(_ command: ViewToModel) {
        switch command {
        case .discover:
            hasDiscoveredOnce = true
            startDiscover()
        case .runAll(let filter):
            startRun(filter: filter, singleID: nil)
        case .runOne(let id):
            startRun(filter: "", singleID: id)
        case .cancel:
            cancelActive()
        case .openFailure(let id):
            openFailure(id)
        }
    }

    /// Asks the editor to open where the test failed: the first
    /// `File.swift:line[:column]` in its output. The path is the one the
    /// compiler printed, on this machine; the host checks it is inside the
    /// workspace.
    private func openFailure(_ id: String) {
        guard let test = tests.first(where: { $0.id == id }) else { return }
        guard let (path, line, column) = Self.failureLocation(in: test.output) else {
            ModelEditor.showNotice("\(test.name): no source location in its output")
            return
        }
        if !ModelEditor.openFile(path, line: line, column: column) {
            ModelEditor.showNotice("\(test.name): cannot open \(path)")
        }
    }

    /// `path`, line and column (0 when not given) of the first
    /// `….swift:<line>` in `output`; the path runs back to a space, a
    /// parenthesis or the start of the line.
    static func failureLocation(in output: String) -> (String, Int, Int)? {
        for line in output.split(whereSeparator: \.isNewline) {
            let text = Array(stripANSI(String(line)).utf8)
            let marker = Array(".swift:".utf8)
            var at = 0
            while at + marker.count <= text.count {
                guard Array(text[at..<(at + marker.count)]) == marker else { at += 1; continue }
                var start = at
                while start > 0, ![32, 40, 9, 39, 34].contains(text[start - 1]) { start -= 1 }
                func number(from index: inout Int) -> Int {
                    var value = 0
                    while index < text.count, (48...57).contains(text[index]) {
                        value = value * 10 + Int(text[index] - 48)
                        index += 1
                    }
                    return value
                }
                var index = at + marker.count
                let lineNumber = number(from: &index)
                var column = 0
                if index < text.count, text[index] == 58 {
                    index += 1
                    column = number(from: &index)
                }
                if lineNumber > 0, start < at {
                    return (String(decoding: text[start..<(at + 6)], as: UTF8.self), lineNumber, column)
                }
                at += marker.count
            }
        }
        return nil
    }

    private func cancelActive() {
        guard status.busy else { return }
        cancelledCurrent = true
        activeProcess?.stop()
        status.phase = "Cancelling…"
        statusChanged(now: true)
    }

    private func startDiscover() {
        guard !status.busy else { return }
        cancelledCurrent = false
        logLines.removeAll()
        status.busy = true
        status.phase = "Discovering tests…"
        status.error = ""
        status.logTail = ""
        statusChanged(now: true)

        activeTask = Task { [self] in
            discoveredBuffer.removeAll()
            discoveredSeen.removeAll()
            let previousByID = Dictionary(uniqueKeysWithValues: tests.map { ($0.id, $0) })

            let command = runnerSwiftPM("test", root: ModelHost.workspaceRoot) + ["list"]
            let code = await runHostCommand(command) { line in
                self.appendLog(line)
                if let entry = Self.parseTestListLine(line), self.discoveredSeen.insert(entry.id).inserted {
                    var item = entry
                    if let prev = previousByID[entry.id] {
                        item.status = prev.status
                        item.duration = prev.duration
                        item.output = prev.output
                    }
                    self.discoveredBuffer.append(item)
                }
            }

            status.busy = false
            status.logTail = logLines.suffix(12).joined(separator: "\n")
            if cancelledCurrent {
                status.phase = "Cancelled"
            } else if code != 0 {
                status.phase = "Discovery failed (exit \(code))"
                status.error = Self.firstDiagnostic(in: logLines)
                    ?? "`swift test list` exited with status \(code)."
            } else {
                tests = discoveredBuffer
                generation += 1
                status.phase = discoveredBuffer.isEmpty
                    ? "No SwiftPM tests found"
                    : "Found \(discoveredBuffer.count) tests"
                status.error = ""
            }
            // A new list goes whole; a failed discovery changed only the status.
            if cancelledCurrent || code != 0 { statusChanged(now: true) } else { pushSnapshot() }
        }
    }

    private func startRun(filter: String, singleID: String?) {
        guard !status.busy else { return }
        cancelledCurrent = false
        logLines.removeAll()

        let targets: [Int]
        let swiftFilter: String?
        if let singleID {
            targets = tests.indices.filter { tests[$0].id == singleID }
            swiftFilter = "^" + Self.escapeRegex(singleID) + "$"
        } else {
            let trimmed = Self.trim(filter)
            if trimmed.isEmpty {
                targets = Array(tests.indices)
                swiftFilter = nil
            } else {
                let lower = trimmed.lowercased()
                targets = tests.indices.filter {
                    tests[$0].id.lowercased().contains(lower)
                }
                swiftFilter = trimmed
            }
        }

        for idx in targets {
            tests[idx].status = .running
            tests[idx].duration = ""
            tests[idx].output = ""
            dirtyTests.insert(idx)
        }
        status.busy = true
        status.error = ""
        status.logTail = ""
        status.phase = singleID.map { "Running \($0)…" } ?? "Running \(targets.count) tests…"
        statusChanged(now: true)

        var argv = runnerSwiftPM("test", root: ModelHost.workspaceRoot)
        if let swiftFilter, !swiftFilter.isEmpty {
            argv += ["--filter", swiftFilter]
        }

        activeTask = Task { [self] in
            runCurrentIndex = targets.count == 1 ? targets.first : nil
            runTouched.removeAll()

            let code = await runHostCommand(argv) { line in
                self.appendLog(line)
                if let update = Self.parseTestRunLine(line) {
                    if let idx = self.findTestIndex(matching: update.name) {
                        self.runCurrentIndex = idx
                        self.runTouched.insert(idx)
                        self.tests[idx].status = update.status
                        if !update.duration.isEmpty {
                            self.tests[idx].duration = update.duration
                        }
                        self.status.logTail = self.logLines.suffix(12).joined(separator: "\n")
                        self.testChanged(idx)
                        self.statusChanged()
                    }
                } else if Self.looksLikeFailureDetail(line), let idx = self.runCurrentIndex {
                    let existing = self.tests[idx].output
                    if existing.count < 2048 {
                        self.tests[idx].output = existing.isEmpty ? line : existing + "\n" + line
                        self.testChanged(idx)
                    }
                }
            }

            // Reconcile any targeted tests that never reported a terminal line.
            for idx in targets where tests[idx].status == .running {
                dirtyTests.insert(idx)
                if cancelledCurrent {
                    tests[idx].status = .idle
                } else if code == 0 {
                    tests[idx].status = runTouched.contains(idx) ? .passed : .skipped
                } else {
                    tests[idx].status = .failed
                    if tests[idx].output.isEmpty {
                        tests[idx].output = Self.firstDiagnostic(in: logLines) ?? "Failed (exit \(code))"
                    }
                }
            }

            status.busy = false
            status.logTail = logLines.suffix(12).joined(separator: "\n")
            if cancelledCurrent {
                status.phase = "Cancelled"
            } else {
                let passed = targets.filter { tests[$0].status == .passed }.count
                let failed = targets.filter { tests[$0].status == .failed }.count
                if code != 0 && failed == 0 {
                    status.phase = "Build or test failed (exit \(code))"
                    status.error = Self.firstDiagnostic(in: logLines)
                        ?? "`swift test` exited with status \(code)."
                } else {
                    status.phase = failed == 0
                        ? "Passed (\(passed)/\(targets.count))"
                        : "Finished: \(passed) passed, \(failed) failed"
                }
            }
            statusChanged(now: true)
        }
    }

    private func runHostCommand(_ argv: [String], onLine: @escaping @Sendable (String) -> Void) async -> Int32 {
        let process: HostProcess
        do {
            process = try HostProcess.start(argv)
        } catch {
            appendLog("Failed to spawn \(argv.joined(separator: " "))")
            return -1
        }
        activeProcess = process

        let stdoutTask = Task {
            await Self.readLines(from: process.output, onLine: onLine)
        }
        let stderrTask = Task {
            await Self.readLines(from: process.errors, onLine: onLine)
        }

        let status = await process.exitStatus
        await stdoutTask.value
        await stderrTask.value
        if activeProcess === process {
            activeProcess = nil
        }
        return status
    }

    private static func readLines(from stream: AsyncStream<[UInt8]>, onLine: (String) -> Void) async {
        var buffer: [UInt8] = []
        for await chunk in stream {
            buffer.append(contentsOf: chunk)
            var start = 0
            for i in 0..<buffer.count where buffer[i] == 0x0A {
                var end = i
                if end > start && buffer[end - 1] == 0x0D { end -= 1 }
                let line = String(decoding: buffer[start..<end], as: UTF8.self)
                onLine(line)
                start = i + 1
            }
            if start > 0 {
                buffer.removeFirst(start)
            }
        }
        if !buffer.isEmpty {
            let line = String(decoding: buffer, as: UTF8.self)
            onLine(line)
        }
    }

    private func appendLog(_ line: String) {
        let clean = Self.stripANSI(line)
        guard !clean.isEmpty else { return }
        logLines.append(clean)
        if logLines.count > 120 {
            logLines.removeFirst(logLines.count - 120)
        }
    }

    /// The whole state: on attach and when the list itself changed. Whatever
    /// was waiting to be sent is in it.
    private func pushSnapshot() {
        dirtyTests.removeAll()
        statusDirty = false
        _ = try? ModelChannel.send(ModelToView.snapshot(
            RunnerSnapshot(status: status, tests: tests, generation: generation)))
    }

    private func testChanged(_ index: Int) {
        dirtyTests.insert(index)
        scheduleFlush()
    }

    /// `now` for an edge the user is waiting to see — a run starting or
    /// ending — rather than one of many in a stream.
    private func statusChanged(now: Bool = false) {
        statusDirty = true
        if now { flush() } else { scheduleFlush() }
    }

    private func scheduleFlush() {
        guard !flushScheduled else { return }
        flushScheduled = true
        Task { [self] in
            try? await Task.sleep(for: Self.flushInterval)
            flushScheduled = false
            flush()
        }
    }

    /// Sends what changed: the tests first, so a status saying a run ended
    /// never arrives ahead of the results it counts.
    private func flush() {
        if !dirtyTests.isEmpty {
            let updates = dirtyTests.sorted().map {
                TestUpdate(index: $0, status: tests[$0].status, duration: tests[$0].duration, output: tests[$0].output)
            }
            dirtyTests.removeAll()
            _ = try? ModelChannel.send(ModelToView.tests(generation: generation, updates: updates))
        }
        if statusDirty {
            statusDirty = false
            _ = try? ModelChannel.send(ModelToView.status(status))
        }
    }

    // MARK: - Output parsers (stdlib-only, no Foundation)

    private static func parseTestListLine(_ raw: String) -> TestEntry? {
        let line = trim(stripANSI(raw))
        guard !line.isEmpty, !line.contains(" "), !line.hasPrefix("["), !line.hasPrefix("/") else {
            return nil
        }
        guard let slash = line.firstIndex(of: "/") else { return nil }
        let suite = String(line[..<slash])
        let name = String(line[line.index(after: slash)...])
        guard !suite.isEmpty, !name.isEmpty, suite.contains(".") else { return nil }
        return TestEntry(id: line, suite: suite, name: name)
    }

    private struct RunUpdate {
        let name: String
        let status: TestStatus
        let duration: String
    }

    /// Parses both XCTest (`Test Case 'Suite.testFoo' passed (0.002 seconds)`)
    /// and Swift Testing (`Test foo() passed after 0.001 seconds`) lines.
    private static func parseTestRunLine(_ raw: String) -> RunUpdate? {
        let line = trim(stripANSI(raw))
        // XCTest format: Test Case 'Suite.testName' started/passed/failed/skipped ...
        if let quoteStart = firstRange(of: "Test Case '", in: line) {
            let afterStart = line[quoteStart.upperBound...]
            guard let quoteEnd = afterStart.firstIndex(of: "'") else { return nil }
            let rawName = String(afterStart[..<quoteEnd])
            let rest = String(afterStart[afterStart.index(after: quoteEnd)...])
            if rest.contains(" started") {
                return RunUpdate(name: rawName, status: .running, duration: "")
            } else if rest.contains(" passed") {
                return RunUpdate(name: rawName, status: .passed, duration: extractParens(rest))
            } else if rest.contains(" failed") {
                return RunUpdate(name: rawName, status: .failed, duration: extractParens(rest))
            } else if rest.contains(" skipped") {
                return RunUpdate(name: rawName, status: .skipped, duration: "")
            }
            return nil
        }

        // Swift Testing format: "◇ Test foo() started." / "✔ Test foo() passed after 0.001 seconds."
        if let testRange = firstRange(of: "Test ", in: line) {
            let after = line[testRange.upperBound...]
            for (keyword, status) in [
                (" passed after ", TestStatus.passed),
                (" failed after ", TestStatus.failed),
                (" skipped", TestStatus.skipped),
                (" started", TestStatus.running),
            ] {
                if let kw = firstRange(of: keyword, in: after) {
                    let rawName = trim(String(after[..<kw.lowerBound])).trimmingQuotes()
                    guard !rawName.isEmpty else { return nil }
                    let duration: String
                    if keyword.contains("after") {
                        duration = trim(String(after[kw.upperBound...])).trimmingTrailingDot()
                    } else {
                        duration = ""
                    }
                    return RunUpdate(name: rawName, status: status, duration: duration)
                }
            }
        }
        return nil
    }

    private func findTestIndex(matching rawName: String) -> Int? {
        // Direct match (e.g. "Target.Suite/testFoo")
        if let exact = tests.firstIndex(where: { $0.id == rawName }) {
            return exact
        }
        // XCTest reports "Suite.testFoo" (without target prefix, dot instead of slash)
        if let dot = rawName.lastIndex(of: ".") {
            let suitePart = String(rawName[..<dot])
            let methodPart = String(rawName[rawName.index(after: dot)...])
            if let match = tests.firstIndex(where: {
                $0.name == methodPart && ($0.suite == suitePart || $0.suite.hasSuffix("." + suitePart))
            }) {
                return match
            }
        }
        // Swift Testing short name match (e.g. "testFoo()")
        return tests.firstIndex(where: { $0.name == rawName || $0.id.hasSuffix("/" + rawName) })
    }

    private static func looksLikeFailureDetail(_ raw: String) -> Bool {
        let line = stripANSI(raw)
        return line.contains("error:") || line.contains("XCTAssert")
            || line.contains("Expectation failed") || line.contains("Issue recorded")
    }

    private static func firstDiagnostic(in lines: [String]) -> String? {
        if let match = lines.last(where: {
            $0.contains("error:") || $0.contains("XCTAssert") || $0.contains("Expectation failed")
        }) {
            return String(match.prefix(320))
        }
        return lines.last.map { String($0.prefix(320)) }
    }

    private static func extractParens(_ text: String) -> String {
        guard let open = text.firstIndex(of: "("),
              let close = text[open...].firstIndex(of: ")") else { return "" }
        return String(text[text.index(after: open)..<close])
    }

    private static func firstRange(of needle: String, in haystack: Substring) -> Range<Substring.Index>? {
        guard !needle.isEmpty else { return nil }
        var idx = haystack.startIndex
        while idx < haystack.endIndex {
            if haystack[idx...].hasPrefix(needle) {
                return idx..<haystack.index(idx, offsetBy: needle.count)
            }
            idx = haystack.index(after: idx)
        }
        return nil
    }

    private static func firstRange(of needle: String, in haystack: String) -> Range<String.Index>? {
        firstRange(of: needle, in: haystack[...])
    }

    private static func trim(_ text: String) -> String {
        let trimmed = text.drop { $0 == " " || $0 == "\t" || $0 == "\r" || $0 == "\n" }
        var end = trimmed.endIndex
        while end > trimmed.startIndex {
            let prev = trimmed.index(before: end)
            let ch = trimmed[prev]
            if ch == " " || ch == "\t" || ch == "\r" || ch == "\n" {
                end = prev
            } else {
                break
            }
        }
        return String(trimmed[..<end])
    }

    static func stripANSI(_ text: String) -> String {
        var out = ""
        var i = text.startIndex
        while i < text.endIndex {
            if text[i] == "\u{1B}" {
                let next = text.index(after: i)
                if next < text.endIndex && text[next] == "[" {
                    i = text.index(after: next)
                    while i < text.endIndex {
                        let v = text[i].asciiValue ?? 0
                        i = text.index(after: i)
                        if v >= 0x40 && v <= 0x7E { break }
                    }
                    continue
                }
            }
            out.append(text[i])
            i = text.index(after: i)
        }
        return out
    }

    static func escapeRegex(_ text: String) -> String {
        let special: Set<Character> = ["\\", ".", "+", "*", "?", "(", ")", "[", "]", "{", "}", "^", "$", "|"]
        var out = ""
        for ch in text {
            if special.contains(ch) { out.append("\\") }
            out.append(ch)
        }
        return out
    }
}

private extension String {
    func trimmingQuotes() -> String {
        var s = self[...]
        if s.first == "\"" { s = s.dropFirst() }
        if s.last == "\"" { s = s.dropLast() }
        return String(s)
    }

    func trimmingTrailingDot() -> String {
        if hasSuffix(".") { return String(dropLast()) }
        return self
    }
}
