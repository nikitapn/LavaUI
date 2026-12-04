import LavaExtensionProtocol
import XCTest
@testable import LavaProjectCore

final class ProjectDecorationsTests: XCTestCase {
    func testAFileTakesItsMarkAndItsFoldersTheLoudestBeneath() {
        let marks = ProjectDecorations(providers: [[
            FileDecoration(path: "Sources/App/main.swift", tone: .error, badge: "2", tooltip: "2 errors"),
            FileDecoration(path: "Sources/App/view.swift", tone: .warning, badge: "1"),
            FileDecoration(path: "Sources/Core/a.swift", tone: .info),
        ]])
        XCTAssertEqual(marks.mark(for: "Sources/App/main.swift", isDirectory: false),
                       .init(tone: .error, badges: ["2"], tooltip: "2 errors"))
        XCTAssertEqual(marks.mark(for: "Sources/App", isDirectory: true)?.tone, .error)
        XCTAssertEqual(marks.mark(for: "Sources/Core", isDirectory: true)?.tone, .info)
        XCTAssertEqual(marks.mark(for: "Sources", isDirectory: true)?.tone, .error)
        XCTAssertEqual(marks.mark(for: "", isDirectory: true)?.tone, .error)
        // A folder shows only its tone; badges are said of a row itself.
        XCTAssertEqual(marks.mark(for: "Sources", isDirectory: true)?.badges, [])
        XCTAssertNil(marks.mark(for: "README.md", isDirectory: false))
        XCTAssertNil(marks.mark(for: "Tests", isDirectory: true))
    }

    func testProvidersMergeLoudestToneAndEveryBadgeInOrder() {
        let marks = ProjectDecorations(providers: [
            [FileDecoration(path: "a.swift", tone: .warning, badge: "W", tooltip: "lint")],
            [FileDecoration(path: "a.swift", tone: .dim, badge: "TODO", tooltip: "")],
            [FileDecoration(path: "a.swift", tone: .error, badge: "", tooltip: "build")],
        ])
        XCTAssertEqual(marks.mark(for: "a.swift", isDirectory: false),
                       .init(tone: .error, badges: ["W", "TO"], tooltip: "lint\nbuild"))
    }

    func testQuietTonesAndNonPropagatingMarksStayOnTheirRow() {
        let marks = ProjectDecorations(providers: [[
            FileDecoration(path: "gen/out.c", tone: .dim),
            FileDecoration(path: "src/x.c", tone: .error, propagates: false),
            FileDecoration(path: "src/y.c", badge: "3"),
        ]])
        XCTAssertEqual(marks.mark(for: "gen/out.c", isDirectory: false)?.tone, .dim)
        XCTAssertNil(marks.mark(for: "gen", isDirectory: true))
        XCTAssertNil(marks.mark(for: "src", isDirectory: true))
        // A badge with no colour leaves the row git's.
        XCTAssertEqual(marks.mark(for: "src/y.c", isDirectory: false), .init(tone: nil, badges: ["3"], tooltip: ""))
    }

    func testAFolderSaidOfItselfKeepsItsOwnBadge() {
        let marks = ProjectDecorations(providers: [[
            FileDecoration(path: "vendor", tone: .dim, badge: "V"),
            FileDecoration(path: "vendor/lib/a.c", tone: .warning),
        ]])
        XCTAssertEqual(marks.mark(for: "vendor", isDirectory: true), .init(tone: .warning, badges: ["V"], tooltip: ""))
    }

    func testPathsAreTreePathsOrNothing() {
        XCTAssertEqual(ProjectDecorations.relativePath("/w/p/Sources/a.swift", root: "/w/p"), "Sources/a.swift")
        XCTAssertEqual(ProjectDecorations.relativePath("/w/p", root: "/w/p/"), "")
        XCTAssertEqual(ProjectDecorations.relativePath("Sources/", root: "/w/p"), "Sources")
        XCTAssertEqual(ProjectDecorations.relativePath("./a.swift", root: "/w/p"), "a.swift")
        XCTAssertNil(ProjectDecorations.relativePath("/w/pp/a.swift", root: "/w/p"))
        XCTAssertNil(ProjectDecorations.relativePath("/elsewhere/a.swift", root: "/w/p"))
        XCTAssertNil(ProjectDecorations.relativePath("../a.swift", root: "/w/p"))
        XCTAssertNil(ProjectDecorations.relativePath("/w/p/../q/a.swift", root: "/w/p"))
    }
}
