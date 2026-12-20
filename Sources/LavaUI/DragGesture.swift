// A press that travels — `.onDragGesture { value in }` — its quieter sibling
// `.onAnyPress { }`, which hears every press inside a view without taking it
// from whatever is under the pointer, and `.onFrame { }`, which says where a
// view ended up so a gesture has somewhere to aim.
//
// The first two resolve the way `.onDrop` does, by walking the hit chain
// *outwards* from the press, rather than through the click walk, which stops
// at the innermost handler. That is the point of both. A tab is a stack whose
// own press selects it and whose drag moves it; a pane is a column of rows and
// buttons that each take their own clicks, and the pane still has to learn it
// was clicked in. The click walk can give either of them one handler. The
// chain gives both.

/// Where an `.onDragGesture` is in its lifetime.
public enum DragGesturePhase: Equatable, Sendable {
    /// The press has travelled `minimumDistance`. Carries where it is now.
    case began
    /// The pointer moved while held, after `.began`.
    case changed
    /// Released. Always follows a `.began`.
    case ended
}

/// One step of an `.onDragGesture`, delivered to its handler.
public struct DragGestureValue: Equatable, Sendable {
    /// Which step of the gesture this is.
    public var phase: DragGesturePhase
    /// Where the press went down, in window coordinates.
    public var startX: Float
    /// Vertical position of the press. See `startX`.
    public var startY: Float
    /// Where the pointer is now, in window coordinates.
    public var x: Float
    /// Vertical position of the pointer now. See `x`.
    public var y: Float

    /// Horizontal distance from the press to the pointer.
    public var translationX: Float { x - startX }
    /// Vertical distance from the press to the pointer.
    public var translationY: Float { y - startY }
}

#if canImport(CYoga)

struct DragGestureEntry {
    let minimumDistance: Float
    /// Which button's press this gesture follows. One gesture per button: a
    /// row can be dragged out with the left and carried with the right.
    var button: Int32 = PointerButton.left
    let perform: (DragGestureValue) -> Void
}

/// `.onDragGesture` registrations, and the one gesture the pointer is in.
///
/// Process-wide rather than per window for the reason `PointerCapture` is:
/// there is one pointer, and a press belongs to one window at a time.
enum DragGestureRouter {
    private struct Press {
        let source: NodeID
        let entry: DragGestureEntry
        let x: Float
        let y: Float
    }

    nonisolated(unsafe) private static var entries: [NodeID: [Int32: DragGestureEntry]] = [:]
    nonisolated(unsafe) private static var pending: Press?
    nonisolated(unsafe) private static var active: Press?
    /// Where the active gesture last saw the pointer, so `cancel` can end it
    /// there rather than snapping a divider back to where the press began.
    nonisolated(unsafe) private static var last: (x: Float, y: Float) = (0, 0)

    static func register(_ id: NodeID, _ entry: DragGestureEntry) {
        entries[id, default: [:]][entry.button] = entry
    }

    static func unregisterAll(ids: Set<NodeID>) {
        for id in ids { entries[id] = nil }
    }

    static func hasGesture(_ id: NodeID, button: Int32 = PointerButton.left) -> Bool {
        entries[id]?[button] != nil
    }

    static var isActive: Bool { active != nil }

    /// Hold the source's cursor from press, since renderer hover can arrive
    /// before the motion that crosses the drag threshold.
    static var cursorOwner: NodeID? { active?.source ?? pending?.source }

    /// A press went down on `source`, or on nothing that drags.
    static func press(
        source: NodeID?, button: Int32 = PointerButton.left, x: Float, y: Float
    ) {
        active = nil
        pending = nil
        guard let source, let entry = entries[source]?[button] else { return }
        pending = Press(source: source, entry: entry, x: x, y: y)
    }

    /// True when this move belongs to a gesture and nothing else should see
    /// it as a move.
    ///
    /// `captured` is whether something under the press took the pointer for
    /// itself — a slider on a draggable row, being dragged as a slider. Then
    /// the gesture never starts: the press already has an owner.
    static func move(x: Float, y: Float, captured: Bool) -> Bool {
        if let active {
            last = (x, y)
            active.entry.perform(value(.changed, from: active, x: x, y: y))
            return true
        }
        guard let press = pending else { return false }
        if captured {
            pending = nil
            return false
        }
        let dx = x - press.x
        let dy = y - press.y
        let distance = press.entry.minimumDistance
        guard dx * dx + dy * dy >= distance * distance else { return false }
        pending = nil
        active = press
        last = (x, y)
        // The draw list leaves hover tints out while a gesture is active, and
        // a gesture that changes no state of its own would not repaint.
        ViewInvalidation.markNeedsRedraw()
        press.entry.perform(value(.began, from: press, x: x, y: y))
        return true
    }

    /// True when the release ended a gesture.
    static func release(x: Float, y: Float) -> Bool {
        pending = nil
        guard let gesture = active else { return false }
        active = nil
        ViewInvalidation.markNeedsRedraw()
        gesture.entry.perform(value(.ended, from: gesture, x: x, y: y))
        return true
    }

    /// The window lost the pointer without a release, so the press is over.
    ///
    /// A pending press is dropped: without this it went on owning the cursor
    /// (`cursorOwner`), and every hover in the window wore the source's resize
    /// arrow until the next press. An active gesture is ended where it was
    /// last seen, because handlers count on `.ended` after `.began` to commit
    /// what they dragged.
    static func cancel() {
        pending = nil
        guard let gesture = active else { return }
        active = nil
        ViewInvalidation.markNeedsRedraw()
        gesture.entry.perform(value(.ended, from: gesture, x: last.x, y: last.y))
    }

    private static func value(
        _ phase: DragGesturePhase,
        from press: Press,
        x: Float, y: Float
    ) -> DragGestureValue {
        DragGestureValue(phase: phase, startX: press.x, startY: press.y, x: x, y: y)
    }
}

/// `.onAnyPress` registrations.
enum PressObserverRouter {
    nonisolated(unsafe) private static var observers: [NodeID: (Int32) -> Void] = [:]

    static func register(_ id: NodeID, _ observer: @escaping (Int32) -> Void) {
        observers[id] = observer
    }

    static func unregisterAll(ids: Set<NodeID>) {
        for id in ids { observers[id] = nil }
    }

    static func hasObserver(_ id: NodeID) -> Bool { observers[id] != nil }

    static func notify(_ id: NodeID, button: Int32) {
        observers[id]?(button)
    }
}

/// Attaches something to the content's root layout box — the shape `.onDrop`
/// and `.onFileDrag` share, factored out once there were more of them.
public struct BoxRegistrationView<Content: View>: PrimitiveView {
    let label: String
    let register: (YogaBoxNode) -> Void
    let content: Content

    public var dumpDetail: String { label }

    public func structureLines(indent: Int = 0) -> [String] {
        Dump.structureLines(
            indent: indent, label: label,
            childLines: [content.structureLines(indent: indent + 1)]
        )
    }

    public func mountPrimitive() -> any AnyViewNode {
        stamp(ViewGraph.mount(content))
    }

    public func reconcilePrimitive(_ node: any AnyViewNode) -> any AnyViewNode {
        // Wrapper created for fragment content.
        if let box = node as? StyleBoxNode, box.label == label {
            box.updateContent(ViewGraph.reconcile(box.contentNode, with: content))
            register(box)
            return box
        }
        // Content was a single box we stamped last time.
        return stamp(ViewGraph.reconcile(node, with: content))
    }

    private func stamp(_ node: any AnyViewNode) -> any AnyViewNode {
        let box: YogaBoxNode
        if let existing = node as? YogaBoxNode {
            box = existing
        } else {
            let wrapper = StyleBoxNode(content: node)
            wrapper.label = label
            box = wrapper
        }
        register(box)
        return box
    }
}

extension LayoutHost {
    /// The nearest `.onDragGesture` for `button` at this point, walking
    /// outwards.
    public func dragGestureSource(
        x: Float, y: Float, originX: Float = 0, originY: Float = 0,
        button: Int32 = PointerButton.left
    ) -> NodeID? {
        hitTestScrollChain(x: x, y: y, originX: originX, originY: originY)
            .first { DragGestureRouter.hasGesture($0, button: button) }
    }

    /// Every `.onAnyPress` containing this point, innermost first.
    public func pressObservers(
        x: Float, y: Float, originX: Float = 0, originY: Float = 0
    ) -> [NodeID] {
        hitTestScrollChain(x: x, y: y, originX: originX, originY: originY)
            .filter { PressObserverRouter.hasObserver($0) }
    }
}

extension View {
    /// Runs `perform` as a press of `button` (left unless said otherwise) on
    /// this view travels: `.began` once it has moved `minimumDistance`
    /// pixels, `.changed` on every move after — wherever the pointer goes,
    /// including out of the view — and `.ended` on release.
    ///
    /// The press still goes to whatever is under it first, so a tab that
    /// selects on press and moves on drag is two modifiers, not a gesture that
    /// has to remember to select. It is resolved outwards through the hit
    /// chain, so a label inside the view does not hide it. A press something
    /// else captures — a slider inside it — never becomes this gesture.
    public func onDragGesture(
        minimumDistance: Float = 6,
        button: Int32 = PointerButton.left,
        perform: @escaping (DragGestureValue) -> Void
    ) -> BoxRegistrationView<Self> {
        BoxRegistrationView(
            label: button == PointerButton.left ? "DragGesture" : "DragGesture\(button)",
            register: {
                DragGestureRouter.register(
                    $0.id,
                    DragGestureEntry(
                        minimumDistance: minimumDistance, button: button, perform: perform
                    )
                )
            },
            content: self
        )
    }

    /// Runs `perform` with the button for every press inside this view,
    /// **before** the press reaches what it landed on, and without taking it.
    ///
    /// For a container that needs to know it was used — a pane becoming the
    /// active one — while every row and button in it keeps its own clicks.
    /// Before, so that the handler of what was pressed already sees the
    /// consequence.
    public func onAnyPress(
        perform: @escaping (_ button: Int32) -> Void
    ) -> BoxRegistrationView<Self> {
        BoxRegistrationView(
            label: "AnyPress",
            register: { PressObserverRouter.register($0.id, perform) },
            content: self
        )
    }

    /// Runs `perform` with this view's rectangle, in window coordinates, after
    /// each layout pass that places it.
    ///
    /// For aiming at views from somewhere that is not their own handler: a tab
    /// dragged across a window needs to know which pane is under the pointer,
    /// and the panes are not what is receiving the moves.
    ///
    /// Called from inside layout. Store the frame; do not change what the tree
    /// shows from here — that is a second layout the frame loop never asked
    /// for. Not called while the view is hidden.
    public func onFrame(
        perform: @escaping (CanvasFrame) -> Void
    ) -> BoxRegistrationView<Self> {
        BoxRegistrationView(
            label: "OnFrame",
            register: { $0.onFrame = perform },
            content: self
        )
    }
}

#else

extension View {
    /// No-op without Yoga (stubs).
    public func onDragGesture(
        minimumDistance: Float = 6, button: Int32 = PointerButton.left,
        perform: @escaping (DragGestureValue) -> Void
    ) -> Self { self }

    /// No-op without Yoga (stubs).
    public func onAnyPress(perform: @escaping (_ button: Int32) -> Void) -> Self { self }

    /// No-op without Yoga (stubs).
    public func onFrame(perform: @escaping (CanvasFrame) -> Void) -> Self { self }
}

#endif
