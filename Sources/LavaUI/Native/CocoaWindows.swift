#if os(macOS)
import AppKit

/// What `WindowBridge` asks for, done by AppKit: the Mac's side of an app that
/// draws its own title strip.
///
/// The window stays a titled one, with the title bar hidden and the content
/// under it. That is what keeps the rounded corners, the shadow, resizing by
/// the edges, full screen and tiling, none of which a borderless window has.
@MainActor
final class CocoaWindows: NSObject {
    private static let shared = CocoaWindows()

    private struct Entry {
        weak var window: NSWindow?
        var ownFrame: Bool
    }
    private var entries: [WindowID: Entry] = [:]
    /// The press a drag starts from. The frame loop asks for the drag after
    /// the event has been dealt with, and AppKit wants the event itself.
    private var lastPress: NSEvent?
    /// The press, or the last move since. What a file drag starts from.
    private var lastPointer: NSEvent?
    private var pressMonitor: Any?

    static var lastPointerEvent: NSEvent? { shared.lastPointer }

    static func window(_ id: WindowID) -> NSWindow? { shared.entries[id]?.window }

    static func id(of window: NSWindow) -> WindowID? {
        shared.entries.first { $0.value.window === window }?.key
    }

    /// Takes note of a window the engine opened, before it is shown.
    nonisolated static func adopt(_ address: UInt, as id: WindowID, ownFrame: Bool) {
        MainActor.assumeIsolated {
            guard let pointer = UnsafeRawPointer(bitPattern: address) else { return }
            let window = Unmanaged<NSWindow>.fromOpaque(pointer).takeUnretainedValue()
            shared.adopt(window, as: id, ownFrame: ownFrame)
        }
    }

    /// Points `WindowBridge` here. For a window with a title bar too: a menu
    /// item that maximizes is as good a caller as a button.
    nonisolated static func fillBridge() {
        WindowBridge.beginDrag = { onCurrentWindow { shared.drag($0) } }
        WindowBridge.minimize = { onCurrentWindow { $0.miniaturize(nil) } }
        WindowBridge.toggleMaximize = {
            onCurrentWindow { window in
                if window.styleMask.contains(.fullScreen) {
                    window.toggleFullScreen(nil)
                } else {
                    window.zoom(nil)
                }
            }
        }
        WindowBridge.setFullscreen = { on in
            onCurrentWindow { window in
                if window.styleMask.contains(.fullScreen) != on { window.toggleFullScreen(nil) }
            }
        }
    }

    private nonisolated static func onCurrentWindow(_ act: @MainActor (NSWindow) -> Void) {
        let id = WindowScope.currentOrMain.windowID
        MainActor.assumeIsolated {
            if let window = shared.entries[id]?.window { act(window) }
        }
    }

    private func adopt(_ window: NSWindow, as id: WindowID, ownFrame: Bool) {
        entries = entries.filter { $0.value.window != nil }
        entries[id] = Entry(window: window, ownFrame: ownFrame)
        if pressMonitor == nil {
            pressMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown, .leftMouseDragged]) { [weak self] event in
                if event.type == .leftMouseDown { self?.lastPress = event }
                self?.lastPointer = event
                return event
            }
        }
        if let view = window.contentView { CocoaDrags.answer(for: view) }
        guard ownFrame else { return }
        // Hiding the bar gives its height to the content: keep the size asked for.
        let size = window.contentRect(forFrameRect: window.frame).size
        window.styleMask.insert(.fullSizeContentView)
        window.titlebarAppearsTransparent = true
        window.titleVisibility = .hidden
        window.setContentSize(size)
        window.center()
        hideTitleBar(of: window)
        // Full screen takes the bar away to show it under the menu bar, and
        // brings it back afterwards.
        NotificationCenter.default.addObserver(
            self, selector: #selector(leftFullScreen),
            name: NSWindow.didExitFullScreenNotification, object: window)
    }

    /// The bar and not only its buttons: invisible, it would still take the
    /// presses meant for what the app draws there.
    private func hideTitleBar(of window: NSWindow) {
        window.standardWindowButton(.closeButton)?.superview?.superview?.isHidden = true
    }

    @objc private func leftFullScreen(_ note: Notification) {
        if let window = note.object as? NSWindow { hideTitleBar(of: window) }
    }

    private func drag(_ window: NSWindow) {
        // Released before the frame loop got here: a click, and a drag begun
        // now would hold on to a pointer nobody is pressing.
        guard NSEvent.pressedMouseButtons & 1 != 0,
              let press = lastPress, press.window === window else { return }
        window.performDrag(with: press)
    }
}
#endif
