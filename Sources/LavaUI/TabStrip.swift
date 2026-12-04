#if os(WASI)
import WASILibc
#else
import Foundation
#endif


/// Geometry shared by the tab row, its viewport and the surrounding chrome.
public struct TabStripStyle {
    public var height: Float
    public var tabHeight: Float
    public var spacing: Float
    public var tabInsets: EdgeInsets
    public var dragAreaMinWidth: Float
    public var clipOutsetBottom: Float

    public init(
        height: Float = 36, tabHeight: Float = 30, spacing: Float = 4,
        tabInsets: EdgeInsets = EdgeInsets(top: 0, leading: 8, bottom: 0, trailing: 0),
        dragAreaMinWidth: Float = 48, clipOutsetBottom: Float = 0
    ) {
        self.height = height
        self.tabHeight = tabHeight
        self.spacing = spacing
        self.tabInsets = tabInsets
        self.dragAreaMinWidth = dragAreaMinWidth
        self.clipOutsetBottom = clipOutsetBottom
    }
}

/// A scrolling row of tabs with an adjacent new-tab button and a window-drag
/// area. Supply the tab views and any app-specific drag or drop handlers.
public struct TabStrip<Content: View>: View {
    public static var height: Float { 36 }
    public static var tabHeight: Float { 30 }
    private let content: Content
    private let style: TabStripStyle
    private let showsBaseline: Bool
    private let drawsBackground: Bool
    private let position: ScrollPosition?
    private let onViewport: (CanvasFrame) -> Void
    private let leading: AnyView?
    private let newButton: AnyView

    public init(
        showsBaseline: Bool = true, position: ScrollPosition? = nil,
        newButtonID: String = "new-tab",
        onViewport: @escaping (CanvasFrame) -> Void = { _ in },
        onNew: @escaping () -> Void,
        @ViewBuilder content: () -> Content
    ) {
        self.init(
            style: .init(height: Self.height, tabHeight: Self.height),
            showsBaseline: showsBaseline, drawsBackground: true,
            position: position, onViewport: onViewport, leading: { EmptyView() },
            newButton: { StandardNewTabButton(id: newButtonID, action: onNew) },
            content: content
        )
    }

    public init<Leading: View, NewButton: View>(
        style: TabStripStyle, showsBaseline: Bool = false, drawsBackground: Bool = false,
        position: ScrollPosition? = nil,
        onViewport: @escaping (CanvasFrame) -> Void = { _ in },
        @ViewBuilder leading: () -> Leading,
        @ViewBuilder newButton: () -> NewButton,
        @ViewBuilder content: () -> Content
    ) {
        self.style = style
        self.showsBaseline = showsBaseline
        self.drawsBackground = drawsBackground
        self.position = position
        self.onViewport = onViewport
        self.leading = Leading.self == EmptyView.self ? nil : AnyView(leading())
        self.newButton = AnyView(newButton().flexShrink(0))
        self.content = content()
    }

    public var body: some View {
        HStack(height: .pt(style.height), padding: 0, alignment: .end, spacing: style.spacing) {
            if let leading { leading }
            ScrollView(.horizontal, showsIndicator: false, position: position,
                       clipOutsetBottom: style.clipOutsetBottom) {
                HStack(height: .pt(style.tabHeight), padding: 0, alignment: .end, spacing: style.spacing) {
                    content
                }
                .padding(style.tabInsets)
            }
            .flexGrow(0)
            .flexShrink(1)
            .onFrame(perform: onViewport)
            newButton
            Spacer()
                .frame(height: .pt(style.height), minWidth: style.dragAreaMinWidth)
                .windowDrag()
        }
        .underlay {
            if drawsBackground || showsBaseline {
                let theme = Theme.current
                Canvas(label: "tab-strip", width: .pct(100), height: .pct(100)) { list, frame in
                    if drawsBackground {
                        list.rect(x: frame.x, y: frame.y, w: frame.w, h: frame.h, color: theme.background)
                    }
                    if showsBaseline {
                        list.rect(x: frame.x, y: frame.y + frame.h - 1,
                                  w: frame.w, h: 1, color: theme.border)
                    }
                }
            }
        }
    }
}

private struct StandardNewTabButton: View {
    let id: String
    let action: () -> Void

    var body: some View {
        let theme = Theme.current
        return HStack(padding: 6, alignment: .center, onClick: action) {
            Mark(.plus, size: 10, color: theme.textSecondary)
        }
        .hoverBackground(theme.hover)
        .cornerRadius(11)
        .cursor(.pointer)
        .tooltip("New Tab")
        .agentId(id)
        .frame(height: .pt(30), alignment: .center)
    }
}

/// A tab whose title, dirty indicator and close target share one layout.
/// The close target is separate from the title and remains visible for long names.
public struct TabStripItem: View {
    /// Optional chrome for a tab used outside the standard strip.
    public struct Style {
        let height: Float
        let scale: Float
        let radius: Float
        let font: UIFont?
        let text: Color
        let modified: Color
        let closeHover: Color

        public init(
            height: Float, radius: Float, scale: Float = 1, font: UIFont?, text: Color,
            modified: Color, closeHover: Color
        ) {
            self.height = height
            self.scale = scale
            self.radius = radius
            self.font = font
            self.text = text
            self.modified = modified
            self.closeHover = closeHover
        }
    }

    private let title: String
    private let selected: Bool
    private let emphasized: Bool
    private let modified: Bool
    private let outlined: Bool
    private let fill: Color?
    private let style: Style?
    private let closeID: String
    private let onSelect: () -> Void
    private let onClose: () -> Void
    private let leading: ((DrawList, CanvasFrame) -> Void)?
    private let onUnpin: (() -> Void)?

    public init(
        _ title: String, selected: Bool, emphasized: Bool = true,
        modified: Bool = false, outlined: Bool = true, fill: Color? = nil,
        style: Style? = nil, closeID: String = "close-tab",
        leading: ((DrawList, CanvasFrame) -> Void)? = nil,
        onUnpin: (() -> Void)? = nil,
        onSelect: @escaping () -> Void, onClose: @escaping () -> Void
    ) {
        self.leading = leading
        self.title = title
        self.selected = selected
        self.emphasized = emphasized
        self.modified = modified
        self.outlined = outlined
        self.fill = fill
        self.style = style
        self.closeID = closeID
        self.onUnpin = onUnpin
        self.onSelect = onSelect
        self.onClose = onClose
    }

    public var body: some View {
        let theme = Theme.current
        let pinned = onUnpin != nil
        let font = style?.font ?? Environment.current.font ?? FontStore.default
        let text = style?.text ?? (selected && emphasized ? theme.textPrimary : theme.textSecondary)
        let scale = style?.scale ?? 1
        let insets = style == nil
            ? EdgeInsets(top: 5, leading: 10, bottom: 5, trailing: 4)
            : EdgeInsets(top: 0, leading: 16 * scale, bottom: 0, trailing: 10 * scale)
        return HStack(padding: 0, alignment: .center, spacing: style == nil ? 6 : 8 * scale, onPointer: { _, button in
            if button == PointerButton.middle { onClose() }
            else if button == PointerButton.left { onSelect() }
        }) {
            if modified || style != nil {
                let size: Float = style == nil ? 6 : 7 * scale
                Canvas(label: "modified", width: .pt(size), height: .pt(size)) { list, frame in
                    if modified {
                        list.roundedRect(x: frame.x, y: frame.y, w: size, h: size,
                                         color: style?.modified ?? theme.accent, radius: size / 2)
                    }
                }
            }
            // A 16-point square before the title — a file-type icon, say. The
            // app paints it; the strip does not know what a file is.
            if let leading {
                Canvas(label: "tab-icon", width: .pt(16 * scale), height: .pt(16 * scale), paint: leading)
            }
            Text(title, color: text, font: font, lineLimit: 1)
                .frame(width: .pt(min(200 * scale, max(style == nil ? 60 : 0, font?.measure(title).width ?? 120))))
                .clipped()
            TabCloseButton(color: style?.text ?? theme.textDim, size: style == nil ? 8 : 9 * scale, padding: 6 * scale,
                           isPinned: pinned, action: onUnpin ?? onClose, onMiddleClick: onClose)
            .hoverBackground(style?.closeHover ?? theme.hover)
            .cornerRadius(style == nil ? 4 : 11)
            .cursor(.pointer)
            .tooltip(pinned ? "Unpin" : "Close Tab")
            .agentId(closeID)
        }
        .padding(insets)
        .frame(height: .pt(style?.height ?? 30))
        .underlay {
            Canvas(label: "tab-shape", width: .pct(100), height: .pct(100)) { list, frame in
                guard selected else { return }
                TabOutline.paint(list, frame: frame, fill: fill ?? theme.panel,
                                 line: outlined ? theme.border : .clear, radius: style?.radius ?? 7)
            }
        }
        .hoverBackground(selected ? .clear : theme.hover)
        .cornerRadius(6)
        .cursor(.pointer)
        .flexShrink(0)
        .scrollIntoView(when: selected)
        .tooltip(title)
    }
}

private enum TabOutline {
    static func paint(_ list: DrawList, frame: CanvasFrame, fill: Color, line: Color, radius: Float) {
        let r = min(radius, frame.w * 0.5, frame.h)
        // Rounded on top only: the plate runs a radius past the bottom and the
        // clip cuts its lower corners off square, flush with the toolbar.
        list.pushClip(x: frame.x, y: frame.y, w: frame.w, h: frame.h)
        list.roundedRect(
            x: frame.x, y: frame.y, w: frame.w, h: frame.h + r, color: fill, radius: r
        )
        list.popClip()
        if line.a > 0 { list.polyline(points(frame: frame, radius: r), color: line) }
    }

    /// Up the left side, round the top, down the right side, ending on the
    /// strip's bottom edge where its rule takes over. Half-pixel centres, so a
    /// one-pixel line lands on one row of pixels rather than across two.
    static func points(frame: CanvasFrame, radius r: Float) -> [(x: Float, y: Float)] {
        let left = frame.x + 0.5
        let right = frame.x + frame.w - 0.5
        let top = frame.y + 0.5
        let bottom = frame.y + frame.h
        var out: [(x: Float, y: Float)] = [(left, bottom)]
        arc(into: &out, cx: left + r, cy: top + r, r: r, from: .pi, to: .pi * 1.5)
        arc(into: &out, cx: right - r, cy: top + r, r: r, from: .pi * 1.5, to: .pi * 2)
        out.append((right, bottom))
        return out
    }

    private static func arc(
        into out: inout [(x: Float, y: Float)],
        cx: Float, cy: Float, r: Float, from start: Float, to end: Float
    ) {
        let steps = 6
        for step in 0...steps {
            let t = start + (end - start) * Float(step) / Float(steps)
            out.append((cx + r * cos(t), cy + r * sin(t)))
        }
    }
}


/// Keep the drawn mark, but use the same captured-release contract as Button.
private struct TabCloseButton: PrimitiveView {
    let color: Color
    let size: Float
    let padding: Float
    let isPinned: Bool
    let action: () -> Void
    let onMiddleClick: () -> Void
    var dumpDetail: String { isPinned ? "Unpin" : "Close Tab" }
    private var content: some PrimitiveView {
        HStack(padding: padding, alignment: .center) {
            if isPinned {
                Canvas(label: "Pin", width: .pt(size), height: .pt(size)) { list, frame in
                    let x = frame.x + frame.w / 2
                    let y = frame.y
                    let h = frame.h
                    list.polyline([
                        (x - 2.5, y + 1), (x + 2.5, y + 1),
                        (x + 2, y + h * 0.48), (x + 3.5, y + h * 0.62),
                        (x - 3.5, y + h * 0.62), (x - 2, y + h * 0.48), (x - 2.5, y + 1)
                    ], color: color)
                    list.line(x1: x, y1: y + h * 0.62, x2: x, y2: y + h - 0.5,
                              color: color, width: 1.2)
                }
            } else {
                Mark(.cross, size: size, color: color)
            }
        }
    }
    func mountPrimitive() -> any AnyViewNode {
        let node = content.mountPrimitive()
        configure(node)
        return node
    }
    func reconcilePrimitive(_ node: any AnyViewNode) -> any AnyViewNode {
        let node = content.reconcilePrimitive(node)
        configure(node)
        return node
    }
    private func configure(_ node: any AnyViewNode) {
        guard let stack = node as? StackNode else { return }
        stack.onPointer = { [weak stack] _, button in
            guard let stack, button == PointerButton.left || button == PointerButton.middle else { return }
            PointerCapture.capture(stack.id, onMove: { _, _ in }, onUp: { [weak stack] in
                guard let stack, HoverState.isHovered(stack.id) else { return }
                if button == PointerButton.middle { onMiddleClick() }
                else { action() }
            })
        }
    }
}
