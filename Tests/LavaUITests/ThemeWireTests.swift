@testable import LavaUI
import XCTest

/// The editor's theme as an extension guest receives it: every built-in
/// theme comes back exactly, and bytes that are not a theme are refused.
final class ThemeWireTests: XCTestCase {
    func testEveryBuiltInThemeRoundTrips() {
        XCTAssertFalse(Theme.builtIns.isEmpty)
        for entry in Theme.builtIns {
            XCTAssertEqual(ThemeWire.decode(ThemeWire.encode(entry.theme)), entry.theme, entry.name)
        }
        var custom = Theme.paper
        custom.focusRingColor = Color(r: 0.1, g: 0.2, b: 0.3, a: 0.4)
        custom.focusRingStyle = .underline
        custom.restingOutline = false
        XCTAssertEqual(ThemeWire.decode(ThemeWire.encode(custom)), custom)
    }

    func testRefusesWhatIsNotATheme() {
        let bytes = ThemeWire.encode(.dark)
        XCTAssertNil(ThemeWire.decode([]))
        XCTAssertNil(ThemeWire.decode(Array(bytes.dropLast())))
        XCTAssertNil(ThemeWire.decode(bytes + [0]))
        var version = bytes
        version[0] = 9
        XCTAssertNil(ThemeWire.decode(version))
        var nan = bytes
        for i in 4..<8 { nan[i] = 0xFF }   // textPrimary.r: a NaN
        XCTAssertNil(ThemeWire.decode(nan))
        var style = bytes
        style[4 + 13 * 16 + 6 * 4] = 7       // no such ring style
        XCTAssertNil(ThemeWire.decode(style))
    }
}
