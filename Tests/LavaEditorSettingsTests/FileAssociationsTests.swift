import XCTest
@testable import LavaEditorSettings

final class FileAssociationsTests: XCTestCase {
    func testPatternsMatchTheWholeNameCaseIgnored() {
        let associations = FileAssociations(["*.mustache": "html", "Jenkinsfile": "groovy", "?.txt": "markdown"])
        XCTAssertEqual(associations.language(forFileName: "page.mustache"), "html")
        XCTAssertEqual(associations.language(forFileName: "PAGE.Mustache"), "html")
        XCTAssertEqual(associations.language(forFileName: "jenkinsfile"), "groovy")
        XCTAssertEqual(associations.language(forFileName: "a.txt"), "markdown")
        XCTAssertNil(associations.language(forFileName: "ab.txt"))
        XCTAssertNil(associations.language(forFileName: "page.mustache.bak"))
        XCTAssertNil(associations.language(forFileName: "Jenkinsfile.old"))
    }

    func testTheLongestMatchingPatternWins() {
        let associations = FileAssociations(["*.js": "javascript", "*.test.js": "plain", "*": "markdown"])
        XCTAssertEqual(associations.language(forFileName: "a.test.js"), "plain")
        XCTAssertEqual(associations.language(forFileName: "a.js"), "javascript")
        XCTAssertEqual(associations.language(forFileName: "README"), "markdown")
    }

    func testStarsBacktrack() {
        XCTAssertTrue(FileAssociations.matches(Array("*a*b*c"), Array("xaybzzc")))
        XCTAssertTrue(FileAssociations.matches(Array("**.h"), Array("x.h")))
        XCTAssertFalse(FileAssociations.matches(Array("*a*b*c"), Array("xaybzz")))
        XCTAssertFalse(FileAssociations.matches(Array("a*"), Array("ba")))
    }
}
