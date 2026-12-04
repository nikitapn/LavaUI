import CYoga

/// Sections stacked down a column, each a header that always shows over a
/// body that can be collapsed — VS Code's view panes: the Explorer's folder,
/// Outline and Timeline, Source Control's changes and commits.
///
/// The open sections share the height left after the headers, by *weight*,
/// so a resize keeps the proportions and a section opening or closing gives
/// its room to the others rather than to whichever is last. Between two
/// sections is a divider; dragging it moves height between the nearest open
/// section above and the nearest open one below, each stopping at its
/// `minHeight`. A divider with no open section on one side does nothing.
///
/// ```swift
/// SectionStack(weights: $model.sectionWeights) {
///     SectionStack.Section(id: "changes", header: changesHeader) { changeList }
///     SectionStack.Section(id: "commits", header: commitsHeader,
///                          isCollapsed: model.commitsCollapsed) { commitList }
/// }
/// ```
///
/// The header is the app's, toggle included: collapsing is a click, which may
/// run a body. A drag may not — as with `VSplitView`, the divider writes flex
/// factors straight onto the bodies and the binding hears the result once,
/// on release, normalised so the weights average 1. A section with no weight
/// in the binding gets its `initialWeight`, which is how one added later (an
/// extension's) arrives at a sensible size beside those the user has sized.
///
/// Sections are keyed by `id`: one whose id survives a rebuild keeps its
/// nodes, scroll and state, whatever moved around it. A body's content should
/// fill it (`.flexGrow(1)`, or a `ScrollView`), and is clipped to it.
public struct SectionStack: PrimitiveView {
    /// One section. Header and body are erased so that sections of different
    /// types can sit in one array; a section's types should not change while
    /// its id stays the same, or it is remounted (see `AnyView`).
    public struct Section {
        public var id: String
        public var header: AnyView
        public var content: AnyView
        public var isCollapsed: Bool
        /// Shortest the body may be dragged, in points.
        public var minHeight: Float
        /// Its share when the binding has none for it.
        public var initialWeight: Float

        public init<Header: View, Content: View>(
            id: String,
            header: Header,
            isCollapsed: Bool = false,
            minHeight: Float = 44,
            initialWeight: Float = 1,
            @ViewBuilder content: () -> Content
        ) {
            self.id = id
            self.header = AnyView(header)
            self.content = AnyView(content())
            self.isCollapsed = isCollapsed
            self.minHeight = minHeight
            self.initialWeight = initialWeight
        }
    }

    /// Where the app keeps the sizes, by section id. `nil` leaves them on the
    /// node, which lives as long as the view does.
    public var weights: Binding<[String: Float]>?
    public var sections: [Section]
    /// How the dividers look; `thickness` is their grab strip.
    public var style: SplitStyle

    public init(
        weights: Binding<[String: Float]>? = nil,
        style: SplitStyle = SplitStyle(thickness: 5),
        sections: [Section]
    ) {
        self.weights = weights
        self.style = style
        self.sections = sections
    }

    public init(
        weights: Binding<[String: Float]>? = nil,
        style: SplitStyle = SplitStyle(thickness: 5),
        @SectionBuilder sections: () -> [Section]
    ) {
        self.init(weights: weights, style: style, sections: sections())
    }

    public var dumpDetail: String { "[\(sections.map(\.id).joined(separator: ","))]" }

    public func structureLines(indent: Int = 0) -> [String] {
        Dump.structureLines(
            indent: indent, label: "SectionStack \(dumpDetail)",
            childLines: sections.map {
                $0.header.structureLines(indent: indent + 1) + $0.content.structureLines(indent: indent + 1)
            }
        )
    }

    public func mountPrimitive() -> any AnyViewNode {
        let node = SectionStackNode(style: style)
        node.update(sections, weights: weights)
        return node
    }

    public func reconcilePrimitive(_ node: any AnyViewNode) -> any AnyViewNode {
        guard let stack = node as? SectionStackNode else { return mountPrimitive() }
        stack.style = style
        stack.update(sections, weights: weights)
        return stack
    }
}

/// Collects `SectionStack.Section`s, with `if` and `for` — a section that is
/// there only sometimes (an extension's) is the common case.
@resultBuilder
public enum SectionBuilder {
    public static func buildExpression(_ section: SectionStack.Section) -> [SectionStack.Section] { [section] }
    public static func buildExpression(_ sections: [SectionStack.Section]) -> [SectionStack.Section] { sections }
    public static func buildBlock(_ parts: [SectionStack.Section]...) -> [SectionStack.Section] { parts.flatMap { $0 } }
    public static func buildOptional(_ part: [SectionStack.Section]?) -> [SectionStack.Section] { part ?? [] }
    public static func buildEither(first: [SectionStack.Section]) -> [SectionStack.Section] { first }
    public static func buildEither(second: [SectionStack.Section]) -> [SectionStack.Section] { second }
    public static func buildArray(_ parts: [[SectionStack.Section]]) -> [SectionStack.Section] { parts.flatMap { $0 } }
}

// MARK: - Node

/// The column of sections. Each is a divider (none above the first), the
/// header's nodes, and a body box whose flex factor is its weight.
final class SectionStackNode: YogaBoxNode {
    final class Entry {
        let id: String
        var header: any AnyViewNode
        var body: any AnyViewNode
        /// Above the header: drags between this section and the one before.
        let divider: LeafNode
        var weight: Float
        var isCollapsed = false
        var minHeight: Float = 44

        init(id: String, header: any AnyViewNode, body: any AnyViewNode, divider: LeafNode, weight: Float) {
            self.id = id
            self.header = header
            self.body = body
            self.divider = divider
            self.weight = weight
        }

        var bodyBox: YogaBoxNode? { body.flattenedLayoutNodes().first as? YogaBoxNode }
    }

    private(set) var entries: [Entry] = []
    var style: SplitStyle {
        didSet { for entry in entries { applyDividerStyle(entry) } }
    }
    /// Writes the weights back, on release only.
    var onCommit: (([String: Float]) -> Void)?
    /// The divider being dragged, by section index.
    private(set) var dragging: Int?
    private var insertedLeaves: [any AnyViewNode] = []

    init(style: SplitStyle) {
        self.style = style
        super.init(label: "SectionStack")
        YGNodeStyleSetFlexDirection(yogaStorage, YGFlexDirectionColumn)
        YGNodeStyleSetAlignItems(yogaStorage, YGAlignStretch)
        flexGrow = 1
        // Headers are never squeezed by the bodies: a body that cannot fit
        // shrinks to nothing and clips, and the headers stay readable.
        applyStyle()
    }

    override var childNodes: [any AnyViewNode] {
        entries.flatMap { [$0.divider as any AnyViewNode, $0.header, $0.body] }
    }

    /// A body is a column, as a split's pane is, so a multi-statement body
    /// stacks as it would in a `VStack`.
    private static func body(_ content: AnyView, grow: Float) -> VStack<AnyView> {
        VStack(flexGrow: grow) { content }
    }

    func update(_ sections: [SectionStack.Section], weights: Binding<[String: Float]>?) {
        let stored = weights?.wrappedValue
        var old = Dictionary(entries.map { ($0.id, $0) }, uniquingKeysWith: { first, _ in first })
        var next: [Entry] = []
        var seen = Set<String>()
        for section in sections where seen.insert(section.id).inserted {
            // The hand is the source of truth while it holds a divider.
            let weight = dragging == nil ? (stored?[section.id] ?? old[section.id]?.weight ?? section.initialWeight)
                : (old[section.id]?.weight ?? section.initialWeight)
            let entry: Entry
            if let existing = old.removeValue(forKey: section.id) {
                existing.header = ViewGraph.reconcile(existing.header, with: section.header)
                existing.body = ViewGraph.reconcile(existing.body, with: Self.body(section.content, grow: weight))
                existing.weight = weight
                entry = existing
            } else {
                let divider = LeafNode(kind: .divider, label: "SectionDivider", width: .auto,
                                       height: .point(style.thickness))
                entry = Entry(id: section.id, header: ViewGraph.mount(section.header),
                              body: ViewGraph.mount(Self.body(section.content, grow: weight)),
                              divider: divider, weight: weight)
                entry.header.structuralKey = "k:\(section.id)"
                entry.body.structuralKey = "k:\(section.id)/body"
                installDrag(entry)
            }
            entry.isCollapsed = section.isCollapsed
            entry.minHeight = section.minHeight
            next.append(entry)
        }
        entries = next
        onCommit = weights.map { binding in { binding.wrappedValue = $0 } }
        relink()
        applyLayout()
    }

    // MARK: geometry

    private func height(_ entry: Entry) -> Float {
        entry.bodyBox?.yoga.map { YGNodeLayoutGetHeight($0) } ?? 0
    }

    /// The open section nearest above divider `index` and nearest at or below
    /// it: the two a drag of that divider moves height between.
    func neighbours(ofDivider index: Int) -> (above: Int, below: Int)? {
        guard index > 0, index < entries.count,
              let above = entries[..<index].lastIndex(where: { !$0.isCollapsed }),
              let below = entries[index...].firstIndex(where: { !$0.isCollapsed })
        else { return nil }
        return (above, below)
    }

    private func applyLayout() {
        // Factors that add up to less than 1 hand out only that share of the
        // free space — CSS's rule, and Yoga's — so one section left open with
        // weight 0.3 would fill a third of the stack. Scaled to sum to the
        // number open, the proportions are the weights' and the room is all used.
        let open = entries.filter { !$0.isCollapsed }
        let sum = open.reduce(Float(0)) { $0 + $1.weight }
        let scale = sum > 0 ? Float(open.count) / sum : 1
        for (index, entry) in entries.enumerated() {
            applyDividerStyle(entry, live: neighbours(ofDivider: index) != nil)
            guard let box = entry.bodyBox else { continue }
            box.label = "SectionBody"
            box.isHidden = entry.isCollapsed
            box.flexGrow = entry.weight * scale
            box.flexShrink = 1
            // The weights divide the whole room left by the headers; a basis
            // taken from content would divide only what content left over.
            if let y = box.yoga { YGNodeStyleSetFlexBasis(y, 0) }
            box.clipsContent = true
            box.applyStyle()
        }
        ViewInvalidation.markNeedsLayout()
    }

    private func applyDividerStyle(_ entry: Entry, live: Bool? = nil) {
        let divider = entry.divider
        let index = entries.firstIndex { $0 === entry } ?? 0
        let live = live ?? (neighbours(ofDivider: index) != nil)
        divider.theme = Environment.current.theme
        divider.width = .auto
        divider.height = .point(style.thickness)
        divider.dividerStyle = DividerStyle(thickness: style.lineThickness, spacing: 0, color: style.color)
        divider.dividerAxis = .horizontal
        divider.flexShrink = 0
        divider.fillColor = dragging == index ? style.active : style.background
        // A divider that cannot move says so by not reacting to the pointer.
        divider.hoverFill = live ? style.hover : nil
        divider.cursor = live ? .resizeUpDown : nil
        // Nothing above the first section to divide it from.
        divider.isHidden = index == 0
        divider.applyStyle()
    }

    // MARK: drag

    private func installDrag(_ entry: Entry) {
        entry.divider.onClickLocal = { [weak self, weak entry] _, localY, _, originY, _, _ in
            guard let self, let entry, let index = self.entries.firstIndex(where: { $0 === entry }),
                  let (above, below) = self.neighbours(ofDivider: index)
            else { return }
            let press = originY + localY
            // Weights become the bodies' heights for the drag, so a pixel of
            // pointer is a unit of weight and the pair's sum stays put.
            for open in self.entries where !open.isCollapsed { open.weight = max(1, self.height(open)) }
            let a = self.entries[above], b = self.entries[below]
            let startA = a.weight, total = a.weight + b.weight
            self.dragging = index
            self.applyDividerStyle(entry, live: true)
            PointerCapture.capture(
                entry.divider.id,
                onMove: { [weak self] _, windowY in
                    guard let self else { return }
                    let low = min(a.minHeight, total / 2), high = max(total - b.minHeight, total / 2)
                    let next = min(max(startA + windowY - press, low), high)
                    a.weight = next
                    b.weight = total - next
                    self.applyLayout()
                },
                onUp: { [weak self] in
                    guard let self else { return }
                    self.dragging = nil
                    self.normalise()
                    self.applyDividerStyle(entry)
                    self.onCommit?(Dictionary(self.entries.map { ($0.id, $0.weight) },
                                              uniquingKeysWith: { first, _ in first }))
                    ViewInvalidation.markNeedsRedraw()
                }
            )
        }
    }

    /// Scales the weights to average 1, so one added later at weight 1 starts
    /// at an ordinary size beside them rather than as a sliver.
    private func normalise() {
        let open = entries.filter { !$0.isCollapsed }
        let sum = open.reduce(Float(0)) { $0 + $1.weight }
        guard sum > 0 else { return }
        let scale = Float(open.count) / sum
        for entry in open { entry.weight *= scale }
        applyLayout()
    }

    // MARK: tree

    private func relink() {
        let leaves = entries.flatMap { entry -> [any AnyViewNode] in
            [entry.divider] + entry.header.flattenedLayoutNodes() + entry.body.flattenedLayoutNodes()
        }
        guard yogaChildrenChanged(leaves, insertedLeaves) else { return }
        YGNodeRemoveAllChildren(yogaStorage)
        insertedLeaves = leaves
        for (i, leaf) in leaves.enumerated() {
            guard let y = leaf.yoga else { continue }
            YGNodeInsertChild(yogaStorage, y, i)
        }
    }

    override func collectChildFrames(originX: Float, originY: Float, into frames: inout [LayoutFrame]) {
        for entry in entries {
            entry.divider.collectFrames(originX: originX, originY: originY, into: &frames)
            entry.header.collectFrames(originX: originX, originY: originY, into: &frames)
            entry.body.collectFrames(originX: originX, originY: originY, into: &frames)
        }
    }
}
