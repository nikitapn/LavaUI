#if os(macOS)
import AppKit
import LavaMenu

/// The app's menus in the macOS menu bar.
///
/// Built whole from the `MenuModel` whenever that changes, in place of the bar
/// GLFW makes. The first top-level menu is the application menu, as it is for
/// a panel on Linux, and gets what a Mac user expects at its end: Services,
/// Hide and Quit.
///
/// Shortcuts are *shown* here and handled in the window. AppKit offers a key
/// to the menu bar before the window sees it, which would put a menu item
/// ahead of a modal's keys and a terminal's; `LavaWindow` has an order for
/// those, the same on every platform. See `MainMenu`.
@MainActor
final class CocoaMenuBar: NSObject {
    /// Ids chosen and not yet run: the choice arrives inside `pumpEvents`, from
    /// AppKit's own tracking loop, and is run by the frame loop after it.
    private(set) var pending: [MenuID] = []
    private let wake: () -> Void

    init(wake: @escaping () -> Void) {
        self.wake = wake
        super.init()
    }

    /// Ends the wait in `pumpEvents`: a menu worked through accessibility sends
    /// no event of its own to end it.
    ///
    /// Not `Editor.wakeEventLoop`. A choice arrives while the frame loop is
    /// inside that same editor's `pumpEvents`, and a second access to its
    /// engine is an exclusivity violation, which stops the process.
    static func wakeEventLoop() {
        guard let event = NSEvent.otherEvent(
            with: .applicationDefined, location: .zero, modifierFlags: [], timestamp: 0,
            windowNumber: 0, context: nil, subtype: 0, data1: 0, data2: 0
        ) else { return }
        NSApp.postEvent(event, atStart: true)
    }

    func takePending() -> [MenuID] {
        defer { pending = [] }
        return pending
    }

    /// Puts `model` in the menu bar.
    func apply(_ model: MenuModel) {
        let bar = build(model)
        NSApp.mainMenu = bar
        NSApp.servicesMenu = bar.services
        NSApp.windowsMenu = bar.windows
        NSApp.helpMenu = bar.help
    }

    // MARK: - Building

    func build(_ model: MenuModel) -> MainMenu {
        let bar = MainMenu()
        var menus = model.menus
        let name = ProcessInfo.processInfo.processName
        // An app that starts with its File menu has no menu of its own, and
        // macOS would show File under the app's name.
        let own: MenuNode? = menus.first.flatMap {
            ["file", "edit", "view", "window", "help"].contains($0.title.lowercased()) ? nil : $0
        }
        if own != nil { menus.removeFirst() }

        let app = add(own ?? MenuNode(id: MenuID("lava.app"), title: name, items: []), to: bar)
        addSystemItems(to: app, bar: bar, name: own?.title ?? name, model: model)

        for menu in menus where menu.title.lowercased() != "help" {
            let built = add(menu, to: bar)
            if menu.title.lowercased() == "window" { bar.windows = built }
        }
        if bar.windows == nil { bar.windows = addWindowMenu(to: bar, model: model) }
        // Last, where macOS has it, and with its search field.
        for menu in menus where menu.title.lowercased() == "help" {
            bar.help = add(menu, to: bar)
        }
        return bar
    }

    @discardableResult
    private func add(_ node: MenuNode, to parent: NSMenu) -> NSMenu {
        let menu = NSMenu(title: node.title)
        // Enabled is the model's to say; AppKit would ask the target.
        menu.autoenablesItems = false
        for entry in node.items {
            switch entry {
            case .separator: menu.addItem(.separator())
            case .heading(let title): menu.addItem(.sectionHeader(title: title))
            case .item(let item): menu.addItem(self.item(for: item))
            case .submenu(let sub): add(sub, to: menu)
            }
        }
        let holder = NSMenuItem(title: node.title, action: nil, keyEquivalent: "")
        holder.submenu = menu
        parent.addItem(holder)
        return menu
    }

    private func item(for model: MenuItemModel) -> NSMenuItem {
        let item = NSMenuItem(title: model.title, action: #selector(choose), keyEquivalent: "")
        item.target = self
        item.representedObject = model.id.raw
        item.isEnabled = model.isEnabled
        item.state = model.isChecked == true ? .on : .off
        if let shortcut = model.shortcut, let key = Self.keyEquivalent(shortcut.key) {
            item.keyEquivalent = key
            item.keyEquivalentModifierMask = Self.modifiers(shortcut.resolvedMods())
        }
        return item
    }

    @objc private func choose(_ sender: NSMenuItem) {
        guard let id = sender.representedObject as? String else { return }
        pending.append(MenuID(id))
        wake()
    }

    // MARK: - What every Mac app has

    private func addSystemItems(to menu: NSMenu, bar: MainMenu, name: String, model: MenuModel) {
        // The app's own Quit goes last, under these, where every app has it.
        let quit = menu.items.last { $0.keyEquivalent == "q" && $0.keyEquivalentModifierMask == .command }
        if let quit { menu.removeItem(quit) }
        while menu.items.last?.isSeparatorItem == true { menu.removeItem(at: menu.numberOfItems - 1) }

        if menu.numberOfItems > 0 { menu.addItem(.separator()) }
        let services = NSMenu(title: "Services")
        let servicesItem = NSMenuItem(title: "Services", action: nil, keyEquivalent: "")
        servicesItem.submenu = services
        menu.addItem(servicesItem)
        bar.services = services

        menu.addItem(.separator())
        addSystem("Hide \(name)", #selector(NSApplication.hide), "h", .command, to: menu, bar, model)
        addSystem("Hide Others", #selector(NSApplication.hideOtherApplications), "h",
                  [.command, .option], to: menu, bar, model)
        addSystem("Show All", #selector(NSApplication.unhideAllApplications), "", [], to: menu, bar, model)
        menu.addItem(.separator())
        if let quit {
            menu.addItem(quit)
        } else {
            // GLFW answers it by asking the windows to close.
            addSystem("Quit \(name)", #selector(NSApplication.terminate), "q", .command,
                      to: menu, bar, model)
        }
    }

    private func addWindowMenu(to bar: MainMenu, model: MenuModel) -> NSMenu {
        let menu = add(MenuNode(id: MenuID("lava.window"), title: "Window", items: []), to: bar)
        addSystem("Minimize", #selector(NSWindow.performMiniaturize), "m", .command, to: menu, bar, model)
        addSystem("Zoom", #selector(NSWindow.performZoom), "", [], to: menu, bar, model)
        return menu
    }

    private func addSystem(
        _ title: String, _ action: Selector, _ key: String, _ mask: NSEvent.ModifierFlags,
        to menu: NSMenu, _ bar: MainMenu, _ model: MenuModel
    ) {
        // An app that uses the chord itself keeps it.
        let taken = !key.isEmpty && model.allItems.contains {
            guard let shortcut = $0.shortcut else { return false }
            return Self.keyEquivalent(shortcut.key) == key
                && Self.modifiers(shortcut.resolvedMods()) == mask
        }
        if taken {
            // Through an action of ours: AppKit gives Minimize its ⌘M
            // whatever the item was made with.
            let item = NSMenuItem(title: title, action: #selector(forward), keyEquivalent: "")
            item.target = self
            item.representedObject = NSStringFromSelector(action)
            menu.addItem(item)
            return
        }
        let item = NSMenuItem(title: title, action: action, keyEquivalent: key)
        item.keyEquivalentModifierMask = mask
        menu.addItem(item)
        if !key.isEmpty { bar.systemItems.append(item) }
    }

    @objc private func forward(_ sender: NSMenuItem) {
        guard let name = sender.representedObject as? String else { return }
        NSApp.sendAction(NSSelectorFromString(name), to: nil, from: sender)
    }

    // MARK: - Keys

    static func modifiers(_ mods: Int32) -> NSEvent.ModifierFlags {
        var flags: NSEvent.ModifierFlags = []
        if mods & MenuKeyMods.superKey != 0 { flags.insert(.command) }
        if mods & MenuKeyMods.control != 0 { flags.insert(.control) }
        if mods & MenuKeyMods.alt != 0 { flags.insert(.option) }
        if mods & MenuKeyMods.shift != 0 { flags.insert(.shift) }
        return flags
    }

    /// A GLFW key code as `NSMenuItem` spells it; nil for one it cannot show.
    static func keyEquivalent(_ key: Int32) -> String? {
        func function(_ code: Int) -> String? { UnicodeScalar(code).map { String(Character($0)) } }
        switch key {
        case KeyCode.escape: return "\u{1b}"
        case KeyCode.enter: return "\r"
        case KeyCode.tab: return "\t"
        case KeyCode.backspace: return "\u{8}"
        case KeyCode.delete: return function(NSDeleteFunctionKey)
        case KeyCode.home: return function(NSHomeFunctionKey)
        case KeyCode.end: return function(NSEndFunctionKey)
        case KeyCode.pageUp: return function(NSPageUpFunctionKey)
        case KeyCode.pageDown: return function(NSPageDownFunctionKey)
        case KeyCode.left: return function(NSLeftArrowFunctionKey)
        case KeyCode.right: return function(NSRightArrowFunctionKey)
        case KeyCode.up: return function(NSUpArrowFunctionKey)
        case KeyCode.down: return function(NSDownArrowFunctionKey)
        case KeyCode.f1...KeyCode.f12: return function(NSF1FunctionKey + Int(key - KeyCode.f1))
        // Printable keys are their ASCII code. Lowercase: a capital is Shift.
        case 32...96: return UnicodeScalar(UInt32(key)).map { String(Character($0)).lowercased() }
        default: return nil
        }
    }
}

/// The menu bar itself, which leaves the app's shortcuts to its window.
@MainActor
final class MainMenu: NSMenu {
    var services: NSMenu?
    var windows: NSMenu?
    var help: NSMenu?
    /// AppKit's own (Hide, Minimize, a Quit the app did not supply), which no
    /// window handles.
    var systemItems: [NSMenuItem] = []

    /// Whether AppKit should consider `event` dealt with. Refused for the
    /// app's items: the key then goes on to the window, and `MenuHost` finds
    /// the item there once a modal, a terminal and `onRawKey` have passed.
    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        let mods = event.modifierFlags.intersection([.command, .control, .option, .shift])
        let key = event.charactersIgnoringModifiers?.lowercased() ?? ""
        if NSApp.modalWindow != nil, let edit = Self.editing(key, mods) {
            // A file panel's name field: no window of ours, and it takes
            // these from an Edit menu.
            return NSApp.sendAction(edit, to: nil, from: nil)
        }
        guard let item = systemItems.first(where: {
            $0.keyEquivalent == key && $0.keyEquivalentModifierMask == mods
        }), let action = item.action else { return false }
        // To whichever object in the responder chain answers it.
        return NSApp.sendAction(action, to: nil, from: nil)
    }

    private static func editing(_ key: String, _ mods: NSEvent.ModifierFlags) -> Selector? {
        guard mods == .command else { return nil }
        switch key {
        case "x": return #selector(NSText.cut)
        case "c": return #selector(NSText.copy(_:))
        case "v": return #selector(NSText.paste)
        case "a": return #selector(NSText.selectAll)
        default: return nil
        }
    }
}
#endif
