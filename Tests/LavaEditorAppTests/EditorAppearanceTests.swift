import XCTest
@testable import LavaEditorApp
@testable import LavaUI

final class EditorAppearanceTests: XCTestCase {
    func testLightDiffFillsKeepCodeReadable() {
        for base in [Theme.light, .paper] {
            let appearance = EditorAppearance(theme: base)
            let theme = appearance.theme
            let diff = DiffColors(appearance)
            for (line, word) in [(diff.added, diff.addedWord), (diff.removed, diff.removedWord)] {
                XCTAssertLessThan(word.luminance, line.luminance)
                XCTAssertLessThan(line.luminance, theme.inset.luminance)
                XCTAssertGreaterThan(word.luminance, 0.75)
                XCTAssertGreaterThanOrEqual(theme.textPrimary.contrast(with: word), 4.5)
            }
            XCTAssertLessThan(diff.stripe.luminance, diff.filler.luminance)
            XCTAssertGreaterThan(diff.stripe.luminance, 0.75)
        }
    }

    func testLightGitStatusLabelsContrastWithPanelAndSelection() {
        for base in [Theme.light, .paper] {
            let appearance = EditorAppearance(theme: base)
            let theme = appearance.theme
            let git = GitMarkColors(appearance)
            for ink in [git.added, git.modified, git.deleted, git.conflicted, git.detail] {
                XCTAssertGreaterThanOrEqual(ink.contrast(with: theme.panel), 4.5)
                XCTAssertGreaterThanOrEqual(ink.contrast(with: theme.selectionFill), 4.5)
            }
        }
    }
}
