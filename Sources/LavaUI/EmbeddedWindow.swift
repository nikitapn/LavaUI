import CYoga
// A LavaUI view that lives between frames and is drawn into embedded frames
// (`EmbeddedDrawFrame`): what an extension's view is, in a WASM guest or in a
// native worker. Unlike `DrawList.captureEmbedded(…, view:)`, which lays a
// fresh tree out for one picture, the tree here is kept — `@State`, focus and
// scroll positions survive — and input reaches it through the same
// `LayoutHost` walks and routers `LavaWindow` uses.
//
// What a window does that this does not: no menu bar, no cursor shapes, no
// file drags out to the desktop, no renderer. The last is the one that
// shows. A window's hover/press tints and wheel scrolling are the renderer's,
// on scene nodes a flat frame does not have; here the producer does both —
// it scrolls by the offset it bakes into the frame, and draws the hovered or
// pressed node's tint (`emitDetached(flattenScene:)`).

/// One input event, in the view's coordinates.
public enum EmbeddedInput: Equatable, Sendable {
    case press(x: Float, y: Float, button: Int32, mods: Int32)
    case release(x: Float, y: Float, button: Int32)
    case move(x: Float, y: Float)
    case leave
    case wheel(x: Float, y: Float, dx: Float, dy: Float, mods: Int32)
    /// `KeyCode`s, as the editor's own windows receive them.
    case key(code: Int32, mods: Int32, isPress: Bool, isRepeat: Bool)
    case text(Character)
    case focus(Bool)
}

public final class EmbeddedWindow {
    public let editor: Editor
    private let scope: WindowScope
    /// For tests that change what the view reads from outside it.
    var scopeForTesting: WindowScope { scope }
    private let ownsScopeRegistration: Bool
    private let host = LayoutHost()
    private let installRoot: () -> Void
    private var installed = false
    private var size: (width: Float, height: Float) = (0, 0)
    private var pointer: (x: Float, y: Float)?
    private var focused = false

    /// One wheel notch, in pixels: the renderer's `kPixelsPerNotch`.
    static let pixelsPerNotch: Float = 72

    /// - Parameters:
    ///   - editor: Where fonts and images are registered.
    ///   - font: The face the view's text uses unless it names its own —
    ///     slot 0 of the frames, which the editor replays with its own face.
    ///   - scope: This view's window scope: its invalidation, focus, state.
    public init<V: View>(editor: Editor, font: UIFont, scope: WindowScope = .main,
                         root: @escaping () -> V) {
        self.editor = editor
        self.scope = scope
        // `.main` is the shared fallback scope when no window is registered;
        // only register/unregister distinct scopes so replacing a `.main`
        // window cannot unregister `.main` out from under its replacement.
        ownsScopeRegistration = scope !== WindowScope.main
        if ownsScopeRegistration { WindowScope.register(scope) }
        let host = host
        installRoot = { host.setRoot(root().font(font)) }
    }

    deinit {
        var ids: Set<NodeID> = []
        if let root = host.rootNode { Self.collectIDs(root, into: &ids) }
        NodeRegistries.forget(ids)
        AnimationDriver.unregisterAll(in: scope)
        // A scope left registered keeps receiving broadcast invalidation,
        // and makes every later window look like one of several.
        if ownsScopeRegistration { WindowScope.unregister(scope) }
    }

    /// Whether a frame would differ from the last: state changed, or
    /// something asked for a redraw.
    public var needsFrame: Bool {
        WindowScope.withCurrent(scope) { ViewInvalidation.isDirty } || !installed
    }

    /// The view at `width` × `height`, as an embedded frame's bytes. Body and
    /// layout run only as far as invalidation, or a new size, asks.
    public func frame(width: Float, height: Float, scale: Float) -> (commands: [UInt8], glyphs: [UInt8]) {
        guard width.isFinite, height.isFinite, width > 0, height > 0 else { return ([], []) }
        return WindowScope.withCurrent(scope) {
            let level = ViewInvalidation.consume()
            let resized = size.width != width || size.height != height
            if !installed || level >= .body {
                ViewInvalidation.runBodyWork(forceRoot: !installed) { installRoot() }
                installed = true
            }
            if resized || level >= .layout || level >= .body {
                size = (width, height)
                _ = host.calculateLayout(width: width, height: height)
                if let root = host.rootNode, Self.clampScrollOffsets(in: root) {
                    // A lazy list mounts rows for where it is now.
                    _ = host.calculateLayout(width: width, height: height)
                }
                if let p = pointer {
                    resolveHover(x: p.x, y: p.y, markRedraw: false)
                }
            }
            guard let root = host.rootNode else { return ([], []) }
            return DrawList.captureEmbedded(editor: editor, scale: scale) {
                $0.emitDetached(root, width: width, height: height, flattenScene: true, emitOverlays: true)
            }
        }
    }

    /// Pulls every scroll offset back inside its content, which a renderer
    /// does for a window and nothing else does here: filter a long list
    /// scrolled to its middle down to three rows, and the three sat above
    /// an empty viewport. True when one moved.
    private static func clampScrollOffsets(in node: any AnyViewNode) -> Bool {
        var moved = false
        if let scroll = node as? ScrollNode, let yoga = scroll.yoga {
            let viewport = scroll.axis == .vertical ? YGNodeLayoutGetHeight(yoga) : YGNodeLayoutGetWidth(yoga)
            scroll.updateScrollMetrics(viewport: viewport, content: scroll.measureContentLength())
            let before = scroll.childOffset
            let current = scroll.axis == .horizontal ? before.x : before.y
            scroll.adoptRendererOffset(x: current, y: current)
            moved = scroll.childOffset != before
        }
        for child in node.childNodes where clampScrollOffsets(in: child) { moved = true }
        return moved
    }

    /// Delivers `event`; `needsFrame` says whether it changed anything.
    public func handle(_ event: EmbeddedInput) {
        WindowScope.withCurrent(scope) { dispatch(event) }
    }

    // What `LavaWindow.processInputEvent` does for the same events, minus
    // the window's own concerns (menus, cursors, file drags, renderer hover).
    private func dispatch(_ event: EmbeddedInput) {
        guard installed else { return }
        switch event {
        case .press(let x, let y, let button, let mods):
            pointer = (x, y)
            PointerState.set(x: x, y: y)
            Tooltips.dismiss()
            HeldModifiers.notePress(mods: mods)
            let overlays = host.presentedOverlaysForPress()
            if let action = host.outsideOverlayPress(in: overlays, x: x, y: y, originX: 0, originY: 0) {
                action()
                ViewInvalidation.markNeedsRedraw()
                return
            }
            resolveHover(x: x, y: y, markRedraw: false)
            DragGestureRouter.press(source: host.dragGestureSource(x: x, y: y, originY: 0, button: button),
                                    button: button, x: x, y: y)
            if button == 0, let target = host.focusTarget(x: x, y: y, originY: 0) {
                FocusableRouter.focus(target)
            }
            for id in host.pressObservers(x: x, y: y, originY: 0) {
                PressObserverRouter.notify(id, button: button)
            }
            if let action = host.clickAction(x: x, y: y, originX: 0, originY: 0, mods: mods, button: button,
                                             overlays: overlays) {
                action()
                ViewInvalidation.markNeedsRedraw()
            }
        case .release(let x, let y, _):
            pointer = (x, y)
            PointerState.set(x: x, y: y)
            if DragGestureRouter.release(x: x, y: y) { ViewInvalidation.markNeedsRedraw() }
            if PointerCapture.isActive {
                // Keep release-time checks (`Button`) aligned with the release
                // point, and mark a redraw if an action mutates live-read state.
                resolveHover(x: x, y: y, markRedraw: true)
                PointerCapture.release()
                ViewInvalidation.markNeedsRedraw()
            } else {
                PointerCapture.release()
            }
            PointerRelease.fire()
        case .move(let x, let y):
            pointer = (x, y)
            PointerState.set(x: x, y: y)
            if DragGestureRouter.move(x: x, y: y, captured: PointerCapture.isActive) {
                ViewInvalidation.markNeedsRedraw()
            } else if PointerCapture.isActive {
                PointerCapture.move(x: x, y: y)
                // Keep hover updated during capture so dragging off a `Button`
                // cancels it on release, matching a renderer's `.nodeHover`.
                resolveHover(x: x, y: y, markRedraw: true)
            } else {
                resolveHover(x: x, y: y, markRedraw: true)
            }
        case .leave:
            pointer = nil
            HeldModifiers.clear()
            if hasHoverTint(HoverState.current) || PointerCapture.isActive { ViewInvalidation.markNeedsRedraw() }
            // Clear hover before releasing capture so leaving while holding a
            // `Button` cancels it rather than firing its click action.
            HoverState.clear()
            HoverRegions.update(hovered: nil, in: host.rootNode)
            DragGestureRouter.cancel()
            PointerCapture.release()
            PointerRelease.fire()
            PointerState.left()
        case .wheel(let x, let y, let dx, let dy, let mods):
            pointer = (x, y)
            PointerState.set(x: x, y: y)
            Tooltips.dismiss()
            let chain = host.hitTestScrollChain(x: x, y: y)
            if ScrollRouter.deliver(to: chain, dx: dx, dy: dy, mods: mods) { return }
            // The renderer would scroll the innermost container that can
            // move; here that is the producer's own offset.
            for id in chain {
                guard let scroll = Self.node(id, in: host.rootNode) as? ScrollNode else { continue }
                let delta = (scroll.axis == .horizontal ? (dx != 0 ? dx : dy) : dy) * -Self.pixelsPerNotch
                let before = scroll.childOffset
                let current = scroll.axis == .horizontal ? before.x : before.y
                scroll.adoptRendererOffset(x: current + delta, y: current + delta)
                if scroll.childOffset != before {
                    resolveHover(x: x, y: y, markRedraw: false)
                    ViewInvalidation.markNeedsRedraw()
                    return
                }
            }
        case .key(let code, let mods, let isPress, let isRepeat):
            Tooltips.dismiss()
            _ = HeldModifiers.noteKey(code, isPress: isPress, mods: mods)
            FocusManager.releaseIfGone { host.contains($0) }
            let key = KeyEvent(key: code, mods: mods, isRepeat: isRepeat)
            guard isPress else {
                FocusManager.handleKeyRelease(key)
                return
            }
            if let root = host.rootNode,
               let modal = OverlayScan.presented(in: root).last(where: \.modal),
               modal.onKey != nil || modal.onUnfocusedText != nil {
                if modal.onKey?(key) != true, hasFocus(in: modal) {
                    FocusManager.handle(key)
                }
                return
            }
            if code == KeyCode.escape, host.dismissOverlays() {
                ViewInvalidation.markNeedsRedraw()
                return
            }
            FocusManager.handle(key)
        case .text(let character):
            FocusManager.releaseIfGone { host.contains($0) }
            if let root = host.rootNode,
               let modal = OverlayScan.presented(in: root).last(where: \.modal),
               modal.onKey != nil || modal.onUnfocusedText != nil,
               !hasFocus(in: modal) {
                modal.onUnfocusedText?(character)
            } else {
                FocusManager.handle(character: character)
            }
        case .focus(let isFocused):
            // Losing the editor's focus takes the view's with it: a field
            // keeps no caret in a tab that does not have the keyboard.
            if focused, !isFocused { FocusManager.clear() }
            focused = isFocused
        }
    }

    /// Resolves what the renderer would call hovered at `(x, y)` — matching
    /// `isRendererInteractive` (including `Button`, `.hoverRegion`, and
    /// clickable stacks) while still running `Canvas.onPointerMove` targets.
    private func resolveHover(x: Float, y: Float, markRedraw: Bool) {
        if LocalHoverTargets.isInUse { _ = host.hitTestHover(x: x, y: y) }
        let hovered = host.hitTestSceneHover(x: x, y: y)
        let previous = HoverState.current
        if hovered != previous {
            HoverState.set(hovered)
            HoverRegions.update(hovered: hovered, in: host.rootNode)
            // Only ask for a frame when a visible hover tint changes; nodes
            // that are interactive only for a cursor shape (e.g. `TextField`)
            // draw identically either way.
            if markRedraw, hasHoverTint(previous) || hasHoverTint(hovered) {
                ViewInvalidation.markNeedsRedraw()
            }
        }
    }

    private func hasHoverTint(_ id: NodeID?) -> Bool {
        guard let id, let found = Self.node(id, in: host.rootNode) else { return false }
        if let leaf = found as? LeafNode {
            if leaf.kind == .button, leaf.buttonStyle != nil, leaf.isEnabled { return true }
            return (leaf.hoverFill?.a ?? 0) > 0.01
        }
        if let stack = found as? StackNode { return (stack.hoverFill?.a ?? 0) > 0.01 }
        if let styled = found as? StyleBoxNode { return (styled.hoverFill?.a ?? 0) > 0.01 }
        return false
    }

    private func hasFocus(in modal: OverlayAttachment) -> Bool {
        guard let id = FocusManager.focusedID else { return false }
        return Self.node(id, in: modal.root) != nil
    }

    private static func collectIDs(_ node: any AnyViewNode, into ids: inout Set<NodeID>) {
        ids.insert(node.id)
        for child in node.childNodes { collectIDs(child, into: &ids) }
        if let presenter = node as? OverlayBoxNode, let overlayRoot = presenter.attachment.root {
            collectIDs(overlayRoot, into: &ids)
        }
    }

    private static func node(_ id: NodeID, in node: (any AnyViewNode)?) -> (any AnyViewNode)? {
        guard let node else { return nil }
        if node.id == id { return node }
        for child in node.childNodes {
            if let found = Self.node(id, in: child) { return found }
        }
        if let presenter = node as? OverlayBoxNode { return Self.node(id, in: presenter.attachment.root) }
        return nil
    }
}
