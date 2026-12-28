#if os(macOS)
import AppKit
import LavaMenu
import XCTest
@testable import LavaUI

@MainActor
final class CocoaMenuBarTests: XCTestCase {
    override func setUp() async throws { _ = NSApplication.shared }

    private func model(_ bar: MenuBar) -> MenuModel { MenuController(bar).model }

    private var sample: MenuModel {
        model(MenuBar {
            Menu("Demo") {
                MenuItem("Reset", id: "reset") {}
                MenuSeparator()
                MenuItem("Quit", id: "quit", shortcut: KeyShortcut(KeyCode.q, .primary)) {}
            }
            Menu("Help") { MenuItem("Guide", id: "guide") {} }
            Menu("File") {
                MenuItem("Save As", id: "save-as", shortcut: KeyShortcut(KeyCode.s, .primary, .shift)) {}
                MenuItem("Off", id: "off", isEnabled: false) {}
                MenuItem("Wrap", id: "wrap", isChecked: true) {}
                Menu("Recent") { MenuItem("One", id: "one") {} }
            }
        })
    }

    private func key(_ characters: String, _ mods: NSEvent.ModifierFlags) throws -> NSEvent {
        try XCTUnwrap(NSEvent.keyEvent(
            with: .keyDown, location: .zero, modifierFlags: mods, timestamp: 0, windowNumber: 0,
            context: nil, characters: characters, charactersIgnoringModifiers: characters,
            isARepeat: false, keyCode: 0
        ))
    }

    func testTheBarHasTheAppsMenusAndTheSystems() throws {
        let bar = CocoaMenuBar {}.build(sample)
        XCTAssertEqual(bar.items.map(\.title), ["Demo", "File", "Window", "Help"])
        let app = try XCTUnwrap(bar.items[0].submenu)
        XCTAssertEqual(app.items.filter { !$0.isSeparatorItem }.map(\.title),
                       ["Reset", "Services", "Hide Demo", "Hide Others", "Show All", "Quit"])
        XCTAssertFalse(app.items[0].isSeparatorItem)
    }

    func testAnAppWithoutItsOwnMenuGetsOne() throws {
        let bar = CocoaMenuBar {}.build(model(MenuBar { Menu("File") { MenuItem("Open") {} } }))
        XCTAssertEqual(bar.items.dropFirst().map(\.title), ["File", "Window"])
        let quit = try XCTUnwrap(bar.items[0].submenu?.items.last)
        XCTAssertTrue(quit.title.hasPrefix("Quit"))
        XCTAssertEqual(quit.keyEquivalent, "q")
    }

    func testItemsShowTheirStateAndShortcut() throws {
        let file = try XCTUnwrap(CocoaMenuBar {}.build(sample).items[1].submenu)
        XCTAssertEqual(file.items[0].keyEquivalent, "s")
        XCTAssertEqual(file.items[0].keyEquivalentModifierMask, [.command, .shift])
        XCTAssertFalse(file.items[1].isEnabled)
        XCTAssertEqual(file.items[2].state, .on)
        XCTAssertEqual(file.items[3].submenu?.items.map(\.title), ["One"])
    }

    func testChoosingAnItemQueuesItAndWakesTheLoop() throws {
        var woken = 0
        let menus = CocoaMenuBar { woken += 1 }
        let file = try XCTUnwrap(menus.build(sample).items[1].submenu)
        file.performActionForItem(at: 2)
        XCTAssertEqual(menus.takePending().map(\.raw), ["wrap"])
        XCTAssertEqual(woken, 1)
        XCTAssertTrue(menus.takePending().isEmpty)
    }

    /// The window decides who gets a shortcut, so the bar must not take it.
    func testTheAppsShortcutsAreLeftToTheWindow() throws {
        let menus = CocoaMenuBar {}
        let bar = menus.build(sample)
        XCTAssertFalse(bar.performKeyEquivalent(with: try key("s", [.command, .shift])))
        XCTAssertFalse(bar.performKeyEquivalent(with: try key("q", .command)))
        XCTAssertTrue(menus.takePending().isEmpty)
        XCTAssertEqual(bar.systemItems.map(\.title), ["Hide Demo", "Hide Others", "Minimize"])
    }

    func testAnAppsOwnUseOfASystemShortcutWins() {
        let bar = CocoaMenuBar {}.build(model(MenuBar {
            Menu("Demo") { MenuItem("Mute", id: "mute", shortcut: KeyShortcut(KeyCode.m, .primary)) {} }
        }))
        XCTAssertFalse(bar.systemItems.contains { $0.title == "Minimize" })
        XCTAssertEqual(bar.windows?.items.first?.title, "Minimize")
        XCTAssertEqual(bar.windows?.items.first?.keyEquivalent, "")
    }

    func testKeysAsAppKitSpellsThem() {
        XCTAssertEqual(CocoaMenuBar.keyEquivalent(KeyCode.a), "a")
        XCTAssertEqual(CocoaMenuBar.keyEquivalent(KeyCode.comma), ",")
        XCTAssertEqual(CocoaMenuBar.keyEquivalent(KeyCode.f5)?.unicodeScalars.first?.value,
                       UInt32(NSF5FunctionKey))
        XCTAssertNil(CocoaMenuBar.keyEquivalent(KeyCode.leftShift))
    }
}
#endif
