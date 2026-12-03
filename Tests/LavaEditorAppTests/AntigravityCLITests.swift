import XCTest
@testable import LavaEditorApp

final class AntigravityCLITests: XCTestCase {
    func testConversationListKeepsTitlesAndSortsNewestFirst() {
        let output = """
            Saved conversations: 3 (total 81.5 MB)

            ID                                    SIZE     MODIFIED          STATUS  TITLE
            3c587aa5-f234-4b1e-9d04-3a1f8c2b9e41  81.3 MB  2026-11-20 14:30  idle    (untitled)
            0f6f107f-c720-4c9a-8e12-7d4b1f9a2c08  20 B     2026-11-20 14:32  idle    API cleanup
            9b2a4c11-e081-4f3d-a516-2e8c4b7d1a93  40 KB    2026-11-27 09:15  active  Fix cache miss
            backup note
            """
        let conversations = AntigravityCLI.parseList(output)
        XCTAssertEqual(conversations.map(\.title), ["Fix cache miss", "API cleanup", "Untitled conversation"])
        XCTAssertEqual(conversations.map(\.isActive), [true, false, false])
        XCTAssertEqual(conversations.first?.id.uuidString.lowercased(), "9b2a4c11-e081-4f3d-a516-2e8c4b7d1a93")
    }
}
