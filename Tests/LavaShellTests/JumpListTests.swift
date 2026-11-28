import Foundation
import XCTest
@testable import LavaShell

final class JumpListTests: XCTestCase {
    private var directory: URL!

    override func setUp() {
        directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("jumplist-\(UUID().uuidString)", isDirectory: true)
    }

    override func tearDown() {
        try? FileManager.default.removeItem(at: directory)
    }

    func testDirectoryFollowsXDGDataHome() {
        XCTAssertEqual(JumpList.directory(environment: ["XDG_DATA_HOME": "/d", "HOME": "/h"]).path,
                       "/d/lava/jumplists")
        XCTAssertEqual(JumpList.directory(environment: ["HOME": "/h"]).path,
                       "/h/.local/share/lava/jumplists")
    }

    func testUpdateKeepsOtherSectionsAndRoundTrips() {
        JumpList.update(appId: "App", in: directory) {
            $0.set(.init(id: "a", title: "A", items: [.opening("/x/one")]))
        }
        JumpList.update(appId: "App", in: directory) {
            $0.set(.init(id: "b", title: "B", items: [.opening("/x/two")]))
        }
        JumpList.update(appId: "App", in: directory) {
            $0.set(.init(id: "a", title: "A", items: [.opening("/x/three")]))
        }
        let list = JumpList.read(appId: "App", in: directory)
        XCTAssertEqual(list?.sections.map(\.id), ["a", "b"])
        XCTAssertEqual(list?[section: "a"]?.items.map(\.path), ["/x/three"])
        XCTAssertEqual(list?[section: "b"]?.items.first?.arguments, ["/x/two"])
    }

    func testAnIdThatLeavesTheFolderIsRefused() {
        JumpList.update(appId: "../evil", in: directory) {
            $0.set(.init(id: "a", title: "A", items: []))
        }
        XCTAssertNil(JumpList.read(appId: "../evil", in: directory))
        XCTAssertFalse(FileManager.default.fileExists(atPath: directory.deletingLastPathComponent()
            .appendingPathComponent("evil.json").path))
    }

    func testUnreadableFileReadsAsNone() throws {
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try Data("{ not json".utf8).write(to: directory.appendingPathComponent("App.json"))
        XCTAssertNil(JumpList.read(appId: "App", in: directory))
    }

    func testOpeningNamesAndAbbreviates() {
        let item = JumpList.Item.opening("/home/u/projects/HelloWorld", home: "/home/u")
        XCTAssertEqual(item.title, "HelloWorld")
        XCTAssertEqual(item.detail, "~/projects")
        XCTAssertEqual(JumpList.Item.opening("/home/u/a", home: "/home/u").detail, "~")
        XCTAssertEqual(JumpList.Item.opening("/opt/a", home: "/home/u").detail, "/opt")
        XCTAssertEqual(JumpList.Item.opening("/w/lava.lavaworkspace", title: "lava").title, "lava")
    }

    func testVisibleDropsMissingPathsCapsAndDropsEmptySections() {
        let list = JumpList(sections: [
            .init(id: "a", title: "A", items: (1...9).map { .opening("/p/\($0)") }),
            .init(id: "b", title: "B", items: [.opening("/gone")]),
            .init(id: "c", title: "C", items: [.init(title: "No path", arguments: ["--x"])]),
        ])
        let shown = list.visible(limit: 3) { $0 != "/gone" && $0 != "/p/2" }
        XCTAssertEqual(shown.map(\.id), ["a", "c"])
        XCTAssertEqual(shown[0].items.map(\.title), ["1", "3", "4"])
    }

    func testArgumentsSurviveExecQuoting() {
        let entry = DesktopEntry(id: "e", name: "E", exec: "editor --new %F")
        for argument in ["/plain", "/with space", "/q\"uote", "/dollar$HOME", "/back\\slash",
                         "/per%cent", "%f", "/tick`x`"] {
            var copy = entry
            copy.exec = entry.command().map(DesktopEntry.quoted).joined(separator: " ")
                + " " + DesktopEntry.quoted(argument)
            XCTAssertEqual(copy.command(), ["editor", "--new", argument], argument)
        }
    }
}
