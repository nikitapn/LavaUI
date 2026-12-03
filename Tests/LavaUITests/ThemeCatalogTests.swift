import XCTest

@testable import LavaUI

/// Built-in palettes the desktop can push by name. The compositor has the
/// same list in `canonicalThemeName` — an unknown name is dark — so a name
/// added here and not there would look like Settings applying nothing.
final class ThemeCatalogTests: XCTestCase {
    func testBuiltInsCoverEveryNamedPalette() {
        XCTAssertEqual(
            Theme.builtIns.map(\.name),
            ["dark", "slate", "light", "nebula", "ember", "moss", "paper", "graphite"]
        )
        for entry in Theme.builtIns {
            XCTAssertEqual(Theme.named(entry.name), entry.theme)
            XCTAssertFalse(entry.title.isEmpty)
            XCTAssertFalse(entry.summary.isEmpty)
        }
        XCTAssertNil(Theme.named("solarized"))
        XCTAssertNil(Theme.named(""))
    }

    func testEachPaletteKeepsTextReadableOnItsPanel() {
        for entry in Theme.builtIns {
            let contrast = abs(entry.theme.textPrimary.luminance
                               - entry.theme.panel.luminance)
            XCTAssertGreaterThan(
                contrast, 0.45,
                "\(entry.name) text on panel is only \(contrast)"
            )
        }
    }

    func testSemanticTonesKeepTextReadableInBothStates() {
        for entry in Theme.builtIns {
            let theme = entry.theme
            for tone in [theme.accentTone, theme.successTone, theme.warningTone, theme.dangerTone] {
                for fill in [theme.background, theme.panel, theme.inset, theme.hover, tone.tint, tone.tintHover] {
                    XCTAssertGreaterThanOrEqual(tone.ink.contrast(with: fill), 4.5, entry.name)
                }
                for fill in [tone.solid, tone.solidHover] {
                    XCTAssertGreaterThanOrEqual(tone.onSolid.contrast(with: fill), 4.5, entry.name)
                }
                XCTAssertNotEqual(tone.tint, tone.tintHover, entry.name)
                XCTAssertNotEqual(tone.solid, tone.solidHover, entry.name)
            }
        }
    }
}
