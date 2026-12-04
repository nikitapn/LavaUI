import Foundation
import XCTest
@testable import LavaEditorApp
import LavaModelRuntime
import LavaUI

final class ExtensionLogTests: XCTestCase {
    private var scratch: URL!

    override func setUpWithError() throws {
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-extension-log-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: scratch, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: scratch)
    }

    private func lines(_ count: Int, from origin: String, kind: ExtensionLog.Kind = .output)
        -> [(Date, String, ExtensionLog.Kind, String)] {
        (0..<count).map { (Date(), origin, kind, "\(origin) \($0)") }
    }

    /// One extension printing without pause keeps only its own newest lines;
    /// another's — its failure above all — stay.
    func testEachSourceKeepsItsOwnLines() {
        let log = ExtensionLog()
        log.append(origin: "quiet.ext/model", kind: .failure, text: "trapped")
        log.append(lines(ExtensionLog.capacity + 500, from: "chatty.ext/view"))
        XCTAssertEqual(log.entries.filter { $0.source == "chatty.ext" }.count, ExtensionLog.capacity)
        XCTAssertEqual(log.entries.filter { $0.source == "chatty.ext" }.first?.text, "chatty.ext/view 500")
        XCTAssertEqual(log.entries.first { $0.source == "quiet.ext" }?.text, "trapped")

        log.append(lines(10, from: "chatty.ext/model"))
        XCTAssertEqual(log.entries.filter { $0.source == "chatty.ext" }.count, ExtensionLog.capacity)
        XCTAssertEqual(log.entries.filter { $0.source == "chatty.ext" }.last?.text, "chatty.ext/model 9")
    }

    func testFilterShowsOneSourceAndClearsOnlyIt() {
        let log = ExtensionLog()
        log.append(origin: ExtensionLog.editor, kind: .info, text: "reloaded")
        log.append(origin: "b.ext/model", kind: .output, text: "b says")
        log.append(origin: "a.ext/view", kind: .warning, text: "a warns")
        XCTAssertEqual(log.sources, [ExtensionLog.editor, "a.ext", "b.ext"])

        log.filter = "a.ext"
        XCTAssertEqual(log.shown.map(\.text), ["a warns"])
        XCTAssertTrue(log.text.hasSuffix("a.ext/view: a warns"))
        log.append(origin: "a.ext/model", kind: .output, text: "a again")
        XCTAssertEqual(log.shown.map(\.text), ["a warns", "a again"], "the filtered list follows new lines")

        log.clear()
        XCTAssertEqual(log.shown, [])
        log.filter = nil
        XCTAssertEqual(log.shown.map(\.text), ["reloaded", "b says"])
    }

    func testEachSourceIsWrittenToItsOwnFile() throws {
        let files = ExtensionLogFiles(directory: scratch)
        let log = ExtensionLog(files: files)
        log.sink.info("reloaded")
        log.sink.failure("the model trapped", from: "my.ext/model")
        log.sink.write(GuestLogLine(.stdout, "hello"), from: "my.ext/view")
        XCTAssertTrue(waitForMainQueue { log.entries.count == 3 })
        files.flush()

        let mine = try String(contentsOf: scratch.appendingPathComponent("extensions/my.ext.log"), encoding: .utf8)
        let rows = mine.split(separator: "\n").map(String.init)
        XCTAssertEqual(rows.count, 3, mine)
        XCTAssertTrue(rows[0].hasPrefix("--- ") && rows[0].hasSuffix(" LavaEditor \(getpid()) ---"), rows[0])
        XCTAssertTrue(rows[1].hasSuffix(" model FAILED: the model trapped"), rows[1])
        XCTAssertTrue(rows[2].hasSuffix(" view: hello"), rows[2])
        let editor = try String(contentsOf: scratch.appendingPathComponent("extensions.log"), encoding: .utf8)
        XCTAssertTrue(editor.hasSuffix(": reloaded\n"), editor)
        XCTAssertEqual(files.url(for: "../evil"), scratch.appendingPathComponent("extensions/.._evil.log"))
    }

    func testAFullFileIsRotated() throws {
        let files = ExtensionLogFiles(directory: scratch)
        let url = files.url(for: "big.ext")
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data(repeating: 0x41, count: Int(ExtensionLogFiles.rotateBytes)).write(to: url)
        files.write([(Date(), "big.ext/model", .output, "after")])
        files.flush()
        XCTAssertEqual(try Data(contentsOf: url.appendingPathExtension("1")).count, Int(ExtensionLogFiles.rotateBytes))
        XCTAssertTrue(try String(contentsOf: url, encoding: .utf8).hasSuffix(" model: after\n"))
    }

    func testStampIsLocalCalendarTime() {
        let time = Date(timeIntervalSince1970: 1_796_400_000.25) // 2026-12-04 15:20:00.250 UTC
        let offset = TimeZone.current.secondsFromGMT(for: time)
        let local = Date(timeIntervalSince1970: 1_796_400_000.25 + Double(offset))
        var calendar = Calendar(identifier: .gregorian)
        calendar.timeZone = TimeZone(secondsFromGMT: 0)!
        let c = calendar.dateComponents([.year, .month, .day, .hour, .minute, .second], from: local)
        let expected = String(format: "%04d-%02d-%02d %02d:%02d:%02d.250",
                              c.year!, c.month!, c.day!, c.hour!, c.minute!, c.second!)
        XCTAssertEqual(ExtensionLogFiles.stamp(time), expected)
    }

    private func waitForMainQueue(_ condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(2)
        while Date() < deadline {
            MainQueue.drain()
            if condition() { return true }
            Thread.sleep(forTimeInterval: 0.01)
        }
        return condition()
    }
}
