import CYoga

/// Content drawn above everything, anchored to the view that presents it.
///
/// Menus, dropdowns and tooltips all need the same three things, and none of
/// them fit the normal tree walk:
///
/// - **Paint above everything.** Paint order is emission order, so a popup
///   emitted where its presenter sits would be covered by every later sibling.
///   Overlays are collected during the walk and emitted after it.
/// - **Escape the clip.** A dropdown inside a `ScrollView` must not be scissored
///   to it. Emitting after the walk gets this for free: the clip stack is back
///   to empty by then.
/// - **Take input first.** A click on a menu must not fall through to whatever
///   is underneath, and a click outside must dismiss it rather than activate
///   what it hit.
public enum OverlayAlignment: Equatable, Sendable {
    /// Below the presenter, flipping above when there is no room.
    case below
    /// Above the presenter, flipping below when there is no room.
    case above
}

/// Geometry available when placing a detached overlay.
public struct OverlayPlacementContext: Sendable {
    /// The presenting view's frame, in window coordinates.
    public var anchor: OverlayFrame
    /// The window's frame: the area the overlay must fit in.
    public var viewport: OverlayFrame
    /// Natural size measured from the overlay's content before placement.
    public var idealSize: (width: Float, height: Float)
}

/// A detached overlay's resolved frame in window coordinates.
public struct OverlayFrame: Equatable, Sendable {
    /// Left edge, in window pixels.
    public var x: Float
    /// Top edge, in window pixels.
    public var y: Float
    /// Width, in pixels.
    public var width: Float
    /// Height, in pixels.
    public var height: Float

    /// Creates a frame from its origin and size.
    public init(x: Float, y: Float, width: Float, height: Float) {
        self.x = x
        self.y = y
        self.width = width
        self.height = height
    }
}

/// Placement policy for a detached overlay.
///
/// The callback receives the presenter, viewport, and content's natural size,
/// and returns the window-space frame the overlay should occupy. The result is
/// clamped to the viewport before layout.
public struct OverlayPlacement: @unchecked Sendable {
    let preferredWidth: Float?
    let resolve: @Sendable (OverlayPlacementContext) -> OverlayFrame

    /// Creates a placement from a function of the presenter, viewport and the
    /// content's natural size. Supply `preferredWidth` to measure wrapping
    /// content at that width, capped to the viewport.
    public init(
        preferredWidth: Float? = nil,
        _ resolve: @escaping @Sendable (OverlayPlacementContext) -> OverlayFrame
    ) {
        self.preferredWidth = preferredWidth
        self.resolve = resolve
    }

    /// Fill the viewport while leaving an even margin around the surface.
    public static func viewport(inset: Float = 0) -> OverlayPlacement {
        OverlayPlacement { context in
            let gap = max(0, inset)
            return OverlayFrame(
                x: gap,
                y: gap,
                width: max(1, context.viewport.width - gap * 2),
                height: max(1, context.viewport.height - gap * 2)
            )
        }
    }
}

/// The detached subtree and where it ended up.
///
/// `isPresented` is a closure over the binding rather than a copied `Bool`, and
/// that is the load-bearing detail: a binding write invalidates at `.redraw`,
/// so a copy taken during reconcile would not be refreshed on the frame that
/// opens or closes the overlay. Reading it live means presentation costs a
/// redraw and nothing more.
final class OverlayAttachment {
    var root: StyleBoxNode?
    var isPresented: () -> Bool = { false }
    var dismiss: () -> Void = {}
    var alignment: OverlayAlignment = .below
    var customPlacement: OverlayPlacement?

    /// Outline drawn just outside the panel. A floating surface needs an edge:
    /// `panel` over `background` is a two-percent luminance step, which reads
    /// as a rendering artefact rather than as a thing on top of something.
    var border: Color?
    var scrim: Color?
    var cornerRadius: Float = 0
    /// Nothing outside the panel takes input while it is up. See
    /// `OverlayStyle.modal`.
    var modal = false
    var dismissesOnOutsidePress = true
    var onKey: ((KeyEvent) -> Bool)?
    var onUnfocusedText: ((Character) -> Void)?

    /// Resolved during emit, in the same space as the anchor.
    var origin: (x: Float, y: Float) = (0, 0)
    var size: (w: Float, h: Float) = (0, 0)

    /// The newest content of an overlay that was hidden when it arrived, not
    /// yet reconciled into `root`. See `OverlayView.reconcilePrimitive`.
    var pendingContent: (() -> Void)?

    /// Whether the overlay is showing — and if it is, its subtree is brought
    /// up to date first, so nothing that asks this can see a hidden overlay's
    /// stale content come into view.
    var presented: Bool {
        guard isPresented() else { return false }
        if let pending = pendingContent {
            pendingContent = nil
            pending()
        }
        return true
    }

    func contains(_ x: Float, _ y: Float) -> Bool {
        x >= origin.x && x < origin.x + size.w
            && y >= origin.y && y < origin.y + size.h
    }

    /// Lays the subtree out at its natural size and places it against the
    /// anchor, flipping to the other side when it would leave the window.
    ///
    /// Done at emit rather than in a layout phase of its own: presentation
    /// toggles at `.redraw`, and a phase that only runs on `.layout` frames
    /// would not see an overlay open. The subtree is a handful of nodes, so
    /// laying it out per frame is far cheaper than forcing a full body pass.
    func layoutAndPlace(
        anchorX: Float, anchorY: Float, anchorW: Float, anchorH: Float,
        viewportW: Float, viewportH: Float
    ) {
        guard let root, let y = root.yoga else { return }

        // Natural size, capped so a long menu cannot exceed the window.
        // A previous custom placement may have assigned an exact frame; clear
        // it before measuring the current content's ideal size again.
        if let preferredWidth = customPlacement?.preferredWidth {
            YGNodeStyleSetWidth(y, max(1, min(preferredWidth, viewportW)))
        } else {
            YGNodeStyleSetWidthAuto(y)
        }
        YGNodeStyleSetHeightAuto(y)
        YGNodeStyleSetMaxWidth(y, max(1, viewportW))
        YGNodeStyleSetMaxHeight(y, max(1, viewportH))
        YGNodeCalculateLayout(y, .nan, .nan, YGDirectionLTR)
        size = (YGNodeLayoutGetWidth(y), YGNodeLayoutGetHeight(y))

        if let customPlacement {
            let requested = customPlacement.resolve(
                OverlayPlacementContext(
                    anchor: OverlayFrame(
                        x: anchorX, y: anchorY, width: anchorW, height: anchorH
                    ),
                    viewport: OverlayFrame(
                        x: 0, y: 0, width: viewportW, height: viewportH
                    ),
                    idealSize: (size.w, size.h)
                )
            )
            let ox = max(0, min(requested.x, max(0, viewportW - 1)))
            let oy = max(0, min(requested.y, max(0, viewportH - 1)))
            let width = max(1, min(requested.width, viewportW - ox))
            let height = max(1, min(requested.height, viewportH - oy))
            origin = (ox, oy)
            size = (width, height)
            // Available dimensions do not force an auto-sized Yoga root to
            // fill them. The placement callback returned a frame, not merely
            // a constraint, so make its dimensions explicit.
            YGNodeStyleSetWidth(y, width)
            YGNodeStyleSetHeight(y, height)
            YGNodeCalculateLayout(y, width, height, YGDirectionLTR)
            // Detached overlays bypass LayoutHost's post-Yoga pass. Settle
            // their lazy rows only after placement has given them a viewport.
            let grids = LazyGrid.nodes(in: root)
            func settleRows() {
                for _ in 0..<3 {
                    let changed = grids.map { $0.settleWindow() }
                    guard changed.contains(true) else { break }
                    YGNodeCalculateLayout(y, width, height, YGDirectionLTR)
                }
            }
            settleRows()
            let repositioned = grids.map { $0.scrollNode?.applyPendingPosition() == true }
            if repositioned.contains(true) { settleRows() }
            ScrollReveal.resolveDetached(root)
            return
        }

        // Room on each side of the anchor. The popup gets one of these, not
        // the whole viewport: a panel that is taller than the space it lands
        // in used to be clamped by *position* alone, which slid it back over
        // the thing it dropped from — a menu covering its own menu bar — and
        // still left its content overflowing past the bottom edge.
        let spaceBelow = max(0, viewportH - (anchorY + anchorH))
        let spaceAbove = max(0, anchorY)

        // The requested side when the panel fits there, the other side when
        // it only fits there, and the roomier of the two when it fits in
        // neither — which is the case a long menu is always in.
        let fitsBelow = size.h <= spaceBelow
        let fitsAbove = size.h <= spaceAbove
        let preferBelow: Bool
        switch alignment {
        case .below:
            preferBelow = fitsBelow || (!fitsAbove && spaceBelow >= spaceAbove)
        case .above:
            preferBelow = !fitsAbove && (fitsBelow || spaceBelow > spaceAbove)
        }
        let room = preferBelow ? spaceBelow : spaceAbove

        // Neither side fits: take the taller one and cut the panel down to
        // it. Content that scrolls (a long menu) turns this into a reachable
        // list; content that does not is clipped where it would have spilled
        // off the window anyway.
        if size.h > room, room > 0 {
            YGNodeStyleSetMaxHeight(y, room)
            YGNodeCalculateLayout(y, .nan, .nan, YGDirectionLTR)
            size = (YGNodeLayoutGetWidth(y), YGNodeLayoutGetHeight(y))
        }

        var oy = preferBelow ? anchorY + anchorH : anchorY - size.h
        oy = max(0, min(oy, max(0, viewportH - size.h)))

        // Left-aligned with the anchor, pulled back in at the right edge.
        let ox = max(0, min(anchorX, max(0, viewportW - size.w)))
        origin = (ox, oy)
        ScrollReveal.resolveDetached(root)
    }
}

/// A presenter: one box wrapping the content, plus the detached subtree.
///
/// Always wraps, unlike `ModifiedView`, which styles the content's own node
/// where it can. Overlays are rare — a handful per app — so a box each costs
/// nothing measurable, and it buys unambiguous reconcile identity.
final class OverlayBoxNode: StyleBoxNode {
    let attachment = OverlayAttachment()
    var menuBarTitleAction: (() -> (() -> Void)?)?
}

/// `content.overlay(isPresented:) { ... }`
public struct OverlayView<Content: View, OverlayContent: View>: PrimitiveView {
    /// The presenting view, laid out normally.
    public var content: Content
    /// The popup's content.
    public var overlayContent: OverlayContent
    /// Whether the popup is shown. Set to `false` when it is dismissed by a click
    /// outside or Escape.
    public var isPresented: Binding<Bool>
    /// Where the popup sits relative to the presenter, when `placement` is `nil`.
    public var alignment: OverlayAlignment
    /// Custom placement that replaces `alignment`, or `nil`.
    public var placement: OverlayPlacement?
    /// Panel styling for the floating surface itself.
    public var style: OverlayStyle
    var menuBarTitleAction: (() -> (() -> Void)?)? = nil

    /// Creates a popup overlay. Usually spelled `.overlay(isPresented:alignment:style:content:)`.
    public init(
        content: Content,
        isPresented: Binding<Bool>,
        alignment: OverlayAlignment,
        placement: OverlayPlacement? = nil,
        style: OverlayStyle,
        overlayContent: OverlayContent
    ) {
        self.content = content
        self.overlayContent = overlayContent
        self.isPresented = isPresented
        self.alignment = alignment
        self.placement = placement
        self.style = style
    }

    public var dumpDetail: String { "overlay \(alignment)" }

    public func structureLines(indent: Int = 0) -> [String] {
        Dump.structureLines(
            indent: indent, label: "Overlay \(alignment)",
            childLines: [
                content.structureLines(indent: indent + 1),
                overlayContent.structureLines(indent: indent + 1),
            ]
        )
    }

    public func mountPrimitive() -> any AnyViewNode {
        let node = OverlayBoxNode(content: ViewGraph.mount(content))
        let root = StyleBoxNode(content: ViewGraph.mount(overlayContent))
        node.attachment.root = root
        configure(node, root: root)
        return node
    }

    public func reconcilePrimitive(_ node: any AnyViewNode) -> any AnyViewNode {
        guard let box = node as? OverlayBoxNode else { return mountPrimitive() }
        box.updateContent(ViewGraph.reconcile(box.contentNode, with: content))

        // The subtree is kept mounted whether or not it is showing. Mounting it
        // lazily would make the first present a structural change, and a
        // structural change needs a body pass — which is exactly what reading
        // the binding live is designed to avoid.
        //
        // But a hidden one is not reconciled: its newest content is kept and
        // applied when `presented` next answers yes. Reconciling every closed
        // menu of a menu bar on every body pass was most of the view-graph
        // work of a keystroke in LavaEditor — the body runs per keystroke, and
        // every row of every menu was compared each time to be shown never.
        let att = box.attachment
        if let existing = att.root {
            configure(box, root: existing)
            let content = overlayContent
            // A deferred reconcile runs when the overlay is next asked whether
            // it is presented — during layout or emit, where the stack is
            // empty — so it replays the `.font()` / `.theme()` in force now.
            // Without it, a combo box under `.font(small)` opened with rows
            // rebuilt in the default font, and shrank on the next body pass.
            let environment = Environment.stackSnapshot
            let reconcile = {
                Environment.withRestoredStack(environment) {
                    existing.updateContent(ViewGraph.reconcile(existing.contentNode, with: content))
                }
            }
            if att.isPresented() {
                att.pendingContent = nil
                reconcile()
            } else {
                att.pendingContent = reconcile
            }
        } else {
            let root = StyleBoxNode(content: ViewGraph.mount(overlayContent))
            att.root = root
            configure(box, root: root)
        }
        return box
    }

    private func configure(_ box: OverlayBoxNode, root: StyleBoxNode) {
        let att = box.attachment
        att.alignment = alignment
        att.customPlacement = placement
        let binding = isPresented
        att.isPresented = { binding.wrappedValue }
        att.dismiss = {
            guard binding.wrappedValue else { return }
            binding.wrappedValue = false
        }

        att.scrim = style.scrim
        att.modal = style.modal
        att.dismissesOnOutsidePress = style.dismissesOnOutsidePress
        box.menuBarTitleAction = menuBarTitleAction
        att.onKey = style.onKey
        att.onUnfocusedText = style.onUnfocusedText
        att.border = style.plateBorder
        att.cornerRadius = style.cornerRadius
        root.fillColor = style.background
        root.cornerRadius = style.cornerRadius
        root.backdropBlurRadius = style.backdropBlurRadius
        root.padding = .all(style.padding)
        // A floating panel sizes to its content; growing would be meaningless
        // with no parent to grow inside, and `inheritFlex` copies it from the
        // content, so it has to be cleared after every update.
        root.flexGrow = 0
        root.flexShrink = 0
        root.width = .auto
        root.height = .auto
        root.minWidth = style.minWidth
        root.applyStyle()
    }
}

/// Compositor frost behind a popup. LavaUI cannot see the desktop, so a
/// client fills this in; a windowed app leaves it nil and `.backdropBlur`
/// samples this window's own framebuffer instead.
///
/// A panel dropdown is the case this exists for. In-window `backdropBlur`
/// captures *this* surface, and a panel's surface is empty below the strip
/// — frosting it would smear nothing. The compositor can see the wallpaper
/// and the windows under that rect, and this is how a popup asks it to.
public enum BackdropBridge {
    /// One rectangle to frost, in this surface's layout pixels.
    /// `cornerRadius` rounds the plate to match the popup sitting on it.
    public struct FrostRect: Sendable, Equatable {
        /// Left edge, in the surface's layout pixels.
        public var x: Float
        /// Top edge, in the surface's layout pixels.
        public var y: Float
        /// Width, in pixels.
        public var w: Float
        /// Height, in pixels.
        public var h: Float
        /// Corner radius of the frosted plate, matching the popup on it.
        public var cornerRadius: Float
        /// How far this plate's rim bends, in pixels: a view's
        /// `.glassEffect(refraction:)`, or 0 for plain frost. Negative takes
        /// the surface's own (`LavaClient.setBackdropRefraction`).
        public var refraction: Float
        /// The grain of frosted glass on this plate, 0…1 — a view's
        /// `.glassEffect(frost:)`.
        public var frost: Float
        /// How much larger the desktop under this plate is drawn — a view's
        /// `.glassEffect(magnification:)`. 1 is none.
        public var magnification: Float
        /// CSS `saturate()` on this plate's frost; 1 is unchanged.
        public var saturation: Float

        /// Creates a rectangle to frost.
        public init(
            x: Float, y: Float, w: Float, h: Float, cornerRadius: Float,
            refraction: Float = -1, frost: Float = 0, magnification: Float = 1,
            saturation: Float = 1
        ) {
            self.x = x
            self.y = y
            self.w = w
            self.h = h
            self.cornerRadius = cornerRadius
            self.refraction = refraction
            self.frost = frost
            self.magnification = magnification
            self.saturation = saturation
        }
    }

    /// Frost every rect in the list. An empty list, or `radius` 0, clears.
    ///
    /// A list because a menu with a fly-out submenu beside it is two
    /// rectangles with desktop showing between them: one plate cannot be
    /// both, and their union would frost the gap.
    nonisolated(unsafe) public static var frostOverlays:
        (@Sendable (_ radius: Float, _ rects: [FrostRect]) -> Void)?

    /// The backdrop a view covering the whole window asks for: its
    /// `.backdropBlur` radius (0 if it states none) and its `.glassEffect`.
    public struct WindowPlate: Sendable, Equatable {
        public var radius: Float
        public var glass: GlassEffect?
        /// CSS `saturate()` on the frost; 1 is unchanged.
        public var saturation: Float

        public init(radius: Float, glass: GlassEffect?, saturation: Float = 1) {
            self.radius = radius
            self.glass = glass
            self.saturation = saturation
        }
    }

    /// The window being drawn's own plate, once a frame: what a view covering
    /// the whole window asked for, or nil when none does. A popup's backdrop
    /// is entirely this — `.backdropBlur(radius:)` and `.glassEffect` on its
    /// root.
    ///
    /// Not a rectangle in `frostOverlays`: a region replaces the surface's
    /// plate, and the plate is the one thing the compositor cuts to the
    /// window's own corner.
    nonisolated(unsafe) public static var surfaceBackdrop:
        (@Sendable (_ plate: WindowPlate?) -> Void)?
}

/// Styling for the floating surface an overlay draws on.
public struct OverlayStyle {
    /// Optional full-viewport tint behind the panel, for modal separation.
    public var scrim: Color?
    /// Fill of the panel.
    public var background: Color
    /// nil draws no outline.
    public var border: Color?
    /// Corner radius of the panel, in points.
    public var cornerRadius: Float
    /// Space between the panel's edge and the content, in points.
    public var padding: Float
    /// Narrowest the panel is drawn, in points.
    public var minWidth: Float
    /// Blur applied to everything behind the complete resolved popup frame.
    public var backdropBlurRadius: Float?
    /// A dialog rather than a menu: while it is up nothing outside it takes
    /// the pointer — no click, hover, wheel, drag or drop reaches the window
    /// behind, and a click there neither dismisses it nor does anything else.
    /// Non-modal popups close and consume outside presses. An open menu bar
    /// can also switch titles on that press. Keyboard handling is separate.
    public var modal: Bool
    /// Whether a non-modal overlay dismisses and consumes a press outside it.
    public var dismissesOnOutsidePress = true
    /// Keys while the overlay is up, before anything behind it: true means
    /// handled. What makes a modal a keyboard scope as well as a pointer one.
    public var onKey: ((KeyEvent) -> Bool)?
    /// Typing that no field inside the overlay took — how a picker's search
    /// field gets the first letter typed before it has focus.
    public var onUnfocusedText: ((Character) -> Void)?

    /// Creates a style. Colours and radius left `nil` come from the current theme.
    public init(
        background: Color? = nil,
        border: Color? = nil,
        cornerRadius: Float? = nil,
        padding: Float = 4,
        minWidth: Float = 0,
        backdropBlurRadius: Float? = nil,
        scrim: Color? = nil,
        modal: Bool = false
    ) {
        self.scrim = scrim
        self.modal = modal
        let theme = Environment.current.theme
        self.background = background ?? theme.panel
        self.border = border ?? theme.border
        self.cornerRadius = cornerRadius ?? theme.cornerRadius
        self.padding = padding
        self.minWidth = minWidth
        self.backdropBlurRadius = backdropBlurRadius
    }

    /// The current rounded "border" is a filled plate one pixel larger than
    /// the panel, not a stroked SDF. It may only sit behind an opaque fill:
    /// through a translucent fill its opaque middle covers the backdrop and
    /// makes the requested alpha look ignored. Glass already omitted the
    /// plate for the same reason; plain translucent panels must as well.
    var plateBorder: Color? {
        background.a >= 1 && backdropBlurRadius == nil ? border : nil
    }
}

extension View {
    /// Presents `content` above everything, anchored to this view.
    public func overlay<OverlayContent: View>(
        isPresented: Binding<Bool>,
        alignment: OverlayAlignment = .below,
        style: OverlayStyle = OverlayStyle(),
        @ViewBuilder content: () -> OverlayContent
    ) -> OverlayView<Self, OverlayContent> {
        OverlayView(
            content: self,
            isPresented: isPresented,
            alignment: alignment,
            placement: nil,
            style: style,
            overlayContent: content()
        )
    }

    /// Presents `content` above everything using a caller-defined frame.
    public func overlay<OverlayContent: View>(
        isPresented: Binding<Bool>,
        placement: OverlayPlacement,
        style: OverlayStyle = OverlayStyle(),
        @ViewBuilder content: () -> OverlayContent
    ) -> OverlayView<Self, OverlayContent> {
        OverlayView(
            content: self,
            isPresented: isPresented,
            alignment: .below,
            placement: placement,
            style: style,
            overlayContent: content()
        )
    }
}

// MARK: - Finding what is presented

enum OverlayScan {
    /// Presented attachments in tree order, so the last is topmost.
    static func presented(in node: any AnyViewNode) -> [OverlayAttachment] {
        var out: [OverlayAttachment] = []
        collect(node, into: &out)
        return out
    }

    private static func collect(
        _ node: any AnyViewNode, into out: inout [OverlayAttachment]
    ) {
        if let box = node as? OverlayBoxNode, box.attachment.presented {
            out.append(box.attachment)
            // Across, not down: an overlay's subtree hangs off its attachment
            // rather than off `childNodes`, so an overlay presented from
            // inside one — a submenu flying out of a menu — is invisible to a
            // walk that only follows children. It lands after its presenter,
            // which is what every caller here means by "topmost last".
            if let inner = box.attachment.root {
                collect(inner, into: &out)
            }
        }
        for child in node.childNodes {
            collect(child, into: &out)
        }
    }
}
