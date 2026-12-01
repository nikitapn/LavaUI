import CYoga

// Virtualized containers.
//
// The draw list has always culled: emitting a 6643-node library costs 0.2ms
// because everything off-screen is skipped. What was never virtualized is the
// half in front of it — mounting the nodes and running Yoga over them. On that
// same library a single `.body` invalidation cost ~46ms (32ms body + 13ms
// layout) to produce a frame that then drew in 0.2ms.
//
// So this does not make drawing faster. It stops *building* what will not be
// drawn: only the rows the viewport can show are mounted, and the container
// reserves the full scroll extent itself so the scrollbar and wheel clamping
// still see the real content size.
//
// Fixed cell size is a deliberate v1 limit, not an oversight. Variable heights
// need either a measure pass over every item — which is the cost being avoided
// — or estimate-and-correct, which makes the scrollbar jitter as estimates are
// replaced by truth. A fixed stride makes offset→index arithmetic exact and
// O(1), and every list these apps actually have (album cards, track rows, log
// lines) is uniform.

/// A vertically scrolling grid that mounts only the cells the viewport shows.
///
/// Must be placed directly inside a `ScrollView(.vertical)` — it needs that
/// container's offset and height to know what is visible. Outside one it still
/// renders correctly, by mounting everything, and says so once on stderr.
///
/// ```swift
/// ScrollView(.vertical) {
///     LazyVGrid(albums, cellWidth: 152, cellHeight: 233, spacing: 8) { album in
///         albumCard(album)
///     }
/// }
/// ```
///
/// Cell state is not preserved across scrolling: a cell scrolled out of the
/// window is unmounted, and `@State` inside it is gone when it returns. Keep
/// anything that must survive in the model, which is where a list's selection
/// and scroll position belong anyway.
public struct LazyVGrid<Data: RandomAccessCollection, Content: View>: PrimitiveView
where Data.Index == Int {
    /// The elements, one cell each.
    public var data: Data
    /// Cell width in points. `nil` means one full-width column (`LazyVStack`).
    public var cellWidth: Float?
    /// Height of every cell, in points. Fixed, which is what lets the grid work out
    /// which cells are visible without measuring any of them.
    public var cellHeight: Float
    /// Space between cells, horizontally and vertically, in points.
    public var spacing: Float
    /// Never lay out more than this many columns, whatever the width allows.
    ///
    /// Changes what `cellWidth`/`cellHeight` *mean*: without it they are the
    /// cell's size and the container fits as many as go in, with it they are
    /// the smallest acceptable cell and its proportions, and the cells stretch
    /// to divide the row exactly. A wall of application icons wants the second
    /// — the count is the design and the size follows the display, rather than
    /// a fixed card leaving a wider and wider gutter as the screen grows.
    public var maxColumns: Int?
    /// Where the columns sit when the container is wider than they need.
    public var alignment: StackAlignment
    /// Index whose cell should remain visible as keyboard selection moves.
    /// Nil leaves scrolling entirely under pointer/wheel control.
    public var scrollTarget: Int?
    /// Builds the cell for one element. Called only for elements that are on screen.
    public var content: (Data.Element) -> Content

    /// - Parameter alignment: what to do with the width left over after the
    ///   last whole column. Cells have a fixed width, so a container is almost
    ///   never an exact number of them across, and `.start` — the default —
    ///   leaves the remainder as one uneven gap down the right-hand side. That
    ///   reads as a list, which is right for one. `.center` splits it, which
    ///   is right for a wall of cards with nothing to align to.
    public init(
        _ data: Data,
        cellWidth: Float,
        cellHeight: Float,
        spacing: Float = 0,
        maxColumns: Int? = nil,
        alignment: StackAlignment = .start,
        scrollTarget: Int? = nil,
        @ViewBuilder content: @escaping (Data.Element) -> Content
    ) {
        self.data = data
        self.cellWidth = cellWidth
        self.cellHeight = cellHeight
        self.spacing = spacing
        self.maxColumns = maxColumns
        self.alignment = alignment
        self.scrollTarget = scrollTarget
        self.content = content
    }

    init(
        _ data: Data,
        fullWidthRowHeight: Float,
        spacing: Float,
        scrollTarget: Int? = nil,
        @ViewBuilder content: @escaping (Data.Element) -> Content
    ) {
        self.data = data
        self.cellWidth = nil
        self.cellHeight = fullWidthRowHeight
        self.spacing = spacing
        self.maxColumns = nil
        // One full-width column leaves nothing over to place.
        self.alignment = .start
        self.scrollTarget = scrollTarget
        self.content = content
    }

    public var dumpDetail: String {
        let w = cellWidth.map { "\(Int($0))" } ?? "full"
        return "[\(data.count) lazy \(w)×\(Int(cellHeight))]"
    }

    /// Deliberately does **not** expand children. A structure dump of a lazy
    /// container that built every row would defeat the container's whole point,
    /// and on a large list would hang the dump.
    public func structureLines(indent: Int = 0) -> [String] {
        [Dump.line(indent, "LazyVGrid \(dumpDetail)")]
    }

    public func mountPrimitive() -> any AnyViewNode {
        let node = LazyGridNode()
        apply(to: node)
        return node
    }

    public func reconcilePrimitive(_ node: any AnyViewNode) -> any AnyViewNode {
        guard let grid = node as? LazyGridNode else { return mountPrimitive() }
        apply(to: grid)
        return grid
    }

    private func apply(to node: LazyGridNode) {
        let data = self.data
        let content = self.content
        node.configure(
            count: data.count,
            cellWidth: cellWidth,
            cellHeight: cellHeight,
            spacing: spacing,
            maxColumns: maxColumns,
            alignment: alignment,
            scrollTarget: scrollTarget,
            makeCell: { index in content(data[data.startIndex + index]) },
            identify: { index in
                guard let element = data[data.startIndex + index] as? any Identifiable else {
                    return nil
                }
                return lazyCellIdentity(element)
            }
        )
    }
}

/// A vertically scrolling list that mounts only the rows the viewport shows.
///
/// `LazyVGrid` with a single full-width column; the same rules apply — fixed
/// `rowHeight`, must live inside a `ScrollView(.vertical)`, cell state does not
/// survive scrolling.
public struct LazyVStack<Data: RandomAccessCollection, Content: View>: View
where Data.Index == Int {
    /// The elements, one row each.
    public var data: Data
    /// Height of every row, in points.
    public var rowHeight: Float
    /// Space between rows, in points.
    public var spacing: Float
    /// Index whose row should stay visible as keyboard selection moves, or `nil`
    /// to leave scrolling to the pointer and wheel.
    public var scrollTarget: Int?
    /// Builds the row for one element. Called only for elements that are on screen.
    public var content: (Data.Element) -> Content

    /// Creates a lazy list. Every parameter matches the property of the same name.
    public init(
        _ data: Data,
        rowHeight: Float,
        spacing: Float = 0,
        scrollTarget: Int? = nil,
        @ViewBuilder content: @escaping (Data.Element) -> Content
    ) {
        self.data = data
        self.rowHeight = rowHeight
        self.spacing = spacing
        self.scrollTarget = scrollTarget
        self.content = content
    }

    public var body: some View {
        LazyVGrid(
            data, fullWidthRowHeight: rowHeight, spacing: spacing,
            scrollTarget: scrollTarget, content: content
        )
    }
}

// MARK: - Nodes

/// One mounted cell: an absolutely-positioned box holding the item's subtree.
///
/// The item goes *inside* a box this container owns rather than being positioned
/// directly, so the item's own `.frame`/`.padding` cannot fight the placement.
/// Positioning the item itself meant its `applyStyle()` could reset the geometry
/// out from under us — the same way an overlay's padding was reset once.
/// Opens the existential, which `id` needs.
private func lazyCellIdentity<T: Identifiable>(_ value: T) -> AnyHashable {
    AnyHashable(value.id)
}

final class LazyCellNode: YogaBoxNode {
    private(set) var item: any AnyViewNode
    let index: Int
    /// The element's `id`, when it has one: what says the cell at this index
    /// still shows the same thing after the data changed.
    let identity: AnyHashable?

    init(index: Int, item: any AnyViewNode, identity: AnyHashable? = nil) {
        self.index = index
        self.item = item
        self.identity = identity
        super.init(label: "LazyCell[\(index)]")
        structuralKey = "\(index)"
        YGNodeStyleSetPositionType(yogaStorage, YGPositionTypeAbsolute)
        relink()
    }

    override var childNodes: [any AnyViewNode] { [item] }

    /// The same element with new content: reconciled, so what lives in the
    /// cell's nodes — a focused field, its caret — lives on.
    func update(_ view: any View) {
        item = ViewGraph.reconcile(item, with: view)
        relink()
    }

    func place(x: Float, y: Float, w: Float, h: Float) {
        YGNodeStyleSetPosition(yogaStorage, YGEdgeLeft, x)
        YGNodeStyleSetPosition(yogaStorage, YGEdgeTop, y)
        YGNodeStyleSetWidth(yogaStorage, w)
        YGNodeStyleSetHeight(yogaStorage, h)
    }

    private func relink() {
        let leaves = item.flattenedLayoutNodes()
        guard yogaChildrenChanged(leaves, insertedLeaves) else { return }
        YGNodeRemoveAllChildren(yogaStorage)
        insertedLeaves = leaves
        for (i, leaf) in leaves.enumerated() {
            guard let y = leaf.yoga else { continue }
            YGNodeInsertChild(yogaStorage, y, i)
        }
    }

    /// What is currently inserted into Yoga, so a relink that would change
    /// nothing can be skipped. See `yogaChildrenChanged`.
    private var insertedLeaves: [any AnyViewNode] = []

    override func collectChildFrames(
        originX: Float, originY: Float, into frames: inout [LayoutFrame]
    ) {
        item.collectFrames(originX: originX, originY: originY, into: &frames)
    }
}

final class LazyGridNode: YogaBoxNode {
    private var count = 0
    private var cellWidth: Float?
    private var cellHeight: Float = 1
    private var spacing: Float = 0
    private var maxColumns: Int?
    private var alignment: StackAlignment = .start
    private var scrollTarget: Int?
    private var revealedTarget: Int?
    private var makeCell: (Int) -> any View = { _ in EmptyView() }
    private var identify: (Int) -> AnyHashable? = { _ in nil }

    /// The scroll container that decides what is visible. Set by
    /// `ScrollNode.relink`; nil means this is not inside one.
    weak var scrollNode: ScrollNode?

    private var cells: [Int: LazyCellNode] = [:]
    private var mounted: Range<Int> = 0..<0
    private var columns = 0
    private var lastWidth: Float = -1
    /// Set when `configure` changed the data: the window's *contents* are stale
    /// even if its index range is not, so it has to be rebuilt.
    private var contentDirty = true

    nonisolated(unsafe) private static var warnedUnscrolled = false

    /// How many of these exist anywhere. `LayoutHost` checks it before walking
    /// the tree looking for them, so an app that uses no lazy container pays
    /// nothing per layout pass rather than a full traversal.
    nonisolated(unsafe) private(set) static var liveCount = 0

    init() {
        super.init(label: "LazyVGrid")
        width = .percent(100)
        height = .point(0)
        applyStyle()
        Self.liveCount += 1
    }

    deinit {
        Self.liveCount -= 1
    }

    override var childNodes: [any AnyViewNode] {
        mounted.compactMap { cells[$0] }
    }

    func configure(
        count: Int,
        cellWidth: Float?,
        cellHeight: Float,
        spacing: Float,
        maxColumns: Int?,
        alignment: StackAlignment,
        scrollTarget: Int?,
        makeCell: @escaping (Int) -> any View,
        identify: @escaping (Int) -> AnyHashable? = { _ in nil }
    ) {
        let geometryChanged =
            self.cellWidth != cellWidth
            || self.cellHeight != cellHeight
            || self.spacing != spacing
            || self.maxColumns != maxColumns
            || self.alignment != alignment
            || self.count != count
        self.count = count
        self.cellWidth = cellWidth
        self.cellHeight = max(1, cellHeight)
        self.spacing = max(0, spacing)
        self.maxColumns = maxColumns.map { max(1, $0) }
        self.alignment = alignment
        self.scrollTarget = scrollTarget
        self.makeCell = makeCell
        self.identify = identify
        // Cells are built later, from the layout pass, where the `.font()` /
        // `.theme()` wrappers above this list are no longer on the stack —
        // the same problem `CompositeNode.recomputeBody` has, and the same
        // answer. Without it a cell's text had no face but the process-wide
        // `FontStore.default`: invisible in an app, which sets one, and every
        // row blank in an extension view, which gets its face from `.font`.
        environment = Environment.stackSnapshot
        // Even an identical index range now yields different views, because the
        // closure closed over new data.
        contentDirty = true
        if geometryChanged { lastWidth = -1 }
    }

    var rowStride: Float { laidOutCellHeight + spacing }

    /// Cell width as laid out, which is not always the width asked for.
    ///
    /// Under `maxColumns` the cells divide the row exactly — that is the whole
    /// point of capping the count — so `cellWidth` becomes the *smallest*
    /// acceptable cell rather than the cell. Without it, nothing stretches and
    /// this is the value the caller passed.
    private var laidOutCellWidth: Float {
        guard let cellWidth, cellWidth > 0 else { return max(1, lastWidth) }
        guard maxColumns != nil, columns > 0, lastWidth > 0 else { return cellWidth }
        return max(1, (lastWidth - spacing * Float(columns - 1)) / Float(columns))
    }

    /// Cell height as laid out. Follows the width by the same ratio, so a card
    /// keeps the proportions it was designed at instead of turning into a
    /// letterbox on a wide display.
    private var laidOutCellHeight: Float {
        guard let cellWidth, cellWidth > 0, maxColumns != nil else { return cellHeight }
        return max(1, cellHeight * (laidOutCellWidth / cellWidth))
    }

    /// Recomputes the visible window from the geometry Yoga just produced.
    ///
    /// Returns true when something changed that needs another layout pass —
    /// a different column count, a different content height, or a different
    /// set of mounted cells.
    ///
    /// Called from `LayoutHost.calculateLayout` *after* Yoga has run, because
    /// until then this node has no width to derive columns from and no
    /// position to compare against the scroll offset.
    @discardableResult
    func settleWindow() -> Bool {
        let boxWidth = YGNodeLayoutGetWidth(yogaStorage)
        guard boxWidth > 0 else { return false }

        var changed = false

        let newColumns: Int
        if let cellWidth, cellWidth > 0 {
            let fit = max(1, Int((boxWidth + spacing) / (cellWidth + spacing)))
            newColumns = maxColumns.map { min($0, fit) } ?? fit
        } else {
            newColumns = 1
        }
        if newColumns != columns || boxWidth != lastWidth {
            columns = newColumns
            lastWidth = boxWidth
            changed = true
        }

        let rows = columns > 0 ? (count + columns - 1) / columns : 0
        let total = rows > 0
            ? Float(rows) * laidOutCellHeight + Float(rows - 1) * spacing : 0
        if case .point(let current) = height, current != total {
            height = .point(total)
            applyStyle()
            changed = true
        }

        revealTargetIfNeeded()

        let desired = desiredRange(rows: rows)
        if desired != mounted || contentDirty || changed {
            remount(to: desired)
            changed = true
        }
        contentDirty = false
        return changed
    }

    /// Resolves an index without mounting it. Fixed row geometry is what
    /// makes a far-away keyboard selection an O(1) scroll request.
    private func revealTargetIfNeeded() {
        guard scrollTarget != revealedTarget else { return }
        revealedTarget = scrollTarget
        guard let index = scrollTarget, (0..<count).contains(index),
              columns > 0, let scroll = scrollNode,
              let scrollYoga = scroll.yoga else { return }
        let viewport = YGNodeLayoutGetHeight(scrollYoga)
        let row = index / columns
        let top = YGNodeLayoutGetTop(yogaStorage) + Float(row) * rowStride
        scroll.reveal(top: top, bottom: top + laidOutCellHeight, viewport: viewport, immediate: true)
    }

    /// Index range the viewport needs, in cells.
    private func desiredRange(rows: Int) -> Range<Int> {
        guard count > 0, columns > 0 else { return 0..<0 }
        guard let scroll = scrollNode, let scrollYoga = scroll.yoga else {
            // No enclosing ScrollView: nothing tells us what is visible, so
            // mount everything. Correct, just not lazy.
            if !Self.warnedUnscrolled {
                Self.warnedUnscrolled = true
                let message = "LavaUI: LazyVGrid outside a ScrollView — mounting all "
                    + "\(count) cells. Wrap it in ScrollView(.vertical).\n"
                StandardError.write(message)
            }
            return 0..<count
        }

        // Viewport height comes from Yoga rather than `ScrollNode.viewportLength`,
        // which is only assigned during emit — on the first layout of a frame it
        // still holds the previous frame's value, and on the very first frame it
        // is zero, which would mount an empty window and flash a blank list.
        let viewport = YGNodeLayoutGetHeight(scrollYoga)
        guard viewport > 0 else { return mounted }

        // This node's own offset inside the scrolled content: the container
        // need not be the first thing in the ScrollView.
        let myTop = YGNodeLayoutGetTop(yogaStorage)
        // The container states the band once, for the cull and for this, so
        // the two cannot drift apart — see `ScrollNode.desiredSpan`.
        let band = scroll.desiredSpan(viewport: viewport)
        let visibleTop = band.top - myTop
        let visibleBottom = band.bottom - myTop

        let firstRow = max(0, Int((visibleTop / rowStride).rounded(.down)))
        let lastRow = min(rows - 1, Int((visibleBottom / rowStride).rounded(.down)))
        guard lastRow >= firstRow else { return 0..<0 }

        let lower = firstRow * columns
        let upper = min(count, (lastRow + 1) * columns)
        guard upper > lower else { return 0..<0 }
        return lower..<upper
    }

    /// The environment the list was configured in, which its cells mount in.
    private var environment: [EnvironmentValues] = []

    private func remount(to range: Range<Int>) {
        Environment.withRestoredStack(environment) { remountCells(to: range) }
    }

    private func remountCells(to range: Range<Int>) {
        // Drop everything outside the new window. On a content change a
        // survivor is reconciled when it still shows the same element — same
        // `id` — and dropped otherwise: same index, different element, and
        // the new one must not inherit the old one's state.
        //
        // Remounting every visible cell on every change is what this used to
        // do, and it is invisible until a cell holds something alive. A field
        // being typed into in a row lost its focus and its caret to the fresh
        // copy of itself on the first keystroke, because each keystroke is a
        // change to the data.
        for (index, cell) in cells {
            if range.contains(index), !contentDirty { continue }
            if range.contains(index), let id = cell.identity, id == identify(index) {
                cell.update(makeCell(index))
                continue
            }
            YGNodeRemoveChild(yogaStorage, cell.yogaStorage)
            cells.removeValue(forKey: index)
        }

        let cellW = laidOutCellWidth
        let cellH = laidOutCellHeight
        for index in range where cells[index] == nil {
            let cell = LazyCellNode(
                index: index, item: ViewGraph.mount(makeCell(index)), identity: identify(index)
            )
            cells[index] = cell
            YGNodeInsertChild(yogaStorage, cell.yogaStorage, YGNodeGetChildCount(yogaStorage))
        }

        // Every cell, not only the ones just created. A cell's position is a
        // function of the column count, and the column count changes when the
        // window is resized — so a cell that survives a resize would otherwise
        // keep the place it was given under the old count. It is invisible
        // when the range changes too and the survivors are replaced, and it is
        // the whole bug when the range happens to stay the same: a grid that
        // had 23 columns on a 4K guess and 7 after the compositor said how
        // wide the window really is keeps laying its rows out 23 wide, off the
        // side of a window that only shows the first seven.
        // Where the width left over after the last whole column goes. The
        // partial last row is not centred on its own — it keeps the columns of
        // the rows above it, which is what stops the final row of a card wall
        // from sitting visibly off the grid everything else is on.
        let inset = leftInset(cellW: cellW)

        for index in range {
            guard let cell = cells[index] else { continue }
            let row = columns > 0 ? index / columns : 0
            let col = columns > 0 ? index % columns : 0
            cell.place(
                x: inset + Float(col) * (cellW + spacing),
                y: Float(row) * rowStride,
                w: cellW,
                h: cellH
            )
        }

        mounted = range
    }

    /// How far in from the left the first column starts.
    ///
    /// `.stretch` has no meaning for a grid of fixed-width cells — there is
    /// nothing to stretch — so it is read as `.start`.
    private func leftInset(cellW: Float) -> Float {
        guard columns > 0, alignment == .center || alignment == .end else {
            return 0
        }
        let used = Float(columns) * cellW + Float(columns - 1) * spacing
        let slack = max(0, lastWidth - used)
        return alignment == .center ? slack / 2 : slack
    }

    override func collectChildFrames(
        originX: Float, originY: Float, into frames: inout [LayoutFrame]
    ) {
        for cell in childNodes {
            cell.collectFrames(originX: originX, originY: originY, into: &frames)
        }
    }

    /// Vertical span of the mounted cells, in the enclosing scroll's content
    /// coordinates. Nil when nothing is mounted.
    ///
    /// The enclosing `ScrollNode` needs this to tell the renderer how far the
    /// content it drew actually reaches. Culling decides what gets *painted*,
    /// but a cell that was never mounted has nothing to paint at any cull
    /// width — so the drawn extent is whichever of the two is tighter, and
    /// this is the half only this node knows.
    var mountedSpan: (top: Float, bottom: Float)? {
        guard !mounted.isEmpty, columns > 0 else { return nil }
        // Same assumption as `visibleRange`: this node's Yoga top is its
        // offset within the scrolled content.
        let myTop = YGNodeLayoutGetTop(yogaStorage)
        let firstRow = mounted.lowerBound / columns
        let lastRow = (mounted.upperBound - 1) / columns
        // A window that reaches either end of the data limits nothing on that
        // side: what lies beyond is not this grid's — a header above it, a
        // footer below — and is drawn like any other content. Stopping at the
        // grid's own edge clamped the renderer short of the content's top
        // whenever anything came first. The launcher's tiles sit under a band
        // left for its floating search field; scrolled down and back, the
        // view stopped with the first row tucked under the field, and no wheel
        // or key could take it the rest of the way.
        return (
            mounted.lowerBound == 0
                ? -.greatestFiniteMagnitude : myTop + Float(firstRow) * rowStride,
            mounted.upperBound >= count
                ? .greatestFiniteMagnitude : myTop + Float(lastRow + 1) * rowStride
        )
    }

    /// Diagnostics: how many cells exist versus how many the data has.
    var mountedCount: Int { cells.count }
    var totalCount: Int { count }
}

// MARK: - Discovery

enum LazyGrid {
    /// Whether any lazy container exists at all, so callers can skip the walk.
    static var isInUse: Bool { LazyGridNode.liveCount > 0 }

    /// Every `LazyGridNode` in a subtree, without descending into nested
    /// scroll containers — those own their own descendants' windows.
    static func nodes(
        in node: any AnyViewNode, stopAtScroll: Bool = false
    ) -> [LazyGridNode] {
        guard isInUse else { return [] }
        var found: [LazyGridNode] = []
        collect(node, stopAtScroll: stopAtScroll, into: &found)
        return found
    }

    private static func collect(
        _ node: any AnyViewNode, stopAtScroll: Bool, into found: inout [LazyGridNode]
    ) {
        if let grid = node as? LazyGridNode {
            found.append(grid)
            // A lazy container's cells cannot themselves contain a lazy
            // container that this scroll view owns: nesting one needs its own
            // ScrollView, which the check below stops at.
            return
        }
        if stopAtScroll, node is ScrollNode { return }
        for child in node.childNodes {
            collect(child, stopAtScroll: stopAtScroll, into: &found)
        }
    }
}
