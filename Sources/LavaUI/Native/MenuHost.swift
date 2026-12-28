#if !os(WASI)
import CxxCanvas
import Foundation
import LavaMenu
#if os(macOS)
import AppKit
#endif

/// Which code path owns the menubar.
public enum MenuBackendKind: Equatable, Sendable {
    /// In-window strip + overlays drawn by LavaUI.
    case vulkan
    /// System global menu via DBusMenu + AppMenu Registrar (Vala Panel, etc.).
    case dbusMenu
    /// The macOS menu bar.
    case cocoa
}

/// App-level menubar owner: retains `MenuController` and the active backend.
///
/// Backend selection (once at init, unless `LAVA_MENU` forces):
/// ```
/// LAVA_MENU=vulkan → always in-window
/// LAVA_MENU=dbus   → try DBusMenu, else vulkan
/// (unset / auto)   → DBusMenu if registrar + X11, else vulkan
/// macOS            → its menu bar, unless LAVA_MENU=vulkan
/// ```
public final class MenuHost {
    /// The id to register this app's menu under, when the window is not an
    /// X11 one and has no id of its own to offer.
    ///
    /// Set by `LavaClient` to the compositor's surface id, before the first
    /// `MenuHost` exists. That number is what the compositor reports as
    /// focused, so it is the one a panel can match a menu to — and without it
    /// a client's menu could be exported but never *found*, which is why a
    /// client used to fall back to drawing its own strip.
    nonisolated(unsafe) public static var exportWindowId: UInt32 = 0

    /// Holds the menu model and runs item actions.
    public let controller = MenuController()
    /// Which backend shows the menu, chosen once at init.
    public private(set) var backend: MenuBackendKind = .vulkan
    private let editor: Editor
    private var lastApplied: MenuModel?
    #if os(macOS)
    private var cocoa: CocoaMenuBar?
    #endif

    /// Creates the menu host for `editor`'s window and picks a backend: the global
    /// menu when a registrar is on the session bus (or `LAVA_MENU=dbus`), the
    /// in-window strip otherwise.
    public init(editor: Editor) {
        self.editor = editor
        self.backend = Self.selectBackend(editor: editor)
        if backend == .dbusMenu {
            FileHandle.standardError.write(
                Data("LavaUI: menubar backend = dbusMenu (global panel)\n".utf8)
            )
            // The panel's GetLayout / AboutToShow / Event calls wake the loop
            // through this, rather than the loop waking every 20 ms in case
            // one came.
            GLibPump.add { [weak self] in
                self?.poll()
                return nil
            }
        } else if backend == .cocoa {
            #if os(macOS)
            cocoa = MainActor.assumeIsolated { CocoaMenuBar(wake: CocoaMenuBar.wakeEventLoop) }
            #endif
            FileHandle.standardError.write(
                Data("LavaUI: menubar backend = cocoa (macOS menu bar)\n".utf8)
            )
        } else {
            FileHandle.standardError.write(
                Data("LavaUI: menubar backend = vulkan (in-window)\n".utf8)
            )
        }
    }

    /// Whether the in-window `MenuChromeRoot` strip should be composed.
    public var showsInWindowChrome: Bool {
        backend == .vulkan && !isEmpty
    }

    /// DBusMenu replies (GetLayout / AboutToShow / Event) only run when the
    /// GLib main context is iterated. The panel blocks on those calls — an app
    /// that sat in `glfwWaitEvents` without anything to wake it for them froze
    /// XFCE. `GLibPump` is what wakes it now.
    public var needsDBusPump: Bool { backend == .dbusMenu }

    /// Rebuild IR from a menubar description. Pushes to DBus when that backend
    /// is active. Returns whether the platform-facing model changed.
    @discardableResult
    public func update(_ bar: MenuBar) -> Bool {
        let changed = controller.update(bar)
        if backend == .dbusMenu {
            // Always re-export when attached: actions may have changed even if
            // the Equatable model did not (same labels, new closures).
            if changed || lastApplied == nil {
                exportToDBus(model)
            }
        }
        #if os(macOS)
        // Only when it shows something else. An item is chosen by id, so new
        // closures behind the same items need no new menu.
        if let cocoa, changed || lastApplied == nil {
            let model = model
            MainActor.assumeIsolated { cocoa.apply(model) }
            lastApplied = model
        }
        #endif
        if changed {
            lastApplied = model
        }
        return changed
    }

    /// Rebuilds the menu from a `@MenuBarBuilder` block. Returns whether the model changed.
    @discardableResult
    public func update(@MenuBarBuilder _ content: () -> [Menu]) -> Bool {
        update(MenuBar(content: content))
    }

    /// Runs the action of item `id` and asks for a redraw. Returns `false` if the
    /// item is disabled or has no action.
    @discardableResult
    public func activate(_ id: MenuID) -> Bool {
        guard let item = controller.model.item(id: id) else {
            return invalidating(controller.activate(id))
        }
        guard item.isEnabled else { return false }
        return invalidating(controller.activate(id))
    }

    /// Runs the item whose shortcut matches this key and modifiers, if any, and
    /// asks for a redraw. Returns whether one ran.
    @discardableResult
    public func activate(
        matchingKey key: Int32,
        mods: Int32
    ) -> Bool {
        invalidating(controller.activate(matchingKey: key, mods: mods))
    }

    /// A menu action is a repaint request, for the same reason a click is: the
    /// handler exists to change something, and a handler that mutates an
    /// `@Observable` model invalidates nothing by itself unless some body read
    /// that property. Panel activations arrive from `poll()`, outside any input
    /// event, so without this a global-menu action could sit unpainted
    /// indefinitely — the window is idle and nothing else asks for a frame.
    private func invalidating(_ activated: Bool) -> Bool {
        if activated { ViewInvalidation.markNeedsRedraw() }
        return activated
    }

    /// Pump GLib/DBus and run any panel activations. Call once per frame.
    public func poll() {
        #if os(macOS)
        if let cocoa {
            for id in MainActor.assumeIsolated({ cocoa.takePending() }) { activate(id) }
            return
        }
        #endif
        guard backend == .dbusMenu else { return }
        editor.appMenuPoll()
        while true {
            let id = editor.appMenuPopActivation()
            if id.isEmpty { break }
            activate(MenuID(id))
        }
    }

    /// The current menu model.
    public var model: MenuModel { controller.model }

    /// Whether the menu has no top-level menus.
    public var isEmpty: Bool { model.menus.isEmpty }

    /// Default strip height in layout pixels (Vulkan backend only).
    public static let barHeight: Float = 30

    // MARK: - Backend selection

    private static func selectBackend(editor: Editor) -> MenuBackendKind {
        let forced = ProcessInfo.processInfo.environment["LAVA_MENU"]?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased()
        if forced == "vulkan" {
            return .vulkan
        }
        #if os(macOS)
        // `NSApp` is GLFW's doing: none in a headless engine or a test.
        return NSApp == nil ? .vulkan : .cocoa
        #else
        let preferDBus = forced == "dbus" || forced == "auto" || forced == nil || forced == ""
        guard preferDBus else { return .vulkan }

        guard Editor.appMenuRegistrarAvailable() else {
            if forced == "dbus" {
                FileHandle.standardError.write(
                    Data("LavaUI: LAVA_MENU=dbus but no AppMenu registrar; using vulkan\n".utf8)
                )
            }
            return .vulkan
        }
        // An X11 window registers itself; a compositor client has no X11 id
        // and registers under the surface id the panel knows it by. Tried in
        // that order rather than either/or, because a windowed app on X11 has
        // both a real id and (if it is also a client, which it is not) nothing
        // to gain from the second.
        let attached = editor.appMenuAttach()
            || (exportWindowId != 0 && editor.appMenuAttach(windowId: exportWindowId))
        guard attached else {
            if forced == "dbus" {
                FileHandle.standardError.write(
                    Data("LavaUI: LAVA_MENU=dbus but attach failed; using vulkan\n".utf8)
                )
            }
            return .vulkan
        }
        return .dbusMenu
        #endif
    }

    // MARK: - DBus export

    private func exportToDBus(_ model: MenuModel) {
        editor.appMenuBeginUpdate()
        for menu in model.menus {
            exportNode(menu)
        }
        editor.appMenuCommitUpdate()
    }

    private func exportNode(_ node: MenuNode) {
        editor.appMenuBeginMenu(id: node.id.raw, title: node.title)
        for entry in node.items {
            switch entry {
            case .separator:
                editor.appMenuAddSeparator()
            case .heading(let title):
                // DBusMenu has no caption row; a disabled item is the
                // nearest thing every host draws.
                editor.appMenuAddItem(
                    id: "heading:\(title)", title: title, enabled: false, checked: -1
                )
            case .item(let item):
                let checked: Int32
                if let c = item.isChecked {
                    checked = c ? 1 : 0
                } else {
                    checked = -1
                }
                editor.appMenuAddItem(
                    id: item.id.raw,
                    title: item.title,
                    enabled: item.isEnabled,
                    checked: checked
                )
            case .submenu(let sub):
                exportNode(sub)
            }
        }
        editor.appMenuEndMenu()
    }
}
#endif
