/// The mouse as a way to look about rather than something to point with.
///
/// While a window holds the lock its pointer is hidden and stays where it is.
/// Motion comes as distances, which no screen edge stops, and it, every press
/// and the wheel go to the holder instead of the views under the pointer. The
/// keyboard is not touched.
///
/// The lock can be lost: the window that has the keyboard is the only one that
/// may hold it, and the renderer ends it when the keyboard goes elsewhere.
/// `onLost` says so, also when it was never granted. Ask again at the next
/// press, not at once.
public enum PointerLock {
    public struct Handler {
        /// How far the mouse moved, in layout pixels, y down.
        public var onMotion: (_ dx: Float, _ dy: Float) -> Void
        /// 0 left, 1 right, 2 middle.
        public var onButton: (_ button: Int32, _ pressed: Bool) -> Void
        public var onWheel: (_ dx: Float, _ dy: Float) -> Void
        public var onLost: () -> Void

        public init(
            onMotion: @escaping (_ dx: Float, _ dy: Float) -> Void,
            onButton: @escaping (_ button: Int32, _ pressed: Bool) -> Void,
            onWheel: @escaping (_ dx: Float, _ dy: Float) -> Void = { _, _ in },
            onLost: @escaping () -> Void = {}
        ) {
            self.onMotion = onMotion
            self.onButton = onButton
            self.onWheel = onWheel
            self.onLost = onLost
        }
    }

    /// Filled by `LavaClient`, whose pointer is the compositor's: whether to
    /// lock, and the window. Unfilled, the window's own is locked.
    nonisolated(unsafe) public static var request: ((Bool, UInt32) -> Void)?

    nonisolated(unsafe) private static var holder: (window: WindowID, handler: Handler)?
    /// Pressed since the lock began. The release of an earlier press, such as
    /// the click that asked for the lock, belongs to the views.
    nonisolated(unsafe) private static var pressed: Set<Int32> = []

    public static var isHeld: Bool { holder != nil }

    /// Takes the pointer for `window`, from whoever had it.
    public static func acquire(window: WindowID = LavaApp.currentWindow, _ handler: Handler) {
        let had = holder?.window
        if let had, had != window { set(false, had) }
        holder = (window, handler)
        pressed = []
        if had != window { set(true, window) }
    }

    /// Gives the pointer back, where it was. `onLost` is not called.
    public static func release() {
        guard let held = holder else { return }
        holder = nil
        set(false, held.window)
    }

    private static func set(_ locked: Bool, _ window: WindowID) {
        if let request {
            request(locked, window.raw)
        } else {
            LavaApp.editor?.lockPointer(locked, window: window)
        }
    }

    /// Whether `ev` was the holder's, and the views must not see it.
    static func take(_ ev: InputEvent, window: WindowID) -> Bool {
        guard let held = holder, held.window == window else {
            // Still on the way when the lock was given back.
            return ev.kind == .pointerDelta || ev.kind == .pointerUnlocked
        }
        switch ev.kind {
        case .pointerDelta:
            held.handler.onMotion(ev.x, ev.y)
        case .mouseMove:
            break // sent before the lock
        case .mouseDown:
            pressed.insert(ev.button)
            held.handler.onButton(ev.button, true)
        case .mouseUp:
            guard pressed.remove(ev.button) != nil else { return false }
            held.handler.onButton(ev.button, false)
        case .scroll:
            held.handler.onWheel(ev.x, ev.y)
        case .pointerUnlocked:
            holder = nil
            held.handler.onLost()
        default:
            return false
        }
        return true
    }
}
