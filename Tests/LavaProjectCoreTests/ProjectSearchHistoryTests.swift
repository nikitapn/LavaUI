import Foundation
import LavaProjectCore
import XCTest

final class ProjectSearchHistoryTests: XCTestCase {
    func testRecordingPutsAValueFirstOnce() {
        var history = ProjectSearchHistory()
        history.record("blink", in: .query)
        history.record("frame", in: .query)
        history.record("blink", in: .query)
        history.record("  ", in: .query)
        history.record("*.swift", in: .include)
        XCTAssertEqual(history.query, ["blink", "frame"])
        XCTAssertEqual(history.include, ["*.swift"])
        XCTAssertEqual(history.exclude, [])
    }

    func testTheListIsCapped() {
        var history = ProjectSearchHistory()
        for i in 0..<(ProjectSearchHistory.limit + 5) { history.record("q\(i)", in: .exclude) }
        XCTAssertEqual(history.exclude.count, ProjectSearchHistory.limit)
        XCTAssertEqual(history.exclude.first, "q\(ProjectSearchHistory.limit + 4)")
    }

    func testWalkingBackAndForthReturnsToWhatWasTyped() {
        let list = ["newest", "middle", "oldest"]
        var cursor = ProjectSearchHistory.Cursor()
        XCTAssertNil(cursor.step(older: false, in: list, current: "typing"), "nothing newer than the field")
        XCTAssertEqual(cursor.step(older: true, in: list, current: "typing"), "newest")
        XCTAssertEqual(cursor.step(older: true, in: list, current: "newest"), "middle")
        XCTAssertEqual(cursor.step(older: true, in: list, current: "middle"), "oldest")
        XCTAssertNil(cursor.step(older: true, in: list, current: "oldest"), "nothing older")
        XCTAssertEqual(cursor.step(older: false, in: list, current: "oldest"), "middle")
        XCTAssertEqual(cursor.step(older: false, in: list, current: "middle"), "newest")
        XCTAssertEqual(cursor.step(older: false, in: list, current: "newest"), "typing")
        XCTAssertNil(cursor.index)
    }

    func testAFieldShowingTheNewestEntrySkipsIt() {
        let list = ["blink", "frame"]
        var cursor = ProjectSearchHistory.Cursor()
        XCTAssertEqual(cursor.step(older: true, in: list, current: "blink"), "frame")
        XCTAssertEqual(cursor.step(older: false, in: list, current: "frame"), "blink")
        XCTAssertNil(cursor.index)
    }

    func testOnlyTheMostRecentlyUsedFoldersAreKept() {
        var all: [String: ProjectSearchHistory] = [:]
        for i in 0..<(ProjectSearchHistory.folderLimit + 3) {
            var history = ProjectSearchHistory(query: ["q"])
            history.lastUsed = Double(i)
            all["folder:/f\(i)"] = history
        }
        all["folder:/never-stamped"] = ProjectSearchHistory(query: ["old"])
        let kept = ProjectSearchHistory.pruned(all)
        XCTAssertEqual(kept.count, ProjectSearchHistory.folderLimit)
        XCTAssertNil(kept["folder:/never-stamped"])
        XCTAssertNil(kept["folder:/f2"], "among the oldest")
        XCTAssertNotNil(kept["folder:/f3"])
        XCTAssertNotNil(kept["folder:/f\(ProjectSearchHistory.folderLimit + 2)"])
        XCTAssertEqual(ProjectSearchHistory.pruned(["a": ProjectSearchHistory()]).count, 1)
    }

    func testTheFileReadsWithFieldsMissing() throws {
        let history = try JSONDecoder().decode(ProjectSearchHistory.self, from: Data(#"{"query": ["a"]}"#.utf8))
        XCTAssertEqual(history, ProjectSearchHistory(query: ["a"]))
    }
}
