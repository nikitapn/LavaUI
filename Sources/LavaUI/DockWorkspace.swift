import LavaPaneCore

/// A central view with movable tool panels along its edges. Drag a panel's
/// title to a viewport edge to dock it, or to another panel to share tabs.
/// Drag the divider toward or away from the viewport to size a dock.
public struct DockWorkspace<Panel: Hashable, Content: View, PanelContent: View>: View {
    @State private var localLayout: DockLayout<Panel>
    @State private var pointer = DockPointer<Panel>()
    private let layoutBinding: Binding<DockLayout<Panel>>?
    private let hidesPanels: Bool
    private let title: (Panel) -> String
    private let content: Content
    private let panel: (Panel) -> PanelContent

    private var layout: DockLayout<Panel> {
        get { layoutBinding?.wrappedValue ?? localLayout }
        nonmutating set {
            if let layoutBinding { layoutBinding.wrappedValue = newValue }
            else { localLayout = newValue }
        }
    }

    public init(
        panels: [PaneSide: [Panel]],
        hidesPanels: Bool = false,
        title: @escaping (Panel) -> String,
        @ViewBuilder content: () -> Content,
        @ViewBuilder panel: @escaping (Panel) -> PanelContent
    ) {
        self.init(localLayout: DockLayout(panels), layoutBinding: nil, hidesPanels: hidesPanels,
                  title: title, content: content(), panel: panel)
    }

    /// Uses app-owned layout state so the app can restore and save it.
    public init(
        layout: Binding<DockLayout<Panel>>,
        hidesPanels: Bool = false,
        title: @escaping (Panel) -> String,
        @ViewBuilder content: () -> Content,
        @ViewBuilder panel: @escaping (Panel) -> PanelContent
    ) {
        self.init(localLayout: DockLayout([:]), layoutBinding: layout, hidesPanels: hidesPanels,
                  title: title, content: content(), panel: panel)
    }

    private init(
        localLayout: DockLayout<Panel>, layoutBinding: Binding<DockLayout<Panel>>?,
        hidesPanels: Bool, title: @escaping (Panel) -> String,
        content: Content, panel: @escaping (Panel) -> PanelContent
    ) {
        _localLayout = State(wrappedValue: localLayout)
        self.layoutBinding = layoutBinding
        self.hidesPanels = hidesPanels
        self.title = title
        self.content = content
        self.panel = panel
    }

    public var body: some View {
        VStack(flexGrow: 1, spacing: 0) {
            dock(.top)
            HStack(flexGrow: 1, spacing: 0) {
                dock(.left)
                VStack(flexGrow: 1, spacing: 0) { content }
                    .frame(minWidth: 0, minHeight: 0)
                    .flexShrink(1)
                dock(.right)
            }
            .frame(minHeight: 0)
            .flexShrink(1)
            dock(.bottom)
        }
        .onFrame { pointer.bounds = PaneRect(x: $0.x, y: $0.y, w: $0.w, h: $0.h) }
        .overlayLayer {
            Canvas(label: "dock-preview", width: .pct(100), height: .pct(100)) { list, frame in
                guard !hidesPanels, let drag = pointer.drag else { return }
                if let preview = drag.preview { paintPaneDropPreview(list, in: preview, accent: Theme.current.accent) }
                paintTitle(title(drag.panel), list: list, frame: frame, x: drag.x, y: drag.y)
            }
        }
    }

    @ViewBuilder
    private func dock(_ side: PaneSide) -> some View {
        if let group = layout.groups[side] {
            DockSlot(
                side: side,
                share: layout.share(on: side),
                hidden: hidesPanels,
                span: {
                    guard let bounds = pointer.bounds else { return 0 }
                    return side.axis == .horizontal ? bounds.w : bounds.h
                },
                clamp: { layout.clampedShare($0, on: side) },
                commit: { layout.resize(side, to: $0) }
            ) {
                dockContents(group, side: side)
            }
        }
    }

    private func dockContents(_ group: DockLayout<Panel>.Group, side: PaneSide) -> some View {
        VStack(flexGrow: 1, spacing: 0) {
            HStack(height: .pt(34), spacing: 2) {
                ForEach(group.panels, id: \.self) { id in
                    let name = title(id)
                    Text(name, color: id == group.selected ? Theme.current.textPrimary : Theme.current.textSecondary,
                         lineLimit: 1, onClick: { layout.select(id, in: side) })
                        .padding(.horizontal, 10)
                        .frame(height: .pt(30))
                        .hoverBackground(Theme.current.hover)
                        .background(group.panels.count > 1 && id == group.selected
                                    ? Theme.current.selectionFill : .clear)
                        .cornerRadius(4)
                        .cursor(.pointer)
                        .tooltip("Drag to dock \(name)")
                        .onDragGesture { drag(id, from: side, $0) }
                        .agentId("dock-title-\(name)")
                }
                Spacer()
            }
            .padding(.horizontal, 4)
            .background(Theme.current.background)
            .onDragGesture { drag(group.selected, from: side, $0) }

            ForEach(group.panels, id: \.self) { id in
                VStack(flexGrow: 1, spacing: 0) { panel(id) }
                    .frame(minWidth: 0, minHeight: 0)
                    .flexShrink(1)
                    .hidden(id != group.selected)
            }
        }
        .frame(minWidth: 0, minHeight: 0)
        .flexShrink(1)
    }

    private func drag(_ id: Panel, from source: PaneSide, _ value: DragGestureValue) {
        guard let bounds = pointer.bounds else { return }
        let destination = layout.target(atX: value.x, y: value.y, in: bounds)
        if value.phase == .ended {
            pointer.drag = nil
            if let destination, destination != source { layout.dock(id, on: destination) }
        } else {
            var preview: PaneRect?
            if let destination, destination != source {
                var result = layout
                result.dock(id, on: destination)
                preview = result.frame(of: destination, in: bounds)
            }
            pointer.drag = (id, value.x, value.y, preview)
        }
        ViewInvalidation.markNeedsRedraw()
    }

    private func paintTitle(_ name: String, list: DrawList, frame: CanvasFrame, x: Float, y: Float) {
        guard let font = FontStore.default else { return }
        let theme = Theme.current
        let w = font.measure(name).width + 20
        let h = font.lineHeight + 12
        let left = max(frame.x, min(x + 12, frame.x + frame.w - w))
        let top = max(frame.y, min(y + 12, frame.y + frame.h - h))
        list.roundedRect(x: left, y: top, w: w, h: h, color: theme.panel, radius: 5)
        list.strokedRect(x: left, y: top, w: w, h: h, color: theme.accent, radius: 5, width: 1)
        list.text(name, x: left + 10, y: top + 6, w: w - 20, h: font.lineHeight,
                  color: theme.textPrimary, font: font)
    }
}

private struct DockSlot<Content: View>: View {
    let side: PaneSide
    let share: Float
    let hidden: Bool
    let span: () -> Float
    let clamp: (Float) -> Float
    let commit: (Float) -> Void
    @ViewBuilder let content: () -> Content
    @State private var resize = DockResize()

    var body: some View {
        let size = Dimension.pct((resize.drag?.share ?? share) * 100)
        let dock = VStack(spacing: 0) { slot }
            .frame(width: side.axis == .horizontal ? size : nil,
                   height: side.axis == .vertical ? size : nil, minWidth: 0, minHeight: 0)
            .flexShrink(0)
            .background(Theme.current.panel)
            .clipped()
            .hidden(hidden)
        return BoxRegistrationView(label: "DockSlot", register: { resize.box = $0 }, content: dock)
    }

    @ViewBuilder private var slot: some View {
        if side.axis == .horizontal {
            HStack(flexGrow: 1, spacing: 0) { parts }
        } else {
            VStack(flexGrow: 1, spacing: 0) { parts }
        }
    }

    @ViewBuilder private var parts: some View {
        if !side.leads { divider }
        content()
        if side.leads { divider }
    }

    private var divider: some View {
        let horizontal = side.axis == .horizontal
        let style = SplitStyle(thickness: 7)
        return Canvas(label: "Dock divider", width: horizontal ? .pt(style.thickness) : .auto,
                      height: horizontal ? .auto : .pt(style.thickness)) { list, frame in
            if resize.drag != nil {
                list.rect(x: frame.x, y: frame.y, w: frame.w, h: frame.h, color: style.active)
            }
            let line = style.lineThickness
            let x = horizontal ? frame.x + (frame.w - line) / 2 : frame.x
            let y = horizontal ? frame.y : frame.y + (frame.h - line) / 2
            list.rect(x: x, y: y, w: horizontal ? line : frame.w,
                      h: horizontal ? frame.h : line, color: style.color)
        }
        .background(style.background)
        .hoverBackground(style.hover)
        .flexShrink(0)
        .cursor(horizontal ? .resizeLeftRight : .resizeUpDown)
        .onDragGesture(minimumDistance: 0, perform: resizeDivider)
        .agentId("dock-resize-\(side)")
    }

    private func resizeDivider(_ value: DragGestureValue) {
        if value.phase == .began { resize.drag = (share, share) }
        guard let drag = resize.drag else { return }
        let extent = span()
        let delta = side.axis == .horizontal ? value.translationX : value.translationY
        let next = extent > 0 ? clamp(drag.start + (side.leads ? delta : -delta) / extent) : drag.share
        if value.phase == .ended {
            resize.drag = nil
            commit(next)
        } else {
            resize.drag?.share = next
        }
        // As with split views, move the Yoga box during the gesture and
        // commit state on release so dragging does not rebuild panel bodies.
        if next != drag.share, let box = resize.box {
            if side.axis == .horizontal {
                box.width = .pct(next * 100)
            } else {
                box.height = .pct(next * 100)
            }
            box.applyStyle()
            ViewInvalidation.markNeedsLayout()
        }
    }
}

private final class DockResize {
    weak var box: YogaBoxNode?
    var drag: (start: Float, share: Float)?
}

private final class DockPointer<Panel> {
    // Layout and pointer callbacks only update paint, so a drag leaves both
    // panels and the viewport mounted until the pointer is released.
    var bounds: PaneRect?
    var drag: (panel: Panel, x: Float, y: Float, preview: PaneRect?)?
}

/// Paint the destination of a panel or tab drag above the contents underneath.
public func paintPaneDropPreview(_ list: DrawList, in area: PaneRect, accent: Color) {
    let inset: Float = 4
    let x = area.x + inset, y = area.y + inset
    let w = max(0, area.w - inset * 2), h = max(0, area.h - inset * 2)
    list.roundedRect(x: x, y: y, w: w, h: h, color: accent.opacity(0.16), radius: 8)
    list.strokedRect(x: x, y: y, w: w, h: h, color: accent.opacity(0.7), radius: 8, width: 2)
}
