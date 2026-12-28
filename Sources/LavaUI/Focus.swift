/// Which node currently receives keyboard input.
///
/// Focus is keyed by `NodeID` rather than by a view value, because the view
/// struct is rebuilt every frame while the node persists — the same reason
/// `@State` storage lives on the node side.
///
/// Per window (state lives on `WindowScope`), which is both what the OS does
/// and what users expect: clicking into another window and back leaves the
/// field you were editing still focused. A single process-wide focus would
/// also mean a key event delivered to one window reaching a field in another.
public enum FocusManager {
    /// The node holding keyboard focus in the current window, or `nil`.
    public static var focusedID: NodeID? { WindowScope.currentOrMain.focused }

    /// Whether `id` holds keyboard focus in the current window.
    public static func isFocused(_ id: NodeID) -> Bool {
        WindowScope.currentOrMain.focused == id
    }

    /// Gives `id` keyboard focus in the current window, routing key events to
    /// `onKey` and typed characters to `onChar`. Each handler returns whether it
    /// consumed the input.
    ///
    /// Menu shortcuts normally come first, so Ctrl+S saves whatever is
    /// focused. `keysBeforeShortcuts` turns that round for a target that
    /// gives most keys a meaning of its own — a terminal, where Ctrl+C and
    /// Ctrl+W belong to the program running in it: `onKey` sees every key
    /// first, and only what it declines (returns false for) reaches the menu.
    public static func focus(
        _ id: NodeID,
        keysBeforeShortcuts: Bool = false,
        hasTextSelection: (() -> Bool)? = nil,
        onKey: @escaping (KeyEvent) -> Bool,
        onKeyRelease: ((KeyEvent) -> Void)? = nil,
        onChar: @escaping (Character) -> Bool
    ) {
        let scope = WindowScope.currentOrMain
        let previous = scope.focused
        let moved = previous != id
        if moved {
            ViewInvalidation.markDirty()
            // A field that has just been focused shows its caret at once.
            CaretBlink.noteEdit()
        }
        scope.focused = id
        scope.keyHandler = onKey
        scope.keyReleaseHandler = onKeyRelease
        scope.charHandler = onChar
        scope.keysBeforeShortcuts = keysBeforeShortcuts
        scope.hasTextSelection = hasTextSelection
        if moved, let previous { FocusLoss.fire(previous) }
        if moved { FocusBindings.focusChanged(in: scope) }
    }

    /// Gives focus back to `id` — a field, an editor or a `.focusable` view
    /// that held it earlier, as `focusedID` read then. What a transient
    /// surface does on its way out, so the keyboard returns to where it was
    /// rather than to a default. False when `id` is gone from the tree or
    /// cannot take focus, for the caller to choose a fallback.
    @discardableResult
    public static func refocus(_ id: NodeID) -> Bool {
        if isFocused(id) { return true }
        guard FocusTargets.has(id) else { return false }
        FocusTargets.take(id)
        return isFocused(id)
    }

    /// Clears focus if `id` holds it; does nothing otherwise.
    public static func resignFocus(_ id: NodeID) {
        guard WindowScope.currentOrMain.focused == id else { return }
        clear()
    }

    /// Clears focus in the current window, so keys go to the default handler, if any.
    public static func clear() {
        let scope = WindowScope.currentOrMain
        let previous = scope.focused
        let moved = previous != nil
        if moved { ViewInvalidation.markDirty() }
        scope.focused = nil
        scope.keyHandler = nil
        scope.keyReleaseHandler = nil
        scope.charHandler = nil
        scope.keysBeforeShortcuts = false
        scope.hasTextSelection = nil
        if let previous { FocusLoss.fire(previous) }
        if moved { FocusBindings.focusChanged(in: scope) }
    }

    /// Whether what holds focus asked to see keys before menu shortcuts.
    public static var takesKeysBeforeShortcuts: Bool {
        let scope = WindowScope.currentOrMain
        return scope.focused != nil && scope.keysBeforeShortcuts
    }

    /// Whether the focused text control has a nonempty selection. Raw shortcuts
    /// can use this to leave editing keys such as Cut with the control.
    public static var hasTextSelection: Bool {
        WindowScope.currentOrMain.hasTextSelection?() ?? false
    }

    /// Whether what holds focus is something typed into — a field or an
    /// editor — rather than a `.focusable` container such as a list. What a
    /// caret blinks for, and what an app's shortcuts should step aside for:
    /// a focused list wants Backspace to mean "up a folder", a focused field
    /// wants it to delete a character.
    public static var isEditingText: Bool {
        guard let id = WindowScope.currentOrMain.focused else { return false }
        return !FocusableRouter.has(id)
    }

    /// Gives focus back if the node holding it is no longer in the tree.
    ///
    /// Nothing else does. A view has no unmount hook that reaches here, so a
    /// text field removed while focused — a password bar that closes once the
    /// password worked, a find bar shut by its own button — kept the window's
    /// keyboard for good: every key after it went to a closure for a field
    /// that no longer existed, and the window's default target, the reader's
    /// shortcuts, never heard another one. Asked before each key is routed,
    /// which is rare enough that a walk of the tree costs nothing.
    static func releaseIfGone(_ isMounted: (NodeID) -> Bool) {
        guard let id = WindowScope.currentOrMain.focused, !isMounted(id) else { return }
        clear()
    }

    /// Declares where keys go when *nothing* is focused.
    ///
    /// For a window whose whole purpose is one keyboard target — a terminal,
    /// a game, a full-window editor. Focus is a click-driven idea, and it is
    /// the right one where a window holds several things worth typing into;
    /// applied to a window holding exactly one, it produces an application
    /// that ignores the keyboard until you have told it which of its one
    /// thing you meant.
    ///
    /// A fallback rather than a permanent claim, so anything that genuinely
    /// wants focus — a find bar, a rename prompt — still takes it and gives
    /// it back on its own terms. Nothing here overrides `focus`.
    public static func setDefault(
        _ id: NodeID,
        onKey: @escaping (KeyEvent) -> Bool,
        onKeyRelease: ((KeyEvent) -> Void)? = nil,
        onChar: @escaping (Character) -> Bool
    ) {
        let scope = WindowScope.currentOrMain
        scope.defaultFocus = id
        scope.defaultKeyHandler = onKey
        scope.defaultKeyReleaseHandler = onKeyRelease
        scope.defaultCharHandler = onChar
    }

    /// Whether `id` receives keys right now, either by holding focus or by
    /// being the default while nothing does. What a caret should be drawn on.
    public static func isActive(_ id: NodeID) -> Bool {
        let scope = WindowScope.currentOrMain
        return scope.focused == id || (scope.focused == nil && scope.defaultFocus == id)
    }

    /// Routes a key to the focused node. Returns true if it was consumed, so
    /// the app can fall through to global shortcuts otherwise.
    @discardableResult
    public static func handle(_ event: KeyEvent) -> Bool {
        let scope = WindowScope.currentOrMain
        if let handler = scope.keyHandler { return handler(event) }
        return scope.defaultKeyHandler?(event) ?? false
    }

    /// Routes a key release to the focused node if it opted in via `onKeyRelease`,
    /// or to the default handler when nothing is focused.
    public static func handleKeyRelease(_ event: KeyEvent) {
        let scope = WindowScope.currentOrMain
        if let handler = scope.keyReleaseHandler {
            handler(event)
        } else {
            scope.defaultKeyReleaseHandler?(event)
        }
    }

    /// Routes a typed character to the focused node, or to the default handler
    /// when nothing is focused. Returns true if it was consumed.
    @discardableResult
    public static func handle(character: Character) -> Bool {
        let scope = WindowScope.currentOrMain
        if let handler = scope.charHandler { return handler(character) }
        return scope.defaultCharHandler?(character) ?? false
    }
}

/// A key transition, decoded from the raw engine event.
public struct KeyEvent {
    /// The GLFW key code (`GLFW_KEY_*`).
    public let key: Int32
    /// Modifier bits held with the key; see `KeyMods`.
    public let mods: Int32
    /// Whether this is an auto-repeat of a held key rather than a fresh press.
    public let isRepeat: Bool

    /// Creates a key event.
    public init(key: Int32, mods: Int32, isRepeat: Bool = false) {
        self.key = key
        self.mods = mods
        self.isRepeat = isRepeat
    }

    /// Whether Shift was held.
    public var shift: Bool { KeyMods.contains(mods, KeyMods.shift) }
    /// Whether Control was held.
    public var control: Bool { KeyMods.contains(mods, KeyMods.control) }
    /// Whether the key that goes with C, V, Z and A was held: Control, and on
    /// macOS Command too. Control keeps working there, for hands that know it.
    public var editShortcut: Bool { KeyMods.primary(mods) }
    /// Whether Alt was held.
    public var alt: Bool { KeyMods.contains(mods, KeyMods.alt) }
    /// Whether Super (the Windows or Command key) was held.
    public var superKey: Bool { KeyMods.contains(mods, KeyMods.superKey) }
}

/// Caret blink: run by the renderer, restarted by the producer.
///
/// A blinking caret used to dirty the whole window twice a second forever —
/// a re-emit of every view for one rect, the one thing that defeated idle
/// frame-gating. Now the caret is a `blinkRect` and the renderer decides
/// which half of the period it is in, at replay, and asks for its own frame
/// when the next flip is due: windowed, the loop sleeps until
/// `Editor.blinkDeadline` and the flip arrives as `takeInternalRepaint`; in a
/// client, the compositor runs it and the app is not woken at all.
///
/// What stays here is the producer's one say in it: the generation, which
/// restarts the blink shown whenever the caret moves or the text is edited,
/// so the caret never blinks out mid-typing.
public enum CaretBlink {
    /// One full blink, in seconds: shown for the first half, hidden for the second.
    public static let period: Double = 1.0
    nonisolated(unsafe) private static var edits: UInt32 = 0

    /// Records an edit, which restarts the blink — shown — so the caret is
    /// visible while typing. Moving the caret does the same on its own,
    /// because where it stands is part of `generation`; this is for an edit
    /// that leaves it where it was (a delete forward, a replace in place).
    public static func noteEdit() {
        edits &+= 1
    }

    /// What the renderer restarts the blink on when it changes: the edits so
    /// far and where the caret stands. The renderer runs the blink itself —
    /// see `DrawList.blinkingRect` — so this is the producer's only say in it.
    static func generation(x: Float, y: Float) -> UInt32 {
        var hash: UInt32 = 2_166_136_261
        for word in [edits, x.bitPattern, y.bitPattern] {
            hash = (hash ^ word) &* 16_777_619
        }
        return hash
    }
}

/// Last known window-space pointer position, updated on every `.mouseMove`.
///
/// Exists because `.scroll` events carry no position of their own (a wheel
/// notch has no coordinates) — a handler that wants to know *where* the
/// wheel happened, to zoom a chart around the cursor rather than its center,
/// has nowhere else to ask. One frame stale at worst, same as any
/// event-driven position cache.
public enum PointerState {
    nonisolated(unsafe) private static var last: (x: Float, y: Float) = (0, 0)

    /// Records the pointer's position, in window coordinates. The frame loop calls
    /// this on every move.
    public static func set(x: Float, y: Float) { last = (x, y) }
    /// The last known pointer position, in window coordinates.
    public static var window: (x: Float, y: Float) { last }

    /// Called when the pointer leaves this window entirely.
    ///
    /// A window hears about the pointer only while it is inside, so "it has
    /// gone" is information no amount of watching positions can produce. A
    /// dock that reveals itself on approach hides again from here; hover
    /// clearing is handled without it.
    nonisolated(unsafe) public static var onLeave: (@Sendable () -> Void)?

    static func left() { onLeave?() }
}

/// How many leaves want to know where the pointer is *inside* them.
///
/// Hover identity is the renderer's answer now — it has the pointer and the
/// node rects, and asking the producer would be a round trip for something
/// already known. What the renderer cannot answer is where inside a node the
/// pointer landed in the widget's own terms: a `Scene3D` picks by projecting
/// its scene, geometry the renderer has never seen.
///
/// So that question still costs a tree walk per motion event — and this is
/// what stops every app paying for it. Nearly none have such a widget, and
/// those apps do no work on a mouse move at all, which is the property that
/// made moving hover into the renderer worth doing.
enum LocalHoverTargets {
    nonisolated(unsafe) private(set) static var liveCount = 0

    static var isInUse: Bool { liveCount > 0 }

    /// Counts transitions, not assignments: a handler reinstalled on every
    /// reconcile — which is what `Scene3D.configure` does — must not read as
    /// another widget each frame.
    static func track(had: Bool, has: Bool) {
        guard had != has else { return }
        liveCount += has ? 1 : -1
    }
}

/// Runs something once, on the next release of the pointer.
///
/// For a press that means one thing if it turns into a drag and another if
/// it does not. A press on one of several selected rows keeps them all
/// selected, so they can be dragged together — and collapses the selection
/// to that row only if the button comes back up without a drag. Unlike
/// `PointerCapture`, waiting for the release takes nothing from the press:
/// a file drag or a gesture still starts from it. The action runs after a
/// drag's release too, so it has to check for itself whether it still
/// applies.
public enum PointerRelease {
    nonisolated(unsafe) private static var pending: [() -> Void] = []

    /// Runs `action` once, the next time the pointer is released.
    public static func next(_ action: @escaping () -> Void) {
        pending.append(action)
    }

    static func fire() {
        guard !pending.isEmpty else { return }
        let actions = pending
        pending = []
        for action in actions { action() }
        ViewInvalidation.markNeedsRedraw()
    }
}

/// Routes pointer motion to whichever node started a drag.
///
/// Without capture, a drag that leaves the field's bounds would stop extending
/// the selection — the hit test would simply miss. Capture is what makes
/// "press inside, drag anywhere" behave the way every text control does.
public enum PointerCapture {
    nonisolated(unsafe) private static var owner: NodeID?
    nonisolated(unsafe) private static var moveHandler: ((Float, Float) -> Void)?
    nonisolated(unsafe) private static var upHandler: (() -> Void)?

    /// Whether some node holds the pointer capture.
    public static var isActive: Bool { owner != nil }

    /// The node holding the capture, which also decides the pointer image
    /// until release — see `CursorBridge.hover`.
    static var holder: NodeID? { owner }

    /// Routes pointer motion to `id` until release, wherever the pointer goes.
    ///
    /// `onMove` gets window coordinates. `onUp` runs on release, after the
    /// capture is dropped, so it may start another capture.
    public static func capture(
        _ id: NodeID,
        onMove: @escaping (Float, Float) -> Void,
        onUp: @escaping () -> Void = {}
    ) {
        owner = id
        moveHandler = onMove
        upHandler = onUp
    }

    /// Drops a capture held by a node that is going away, without running its
    /// `onUp` — the drag is not finishing, its window is closing under it.
    static func discard(ids: Set<NodeID>) {
        guard let owner, ids.contains(owner) else { return }
        self.owner = nil
        moveHandler = nil
        upHandler = nil
    }

    /// Window coordinates; the owner converts to its own space.
    public static func move(x: Float, y: Float) {
        moveHandler?(x, y)
    }

    /// Ends the capture and runs its `onUp`. The frame loop calls this on release.
    public static func release() {
        // Cleared *before* the handler runs, so an `onUp` that chains straight
        // into another capture — a drag that hands off to a second phase —
        // keeps it, instead of having it wiped by the lines after the call.
        let handler = upHandler
        owner = nil
        moveHandler = nil
        upHandler = nil
        guard let handler else { return }
        handler()

        // The same rule `.mouseDown` applies after a click handler: a handler
        // exists to change something, so running one is a repaint request.
        // It has to be said here as well because a control that fires on
        // *release* — every `Button` — runs its action from this call and not
        // from that one, and nothing else on the mouse-up path asks for a
        // frame. A live-read presenter like `overlay(isPresented:)` is only
        // resolved during emit, so without this, opening a menu by clicking a
        // button showed nothing until an unrelated event happened to repaint.
        //
        // It used to work by accident: the press tint was an `Animated<Color>`
        // driven by this loop, so the fade back after release re-emitted the
        // draw list for ~0.12s. The renderer owns that tint now and its own
        // frames arrive as `takeInternalRepaint`, which redraws the retained
        // list without re-emitting — so the accident is gone.
        //
        // `.redraw` is the right floor, for the reason `Binding.set`
        // documents: anything that genuinely changed the tree has already
        // raised `.body` through observation.
        ViewInvalidation.markNeedsRedraw()
    }
}

/// Where a wheel notch goes when nothing in the view tree wanted it.
///
/// The renderer stood aside because a node under the pointer claimed the
/// wheel; if that node and every ancestor then declines, the container around
/// them should still scroll — the notch goes back to whoever owns the scene.
/// In one process that is a call into the engine. Under a compositor the scene
/// is in another process, and a client's own engine has no renderer to hand it
/// to, so the notch was simply dropped: an editor inside a scrolling page
/// pinned the page.
///
/// Same shape as `ClipboardBridge`, `DropBridge` and `ScreenshotBridge`, and
/// unset means windowed.
public enum ScrollBridge {
    /// `dx`, `dy`, then the engine window the notch was declined in.
    nonisolated(unsafe) public static var handBack:
        (@Sendable (Float, Float, UInt32) -> Void)?

    static func unclaimed(dx: Float, dy: Float, window: WindowID, editor: Editor) {
        if let handBack {
            handBack(dx, dy, window.raw)
            return
        }
        _ = editor.scrollSceneUnclaimed(dx: dx, dy: dy, window: window)
    }
}

/// Wheel routing. The node under the pointer receives the wheel, focused or
/// not — that is what every desktop app does, and it means scrolling a panel
/// does not steal focus from a field.
///
/// Unlike hover and click, delivery **bubbles**: the caller supplies the whole
/// ancestor chain under the pointer (`LayoutHost.hitTestScrollChain`) and the
/// first eligible handler wins. Routing to the single topmost hit instead meant
/// any interactive child — a button, a text field — silently swallowed the
/// wheel for the `ScrollView` around it.
public enum ScrollRouter {
    private struct Entry {
        let handler: (Float, Float) -> Void
        /// nil means "always takes it": a widget with wheel behavior of its own
        /// consumes deliberately rather than leaking notches to an ancestor.
        let canScroll: ((Float, Float) -> Bool)?
    }

    nonisolated(unsafe) private static var handlers: [NodeID: Entry] = [:]
    /// Modifier state carried on the scroll event, so handlers do not have to
    /// track key state themselves.
    nonisolated(unsafe) public private(set) static var shiftHeld = false
    /// Control, likewise: Ctrl+wheel is zoom in every reader and browser, and
    /// a handler that has to watch key events to know that is one that gets it
    /// wrong the first time the window loses focus mid-press.
    nonisolated(unsafe) public private(set) static var controlHeld = false

    /// `canScroll` is the nested-scroll policy: a container already pinned at
    /// its end reports false and the notch continues out to the next eligible
    /// ancestor, so an inner list that cannot scroll farther does not deadlock
    /// the outer one. Omit it to consume unconditionally.
    public static func register(
        _ id: NodeID,
        canScroll: ((Float, Float) -> Bool)? = nil,
        handler: @escaping (Float, Float) -> Void
    ) {
        handlers[id] = Entry(handler: handler, canScroll: canScroll)
    }

    /// Removes `id`'s wheel handler.
    public static func unregister(_ id: NodeID) { handlers[id] = nil }

    /// Whether this node has wheel behaviour of its own.
    ///
    /// The emitter asks so it can tell the renderer, which otherwise scrolls
    /// whatever container encloses the node and never lets the handler run.
    /// A registration *is* the claim — the widget makes it by the act of
    /// registering — so there is no second list to keep in step with this one.
    static func claimsWheel(_ id: NodeID) -> Bool { handlers[id] != nil }

    static func unregisterAll(ids: Set<NodeID>) {
        for id in ids { handlers[id] = nil }
    }

    /// Delivers to the innermost node in `chain` that has a handler willing to
    /// take this notch. Returns true if consumed.
    @discardableResult
    public static func deliver(
        to chain: [NodeID], dx: Float, dy: Float, mods: Int32 = 0
    ) -> Bool {
        shiftHeld = KeyMods.contains(mods, KeyMods.shift)
        controlHeld = KeyMods.contains(mods, KeyMods.control)
        for id in chain {
            guard let entry = handlers[id] else { continue }
            // Evaluated after `shiftHeld` is published, since eligibility can
            // depend on which axis the notch will end up moving.
            if let canScroll = entry.canScroll, !canScroll(dx, dy) { continue }
            entry.handler(dx, dy)
            return true
        }
        return false
    }

    /// Single-node delivery, for callers that resolved one target themselves.
    @discardableResult
    public static func deliver(
        to target: NodeID?, dx: Float, dy: Float, mods: Int32 = 0
    ) -> Bool {
        deliver(to: target.map { [$0] } ?? [], dx: dx, dy: dy, mods: mods)
    }
}

/// Routes an OS drag-and-drop to whichever node it landed on. The node
/// under the drop point is resolved the same way hover is (`hitTestHover`);
/// unlike hover, this is a one-shot lookup at the moment the drop event
/// arrives, not a continuously tracked position.
public enum DropRouter {
    nonisolated(unsafe) private static var handlers: [NodeID: ([String]) -> Void] = [:]

    /// What a drop target wants to hear while a drag is over it, before any
    /// drop — see `View.onDrop(targeted:springLoaded:perform:)`.
    struct Hover {
        var targeted: ((Bool) -> Void)?
        var springLoaded: (() -> Void)?
    }

    nonisolated(unsafe) private static var hovers: [NodeID: Hover] = [:]
    /// The target the drag is over now, and since when.
    nonisolated(unsafe) private static var hovered: NodeID?
    nonisolated(unsafe) private static var hoveredSince: Double = 0
    nonisolated(unsafe) private static var sprung = false

    /// How long a drag rests on a spring-loaded target before it opens. Long
    /// enough that sweeping across a row of tabs opens none of them; short
    /// enough that waiting on one does not feel like being ignored.
    public static let springDelay: Double = 0.6

    /// Makes `id` a drop target: `handler` runs with the dropped paths.
    public static func register(_ id: NodeID, handler: @escaping ([String]) -> Void) {
        handlers[id] = handler
        hovers[id] = nil
    }

    static func register(
        _ id: NodeID, hover: Hover, handler: @escaping ([String]) -> Void
    ) {
        handlers[id] = handler
        hovers[id] = hover
    }

    /// Removes `id`'s drop handler and drag-over callbacks.
    public static func unregister(_ id: NodeID) {
        handlers[id] = nil
        hovers[id] = nil
    }

    static func unregisterAll(ids: Set<NodeID>) {
        for id in ids {
            handlers[id] = nil
            hovers[id] = nil
        }
        if let hovered, ids.contains(hovered) { self.hovered = nil }
    }

    /// A drag is over `target` — the nearest drop handler under it, or nil
    /// over nothing that takes drops. Tells the old target it lost the drag
    /// and the new one it has it, and restarts the spring.
    static func dragOver(_ target: NodeID?) {
        guard target != hovered else { return }
        if let old = hovered { hovers[old]?.targeted?(false) }
        hovered = target
        sprung = false
        hoveredSince = FrameScheduler.now()
        guard let target, let hover = hovers[target] else { return }
        hover.targeted?(true)
        if hover.springLoaded != nil { FrameScheduler.requestWake(in: springDelay) }
    }

    /// The drag left, or ended — dropped here or anywhere else.
    static func dragLeave() {
        dragOver(nil)
    }

    /// Opens a spring-loaded target the drag has rested on long enough. Once
    /// per visit. Called every turn of the frame loop, because a drag that has
    /// stopped moving sends nothing — resting is exactly the case.
    static func tickSpring(now: Double = FrameScheduler.now()) {
        guard let hovered, !sprung, let spring = hovers[hovered]?.springLoaded else {
            return
        }
        let waited = now - hoveredSince
        guard waited >= springDelay else {
            FrameScheduler.requestWake(in: springDelay - waited)
            return
        }
        sprung = true
        spring()
        ViewInvalidation.markNeedsRedraw()
    }

    /// So hit-testing can treat a drop-registered box as a valid target even
    /// though it carries no visual hover feedback of its own (see
    /// `LayoutHost.hoverWalk`).
    public static func hasHandler(_ id: NodeID) -> Bool { handlers[id] != nil }

    /// Delivers to `target` if it has a registered handler. Returns true if
    /// consumed — a caller can use this to decide whether to fall back to
    /// some other drop behavior (or none).
    @discardableResult
    public static func deliver(
        to target: NodeID?, paths: [String], button: Int32 = PointerButton.left,
        x: Float = 0, y: Float = 0
    ) -> Bool {
        guard let target, let handler = handlers[target] else { return false }
        Self.button = button
        point = (x, y)
        operation = DropBridge.operation?()
        defer {
            Self.button = PointerButton.left
            operation = nil
        }
        handler(paths)
        return true
    }

    /// The button that carried the drop being delivered, for an `.onDrop`
    /// handler to read: right for a right-drag out of a Lava window, which
    /// a file manager answers with a menu rather than a copy. Left for every
    /// other drop, foreign drags included — Wayland says nothing of buttons.
    /// Left again once the handler returns.
    nonisolated(unsafe) public private(set) static var button: Int32 = PointerButton.left

    /// Whether the drag over this process's windows is aimed at something that
    /// takes drops.
    static var isOverTarget: Bool { hovered != nil }

    /// What the drop being delivered is to do, for an `.onDrop` handler to
    /// read, when the user or the drag's source said: on macOS, by the
    /// modifiers held. Nil leaves it to the handler, and always is elsewhere.
    nonisolated(unsafe) public private(set) static var operation: DropOperation?

    /// Where in the window the drop being delivered landed.
    nonisolated(unsafe) public private(set) static var point: (x: Float, y: Float) = (0, 0)
}

/// Multi-click detection. Kept here rather than in the field so any control
/// can share one notion of what counts as a double click.
public enum ClickCounter {
    /// Generous enough for a deliberate double click, tight enough that two
    /// separate clicks on the same spot are not merged.
    public static let interval: Double = 0.4
    /// Farthest apart, in pixels, two clicks can land and still count as one multi-click.
    public static let slop: Float = 4

    nonisolated(unsafe) private static var lastAt: Double = 0
    nonisolated(unsafe) private static var lastX: Float = 0
    nonisolated(unsafe) private static var lastY: Float = 0
    nonisolated(unsafe) private static var streak: Int = 0

    /// Returns how many clicks this one continues (1 = single, 2 = double…).
    public static func register(x: Float, y: Float) -> Int {
        let t = MonotonicTime.seconds()
        let near = abs(x - lastX) <= slop && abs(y - lastY) <= slop
        streak = (t - lastAt <= interval && near) ? streak + 1 : 1
        lastAt = t
        lastX = x
        lastY = y
        return streak
    }
}

/// Which node the pointer is over.
///
/// Tracked as a single id rather than per-node flags so a move only ever
/// invalidates when the *hovered node changes* — pointer motion arrives per
/// pixel, and redrawing on every one of those would undo the frame gating.
///
/// One id for the whole process, not one per window, because the pointer is
/// one thing: moving from window A into window B has to un-hover A's button,
/// and nothing else reliably reports that. GLFW's cursor-leave would, but only
/// for the window the pointer left — a pointer that jumps straight from one
/// window to another still needs the arrival to do the work. So the *scope*
/// that was current when the hover was set is remembered alongside it, and a
/// cross-window move repaints both windows.
public enum HoverState {
    nonisolated(unsafe) private static var hovered: NodeID?
    /// Which window `hovered` is in, so it can be repainted when the pointer
    /// leaves it for another one.
    nonisolated(unsafe) private static var hoveredScope: WindowScope?
    /// Nodes wanting more than a fill swap — a button retargeting its
    /// animation, say — register here. Keyed by `NodeID`, which is unique
    /// process-wide, so one map serves every window.
    nonisolated(unsafe) private static var handlers: [NodeID: (Bool) -> Void] = [:]

    /// Whether `id` is the node under the pointer.
    public static func isHovered(_ id: NodeID) -> Bool { hovered == id }

    /// The node under the pointer, as the renderer last said.
    static var current: NodeID? { hovered }

    /// Calls `handler` with `true` when the pointer enters `id` and `false` when it leaves.
    public static func register(_ id: NodeID, handler: @escaping (Bool) -> Void) {
        handlers[id] = handler
    }

    /// Removes `id`'s hover handler.
    public static func unregister(_ id: NodeID) { handlers[id] = nil }

    /// Forgets a closing window's nodes. Clears the hover outright if it was
    /// one of them, so a node that no longer exists cannot stay "hovered" and
    /// block the next real hover from registering as a change.
    static func unregisterAll(ids: Set<NodeID>) {
        for id in ids { handlers[id] = nil }
        if let hovered, ids.contains(hovered) {
            self.hovered = nil
            hoveredScope = nil
        }
    }

    /// Returns true when the hovered node actually changed.
    @discardableResult
    public static func set(_ id: NodeID?) -> Bool {
        guard hovered != id else { return false }
        let previous = hovered
        hovered = id
        hoveredScope = id == nil ? nil : WindowScope.currentOrMain
        if let previous { handlers[previous]?(false) }
        if let id { handlers[id]?(true) }
        // Renderer-owned tints have already repainted. Semantic handlers that
        // change Swift state are responsible for their normal invalidation.
        return true
    }

    /// Forgets the hovered node, calling its handler with `false`.
    public static func clear() { set(nil) }
}
