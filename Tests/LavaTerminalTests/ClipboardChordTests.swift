import XCTest
@testable import LavaTerminal
@testable import LavaUI

final class ClipboardChordTests: XCTestCase {
    private func chord(_ mods: Int32) -> Bool {
        TerminalSession.isClipboardChord(KeyEvent(key: KeyCode.c, mods: mods))
    }

    /// Ctrl+C stays the interrupt everywhere.
    func testControlAloneIsTheProgramsOwn() {
        XCTAssertFalse(chord(KeyMods.control))
        XCTAssertTrue(chord(KeyMods.control | KeyMods.shift))
    }

    func testCommandIsTheClipboardsOnAMac() {
        #if os(macOS)
        XCTAssertTrue(chord(KeyMods.superKey))
        #else
        XCTAssertFalse(chord(KeyMods.superKey))
        #endif
        XCTAssertFalse(chord(KeyMods.superKey | KeyMods.shift))
    }
}
